#include "video_channel_receive.h"

#include "log.h"
#include "rtp_packet.h"

namespace minirtc {

VideoChannelReceive::VideoChannelReceive() {}

VideoChannelReceive::VideoChannelReceive(
    const std::string& channel_name, uint32_t ssrc, uint32_t rtx_ssrc,
    std::shared_ptr<SystemClock> clock, std::shared_ptr<IceAgent> ice_agent,
    std::shared_ptr<IOStatistics> ice_io_statistics,
    std::function<void(std::unique_ptr<ReceivedFrame>)>
        on_receive_complete_frame)
    : channel_name_(channel_name),
      ssrc_(ssrc),
      rtx_ssrc_(rtx_ssrc),
      ice_agent_(ice_agent),
      ice_io_statistics_(ice_io_statistics),
      on_receive_complete_frame_(on_receive_complete_frame),
      clock_(clock) {}

VideoChannelReceive::~VideoChannelReceive() {}

void VideoChannelReceive::Initialize(rtp::PAYLOAD_TYPE payload_type,
                                     rtp::PAYLOAD_TYPE rtx_pt,
                                     std::shared_ptr<VideoFeedback> feedback,
                                     std::shared_ptr<VideoPlayoutControl> playout,
                                     bool discardable_hint) {
  rtp_video_receiver_ =
      std::make_unique<RtpVideoReceiver>(clock_, ice_io_statistics_, std::move(feedback));
  rtp_video_receiver_->SetLogContext(channel_name_);
  rtp_video_receiver_->SetMediaConfig(ssrc_, rtx_ssrc_, payload_type, rtx_pt);
  rtp_video_receiver_->SetFecEnabled(fec_enabled_, fec_span_enabled_,
                                     fec_interleave_enabled_);
  rtp_video_receiver_->SetDiscardableFrameHint(discardable_hint);
  rtp_video_receiver_->SetPlayoutControl(std::move(playout));
  rtp_video_receiver_->SetAbsoluteSendTimeExtensionId(
      abs_send_time_ext_id_);
  rtp_video_receiver_->SetOnReceiveCompleteFrame(
      [this](std::unique_ptr<ReceivedFrame> received_frame) -> void {
        on_receive_complete_frame_(std::move(received_frame));
      });
  rtp_video_receiver_->SetFrameAdmissionFunc(frame_admission_);

  rtp_video_receiver_->SetSendDataFunc(RtcpSendFunction());
  rtp_video_receiver_->Start();
}

std::function<int(const char*, size_t)> VideoChannelReceive::RtcpSendFunction() const {
  // A connection-level callback must outlive individual screen receivers.
  return [agent = ice_agent_, stats = ice_io_statistics_](const char* data, size_t size) {
    if (!agent) return -1;
    const auto state = agent->GetIceState();
    if (state == ICE_STATE_NULLPTR || state == ICE_STATE_DESTROYED) return -2;
    const int result = agent->Send(data, size);
    if (result >= 0 && stats) stats->UpdateVideoOutboundBytes(uint32_t(size));
    return result;
  };
}

void VideoChannelReceive::SetAbsoluteSendTimeExtensionId(
    std::optional<uint8_t> extension_id) {
  abs_send_time_ext_id_ = extension_id;
  if (rtp_video_receiver_) {
    rtp_video_receiver_->SetAbsoluteSendTimeExtensionId(extension_id);
  }
}

void VideoChannelReceive::SetFrameAdmissionFunc(
    std::function<bool(bool is_keyframe)> frame_admission) {
  frame_admission_ = std::move(frame_admission);
  if (rtp_video_receiver_) {
    rtp_video_receiver_->SetFrameAdmissionFunc(frame_admission_);
  }
}

void VideoChannelReceive::Destroy() {
  if (rtp_video_receiver_) {
    rtp_video_receiver_->StopRtcp();
    rtp_video_receiver_->Stop();
  }
}

int VideoChannelReceive::OnReceiveRtpPacket(const char* data, size_t size) {
  if (!clock_) return -1;
  return OnVideoPacket(data, size, webrtc::Timestamp::Micros(clock_->CurrentTimeUs()));
}

int VideoChannelReceive::OnVideoPacket(const char* data, size_t size,
                                       webrtc::Timestamp arrival) {
  if (rtp_video_receiver_) {
    if (size < kFixedHeaderSize) {
      LOG_ERROR("Received RTP packet is too small, size={}", size);
      return -1;
    }
    RtpPacket rtp_packet;
    if (!rtp_packet.Build((uint8_t*)data, (uint32_t)size)) {
      return -1;
    }
    rtp_video_receiver_->InsertRtpPacket(rtp_packet, arrival);
  }

  return 0;
}

void VideoChannelReceive::RequestKeyFrame() {
  if (rtp_video_receiver_) {
    rtp_video_receiver_->RequestKeyFrame();
  }
}

void VideoChannelReceive::OnRttUpdate(int64_t rtt_ms) {
  if (rtp_video_receiver_) {
    rtp_video_receiver_->OnRttUpdate(rtt_ms);
  }
}

void VideoChannelReceive::OnClockOffset(int64_t offset_us, int64_t rtt_us) {
  if (rtp_video_receiver_)
    rtp_video_receiver_->OnClockOffset(offset_us, rtt_us);
}

void VideoChannelReceive::ResetClockOffset() {
  if (rtp_video_receiver_) rtp_video_receiver_->ResetClockOffset();
}
}  // namespace minirtc
