#include "rtp_packetizer.h"

#include "rtp_packetizer_av1.h"
#include "rtp_packetizer_generic.h"
#include "rtp_packetizer_h264.h"
#include "rtp_packetizer_h265.h"
#include "rtp_header_extension.h"

namespace minirtc {

std::unique_ptr<RtpPacketizer> RtpPacketizer::Create(uint32_t payload_type,
                                                     uint32_t ssrc) {
  switch (payload_type) {
    case rtp::PAYLOAD_TYPE::H264:
      return std::make_unique<RtpPacketizerH264>(ssrc);
    case rtp::H265:
      return std::make_unique<RtpPacketizerH265>(ssrc);
    case rtp::PAYLOAD_TYPE::AV1:
      return std::make_unique<RtpPacketizerAv1>(ssrc);
    default:
      return std::make_unique<RtpPacketizerGeneric>(ssrc, payload_type);
  }
}

std::vector<std::unique_ptr<RtpPacket>> RtpPacketizer::BuildVideo(
    uint8_t* payload, uint32_t size, uint32_t timestamp, bool keyframe,
    bool signal_discardable) {
  SetIsKeyFrame(keyframe);
  // Only extend native one-byte headers. Padding has its own packetizer.
  const bool signal = signal_discardable && !keyframe && abs_send_time_ext_id_ &&
                      *abs_send_time_ext_id_ != rtp::kDiscardableFrameExtensionId;
  if (keyframe || abs_send_time_ext_id_ == rtp::kDiscardableFrameExtensionId)
    reserve_previous_hint_ = false;
  reserve_discardable_hint_ = signal;
  auto packets = Build(payload, size, timestamp, true);
  reserve_discardable_hint_ = false;
  // If all fragments are lost, the first following base-layer packet can
  // still describe the disposable run. Only the pacer knows the actual run.
  reserve_previous_hint_ = signal && !packets.empty();
  // HEVC aggregation determines the final packet count during packetization.
  // The pacer assigns consecutive media sequence numbers later.
  if (signal && packets.size() <= rtp::kMaxDiscardablePackets) {
    for (size_t i = 0; i < packets.size(); ++i) {
      packets[i]->UpdateExtension24(rtp::kDiscardableFrameExtensionId,
                                    uint32_t((i << 12) | packets.size()));
    }
  }
  return packets;
}

void RtpPacketizer::SetAbsoluteSendTimeExtensionId(
    std::optional<uint8_t> extension_id) {
  if (extension_id.has_value() &&
      !rtp::IsValidOneByteExtensionId(*extension_id)) {
    abs_send_time_ext_id_.reset();
    return;
  }
  abs_send_time_ext_id_ = extension_id;
}

void RtpPacketizer::AppendAbsoluteSendTimeExtension(
    std::vector<uint8_t>& rtp_packet_frame) {
  if (!abs_send_time_ext_id_.has_value()) {
    return;
  }

  rtp_packet_frame.push_back(
      static_cast<uint8_t>(kOneByteExtensionProfileId >> 8));
  rtp_packet_frame.push_back(
      static_cast<uint8_t>(kOneByteExtensionProfileId));
  rtp_packet_frame.push_back(0);
  const bool reserve_hint = reserve_discardable_hint_ || reserve_previous_hint_;
  reserve_previous_hint_ = false;
  rtp_packet_frame.push_back(reserve_hint ? 2 : 1);

  constexpr uint8_t kAbsoluteSendTimeLengthMinusOne = 2;
  rtp_packet_frame.push_back(
      static_cast<uint8_t>((*abs_send_time_ext_id_ << 4) |
                           kAbsoluteSendTimeLengthMinusOne));
  // Reserve the wire bytes now so pacing sees the final packet size. The
  // actual Q6.18 value is written immediately before transport send.
  rtp_packet_frame.insert(rtp_packet_frame.end(), 3, 0);
  if (reserve_hint) {
    rtp_packet_frame.push_back((rtp::kDiscardableFrameExtensionId << 4) | 2);
    rtp_packet_frame.insert(rtp_packet_frame.end(), 3, 0);
  }
}
}  // namespace minirtc
