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
  bool Accept(int64_t now_us, int frame_rate) {
    const int64_t interval_us = 1000000 / frame_rate;
    // Rebase a rate change on the last admitted frame in both directions.
    const int64_t due_us = last_interval_us_ && interval_us != last_interval_us_
                               ? last_frame_us_ + interval_us
                               : next_frame_us_;
    if (now_us + 1000 < due_us || (last_interval_us_ && now_us <= last_frame_us_))
      return false;
    last_frame_us_ = now_us;
    last_interval_us_ = interval_us;
    // A 30 fps source feeding a 24 fps sink can arrive 3/4 of a period
    // late. Preserve the phase unless a whole output slot was missed.
    next_frame_us_ = (due_us == 0 || now_us - due_us >= interval_us
                          ? now_us : due_us) + interval_us;
    return true;
  }

 private:
  int64_t last_frame_us_ = 0;
  int64_t last_interval_us_ = 0;
  int64_t next_frame_us_ = 0;
};

}  // namespace minirtc

#endif
