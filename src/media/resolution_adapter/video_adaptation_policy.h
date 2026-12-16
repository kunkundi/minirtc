/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-01
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_ADAPTATION_POLICY_H_
#define _VIDEO_ADAPTATION_POLICY_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace minirtc {

// Timing and network thresholds shared by the screen-content adaptation
// state machine. Keep the pure decisions here so policy changes can be unit
// tested without constructing an ICE transport.
class VideoAdaptationPolicy {
public:
  struct FrameHealthSignals {
    bool encoded_frame_rate_low = false;
    bool capture_frame_rate_low = false;
    bool pacer_rejection_high = false;
    bool encode_queue_drop_high = false;

    bool Any() const {
      return encoded_frame_rate_low || capture_frame_rate_low ||
             pacer_rejection_high || encode_queue_drop_high;
    }
  };

  static constexpr int64_t kBandwidthMappingStabilityMs = 2000;
  static constexpr int64_t kBandwidthMappingIncreaseStabilityMs = 500;
  static constexpr int64_t kBandwidthResolutionStartupGraceMs = 5000;
  static constexpr int64_t kBandwidthResolutionCooldownMs = 5000;
  static constexpr int64_t kStaticContentEnterHoldMs = 1000;
  static constexpr int64_t kStaticContentExitHoldMs = 3000;
  static constexpr int64_t kFrameHealthWindowMs = 1000;
  static constexpr int64_t kFrameHealthSustainMs = 1500;

  static constexpr float kStaticContentMaxLossRate = 0.02f;
  static constexpr int64_t kStaticContentMaxRttMs = 150;
  static constexpr float kStaticContentCriticalLossRate = 0.05f;
  static constexpr int64_t kStaticContentCriticalRttMs = 300;

  // Ignore small bandwidth-estimate movements. A spatial downgrade is only
  // useful when the mapped area is at least 20% below the current area.
  static constexpr int kMeaningfulDownscaleAreaPercent = 80;
  static constexpr int kPacerRejectionThresholdPercent = 10;
  static constexpr int kEncodeQueueDropThresholdPercent = 5;
  static constexpr int kMinimumPacerAdmissionSamples = 15;
  static constexpr size_t kLowFrameRateWindowCount = 3;
  static constexpr size_t kLowFrameRateRequiredWindows = 2;
  static constexpr int kBalancedFrameRate = 30;

  static int MinimumFrameRate(int configured_frame_rate,
                              bool balanced = false) {
    if (balanced) return std::min(configured_frame_rate, kBalancedFrameRate);
    return configured_frame_rate <= 30 ? configured_frame_rate * 5 / 6
                                       : configured_frame_rate * 3 / 4;
  }

  static int UpgradeFrameRate(int configured_frame_rate,
                              bool balanced = false) {
    // Balanced mode trades output above 30 fps for spatial detail.
    if (balanced) return std::min(configured_frame_rate, kBalancedFrameRate);
    // Keep substantially more headroom than the downgrade floor before
    // probing a higher spatial rung. A 60 fps stream that only just reaches
    // 45 fps at the lower resolution is very likely to fall below the floor
    // immediately after an upgrade.
    return configured_frame_rate <= 30 ? configured_frame_rate * 14 / 15
                                       : configured_frame_rate * 11 / 12;
  }

  static bool IsUpgradeFrameRateHealthy(int configured_frame_rate,
                                        int measured_frame_rate,
                                        bool balanced = false) {
    return measured_frame_rate >=
           UpgradeFrameRate(configured_frame_rate, balanced);
  }

  static int FrameRateForWindow(uint64_t frames, int64_t duration_ms) {
    if (duration_ms <= 0) return 0;
    return static_cast<int>((frames * 1000 + duration_ms / 2) / duration_ms);
  }

  static int RequiredUpgradeFrameRate(int nominal_rate, bool balanced_screen,
                                      uint64_t capture_frames,
                                      int64_t duration_ms) {
    const int capture_rate = FrameRateForWindow(capture_frames, duration_ms);
    if (!balanced_screen || capture_rate <= 0 || capture_rate >= nominal_rate)
      return nominal_rate;
    // An on-demand desktop may supply fewer frames than the nominal floor.
    // One captured frame can still be in flight at the window boundary.
    return std::max(1, FrameRateForWindow(capture_frames - 1, duration_ms));
  }

  static size_t CountLowFrameRateWindows(
      int configured_frame_rate,
      const std::array<int, kLowFrameRateWindowCount>& frame_rates,
      size_t valid_window_count, bool balanced = false) {
    const size_t count =
        valid_window_count < frame_rates.size() ? valid_window_count
                                                 : frame_rates.size();
    const int minimum_frame_rate =
        MinimumFrameRate(configured_frame_rate, balanced);
    size_t low_window_count = 0;
    for (size_t i = 0; i < count; ++i) {
      if (frame_rates[i] < minimum_frame_rate) {
        ++low_window_count;
      }
    }
    return low_window_count;
  }

  static bool IsEncodedFrameRatePersistentlyLow(
      int configured_frame_rate,
      const std::array<int, kLowFrameRateWindowCount>& frame_rates,
      size_t valid_window_count, bool balanced = false) {
    return valid_window_count >= kLowFrameRateWindowCount &&
           CountLowFrameRateWindows(configured_frame_rate, frame_rates,
                                    valid_window_count,
                                    balanced) >= kLowFrameRateRequiredWindows;
  }

