/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-30
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _H265_DECODER_CONFIG_H_
#define _H265_DECODER_CONFIG_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace minirtc {

// MiniRTC sends single-layer HEVC Main access units in Annex B format.
struct H265DecoderConfig {
  enum class Action { RequestKeyFrame, NoPicture, Configure, Submit };
  Action ReadAccessUnit(const uint8_t* data, size_t size, bool decoder_running);
  std::vector<uint8_t> CodecData() const;
  int width = 0;
  int height = 0;
  bool random_access = false;
  size_t picture_offset = 0;  // Annex B start code of the first slice.

 private:
  bool changed_ = true;
  std::array<std::vector<uint8_t>, 3> parameter_sets_;  // VPS, SPS, PPS
};

}  // namespace minirtc

#endif
