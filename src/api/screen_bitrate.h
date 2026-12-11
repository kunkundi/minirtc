/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-09
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SCREEN_BITRATE_H_
#define _SCREEN_BITRATE_H_

#include <math.h>
#include <stddef.h>
#include <stdint.h>

#include "minirtc.h"

typedef struct MiniRtcScreenBitrateTier {
  int width;
  int height;
  int recommended_kbps_60;
  int maximum_kbps_60;
} MiniRtcScreenBitrateTier;

// SDR desktop video payload, before RTP, audio and repair traffic.
// See docs/USER_GUIDE.md in CrossDesk for the source values and assumptions.
static const MiniRtcScreenBitrateTier MiniRtcScreenBitrateTiers[] = {
    {320, 180, 350, 500},        {480, 270, 800, 1125},
    {640, 360, 1600, 2000},      {960, 540, 3600, 5000},
    {1280, 720, 8000, 10000},    {1920, 1080, 17000, 20000},
    {2560, 1440, 34000, 40000},  {3840, 2160, 50000, 64000},
};

static inline int MiniRtcScreenQualityMaxPixels(MiniRtcVideoQuality quality) {
  switch (quality) {
    case MiniRtcVideoQualityHigh: return 3840 * 2160;
    case MiniRtcVideoQualityMedium: return 1920 * 1080;
    default: return 1280 * 720;
  }
}

typedef struct MiniRtcScreenBitrates {
  int recommended_bps;
  int maximum_bps;
} MiniRtcScreenBitrates;

static inline double MiniRtcScreenBitrateScale(int fps) {
  if (fps < 1) fps = 1;
  if (fps > 144) fps = 144;
  const double cadence = fps / 60.0;
  return 1000.0 * (cadence <= 1 ? cadence : sqrt(cadence));
}

static inline MiniRtcScreenBitrates MiniRtcScreenBitratesForPixels(int64_t pixels,
                                                                   int fps) {
  // The smallest tier also budgets a complete refresh of a tiny viewport.
  const MiniRtcScreenBitrateTier* first = &MiniRtcScreenBitrateTiers[0];
  const size_t count = sizeof(MiniRtcScreenBitrateTiers) / sizeof(*first);
  int lower_pixels = first->width * first->height;
  double recommended = first->recommended_kbps_60;
  double maximum = first->maximum_kbps_60;
  for (size_t i = 1; i < count; ++i) {
    if (pixels <= lower_pixels) break;
    const MiniRtcScreenBitrateTier* tier = &MiniRtcScreenBitrateTiers[i];
    const int upper_pixels = tier->width * tier->height;
    if (pixels < upper_pixels) {
      const double weight = (double)(pixels - lower_pixels) / (upper_pixels - lower_pixels);
      recommended += weight * (tier->recommended_kbps_60 - recommended);
      maximum += weight * (tier->maximum_kbps_60 - maximum);
      break;
    }
    lower_pixels = upper_pixels;
    recommended = tier->recommended_kbps_60;
    maximum = tier->maximum_kbps_60;
  }
  const double scale = MiniRtcScreenBitrateScale(fps);
  const MiniRtcScreenBitrates result = {
      (int)lround(recommended * scale), (int)lround(maximum * scale)};
  return result;
}

#endif
