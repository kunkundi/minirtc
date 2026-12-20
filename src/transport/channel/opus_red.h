/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-21
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _OPUS_RED_H_
#define _OPUS_RED_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

#include "rtp_packet.h"

namespace minirtc {
namespace opus_red {

// RFC 2198 with one older 10 ms Opus packet on the same SSRC.
constexpr uint8_t kPayloadType = 112;
constexpr uint32_t kFrameTicks = 480;
constexpr size_t kHeaderBytes = 5;
constexpr int kExtraBps = 40000;
constexpr uint8_t kLossThreshold = 5;  // RTCP fraction lost, in units of 1/256.
constexpr char kRtpMap[] = "a=rtpmap:112 red/48000/2";
constexpr char kFormat[] = "a=fmtp:112 111/111";

constexpr char kProfile[] = "a=x-minirtc-opus-red:1";
constexpr int kMaxDistance = 5;
constexpr uint32_t kDistanceTag = 0x52454400;  // "RED", then distance in slots.

// An adjacent copy may disappear in the same burst. Move it further away
// only when consecutive losses dominate the settled holes. Leave out the
// newest 100 ms to avoid learning from packets that are still reordering.
inline uint32_t DistanceHint(uint64_t received) {
  int lost = 0, adjacent = 0, run = 0, longest = 0;
  for (int i = 10; i < 64; ++i) {
    if (received & (uint64_t{1} << i)) {
      run = 0;
      continue;
    }
    ++lost;
    if (++run > 1) ++adjacent;
    longest = std::max(longest, run);
  }
  if (adjacent < 2 || 2 * adjacent + 1 < lost) return 0;
  return kDistanceTag | std::min(longest, kMaxDistance);
}

inline int DistanceFromHint(uint32_t hint) {
  const uint32_t slots = hint - kDistanceTag;
  return slots >= 2 && slots <= kMaxDistance ? static_cast<int>(slots) : 1;
}

class Encoder {
 public:
  void Reset() {
    count_ = next_ = 0;
    credit_ = 0;
  }

  // Keep the original RTP sequence, timestamp, marker and extensions.
  // This runs before SRTP and never changes the number of packets.
  void Protect(RtpPacket& packet, int64_t now_ms, int distance) {
    const auto bytes = packet.PayloadSize();
    if (!bytes || bytes > history_[0].data.size() ||
        packet.PayloadType() != rtp::OPUS) {
      Reset();
      return;
    }
    const uint16_t seq = packet.SequenceNumber();
    const uint32_t ts = packet.Timestamp();
    if (count_ && (uint16_t(seq - sequence_) != 1 ||
                   ts - timestamp_ != kFrameTicks || now_ms < sent_ms_ ||
                   now_ms - sent_ms_ > 100))
      Reset();

    // 50 extra bytes per 10 ms, with a bounded allowance for Opus VBR.
    constexpr size_t kPerFrame = kExtraBps / 800;
    credit_ = std::min(credit_ + kPerFrame, 10 * kPerFrame);
    distance = std::clamp(distance, 1, kMaxDistance);
    if (distance > count_) distance = 1;
    const auto& previous =
        history_[(next_ + kMaxDistance - distance) % kMaxDistance];
    const size_t extra = previous.size + kHeaderBytes;
    std::array<uint8_t, 1184> wire;
    const size_t header = packet.HeaderSize();
    const bool protect = count_ && now_ms - previous.sent_ms <= 100 &&
                         credit_ >= extra &&
                         header + extra + bytes <= wire.size();
    if (protect) {
      std::memcpy(wire.data(), packet.Header(), header);
      wire[1] = (wire[1] & 0x80) | kPayloadType;
      auto* red = wire.data() + header;
      red[0] = 0x80 | rtp::OPUS;
      const uint32_t offset = distance * kFrameTicks;
      red[1] = uint8_t(offset >> 6);
      red[2] = uint8_t((offset << 2) | (previous.size >> 8));
      red[3] = uint8_t(previous.size);
      red[4] = rtp::OPUS;
      std::memcpy(red + kHeaderBytes, previous.data.data(), previous.size);
      std::memcpy(red + extra, packet.Payload(), bytes);
    }
    auto& slot = history_[next_];
    std::memcpy(slot.data.data(), packet.Payload(), bytes);
    slot.size = bytes;
    slot.sent_ms = now_ms;
    next_ = (next_ + 1) % kMaxDistance;
    count_ = std::min(count_ + 1, kMaxDistance);
    sequence_ = seq;
    timestamp_ = ts;
    sent_ms_ = now_ms;
    if (protect && packet.Build(wire.data(), uint32_t(header + extra + bytes)))
      credit_ -= extra;
  }

 private:
  struct Slot {
    std::array<uint8_t, 512> data;
    size_t size = 0;
    int64_t sent_ms = 0;
  };
  std::array<Slot, kMaxDistance> history_;
  int next_ = 0;
  int count_ = 0;
  size_t credit_ = 0;
  uint16_t sequence_ = 0;
  uint32_t timestamp_ = 0;
  int64_t sent_ms_ = 0;
};

// The sender resets on every discontinuity, so the offset also identifies
// the original sequence number within this negotiated 10 ms profile.
struct RedundantBlock {
  size_t bytes = 0;
  int distance = 0;
};

inline RedundantBlock Parse(const uint8_t* data, size_t size) {
  if (!data || size <= kHeaderBytes || data[0] != (0x80 | rtp::OPUS) ||
      data[4] != rtp::OPUS)
    return {};
  const uint32_t offset = (uint32_t(data[1]) << 6) | (data[2] >> 2);
  if (!offset || offset % kFrameTicks || offset > kMaxDistance * kFrameTicks)
    return {};
  const size_t bytes = ((data[2] & 3) << 8) | data[3];
  if (!bytes || bytes >= size - kHeaderBytes || size - kHeaderBytes - bytes > 1275)
    return {};
  return {bytes, static_cast<int>(offset / kFrameTicks)};
}

}  // namespace opus_red
}  // namespace minirtc

#endif
