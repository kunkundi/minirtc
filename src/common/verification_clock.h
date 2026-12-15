/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VERIFICATION_CLOCK_H_
#define _VERIFICATION_CLOCK_H_

#include <atomic>
#include <cstdint>
#include <ctime>
#include <limits>

#include "minirtc.h"

namespace minirtc {

inline std::atomic<MiniRtcVerificationClock> verification_clock{nullptr};

struct VerificationTime {
  int64_t earliest = 0;
  int64_t latest = 0;

  bool Read(MiniRtcVerificationClock clock) {
    return clock && clock(&earliest, &latest) && earliest > 0 &&
           earliest <= latest && latest <= (std::numeric_limits<time_t>::max)() &&
           latest < INT64_MAX - 5;
  }
};

}  // namespace minirtc

#endif
