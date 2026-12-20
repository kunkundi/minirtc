/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_PLAYOUT_TIMING_H_
#define _VIDEO_PLAYOUT_TIMING_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace minirtc {

// Shared by video receivers on one connection. The input path never takes
// a receiver lock. Keep the return path clear through the remote response.
struct VideoPlayoutControl {
  std::atomic<bool> enabled{false};
  std::atomic<int64_t> bypass_until_ms{0};

  void OnData(const std::string& channel, int64_t now_ms) {
    if (Enabled() && (channel == "mouse" || channel == "keyboard"))
      bypass_until_ms.store(now_ms + 750);
  }

  bool Enabled() const { return enabled.load(); }

  bool Bypassing(int64_t now_ms) const {
    return Enabled() && now_ms < bypass_until_ms.load();
  }

  bool Active(int64_t now_ms) const {
    return Enabled() && now_ms >= bypass_until_ms.load();
  }
};

// Per stream, in presentation order. Estimate transit jitter from completed
// frames. Use the existing pending-frame queue so no decoded/native buffer
// is retained, and do not add delay to a late frame or a recovery burst.
class VideoPlayoutTiming {
 public:
  static constexpr int64_t kMaxDelayMs = 50;

  void Reset() {
    count_ = next_ = 0;
    last_capture_ms_ = -1;
  }

  int64_t DelayMs(int64_t capture_ms, int64_t arrival_ms) {
    if (capture_ms <= 0 || arrival_ms < capture_ms) {
      Reset();
      return 0;
    }
    if (capture_ms <= last_capture_ms_ || capture_ms - last_capture_ms_ > 250)
      Reset();
    last_capture_ms_ = capture_ms;
    const auto transit = arrival_ms - capture_ms;
    samples_[next_] = transit;
    next_ = (next_ + 1) % samples_.size();
    count_ = std::min(count_ + 1, samples_.size());
    if (count_ < 12) return 0;

    auto copy = samples_;
    const auto end = copy.begin() + count_;
    const auto floor = *std::min_element(copy.begin(), end);
    const auto p95 = copy.begin() + (95 * count_ - 1) / 100;
    std::nth_element(copy.begin(), p95, end);
    if (*p95 - floor < 8) return 0;
    const auto target = std::min(*p95, floor + kMaxDelayMs);
    return std::max<int64_t>(0, target - transit);
  }

 private:
  std::array<int64_t, 60> samples_{};
  size_t count_ = 0;
  size_t next_ = 0;
  int64_t last_capture_ms_ = -1;
};

}  // namespace minirtc

#endif
