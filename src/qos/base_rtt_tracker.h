/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _BASE_RTT_TRACKER_H_
#define _BASE_RTT_TRACKER_H_

#include <algorithm>
#include <cstdint>

namespace minirtc {

// Windowed minimum of the transport RTT: the propagation delay of the current
// route. The part of an RTT sample above this floor is queueing.
//
// Keep propagation delay out of resolution and quality gates. The absolute
// RTT still determines how long retransmission and repair can take.
class BaseRttTracker {
 public:
  // Two consecutive windows: the floor follows a route change within 30 s
  // and persistent bufferbloat cannot hide in it for less than 15 s.
  static constexpr int64_t kWindowMs = 15000;

  void Update(int64_t now_ms, int64_t rtt_ms) {
    if (rtt_ms <= 0 || now_ms < 0) return;
    if (window_start_ms_ < 0 || now_ms < last_sample_ms_) {
      Reset();
      window_start_ms_ = now_ms;
    } else if (now_ms - window_start_ms_ >= kWindowMs) {
      // A window without samples cannot vouch for an older floor.
      previous_min_ms_ = now_ms - window_start_ms_ >= 2 * kWindowMs
                             ? -1 : current_min_ms_;
      current_min_ms_ = -1;
      window_start_ms_ = now_ms;
    }
    last_sample_ms_ = now_ms;
    current_min_ms_ =
        current_min_ms_ < 0 ? rtt_ms : std::min(current_min_ms_, rtt_ms);
  }

  // -1 until the first sample.
  int64_t BaseRttMs() const {
    if (current_min_ms_ < 0) return previous_min_ms_;
    if (previous_min_ms_ < 0) return current_min_ms_;
    return std::min(current_min_ms_, previous_min_ms_);
  }

  // Queueing delay of `rtt_ms` above the route floor. Without a floor the
  // whole RTT counts, which keeps the previous conservative behavior.
  int64_t QueueingDelayMs(int64_t rtt_ms) const {
    const int64_t base = BaseRttMs();
    if (rtt_ms <= 0) return 0;
    return base < 0 ? rtt_ms : std::max<int64_t>(0, rtt_ms - base);
  }

  void Reset() {
    last_sample_ms_ = -1;
    window_start_ms_ = -1;
    current_min_ms_ = -1;
    previous_min_ms_ = -1;
  }

 private:
  int64_t last_sample_ms_ = -1;
  int64_t window_start_ms_ = -1;
  int64_t current_min_ms_ = -1;
  int64_t previous_min_ms_ = -1;
};

}  // namespace minirtc

#endif
