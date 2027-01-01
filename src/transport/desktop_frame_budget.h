/*
 * @Author: DI JUNKUN
 * @Date: 2027-01-02
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DESKTOP_FRAME_BUDGET_H_
#define _DESKTOP_FRAME_BUDGET_H_

#include <algorithm>
#include <cstdint>

#include "encoded_frame.h"
#include "resolution_adapter/video_adaptation_policy.h"

namespace minirtc {

// Cost of a live desktop delta at the encoder's current quality. Count
// bytes per picture, since dropping inputs can hide overshoot in bits/s.
class DesktopFrameBudget {
 public:
  // Record activity before cadence or rate drops. Under heavy load the
  // encoder can produce fewer than two pictures per second on a busy screen.
  void OnCapture(int64_t now_ms) {
    if (last_capture_ms_ >= 0 &&
        (now_ms < last_capture_ms_ || now_ms - last_capture_ms_ > kIdleMs))
      Reset();
    last_capture_ms_ = now_ms;
  }

  void Observe(const EncodedFrame& frame, int64_t now_ms, int fps, int media_bps) {
    if (frame.FrameType() == VideoFrameType::kVideoFrameKey) {
      Reset();
      return;
    }
    if (!frame.Size()) return;
    // A busy screen can take over two seconds to pay for one delta.
    // Expire its cadence estimate without losing the evidence of overload.
    if (Stale(now_ms)) {
      sum_bits_ = largest_bits_ = delta_bits_ = 0;
      count_ = limited_ = 0;
    }
    const auto bits = int64_t(frame.Size()) * 8;
    const auto& quality = frame.QualityStats();
    // At 5 fps scrolling text can move beyond the motion search range.
    // Don't let those large deltas pin the stream at 5 fps after a large
    // allocation increase. Restore the normal QP before repricing motion.
    if (relaxed_qp_ && media_bps >= 2LL * relaxed_bps_) {
      if (recovery_ms_ < 0) recovery_ms_ = now_ms;
      if (now_ms - recovery_ms_ >= 200) Reset();
      return;
    }
    last_ms_ = now_ms;
    if (!count_) start_ms_ = now_ms;
    sum_bits_ += bits;
    largest_bits_ = std::max(largest_bits_, bits);
    AdjustQp(quality, bits, fps, media_bps, now_ms);
    if (quality.is_average_qp && quality.at_qp_limit) ++limited_;
    ++count_;
    if (count_ < 3 || now_ms - start_ms_ < 200) return;

    // A single scene change must not lower cadence. At a sustained QP
    // ceiling leave room for variation. Drivers without reliable QP still
    // participate through the measured cost.
    delta_bits_ = (sum_bits_ - largest_bits_) / (count_ - 1);
    if (2 * limited_ >= count_) delta_bits_ += delta_bits_ / 10;
    sum_bits_ = largest_bits_ = 0;
    count_ = limited_ = 0;
  }

  int64_t BitsPerFrame(int64_t now_ms) const {
    return Stale(now_ms) ? 0 : delta_bits_;
  }

  int MaxQp() const { return relaxed_qp_; }

  // Spend recovered bandwidth on detail before stepping up the FPS ladder.
  int LimitFrameRate(int fps) const {
    return relaxed_qp_ ? std::min(fps, kFloorFps) : fps;
  }

  void Reset() { *this = {}; }

 private:
  void AdjustQp(const EncoderQualityStats& quality, int64_t bits, int fps,
                int media_bps, int64_t now_ms) {
    const int target = quality.desktop_qp.preferred;
    if (!target || media_bps <= 0 || fps <= 0) {
      relaxed_qp_ = over_budget_ = 0;
      recovery_ms_ = -1;
      return;
    }
    const int64_t cost = bits * fps;
    // Count only live deltas at the cadence floor. The dropper can make
    // output bits/s look affordable while each picture is far too large.
    if (fps <= kFloorFps && quality.at_qp_limit &&
        cost * 10 > int64_t(media_bps) * 11) {
      recovery_ms_ = -1;
      if (++over_budget_ >= 2) {
        const int step = cost > 2LL * media_bps ? 8 : 4;
        relaxed_qp_ = std::min(quality.desktop_qp.maximum,
                               std::max(target, relaxed_qp_) + step);
        relaxed_bps_ = media_bps;
        over_budget_ = 0;
      }
      return;
    }
    over_budget_ = 0;
    if (!relaxed_qp_) return;

    if (cost * 4 > 3LL * media_bps) {
      recovery_ms_ = -1;
      return;
    }
    if (recovery_ms_ < 0) recovery_ms_ = now_ms;
    if (now_ms - recovery_ms_ < 1000) return;
    relaxed_qp_ -= 2;
    if (relaxed_qp_ <= target) relaxed_qp_ = 0;
    recovery_ms_ = now_ms;
  }

  bool Stale(int64_t now_ms) const {
    return now_ms < last_ms_ || now_ms - last_ms_ > 2000 ||
           now_ms - std::max(last_ms_, last_capture_ms_) > kIdleMs;
  }

  static constexpr int kIdleMs = 500;
  static constexpr int kFloorFps = VideoAdaptationPolicy::kQualityFrameRateFloor;
  int relaxed_qp_ = 0;
  int relaxed_bps_ = 0;
  int over_budget_ = 0;
  int64_t recovery_ms_ = -1;
  int64_t last_capture_ms_ = -1;
  int64_t last_ms_ = -1;
  int64_t start_ms_ = 0;
  int64_t sum_bits_ = 0;
  int64_t largest_bits_ = 0;
  int64_t delta_bits_ = 0;
  int count_ = 0;
  int limited_ = 0;
};

}  // namespace minirtc

#endif
