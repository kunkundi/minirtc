#include <cstring>

#include "syntax.h"

namespace minirtc::vaapi {

RefSet HevcParser::ReadSet(Bits& b, bool slice) {
  RefSet result;
  if (!sets_.empty() && b.Read()) {
    unsigned back = slice ? b.Ue(sets_.size() - 1) : 0;
    const auto& base = sets_[sets_.size() - 1 - back];
    int sign = b.Read() ? -1 : 1;
    int shift = sign * int(1 + b.Ue(32767));
    for (size_t i = 0; i <= base.delta.size(); ++i) {
      bool used = b.Read();
      if (!used && !b.Read()) continue;
      int delta = shift + (i < base.delta.size() ? base.delta[i] : 0);
      Require(delta < 0 && result.delta.size() < 15);
      auto pos = std::lower_bound(result.delta.begin(), result.delta.end(),
                                  delta, std::greater<int>());
      result.used.insert(result.used.begin() + (pos - result.delta.begin()),
                         used);
      result.delta.insert(pos, delta);
    }
  } else {
    unsigned count = b.Ue(15);
    Require(!b.Ue());  // no forward references
    int delta = 0;
    for (unsigned i = 0; i < count; i++) {
      delta -= 1 + int(b.Ue(32767));
      result.delta.push_back(delta);
      result.used.push_back(b.Read());
    }
  }
  return result;
}

void HevcParser::Sps(Bits& b) {
  pic_ = {};
  pps_ = -1;
  b.Read(4);
  unsigned layers = b.Read(3);
  b.Read();
  Require(h26x::SkipHevcProfileTierLevel(b.bits, layers));
  sps_ = b.Ue(15);
  auto& p = pic_.pic_fields.bits;
  auto& s = pic_.slice_parsing_fields.bits;
  Require(b.Ue() == 1);
  p.chroma_format_idc = 1;
  p.NoPicReorderingFlag = p.NoBiPredFlag = 1;
  pic_.pic_width_in_luma_samples = b.Ue(8192);
  pic_.pic_height_in_luma_samples = b.Ue(8192);
  unsigned right = 0, bottom = 0;
  if (b.Read()) {
    Require(!b.Ue());
    right = b.Ue();
    Require(!b.Ue());
    bottom = b.Ue();
  }
  output_.Dimensions(pic_.pic_width_in_luma_samples,
                     pic_.pic_height_in_luma_samples, right, bottom);
  Require(!b.Ue() && !b.Ue());
  pic_.log2_max_pic_order_cnt_lsb_minus4 = b.Ue(12);
  for (unsigned i = b.Read() ? 0 : layers; i <= layers; ++i) {
    pic_.sps_max_dec_pic_buffering_minus1 = b.Ue(15);
    b.Ue(15);
    b.Ue();
  }
  pic_.log2_min_luma_coding_block_size_minus3 = b.Ue(3);
  pic_.log2_diff_max_min_luma_coding_block_size =
      b.Ue(3 - pic_.log2_min_luma_coding_block_size_minus3);
  pic_.log2_min_transform_block_size_minus2 = b.Ue(3);
  pic_.log2_diff_max_min_transform_block_size =
      b.Ue(3 - pic_.log2_min_transform_block_size_minus2);
  pic_.max_transform_hierarchy_depth_inter = b.Ue(4);
  pic_.max_transform_hierarchy_depth_intra = b.Ue(4);
  Require(!b.Read());  // scaling lists
  p.amp_enabled_flag = b.Read();
  s.sample_adaptive_offset_enabled_flag = b.Read();
  Require(!b.Read());  // PCM
  pic_.num_short_term_ref_pic_sets = b.Ue(64);
  sets_.clear();
  for (int i = 0; i < pic_.num_short_term_ref_pic_sets; ++i)
    sets_.push_back(ReadSet(b, false));
  s.long_term_ref_pics_present_flag = b.Read();
  if (s.long_term_ref_pics_present_flag) Require(!b.Ue());
  s.sps_temporal_mvp_enabled_flag = b.Read();
  p.strong_intra_smoothing_enabled_flag = b.Read();
  output_.color = {};
  if (b.Read()) {
    if (b.Read() && b.Read(8) == 255) b.Read(32);
    if (b.Read()) b.Read();
    if (b.Read()) {
      b.Read(3);
      output_.color.full_range = b.Read();
      if (b.Read()) {
        b.Read(16);
        output_.color.bt709 = b.Read(8) == 1;
      }
    }
  }
}

void HevcParser::Pps(Bits& b) {
  pps_ = b.Ue(63);
  Require(int(b.Ue(15)) == sps_);
  auto& p = pic_.pic_fields.bits;
  auto& s = pic_.slice_parsing_fields.bits;
  s.dependent_slice_segments_enabled_flag = b.Read();
  s.output_flag_present_flag = b.Read();
  pic_.num_extra_slice_header_bits = b.Read(3);
  p.sign_data_hiding_enabled_flag = b.Read();
  s.cabac_init_present_flag = b.Read();
  pic_.num_ref_idx_l0_default_active_minus1 = b.Ue(14);
  pic_.num_ref_idx_l1_default_active_minus1 = b.Ue(14);
  pic_.init_qp_minus26 = b.Se(-26, 25);
  p.constrained_intra_pred_flag = b.Read();
  p.transform_skip_enabled_flag = b.Read();
  p.cu_qp_delta_enabled_flag = b.Read();
  pic_.diff_cu_qp_delta_depth = p.cu_qp_delta_enabled_flag ? b.Ue(3) : 0;
  pic_.pps_cb_qp_offset = b.Se(-12, 12);
  pic_.pps_cr_qp_offset = b.Se(-12, 12);
  s.pps_slice_chroma_qp_offsets_present_flag = b.Read();
  p.weighted_pred_flag = b.Read();
  p.weighted_bipred_flag = b.Read();
  p.transquant_bypass_enabled_flag = b.Read();
  Require(!b.Read(2));  // tiles and wavefront parallel processing
  p.pps_loop_filter_across_slices_enabled_flag = b.Read();
  s.deblocking_filter_override_enabled_flag = 0;
  s.pps_disable_deblocking_filter_flag = 0;
  pic_.pps_beta_offset_div2 = pic_.pps_tc_offset_div2 = 0;
  if (b.Read()) {
    s.deblocking_filter_override_enabled_flag = b.Read();
    s.pps_disable_deblocking_filter_flag = b.Read();
    if (!s.pps_disable_deblocking_filter_flag) {
      pic_.pps_beta_offset_div2 = b.Se(-6, 6);
      pic_.pps_tc_offset_div2 = b.Se(-6, 6);
    }
  }
  Require(!b.Read());
  s.lists_modification_present_flag = b.Read();
  pic_.log2_parallel_merge_level_minus2 = b.Ue(4);
  s.slice_segment_header_extension_present_flag = b.Read();
}

VASliceParameterBufferHEVC HevcParser::Slice(const Nal& n, bool first) {
  Bits b(n.data + 2, n.size - 2);
  VASliceParameterBufferHEVC slice{};
  slice.slice_data_size = n.size;
  auto& p = pic_.pic_fields.bits;
  auto& s = pic_.slice_parsing_fields.bits;
  auto& flags = slice.LongSliceFlags.fields;
  Require(b.Read() == first);
  const bool idr = n.type == 19 || n.type == 20;
  const bool rap = n.type >= 16 && n.type <= 21;
  if (rap) b.Read();
  Require(int(b.Ue(63)) == pps_);
  if (!first) {
    if (s.dependent_slice_segments_enabled_flag) Require(!b.Read());
    const int ctu = 8 << (pic_.log2_min_luma_coding_block_size_minus3 +
                          pic_.log2_diff_max_min_luma_coding_block_size);
    unsigned count = ((pic_.pic_width_in_luma_samples + ctu - 1) / ctu) *
                     ((pic_.pic_height_in_luma_samples + ctu - 1) / ctu);
    slice.slice_segment_address = b.Read(Log2Ceil(count));
    Require(slice.slice_segment_address > 0 &&
            slice.slice_segment_address < count);
  }
  b.Read(pic_.num_extra_slice_header_bits);
  flags.slice_type = b.Ue(2);
  bool pred = flags.slice_type == 1;
  Require((pred || flags.slice_type == 2) && (!rap || !pred));
  if (s.output_flag_present_flag) Require(b.Read());
  int poc = 0;
  RefSet set;
  pic_.st_rps_bits = 0;
  if (!idr) {
    int bits = pic_.log2_max_pic_order_cnt_lsb_minus4 + 4;
    poc = ExtendPoc(poc_, b.Read(bits), bits);
    if (!b.Read()) {
      size_t start = b.Position();
      set = ReadSet(b, true);
      pic_.st_rps_bits = b.Position() - start;
    } else {
      unsigned idx = b.Read(Log2Ceil(sets_.size()));
      Require(idx < sets_.size());
      set = sets_[idx];
    }
    if (s.long_term_ref_pics_present_flag) Require(!b.Ue());
    if (s.sps_temporal_mvp_enabled_flag)
      flags.slice_temporal_mvp_enabled_flag = b.Read();
  }
  if (first) {
    s.RapPicFlag = rap;
    s.IdrPicFlag = idr;
    s.IntraPicFlag = !pred;
    pic_.CurrPic.pic_order_cnt = poc;
    VAPictureHEVC invalid{};
    invalid.picture_id = VA_INVALID_SURFACE;
    invalid.flags = VA_PICTURE_HEVC_INVALID;
    std::fill_n(pic_.ReferenceFrames, 15, invalid);
    unsigned idx = 0;
    for (size_t i = 0; i < set.delta.size(); ++i) {
      if (!set.used[i]) continue;
      auto it = std::find_if(refs_.begin(), refs_.end(), [&](auto& ref) {
        return ref.pic_order_cnt == poc + set.delta[i];
      });
      Require(it != refs_.end());
      pic_.ReferenceFrames[idx] = *it;
      pic_.ReferenceFrames[idx++].flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
    }
  } else
    Require(pic_.CurrPic.pic_order_cnt == poc);
  if (s.sample_adaptive_offset_enabled_flag) {
    flags.slice_sao_luma_flag = b.Read();
    flags.slice_sao_chroma_flag = b.Read();
  }
  memset(slice.RefPicList, 0xff, sizeof(slice.RefPicList));
  slice.collocated_ref_idx = 0xff;
  if (pred) {
    unsigned active =
        b.Read() ? b.Ue(14) : pic_.num_ref_idx_l0_default_active_minus1;
    slice.num_ref_idx_l0_active_minus1 = active;
    unsigned count = std::count(set.used.begin(), set.used.end(), true);
    Require(count > 0);
    bool modify = s.lists_modification_present_flag && count > 1 && b.Read();
    for (unsigned i = 0; i <= active; ++i) {
      unsigned idx = modify ? b.Read(Log2Ceil(count)) : i % count;
      Require(idx < count &&
              pic_.ReferenceFrames[idx].picture_id != VA_INVALID_SURFACE);
      slice.RefPicList[0][i] = idx;
    }
    if (s.cabac_init_present_flag) flags.cabac_init_flag = b.Read();
    if (flags.slice_temporal_mvp_enabled_flag) {
      flags.collocated_from_l0_flag = 1;
      slice.collocated_ref_idx = active ? b.Ue(active) : 0;
    }
    Require(!p.weighted_pred_flag);
    slice.five_minus_max_num_merge_cand = b.Ue(4);
  }
  slice.slice_qp_delta = b.Se(-51, 51);
  if (s.pps_slice_chroma_qp_offsets_present_flag) {
    slice.slice_cb_qp_offset = b.Se(-12, 12);
    slice.slice_cr_qp_offset = b.Se(-12, 12);
  }
  flags.slice_deblocking_filter_disabled_flag =
      s.pps_disable_deblocking_filter_flag;
  slice.slice_beta_offset_div2 = pic_.pps_beta_offset_div2;
  slice.slice_tc_offset_div2 = pic_.pps_tc_offset_div2;
  if (s.deblocking_filter_override_enabled_flag && b.Read()) {
    flags.slice_deblocking_filter_disabled_flag = b.Read();
    if (!flags.slice_deblocking_filter_disabled_flag) {
      slice.slice_beta_offset_div2 = b.Se(-6, 6);
      slice.slice_tc_offset_div2 = b.Se(-6, 6);
    }
  }
  if (p.pps_loop_filter_across_slices_enabled_flag &&
      (flags.slice_sao_luma_flag || flags.slice_sao_chroma_flag ||
       !flags.slice_deblocking_filter_disabled_flag))
    flags.slice_loop_filter_across_slices_enabled_flag = b.Read();
  if (s.slice_segment_header_extension_present_flag)
    Require(b.bits.SkipBits(b.Ue(256) * 8));
  Require(b.Read());
  while (b.Position() % 8) Require(!b.Read());
  slice.slice_data_byte_offset = 2 + b.Position() / 8;
  unsigned end = slice.slice_data_byte_offset;
  for (unsigned i = 2; i + 2 < end && i + 2 < n.size; ++i) {
    if (!n.data[i] && !n.data[i + 1] && n.data[i + 2] == 3) {
      ++end;
      ++slice.slice_data_num_emu_prevn_bytes;
      i += 2;
    }
  }
  Require(end < n.size);
  return slice;
}

Picture HevcParser::Decode(Device& d, const std::vector<Nal>& nals) {
  bool first = true;
  auto last = std::find_if(nals.rbegin(), nals.rend(),
                           [](auto n) { return n.type < 32; });
  for (auto& n : nals) {
    if (n.type == 33 || n.type == 34) {
      Require(first && n.size <= 8192);
      Bits b(n.data + 2, n.size - 2);
      if (n.type == 33)
        Sps(b);
      else
        Pps(b);
      continue;
    }
    if (n.type >= 32) continue;
    Require(pps_ >= 0);
    bool rap = n.type >= 16 && n.type <= 21;
    if (first && rap) {
      refs_.clear();
      poc_ = 0;
    }
    auto slice = Slice(n, first);
    if (first) {
      int w = pic_.pic_width_in_luma_samples,
          h = pic_.pic_height_in_luma_samples;
      unsigned count = std::max(2, 1 + pic_.sps_max_dec_pic_buffering_minus1);
      if (!rap)
        Require(!refs_.empty() && w == d.width && h == d.height &&
                d.surfaces.size() == count);
      Require(d.Configure(w, h, count));
      output_.surface = pic_.CurrPic.picture_id = FreeSurface(d, refs_);
      d.Add(VAPictureParameterBufferType, pic_);
      first = false;
    }
    slice.LongSliceFlags.fields.LastSliceOfPic = &n == &*last;
    d.Add(VASliceParameterBufferType, slice);
    d.Add(VASliceDataBufferType, n.data, n.size);
  }
  if (first) return {};
  Require(d.Submit(output_.surface));
  poc_ = pic_.CurrPic.pic_order_cnt;
  refs_.insert(refs_.begin(), pic_.CurrPic);
  while (refs_.size() >= d.surfaces.size()) refs_.pop_back();
  return output_;
}

}  // namespace minirtc::vaapi
