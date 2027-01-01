#include "ice_transport_controller.h"
#include "video_frame_rate.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <future>
#include <limits>
#include <memory>
#include <set>
#include <tuple>
#include <vector>

#include "bulk_data_channel.h"
#include "data_channel_send.h"
#include "native_video_frame.h"
#include "opus_red.h"
#include "resolution_adapter.h"
#include "video_adaptation_policy.h"
#include "video_recovery_timing.h"
#include "video_resolution_limit.h"
#include "video_frame_wrapper.h"

#if defined(__APPLE__)
#if USE_CUDA
#pragma message("Warning: CUDA is ignored on macOS.")
#endif
#elif USE_CUDA && !defined(__aarch64__) && !defined(__arm__)
#include "nvcodec_api.h"
#endif

#include "api/transport/network_types.h"

namespace minirtc {
namespace {

constexpr int64_t kDesktopPacerQueueLimitMs = 100;
constexpr int64_t kDesktopFrameAdmissionQueueMs = 80;
// Rolling window shared by the encode queue delay and the encode stage timings
// below. File scope so the capture-side copy, which is measured before the
// frame reaches the encode queue, can use the same window.
constexpr int64_t kQueueDelayWindowMs = 1000;
// Completed frames allowed to wait for the decoder before the receiver holds
// new ones back. Two keeps the added delay to roughly two decode intervals
// while still absorbing normal arrival jitter.
constexpr int kMaxQueuedDecodes = 2;
constexpr int64_t kVideoCodecRetryIntervalMs = 1000;
// Avoid an encode loop if even the minimum size exceeds receiver capacity.
constexpr int64_t kOversizedFrameRetryMs = 500;
// A decoder that never receives a synchronization point parses every delta
// access unit, emits no frame, and reports success. Thirty inputs give a
// half-second window at 60 fps, far longer than any healthy decode.
constexpr int kInputsWithoutDecodedOutput = 30;
constexpr int64_t kDecodeStallRequestIntervalMs = 1000;

using KeyframeTrigger = VideoSendDiagnostics::Trigger;

// Keep the original request until an input can actually satisfy it. A failed
// unforced input has no pending request to restore.
KeyframeTrigger RetryTrigger(KeyframeTrigger trigger) {
  return trigger == KeyframeTrigger::kEncoder || trigger == KeyframeTrigger::kDetail
             ? KeyframeTrigger::kRetry
             : trigger;
}

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
const char* TriggerName(KeyframeTrigger trigger) {
  switch (trigger) {
    case KeyframeTrigger::kEncoder: return "encoder";
    case KeyframeTrigger::kStartup: return "startup";
    case KeyframeTrigger::kRefresh: return "refresh";
    case KeyframeTrigger::kRemoteFir: return "remote_fir";
    case KeyframeTrigger::kResume: return "resume";
    case KeyframeTrigger::kViewport: return "viewport";
    case KeyframeTrigger::kSettings: return "settings";
    case KeyframeTrigger::kRetry: return "retry";
    case KeyframeTrigger::kDetail: return "detail";
  }
  return "unknown";
}
#endif

// One terminal line per tracked keyframe. Socket submission does not imply
// remote delivery. Never log packet payloads or user-provided stream names.
void LogKeyframeSend(const std::optional<VideoSendDiagnostics::KeyframeEvent>& event,
                     uint32_t ssrc, int64_t capture_us, const char* outcome) {
  if (!event) return;
  LOG_DEBUG("Keyframe send: ssrc={} capture_us={} trigger={} outcome={} "
            "enqueue_to_first_ms={} enqueue_to_last_ms={}",
            ssrc, capture_us, TriggerName(event->trigger), outcome,
            event->first_ms, event->last_ms);
}

webrtc::TimeDelta PacerBurstInterval(bool relay_path, bool host_direct_lan) {
  // Spread keyframes across 5 ms bursts on both public and relay paths.
  // Direct LAN pacing can reach 100 Mbps even over Wi-Fi.
  return webrtc::TimeDelta::Millis(!relay_path && host_direct_lan ? 2 : 5);
}

// Slice and sample QPs are less representative than whole-frame averages.
// SVT and AOM report AV1 quantizers on a 0..63 scale.
float DetailQpThreshold(VideoCodecType codec, bool average) {
  switch (codec) {
    case VideoCodecType::H264: return (average ? 34.f : 37.f) / 51;
    case VideoCodecType::AV1: return (average ? 36.f : 42.f) / 63;
    case VideoCodecType::H265: return average ? 0.60f : 0.68f;
  }
  return 1.f;
}

bool AdaptsDesktopResolution(const MediaCodecConfig& config) {
  return config.video_content_type == MiniRtcVideoContentTypeScreenContent &&
         config.video_degradation_preference !=
             MiniRtcVideoDegradationPreferenceMaintainResolution;
}

}  // namespace

IceTransportController::IceTransportController(
    std::shared_ptr<SystemClock> clock, std::shared_ptr<IceAgent> ice_agent,
    std::shared_ptr<IOStatistics> ice_io_statistics, bool enable_srtp,
    MiniRtcVideoQuality video_quality, int video_frame_rate,
    MiniRtcVideoContentType video_content_type,
    MiniRtcVideoDegradationPreference video_degradation_preference,
    StartingBitrates starting_bitrates, bool disable_receiver_padding_probing,
    bool desktop_realtime_rate_control)
    : clock_(clock),
      ice_agent_(ice_agent),
      enable_srtp_(enable_srtp),
      video_quality_(video_quality),
      ice_io_statistics_(ice_io_statistics),
      webrtc_clock_(webrtc::Clock::GetWebrtcClockShared(clock)),
      b_force_i_frame_(true),
      video_codec_configured_(false),
      audio_codec_inited_(false),
      hardware_acceleration_(false),
      native_video_output_(false),
      is_running_(true),
      congestion_window_size_(DataSize::PlusInfinity()) {
  starting_bitrates_ = starting_bitrates;
  disable_receiver_padding_probing_ = disable_receiver_padding_probing;
  media_config_.desktop_realtime_rate_control = desktop_realtime_rate_control;
  media_config_.max_frame_rate = NormalizeVideoFrameRate(video_frame_rate);
  media_config_.video_content_type = video_content_type;
  if (video_content_type == MiniRtcVideoContentTypeScreenContent)
    media_config_.max_bitrate = kMaxScreenEncoderBitrateBps;
  media_config_.video_degradation_preference =
      video_degradation_preference;
}

IceTransportController::~IceTransportController() {
  StopVideoUpdates();
  is_running_.store(false);
  if (task_queue_audio_) task_queue_audio_->Stop();
  if (paced_sender_) {
    paced_sender_->Shutdown();
  }
  bulk_data_queue_.Stop();
  data_queue_.Stop();
  if (task_queue_cc_) {
    task_queue_cc_->Stop();
  }
  if (task_queue_pacer_) {
    task_queue_pacer_->Stop();
  }
  if (task_queue_encode_) {
    task_queue_encode_->Stop();
  }
  if (task_queue_decode_) {
    task_queue_decode_->Stop();
  }
  if (task_queue_trans_fb_) {
    task_queue_trans_fb_->Stop();
  }

  user_data_ = nullptr;
  video_codec_configured_ = false;
  audio_codec_inited_ = false;
}

void IceTransportController::UseDataOnly() {
  // The offerer reserved sender SSRCs when generating the offer. Retire those
  // channels before starting any codecs, pacing, retransmissions or probes.
  data_only_ = true;
  disable_receiver_padding_probing_ = true;
  std::unique_lock lock(stream_senders_mutex_);
  for (auto it = stream_senders_.begin(); it != stream_senders_.end();) {
    if (it->second && it->second->type == StreamType::kData) ++it;
    else it = stream_senders_.erase(it);
  }
}

void IceTransportController::Create(bool offer_peer, std::string remote_user_id,
                                    rtp::PAYLOAD_TYPE video_codec_payload_type,
                                    rtp::PAYLOAD_TYPE video_rtx_pt,
                                    bool hardware_acceleration,
                                    bool native_video_output,
                                    std::optional<uint8_t>
                                        video_abs_send_time_ext_id,
                                    std::optional<uint8_t>
                                        video_abs_recv_time_ext_id,
                                    std::optional<uint8_t>
                                        audio_abs_send_time_ext_id,
                                    std::optional<uint8_t>
                                        audio_abs_recv_time_ext_id,
                                    OnReceiveVideo on_receive_video,
                                    OnReceiveAudio on_receive_audio,
                                    OnReceiveData on_receive_data,
                                    void* user_data,
                                    MiniRtcOnReceiveEncodedVideo encoded,
                                    std::function<void()> first_video_frame) {
  std::atomic_store(&first_video_frame_, first_video_frame
      ? std::make_shared<std::function<void()>>(std::move(first_video_frame)) : nullptr);
  offer_peer_ = offer_peer;
  remote_user_id_ = remote_user_id;
  video_pt_ = video_codec_payload_type;
  rtx_pt_ = video_rtx_pt;
  video_rtx_enabled_ = video_rtx_pt != rtp::UNDEFINED;
  video_abs_send_time_ext_id_ = video_abs_send_time_ext_id;
  video_abs_recv_time_ext_id_ = video_abs_recv_time_ext_id;
  audio_abs_send_time_ext_id_ = audio_abs_send_time_ext_id;
  audio_abs_recv_time_ext_id_ = audio_abs_recv_time_ext_id;
  on_receive_video_ = on_receive_video;
  on_receive_encoded_video_ = encoded;
  on_receive_audio_ = on_receive_audio;
  on_receive_data_ = on_receive_data;
  user_data_ = user_data;
  native_video_output_ = native_video_output;

  if (enable_srtp_) SrtpEngine::GlobalInit();
  if (data_only_) {
    bulk_pacer_->UseDataOnly(network_overhead_bytes_.load() +
                             (enable_srtp_ && audio_data_srtp_enabled_ ? 16 : 0));
  } else {
    CreateMediaPipeline(video_codec_payload_type, hardware_acceleration);
  }

  {
    std::shared_lock lock(stream_senders_mutex_);
    for (auto& [channel_name, context] : stream_senders_) {
      if (context) {
        if (context->type == StreamType::kVideo) {
          ConfigureVideo(context);
        } else if (context->type == StreamType::kAudio) {
          context->transceiver->SetSendPacketFunc(
              CreateUnpacedSendFunction(context->type));
          context->transceiver->SetAbsoluteSendTimeExtensionId(
              audio_abs_send_time_ext_id_);
          context->transceiver->Initialize(rtp::PAYLOAD_TYPE::OPUS,
                                           paced_sender_);
        } else if (context->type == StreamType::kData) {
          context->transceiver->SetSendPacketFunc(CreateUnpacedSendFunction(
              context->type, context->reliable && IsBulkDataChannel(channel_name)));
          rtp::PAYLOAD_TYPE data_pt = context->reliable
                                          ? rtp::PAYLOAD_TYPE::KCP
                                          : rtp::PAYLOAD_TYPE::DATA;
          context->transceiver->Initialize(data_pt, paced_sender_);
        }
      }
    }
  }

  {
    std::unique_lock lock(stream_receivers_mutex_);
    for (auto& [channel_name, context] : stream_receivers_) {
      if (context) {
        if (context->type == StreamType::kVideo) {
          ConfigureVideo(context);
        } else if (context->type == StreamType::kAudio) {
          context->transceiver->SetFecEnabled(audio_red_negotiated_);
          context->transceiver->SetAbsoluteSendTimeExtensionId(
              audio_abs_recv_time_ext_id_);
          context->transceiver->Initialize(rtp::PAYLOAD_TYPE::OPUS);
        } else if (context->type == StreamType::kData) {
          // KCP ACKs for file traffic must not trip the control traffic
          // threshold and throttle the transfer that generated them.
          context->transceiver->SetSendPacketFunc(CreateUnpacedSendFunction(
              context->type, context->reliable && IsBulkDataChannel(channel_name)));
          rtp::PAYLOAD_TYPE data_pt = context->reliable
                                          ? rtp::PAYLOAD_TYPE::KCP
                                          : rtp::PAYLOAD_TYPE::DATA;
          context->transceiver->Initialize(data_pt);
        }
      }
    }
  }

  UpdateMediaTransportState();
}

void IceTransportController::ConfigureVideo(const std::shared_ptr<StreamContext>& context) {
  if (context->direction == StreamDirection::kSend) {
    context->transceiver->SetFecEnabled(video_fec_.enabled);
    context->transceiver->SetAbsoluteSendTimeExtensionId(video_abs_send_time_ext_id_);
    std::static_pointer_cast<VideoChannelSend>(context->transceiver)
        ->Initialize(video_pt_, paced_sender_, rtx_pt_, hevc_aggregation_);
    // No repair generation before the first connection allocation.
    FecProtectionConfig initial;
    initial.source_ratio = 0;
    initial.fec_bitrate_bps = 0;
    context->transceiver->SetFecProtection(initial);
  } else {
    std::static_pointer_cast<VideoChannelReceive>(context->transceiver)
        ->SetFecCapabilities(video_fec_);
    context->transceiver->SetAbsoluteSendTimeExtensionId(video_abs_recv_time_ext_id_);
    std::static_pointer_cast<VideoChannelReceive>(context->transceiver)
        ->Initialize(video_pt_, rtx_pt_);
  }
}

void IceTransportController::CreateMediaPipeline(
    rtp::PAYLOAD_TYPE video_codec_payload_type, bool hardware_acceleration) {
  if (video_fec_.enabled && !video_codec_configured_) {
    target_bitrate_ = media_config_.init_bitrate;
    FecProtectionConfig initial;
    initial.source_ratio = fec_mode_.load() == FecMode::kOff ? 0 :
                           fec_mode_.load() == FecMode::kAdaptive ? 0.10 : 0.25;
    media_config_.init_bitrate = static_cast<int>(
        AllocateFecBudget(initial, target_bitrate_, 0.94).media_bitrate_bps);
    video_transport_bitrate_bps_.store(media_config_.init_bitrate);
  }
  CreateCodecs(video_codec_payload_type, hardware_acceleration);

  task_queue_cc_ = std::make_shared<TaskQueue>("congest control");
  task_queue_pacer_ =
      std::make_shared<TaskQueue>("pacer", TaskQueue::Precision::kHigh);
  task_queue_encode_ = std::make_shared<TaskQueueLockFree>("encode");
  task_queue_decode_ = std::make_shared<TaskQueueLockFree>("decode");
  task_queue_trans_fb_ =
      std::make_shared<TaskQueueLockFree>("transport feedback adapter");

  controller_ = std::make_unique<CongestionControl>(
      starting_bitrates_, disable_receiver_padding_probing_, RelayQosConfig::FromEnvironment(),
      media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent
          ? kMaxScreenNetworkBitrateBps : kDefaultMaxNetworkBitrateBps);
  if (video_bitrate_limit_bps_ > 0)
    controller_->SetMaxTotalAllocatedBitrate(
        DataRate::BitsPerSec(video_bitrate_limit_bps_));
  const int relay_path_state =
      relay_path_state_.load(std::memory_order_acquire);
  const int host_direct_path_state =
      host_direct_path_state_.load(std::memory_order_acquire);
  if (relay_path_state >= 0) {
    controller_->SetRelayPath(
        relay_path_state == 1,
        webrtc::Timestamp::Millis(webrtc_clock_->TimeInMilliseconds()),
        /*route_changed=*/false, host_direct_path_state == 1);
  }
  paced_sender_ = std::make_shared<PacedSender>(
      ice_agent_, webrtc_clock_, task_queue_pacer_,
      // Desktop admission bounds queue growth. Do not accelerate large frames
      // to meet the 100 ms admission limit at the expense of path capacity.
      media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent,
      disable_receiver_padding_probing_);
  paced_sender_->SetPacingRates(DataRate::BitsPerSec(300000), DataRate::Zero());
  paced_sender_->SetSendBurstInterval(
      PacerBurstInterval(relay_path_state == 1, host_direct_path_state == 1));
  paced_sender_->SetQueueTimeLimit(TimeDelta::Millis(
      media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent
          ? kDesktopPacerQueueLimitMs
          : 2000));
  paced_sender_->SetAllowProbeWithoutMediaPacket(false);
  std::weak_ptr<IceTransportController> weak_this = weak_from_this();
  paced_sender_->SetProbeAbortedCallback(
      [weak_this](int id, webrtc::Timestamp at_time, const char* reason) {
        if (auto self = weak_this.lock()) {
          self->task_queue_cc_->PostTask(
              [weak_this, id, at_time, reason = std::string(reason)] {
                if (auto owner = weak_this.lock(); owner && owner->controller_)
                  owner->controller_->OnProbeAborted(id, at_time, reason.c_str());
              });
        }
      });
  paced_sender_->SetProbeCompletedCallback(
      [weak_this](int id, int sent_packets, webrtc::Timestamp at_time) {
        if (auto self = weak_this.lock()) {
          self->task_queue_cc_->PostTask(
              [weak_this, id, sent_packets, at_time] {
                if (auto owner = weak_this.lock(); owner && owner->controller_)
                  owner->controller_->OnProbeCompleted(id, sent_packets, at_time);
              });
        }
      });
  paced_sender_->SetVideoSendPausedCallback(
      [weak_this](bool paused, webrtc::Timestamp at_time) {
        if (auto self = weak_this.lock()) {
          self->task_queue_cc_->PostTask([weak_this, paused, at_time] {
            if (auto owner = weak_this.lock(); owner && owner->controller_)
              owner->controller_->OnVideoSendPaused(paused, at_time);
          });
        }
      });
  paced_sender_->SetOnRtpPacketDroppedFunc(
      [weak_this](const webrtc::RtpPacketToSend& packet) {
        if (auto self = weak_this.lock()) {
          std::shared_lock lock(self->stream_senders_mutex_);
          const auto it = self->stream_senders_.find(packet.get_stream_name());
          if (it != self->stream_senders_.end() && it->second &&
              it->second->transceiver) {
            if (packet.packet_type() == webrtc::RtpPacketMediaType::kVideo) {
              // A queue discard has no assigned media sequence number. Only
              // actual socket failures can put originals into RTX history.
              if (packet.capture_time().IsFinite() &&
                  it->second->ssrc == packet.Ssrc()) {
                const auto event = it->second->video_send_diagnostics.OnPacketDiscarded(
                    packet.video_frame_id());
                LogKeyframeSend(event, packet.Ssrc(), packet.capture_time().us(),
                                "pacer_discard");
              }
            } else if (packet.packet_type() ==
                       webrtc::RtpPacketMediaType::kRetransmission &&
                       !packet.rtx_cancelled()) {
              it->second->transceiver->OnRtpPacketSendFailed(packet);
            }
          }
        }
      });
  // The pacer serializes this callback, and Send consumes its buffer before
  // returning, so the callback can retain and reuse its SRTP scratch space.
  paced_sender_->SetOnSentPacketFunc(
      [weak_this, protected_packet = std::vector<uint8_t>()](
          std::unique_ptr<webrtc::RtpPacketToSend> packet,
          const webrtc::PacedPacketInfo& pacing_info) mutable {
        if (auto self = weak_this.lock()) {
          auto notify_send_failure = [&](const char* outcome = "pre_send_failure") {
            if (!packet || !packet->packet_type().has_value() ||
                (packet->packet_type() != webrtc::RtpPacketMediaType::kVideo &&
                 packet->packet_type() !=
                     webrtc::RtpPacketMediaType::kRetransmission)) {
              return;
            }
            std::shared_lock lock(self->stream_senders_mutex_);
            auto sender_it =
                self->stream_senders_.find(packet->get_stream_name());
            if (sender_it != self->stream_senders_.end() &&
                sender_it->second && sender_it->second->transceiver) {
              if (packet->packet_type() == webrtc::RtpPacketMediaType::kVideo &&
                  sender_it->second->ssrc == packet->Ssrc() &&
                  packet->capture_time().IsFinite()) {
                const auto event = sender_it->second->video_send_diagnostics.OnPacketDiscarded(
                    packet->video_frame_id());
                LogKeyframeSend(event, packet->Ssrc(), packet->capture_time().us(), outcome);
              }
              sender_it->second->transceiver->OnRtpPacketSendFailed(*packet);
            }
          };

          if (!self->ice_agent_) {
            notify_send_failure();
            return false;
          }

          std::optional<uint8_t> abs_send_time_ext_id =
              self->video_abs_send_time_ext_id_;
          if (packet->packet_type() == webrtc::RtpPacketMediaType::kAudio) {
            abs_send_time_ext_id = self->audio_abs_send_time_ext_id_;
          }
          if (abs_send_time_ext_id.has_value()) {
            const uint64_t send_time_ntp = self->clock_->CurrentNtpTime();
            if (!packet->UpdateAbsoluteSendTimestamp(
                    *abs_send_time_ext_id,
                    SystemClock::NtpToAbsoluteSendTime(send_time_ntp))) {
              LOG_ERROR("Failed updating RTP Absolute Send Time extension");
              notify_send_failure();
              return false;
            }
          }

          const char* send_buffer = nullptr;
          size_t send_size = 0;

          if (self->enable_srtp_) {
            const int result = self->ProtectOutgoingPacket(
                reinterpret_cast<const char*>(packet->Buffer().data()),
                packet->Size(), protected_packet);
            if (result < 0) {
              LOG_ERROR("SRTP protect failed for stream [{}]: {} ({})",
                        packet->Ssrc(),
                        SrtpEngine::ErrToStr(
                            static_cast<srtp_err_status_t>(-result)),
                        -result);
              notify_send_failure();
              return false;
            }

            send_buffer =
                reinterpret_cast<const char*>(protected_packet.data());
            send_size = protected_packet.size();
          } else {
            send_buffer =
                reinterpret_cast<const char*>(packet->Buffer().data());
            send_size = packet->Size();
          }

          // Register synchronously before the packet can generate remote
          // feedback. The previous asynchronous registration allowed a fast
          // loopback peer to report the packet before it existed in history.
          const PacketFeedbackRegistration feedback_registration =
              self->RegisterPacketForFeedback(*packet, pacing_info, send_size);
          const int send_result =
              self->ice_agent_->Send(send_buffer, send_size);
          if (send_result < 0) {
            self->RollbackPacketFeedback(*packet, feedback_registration);
            notify_send_failure("socket_failure");
            return false;
          }
          // Feedback bookkeeping and waiting for the sender lock can take
          // longer than the send itself. Timestamp the submission here.
          const bool original_video =
              packet->packet_type() == webrtc::RtpPacketMediaType::kVideo;
          const int64_t submitted_ms = original_video ? self->clock_->CurrentTimeMs() : 0;

          // Keepalives still need transport feedback, but must not restart
          // the bulk idle timer. Probe and loss-recovery padding still count.
          if (!packet->is_keepalive()) {
            self->paced_bytes_.fetch_add(
                send_size + self->network_overhead_bytes_.load(),
                std::memory_order_relaxed);
          }
          self->OnSentPacket(*packet, feedback_registration, pacing_info);

          if (packet->packet_type().has_value()) {
            switch (packet->packet_type().value()) {
              case webrtc::RtpPacketMediaType::kVideo:
              case webrtc::RtpPacketMediaType::kRetransmission: {
                self->last_active_stream_ = packet->get_stream_name();
                std::shared_lock lock(self->stream_senders_mutex_);
                auto sender_it =
                    self->stream_senders_.find(self->last_active_stream_);
                if (sender_it != self->stream_senders_.end() &&
                    sender_it->second && sender_it->second->transceiver) {
                  if (original_video && sender_it->second->ssrc == packet->Ssrc() &&
                      packet->capture_time().IsFinite()) {
                    // Successful local socket submission, not remote receipt.
                    const auto event = sender_it->second->video_send_diagnostics.OnPacketSent(
                        packet->video_frame_id(), submitted_ms,
                        packet->is_first_packet_of_frame(), packet->Marker());
                    LogKeyframeSend(event, packet->Ssrc(), packet->capture_time().us(),
                                    "socket_submitted");
                  }
                  sender_it->second->transceiver->OnSentRtpPacket(
                      std::move(packet));
                }
              } break;
              default:
                break;
            }
          }
          return true;
        }
        return false;
      });

  paced_sender_->SetGeneratePaddingFunc(
      [weak_this](uint32_t size, int64_t padding_time_us)
          -> std::vector<std::unique_ptr<RtpPacket>> {
        if (auto self = weak_this.lock()) {
          std::shared_lock lock(self->stream_senders_mutex_);
          auto it = self->stream_senders_.find(self->last_active_stream_);
          if (it != self->stream_senders_.end() && it->second &&
              it->second->type == StreamType::kVideo &&
              it->second->transceiver) {
            return it->second->transceiver->GeneratePadding(
                size, padding_time_us);
          }
          std::shared_ptr<StreamContext> best_ctx = nullptr;
          int64_t best_ts = std::numeric_limits<int64_t>::min();
          for (auto& [name, context] : self->stream_senders_) {
            if (context && context->type == StreamType::kVideo &&
                context->transceiver) {
              int64_t ts = context->last_active_time.value_or(0);
              if (ts > best_ts) {
                best_ts = ts;
                best_ctx = context;
              }
            }
          }
          if (best_ctx) {
            return best_ctx->transceiver->GeneratePadding(
                size, padding_time_us);
          }
          return {};
        } else {
          return {};
        }
      });

  resolution_adapter_ = std::make_unique<ResolutionAdapter>(
      video_quality_, media_config_.max_frame_rate,
      media_config_.video_content_type,
      media_config_.video_degradation_preference, video_codec_type_ == VideoCodecType::H265);
}

void IceTransportController::Destroy() {
  StopVideoUpdates();
  is_running_.store(false);
  if (task_queue_audio_) task_queue_audio_->Stop();

  if (paced_sender_) {
    paced_sender_->Shutdown();
  }

  bulk_data_queue_.Stop();
  data_queue_.Stop();
  if (task_queue_cc_) {
    task_queue_cc_->Stop();
  }
  if (task_queue_pacer_) {
    task_queue_pacer_->Stop();
  }
  if (task_queue_encode_) {
    task_queue_encode_->Stop();
  }
  if (task_queue_decode_) {
    task_queue_decode_->Stop();
  }
  if (task_queue_trans_fb_) {
    task_queue_trans_fb_->Stop();
  }

  std::map<std::string, std::shared_ptr<StreamContext>> senders;
  std::map<std::string, std::shared_ptr<StreamContext>> receivers;
  std::vector<std::shared_ptr<MediaCodec>> codecs;

  {
    std::unique_lock lock(stream_senders_mutex_);
    senders.swap(stream_senders_);
  }

  {
    std::unique_lock lock(stream_receivers_mutex_);
    receivers.swap(stream_receivers_);
  }

  for (auto& [_, context] : senders) {
    if (context && context->transceiver) {
      context->transceiver->Destroy();
    }
    if (context && context->codec) {
      codecs.push_back(std::move(context->codec));
    }
  }
  for (auto& [_, context] : receivers) {
    if (context && context->transceiver) {
      context->transceiver->Destroy();
    }
    if (context && context->codec) {
      codecs.push_back(std::move(context->codec));
    }
  }

  // Destroy contexts before codecs so a callback cannot become the last owner
  // of its encoder and destroy VideoToolbox from inside its own callback.
  senders.clear();
  receivers.clear();
  codecs.clear();
}

uint32_t IceTransportController::AddVideoSendChannel(
    const std::string& channel_name) {
  std::unique_lock lock(stream_senders_mutex_);
  auto it = stream_senders_.find(channel_name);
  if (it != stream_senders_.end() && it->second) {
    uint32_t ssrc =
        it->second->transceiver ? it->second->transceiver->GetSsrc() : 0;
    LOG_ERROR("Stream sender [{}] already exist with ssrc [{}]", channel_name,
              ssrc);
    return ssrc;
  }

  auto context = MakeVideoSender(channel_name);
  stream_senders_.emplace(channel_name, context);
  return context->ssrc.value_or(0);
}

std::shared_ptr<IceTransportController::StreamContext> IceTransportController::MakeVideoSender(
    const std::string& channel_name) {
  auto context = std::make_shared<StreamContext>();
  context->name = channel_name;
  context->type = StreamType::kVideo;
  context->direction = StreamDirection::kSend;

  context->transceiver =
      std::make_shared<VideoChannelSend>(channel_name, clock_, ice_agent_, ice_io_statistics_);
  if (!context->transceiver) {
    LOG_ERROR("Video stream sender [{}] create failed", channel_name);
    return {};
  }
  context->ssrc = context->transceiver->GetSsrc();
  context->rtx_ssrc = context->transceiver->GetRtxSsrc();
  return context;
}

uint32_t IceTransportController::GetVideoRtxSsrc(
    const std::string& channel_name) {
  std::shared_lock lock(stream_senders_mutex_);
  auto it = stream_senders_.find(channel_name);
  if (it == stream_senders_.end() || !it->second ||
      it->second->type != StreamType::kVideo || !it->second->transceiver) {
    return 0;
  }
  return it->second->transceiver->GetRtxSsrc();
}

uint32_t IceTransportController::AddAudioSendChannel(
    const std::string& channel_name, MiniRtcAudioContentType content_type) {
  std::unique_lock lock(stream_senders_mutex_);
  auto it = stream_senders_.find(channel_name);
  if (it != stream_senders_.end() && it->second) {
    uint32_t ssrc =
        it->second->transceiver ? it->second->transceiver->GetSsrc() : 0;
    LOG_ERROR("Stream sender [{}] already exists with ssrc [{}]", channel_name,
              ssrc);
    return ssrc;
  }

  auto& context = stream_senders_[channel_name];
  if (!context) {
    context = std::make_shared<StreamContext>();
    context->name = channel_name;
    context->type = StreamType::kAudio;
    context->direction = StreamDirection::kSend;
    context->audio_content_type = content_type;
  }
  if (!context->transceiver) {
    context->transceiver = std::make_shared<AudioChannelSend>(
        channel_name, clock_, ice_agent_, ice_io_statistics_);
    if (!context->transceiver) {
      LOG_ERROR("Audio stream sender [{}] create failed", channel_name);
      return -1;
    }
    context->ssrc = context->transceiver->GetSsrc();
  }
  return context->transceiver ? context->transceiver->GetSsrc() : 0;
}

uint32_t IceTransportController::AddDataSendChannel(
    const std::string& channel_name, bool reliable) {
  std::unique_lock lock(stream_senders_mutex_);
  auto it = stream_senders_.find(channel_name);
  if (it != stream_senders_.end() && it->second) {
    uint32_t ssrc =
        it->second->transceiver ? it->second->transceiver->GetSsrc() : 0;
    LOG_ERROR("Stream sender [{}] already exists with ssrc [{}]", channel_name,
              ssrc);
    return ssrc;
  }

  auto& context = stream_senders_[channel_name];
  if (!context) {
    context = std::make_shared<StreamContext>();
    context->name = channel_name;
    context->type = StreamType::kData;
    context->direction = StreamDirection::kSend;
    context->reliable = reliable;
  }
  if (!context->transceiver) {
    context->transceiver = std::make_shared<DataChannelSend>(
        reliable && IsBulkDataChannel(channel_name) ? bulk_data_queue_ : data_queue_,
        channel_name, ice_agent_, ice_io_statistics_, reliable, bulk_pacer_);
    if (!context->transceiver) {
      LOG_ERROR("Data stream sender [{}] create failed", channel_name);
      return -1;
    }
    context->ssrc = context->transceiver->GetSsrc();
  }
  return context->transceiver ? context->transceiver->GetSsrc() : 0;
}

int IceTransportController::MaxPendingDecodes() const {
#if defined(__ANDROID__)
  // A reservation lives until the output callback is released. HEVC MediaCodec
  // can retain several pictures before returning the first one. Leave room
  // for those pictures without increasing the compressed frame task queue.
  if (video_codec_hardware_ && video_codec_type_ == VideoCodecType::H265)
    return 8;
#endif
  return kMaxQueuedDecodes;
}

uint32_t IceTransportController::AddVideoReceiveChannel(
    const std::string& channel_name, uint32_t ssrc, uint32_t rtx_ssrc) {
  std::unique_lock lock(stream_receivers_mutex_);
  auto it = stream_receivers_.find(channel_name);
  if (it != stream_receivers_.end() && it->second) {
    LOG_ERROR("Stream receiver [{}] already exists with ssrc [{}]",
              channel_name, ssrc);
    return ssrc;
  }
  auto context = MakeVideoReceiver(channel_name, ssrc, rtx_ssrc);
  ssrc_to_name_[ssrc] = channel_name;
  if (context->rtx_ssrc) ssrc_to_name_[*context->rtx_ssrc] = channel_name;
  stream_receivers_.emplace(channel_name, context);
  return ssrc;
}

std::shared_ptr<IceTransportController::StreamContext> IceTransportController::MakeVideoReceiver(
    const std::string& channel_name, uint32_t ssrc, uint32_t rtx_ssrc) {
  auto context = std::make_shared<StreamContext>();
  context->name = channel_name;
  context->type = StreamType::kVideo;
  context->direction = StreamDirection::kReceive;
  context->ssrc = ssrc;
  if (rtx_ssrc != 0 && rtx_ssrc != ssrc) {
    context->rtx_ssrc = rtx_ssrc;
  }

  std::weak_ptr<IceTransportController> weak_self = weak_from_this();
  auto backlog = std::make_shared<DecodeBacklog>();
  auto video_channel = std::make_shared<VideoChannelReceive>(
      channel_name, ssrc, context->rtx_ssrc.value_or(0), clock_, ice_agent_, ice_io_statistics_,
      [weak_self, channel_name, backlog](std::unique_ptr<ReceivedFrame> frame) {
        if (auto self = weak_self.lock()) {
          backlog->last_submission_ms = self->clock_->CurrentTimeMs();
          auto slot = std::make_shared<DecodeReservation>(backlog, frame->IsKeyFrame());
          self->OnReceiveCompleteFrame(std::move(frame), channel_name, std::move(slot));
        }
      });
  backlog->channel = video_channel;
  video_channel->SetFrameAdmissionFunc([weak_self, backlog](bool keyframe) {
    auto self = weak_self.lock();
    if (!self || !self->task_queue_decode_) return false;
    // Arm before checking pending so a concurrent completion cannot
    // disappear between a failed admission and the wait.
    backlog->waiting.store(true);
    const int queued = self->task_queue_decode_->PendingTasks();
    if (queued >= kMaxQueuedDecodes) return false;
    const int limit = self->MaxPendingDecodes();
    const int pending = backlog->pending.load();
    // A decoder which lost its output callbacks needs a fresh IDR to
    // reset. Allow one recovery task after the normal output timeout.
    const bool recover = keyframe && queued == 0 && pending == limit &&
                         self->clock_->CurrentTimeMs() - backlog->last_submission_ms >=
                             video_recovery::kDecodeOutputTimeoutMs;
    if (pending >= limit && !recover) return false;
    backlog->waiting.store(false);
    return true;
  });
  context->transceiver = std::move(video_channel);
  return context;
}

uint32_t IceTransportController::AddAudioReceiveChannel(
    const std::string& channel_name, uint32_t ssrc, int channels) {
  std::unique_lock lock(stream_receivers_mutex_);
  auto it = stream_receivers_.find(channel_name);
  if (it != stream_receivers_.end() && it->second) {
    LOG_ERROR("Stream receiver [{}] already exists with ssrc [{}]",
              channel_name, ssrc);
    return ssrc;
  }
  auto& context = stream_receivers_[channel_name];
  if (!context) {
    context = std::make_shared<StreamContext>();
    context->name = channel_name;
    context->type = StreamType::kAudio;
    context->direction = StreamDirection::kReceive;
    context->audio_receive_channels = channels;
    context->ssrc = ssrc;
    ssrc_to_name_[ssrc] = channel_name;
  }

  if (!context->transceiver) {
    std::weak_ptr<IceTransportController> weak_self = weak_from_this();
    context->transceiver = std::make_shared<AudioChannelReceive>(
        channel_name, ssrc, clock_, ice_agent_, ice_io_statistics_,
        [weak_self, channel_name](const char* data, size_t size, uint16_t sequence,
                                  uint32_t timestamp, int red_distance) {
          if (auto self = weak_self.lock()) {
            self->OnReceiveCompleteAudio(data, size, channel_name, sequence,
                                         timestamp, red_distance);
          }
        });
    if (!context->transceiver) {
      LOG_ERROR("Audio stream receiver [{}:{}] create failed", channel_name,
                ssrc);
      return 0;
    }
  }

  return ssrc;
}

uint32_t IceTransportController::AddDataReceiveChannel(
    const std::string& channel_name, uint32_t ssrc, bool reliable) {
  std::unique_lock lock(stream_receivers_mutex_);
  auto it = stream_receivers_.find(channel_name);
  if (it != stream_receivers_.end() && it->second) {
    LOG_ERROR("Stream receiver [{}] already exists with ssrc [{}]",
              channel_name, ssrc);
    return ssrc;
  }
  auto& context = stream_receivers_[channel_name];
  if (!context) {
    context = std::make_shared<StreamContext>();
    context->name = channel_name;
    context->type = StreamType::kData;
    context->direction = StreamDirection::kReceive;
    context->ssrc = ssrc;
    context->reliable = reliable;
    ssrc_to_name_[ssrc] = channel_name;
  }

  if (!context->transceiver) {
    std::weak_ptr<IceTransportController> weak_self = weak_from_this();
    context->transceiver = std::make_shared<DataChannelReceive>(
        reliable && IsBulkDataChannel(channel_name) ? bulk_data_queue_ : data_queue_,
        channel_name, ssrc, ice_agent_, ice_io_statistics_,
        [this, weak_self, channel_name](const char* data, size_t size) {
          if (auto self = weak_self.lock()) {
            OnReceiveCompleteData(data, size, channel_name);
          }
        },
        reliable);
    if (!context->transceiver) {
      LOG_ERROR("Data stream receiver [{}:{}] create failed", channel_name,
                ssrc);
      return 0;
    }
  }

  return ssrc;
}

bool IceTransportController::CheckStreamContext(
    const std::string& channel_name,
    const std::shared_ptr<StreamContext>& context, StreamType expected) {
  if (!context) {
    LOG_ERROR("Stream context [{}] not found", channel_name);
    return false;
  }

  if (!context->transceiver) {
    LOG_ERROR("Stream transceiver [{}] not found", channel_name);
    return false;
  }

  if (context->type != expected) {
    LOG_ERROR("Stream [{}] has the wrong media type", channel_name);
    return false;
  }
  if (expected == StreamType::kAudio && !context->codec) {
    LOG_ERROR("Stream codec [{}] not found", channel_name);
    return false;
  }

  return true;
}

bool IceTransportController::IsStreamActive(const StreamContext& context,
                                           int64_t now_ms, bool include_capture) const {
  const bool video = context.type == StreamType::kVideo;
  if (video && video_send_paused_) return false;
  // A still desktop refreshes around once a second. Allow a missed tick
  // without removing its encoder and protection budgets between refreshes.
  const bool screen = video && media_config_.video_content_type ==
                                   MiniRtcVideoContentTypeScreenContent;
  const int64_t timeout_ms = screen ? 2500 : 100;
  const auto recent = [&](const std::optional<int64_t>& time) {
    return time && now_ms - *time < timeout_ms;
  };
  return recent(context.last_active_time) ||
         (video && include_capture && recent(context.last_capture_time));
}

int IceTransportController::SendVideo(const MiniRtcVideoFrame* video_frame,
                                      const std::string& channel_name) {
  if (!is_running_.load()) {
    return -1;
  }

  const MiniRtcNativeVideoFrame* native_frame =
      GetNativeVideoFrameInput(video_frame);
  size_t required_cpu_size = 0;
  const bool valid_cpu_frame =
      video_frame &&
      GetNv12FrameSize(video_frame->width, video_frame->height,
                       &required_cpu_size) &&
      video_frame->data && video_frame->size >= required_cpu_size;
  if (!native_frame && !valid_cpu_frame) {
    LOG_ERROR("Invalid video frame for stream [{}]", channel_name);
    return -1;
  }

  std::unique_lock lock(stream_senders_mutex_);
  auto it = stream_senders_.find(channel_name);
  if (it == stream_senders_.end() || !it->second) {
    if (!is_running_.load()) {
      return -1;
    }
    LOG_ERROR("Failed to find stream sender [{}]", channel_name);
    return -1;
  }
  auto& context = it->second;
  if (!CheckStreamContext(channel_name, context, StreamType::kVideo)) {
    return -1;
  }

  context->detail_refresh.reset();
  const auto capture_serial = ++context->capture_serial;
  if (video_send_paused_) return 0;
  const int64_t capture_ms = clock_->CurrentTimeMs();
  // Windows offers the final desktop change again after 67 ms. Ignore
  // both continuous high-rate motion and the one-second idle keepalive.
  const auto gap_ms = capture_ms - context->last_capture_time.value_or(capture_ms);
  const bool detail_candidate = gap_ms >= 45 && gap_ms <= 250 &&
      media_config_.UseDesktopRealtimeRateControl();
  context->last_capture_time = capture_ms;
  if (media_config_.UseDesktopQualityPriority())
    context->desktop_frame_budget.OnCapture(capture_ms);
  // Encoder minimum rates must not defeat an exhausted transport allocation.
  if (context->desired_target_bitrate && *context->desired_target_bitrate <= 0)
    return 0;

  // ICE can become usable before DTLS has installed the SRTP sessions. Do not
  // copy, encode or queue video while the pacer is unable to send it. Keep
  // pending key-frame requests intact for the first frame after readiness.
  if (!media_transport_ready_.load()) {
    context->video_send_diagnostics.EndAdmissionRun();
    return 0;
  }

  if (task_queue_encode_) {
    const auto& startup = context->startup;
    const int64_t now_ms = clock_->CurrentTimeMs();
    if (now_ms < startup.guard_until_ms) return 0;
    int admission_fps = context->admission_frame_rate.value_or(media_config_.max_frame_rate);
    if (startup.retry) {
      // Do not delay a receiver-requested startup retry at low cadence.
      admission_fps = std::min(media_config_.max_frame_rate, 30);
    } else if (now_ms < startup.settle_until_ms) {
      admission_fps = std::min(admission_fps, 8);
    }
    VideoSendDiagnostics::AdmissionSample sample{
        0, 0, context->fec_protection.media_bitrate_bps, admission_fps,
        context->affordable_delta_fps,
        video_network_estimate_ && video_network_estimate_->in_alr};
    const bool allow_idle_update = media_config_.UseDesktopQualityPriority() &&
        !startup.pending && now_ms >= startup.settle_until_ms &&
        !is_congested_.load() && cwnd_reduce_ratio_ <= 0.01;
    if (!video_frame_cadences_[channel_name].Accept(
            clock_->CurrentTimeUs(), admission_fps, allow_idle_update)) {
      context->video_send_diagnostics.OnSkipped(
          now_ms, VideoSendDiagnostics::SkipReason::kCadence, sample);
      return 0;
    }
    if (context->awaiting_keyframe &&
        now_ms < context->oversized_frame_retry_after_ms)
      return 0;
    context->capture_input_frame_total.fetch_add(1,
                                                 std::memory_order_relaxed);
    bool keyframe_pending = b_force_i_frame_.load() || context->awaiting_keyframe;
    {
      if (!keyframe_pending) {
        std::lock_guard<std::mutex> keyframe_lock(force_i_frame_streams_mutex_);
        keyframe_pending = force_i_frame_streams_.count(channel_name) != 0;
      }
      if (!context->desired_target_bitrate) {
        context->video_rate_control.SetRates(media_config_.init_bitrate,
                                            media_config_.min_bitrate, 0);
      }
      // Only live captures may resume a stalled AV1 desktop. Detail repeats
      // use the ordinary dropper in EncodeDesktopDetail.
      const bool allow_delta_recovery =
          video_codec_type_ == VideoCodecType::AV1 &&
          media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
          media_config_.video_degradation_preference ==
              MiniRtcVideoDegradationPreferenceBalanced &&
          resolution_adapter_ && !context->resolution_upgrade_network_blocked &&
          paced_sender_ && !is_congested_.load() && cwnd_reduce_ratio_ <= 0.01;
      if (context->video_rate_control.DropFrame(
              clock_->CurrentTimeUs(), admission_fps, keyframe_pending,
              allow_delta_recovery)) {
        context->video_send_diagnostics.OnSkipped(
            now_ms, VideoSendDiagnostics::SkipReason::kRate, sample);
        return 0;
      }
    }
    if (media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
        paced_sender_) {
      const auto backlog = paced_sender_->GetVideoBacklog();
      // Coalesce refreshes until the preceding IDR has left the pacer.
      if (backlog.keyframe_ssrc && backlog.keyframe_ssrc == context->ssrc.value_or(0) &&
          (keyframe_pending || now_ms < startup.recovery_until_ms)) return 0;
      const bool expected_queue_full =
          backlog.remaining >= TimeDelta::Millis(kDesktopFrameAdmissionQueueMs);
      const bool oldest_packet_expired =
          backlog.oldest >= TimeDelta::Millis(kDesktopPacerQueueLimitMs);
      sample.pacing_kbps = backlog.pacing_kbps;
      sample.media_debt_ms = backlog.media_debt_ms;
      context->video_send_diagnostics.OnAdmission(
          clock_->CurrentTimeMs(), expected_queue_full || oldest_packet_expired,
          backlog.remaining.ms(), backlog.oldest.ms(), sample);
      if (expected_queue_full || oldest_packet_expired) {
        // Remote desktop frames expire quickly. Stop admitting new frames
        // while the packet queue drains, and retain both sampled causes when
        // the queue's expected delay and oldest packet exceed their limits.
        context->RecordPacerRejection(expected_queue_full,
                                      oldest_packet_expired);
        return 0;
      }
    }

    // Bound copies to one waiting frame per stream. Simultaneous monitor
    // captures must each get a turn on the shared encoder queue.
    if (context->queued_frame) {
      context->encode_queue_dropped_frame_total.fetch_add(
          1, std::memory_order_relaxed);
      // Avoid copying during ordinary backpressure. After a stall keep
      // the most recent matching capture, never the picture in flight.
      const auto& queued = *context->queued_frame;
      if (!media_config_.UseDesktopRealtimeRateControl() ||
          capture_ms - queued.queued_ms < 100 ||
          queued.settings != context->video_settings_generation ||
          queued.frame.Width() != video_frame->width ||
          queued.frame.Height() != video_frame->height)
        return 0;
    }

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
    using StageClock = std::chrono::steady_clock;
    const bool sample_timings = get_logger()->should_log(spdlog::level::debug);
    const auto copy_start = sample_timings ? StageClock::now() : StageClock::time_point{};
#endif
    RawFrame raw_frame = native_frame
                             ? RawFrame(*native_frame)
                             : RawFrame(
                                   reinterpret_cast<const uint8_t*>(
                                       video_frame->data),
                                   video_frame->size, video_frame->width,
                                   video_frame->height);
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
    const auto copy_us = sample_timings
        ? std::chrono::duration_cast<std::chrono::microseconds>(StageClock::now() - copy_start).count()
        : 0;
#endif
    raw_frame.SetCapturedTimestamp(
        video_frame->captured_timestamp != 0
            ? static_cast<int64_t>(video_frame->captured_timestamp)
            : clock_->CurrentTimeUs());

    if (context->queued_frame) {
      context->queued_frame->frame = std::move(raw_frame);
      return 0;
    }

    // Recovery and bandwidth probes must use a size this peer can encode.
    const auto [source_width, source_height] = FitVideoResolution(
        raw_frame.Width(), raw_frame.Height(), video_resolution_width_,
        video_resolution_height_, context->encoder_limits);
    const bool source_changed = context->source_width <= 0 ||
        context->source_height <= 0 || context->source_width != source_width ||
        context->source_height != source_height;
    if (source_changed) {
      context->ResetStartup();
      context->source_width = source_width;
      context->source_height = source_height;
      context->encoder_floor = {};
      context->source_resolution_initialized_ms = clock_->CurrentTimeMs();
      context->last_static_detail_refresh_ms = -1;
      context->initial_resolution_recovery = true;
      context->native_resolution_probe_attempted = false;
      context->last_keyframe_resolution.reset();
      context->ResetPendingBandwidthMapping();
      context->ResetResolutionUpgradeProbe();
      context->ResetEncodedFrameRateTracking();
      context->ResetEncoderQualityTracking();
      context->ResetEncodeQueueDelayTracking();
      context->post_upgrade_protection_until_ms = 0;
    }

    // Consume a key-frame request only after this frame is known to be
    // accepted by the encode queue. Otherwise a busy queue would drop both
    // the captured frame and the one-shot FIR request.
    bool force_i_frame = false;
    auto trigger = KeyframeTrigger::kEncoder;
    if (b_force_i_frame_.exchange(false)) {
      force_i_frame = true;
      trigger = KeyframeTrigger::kStartup;
    }
    {
      std::lock_guard<std::mutex> lock(force_i_frame_streams_mutex_);
      auto it_force = force_i_frame_streams_.find(channel_name);
      if (it_force != force_i_frame_streams_.end()) {
        force_i_frame = true;
        trigger = it_force->second;
        force_i_frame_streams_.erase(it_force);
      }
    }

    if (media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
        (!startup.attempted || startup.pending || startup.pixel_limit ||
         startup.retry || force_i_frame)) {
      // Use the stream allocation even if the old picture caps the encoder.
      int64_t frame_bitrate = context->fec_protection.media_bitrate_bps;
      if (frame_bitrate <= 0)
        frame_bitrate = context->desired_target_bitrate.value_or(0);
      if (frame_bitrate <= 0) {
        // Before this stream's first allocation only the aggregate is known.
        int active_video = 0;
        for (const auto& [_, sender] : stream_senders_) {
          if (sender && sender->type == StreamType::kVideo &&
              IsStreamActive(*sender, now_ms)) ++active_video;
        }
        frame_bitrate = video_transport_bitrate_bps_.load() / std::max(1, active_video);
      }
      const bool startup_keyframe =
          PrepareStartupKeyframe(context, frame_bitrate, &force_i_frame);
      if (force_i_frame && trigger == KeyframeTrigger::kEncoder)
        trigger = KeyframeTrigger::kStartup;

      // Adapt a requested refresh before encoding. Dropping it afterwards
      // would invalidate every dependent delta.
      if (!startup_keyframe && force_i_frame && !context->awaiting_keyframe &&
          !context->resolution_upgrade_probe_active && AdaptsDesktopResolution(media_config_)) {
        int width = 0;
        int height = 0;
        const bool mapped = resolution_adapter_->GetResolution(
            static_cast<int>(frame_bitrate), source_width, source_height,
            &width, &height) == 0;
        context->ApplyEncoderFloor(width, height);
        if (mapped && width < context->target_width.value_or(source_width) &&
            height < context->target_height.value_or(source_height)) {
          ReduceKeyframeResolution(context, width, height);
        }
      }
    }

    std::weak_ptr<IceTransportController> weak_self = weak_from_this();
    std::weak_ptr<StreamContext> weak_context = context;
    std::shared_ptr<TaskQueueLockFree> encode_queue = task_queue_encode_;

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
    if (sample_timings) {
      context->encode_copy_timing.Add(clock_->CurrentTimeMs(), copy_us, kQueueDelayWindowMs);
    }
#endif
    const uint64_t settings_generation = context->video_settings_generation;
    // Clamp even the first frame and any stale adaptation target after a
    // display/viewport change. Scaling happens once, on the encode queue.
    const auto target_resolution =
        context->FittedTarget(resolution_adapter_->GetMaxPixelsForQuality());
    context->queued_frame.emplace(StreamContext::QueuedFrame{
        std::move(raw_frame), capture_ms, settings_generation});
    encode_queue->PostTask([weak_self, weak_context, encode_queue, channel_name,
                            capture_serial, capture_ms, detail_candidate,
                            force_i_frame, trigger, target_resolution, settings_generation,
                            source_changed, last_keyframe = context->last_keyframe_enqueue_us,
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
                            sample_timings, timing_generation = context->encode_timing_generation,
#endif
                            source_width = source_width, source_height = source_height]() mutable {
      auto self = weak_self.lock();
      auto context = weak_context.lock();
      if (!self || !context || !self->is_running_.load()) {
        return;
      }

      int64_t queue_delay_ms = encode_queue->CurrentTaskQueueDelayMs();
      RawFrame frame;
      {
        std::unique_lock lock(self->stream_senders_mutex_);
        if (context->retired || !context->queued_frame) return;
        frame = std::move(context->queued_frame->frame);
        context->queued_frame.reset();
        if (self->video_send_paused_ ||
            context->video_settings_generation != settings_generation) return;
        // The previous encode may have completed an IDR while this input
        // was waiting. Its enqueue also satisfies a FIR already consumed by
        // this input. New requests in force_i_frame_streams_ stay pending.
        if (context->last_keyframe_enqueue_us != last_keyframe) {
          if (!source_changed && context->startup.pixel_limit) return;
          // Admission ran before the previous encode published its IDR.
          // The pacer posts packets asynchronously, so its queue snapshot
          // may still be empty. Check the actual refresh cost before
          // encoding a stale input into the new reference chain.
          const auto bps = context->last_keyframe_allocation_bps;
          const auto bytes = context->video_rate_control.last_keyframe_bytes();
          if (!source_changed && !force_i_frame && self->paced_sender_ &&
              self->media_transport_ready_.load() && bps > 0 &&
              self->media_config_.video_content_type ==
                  MiniRtcVideoContentTypeScreenContent &&
              int64_t(bytes) * 8000 >= bps * kDesktopFrameAdmissionQueueMs)
            return;
          force_i_frame = false;
          trigger = KeyframeTrigger::kEncoder;
        }
        // Don't carry a single driver pause into the next second's p95.
        // Repeated stalls must still feed normal resolution adaptation.
        if (queue_delay_ms >= 500 && self->media_config_.UseDesktopRealtimeRateControl()) {
          const auto now = self->clock_->CurrentTimeMs();
          if (!context->encode_backlog_since_ms && !context->high_encode_queue_drop_since_ms &&
              (!context->last_encode_stall_ms || now - *context->last_encode_stall_ms > 5000)) {
            LOG_WARN("Desktop encode queue recovered after {} ms, channel={}",
                     queue_delay_ms, channel_name);
            context->ResetEncodeQueueDelayTracking();
            context->ResetEncodedFrameRateTracking();
            queue_delay_ms = 0;
          }
          context->last_encode_stall_ms = now;
        }
      }
      // The transport may have become unavailable after frame admission.
      // Restore the request consumed above so the next frame can resync.
      auto restore_refresh = [&] {
        self->RequestRefresh(channel_name, RetryTrigger(trigger));
      };
      if (!self->media_transport_ready_.load()) {
        restore_refresh();
        return;
      }

      if (!context->codec && !self->CreateVideoCodec(
              context, target_resolution.first, target_resolution.second)) {
        if (force_i_frame) restore_refresh();
        return;
      }
      // The first admitted frame predates codec creation. A runtime backend
      // change can also give an already queued frame different size limits.
      const auto [target_width, target_height] = context->codec->PrepareEncodeResolutionForFrame(
          frame, target_resolution.first, target_resolution.second);
      const auto encoder_limits = context->codec->GetEncoderResolutionLimits();
      if (target_width <= 0 || target_height <= 0) {
        // Some HEVC devices reject small pictures after tearing down their
        // old session. Without output, ordinary adaptation can never recover.
        if (self->video_codec_type_ == VideoCodecType::H265 &&
            !context->codec->HasPersistentHevcTimeout()) {
          std::unique_lock lock(self->stream_senders_mutex_);
          // Compare fitted sizes. A 374x210 budget target on a 16:9 source
          // requests 372x210 after rounding both NV12 axes to even pixels.
          if (context->video_settings_generation == settings_generation &&
              context->source_width == source_width &&
              context->source_height == source_height &&
              (AdaptsDesktopResolution(self->media_config_) || context->startup.pending) &&
              context->FittedTarget(self->resolution_adapter_->GetMaxPixelsForQuality()) ==
                  target_resolution) {
            const auto previous = context->last_keyframe_resolution.value_or(
                std::make_pair(source_width, source_height));
            const auto retry = HevcDownscaleRetry(target_resolution, previous, encoder_limits);
            if (retry.first && retry.first <= source_width && retry.second <= source_height) {
              context->encoder_floor = retry;
              if (AdaptsDesktopResolution(self->media_config_))
                std::tie(context->target_width, context->target_height) = retry;
              context->awaiting_keyframe = true;
              context->ClearResolutionUpgradeProbe();
              context->applied_target_bitrate.reset();
              force_i_frame = true;
              LOG_WARN("HEVC downscale rejected: stream={} requested={}x{} retry={}x{}",
                       channel_name, target_resolution.first, target_resolution.second,
                       retry.first, retry.second);
            }
          }
        }
        if (force_i_frame) restore_refresh();
        return;
      }
      bool needs_scaling =
          target_width > 0 && target_height > 0 &&
          (target_width < frame.Width() || target_height < frame.Height());
      if (needs_scaling && frame.NativeFrame() &&
          context->codec->SupportsNativeFrameInput(frame.NativeFrame()->type) &&
          context->codec->TryScaleNativeFrame(frame, target_width, target_height)) {
        needs_scaling = false;
      }
      if (const auto* native_frame = frame.NativeFrame();
          native_frame &&
          (needs_scaling ||
           !context->codec->SupportsNativeFrameInput(native_frame->type))) {
        if (!frame.MaterializeNativeFrame()) {
          if (force_i_frame) restore_refresh();
          LOG_ERROR("Failed to materialize native video frame for stream [{}]",
                    channel_name);
          return;
        }
      }
      if (needs_scaling) {
        RawFrame scaled_frame(static_cast<size_t>(target_width) *
                                  target_height * 3 / 2);
        scaled_frame.SetCapturedTimestamp(frame.CapturedTimestamp());
        if (self->resolution_adapter_->ResolutionDowngrade(
                frame, target_width, target_height, scaled_frame) != 0) {
          if (force_i_frame) restore_refresh();
          LOG_ERROR("Failed to scale video frame from [{}x{}] to [{}x{}]",
                    frame.Width(), frame.Height(), target_width,
                    target_height);
          return;
        }
        frame = std::move(scaled_frame);
      }
      if (force_i_frame) {
        if (context->codec->ForceIdr() != 0) {
          // Keep the request pending so a transient encoder failure cannot
          // turn a recoverable loss into a long wait for the periodic IDR.
          restore_refresh();
          trigger = KeyframeTrigger::kEncoder;
          LOG_ERROR("Failed to force I frame for stream [{}]", channel_name);
        } else {
          LOG_DEBUG("Force I frame for stream [{}]", channel_name);
        }
      }
      std::optional<int> input_frame_rate;
      const bool use_admission_rate = context->codec->PrefersAdmissionFrameRate();
      {
        std::unique_lock lock(self->stream_senders_mutex_);
        if (self->video_send_paused_ ||
            context->video_settings_generation != settings_generation) return;
        const int64_t input_time_ms = self->clock_->CurrentTimeMs();
        context->encoder_limits = encoder_limits;
        // Retain the already scaled input, never a separate full-size copy.
        // Only matching delta output below can authorize a repeat.
        if (detail_candidate && capture_serial == context->capture_serial &&
            self->media_transport_ready_.load() && input_time_ms < capture_ms + 100 &&
            !source_changed && !force_i_frame && !context->awaiting_keyframe &&
            !context->startup.pending && !context->resolution_upgrade_probe_active &&
            context->codec->SupportsDetailRepeat()) {
          context->detail_refresh.emplace(StreamContext::DetailRefresh{
              frame, capture_ms + 100, 2});
        }
        context->video_rate_control.OnEncoderInput(input_time_ms);
        if (self->media_config_.UseDesktopQualityPriority() && !context->startup.pixel_limit)
          frame.SetDesktopMaxQp(context->desktop_frame_budget.MaxQp());
        // Publish a new budget ceiling before its first encode, including an
        // IDR. Waiting for a measured cadence leaves rate control at the old FPS.
        input_frame_rate = context->encoder_input_cadence.Observe(
            input_time_ms, self->media_config_.max_frame_rate,
            context->admission_frame_rate);
        // A 1 fps idle measurement gives VideoToolbox a full second of bits
        // per picture when motion resumes. The resulting drops can keep the
        // measured rate low even as capture returns to full speed.
        if (input_frame_rate && use_admission_rate) {
          input_frame_rate = context->admission_frame_rate.value_or(
              self->media_config_.max_frame_rate);
        }
      }
      // Already on the encode queue. Feed cadence even when bitrate stayed
      // unchanged, without posting rate tasks that compete with frame work.
      if (input_frame_rate &&
          context->codec->SupportsInputFrameRateUpdates() &&
          context->codec->SetInputFrameRate(*input_frame_rate) == 0) {
        std::unique_lock lock(self->stream_senders_mutex_);
        context->applied_input_frame_rate = *input_frame_rate;
      }
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
      const auto encode_start = sample_timings ? StageClock::now() : StageClock::time_point{};
#endif
      const int64_t input_us = frame.CapturedTimestamp();
      [[maybe_unused]] const int encode_result = context->codec->Encode(
          std::move(frame),
          [weak_self, weak_context, channel_name, queue_delay_ms,
           settings_generation, trigger, input_us, is_first_callback = true](
              const EncodedFrame& encoded_frame) mutable -> int {
            auto self = weak_self.lock();
            auto context = weak_context.lock();
            if (!self || !context || !self->is_running_.load()) {
              return -1;
            }

            {
              std::shared_lock lock(self->stream_senders_mutex_);
              if (context->video_settings_generation != settings_generation)
                return 0;
            }
            const bool measure_encode_delay = is_first_callback;
            is_first_callback = false;
            return self->OnVideoEncoded(
                channel_name, context, static_cast<int>(queue_delay_ms),
                measure_encode_delay, encoded_frame, settings_generation,
                encoded_frame.CapturedTimestamp() == input_us
                    ? trigger : KeyframeTrigger::kEncoder);
          });
      if (encode_result < 0 && force_i_frame) restore_refresh();
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
      if (!sample_timings) return;
      // Attribute the synchronous encode cost. The health log is emitted from
      // inside the Encode() callback above, so it reports the previous frame's
      // stages; over a one-second window that difference is irrelevant.
      const auto encode_us = std::chrono::duration_cast<std::chrono::microseconds>(
          StageClock::now() - encode_start).count();
      const int64_t encode_finished_ms = self->clock_->CurrentTimeMs();
      int64_t upload_us = 0;
      int64_t submit_us = 0;
      const bool has_stages = encode_result == 0 &&
          context->codec->GetLastEncodeStageTimingUs(&upload_us, &submit_us);
      std::unique_lock lock(self->stream_senders_mutex_);
      if (context->video_settings_generation != settings_generation ||
          context->encode_timing_generation != timing_generation) return;
      context->encode_sync_timing.Add(encode_finished_ms, encode_us,
                                      kQueueDelayWindowMs);
      if (has_stages) {
        context->encoder_upload_timing.Add(encode_finished_ms, upload_us,
                                           kQueueDelayWindowMs);
        context->encoder_submit_timing.Add(encode_finished_ms, submit_us,
                                           kQueueDelayWindowMs);
      }
#endif
    });
  }

  return 0;
}

void IceTransportController::MaybeRefreshDesktopDetail() {
  // Share the 25 ms congestion-control tick. Never block it behind capture.
  std::unique_lock lock(stream_senders_mutex_, std::try_to_lock);
  if (!lock.owns_lock() || !task_queue_encode_ || !paced_sender_) return;
  const auto now = clock_->CurrentTimeMs();
  for (const auto& [name, context] : stream_senders_) {
    if (!context || !context->detail_refresh) continue;
    auto& detail = *context->detail_refresh;
    if (now < detail.due_ms) continue;
    if (now - detail.due_ms >= 75) {
      context->detail_refresh.reset();
      continue;
    }
    if (detail.queued || !detail.bytes) continue;
    detail.queued = true;
    // Keep the surface in the stream, so a new capture can release it
    // immediately even when another display is blocking the encode queue.
    task_queue_encode_->PostTask(
        [weak_self = weak_from_this(), weak_context = std::weak_ptr(context),
         channel = name, serial = context->capture_serial] {
          auto self = weak_self.lock();
          auto stream = weak_context.lock();
          if (self && stream && self->is_running_.load())
            self->EncodeDesktopDetail(channel, stream, serial);
        });
  }
}

void IceTransportController::EncodeDesktopDetail(
    const std::string& name, const std::shared_ptr<StreamContext>& context,
    uint64_t capture_serial) {
  std::unique_lock lock(stream_senders_mutex_);
  if (capture_serial != context->capture_serial || !context->detail_refresh) return;
  auto detail = std::move(*context->detail_refresh);
  context->detail_refresh.reset();
  const auto it = stream_senders_.find(name);
  const int64_t now_us = clock_->CurrentTimeUs();
  const int64_t now_ms = now_us / 1000;
  if (it == stream_senders_.end() || it->second != context || !context->codec ||
      !context->codec->SupportsDetailRepeat() || context->queued_frame ||
      video_send_paused_ || !media_transport_ready_.load() ||
      now_ms - detail.due_ms >= 75 || task_queue_encode_->CurrentTaskQueueDelayMs() > 50)
    return;
  if (context->startup.pending || context->awaiting_keyframe ||
      context->resolution_upgrade_probe_active || b_force_i_frame_.load()) return;
  {
    std::lock_guard<std::mutex> keyframe_lock(force_i_frame_streams_mutex_);
    if (force_i_frame_streams_.count(name)) return;
  }
  if (is_congested_.load() || cwnd_reduce_ratio_ > 0.01 || !video_network_estimate_ ||
      video_network_estimate_->loss_rate_ratio > VideoAdaptationPolicy::kStaticContentMaxLossRate ||
      video_network_estimate_->round_trip_time >
          TimeDelta::Millis(VideoAdaptationPolicy::kStaticContentMaxRttMs)) return;
  const auto backlog = paced_sender_->GetVideoBacklog();
  if (backlog.keyframe_ssrc ||
      std::max(backlog.remaining, backlog.oldest) > TimeDelta::Millis(10)) return;
  const auto [width, height] =
      context->FittedTarget(resolution_adapter_->GetMaxPixelsForQuality());
  if (width != int(detail.frame.Width()) || height != int(detail.frame.Height())) return;

  // Reserve at most one estimated 15 fps delta per attempt. Without a
  // whole-frame QP, allow only one attempt and ignore tiny keepalives.
  const int budget = context->desired_target_bitrate.value_or(0);
  const int fps = context->admission_frame_rate.value_or(media_config_.max_frame_rate);
  if (fps < 10 || budget <= 0 || !detail.bytes ||
      detail.bytes > static_cast<size_t>(budget / (8 * 15)) ||
      context->video_rate_control.encoded_bitrate_bps(now_ms) +
          int64_t(detail.bytes) * 8 > budget) return;
  if (detail.quality.HasQp()) {
    if (detail.quality.NormalizedQp() <=
        DetailQpThreshold(video_codec_type_, detail.quality.is_average_qp))
      return;
  } else if (budget >= resolution_adapter_->MaxMediaBitrate(width, height) / 2 ||
             detail.bytes < static_cast<size_t>(budget / (8 * 120))) {
    return;
  }
  // Charge the normal dropper and pacer, but do not consume a capture
  // cadence slot or use the synthetic input to estimate capture FPS.
  if (context->video_rate_control.DropFrame(now_us, fps, false)) return;
  context->video_rate_control.OnEncoderInput(now_ms);
  detail.frame.SetDetailRepeat(true);
  detail.frame.SetCapturedTimestamp(now_us);
  if (detail.remaining > 1)
    context->detail_refresh.emplace(StreamContext::DetailRefresh{
        detail.frame, now_ms + 100, detail.remaining - 1});
  const auto generation = context->video_settings_generation;
  auto codec = context->codec;
  lock.unlock();
  codec->Encode(detail.frame,
      [weak_self = weak_from_this(), weak_context = std::weak_ptr(context),
       name, generation, now_us](const EncodedFrame& encoded) {
        auto self = weak_self.lock();
        auto stream = weak_context.lock();
        if (!self || !stream) return -1;
        return self->OnVideoEncoded(
            name, stream, 0, false, encoded, generation,
            encoded.CapturedTimestamp() == now_us ? KeyframeTrigger::kDetail
                                                  : KeyframeTrigger::kEncoder);
      });
}

void IceTransportController::HoldStartupProbes(int64_t duration_ms) {
  if (!paced_sender_ || !task_queue_cc_) return;
  const auto until = webrtc_clock_->CurrentTime() + TimeDelta::Millis(duration_ms);
  paced_sender_->PauseProbingUntil(until);
  task_queue_cc_->PostTask([this, until] {
    if (controller_) controller_->HoldProbesUntil(until);
  });
}

bool IceTransportController::PrepareStartupKeyframe(
    const std::shared_ptr<StreamContext>& context, int64_t frame_bitrate,
    bool* force_keyframe) {
  // Called under the sender lock, after admission. A stream gets one cold
  // start even when the source or the user's quality preference changes.
  auto& startup = context->startup;
  const int64_t now_ms = clock_->CurrentTimeMs();
  const bool adaptive = AdaptsDesktopResolution(media_config_);
  const bool first = !startup.attempted;
  const bool retry = startup.retry;
  if (first || retry) {
    const auto limit = DesktopStartup::InitialPixelLimit(
        relay_path_state_.load() == 1, frame_bitrate, startup_rtt_ms_.load());
    startup.attempted = true;
    if (retry)
      startup.StepDown(limit);
    else
      startup.pixel_limit = limit;
  } else if (!startup.pending && startup.pixel_limit &&
             now_ms >= startup.settle_until_ms) {
    // Fixed resolution uses only a temporary cap. Reconfigure the encoder
    // on the next accepted capture, after the bootstrap IDR has drained.
    const int quality = resolution_adapter_->GetMaxPixelsForQuality();
    const auto previous = context->FittedTarget(quality);
    startup.pixel_limit = 0;
    if (previous != context->FittedTarget(quality)) *force_keyframe = true;
  }

  if ((first || retry) && startup.pixel_limit) {
    if (adaptive) {
      std::tie(context->target_width, context->target_height) =
          context->FittedTarget(resolution_adapter_->GetMaxPixelsForQuality());
    }
    // Cover encoder setup as well when pre-video padding is enabled.
    HoldStartupProbes(DesktopStartup::kProbeGuardMs);
    startup.pending = true;
  } else if (first && media_config_.video_degradation_preference ==
                          MiniRtcVideoDegradationPreferenceBalanced &&
             !context->resolution_upgrade_network_blocked) {
    int width = 0, height = 0;
    if (resolution_adapter_->GetStartupResolution(context->source_width,
                                                  context->source_height,
                                                  &width, &height) == 0) {
      // Preserve a working HEVC encoder on a live switch.
      if (!resolution_adapter_->IsHighDetailBalancedHevc() ||
          !context->video_settings_generation ||
          !IsStreamActive(*context, now_ms, /*include_capture=*/false) ||
          !context->target_width || !context->target_height) {
        context->target_width = width;
        context->target_height = height;
      }
      startup.pending = true;
    }
  }
  if (!startup.pending) return false;
  if (first || retry) {
    startup.started_ms = now_ms;
    context->awaiting_keyframe = true;
    *force_keyframe = true;
  }
  if (context->StartupExpired(now_ms)) {
    context->ResetStartup();
    *force_keyframe = true;
    return false;
  }
  return true;
}

void IceTransportController::ReduceKeyframeResolution(
    const std::shared_ptr<StreamContext>& context, int retry_width,
    int retry_height) {
  // The caller holds stream_senders_mutex_. Keep the original backoff
  // when several reductions are needed to recover the same stream.
  const int64_t now_ms = clock_->CurrentTimeMs();
  const bool probing = context->resolution_upgrade_probe_active;
  const int failed_width =
      context->target_width.value_or(context->source_width);
  const int failed_height =
      context->target_height.value_or(context->source_height);
  context->target_width = std::min(retry_width, failed_width);
  context->target_height = std::min(retry_height, failed_height);
  if (probing) {
    context->target_width = std::min(
        *context->target_width, context->resolution_upgrade_probe_base_width);
    context->target_height = std::min(
        *context->target_height, context->resolution_upgrade_probe_base_height);
  }
  if (probing || (!context->awaiting_keyframe && context->mapped_target_width)) {
    context->BackoffResolutionUpgrade(now_ms);
  } else {
    context->ClearResolutionUpgradeProbe();
  }
  context->last_resolution_change_ms = now_ms;
  context->ResetEncodedFrameRateTracking();
  context->ResetEncoderQualityTracking();
  context->ResetEncodeQueueDelayTracking();
  context->post_upgrade_protection_until_ms = 0;
  context->awaiting_keyframe = true;
}

void IceTransportController::MaybeDegradeResolutionOnEncodeTime(
    const std::string& channel_name, int queue_delay_ms,
    const EncodedFrame& encoded_frame, uint64_t settings_generation) {
  std::unique_lock lock(stream_senders_mutex_);
  if (!is_running_.load()) return;
  auto it = stream_senders_.find(channel_name);
  if (it == stream_senders_.end() || !it->second) return;
  std::shared_ptr<StreamContext> context = it->second;
  if (context->video_settings_generation != settings_generation) return;
  const int admission_fps = context->admission_frame_rate.value_or(media_config_.max_frame_rate);
  const bool maintain_frame_rate =
      media_config_.video_degradation_preference ==
      MiniRtcVideoDegradationPreferenceMaintainFrameRate;
  const bool maintain_resolution =
      media_config_.video_degradation_preference ==
      MiniRtcVideoDegradationPreferenceMaintainResolution;
  const bool balanced = media_config_.video_degradation_preference ==
                        MiniRtcVideoDegradationPreferenceBalanced;
  const int minimum_frame_rate = VideoAdaptationPolicy::MinimumFrameRate(
      admission_fps, balanced);
  const int minimum_upgrade_frame_rate =
      VideoAdaptationPolicy::UpgradeFrameRate(admission_fps,
                                              balanced);
  // Balanced output may intentionally coalesce 60 fps input into 30 fps.
  // Judge queue pressure against that output budget, while retaining the
  // separate absolute critical-delay limit below.
  const int frame_budget_ms =
      std::max(1, 1000 / std::max(1, balanced ? minimum_upgrade_frame_rate
                                              : admission_fps));
  const int delay_threshold_ms =
      maintain_frame_rate
          ? std::max(2, frame_budget_ms / 3)
          : (balanced ? std::max(4, frame_budget_ms / 2) : 8);
  const bool balanced_screen_content =
      balanced &&
      media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent;
  constexpr int kCriticalFrameRate = 20;
  constexpr int kUpgradeProbeInputWaitMs = 5000;
  constexpr int kQueueBacklogSustainMs = 500;
  constexpr int kCriticalQueueBacklogSustainMs = 250;
  constexpr int kCriticalQueueDelayMs = 100;
  constexpr float kMaxNormalizedQpForUpgrade = 0.60f;
  constexpr float kQpEwmaAlpha = 0.10f;
  const int downgrade_cooldown_ms =
      maintain_frame_rate ? 750 : (balanced ? 1500 : 3000);

  const int64_t now_ms = clock_->CurrentTimeMs();
  const bool initial_fast_recovery =
      balanced_screen_content && context->initial_resolution_recovery &&
      now_ms - context->source_resolution_initialized_ms <= 30000;
  // Native output skips scaling. Give it one direct trial even if bandwidth
  // confirmation arrives after the initial fast window or a smaller trial
  // failed. Check the current media allocation before starting the trial.
  bool late_native_recovery = false;
  if (balanced_screen_content && !initial_fast_recovery &&
      !context->native_resolution_probe_attempted && resolution_adapter_ &&
      context->source_width > 0 && context->source_height > 0 &&
      context->mapped_target_width.value_or(0) >= context->source_width &&
      context->mapped_target_height.value_or(0) >= context->source_height &&
      (context->target_width != context->source_width ||
       context->target_height != context->source_height)) {
    const int admission_bitrate = static_cast<int>(context->fec_protection.media_bitrate_bps);
    int width = 0, height = 0;
    late_native_recovery = resolution_adapter_->GetResolution(
                               admission_bitrate, context->source_width,
                               context->source_height, &width, &height) == 0 &&
                           width == context->source_width &&
                           height == context->source_height;
  }
  const bool fast_recovery = initial_fast_recovery || late_native_recovery ||
                             context->resolution_upgrade_probe_fast;
  const int kFrameRateWindowMs = fast_recovery ? 500 : 1000;
  const int kFrameRateHealthyDurationMs = fast_recovery ? 500 : 2000;
  const int kUpgradeProbeMinDurationMs =
      context->resolution_upgrade_probe_fast ? 1000 : 2000;
  // A completed trial already observes output at the new size.
  const int kPostUpgradeProtectionMs =
      fast_recovery ? 200 : (balanced_screen_content ? 1000 : 2000);
  const int upgrade_cooldown_ms =
      fast_recovery ? 200 : (balanced_screen_content ? 1000 : 3000);
  context->last_encoder_quality_stats = encoded_frame.QualityStats();
  // HEVC thresholds use whole-picture averages. Quick Sync's sample QP
  // tracks coded residuals and can stay high on an otherwise cheap desktop.
  // Keep it in frame diagnostics without throttling admission or resizes.
  const bool hevc = video_codec_type_ == VideoCodecType::H265;
  const bool usable_qp = context->last_encoder_quality_stats.HasQp() &&
                         (!hevc || context->last_encoder_quality_stats.is_average_qp);
  if (usable_qp) {
    const float normalized_qp = std::clamp(
        context->last_encoder_quality_stats.NormalizedQp(), 0.0f, 1.0f);
    context->normalized_qp_ewma =
        context->normalized_qp_ewma < 0.0f
            ? normalized_qp
            : context->normalized_qp_ewma * (1.0f - kQpEwmaAlpha) +
                  normalized_qp * kQpEwmaAlpha;
  } else if (hevc) {
    // A capture-adapter switch can replace an encoder between two frames.
    context->normalized_qp_ewma = -1.0f;
  }

  const uint64_t capture_input_total =
      context->capture_input_frame_total.load(std::memory_order_acquire);
  const uint64_t pacer_rejected_total =
      context->pacer_rejected_frame_total.load(std::memory_order_acquire);
  const uint64_t encode_queue_dropped_total =
      context->encode_queue_dropped_frame_total.load(
          std::memory_order_acquire);
  if (context->frame_admission_window_started_ms == 0) {
    context->frame_admission_window_started_ms = now_ms;
    context->frame_admission_window_capture_start = capture_input_total;
    context->frame_admission_window_pacer_rejected_start =
        pacer_rejected_total;
    context->frame_admission_window_encode_queue_dropped_start =
        encode_queue_dropped_total;
  } else {
    const int64_t admission_window_ms =
        now_ms - context->frame_admission_window_started_ms;
    if (admission_window_ms >=
        VideoAdaptationPolicy::kFrameHealthWindowMs) {
      context->frame_admission_capture_samples =
          capture_input_total - context->frame_admission_window_capture_start;
      context->frame_admission_pacer_rejected_samples =
          pacer_rejected_total -
          context->frame_admission_window_pacer_rejected_start;
      context->frame_admission_encode_queue_dropped_samples =
          encode_queue_dropped_total -
          context->frame_admission_window_encode_queue_dropped_start;
      context->measured_capture_input_frame_rate =
          VideoAdaptationPolicy::FrameRateForWindow(
              context->frame_admission_capture_samples, admission_window_ms);
      context->measured_pacer_rejection_percent =
          context->frame_admission_capture_samples > 0
              ? static_cast<int>(
                    (context->frame_admission_pacer_rejected_samples * 100 +
                     context->frame_admission_capture_samples / 2) /
                    context->frame_admission_capture_samples)
              : 0;
      context->measured_encode_queue_drop_percent =
          context->frame_admission_capture_samples > 0
              ? static_cast<int>(
                    (context->frame_admission_encode_queue_dropped_samples *
                         100 +
                     context->frame_admission_capture_samples / 2) /
                    context->frame_admission_capture_samples)
              : 0;
      context->frame_admission_metrics_ready = true;
      context->frame_admission_window_started_ms = now_ms;
      context->frame_admission_window_capture_start = capture_input_total;
      context->frame_admission_window_pacer_rejected_start =
          pacer_rejected_total;
      context->frame_admission_window_encode_queue_dropped_start =
          encode_queue_dropped_total;
    }
  }

  auto update_since = [now_ms](bool condition, int64_t& since_ms) {
    if (!condition) {
      since_ms = 0;
    } else if (since_ms == 0) {
      since_ms = now_ms;
    }
  };
  bool encoded_frame_rate_window_updated = false;
  if (context->encoded_frame_rate_window_started_ms == 0) {
    context->encoded_frame_rate_window_started_ms = now_ms;
    context->encoded_frame_rate_window_capture_start = capture_input_total;
    // This frame is the interval boundary; count subsequent arrivals only.
    context->encoded_frame_rate_window_frame_count = 0;
  } else {
    ++context->encoded_frame_rate_window_frame_count;
    const int64_t frame_rate_window_ms =
        now_ms - context->encoded_frame_rate_window_started_ms;
    if (frame_rate_window_ms >= kFrameRateWindowMs) {
      context->measured_encoded_frame_rate =
          VideoAdaptationPolicy::FrameRateForWindow(
              context->encoded_frame_rate_window_frame_count, frame_rate_window_ms);
      context->encoded_frame_rate_ready = true;
      if (context->encoded_frame_rate_valid_window_count <
          context->encoded_frame_rate_windows.size()) {
        context->encoded_frame_rate_windows
            [context->encoded_frame_rate_valid_window_count++] =
                context->measured_encoded_frame_rate;
      } else {
        for (size_t i = 1; i < context->encoded_frame_rate_windows.size();
             ++i) {
          context->encoded_frame_rate_windows[i - 1] =
              context->encoded_frame_rate_windows[i];
        }
        context->encoded_frame_rate_windows.back() =
            context->measured_encoded_frame_rate;
      }
      encoded_frame_rate_window_updated = true;
      const int required_fps = VideoAdaptationPolicy::RequiredUpgradeFrameRate(
          minimum_upgrade_frame_rate, balanced_screen_content,
          capture_input_total - context->encoded_frame_rate_window_capture_start,
          frame_rate_window_ms);
      update_since(context->measured_encoded_frame_rate >= minimum_upgrade_frame_rate,
                   context->encoded_frame_rate_healthy_since_ms);
      update_since(context->measured_encoded_frame_rate >= required_fps,
                   context->upgrade_frame_rate_healthy_since_ms);
      context->encoded_frame_rate_window_started_ms = now_ms;
      context->encoded_frame_rate_window_capture_start = capture_input_total;
      context->encoded_frame_rate_window_frame_count = 0;
    }
  }

  const bool encoded_frame_rate_below_minimum =
      context->encoded_frame_rate_ready &&
      context->measured_encoded_frame_rate < minimum_frame_rate;
  const bool encoded_frame_rate_persistently_low =
      VideoAdaptationPolicy::IsEncodedFrameRatePersistentlyLow(
          admission_fps, context->encoded_frame_rate_windows,
          context->encoded_frame_rate_valid_window_count, balanced);
  const auto frame_health = VideoAdaptationPolicy::EvaluateFrameHealth(
      admission_fps, encoded_frame_rate_persistently_low,
      context->frame_admission_metrics_ready,
      context->measured_capture_input_frame_rate,
      context->frame_admission_capture_samples,
      context->frame_admission_pacer_rejected_samples,
      context->frame_admission_encode_queue_dropped_samples, balanced);
  const bool capture_limited = VideoAdaptationPolicy::IsCaptureLimited(
      admission_fps, context->frame_admission_metrics_ready,
      context->measured_capture_input_frame_rate,
      context->measured_encoded_frame_rate, balanced);
  const bool startup_critical_encode_backlog_candidate =
      queue_delay_ms >= kCriticalQueueDelayMs &&
      (!context->encoded_frame_rate_ready ||
       context->measured_encoded_frame_rate < kCriticalFrameRate);
  if (startup_critical_encode_backlog_candidate) {
    ++context->encode_exceed_count;
  } else {
    context->encode_exceed_count = 0;
  }
  if (context->encode_queue_delay_tracking_started_ms == 0) {
    context->encode_queue_delay_tracking_started_ms = now_ms;
  }
  context->encode_queue_delay_samples.emplace_back(now_ms, queue_delay_ms);
  while (!context->encode_queue_delay_samples.empty() &&
         context->encode_queue_delay_samples.front().first <
             now_ms - kQueueDelayWindowMs) {
    context->encode_queue_delay_samples.pop_front();
  }

  int64_t queue_delay_sum_ms = 0;
  int late_frames = 0;
  int64_t first_late_ms = 0, last_late_ms = 0;
  std::vector<int> queue_delay_values;
  queue_delay_values.reserve(context->encode_queue_delay_samples.size());
  for (const auto& [sample_ms, delay_ms] : context->encode_queue_delay_samples) {
    if (delay_ms >= delay_threshold_ms) {
      if (++late_frames == 1) first_late_ms = sample_ms;
      last_late_ms = sample_ms;
    }
    queue_delay_sum_ms += delay_ms;
    queue_delay_values.push_back(delay_ms);
  }
  if (!queue_delay_values.empty()) {
    context->average_encode_queue_delay_ms = static_cast<int>(
        (queue_delay_sum_ms + queue_delay_values.size() / 2) /
        queue_delay_values.size());
    const size_t p95_index =
        (queue_delay_values.size() * 95 + 99) / 100 - 1;
    std::nth_element(queue_delay_values.begin(),
                     queue_delay_values.begin() + p95_index,
                     queue_delay_values.end());
    context->p95_encode_queue_delay_ms = queue_delay_values[p95_index];
  }
  context->encode_queue_delay_window_ready =
      now_ms - context->encode_queue_delay_tracking_started_ms >=
      kQueueDelayWindowMs;

  const bool normal_queue_pressure =
      context->encode_queue_delay_window_ready &&
      encoded_frame_rate_below_minimum &&
      context->average_encode_queue_delay_ms >= delay_threshold_ms;
  const bool severe_queue_pressure =
      context->encode_queue_delay_window_ready &&
      context->p95_encode_queue_delay_ms >= frame_budget_ms * 2;
  const bool critical_queue_pressure =
      context->encode_queue_delay_window_ready &&
      context->p95_encode_queue_delay_ms >= kCriticalQueueDelayMs;

  update_since(normal_queue_pressure || severe_queue_pressure,
               context->encode_backlog_since_ms);
  update_since(severe_queue_pressure, context->severe_encode_backlog_since_ms);
  update_since(critical_queue_pressure, context->critical_encode_backlog_since_ms);
  update_since(frame_health.capture_frame_rate_low,
               context->low_capture_frame_rate_since_ms);
  update_since(frame_health.pacer_rejection_high,
               context->high_pacer_rejection_since_ms);
  update_since(frame_health.encode_queue_drop_high,
               context->high_encode_queue_drop_since_ms);

  // At 10 fps a single delay can dominate the p95 for a whole second.
  // When encoding keeps up with a quiet desktop, require late frames
  // spanning the pressure interval before reducing resolution.
  const bool keeping_up =
      balanced_screen_content && context->encoded_frame_rate_ready &&
      context->measured_capture_input_frame_rate > 0 &&
      context->measured_capture_input_frame_rate < minimum_upgrade_frame_rate &&
      context->measured_encoded_frame_rate >=
          context->measured_capture_input_frame_rate &&
      !frame_health.encode_queue_drop_high;
  const auto repeated_delay = [&](int duration_ms) {
    return !keeping_up ||
           (late_frames >= 3 && last_late_ms - first_late_ms >= duration_ms);
  };
  const bool sustained_encode_backlog =
      repeated_delay(kQueueBacklogSustainMs) &&
      context->encode_backlog_since_ms > 0 &&
      now_ms - context->encode_backlog_since_ms >= kQueueBacklogSustainMs;
  const bool sustained_severe_encode_backlog =
      repeated_delay(kQueueBacklogSustainMs) &&
      context->severe_encode_backlog_since_ms > 0 &&
      now_ms - context->severe_encode_backlog_since_ms >=
          kQueueBacklogSustainMs;
  const bool sustained_critical_encode_backlog =
      repeated_delay(kCriticalQueueBacklogSustainMs) &&
      context->critical_encode_backlog_since_ms > 0 &&
      now_ms - context->critical_encode_backlog_since_ms >=
          kCriticalQueueBacklogSustainMs;
  const bool startup_critical_encode_backlog =
      context->encode_exceed_count >= 3;
  const bool sustained_low_encoded_frame_rate =
      frame_health.encoded_frame_rate_low;
  const bool sustained_low_capture_frame_rate =
      VideoAdaptationPolicy::IsFrameHealthPressureSustained(
          now_ms, context->low_capture_frame_rate_since_ms);
  const bool sustained_high_pacer_rejection =
      VideoAdaptationPolicy::IsFrameHealthPressureSustained(
          now_ms, context->high_pacer_rejection_since_ms);
  const bool sustained_high_encode_queue_drop =
      VideoAdaptationPolicy::IsFrameHealthPressureSustained(
          now_ms, context->high_encode_queue_drop_since_ms);
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
  if (encoded_frame_rate_window_updated &&
      get_logger()->should_log(spdlog::level::debug)) {
    const size_t low_frame_rate_window_count =
        VideoAdaptationPolicy::CountLowFrameRateWindows(
            admission_fps,
            context->encoded_frame_rate_windows,
            context->encoded_frame_rate_valid_window_count, balanced);
    const int64_t since_ms = now_ms - kQueueDelayWindowMs;
    const auto [copy_avg, copy_p95] = context->encode_copy_timing.Summary(since_ms);
    const auto [sync_avg, sync_p95] = context->encode_sync_timing.Summary(since_ms);
    const auto [upload_avg, upload_p95] = context->encoder_upload_timing.Summary(since_ms);
    const auto [submit_avg, submit_p95] = context->encoder_submit_timing.Summary(since_ms);
    LOG_DEBUG(
        "Video frame health: channel={} encoded_fps={} low_windows={}/{} "
        "capture_fps={} pacer_reject_percent={} "
        "encode_queue_drop_percent={} delay_avg_ms={} delay_p95_ms={} "
        "resolution={}x{} rate_dropped_total={} cwnd_dropped_total={} "
        "encoder_target_bps={} cwnd_drop_interval={} media_budget_bps={} "
        "encoded_bps={} encoder_utilization={} keyframe_bytes={} pacer_queue_ms={} "
        "applied_target_bps={} encoder_input_fps={} encoder_network_utilization={} "
        "max_frame_bytes={} max_delta_frame_bytes={} max_keyframe_bytes={} "
        "pacer_oldest_ms={} qp={} normalized_qp_ewma={} "
        "applied_input_fps={} pacer_rejected_total={} "
        "pacer_rejected_expected_queue_only_total={} "
        "pacer_rejected_oldest_wait_only_total={} pacer_rejected_both_total={} "
        "copy_avg_us={} copy_p95_us={} encode_sync_avg_us={} "
        "encode_sync_p95_us={} enc_upload_avg_us={} enc_upload_p95_us={} "
        "enc_submit_avg_us={} enc_submit_p95_us={}",
        channel_name, context->measured_encoded_frame_rate,
        low_frame_rate_window_count,
        context->encoded_frame_rate_valid_window_count,
        context->measured_capture_input_frame_rate,
        context->measured_pacer_rejection_percent,
        context->measured_encode_queue_drop_percent,
        context->average_encode_queue_delay_ms,
        context->p95_encode_queue_delay_ms, encoded_frame.EncodedWidth(),
        encoded_frame.EncodedHeight(),
        context->video_rate_control.rate_dropped_frames(),
        context->video_rate_control.cwnd_dropped_frames(),
        context->video_rate_control.encoder_target_bps(),
        context->video_rate_control.cwnd_drop_interval(),
        context->video_rate_control.target_bitrate_bps(),
        context->video_rate_control.encoded_bitrate_bps(now_ms),
        context->video_rate_control.encoder_utilization(),
        context->video_rate_control.last_keyframe_bytes(),
        paced_sender_ ? paced_sender_->ExpectedQueueTime().ms() : 0,
        context->applied_target_bitrate.value_or(0),
        context->video_rate_control.encoder_input_fps(now_ms),
        context->video_rate_control.encoder_network_utilization(now_ms),
        context->video_rate_control.max_frame_bytes(now_ms),
        context->video_rate_control.max_delta_frame_bytes(now_ms),
        context->video_rate_control.max_keyframe_bytes(now_ms),
        paced_sender_ ? paced_sender_->OldestPacketWaitTime().ms() : 0,
        context->last_encoder_quality_stats.qp, context->normalized_qp_ewma,
        context->applied_input_frame_rate,
        context->pacer_rejected_frame_total.load(std::memory_order_relaxed),
        context->pacer_rejected_expected_queue_only_total.load(
            std::memory_order_relaxed),
        context->pacer_rejected_oldest_wait_only_total.load(std::memory_order_relaxed),
        context->pacer_rejected_both_total.load(std::memory_order_relaxed),
        copy_avg, copy_p95, sync_avg, sync_p95, upload_avg, upload_p95,
        submit_avg, submit_p95);
  }
#endif
  if (context->resolution_upgrade_probe_active &&
      static_cast<int>(encoded_frame.EncodedWidth()) ==
          context->resolution_upgrade_probe_target_width &&
      static_cast<int>(encoded_frame.EncodedHeight()) ==
          context->resolution_upgrade_probe_target_height) {
    if (context->resolution_upgrade_probe_measurement_started_ms == 0) {
      // Measure capture and output over the same interval, starting after the
      // encoder has applied the new size and produced its first key frame.
      context->resolution_upgrade_probe_measurement_started_ms = now_ms;
      context->resolution_upgrade_probe_capture_start = capture_input_total;
    } else {
      ++context->resolution_upgrade_probe_sample_count;
    }
  }

  // Resolution priority adapts temporal load through the frame dropper before
  // encoding. Keep its spatial detail while the network budget recovers.
  if (maintain_resolution || context->startup.pixel_limit) {
    return;
  }

  auto set_encoding_speed_priority =
      [&](bool prioritize_speed) -> bool {
    if (!task_queue_encode_ || context->encoding_speed_priority_update_failed)
      return false;
    if (context->encoding_speed_priority_update_generation) return true;

    // This function runs from the encoder output callback. A synchronous
    // property setter can wait for EncodeFrame/Invalidate, which can itself
    // be waiting for this callback. Serialize it with Encode instead.
    const auto generation = context->video_settings_generation;
    context->encoding_speed_priority_update_generation = generation;
    std::weak_ptr<IceTransportController> weak_self = weak_from_this();
    std::weak_ptr<StreamContext> weak_context = context;
    std::weak_ptr<MediaCodec> weak_codec = context->codec;
    task_queue_encode_->PostTask([weak_self, weak_context, weak_codec,
                                 channel_name, prioritize_speed, generation] {
      auto self = weak_self.lock();
      auto context = weak_context.lock();
      auto codec = weak_codec.lock();
      if (!self || !context || !codec) return;
      std::unique_lock lock(self->stream_senders_mutex_);
      const auto current = self->stream_senders_.find(channel_name);
      if (!self->is_running_.load() ||
          current == self->stream_senders_.end() ||
          current->second != context || context->codec != codec ||
          context->encoding_speed_priority_update_generation != generation)
        return;
      if (context->video_settings_generation != generation) {
        context->encoding_speed_priority_update_generation.reset();
        return;
      }
      lock.unlock();
      const int result =
          codec->SetPrioritizeEncodingSpeedOverQuality(prioritize_speed);
      lock.lock();
      if (context->encoding_speed_priority_update_generation != generation)
        return;
      context->encoding_speed_priority_update_generation.reset();
      if (!self->is_running_.load() || context->codec != codec ||
          context->video_settings_generation != generation)
        return;
      context->encoding_speed_priority_update_failed = result != 0;
      if (result != 0) {
        LOG_WARN("Encoder speed priority rejected for [{}]; using resolution "
                 "adaptation", channel_name);
        return;
      }
      context->encoding_speed_priority_enabled = prioritize_speed;
      context->encode_exceed_count = 0;
      context->encode_below_threshold_count = 0;
      context->ResetEncodedFrameRateTracking();
      context->ResetEncoderQualityTracking();
      context->ResetEncodeQueueDelayTracking();
      LOG_INFO("Encoder speed priority applied: channel={} enabled={}",
               channel_name, prioritize_speed);
    });
    return true;
  };

  if (!context->resolution_upgrade_probe_active &&
      !context->encoding_speed_priority_enabled &&
      (sustained_encode_backlog || startup_critical_encode_backlog) &&
      context->codec &&
      media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
      context->codec->SupportsDynamicEncodingSpeedPriority()) {
    if (set_encoding_speed_priority(true)) {
      // The encode queue resets observation windows after applying the change.
      return;
    }
    // If the encoder rejects the property, fall through to the existing
    // resolution downgrade instead of repeatedly delaying adaptation.
  }

  const bool balanced_pipeline_healthy =
      balanced && !context->resolution_upgrade_probe_active &&
      context->encoding_speed_priority_enabled &&
      context->encoded_frame_rate_ready &&
      context->measured_encoded_frame_rate >= minimum_upgrade_frame_rate &&
      context->encoded_frame_rate_healthy_since_ms > 0 &&
      now_ms - context->encoded_frame_rate_healthy_since_ms >=
          kFrameRateHealthyDurationMs &&
      (!context->encode_queue_delay_window_ready ||
       (context->average_encode_queue_delay_ms < delay_threshold_ms &&
        context->p95_encode_queue_delay_ms < frame_budget_ms)) &&
      (context->normalized_qp_ewma < 0.0f ||
       context->normalized_qp_ewma <= kMaxNormalizedQpForUpgrade);
  if (balanced_pipeline_healthy) {
    if (set_encoding_speed_priority(false)) {
      return;
    }
  }

  auto base = [&]() -> std::pair<int, int> {
    if (context->target_width && context->target_height)
      return {*context->target_width, *context->target_height};
    return {static_cast<int>(encoded_frame.EncodedWidth()),
            static_cast<int>(encoded_frame.EncodedHeight())};
  };

  // H.264 QP can rise briefly after a resize. Widen the trial window only
  // when recent frames show a clean encoder queue and clean pacer admission.
  const bool h264_screen =
      media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
      video_codec_type_ == VideoCodecType::H264;
  const bool healthy_h264_screen = h264_screen &&
      !context->resolution_upgrade_network_blocked &&
      context->frame_admission_metrics_ready &&
      context->frame_admission_capture_samples >=
          VideoAdaptationPolicy::kMinimumPacerAdmissionSamples &&
      !frame_health.pacer_rejection_high && !frame_health.encode_queue_drop_high &&
      context->encode_queue_delay_window_ready &&
      context->p95_encode_queue_delay_ms < frame_budget_ms;
  const float admission_qp = healthy_h264_screen ? 34.0f / 51 : kMaxNormalizedQpForUpgrade;

  if (context->resolution_upgrade_probe_active) {
    const bool measurement_started =
        context->resolution_upgrade_probe_measurement_started_ms > 0;
    const int64_t probe_duration_ms =
        measurement_started
            ? now_ms - context->resolution_upgrade_probe_measurement_started_ms
            : 0;
    const bool probe_start_timed_out =
        !measurement_started &&
        now_ms - context->resolution_upgrade_probe_started_ms >=
            kUpgradeProbeInputWaitMs;
    const uint64_t probe_capture_samples =
        measurement_started
            ? capture_input_total -
                  context->resolution_upgrade_probe_capture_start
            : 0;
    const int probe_frame_rate = VideoAdaptationPolicy::FrameRateForWindow(
        context->resolution_upgrade_probe_sample_count, probe_duration_ms);
    const int probe_capture_rate = VideoAdaptationPolicy::FrameRateForWindow(
        probe_capture_samples, probe_duration_ms);
    const int required_fps = VideoAdaptationPolicy::RequiredUpgradeFrameRate(
        minimum_upgrade_frame_rate, balanced_screen_content, probe_capture_samples,
        probe_duration_ms);
    // Starting a new AV1 sequence can delay one queued input. Exclude that
    // sample from the fast trial's p95 veto but keep all sustained checks.
    const bool isolated_av1_setup_delay =
        balanced_screen_content && video_codec_type_ == VideoCodecType::AV1 &&
        measurement_started && late_frames == 1 &&
        first_late_ms >= context->resolution_upgrade_probe_measurement_started_ms &&
        first_late_ms - context->resolution_upgrade_probe_measurement_started_ms <=
            kCriticalQueueBacklogSustainMs &&
        !frame_health.encode_queue_drop_high;
    const bool probe_backlogged =
        (h264_screen && (sustained_high_pacer_rejection || sustained_high_encode_queue_drop)) ||
        (required_fps < minimum_upgrade_frame_rate && sustained_encode_backlog) ||
        sustained_severe_encode_backlog || sustained_critical_encode_backlog ||
        // A one-second trial finishes before the ordinary pressure sustain
        // timer; inspect its full queue window before accepting the new size.
        (context->resolution_upgrade_probe_fast &&
         probe_duration_ms >= kUpgradeProbeMinDurationMs &&
         severe_queue_pressure && !isolated_av1_setup_delay) ||
        (startup_critical_encode_backlog &&
         probe_duration_ms >= downgrade_cooldown_ms);
    const bool insufficient_capture =
        balanced_screen_content &&
        probe_capture_samples <
            VideoAdaptationPolicy::kMinimumPacerAdmissionSamples;
    const bool probe_frame_rate_too_low =
        probe_duration_ms >= kUpgradeProbeMinDurationMs &&
        !insufficient_capture && probe_frame_rate < required_fps;
    // A recovering desktop encoder temporarily raises QP after a resize.
    // Keep separate admission and rollback thresholds to avoid flipping
    // between two sizes at full frame rate with an empty send queue.
    float rollback_qp = kMaxNormalizedQpForUpgrade;
    if (h264_screen) {
      rollback_qp = 37.0f / 51;
    }
    const bool probe_qp_too_high =
        probe_duration_ms >= kUpgradeProbeMinDurationMs &&
        context->normalized_qp_ewma >= 0.0f &&
        context->normalized_qp_ewma > rollback_qp;

    if (probe_start_timed_out || probe_backlogged || probe_frame_rate_too_low ||
        probe_qp_too_high) {
      const int rollback_width =
          context->resolution_upgrade_probe_base_width;
      const int rollback_height =
          context->resolution_upgrade_probe_base_height;
      const int failed_width =
          context->resolution_upgrade_probe_target_width;
      const int failed_height =
          context->resolution_upgrade_probe_target_height;
      const int backoff_ms = context->BackoffResolutionUpgrade(now_ms);

      LOG_INFO(
          "Resolution upgrade probe failed: channel={} reason={} fps={} "
          "capture_fps={} required_fps={} delay_avg_ms={} delay_p95_ms={} qp={} "
          "target={}x{} rollback={}x{} backoff_ms={} qp_ewma={} qp_limit={}",
          channel_name,
          probe_start_timed_out
              ? "resolution_not_applied"
              : (probe_backlogged
                     ? "encode_backlog"
                     : (probe_frame_rate_too_low ? "low_frame_rate" : "high_qp")),
          probe_frame_rate, probe_capture_rate, required_fps,
          context->average_encode_queue_delay_ms,
          context->p95_encode_queue_delay_ms,
          context->last_encoder_quality_stats.qp, failed_width, failed_height,
          rollback_width, rollback_height, backoff_ms, context->normalized_qp_ewma, rollback_qp);
      context->target_width = rollback_width;
      context->target_height = rollback_height;
      context->last_resolution_change_ms = now_ms;
      context->encode_exceed_count = 0;
      context->encode_below_threshold_count = 0;
      context->ResetEncodedFrameRateTracking();
      context->ResetEncoderQualityTracking();
      context->ResetEncodeQueueDelayTracking();
      context->post_upgrade_protection_until_ms = 0;
      return;
    }

    if (probe_duration_ms >= kUpgradeProbeMinDurationMs &&
        insufficient_capture) {
      if (probe_duration_ms < kUpgradeProbeInputWaitMs) return;
      // Sparse input cannot establish encoder capacity. Keep the trial size,
      // then require fresh frame health before another step; do not attribute
      // the missing input to the encoder or increase its failure backoff.
      context->ClearResolutionUpgradeProbe();
      context->next_resolution_upgrade_probe_ms = now_ms + upgrade_cooldown_ms;
      context->last_resolution_change_ms = now_ms;
      context->ResetEncodedFrameRateTracking();
      context->ResetEncodeQueueDelayTracking();
      return;
    }
    if (probe_duration_ms >= kUpgradeProbeMinDurationMs) {
      LOG_INFO(
          "Resolution upgrade probe succeeded: channel={} target={}x{} "
          "fps={} capture_fps={} required_fps={} qp={} delay_avg_ms={} delay_p95_ms={} "
          "duration_ms={} samples={}",
          channel_name, context->resolution_upgrade_probe_target_width,
          context->resolution_upgrade_probe_target_height, probe_frame_rate,
          probe_capture_rate, required_fps, context->last_encoder_quality_stats.qp,
          context->average_encode_queue_delay_ms,
          context->p95_encode_queue_delay_ms, probe_duration_ms,
          context->resolution_upgrade_probe_sample_count);
      if (context->target_width == context->source_width &&
          context->target_height == context->source_height) {
        context->initial_resolution_recovery = false;
      }
      context->ResetResolutionUpgradeProbe();
      context->last_resolution_change_ms = now_ms;
      context->post_upgrade_protection_until_ms =
          now_ms + kPostUpgradeProtectionMs;
      // Keep the successful trial's queue observations for the next recovery
      // decision. Clearing them adds another warmup interval at every rung.
      if (!balanced_screen_content) {
        context->ResetEncodeQueueDelayTracking();
      }
    }
    return;
  }

  const bool in_post_upgrade_protection =
      now_ms < context->post_upgrade_protection_until_ms;
  const bool protection_emergency =
      sustained_critical_encode_backlog ||
      (context->encoded_frame_rate_ready &&
       context->measured_encoded_frame_rate < kCriticalFrameRate &&
       sustained_encode_backlog);
  if (in_post_upgrade_protection && !protection_emergency) {
    return;
  }

  const bool should_downgrade = startup_critical_encode_backlog ||
                                sustained_encode_backlog ||
                                (maintain_frame_rate &&
                                 VideoAdaptationPolicy::ShouldDowngradeForFrameHealth(
                                     sustained_low_encoded_frame_rate,
                                     capture_limited,
                                     sustained_high_pacer_rejection,
                                     sustained_high_encode_queue_drop));

  // Upgrade
  if (!should_downgrade) {
    if (!context->target_width || !context->target_height) return;
    if (!context->mapped_target_width || !context->mapped_target_height) {
      return;
    }
    if (context->resolution_upgrade_network_blocked) {
      return;
    }
    auto [bw, bh] = base();
    auto [nw, nh] = resolution_adapter_
                        ? resolution_adapter_->GetNextHigherResolution(
                              bw, bh, context->source_width,
                              context->source_height)
                        : std::pair<int, int>{-1, -1};
    if (nw <= 0 || nh <= 0 || nw * nh <= bw * bh) {
      return;
    }

    constexpr int64_t kFastRecoveryMaxPixels = 1280 * 720;
    const bool can_skip_small_rung =
        (balanced_screen_content || (maintain_frame_rate && healthy_h264_screen)) &&
        static_cast<int64_t>(bw) * bh < kFastRecoveryMaxPixels &&
        context->resolution_upgrade_probe_failure_count == 0 &&
        context->frame_admission_metrics_ready &&
        context->frame_admission_capture_samples >=
            VideoAdaptationPolicy::kMinimumPacerAdmissionSamples &&
        context->frame_admission_pacer_rejected_samples == 0 &&
        context->frame_admission_encode_queue_dropped_samples * 100 <
            context->frame_admission_capture_samples *
                VideoAdaptationPolicy::kEncodeQueueDropThresholdPercent &&
        context->encode_queue_delay_window_ready &&
        context->average_encode_queue_delay_ms <
            std::max(1, frame_budget_ms / 4) &&
        context->p95_encode_queue_delay_ms < frame_budget_ms &&
        context->normalized_qp_ewma >= 0.0f &&
        context->normalized_qp_ewma <= 0.5f;
    if (can_skip_small_rung) {
      const auto second = resolution_adapter_->GetNextHigherResolution(
          nw, nh, context->source_width, context->source_height);
      const int64_t second_area =
          static_cast<int64_t>(second.first) * second.second;
      if (second.first > 0 && second.second > 0 &&
          second_area <= kFastRecoveryMaxPixels &&
          second_area <= static_cast<int64_t>(*context->mapped_target_width) *
                             *context->mapped_target_height) {
        nw = second.first;
        nh = second.second;
      }
    }

    if (fast_recovery) {
      int quality_width = context->source_width,
          quality_height = context->source_height;
      if (resolution_adapter_->GetResolution(
              std::numeric_limits<int>::max(), context->source_width,
              context->source_height, &quality_width, &quality_height) == 0) {
        nw = std::min(*context->mapped_target_width, quality_width);
        nh = std::min(*context->mapped_target_height, quality_height);
      }
    }
    if (context->mapped_target_width && context->mapped_target_height &&
        nw * nh > *context->mapped_target_width *
                      *context->mapped_target_height) {
      nw = *context->mapped_target_width;
      nh = *context->mapped_target_height;
    }
    if (nw * nh <= bw * bh) {
      return;
    }
    if (balanced_screen_content && paced_sender_) {
      const auto backlog = paced_sender_->GetVideoBacklog();
      if (backlog.keyframe_ssrc ||
          std::max(backlog.remaining, backlog.oldest) >=
              TimeDelta::Millis(kDesktopFrameAdmissionQueueMs))
        return;
    }
    if (!context->encoded_frame_rate_ready ||
        context->upgrade_frame_rate_healthy_since_ms == 0 ||
        now_ms - context->upgrade_frame_rate_healthy_since_ms <
            kFrameRateHealthyDurationMs ||
        context->normalized_qp_ewma > admission_qp ||
        now_ms < context->next_resolution_upgrade_probe_ms ||
        now_ms - context->last_resolution_change_ms < upgrade_cooldown_ms) {
      return;
    }

    // Keep the budget for subsequent steps and rollback. Match encoder output
    // against the same aspect-ratio and NV12 fit that SendVideo requests.
    context->target_width = nw;
    context->target_height = nh;
    const auto [probe_width, probe_height] =
        context->FittedTarget(resolution_adapter_->GetMaxPixelsForQuality());
    LOG_INFO("Resolution upgrade probe started: channel={} {}x{} -> {}x{} fitted={}x{}",
             channel_name, bw, bh, nw, nh, probe_width, probe_height);
    if (nw == context->source_width && nh == context->source_height) {
      context->native_resolution_probe_attempted = true;
    }
    context->resolution_upgrade_probe_active = true;
    context->resolution_upgrade_probe_fast = fast_recovery;
    context->resolution_upgrade_probe_base_width = bw;
    context->resolution_upgrade_probe_base_height = bh;
    context->resolution_upgrade_probe_target_width = probe_width;
    context->resolution_upgrade_probe_target_height = probe_height;
    context->resolution_upgrade_probe_sample_count = 0;
    context->resolution_upgrade_probe_started_ms = now_ms;
    context->resolution_upgrade_probe_measurement_started_ms = 0;
    context->encode_below_threshold_count = 0;
    context->last_resolution_change_ms = now_ms;
    context->ResetEncodedFrameRateTracking();
    context->ResetEncoderQualityTracking();
    context->ResetEncodeQueueDelayTracking();
    context->post_upgrade_protection_until_ms = 0;
    return;
  }

  // Downgrade
  auto [bw, bh] = base();
  if (context->last_resolution_change_ms > 0 &&
      now_ms - context->last_resolution_change_ms < downgrade_cooldown_ms) {
    context->encode_exceed_count = 0;
    return;
  }

  int downgrade_steps = 1;
  if (keeping_up && !startup_critical_encode_backlog) {
    // A low source frame rate alone does not justify skipping rungs.
    downgrade_steps = 1;
  } else if (!context->encoded_frame_rate_ready) {
    downgrade_steps = startup_critical_encode_backlog ? 3 : 1;
  } else if (context->measured_encoded_frame_rate < 10 ||
             sustained_critical_encode_backlog) {
    downgrade_steps = 3;
  } else if (context->measured_encoded_frame_rate < kCriticalFrameRate) {
    downgrade_steps = 2;
  }

  int nw = bw;
  int nh = bh;
  for (int step = 0; step < downgrade_steps; ++step) {
    const auto next = resolution_adapter_
                          ? resolution_adapter_->GetNextLowerResolution(
                                nw, nh, context->source_width,
                                context->source_height)
                          : std::pair<int, int>{-1, -1};
    if (next.first <= 0 || next.second <= 0) {
      break;
    }
    nw = next.first;
    nh = next.second;
  }
  context->ApplyEncoderFloor(nw, nh);
  if (nw <= 0 || nh <= 0 || nw >= bw || nh >= bh) {
    context->encode_exceed_count = 0;
    return;
  }

  LOG_INFO(
      "Adaptive resolution downgrade: channel={} policy={} delay_avg_ms={} "
      "delay_p95_ms={} budget_ms={} encoded_fps={} capture_fps={} "
      "pacer_reject_percent={} encode_queue_drop_percent={} "
      "low_encoded={} low_capture={} high_pacer_reject={} "
      "high_encode_queue_drop={} qp={} steps={} {}x{} -> {}x{}",
      channel_name, maintain_frame_rate ? "frame_rate" : "balanced",
      context->average_encode_queue_delay_ms,
      context->p95_encode_queue_delay_ms, frame_budget_ms,
      context->measured_encoded_frame_rate,
      context->measured_capture_input_frame_rate,
      context->measured_pacer_rejection_percent,
      context->measured_encode_queue_drop_percent,
      sustained_low_encoded_frame_rate, sustained_low_capture_frame_rate,
      sustained_high_pacer_rejection,
      sustained_high_encode_queue_drop,
      context->last_encoder_quality_stats.qp, downgrade_steps, bw, bh, nw, nh);
  context->target_width = nw;
  context->target_height = nh;
  context->last_resolution_change_ms = now_ms;
  context->encode_exceed_count = 0;
  // A smaller output does not establish that the failed larger size works.
  context->ClearResolutionUpgradeProbe();
  context->ResetEncodedFrameRateTracking();
  context->ResetEncoderQualityTracking();
  context->ResetEncodeQueueDelayTracking();
  context->post_upgrade_protection_until_ms = 0;
}

int IceTransportController::RequestRemoteVideoKeyFrame(const std::string& channel_name) {
  if (!media_transport_ready_.load() || !is_running_.load()) return -1;
  std::shared_lock lock(stream_receivers_mutex_);
  const auto it = stream_receivers_.find(channel_name);
  if (it == stream_receivers_.end() || !it->second ||
      it->second->type != StreamType::kVideo || !it->second->transceiver) return -1;
  auto receiver = std::static_pointer_cast<VideoChannelReceive>(it->second->transceiver);
  return receiver->RequestRefreshFrame() ? 0 : -1;
}

void IceTransportController::FullIntraRequest() {
  FullIntraRequestAllVideoStreams();
}

void IceTransportController::RequestRefresh(const std::string& channel_name,
                                            KeyframeTrigger trigger) {
  if (channel_name.empty()) {
    FullIntraRequestAllVideoStreams(trigger);
    return;
  }
  std::lock_guard<std::mutex> lock(force_i_frame_streams_mutex_);
  force_i_frame_streams_.emplace(channel_name, trigger);
}

void IceTransportController::FullIntraRequestAllVideoStreams(KeyframeTrigger trigger) {
  std::vector<std::string> channel_names;
  {
    std::shared_lock lock(stream_senders_mutex_);
    for (const auto& stream_sender : stream_senders_) {
      const auto& context = stream_sender.second;
      if (context && context->type == StreamType::kVideo) {
        channel_names.push_back(stream_sender.first);
      }
    }
  }

  if (channel_names.empty()) {
    // Preserve an early request until the first video sender is available.
    b_force_i_frame_ = true;
    return;
  }

  std::lock_guard<std::mutex> lock(force_i_frame_streams_mutex_);
  for (const auto& channel_name : channel_names) {
    force_i_frame_streams_.emplace(channel_name, trigger);
  }
}

void IceTransportController::FullIntraRequest(uint32_t media_ssrc,
                                              uint32_t sender_ssrc,
                                              uint8_t sequence) {
  if (!media_ssrc) {
    FullIntraRequestAllVideoStreams(KeyframeTrigger::kRemoteFir);
    return;
  }

  std::unique_lock lock(stream_senders_mutex_);
  for (const auto& [name, context] : stream_senders_) {
    if (!context || context->type != StreamType::kVideo ||
        context->ssrc.value_or(0) != media_ssrc || name.empty()) continue;
    // FIRs can cross the start of a new IDR. Coalesce early requests
    // while the startup picture drains, then allow recovery after loss.
    const int64_t now_ms = clock_->CurrentTimeMs();
    auto& startup = context->startup;
    if (now_ms < startup.guard_until_ms) return;
    if (context->last_keyframe_enqueue_us && paced_sender_ &&
        paced_sender_->GetVideoBacklog().keyframe_ssrc == media_ssrc) {
      const int64_t age_ms = now_ms - *context->last_keyframe_enqueue_us / 1000;
      if (now_ms < startup.recovery_until_ms ||
          age_ms < video_recovery::SoftFrameRecoveryDeadlineMs(0)) return;
    }
    // Pause, reconfiguration and reference invalidation advance the generation.
    if (!context->fir_requests.Accept(sender_ssrc, media_ssrc, sequence,
                                      context->video_settings_generation,
                                      now_ms, fir_rtt_ms_.load()))
      return;
    startup.RequestRetry(now_ms);
    RequestRefresh(name, KeyframeTrigger::kRemoteFir);
    return;
  }
  LOG_WARN("Ignoring FIR for unknown media SSRC {}", media_ssrc);
}

int IceTransportController::OnVideoEncoded(
    const std::string& channel_name,
    const std::shared_ptr<StreamContext>& context, int queue_delay_ms,
    bool measure_encode_delay, const EncodedFrame& encoded_frame,
    uint64_t settings_generation, KeyframeTrigger trigger) {
  if (!is_running_.load()) {
    return -1;
  }

  // Asynchronous encoders can finish after the transport has stopped. Avoid
  // putting their output into a paused pacer or continuing its reference chain.
  if (!media_transport_ready_.load()) {
    RequestRefresh(channel_name, RetryTrigger(trigger));
    return 0;
  }

  const bool keyframe = encoded_frame.FrameType() == VideoFrameType::kVideoFrameKey;
  uint64_t frame_id = 0;
  // Both callers hold the sender lock. Keep ordinary delta packetization
  // concurrent across streams; a keyframe commits its reference state atomically.
  auto enqueue = [&](uint32_t* rtp_timestamp) {
    const int64_t now_ms = clock_->CurrentTimeMs();
    const int64_t encoded_ms = encoded_frame.EncodedTimestamp() / 1000;
    context->video_send_diagnostics.OnEncoded(
        frame_id,
        encoded_ms > 0 && encoded_ms <= now_ms ? encoded_ms : now_ms,
        keyframe, now_ms, trigger);
    const int result = context->transceiver->SendVideo(encoded_frame, rtp_timestamp, frame_id);
    if (result < 0) {
      LogKeyframeSend(context->video_send_diagnostics.OnPacketDiscarded(frame_id),
                      context->ssrc.value_or(0), encoded_frame.CapturedTimestamp(),
                      "enqueue_failure");
      LOG_WARN("Video enqueue failed: channel={} ssrc={} capture_us={} bytes={} result={}",
               channel_name, context->ssrc.value_or(0), encoded_frame.CapturedTimestamp(),
               encoded_frame.Size(), result);
    }
    return result;
  };

  {
    std::unique_lock lock(stream_senders_mutex_);
    if (video_send_paused_) return 0;
    auto it = stream_senders_.find(channel_name);
    if (it == stream_senders_.end() || it->second != context ||
        !context->transceiver ||
        context->video_settings_generation != settings_generation) {
      return -1;
    }
    const int64_t now_ms = clock_->CurrentTimeMs();
    context->last_active_time = now_ms;
    auto& startup = context->startup;
    if (context->StartupExpired(now_ms)) context->ResetStartup();
    const bool limited = startup.pending && startup.pixel_limit;

    if (context->awaiting_keyframe && !keyframe) {
      // These frames may reference the key frame we discarded, including
      // output already in flight in an asynchronous hardware encoder.
      RequestRefresh(channel_name, RetryTrigger(trigger));
      return 0;
    }
    // Allocate once under the exclusive lock, before delta packetization can
    // run concurrently. Keep frames without a valid capture time untracked.
    if (encoded_frame.CapturedTimestamp() > 0) frame_id = ++context->video_frame_id;
    if (keyframe) {
      // Hold both pending pacer clusters and new GCC probes. Arm this
      // before packetization can report the first video packet to GCC.
      auto queued = startup;
      if (limited) {
        const auto hold_ms = queued.OnQueued(
            now_ms, encoded_frame.EncodedWidth() * encoded_frame.EncodedHeight(),
            encoded_frame.Size(), context->fec_protection.media_bitrate_bps,
            startup_rtt_ms_.load());
        HoldStartupProbes(hold_ms);
      }
      uint32_t rtp_timestamp = 0;
      const int result = enqueue(&rtp_timestamp);
      if (result < 0) {
        if (result == VideoChannelSend::kFrameTooLarge) {
          // Only the receiver's reassembly limit can force a smaller refresh.
          auto [width, height] = resolution_adapter_->GetNextLowerResolution(
              encoded_frame.EncodedWidth(), encoded_frame.EncodedHeight(),
              context->source_width, context->source_height);
          context->ApplyEncoderFloor(width, height);
          if (AdaptsDesktopResolution(media_config_) && width > 0 && height > 0 &&
              width < int(encoded_frame.EncodedWidth()) &&
              height < int(encoded_frame.EncodedHeight())) {
            ReduceKeyframeResolution(context, width, height);
          } else {
            context->oversized_frame_retry_after_ms = now_ms + kOversizedFrameRetryMs;
          }
        }
        context->InvalidateVideoReference();
        RequestRefresh(channel_name, KeyframeTrigger::kRetry);
        return result;
      }
      context->last_keyframe_enqueue_us = clock_->CurrentTimeUs();
      context->last_keyframe_allocation_bps =
          context->fec_protection.media_bitrate_bps;
      // An encoder can take several inputs to prepare a lower-rate stream.
      // This new synchronization point satisfies FIRs received while it
      // was being prepared. Do not immediately enqueue a second refresh.
      {
        std::lock_guard<std::mutex> keyframe_lock(force_i_frame_streams_mutex_);
        force_i_frame_streams_.erase(channel_name);
      }
      if (startup.pending) {
        startup = queued;
        startup.pending = false;
      } else if (startup.recovery_until_ms) {
        // A different synchronization point supersedes the startup IDR.
        context->ResetStartup();
      }
      if (limited) {
        LOG_INFO("Desktop startup queued: channel={} size={}x{} bytes={} "
                 "retry={} rtt_ms={} hold_ms={} rtp_ts={}",
                 channel_name, encoded_frame.EncodedWidth(), encoded_frame.EncodedHeight(),
                 encoded_frame.Size(), startup.retries,
                 startup_rtt_ms_.load(), startup.settle_until_ms - now_ms, rtp_timestamp);
      }
      if (AdaptsDesktopResolution(media_config_)) {
        context->last_keyframe_resolution.emplace(
            encoded_frame.EncodedWidth(), encoded_frame.EncodedHeight());
        if (context->resolution_upgrade_probe_active) {
          LOG_INFO("Resolution upgrade keyframe queued: channel={} rtp_ts={} "
                   "size={}x{} bytes={} delay_ms={}",
                   channel_name, rtp_timestamp, encoded_frame.EncodedWidth(),
                   encoded_frame.EncodedHeight(), encoded_frame.Size(),
                   now_ms - context->resolution_upgrade_probe_started_ms);
        } else if (!limited && context->awaiting_keyframe) {
          LOG_INFO("Keyframe recovery queued: channel={} ssrc={} rtp_ts={} capture_us={} "
                   "size={}x{} bytes={}", channel_name,
                   context->ssrc.value_or(0), rtp_timestamp,
                   encoded_frame.CapturedTimestamp(), encoded_frame.EncodedWidth(),
                   encoded_frame.EncodedHeight(), encoded_frame.Size());
        }
      }
      context->oversized_frame_retry_after_ms = 0;
      context->awaiting_keyframe = false;
    }
    auto& detail = context->detail_refresh;
    if (detail && detail->frame.CapturedTimestamp() == encoded_frame.CapturedTimestamp()) {
      if (keyframe || detail->frame.Width() != encoded_frame.EncodedWidth() ||
          detail->frame.Height() != encoded_frame.EncodedHeight()) {
        detail.reset();
      } else {
        detail->bytes = encoded_frame.Size();
        detail->quality = encoded_frame.QualityStats();
        // A configured QP ceiling can hide demand for more detail. Allow a
        // single size-gated attempt without losing the real rate-control sample.
        if (detail->quality.at_qp_limit) detail->quality = {};
        if (!detail->quality.HasQp() || !detail->quality.is_average_qp) {
          detail->remaining = 1;
          detail->due_ms += 50;
        }
      }
    }
    context->video_rate_control.Fill(encoded_frame.Size(), keyframe, now_ms);
    // Charge detail repeats to the dropper above, but never extrapolate
    // their small output or temporary startup sizes to live motion.
    if (media_config_.UseDesktopQualityPriority() &&
        (keyframe || (measure_encode_delay && !startup.pixel_limit))) {
      context->desktop_frame_budget.Observe(
          encoded_frame, now_ms, context->admission_frame_rate.value_or(0),
          context->video_rate_control.target_bitrate_bps());
    }
  }

  if (measure_encode_delay) {
    MaybeDegradeResolutionOnEncodeTime(channel_name, queue_delay_ms,
                                       encoded_frame, settings_generation);
  }

  if (keyframe) return 0;
  std::shared_lock lock(stream_senders_mutex_);
  const auto it = stream_senders_.find(channel_name);
  if (!is_running_.load() || it == stream_senders_.end() || it->second != context ||
      !context->transceiver || context->video_settings_generation != settings_generation) {
    return -1;
  }
  if (video_send_paused_ || context->awaiting_keyframe) return 0;
  const auto last_keyframe = context->last_keyframe_enqueue_us;
  const int result = enqueue(nullptr);
  if (result < 0) {
    // A failed reference delta also breaks the chain. A newer IDR may have
    // repaired it while we switched to the exclusive sender lock.
    lock.unlock();
    std::unique_lock write_lock(stream_senders_mutex_);
    const auto current = stream_senders_.find(channel_name);
    if (current != stream_senders_.end() && current->second == context &&
        context->video_settings_generation == settings_generation &&
        context->last_keyframe_enqueue_us == last_keyframe) {
      context->InvalidateVideoReference();
      RequestRefresh(channel_name, KeyframeTrigger::kRetry);
    }
  }
  return result;
}

int IceTransportController::SendAudio(const MiniRtcAudioFrame* audio_frame,
                                      const std::string& channel_name) {
  if (!is_running_.load() || !audio_frame || !audio_frame->data ||
      audio_frame->size == 0) {
    return -1;
  }

  std::shared_lock lock(stream_senders_mutex_);
  if (audio_send_paused_) return 0;
  auto it = stream_senders_.find(channel_name);
  if (it == stream_senders_.end() || !it->second) {
    if (!is_running_.load()) {
      return -1;
    }
    LOG_ERROR("Failed to find stream sender [{}]", channel_name);
    return -1;
  }
  auto& context = it->second;
  if (!CheckStreamContext(channel_name, context, StreamType::kAudio)) {
    return -1;
  }

  const int64_t captured_timestamp_us =
      audio_frame->captured_timestamp != 0
          ? static_cast<int64_t>(audio_frame->captured_timestamp)
          : clock_->CurrentTimeUs();
  int ret = context->codec->Encode(
      reinterpret_cast<const uint8_t*>(audio_frame->data), audio_frame->size,
      [this, channel_name, context, captured_timestamp_us](
          char* encoded_audio_buffer, size_t size,
          uint32_t samples_per_channel) -> int {
        context->last_active_time = clock_->CurrentTimeMs();
        return context->transceiver->SendAudio(
            encoded_audio_buffer, size, samples_per_channel,
            captured_timestamp_us);
      });

  return ret;
}

int IceTransportController::SendData(const char* data, size_t size,
                                     const std::string& channel_name) {
  if (!is_running_.load()) {
    return -1;
  }

  std::shared_lock lock(stream_senders_mutex_);
  auto it = stream_senders_.find(channel_name);
  if (it == stream_senders_.end() || !it->second) {
    if (!is_running_.load()) {
      return -1;
    }
    LOG_ERROR("Failed to find stream sender [{}]", channel_name);
    return -1;
  }
  auto& context = it->second;
  if (!CheckStreamContext(channel_name, context, StreamType::kData)) {
    return -1;
  }

  context->last_active_time = clock_->CurrentTimeMs();

  return context->transceiver->SendData(data, size);
}

int IceTransportController::SendReliableData(const char* data, size_t size,
                                             const std::string& channel_name) {
  if (!is_running_.load()) {
    return -1;
  }

  std::shared_lock lock(stream_senders_mutex_);
  auto it = stream_senders_.find(channel_name);
  if (it == stream_senders_.end() || !it->second) {
    if (!is_running_.load()) {
      return -1;
    }
    LOG_ERROR("Failed to find stream sender [{}]", channel_name);
    return -1;
  }
  auto& context = it->second;
  if (!CheckStreamContext(channel_name, context, StreamType::kData)) {
    return -1;
  }

  context->last_active_time = clock_->CurrentTimeMs();

  return context->transceiver->SendReliableData(data, size);
}

void IceTransportController::UpdateNetworkAvaliablity(bool network_available) {
  ice_ready_.store(network_available);
  if (!network_available) {
    dtls_ready_.store(false);
  }
  UpdateMediaTransportState();
}

void IceTransportController::SetRelayPath(bool relay_path, bool host_direct_path,
                                          int64_t rtt_ms,
                                          size_t network_overhead_bytes) {
  network_overhead_bytes_.store(network_overhead_bytes);
  if (data_only_)
    bulk_pacer_->UseDataOnly(network_overhead_bytes +
                             (enable_srtp_ && audio_data_srtp_enabled_ ? 16 : 0));
  const auto path_rtt_ms = std::clamp<int64_t>(rtt_ms, 0, 2000);
  startup_rtt_ms_.store(path_rtt_ms);
  fir_rtt_ms_.store(path_rtt_ms);
  const bool normalized_host_direct = host_direct_path && !relay_path;
  host_direct_path_state_.store(normalized_host_direct ? 1 : 0,
                                std::memory_order_release);
  relay_path_state_.store(relay_path ? 1 : 0, std::memory_order_release);
  if (!task_queue_cc_ || !controller_) return;

  // Queue the reset while holding the adapter lock, before any packet on the
  // new route can enqueue its sent/feedback notification to congestion control.
  std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
  rtc::NetworkRoute route;
  route.connected = true;
  route.local = route.local.CreateWithTurn(relay_path);
  const uint64_t route_id = transport_feedback_adapter_.SetNetworkRoute(route);
  task_queue_cc_->PostTask(
      [this, relay_path, normalized_host_direct, route_id] {
        if (!controller_) return;
        cc_route_id_ = route_id;
        ResetFecAdaptation(false);
        const auto now = webrtc_clock_->CurrentTime();
        auto update = controller_->SetRelayPath(relay_path, now, true,
                                                normalized_host_direct);
        PostUpdates(std::move(update),
                    PacerBurstInterval(relay_path, normalized_host_direct));
      });
}

bool IceTransportController::CanProbeWithoutMedia() {
  std::shared_lock lock(stream_senders_mutex_);
  for (const auto& [_, context] : stream_senders_) {
    if (context && context->type == StreamType::kVideo &&
        context->transceiver && context->transceiver->CanGeneratePadding()) {
      return true;
    }
  }
  return false;
}

void IceTransportController::UpdateMediaTransportState() {
  const bool transport_ready =
      ice_ready_.load() && (!enable_srtp_ || dtls_ready_.load());
  if (data_only_) {
    media_transport_ready_.store(transport_ready);
    return;
  }
  const bool allow_probe_without_media =
      transport_ready && CanProbeWithoutMedia();
  if (transport_ready && !media_transport_ready_.load()) {
    // Arm every video stream before publishing readiness to capture threads.
    // Repeated ICE READY notifications must not request extra key frames.
    FullIntraRequestAllVideoStreams(b_force_i_frame_.load() ? KeyframeTrigger::kStartup
                                                           : KeyframeTrigger::kRefresh);
  }
  const bool was_transport_ready =
      media_transport_ready_.exchange(transport_ready);

  if (task_queue_pacer_ && paced_sender_) {
    auto paced_sender = paced_sender_;
    task_queue_pacer_->PostTask(
        [paced_sender, allow_probe_without_media, transport_ready,
         was_transport_ready]() mutable {
          paced_sender->SetAllowProbeWithoutMediaPacket(
              allow_probe_without_media);
          paced_sender->SetTransportReady(transport_ready);
          if (transport_ready && !was_transport_ready) {
            paced_sender->EnsureStarted();
          }
        });
  }

  if (task_queue_cc_ && controller_) {
    task_queue_cc_->PostTask(
        [this, transport_ready, was_transport_ready]() mutable {
          if (!controller_) {
            return;
          }
          if (transport_ready != was_transport_ready) {
            if (!transport_ready) {
              std::unique_lock lock(stream_senders_mutex_);
              for (const auto& [_, context] : stream_senders_)
                if (context) context->detail_refresh.reset();
            }
            ResetFecAdaptation();
            webrtc::NetworkAvailability msg;
            msg.at_time = webrtc::Timestamp::Millis(
                webrtc_clock_->TimeInMilliseconds());
            msg.network_available = transport_ready;
            PostUpdates(controller_->OnNetworkAvailability(msg));
          }
          if (transport_ready) ScheduleCongestionControl();
        });
  }
}

std::function<int(const char*, size_t)>
IceTransportController::CreateUnpacedSendFunction(StreamType type, bool bulk) {
  std::weak_ptr<IceTransportController> weak_self = weak_from_this();
  // The sender serializes access to its channel-specific scratch buffer.
  return [weak_self, type, bulk, protected_packet = std::vector<uint8_t>()](
             const char* data, size_t size) mutable -> int {
    auto self = weak_self.lock();
    if (!self || !self->ice_agent_) {
      return -2;
    }
    if (self->PrepareUnpacedPacket(data, size, protected_packet) < 0) return -1;

    const int result = self->ice_agent_->Send(data, size);
    if (result >= 0 && !bulk) {
      auto& counter = type == StreamType::kAudio ? self->audio_bytes_
                                                 : self->control_bytes_;
      counter.fetch_add(size + self->network_overhead_bytes_.load(),
                        std::memory_order_relaxed);
    }
    if (result >= 0 && self->ice_io_statistics_) {
      if (type == StreamType::kAudio) {
        self->ice_io_statistics_->UpdateAudioOutboundBytes(
            static_cast<uint32_t>(size));
      } else {
        self->ice_io_statistics_->UpdateDataOutboundBytes(
            static_cast<uint32_t>(size));
      }
    }
    return result;
  };
}

int IceTransportController::PrepareUnpacedPacket(
    const char*& data, size_t& size, std::vector<uint8_t>& protected_packet) {
  if (!media_transport_ready_.load() || !data || size < 4 ||
      (static_cast<uint8_t>(data[0]) >> 6) != 2) {
    return -1;
  }
  // Sender reports retain the RTCP path. Only a negotiated capability may
  // enable audio/data SRTP; a decryption error never changes that mode.
  const uint8_t packet_type = static_cast<uint8_t>(data[1]);
  const bool is_rtcp = packet_type >= 192 && packet_type <= 223;
  if (enable_srtp_ && audio_data_srtp_enabled_ && !is_rtcp) {
    const int result = ProtectOutgoingPacket(data, size, protected_packet);
    if (result < 0) {
      LOG_ERROR("SRTP protect failed: {} ({})",
                SrtpEngine::ErrToStr(static_cast<srtp_err_status_t>(-result)),
                -result);
      return -1;
    }
    data = reinterpret_cast<const char*>(protected_packet.data());
    size = protected_packet.size();
  }
  return 0;
}

int IceTransportController::ProtectOutgoingPacket(
    const char* data, size_t size, std::vector<uint8_t>& protected_packet) {
  if (!data || size < 12 ||
      size > static_cast<size_t>(std::numeric_limits<int>::max() - 16)) {
    return -static_cast<int>(srtp_err_status_bad_param);
  }
  // Preserve the lifetime of the selected session across channel retirement.
  if (!dtls_ready_.load()) {
    return -static_cast<int>(srtp_err_status_no_ctx);
  }
  const auto* bytes = reinterpret_cast<const uint8_t*>(data);
  const uint32_t ssrc = (static_cast<uint32_t>(bytes[8]) << 24) |
                        (static_cast<uint32_t>(bytes[9]) << 16) |
                        (static_cast<uint32_t>(bytes[10]) << 8) | bytes[11];
  std::shared_lock protection(protection_mutex_);
  auto it = ssrc_to_srtp_sender_.find(ssrc);
  if (it == ssrc_to_srtp_sender_.end() || !it->second ||
      !it->second->valid()) {
    return -static_cast<int>(srtp_err_status_no_ctx);
  }
  protected_packet.resize(size + 16);
  std::memcpy(protected_packet.data(), data, size);
  int len = static_cast<int>(size);
  const int result = it->second->protectRtp(protected_packet.data(), &len);
  if (result == 0) {
    protected_packet.resize(static_cast<size_t>(len));
  }
  return result;
}

int IceTransportController::DecryptIncomingPacket(uint8_t* buffer, int* size,
                                                  uint32_t* out_ssrc) {
  if (!buffer || !size || *size < 12) {
    return -static_cast<int>(srtp_err_status_bad_param);
  }

  uint8_t version = (buffer[0] >> 6) & 0x03;
  if (version != 2) {
    return -static_cast<int>(srtp_err_status_bad_param);
  }

  uint32_t ssrc = (static_cast<uint32_t>(buffer[8]) << 24) |
                  (static_cast<uint32_t>(buffer[9]) << 16) |
                  (static_cast<uint32_t>(buffer[10]) << 8) |
                  (static_cast<uint32_t>(buffer[11]));
  if (out_ssrc) {
    *out_ssrc = ssrc;
  }

  if (!dtls_ready_.load()) {
    return -static_cast<int>(srtp_err_status_no_ctx);
  }
  std::shared_lock protection(protection_mutex_);
  auto it = ssrc_to_srtp_receiver_.find(ssrc);
  if (it == ssrc_to_srtp_receiver_.end() || !it->second ||
      !it->second->valid()) {
    return -static_cast<int>(srtp_err_status_no_ctx);
  }

  int len = *size;
  const int result = it->second->unprotectRtp(buffer, &len);
  if (result < 0) {
    return result;
  }

  *size = len;
  return 0;
}

int IceTransportController::OnReceiveVideoRtpPacket(
    const char* data, size_t size, uint32_t ssrc, int64_t arrival_us) {
  std::shared_lock lock(stream_receivers_mutex_);
  const auto name = ssrc_to_name_.find(ssrc);
  if (name == ssrc_to_name_.end()) return -1;
  const auto it = stream_receivers_.find(name->second);
  if (it == stream_receivers_.end() || !it->second ||
      it->second->type != StreamType::kVideo || !it->second->transceiver)
    return -1;
  return std::static_pointer_cast<VideoChannelReceive>(it->second->transceiver)
      ->OnVideoPacket(data, size, webrtc::Timestamp::Micros(arrival_us));
}

int IceTransportController::OnReceiveAudioRtpPacket(const char* data,
                                                    size_t size,
                                                    uint32_t ssrc) {
  std::shared_ptr<MediaChannel> transceiver;
  {
    std::shared_lock lock(stream_receivers_mutex_);
    auto name = ssrc_to_name_.find(ssrc);
    if (name == ssrc_to_name_.end()) return -1;
    auto it = stream_receivers_.find(name->second);
    if (it == stream_receivers_.end() || !it->second ||
        it->second->type != StreamType::kAudio) {
      return -1;
    }
    transceiver = it->second->transceiver;
  }
  // OnReceiveCompleteAudio synchronously acquires stream_receivers_mutex_.
  return transceiver ? transceiver->OnReceiveRtpPacket(data, size) : -1;
}

int IceTransportController::OnReceiveDataRtpPacket(const char* data,
                                                   size_t size, uint32_t ssrc) {
  std::shared_lock lock(stream_receivers_mutex_);
  auto name = ssrc_to_name_.find(ssrc);
  if (name == ssrc_to_name_.end()) return -1;
  auto it = stream_receivers_.find(name->second);
  if (it == stream_receivers_.end() || it->second->type != StreamType::kData) return -1;
  auto channel = it->second->transceiver;
  lock.unlock();
  return channel->OnReceiveRtpPacket(data, size);
}

int IceTransportController::OnReceiveDataAckRtpPacket(
    const char* data, size_t size, uint32_t ssrc,
    const std::string& channel_name) {
  std::shared_lock lock(stream_senders_mutex_);
  auto it = stream_senders_.find(channel_name);
  if (it == stream_senders_.end() || it->second->type != StreamType::kData) return -1;
  auto channel = it->second->transceiver;
  lock.unlock();
  return channel->OnReceiveRtpPacket(data, size);
}

void IceTransportController::OnReceiveCompleteFrame(
    std::unique_ptr<ReceivedFrame> received_frame, const std::string& channel_name,
    std::shared_ptr<DecodeReservation> reservation) {
  if (!task_queue_decode_) {
    LOG_ERROR("Decode task queue is nullptr");
    return;
  }

  std::weak_ptr<IceTransportController> weak_self = weak_from_this();
  task_queue_decode_->PostTask([weak_self, received_frame = std::move(received_frame),
                                queued = std::move(reservation), channel_name]() mutable {
    // The task queue can retain its last callable while idle.
    auto reservation = std::move(queued);
    auto self = weak_self.lock();
    if (!self) {
      return;
    }

    std::shared_ptr<MediaCodec> codec;
    std::shared_ptr<MediaChannel> transceiver;
    std::shared_ptr<StreamContext> stream_context;
    OnReceiveVideo on_receive_video = nullptr;
    std::string remote_user_id;
    void* user_data = nullptr;

    {
      std::shared_lock lock(self->stream_receivers_mutex_);
      auto it = self->stream_receivers_.find(channel_name);
      if (it == self->stream_receivers_.end() || !it->second) {
        LOG_ERROR("Failed to find stream receiver [{}]", channel_name);
        return;
      }

      auto& context = it->second;
      if (!self->CheckStreamContext(channel_name, context, StreamType::kVideo)) {
        return;
      }

      codec = context->codec;
      transceiver = context->transceiver;
      stream_context = context;
      on_receive_video = self->on_receive_video_;
      remote_user_id = self->remote_user_id_;
      user_data = self->user_data_;
    }

    if (stream_context->retired) return;
    if (self->on_receive_encoded_video_ &&
        self->video_codec_type_ == VideoCodecType::H264 && received_frame &&
        self->on_receive_encoded_video_(
            received_frame->Buffer(), received_frame->Size(),
            received_frame->CapturedTimestamp(), remote_user_id.data(),
            remote_user_id.size(), channel_name.data(), channel_name.size(),
            user_data) != 0 && transceiver) {
      transceiver->RequestKeyFrame();
    }
    // A failed decode may have left deltas in the task queue. Retire
    // older queued work only with a replacement synchronization point.
    if (!reservation->IsCurrent() ||
        (reservation->reference < reservation->backlog->reference.load() &&
         self->task_queue_decode_->CurrentTaskQueueDelayMs() >= 50)) return;
    const bool keyframe = received_frame->IsKeyFrame();
    if (!codec) {
      const bool missed_frames = stream_context->next_codec_attempt_ms != 0;
      codec = self->CreateVideoCodec(stream_context);
      if (!codec) return;
      if (missed_frames && !keyframe) {
        if (reservation->Invalidate()) transceiver->RequestKeyFrame();
        return;
      }
    }
    if (keyframe)
      stream_context->decode_inputs_without_output.store(0, std::memory_order_relaxed);
    if (stream_context->decode_inputs_without_output.fetch_add(
            1, std::memory_order_relaxed) == 0)
      stream_context->first_unanswered_decode_ms = self->clock_->CurrentTimeMs();
    const int limit = self->MaxPendingDecodes();
    if (keyframe && reservation->previously_pending >= limit &&
        reservation->backlog->pending > limit) {
      codec->RecoverAtKeyFrame();
    }
    int num_frame_returned = codec->Decode(
        std::move(received_frame),
        [weak_self, on_receive_video, remote_user_id, channel_name,
         user_data, weak_context = std::weak_ptr<StreamContext>(stream_context),
         reservation](const DecodedFrame* decoded_frame) {
          auto stream_context = weak_context.lock();
          if (!stream_context || stream_context->retired) return;
          if (!decoded_frame) {
            if (reservation->Invalidate()) {
              if (auto channel = reservation->backlog->channel.lock())
                channel->RequestKeyFrame();
            }
            return;
          }
          if (!reservation->AcceptOutput()) return;
          // Asynchronous decoders deliver here on their own thread, so keep
          // the reset atomic rather than tied to the Decode call.
          stream_context->decode_inputs_without_output.store(0, std::memory_order_relaxed);
          const int64_t decoded_us = decoded_frame->DecodedTimestamp();
          const uint64_t size = (uint64_t{decoded_frame->DecodedWidth()} << 32) |
                                decoded_frame->DecodedHeight();
          if (stream_context->decoded_size.load(std::memory_order_relaxed) != size &&
              stream_context->decoded_size.exchange(size) != size) {
            int64_t first_us = 0;
            if (stream_context->first_decode_us.compare_exchange_strong(first_us, decoded_us))
              first_us = decoded_us;
            LOG_INFO("Decoded video size: channel={} size={}x{} elapsed_ms={} received_us={}",
                     channel_name, decoded_frame->DecodedWidth(), decoded_frame->DecodedHeight(),
                     (decoded_us - first_us) / 1000, decoded_frame->ReceivedTimestamp());
          }
          int64_t last = stream_context->last_decode_us.load(std::memory_order_relaxed);
          while (decoded_us > last &&
                 !stream_context->last_decode_us.compare_exchange_weak(
                     last, decoded_us, std::memory_order_relaxed)) {}
          const int64_t gap = decoded_us - last;
          if (last > 0 && gap >= 500000) {
            auto peak = stream_context->max_decode_gap_us.load(std::memory_order_relaxed);
            while (gap > peak) {
              if (stream_context->max_decode_gap_us.compare_exchange_weak(
                      peak, gap, std::memory_order_relaxed)) {
                LOG_INFO("Decoded video gap: channel={} max_gap_ms={} received_us={} size={}x{}",
                         channel_name, gap / 1000, decoded_frame->ReceivedTimestamp(),
                         decoded_frame->DecodedWidth(), decoded_frame->DecodedHeight());
                break;
              }
            }
          }
          if (!on_receive_video) return;

          MiniRtcVideoFrame minirtc_video_frame{};
          minirtc_video_frame.data = (const char*)decoded_frame->Buffer();
          minirtc_video_frame.width = decoded_frame->DecodedWidth();
          minirtc_video_frame.height = decoded_frame->DecodedHeight();
          minirtc_video_frame.size = decoded_frame->Size();
          minirtc_video_frame.captured_timestamp = decoded_frame->CapturedTimestamp();
          minirtc_video_frame.received_timestamp = decoded_frame->ReceivedTimestamp();
          minirtc_video_frame.decoded_timestamp = decoded_frame->DecodedTimestamp();
          minirtc_video_frame.native_frame = decoded_frame->NativeFrame();
          if (!stream_context->first_decoded_frame_seen.load(std::memory_order_relaxed) &&
              !stream_context->first_decoded_frame_seen.exchange(true)) {
            if (auto owner = weak_self.lock()) {
              auto report = std::atomic_exchange(&owner->first_video_frame_,
                  std::shared_ptr<std::function<void()>>{});
              if (report) (*report)();
            }
          }
          on_receive_video(&minirtc_video_frame, remote_user_id.data(),
                           remote_user_id.size(), channel_name.data(),
                           channel_name.size(), user_data);
        });
    if (num_frame_returned < 0 && transceiver && reservation->Invalidate()) {
      LOG_WARN("Decoder failed for stream [{}], requesting key frame",
               channel_name);
      transceiver->RequestKeyFrame();
    }
    // A decoder fed only delta access units parses them, emits nothing, and
    // reports success, so no existing recovery path fires. Without this check
    // the stream stays blank until the sender's next scheduled keyframe, which
    // is up to a full GOP away. Ask for a synchronization point as soon as the
    // run of unanswered input is long enough to have produced a frame.
    if (stream_context && transceiver) {
      const int inputs_without_output =
          stream_context->decode_inputs_without_output.load(
              std::memory_order_relaxed);
      // At caret/idle rates 30 inputs can take half a minute. Require
      // multiple unanswered submissions as well as elapsed time so a
      // single normal frame after a long pause does not cause a FIR.
      const int64_t now_ms = self->clock_->CurrentTimeMs();
      if (inputs_without_output >= kInputsWithoutDecodedOutput ||
          (inputs_without_output >= 3 &&
           now_ms - stream_context->first_unanswered_decode_ms >=
               video_recovery::kDecodeOutputTimeoutMs)) {
        if (now_ms - stream_context->last_decode_stall_request_ms >=
                kDecodeStallRequestIntervalMs && reservation->Invalidate()) {
          stream_context->last_decode_stall_request_ms = now_ms;
          stream_context->decode_inputs_without_output.store(
              0, std::memory_order_relaxed);
          LOG_WARN("Decoder delivered no frame for {} inputs on stream [{}]; "
                   "requesting a key frame",
                   inputs_without_output, channel_name);
          transceiver->RequestKeyFrame();
        }
      }
    }
  });
}

void IceTransportController::OnReceiveCompleteAudio(
    const char* data, size_t size, const std::string& channel_name,
    uint16_t sequence, uint32_t timestamp, int red_distance) {
  std::shared_lock lock(stream_receivers_mutex_);
  if (!is_running_.load() || !task_queue_audio_) return;
  auto it = stream_receivers_.find(channel_name);
  if (it == stream_receivers_.end() || !it->second) {
    LOG_ERROR("Failed to find stream receiver [{}]", channel_name);
    return;
  }
  const auto& context = it->second;
  if (!CheckStreamContext(channel_name, context, StreamType::kAudio) ||
      !context->audio_jitter_buffer) return;
  if (context->audio_jitter_buffer->Insert(
          reinterpret_cast<const uint8_t*>(data), size, sequence, timestamp,
          clock_->CurrentTimeUs(), red_distance)) {
    task_queue_audio_->PostTask([this, context] { DrainAudio(context); });
  }
}

void IceTransportController::DrainAudio(
    const std::shared_ptr<StreamContext>& context) {
  // Filling a pending hole can wake us before its timer. Invalidate that
  // timer on this same serial queue so it cannot start another drain chain.
  const auto generation = ++context->audio_drain_generation;
  // Destroy stops and joins this queue before releasing codecs or callbacks.
  const auto decoder = std::static_pointer_cast<AudioDecoder>(context->codec);
  const auto deliver = [this, &context](uint8_t* pcm, int bytes) {
    if (is_running_.load())
      on_receive_audio_(reinterpret_cast<const char*>(pcm), bytes,
                        remote_user_id_.data(), remote_user_id_.size(),
                        context->name.data(), context->name.size(), user_data_);
  };
  while (is_running_.load()) {
    int64_t delay_us;
    auto packet = context->audio_jitter_buffer->Pop(clock_->CurrentTimeUs(),
                                                    &delay_us);
    if (!packet) {
      if (delay_us > 0)
        task_queue_audio_->PostDelayedHighPrecisionTask(
            [this, context, generation] {
              if (generation == context->audio_drain_generation) DrainAudio(context);
            },
            std::chrono::microseconds(delay_us));
      return;
    }
    if (packet->reset) decoder->ResetPlayout();
    if (packet->recovery) {
      decoder->DecodeMissingPacket(packet->payload.data(), packet->payload.size(),
                                   packet->sequence, packet->timestamp, deliver);
    } else {
      decoder->DecodePacket(packet->payload.data(), packet->payload.size(),
                            packet->sequence, packet->timestamp, deliver);
    }
  }
}

void IceTransportController::OnReceiveCompleteData(
    const char* data, size_t size, const std::string& channel_name) {
  if (on_receive_data_) {
    on_receive_data_(data, size, remote_user_id_.data(), remote_user_id_.size(),
                     channel_name.data(), channel_name.size(), user_data_);
  }
}

// std::string toHex(const std::vector<uint8_t>& vec) {
//   std::ostringstream oss;
//   for (uint8_t b : vec) {
//     oss << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
//         << static_cast<int>(b);
//   }
//   return oss.str();
// }

int IceTransportController::OnDtlsHandshakeDone(void* user_ptr) {
  if (!enable_srtp_ || dtls_ready_.load()) return 0;
  if (!ice_agent_ ||
      !ice_agent_->ExportSrtpKeys(local_key_, local_salt_, remote_key_,
                                  remote_salt_, offer_peer_)) {
    LOG_ERROR("Failed to export SRTP keys");
    return MiniRtcDirectSrtpKeyExportFailed;
  }
  if (!InstallSrtpSessions()) {
    LOG_ERROR("Failed to initialize SRTP sessions");
    return MiniRtcDirectSrtpInstallFailed;
  }
  dtls_ready_.store(true);
  UpdateMediaTransportState();
  return 0;
}

bool IceTransportController::InstallSrtpSessions() {
  if (local_key_.size() != 16 || local_salt_.size() != 12 ||
      remote_key_.size() != 16 || remote_salt_.size() != 12) {
    return false;
  }

  // Build all directions before publishing readiness to the sender threads.
  decltype(ssrc_to_srtp_sender_) senders;
  decltype(ssrc_to_srtp_receiver_) receivers;
  SrtpEngine::Params sender_params;
  std::memcpy(sender_params.key, local_key_.data(), 16);
  std::memcpy(sender_params.salt, local_salt_.data(), 12);
  SrtpEngine::Params receiver_params;
  std::memcpy(receiver_params.key, remote_key_.data(), 16);
  std::memcpy(receiver_params.salt, remote_salt_.data(), 12);

  auto add_sender = [&](uint32_t ssrc) {
    if (ssrc == 0 || senders.count(ssrc)) return true;
    sender_params.ssrc = ssrc;
    auto session = SrtpEngine::CreateSenderPtr(sender_params);
    if (!session || !session->valid()) return false;
    senders.emplace(ssrc, std::move(session));
    return true;
  };
  auto add_receiver = [&](uint32_t ssrc) {
    if (ssrc == 0 || receivers.count(ssrc)) return true;
    receiver_params.ssrc = ssrc;
    auto session = SrtpEngine::CreateReceiverPtr(receiver_params);
    if (!session || !session->valid()) return false;
    receivers.emplace(ssrc, std::move(session));
    return true;
  };

  {
    std::shared_lock lock(stream_senders_mutex_);
    for (const auto& [_, context] : stream_senders_) {
      if (!context || (context->type != StreamType::kVideo &&
                       !audio_data_srtp_enabled_)) continue;
      const uint32_t ssrc = context->ssrc.value_or(0);
      if (!add_sender(ssrc)) return false;
      if (context->type == StreamType::kVideo && video_rtx_enabled_ &&
          !add_sender(context->rtx_ssrc.value_or(0))) {
        return false;
      }
      // KCP ACKs return with the original data stream's SSRC, but are
      // authenticated using the remote peer's sending key.
      if (context->type == StreamType::kData && context->reliable &&
          !add_receiver(ssrc)) {
        return false;
      }
    }
  }
  {
    std::shared_lock lock(stream_receivers_mutex_);
    for (const auto& [_, context] : stream_receivers_) {
      if (!context || (context->type != StreamType::kVideo &&
                       !audio_data_srtp_enabled_)) continue;
      const uint32_t ssrc = context->ssrc.value_or(0);
      if (!add_receiver(ssrc)) return false;
      if (context->type == StreamType::kVideo &&
          !add_receiver(context->rtx_ssrc.value_or(0))) {
        return false;
      }
      // Reliable receivers send RTP-wrapped ACKs on the incoming SSRC.
      if (context->type == StreamType::kData && context->reliable &&
          !add_sender(ssrc)) {
        return false;
      }
    }
  }

  std::unique_lock protection(protection_mutex_);
  ssrc_to_srtp_sender_.swap(senders);
  ssrc_to_srtp_receiver_.swap(receivers);
  return true;
}

int IceTransportController::UpdateVideoBitrateLimit(int max_bitrate_bps) {
  if (!is_running_.load() || !task_queue_cc_ || max_bitrate_bps < 0 ||
      max_bitrate_bps > 100'000'000) return -1;
  std::weak_ptr<IceTransportController> weak = weak_from_this();
  return task_queue_cc_->PostTask([weak, max_bitrate_bps] {
    auto self = weak.lock();
    if (!self || !self->is_running_.load()) return;
    if (self->video_bitrate_limit_bps_ == max_bitrate_bps) return;
    self->video_bitrate_limit_bps_ = max_bitrate_bps;
    self->UpdateFecProtection();
    self->UpdateVideoBitrateAllocation();
  }) ? 0 : -1;
}

int IceTransportController::SetVideoSendPaused(bool paused) {
  std::unique_lock lock(stream_senders_mutex_);
  if (!is_running_.load() || !task_queue_pacer_ || !paced_sender_) return -1;
  if (video_send_paused_ == paused) return 0;

  std::vector<uint32_t> ssrcs;
  std::vector<std::shared_ptr<VideoChannelSend>> channels;
  for (auto& [name, context] : stream_senders_) {
    if (!context || context->type != StreamType::kVideo) continue;
    if (context->ssrc) ssrcs.push_back(*context->ssrc);
    if (context->rtx_ssrc) ssrcs.push_back(*context->rtx_ssrc);
    if (context->transceiver)
      channels.push_back(
          std::static_pointer_cast<VideoChannelSend>(context->transceiver));
  }
  // Serialize purge/resume with packet delivery, without waiting on a pacer
  // callback that may itself need stream_senders_mutex_. Posting under this
  // lock also preserves the order of concurrent pause/resume calls.
  if (!task_queue_pacer_->PostTask(
          [pacer = paced_sender_, paused, pause_time = webrtc_clock_->CurrentTime(),
           ssrcs = std::move(ssrcs),
           channels = std::move(channels)] {
            pacer->SetVideoSendPaused(paused, ssrcs, pause_time);
            if (paused)
              for (auto& channel : channels) channel->ResetSendState();
          })) return -1;

  video_send_paused_ = paused;
  video_frame_cadences_.clear();
  for (auto& [name, context] : stream_senders_) {
    if (!context || context->type != StreamType::kVideo) continue;
    // Invalidate queued raw frames and late asynchronous encoder callbacks,
    // even if they finish after a quick pause/resume cycle.
    context->detail_refresh.reset();
    ++context->video_settings_generation;
    context->video_rate_control.Reset();
    context->ResetStartup();
    context->video_send_diagnostics.EndAdmissionRun();
    if (!paused) {
      context->affordable_delta_fps = 0;
      context->ResetEncodedFrameRateTracking();
      context->ResetEncoderQualityTracking();
      context->ResetEncodeQueueDelayTracking();
      RequestRefresh(name, KeyframeTrigger::kResume);
    }
  }
  return 0;
}

int IceTransportController::SetAudioSendPaused(bool paused) {
  std::unique_lock lock(stream_senders_mutex_);
  if (!is_running_.load()) return -1;
  if (audio_send_paused_ == paused) return 0;
  for (auto& [name, context] : stream_senders_)
    if (context && context->type == StreamType::kAudio && context->transceiver)
      context->transceiver->SetSendPaused(paused);
  audio_send_paused_ = paused;
  return 0;
}

int IceTransportController::UpdateVideoResolution(int width, int height) {
  if (!is_running_.load() ||
      !((width == 0 && height == 0) ||
        (width >= 2 && height >= 2 && width <= 16384 && height <= 16384)))
    return -1;
  std::unique_lock lock(stream_senders_mutex_);
  const bool changed = video_resolution_width_ != width ||
                       video_resolution_height_ != height;
  video_resolution_width_ = width;
  video_resolution_height_ = height;
  for (auto& [name, context] : stream_senders_) {
    if (!context || context->type != StreamType::kVideo) continue;
    // Discard pending output at the old dimensions. The next admitted frame
    // resets adaptation with the new bound and produces a fresh keyframe.
    if (changed) {
      context->detail_refresh.reset();
      ++context->video_settings_generation;
      context->video_rate_control.Reset();
      context->desktop_frame_budget.Reset();
      context->source_width = context->source_height = 0;
      context->target_width.reset();
      context->target_height.reset();
      context->mapped_target_width.reset();
      context->mapped_target_height.reset();
    }
    // Also refresh unchanged dimensions when a paused subscription resumes.
    RequestRefresh(name, KeyframeTrigger::kViewport);
  }
  return 0;
}

int IceTransportController::UpdateVideoSettings(
    MiniRtcVideoQuality quality, int frame_rate,
    MiniRtcVideoDegradationPreference preference) {
  if (!is_running_.load() || !task_queue_encode_) return -1;
  {
    std::shared_lock lock(stream_senders_mutex_);
    // Bandwidth/audio-only subscriptions do not need an encode-queue round
    // trip. Compare actual encoder settings, since legacy settings messages
    // can change them independently of the last preview subscription.
    if (video_quality_ == quality && media_config_.max_frame_rate == frame_rate &&
        media_config_.video_degradation_preference == preference)
      return 0;
  }
  auto completion = std::make_shared<std::promise<int>>();
  auto result = completion->get_future();
  std::weak_ptr<IceTransportController> weak = weak_from_this();
  task_queue_encode_->PostTask([weak, quality, frame_rate, preference,
                                completion] {
    auto self = weak.lock();
    if (!self || !self->is_running_.load()) {
      completion->set_value(-1);
      return;
    }
    // Neither constructing nor destroying a hardware encoder may hold the
    // adaptation lock. VideoToolbox calls can wait for output callbacks which
    // acquire that lock, and a slow codec must not stall control/audio/capture.
    struct PreparedEncoder {
      std::string name;
      std::shared_ptr<StreamContext> context;
      std::shared_ptr<MediaCodec> previous;
      MediaCodecConfig config;
      std::shared_ptr<MediaCodec> codec;
      int width = 0;
      int height = 0;
      bool speed_priority = false;
      std::function<void()> apply_frame_rate_limit;
    };
    std::vector<PreparedEncoder> encoders;
    std::vector<std::shared_ptr<MediaCodec>> retired_encoders;
    std::unique_lock lock(self->stream_senders_mutex_);
    if (self->video_quality_ == quality &&
        self->media_config_.max_frame_rate == frame_rate &&
        self->media_config_.video_degradation_preference == preference) {
      completion->set_value(0);
      return;
    }
    const auto& current_config = self->media_config_;
    const bool frame_rate_only = self->video_quality_ == quality &&
        current_config.video_degradation_preference == preference;
    ResolutionAdapter adapter(quality, frame_rate, current_config.video_content_type,
                              preference, self->video_codec_type_ == VideoCodecType::H265);
    for (auto& [name, context] : self->stream_senders_) {
      if (!context || context->type != StreamType::kVideo) continue;
      auto config = current_config;
      config.max_frame_rate = frame_rate;
      config.video_degradation_preference = preference;
      config.init_width = context->target_width.value_or(config.init_width);
      config.init_height = context->target_height.value_or(config.init_height);
      config.init_bitrate = context->desired_target_bitrate.value_or(
          context->applied_target_bitrate.value_or(MINIRTC_INIT_BITRATE));
      config.average_bitrate = config.init_bitrate;
      if (context->source_width > 0 && context->source_height > 0) {
        const auto [width, height] = FitVideoResolution(
            context->source_width, context->source_height, 0, 0,
            context->encoder_limits, adapter.GetMaxPixelsForQuality());
        adapter.GetResolution(config.init_bitrate, width, height, &config.init_width,
                              &config.init_height);
      }
      config.init_bitrate = config.average_bitrate = std::min(
          config.init_bitrate, adapter.MaxMediaBitrate(config.init_width, config.init_height));
      encoders.push_back({name, context, context->codec, config});
    }
    lock.unlock();
    for (auto& prepared : encoders) {
      // Apply settings and invalidate queued frames for every display, but
      // only recreate an encoder if this display has already needed one.
      if (!prepared.previous) continue;
      if (frame_rate_only) {
        prepared.apply_frame_rate_limit =
            prepared.previous->PrepareFrameRateLimitUpdate(frame_rate);
        if (prepared.apply_frame_rate_limit) continue;
      }
      prepared.codec = VideoEncoderFactory::CreateInitializedVideoEncoder(
          self->clock_, prepared.config, self->video_codec_hardware_,
          self->video_codec_type_);
      if (!prepared.codec) {
        LOG_ERROR("Live video settings: encoder creation failed for [{}]",
                  prepared.name);
        completion->set_value(-1);
        return;
      }
      prepared.speed_priority =
          preference == MiniRtcVideoDegradationPreferenceMaintainFrameRate &&
          prepared.codec->SupportsDynamicEncodingSpeedPriority() &&
          prepared.codec->SetPrioritizeEncodingSpeedOverQuality(true) == 0;
      // NVENC and OpenH264 may only report dimensions after their first output.
      // Publish the size accepted by Init so the next frame uses the new settings.
      if (prepared.codec->GetResolution(&prepared.width, &prepared.height) != 0 ||
          prepared.width <= 0 || prepared.height <= 0) {
        std::tie(prepared.width, prepared.height) = FitVideoResolution(
            prepared.config.init_width, prepared.config.init_height, 0, 0,
            prepared.codec->GetEncoderResolutionLimits());
      }
    }
    lock.lock();
    if (!self->is_running_.load()) {
      completion->set_value(-1);
      return;
    }
    for (const auto& prepared : encoders) {
      const auto it = self->stream_senders_.find(prepared.name);
      if (it == self->stream_senders_.end() || it->second != prepared.context ||
          it->second->codec != prepared.previous) {
        completion->set_value(-1);
        return;
      }
    }
    self->media_config_.max_frame_rate = frame_rate;
    self->media_config_.video_degradation_preference = preference;
    self->video_quality_ = quality;
    self->resolution_adapter_->SetPreferences(quality, frame_rate, preference);
    self->video_frame_cadences_.clear();
    for (auto& prepared : encoders) {
      const auto& name = prepared.name;
      auto& context = prepared.context;
      context->detail_refresh.reset();
      context->admission_frame_rate.reset();
      context->desktop_frame_budget.Reset();
      context->affordable_delta_fps = 0;
      // Frames already admitted remain valid on the same encoder. Preserve
      // its reference pictures, bitrate budget and pending recovery requests.
      if (prepared.apply_frame_rate_limit) continue;
      if (prepared.previous) {
        retired_encoders.push_back(std::move(context->codec));
        context->codec = std::move(prepared.codec);
        context->encoder_limits = context->codec->GetEncoderResolutionLimits();
      }
      ++context->video_settings_generation;
      context->video_rate_control.Reset();
      context->encoding_speed_priority_enabled =
          prepared.speed_priority;
      context->encoding_speed_priority_update_generation.reset();
      context->encoding_speed_priority_update_failed = false;
      if (prepared.width > 0 && prepared.height > 0) {
        context->target_width = prepared.width;
        context->target_height = prepared.height;
      }
      context->bitrate_update_queued = false;
      context->bitrate_retry_after_ms = 0;
      context->encoder_floor = {};
      context->initial_resolution_recovery = true;
      context->native_resolution_probe_attempted = false;
      context->source_resolution_initialized_ms = self->clock_->CurrentTimeMs();
      context->last_resolution_change_ms = self->clock_->CurrentTimeMs();
      context->last_static_detail_refresh_ms = -1;
      context->ResetStartup();
      context->mapped_target_width.reset();
      context->mapped_target_height.reset();
      context->ResetPendingBandwidthMapping();
      context->ResetResolutionUpgradeProbe();
      context->ResetEncodedFrameRateTracking();
      context->ResetEncoderQualityTracking();
      context->ResetEncodeQueueDelayTracking();
      context->post_upgrade_protection_until_ms = 0;
      context->awaiting_keyframe = false;
      context->oversized_frame_retry_after_ms = 0;
      context->last_keyframe_enqueue_us.reset();
      context->last_keyframe_allocation_bps = 0;
      context->last_keyframe_resolution.reset();
      context->resolution_upgrade_network_blocked = false;
      self->RequestRefresh(name, KeyframeTrigger::kSettings);
    }
    lock.unlock();
    for (auto& prepared : encoders) {
      if (prepared.apply_frame_rate_limit) {
        prepared.apply_frame_rate_limit();
        LOG_INFO("Updated video frame-rate limit in place: stream={} fps={}",
                 prepared.name, frame_rate);
      }
    }
    encoders.clear();
    retired_encoders.clear();
    LOG_INFO("Live video settings: quality={}, fps={}, preference={}",
             static_cast<int>(quality), frame_rate,
             static_cast<int>(preference));
    completion->set_value(0);
  });
  // PostTask may reject during shutdown. Drop our promise reference so a
  // discarded task yields broken_promise rather than waiting forever.
  completion.reset();
  try {
    return result.get();
  } catch (const std::future_error&) {
    return -1;
  }
}

void IceTransportController::PopulateVideoCodecStats(
    MiniRtcNetTrafficStats& stats) {
  // Copy ownership before asking a backend for its name. Some backends query
  // their worker thread, so never hold a stream lock while doing that work.
  std::vector<std::shared_ptr<MediaCodec>> encoders, decoders;
  std::shared_ptr<MediaCodec> latest_encoder;
  std::string latest_stream;
  {
    std::shared_lock lock(stream_senders_mutex_);
    std::optional<int64_t> latest_capture;
    for (const auto& [stream, context] : stream_senders_) {
      if (!context || context->type != StreamType::kVideo) continue;
      if (context->codec) encoders.push_back(context->codec);
      if (context->last_capture_time > latest_capture) {
        latest_capture = context->last_capture_time;
        latest_encoder = context->codec;
        latest_stream = stream;
      }
    }
  }
  stats.hevc_timeout_stream[0] = '\0';
  if (latest_encoder && latest_encoder->HasPersistentHevcTimeout() &&
      latest_stream.size() < sizeof(stats.hevc_timeout_stream))
    std::snprintf(stats.hevc_timeout_stream, sizeof(stats.hevc_timeout_stream),
                  "%s", latest_stream.c_str());
  {
    std::shared_lock lock(stream_receivers_mutex_);
    for (const auto& [_, context] : stream_receivers_)
      if (context && context->type == StreamType::kVideo && context->codec)
        decoders.push_back(context->codec);
  }
  const auto names = [](const auto& codecs, bool encoding) {
    std::set<std::string> unique;
    for (const auto& codec : codecs) {
      auto name = encoding ? codec->GetEncoderName() : codec->GetDecoderName();
      if (!name.empty()) unique.insert(std::move(name));
    }
    std::string result;
    for (const auto& name : unique) {
      if (!result.empty()) result += " / ";
      result += name;
    }
    return result;
  };
  std::snprintf(stats.video_encoder, sizeof(stats.video_encoder), "%s",
                names(encoders, true).c_str());
  std::snprintf(stats.video_decoder, sizeof(stats.video_decoder), "%s",
                names(decoders, false).c_str());
}

// Each media queue serializes creation for its direction. Negotiated displays
// can receive control traffic without ever needing a local video codec.
std::shared_ptr<MediaCodec> IceTransportController::CreateVideoCodec(
    const std::shared_ptr<StreamContext>& context, int encode_width, int encode_height) {
  if (!video_codec_configured_ ||
      clock_->CurrentTimeMs() < context->next_codec_attempt_ms) {
    return nullptr;
  }

  const bool sending = context->direction == StreamDirection::kSend;
  std::shared_ptr<MediaCodec> codec;
  bool speed_priority = false;
  if (sending) {
    MediaCodecConfig config;
    {
      std::shared_lock lock(stream_senders_mutex_);
      config = media_config_;
      if (context->desired_target_bitrate.value_or(0) > 0) {
        config.init_bitrate = *context->desired_target_bitrate;
        config.average_bitrate = config.init_bitrate;
      }
      const int ceiling = resolution_adapter_->MaxMediaBitrate(encode_width, encode_height);
      config.init_bitrate = std::min(config.init_bitrate, ceiling);
      config.average_bitrate = std::min(config.average_bitrate, ceiling);
    }
    if (encode_width > 0 && encode_height > 0) {
      config.init_width = encode_width;
      config.init_height = encode_height;
    }
    codec = VideoEncoderFactory::CreateInitializedVideoEncoder(
        clock_, config, video_codec_hardware_, video_codec_type_);
    speed_priority =
        codec && config.video_degradation_preference ==
                     MiniRtcVideoDegradationPreferenceMaintainFrameRate &&
        codec->SupportsDynamicEncodingSpeedPriority() &&
        codec->SetPrioritizeEncodingSpeedOverQuality(true) == 0;
  } else {
    codec = VideoDecoderFactory::CreateInitializedVideoDecoder(
        clock_, video_codec_hardware_, video_codec_type_, native_video_output_);
  }
  if (!codec) {
    context->next_codec_attempt_ms =
        clock_->CurrentTimeMs() + kVideoCodecRetryIntervalMs;
    LOG_ERROR("Failed to initialize video {} for [{}]",
              sending ? "encoder" : "decoder", context->name);
    return nullptr;
  }
  LOG_INFO("Use video {} [{}] for [{}]", sending ? "encoder" : "decoder",
           sending ? codec->GetEncoderName() : codec->GetDecoderName(),
           context->name);
  std::unique_lock lock(sending ? stream_senders_mutex_
                                : stream_receivers_mutex_);
  if (!is_running_.load()) return nullptr;
  context->codec = codec;
  context->encoding_speed_priority_enabled = speed_priority;
  return codec;
}

int IceTransportController::ConfigureStreamCodecs(
    bool hardware_acceleration, VideoCodecType codec_type) {
  video_codec_type_ = codec_type;
  video_codec_hardware_ = hardware_acceleration;
  video_codec_configured_ = true;
  bool audio_sender_init_first_time = true;
  bool audio_receiver_init_first_time = true;

  {
    std::unique_lock lock(stream_senders_mutex_);
    for (auto& [channel_name, context] : stream_senders_) {
      if (!context) {
        LOG_ERROR("Failed to find stream sender [{}]", channel_name);
        return -1;
      }

      if (context->type != StreamType::kAudio || context->codec) continue;
      auto encoder = std::make_shared<AudioEncoder>(context->audio_content_type);
      if (encoder->Init(media_config_) != 0) {
        LOG_ERROR("Audio encoder [{}] init failed", channel_name);
        return -1;
      }
      context->codec = std::move(encoder);
      if (audio_sender_init_first_time) {
        LOG_INFO("Use audio encoder [{}]", context->codec->GetEncoderName());
        audio_sender_init_first_time = false;
      }
    }
  }

  {
    std::unique_lock lock(stream_receivers_mutex_);
    for (auto& [channel_name, context] : stream_receivers_) {
      if (!context) {
        LOG_ERROR("Failed to find stream receiver [{}]", channel_name);
        return -1;
      }
      if (context->type != StreamType::kAudio || context->codec) continue;
      auto decoder = std::make_shared<AudioDecoder>(
          48000, context->audio_receive_channels, 480);
      if (decoder->Init() != 0) {
        LOG_ERROR("Audio decoder [{}] init failed", channel_name);
        return -1;
      }
      context->codec = std::move(decoder);
      if (on_receive_audio_) {
        if (!task_queue_audio_)
          task_queue_audio_ = std::make_unique<TaskQueue>(
              "audio playout", TaskQueue::Precision::kHigh);
        context->audio_jitter_buffer = std::make_unique<AudioJitterBuffer>();
      }
      if (audio_receiver_init_first_time) {
        LOG_INFO("Create audio decoder [{}] finish",
                 context->codec->GetDecoderName());
        audio_receiver_init_first_time = false;
      }
    }
  }

  return 0;
}

int IceTransportController::CreateCodecs(rtp::PAYLOAD_TYPE video_pt,
                                         bool hardware_acceleration) {
  if (video_codec_configured_ && audio_codec_inited_) {
    return 0;
  }

  hardware_acceleration_ = hardware_acceleration;

  int ret = -1;

  if (rtp::PAYLOAD_TYPE::AV1 == video_pt) {
    // Probe independently in each factory. A GPU may decode AV1 but
    // need SVT for encoding.
    ret = ConfigureStreamCodecs(hardware_acceleration_, VideoCodecType::AV1);
  } else if (video_pt == rtp::H265) {
    ret = ConfigureStreamCodecs(hardware_acceleration_, VideoCodecType::H265);
  } else if (rtp::PAYLOAD_TYPE::H264 == video_pt) {
#if defined(_WIN32) || defined(__APPLE__) || defined(__ANDROID__) || defined(__OHOS__)
    ret = ConfigureStreamCodecs(hardware_acceleration_, VideoCodecType::H264);
#elif defined(MINIRTC_USE_VAAPI) || (USE_CUDA && !defined(__aarch64__) && !defined(__arm__))
    // Each factory probes and initializes its own direction independently.
    ret = ConfigureStreamCodecs(hardware_acceleration_, VideoCodecType::H264);
#else
    ret = ConfigureStreamCodecs(false, VideoCodecType::H264);
#endif
  }

  if (ret == 0) {
    audio_codec_inited_ = true;
  }

  return ret;
}

void IceTransportController::OnSenderReport(const SenderReport& sender_report) {
  std::shared_lock lock(stream_receivers_mutex_);
  auto name_it = ssrc_to_name_.find(sender_report.SenderSsrc());
  if (name_it == ssrc_to_name_.end()) {
    LOG_WARN("Ignoring sender report for unknown SSRC {}",
             sender_report.SenderSsrc());
    return;
  }
  auto receiver_it = stream_receivers_.find(name_it->second);
  if (receiver_it != stream_receivers_.end() && receiver_it->second &&
      receiver_it->second->transceiver) {
    receiver_it->second->transceiver->OnSenderReport(sender_report);
  }
}

void IceTransportController::OnTransportRtt(double rtt_ms) {
  if (!std::isfinite(rtt_ms) || rtt_ms < 0 || rtt_ms > 2000) return;
  // Round down so the FIR window never exceeds two measured round trips.
  fir_rtt_ms_.store(static_cast<int64_t>(rtt_ms));
  if (ice_io_statistics_) ice_io_statistics_->RecordRtt(rtt_ms);
  const int64_t receiver_rtt_ms = std::llround(rtt_ms);
  if (receiver_rtt_ms > 0) startup_rtt_ms_.store(receiver_rtt_ms);
  std::shared_lock lock(stream_receivers_mutex_);
  for (const auto& [_, context] : stream_receivers_) {
    if (context && context->type == StreamType::kVideo && context->transceiver)
      context->transceiver->OnRttUpdate(receiver_rtt_ms);
  }
}

void IceTransportController::OnTransportClockOffset(int64_t offset_us,
                                                    int64_t rtt_us) {
  std::shared_lock lock(stream_receivers_mutex_);
  for (const auto& [_, context] : stream_receivers_) {
    if (context && context->type == StreamType::kVideo && context->transceiver)
      context->transceiver->OnClockOffset(offset_us, rtt_us);
  }
}

void IceTransportController::ResetTransportClockOffset() {
  std::shared_lock lock(stream_receivers_mutex_);
  for (const auto& [_, context] : stream_receivers_) {
    if (context && context->type == StreamType::kVideo && context->transceiver)
      context->transceiver->ResetClockOffset();
  }
}

void IceTransportController::OnReceiverReport(
    const std::vector<RtcpReportBlock>& report_block_datas) {
  if (report_block_datas.empty()) return;

  // The report block source SSRC identifies the local media sender whose SR
  // produced this RTT sample. Update its RTX history directly, then share the
  // lowest valid sample with video receivers because all streams use this ICE
  // path. This gives NACK a transport RTT before it has to bootstrap from RTX.
  std::optional<int64_t> transport_rtt_ms;
  bool has_zero_rtt = false;
  {
    std::unique_lock lock(stream_senders_mutex_);
    for (const RtcpReportBlock& report_block : report_block_datas) {
      const auto sender = std::find_if(
          stream_senders_.begin(), stream_senders_.end(), [&](const auto& item) {
            return item.second && item.second->ssrc == report_block.SourceSsrc();
          });
      if (sender != stream_senders_.end() &&
          sender->second->type == StreamType::kAudio) {
        // Two losses per second at 100 packets/s. Keep protection
        // through one lost RR, then retire it even if reports stop.
        if (audio_red_negotiated_ &&
            report_block.FractionLost() >= opus_red::kLossThreshold) {
          sender->second->audio_red_distance.store(
              opus_red::DistanceFromHint(report_block.ProfileExtension()));
          sender->second->audio_red_until_ms.store(clock_->CurrentTimeMs() + 2500);
        }
        continue;
      }
      // An RR can carry recovery results before the first SR/RTT exchange.
      if (video_fec_.feedback && sender != stream_senders_.end() &&
          sender->second->type == StreamType::kVideo) {
        sender->second->fec_controller.OnRecoveryReport(
            report_block.ProfileExtension(), report_block.ExtendedHighSeqNum(),
            clock_->CurrentTimeMs());
      }
      if (!report_block.HasRtt() || report_block.LastRtt() < 0 ||
          report_block.LastRtt() > 2000) {
        continue;
      }
      if (report_block.LastRtt() == 0) {
        has_zero_rtt = true;
        continue;
      }

      transport_rtt_ms =
          transport_rtt_ms.has_value()
              ? std::min(*transport_rtt_ms, report_block.LastRtt())
              : report_block.LastRtt();
      if (sender != stream_senders_.end() &&
          sender->second->type == StreamType::kVideo &&
          sender->second->transceiver) {
        sender->second->transceiver->OnRttUpdate(report_block.LastRtt());
      }
    }
  }

  if (transport_rtt_ms.has_value()) OnTransportRtt(*transport_rtt_ms);
  // A measured zero takes precedence for FIR only. RTX and startup still
  // use the lowest positive sample from the report.
  if (has_zero_rtt) fir_rtt_ms_.store(0);
}

void IceTransportController::OnCongestionControlFeedback(
    const webrtc::rtcp::CongestionControlFeedback& feedback) {
  if (!task_queue_trans_fb_) return;
  task_queue_trans_fb_->PostTask([this, feedback]() mutable {
    webrtc::TransportFeedbackAdapter::VideoAcks acks;
    std::optional<webrtc::TransportPacketsFeedback> feedback_msg;
    {
      std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
      feedback_msg =
          transport_feedback_adapter_.ProcessCongestionControlFeedback(
              feedback, Timestamp::Micros(clock_->CurrentTimeUs()), &acks);
    }
    if (!acks.empty() && task_queue_pacer_) {
      // Serialize with the socket send callback. Even a loopback ACK cannot
      // reach the history queue before the corresponding store operation.
      std::weak_ptr<IceTransportController> weak = weak_from_this();
      task_queue_pacer_->PostTask([weak, acks = std::move(acks)]() mutable {
        auto self = weak.lock();
        if (!self || !self->is_running_.load()) return;
        std::shared_lock lock(self->stream_senders_mutex_);
        for (const auto& [_, stream] : self->stream_senders_) {
          if (!stream || stream->type != StreamType::kVideo ||
              !stream->ssrc || !stream->transceiver) continue;
          const auto it = acks.find(*stream->ssrc);
          if (it != acks.end())
            std::static_pointer_cast<VideoChannelSend>(stream->transceiver)
                ->OnPacketsAcknowledged(std::move(it->second));
        }
      });
    }
    if (feedback_msg.has_value() && task_queue_cc_) {
      task_queue_cc_->PostTask([this, feedback_msg]() mutable {
        if (controller_ && feedback_msg->route_id == cc_route_id_) {
          PostUpdates(
              controller_->OnTransportPacketsFeedback(feedback_msg.value()));
          UpdateCongestedState();
        }
      });
    }
  });
}

void IceTransportController::OnReceiveNack(
    uint32_t media_ssrc,
    const std::vector<uint16_t>& nack_sequence_numbers) {
  std::shared_lock lock(stream_senders_mutex_);
  if (video_send_paused_) return;
  for (auto& [channel_name, context] : stream_senders_) {
    if (context && context->type == StreamType::kVideo &&
        context->transceiver && context->ssrc.value_or(0) == media_ssrc) {
      context->transceiver->OnReceiveNack(nack_sequence_numbers);
      return;
    }
  }
  LOG_WARN("Ignoring NACK for unknown media SSRC {}", media_ssrc);
}

IceTransportController::PacketFeedbackRegistration
IceTransportController::RegisterPacketForFeedback(
    const webrtc::RtpPacketToSend& packet,
    const webrtc::PacedPacketInfo& pacing_info, size_t send_size) {
  PacketFeedbackRegistration registration;
  registration.send_time_ms = clock_->CurrentTimeMs();
  registration.send_size = send_size;
  const std::optional<int64_t> transport_seq =
      packet.transport_sequence_number();
  registration.tracked = transport_seq.has_value();
  if (!registration.tracked) {
    return registration;
  }

  rtc::SentPacket sent_packet;
  sent_packet.packet_id = static_cast<int>(*transport_seq);
  sent_packet.send_time_ms = registration.send_time_ms;
  sent_packet.info.included_in_feedback = true;
  sent_packet.info.included_in_allocation = true;
  sent_packet.info.packet_size_bytes = send_size;
  sent_packet.info.packet_type = rtc::PacketType::kData;

  {
    std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
    registration.fec_feedback_id = transport_feedback_adapter_.AddPacket(
        packet, pacing_info, send_size - packet.size(),
        webrtc::Timestamp::Millis(registration.send_time_ms));
    registration.sent_packet =
        transport_feedback_adapter_.ProcessSentPacket(sent_packet);
  }
  return registration;
}

void IceTransportController::RollbackPacketFeedback(
    const webrtc::RtpPacketToSend& packet,
    const PacketFeedbackRegistration& registration) {
  if (!registration.tracked) {
    return;
  }
  std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
  transport_feedback_adapter_.RemoveFecSend(registration.fec_feedback_id);
  transport_feedback_adapter_.RemovePacket(packet);
}

void IceTransportController::OnSentPacket(
    const webrtc::RtpPacketToSend& packet,
    const PacketFeedbackRegistration& registration,
    const webrtc::PacedPacketInfo& pacing_info) {
  // Match the receiver's RTP byte count, excluding SRTP and network overhead.
  using MediaType = webrtc::RtpPacketMediaType;
  const auto type = packet.packet_type();
  if (ice_io_statistics_ &&
      (type == MediaType::kVideo || type == MediaType::kRetransmission ||
       type == MediaType::kForwardErrorCorrection ||
       type == MediaType::kPadding)) {
    ice_io_statistics_->UpdateVideoOutboundBytes(
        static_cast<uint32_t>(packet.Size()));
    ice_io_statistics_->IncrementVideoOutboundRtpPacketCount();
  }

  if (registration.tracked) {
    std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
    transport_feedback_adapter_.CommitFecSend(registration.fec_feedback_id);
  }
  if (!registration.tracked) {
    LOG_WARN(
        "Sent packet without transport_sequence_number (ssrc={}, "
        "rtp_seq={}), falling back to untracked allocation.",
        packet.Ssrc(), packet.SequenceNumber());

    rtc::SentPacket sent_packet;
    sent_packet.packet_id = -1;
    sent_packet.send_time_ms = registration.send_time_ms;
    sent_packet.info.included_in_feedback = false;
    sent_packet.info.included_in_allocation = true;
    sent_packet.info.packet_size_bytes = registration.send_size;
    sent_packet.info.packet_type = rtc::PacketType::kData;

    std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
    transport_feedback_adapter_.ProcessSentPacket(sent_packet);
  }

  if (task_queue_cc_) {
    const size_t packet_size = registration.send_size;
    const webrtc::Timestamp sent_time =
        webrtc::Timestamp::Millis(registration.send_time_ms);
    const int probe_id = pacing_info.probe_cluster_id;
    const bool is_video = type == MediaType::kVideo;
    const auto sent_packet = registration.sent_packet;
    task_queue_cc_->PostTask([this, packet_size, sent_time, probe_id, is_video,
                              sent_packet] {
      if (controller_ && sent_packet && sent_packet->route_id == cc_route_id_) {
        controller_->OnSentPacket(packet_size, sent_time, probe_id, is_video,
                                  sent_packet->data_in_flight);
      }
    });
  }
}

void IceTransportController::PostUpdates(
    webrtc::NetworkControlUpdate update,
    std::optional<webrtc::TimeDelta> route_burst) {
  if (update.congestion_window) {
    congestion_window_size_ = *update.congestion_window;
    UpdateCongestedState();
  }

  if (update.target_rate) {
    {
      std::unique_lock lock(stream_senders_mutex_);
      cwnd_reduce_ratio_ = update.target_rate->cwnd_reduce_ratio;
      video_network_estimate_ = update.target_rate->network_estimate;
    }
    available_transport_bitrate_ = std::max<int64_t>(0, update.target_rate->target_rate.bps());
    target_bitrate_ = available_transport_bitrate_;
  }
  UpdateFecProtection();

  // Audio bypasses video pacing. Refresh the original GCC limits when only
  // the audio reserve changes, then apply it once, including on route changes.
  if (!update.pacer_config && controller_ &&
      applied_audio_reserve_bps_ != audio_reserve_bps_)
    update.pacer_config = controller_->GetPacingRates(webrtc_clock_->CurrentTime());
  if (update.pacer_config && paced_sender_) {
    applied_audio_reserve_bps_ = audio_reserve_bps_;
    auto& config = *update.pacer_config;
    const auto reserve = std::min(config.data_window / 2,
        DataRate::BitsPerSec(audio_reserve_bps_) * config.time_window);
    config.data_window -= reserve;
    config.pad_window -= std::min(config.pad_window, reserve);
  }
  if (route_burst && paced_sender_) {
    paced_sender_->ApplyRouteChange(webrtc_clock_->CurrentTime(), *route_burst,
                                    update.pacer_config);
  } else if (update.pacer_config && task_queue_pacer_ && paced_sender_) {
    const DataRate data_rate = update.pacer_config->data_rate();
    const DataRate pad_rate = update.pacer_config->pad_rate();
    const auto max_burst_size = update.pacer_config->max_burst_size;
    const auto max_hold_back_window =
        update.pacer_config->max_hold_back_window;
    task_queue_pacer_->PostTask(
        [this, data_rate, pad_rate, max_burst_size, max_hold_back_window]() {
          if (max_burst_size) {
            paced_sender_->SetMaxBurstSize(*max_burst_size);
          }
          if (max_hold_back_window) {
            paced_sender_->SetMaxHoldBackWindow(*max_hold_back_window);
          }
          paced_sender_->SetPacingRates(data_rate, pad_rate);
        });
  }

  if (!update.probe_cluster_configs.empty() && task_queue_pacer_ &&
      paced_sender_) {
    auto probe_cluster_configs = std::move(update.probe_cluster_configs);
    task_queue_pacer_->PostTask([this, probe_cluster_configs = std::move(
                                           probe_cluster_configs)]() mutable {
      paced_sender_->CreateProbeClusters(std::move(probe_cluster_configs));
    });
  }

  // A stable estimate need not produce another target-rate notification.
  // Advance confirmation timers on regular controller ticks as well.
  if (video_network_estimate_) {
    std::unique_lock lock(stream_senders_mutex_);
    if (!stream_senders_.empty()) {
      // Resolution decisions use the same media budget as encoder updates.
      const int64_t activity_time_ms = clock_->CurrentTimeMs();
      const auto has_recent_video_output = [&](const std::shared_ptr<StreamContext>& context) {
        return context && context->type == StreamType::kVideo &&
               IsStreamActive(*context, activity_time_ms, /*include_capture=*/false);
      };
      // Allocate bandwidth to video channels
      if (std::any_of(stream_senders_.begin(), stream_senders_.end(),
                      [&](const auto& item) { return has_recent_video_output(item.second); })) {
        const auto& network_estimate = *video_network_estimate_;
        const bool maintain_frame_rate =
            media_config_.video_degradation_preference ==
            MiniRtcVideoDegradationPreferenceMaintainFrameRate;
        const bool allow_spatial_downgrade =
            media_config_.video_degradation_preference !=
            MiniRtcVideoDegradationPreferenceMaintainResolution;
        const bool is_screen_content =
            media_config_.video_content_type ==
            MiniRtcVideoContentTypeScreenContent;
        const int64_t network_rtt_ms =
            network_estimate.round_trip_time.IsFinite()
                ? network_estimate.round_trip_time.ms()
                : std::numeric_limits<int64_t>::max();
        const bool static_alr =
            VideoAdaptationPolicy::IsStaticContentCandidate(
                is_screen_content, network_estimate.in_alr,
                network_estimate.loss_rate_ratio, network_rtt_ms);
        const bool static_content_network_critical =
            VideoAdaptationPolicy::IsStaticContentNetworkCritical(
                network_estimate.loss_rate_ratio, network_rtt_ms);
        for (auto& [channel_name, context] : stream_senders_) {
          if (!has_recent_video_output(context) || !context->codec ||
              context->startup.pixel_limit) {
            continue;
          }
          const int sub_target_bitrate = static_cast<int>(context->fec_protection.media_bitrate_bps);

          int source_width = context->source_width;
          int source_height = context->source_height;
          // A viewport change clears these dimensions until the next captured
          // frame. Do not query the codec under stream_senders_mutex_: Encode
          // can be waiting for an output callback that needs this same lock.
          if (source_width <= 0 || source_height <= 0) {
            continue;
          }

          const int64_t now_ms = clock_->CurrentTimeMs();
          context->resolution_upgrade_network_blocked =
              allow_spatial_downgrade && is_screen_content &&
              static_content_network_critical;
          // An on-demand desktop can be idle even between ALR estimates.
          // Require recent small delta frames as well as sparse captures: a
          // backlogged encoder or a slowly updating video is not a still page.
          bool idle_detail = false;
          if (resolution_adapter_->IsHighDetailBalancedHevc() &&
              !static_content_network_critical && context->frame_admission_metrics_ready &&
              context->measured_capture_input_frame_rate > 0 &&
              context->measured_capture_input_frame_rate <= 15) {
            const size_t max_delta = context->video_rate_control.max_delta_frame_bytes(now_ms);
            idle_detail = max_delta > 0 &&
                max_delta < static_cast<size_t>(std::max(0, sub_target_bitrate) / (8 * 30)) &&
                context->video_rate_control.encoded_bitrate_bps(now_ms) < sub_target_bitrate / 4;
          }
          const bool static_content_candidate = static_alr || idle_detail;
          const bool was_frozen = context->freeze_resolution;
          if (!context->static_content_candidate_initialized ||
              context->static_content_candidate != static_content_candidate) {
            context->static_content_candidate = static_content_candidate;
            context->static_content_candidate_initialized = true;
            context->static_content_candidate_since_ms = now_ms;
          }

          const int64_t candidate_duration_ms =
              now_ms - context->static_content_candidate_since_ms;
          if (!context->freeze_resolution && static_content_candidate &&
              candidate_duration_ms >=
                  VideoAdaptationPolicy::kStaticContentEnterHoldMs) {
            context->freeze_resolution = true;
          } else if (context->freeze_resolution &&
                     (!is_screen_content ||
                      static_content_network_critical)) {
            // Severe loss or RTT deterioration overrides the exit hold. Small
            // estimate movements use the normal hysteresis below so a static
            // desktop does not oscillate between native and mapped sizes.
            context->freeze_resolution = false;
          } else if (context->freeze_resolution &&
                     !static_content_candidate &&
                     candidate_duration_ms >=
                         VideoAdaptationPolicy::
                             kStaticContentExitHoldMs) {
            context->freeze_resolution = false;
          }

          int target_width = -1;
          int target_height = -1;
          if (resolution_adapter_->GetResolution(
                  sub_target_bitrate, source_width, source_height,
                  &target_width, &target_height) != 0) {
            continue;
          }
          context->ApplyEncoderFloor(target_width, target_height);
          // Do not apply a bandwidth downgrade while static-content entry is
          // being confirmed. This avoids a downgrade immediately followed by
          // a quality restoration and a forced key frame.
          if (!allow_spatial_downgrade && !context->freeze_resolution &&
              static_content_candidate) {
            continue;
          }

          if (context->freeze_resolution && allow_spatial_downgrade) {
            // Low traffic must not lower a static desktop's recovery ceiling.
            // A sustained higher estimate can still raise it below, including
            // estimates learned from probing while application-limited.
            const int current_width =
                context->target_width.value_or(source_width);
            const int current_height =
                context->target_height.value_or(source_height);
            if (!context->mapped_target_width.has_value() ||
                !context->mapped_target_height.has_value()) {
              context->mapped_target_width = current_width;
              context->mapped_target_height = current_height;
            }

            if (!was_frozen) {
              LOG_INFO(
                  "Hold static-content bandwidth downgrades: channel={} "
                  "policy={} current={}x{} recovery_ceiling={}x{}",
                  channel_name,
                  maintain_frame_rate ? "frame_rate" : "balanced",
                  current_width, current_height,
                  context->mapped_target_width.value(),
                  context->mapped_target_height.value());
            }
          }

          // A still page needs one sharp refresh, even when its capture rate
          // cannot qualify a moving-video upgrade. Let the stream settle
          // after a rollback before trying another upgrade.
          const bool refresh_detail = idle_detail && !context->awaiting_keyframe &&
              !context->resolution_upgrade_probe_active &&
              now_ms >= context->next_resolution_upgrade_probe_ms &&
              (context->last_static_detail_refresh_ms < 0 ||
               now_ms - context->last_static_detail_refresh_ms >= 15000);
          if (context->freeze_resolution && (!allow_spatial_downgrade || refresh_detail)) {
            if (refresh_detail && paced_sender_) {
              const auto backlog = paced_sender_->GetVideoBacklog();
              if (backlog.keyframe_ssrc ||
                  std::max(backlog.remaining, backlog.oldest) > TimeDelta::Millis(20))
                continue;
            }
            // Quality-priority static content can use the selected quality
            // ceiling even when its instantaneous bitrate is low. Still respect
            // Low/Medium caps instead of unconditionally restoring native.
            int quality_width = -1;
            int quality_height = -1;
            if (resolution_adapter_->GetResolution(
                    std::numeric_limits<int>::max(), source_width,
                    source_height, &quality_width, &quality_height) != 0) {
              continue;
            }

            context->mapped_target_width = quality_width;
            context->mapped_target_height = quality_height;
            context->ResetPendingBandwidthMapping();

            const bool use_native =
                static_cast<int64_t>(quality_width) * quality_height >=
                static_cast<int64_t>(source_width) * source_height;
            const bool target_changed =
                use_native
                    ? context->target_width.has_value()
                    : (!context->target_width.has_value() ||
                       !context->target_height.has_value() ||
                       context->target_width.value() != quality_width ||
                       context->target_height.value() != quality_height);
            if (target_changed) {
              if (refresh_detail) context->last_static_detail_refresh_ms = now_ms;
              if (use_native) {
                context->target_width.reset();
                context->target_height.reset();
              } else {
                context->target_width = quality_width;
                context->target_height = quality_height;
              }
              context->last_resolution_change_ms = now_ms;
              context->ResetEncodedFrameRateTracking();
              context->ResetEncoderQualityTracking();
              context->ResetEncodeQueueDelayTracking();
              context->post_upgrade_protection_until_ms = 0;
              LOG_INFO(
                  "Static-content resolution: channel={} target={}x{} native={}x{}",
                  channel_name, use_native ? source_width : quality_width,
                  use_native ? source_height : quality_height, source_width,
                  source_height);
            } else if (!was_frozen) {
              LOG_INFO("Freeze resolution for static content: channel={}",
                       channel_name);
            }
            continue;
          }

          if (was_frozen && !context->freeze_resolution) {
            LOG_INFO(
                "Leave static-content resolution hold: channel={} reason={}",
                channel_name,
                !is_screen_content
                    ? "content_type"
                    : (static_content_network_critical
                           ? "network_conditions"
                           : "alr_exit_hysteresis"));
            context->ResetPendingBandwidthMapping();
            // Until a new non-ALR bandwidth ceiling is stable, prevent an
            // encode-time upgrade from using the optimistic static ceiling.
            context->mapped_target_width =
                context->target_width.value_or(source_width);
            context->mapped_target_height =
                context->target_height.value_or(source_height);
          }

          const int ceiling_width = context->mapped_target_width.value_or(
              context->target_width.value_or(source_width));
          const int ceiling_height = context->mapped_target_height.value_or(
              context->target_height.value_or(source_height));
          const int64_t ceiling_area =
              static_cast<int64_t>(ceiling_width) * ceiling_height;
          const bool raising_ceiling =
              static_cast<int64_t>(target_width) * target_height > ceiling_area;
          if (raising_ceiling && context->resolution_upgrade_network_blocked) {
            context->ResetPendingBandwidthMapping();
            continue;
          }
          if (allow_spatial_downgrade &&
              (context->freeze_resolution || static_content_candidate) &&
              !raising_ceiling) {
            context->ResetPendingBandwidthMapping();
            continue;
          }

          // Confirm the full bandwidth-supported ceiling once. Actual size
          // changes remain bounded by encode-time probes, so imposing a second
          // spatial ladder here only delays recovery. Mild static-candidate
          // changes must not reset confirmation while bandwidth still supports
          // the pending size; severe network pressure is handled above.
          const int64_t candidate_area =
              static_cast<int64_t>(target_width) * target_height;
          const int64_t pending_area =
              static_cast<int64_t>(context->pending_mapped_width.value_or(0)) *
              context->pending_mapped_height.value_or(0);
          const bool candidate_supported =
              pending_area > 0 &&
              (raising_ceiling
                   ? pending_area > ceiling_area &&
                         candidate_area >= pending_area
                   : (is_screen_content ? pending_area <= ceiling_area
                                        : context->pending_mapped_width == target_width &&
                                          context->pending_mapped_height == target_height));
          if (!candidate_supported) {
            context->ResetPendingBandwidthMapping();
            context->pending_mapped_width = target_width;
            context->pending_mapped_height = target_height;
            context->mapping_stability_count = 1;
            context->pending_mapped_since_ms = now_ms;
            if (raising_ceiling) {
              context->pending_mapped_candidates.push_back(
                  {target_width, target_height, now_ms});
            }
            continue;
          }

          const int64_t increase_hold_ms =
              VideoAdaptationPolicy::kBandwidthMappingIncreaseStabilityMs;
          if (raising_ceiling) {
            auto& candidates = context->pending_mapped_candidates;
            int64_t supported_since_ms = now_ms;
            // Keep the original confirmation start while tracking which
            // higher sizes have remained supported. A brief spike disappears
            // on a retreat without erasing the lower candidate's progress.
            while (!candidates.empty() &&
                   static_cast<int64_t>(candidates.back().width) *
                           candidates.back().height >
                       candidate_area) {
              // A larger supported size also proves support for this smaller
              // one; carry that history through a partial retreat.
              supported_since_ms = candidates.back().since_ms;
              candidates.pop_back();
            }
            if (candidates.empty() || candidates.back().width != target_width ||
                candidates.back().height != target_height) {
              candidates.push_back(
                  {target_width, target_height, supported_since_ms});
            }
            // The front is the largest size supported throughout the recent
            // hold window. Older, smaller entries no longer affect admission.
            while (candidates.size() > 1 &&
                   now_ms - candidates[1].since_ms >= increase_hold_ms) {
              candidates.pop_front();
            }
          }

          if (!raising_ceiling && candidate_area > pending_area) {
            // Use the least aggressive decrease supported throughout the
            // confirmation window, even if the estimate changes every tick.
            context->pending_mapped_width = target_width;
            context->pending_mapped_height = target_height;
          }

          ++context->mapping_stability_count;
          // Do not turn a momentary clean-path bandwidth estimate into a
          // repeated spatial/keyframe reset. Real loss, sustained latency or
          // pacer pressure retains the existing shorter confirmation window.
          const bool quiet_screen_downscale =
              !raising_ceiling && candidate_area < ceiling_area &&
              is_screen_content &&
              media_config_.video_degradation_preference ==
                  MiniRtcVideoDegradationPreferenceBalanced &&
              network_estimate.loss_rate_ratio == 0 &&
              network_rtt_ms > 0 &&
              network_rtt_ms <= VideoAdaptationPolicy::kStaticContentMaxRttMs &&
              controller_ && !controller_->IsOverusing() &&
              !is_congested_.load() && cwnd_reduce_ratio_ <= 0.01 &&
              paced_sender_ &&
              paced_sender_->ExpectedQueueTime() <
                  TimeDelta::Millis(kDesktopFrameAdmissionQueueMs) &&
              paced_sender_->OldestPacketWaitTime() <
                  TimeDelta::Millis(kDesktopPacerQueueLimitMs);
          if (!VideoAdaptationPolicy::IsBandwidthMappingStable(
                  now_ms, context->pending_mapped_since_ms,
                  quiet_screen_downscale)) {
            continue;
          }

          if (raising_ceiling) {
            const auto& supported = context->pending_mapped_candidates.front();
            const bool latest_still_confirming =
                candidate_area >
                static_cast<int64_t>(supported.width) * supported.height;
            // A late increase may extend confirmation by at most one short
            // window. Continuous growth must not postpone all upgrades.
            if (latest_still_confirming &&
                now_ms - context->pending_mapped_since_ms <
                    VideoAdaptationPolicy::kBandwidthMappingStabilityMs +
                        increase_hold_ms) {
              continue;
            }
            target_width = supported.width;
            target_height = supported.height;
          } else {
            target_width = *context->pending_mapped_width;
            target_height = *context->pending_mapped_height;
          }
          context->mapped_target_width = target_width;
          context->mapped_target_height = target_height;
          context->ResetPendingBandwidthMapping();

          const int current_width =
              context->target_width.value_or(source_width);
          const int current_height =
              context->target_height.value_or(source_height);
          const int64_t current_area =
              static_cast<int64_t>(current_width) * current_height;
          const int64_t target_area =
              static_cast<int64_t>(target_width) * target_height;
          if (VideoAdaptationPolicy::ShouldApplyBandwidthResolutionDowngrade(
                  allow_spatial_downgrade && !context->freeze_resolution &&
                      !static_content_candidate,
                  now_ms, context->source_resolution_initialized_ms,
                  context->last_resolution_change_ms, current_area,
                  target_area)) {
            // Network estimates cap the spatial ladder but only move one rung
            // at a time. Frame admission and the bounded pacer protect latency
            // while the estimate is confirmed.
            int downgrade_width = target_width;
            int downgrade_height = target_height;
            const auto next_resolution =
                resolution_adapter_->GetNextLowerResolution(
                    current_width, current_height, source_width,
                    source_height);
            if (next_resolution.first > 0 && next_resolution.second > 0) {
              const int64_t next_area =
                  static_cast<int64_t>(next_resolution.first) *
                  next_resolution.second;
              if (next_area >= target_area) {
                downgrade_width = next_resolution.first;
                downgrade_height = next_resolution.second;
              }
            }
            LOG_INFO(
                "Bandwidth resolution downgrade: channel={} bitrate={} mapped={}x{} {}x{} -> {}x{}",
                channel_name, sub_target_bitrate, target_width, target_height,
                current_width, current_height, downgrade_width,
                downgrade_height);
            context->target_width = downgrade_width;
            context->target_height = downgrade_height;
            context->last_resolution_change_ms = now_ms;
            context->encode_exceed_count = 0;
            context->encode_below_threshold_count = 0;
            context->ClearResolutionUpgradeProbe();
            context->ResetEncodedFrameRateTracking();
            context->ResetEncoderQualityTracking();
            context->ResetEncodeQueueDelayTracking();
            context->post_upgrade_protection_until_ms = 0;
          }
        }
      }
    }
    UpdateControlState();
  }

  // Stream activity can change while the network estimate stays constant.
  // Publish the latest desired per-stream allocation on every controller
  // update; the encode queue coalesces stale targets and applies the newest.
  UpdateVideoBitrateAllocation();
}

void IceTransportController::ResetFecAdaptation(bool reset_feedback) {
  if (reset_feedback) {
    std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
    transport_feedback_adapter_.ResetFecFeedback();
  }
  fec_feedback_snapshots_.clear();
  fec_snapshot_ms_ = -1;
  std::unique_lock lock(stream_senders_mutex_);
  for (const auto &item : stream_senders_) {
    if (!item.second)
      continue;
    item.second->fec_controller.Reset();
    item.second->desktop_frame_budget.Reset();
    item.second->audio_red_until_ms.store(0);
    if (item.second->type == StreamType::kAudio && item.second->transceiver)
      std::static_pointer_cast<AudioChannelSend>(item.second->transceiver)
          ->SetRedDistance(0);
  }
}

void IceTransportController::UpdateFecProtection() {
  if (!task_queue_pacer_ || !paced_sender_)
    return;
  const int64_t now_ms = clock_->CurrentTimeMs();
  const int64_t rtt_ms =
      video_network_estimate_ &&
              video_network_estimate_->round_trip_time.IsFinite()
          ? std::clamp<int64_t>(video_network_estimate_->round_trip_time.ms(),
                                0, 2000)
          : 0;
  const bool new_snapshot =
      fec_snapshot_ms_ < 0 || now_ms - fec_snapshot_ms_ >= 200;
  if (new_snapshot) {
    std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
    fec_feedback_snapshots_ =
        transport_feedback_adapter_.FecFeedback(now_ms, rtt_ms);
    fec_snapshot_ms_ = now_ms;
  }
  const auto backlog = paced_sender_->GetVideoBacklog();
  const int64_t queue_ms = std::max(backlog.remaining, backlog.oldest).ms();
  const auto mode = video_fec_.enabled ? fec_mode_.load() : FecMode::kOff;
  const bool log = fec_log_ms_ < 0 || now_ms - fec_log_ms_ >= 5000;
  bool publish = false;
  int64_t media_total = 0, fec_total = 0;
  int64_t rtx_limit = 0, rtx_reserved = 0;
  int probe_limit = video_bitrate_limit_bps_;
  {
    std::unique_lock lock(stream_senders_mutex_);
    const uint64_t version = ++fec_config_version_;
    int videos = 0, audio = 0;
    audio_reserve_bps_ = 0;
    int64_t total_media_demand = 0;
    int64_t sent_media = 0, sent_protection = 0;
    // A common one-second measurement window tracks proportions, not stale
    // absolute peaks. A target decrease immediately scales all allocations.
    for (const auto& [_, snapshot] : fec_feedback_snapshots_) {
      sent_media += snapshot.sent_bps[static_cast<size_t>(FecPacketKind::kMedia)];
      sent_protection +=
          snapshot.sent_bps[static_cast<size_t>(FecPacketKind::kRepair)] +
          snapshot.sent_bps[static_cast<size_t>(FecPacketKind::kRtx)];
    }
    const double protection_fraction = sent_media + sent_protection > 0
        ? double(sent_protection) / (sent_media + sent_protection) : 0;
    for (const auto &item : stream_senders_) {
      const auto &c = item.second;
      if (!c || !IsStreamActive(*c, now_ms))
        continue;
      if (c->type == StreamType::kVideo) {
        ++videos;
        total_media_demand += resolution_adapter_->MaxMediaBitrate(c->source_width, c->source_height);
      }
      if (c->type == StreamType::kAudio) {
        ++audio;
        // Reserve the Opus payload plus headers for 100 RTP packets/s.
        audio_reserve_bps_ += 32000 + AudioEncoder::kBitratePerChannel *
                                          AudioEncoder::Channels(c->audio_content_type);
      }
    }
    if (audio_red_negotiated_) {
      // Audio bypasses the video pacer. Reserve RED in both the encoder
      // and pacer budgets, and leave room for the original audio first.
      const int64_t protected_audio = audio_reserve_bps_ +
                                      int64_t(audio) * opus_red::kExtraBps;
      for (const auto& [_, c] : stream_senders_) {
        if (!c || c->type != StreamType::kAudio || !c->transceiver) continue;
        const bool protect = now_ms < c->audio_red_until_ms.load() &&
                             target_bitrate_ >= 2 * protected_audio &&
                             IsStreamActive(*c, now_ms);
        std::static_pointer_cast<AudioChannelSend>(c->transceiver)
            ->SetRedDistance(protect ? c->audio_red_distance.load() : 0);
        if (protect) audio_reserve_bps_ += opus_red::kExtraBps;
      }
    }
    // React to a new desktop burst faster than the one-second FEC history.
    // Control packets and audio/RED bypass the video pacer. Account for them
    // once, even if both the measured rate and the audio reserve include RED.
    if (traffic_sample_ms_ < 0) traffic_sample_ms_ = now_ms;
    const int64_t elapsed = now_ms - traffic_sample_ms_;
    if (elapsed >= 100) {
      const auto sample = [elapsed](std::atomic<uint64_t>& bytes) -> int64_t {
        return bytes.exchange(0, std::memory_order_relaxed) * 8000 / elapsed;
      };
      audio_bps_ = std::max(sample(audio_bytes_), audio_bps_ * 3 / 4);
      control_bps_ = std::max(sample(control_bytes_), control_bps_ * 3 / 4);
      paced_bps_ = sample(paced_bytes_);
      if (paced_bps_) last_paced_ms_ = now_ms;
      traffic_sample_ms_ = now_ms;
    }
    const bool idle = queue_ms == 0 && paced_bytes_.load(std::memory_order_relaxed) == 0 &&
        (last_paced_ms_ < 0 || now_ms - last_paced_ms_ >= 350);
    // Video overuse can outlive the last frame. While idle, keep the GCC
    // limit in that case without indefinitely pausing file transfers.
    const bool overuse = controller_->IsOverusing() || cwnd_reduce_ratio_ >= 0.1;
    const bool pressure = !media_transport_ready_.load() || is_congested_.load() ||
                          (!idle && overuse);
    const int64_t audio_budget = std::max(audio_reserve_bps_, audio_bps_);
    const int64_t priority = audio_budget + control_bps_;
    // Video GCC can be application-limited even while the desktop is active.
    // Only a verified, healthy LAN path may probe alongside video.
    const bool direct_lan =
        host_direct_path_state_.load(std::memory_order_acquire) == 1;
    auto file_probe = BulkPacer::ProbeMode::kNone;
    if (!overuse &&
        (idle || (direct_lan && controller_->IsLanDirectLowLatencyActive()))) {
      // A viewer may send input or audio without sending video. Guard its
      // existing idle probes too, so uploads leave room for those packets.
      file_probe = direct_lan && (!idle || priority > 0)
                       ? BulkPacer::ProbeMode::kGuarded
                       : BulkPacer::ProbeMode::kIdle;
    }
    const size_t overhead = network_overhead_bytes_.load() +
        (enable_srtp_ && audio_data_srtp_enabled_ ? 16 : 0);
    const auto file_reserve = bulk_pacer_->Allocate(
        target_bitrate_, audio_budget, control_bps_,
        std::max(sent_media + sent_protection, paced_bps_),
        file_probe, queue_ms, pressure, overhead);
    // A short burst of control messages must not consume the entire
    // following second of the encoder's budget.
    const int64_t other = std::max(audio_reserve_bps_,
        std::min<int64_t>(priority + file_reserve, target_bitrate_ / 2));
    // Bound padding probes by the active displays, with room for repair and
    // RTP overhead. Preserve the negotiated aggregate DeskHub limit.
    if (videos && media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent) {
      const int demand = static_cast<int>(std::min<int64_t>(kMaxScreenNetworkBitrateBps,
          total_media_demand * 5 / 4 + other));
      probe_limit = probe_limit > 0 ? std::min(probe_limit, demand) : demand;
    }
    int64_t video_budget = std::max<int64_t>(0, target_bitrate_ - other);
    const int limit = video_bitrate_limit_bps_;
    if (limit > 0) video_budget = std::min<int64_t>(video_budget, limit);
    const int64_t share = video_budget / std::max(1, videos);
    for (const auto &item : stream_senders_) {
      const auto &c = item.second;
      if (!c || c->type != StreamType::kVideo || !c->transceiver)
        continue;
      const uint32_t ssrc = c->ssrc.value_or(0), rtx = c->rtx_ssrc.value_or(0);
      FecNetworkSnapshot network;
      network.now_ms = now_ms;
      network.rtt_ms = rtt_ms;
      network.queue_ms = queue_ms;
      network.transport_bps = target_bitrate_;
      network.rtx_available = video_rtx_enabled_ && rtx != 0;
      network.congested =
          is_congested_.load() || !media_transport_ready_.load();
      auto feedback = fec_feedback_snapshots_.find(ssrc);
      if (feedback != fec_feedback_snapshots_.end())
        network.feedback = feedback->second;
      FecProtectionConfig config;
      const bool active = IsStreamActive(*c, now_ms);
      if (active) {
        c->fec_last_active_ms = now_ms;
        config = c->fec_controller.Update(mode, network);
        config.span_window_ms = video_fec_.span && !config.keyframe_only
                                    ? FecSpanWindowMs(rtt_ms) : 0;
        config.interleave = video_fec_.interleave;
        config = AllocateFecBudget(config, share,
                                   network.feedback.payload_fraction,
                                   protection_fraction);
        config.media_bitrate_bps = std::min<int64_t>(config.media_bitrate_bps,
            resolution_adapter_->MaxMediaBitrate(c->source_width, c->source_height));
        // A rate cut can delay an in-flight keyframe. Extend the probe
        // guard while it drains without invalidating its reference chain.
        if (ssrc && ssrc == backlog.keyframe_ssrc && now_ms < c->startup.recovery_until_ms &&
            now_ms + 75 >= c->startup.settle_until_ms) {
          c->startup.settle_until_ms = now_ms + DesktopStartup::kProbeGuardMs;
          HoldStartupProbes(DesktopStartup::kProbeGuardMs);
        }
        media_total += config.media_bitrate_bps;
        fec_total += config.fec_bitrate_bps;
        rtx_reserved += config.rtx_bitrate_bps;
      } else {
        config.source_ratio = 0;
        config.fec_bitrate_bps = 0;
        if (c->fec_last_active_ms >= 0 &&
            now_ms - c->fec_last_active_ms > 1000) {
          c->fec_controller.Reset();
          c->fec_last_active_ms = -1;
        }
      }
      config.version = version;
      c->fec_protection = config;
      if (log && active) {
        const auto auxiliary = fec_feedback_snapshots_.find(rtx);
        const int64_t sent_repairs =
            auxiliary == fec_feedback_snapshots_.end()
                ? 0
                : auxiliary->second
                      .sent_bps[static_cast<size_t>(FecPacketKind::kRepair)];
        const int64_t sent_rtx =
            auxiliary == fec_feedback_snapshots_.end()
                ? 0
                : auxiliary->second
                      .sent_bps[static_cast<size_t>(FecPacketKind::kRtx)];
        LOG_DEBUG("FEC control: stream={} mode={} reason={} samples={} loss={} "
                 "rtt={} queue={} feedback_age={} ratio={} media_bps={} "
                 "fec_bps={} rtx_bps={} sent_media_bps={} sent_fec_bps={} "
                 "sent_rtx_bps={} protection_fraction={}",
                 item.first, int(mode), FecDecisionName(config.reason),
                 network.feedback.samples, network.feedback.loss_rate(), rtt_ms,
                 queue_ms,
                 network.feedback.last_feedback_ms < 0
                     ? -1
                     : now_ms - network.feedback.last_feedback_ms,
                 config.source_ratio, config.media_bitrate_bps,
                 config.fec_bitrate_bps,
                 config.rtx_bitrate_bps,
                 network.feedback
                     .sent_bps[static_cast<size_t>(FecPacketKind::kMedia)],
                 sent_repairs, sent_rtx, protection_fraction);
      }
      // Drain diagnostics even when no encoder output is considered active;
      // otherwise a fully starved stream would hide the rejection interval.
      if (log) {
        const auto snapshot = c->video_send_diagnostics.Take(now_ms);
        for (size_t kind = 0; kind < snapshot.frames.size(); ++kind) {
          const auto& timing = snapshot.frames[kind];
          if (!timing.encoded && !timing.first_packet.count &&
              !timing.last_packet.count) continue;
          LOG_DEBUG("Video send timing: stream={} frame={} interval_ms={} "
                    "encoded={} first_sent={} completed={} "
                    "encode_to_first_total_ms={} encode_to_first_max_ms={} "
                    "encode_to_last_total_ms={} encode_to_last_max_ms={} "
                    "send_span_total_ms={} send_span_max_ms={}",
                    item.first, kind ? "key" : "delta", snapshot.interval_ms,
                    timing.encoded, timing.first_packet.count,
                    timing.last_packet.count, timing.first_packet.total_ms,
                    timing.first_packet.max_ms, timing.last_packet.total_ms,
                    timing.last_packet.max_ms, timing.serialization.total_ms,
                    timing.serialization.max_ms);
        }
        if (snapshot.rejected) {
          const auto& sample = snapshot.at_longest_wait;
          LOG_INFO("Video admission blocked: stream={} interval_ms={} rejected={} "
                   "expected_queue_max_ms={} oldest_wait_max_ms={} "
                   "pacing_kbps={} media_debt_ms={} media_bps={} "
                   "admission_fps={} delta_fps={} in_alr={}",
                   item.first, snapshot.interval_ms, snapshot.rejected,
                   snapshot.expected_queue_max_ms, snapshot.oldest_wait_max_ms,
                   sample.pacing_kbps, sample.media_debt_ms, sample.media_bps,
                   sample.admission_fps, sample.delta_fps, sample.in_alr);
        }
        const auto completed = snapshot.frames[0].last_packet.count +
                               snapshot.frames[1].last_packet.count;
        if (snapshot.cadence_skipped + snapshot.rate_skipped > completed / 4) {
          const auto& sample = snapshot.at_lowest_cadence;
          LOG_INFO("Video send cadence: stream={} interval_ms={} completed={} "
                   "cadence_skipped={} rate_skipped={} min_admission_fps={} "
                   "delta_fps={} media_bps={} in_alr={}",
                   item.first, snapshot.interval_ms, completed, snapshot.cadence_skipped,
                   snapshot.rate_skipped, sample.admission_fps, sample.delta_fps,
                   sample.media_bps, sample.in_alr);
        }
        if (snapshot.HasActivity()) {
          LOG_DEBUG("Video admission pressure: stream={} interval_ms={} "
                    "rejected={} reject_observed_span_max_ms={} "
                    "open_reject_observed_span_ms={} "
                    "queue_buckets_ms=lt80/80_149/150_299/ge300 "
                    "expected_queue_buckets=[{},{},{},{}] "
                    "oldest_wait_buckets=[{},{},{},{}] "
                    "expected_queue_max_ms={} oldest_wait_max_ms={} "
                    "pending_frames={} discarded_frames={} expired_frames={} "
                    "untracked_frames={}",
                    item.first, snapshot.interval_ms, snapshot.rejected,
                    snapshot.reject_run_max_ms, snapshot.reject_ongoing_ms,
                    snapshot.expected_queue[0], snapshot.expected_queue[1],
                    snapshot.expected_queue[2], snapshot.expected_queue[3],
                    snapshot.oldest_wait[0], snapshot.oldest_wait[1],
                    snapshot.oldest_wait[2], snapshot.oldest_wait[3],
                    snapshot.expected_queue_max_ms, snapshot.oldest_wait_max_ms,
                    snapshot.pending, snapshot.discarded, snapshot.expired,
                    snapshot.untracked);
        }
      }
    }
    // FEC and RTX cannot each consume an independent protection ceiling.
    // Apply the shared ceiling at both RTX admission and actual send time.
    rtx_limit = video_rtx_enabled_
        ? std::max<int64_t>(0, video_budget / 2 - fec_total) : 0;
    rtx_bitrate_limit_bps_ = rtx_limit;
    // Keep a startup admission budget for the first captured frame of a new
    // stream. Idle streams still receive zero FEC allowance.
    if (!videos) {
      FecProtectionConfig startup;
      startup.source_ratio = mode == FecMode::kOff     ? 0
                             : mode == FecMode::kFixed ? 0.25
                                                       : 0.10;
      media_total = AllocateFecBudget(startup, share, 0.94)
                        .media_bitrate_bps;
    }
    video_transport_bitrate_bps_.store(media_total);
    publish = !fec_update_queued_;
    fec_update_queued_ = true;
  }
  if (probe_limit != applied_probe_limit_bps_) {
    controller_->SetMaxTotalAllocatedBitrate(DataRate::BitsPerSec(probe_limit));
    paced_sender_->SetProbeBitrateLimit(probe_limit);
    applied_probe_limit_bps_ = probe_limit;
  }
  if (log) {
    fec_log_ms_ = now_ms;
    LOG_DEBUG("FEC pacer: dropped={} media_bps={} fec_bps={}",
             paced_sender_->FecDroppedPackets(), media_total, fec_total);
    const auto rtx_drops = paced_sender_->GetRtxDropStats();
    LOG_DEBUG("RTX pacer: dropped={} limit_bps={} reserved_bps={} deferred={} "
              "superseded={} paused={} not_ready={} congested={} expired={} "
              "budget={} deferred_overflow={} queue_discard={} shutdown={}",
              rtx_drops.total, rtx_limit, rtx_reserved,
              paced_sender_->RtxDeferredPackets(), rtx_drops.superseded,
              rtx_drops.paused, rtx_drops.not_ready, rtx_drops.congested,
              rtx_drops.expired, rtx_drops.budget, rtx_drops.deferred_overflow,
              rtx_drops.queue_discard, rtx_drops.shutdown);
  }
  if (!publish)
    return;
  std::weak_ptr<IceTransportController> weak = weak_from_this();
  if (!task_queue_pacer_->PostTask([weak] {
        auto self = weak.lock();
        if (!self)
          return;
        std::unique_lock lock(self->stream_senders_mutex_);
        self->fec_update_queued_ = false;
        if (!self->is_running_.load())
          return;
        std::map<uint32_t, int64_t> rates;
        int64_t total = 0;
        for (const auto &item : self->stream_senders_) {
          const auto &c = item.second;
          if (!c || c->type != StreamType::kVideo || !c->transceiver)
            continue;
          if (c->rtx_ssrc)
            rates[*c->rtx_ssrc] = c->fec_protection.fec_bitrate_bps;
          total += std::max<int64_t>(0, c->fec_protection.fec_bitrate_bps);
          c->transceiver->SetFecProtection(c->fec_protection);
        }
        const uint64_t version = self->fec_config_version_;
        const int64_t rtx_limit = self->rtx_bitrate_limit_bps_;
        // Already on the pacer queue: budget updates can synchronously send
        // queued packets or drop deferred RTX. Both callbacks acquire this
        // mutex, so publish the captured allocation after releasing it.
        lock.unlock();
        self->paced_sender_->SetFecBudgets(rates, total, version);
        self->paced_sender_->SetRtxBudget(rtx_limit, version);
      })) {
    std::unique_lock lock(stream_senders_mutex_);
    fec_update_queued_ = false;
  }
}

void IceTransportController::UpdateVideoBitrateAllocation() {
  if (!is_running_.load() || !task_queue_encode_) {
    return;
  }

  struct PendingBitrateTask {
    std::string channel_name;
    std::shared_ptr<StreamContext> context;
    std::shared_ptr<MediaCodec> codec;
  };

  std::vector<PendingBitrateTask> pending_tasks;
  {
    std::unique_lock lock(stream_senders_mutex_);
    const int64_t now_ms = clock_->CurrentTimeMs();

    for (const auto& [channel_name, context] : stream_senders_) {
      if (!context || context->type != StreamType::kVideo || !IsStreamActive(*context, now_ms)) {
        continue;
      }

      const int media_bps = static_cast<int>(context->fec_protection.media_bitrate_bps);
      int delta_fps = 0;
      const bool clean_transport =
          video_network_estimate_ && video_network_estimate_->loss_rate_ratio == 0 &&
          video_network_estimate_->round_trip_time <=
              TimeDelta::Millis(VideoAdaptationPolicy::kStaticContentMaxRttMs) &&
          !is_congested_.load() && cwnd_reduce_ratio_ <= 0.01 && paced_sender_ &&
          paced_sender_->ExpectedQueueTime() < TimeDelta::Millis(kDesktopFrameAdmissionQueueMs) &&
          paced_sender_->OldestPacketWaitTime() < TimeDelta::Millis(kDesktopPacerQueueLimitMs);
      // Balanced desktops can also make use of measured tiny delta frames.
      // The estimator reserves headroom, charges actual keyframes and stops
      // boosting immediately when deltas grow, stale data or frame drops occur.
      if (VideoAdaptationPolicy::AllowMeasuredDeltaCadence(
              media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent,
              media_config_.video_degradation_preference ==
                  MiniRtcVideoDegradationPreferenceMaintainResolution,
              media_config_.video_degradation_preference ==
                  MiniRtcVideoDegradationPreferenceBalanced,
              clean_transport)) {
        delta_fps = context->video_rate_control.DeltaFrameRateForBudget(now_ms, media_bps);
        if (relay_path_state_.load() != 0 || !controller_ || controller_->IsOverusing())
          delta_fps = std::min(delta_fps, VideoAdaptationPolicy::kBalancedFrameRate);
      }
      context->affordable_delta_fps = delta_fps;
      if (media_bps <= 0) context->desktop_frame_budget.Reset();
      // Price frames against the stream's media allocation. CWND pushback
      // and encoder overshoot are already handled separately by SetRates.
      const int64_t delta_bits = media_config_.UseDesktopQualityPriority()
          ? context->desktop_frame_budget.BitsPerFrame(now_ms) : 0;
      const int network_fps = resolution_adapter_->FrameRateForBudget(
          media_bps, context->source_width, context->source_height,
          context->admission_frame_rate.value_or(0), delta_fps, delta_bits);
      context->admission_frame_rate = context->desktop_frame_budget.LimitFrameRate(network_fps);
      // Fixed-resolution streams keep their normal target throughout startup.
      // Use the actual temporary size for rate updates as well as codec init.
      int width = context->target_width.value_or(context->source_width);
      int height = context->target_height.value_or(context->source_height);
      if (context->startup.pixel_limit) {
        std::tie(width, height) =
            context->FittedTarget(resolution_adapter_->GetMaxPixelsForQuality());
      }
      const int ceiling = resolution_adapter_->MaxMediaBitrate(width, height);
      const int per_video_bitrate = context->video_rate_control.SetRates(
          std::min(media_bps, ceiling),
          media_config_.min_bitrate, cwnd_reduce_ratio_, now_ms);
      context->desired_target_bitrate = per_video_bitrate;
      // Admission pauses at zero; avoid passing unsupported zero to codecs.
      if (per_video_bitrate <= 0 || !context->codec) continue;
      if (context->bitrate_update_queued || now_ms < context->bitrate_retry_after_ms) {
        continue;
      }
      if (context->applied_target_bitrate == per_video_bitrate) {
        continue;
      }

      context->bitrate_update_queued = true;
      pending_tasks.push_back({channel_name, context, context->codec});
    }
  }

  for (const auto& task : pending_tasks) {
    PostVideoBitrateUpdate(task.channel_name, task.context, task.codec);
  }
}

void IceTransportController::PostVideoBitrateUpdate(
    const std::string& channel_name,
    const std::shared_ptr<StreamContext>& context,
    const std::shared_ptr<MediaCodec>& codec) {
  if (!task_queue_encode_) {
    return;
  }

  std::weak_ptr<IceTransportController> weak_self = weak_from_this();
  std::weak_ptr<StreamContext> weak_context = context;
  std::weak_ptr<MediaCodec> weak_codec = codec;
  task_queue_encode_->PostTask(
      [weak_self, weak_context, weak_codec, channel_name]() mutable {
        auto self = weak_self.lock();
        auto context = weak_context.lock();
        auto codec = weak_codec.lock();
        if (!self || !context || !codec) {
          return;
        }

        self->ApplyVideoBitrateUpdateOnEncodeQueue(channel_name, context,
                                                    codec);
      });
}

void IceTransportController::ApplyVideoBitrateUpdateOnEncodeQueue(
    const std::string& channel_name,
    const std::shared_ptr<StreamContext>& context,
    const std::shared_ptr<MediaCodec>& codec) {
  int target_bitrate = 0;
  {
    std::unique_lock lock(stream_senders_mutex_);
    auto it = stream_senders_.find(channel_name);
    if (!is_running_.load() || it == stream_senders_.end() ||
        it->second != context || context->codec != codec) {
      return;
    }

    if (!context->desired_target_bitrate.has_value()) {
      context->bitrate_update_queued = false;
      return;
    }

    target_bitrate = context->desired_target_bitrate.value();
    if (target_bitrate <= 0) {
      context->bitrate_update_queued = false;
      return;
    }
    if (context->applied_target_bitrate == target_bitrate) {
      context->bitrate_update_queued = false;
      return;
    }
  }

  // This runs on the same queue as ForceIdr(), resolution resets, and Encode(),
  // so OpenH264 is never reconfigured concurrently with frame processing.
  const int result = codec->SetTargetBitrate(target_bitrate);
  bool post_followup = false;
  {
    std::unique_lock lock(stream_senders_mutex_);
    auto it = stream_senders_.find(channel_name);
    if (!is_running_.load() || it == stream_senders_.end() ||
        it->second != context || context->codec != codec) {
      return;
    }

    if (result == 0) {
      context->applied_target_bitrate = target_bitrate;
      // Keep the configured ceiling here. The adjuster already measures actual
      // inputs and accounts for CWND gaps; the codec's separate cadence hint
      // must not reduce that ceiling or apply intentional drops a second time.
      context->video_rate_control.OnEncoderRateApplied(
          target_bitrate, media_config_.max_frame_rate, clock_->CurrentTimeMs());
    }

    if (result != 0) {
      // A failed reconfiguration can leave the hardware encoder unavailable
      // until the next frame. Do not retry on every feedback packet.
      context->applied_target_bitrate.reset();
      context->bitrate_retry_after_ms = clock_->CurrentTimeMs() + 250;
      context->bitrate_update_queued = false;
    } else if (context->desired_target_bitrate.has_value() &&
               context->desired_target_bitrate.value() != target_bitrate) {
      // Keep the in-flight flag set. Reposting at the tail gives frame tasks a
      // chance to run while still converging to the newest desired bitrate.
      post_followup = true;
    } else {
      context->bitrate_update_queued = false;
    }
  }

  if (result != 0) {
    LOG_WARN("Failed to apply video target bitrate: channel={} bitrate={}",
             channel_name, target_bitrate);
  }

  if (post_followup) {
    PostVideoBitrateUpdate(channel_name, context, codec);
  }
}

void IceTransportController::UpdateControlState() {
  if (controller_) {
  }
}

void IceTransportController::UpdateCongestedState() {
  if (auto update = GetCongestedStateUpdate()) {
    is_congested_ = update.value();
    if (task_queue_pacer_ && paced_sender_) {
      task_queue_pacer_->PostTask([this, update]() mutable {
        paced_sender_->SetCongested(update.value());
      });
    }
  }
}

std::optional<bool> IceTransportController::GetCongestedStateUpdate() const {
  webrtc::DataSize outstanding_data;
  {
    std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
    outstanding_data = transport_feedback_adapter_.GetOutstandingData();
  }
  bool congested = outstanding_data >= congestion_window_size_;
  if (congested != is_congested_) return congested;
  return std::nullopt;
}

void IceTransportController::ScheduleCongestionControl() {
  if (cc_tick_scheduled_ || !is_running_.load()) return;
  cc_tick_scheduled_ = task_queue_cc_->PostDelayedTask(
      [this] {
        cc_tick_scheduled_ = false;
        if (!is_running_.load() || !media_transport_ready_.load()) return;
        webrtc::ProcessInterval msg;
        msg.at_time = webrtc_clock_->CurrentTime();
        const auto rtt = video_network_estimate_
                             ? video_network_estimate_->round_trip_time
                             : TimeDelta::PlusInfinity();
        {
          std::lock_guard lock(transport_feedback_adapter_mutex_);
          transport_feedback_adapter_.ExpireInFlight(msg.at_time, rtt);
          msg.data_in_flight = transport_feedback_adapter_.GetOutstandingData();
        }
        UpdateCongestedState();
        PostUpdates(controller_->OnProcessInterval(msg));
        MaybeRefreshDesktopDetail();
        ScheduleCongestionControl();
      },
      25);
}
}  // namespace minirtc
