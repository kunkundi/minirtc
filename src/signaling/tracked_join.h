/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _TRACKED_JOIN_H_
#define _TRACKED_JOIN_H_

#include <chrono>
#include <string>

#include "minirtc_types.h"

namespace minirtc {

// All transitions are serialized by the session signaling mutex.
struct TrackedJoin {
  using Clock = std::chrono::steady_clock;

  uint64_t id = 0;
  std::string target;
  Clock::time_point deadline{};
  MiniRtcJoinProgress phase = MiniRtcJoinProgressUnknown;
  bool submitted = false;
  Clock::time_point started{};

  bool WaitingForOffer() const {
    return phase == MiniRtcJoinProgressSubmitted || phase == MiniRtcJoinProgressReceived;
  }

  bool Waiting() const {
    return phase == MiniRtcJoinProgressWaitingForLogin || WaitingForOffer();
  }

  int64_t ElapsedMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
  }

  bool AcceptsOffer(const std::string& remote, Clock::time_point now = Clock::now()) {
    Poll(now);
    return !id || (target == remote && (WaitingForOffer() || phase == MiniRtcJoinProgressNegotiating));
  }

  MiniRtcJoinProgress Poll(Clock::time_point now = Clock::now()) {
    if (now >= deadline) {
      if (phase == MiniRtcJoinProgressWaitingForLogin) phase = MiniRtcJoinProgressLoginTimeout;
      else if (phase == MiniRtcJoinProgressSubmitted) phase = MiniRtcJoinProgressResponseTimeout;
      else if (phase == MiniRtcJoinProgressReceived) phase = MiniRtcJoinProgressReceivedTimeout;
    }
    return phase;
  }
};

}  // namespace minirtc

#endif
