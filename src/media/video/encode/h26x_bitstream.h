/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-30
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _H26X_BITSTREAM_H_
#define _H26X_BITSTREAM_H_

/*
 * Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 * Adapted from WebRTC's common_video/h264/h264_bitstream_parser,
 * h264_common, sps_parser, and pps_parser at
 * 17c6ed323acc09bd305318b557f9c50aa438a624. The parsing flow and bounds
 * follow WebRTC while the implementation is self-contained and uses the
 * C++17 standard library. See thirdparty/webrtc/LICENSE and
 * thirdparty/webrtc/PATENTS.
 */

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace minirtc::h26x {

class BitReader {
 public:
  BitReader(const uint8_t* data, size_t size)
      : data_(data), size_bits_(size <= std::numeric_limits<size_t>::max() / 8
                                   ? size * 8
                                   : 0),
        ok_(data != nullptr || size == 0) {}

  bool Ok() const { return ok_; }
  size_t Position() const { return bit_offset_; }

  bool ReadBit(bool* value) {
    uint32_t bit = 0;
    if (!ReadBits(1, &bit)) {
      return false;
    }
    *value = bit != 0;
    return true;
  }

  bool ReadBits(size_t count, uint32_t* value) {
    if (!value || count > 32 || !ok_ || count > BitsRemaining()) {
      ok_ = false;
      return false;
    }

    uint32_t result = 0;
    for (size_t i = 0; i < count; ++i) {
      result = static_cast<uint32_t>(
          (result << 1) |
          ((data_[bit_offset_ / 8] >> (7 - bit_offset_ % 8)) & 1));
      ++bit_offset_;
    }
    *value = result;
    return true;
  }

  bool SkipBits(size_t count) {
    if (!ok_ || count > BitsRemaining()) {
      ok_ = false;
      return false;
    }
    bit_offset_ += count;
    return true;
  }

  bool ReadUnsignedGolomb(uint32_t* value) {
    if (!value || !ok_) {
      ok_ = false;
      return false;
    }

    size_t leading_zeros = 0;
    bool bit = false;
    while (true) {
      if (!ReadBit(&bit)) {
        return false;
      }
      if (bit) {
        break;
      }
      ++leading_zeros;
      if (leading_zeros > 31) {
        ok_ = false;
        return false;
      }
    }

    uint32_t suffix = 0;
    if (leading_zeros > 0 && !ReadBits(leading_zeros, &suffix)) {
      return false;
    }
    const uint64_t code_num =
        ((uint64_t{1} << leading_zeros) - 1) + suffix;
    if (code_num > std::numeric_limits<uint32_t>::max()) {
      ok_ = false;
      return false;
    }
    *value = static_cast<uint32_t>(code_num);
    return true;
  }

  bool ReadSignedGolomb(int32_t* value) {
    uint32_t code_num = 0;
    if (!value || !ReadUnsignedGolomb(&code_num)) {
      return false;
    }

    const int64_t magnitude = (static_cast<int64_t>(code_num) + 1) / 2;
    const int64_t signed_value = code_num & 1 ? magnitude : -magnitude;
    if (signed_value < std::numeric_limits<int32_t>::min() ||
        signed_value > std::numeric_limits<int32_t>::max()) {
      ok_ = false;
      return false;
    }
    *value = static_cast<int32_t>(signed_value);
    return true;
  }

 private:
  size_t BitsRemaining() const {
    return bit_offset_ <= size_bits_ ? size_bits_ - bit_offset_ : 0;
  }

  const uint8_t* data_ = nullptr;
  size_t size_bits_ = 0;
  size_t bit_offset_ = 0;
  bool ok_ = true;
};

inline bool SkipHevcProfileTierLevel(BitReader& bits, unsigned sub_layers) {
  // H.265 7.3.3. Each profile occupies 88 bits including constraint flags.
  if (sub_layers > 6 || !bits.SkipBits(88 + 8)) return false;
  uint32_t flags[6]{};
  for (unsigned i = 0; i < sub_layers; ++i)
    if (!bits.ReadBits(2, &flags[i])) return false;
  if (sub_layers && !bits.SkipBits((8 - sub_layers) * 2)) return false;
  for (unsigned i = 0; i < sub_layers; ++i) {
    if ((flags[i] & 2) && !bits.SkipBits(88)) return false;
    if ((flags[i] & 1) && !bits.SkipBits(8)) return false;
  }
  return true;
}

inline bool FindStartCode(const uint8_t* data, size_t size, size_t from,
                   size_t* offset, size_t* length) {
  if (!data || !offset || !length || from >= size) {
    return false;
  }
  for (size_t i = from; i + 2 < size; ++i) {
    if (data[i] != 0 || data[i + 1] != 0) {
      continue;
    }
    if (i + 3 < size && data[i + 2] == 0 && data[i + 3] == 1) {
      *offset = i;
      *length = 4;
      return true;
    }
    if (data[i + 2] == 1) {
      *offset = i;
      *length = 3;
      return true;
    }
  }
  return false;
}

inline std::vector<uint8_t> ParseRbsp(const uint8_t* data, size_t size) {
  std::vector<uint8_t> rbsp;
  rbsp.reserve(size);
  for (size_t i = 0; i < size;) {
    if (size - i >= 3 && data[i] == 0 && data[i + 1] == 0 &&
        data[i + 2] == 3) {
      rbsp.push_back(data[i++]);
      rbsp.push_back(data[i++]);
      ++i;
    } else {
      rbsp.push_back(data[i++]);
    }
  }
  return rbsp;
}

}  // namespace minirtc::h26x

#endif
