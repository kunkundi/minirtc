/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_FRAME_CADENCE_H_
#define _VIDEO_FRAME_CADENCE_H_

#include <cstdint>

namespace minirtc {

// Per-stream capture admission. Keep phase across small capture jitter, but
// do not accumulate a burst of overdue frames after capture pauses.
class VideoFrameCadence {
 public:
  bool Accept(int64_t now_us, int frame_rate, bool allow_idle_update = false) {
    const int64_t interval_us = 1000000 / frame_rate;
    // Rebase a rate change on the last admitted frame in both directions.
    const int64_t due_us = last_interval_us_ && interval_us != last_interval_us_
                               ? last_frame_us_ + interval_us
                               : next_frame_us_;
    if (last_interval_us_ && now_us <= last_frame_us_) return false;
    const auto gap_us = now_us - last_input_us_;
    last_input_us_ = now_us;
    if (now_us + 1000 < due_us) {
      // Windows repeats the last desktop change after 67 ms. At low FPS
      // both captures can miss the same slot. Advance that slot once after
      // motion, retaining its original due time so the next slot is paid for.
      const bool advance = allow_idle_update && frame_rate < 15 && skipped_motion_ &&
                           gap_us >= 45000 && gap_us <= 250000 &&
                           due_us - now_us < interval_us;
      skipped_motion_ = gap_us > 0 && gap_us < 45000;
      if (!advance) return false;
    }
    skipped_motion_ = false;
    last_frame_us_ = now_us;
    last_interval_us_ = interval_us;
    // A 30 fps source feeding a 24 fps sink can arrive 3/4 of a period
    // late. Preserve the phase unless a whole output slot was missed.
    next_frame_us_ = (due_us == 0 || now_us - due_us >= interval_us
                          ? now_us : due_us) + interval_us;
    return true;
  }

 private:
  int64_t last_input_us_ = 0;
  bool skipped_motion_ = false;
  int64_t last_frame_us_ = 0;
  int64_t last_interval_us_ = 0;
  int64_t next_frame_us_ = 0;
};

}  // namespace minirtc

#endif
