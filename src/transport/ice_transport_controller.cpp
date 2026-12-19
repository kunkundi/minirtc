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
#include "rtp_fec.h"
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

constexpr int64_t kDesktopPacerQueueLimitMs =
    VideoAdaptationPolicy::DesktopAdmission::kPacerLimitMs;
constexpr int64_t kDesktopFrameAdmissionQueueMs =
    VideoAdaptationPolicy::DesktopAdmission::kQueueFullMs;
constexpr float kMaxNormalizedQpForUpgrade = 0.60f;
constexpr int64_t kInitialResolutionRecoveryMs = 30000;
constexpr int64_t kStaticDetailRefreshIntervalMs = 15000;
// Rolling window shared by the encode queue delay and the encode stage timings
// below. File scope so the capture-side copy, which is measured before the
// frame reaches the encode queue, can use the same window.
constexpr int64_t kQueueDelayWindowMs = 1000;
// Completed frames allowed to wait for the decoder before the receiver holds
// new ones back. Two keeps the added delay to roughly two decode intervals
// while still absorbing normal arrival jitter.
constexpr int kMaxQueuedDecodes = 2;
constexpr int64_t kVideoCodecRetryIntervalMs = 1000;
// Limit regular keyframe bytes independently of the pacer's queue draining.
constexpr int64_t kDesktopKeyFrameBudgetMs = 180;
constexpr double kKeyframeProjectionMargin = 1.15;
// Startup and minimum-resolution recovery may borrow queue time. Admission pauses
// following frames while the pacer drains it.
constexpr int64_t kStartupKeyFrameBudgetMs = 600;
constexpr size_t kStartupKeyFrameMaxBytes = 128 * 1024;
// Native 1440p/4K text can require a larger synchronization frame even on a
// fast link. The per-stream time budget remains binding on slower links.
constexpr size_t kHighDetailKeyFrameMaxBytes = 512 * 1024;
// A decoder that never receives a synchronization point parses every delta
// access unit, emits no frame, and reports success. Thirty inputs give a
// half-second window at 60 fps, far longer than any healthy decode.
constexpr int kInputsWithoutDecodedOutput = 30;
constexpr int64_t kDecodeStallRequestIntervalMs = 1000;

// Leave room for packetization and other streams when admitting a delta
// or an optional resize IDR. Recovery IDRs have their own retry policy.
size_t RemainingFrameBudget(const PacedSender::VideoBacklog& backlog) {
  const auto limit = TimeDelta::Millis(kDesktopFrameAdmissionQueueMs);
  if (backlog.remaining >= limit || backlog.oldest >= limit ||
      !backlog.pacing_rate.IsFinite() || backlog.pacing_rate.IsZero())
    return 0;
  return (backlog.pacing_rate * (limit - backlog.remaining)).bytes() * 9 / 10;
}

int StartupMediaBitrate(FecMode mode, int64_t transport_bps) {
  FecProtectionConfig initial;
  initial.source_ratio = mode == FecMode::kOff     ? 0
                         : mode == FecMode::kFixed ? 0.25
                                                   : 0.10;
  return static_cast<int>(
      AllocateFecBudget(initial, transport_bps, 0.94).media_bitrate_bps);
}

bool UsesKeyframeSizeBudget(const MediaCodecConfig& config) {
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
  // Legacy preference values all select the same automatic desktop policy.
  (void)video_degradation_preference;
  media_config_.video_degradation_preference =
      MiniRtcVideoDegradationPreferenceBalanced;
}

