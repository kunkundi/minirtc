#include "h265_decoder_config.h"

#include <algorithm>

#include "h26x_bitstream.h"

namespace minirtc {
namespace {

bool SkipProfileTierLevel(h26x::BitReader& bits, unsigned sub_layers) {
  // H.265 7.3.3. Each profile occupies 88 bits including constraint flags.
  if (!bits.SkipBits(88 + 8)) return false;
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

bool ReadResolution(const uint8_t* data, size_t size, int& width, int& height) {
  const auto rbsp = h26x::ParseRbsp(data, size);
  h26x::BitReader bits(rbsp.data(), rbsp.size());
  uint32_t sub_layers, sps_id, chroma, w, h;
  bool cropped;
  if (!bits.SkipBits(4) || !bits.ReadBits(3, &sub_layers) || sub_layers > 6 ||
      !bits.SkipBits(1) || !SkipProfileTierLevel(bits, sub_layers) ||
      !bits.ReadUnsignedGolomb(&sps_id) || sps_id > 15 ||
      !bits.ReadUnsignedGolomb(&chroma) || chroma != 1 ||
      !bits.ReadUnsignedGolomb(&w) || !bits.ReadUnsignedGolomb(&h) ||
      !w || !h || w > 8192 || h > 8192 || !bits.ReadBit(&cropped))
    return false;

  uint32_t left = 0, right = 0, top = 0, bottom = 0, luma_depth, chroma_depth;
  if (cropped && (!bits.ReadUnsignedGolomb(&left) || !bits.ReadUnsignedGolomb(&right) ||
                  !bits.ReadUnsignedGolomb(&top) || !bits.ReadUnsignedGolomb(&bottom)))
    return false;
  if (!bits.ReadUnsignedGolomb(&luma_depth) || luma_depth != 0 ||
      !bits.ReadUnsignedGolomb(&chroma_depth) || chroma_depth != 0)
    return false;
  // The conformance window uses two luma samples per unit for 4:2:0.
  const uint64_t crop_x = 2 * (uint64_t(left) + right);
  const uint64_t crop_y = 2 * (uint64_t(top) + bottom);
  if (crop_x >= w || crop_y >= h || (w & 1) || (h & 1)) return false;
  width = static_cast<int>(w - crop_x);
  height = static_cast<int>(h - crop_y);
  return true;
}

}  // namespace

H265DecoderConfig::Action H265DecoderConfig::ReadAccessUnit(
    const uint8_t* data, size_t size, bool decoder_running) {
  random_access = false;
  size_t start = 0, prefix = 0;
  if (!h26x::FindStartCode(data, size, 0, &start, &prefix)) return Action::RequestKeyFrame;
  while (start < size) {
    const size_t nal = start + prefix;
    if (size - nal < 3 || (data[nal] & 0x81) || (data[nal + 1] >> 3) ||
        !(data[nal + 1] & 7)) return Action::RequestKeyFrame;
    const unsigned type = data[nal] >> 1;
    if (type <= 31) {
      picture_offset = start;
      random_access = type >= 16 && type <= 21;
      if (decoder_running && !changed_) return Action::Submit;
      if (!random_access || std::any_of(parameter_sets_.begin(), parameter_sets_.end(),
                                        [](const auto& set) { return set.empty(); }))
        return Action::RequestKeyFrame;
      changed_ = false;
      return Action::Configure;
    }
    size_t next = size;
    h26x::FindStartCode(data, size, nal + 2, &next, &prefix);
    if (type >= 32 && type <= 34) {
      if (next - nal < 3 || next - nal > 65535) return Action::RequestKeyFrame;
      auto& set = parameter_sets_[type - 32];
      if (!std::equal(data + nal, data + next, set.begin(), set.end())) {
        if (type == 33 && !ReadResolution(data + nal + 2, next - nal - 2, width, height)) {
          set.clear();
          changed_ = true;
          return Action::RequestKeyFrame;
        }
        set.assign(data + nal, data + next);
        changed_ = true;
      }
    }
    start = next;
  }
  return Action::NoPicture;
}

std::vector<uint8_t> H265DecoderConfig::CodecData() const {
  std::vector<uint8_t> data;
  for (const auto& set : parameter_sets_) {
    data.insert(data.end(), {0, 0, 0, 1});
    data.insert(data.end(), set.begin(), set.end());
  }
  return data;
}

}  // namespace minirtc
