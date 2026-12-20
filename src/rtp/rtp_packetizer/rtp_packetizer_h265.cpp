#include "rtp_packetizer_h265.h"

#include <algorithm>

#include "byte_io.h"

namespace minirtc {
namespace {

// Locate either Annex B start-code length. NVENC supplies one access unit.
const uint8_t* FindNal(const uint8_t* p, const uint8_t* end,
                       const uint8_t** start_code) {
  for (; end - p >= 3; ++p) {
    if (p[0] || p[1]) continue;
    if (p[2] == 1) {
      *start_code = p;
      return p + 3;
    }
    if (end - p >= 4 && p[2] == 0 && p[3] == 1) {
      *start_code = p;
      return p + 4;
    }
  }
  *start_code = end;
  return end;
}

}  // namespace

bool RtpPacketizerH265::AppendPacket(Packets& packets, uint32_t timestamp,
                                     bool to_send, bool marker, bool padding,
                                     const uint8_t* prefix, size_t prefix_size,
                                     const uint8_t* data, size_t size) {
  std::vector<uint8_t> wire(kFixedHeaderSize);
  wire.reserve(kFixedHeaderSize + 8 + prefix_size + size);
  wire[0] =
      0x80 | (padding ? 0x20 : 0) | (HasAbsoluteSendTimeExtension() ? 0x10 : 0);
  wire[1] = (marker ? 0x80 : 0) | (padding ? rtp::H265 - 1 : rtp::H265);
  ByteWriter<uint16_t>::WriteBigEndian(wire.data() + 2, ++sequence_);
  ByteWriter<uint32_t>::WriteBigEndian(wire.data() + 4, timestamp);
  ByteWriter<uint32_t>::WriteBigEndian(wire.data() + 8, ssrc_);
  AppendAbsoluteSendTimeExtension(wire);
  if (prefix_size) wire.insert(wire.end(), prefix, prefix + prefix_size);
  if (padding) {
    wire.resize(wire.size() + size, 0);
    wire.back() = 1;
  } else {
    wire.insert(wire.end(), data, data + size);
  }
  std::unique_ptr<RtpPacket> packet;
  if (to_send)
    packet = std::make_unique<webrtc::RtpPacketToSend>();
  else
    packet = std::make_unique<RtpPacket>();
  if (!packet->Build(wire.data(), wire.size())) return false;
  packets.push_back(std::move(packet));
  return true;
}

std::vector<std::unique_ptr<RtpPacket>> RtpPacketizerH265::Build(
    uint8_t* frame, uint32_t size, uint32_t timestamp, bool to_send) {
  std::lock_guard<std::mutex> lock(mutex_);
  Packets packets;
  if (!frame || !size || max_payload_size_ <= 3) return packets;
  // RFC 7798 AP without DONL. Buffer the first small NAL by reference
  // so an isolated NAL still uses the original single-packet format.
  const uint8_t* first = nullptr;
  size_t first_size = 0;
  // Reuse storage across frames, including after a rejected access unit.
  auto& ap = aggregation_buffer_;
  ap.clear();
  auto flush = [&](bool marker) {
    if (!first) return true;
    const bool ok = AppendPacket(packets, timestamp, to_send, marker, false,
                                 nullptr, 0, ap.empty() ? first : ap.data(),
                                 ap.empty() ? first_size : ap.size());
    first = nullptr;
    ap.clear();
    return ok;
  };
  auto append_unit = [&](const uint8_t* data, size_t length) {
    ap.push_back(static_cast<uint8_t>(length >> 8));
    ap.push_back(static_cast<uint8_t>(length));
    ap.insert(ap.end(), data, data + length);
  };
  auto small_nal = [&](const uint8_t* data, size_t length, bool marker) {
    // Aggregate only layer zero. The AP carries the minimum temporal ID.
    const bool layer_zero = !(data[0] & 1) && !(data[1] & 0xf8);
    if (!aggregate_ || !layer_zero) {
      if (!flush(false)) return false;
      return AppendPacket(packets, timestamp, to_send, marker, false, nullptr,
                          0, data, length);
    }
    // Two bytes for the AP header and two for each NAL length.
    const size_t used = ap.empty() ? 4 + first_size : ap.size();
    if (first && used + 2 + length > max_payload_size_ && !flush(false))
      return false;
    if (!first) {
      first = data;
      first_size = length;
    } else {
      if (ap.empty()) {
        ap.reserve(max_payload_size_);
        ap.push_back(48 << 1);
        ap.push_back(first[1]);
        append_unit(first, first_size);
      }
      ap[1] = std::min(ap[1], data[1]);
      append_unit(data, length);
    }
    return !marker || flush(true);
  };
  const uint8_t* end = frame + size;
  const uint8_t* start_code;
  const uint8_t* nal = FindNal(frame, end, &start_code);
  while (nal < end) {
    const uint8_t* next = FindNal(nal, end, &start_code);
    const size_t length = start_code - nal;
    if (length < 3 || (nal[0] & 0x80) || !(nal[1] & 7)) return {};
    const uint8_t type = (nal[0] >> 1) & 63;
    if (type >= 48) return {};
    // An AUD makes the start unambiguous even if the previous frame was lost
    // or the marker packet arrives before the parameter sets.
    if (packets.empty() && !first && type != 35) {
      static constexpr uint8_t aud[] = {35 << 1, 1, 0x50};
      if (!small_nal(aud, sizeof(aud), false)) return {};
    }
    // Some producers place their AUD after the parameter sets. The synthetic
    // leading AUD already delimits that access unit on the wire.
    if (type == 35 && (first || !packets.empty())) {
      if (next == end) return {};
      nal = next;
      continue;
    }
    if (length <= max_payload_size_) {
      if (!small_nal(nal, length, next == end)) return {};
    } else {
      if (!flush(false)) return {};
      for (size_t offset = 2; offset < length;) {
        const size_t bytes =
            std::min<size_t>(length - offset, max_payload_size_ - 3);
        const bool last = offset + bytes == length;
        const uint8_t fu[] = {static_cast<uint8_t>((nal[0] & 0x81) | (49 << 1)),
                              nal[1],
                              static_cast<uint8_t>((offset == 2 ? 0x80 : 0) |
                                                   (last ? 0x40 : 0) | type)};
        if (!AppendPacket(packets, timestamp, to_send, last && next == end,
                          false, fu, sizeof(fu), nal + offset, bytes))
          return {};
        offset += bytes;
      }
    }
    nal = next;
  }
  return packets;
}

std::vector<std::unique_ptr<RtpPacket>> RtpPacketizerH265::BuildPadding(
    uint32_t size, uint32_t timestamp, bool to_send) {
  std::lock_guard<std::mutex> lock(mutex_);
  Packets packets;
  while (size) {
    const uint32_t bytes = std::min(size, max_payload_size_);
    if (!AppendPacket(packets, timestamp, to_send, false, true, nullptr, 0,
                      nullptr, bytes))
      return {};
    size -= bytes;
  }
  return packets;
}

}  // namespace minirtc
