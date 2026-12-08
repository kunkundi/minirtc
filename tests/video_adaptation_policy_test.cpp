#include "media/resolution_adapter/video_adaptation_policy.h"

#include <array>
#include <iostream>

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

}  // namespace

int main() {
  using minirtc::VideoAdaptationPolicy;

  bool ok = true;
  ok &= Expect(VideoAdaptationPolicy::FrameRateForWindow(30, 1000) == 30,
               "frame-rate window should convert frame count to fps");
  ok &= Expect(VideoAdaptationPolicy::FrameRateForWindow(30, 0) == 0,
               "non-positive measurement window should report zero fps");

  const std::array<int, 3> one_low_window{40, 60, 60};
  const std::array<int, 3> two_low_windows{40, 42, 60};
  ok &= Expect(!VideoAdaptationPolicy::IsEncodedFrameRatePersistentlyLow(
                   60, one_low_window, one_low_window.size()),
               "one low fps window should not trigger persistent downgrade");
  ok &= Expect(VideoAdaptationPolicy::IsEncodedFrameRatePersistentlyLow(
                   60, two_low_windows, two_low_windows.size()),
               "two low windows out of three should trigger persistent pressure");
  ok &= Expect(!VideoAdaptationPolicy::IsEncodedFrameRatePersistentlyLow(
                   60, two_low_windows, two_low_windows.size() - 1),
               "incomplete fps history should not trigger persistent pressure");

  const auto unready = VideoAdaptationPolicy::EvaluateFrameHealth(
      60, true, false, 20, 100, 50, 50);
  ok &= Expect(!unready.capture_frame_rate_low &&
                   !unready.pacer_rejection_high &&
                   !unready.encode_queue_drop_high,
               "unready admission metrics should not trigger pressure flags");

  const auto isolated_loss = VideoAdaptationPolicy::EvaluateFrameHealth(
      60, false, true, 60, 20, 1, 0);
  ok &= Expect(!isolated_loss.pacer_rejection_high &&
                   !isolated_loss.encode_queue_drop_high,
               "loss below pressure thresholds should not trigger downgrade");

  const auto queue_pressure = VideoAdaptationPolicy::EvaluateFrameHealth(
      60, false, true, 60, 20, 2, 1);
  ok &= Expect(queue_pressure.pacer_rejection_high &&
                   queue_pressure.encode_queue_drop_high &&
                   queue_pressure.Any(),
               "pacer and encode-queue threshold crossings should be reported");
  ok &= Expect(!VideoAdaptationPolicy::ShouldDowngradeForFrameHealth(
                   true, true, false, false),
               "capture-limited fps should not cause a spatial downgrade");
  ok &= Expect(VideoAdaptationPolicy::ShouldDowngradeForFrameHealth(
                   false, true, true, false),
               "queue pressure should remain actionable when capture is slow");
  ok &= Expect(VideoAdaptationPolicy::ShouldDowngradeForFrameHealth(
                   false, false, false, true),
               "encode-queue drops should cause a spatial downgrade");

  ok &= Expect(VideoAdaptationPolicy::IsStaticContentCandidate(
                   true, true, 0.01f, 100),
               "low-pressure screen content should qualify for static hold");
  ok &= Expect(!VideoAdaptationPolicy::IsStaticContentCandidate(
                   false, true, 0.0f, 10),
               "non-screen content should not qualify for static hold");
  ok &= Expect(!VideoAdaptationPolicy::IsStaticContentCandidate(
                   true, true, 0.01f, 151),
               "high rtt should reject static-content hold");
  ok &= Expect(VideoAdaptationPolicy::IsStaticContentNetworkCritical(
                   0.05f, 100) &&
                   VideoAdaptationPolicy::IsStaticContentNetworkCritical(
                       0.01f, 300),
               "critical loss or rtt should release static-content hold");

  constexpr int64_t source_started_ms = 1000;
  constexpr int64_t last_change_ms = 1000;
  constexpr int64_t current_area = 1920LL * 1080;
  constexpr int64_t target_area = 1280LL * 720;
  ok &= Expect(VideoAdaptationPolicy::ShouldApplyBandwidthResolutionDowngrade(
                   true, 7000, source_started_ms, last_change_ms,
                   current_area, target_area),
               "stable bandwidth pressure should allow a meaningful downgrade");
  ok &= Expect(!VideoAdaptationPolicy::ShouldApplyBandwidthResolutionDowngrade(
                   false, 7000, source_started_ms, last_change_ms,
                   current_area, target_area),
               "maintain-resolution preference should reject spatial downgrade");
  ok &= Expect(!VideoAdaptationPolicy::ShouldApplyBandwidthResolutionDowngrade(
                   true, 5999, source_started_ms, last_change_ms,
                   current_area, target_area),
               "startup grace should prevent an immediate downgrade");
  ok &= Expect(!VideoAdaptationPolicy::ShouldApplyBandwidthResolutionDowngrade(
                   true, 7000, source_started_ms, 6500,
                   current_area, target_area),
               "resolution cooldown should prevent rapid downgrade oscillation");

  return ok ? 0 : 1;
}
