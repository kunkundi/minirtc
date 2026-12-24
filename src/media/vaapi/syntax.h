/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SYNTAX_H_
#define _SYNTAX_H_

#include <algorithm>
#include <cstdint>
#include <vector>

#include "device.h"
#include "h26x_bitstream.h"
#include "sdr_color.h"

namespace minirtc::vaapi {

struct InvalidStream {};
inline void Require(bool ok) {
  if (!ok) throw InvalidStream{};
}

// Checked RBSP reader. Cap the amount copied from a slice, whose compressed
// data is submitted to VA unmodified. Large unsupported headers fail closed.
class Bits {
 public:
  Bits(const uint8_t* data, size_t size)
      : data_(h26x::ParseRbsp(data, std::min<size_t>(size, 8192))),
        bits(data_.data(), data_.size()) {}
  unsigned Read(int n = 1) {
    uint32_t v;
    Require(bits.ReadBits(n, &v));
    return v;
  }
  unsigned Ue(unsigned max = 65535) {
    uint32_t v;
    Require(bits.ReadUnsignedGolomb(&v) && v <= max);
    return v;
  }
  int Se(int min = -128, int max = 127) {
    int32_t v;
    Require(bits.ReadSignedGolomb(&v) && v >= min && v <= max);
    return v;
  }
  size_t Position() const { return bits.Position(); }
  bool More() const {
    size_t i = Position();
    if (i / 8 >= data_.size()) return false;
    if ((data_[i / 8] & (255 >> (i % 8))) != (128 >> (i % 8))) return true;
    return std::any_of(data_.begin() + i / 8 + 1, data_.end(),
                       [](auto b) { return b != 0; });
  }

 private:
  std::vector<uint8_t> data_;

 public:
  h26x::BitReader bits;
};

inline unsigned Log2Ceil(unsigned v) {
  unsigned n = 0;
  while ((1u << n) < v) ++n;
  return n;
}

struct Nal {
  const uint8_t* data;
  unsigned size;
  unsigned type;
};

struct Picture {
  int width = 0, height = 0;
  SdrColor color;
  VASurfaceID surface = VA_INVALID_SURFACE;
  void Dimensions(int coded_w, int coded_h, unsigned right, unsigned bottom) {
    Require(coded_w > 0 && coded_h > 0 && !((coded_w | coded_h) & 1) &&
            coded_w <= 8192 && coded_h <= 8192 &&
            int64_t(coded_w) * coded_h <= 4096 * 2304 &&
            right < unsigned(coded_w / 2) && bottom < unsigned(coded_h / 2));
    width = coded_w - 2 * right;
    height = coded_h - 2 * bottom;
  }
};

template <class T>
VASurfaceID FreeSurface(const Device& d, const std::vector<T>& refs) {
  for (auto id : d.surfaces)
    if (std::none_of(refs.begin(), refs.end(),
                     [&](auto& r) { return id == r.picture_id; }))
      return id;
  throw InvalidStream{};
}

inline int ExtendPoc(int prev, int low, int bits) {
  const int range = 1 << bits;
  int delta = low - (prev & (range - 1));
  if (delta <= -range / 2)
    delta += range;
  else if (delta > range / 2)
    delta -= range;
  // Leave headroom for POC deltas before adding to a long-running counter.
  Require(prev > -1000000000 && prev < 1000000000);
  return prev + delta;
}

class AvcParser {
 public:
  Picture Decode(Device& d, const std::vector<Nal>& nals);

 private:
  void Sps(Bits& b);
  void Pps(Bits& b);
  VASliceParameterBufferH264 Slice(const Nal& n, bool first);
  VAPictureParameterBufferH264 pic_{};
  Picture output_;
  std::vector<VAPictureH264> refs_;
  int sps_ = -1, pps_ = -1;
  int poc_ = 0, default_refs_ = 0;
};

struct RefSet {
  std::vector<int> delta;
  std::vector<bool> used;
};

class HevcParser {
 public:
  Picture Decode(Device& d, const std::vector<Nal>& nals);

 private:
  void Sps(Bits& b);
  void Pps(Bits& b);
  RefSet ReadSet(Bits& b, bool slice);
  VASliceParameterBufferHEVC Slice(const Nal& n, bool first);
  VAPictureParameterBufferHEVC pic_{};
  Picture output_;
  int sps_ = -1, pps_ = -1, poc_ = 0;
  std::vector<RefSet> sets_;
  std::vector<VAPictureHEVC> refs_;
};

}  // namespace minirtc::vaapi

#endif
