#include "video_bitrate.h"

#include <algorithm>
#include <cmath>

#include "video_frame_rate.h"
#include "video_resolution_limit.h"

namespace minirtc::video_bitrate {
namespace {
constexpr float kRealtimeAlpha = 0.822f;
constexpr float kRealtimeCoeff = 10.025f;
}  // namespace

// Both content types use these resolutions. Rates describe SDR screen video
// at 60 fps before packetization, audio and repair traffic.
const std::array<Tier, 8> kTiers = {{
    {320, 180, 350, 500},        {480, 270, 800, 1125},
    {640, 360, 1600, 2000},      {960, 540, 3600, 5000},
    {1280, 720, 8000, 10000},    {1920, 1080, 17000, 20000},
    {2560, 1440, 34000, 40000},  {3840, 2160, 50000, 64000},
}};

int MaxPixels(MiniRtcVideoQuality quality) {
  switch (quality) {
    case MiniRtcVideoQualityHigh: return kMaxVideoPixels;
    case MiniRtcVideoQualityMedium: return 1920 * 1080;
    default: return 1280 * 720;
  }
}

int EffectivePixels(MiniRtcVideoQuality quality, int width, int height) {
  const int limit = MaxPixels(quality);
  if (width <= 0 || height <= 0) return limit;
  return static_cast<int>(std::min<int64_t>(limit, int64_t(width) * height));
}

double ScreenScale(int fps) {
  const double cadence = std::clamp(fps, 1, kMaxVideoFrameRate) / 60.0;
  return 1000.0 * (cadence <= 1 ? cadence : std::sqrt(cadence));
}

MiniRtcVideoBitrateEstimate ScreenRates(int pixels, int fps) {
  // A small viewport still needs enough bandwidth for a full refresh.
  const auto& first = kTiers.front();
  int lower_pixels = first.width * first.height;
  double recommended = first.recommended_kbps_60;
  double maximum = first.maximum_kbps_60;
  for (size_t i = 1; i < kTiers.size() && pixels > lower_pixels; ++i) {
    const auto& tier = kTiers[i];
    const int upper_pixels = tier.width * tier.height;
    if (pixels < upper_pixels) {
      const double weight = double(pixels - lower_pixels) / (upper_pixels - lower_pixels);
      recommended += weight * (tier.recommended_kbps_60 - recommended);
      maximum += weight * (tier.maximum_kbps_60 - maximum);
      break;
    }
    lower_pixels = upper_pixels;
    recommended = tier.recommended_kbps_60;
    maximum = tier.maximum_kbps_60;
  }
  const double scale = ScreenScale(fps);
  return {static_cast<int>(std::lround(recommended * scale)),
          static_cast<int>(std::lround(maximum * scale))};
}

int RealtimeRate(int pixels) {
  return static_cast<int>(kRealtimeCoeff * std::pow(float(pixels), kRealtimeAlpha));
}

int64_t RealtimePixels(int bitrate_bps) {
  return std::llround(std::pow(bitrate_bps / kRealtimeCoeff, 1.0f / kRealtimeAlpha));
}

}  // namespace minirtc::video_bitrate
