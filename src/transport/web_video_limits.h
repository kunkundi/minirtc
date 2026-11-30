/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-30
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WEB_VIDEO_LIMITS_H_
#define _WEB_VIDEO_LIMITS_H_

#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "media_codec.h"

namespace minirtc {

struct WebVideoLimits {
  static std::optional<WebVideoLimits> FromAv1Answer(
      const std::vector<std::string>& fmtps);
  static std::optional<WebVideoLimits> FromHevcAnswer(
      const std::vector<std::string>& fmtps);

  int FrameRate(int fps, int width, int height, bool maintain_resolution) const;
  std::pair<int, int> Resolution(int width, int height, int fps,
                                 VideoResolutionLimits encoder,
                                 int quality_pixels) const;
  void ApplyTo(MediaCodecConfig& config) const;

  int max_pixels = std::numeric_limits<int>::max();
  int pixels_per_second = std::numeric_limits<int>::max();
  int max_bitrate = std::numeric_limits<int>::max();
  VideoResolutionLimits dimensions{};
  int av1_level = 0;
};

}  // namespace minirtc

#endif
