#include "resolution_adapter.h"
#include "video_bitrate.h"
#include "video_frame_rate.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <tuple>

#include "libyuv.h"
#include "log.h"
#include "nv12_scaler.h"
#include "video_resolution_limit.h"
#include "video_adaptation_policy.h"

namespace minirtc {
namespace {
// Fraction of min_bitrate used as the minimum-start threshold.
// Lower values allow the encoder to attempt a resolution sooner.
constexpr double kStartRatio = 0.60;

// Fraction of min_bitrate used as the upgrade ceiling.
// When available bitrate exceeds this level the next tier becomes a candidate.
constexpr float kMaxRatio = 1.60f;

constexpr float kDownscaleStep = 0.88f;
// Make one successful recovery probe roughly undo one downgrade instead of
// jumping across multiple spatial steps at once.
constexpr float kUpscaleStep = 1.0f / kDownscaleStep;

libyuv::FilterMode ScaleFilterForContent(MiniRtcVideoContentType content_type) {
  return content_type == MiniRtcVideoContentTypeScreenContent
             ? libyuv::kFilterBox
             : libyuv::kFilterLinear;
}

int64_t ClampI64(int64_t value, int64_t min_v, int64_t max_v) {
  if (value < min_v) {
    return min_v;
  }
  if (value > max_v) {
    return max_v;
  }
  return value;
}

int SnapDownToMultiple(int value, int step) {
  if (step <= 1) {
    return value;
  }
  return value - (value % step);
}

int SnapUpToMultiple(int value, int step) {
  if (step <= 1) {
    return value;
  }
  return ((value + step - 1) / step) * step;
}

int ClampInt(int value, int min_v, int max_v) {
  if (value < min_v) {
    return min_v;
  }
  if (value > max_v) {
    return max_v;
  }
  return value;
}

bool BuildAspectResolution(int src_w, int src_h, int64_t target_area,
                                 int min_area, int max_area, int* out_w,
                                 int* out_h) {
  if (!out_w || !out_h || src_w <= 0 || src_h <= 0 || min_area <= 0 ||
      max_area <= 0 || min_area > max_area) {
    return false;
  }

  const int gcd_wh = std::gcd(src_w, src_h);
  const int unit_w = src_w / gcd_wh;
  const int unit_h = src_h / gcd_wh;
  const int64_t unit_area = static_cast<int64_t>(unit_w) * unit_h;
  if (unit_area <= 0) {
    return false;
  }

  // NV12 requires even dimensions. Keep strict aspect ratio by forcing
  // the scaling factor k to be a multiple that makes both w/h even.
  const int k_step = (unit_w % 2 != 0 || unit_h % 2 != 0) ? 2 : 1;

  const int64_t clamped_target_area =
      ClampI64(target_area, static_cast<int64_t>(min_area),
               static_cast<int64_t>(max_area));

  // At 1366x768 the smallest exact even step is the entire display.
  // Fit to the pixel budget when exact steps are coarser than a 16:9 step.
  if (int64_t(unit_w) * k_step > 32 || int64_t(unit_h) * k_step > 32) {
    std::tie(*out_w, *out_h) = FitVideoResolution(
        src_w, src_h, 0, 0, {}, static_cast<int>(clamped_target_area));
    return *out_w >= 2 && *out_h >= 2;
  }

  int min_k = static_cast<int>(std::ceil(std::sqrt(
      static_cast<double>(min_area) / static_cast<double>(unit_area))));
  int max_k = static_cast<int>(std::floor(std::sqrt(
      static_cast<double>(max_area) / static_cast<double>(unit_area))));

  min_k = std::max(1, SnapUpToMultiple(min_k, k_step));
  max_k = SnapDownToMultiple(max_k, k_step);
  if (max_k < min_k) {
    return false;
  }

  int ideal_k = static_cast<int>(
      std::round(std::sqrt(static_cast<double>(clamped_target_area) /
                           static_cast<double>(unit_area))));
  ideal_k = ClampInt(ideal_k, min_k, max_k);

  int k_down = SnapDownToMultiple(ideal_k, k_step);
  int k_up = SnapUpToMultiple(ideal_k, k_step);
  if (k_down < min_k) {
    k_down = min_k;
  }
  if (k_up > max_k) {
    k_up = max_k;
  }

  auto area_from_k = [&](int k) -> int64_t {
    return static_cast<int64_t>(unit_area) * k * k;
  };

  int chosen_k = k_down;
  if (k_up >= min_k && k_up <= max_k) {
    int64_t down_diff = std::llabs(area_from_k(k_down) -
                                   static_cast<int64_t>(clamped_target_area));
    int64_t up_diff = std::llabs(area_from_k(k_up) -
                                 static_cast<int64_t>(clamped_target_area));
    if (up_diff < down_diff) {
      chosen_k = k_up;
    }
  }

  *out_w = unit_w * chosen_k;
  *out_h = unit_h * chosen_k;
  return (*out_w > 0 && *out_h > 0);
}
}  // namespace

ResolutionAdapter::ResolutionAdapter(MiniRtcVideoQuality video_quality,
                                     int video_frame_rate,
                                     MiniRtcVideoContentType video_content_type,
                                     MiniRtcVideoDegradationPreference
                                         video_degradation_preference, bool hevc)
    : hevc_(hevc), video_quality_(video_quality),
      video_frame_rate_(std::clamp(video_frame_rate, 15, kMaxVideoFrameRate)),
      video_content_type_(video_content_type),
      video_degradation_preference_(video_degradation_preference) {}

ResolutionAdapter::~ResolutionAdapter() {}

int ResolutionAdapter::GetMaxPixelsForQuality() const {
  return video_bitrate::MaxPixels(video_quality_);
}

bool ResolutionAdapter::IsHighDetailBalancedHevc() const {
  return hevc_ && video_quality_ == MiniRtcVideoQualityHigh &&
         video_content_type_ == MiniRtcVideoContentTypeScreenContent &&
         video_degradation_preference_ == MiniRtcVideoDegradationPreferenceBalanced;
}

int ResolutionAdapter::BalancedCadenceFloor() const {
  return std::min(video_frame_rate_, VideoAdaptationPolicy::kBalancedMinimumFrameRate);
}

int ResolutionAdapter::MinimumMediaBitrate() const {
  const auto& first = video_bitrate::kTiers.front();
  const int pixels = first.width * first.height;
  if (video_content_type_ != MiniRtcVideoContentTypeScreenContent)
    return static_cast<int>(video_bitrate::RealtimeRate(pixels) * kStartRatio);
  const int required = ScreenMotionBudget(first.recommended_kbps_60, pixels,
                                          BalancedCadenceFloor());
  return IsHighDetailBalancedHevc() ? required
                                  : static_cast<int>(required * kStartRatio);
}

int ResolutionAdapter::MaxMediaBitrate(int width, int height) const {
  if (video_content_type_ != MiniRtcVideoContentTypeScreenContent)
    return std::numeric_limits<int>::max();  // Camera uses its transport allocation.
  const int pixels = video_bitrate::EffectivePixels(video_quality_, width, height);
  return video_bitrate::ScreenRates(pixels, video_frame_rate_).maximum_bps;
}

int ResolutionAdapter::ScreenMotionBudget(double recommended_kbps_60, int pixels,
                                          int fps) const {
  if (IsHighDetailBalancedHevc()) {
    const double motion = std::sqrt(std::max(60, fps) / 60.0);
    return static_cast<int>(pixels * 0.025 * std::min(fps, 30) * motion);
  }
  const double weight =
      video_degradation_preference_ == MiniRtcVideoDegradationPreferenceBalanced
          ? 0.8 : 1.0;
  return static_cast<int>(std::lround(
      recommended_kbps_60 * video_bitrate::ScreenScale(fps) * weight));
}

int ResolutionAdapter::FrameRateForBudget(int media_bps, int width, int height,
                                          int previous_fps,
                                          int affordable_delta_fps) const {
  if (video_content_type_ != MiniRtcVideoContentTypeScreenContent ||
      video_degradation_preference_ == MiniRtcVideoDegradationPreferenceMaintainFrameRate ||
      width <= 0 || height <= 0) {
    return video_frame_rate_;
  }
  const int pixels = video_bitrate::EffectivePixels(video_quality_, width, height);
  const double recommended_kbps =
      video_bitrate::ScreenRates(pixels, 60).recommended_bps / 1000.0;
  const double fraction = IsHighDetailBalancedHevc() ? 1.0 : kStartRatio;
  // Reduce cadence before spending pixels. Price both decisions at the
  // same lowest rung so a 30 fps request can fall to 24, 20 or 15 fps.
  const int floor =
      video_degradation_preference_ == MiniRtcVideoDegradationPreferenceBalanced
          ? BalancedCadenceFloor() : std::min(video_frame_rate_, 5);
  // Small desktop changes can sustain up to 30 fps at low rates. Allow
  // another step on faster links only with most of the motion budget in
  // hand, so a scroll can fall back without a large burst.
  const int delta_fps = std::min(affordable_delta_fps, 60);
  int accepted = floor;
  for (int rung : {5, 8, 10, 12, 15, 20, 24, 30, 45, 60, 75, 90, 120, 144}) {
    const int fps = std::min(rung, video_frame_rate_);
    if (fps > floor) {
      // Require the full budget to move up. Allow 10% jitter before moving down.
      const double threshold = fraction * ScreenMotionBudget(recommended_kbps, pixels, fps);
      const double required = threshold * (fps <= previous_fps ? 0.9 : 1.0);
      if (media_bps < required &&
          (fps > delta_fps || (fps > VideoAdaptationPolicy::kBalancedFrameRate &&
                               media_bps < required * 2 / 3)))
        break;
      accepted = fps;
    }
    if (fps == video_frame_rate_) break;
  }
  return accepted;
}

std::vector<ResolutionBitrateLimits> ResolutionAdapter::GetBitrateLimits() const {
  return GetBitrateLimits(video_frame_rate_);
}

std::vector<ResolutionBitrateLimits> ResolutionAdapter::GetBitrateLimits(int fps) const {
  std::vector<ResolutionBitrateLimits> limits;
  const int max_pixels = GetMaxPixelsForQuality();
  limits.reserve(video_bitrate::kTiers.size());
  const double scale = video_bitrate::ScreenScale(fps);
  for (const auto& tier : video_bitrate::kTiers) {
    const int pixels = tier.width * tier.height;
    if (pixels > max_pixels) break;
    int required, maximum;
    if (video_content_type_ != MiniRtcVideoContentTypeScreenContent) {
      required = video_bitrate::RealtimeRate(pixels);
      maximum = static_cast<int>(required * kMaxRatio);
    } else {
      required = ScreenMotionBudget(tier.recommended_kbps_60, pixels, fps);
      maximum = static_cast<int>(std::lround(tier.maximum_kbps_60 * scale));
    }
    limits.emplace_back(tier.width, tier.height, static_cast<int>(required * kStartRatio),
                        required, maximum);
  }
  if (video_content_type_ != MiniRtcVideoContentTypeScreenContent)
    limits.back().max_bitrate_bps = std::numeric_limits<int>::max();
  return limits;
}

std::pair<int, int> ResolutionAdapter::MinimumResolution(int width, int height) {
  const auto& first = video_bitrate::kTiers.front();
  return FitVideoResolution(width, height, 0, 0, {}, first.width * first.height);
}

int ResolutionAdapter::GetStartupResolution(int source_width, int source_height,
                                            int* target_width,
                                            int* target_height) const {
  if (!target_width || !target_height || source_width < 2 || source_height < 2)
    return -1;
  const int64_t source_pixels =
      static_cast<int64_t>(source_width) * source_height;
  const int max_pixels = static_cast<int>(std::min<int64_t>(
      source_pixels, std::min(1280 * 720, GetMaxPixelsForQuality())));
  if (BuildAspectResolution(source_width, source_height, max_pixels,
                                  std::min(320 * 180, max_pixels), max_pixels,
                                  target_width, target_height)) {
    return 0;
  }
  // Sizes such as 1366x768 cannot be reduced to exactly the same ratio with
  // even dimensions. Round down by at most one NV12 pixel pair instead.
  const double scale =
      std::sqrt(static_cast<double>(max_pixels) / source_pixels);
  *target_width = static_cast<int>(source_width * scale) & ~1;
  *target_height = static_cast<int>(source_height * scale) & ~1;
  return *target_width >= 2 && *target_height >= 2 ? 0 : -1;
}

int ResolutionAdapter::GetResolution(int target_bitrate, int current_width,
                                     int current_height, int* target_width,
                                     int* target_height) {
  if (!target_width || !target_height || current_width < 2 ||
      current_height < 2 || target_bitrate <= 0) {
    return -1;
  }

  const bool balanced_screen = video_content_type_ == MiniRtcVideoContentTypeScreenContent &&
      video_degradation_preference_ == MiniRtcVideoDegradationPreferenceBalanced;
  // Balanced restores pixels at its cadence floor, then spends surplus on FPS.
  auto limits = GetBitrateLimits(balanced_screen ? BalancedCadenceFloor()
                                                : video_frame_rate_);
  if (limits.empty()) {
    *target_width = -1;
    *target_height = -1;
    return -1;
  }

  const int source_pixels = current_width * current_height;
  const int max_pixels = std::min(GetMaxPixelsForQuality(), source_pixels);
  const int min_pixels =
      std::min(limits.front().width * limits.front().height, max_pixels);

  int64_t estimated_pixels = max_pixels;
  if (video_degradation_preference_ != MiniRtcVideoDegradationPreferenceMaintainResolution) {
    if (video_content_type_ == MiniRtcVideoContentTypeScreenContent) {
      // Invert the same piecewise-linear curve used to build the tier table.
      int previous_pixels = 0, previous_bps = 0;
      for (const auto& tier : limits) {
        const int pixels = tier.width * tier.height;
        const int admission = IsHighDetailBalancedHevc() ? tier.min_bitrate_bps
                                                          : tier.min_start_bitrate_bps;
        if (target_bitrate <= admission) {
          estimated_pixels = previous_pixels + int64_t(pixels - previous_pixels) *
              (target_bitrate - previous_bps) / (admission - previous_bps);
          break;
        }
        previous_pixels = pixels;
        previous_bps = admission;
      }
    } else {
      estimated_pixels = video_bitrate::RealtimePixels(target_bitrate);
    }
    estimated_pixels = std::clamp<int64_t>(estimated_pixels, min_pixels, max_pixels);
  }

  if (estimated_pixels == min_pixels) {
    std::tie(*target_width, *target_height) =
        MinimumResolution(current_width, current_height);
    return 0;
  }
  if (!BuildAspectResolution(current_width, current_height,
                                   estimated_pixels, min_pixels, max_pixels,
                                   target_width, target_height)) {
    *target_width = -1;
    *target_height = -1;
    return -1;
  }

  return 0;
}

int ResolutionAdapter::ResolutionDowngrade(const MiniRtcVideoFrame* video_frame,
                                           int target_width, int target_height,
                                           MiniRtcVideoFrame* scaled_frame) {
  if (!video_frame || !video_frame->data || !scaled_frame ||
      target_width <= 0 || target_height <= 0) {
    return -1;
  }

  const size_t scaled_size =
      static_cast<size_t>(target_width) * target_height * 3 / 2;
  auto* scaled_data = new char[scaled_size];
  const int result = ScaleNv12ViaI420(
      reinterpret_cast<const uint8_t*>(video_frame->data), video_frame->width,
      reinterpret_cast<const uint8_t*>(
          video_frame->data + video_frame->width * video_frame->height),
      video_frame->width, video_frame->width, video_frame->height,
      reinterpret_cast<uint8_t*>(scaled_data), target_width,
      reinterpret_cast<uint8_t*>(scaled_data + target_width * target_height),
      target_width, target_width, target_height,
      ScaleFilterForContent(video_content_type_), &scale_scratch_buffer_);
  if (result != 0) {
    delete[] scaled_data;
    return result;
  }

  scaled_frame->width = target_width;
  scaled_frame->height = target_height;
  scaled_frame->size = scaled_size;
  scaled_frame->data = scaled_data;

  return 0;
}

int ResolutionAdapter::ResolutionDowngrade(const RawFrame& video_frame,
                                           int target_width, int target_height,
                                           RawFrame& scaled_frame) {
  if (target_width <= 0 || target_height <= 0) {
    return -1;
  }

  const size_t scaled_resolution =
      static_cast<size_t>(target_width) * target_height * 3 / 2;
  if (scaled_resolution > tmp_buffer_.size()) {
    tmp_buffer_.resize(scaled_resolution);
  }

  const int src_width = video_frame.Width();
  const int src_height = video_frame.Height();
  const uint8_t* y_plane = video_frame.Buffer();
  const uint8_t* uv_plane = y_plane + src_width * src_height;

  uint8_t* dst_y = tmp_buffer_.data();
  uint8_t* dst_uv = dst_y + target_width * target_height;

  const int result = ScaleNv12ViaI420(
      y_plane, src_width, uv_plane, src_width, src_width, src_height, dst_y,
      target_width, dst_uv, target_width, target_width, target_height,
      ScaleFilterForContent(video_content_type_), &scale_scratch_buffer_);
  if (result != 0) {
    return result;
  }

  scaled_frame.UpdateBuffer(tmp_buffer_.data(), scaled_resolution);
  scaled_frame.SetWidth(target_width);
  scaled_frame.SetHeight(target_height);
  scaled_frame.SetSize(scaled_resolution);

  return 0;
}

std::pair<int, int> ResolutionAdapter::GetNextLowerResolution(int current_w,
                                                              int current_h,
                                                              int source_w,
                                                              int source_h) {
  auto limits = GetBitrateLimits();
  if (limits.empty()) {
    return {-1, -1};
  }
  if (current_w <= 0 || current_h <= 0 || source_w <= 0 || source_h <= 0) {
    return {-1, -1};
  }

  const int source_area = source_w * source_h;
  const int min_area = std::min(
      limits.front().width * limits.front().height, source_area);
  const int64_t current_area = static_cast<int64_t>(current_w) * current_h;
  if (current_area > source_area) {
    return {source_w, source_h};
  }
  if (current_area <= min_area) {
    return {-1, -1};
  }

  const int64_t target_area = static_cast<int64_t>(
      std::llround(current_area * kDownscaleStep * kDownscaleStep));
  int next_w = -1;
  int next_h = -1;
  // Always use the original source resolution for aspect ratio.
  const int max_area = static_cast<int>(
      std::min<int64_t>(current_area, static_cast<int64_t>(source_area)));
  if (!BuildAspectResolution(source_w, source_h, target_area, min_area,
                                   max_area, &next_w, &next_h)) {
    return {-1, -1};
  }
  if (next_w >= current_w || next_h >= current_h) {
    return {-1, -1};
  }
  return {next_w, next_h};
}

std::pair<int, int> ResolutionAdapter::GetNextHigherResolution(int current_w,
                                                               int current_h,
                                                               int source_w,
                                                               int source_h) {
  auto limits = GetBitrateLimits();
  if (limits.empty()) {
    return {-1, -1};
  }
  if (current_w <= 0 || current_h <= 0 || source_w <= 0 || source_h <= 0) {
    return {-1, -1};
  }

  const int source_area = source_w * source_h;
  const int max_area =
      std::min(limits.back().width * limits.back().height, source_area);
  const int64_t current_area = static_cast<int64_t>(current_w) * current_h;
  if (current_area >= max_area) {
    return {-1, -1};
  }

  const int64_t target_area = static_cast<int64_t>(
      std::llround(current_area * kUpscaleStep * kUpscaleStep));
  int next_w = -1;
  int next_h = -1;
  // Always use the original source resolution for aspect ratio.
  if (!BuildAspectResolution(source_w, source_h, target_area,
                                   static_cast<int>(current_area), max_area,
                                   &next_w, &next_h)) {
    return {-1, -1};
  }
  if (next_w <= current_w || next_h <= current_h) {
    return {-1, -1};
  }
  return {next_w, next_h};
}
}  // namespace minirtc
