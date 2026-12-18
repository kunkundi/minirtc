#include "video_bitrate.h"

#include <algorithm>
#include <cmath>

#include "video_frame_rate.h"
#include "video_resolution_limit.h"

namespace minirtc::video_bitrate {
namespace {
constexpr float kRealtimeAlpha = 0.822f;
constexpr float kRealtimeCoeff = 10.025f;

// Model bits per frame as proportional to area, with diminishing cost per
// pixel for larger pictures. A 4x area increase from 1080p costs ~3x as
// many bits. Keep the 60 fps payload envelopes at 17/20 Mbps for 1080p
// and 50/64 Mbps for UHD. The ceiling allows more detail at large sizes.
constexpr int kReferencePixels = 1920 * 1080;
constexpr double kRecommendedBps = 17'000'000;
constexpr double kMaximumBps = 20'000'000;
constexpr double kRecommendedDiscount = 0.12;
constexpr double kMaximumDiscount = 1.0 / 12;

double AreaCost(int pixels, double discount) {
  const double area = double(std::clamp(pixels, kMinPixels, kMaxVideoPixels)) /
                      kReferencePixels;
  return area / (1 + discount * (area - 1));
}

double CadenceCost(int fps) {
  const double cadence = std::clamp(fps, 1, kMaxVideoFrameRate) / 60.0;
  return cadence <= 1 ? cadence : std::sqrt(cadence);
}
}  // namespace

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

double ScreenRateAt60(int pixels) {
  return kRecommendedBps * AreaCost(pixels, kRecommendedDiscount);
}

MiniRtcVideoBitrateEstimate ScreenRates(int pixels, int fps) {
  const double scale = CadenceCost(fps);
  return {static_cast<int>(std::lround(ScreenRateAt60(pixels) * scale)),
          static_cast<int>(std::lround(
              kMaximumBps * AreaCost(pixels, kMaximumDiscount) * scale))};
}

int ScreenPixelsAt60(double bitrate_bps) {
  // Invert AreaCost only on its supported domain, including for callers
  // passing INT_MAX to ask for the full source.
  const double cost = std::clamp(bitrate_bps, ScreenRateAt60(kMinPixels),
                                 ScreenRateAt60(kMaxVideoPixels)) /
                      kRecommendedBps;
  const double area = cost * (1 - kRecommendedDiscount) /
                      (1 - cost * kRecommendedDiscount);
  return static_cast<int>(std::lround(kReferencePixels * area));
}

int RealtimeRate(int pixels) {
  return static_cast<int>(kRealtimeCoeff * std::pow(float(pixels), kRealtimeAlpha));
}

int64_t RealtimePixels(int bitrate_bps) {
  return std::llround(std::pow(bitrate_bps / kRealtimeCoeff, 1.0f / kRealtimeAlpha));
}

}  // namespace minirtc::video_bitrate
