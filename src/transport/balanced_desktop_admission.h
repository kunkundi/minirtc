/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-29
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _BALANCED_DESKTOP_ADMISSION_H_
#define _BALANCED_DESKTOP_ADMISSION_H_

#include <algorithm>
#include <cstdint>

#include "../media/resolution_adapter/video_adaptation_policy.h"

namespace minirtc {

// Per desktop stream. The budget decides what fits. Only sustained evidence
// from this stream and route can raise the cadence above the spatial baseline.
class BalancedDesktopAdmission {
 public:
  static constexpr int kBaseFps = VideoAdaptationPolicy::kBalancedFrameRate;
  static constexpr int kMaxFps = 60;
  static constexpr int kUpgradeQueueMs = 40;
  static constexpr int kBackOffQueueMs = 80;
  enum class Health { kClean, kHold, kBackOff };

  int Update(int64_t now_ms, int configured_fps, int budget_fps, Health health,
             uint64_t dropped_frames) {
    const int limit = std::min(configured_fps, kMaxFps);
    const int base = std::min(limit, kBaseFps);
    if (last_ms_ < 0 || now_ms < last_ms_ || now_ms - last_ms_ >= kMaxSampleGapMs) {
      started_ms_ = now_ms;
      healthy_since_ms_ = -1;
      cooldown_until_ms_ = now_ms;
      fps_ = base;
    }
    last_ms_ = now_ms;
    const bool dropped = dropped_frames != last_drops_;
    last_drops_ = dropped_frames;

    // Withdraw unaffordable rates immediately. The budget already includes
    // the margin for keeping an existing rung through small rate changes.
    fps_ = std::min({std::max(fps_, base), limit, budget_fps});
    if (health == Health::kBackOff) {
      cooldown_until_ms_ = now_ms + kCooldownMs;
      fps_ = std::min(fps_, base);
    }
    const int next = std::min(limit, fps_ < 45 ? 45 : kMaxFps);
    if (health != Health::kClean || dropped || now_ms < cooldown_until_ms_ ||
        next <= fps_ || budget_fps < next) {
      healthy_since_ms_ = -1;
    } else {
      if (healthy_since_ms_ < 0) healthy_since_ms_ = now_ms;
      // The last two seconds of startup can count towards the first step.
      if (now_ms - started_ms_ >= kStartupMs &&
          now_ms - healthy_since_ms_ >= kStepMs) {
        fps_ = next;
        healthy_since_ms_ = -1;
      }
    }
    return fps_;
  }

 private:
  static constexpr int64_t kMaxSampleGapMs = 1000;
  static constexpr int64_t kStartupMs = 5000;
  static constexpr int64_t kStepMs = 2000;
  static constexpr int64_t kCooldownMs = 3000;
  int fps_ = kBaseFps;
  int64_t started_ms_ = 0;
  int64_t last_ms_ = -1;
  int64_t healthy_since_ms_ = -1;
  int64_t cooldown_until_ms_ = 0;
  uint64_t last_drops_ = 0;
};

}  // namespace minirtc

#endif
