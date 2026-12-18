/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-13
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_BITRATE_H_
#define _VIDEO_BITRATE_H_

#include <cstdint>

#include "minirtc_types.h"

namespace minirtc::video_bitrate {

inline constexpr int kMinPixels = 320 * 180;

int MaxPixels(MiniRtcVideoQuality quality);
int EffectivePixels(MiniRtcVideoQuality quality, int width, int height);

double ScreenRateAt60(int pixels);
int ScreenPixelsAt60(double bitrate_bps);
MiniRtcVideoBitrateEstimate ScreenRates(int pixels, int fps);

int RealtimeRate(int pixels);
int64_t RealtimePixels(int bitrate_bps);

}  // namespace minirtc::video_bitrate

#endif
