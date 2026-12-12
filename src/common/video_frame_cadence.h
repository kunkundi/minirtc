/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_FRAME_CADENCE_H_
#define _VIDEO_FRAME_CADENCE_H_

#include <algorithm>
#include <cstdint>

namespace minirtc {

// Per-stream capture admission. Keep phase across small capture jitter, but
// do not accumulate a burst of overdue frames after capture pauses.
class VideoFrameCadence {
 public:
  bool Accept(int64_t now_us, int frame_rate) {
    const int64_t interval_us = 1000000 / frame_rate;
    // On recovery from 5 fps the old deadline can still be 200 ms away.
    // Rebase on the last admitted frame so switching rates cannot cause a burst.
    const int64_t due_us = interval_us < last_interval_us_
                               ? last_frame_us_ + interval_us
                               : next_frame_us_;
    if (now_us + 1000 < due_us) return false;
    last_frame_us_ = now_us;
    last_interval_us_ = interval_us;
    next_frame_us_ =
        due_us == 0
            ? now_us + interval_us
            : std::max(due_us + interval_us, now_us + interval_us / 2);
    return true;
  }

 private:
  int64_t last_frame_us_ = 0;
  int64_t last_interval_us_ = 0;
  int64_t next_frame_us_ = 0;
};

}  // namespace minirtc

#endif
