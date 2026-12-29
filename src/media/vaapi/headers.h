/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _HEADERS_H_
#define _HEADERS_H_

#include "device.h"
#include "h26x_bitstream.h"

namespace minirtc::vaapi {

// Packed headers are required by some drivers, including for the NAL type.
// Send raw RBSP bits and let the driver insert emulation prevention bytes.
class Header {
 public:
  explicit Header(unsigned nal, bool hevc = false) {
    Put(1, 32);
    if (hevc)
      Put((nal << 9) | 1, 16);
    else
      Put(nal, 8);
  }
  void Put(unsigned value, int n = 1) {
    for (int i = n - 1; i >= 0; --i) {
      if (!(bits_ & 7)) bytes_.push_back(0);
      bytes_.back() |= ((value >> i) & 1) << (7 - (bits_ & 7));
      ++bits_;
    }
  }
  void Ue(unsigned value) {
    int n = 0;
    for (auto v = value + 1; v > 1; v >>= 1) ++n;
    Put(0, n);
    Put(value + 1, n + 1);
  }
  void Align() {
    Put(1);
    while (bits_ & 7) Put(0);
  }
  void Send(Device& device, VAEncPackedHeaderType type) {
    if (type != VAEncPackedHeaderSlice) Align();
    VAEncPackedHeaderParameterBuffer param{};
    param.type = type;
    param.bit_length = bits_;
    device.Add(VAEncPackedHeaderParameterBufferType, param);
    device.Add(VAEncPackedHeaderDataBufferType, bytes_.data(), bytes_.size());
  }
  // Mesa can rewrite the coded size to the surface alignment while
  // preserving the crop supplied for the smaller, requested coding unit.
  // Adjust only the conformance window and preserve the driver's other fields.
  static bool FixHevcWindow(std::vector<uint8_t>& bytes, int w, int h) {
    size_t pos = 0, prefix = 0;
    while (
        h26x::FindStartCode(bytes.data(), bytes.size(), pos, &pos, &prefix)) {
      pos += prefix;
      if (pos + 2 >= bytes.size()) return false;
      if ((bytes[pos] >> 1) != 33) continue;
      size_t end = bytes.size();
      h26x::FindStartCode(bytes.data(), bytes.size(), pos + 2, &end, &prefix);
      auto raw = h26x::ParseRbsp(bytes.data() + pos + 2, end - pos - 2);
      h26x::BitReader bits(raw.data(), raw.size());
      uint32_t layers, id, chroma, width, height, left = 0, right = 0, top = 0,
                                                  bottom = 0;
      if (!bits.SkipBits(4) || !bits.ReadBits(3, &layers) ||
          !bits.SkipBits(1) || !h26x::SkipHevcProfileTierLevel(bits, layers) ||
          !bits.ReadUnsignedGolomb(&id) || !bits.ReadUnsignedGolomb(&chroma) ||
          chroma != 1 || !bits.ReadUnsignedGolomb(&width) ||
          !bits.ReadUnsignedGolomb(&height) || width < unsigned(w) ||
          height < unsigned(h) || width > 8192 || height > 8192 ||
          ((width | height) & 1))
        return false;
      size_t start = bits.Position();
      bool cropped;
      if (!bits.ReadBit(&cropped) ||
          (cropped && (!bits.ReadUnsignedGolomb(&left) ||
                       !bits.ReadUnsignedGolomb(&right) ||
                       !bits.ReadUnsignedGolomb(&top) ||
                       !bits.ReadUnsignedGolomb(&bottom))))
        return false;
      if (!left && !top && (width - w) / 2 == right &&
          (height - h) / 2 == bottom)
        return true;
      Header fixed(33, true);
      auto bit = [&](size_t i) { return (raw[i / 8] >> (7 - i % 8)) & 1; };
      for (size_t i = 0; i < start; ++i) fixed.Put(bit(i));
      fixed.Put(1);
      fixed.Ue(0);
      fixed.Ue((width - w) / 2);
      fixed.Ue(0);
      fixed.Ue((height - h) / 2);
      size_t last = raw.size() * 8;
      while (last > bits.Position() && !bit(last - 1)) --last;
      for (size_t i = bits.Position(); i < last; ++i) fixed.Put(bit(i));
      std::vector<uint8_t> escaped;
      int zeros = 0;
      for (size_t i = 6; i < fixed.bytes_.size(); ++i) {
        auto value = fixed.bytes_[i];
        if (zeros >= 2 && value <= 3) {
          escaped.push_back(3);
          zeros = 0;
        }
        escaped.push_back(value);
        zeros = value == 0 ? zeros + 1 : 0;
      }
      bytes.erase(bytes.begin() + pos + 2, bytes.begin() + end);
      bytes.insert(bytes.begin() + pos + 2, escaped.begin(), escaped.end());
      return true;
    }
    return false;
  }

