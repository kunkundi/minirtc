/*
 * @Author: DI JUNKUN
 * @Date: 2025-01-03
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_CHANNEL_RECEIVE_H_
#define _VIDEO_CHANNEL_RECEIVE_H_

#include "clock/system_clock.h"
#include "ice_agent.h"
#include "media_channel.h"
#include "rtp_video_receiver.h"

namespace minirtc {

class VideoChannelReceive : public MediaChannel {
 public:
  VideoChannelReceive();
  VideoChannelReceive(const std::string &channel_name, uint32_t ssrc,
                      uint32_t rtx_ssrc,
                      std::shared_ptr<SystemClock> clock,
                      std::shared_ptr<IceAgent> ice_agent,
                      std::shared_ptr<IOStatistics> ice_io_statistics,
                      std::function<void(std::unique_ptr<ReceivedFrame>)>
                          on_receive_complete_frame);

  virtual ~VideoChannelReceive();

 public:
  void Initialize(rtp::PAYLOAD_TYPE payload_type) override {
    Initialize(payload_type, rtp::VideoRtxPayloadType(payload_type));
  }
  void Initialize(rtp::PAYLOAD_TYPE payload_type, rtp::PAYLOAD_TYPE rtx_pt,
                  std::shared_ptr<VideoFeedback> feedback = nullptr,
                  std::shared_ptr<VideoPlayoutControl> playout = nullptr,
                  bool discardable_hint = false);
  std::function<int(const char*, size_t)> RtcpSendFunction() const;
  void SetFecEnabled(bool enabled) override { fec_enabled_ = enabled; }
  void SetFecSpanEnabled(bool enabled) { fec_span_enabled_ = enabled; }
  void SetFecInterleaveEnabled(bool enabled) { fec_interleave_enabled_ = enabled; }
  void SetTransportOverhead(size_t bytes) {
    if (rtp_video_receiver_) rtp_video_receiver_->SetTransportOverhead(bytes);
  }
  void Destroy() override;

  void SetAbsoluteSendTimeExtensionId(
      std::optional<uint8_t> extension_id) override;

  int OnReceiveRtpPacket(const char *data, size_t size) override;
  int OnVideoPacket(const char *data, size_t size, webrtc::Timestamp arrival);

  bool RequestRefreshFrame() {
    return rtp_video_receiver_ && rtp_video_receiver_->RequestRefreshFrame();
  }
  void RequestKeyFrame() override;

  void OnRttUpdate(int64_t rtt_ms) override;
  void OnClockOffset(int64_t offset_us, int64_t rtt_us) override;
  void ResetClockOffset() override;

  /// Returns false while the decode consumer is behind; completed frames stay
  /// queued in that case. Settable before or after Initialize().
  void NotifyDecoderReady() {
    if (rtp_video_receiver_) rtp_video_receiver_->NotifyDecoderReady();
  }
  void SetFrameAdmissionFunc(std::function<bool(bool is_keyframe)> frame_admission);

  void OnSenderReport(const SenderReport &sender_report) override {
    if (rtp_video_receiver_) {
      rtp_video_receiver_->OnSenderReport(sender_report);
    }
  }

 private:
  std::string channel_name_;
  uint32_t ssrc_ = 0;
  bool fec_enabled_ = false;
  bool fec_span_enabled_ = false;
  bool fec_interleave_enabled_ = false;
  uint32_t rtx_ssrc_ = 0;
  std::shared_ptr<IceAgent> ice_agent_ = nullptr;
  std::shared_ptr<IOStatistics> ice_io_statistics_ = nullptr;
  std::unique_ptr<RtpVideoReceiver> rtp_video_receiver_ = nullptr;
  std::optional<uint8_t> abs_send_time_ext_id_;
  std::function<bool(bool is_keyframe)> frame_admission_;
  std::function<void(std::unique_ptr<ReceivedFrame>)>
      on_receive_complete_frame_ = nullptr;

 private:
  std::shared_ptr<SystemClock> clock_;
};
}  // namespace minirtc

#endif