  static bool IsCaptureLimited(int configured_frame_rate,
                               bool admission_metrics_ready,
                               int capture_frame_rate, int encoded_frame_rate,
                               bool balanced = false) {
    // The independently sampled one-second windows can differ by 1-2 frames.
    // If encoding keeps up with a slow source, reducing encoded dimensions
    // cannot create the missing input frames.
    constexpr int kFrameRateMeasurementTolerance = 2;
    return admission_metrics_ready && capture_frame_rate > 0 &&
           capture_frame_rate <
               MinimumFrameRate(configured_frame_rate, balanced) &&
           encoded_frame_rate + kFrameRateMeasurementTolerance >=
               capture_frame_rate;
  }

  static bool ShouldDowngradeForFrameHealth(
      bool sustained_low_encoded_frame_rate, bool capture_limited,
      bool sustained_pacer_rejection, bool sustained_encode_queue_drop) {
    // Low capture FPS alone cannot be fixed by scaling after capture. Keep
    // responding to real queue/network pressure even when the source is slow.
    return (sustained_low_encoded_frame_rate && !capture_limited) ||
           sustained_pacer_rejection || sustained_encode_queue_drop;
  }

  static FrameHealthSignals EvaluateFrameHealth(
      int configured_frame_rate, bool encoded_frame_rate_persistently_low,
      bool admission_metrics_ready, int capture_frame_rate,
      uint64_t capture_samples, uint64_t pacer_rejected_samples,
      uint64_t encode_queue_dropped_samples, bool balanced = false) {
    const int minimum_frame_rate =
        MinimumFrameRate(configured_frame_rate, balanced);
    FrameHealthSignals signals;
    signals.encoded_frame_rate_low = encoded_frame_rate_persistently_low;
    signals.capture_frame_rate_low =
        admission_metrics_ready && capture_frame_rate < minimum_frame_rate;
    signals.pacer_rejection_high =
        admission_metrics_ready &&
        capture_samples >= kMinimumPacerAdmissionSamples &&
        pacer_rejected_samples * 100 >=
            capture_samples * kPacerRejectionThresholdPercent;
    signals.encode_queue_drop_high =
        admission_metrics_ready &&
        capture_samples >= kMinimumPacerAdmissionSamples &&
        encode_queue_dropped_samples * 100 >=
            capture_samples * kEncodeQueueDropThresholdPercent;
    return signals;
  }

  static bool IsFrameHealthPressureSustained(int64_t now_ms,
                                             int64_t pressure_since_ms) {
    return pressure_since_ms > 0 && now_ms >= pressure_since_ms &&
           now_ms - pressure_since_ms >= kFrameHealthSustainMs;
  }

  static bool IsStaticContentCandidate(bool is_screen_content, bool in_alr,
                                       float loss_rate, int64_t rtt_ms) {
    return is_screen_content && in_alr &&
           loss_rate <= kStaticContentMaxLossRate &&
           rtt_ms <= kStaticContentMaxRttMs;
  }

  static bool IsStaticContentNetworkCritical(float loss_rate, int64_t rtt_ms) {
    return loss_rate >= kStaticContentCriticalLossRate ||
           rtt_ms >= kStaticContentCriticalRttMs;
  }

  // The media budget already excludes FEC and measured retransmissions.
  // Reserve headroom for further repairs before estimating how many small
  // screen updates fit. Charging loss to a fixed fps ceiling throttles even
  // a few changing digits that consume a tiny fraction of the media rate.
  static int DeltaFrameBudget(int media_bps, double loss_rate,
                              bool short_repairs = false) {
    constexpr double kFullRateLoss = 0.02;
    constexpr double kNoBoostLoss = 0.15;
    if (media_bps <= 0 || !(loss_rate >= 0 && loss_rate < 1))
      return 0;
    if (loss_rate <= kFullRateLoss) return media_bps;
    // With a drained pacer and isolated losses a fast RTX can finish before
    // the next update. Keep room for a second round of repairs, then taper
    // to zero as losses approach the limit of the protection budget.
    const double fraction = short_repairs
        ? std::min(1.0 - 2 * (loss_rate - kFullRateLoss), (0.20 - loss_rate) / 0.10)
        : (kNoBoostLoss - loss_rate) / (kNoBoostLoss - kFullRateLoss);
    if (fraction <= 0) return 0;
    return static_cast<int>(media_bps * fraction);
  }

  static bool IsBandwidthMappingStable(int64_t now_ms,
                                       int64_t candidate_since_ms) {
    return candidate_since_ms > 0 && now_ms >= candidate_since_ms &&
           now_ms - candidate_since_ms >= kBandwidthMappingStabilityMs;
  }

  static bool IsBandwidthStartupGraceElapsed(int64_t now_ms,
                                             int64_t source_started_ms) {
    return source_started_ms > 0 && now_ms >= source_started_ms &&
           now_ms - source_started_ms >= kBandwidthResolutionStartupGraceMs;
  }

  static bool IsMeaningfulBandwidthDownscale(int64_t current_area,
                                             int64_t target_area) {
    return current_area > 0 && target_area > 0 && target_area < current_area &&
           target_area * 100 <= current_area * kMeaningfulDownscaleAreaPercent;
  }

  static bool ShouldApplyBandwidthResolutionDowngrade(
      bool allow_spatial_downgrade, int64_t now_ms, int64_t source_started_ms,
      int64_t last_resolution_change_ms, int64_t current_area,
      int64_t target_area) {
    return allow_spatial_downgrade &&
           IsMeaningfulBandwidthDownscale(current_area, target_area) &&
           IsBandwidthStartupGraceElapsed(now_ms, source_started_ms) &&
           now_ms >= last_resolution_change_ms &&
           now_ms - last_resolution_change_ms >= kBandwidthResolutionCooldownMs;
  }
};

} // namespace minirtc

#endif