 private:
  std::vector<uint8_t> bytes_;
  unsigned bits_ = 0;
};

inline void AvcHeaders(Device& d, const VAEncSequenceParameterBufferH264& seq) {
  bool high = d.profile == VAProfileH264High;
  bool baseline = d.profile == VAProfileH264ConstrainedBaseline;
  Header s(0x67);
  s.Put(high ? 100 : baseline ? 66 : 77, 8);
  s.Put(baseline ? 0xc0 : 0, 8);
  s.Put(seq.level_idc, 8);
  s.Ue(0);
  if (high) {
    s.Ue(1);
    s.Ue(0);
    s.Ue(0);
    s.Put(0, 2);  // 8-bit 4:2:0, flat scaling matrices
  }
  s.Ue(seq.seq_fields.bits.log2_max_frame_num_minus4);
  s.Ue(0);  // POC type
  s.Ue(seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4);
  s.Ue(1);
  s.Put(0);
  s.Ue(seq.picture_width_in_mbs - 1);
  s.Ue(seq.picture_height_in_mbs - 1);
  s.Put(3, 2);  // frame_mbs_only, direct_8x8_inference
  s.Put(seq.frame_cropping_flag);
  if (seq.frame_cropping_flag) {
    s.Ue(0);
    s.Ue(seq.frame_crop_right_offset);
    s.Ue(0);
    s.Ue(seq.frame_crop_bottom_offset);
  }
  s.Put(1);  // VUI
  s.Put(0, 4);
  s.Put(1);  // timing_info_present
  s.Put(1, 32);
  s.Put(seq.time_scale, 32);
  s.Put(0, 4);
  s.Put(1);  // bitstream_restriction
  s.Put(1);
  s.Ue(2);
  s.Ue(1);
  s.Ue(16);
  s.Ue(16);
  s.Ue(0);
  s.Ue(1);
  s.Send(d, VAEncPackedHeaderSequence);

  Header p(0x68);
  p.Ue(0);
  p.Ue(0);
  p.Put(!baseline);
  p.Put(0);
  p.Ue(0);
  p.Ue(0);
  p.Ue(0);  // one slice group and one reference
  p.Put(0, 3);
  p.Ue(0);
  p.Ue(0);
  p.Ue(0);      // QP offsets
  p.Put(4, 3);  // deblocking control
  p.Send(d, VAEncPackedHeaderPicture);
}

inline void AvcSlice(Device& d, int index, int idr_id) {
  Header s(index ? 0x41 : 0x65);
  s.Ue(0);
  s.Ue(index ? 0 : 2);
  s.Ue(0);
  s.Put(index, 16);
  if (!index) s.Ue(idr_id);
  s.Put(index * 2, 16);
  if (index) {
    s.Put(0, 3);  // default refs, no reordering, sliding window
    if (d.profile != VAProfileH264ConstrainedBaseline) s.Ue(0);
  } else
    s.Put(0, 2);
  s.Ue(0);
  s.Ue(0);
  s.Ue(0);
  s.Ue(0);  // QP delta and deblocking
  s.Send(d, VAEncPackedHeaderSlice);
}

inline void HevcHeaders(Device& d,
                        const VAEncSequenceParameterBufferHEVC& seq) {
  auto profile = [&](Header& s) {
    s.Put(1, 8);
    s.Put(0x60000000, 32);  // Main, Main-compatible
    s.Put(9, 4);
    s.Put(0, 32);
    s.Put(0, 12);
    s.Put(seq.general_level_idc, 8);
  };
  auto ordering = [](Header& s) {
    s.Put(0);
    s.Ue(1);
    s.Ue(0);
    s.Ue(0);  // two surfaces, no reordering
  };
  Header v(32, true);
  v.Put(0, 4);
  v.Put(3, 2);
  v.Put(0, 9);
  v.Put(1);
  v.Put(0xffff, 16);
  profile(v);
  ordering(v);
  v.Put(0, 6);
  v.Ue(0);
  v.Put(0, 2);
  v.Send(d, VAEncPackedHeaderSequence);

  Header s(33, true);
  s.Put(1, 8);
  profile(s);
  s.Ue(0);
  s.Ue(1);
  s.Ue(seq.pic_width_in_luma_samples);
  s.Ue(seq.pic_height_in_luma_samples);
  int right = (seq.pic_width_in_luma_samples - d.width) / 2;
  int bottom = (seq.pic_height_in_luma_samples - d.height) / 2;
  s.Put(right || bottom);
  if (right || bottom) {
    s.Ue(0);
    s.Ue(right);
    s.Ue(0);
    s.Ue(bottom);
  }
  s.Ue(0);
  s.Ue(0);
  s.Ue(8);  // 8-bit, 12-bit POC
  ordering(s);
  s.Ue(0);
  s.Ue(seq.log2_diff_max_min_luma_coding_block_size);
  s.Ue(0);
  s.Ue(seq.log2_diff_max_min_transform_block_size);
  s.Ue(seq.max_transform_hierarchy_depth_inter);
  s.Ue(seq.max_transform_hierarchy_depth_intra);
  s.Put(seq.seq_fields.bits.amp_enabled_flag << 2, 4);
  s.Ue(0);      // short term sets carried by the slice
  s.Put(0, 2);
  s.Put(seq.seq_fields.bits.strong_intra_smoothing_enabled_flag);
  s.Put(1);
  s.Put(0, 8);
  s.Put(1);  // VUI timing
  s.Put(1, 32);
  s.Put(seq.vui_time_scale, 32);
  s.Put(0, 4);
  s.Send(d, VAEncPackedHeaderSequence);

  Header p(34, true);
  p.Ue(0);
  p.Ue(0);
  p.Put(0, 7);
  p.Ue(0);
  p.Ue(0);
  p.Ue(0);
  p.Put(d.hevc_cu_qp_delta, 3);
  if (d.hevc_cu_qp_delta) p.Ue(0);  // diff_cu_qp_delta_depth
  p.Ue(0);
  p.Ue(0);
  p.Put(0, 10);  // through lists_modification_present
  p.Ue(0);
  p.Put(0, 2);
  p.Send(d, VAEncPackedHeaderPicture);
}

inline void HevcSlice(Device& d, int index) {
  Header s(index ? 1 : 19, true);
  s.Put(1);
  if (!index) s.Put(0);
  s.Ue(0);
  s.Ue(index ? 1 : 2);
  if (index) {
    s.Put(index, 12);
    s.Put(0);
    s.Ue(1);
    s.Ue(0);
    s.Ue(0);
    s.Put(1);  // use POC - 1
    s.Put(0);
    s.Ue(0);  // default list, five merge candidates
  }
  s.Ue(0);
  s.Align();
  s.Send(d, VAEncPackedHeaderSlice);
}

}  // namespace minirtc::vaapi

#endif
