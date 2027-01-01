#ifndef MINIRTC_DESKTOP_QUALITY_POLICY_H_
#define MINIRTC_DESKTOP_QUALITY_POLICY_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace minirtc {

// Per-stream, under the sender lock. Spend more of the existing encoder
// budget on each picture without overriding the codec's own rate control.
class DesktopQualityPolicy {
 public:
  struct DetailPlan {
    int delay_ms;
    int attempts;
  };

  // A 67 ms final capture may miss admission at 5-9 fps. Allow the first
  // idle capture after motion, never a chain of one-second keepalives.
  // Any newer capture still invalidates the retained picture.
  static std::optional<DetailPlan> PlanDetail(int fps, int64_t gap_ms,
                                              bool after_motion, bool quality_first) {
    if (gap_ms < 45 || gap_ms > 1250) return std::nullopt;
    if (fps >= 10 && gap_ms <= 250) return DetailPlan{100, 2};
    if (!quality_first || fps < 5 || fps >= 10 || (gap_ms > 250 && !after_motion))
      return std::nullopt;
    return DetailPlan{(1000 + fps - 1) / fps, 1};
  }

  static bool FreshFeedback(int64_t now_ms, int64_t feedback_ms) {
    return feedback_ms >= 0 && now_ms >= feedback_ms && now_ms - feedback_ms <= 1800;
  }

  // A queued normal attempt (even its last repeat) must not turn into a
  // low-rate attempt, or vice versa, when the allocation changes.
  static bool DetailStillValid(int fps, int delay_ms, bool fresh_feedback) {
    if (fps >= 10) return delay_ms == 100;
    return fps >= 5 && fresh_feedback && delay_ms == (1000 + fps - 1) / fps;
  }

  // Only real delta pictures contribute. An IDR, detail repeat or a single
  // expensive update followed by silence is not sustained motion.
  void OnDelta(int64_t now_ms, size_t bytes, bool high_qp) {
    if (!bytes) return;
    if (Stale(now_ms)) Reset();
    const double bits = bytes * 8.0;
    mean_bits_ = last_ms_ < 0 ? bits : (3 * mean_bits_ + bits) / 4;
    last_ms_ = now_ms;
    high_qp_ = high_qp;
  }

  int LimitFrameRate(int64_t now_ms, int budget_bps, int baseline_fps,
                     bool congested) {
    if (budget_bps <= 0 || baseline_fps <= 0 || Stale(now_ms)) {
      Reset();
      return baseline_fps;
    }
    // Evaluate the cadence actually requested, not the uncapped rate.
    // Larger pictures after a reduction should not force another reduction.
    const int fps = cap_ ? std::min(cap_, baseline_fps) : baseline_fps;
    const double load = mean_bits_ * fps / budget_bps;
    const bool strained = high_qp_ || congested;
    const bool pressure = load >= (strained ? 0.8 : 1.15);
    const bool severe = congested && load >= 1.25;
    // Reserve more headroom at the QP ceiling or under network pressure.
    const double affordable = (strained ? 0.70 : 0.90) * budget_bps / mean_bits_;
    // Advance timers only on new output, never on repeated allocation ticks.
    if (!severe) severe_since_ = -1;
    if (pressure) {
      clear_since_ = -1;
      if (pressure_since_ < 0) pressure_since_ = last_ms_;
      if (severe && severe_since_ < 0) severe_since_ = last_ms_;
      const auto elapsed = last_ms_ - pressure_since_;
      if (severe && last_ms_ - severe_since_ >= 400) {
        cap_ = 5;
      } else if (elapsed >= 800) {
        // On a clear path retain normal detail refresh opportunities. The
        // original bandwidth ladder can still select a lower cadence.
        const int floor = congested ? 5 : 10;
        if (fps > floor)
          cap_ = std::max(floor, std::min(fps, static_cast<int>(affordable)));
        pressure_since_ = last_ms_;
      } else if (elapsed >= 300) {
        const int limit = congested ? 12 : 15;
        if (fps > limit) cap_ = limit;
      }
    } else {
      pressure_since_ = severe_since_ = -1;
      // Releasing the entire cap on a fixed link would immediately recreate
      // the overload. Only restore cadence that the new pictures can afford.
      if (!cap_ || affordable < cap_ + 1) {
        clear_since_ = -1;
      } else {
        if (clear_since_ < 0) clear_since_ = last_ms_;
        if (last_ms_ - clear_since_ >= 3000) {
          cap_ = affordable >= baseline_fps ? 0 : static_cast<int>(affordable);
          clear_since_ = -1;
        }
      }
    }
    return cap_ ? std::min(baseline_fps, cap_) : baseline_fps;
  }

  void Reset() { *this = {}; }

 private:
  bool Stale(int64_t now_ms) const {
    // Do not extrapolate an isolated edit or a blinking caret at motion FPS.
    return last_ms_ < 0 || now_ms < last_ms_ || now_ms - last_ms_ > 400;
  }

  int64_t last_ms_ = -1;
  int64_t pressure_since_ = -1;
  int64_t severe_since_ = -1;
  int64_t clear_since_ = -1;
  double mean_bits_ = 0;
  bool high_qp_ = false;
  int cap_ = 0;
};

}  // namespace minirtc

#endif  // MINIRTC_DESKTOP_QUALITY_POLICY_H_
