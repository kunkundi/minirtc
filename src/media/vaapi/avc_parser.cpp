#include <cstring>

#include "syntax.h"

namespace minirtc::vaapi {

// MiniRTC sends progressive, 8-bit 4:2:0, low-delay I/P access units. Reject
// unsupported syntax before submitting any picture to the driver.
void AvcParser::Sps(Bits& b) {
  pic_ = {};
  const auto profile = b.Read(8);
  b.Read(8);
  auto level = b.Read(8);
  sps_ = b.Ue(31);
  pps_ = -1;
  Require(profile == 66 || profile == 77 || profile == 100);
  if (profile == 100) {
    Require(b.Ue() == 1 && !b.Ue() && !b.Ue() && !b.Read(2));
  }
  auto& s = pic_.seq_fields.bits;
  s.chroma_format_idc = 1;
  s.MinLumaBiPredSize8x8 = level >= 31;
  s.log2_max_frame_num_minus4 = b.Ue(12);
  s.pic_order_cnt_type = b.Ue(2);
  if (!s.pic_order_cnt_type) s.log2_max_pic_order_cnt_lsb_minus4 = b.Ue(12);
  Require(s.pic_order_cnt_type != 1);
  pic_.num_ref_frames = b.Ue(16);
  s.gaps_in_frame_num_value_allowed_flag = b.Read();
  pic_.picture_width_in_mbs_minus1 = b.Ue(511);
  pic_.picture_height_in_mbs_minus1 = b.Ue(511);
  s.frame_mbs_only_flag = b.Read();
  Require(s.frame_mbs_only_flag);
  s.direct_8x8_inference_flag = b.Read();
  unsigned right = 0, bottom = 0;
  if (b.Read()) {
    Require(!b.Ue());
    right = b.Ue();
    Require(!b.Ue());
    bottom = b.Ue();
  }
  output_.Dimensions((pic_.picture_width_in_mbs_minus1 + 1) * 16,
                     (pic_.picture_height_in_mbs_minus1 + 1) * 16, right,
                     bottom);
}

void AvcParser::Pps(Bits& b) {
  pps_ = b.Ue(255);
  Require(int(b.Ue(31)) == sps_);
  auto& p = pic_.pic_fields.bits;
  pic_.pic_fields.value = 0;
  p.entropy_coding_mode_flag = b.Read();
  p.pic_order_present_flag = b.Read();
  Require(!b.Ue());  // no slice groups
  default_refs_ = 1 + b.Ue(15);
  b.Ue(15);
  p.weighted_pred_flag = b.Read();
  p.weighted_bipred_idc = b.Read(2);
  pic_.pic_init_qp_minus26 = b.Se(-26, 25);
  pic_.pic_init_qs_minus26 = b.Se(-26, 25);
  pic_.chroma_qp_index_offset = b.Se(-12, 12);
  pic_.second_chroma_qp_index_offset = pic_.chroma_qp_index_offset;
  p.deblocking_filter_control_present_flag = b.Read();
  p.constrained_intra_pred_flag = b.Read();
  p.redundant_pic_cnt_present_flag = b.Read();
  if (b.More()) {
    p.transform_8x8_mode_flag = b.Read();
    Require(!b.Read());  // custom scaling lists
    pic_.second_chroma_qp_index_offset = b.Se(-12, 12);
  }
}

VASliceParameterBufferH264 AvcParser::Slice(const Nal& n, bool first) {
  Bits b(n.data + 1, n.size - 1);
  VASliceParameterBufferH264 slice{};
  slice.slice_data_size = n.size;
  slice.first_mb_in_slice = b.Ue();
  Require((slice.first_mb_in_slice == 0) == first &&
          slice.first_mb_in_slice <
              (pic_.picture_width_in_mbs_minus1 + 1) *
                  (pic_.picture_height_in_mbs_minus1 + 1));
  slice.slice_type = b.Ue(9) % 5;
  const bool pred = slice.slice_type == 0;
  Require((pred || slice.slice_type == 2) && int(b.Ue(255)) == pps_);
  const auto& s = pic_.seq_fields.bits;
  auto& p = pic_.pic_fields.bits;
  const int frame_bits = 4 + s.log2_max_frame_num_minus4;
  const int num = b.Read(frame_bits);
  const bool idr = n.type == 5;
  if (idr) {
    Require(!pred);
    b.Ue();
  }
  int poc = 2 * num;
  if (!s.pic_order_cnt_type) {
    const int bits = 4 + s.log2_max_pic_order_cnt_lsb_minus4;
    const int low = b.Read(bits);
    poc = idr ? low : ExtendPoc(poc_, low, bits);
    if (p.pic_order_present_flag) Require(!b.Se());
  }
  if (first) {
    pic_.frame_num = pic_.CurrPic.frame_idx = num;
    pic_.CurrPic.TopFieldOrderCnt = pic_.CurrPic.BottomFieldOrderCnt = poc;
    p.reference_pic_flag = (n.data[0] & 0x60) != 0;
    pic_.CurrPic.flags =
        p.reference_pic_flag ? VA_PICTURE_H264_SHORT_TERM_REFERENCE : 0;
  } else
    Require(num == pic_.frame_num && poc == pic_.CurrPic.TopFieldOrderCnt);
  if (p.redundant_pic_cnt_present_flag) Require(!b.Ue());
  VAPictureH264 invalid{};
  invalid.picture_id = VA_INVALID_SURFACE;
  invalid.flags = VA_PICTURE_H264_INVALID;
  std::fill_n(slice.RefPicList0, 32, invalid);
  std::fill_n(slice.RefPicList1, 32, invalid);
  if (pred) {
    const int count = b.Read() ? 1 + int(b.Ue(15)) : default_refs_;
    slice.num_ref_idx_l0_active_minus1 = count - 1;
    auto list = refs_;
    if (b.Read()) {
      Require(count <= int(list.size()));
      int pos = 0, number = num;
      for (;;) {
        auto op = b.Ue(3);
        if (op == 3) break;
        Require(op < 2 && pos < count && pos < int(list.size()));
        int diff = 1 + b.Ue((1 << frame_bits) - 1);
        number = (number + (op ? diff : -diff)) & ((1 << frame_bits) - 1);
        auto it = std::find_if(refs_.begin(), refs_.end(), [&](auto& ref) {
          return int(ref.frame_idx) == number;
        });
        Require(it != refs_.end());
        list.erase(std::remove_if(
                       list.begin() + pos, list.end(),
                       [&](auto& ref) { return int(ref.frame_idx) == number; }),
                   list.end());
        list.insert(list.begin() + pos++, *it);
      }
    }
    Require(int(list.size()) >= count);
    std::copy_n(list.begin(), count, slice.RefPicList0);
    if (p.weighted_pred_flag) {
      slice.luma_log2_weight_denom = b.Ue(7);
      slice.chroma_log2_weight_denom = b.Ue(7);
      for (int i = 0; i < count; ++i) {
        slice.luma_weight_l0[i] = 1 << slice.luma_log2_weight_denom;
        if (b.Read()) {
          slice.luma_weight_l0_flag = 1;
          slice.luma_weight_l0[i] = b.Se();
          slice.luma_offset_l0[i] = b.Se();
        }
        bool chroma = b.Read();
        if (chroma) slice.chroma_weight_l0_flag = 1;
        for (int j = 0; j < 2; ++j) {
          slice.chroma_weight_l0[i][j] =
              chroma ? b.Se() : 1 << slice.chroma_log2_weight_denom;
          if (chroma) slice.chroma_offset_l0[i][j] = b.Se();
        }
      }
    }
  }
  if (p.reference_pic_flag) {
    if (idr)
      Require(!b.Read(2));
    else
      Require(!b.Read());  // sliding window, no long-term MMCO
  }
  if (p.entropy_coding_mode_flag && pred) slice.cabac_init_idc = b.Ue(2);
  slice.slice_qp_delta = b.Se(-51, 51);
  if (p.deblocking_filter_control_present_flag) {
    slice.disable_deblocking_filter_idc = b.Ue(2);
    if (slice.disable_deblocking_filter_idc != 1) {
      slice.slice_alpha_c0_offset_div2 = b.Se(-6, 6);
      slice.slice_beta_offset_div2 = b.Se(-6, 6);
    }
  }
  Require(b.Position() < 65528 && b.Position() < (n.size - 1) * 8ull);
  slice.slice_data_bit_offset = 8 + b.Position();
  return slice;
}

Picture AvcParser::Decode(Device& d, const std::vector<Nal>& nals) {
  bool first = true;
  for (const auto& n : nals) {
    if (n.type == 7 || n.type == 8) {
      Require(first && n.size <= 8192);
      Bits b(n.data + 1, n.size - 1);
      if (n.type == 7)
        Sps(b);
      else
        Pps(b);
      continue;
    }
    if (n.type != 1 && n.type != 5) continue;
    Require(pps_ >= 0);
    auto slice = Slice(n, first);
    if (first) {
      if (n.type == 5)
        refs_.clear();
      else
        Require(!refs_.empty());
      int w = 16 * (pic_.picture_width_in_mbs_minus1 + 1),
          h = 16 * (pic_.picture_height_in_mbs_minus1 + 1);
      unsigned count = std::max<int>(pic_.num_ref_frames, 1) + 1;
      if (n.type != 5)
        Require(w == d.width && h == d.height && d.surfaces.size() == count);
      Require(d.Configure(w, h, count));
      output_.surface = pic_.CurrPic.picture_id = FreeSurface(d, refs_);
      VAPictureH264 invalid{};
      invalid.picture_id = VA_INVALID_SURFACE;
      invalid.flags = VA_PICTURE_H264_INVALID;
      std::fill_n(pic_.ReferenceFrames, 16, invalid);
      std::copy(refs_.begin(), refs_.end(), pic_.ReferenceFrames);
      d.Add(VAPictureParameterBufferType, pic_);
      VAIQMatrixBufferH264 matrix{};
      memset(matrix.ScalingList4x4, 16, sizeof(matrix.ScalingList4x4));
      memset(matrix.ScalingList8x8, 16, sizeof(matrix.ScalingList8x8));
      d.Add(VAIQMatrixBufferType, matrix);
      first = false;
    }
    d.Add(VASliceParameterBufferType, slice);
    d.Add(VASliceDataBufferType, n.data, n.size);
  }
  if (first) return {};
  Require(d.Submit(output_.surface));
  if (pic_.pic_fields.bits.reference_pic_flag) {
    poc_ = pic_.CurrPic.TopFieldOrderCnt;
    refs_.insert(refs_.begin(), pic_.CurrPic);
    if (refs_.size() > pic_.num_ref_frames) refs_.pop_back();
  }
  return output_;
}

}  // namespace minirtc::vaapi
