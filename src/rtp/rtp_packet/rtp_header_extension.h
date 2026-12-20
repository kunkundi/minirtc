/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _RTP_HEADER_EXTENSION_H_
#define _RTP_HEADER_EXTENSION_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace minirtc {
namespace rtp {

inline constexpr char kAbsoluteSendTimeUri[] =
    "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time";
inline constexpr uint8_t kPreferredAbsoluteSendTimeExtensionId = 3;

// Native peers negotiate this ID together with the discardable-frame hint.
// T1 carries a 12-bit fragment index and a 12-bit packet count. With count
// zero, the first packet of T0 instead reports the number of immediately
// preceding disposable packets in the same media sequence space.
inline constexpr uint8_t kDiscardableFrameExtensionId = 14;
inline constexpr size_t kMaxDiscardablePackets = 0xfff;

inline bool IsValidOneByteExtensionId(uint32_t id) {
  // RFC 8285 reserves 0 for padding and 15 for future use.
  return id >= 1 && id <= 14;
}

// Native RS-FEC protects the media packet including its send time. The
// pacer stamps RTX with a new time, so save the original in RTP padding
// where older receivers skip it without changing the OSN or codec payload.
inline void AppendRtxOriginalSendTime(std::vector<uint8_t>& packet,
                                      uint32_t stamp) {
  packet[0] |= 0x20;
  packet.insert(packet.end(), {'M', 'F', uint8_t(stamp >> 16),
                               uint8_t(stamp >> 8), uint8_t(stamp), 6});
}

inline std::optional<uint32_t> RtxOriginalSendTime(const uint8_t* padding,
                                                    size_t size) {
  if (size != 6 || padding[0] != 'M' || padding[1] != 'F' || padding[5] != 6)
    return std::nullopt;
  return (uint32_t(padding[2]) << 16) | (uint32_t(padding[3]) << 8) | padding[4];
}

} // namespace rtp
} // namespace minirtc

#endif
