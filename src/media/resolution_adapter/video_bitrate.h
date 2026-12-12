/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-13
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_BITRATE_H_
#define _VIDEO_BITRATE_H_

#include <array>
#include <cstdint>

#include "minirtc_types.h"

namespace minirtc::video_bitrate {

struct Tier {
  int width;
  int height;
  int recommended_kbps_60;
  int maximum_kbps_60;
};

extern const std::array<Tier, 8> kTiers;

int MaxPixels(MiniRtcVideoQuality quality);
int EffectivePixels(MiniRtcVideoQuality quality, int width, int height);

double ScreenScale(int fps);
MiniRtcVideoBitrateEstimate ScreenRates(int pixels, int fps);

int RealtimeRate(int pixels);
int64_t RealtimePixels(int bitrate_bps);

}  // namespace minirtc::video_bitrate

#endif
