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
#include "media_codec.h"
#include "nv12_scaler.h"
#include "video_resolution_limit.h"
#include "video_adaptation_policy.h"

namespace minirtc {
namespace {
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
    : ResolutionAdapter(video_quality, video_frame_rate, video_content_type,
                        video_degradation_preference,
                        hevc ? VideoCodecType::H265 : VideoCodecType::H264) {}

ResolutionAdapter::ResolutionAdapter(MiniRtcVideoQuality video_quality, int video_frame_rate,
                                     MiniRtcVideoContentType video_content_type,
                                     MiniRtcVideoDegradationPreference video_degradation_preference,
                                     VideoCodecType codec)
    : codec_(codec), video_quality_(video_quality),
      video_frame_rate_(std::clamp(video_frame_rate, 15, kMaxVideoFrameRate)),
      video_content_type_(video_content_type),
      video_degradation_preference_(video_degradation_preference) {}

ResolutionAdapter::~ResolutionAdapter() {}

int ResolutionAdapter::GetMaxPixelsForQuality() const {
  return video_bitrate::MaxPixels(video_quality_);
}

bool ResolutionAdapter::IsBalancedDesktop() const {
  return video_content_type_ == MiniRtcVideoContentTypeScreenContent &&
         video_degradation_preference_ == MiniRtcVideoDegradationPreferenceBalanced;
}

bool ResolutionAdapter::IsHighDetailBalancedDesktop() const {
  return IsBalancedDesktop() && video_quality_ == MiniRtcVideoQualityHigh;
}

bool ResolutionAdapter::IsHighDetailBalancedHevc() const {
  return codec_ == VideoCodecType::H265 && IsHighDetailBalancedDesktop();
}

VideoAdaptationPolicy::DesktopProfile ResolutionAdapter::Profile() const {
  // Initial estimates only. Measured deltas supersede them during motion.
  // Keep the established AVC and HEVC thresholds. AOM and SVT report
  // quantizers on a 0..63 scale, not AV1 bitstream qindex values.
  switch (codec_) {
    case VideoCodecType::AV1:
      return {36.f / 63, 42.f / 63, 46.f / 63, 0.15};
    case VideoCodecType::H264:
      return {34.f / 51, 37.f / 51, 40.f / 51, 0.20};
    case VideoCodecType::H265:
      return {0.60f, 0.68f, 38.f / 51, 0.10};
  }
  return {0.60f, 0.68f, 38.f / 51, 0.20};
}

float ResolutionAdapter::FeedbackQp(const EncodedFrame& frame) const {
  // Quick Sync HEVC sample QP describes residuals, not the whole picture.
  // Keep the sample in diagnostics without throttling cadence or resizes.
  const auto& stats = frame.QualityStats();
  if (codec_ == VideoCodecType::H265 && !stats.is_average_qp) return -1.f;
  return stats.NormalizedQp();
}

void ResolutionAdapter::ObserveQuality(
    VideoAdaptationPolicy::QualityFloorCadence& cadence,
    MiniRtcVideoQualityFloor floor, const EncodedFrame& frame,
    int64_t now_ms, int fps) const {
  if (frame.FrameType() != VideoFrameType::kVideoFrameDelta) return;
  const auto profile = Profile();
  float target = -1;
  switch (floor) {
    case MiniRtcVideoQualityFloorHigh: target = profile.upgrade_qp; break;
    case MiniRtcVideoQualityFloorMedium: target = profile.rollback_qp; break;
    case MiniRtcVideoQualityFloorLow: target = profile.resize_qp; break;
    case MiniRtcVideoQualityFloorOff: break;
  }
  cadence.Observe(now_ms, fps, FeedbackQp(frame), target);
}

int ResolutionAdapter::MaxUpgradePixels(int confirmed_bps, double motion_cost,
                                         size_t refresh_budget) const {
  if (!IsHighDetailBalancedDesktop()) return GetMaxPixelsForQuality();
  // Keep fast bootstrap through 1080p even without a full observation window.
  // Price resumed motion at up to 30 fps instead of the 15 fps spatial
  // floor. A cheap idle delta must not qualify a large resize on its own.
  const int fps = VideoAdaptationPolicy::ReferenceFrameRate(video_frame_rate_);
  const double cost = std::max(ScreenMotionScale(fps),
                               motion_cost * fps / BalancedCadenceFloor());
  // Require 25% headroom for both sustained motion and an intra picture.
  // The latter must cover at least one full-detail reference frame even
  // when the last IDR was a very small, heavily quantized bootstrap.
  const double motion = confirmed_bps / cost;
  const double refresh = double(refresh_budget) * 8 * 60;
  return std::max(VideoAdaptationPolicy::UpgradeWindow::kBootstrapPixels,
                  video_bitrate::ScreenPixelsAt60(std::min(motion, refresh) / 1.25));
}

int ResolutionAdapter::BalancedCadenceFloor() const {
  return std::min(video_frame_rate_, VideoAdaptationPolicy::kBalancedMinimumFrameRate);
}

int ResolutionAdapter::MinimumMediaBitrate() const {
  constexpr int pixels = video_bitrate::kMinPixels;
  if (video_content_type_ != MiniRtcVideoContentTypeScreenContent)
    return static_cast<int>(video_bitrate::RealtimeRate(pixels) * 0.6);
  return static_cast<int>(std::lround(video_bitrate::ScreenRateAt60(pixels) *
                                      ScreenMotionScale(BalancedCadenceFloor())));
}

int ResolutionAdapter::MaxMediaBitrate(int width, int height) const {
  if (video_content_type_ != MiniRtcVideoContentTypeScreenContent)
    return std::numeric_limits<int>::max();  // Camera uses its transport allocation.
  const int pixels = video_bitrate::EffectivePixels(video_quality_, width, height);
  return video_bitrate::ScreenRates(pixels, video_frame_rate_).maximum_bps;
}

// Admission needs a lower rate than a full-detail refresh. Price each
// additional frame above 30 fps at a diminishing, but nonzero, cost.
double ResolutionAdapter::ScreenMotionScale(int fps) const {
  const bool balanced =
      video_degradation_preference_ == MiniRtcVideoDegradationPreferenceBalanced;
  // Fractions of the 60 fps reference rate needed for 30 fps motion.
  const double fraction =
      IsHighDetailBalancedDesktop() ? Profile().motion_fraction : (balanced ? 0.20 : 0.30);
  const double cadence = double(std::clamp(fps, 1, kMaxVideoFrameRate)) /
                         VideoAdaptationPolicy::kBalancedFrameRate;
  return fraction * (cadence <= 1 ? cadence : std::sqrt(cadence));
}

// Normalize deltas at the same cadence as the spatial budget. A small
// delta at high QP or with a backed-up queue is not evidence that we can
// afford more pixels. Keep a bounded estimate through ordinary fluctuations.
double ResolutionAdapter::UpdateMotionCost(int width, int height,
                                           double delta_bits, double previous,
                                           bool allow_discount) const {
  if (delta_bits <= 0 || width <= 0 || height <= 0) return 0;
  const int pixels = video_bitrate::EffectivePixels(video_quality_, width, height);
  const int fps = BalancedCadenceFloor();
  const double baseline = ScreenMotionScale(fps);
  const double sample = delta_bits * fps / video_bitrate::ScreenRateAt60(pixels);
  const double lower = allow_discount ? 0.75 * baseline : baseline;
  // Limit the influence of a delta burst to the normal motion budget
  // for a full-rate desktop.
  const double cost = std::clamp(sample, lower, ScreenMotionScale(60));
  return previous > 0 ? std::max(lower, (previous + cost) * 0.5) : cost;
}

int ResolutionAdapter::FrameRateForBudget(int media_bps, int width, int height,
                                          int previous_fps,
                                          int affordable_delta_fps,
                                          MiniRtcVideoQualityFloor min_quality) const {
  const bool screen = video_content_type_ == MiniRtcVideoContentTypeScreenContent;
  const bool protect_quality = min_quality != MiniRtcVideoQualityFloorOff;
  const bool keep_fps = video_degradation_preference_ ==
                        MiniRtcVideoDegradationPreferenceMaintainFrameRate;
  if (width <= 0 || height <= 0 || (!protect_quality && (!screen || keep_fps)))
    return video_frame_rate_;

  // Reserve a larger per-picture budget for higher floors. This estimate
  // works before the first QP sample and for encoders without QP feedback.
  const double cost = min_quality == MiniRtcVideoQualityFloorHigh ? 1.5
                    : min_quality == MiniRtcVideoQualityFloorMedium ? 1.25 : 1.0;
  const int pixels = video_bitrate::EffectivePixels(
      protect_quality ? MiniRtcVideoQualityHigh : video_quality_, width, height);
  const double base_rate = screen ? video_bitrate::ScreenRateAt60(pixels)
                                  : video_bitrate::RealtimeRate(pixels);
  // Let an explicit quality floor use the lower cadence rungs even in
  // balanced mode. Keep the usual spatial adaptation thresholds intact.
  const int floor =
      !protect_quality && video_degradation_preference_ == MiniRtcVideoDegradationPreferenceBalanced
          ? BalancedCadenceFloor()
          : std::min(video_frame_rate_, VideoAdaptationPolicy::kFrameRates.front());
  // Small desktop changes can sustain up to 30 fps at low rates. Allow
  // another step on faster links only with most of the motion budget in
  // hand, so a scroll can fall back without a large burst.
  const int delta_fps = std::min(affordable_delta_fps, 60);
  int accepted = floor;
  for (int rung : VideoAdaptationPolicy::kFrameRates) {
    const int fps = std::min(rung, video_frame_rate_);
    if (fps > floor) {
      // Require the full budget to move up. Allow 10% jitter before moving down.
      const double scale = screen ? ScreenMotionScale(fps) : fps / 30.0;
      const double threshold = base_rate * scale * cost;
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

std::pair<int, int> ResolutionAdapter::MinimumResolution(int width, int height) {
  return FitVideoResolution(width, height, 0, 0, {}, video_bitrate::kMinPixels);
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
                            std::min(video_bitrate::kMinPixels, max_pixels),
                            max_pixels, target_width, target_height)) {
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
                                     int* target_height,
                                     double observed_motion_cost) const {
  if (!target_width || !target_height || current_width < 2 ||
      current_height < 2 || target_bitrate <= 0) {
    return -1;
  }

  const int max_pixels = video_bitrate::EffectivePixels(
      video_quality_, current_width, current_height);
  const int min_pixels = std::min(video_bitrate::kMinPixels, max_pixels);
  int64_t estimated_pixels = max_pixels;
  if (video_degradation_preference_ != MiniRtcVideoDegradationPreferenceMaintainResolution) {
    if (video_content_type_ == MiniRtcVideoContentTypeScreenContent) {
      // Restore detail at the cadence floor before spending surplus on fps.
      const bool balanced = video_degradation_preference_ ==
                            MiniRtcVideoDegradationPreferenceBalanced;
      const int fps = balanced ? BalancedCadenceFloor() : video_frame_rate_;
      const double cost = balanced && observed_motion_cost > 0
                              ? observed_motion_cost
                              : ScreenMotionScale(fps);
      estimated_pixels = video_bitrate::ScreenPixelsAt60(target_bitrate / cost);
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
  if (!BuildAspectResolution(current_width, current_height, estimated_pixels,
                             min_pixels, max_pixels, target_width, target_height)) {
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
  if (current_w <= 0 || current_h <= 0 || source_w <= 0 || source_h <= 0) {
    return {-1, -1};
  }

  const int64_t source_area = int64_t(source_w) * source_h;
  const int min_area = static_cast<int>(
      std::min<int64_t>(video_bitrate::kMinPixels, source_area));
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
      std::min<int64_t>(current_area, GetMaxPixelsForQuality()));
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
  if (current_w <= 0 || current_h <= 0 || source_w <= 0 || source_h <= 0) {
    return {-1, -1};
  }

  const int max_area =
      video_bitrate::EffectivePixels(video_quality_, source_w, source_h);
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
