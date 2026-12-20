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
#include <utility>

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
    bool rate_control_drop_high = false;

    bool Any() const {
      return encoded_frame_rate_low || capture_frame_rate_low ||
             pacer_rejection_high || encode_queue_drop_high ||
             rate_control_drop_high;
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

  static constexpr double kStaticContentMaxLossRate = 0.02;
  static constexpr int64_t kMaxQueueingDelayMs = 150;
  static constexpr float kStaticContentCriticalLossRate = 0.05f;
  static constexpr int64_t kCriticalQueueingDelayMs = 300;

  // Queueing is measured above the current route's RTT floor. Low-cost
  // refreshes keep the strict loss gate. An RTX stream can fund a spatial
  // upgrade from its post-repair budget at up to 5% loss.
  struct NetworkHealth {
    double loss_rate = 1;
    int64_t queueing_ms = INT64_MAX;
    int64_t rtt_ms = 0;  // 0 when unknown.

    bool LowDelay() const { return queueing_ms <= kMaxQueueingDelayMs; }
    bool ShortRtt() const { return rtt_ms > 0 && rtt_ms <= kShortRttMs; }
    bool Healthy(bool has_rtx = false) const {
      return LowDelay() && loss_rate >= 0 &&
             loss_rate <= (has_rtx ? kStaticContentCriticalLossRate
                                   : kStaticContentMaxLossRate);
    }
    bool Critical() const {
      return !(loss_rate <= kStaticContentCriticalLossRate) ||
             queueing_ms >= kCriticalQueueingDelayMs;
    }
  };
  static constexpr int64_t kShortRttMs = 75;

  // Desktop capture admission. A projected overrun (queue half full and the
  // recent delta already larger than the remaining frame budget) can lower the
  // encoder target instead of discarding the capture. Frames are dropped only
  // once the pacer queue itself exceeds its hard limits.
  enum class DesktopAdmissionAction { kAdmit, kPushback, kDrop };
  struct DesktopAdmission {
    static constexpr int64_t kQueueFullMs = 120;
    static constexpr int64_t kPacerLimitMs = 150;
    static constexpr int64_t kProjectedQueueMs = 60;
    static constexpr double kPushbackFactor = 0.85;
    static constexpr int64_t kConfirmationMs = 250;
    static constexpr int64_t kPushbackHoldMs = 600;
    static constexpr int64_t kDrainMs = 150;

    static DesktopAdmissionAction Decide(int64_t remaining_ms,
                                         int64_t oldest_ms,
                                         bool projected_full) {
      if (remaining_ms >= kQueueFullMs || oldest_ms >= kPacerLimitMs)
        return DesktopAdmissionAction::kDrop;
      return projected_full ? DesktopAdmissionAction::kPushback
                            : DesktopAdmissionAction::kAdmit;
    }

    // Reduce the current budget by one step, never below the encoder minimum.
    static int PushbackCeiling(int current_bps, int min_bps) {
      if (current_bps <= 0) return current_bps;
      int reduced = static_cast<int>(current_bps * kPushbackFactor);
      if (reduced >= current_bps) reduced = current_bps - 1;
      return std::max(min_bps, reduced);
    }

    // Require two adjacent admitted captures. A single large delta or
    // an idle interval must not cost a full hold period.
    void ObserveQueue(int64_t now_ms, int64_t remaining_ms,
                      DesktopAdmissionAction action) {
      if (action == DesktopAdmissionAction::kPushback) {
        if (last_overrun_ms_ >= 0 && now_ms > last_overrun_ms_ &&
            now_ms - last_overrun_ms_ <= kConfirmationMs)
          until_ms_ = now_ms + kPushbackHoldMs;
        last_overrun_ms_ = now_ms;
      } else {
        last_overrun_ms_ = -1;
      }
      if (action != DesktopAdmissionAction::kAdmit ||
          remaining_ms >= kProjectedQueueMs / 2) {
        drained_ms_ = -1;
      } else if (drained_ms_ < 0) {
        drained_ms_ = now_ms;
      } else if (now_ms - drained_ms_ >= kDrainMs) {
        until_ms_ = 0;
      }
    }

    // Price each cut against the current allocation. The connection-wide
    // pacer may have already removed part or all of this reduction.
    int LimitBudget(int budget_bps, int min_bps, int64_t now_ms,
                    double remaining_reduction) const {
      if (budget_bps <= 0 || budget_bps <= min_bps || now_ms >= until_ms_ ||
          remaining_reduction <= 0)
        return budget_bps;
      const double reduction = std::min(1.0, remaining_reduction);
      return std::max(PushbackCeiling(budget_bps, min_bps),
                      budget_bps - static_cast<int>(budget_bps * reduction));
    }

    void Reset() { *this = DesktopAdmission{}; }

   private:
    int64_t last_overrun_ms_ = -1;
    int64_t drained_ms_ = -1;
    int64_t until_ms_ = 0;
  };

  // Ignore small bandwidth-estimate movements. A spatial downgrade is only
  // useful when the mapped area is at least 20% below the current area.
  static constexpr int kMeaningfulDownscaleAreaPercent = 80;
  static constexpr int kPacerRejectionThresholdPercent = 10;
  static constexpr int kEncodeQueueDropThresholdPercent = 5;
  // A resize needs spare capacity. Apply the same loss tolerance before
  // and during a trial, counting only explicit rate-control decisions.
  static constexpr int kRateControlDropThresholdPercent = 10;
  static constexpr int kMinimumPacerAdmissionSamples = 15;
  static constexpr size_t kLowFrameRateWindowCount = 3;
  static constexpr size_t kLowFrameRateRequiredWindows = 2;
  static constexpr int kBalancedFrameRate = 30;
  static constexpr std::array<int, 14> kFrameRates = {
      5, 8, 10, 12, 15, 20, 24, 30, 45, 60, 75, 90, 120, 144};
  static constexpr int kBalancedMinimumFrameRate = 15;

  // A probe or a temporary release of the pacing limit can raise the
  // allocation for only a few frames. Bound the encoder's upward steps
  // independently of feedback frequency. Always honor cuts immediately.
  struct EncoderBudget {
    int Apply(int64_t now_ms, int available_bps) {
      if (available_bps <= 0 || applied_bps <= 0 || now_ms < last_ms ||
          now_ms - last_ms > 1000) {
        anchor_bps = std::max(0, available_bps);
        start_ms = now_ms;
      } else if (available_bps < anchor_bps || now_ms - start_ms >= 250) {
        anchor_bps = std::min(available_bps, applied_bps);
        start_ms = now_ms;
      }
      last_ms = now_ms;
      const int64_t ceiling = int64_t(anchor_bps) + std::max(1, anchor_bps / 4);
      applied_bps = static_cast<int>(std::min<int64_t>(ceiling, std::max(0, available_bps)));
      return applied_bps;
    }

   private:
    int64_t start_ms = -1;
    int64_t last_ms = -1;
    int anchor_bps = 0;
    int applied_bps = 0;
  };

  // High-detail resizes are visible to the receiver even if they fail.
  // Keep the lowest post-repair allocation over three seconds of healthy
  // delivery. Buckets make the window independent of feedback frequency.
  struct UpgradeWindow {
    static constexpr int kBootstrapPixels = 1920 * 1080;
    static constexpr int kWindowMs = 3000;
    static constexpr int kBucketMs = 250;

    void Observe(int64_t now_ms, int bps, double motion_cost) {
      if (bps <= 0 || now_ms < last_ms || now_ms - last_ms > 500)
        started_ms = -1;
      if (bps <= 0) return;
      const auto tick = now_ms / kBucketMs;
      if (started_ms < 0) {
        started_ms = now_ms;
        samples.fill({bps, motion_cost});
      } else {
        // Advance even over a missed tick, without leaving stale buckets.
        for (auto i = last_ms / kBucketMs + 1; i <= tick; ++i)
          samples[i % samples.size()] = {bps, motion_cost};
      }
      last_ms = now_ms;
      auto& current = samples[tick % samples.size()];
      current.bps = std::min(current.bps, bps);
      current.motion_cost = std::max(current.motion_cost, motion_cost);
    }

    int ConfirmedBps(int64_t now_ms, int window_ms = kWindowMs) const {
      if (started_ms < 0 || last_ms - started_ms < window_ms ||
          now_ms < last_ms || now_ms - last_ms > 500) return 0;
      const auto last = last_ms / kBucketMs;
      int bps = samples[last % samples.size()].bps;
      for (int i = 1; i <= window_ms / kBucketMs; ++i)
        bps = std::min(bps, samples[(last - i) % samples.size()].bps);
      return bps;
    }

    // Idle admission windows have no delta samples. Keep the recently
    // measured cost of scrolling for the same period as the rate floor.
    double MotionCost(double current) const {
      if (started_ms < 0) return current;
      for (const auto& sample : samples)
        current = std::max(current, sample.motion_cost);
      return current;
    }

   private:
    struct Sample {
      int bps;
      double motion_cost;
    };
    int64_t started_ms = -1;
    int64_t last_ms = -1;
    std::array<Sample, kWindowMs / kBucketMs + 1> samples{};
  };

  // The ordinary cooldown only spaces out trials. After a rollback,
  // require a sustained improvement before risking the same IDR again.
  // Allow a materially smaller step and expire the estimate as content changes.
  struct UpgradeFailure {
    void Record(int64_t now_ms, int pixels, int64_t media_bps, bool encode_overload,
                int64_t retry_ms) {
      failed_ms = now_ms;
      backoff_until_ms = retry_ms;
      failed_pixels = pixels;
      required_bps = media_bps + media_bps / 4;
      encoder_limited = encode_overload;
    }

    bool Recovered(int64_t now_ms, int confirmed_bps, int64_t retry_ms,
                   bool at_ceiling = false) const {
      // Do not release an unrelated cooldown scheduled after this trial.
      if (encoder_limited || required_bps <= 0 || retry_ms != backoff_until_ms ||
          now_ms - failed_ms < UpgradeWindow::kWindowMs) return false;
      // At the source ceiling another 25% is impossible. Keep exponential
      // spacing (3/6/12 s) for repeated failures even on a healthy path.
      return confirmed_bps >= required_bps ||
             (at_ceiling && confirmed_bps > 0 &&
              now_ms - failed_ms >= (backoff_until_ms - failed_ms) / 2);
    }

    void OnSuccess(int pixels) {
      // A successful trial at or above the failed size supersedes its
      // rate-per-pixel estimate. Smaller steps prove nothing about it.
      if (pixels >= failed_pixels) *this = {};
    }

    int Limit(int64_t now_ms, int confirmed_bps, int pixels,
              bool retry_at_ceiling = false) const {
      if (failed_pixels <= 0 || required_bps <= 0 || now_ms < failed_ms ||
          now_ms - failed_ms >= 30000) return pixels;
      // A stream already at its maximum cannot demonstrate a further 25%
      // increase. Retry at most the failed size, even when there is no
      // intermediate rung. Keep the full restriction for encoder overload.
      if (retry_at_ceiling && !encoder_limited && confirmed_bps < required_bps &&
          now_ms - failed_ms >= UpgradeWindow::kWindowMs)
        return std::min(pixels, failed_pixels);
      // Spare bandwidth cannot fix an overloaded encoder. After a network
      // failure, price any larger retry at the failed rate per pixel plus
      // headroom. A small recovery must not immediately unlock native 4K.
      const int64_t ceiling = !encoder_limited && confirmed_bps >= required_bps
          ? int64_t(failed_pixels) * confirmed_bps / required_bps
          : int64_t(failed_pixels) * kMeaningfulDownscaleAreaPercent / 100;
      return static_cast<int>(std::min<int64_t>(pixels, ceiling));
    }

   private:
    int64_t failed_ms = -1;
    int64_t backoff_until_ms = 0;
    int64_t required_bps = 0;
    int failed_pixels = 0;
    bool encoder_limited = false;
  };

  // QP thresholds use the codec's reported range, independent of any
  // tighter per-session encoder limits. Motion is priced at 30 fps.
  struct DesktopProfile {
    float upgrade_qp;
    float rollback_qp;
    float resize_qp;
    double motion_fraction;
  };

  // Optional quality floor. Sample only deltas so a costly resize IDR never
  // forces a cadence change. A missing measurement leaves the bitrate model
  // in charge, including after a hardware encoder switch.
  struct QualityFloorCadence {
    int Limit() const { return limit; }
    int Apply(int fps) const { return limit ? std::min(limit, fps) : fps; }

    void Observe(int64_t now_ms, int fps, float qp, float target) {
      if (qp < 0 || target < 0) {
        *this = {};
        return;
      }
      if (start_ms < 0 || now_ms < start_ms || now_ms - start_ms > 2000) {
        start_ms = now_ms;
        sum = 0;
        count = 0;
      }
      sum += qp;
      ++count;
      if (now_ms - start_ms < kFrameHealthWindowMs) return;
      start_ms = -1;
      if (count < 3) return;

      // Step down promptly, but leave about two QP steps of headroom
      // before raising cadence. Never raise it past another active limit.
      const double mean = sum / count;
      if (mean > target) {
        const auto rung = std::lower_bound(kFrameRates.begin(), kFrameRates.end(), fps);
        limit = rung == kFrameRates.begin() ? kFrameRates.front() : *(rung - 1);
      } else if (limit && fps >= limit && mean < target - 0.04f) {
        const auto next = std::upper_bound(kFrameRates.begin(), kFrameRates.end(), limit);
        limit = next == kFrameRates.end() ? 0 : *next;
      }
    }

   private:
    int limit = 0;
    int64_t start_ms = -1;
    double sum = 0;
    int count = 0;
  };

  // A busy high-detail screen can exhaust the entire cadence ladder while
  // its pixel budget still assumes cheap motion. Permit one spatial step
  // per episode, only after two complete windows of expensive motion.
  struct CadenceRecovery {
    static constexpr int kTargetFps = 20;
    int pressure_windows = 0;
    bool attempted = false;

    bool Observe(int fps, int quality_limit, float qp, int encoded_fps,
                 double delta_bits, int media_bps, const DesktopProfile& profile) {
      // A pause can lift the admission cap to 60 while only a caret is
      // changing. Re-arm only after real motion sustains balanced cadence,
      // or every new scroll trades away another rung of text resolution.
      if (fps >= kBalancedFrameRate && encoded_fps * 5 >= kBalancedFrameRate * 4 &&
          delta_bits > 0 && qp >= 0 && qp <= profile.upgrade_qp)
        attempted = false;
      const bool pressured = !attempted && fps == kBalancedMinimumFrameRate &&
          quality_limit == fps && qp > profile.rollback_qp &&
          encoded_fps * 5 >= fps * 4 &&
          media_bps > 0 && delta_bits * fps >= media_bps * 0.6;
      pressure_windows = pressured ? std::min(2, pressure_windows + 1) : 0;
      return pressure_windows >= 2;
    }
  };

  // Step once per completed observation window. Zero means the ordinary
  // bandwidth limit applies. Hold between the low and high QP thresholds.
  static int QualityFrameRateLimit(int current_fps, int limit, float qp,
                                   const DesktopProfile& profile, bool healthy_queues) {
    if (qp < 0) return 0;
    if (qp > profile.rollback_qp) {
      if (current_fps > kBalancedFrameRate) return kBalancedFrameRate;
      if (current_fps > 24) return 24;
      if (current_fps > 20) return 20;
      return kBalancedMinimumFrameRate;
    }
    if (limit && healthy_queues && current_fps >= limit && qp <= profile.upgrade_qp) {
      if (limit < 20) return 20;
      if (limit < 24) return 24;
      if (limit < kBalancedFrameRate) return kBalancedFrameRate;
      return 0;
    }
    return limit;
  }

  // Used for queue deadlines and diagnostics, not upgrade eligibility.
  static int ReferenceFrameRate(int configured_frame_rate) {
    return std::min(configured_frame_rate, kBalancedFrameRate);
  }

  // A spatial trial's resize IDR briefly raises QP. Let the trial's own
  // rollback threshold judge the new picture instead of letting the
  // periodic governor cut another cadence rung during the measurement.
  static bool ShouldUpdateQualityFrameRateLimit(bool screen_content,
                                                bool admission_window_updated,
                                                bool upgrade_probe_active) {
    return screen_content && admission_window_updated && !upgrade_probe_active;
  }

  // During sustained desktop motion, price an upgrade at balanced cadence.
  // Pricing the next picture at the low-cadence spatial floor can halve the
  // frame rate as soon as the resize succeeds. A quality floor governs
  // bandwidth drops, not the cadence at which a larger picture is admitted.
  static bool ShouldPreserveUpgradeCadence(
      bool high_detail_balanced_desktop, bool keyframe_recovery,
      bool quiet_probe, bool fully_funded, bool cheap_updates,
      int max_frame_rate, int source_frame_rate, bool static_content_candidate,
      int64_t encoded_bitrate_bps, int encoder_bps) {
    return high_detail_balanced_desktop && !keyframe_recovery &&
           !quiet_probe && !fully_funded && !cheap_updates &&
           max_frame_rate >= kBalancedFrameRate &&
           source_frame_rate >= kBalancedFrameRate &&
           (!static_content_candidate ||
            (encoder_bps > 0 && encoded_bitrate_bps > encoder_bps / 4));
  }

  // Price an upgrade trial's bitrate check at the balanced cadence for a
  // moving desktop too, so a size that only fits at the 15 fps spatial
  // floor does not pass merely because the low-cadence model has enough bits.
  static bool PriceUpgradeAtBalancedCadence(
      bool high_detail_balanced_desktop, bool static_content,
      int max_frame_rate, int source_frame_rate) {
    return high_detail_balanced_desktop && !static_content &&
           max_frame_rate >= kBalancedFrameRate &&
           source_frame_rate >= kBalancedFrameRate;
  }

  // A larger picture is only an upgrade if the stream can keep up with
  // the source cadence after resizing. Quiet or stationary desktops have
  // nothing to preserve; for moving content require at least 90% of the
  // balanced cadence (or of a slower source, when it cannot offer more).
  // The tolerance absorbs one frame of rounding in a short probe window
  // without accepting a deliberate step down the cadence ladder.
  static bool ProbeMaintainsCadence(int max_frame_rate, int probe_frame_rate,
                                    int source_frame_rate,
                                    bool static_or_quiet) {
    if (static_or_quiet || source_frame_rate <= 0) return true;
    const int required =
        std::min(ReferenceFrameRate(max_frame_rate), source_frame_rate);
    return probe_frame_rate * 10 >= required * 9;
  }

  static int FrameRateForWindow(uint64_t frames, int64_t duration_ms) {
    if (duration_ms <= 0) return 0;
    return static_cast<int>((frames * 1000 + duration_ms / 2) / duration_ms);
  }

  static size_t CountLowFrameRateWindows(
      int configured_frame_rate,
      const std::array<int, kLowFrameRateWindowCount>& frame_rates,
      size_t valid_window_count) {
    const size_t count =
        valid_window_count < frame_rates.size() ? valid_window_count
                                                 : frame_rates.size();
    const int minimum_frame_rate =
        ReferenceFrameRate(configured_frame_rate);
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
      size_t valid_window_count) {
    return valid_window_count >= kLowFrameRateWindowCount &&
           CountLowFrameRateWindows(configured_frame_rate, frame_rates,
                                    valid_window_count) >= kLowFrameRateRequiredWindows;
  }

  static FrameHealthSignals EvaluateFrameHealth(
      int configured_frame_rate, bool encoded_frame_rate_persistently_low,
      bool admission_metrics_ready, int capture_frame_rate,
      uint64_t capture_samples, uint64_t pacer_rejected_samples,
      uint64_t encode_queue_dropped_samples, uint64_t rate_control_drops) {
    const int minimum_frame_rate =
        ReferenceFrameRate(configured_frame_rate);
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
    signals.rate_control_drop_high =
        admission_metrics_ready &&
        capture_samples >= kMinimumPacerAdmissionSamples &&
        rate_control_drops * 100 >=
            capture_samples * kRateControlDropThresholdPercent;
    return signals;
  }

  static bool IsFrameHealthPressureSustained(int64_t now_ms,
                                             int64_t pressure_since_ms) {
    return pressure_since_ms > 0 && now_ms >= pressure_since_ms &&
           now_ms - pressure_since_ms >= kFrameHealthSustainMs;
  }

  // A caret or small animation can keep a quiet page above the 1-2 fps
  // still-image threshold. Count two low-rate windows instead of waiting
  // for another full motion window. A burst must fit 100 ms of media.
  static bool CanProbeQuietDesktop(int previous_fps, int capture_fps, int encoded_fps,
                                   int media_bps, int encoded_bps, size_t largest_delta) {
    return previous_fps > 0 && previous_fps <= 10 &&
           capture_fps > 2 && capture_fps <= 10 && encoded_fps == capture_fps &&
           media_bps > 0 && encoded_bps > 0 && encoded_bps < media_bps / 4 &&
           largest_delta > 0 && largest_delta <= static_cast<size_t>(media_bps / 80);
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

  // An integer reduction keeps scrolling glyphs on a repeating sampling
  // grid. Prefer it only within the existing resize hysteresis, and only
  // when it still makes a meaningful improvement over the current picture.
  static std::pair<int, int> PreferIntegerScale(
      int source_width, int source_height, int64_t current_pixels,
      int width, int height, int64_t max_pixels) {
    const int64_t proposed = int64_t(width) * height;
    if (proposed <= current_pixels || proposed > max_pixels) return {width, height};
    for (int divisor : {2, 3, 4}) {
      if (source_width % (2 * divisor) || source_height % (2 * divisor))
        continue;
      const int w = source_width / divisor, h = source_height / divisor;
      const int64_t pixels = int64_t(w) * h;
      if (pixels <= max_pixels &&
          IsMeaningfulBandwidthDownscale(pixels, current_pixels) &&
          !IsMeaningfulBandwidthDownscale(std::max(pixels, proposed),
                                          std::min(pixels, proposed)))
        return {w, h};
    }
    return {width, height};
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