IceTransportController::~IceTransportController() {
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

  if (!video_codec_configured_) {
    // The first capture may precede the first congestion-control tick.
    // Keep its encoder and keyframe budgets within the startup estimate.
    target_bitrate_ = relay_path_state_.load() == 1
                          ? starting_bitrates_.relay_bps
                          : starting_bitrates_.direct_bps;
    media_config_.init_bitrate = StartupMediaBitrate(
        video_fec_enabled_ ? fec_mode_.load() : FecMode::kOff, target_bitrate_);
    media_config_.average_bitrate = media_config_.init_bitrate;
    video_transport_bitrate_bps_.store(media_config_.init_bitrate);
  }
  CreateCodecs(video_codec_payload_type, hardware_acceleration);

  if (enable_srtp_) {
    SrtpEngine::GlobalInit();
  }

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
  const int relay_path_state =
      relay_path_state_.load(std::memory_order_acquire);
  if (relay_path_state >= 0) {
    controller_->SetRelayPath(
        relay_path_state == 1,
        webrtc::Timestamp::Millis(webrtc_clock_->TimeInMilliseconds()));
  }
  paced_sender_ = std::make_shared<PacedSender>(
      ice_agent_, webrtc_clock_, task_queue_pacer_,
      // Desktop admission bounds queue growth. Do not accelerate large frames
      // to meet the admission limit at the expense of path capacity.
      media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent,
      disable_receiver_padding_probing_);
  paced_sender_->SetIncludeOverhead();
  paced_sender_->SetPacingRates(DataRate::BitsPerSec(target_bitrate_),
                                DataRate::Zero());
  paced_sender_->SetSendBurstInterval(TimeDelta::Millis(5));
  if (video_bitrate_limit_bps_ > 0) {
    controller_->SetMaxTotalAllocatedBitrate(
        DataRate::BitsPerSec(video_bitrate_limit_bps_));
    paced_sender_->SetProbeBitrateLimit(video_bitrate_limit_bps_);
  }
  paced_sender_->SetQueueTimeLimit(TimeDelta::Millis(
      media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent
          ? kDesktopPacerQueueLimitMs
          : 2000));
  paced_sender_->SetAllowProbeWithoutMediaPacket(false);
  auto weak_this = weak_from_this();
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
              if (packet.capture_time().IsFinite() && it->second->ssrc == packet.Ssrc())
                it->second->video_send_diagnostics.OnPacketDiscarded(
                    packet.capture_time().us());
            } else if (packet.packet_type() ==
                       webrtc::RtpPacketMediaType::kRetransmission) {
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
          auto notify_send_failure = [&]() {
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
                  packet->capture_time().IsFinite()) {
                sender_it->second->video_send_diagnostics.OnPacketDiscarded(
                    packet->capture_time().us());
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
            notify_send_failure();
            return false;
          }

          // Keepalives still need transport feedback, but must not restart
          // the bulk idle timer. Probe and loss-recovery padding still count.
          if (!packet->is_keepalive()) {
            self->paced_bytes_.fetch_add(feedback_registration.send_size,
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
                  if (packet->packet_type() ==
                          webrtc::RtpPacketMediaType::kVideo &&
                      packet->capture_time().IsFinite()) {
                    // Successful local socket submission, not remote receipt.
                    sender_it->second->video_send_diagnostics.OnPacketSent(
                        packet->capture_time().us(), self->clock_->CurrentTimeMs(),
                        packet->is_first_packet_of_frame(), packet->Marker());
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
      media_config_.video_degradation_preference, video_codec_type_);

  {
    std::shared_lock lock(stream_senders_mutex_);
    for (auto& [channel_name, context] : stream_senders_) {
      if (context) {
        if (context->type == StreamType::kVideo) {
          context->transceiver->SetFecEnabled(video_fec_enabled_);
          context->transceiver->SetAbsoluteSendTimeExtensionId(
              video_abs_send_time_ext_id_);
          std::static_pointer_cast<VideoChannelSend>(context->transceiver)
              ->Initialize(video_codec_payload_type, paced_sender_, video_rtx_pt,
                           hevc_aggregation_, discardable_hint_);
          // No repair generation before the first connection allocation.
          FecProtectionConfig initial;
          initial.source_ratio = 0;
          initial.fec_bitrate_bps = 0;
          context->transceiver->SetFecProtection(initial);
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
    std::shared_ptr<VideoFeedback> feedback;
    for (auto& [_, context] : stream_receivers_) {
      if (context) {
        if (context->type == StreamType::kVideo) {
          context->transceiver->SetFecEnabled(video_fec_enabled_);
          context->transceiver->SetAbsoluteSendTimeExtensionId(
              video_abs_recv_time_ext_id_);
          auto receiver = std::static_pointer_cast<VideoChannelReceive>(context->transceiver);
          receiver->SetFecSpanEnabled(video_fec_span_);
          receiver->SetFecInterleaveEnabled(video_fec_interleave_);
          if (!feedback)
            feedback = std::make_shared<VideoFeedback>(webrtc_clock_, receiver->RtcpSendFunction());
          receiver->Initialize(video_codec_payload_type, video_rtx_pt, feedback,
                               playout_, discardable_hint_);
        } else if (context->type == StreamType::kAudio) {
          context->transceiver->SetFecEnabled(audio_red_negotiated_);
          context->transceiver->SetAbsoluteSendTimeExtensionId(
              audio_abs_recv_time_ext_id_);
          context->transceiver->Initialize(rtp::PAYLOAD_TYPE::OPUS);
        } else if (context->type == StreamType::kData) {
          context->transceiver->SetSendPacketFunc(
              CreateUnpacedSendFunction(context->type));
          rtp::PAYLOAD_TYPE data_pt = context->reliable
                                          ? rtp::PAYLOAD_TYPE::KCP
                                          : rtp::PAYLOAD_TYPE::DATA;
          context->transceiver->Initialize(data_pt);
        }
      }
    }
  }

  UpdateTransportOverhead();
  UpdateMediaTransportState();
}

void IceTransportController::Destroy() {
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

  auto& context = stream_senders_[channel_name];
  if (!context) {
    context = std::make_shared<StreamContext>();
    context->name = channel_name;
    context->type = StreamType::kVideo;
    context->direction = StreamDirection::kSend;
  }
  if (!context->transceiver) {
    context->transceiver = std::make_shared<VideoChannelSend>(
        channel_name, clock_, ice_agent_, ice_io_statistics_);
    if (!context->transceiver) {
      LOG_ERROR("Video stream sender [{}] create failed", channel_name);
      return -1;
    }
    context->ssrc = context->transceiver->GetSsrc();
    context->rtx_ssrc = context->transceiver->GetRtxSsrc();
  }
  return context->transceiver ? context->transceiver->GetSsrc() : 0;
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
  auto& context = stream_receivers_[channel_name];
  if (!context) {
    context = std::make_shared<StreamContext>();
    context->name = channel_name;
    context->type = StreamType::kVideo;
    context->direction = StreamDirection::kReceive;
    context->ssrc = ssrc;
    if (rtx_ssrc != 0 && rtx_ssrc != ssrc) {
      context->rtx_ssrc = rtx_ssrc;
    }
    ssrc_to_name_[ssrc] = channel_name;
    if (context->rtx_ssrc.has_value()) {
      ssrc_to_name_[*context->rtx_ssrc] = channel_name;
    }
  }

  if (!context->transceiver) {
    auto weak_self = weak_from_this();
    auto backlog = std::make_shared<DecodeBacklog>();
    auto video_channel = std::make_shared<VideoChannelReceive>(
        channel_name, ssrc, context->rtx_ssrc.value_or(0), clock_, ice_agent_,
        ice_io_statistics_,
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
  }

  return ssrc;
}

uint32_t IceTransportController::AddAudioReceiveChannel(
    const std::string& channel_name, uint32_t ssrc) {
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
    context->ssrc = ssrc;
    ssrc_to_name_[ssrc] = channel_name;
  }

  if (!context->transceiver) {
    auto weak_self = weak_from_this();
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
    auto weak_self = weak_from_this();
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

  // Even a capture rejected by admission supersedes the previous image.
  context->detail_refresh.reset();
  if (video_send_paused_) return 0;
  ++context->source_frame_total;
  const auto now_ms = clock_->CurrentTimeMs();
  const auto gap_ms = now_ms - context->last_capture_time.value_or(now_ms);
  context->last_capture_time = now_ms;
  // The Windows capturers offer a final update ~67 ms after motion.
  // Do not retain a surface per full-rate input or repeat idle keepalives.
  const bool candidate = gap_ms >= 45 && gap_ms <= 250 &&
      media_config_.UseDesktopRealtimeRateControl() &&
      (video_codec_type_ == VideoCodecType::H265 ||
       resolution_adapter_->IsBalancedDesktop());
  return QueueVideoLocked(channel_name, context, video_frame, native_frame,
                          candidate ? 2 : 0);
}

int IceTransportController::MaxUpgradePixels(const StreamContext& context,
                                              int64_t now_ms, size_t refresh_budget) const {
  const int confirmed_bps = context.upgrade_window.ConfirmedBps(now_ms);
  const int pixels = resolution_adapter_->MaxUpgradePixels(
      confirmed_bps, context.upgrade_window.MotionCost(context.observed_motion_cost),
      refresh_budget);
  if (!resolution_adapter_->IsBalancedDesktop()) return pixels;
  // There may be no intermediate rung between the rollback and the
  // failed size. Allow a bounded retry without relaxing IDR prediction.
  const bool retry_at_ceiling =
      now_ms >= context.next_resolution_upgrade_probe_ms &&
      now_ms - context.last_resolution_change_ms >=
          VideoAdaptationPolicy::UpgradeWindow::kWindowMs &&
      HasFullDesktopRate(context, now_ms);
  return context.upgrade_failure.Limit(now_ms, confirmed_bps, pixels, retry_at_ceiling);
}

bool IceTransportController::CanRetryLargeResize(const StreamContext& context,
                                                  int64_t now_ms) const {
  using Window = VideoAdaptationPolicy::UpgradeWindow;
  return int64_t(context.source_width) * context.source_height > Window::kBootstrapPixels &&
         context.resolution_upgrade_probe_failure_count == 0 &&
         now_ms - context.last_resolution_change_ms >= Window::kWindowMs &&
         HasFullDesktopRate(context, now_ms);
}

bool IceTransportController::HasFullDesktopRate(const StreamContext& context,
                                                 int64_t now_ms) const {
  if (relay_path_state_.load() != 0 || !resolution_adapter_ ||
      !resolution_adapter_->IsHighDetailBalancedDesktop() ||
      context.source_width <= 0 || context.source_height <= 0 ||
      context.resolution_upgrade_network_blocked || is_congested_.load() ||
      cwnd_reduce_ratio_ > 0.01) return false;
  const int ceiling = resolution_adapter_->MaxMediaBitrate(context.source_width,
                                                           context.source_height);
  // Through the bootstrap size the mapping hold already spans two
  // delivery buckets. Keep the longer motion window for larger desktops.
  using Window = VideoAdaptationPolicy::UpgradeWindow;
  const int window_ms = int64_t(context.source_width) * context.source_height <=
                                Window::kBootstrapPixels
      ? VideoAdaptationPolicy::kBandwidthMappingIncreaseStabilityMs
      : Window::kWindowMs;
  return context.fec_protection.media_bitrate_bps >= ceiling &&
         context.upgrade_window.ConfirmedBps(now_ms, window_ms) >= ceiling;
}

size_t IceTransportController::UpgradeKeyframeBudget(
    const StreamContext& context, int64_t now_ms, const PacedSender::VideoBacklog& queue) const {
  size_t bytes = context.regular_keyframe_size_budget_bytes;
  // When the encoder ceiling is lower than the wire rate, a dense resize
  // or refresh can still fit inside the shared pacer's admission window.
  if (!queue.keyframe_ssrc &&
      std::max(queue.remaining, queue.oldest) <= TimeDelta::Millis(20) &&
      HasFullDesktopRate(context, now_ms))
    bytes *= 2;
  return std::min(bytes, RemainingFrameBudget(queue));
}

void IceTransportController::MaybeRefreshDesktopDetail() {
  // Called on the congestion-control queue. Share its 25 ms tick instead
  // of scheduling delayed work or retaining frames in timer callbacks.
  if (!paced_sender_) return;
  std::unique_lock lock(stream_senders_mutex_, std::try_to_lock);
  if (!lock.owns_lock()) return;
  const auto now = clock_->CurrentTimeMs();
  for (const auto& [name, context] : stream_senders_) {
    if (!context || !context->detail_refresh ||
        now < context->detail_refresh->due_ms) continue;
    const auto& refresh = *context->detail_refresh;
    const auto& quality = context->last_encoder_quality_stats;
    const auto profile = resolution_adapter_->Profile();
    const bool average = quality.HasQp() && quality.is_average_qp;
    // A slice/sample QP is only a hint. With no whole-frame feedback
    // allow a single attempt after a longer silence, never a repeat train.
    const int64_t due_ms = refresh.due_ms + (!average && !refresh.resize ? 50 : 0);
    if (now < due_ms) continue;
    const auto backlog = paced_sender_->GetVideoBacklog();
    const auto budget = context->desired_target_bitrate.value_or(0);
    // Ordinary deltas provide a size estimate. For a resize, wait for
    // the accepted IDR to drain and refine only a coarse, settled picture.
    const bool refine_resize = refresh.resize && !context->last_delta_bytes &&
        context->last_keyframe_enqueue_us &&
        now - *context->last_keyframe_enqueue_us / 1000 >= 75 &&
        context->last_sent_keyframe &&
        context->last_sent_keyframe->width == refresh.resolution.first &&
        context->last_sent_keyframe->height == refresh.resolution.second &&
        context->last_sent_keyframe->projected_bytes <= budget / (8 * 5);
    const bool refine_delta = context->last_delta_bytes > 0 && budget > 0 &&
        context->last_delta_bytes <= static_cast<size_t>(budget / (8 * 15));
    // Some backends (notably HEVC VideoToolbox and AV1 hardware) have
    // no comparable QP. Only spend spare capacity on a substantial change
    // under a constrained rate. Tiny keepalives need no refinement.
    const bool needs_detail = quality.HasQp()
        ? quality.NormalizedQp() > (refine_resize ? profile.resize_qp :
                                   average ? profile.upgrade_qp : profile.rollback_qp)
        : budget > 0 && budget < resolution_adapter_->MaxMediaBitrate(
              refresh.resolution.first, refresh.resolution.second) / 2 &&
          (refine_resize ? context->last_sent_keyframe->projected_bytes >= budget / (8 * 30)
                         : context->last_delta_bytes >= static_cast<size_t>(budget / (8 * 120)));
    // The encoded timestamp ties the QP to this exact admitted capture.
    const bool allowed = !video_send_paused_ && !context->encode_frame_queued &&
        !context->detail_repeat_queued &&
        refresh.generation == context->video_settings_generation &&
        now - due_ms < 75 &&
        refresh.frame.CapturedTimestamp() == context->last_frame_capture_us &&
        refresh.resolution == context->FittedTarget(
            resolution_adapter_->GetMaxPixelsForQuality()) &&
        !context->startup.pending && !context->awaiting_budget_keyframe &&
        !context->resolution_upgrade_probe_active && !is_congested_.load() &&
        cwnd_reduce_ratio_ <= 0.01 && backlog.remaining <= TimeDelta::Millis(10) &&
        !backlog.keyframe_ssrc && budget > 0 && (refine_resize || refine_delta) &&
        context->admission_frame_rate.value_or(media_config_.max_frame_rate) >= 10 &&
        needs_detail && VideoNetworkHealth().Healthy();
    if (!allowed) {
      context->detail_refresh.reset();
      continue;
    }
    // Reuse normal admission, rate control and pacing. Never force an IDR.
    const int left = average ? refresh.remaining - 1 : 0;
    QueueVideoLocked(name, context, nullptr, nullptr, left);
    if (context->detail_refresh && context->detail_refresh->due_ms <= now)
      context->detail_refresh.reset();
  }
}

int IceTransportController::QueueVideoLocked(
    const std::string& channel_name, const std::shared_ptr<StreamContext>& context,
    const MiniRtcVideoFrame* video_frame, const MiniRtcNativeVideoFrame* native_frame,
    int remaining_refreshes) {
  const bool repeat = !video_frame;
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
    if (startup.pending && startup.limit.pixels && startup.oversizes &&
        paced_sender_ &&
        now_ms - startup.started_ms < DesktopStartup::kEncodeTimeoutMs) {
      // On a cold link, stagger the smaller retry behind another display's
      // first IDR. Never wait for another retry (both displays may resize).
      for (const auto& [_, other] : stream_senders_) {
        if (!other || other == context || !other->startup.limit.pixels) continue;
        const auto& peer = other->startup;
        if ((peer.pending && !peer.oversizes &&
             now_ms - peer.started_ms < DesktopStartup::kProbeGuardMs) ||
            now_ms < peer.guard_until_ms) {
          return 0;
        }
      }
      const auto backlog = paced_sender_->GetVideoBacklog();
      if (backlog.keyframe_ssrc &&
          backlog.remaining > TimeDelta::Millis(20))
        return 0;
    }
    int admission_fps = context->admission_frame_rate.value_or(media_config_.max_frame_rate);
    if (startup.retry || (startup.pending && startup.oversizes)) {
      // A discarded IDR used no wire time. Don't wait a full low-bandwidth
      // capture interval to try its smaller replacement.
      admission_fps = std::min(media_config_.max_frame_rate, 30);
    } else if (now_ms < startup.settle_until_ms) {
      admission_fps = std::min(admission_fps, 8);
    }
    // A synthetic repeat must not delay the next actual capture.
    if (!repeat && !video_frame_cadences_[channel_name].Accept(
                       clock_->CurrentTimeUs(), admission_fps))
      return 0;
    if (context->awaiting_budget_keyframe &&
        clock_->CurrentTimeMs() < context->keyframe_retry_after_ms)
      return 0;
    if (!repeat)
      context->capture_input_frame_total.fetch_add(1, std::memory_order_relaxed);
    bool keyframe_pending =
        b_force_i_frame_.load() || context->awaiting_budget_keyframe;
    {
      if (!keyframe_pending) {
        std::lock_guard<std::mutex> keyframe_lock(force_i_frame_streams_mutex_);
        keyframe_pending = force_i_frame_streams_.count(channel_name) != 0;
      }
      if (repeat && keyframe_pending) return 0;
      if (!context->desired_target_bitrate) {
        context->video_rate_control.SetRates(media_config_.init_bitrate,
                                            media_config_.min_bitrate, 0);
      }
      const bool allow_refresh_recovery =
          media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
          paced_sender_ && !is_congested_.load() && cwnd_reduce_ratio_ <= 0.01;
      const bool allow_delta_recovery =
          allow_refresh_recovery && !repeat && video_codec_type_ == VideoCodecType::AV1 &&
          resolution_adapter_ && resolution_adapter_->IsBalancedDesktop() &&
          !context->resolution_upgrade_network_blocked;
      if (context->video_rate_control.DropFrame(
              clock_->CurrentTimeUs(), admission_fps, keyframe_pending,
              allow_refresh_recovery, allow_delta_recovery)) {
        return 0;
      }
    }
    if (media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
        paced_sender_) {
      const auto backlog = paced_sender_->GetVideoBacklog();
      if (startup.limit.pixels && backlog.keyframe_ssrc &&
          backlog.keyframe_ssrc == context->ssrc.value_or(0) &&
          now_ms < startup.recovery_until_ms) return 0;
      const bool expected_queue_full =
          backlog.remaining >= TimeDelta::Millis(kDesktopFrameAdmissionQueueMs);
      const bool oldest_packet_expired =
          backlog.oldest >= TimeDelta::Millis(kDesktopPacerQueueLimitMs);
      // Reserve one estimated delta before spending capture/encode work.
      // Always allow progress near an empty queue, even for huge deltas.
      const bool projected_full = !keyframe_pending && !startup.pending &&
          backlog.remaining >= TimeDelta::Millis(
              VideoAdaptationPolicy::DesktopAdmission::kProjectedQueueMs) &&
          context->video_rate_control.RecentDeltaBytes(now_ms) >
              RemainingFrameBudget(backlog);
      const auto admission =
          VideoAdaptationPolicy::DesktopAdmission::Decide(
              backlog.remaining.ms(), backlog.oldest.ms(), projected_full);
      const bool rejected =
          admission == VideoAdaptationPolicy::DesktopAdmissionAction::kDrop;
      context->video_send_diagnostics.OnAdmission(
          now_ms, rejected, backlog.remaining.ms(), backlog.oldest.ms());
      if (!context->encode_frame_queued && !repeat)
        context->desktop_admission.ObserveQueue(now_ms, backlog.remaining.ms(), admission);
      if (rejected) {
        // Remote desktop frames expire quickly. Stop admitting new frames
        // while the packet queue drains, and retain both sampled causes when
        // the queue's expected delay and oldest packet exceed their limits.
        context->RecordPacerRejection(expected_queue_full, oldest_packet_expired,
                                      false);
        return 0;
      }
    }

    // Bound copies to one waiting frame per stream. Simultaneous monitor
    // captures must each get a turn on the shared encoder queue.
    if (context->encode_frame_queued) {
      context->encode_queue_dropped_frame_total.fetch_add(
          1, std::memory_order_relaxed);
      return 0;
    }

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
    using StageClock = std::chrono::steady_clock;
    const bool sample_timings = get_logger()->should_log(spdlog::level::debug);
    const auto copy_start = sample_timings ? StageClock::now() : StageClock::time_point{};
#endif
    RawFrame raw_frame = repeat ? std::move(context->detail_refresh->frame)
                                : native_frame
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
        !repeat && video_frame->captured_timestamp != 0
            ? static_cast<int64_t>(video_frame->captured_timestamp)
            : clock_->CurrentTimeUs());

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
      context->resolution_floor =
          VideoShortEdgeFloor(source_width, source_height, video_min_short_edge_);
      context->source_resolution_initialized_ms = clock_->CurrentTimeMs();
      context->quality_frame_rate_limit = 0;
      context->quality_floor_cadence = {};
      context->upgrade_window = {};
      context->encoder_budget = {};
      context->desktop_admission = {};
      context->upgrade_failure = {};
      context->cadence_recovery = {};
      context->observed_motion_cost = 0;
      context->last_static_detail_refresh_ms = -1;
      context->initial_resolution_recovery = true;
      context->native_resolution_probe_attempted = false;
      context->keyframe_limited_upgrade = false;
      context->keyframe_failed_pixels = 0;
      context->keyframe_failed_bytes = 0;
      context->keyframe_failure_ms = 0;
      context->keyframe_same_resolution_retry = false;
      context->keyframe_resolution_recovery.reset();
      context->last_sent_keyframe.reset();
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
    if (!repeat && b_force_i_frame_.exchange(false)) {
      force_i_frame = true;
    }
    if (!repeat) {
      std::lock_guard<std::mutex> lock(force_i_frame_streams_mutex_);
      auto it_force = force_i_frame_streams_.find(channel_name);
      if (it_force != force_i_frame_streams_.end()) {
        force_i_frame = true;
        force_i_frame_streams_.erase(it_force);
      }
    }

    if (!repeat &&
        media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
        (UsesKeyframeSizeBudget(media_config_) || !context->startup.attempted ||
         context->startup.limit.pixels || context->startup.retry)) {
      // A resize IDR competes for the stream's allocated wire time. Its old
      // resolution's encoder target can be much smaller on a recovered path.
      int64_t frame_bitrate = context->fec_protection.media_bitrate_bps;
      if (frame_bitrate <= 0)
        frame_bitrate = context->desired_target_bitrate.value_or(0);
      if (frame_bitrate <= 0) {
        // Before this stream's first allocation only the aggregate is known.
        const int64_t now_ms = clock_->CurrentTimeMs();
        int active_video = 0;
        for (const auto& [_, sender] : stream_senders_) {
          if (sender && sender->type == StreamType::kVideo &&
              IsStreamActive(*sender, now_ms)) ++active_video;
        }
        frame_bitrate = video_transport_bitrate_bps_.load() / std::max(1, active_video);
      }
      const bool startup_keyframe =
          PrepareStartupKeyframe(context, frame_bitrate, &force_i_frame);

      // A still screen can take a second to supply the requested refresh.
      // If pacing tightened meanwhile, keep sending deltas at the proven
      // size instead of discarding an oversized IDR and forcing another.
      if (context->resolution_upgrade_probe_static && paced_sender_ &&
          resolution_adapter_->IsBalancedDesktop()) {
        const auto& last = context->last_sent_keyframe;
        const int64_t pixels = int64_t(context->resolution_upgrade_probe_target_width) *
                               context->resolution_upgrade_probe_target_height;
        const size_t budget = UpgradeKeyframeBudget(
            *context, now_ms, paced_sender_->GetVideoBacklog());
        const int ceiling = MaxUpgradePixels(*context, now_ms, budget);
        if (pixels > ceiling || (last && last->expires_ms > now_ms &&
            last->projected_bytes * pixels > double(budget) * last->width * last->height)) {
          context->target_width = context->resolution_upgrade_probe_base_width;
          context->target_height = context->resolution_upgrade_probe_base_height;
          context->ClearResolutionUpgradeProbe();
          // Retain the static refresh interval. Otherwise a deferred resize
          // can spend the very next idle update on an even larger IDR.
          context->next_resolution_upgrade_probe_ms =
              now_ms + VideoAdaptationPolicy::kBandwidthMappingIncreaseStabilityMs;
          LOG_DEBUG("Defer still desktop resize: channel={} budget={}", channel_name, budget);
        }
      }

      // AV1 rate updates can require a synchronization frame even when
      // motion is cheap. Price its actual size before sacrificing pixels.
      if (!startup_keyframe && UsesKeyframeSizeBudget(media_config_) &&
          !context->keyframe_same_resolution_retry &&
          force_i_frame && resolution_adapter_ &&
          !resolution_adapter_->IsHighDetailBalancedHevc() &&
          !(video_codec_type_ == VideoCodecType::AV1 &&
            resolution_adapter_->IsBalancedDesktop())) {
        int width = 0;
        int height = 0;
        const bool mapped = resolution_adapter_->GetResolution(
            static_cast<int>(frame_bitrate), source_width, source_height,
            &width, &height, context->observed_motion_cost) == 0;
        context->ApplyResolutionFloor(width, height);
        if (mapped && width < context->target_width.value_or(source_width) &&
            height < context->target_height.value_or(source_height)) {
          NoteKeyframeBudgetFailure(context, width, height);
          // This limits the next keyframe, not the confirmed network ceiling.
          context->last_resolution_change_ms = clock_->CurrentTimeMs();
          context->ResetEncodedFrameRateTracking();
          context->ResetEncoderQualityTracking();
          context->ResetEncodeQueueDelayTracking();
          context->post_upgrade_protection_until_ms = 0;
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
    context->detail_refresh.reset();
    // A resize can be the last update before capture goes idle. Keep
    // one candidate through static upgrades and rollbacks, even if the
    // previous capture was a keepalive. New input cancels it immediately.
    const auto& last = context->last_sent_keyframe;
    const bool resize = !repeat && !source_changed && last &&
        (target_resolution.first != last->width || target_resolution.second != last->height) &&
        (!context->resolution_upgrade_probe_active || context->resolution_upgrade_probe_static) &&
        media_config_.desktop_realtime_rate_control &&
        resolution_adapter_->IsHighDetailBalancedDesktop();
    if (resize || (remaining_refreshes > 0 && !source_changed && !force_i_frame)) {
      context->detail_refresh.emplace(StreamContext::DetailRefresh{
          raw_frame, now_ms + (resize ? 150 : 100), settings_generation, target_resolution,
          resize ? 1 : remaining_refreshes, resize});
    }
    // A repeat can wait behind another display's encode. Reserve its own
    // slot so a new capture always takes priority over the stale image.
    if (repeat)
      context->detail_repeat_queued = true;
    else
      context->encode_frame_queued = true;
    encode_queue->PostTask([weak_self, weak_context, encode_queue, channel_name, repeat,
                            source_total = context->source_frame_total,
                            force_i_frame, target_resolution, settings_generation,
                            source_changed,
                            last_keyframe = context->last_keyframe_enqueue_us,
                            source_width = source_width, source_height = source_height,
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
                            sample_timings, timing_generation = context->encode_timing_generation,
#endif
                            frame = std::move(raw_frame)]() mutable {
      auto self = weak_self.lock();
      auto context = weak_context.lock();
      if (!self || !context || !self->is_running_.load()) {
        return;
      }

      {
        std::unique_lock lock(self->stream_senders_mutex_);
        if (repeat) {
          context->detail_repeat_queued = false;
          if (context->source_frame_total != source_total ||
              self->is_congested_.load() ||
              encode_queue->CurrentTaskQueueDelayMs() > 50) return;
        } else {
          context->encode_frame_queued = false;
        }
        if (self->video_send_paused_ ||
            context->video_settings_generation != settings_generation) return;
        // The previous encode may have completed an IDR while this input
        // was waiting. Its enqueue also satisfies a FIR already consumed by
        // this input. New requests in force_i_frame_streams_ stay pending.
        if (context->last_keyframe_enqueue_us != last_keyframe) {
          if (!source_changed && context->startup.limit.pixels) return;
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
        }
      }
      // The transport may have become unavailable after frame admission.
      // Restore the request consumed above so the next frame can resync.
      if (!self->media_transport_ready_.load()) {
        self->FullIntraRequest(channel_name);
        return;
      }

      if (!context->codec && !self->CreateVideoCodec(
              context, target_resolution.first, target_resolution.second)) {
        if (force_i_frame) self->FullIntraRequest(channel_name);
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
              (UsesKeyframeSizeBudget(self->media_config_) || context->startup.pending) &&
              context->FittedTarget(self->resolution_adapter_->GetMaxPixelsForQuality()) ==
                  target_resolution) {
            const auto& last = context->last_sent_keyframe;
            const auto previous = last ? std::make_pair(last->width, last->height)
                                       : std::make_pair(source_width, source_height);
            const auto retry = HevcDownscaleRetry(target_resolution, previous, encoder_limits);
            if (retry.first && retry.first <= source_width && retry.second <= source_height) {
              context->resolution_floor = retry;
              if (UsesKeyframeSizeBudget(self->media_config_))
                std::tie(context->target_width, context->target_height) = retry;
              context->awaiting_budget_keyframe = true;
              context->ClearResolutionUpgradeProbe();
              context->applied_target_bitrate.reset();
              force_i_frame = true;
              LOG_WARN("HEVC downscale rejected: stream={} requested={}x{} retry={}x{}",
                       channel_name, target_resolution.first, target_resolution.second,
                       retry.first, retry.second);
            }
          }
        }
        if (force_i_frame) self->FullIntraRequest(channel_name);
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
          if (force_i_frame) self->FullIntraRequest(channel_name);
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
          if (force_i_frame) self->FullIntraRequest(channel_name);
          LOG_ERROR("Failed to scale video frame from [{}x{}] to [{}x{}]",
                    frame.Width(), frame.Height(), target_width,
                    target_height);
          return;
        }
        frame = std::move(scaled_frame);
      }
      int64_t queue_delay_ms = encode_queue->CurrentTaskQueueDelayMs();
      if (force_i_frame) {
        if (context->codec->ForceIdr() != 0) {
          // Keep the request pending so a transient encoder failure cannot
          // turn a recoverable loss into a long wait for the periodic IDR.
          std::lock_guard<std::mutex> lock(
              self->force_i_frame_streams_mutex_);
          self->force_i_frame_streams_.insert(channel_name);
          LOG_ERROR("Failed to force I frame for stream [{}]", channel_name);
        } else {
          LOG_DEBUG("Force I frame for stream [{}]", channel_name);
        }
      }
      std::optional<int> input_frame_rate;
      int max_spatial_id = 1;
      const bool use_admission_rate = context->codec->PrefersAdmissionFrameRate();
      {
        std::unique_lock lock(self->stream_senders_mutex_);
        if (self->video_send_paused_ ||
            context->video_settings_generation != settings_generation) return;
        const int64_t input_time_ms = self->clock_->CurrentTimeMs();
        max_spatial_id = context->max_spatial_id;
        context->encoder_limits = encoder_limits;
        context->video_rate_control.OnEncoderInput(input_time_ms);
        // A new size can arrive before the next allocation. VideoToolbox
        // counts skipped inputs after an IDR at the old rate, so changing
        // 30 to 5 fps one frame late can stall updates for several seconds.
        if ((source_changed || force_i_frame) &&
            self->video_min_quality_ != MiniRtcVideoQualityFloorOff) {
          const int previous = context->admission_frame_rate.value_or(
              self->media_config_.max_frame_rate);
          const int budget_fps = self->resolution_adapter_->FrameRateForBudget(
              context->video_rate_control.target_bitrate_bps(), target_width,
              target_height, previous, 0, self->video_min_quality_);
          context->admission_frame_rate = std::min(previous, budget_fps);
        }
        // Publish a new budget ceiling before its first encode, including an
        // IDR. Waiting for a measured cadence leaves rate control at the old FPS.
        if (!repeat) {
          input_frame_rate = context->encoder_input_cadence.Observe(
              input_time_ms, self->media_config_.max_frame_rate,
              context->admission_frame_rate);
        }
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
      context->codec->SetSpatialLayerLimit(max_spatial_id);
      if (input_frame_rate &&
          context->codec->SupportsInputFrameRateUpdates() &&
          context->codec->SetInputFrameRate(*input_frame_rate) == 0) {
        std::unique_lock lock(self->stream_senders_mutex_);
        context->applied_input_frame_rate = *input_frame_rate;
      }
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
      const auto encode_start = sample_timings ? StageClock::now() : StageClock::time_point{};
#endif
      frame.SetDetailRepeat(repeat);
      [[maybe_unused]] const int encode_result = context->codec->Encode(
          std::move(frame),
          [weak_self, weak_context, channel_name, queue_delay_ms,
           settings_generation, is_first_callback = true](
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
                measure_encode_delay, encoded_frame, settings_generation);
          });
      if (encode_result < 0 && force_i_frame) self->FullIntraRequest(channel_name);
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
  const bool adaptive = UsesKeyframeSizeBudget(media_config_);
  const bool first = !startup.attempted;
  const bool retry = startup.retry;
  if (first || retry) {
    const auto limit = DesktopStartup::InitialLimit(
        relay_path_state_.load() == 1, frame_bitrate, startup_rtt_ms_.load());
    startup.attempted = true;
    if (retry)
      startup.StepDown(limit);
    else
      startup.limit = limit;
  } else if (!startup.pending && startup.limit.pixels &&
             now_ms >= startup.settle_until_ms) {
    // Fixed resolution uses only a temporary cap. Reconfigure the encoder
    // on the next accepted capture, after the bootstrap IDR has drained.
    const int quality = resolution_adapter_->GetMaxPixelsForQuality();
    const auto previous = context->FittedTarget(quality);
    startup.limit.pixels = 0;
    if (previous != context->FittedTarget(quality)) *force_keyframe = true;
  }

  frame_bitrate = std::max<int64_t>(1, frame_bitrate);
  context->regular_keyframe_size_budget_bytes = adaptive
      ? std::max<int64_t>(MINIRTC_MAX_PAYLOAD_SIZE,
                          frame_bitrate * kDesktopKeyFrameBudgetMs / 8000)
      : 0;
  context->keyframe_size_budget_bytes =
      context->regular_keyframe_size_budget_bytes;
  const bool high_detail = resolution_adapter_->IsHighDetailBalancedHevc();
  const bool large_refresh = high_detail ||
      (video_codec_type_ == VideoCodecType::AV1 &&
       resolution_adapter_->IsHighDetailBalancedDesktop());
  const int64_t recovery_ms = high_detail ? 800 : kStartupKeyFrameBudgetMs;
  context->recovery_keyframe_budget_bytes = adaptive ? std::min<int64_t>(
      large_refresh ? kHighDetailKeyFrameMaxBytes : kStartupKeyFrameMaxBytes,
      frame_bitrate * recovery_ms / 8000) : 0;

  if ((first || retry) && startup.limit.pixels) {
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
      // Continuous scrolling can stall a 720p stream's first upgrade. The
      // first capture precedes encoder creation, so use the negotiated AVC
      // hardware preference and its normal resolution and IDR budgets.
      const bool high_detail_avc = video_codec_type_ == VideoCodecType::H264 &&
          video_codec_hardware_ && video_quality_ == MiniRtcVideoQualityHigh;
      if ((high_detail || high_detail_avc) && !is_congested_.load() &&
          cwnd_reduce_ratio_ <= 0.01) {
        int mapped_width = 0, mapped_height = 0;
        if (resolution_adapter_->GetResolution(
                static_cast<int>(frame_bitrate), context->source_width,
                context->source_height, &mapped_width, &mapped_height) == 0 &&
            mapped_width > width && mapped_height > height) {
          std::tie(width, height) = FitVideoResolution(
              mapped_width, mapped_height, 0, 0, context->encoder_limits, 1920 * 1080);
        }
      }
      context->ApplyResolutionFloor(width, height);
      // Preserve a working HEVC encoder on a live switch.
      if (!high_detail || !context->video_settings_generation ||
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
    startup.oversizes = 0;
    context->awaiting_budget_keyframe = true;
    *force_keyframe = true;
  }
  if (context->StartupExpired(now_ms)) {
    context->ResetStartup();
    *force_keyframe = true;
    return false;
  }
  if (startup.limit.pixels) {
    // Even a very low allocation must leave room for a minimal IDR.
    context->keyframe_size_budget_bytes = std::min<size_t>(
        startup.limit.bytes, std::max<int64_t>(8 * 1024,
            frame_bitrate * kStartupKeyFrameBudgetMs / 8000));
  } else {
    context->keyframe_size_budget_bytes = std::max(
        context->regular_keyframe_size_budget_bytes,
        context->recovery_keyframe_budget_bytes);
  }
  return true;
}

void IceTransportController::NoteKeyframeBudgetFailure(
    const std::shared_ptr<StreamContext>& context, int retry_width,
    int retry_height) {
  // The caller holds stream_senders_mutex_. A budget retry may resize several
  // times, but it is one failed trial and must retain the original backoff.
  const bool probing = context->resolution_upgrade_probe_active;
  const int failed_width =
      context->target_width.value_or(context->source_width);
  const int failed_height =
      context->target_height.value_or(context->source_height);
  // Retain the last deliverable synchronization point across successive
  // reductions. Its measured size is a better recovery target than native.
  const auto& last = context->last_sent_keyframe;
  if (!probing && !context->awaiting_budget_keyframe && last &&
      last->expires_ms > clock_->CurrentTimeMs() &&
      last->width > retry_width && last->height > retry_height &&
      !context->keyframe_resolution_recovery) {
    context->keyframe_resolution_recovery = last;
  }
  context->target_width = std::min(retry_width, failed_width);
  context->target_height = std::min(retry_height, failed_height);
  if (probing) {
    if (context->resolution_upgrade_probe_fast) context->keyframe_resolution_recovery.reset();
    context->target_width = std::min(
        *context->target_width, context->resolution_upgrade_probe_base_width);
    context->target_height = std::min(
        *context->target_height, context->resolution_upgrade_probe_base_height);
  }
  if ((!context->awaiting_budget_keyframe ||
       context->keyframe_same_resolution_retry) &&
      (probing || context->mapped_target_width.has_value())) {
    context->BackoffResolutionUpgrade(clock_->CurrentTimeMs());
  } else {
    context->ClearResolutionUpgradeProbe();
  }
  context->keyframe_limited_upgrade = true;
  context->keyframe_same_resolution_retry = false;
  context->awaiting_budget_keyframe = true;
}

void IceTransportController::MaybeDegradeResolutionOnEncodeTime(
    const std::string& channel_name, int queue_delay_ms,
    const EncodedFrame& encoded_frame, uint64_t settings_generation,
    bool drop_enhancement) {
  std::unique_lock lock(stream_senders_mutex_);
  if (!is_running_.load()) return;
  auto it = stream_senders_.find(channel_name);
  if (it == stream_senders_.end() || !it->second) return;
  std::shared_ptr<StreamContext> context = it->second;
  if (context->video_settings_generation != settings_generation) return;
  const int admission_fps = context->admission_frame_rate.value_or(media_config_.max_frame_rate);
  const bool screen_content =
      media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent;
  // The confirmed ceiling can outlive the allocation (e.g. an idle screen
  // or another display resuming). Check the current media share as well.
  const int64_t media_bps = context->fec_protection.media_bitrate_bps;
  auto budget_resolution = [&](int64_t bps, double min_motion_cost = 0) -> std::pair<int, int> {
    int width = 0, height = 0;
    if (bps <= 0 || !resolution_adapter_ ||
        resolution_adapter_->GetResolution(
            static_cast<int>(std::min<int64_t>(bps, std::numeric_limits<int>::max())),
            context->source_width, context->source_height, &width, &height,
            std::max(context->observed_motion_cost, min_motion_cost)) != 0) {
      return {};
    }
    return {width, height};
  };
  const int reference_fps = VideoAdaptationPolicy::ReferenceFrameRate(admission_fps);
  const int frame_budget_ms = std::max(1, 1000 / std::max(1, reference_fps));
  const int delay_threshold_ms = std::max(4, frame_budget_ms / 2);
  constexpr int kCriticalFrameRate = 20;
  constexpr int kUpgradeProbeInputWaitMs = 5000;
  // A quiet desktop can supply just one refresh per second.
  constexpr int kUpgradeProbeSampleWaitMs =
      kUpgradeProbeInputWaitMs + 1000 * VideoAdaptationPolicy::kMinimumPacerAdmissionSamples;
  constexpr int kQueueBacklogSustainMs = 500;
  constexpr int kCriticalQueueBacklogSustainMs = 250;
  constexpr int kCriticalQueueDelayMs = 100;
  constexpr float kQpEwmaAlpha = 0.10f;
  constexpr int kDowngradeCooldownMs = 1500;

  const int64_t now_ms = clock_->CurrentTimeMs();
  if (context->keyframe_resolution_recovery &&
      now_ms >= context->keyframe_resolution_recovery->expires_ms) {
    context->keyframe_resolution_recovery.reset();
  }
  bool keyframe_recovery = false;
  if (screen_content && context->keyframe_resolution_recovery &&
      resolution_adapter_) {
    const auto& recovery = *context->keyframe_resolution_recovery;
    int budget_width = 0, budget_height = 0;
    const int bitrate = static_cast<int>(std::min<int64_t>(
        std::numeric_limits<int>::max(),
        static_cast<int64_t>(context->keyframe_size_budget_bytes) * 8000 /
            kDesktopKeyFrameBudgetMs));
    keyframe_recovery =
        recovery.projected_bytes > 0 &&
        recovery.projected_bytes <= context->keyframe_size_budget_bytes &&
        context->mapped_target_width.value_or(0) >= recovery.width &&
        context->mapped_target_height.value_or(0) >= recovery.height &&
        static_cast<int64_t>(context->target_width.value_or(0)) *
                context->target_height.value_or(0) <
            static_cast<int64_t>(recovery.width) * recovery.height &&
        resolution_adapter_->GetResolution(
            bitrate, context->source_width, context->source_height,
            &budget_width, &budget_height) == 0 &&
        budget_width >= recovery.width && budget_height >= recovery.height;
  }
  const bool initial_fast_recovery =
      screen_content && context->initial_resolution_recovery &&
      now_ms - context->source_resolution_initialized_ms <= kInitialResolutionRecoveryMs;
  // A prior native trial should not force a recovered desktop up every
  // rung after a sustained cut. Require a full healthy window at the
  // source's maximum media rate before reusing the fast path.
  const bool fully_funded = (context->target_width != context->source_width ||
                             context->target_height != context->source_height) &&
                            HasFullDesktopRate(*context, now_ms);
  bool late_native_recovery = false;
  if (screen_content && !initial_fast_recovery &&
      (!context->native_resolution_probe_attempted || fully_funded) && resolution_adapter_ &&
      context->source_width > 0 && context->source_height > 0 &&
      context->mapped_target_width.value_or(0) >= context->source_width &&
      context->mapped_target_height.value_or(0) >= context->source_height &&
      (context->target_width != context->source_width ||
       context->target_height != context->source_height)) {
    int admission_bitrate = std::numeric_limits<int>::max();
    if (context->keyframe_limited_upgrade &&
        context->keyframe_size_budget_bytes > 0) {
      admission_bitrate = static_cast<int>(std::min<int64_t>(
          admission_bitrate,
          static_cast<int64_t>(context->keyframe_size_budget_bytes) * 8000 /
              kDesktopKeyFrameBudgetMs));
    }
    int width = 0, height = 0;
    late_native_recovery = resolution_adapter_->GetResolution(
                               admission_bitrate, context->source_width,
                               context->source_height, &width, &height) == 0 &&
                           width == context->source_width &&
                           height == context->source_height;
  }
  const bool fast_recovery = initial_fast_recovery || late_native_recovery ||
                             keyframe_recovery ||
                             context->resolution_upgrade_probe_fast;
  const int kFrameRateWindowMs = fast_recovery ? 500 : 1000;
  const int kResourceHealthyDurationMs = fast_recovery ? 500 : 2000;
  constexpr int kNormalUpgradeProbeMs = 2000;
  // A regular intermediate trial may outlive the bottleneck. Once full
  // funding is confirmed, use the usual fast trial's sample window.
  const int kUpgradeProbeMinDurationMs =
      (context->resolution_upgrade_probe_fast || fully_funded) ? 1000 : kNormalUpgradeProbeMs;
  // A completed trial already observes output at the new size.
  const int kPostUpgradeProtectionMs =
      fast_recovery ? 200 : (screen_content ? 1000 : 2000);
  const int upgrade_cooldown_ms =
      fast_recovery ? 200 : (screen_content ? 1000 : 3000);
  if (!resolution_adapter_) return;
  if (video_min_quality_ != MiniRtcVideoQualityFloorOff)
    resolution_adapter_->ObserveQuality(context->quality_floor_cadence, video_min_quality_,
                                        encoded_frame, now_ms, admission_fps);
  context->last_encoder_quality_stats = encoded_frame.QualityStats();
  const float normalized_qp = resolution_adapter_->FeedbackQp(encoded_frame);
  const bool usable_qp = normalized_qp >= 0;
  if (usable_qp) {
    context->normalized_qp_ewma =
        context->normalized_qp_ewma < 0.0f
            ? normalized_qp
            : context->normalized_qp_ewma * (1.0f - kQpEwmaAlpha) +
                  normalized_qp * kQpEwmaAlpha;
  } else {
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
  const uint64_t rate_dropped_total =
      context->video_rate_control.rate_dropped_frames() +
      context->video_rate_control.cwnd_dropped_frames();

  // A probe changes encoder input dimensions. SVC can temporarily transmit
  // only S0 without changing those dimensions or restarting the encoder.
  const bool spatial_svc = encoded_frame.Layers().mode == ScalabilityMode::kL2T2;
  const int encoder_width =
      spatial_svc ? encoded_frame.Width() : encoded_frame.EncodedWidth();
  const int encoder_height =
      spatial_svc ? encoded_frame.Height() : encoded_frame.EncodedHeight();
  // Filtered T1 frames consume encoder time but cannot fund a cadence trial.
  if (!drop_enhancement && context->resolution_upgrade_probe_active &&
      encoder_width == context->resolution_upgrade_probe_target_width &&
      encoder_height == context->resolution_upgrade_probe_target_height) {
    if (context->resolution_upgrade_probe_measurement_started_ms == 0) {
      // Opening a larger hardware session can stall the encode queue once.
      // Start the admission window with the trial's first output so setup
      // drops do not count as sustained pressure at the new resolution.
      context->ResetFrameAdmissionTracking();
      context->resolution_upgrade_probe_measurement_started_ms = now_ms;
      context->resolution_upgrade_probe_capture_start = capture_input_total;
    } else {
      ++context->resolution_upgrade_probe_sample_count;
    }
  }

  bool admission_window_updated = false;
  if (context->frame_admission_window_started_ms == 0) {
    context->frame_admission_window_rate_dropped_start = rate_dropped_total;
    context->frame_admission_window_started_ms = now_ms;
    context->frame_admission_window_capture_start = capture_input_total;
    context->frame_admission_window_pacer_rejected_start =
        pacer_rejected_total;
    context->frame_admission_window_encode_queue_dropped_start =
        encode_queue_dropped_total;
  } else {
    const int64_t admission_window_ms =
        now_ms - context->frame_admission_window_started_ms;
    // End a drop window only when it can actually be evaluated. Cadence
    // diagnostics below use a separate clock even for sparse input.
    const uint64_t captures =
        capture_input_total - context->frame_admission_window_capture_start;
    if (admission_window_ms >= VideoAdaptationPolicy::kFrameHealthWindowMs &&
        captures >= VideoAdaptationPolicy::kMinimumPacerAdmissionSamples) {
      context->frame_admission_capture_samples = captures;
      context->frame_admission_pacer_rejected_samples =
          pacer_rejected_total -
          context->frame_admission_window_pacer_rejected_start;
      context->frame_admission_encode_queue_dropped_samples =
          encode_queue_dropped_total -
          context->frame_admission_window_encode_queue_dropped_start;
      context->frame_admission_rate_dropped_samples =
          rate_dropped_total - context->frame_admission_window_rate_dropped_start;
      context->frame_admission_window_rate_dropped_start = rate_dropped_total;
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
      admission_window_updated = true;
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
    context->window_source_start = context->source_frame_total;
    context->encoded_frame_rate_window_capture_start = capture_input_total;
    // This frame is the interval boundary; count subsequent arrivals only.
    context->encoded_frame_rate_window_frame_count = 0;
  } else {
    ++context->encoded_frame_rate_window_frame_count;
    const int64_t frame_rate_window_ms =
        now_ms - context->encoded_frame_rate_window_started_ms;
    if (frame_rate_window_ms >= kFrameRateWindowMs) {
      context->measured_capture_input_frame_rate =
          VideoAdaptationPolicy::FrameRateForWindow(
              capture_input_total - context->encoded_frame_rate_window_capture_start,
              frame_rate_window_ms);
      context->measured_source_frame_rate =
          VideoAdaptationPolicy::FrameRateForWindow(
              context->source_frame_total - context->window_source_start,
              frame_rate_window_ms);
      context->window_source_start = context->source_frame_total;
      if (screen_content)
        context->UpdateSourcePressure(media_config_.max_frame_rate, frame_rate_window_ms);
      context->encoded_frame_rate_window_capture_start = capture_input_total;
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
      context->encoded_frame_rate_window_started_ms = now_ms;
      context->encoded_frame_rate_window_frame_count = 0;
    }
  }

  const bool encoded_frame_rate_below_minimum =
      context->encoded_frame_rate_ready &&
      context->measured_encoded_frame_rate < reference_fps;
  const bool encoded_frame_rate_persistently_low =
      VideoAdaptationPolicy::IsEncodedFrameRatePersistentlyLow(
          admission_fps, context->encoded_frame_rate_windows,
          context->encoded_frame_rate_valid_window_count);
  const auto frame_health = VideoAdaptationPolicy::EvaluateFrameHealth(
      admission_fps, encoded_frame_rate_persistently_low,
      context->frame_admission_metrics_ready,
      context->measured_capture_input_frame_rate,
      context->frame_admission_capture_samples,
      context->frame_admission_pacer_rejected_samples,
      context->frame_admission_encode_queue_dropped_samples,
      context->frame_admission_rate_dropped_samples);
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

  // At 10 fps one slow frame is the p95 for a full second. If every
  // capture is being delivered, require separate late arrivals spanning
  // the pressure interval before trading pixels for encoder throughput.
  const bool keeping_up = screen_content && context->encoded_frame_rate_ready &&
      context->measured_capture_input_frame_rate > 0 &&
      context->measured_capture_input_frame_rate < reference_fps &&
      context->measured_encoded_frame_rate >= context->measured_capture_input_frame_rate &&
      !frame_health.encode_queue_drop_high;
  const auto repeated_delay = [&](int duration_ms) {
    return !keeping_up || (late_frames >= 3 && last_late_ms - first_late_ms >= duration_ms);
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
            context->encoded_frame_rate_valid_window_count);
    const int64_t since_ms = now_ms - kQueueDelayWindowMs;
    const auto [copy_avg, copy_p95] = context->encode_copy_timing.Summary(since_ms);
    const auto [sync_avg, sync_p95] = context->encode_sync_timing.Summary(since_ms);
    const auto [upload_avg, upload_p95] = context->encoder_upload_timing.Summary(since_ms);
    const auto [submit_avg, submit_p95] = context->encoder_submit_timing.Summary(since_ms);
    LOG_DEBUG(
        "Video frame health: channel={} encoded_fps={} low_windows={}/{} "
        "source_fps={} source_limit_fps={} "
        "capture_fps={} admission_fps={} pacer_reject_percent={} "
        "encode_queue_drop_percent={} delay_avg_ms={} delay_p95_ms={} "
        "resolution={}x{} rate_dropped_total={} cwnd_dropped_total={} "
        "encoder_target_bps={} cwnd_drop_interval={} media_budget_bps={} "
        "encoded_bps={} encoder_utilization={} keyframe_bytes={} pacer_queue_ms={} "
        "applied_target_bps={} encoder_input_fps={} encoder_network_utilization={} "
        "max_frame_bytes={} max_delta_frame_bytes={} max_keyframe_bytes={} "
        "pacer_oldest_ms={} qp={} normalized_qp_ewma={} motion_cost={} "
        "applied_input_fps={} pacer_rejected_total={} "
        "pacer_rejected_expected_queue_only_total={} "
        "pacer_rejected_oldest_wait_only_total={} pacer_rejected_both_total={} "
        "pacer_rejected_projected_total={} copy_avg_us={} copy_p95_us={} encode_sync_avg_us={} "
        "encode_sync_p95_us={} enc_upload_avg_us={} enc_upload_p95_us={} "
        "enc_submit_avg_us={} enc_submit_p95_us={} "
        "spatial_id={} temporal_id={} dropped_t1_total={} "
        "min_short_edge={} min_quality={} quality_floor_fps_limit={}",
        channel_name, context->measured_encoded_frame_rate,
        low_frame_rate_window_count,
        context->encoded_frame_rate_valid_window_count,
        context->measured_source_frame_rate, context->SourceFrameRateLimit(now_ms),
        context->measured_capture_input_frame_rate,
        context->admission_frame_rate.value_or(media_config_.max_frame_rate),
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
        context->observed_motion_cost, context->applied_input_frame_rate,
        context->pacer_rejected_frame_total.load(std::memory_order_relaxed),
        context->pacer_rejected_expected_queue_only_total.load(
            std::memory_order_relaxed),
        context->pacer_rejected_oldest_wait_only_total.load(std::memory_order_relaxed),
        context->pacer_rejected_both_total.load(std::memory_order_relaxed),
        context->pacer_rejected_projected_total, copy_avg, copy_p95, sync_avg,
        sync_p95, upload_avg, upload_p95,
        submit_avg, submit_p95, encoded_frame.Layers().spatial_id,
        encoded_frame.Layers().temporal_id, context->dropped_temporal_enhancements,
        video_min_short_edge_, static_cast<int>(video_min_quality_),
        context->quality_floor_cadence.Limit());
  }
#endif
  if (context->startup.limit.pixels) return;

  // Input cadence is source-driven. Measure actual resource pressure and
  // accumulate evidence across frames, including slow or on-demand capture.
  const bool network_pressure = context->resolution_upgrade_network_blocked ||
                                is_congested_.load() || cwnd_reduce_ratio_ > 0.01;
  const bool send_pressure = network_pressure || frame_health.pacer_rejection_high ||
                             frame_health.rate_control_drop_high;
  const bool encode_pressure =
      frame_health.encode_queue_drop_high || normal_queue_pressure ||
      context->p95_encode_queue_delay_ms >= frame_budget_ms;
  const bool healthy_queues =
      context->frame_admission_metrics_ready &&
      context->encode_queue_delay_window_ready && !send_pressure && !encode_pressure;
  const bool h264_screen = screen_content && video_codec_type_ == VideoCodecType::H264;
  const auto profile = resolution_adapter_->Profile();
  const float admission_qp = screen_content && healthy_queues
                                 ? profile.upgrade_qp : kMaxNormalizedQpForUpgrade;
  bool recover_cadence = false;
  // Learn the cost of this stream's motion once per admission window.
  // Hold it through a resize trial so its IDR cannot invalidate the trial.
  if (screen_content && resolution_adapter_ && admission_window_updated &&
      !context->resolution_upgrade_probe_active) {
    const bool usable = !spatial_svc && !context->freeze_resolution && usable_qp;
    const double delta_bits =
        usable ? context->video_rate_control.MeanDeltaBits(now_ms) : 0;
    context->observed_motion_cost = resolution_adapter_->UpdateMotionCost(
        encoder_width, encoder_height, delta_bits, context->observed_motion_cost,
        healthy_queues && context->normalized_qp_ewma <= admission_qp);
    // With a quality floor, spend more time on each picture before
    // exchanging pixels for a higher cadence.
    if (video_min_quality_ == MiniRtcVideoQualityFloorOff &&
        resolution_adapter_->IsHighDetailBalancedDesktop() &&
        media_config_.max_frame_rate >= VideoAdaptationPolicy::CadenceRecovery::kTargetFps) {
      const bool sustained = context->cadence_recovery.Observe(
          admission_fps, context->quality_frame_rate_limit,
          context->normalized_qp_ewma, context->measured_encoded_frame_rate,
          context->static_content_candidate ? 0 : delta_bits,
          context->video_rate_control.target_bitrate_bps(), profile);
      if (sustained && healthy_queues && paced_sender_ &&
          !context->awaiting_budget_keyframe &&
          VideoAdaptationPolicy::IsBandwidthStartupGraceElapsed(
              now_ms, context->source_resolution_initialized_ms) &&
          now_ms - context->last_resolution_change_ms >=
              VideoAdaptationPolicy::kBandwidthResolutionCooldownMs) {
        const auto queue = paced_sender_->GetVideoBacklog();
        recover_cadence = !queue.keyframe_ssrc &&
            std::max(queue.remaining, queue.oldest) <= TimeDelta::Millis(20);
      }
    }
  }

  // The resize IDR briefly raises QP. Let the trial's own rollback
  // threshold judge it before the governor cuts another frame-rate rung.
  // Otherwise successive successful resizes can ratchet 30 fps down to 15,
  // especially on long-RTT links where the trial runs for several windows.
  if (VideoAdaptationPolicy::ShouldUpdateQualityFrameRateLimit(
          screen_content, admission_window_updated,
          context->resolution_upgrade_probe_active)) {
    // Keep the cap across a spatial trial. Resetting it with the QP
    // estimator would raise both pixel count and cadence on the same IDR.
    context->quality_frame_rate_limit = VideoAdaptationPolicy::QualityFrameRateLimit(
        admission_fps, context->quality_frame_rate_limit,
        context->normalized_qp_ewma, profile, healthy_queues);
    // A small picture at its encoder ceiling can sit between the upgrade
    // and downgrade QP thresholds even after the path fully recovers.
    if ((initial_fast_recovery || fully_funded) && healthy_queues &&
        admission_fps > VideoAdaptationPolicy::kBalancedFrameRate &&
        context->normalized_qp_ewma > admission_qp &&
        context->mapped_target_width.value_or(0) > encoder_width)
      context->quality_frame_rate_limit = VideoAdaptationPolicy::kBalancedFrameRate;
  }
  if (send_pressure || encode_pressure) {
    context->upgrade_observed_frames = 0;
  } else if (context->upgrade_observed_frames <
             VideoAdaptationPolicy::kMinimumPacerAdmissionSamples) {
    ++context->upgrade_observed_frames;
  }
  update_since(healthy_queues, context->upgrade_resources_healthy_since_ms);
  const bool resources_ready =
      context->upgrade_observed_frames >=
          VideoAdaptationPolicy::kMinimumPacerAdmissionSamples &&
      context->upgrade_resources_healthy_since_ms > 0 &&
      now_ms - context->upgrade_resources_healthy_since_ms >=
          kResourceHealthyDurationMs;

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
    auto weak_self = weak_from_this();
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
      resources_ready && !context->resolution_upgrade_probe_active &&
      context->encoding_speed_priority_enabled &&
      context->average_encode_queue_delay_ms < delay_threshold_ms &&
      (context->normalized_qp_ewma < 0.0f ||
       context->normalized_qp_ewma <= admission_qp);
  if (balanced_pipeline_healthy) {
    if (set_encoding_speed_priority(false)) {
      return;
    }
  }

  auto base = [&]() -> std::pair<int, int> {
    if (context->target_width && context->target_height)
      return {*context->target_width, *context->target_height};
    return {encoder_width, encoder_height};
  };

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
    const bool probe_window_ready = probe_duration_ms >= kUpgradeProbeMinDurationMs;
    const bool probe_send_pressure =
        (probe_window_ready && send_pressure) || sustained_high_pacer_rejection;
    const bool probe_static = context->static_content_candidate ||
                              context->resolution_upgrade_probe_static;
    bool insufficient_bitrate = false;
    if (probe_window_ready && !probe_send_pressure) {
      // Price a moving desktop at balanced cadence, matching the upgrade
      // selection budget. Otherwise a size that only fits at the 15 fps
      // spatial floor can pass the trial and then halve the frame rate.
      const bool price_at_balanced_cadence =
          VideoAdaptationPolicy::PriceUpgradeAtBalancedCadence(
              resolution_adapter_->IsHighDetailBalancedDesktop(), probe_static,
              media_config_.max_frame_rate,
              context->measured_source_frame_rate);
      const auto [width, height] = budget_resolution(
          media_bps, price_at_balanced_cadence ? profile.motion_fraction : 0);
      insufficient_bitrate = int64_t(width) * height <
          int64_t(context->resolution_upgrade_probe_target_width) *
              context->resolution_upgrade_probe_target_height;
    }
    // The trial must preserve the cadence it was priced at. A larger
    // picture that only encodes at 15-20 fps on a 60 fps scrolling desktop
    // is a regression even when bitrate, QP and queues all look healthy.
    const bool probe_frame_rate_low =
        probe_window_ready &&
        !VideoAdaptationPolicy::ProbeMaintainsCadence(
            media_config_.max_frame_rate, probe_frame_rate,
            context->measured_source_frame_rate, probe_static);
    // Opening the new AV1 sequence can delay one queued input. At fewer
    // than 20 samples that single wait is the entire P95. Let the trial
    // collect the remaining samples, but retain all sustained pressure gates.
    const bool isolated_av1_setup_delay =
        video_codec_type_ == VideoCodecType::AV1 && resolution_adapter_->IsBalancedDesktop() &&
        measurement_started && late_frames == 1 &&
        first_late_ms >= context->resolution_upgrade_probe_measurement_started_ms &&
        first_late_ms - context->resolution_upgrade_probe_measurement_started_ms <=
            kCriticalQueueBacklogSustainMs &&
        !frame_health.encode_queue_drop_high;
    const bool probe_backlogged =
        (probe_window_ready && encode_pressure && !isolated_av1_setup_delay) ||
        sustained_high_encode_queue_drop ||
        sustained_encode_backlog || sustained_severe_encode_backlog ||
        sustained_critical_encode_backlog ||
        (startup_critical_encode_backlog && probe_duration_ms >= kDowngradeCooldownMs);
    // Count observations at the new size, without requiring a fixed number
    // of frames per second or assuming unobserved frames were dropped.
    const bool insufficient_samples = !context->frame_admission_metrics_ready ||
        probe_capture_samples < VideoAdaptationPolicy::kMinimumPacerAdmissionSamples ||
        context->resolution_upgrade_probe_sample_count <
            VideoAdaptationPolicy::kMinimumPacerAdmissionSamples;
    // A recovering desktop encoder temporarily raises QP after a resize.
    // Keep separate admission and rollback thresholds to avoid flipping
    // between two sizes at full frame rate with an empty send queue.
    float rollback_qp = kMaxNormalizedQpForUpgrade;
    if (h264_screen ||
        (screen_content && !sustained_high_pacer_rejection &&
         (context->keyframe_limited_upgrade ||
          resolution_adapter_->IsHighDetailBalancedDesktop()))) {
      rollback_qp = profile.rollback_qp;
    }
    const bool probe_qp_too_high =
        probe_window_ready && !insufficient_samples &&
        context->normalized_qp_ewma > rollback_qp;

    // The resize IDR is charged to the frame dropper, but its cost is
    // transient. At full capacity observe one more window of deltas
    // before attributing local rate drops or elevated QP to the new size.
    // At low cadence the 15th capture can arrive after the deadline.
    // Do not roll back on the preceding window's drops while waiting for
    // that sample. Bound the extension in case the desktop goes quiet.
    constexpr int kSettleMs = kNormalUpgradeProbeMs + VideoAdaptationPolicy::kFrameHealthWindowMs;
    const bool awaiting_drop_sample =
        frame_health.rate_control_drop_high && !admission_window_updated &&
        probe_duration_ms < kSettleMs + VideoAdaptationPolicy::kFrameHealthWindowMs;
    if (measurement_started && probe_window_ready &&
        (frame_health.rate_control_drop_high || probe_qp_too_high) &&
        !network_pressure && !frame_health.pacer_rejection_high &&
        !sustained_high_pacer_rejection && !probe_backlogged && !insufficient_bitrate &&
        !probe_frame_rate_low &&
        (probe_duration_ms < kSettleMs || awaiting_drop_sample) &&
        HasFullDesktopRate(*context, now_ms))
      return;

    // A pause can consume the observation window while the resize IDR
    // still dominates the average. If deltas have recovered, allow
    // up to one balanced second of samples, without relaxing the QP limit.
    if (screen_content && context->resolution_upgrade_probe_fast &&
        probe_qp_too_high && !probe_send_pressure && !insufficient_bitrate &&
        !probe_backlogged && !probe_frame_rate_low) {
      const bool qp_recovering =
          resolution_adapter_->IsHighDetailBalancedDesktop() && usable_qp &&
          context->last_encoder_quality_stats.NormalizedQp() <= rollback_qp &&
          context->resolution_upgrade_probe_sample_count <
              VideoAdaptationPolicy::kBalancedFrameRate &&
          probe_duration_ms < kUpgradeProbeSampleWaitMs;
      if (probe_duration_ms < kNormalUpgradeProbeMs || qp_recovering) return;
    }

    if (probe_start_timed_out || probe_send_pressure || insufficient_bitrate ||
        probe_backlogged || probe_qp_too_high || probe_frame_rate_low) {
      const int rollback_width =
          context->resolution_upgrade_probe_base_width;
      const int rollback_height =
          context->resolution_upgrade_probe_base_height;
      const int failed_width =
          context->resolution_upgrade_probe_target_width;
      const int failed_height =
          context->resolution_upgrade_probe_target_height;
      if (context->resolution_upgrade_probe_fast) context->keyframe_resolution_recovery.reset();
      const int backoff_ms = context->BackoffResolutionUpgrade(now_ms, probe_backlogged);

      LOG_INFO(
          "Resolution upgrade probe failed: channel={} reason={} fps={} "
          "capture_fps={} rate_drops={} pacer_reject_percent={} "
          "encode_queue_drop_percent={} media_bps={} delay_avg_ms={} delay_p95_ms={} qp={} "
          "target={}x{} rollback={}x{} backoff_ms={} qp_ewma={} qp_limit={}",
          channel_name,
          probe_start_timed_out ? "resolution_not_applied" :
          insufficient_bitrate ? "insufficient_bitrate" :
          probe_frame_rate_low ? "low_frame_rate" :
          probe_send_pressure && frame_health.pacer_rejection_high ? "pacer_rejection" :
          probe_send_pressure && frame_health.rate_control_drop_high ? "rate_control" :
          probe_send_pressure ? "network_pressure" :
          probe_backlogged ? "encode_backlog" : "high_qp",
          probe_frame_rate, probe_capture_rate,
          context->frame_admission_rate_dropped_samples,
          context->measured_pacer_rejection_percent,
          context->measured_encode_queue_drop_percent,
          context->fec_protection.media_bitrate_bps,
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
      context->quality_floor_cadence = {};
      context->post_upgrade_protection_until_ms = 0;
      return;
    }

    if (probe_window_ready && insufficient_samples) {
      if (probe_duration_ms < kUpgradeProbeSampleWaitMs) return;
      // No evidence for adopting a larger size. Restore the last verified
      // size without counting a quiet source as an overload failure.
      context->target_width = context->resolution_upgrade_probe_base_width;
      context->target_height = context->resolution_upgrade_probe_base_height;
      context->ClearResolutionUpgradeProbe();
      context->next_resolution_upgrade_probe_ms = now_ms + upgrade_cooldown_ms;
      context->last_resolution_change_ms = now_ms;
      context->ResetEncodedFrameRateTracking();
      context->ResetEncoderQualityTracking();
      context->ResetEncodeQueueDelayTracking();
      context->quality_floor_cadence = {};
      return;
    }
    if (probe_window_ready) {
      LOG_INFO(
          "Resolution upgrade probe succeeded: channel={} target={}x{} "
          "fps={} capture_fps={} qp={} delay_avg_ms={} delay_p95_ms={} "
          "duration_ms={} samples={}",
          channel_name, context->resolution_upgrade_probe_target_width,
          context->resolution_upgrade_probe_target_height, probe_frame_rate,
          probe_capture_rate, context->last_encoder_quality_stats.qp,
          context->average_encode_queue_delay_ms,
          context->p95_encode_queue_delay_ms, probe_duration_ms,
          context->resolution_upgrade_probe_sample_count);
      if (context->target_width == context->source_width &&
          context->target_height == context->source_height) {
        context->initial_resolution_recovery = false;
      }
      context->upgrade_failure.OnSuccess(context->resolution_upgrade_probe_target_width *
                                         context->resolution_upgrade_probe_target_height);
      context->ResetResolutionUpgradeProbe();
      context->last_resolution_change_ms = now_ms;
      context->post_upgrade_protection_until_ms =
          now_ms + kPostUpgradeProtectionMs;
      // Keep the successful trial's queue observations for the next recovery
      // decision. Clearing them adds another warmup interval at every rung.
      if (!screen_content) {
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

  // A fast encoder can still produce deltas the pacer cannot drain.
  // Check a fresh admission window and low encoder output together.
  // Exclude static content and the drain time of a queued IDR.
  const bool pacer_overload =
      admission_window_updated && sustained_high_pacer_rejection &&
      context->encoded_frame_rate_ready &&
      context->measured_encoded_frame_rate < kCriticalFrameRate &&
      resolution_adapter_->IsBalancedDesktop() && !spatial_svc &&
      !context->static_content_candidate && !context->freeze_resolution &&
      !context->startup.pending && !context->startup.limit.pixels &&
      !context->awaiting_budget_keyframe &&
      paced_sender_ && !paced_sender_->GetVideoBacklog().keyframe_ssrc;
  // A low source cadence alone cannot be corrected by reducing pixels.
  if (!recover_cadence && !pacer_overload &&
      !startup_critical_encode_backlog && !sustained_encode_backlog) {
    // Sparse desktop updates rarely collect 15 new samples before the page
    // changes again. Allow one measured step on a quiet, loss-free queue.
    // Keep the ordinary trial, IDR byte check and rollback on resumed motion.
    const auto windows = context->encoded_frame_rate_valid_window_count;
    const bool no_recent_drops =
        pacer_rejected_total == context->frame_admission_window_pacer_rejected_start &&
        encode_queue_dropped_total == context->frame_admission_window_encode_queue_dropped_start &&
        rate_dropped_total == context->frame_admission_window_rate_dropped_start &&
        (!admission_window_updated ||
         (!context->frame_admission_pacer_rejected_samples &&
          !context->frame_admission_encode_queue_dropped_samples &&
          !context->frame_admission_rate_dropped_samples));
    bool quiet_probe = false;
    if (encoded_frame_rate_window_updated && windows >= 2 && !keyframe_recovery &&
        resolution_adapter_ && resolution_adapter_->IsHighDetailBalancedDesktop() &&
        context->freeze_resolution && context->static_content_candidate &&
        !context->awaiting_budget_keyframe && !send_pressure && !encode_pressure &&
        context->encode_queue_delay_window_ready && usable_qp && paced_sender_ &&
        context->normalized_qp_ewma <= admission_qp && no_recent_drops &&
        (context->last_static_detail_refresh_ms < 0 ||
         now_ms - context->last_static_detail_refresh_ms >= kStaticDetailRefreshIntervalMs) &&
        VideoAdaptationPolicy::CanProbeQuietDesktop(
            context->encoded_frame_rate_windows[windows - 2],
            context->measured_capture_input_frame_rate, context->measured_encoded_frame_rate,
            context->video_rate_control.target_bitrate_bps(),
            context->video_rate_control.encoded_bitrate_bps(now_ms),
            context->video_rate_control.max_delta_frame_bytes(now_ms))) {
      const auto queue = paced_sender_->GetVideoBacklog();
      quiet_probe = !queue.keyframe_ssrc &&
          std::max(queue.remaining, queue.oldest) <= TimeDelta::Millis(20);
    }
    if ((!resources_ready && !quiet_probe) ||
        !context->target_width || !context->target_height ||
        !context->mapped_target_width || !context->mapped_target_height ||
        (!keyframe_recovery && now_ms < context->next_resolution_upgrade_probe_ms) ||
        now_ms - context->last_resolution_change_ms < upgrade_cooldown_ms) {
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

    const bool require_meaningful_step =
        resolution_adapter_->IsHighDetailBalancedDesktop() ||
        (h264_screen && video_quality_ == MiniRtcVideoQualityHigh);
    // Even-pixel rounding can make the next rung too small to ever pass
    // the resize hysteresis (e.g. 320x180 -> 352x198). In that case the
    // second rung is the smallest useful step, even after a failed trial.
    const bool first_step_too_small =
        require_meaningful_step &&
        !VideoAdaptationPolicy::IsMeaningfulBandwidthDownscale(
            int64_t(nw) * nh, int64_t(bw) * bh);
    constexpr int64_t kFastRecoveryMaxPixels = 1280 * 720;
    const bool can_skip_small_rung =
        screen_content &&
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
    if (first_step_too_small || can_skip_small_rung) {
      const auto second = resolution_adapter_->GetNextHigherResolution(
          nw, nh, context->source_width, context->source_height);
      const int64_t second_area =
          static_cast<int64_t>(second.first) * second.second;
      if (second.first > 0 && second.second > 0 &&
          (first_step_too_small || second_area <= kFastRecoveryMaxPixels) &&
          second_area <= static_cast<int64_t>(*context->mapped_target_width) *
                             *context->mapped_target_height) {
        nw = second.first;
        nh = second.second;
      }
    }

    const auto next_step = std::make_pair(nw, nh);
    // Missing HEVC QP can be replaced by sustained delivery evidence.
    // A known high QP still limits the trial to the next rung.
    const bool unreported_hevc_qp = context->normalized_qp_ewma < 0 &&
        resolution_adapter_->IsHighDetailBalancedHevc() && fully_funded && healthy_queues;
    if (!quiet_probe && fast_recovery &&
        (unreported_hevc_qp || (context->normalized_qp_ewma >= 0 &&
                                context->normalized_qp_ewma <= admission_qp))) {
      int quality_width = context->source_width,
          quality_height = context->source_height;
      if (resolution_adapter_->GetResolution(
              std::numeric_limits<int>::max(), context->source_width,
              context->source_height, &quality_width, &quality_height) == 0) {
        nw = std::min(*context->mapped_target_width, quality_width);
        nh = std::min(*context->mapped_target_height, quality_height);
      }
    }
    if (keyframe_recovery) {
      nw = context->keyframe_resolution_recovery->width;
      nh = context->keyframe_resolution_recovery->height;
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
    // At confirmed full rate let the measured IDR and pacer checks
    // below pick the largest affordable size. Keep the conservative
    // step after a failed trial until an intermediate size succeeds.
    const bool direct_resize = fully_funded && healthy_queues &&
        context->resolution_upgrade_probe_failure_count == 0;
    if (fast_recovery && !keyframe_recovery && !direct_resize) {
      // A 480-pixel-wide bootstrap frame is a poor predictor of a 4K IDR.
      // Establish a usable rollback size before attempting a large resize.
      // Keep the tighter bound after an oversized keyframe.
      if (context->keyframe_limited_upgrade) {
        std::tie(nw, nh) = FitVideoResolution(nw, nh, bw * 3 / 2, bh * 3 / 2);
      } else if (initial_fast_recovery ||
                 (late_native_recovery && resolution_adapter_->IsHighDetailBalancedDesktop())) {
        std::tie(nw, nh) = FitVideoResolution(nw, nh, bw * 2, bh * 2);
      }
    }
    size_t upgrade_budget = context->keyframe_size_budget_bytes;
    const bool check_pacer = screen_content && paced_sender_;
    if (check_pacer) {
      const auto backlog = paced_sender_->GetVideoBacklog();
      if (backlog.keyframe_ssrc ||
          backlog.remaining >= TimeDelta::Millis(frame_budget_ms)) {
        return;
      }
      upgrade_budget = UpgradeKeyframeBudget(*context, now_ms, backlog);
      if (upgrade_budget == 0) return;
    }
    // During sustained motion, price a resize at balanced cadence. Pricing
    // the next picture at the 15 fps floor can halve the frame rate as
    // soon as the resize succeeds, including when a quality floor is set:
    // the floor governs bandwidth drops, not cadence at upgrade time.
    // Leave idle refreshes and cheap delta updates alone, and keep the
    // usual hysteresis after resizing.
    const int ceiling = resolution_adapter_->MaxMediaBitrate(bw, bh);
    const int encoder_bps = context->video_rate_control.target_bitrate_bps();
    // A full-rate capturer can be sending just a caret or a few glyphs.
    // Keep the spatial budget if recent deltas already fit at 30 fps
    // with half the allocation and without coarse quantization.
    const bool cheap_updates = usable_qp && context->normalized_qp_ewma <= 0.5f &&
        context->video_rate_control.DeltaFrameRateForBudget(now_ms, encoder_bps / 2) >=
            VideoAdaptationPolicy::kBalancedFrameRate;
    const bool preserve_cadence =
        VideoAdaptationPolicy::ShouldPreserveUpgradeCadence(
            resolution_adapter_->IsHighDetailBalancedDesktop(), keyframe_recovery,
            quiet_probe, fully_funded, cheap_updates,
            media_config_.max_frame_rate, context->measured_source_frame_rate,
            context->static_content_candidate,
            context->video_rate_control.encoded_bitrate_bps(now_ms), encoder_bps);
    // A probe can briefly lift the allocation before the encoder budget
    // catches up. Ignore a cap imposed solely by the current picture size.
    const int64_t upgrade_bps = preserve_cadence && encoder_bps > 0 && encoder_bps < ceiling
        ? std::min<int64_t>(media_bps, encoder_bps) : media_bps;
    auto [budget_width, budget_height] = budget_resolution(
        upgrade_bps, preserve_cadence ? profile.motion_fraction : 0);
    if (!keyframe_recovery && resolution_adapter_->IsBalancedDesktop()) {
      const int pixels = MaxUpgradePixels(*context, now_ms, upgrade_budget);
      if (int64_t(budget_width) * budget_height > pixels) {
        std::tie(budget_width, budget_height) = FitVideoResolution(
            context->source_width, context->source_height, budget_width, budget_height,
            context->encoder_limits, pixels);
      }
    }
    if (int64_t(budget_width) * budget_height < int64_t(nw) * nh) {
      nw = budget_width;
      nh = budget_height;
    }
    if (int64_t(nw) * nh <= int64_t(bw) * bh) return;

    if (upgrade_budget && (context->keyframe_limited_upgrade || check_pacer)) {
      const auto& last = context->last_sent_keyframe;
      // A low-rate bootstrap IDR can be smaller than a single delta at
      // the recovered rate. Leave room for intra coding at the new size.
      double refresh_bytes_per_pixel = 0;
      if (initial_fast_recovery && check_pacer && !keyframe_recovery &&
          bw > 0 && bh > 0) {
        refresh_bytes_per_pixel =
            2.0 * context->video_rate_control.max_delta_frame_bytes(now_ms) /
            (int64_t(bw) * bh);
      }
      auto fits = [&](int width, int height) {
        const int64_t pixels = int64_t(width) * height;
        const int64_t failed_pixels = context->keyframe_failed_pixels;
        if (context->keyframe_limited_upgrade && !keyframe_recovery &&
            now_ms - context->keyframe_failure_ms < 30000 && failed_pixels > 0) {
          if (pixels >= failed_pixels && upgrade_budget < context->keyframe_failed_bytes)
            return false;
          // A tiny in-place refresh underestimates a resize IDR. For a
          // nearby smaller rung use the same 25% prediction margin as
          // keyframe recovery, so a retry does not force another large IDR.
          if (check_pacer && pixels < failed_pixels && pixels * 2 >= failed_pixels &&
              context->keyframe_failed_bytes * 1.25 * pixels >
                  static_cast<double>(upgrade_budget) * failed_pixels)
            return false;
        }
        if (refresh_bytes_per_pixel * pixels > upgrade_budget)
          return false;
        if (!check_pacer || !last || last->expires_ms <= now_ms) return true;
        // Near native, resampling text can cost more than sending it
        // unscaled. After a clean window use the measured bytes without
        // the prediction margin. Actual packet admission is unchanged.
        double projected = last->projected_bytes;
        if (width == context->source_width && height == context->source_height &&
            pixels <= int64_t(last->width) * last->height * 2 &&
            CanRetryLargeResize(*context, now_ms))
          projected /= kKeyframeProjectionMargin;
        return projected * pixels <=
               static_cast<double>(upgrade_budget) * last->width * last->height;
      };
      // Use the largest affordable intermediate rung. Falling straight back
      // to the smallest step costs a new IDR and a trial window at each rung.
      while (!fits(nw, nh)) {
        if (keyframe_recovery || next_step.first * next_step.second >= nw * nh)
          return;
        const auto lower = resolution_adapter_->GetNextLowerResolution(
            nw, nh, context->source_width, context->source_height);
        std::tie(nw, nh) = lower.first > next_step.first ? lower : next_step;
      }
      if (resolution_adapter_->IsHighDetailBalancedDesktop() && !keyframe_recovery &&
          !quiet_probe && !video_resolution_width_ && !video_resolution_height_) {
        // Respect both the confirmed ceiling and the current allocation.
        // Never enlarge a step already limited by a failed refresh.
        const int64_t max_pixels = context->keyframe_limited_upgrade
            ? int64_t(nw) * nh
            : std::min({int64_t(budget_width) * budget_height, int64_t(bw) * bh * 4,
                        int64_t(*context->mapped_target_width) * *context->mapped_target_height});
        const auto [w, h] = VideoAdaptationPolicy::PreferIntegerScale(
            context->source_width, context->source_height, int64_t(bw) * bh,
            nw, nh, max_pixels);
        if ((w != nw || h != nh) && fits(w, h)) {
          LOG_DEBUG("Prefer integer desktop scale: {}x{} -> {}x{}", nw, nh, w, h);
          nw = w;
          nh = h;
        }
      }
    }
    if (nw * nh <= bw * bh) {
      return;
    }
    // Avoid a resize IDR (and a second one on rollback) for a small
    // bandwidth fluctuation. Keep native and previously delivered sizes
    // eligible even when the last step is small.
    if (require_meaningful_step && !keyframe_recovery &&
        (nw != context->source_width || nh != context->source_height) &&
        !VideoAdaptationPolicy::IsMeaningfulBandwidthDownscale(
            int64_t(nw) * nh, int64_t(bw) * bh)) {
      return;
    }
    // The startup picture's bitrate cap can keep its QP high even after
    // the link supports a larger picture. Try the new size once and let
    // the usual rollback checks judge its actual quality.
    // The startup IDR records the fitted picture. A 324x182 budget can
    // produce 322x182 after aspect-ratio and NV12 alignment.
    const auto fitted = context->FittedTarget(resolution_adapter_->GetMaxPixelsForQuality());
    const bool startup_picture = context->startup.sent_pixels > 0 &&
        int64_t(fitted.first) * fitted.second <= context->startup.sent_pixels;
    // A subsequent FIR clears the startup IDR record. A small encoder
    // running at its ceiling can itself put the link in ALR. Permit one
    // step within the trial's QP tolerance if the next ceiling is funded.
    const bool capped_picture =
        context->freeze_resolution &&
        context->video_rate_control.target_bitrate_bps() >= ceiling &&
        (h264_screen || resolution_adapter_->IsHighDetailBalancedDesktop()) &&
        context->normalized_qp_ewma >= 0 &&
        context->normalized_qp_ewma <= profile.rollback_qp;
    const bool can_upgrade_after_startup =
        initial_fast_recovery && (startup_picture || capped_picture) &&
        context->resolution_upgrade_probe_failure_count == 0 && healthy_queues &&
        !is_congested_.load() && cwnd_reduce_ratio_ <= 0.01 &&
        context->fec_protection.media_bitrate_bps > ceiling &&
        context->fec_protection.media_bitrate_bps >=
            resolution_adapter_->MaxMediaBitrate(nw, nh);
    // The current size caps the encoder independently of available bandwidth.
    // At balanced cadence allow the next rung within the rollback threshold.
    // The cooldown and failed-size ceiling above also bound a retry.
    const bool capped_recovery = fully_funded && healthy_queues &&
        admission_fps <= VideoAdaptationPolicy::kBalancedFrameRate &&
        context->normalized_qp_ewma <= profile.rollback_qp;
    if (!can_upgrade_after_startup && !capped_recovery &&
        context->normalized_qp_ewma > admission_qp) {
      return;
    }

    if (quiet_probe) {
      const int resume_fps =
          VideoAdaptationPolicy::ReferenceFrameRate(media_config_.max_frame_rate);
      if (resolution_adapter_->FrameRateForBudget(
              context->video_rate_control.target_bitrate_bps(), nw, nh, 0, 0,
              video_min_quality_) < resume_fps)
        return;
      context->last_static_detail_refresh_ms = now_ms;
    }
    LOG_INFO("Resolution upgrade probe started: channel={} {}x{} -> {}x{} quiet={}",
             channel_name, bw, bh, nw, nh, quiet_probe);
    if (keyframe_recovery && nw == context->keyframe_resolution_recovery->width &&
        nh == context->keyframe_resolution_recovery->height) {
      context->keyframe_resolution_recovery.reset();
    }
    context->BeginResolutionUpgrade(nw, nh, resolution_adapter_->GetMaxPixelsForQuality(),
                                    now_ms, fast_recovery, /*still=*/false);
    return;
  }

  // Downgrade
  auto [bw, bh] = base();
  if (context->last_resolution_change_ms > 0 &&
      now_ms - context->last_resolution_change_ms < kDowngradeCooldownMs) {
    context->encode_exceed_count = 0;
    return;
  }

  int downgrade_steps = 1;
  if (pacer_overload && !sustained_encode_backlog && !startup_critical_encode_backlog) {
    // Avoid a large resize on a brief rate dip. Take a second step only
    // when output is in single digits and nearly a third of captures fail.
    if (context->measured_encoded_frame_rate < 10 &&
        context->measured_pacer_rejection_percent >= 30)
      downgrade_steps = 2;
  } else if (recover_cadence || (keeping_up && !startup_critical_encode_backlog)) {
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
  context->ApplyResolutionFloor(nw, nh);
  if (nw <= 0 || nh <= 0 || nw >= bw || nh >= bh) {
    context->encode_exceed_count = 0;
    return;
  }

  if (recover_cadence) {
    // Exchanging one spatial rung (~77% of the pixels) for 15 -> 20 fps
    // keeps the pixel rate nearly constant. Let normal QP control back off
    // again if the new size still proves too expensive.
    const int bps = context->video_rate_control.target_bitrate_bps();
    constexpr int kTargetFps = VideoAdaptationPolicy::CadenceRecovery::kTargetFps;
    if (resolution_adapter_->FrameRateForBudget(bps, nw, nh, 0) < kTargetFps) return;
    context->cadence_recovery.attempted = true;
    context->quality_frame_rate_limit = kTargetFps;
  } else if (pacer_overload) {
    // The previous picture's QP cap needs healthy queues to lift, but
    // long frame intervals can themselves keep the pacer full. Reprice
    // the smaller picture while retaining the user's quality target.
    context->quality_frame_rate_limit = 0;
  }

  // A smaller frame can immediately drain the encode queue. Its first
  // healthy samples do not prove the previous size was sustainable.
  if (resolution_adapter_->IsBalancedDesktop()) {
    context->initial_resolution_recovery = false;
    context->upgrade_window = {};
    context->next_resolution_upgrade_probe_ms = std::max(
        context->next_resolution_upgrade_probe_ms,
        now_ms + VideoAdaptationPolicy::kBandwidthResolutionCooldownMs);
  }

  LOG_INFO(
      "Adaptive resolution downgrade: channel={} policy=balanced delay_avg_ms={} "
      "delay_p95_ms={} budget_ms={} encoded_fps={} capture_fps={} "
      "pacer_reject_percent={} encode_queue_drop_percent={} "
      "low_encoded={} low_capture={} high_pacer_reject={} "
      "high_encode_queue_drop={} qp={} steps={} {}x{} -> {}x{} cadence_recovery={}",
      channel_name, context->average_encode_queue_delay_ms,
      context->p95_encode_queue_delay_ms, frame_budget_ms,
      context->measured_encoded_frame_rate,
      context->measured_capture_input_frame_rate,
      context->measured_pacer_rejection_percent,
      context->measured_encode_queue_drop_percent,
      sustained_low_encoded_frame_rate, sustained_low_capture_frame_rate,
      sustained_high_pacer_rejection,
      sustained_high_encode_queue_drop,
      context->last_encoder_quality_stats.qp, downgrade_steps, bw, bh, nw, nh,
      recover_cadence);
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

void IceTransportController::FullIntraRequestAllVideoStreams() {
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
    force_i_frame_streams_.insert(channel_name);
  }
}

void IceTransportController::FullIntraRequest(uint32_t media_ssrc) {
  if (!media_ssrc) {
    FullIntraRequestAllVideoStreams();
    return;
  }

  std::unique_lock lock(stream_senders_mutex_);
  for (const auto& [name, context] : stream_senders_) {
    if (!context || context->type != StreamType::kVideo ||
        context->ssrc.value_or(0) != media_ssrc || name.empty()) continue;
    // FIRs can cross the start of a new IDR. Give queued startup packets
    // their assembly window, but let a subsequent FIR recover a lost IDR.
    const int64_t now_ms = clock_->CurrentTimeMs();
    auto& startup = context->startup;
    if (now_ms < startup.guard_until_ms) return;
    if (context->last_keyframe_enqueue_us && paced_sender_ &&
        paced_sender_->GetVideoBacklog().keyframe_ssrc == media_ssrc) {
      const int64_t age_ms = now_ms - *context->last_keyframe_enqueue_us / 1000;
      if (now_ms < startup.recovery_until_ms ||
          age_ms < video_recovery::SoftFrameRecoveryDeadlineMs(0)) return;
    }
    startup.RequestRetry(now_ms);
    FullIntraRequest(name);
    return;
  }
  LOG_WARN("Ignoring FIR for unknown media SSRC {}", media_ssrc);
}

// Called with stream_senders_mutex_ held. Only discardable T1 pictures can
// be skipped without breaking the reference chain of subsequent pictures.
bool IceTransportController::ShouldDropTemporalEnhancement(
    StreamContext& context, const EncodedFrame& frame) const {
  if (!frame.IsDiscardable()) return false;
  if (context.max_temporal_id == 0) return true;

  size_t available_bytes = std::numeric_limits<size_t>::max();
  if (paced_sender_) {
    // Suspend at half the admission limit and resume below a quarter.
    const auto backlog = paced_sender_->GetVideoBacklog();
    const int divisor = context.suppress_temporal_enhancement ? 4 : 2;
    context.suppress_temporal_enhancement =
        backlog.remaining >= TimeDelta::Millis(kDesktopFrameAdmissionQueueMs / divisor) ||
        backlog.oldest >= TimeDelta::Millis(kDesktopPacerQueueLimitMs / divisor);
    if (context.suppress_temporal_enhancement) return true;
    available_bytes = RemainingFrameBudget(backlog);
  }

  // A sudden desktop change can consume the next T0's entire queue
  // allowance even when the pacer is empty. Preserve sparse updates.
  const int64_t media_bps = context.video_rate_control.target_bitrate_bps();
  const int64_t last_us = context.last_frame_capture_us;
  if (media_config_.video_content_type != MiniRtcVideoContentTypeScreenContent ||
      media_bps <= 0 || last_us <= 0 || frame.CapturedTimestamp() <= last_us)
    return false;
  const int64_t elapsed_us = frame.CapturedTimestamp() - last_us;
  if (elapsed_us >= kDesktopFrameAdmissionQueueMs * 1000) return false;
  const int64_t budget_ms =
      std::max(kDesktopFrameAdmissionQueueMs, 2 * elapsed_us / 1000);
  return frame.Size() > available_bytes ||
         int64_t(frame.Size()) * 8000 > media_bps * budget_ms;
}

int IceTransportController::OnVideoEncoded(
    const std::string& channel_name,
    const std::shared_ptr<StreamContext>& context, int queue_delay_ms,
    bool measure_encode_delay, const EncodedFrame& encoded_frame,
    uint64_t settings_generation) {
  if (!is_running_.load()) {
    return -1;
  }

  // Asynchronous encoders can finish after the transport has stopped. Avoid
  // putting their output into a paused pacer or continuing its reference chain.
  if (!media_transport_ready_.load()) {
    FullIntraRequest(channel_name);
    return 0;
  }

  const bool keyframe = encoded_frame.FrameType() == VideoFrameType::kVideoFrameKey;
  bool drop_enhancement = false;
  // Both callers hold the sender lock. Keep ordinary delta packetization
  // concurrent across streams; a keyframe commits its reference state atomically.
  auto enqueue = [&](uint32_t* rtp_timestamp) {
    const int64_t now_ms = clock_->CurrentTimeMs();
    const int64_t encoded_ms = encoded_frame.EncodedTimestamp() / 1000;
    context->video_send_diagnostics.OnEncoded(
        encoded_frame.CapturedTimestamp(),
        encoded_ms > 0 && encoded_ms <= now_ms ? encoded_ms : now_ms, keyframe);
    const int result = context->transceiver->SendVideo(encoded_frame, rtp_timestamp);
    if (result < 0) {
      context->video_send_diagnostics.OnPacketDiscarded(encoded_frame.CapturedTimestamp());
      LOG_WARN("Video enqueue failed: channel={} ssrc={} capture_us={} bytes={}",
               channel_name, context->ssrc.value_or(0), encoded_frame.CapturedTimestamp(),
               encoded_frame.Size());
      FullIntraRequest(channel_name);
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
    context->last_active_time = clock_->CurrentTimeMs();
    size_t budget = context->keyframe_size_budget_bytes;
    if (context->discarded_keyframe_capture_us > 0 &&
        encoded_frame.CapturedTimestamp() > 0 &&
        encoded_frame.CapturedTimestamp() <=
            context->discarded_keyframe_capture_us) {
      return 0;
    }
    const int64_t now_ms = clock_->CurrentTimeMs();
    auto& startup = context->startup;
    if (context->StartupExpired(now_ms)) {
      context->ResetStartup();
      budget = context->keyframe_size_budget_bytes;
    }
    const bool limited = startup.pending && startup.limit.pixels;
    int floor_width = 0, floor_height = 0;
    bool at_floor = false;
    bool retry_delivered_size = false;
    const bool enforce_budget = budget > 0 && keyframe;
    const bool balanced_av1 = video_codec_type_ == VideoCodecType::AV1 &&
                              resolution_adapter_->IsBalancedDesktop();
    if (enforce_budget && encoded_frame.Size() > budget) {
      std::tie(floor_width, floor_height) = ResolutionAdapter::MinimumResolution(
          context->source_width, context->source_height);
      context->ApplyResolutionFloor(floor_width, floor_height);
      at_floor = static_cast<int>(encoded_frame.EncodedWidth()) <= floor_width ||
                 static_cast<int>(encoded_frame.EncodedHeight()) <= floor_height;
      // A text-heavy refresh can exceed the regular 180 ms allowance. On a
      // healthy balanced stream, try the bounded recovery budget before
      // shrinking an established picture just to fit a single IDR.
      const auto& last = context->last_sent_keyframe;
      const bool balanced_refresh =
          media_config_.video_degradation_preference ==
              MiniRtcVideoDegradationPreferenceBalanced &&
          last && last->width >= static_cast<int>(encoded_frame.EncodedWidth()) &&
          last->height >= static_cast<int>(encoded_frame.EncodedHeight()) &&
          !context->resolution_upgrade_network_blocked &&
          !context->resolution_upgrade_probe_active && !startup.pending;
      if (limited && at_floor && startup.oversizes) {
        // Some hardware has a high minimum size. Allow one second of media
        // at the floor, still bounded even on an optimistic initial rate.
        const auto floor_budget = std::clamp<int64_t>(
            context->fec_protection.media_bitrate_bps / 8, 0,
            DesktopStartup::kRelay.bytes);
        budget = std::max<size_t>(budget, floor_budget);
      }
      // A loss-triggered refresh is most needed when upgrades are blocked.
      // Allow one bounded AV1 recovery frame on a drained pacer. Never
      // borrow for an optional resize or stack it behind another keyframe.
      const bool av1_recovery = balanced_av1 && !context->resolution_upgrade_probe_active;
      if (!limited && paced_sender_ &&
          (at_floor || balanced_refresh || av1_recovery ||
           resolution_adapter_->IsHighDetailBalancedHevc())) {
        const auto backlog = paced_sender_->GetVideoBacklog();
        // A refresh of the established size can be as expensive as its
        // first IDR. Check the live pacer before discarding that first
        // refresh, as well as when rolling back a rejected resize.
        if (balanced_refresh &&
            last->width == static_cast<int>(encoded_frame.EncodedWidth()) &&
            last->height == static_cast<int>(encoded_frame.EncodedHeight())) {
          budget = std::max(budget, UpgradeKeyframeBudget(*context, now_ms, backlog));
        }
        if (backlog.remaining < TimeDelta::Millis(kDesktopFrameAdmissionQueueMs) &&
            backlog.oldest < TimeDelta::Millis(kDesktopPacerQueueLimitMs) &&
            (!balanced_av1 || !backlog.keyframe_ssrc)) {
          // Charge a bounded recovery frame to the frame dropper and let
          // normal queue admission pause captures while the pacer drains.
          budget = std::max(budget, context->recovery_keyframe_budget_bytes);
          retry_delivered_size = (resolution_adapter_->IsHighDetailBalancedHevc() ||
                                  av1_recovery) &&
              last && last->expires_ms > now_ms && last->projected_bytes <= budget &&
              last->width == static_cast<int>(encoded_frame.EncodedWidth()) &&
              last->height == static_cast<int>(encoded_frame.EncodedHeight());
        }
      }
    }
    // The actual IDR size and the pacing rate can both change after the
    // trial starts. Check the shared pacer again before packetization.
    const bool upgrade_keyframe =
        enforce_budget && context->resolution_upgrade_probe_active &&
        !context->resolution_upgrade_probe_measurement_started_ms && paced_sender_ &&
        media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
        media_config_.video_degradation_preference ==
            MiniRtcVideoDegradationPreferenceBalanced;
    if (upgrade_keyframe) {
      // Optional upgrades cannot borrow the decoder recovery allowance.
      budget = UpgradeKeyframeBudget(*context, now_ms, paced_sender_->GetVideoBacklog());
    }
    if (enforce_budget && encoded_frame.Size() > budget) {
      // The shared pacer can tighten between admission and the actual IDR.
      // Price this failure at the usable budget, not the larger allocation.
      // A retry must still fit the measured IDR and the live pacer budget.
      if (upgrade_keyframe && budget < context->regular_keyframe_size_budget_bytes) {
        const int64_t usable_bps =
            static_cast<int64_t>(budget) * 8000 / kDesktopKeyFrameBudgetMs;
        context->resolution_upgrade_probe_bps =
            std::min(context->resolution_upgrade_probe_bps, usable_bps);
      }
      bool startup_retry = false;
      if (startup.pending) {
        startup_retry = ++startup.oversizes <= (limited ? 3 : 1);
        if (!startup_retry) {
          context->ResetStartup();
          budget = context->keyframe_size_budget_bytes;
        }
      }
      // One modest overshoot at a proven healthy size can be scene-dependent.
      // Discard it and request one fresh keyframe before changing resolution.
      // Never send over budget or grant this retry to an unproven upgrade.
      const bool recently_healthy_size =
          context->upgrade_resources_healthy_since_ms > 0 &&
          now_ms - context->upgrade_resources_healthy_since_ms >= 2000 &&
          context->upgrade_observed_frames >=
              VideoAdaptationPolicy::kMinimumPacerAdmissionSamples &&
          now_ms - context->last_resolution_change_ms >= 2000 &&
          context->encode_queue_delay_window_ready &&
          context->p95_encode_queue_delay_ms <= 33 &&
          context->normalized_qp_ewma >= 0 &&
          context->normalized_qp_ewma <= resolution_adapter_->Profile().upgrade_qp &&
          static_cast<double>(encoded_frame.Size()) <= budget * 1.25;
      const bool retry_same_resolution =
          media_config_.video_degradation_preference ==
              MiniRtcVideoDegradationPreferenceBalanced &&
          media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
          !context->resolution_upgrade_probe_active &&
          !context->awaiting_budget_keyframe &&
          !context->resolution_upgrade_network_blocked &&
          context->keyframe_budget_retry_count == 0 &&
          encoded_frame.EncodedWidth() == context->target_width &&
          encoded_frame.EncodedHeight() == context->target_height &&
          (retry_delivered_size || recently_healthy_size);
      if (retry_same_resolution) {
        context->keyframe_resolution_recovery =
            StreamContext::KeyframeResolutionRecovery{
                static_cast<int>(encoded_frame.EncodedWidth()),
                static_cast<int>(encoded_frame.EncodedHeight()),
                now_ms + 30000};
        context->keyframe_same_resolution_retry = true;
        context->keyframe_budget_retry_count = 1;
        context->awaiting_budget_keyframe = true;
        context->discarded_keyframe_capture_us =
            std::max(context->discarded_keyframe_capture_us,
                     encoded_frame.CapturedTimestamp());
        FullIntraRequest(channel_name);
        return 0;
      }
      // Let the first HEVC resize use the full recovery allowance. If the
      // smaller IDR still overflows it, aim for two regular budgets so
      // the pacer need not drain 800 ms of media before the next delta.
      size_t resize_budget = budget;
      if (context->keyframe_budget_retry_count > 0 &&
          !context->keyframe_same_resolution_retry && !startup.pending && !at_floor &&
          !context->resolution_upgrade_probe_active && context->last_sent_keyframe &&
          resolution_adapter_->IsHighDetailBalancedHevc() &&
          !HasFullDesktopRate(*context, now_ms)) {
        resize_budget = std::min(budget, 2 * context->regular_keyframe_size_budget_bytes);
      }
      // Preserve the hard send budget, but a small first overshoot only needs
      // a proportional resize. Repeated or large overshoots need more headroom
      // because size does not scale exactly with area across key frames.
      const bool small_first_overshoot =
          context->keyframe_budget_retry_count == 0 &&
          static_cast<double>(encoded_frame.Size()) <=
              static_cast<double>(budget) * 1.10;
      const double headroom = small_first_overshoot ? 0.98 : 0.8;
      double scale = std::sqrt(headroom * static_cast<double>(resize_budget) /
                               encoded_frame.Size());
      if (startup_retry) {
        // Leave enough headroom to avoid spending startup on tiny resizes.
        scale = startup.oversizes >= 3 ? 0.0 : std::min(scale, 0.75);
      }
      context->keyframe_budget_retry_count =
          std::min(1000, context->keyframe_budget_retry_count + 1);
      // A transient loss of pacing headroom invalidates this trial, not
      // the last working size. Its own refresh still has to fit the budget.
      // A second AV1 keyframe (e.g. a FIR) may fail while measuring a
      // trial whose first frame fit. Retry the last working size first.
      const bool rollback = upgrade_keyframe ||
          (balanced_av1 && context->resolution_upgrade_probe_active);
      const int width = rollback
          ? context->resolution_upgrade_probe_base_width
          : std::max(floor_width,
                     static_cast<int>(encoded_frame.EncodedWidth() * scale) & ~1);
      const int height = rollback
          ? context->resolution_upgrade_probe_base_height
          : std::max(floor_height,
                     static_cast<int>(encoded_frame.EncodedHeight() * scale) & ~1);
      if (at_floor) {
        // External FIRs are coalesced with this retry. An encoder that cannot
        // fit even the smallest frame must not re-encode it on every capture.
        context->keyframe_retry_after_ms = now_ms + std::min(
            500, 50 * context->keyframe_budget_retry_count);
      }
      if (!at_floor || now_ms >= context->next_keyframe_retry_log_ms) {
        context->next_keyframe_retry_log_ms = now_ms + 5000;
        LOG_INFO("Keyframe budget retry: channel={} capture_us={} bytes={} "
                 "budget={} size={}x{} retry={}x{} attempt={} pacer_ms={}",
                 channel_name, encoded_frame.CapturedTimestamp(), encoded_frame.Size(),
                 budget, encoded_frame.EncodedWidth(), encoded_frame.EncodedHeight(),
                 width, height, context->keyframe_budget_retry_count,
                 paced_sender_ ? paced_sender_->ExpectedQueueTime().ms() : 0);
      }
      if (startup_retry && limited)
        startup.limit.pixels = std::min(startup.limit.pixels, width * height);
      if (UsesKeyframeSizeBudget(media_config_))
        NoteKeyframeBudgetFailure(context, width, height);
      context->keyframe_failed_pixels =
          static_cast<int64_t>(encoded_frame.EncodedWidth()) *
          encoded_frame.EncodedHeight();
      context->keyframe_failed_bytes =
          encoded_frame.Size() + encoded_frame.Size() / 20;
      context->keyframe_failure_ms = clock_->CurrentTimeMs();
      context->last_resolution_change_ms = clock_->CurrentTimeMs();
      context->ResetEncodedFrameRateTracking();
      context->ResetEncoderQualityTracking();
      context->ResetEncodeQueueDelayTracking();
      context->post_upgrade_protection_until_ms = 0;
      context->discarded_keyframe_capture_us =
          std::max(context->discarded_keyframe_capture_us,
                   encoded_frame.CapturedTimestamp());
      FullIntraRequest(channel_name);
      return 0;
    }
    if (context->awaiting_budget_keyframe && !keyframe) {
      // These frames may reference the key frame we discarded, including
      // output already in flight in an asynchronous hardware encoder.
      FullIntraRequest(channel_name);
      return 0;
    }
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
        context->awaiting_budget_keyframe = true;
        return result;
      }
      // A still page may never supply a full motion trial. Keep the rollback
      // size until the new IDR has cleared both budget checks and enqueue.
      if (context->resolution_upgrade_probe_static &&
          int(encoded_frame.EncodedWidth()) == context->resolution_upgrade_probe_target_width &&
          int(encoded_frame.EncodedHeight()) == context->resolution_upgrade_probe_target_height) {
        context->upgrade_failure.OnSuccess(context->resolution_upgrade_probe_target_width *
                                           context->resolution_upgrade_probe_target_height);
        context->ResetResolutionUpgradeProbe();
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
        context->FinishStartupKeyframe();
      } else if (startup.recovery_until_ms) {
        // A different synchronization point supersedes the startup IDR.
        context->ResetStartup();
      }
      if (context->keyframe_resolution_recovery) {
        auto& recovery = *context->keyframe_resolution_recovery;
        const int64_t pixels =
            static_cast<int64_t>(encoded_frame.EncodedWidth()) *
            encoded_frame.EncodedHeight();
        const int64_t target_pixels =
            static_cast<int64_t>(recovery.width) * recovery.height;
        if (encoded_frame.EncodedWidth() == recovery.width &&
            encoded_frame.EncodedHeight() == recovery.height) {
          context->keyframe_resolution_recovery.reset();
        } else if (pixels > 0 && pixels < target_pixels &&
                   pixels * 2 >= target_pixels &&
                   clock_->CurrentTimeMs() < recovery.expires_ms) {
          // Only extrapolate from a nearby, successfully encoded size. Keep
          // 25% margin and enforce the hard budget again at the trial size.
          recovery.projected_bytes = static_cast<double>(encoded_frame.Size()) *
                                     target_pixels / pixels * 1.25;
        }
      }
      if (limited) {
        LOG_INFO("Desktop startup queued: channel={} size={}x{} bytes={} "
                 "budget={} retry={} rtt_ms={} hold_ms={}",
                 channel_name, encoded_frame.EncodedWidth(), encoded_frame.EncodedHeight(),
                 encoded_frame.Size(), budget, startup.retries,
                 startup_rtt_ms_.load(), startup.settle_until_ms - now_ms);
      }
      if (UsesKeyframeSizeBudget(media_config_)) {
        context->last_sent_keyframe = StreamContext::KeyframeResolutionRecovery{
            static_cast<int>(encoded_frame.EncodedWidth()),
            static_cast<int>(encoded_frame.EncodedHeight()), now_ms + 30000,
            encoded_frame.Size() * kKeyframeProjectionMargin};
        if (!limited && context->awaiting_budget_keyframe) {
          LOG_INFO("Keyframe recovery queued: channel={} ssrc={} rtp_ts={} capture_us={} "
                   "size={}x{} bytes={} budget={} retries={}", channel_name,
                   context->ssrc.value_or(0), rtp_timestamp,
                   encoded_frame.CapturedTimestamp(), encoded_frame.EncodedWidth(),
                   encoded_frame.EncodedHeight(), encoded_frame.Size(), budget,
                   context->keyframe_budget_retry_count);
        }
      }
      context->keyframe_retry_after_ms = 0;
      context->awaiting_budget_keyframe = false;
      context->keyframe_same_resolution_retry = false;
      context->keyframe_budget_retry_count = 0;
    }
    // Filter before allocating RTP sequence numbers and FEC/RTX budget.
    drop_enhancement = ShouldDropTemporalEnhancement(*context, encoded_frame);
    if (drop_enhancement) {
      ++context->dropped_temporal_enhancements;
    } else {
      context->svc_base_pixels =
          encoded_frame.Layers().mode == ScalabilityMode::kL2T2
              ? int64_t(VideoLayers::HalfSize(encoded_frame.Width())) *
                    VideoLayers::HalfSize(encoded_frame.Height())
              : 0;
      context->video_rate_control.Fill(encoded_frame.Size(), keyframe, now_ms);
      context->last_frame_capture_us = encoded_frame.CapturedTimestamp();
      context->last_frame_allocation_bps = context->fec_protection.media_bitrate_bps;
      context->last_delta_bytes = keyframe ? 0 : encoded_frame.Size();
    }
  }

  if (measure_encode_delay) {
    MaybeDegradeResolutionOnEncodeTime(channel_name, queue_delay_ms,
                                       encoded_frame, settings_generation,
                                       drop_enhancement);
  }

  if (keyframe || drop_enhancement) return 0;
  std::shared_lock lock(stream_senders_mutex_);
  const auto it = stream_senders_.find(channel_name);
  if (!is_running_.load() || it == stream_senders_.end() || it->second != context ||
      !context->transceiver || context->video_settings_generation != settings_generation) {
    return -1;
  }
  if (video_send_paused_ || context->awaiting_budget_keyframe ||
      (encoded_frame.CapturedTimestamp() > 0 &&
       encoded_frame.CapturedTimestamp() <= context->discarded_keyframe_capture_us)) {
    return 0;
  }
  return enqueue(nullptr);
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

  const int64_t now_ms = clock_->CurrentTimeMs();
  context->last_active_time = now_ms;
  playout_->OnData(channel_name, now_ms);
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

  const int64_t now_ms = clock_->CurrentTimeMs();
  context->last_active_time = now_ms;
  playout_->OnData(channel_name, now_ms);
  return context->transceiver->SendReliableData(data, size);
}

void IceTransportController::UpdateNetworkAvaliablity(bool network_available) {
  ice_ready_.store(network_available);
  if (!network_available) {
    dtls_ready_.store(false);
  }
  UpdateMediaTransportState();
}

void IceTransportController::UpdateTransportOverhead() {
  const size_t network_bytes = network_overhead_bytes_.load();
  if (paced_sender_) {
    // The video pacer sees RTP before AES-GCM protection. RTCP is unprotected.
    constexpr size_t kSrtpTagBytes = 16;
    paced_sender_->SetTransportOverhead(
        DataSize::Bytes(network_bytes + (enable_srtp_ ? kSrtpTagBytes : 0)));
  }
  std::shared_lock lock(stream_receivers_mutex_);
  for (const auto& [_, context] : stream_receivers_) {
    if (context && context->type == StreamType::kVideo && context->transceiver)
      std::static_pointer_cast<VideoChannelReceive>(context->transceiver)
          ->SetTransportOverhead(network_bytes);
  }
}

void IceTransportController::SetRelayPath(bool relay_path, int64_t rtt_ms,
                                          size_t network_overhead_bytes) {
  startup_rtt_ms_.store(std::clamp<int64_t>(rtt_ms, 0, 2000));
  relay_path_state_.store(relay_path ? 1 : 0, std::memory_order_release);

  // Queue the reset while holding the adapter lock, before any packet on the
  // new route can enqueue its sent/feedback notification to congestion control.
  std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
  network_overhead_bytes_.store(network_overhead_bytes);
  if (!task_queue_cc_ || !controller_) return;
  rtc::NetworkRoute route;
  route.connected = true;
  route.local = route.local.CreateWithTurn(relay_path);
  const uint64_t route_id = transport_feedback_adapter_.SetNetworkRoute(route);
  task_queue_cc_->PostTask(
      [this, relay_path, route_id] {
        if (!controller_) return;
        cc_route_id_ = route_id;
        // A new ICE pair has its own propagation delay.
        base_rtt_tracker_.Reset();
        video_network_estimate_.reset();
        UpdateTransportOverhead();
        ResetFecAdaptation(false);
        const auto now = webrtc_clock_->CurrentTime();
        if (paced_sender_) paced_sender_->PauseProbingUntil(now);
        PostUpdates(controller_->SetRelayPath(relay_path, now, true),
                    /*route_changed=*/true);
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
  const bool allow_probe_without_media =
      transport_ready && CanProbeWithoutMedia();
  if (transport_ready && !media_transport_ready_.load()) {
    // Arm every video stream before publishing readiness to capture threads.
    // Repeated ICE READY notifications must not request extra key frames.
    FullIntraRequestAllVideoStreams();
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
              for (auto& [_, context] : stream_senders_)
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
  auto weak_self = weak_from_this();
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
  // The maps remain immutable after this acquire observes publication.
  if (!dtls_ready_.load()) {
    return -static_cast<int>(srtp_err_status_no_ctx);
  }
  const auto* bytes = reinterpret_cast<const uint8_t*>(data);
  const uint32_t ssrc = (static_cast<uint32_t>(bytes[8]) << 24) |
                        (static_cast<uint32_t>(bytes[9]) << 16) |
                        (static_cast<uint32_t>(bytes[10]) << 8) | bytes[11];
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
  if (ssrc_to_name_.find(ssrc) != ssrc_to_name_.end()) {
    std::string channel_name = ssrc_to_name_[ssrc];
    std::shared_lock lock(stream_receivers_mutex_);
    if (stream_receivers_.find(channel_name) != stream_receivers_.end()) {
      return stream_receivers_[channel_name]->transceiver->OnReceiveRtpPacket(
          data, size);
    }
  } else {
    LOG_ERROR("Can not find ssrc {}", ssrc);
  }

  return -1;
}

int IceTransportController::OnReceiveDataAckRtpPacket(
    const char* data, size_t size, uint32_t ssrc,
    const std::string& channel_name) {
  if (stream_senders_.find(channel_name) != stream_senders_.end()) {
    auto data_sender_context = stream_senders_[channel_name];
    data_sender_context->transceiver->OnReceiveRtpPacket(data, size);
  }

  return -1;
}

void IceTransportController::OnReceiveCompleteFrame(
    std::unique_ptr<ReceivedFrame> received_frame, const std::string& channel_name,
    std::shared_ptr<DecodeReservation> reservation) {
  if (!task_queue_decode_) {
    LOG_ERROR("Decode task queue is nullptr");
    return;
  }

  auto weak_self = weak_from_this();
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
          if (!stream_context) return;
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

  ssrc_to_srtp_sender_.swap(senders);
  ssrc_to_srtp_receiver_.swap(receivers);
  return true;
}

int IceTransportController::UpdateVideoBitrateLimit(int max_bitrate_bps) {
  if (!is_running_.load() || !task_queue_cc_ || max_bitrate_bps < 0 ||
      max_bitrate_bps > 100'000'000) return -1;
  auto weak = weak_from_this();
  return task_queue_cc_->PostTask([weak, max_bitrate_bps] {
    auto self = weak.lock();
    if (!self || !self->is_running_.load()) return;
    if (self->video_bitrate_limit_bps_ == max_bitrate_bps) return;
    self->video_bitrate_limit_bps_ = max_bitrate_bps;
    // Create applies any limit received while the sender is being set up.
    if (!self->controller_ || !self->paced_sender_) return;
    // Only an explicit peer budget constrains probing below the transport
    // ceiling. Zero removes that budget, including on the pacer queue.
    self->controller_->SetMaxTotalAllocatedBitrate(
        DataRate::BitsPerSec(max_bitrate_bps));
    self->paced_sender_->SetProbeBitrateLimit(max_bitrate_bps);
    self->UpdateFecProtection();
    self->UpdateVideoBitrateAllocation();
  }) ? 0 : -1;
}

int IceTransportController::VideoSourceFrameRateLimit() {
  std::shared_lock lock(stream_senders_mutex_);
  if (video_send_paused_ || !media_transport_ready_ ||
      media_config_.video_content_type != MiniRtcVideoContentTypeScreenContent)
    return 0;

  // The same source clock may drive several displays. Any active display
  // that still needs full cadence vetoes a reduction.
  const auto now = clock_->CurrentTimeMs();
  int limit = 0;
  for (const auto& [_, stream] : stream_senders_) {
    if (!stream || stream->type != StreamType::kVideo ||
        !IsStreamActive(*stream, now)) continue;
    const int fps = stream->SourceFrameRateLimit(now);
    if (!fps) return 0;
    limit = std::max(limit, fps);
  }
  return limit;
}

int IceTransportController::SetVideoLayerLimit(const std::string& channel_name,
                                               int max_spatial_id,
                                               int max_temporal_id) {
  std::unique_lock lock(stream_senders_mutex_);
  auto it = stream_senders_.find(channel_name);
  if (!is_running_.load() || it == stream_senders_.end() || !it->second ||
      it->second->type != StreamType::kVideo) return -1;
  it->second->max_spatial_id = max_spatial_id;
  it->second->max_temporal_id = max_temporal_id;
  return 0;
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
    context->upgrade_window = {};
    context->encoder_budget = {};
    context->desktop_admission = {};
    context->upgrade_failure = {};
    context->observed_motion_cost = 0;
    context->ResetStartup();
    context->video_send_diagnostics.EndAdmissionRun();
    if (!paused) {
      context->ResetEncodedFrameRateTracking();
      context->ResetEncoderQualityTracking();
      context->ResetEncodeQueueDelayTracking();
      FullIntraRequest(name);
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
  RefreshVideoResolutionLocked(changed);
  return 0;
}

int IceTransportController::UpdateVideoMinimums(
    int min_short_edge, std::optional<MiniRtcVideoQualityFloor> min_quality) {
  std::unique_lock lock(stream_senders_mutex_);
  if (!is_running_.load()) return -1;
  if (min_quality && *min_quality != video_min_quality_) {
    video_min_quality_ = *min_quality;
    for (auto& [name, context] : stream_senders_) {
      if (!context || context->type != StreamType::kVideo) continue;
      context->quality_floor_cadence = {};
      context->cadence_recovery = {};
    }
  }
  if (video_min_short_edge_ != min_short_edge) {
    video_min_short_edge_ = min_short_edge;
    RefreshVideoResolutionLocked(true);
  }
  return 0;
}

void IceTransportController::RefreshVideoResolutionLocked(bool changed) {
  for (auto& [name, context] : stream_senders_) {
    if (!context || context->type != StreamType::kVideo) continue;
    // Discard pending output at the old dimensions. The next admitted frame
    // resets adaptation with the new bound and produces a fresh keyframe.
    if (changed) {
      ++context->video_settings_generation;
      context->video_rate_control.Reset();
      context->source_width = context->source_height = 0;
      context->target_width.reset();
      context->target_height.reset();
      context->mapped_target_width.reset();
      context->mapped_target_height.reset();
    }
    // Also refresh unchanged dimensions when a paused subscription resumes.
    FullIntraRequest(name);
  }
}

int IceTransportController::UpdateVideoSettings(
    MiniRtcVideoQuality quality, int frame_rate,
    MiniRtcVideoDegradationPreference preference) {
  if (!is_running_.load() || !task_queue_encode_) return -1;
  // Legacy control messages still carry a preference. Collapse it to the
  // single Balanced auto policy so every client gets the same behavior.
  preference = MiniRtcVideoDegradationPreferenceBalanced;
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
  auto weak = weak_from_this();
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
                              preference, self->video_codec_type_);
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
        const auto floor = VideoShortEdgeFloor(context->source_width, context->source_height,
                                               self->video_min_short_edge_);
        if (config.init_width < floor.first || config.init_height < floor.second)
          std::tie(config.init_width, config.init_height) = floor;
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
    const bool raised_settings =
        static_cast<int>(quality) > static_cast<int>(self->video_quality_) ||
        frame_rate > self->media_config_.max_frame_rate;
    self->media_config_.max_frame_rate = frame_rate;
    self->media_config_.video_degradation_preference = preference;
    self->video_quality_ = quality;
    self->resolution_adapter_->SetPreferences(quality, frame_rate, preference);
    self->video_frame_cadences_.clear();
    for (auto& prepared : encoders) {
      const auto& name = prepared.name;
      auto& context = prepared.context;
      context->source_pressure_ms = 0;
      context->detail_refresh.reset();
      context->admission_frame_rate.reset();
      context->quality_frame_rate_limit = 0;
      context->quality_floor_cadence = {};
      context->upgrade_window = {};
      context->encoder_budget = {};
      context->desktop_admission = {};
      context->upgrade_failure = {};
      context->cadence_recovery = {};
      context->observed_motion_cost = 0;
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
      context->encoding_speed_priority_enabled = false;
      context->encoding_speed_priority_update_generation.reset();
      context->encoding_speed_priority_update_failed = false;
      if (prepared.width > 0 && prepared.height > 0) {
        context->target_width = prepared.width;
        context->target_height = prepared.height;
      }
      context->bitrate_update_queued = false;
      context->bitrate_retry_after_ms = 0;
      context->resolution_floor = VideoShortEdgeFloor(
          context->source_width, context->source_height, self->video_min_short_edge_);
      context->initial_resolution_recovery = true;
      context->native_resolution_probe_attempted = false;
      context->source_resolution_initialized_ms = self->clock_->CurrentTimeMs();
      context->last_resolution_change_ms = self->clock_->CurrentTimeMs();
      context->keyframe_resolution_recovery.reset();
      context->keyframe_limited_upgrade = false;
      context->keyframe_failed_pixels = 0;
      context->keyframe_failed_bytes = 0;
      context->keyframe_failure_ms = 0;
      context->keyframe_same_resolution_retry = false;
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
      context->awaiting_budget_keyframe = false;
      context->keyframe_budget_retry_count = 0;
      context->discarded_keyframe_capture_us = 0;
      context->keyframe_size_budget_bytes = 0;
      context->keyframe_retry_after_ms = 0;
      context->recovery_keyframe_budget_bytes = 0;
      context->last_keyframe_enqueue_us.reset();
      context->last_keyframe_allocation_bps = 0;
      context->last_sent_keyframe.reset();
      context->regular_keyframe_size_budget_bytes = 0;
      context->resolution_upgrade_network_blocked = false;
      self->FullIntraRequest(name);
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
    if (raised_settings) self->RequestManualBandwidthProbe();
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

void IceTransportController::RequestManualBandwidthProbe() {
  if (!is_running_.load() || !task_queue_cc_ || !controller_) return;
  auto weak = weak_from_this();
  task_queue_cc_->PostTask([weak] {
    auto self = weak.lock();
    if (!self || !self->is_running_.load() || !self->controller_) return;
    auto probes =
        self->controller_->RequestManualProbe(self->webrtc_clock_->CurrentTime());
    if (probes.empty()) return;
    webrtc::NetworkControlUpdate update;
    update.probe_cluster_configs = std::move(probes);
    self->PostUpdates(std::move(update));
  });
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
  } else {
    // Native L2T2 requires a decoder that selects the highest spatial layer
    // actually present in each temporal unit, including after a downswitch.
    codec = VideoDecoderFactory::CreateInitializedVideoDecoder(
        clock_, video_codec_hardware_ && !receive_av1_svc_, video_codec_type_,
        native_video_output_);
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
  context->encoding_speed_priority_enabled = false;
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
      auto encoder = std::make_shared<AudioEncoder>(48000, 1, 480,
                                                    context->audio_content_type);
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
      auto decoder = std::make_shared<AudioDecoder>(48000, 1, 480);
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
    // need SVT for encoding. Negotiated spatial SVC keeps its own path.
    ret = ConfigureStreamCodecs(hardware_acceleration_, VideoCodecType::AV1);
  } else if (video_pt == rtp::H265) {
    ret = ConfigureStreamCodecs(hardware_acceleration_, VideoCodecType::H265);
  } else if (rtp::PAYLOAD_TYPE::H264 == video_pt) {
#if defined(_WIN32) || defined(__APPLE__) || defined(__ANDROID__) || defined(__OHOS__)
    ret = ConfigureStreamCodecs(hardware_acceleration_, VideoCodecType::H264);
#elif USE_CUDA && !defined(__aarch64__) && !defined(__arm__)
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
  {
    std::shared_lock lock(stream_senders_mutex_);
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
      if (!report_block.HasRtt() || report_block.LastRtt() <= 0 ||
          report_block.LastRtt() > 2000) {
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

}

void IceTransportController::OnCongestionControlFeedback(
    const webrtc::rtcp::CongestionControlFeedback& feedback,
    webrtc::Timestamp receive_time) {
  if (!task_queue_trans_fb_) return;
  task_queue_trans_fb_->PostTask([this, feedback, receive_time]() {
    webrtc::TransportFeedbackAdapter::VideoAcks acks;
    std::optional<webrtc::TransportPacketsFeedback> feedback_msg;
    {
      std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
      feedback_msg =
          transport_feedback_adapter_.ProcessCongestionControlFeedback(
              feedback, receive_time, &acks);
    }
    if (!acks.empty() && task_queue_pacer_) {
      // Serialize with the socket send callback. Even a loopback ACK cannot
      // reach the history queue before the corresponding store operation.
      // Feedback can drain after the last owner has begun shutting down.
      auto weak = weak_from_this();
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
  std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
  registration.send_time = webrtc_clock_->CurrentTime();
  // send_size already includes the actual SRTP trailer, if present.
  registration.send_size = send_size + network_overhead_bytes_.load();
  const std::optional<int64_t> transport_seq =
      packet.transport_sequence_number();
  registration.tracked = transport_seq.has_value();
  if (!registration.tracked) {
    return registration;
  }

  rtc::SentPacket sent_packet;
  sent_packet.packet_id = static_cast<int>(*transport_seq);
  sent_packet.info.included_in_feedback = true;
  sent_packet.info.included_in_allocation = true;
  sent_packet.info.packet_size_bytes = registration.send_size;
  sent_packet.info.packet_type = rtc::PacketType::kData;

  registration.fec_feedback_id = transport_feedback_adapter_.AddPacket(
      packet, pacing_info, registration.send_size - packet.size(),
      registration.send_time);
  registration.sent_packet = transport_feedback_adapter_.ProcessSentPacket(
      sent_packet, registration.send_time);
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
    sent_packet.info.included_in_feedback = false;
    sent_packet.info.included_in_allocation = true;
    sent_packet.info.packet_size_bytes = registration.send_size;
    sent_packet.info.packet_type = rtc::PacketType::kData;

    std::lock_guard<std::mutex> lock(transport_feedback_adapter_mutex_);
    transport_feedback_adapter_.ProcessSentPacket(sent_packet,
                                                   registration.send_time);
  }

  if (task_queue_cc_) {
    const size_t packet_size = registration.send_size;
    const webrtc::Timestamp sent_time = registration.send_time;
    const int probe_id = pacing_info.probe_cluster_id;
    const bool is_video =
        packet.packet_type() == webrtc::RtpPacketMediaType::kVideo;
    const bool is_keyframe = packet.is_key_frame();
    const auto sent_packet = registration.sent_packet;
    task_queue_cc_->PostTask([this, packet_size, sent_time, probe_id, is_video,
                              is_keyframe, sent_packet] {
      if (controller_ && sent_packet && sent_packet->route_id == cc_route_id_) {
        controller_->OnSentPacket(packet_size, sent_time, probe_id, is_video,
                                  sent_packet->data_in_flight, is_keyframe);
      }
    });
  }
}

void IceTransportController::PostUpdates(webrtc::NetworkControlUpdate update,
                                         bool route_changed) {
  if (update.congestion_window) {
    congestion_window_size_ = *update.congestion_window;
    UpdateCongestedState();
  }

  if (update.target_rate) {
    {
      std::unique_lock lock(stream_senders_mutex_);
      cwnd_reduce_ratio_ = update.target_rate->cwnd_reduce_ratio;
    }
    available_transport_bitrate_ = std::max<int64_t>(0, update.target_rate->target_rate.bps());
    target_bitrate_ = available_transport_bitrate_;
    video_network_estimate_ = update.target_rate->network_estimate;
    if (video_network_estimate_->round_trip_time.IsFinite())
      base_rtt_tracker_.Update(clock_->CurrentTimeMs(),
                               video_network_estimate_->round_trip_time.ms());
  }
  UpdateFecProtection();
  // Audio can start, stop or switch redundancy without a new GCC estimate.
  if (!update.pacer_config && controller_ &&
      applied_audio_reserve_bps_ != audio_reserve_bps_)
    update.pacer_config =
        controller_->GetPacingRates(webrtc_clock_->CurrentTime());
  if ((update.pacer_config || route_changed) && task_queue_pacer_ &&
      paced_sender_) {
    if (update.pacer_config) applied_audio_reserve_bps_ = audio_reserve_bps_;
    paced_sender_->ApplyPacingConfig(update.pacer_config,
                                     DataRate::BitsPerSec(audio_reserve_bps_),
                                     route_changed);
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
        const bool is_screen_content =
            media_config_.video_content_type ==
            MiniRtcVideoContentTypeScreenContent;
        const auto network = VideoNetworkHealth();
        const bool static_alr =
            is_screen_content && network_estimate.in_alr && network.Healthy();
        const bool static_content_network_critical = network.Critical();
        for (auto& [channel_name, context] : stream_senders_) {
          if (!has_recent_video_output(context) || !context->codec ||
              context->startup.limit.pixels) {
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
              is_screen_content &&
              static_content_network_critical;
          // At one frame per second, check two sparse windows and small
          // deltas instead of waiting for a 15-sample motion trial.
          const auto windows = context->encoded_frame_rate_valid_window_count;
          const bool sparse_desktop = resolution_adapter_->IsHighDetailBalancedDesktop() &&
              windows >= 2 && context->encoded_frame_rate_windows[windows - 2] <= 2 &&
              context->measured_capture_input_frame_rate <= 2 &&
              context->measured_encoded_frame_rate ==
                  context->measured_capture_input_frame_rate;
          bool idle_detail = false;
          if ((sparse_desktop || (resolution_adapter_->IsHighDetailBalancedDesktop() &&
                                  context->frame_admission_metrics_ready)) &&
              !static_content_network_critical && !is_congested_.load() &&
              cwnd_reduce_ratio_ <= 0.01 &&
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
            // Severe loss or queue growth overrides the exit hold. Small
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
                  &target_width, &target_height, context->observed_motion_cost) != 0) {
            continue;
          }
          context->ApplyResolutionFloor(target_width, target_height);
          if (context->freeze_resolution) {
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
                  "policy=balanced current={}x{} recovery_ceiling={}x{}",
                  channel_name,
                  current_width, current_height,
                  context->mapped_target_width.value(),
                  context->mapped_target_height.value());
            }
          }

          // A still page needs one sharp refresh, even when its capture rate
          // cannot qualify a moving-video upgrade. A failed IDR still goes
          // through bounded recovery; let the stream settle before retrying.
          const bool refresh_detail = idle_detail && !context->awaiting_budget_keyframe &&
              !context->resolution_upgrade_probe_active &&
              now_ms >= context->next_resolution_upgrade_probe_ms &&
              (context->last_static_detail_refresh_ms < 0 ||
               now_ms - context->last_static_detail_refresh_ms >= kStaticDetailRefreshIntervalMs);
          if (context->freeze_resolution && refresh_detail &&
              context->mapped_target_width && context->mapped_target_height) {
            // Keep enough capacity for motion to resume. A speculative native
            // IDR on a weak link can discard the only refresh for a full second.
            int width = std::min(target_width, *context->mapped_target_width);
            int height = std::min(target_height, *context->mapped_target_height);
            const auto& last = context->last_sent_keyframe;
            size_t refresh_budget = context->regular_keyframe_size_budget_bytes;
            if (paced_sender_) {
              const auto queue = paced_sender_->GetVideoBacklog();
              if (queue.keyframe_ssrc ||
                  std::max(queue.remaining, queue.oldest) > TimeDelta::Millis(20)) continue;
              refresh_budget = UpgradeKeyframeBudget(*context, now_ms, queue);
              if (!refresh_budget) continue;
            }
            // A transient probe estimate can fund an entire UHD IDR on paper
            // while the only proven picture is a few hundred pixels across.
            // Bound the first step just as for a moving desktop.
            const auto [bw, bh] =
                context->FittedTarget(resolution_adapter_->GetMaxPixelsForQuality());
            int pixels = std::clamp(4 * bw * bh, 1280 * 720, kMaxVideoPixels);
            pixels = std::min(pixels,
                              MaxUpgradePixels(*context, now_ms, refresh_budget));
            if (last && last->expires_ms > now_ms && last->projected_bytes > 0) {
              pixels = static_cast<int>(std::min<double>(pixels,
                  refresh_budget / last->projected_bytes * last->width * last->height));
            }
            std::tie(width, height) = FitVideoResolution(
                source_width, source_height, width, height, context->encoder_limits, pixels);
            if (resolution_adapter_->IsHighDetailBalancedDesktop() &&
                !video_resolution_width_ && !video_resolution_height_) {
              std::tie(width, height) = VideoAdaptationPolicy::PreferIntegerScale(
                  source_width, source_height, int64_t(bw) * bh,
                  width, height, int64_t(width) * height);
            }
            const int resume_fps =
                VideoAdaptationPolicy::ReferenceFrameRate(media_config_.max_frame_rate);
            while (width > context->target_width.value_or(source_width) &&
                   resolution_adapter_->FrameRateForBudget(
                       sub_target_bitrate, width, height, 0, 0, video_min_quality_) < resume_fps) {
              std::tie(width, height) = resolution_adapter_->GetNextLowerResolution(
                  width, height, source_width, source_height);
            }
            if (width > bw && height > bh &&
                ((width == source_width && height == source_height) ||
                 VideoAdaptationPolicy::IsMeaningfulBandwidthDownscale(
                     int64_t(width) * height, int64_t(bw) * bh))) {
              context->last_static_detail_refresh_ms = now_ms;
              context->BeginResolutionUpgrade(
                  width, height, resolution_adapter_->GetMaxPixelsForQuality(),
                  now_ms, /*fast=*/false, /*still=*/true);
              context->ResetPendingBandwidthMapping();
              LOG_INFO(
                  "Static-content resolution: channel={} target={}x{} native={}x{}",
                  channel_name, width, height, source_width, source_height);
              continue;
            }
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
          if ((context->freeze_resolution || static_content_candidate) &&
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
          // The bootstrap picture is deliberately small. During initial
          // recovery the encode-side trial already checks queue health,
          // quality and the current allocation before accepting each step.
          const bool startup_increase = raising_ceiling && is_screen_content &&
              context->initial_resolution_recovery &&
              now_ms - context->source_resolution_initialized_ms <= kInitialResolutionRecoveryMs;
          if (startup_increase) {
            if (now_ms - context->pending_mapped_since_ms < increase_hold_ms)
              continue;
          } else if (!VideoAdaptationPolicy::IsBandwidthMappingStable(
                  now_ms, context->pending_mapped_since_ms)) {
            continue;
          }

          if (raising_ceiling) {
            const auto& supported = context->pending_mapped_candidates.front();
            const bool latest_still_confirming =
                candidate_area >
                static_cast<int64_t>(supported.width) * supported.height;
            // A late increase may extend confirmation by at most one short
            // window. Continuous growth must not postpone all upgrades.
            if (!startup_increase && latest_still_confirming &&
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
          // Within the SVC ladder let the encoder switch layers in place.
          // A lower budget or sustained CPU overload can still resize input.
          if (context->svc_base_pixels && target_area >= context->svc_base_pixels)
            continue;
          if (VideoAdaptationPolicy::ShouldApplyBandwidthResolutionDowngrade(
                  !context->freeze_resolution && !static_content_candidate,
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
  video_pacer_budget_ = {};
  std::unique_lock lock(stream_senders_mutex_);
  for (const auto &item : stream_senders_) {
    if (!item.second)
      continue;
    item.second->upgrade_window = {};
    item.second->encoder_budget = {};
    item.second->desktop_admission = {};
    item.second->upgrade_failure = {};
    item.second->fec_controller.Reset();
    item.second->audio_red_until_ms.store(0);
    if (item.second->type == StreamType::kAudio && item.second->transceiver)
      std::static_pointer_cast<AudioChannelSend>(item.second->transceiver)
          ->SetRedDistance(0);
  }
}

VideoAdaptationPolicy::NetworkHealth IceTransportController::VideoNetworkHealth() const {
  if (!video_network_estimate_ ||
      !video_network_estimate_->round_trip_time.IsFinite())
    return {1, std::numeric_limits<int64_t>::max(), 0};
  const int64_t rtt_ms = video_network_estimate_->round_trip_time.ms();
  const bool positive_rtt =
      video_network_estimate_->round_trip_time > TimeDelta::Zero();
  return {video_network_estimate_->loss_rate_ratio,
          base_rtt_tracker_.QueueingDelayMs(rtt_ms),
          positive_rtt ? std::max<int64_t>(1, rtt_ms) : 0};
}

void IceTransportController::UpdateFecProtection() {
  if (!task_queue_pacer_ || !paced_sender_)
    return;
  int64_t now_ms = clock_->CurrentTimeMs();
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
    // Include feedback that arrived while waiting for the adapter lock.
    now_ms = clock_->CurrentTimeMs();
    fec_feedback_snapshots_ =
        transport_feedback_adapter_.FecFeedback(now_ms, rtt_ms);
    fec_snapshot_ms_ = now_ms;
  }
  const auto backlog = paced_sender_->GetVideoBacklog();
  const auto oldest = backlog.oldest;
  const auto remaining = backlog.remaining;
  const auto keyframe_ssrc = backlog.keyframe_ssrc;
  const int64_t queue_ms = std::max(remaining, oldest).ms();
  const auto mode = video_fec_enabled_ ? fec_mode_.load() : FecMode::kOff;
  const bool log = fec_log_ms_ < 0 || now_ms - fec_log_ms_ >= 5000;
  bool publish = false;
  int64_t media_total = 0, fec_total = 0;
  int64_t rtx_limit = 0, rtx_reserved = 0;
  std::optional<std::pair<uint32_t, int64_t>> abandoned;
  {
    std::unique_lock lock(stream_senders_mutex_);
    const uint64_t version = ++fec_config_version_;
    std::vector<BitrateAllocator::Stream*> videos;
    int audio = 0;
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
    const FecFeedbackSnapshot no_feedback;
    const auto feedback_for = [&](uint32_t ssrc) -> const FecFeedbackSnapshot& {
      const auto it = fec_feedback_snapshots_.find(ssrc);
      return it == fec_feedback_snapshots_.end() ? no_feedback : it->second;
    };
    const auto payload_fraction = [&](const FecFeedbackSnapshot& feedback) {
      // The header on a single tiny idle update can outweigh its payload.
      // It does not predict the packetization cost of the next full refresh.
      // Use the startup estimate until we have a packet's worth of traffic.
      if (media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
          feedback.samples <= 2 &&
          feedback.sent_bps[static_cast<size_t>(FecPacketKind::kMedia)] <
              8 * MINIRTC_MAX_PAYLOAD_SIZE)
        return no_feedback.payload_fraction;
      return feedback.payload_fraction;
    };
    const int minimum_media_bps = resolution_adapter_->MinimumMediaBitrate();
    for (const auto& [_, c] : stream_senders_) {
      if (!c || !IsStreamActive(*c, now_ms)) continue;
      if (c->type == StreamType::kAudio) ++audio;
      if (c->type != StreamType::kVideo || !c->transceiver) continue;

      // Derive the wire ceiling from this tick's protection decision. Use
      // source dimensions so a downscaled encoder can still upgrade.
      FecNetworkSnapshot network;
      network.now_ms = now_ms;
      network.rtt_ms = rtt_ms;
      network.queue_ms = queue_ms;
      network.transport_bps = target_bitrate_;
      network.rtx_available = video_rtx_enabled_ && c->rtx_ssrc.value_or(0) != 0;
      network.congested = is_congested_.load() || !media_transport_ready_.load();
      network.feedback = feedback_for(c->ssrc.value_or(0));
      c->fec_protection = c->fec_controller.Update(mode, network);
      c->fec_protection.span_window_ms =
          video_fec_span_ && !c->fec_protection.keyframe_only
              ? FecSpanWindowMs(rtt_ms) : 0;
      c->fec_protection.interleave = video_fec_interleave_;
      auto& allocation = c->video_allocation;
      allocation.min_bps = MaxWireBitrateForMedia(
          minimum_media_bps, c->fec_protection, payload_fraction(network.feedback),
          protection_fraction);
      allocation.max_bps = MaxWireBitrateForMedia(
          resolution_adapter_->MaxMediaBitrate(c->source_width, c->source_height),
          c->fec_protection, payload_fraction(network.feedback), protection_fraction);
      // Scale the surplus by linear picture size. Bound the advantage of
      // a large display and keep it independent of temporary downscales.
      const int64_t pixels = std::clamp<int64_t>(
          int64_t(c->source_width) * c->source_height, 0,
          resolution_adapter_->GetMaxPixelsForQuality());
      allocation.weight = std::clamp(
          static_cast<int>(std::lround(std::sqrt(double(pixels) / (320 * 180)))), 1, 4);
      videos.push_back(&allocation);
    }
    // Audio currently bypasses the video pacer. Reserve its 32 kbit/s Opus
    // payload plus 100 RTP packets/s headers conservatively, per active stream.
    audio_reserve_bps_ = int64_t(audio) * 64000;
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
    const size_t overhead = network_overhead_bytes_.load() +
        (enable_srtp_ && audio_data_srtp_enabled_ ? 16 : 0);
    const auto file_reserve = bulk_pacer_->Allocate(
        target_bitrate_, audio_budget, control_bps_,
        std::max(sent_media + sent_protection, paced_bps_),
        idle && !overuse, queue_ms, pressure, overhead);
    const int64_t network_budget = BitrateAllocator::VideoBudget(
        target_bitrate_, audio_reserve_bps_, priority + file_reserve,
        video_bitrate_limit_bps_);
    int64_t video_budget = network_budget;
    if (videos.empty() || video_send_paused_) {
      video_pacer_budget_ = {};
    } else if (media_config_.video_content_type ==
               MiniRtcVideoContentTypeScreenContent) {
      // The same wire ceiling funds all displays, their parity and RTX.
      // Use the applied rate after audio reservation, even on pacer-only
      // updates. Never feed this local limit back into the GCC estimate.
      video_budget = video_pacer_budget_.Apply(
          now_ms, network_budget, backlog.pacing_rate.bps(), controller_->IsPacerLimited(),
          !keyframe_ssrc && queue_ms >= kDesktopFrameAdmissionQueueMs / 2);
      if (log && video_budget < network_budget)
        LOG_DEBUG("Desktop pacing budget: network_bps={} pacer_bps={} video_bps={}",
                  network_budget, backlog.pacing_rate.bps(), video_budget);
    }
    BitrateAllocator::Allocate(video_budget, videos);
    for (const auto &item : stream_senders_) {
      const auto &c = item.second;
      if (!c || c->type != StreamType::kVideo || !c->transceiver)
        continue;
      const uint32_t ssrc = c->ssrc.value_or(0), rtx = c->rtx_ssrc.value_or(0);
      const auto& feedback = feedback_for(ssrc);
      FecProtectionConfig config;
      const bool active = IsStreamActive(*c, now_ms);
      if (active) {
        c->fec_last_active_ms = now_ms;
        config = AllocateFecBudget(c->fec_protection, c->video_allocation.allocated_bps,
                                   payload_fraction(feedback), protection_fraction);
        config.media_bitrate_bps = std::min<int64_t>(config.media_bitrate_bps,
            resolution_adapter_->MaxMediaBitrate(c->source_width, c->source_height));
        // After a severe rate cut the old refresh and its first delta may
        // still be queued. A delta taking too long to transmit exceeds
        // the receiver's assembly limit even if every packet gets through.
        // Only use aggregate queue time for a single active display.
        const bool heavy_loss = feedback.samples >= 40 && feedback.loss_rate() >= 0.10;
        // Discarding a partially delivered IDR incurs another IDR. With
        // little loss let it finish if the receiver can still assemble it.
        // Conversely, don't spend seconds sending an impossible refresh
        // just because the allocation hasn't quite fallen by a factor of 3.
        const bool keyframe = ssrc && keyframe_ssrc == ssrc;
        const bool misses_deadline = keyframe && oldest + remaining >=
            TimeDelta::Millis(video_recovery::kKeyframeAssemblyLimitMs);
        const bool startup_draining = keyframe && now_ms < c->startup.recovery_until_ms;
        // A rate cut can make the measured queue outlive the wire-time
        // estimate. Extend the hold in short steps only while the IDR remains.
        if (startup_draining && now_ms + 75 >= c->startup.settle_until_ms) {
          c->startup.settle_until_ms = now_ms + DesktopStartup::kProbeGuardMs;
          HoldStartupProbes(DesktopStartup::kProbeGuardMs);
        }
        // A small delta admitted behind an IDR can already have the new
        // allocation. Compare the rate against the picture still draining.
        const int64_t allocation = keyframe ? c->last_keyframe_allocation_bps
                                            : c->last_frame_allocation_bps;
        // Replacing a partly sent full-resolution refresh often repeats
        // the same bytes. Let the last part drain if there is no delta
        // behind it and a replacement cannot use a smaller size budget.
        const bool finishing_refresh = keyframe && !c->last_delta_bytes &&
            !UsesKeyframeSizeBudget(media_config_) &&
            remaining < TimeDelta::Millis(video_recovery::kDeltaAssemblyLimitMs);
        const bool rate_cut =
            allocation >= (misses_deadline ? 2 : 3) * config.media_bitrate_bps &&
            (!keyframe || misses_deadline || (heavy_loss && !finishing_refresh));
        const auto delta_limit_ms = video_recovery::DeltaAssemblyLimitMs(rtt_ms);
        const bool oversized_delta = !keyframe &&
            int64_t(c->last_delta_bytes) * 8000 >
            target_bitrate_ * delta_limit_ms;
        if (new_snapshot && videos.size() == 1 && ssrc && (!keyframe_ssrc || keyframe) &&
            media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
            c->last_frame_capture_us > 0 && config.media_bitrate_bps > 0 &&
            (rate_cut || oversized_delta) &&
            (!startup_draining || misses_deadline) &&
            oldest >= TimeDelta::Millis(350) && remaining >=
                TimeDelta::Millis(heavy_loss ? 700 : delta_limit_ms)) {
          abandoned = {ssrc, c->last_frame_capture_us};
          c->discarded_keyframe_capture_us = std::max(
              c->discarded_keyframe_capture_us, c->last_frame_capture_us);
          if (keyframe) c->startup.RequestRetry(now_ms);
          c->awaiting_budget_keyframe = true;
          c->last_frame_allocation_bps = 0;
          c->last_keyframe_allocation_bps = 0;
          c->last_delta_bytes = 0;
          FullIntraRequest(item.first);
          LOG_DEBUG("Video recovery after rate cut: stream={} queue_ms={} media_bps={}",
                    item.first, queue_ms, config.media_bitrate_bps);
        }
        media_total += config.media_bitrate_bps;
        fec_total += config.fec_bitrate_bps;
        rtx_reserved += config.rtx_bitrate_bps;
      } else {
        c->video_allocation = {};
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
      if (resolution_adapter_->IsBalancedDesktop()) {
        // Use settled media feedback as well as GCC. A padding probe can
        // lift the estimate while the current picture is still losing packets.
        auto network = VideoNetworkHealth();
        if (feedback.samples >= 40)
          network.loss_rate = std::max(network.loss_rate, feedback.loss_rate());
        const bool healthy = active && !pressure && !controller_->IsPacerLimited() &&
            cwnd_reduce_ratio_ <= 0.01 && queue_ms < kDesktopFrameAdmissionQueueMs &&
            network.Healthy(video_rtx_enabled_ && c->rtx_ssrc.value_or(0));
        c->upgrade_window.Observe(now_ms, healthy ? int(config.media_bitrate_bps) : 0,
                                  c->observed_motion_cost);
        // Release only the matching backoff. The failed-size ceiling,
        // keyframe byte prediction and encoder checks still apply.
        if (!c->resolution_upgrade_probe_active && !c->awaiting_budget_keyframe &&
            now_ms < c->next_resolution_upgrade_probe_ms &&
            c->upgrade_failure.Recovered(now_ms, c->upgrade_window.ConfirmedBps(now_ms),
                                         c->next_resolution_upgrade_probe_ms,
                                         HasFullDesktopRate(*c, now_ms))) {
          c->next_resolution_upgrade_probe_ms = 0;
        }
      }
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
        LOG_DEBUG("FEC control: stream={} mode={} reason={} samples={} loss={} max_loss_run={} "
                 "rtt={} queue={} feedback_age={} ratio={} wire_bps={} media_bps={} "
                 "fec_bps={} rtx_bps={} sent_media_bps={} sent_fec_bps={} "
                 "sent_rtx_bps={} protection_fraction={} keyframe_only={} span_ms={} base_rtt_ms={}",
                 item.first, int(mode), FecDecisionName(config.reason),
                 feedback.samples, feedback.loss_rate(), feedback.max_loss_run,
                 rtt_ms, queue_ms,
                 feedback.last_feedback_ms < 0 ? -1 : now_ms - feedback.last_feedback_ms,
                 config.source_ratio, c->video_allocation.allocated_bps, config.media_bitrate_bps,
                 config.fec_bitrate_bps,
                 config.rtx_bitrate_bps,
                 feedback.sent_bps[static_cast<size_t>(FecPacketKind::kMedia)],
                 sent_repairs, sent_rtx, protection_fraction, config.keyframe_only,
                 config.span_window_ms, base_rtt_tracker_.BaseRttMs());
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
          LOG_INFO("Video admission blocked: stream={} interval_ms={} rejected={} "
                   "expected_queue_max_ms={} oldest_wait_max_ms={}",
                   item.first, snapshot.interval_ms, snapshot.rejected,
                   snapshot.expected_queue_max_ms, snapshot.oldest_wait_max_ms);
        }
        if (snapshot.HasActivity()) {
          LOG_DEBUG("Video admission pressure: stream={} interval_ms={} sent_fps={} "
                    "rejected={} reject_observed_span_max_ms={} "
                    "open_reject_observed_span_ms={} "
                    "queue_buckets_ms=lt80/80_149/150_299/ge300 "
                    "expected_queue_buckets=[{},{},{},{}] "
                    "oldest_wait_buckets=[{},{},{},{}] "
                    "expected_queue_max_ms={} oldest_wait_max_ms={} "
                    "pending_frames={} discarded_frames={} expired_frames={} "
                    "untracked_frames={}",
                    item.first, snapshot.interval_ms,
                    VideoAdaptationPolicy::FrameRateForWindow(
                        snapshot.frames[0].last_packet.count +
                            snapshot.frames[1].last_packet.count,
                        snapshot.interval_ms),
                    snapshot.rejected, snapshot.reject_run_max_ms, snapshot.reject_ongoing_ms,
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
    if (videos.empty()) media_total = StartupMediaBitrate(mode, video_budget);
    video_transport_bitrate_bps_.store(media_total);
    publish = !fec_update_queued_;
    fec_update_queued_ = true;
  }
  if (abandoned)
    paced_sender_->AbandonVideoFrame(
        abandoned->first, webrtc::Timestamp::Micros(abandoned->second));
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
  auto weak = weak_from_this();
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
  const int64_t now_ms = clock_->CurrentTimeMs();
  const auto resume_limit =
      controller_ ? controller_->VideoResumeLimit(webrtc_clock_->CurrentTime())
                  : std::nullopt;
  const auto backlog = paced_sender_ ? paced_sender_->GetVideoBacklog()
                                     : PacedSender::VideoBacklog{};
  {
    std::unique_lock lock(stream_senders_mutex_);
    const auto network = VideoNetworkHealth();
    const int minimum_media_bps = resolution_adapter_->MinimumMediaBitrate();
    const double queue_reduction = video_pacer_budget_.RemainingPushback(
        1.0 - VideoAdaptationPolicy::DesktopAdmission::kPushbackFactor);
    const double cwnd_reduction = video_pacer_budget_.RemainingPushback(cwnd_reduce_ratio_);

    for (const auto& [channel_name, context] : stream_senders_) {
      if (!context || context->type != StreamType::kVideo || !IsStreamActive(*context, now_ms)) {
        continue;
      }

      const int available_bps = static_cast<int>(context->fec_protection.media_bitrate_bps);
      const int media_bps = resolution_adapter_->IsBalancedDesktop()
                                ? context->encoder_budget.Apply(now_ms, available_bps)
                                : available_bps;
      int delta_fps = 0;
      // Small deltas at the encoder's worst QP are not evidence of cheap
      // content. Only use the measured boost when quality is healthy.
      if (media_config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
          video_network_estimate_ && !context->resolution_upgrade_probe_active &&
          !context->resolution_upgrade_network_blocked &&
          context->normalized_qp_ewma >= 0 &&
          context->normalized_qp_ewma <= resolution_adapter_->Profile().upgrade_qp &&
          network.LowDelay() &&
          !is_congested_.load() && cwnd_reduce_ratio_ <= 0.01 && paced_sender_ &&
          backlog.remaining < TimeDelta::Millis(kDesktopFrameAdmissionQueueMs) &&
          backlog.oldest < TimeDelta::Millis(kDesktopPacerQueueLimitMs)) {
        double loss = network.loss_rate;
        const auto it = fec_feedback_snapshots_.find(context->ssrc.value_or(0));
        bool short_repairs = false;
        if (it != fec_feedback_snapshots_.end() && it->second.samples >= 40) {
          const auto& feedback = it->second;
          loss = std::max(loss, feedback.loss_rate());
          short_repairs = video_rtx_enabled_ && context->rtx_ssrc.value_or(0) &&
              feedback.last_feedback_ms >= 0 && now_ms >= feedback.last_feedback_ms &&
              now_ms - feedback.last_feedback_ms <= 500 && feedback.max_loss_run <= 3 &&
              network.ShortRtt() &&
              backlog.remaining <= TimeDelta::Millis(20);
        }
        const int delta_budget =
            VideoAdaptationPolicy::DeltaFrameBudget(media_bps, loss, short_repairs);
        delta_fps = context->video_rate_control.DeltaFrameRateForBudget(now_ms, delta_budget);
        if (context->codec && loss <= VideoAdaptationPolicy::kStaticContentMaxLossRate &&
            network.ShortRtt()) {
          delta_fps = std::max(delta_fps, context->codec->DesktopDeltaFrameRate(delta_budget));
        }
      }
      // Budget the picture we actually encode. Pricing the full source
      // after a downscale can strand a small stream at the lowest cadence.
      int width = context->target_width.value_or(context->source_width);
      int height = context->target_height.value_or(context->source_height);
      if (context->startup.limit.pixels) {
        std::tie(width, height) =
            context->FittedTarget(resolution_adapter_->GetMaxPixelsForQuality());
      }
      const int ceiling = resolution_adapter_->MaxMediaBitrate(width, height);
      int encoder_budget = std::min(media_bps, ceiling);
      int admission_fps = resolution_adapter_->FrameRateForBudget(
          encoder_budget, width, height, context->admission_frame_rate.value_or(0),
          delta_fps, video_min_quality_);
      admission_fps = context->quality_floor_cadence.Apply(admission_fps);
      // Do not test a large spatial increase at peak cadence when the new
      // picture cannot yet be funded at its full rate.
      if (context->resolution_upgrade_probe_fast && media_bps < ceiling)
        admission_fps = std::min(admission_fps, VideoAdaptationPolicy::kBalancedFrameRate);
      if (context->quality_frame_rate_limit > 0)
        admission_fps = std::min(admission_fps, context->quality_frame_rate_limit);
      if (admission_fps * 5 > context->source_limit_fps * 4)
        context->source_pressure_ms = 0;
      context->admission_frame_rate = admission_fps;
      // Prepare a smaller first refresh while the encoder is idle.
      // A capture can otherwise queue its IDR before a new allocation
      // can replace the previous peak on the encode thread.
      if (resume_limit &&
          media_config_.video_content_type ==
              MiniRtcVideoContentTypeScreenContent &&
          media_config_.video_degradation_preference ==
              MiniRtcVideoDegradationPreferenceMaintainResolution &&
          backlog.remaining.IsZero())
        encoder_budget = std::min(encoder_budget, resume_limit->bps<int>());
      if (encoder_budget <= 0) context->desktop_admission.Reset();
      const int encoder_ceiling = context->desktop_admission.LimitBudget(
          encoder_budget, minimum_media_bps, now_ms, queue_reduction);
      const int per_video_bitrate = context->video_rate_control.SetRates(
          encoder_budget, media_config_.min_bitrate, cwnd_reduction, now_ms, encoder_ceiling);
      if (context->desired_target_bitrate.value_or(0) > 0 && per_video_bitrate <= 0) {
        // A paused display has no capacity observations. Do not resume
        // midway through a trial or carry pre-pause health into a resize.
        if (context->resolution_upgrade_probe_active) {
          context->target_width = context->resolution_upgrade_probe_base_width;
          context->target_height = context->resolution_upgrade_probe_base_height;
          context->ClearResolutionUpgradeProbe();
        }
        context->ResetEncodedFrameRateTracking();
        context->ResetEncoderQualityTracking();
        context->ResetEncodeQueueDelayTracking();
        context->video_rate_control.Reset();
        context->observed_motion_cost = 0;
      }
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

  auto weak_self = weak_from_this();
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
        {
          std::lock_guard lock(transport_feedback_adapter_mutex_);
          const auto rtt = video_network_estimate_
              ? video_network_estimate_->round_trip_time : TimeDelta::PlusInfinity();
          transport_feedback_adapter_.ExpireInFlight(msg.at_time, rtt);
          msg.data_in_flight = transport_feedback_adapter_.GetOutstandingData();
        }
        if (paced_sender_ && media_config_.video_content_type ==
                                 MiniRtcVideoContentTypeScreenContent)
          msg.pacer_queue = paced_sender_->GetVideoBacklog().delta_backlog;
        UpdateCongestedState();
        PostUpdates(controller_->OnProcessInterval(msg));
        MaybeRefreshDesktopDetail();
        ScheduleCongestionControl();
      },
      25);
}
}  // namespace minirtc
