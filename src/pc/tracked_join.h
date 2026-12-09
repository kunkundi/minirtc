/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _TRACKED_JOIN_H_
#define _TRACKED_JOIN_H_

#include <chrono>
#include <string>

#include "minirtc.h"

namespace minirtc {

// All transitions are serialized by PeerConnection::signal_status_mutex_.
struct TrackedJoin {
  using Clock = std::chrono::steady_clock;
  using Phase = MiniRtcJoinProgress;

  uint64_t id = 0;
  std::string target;
  Clock::time_point deadline{};
  Phase phase = Phase::Unknown;
  bool submitted = false;
  Clock::time_point started{};

  bool WaitingForOffer() const {
    return phase == Phase::Submitted || phase == Phase::Received;
  }

  bool Waiting() const {
    return phase == Phase::WaitingForLogin || WaitingForOffer();
  }

  int64_t ElapsedMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
  }

  bool AcceptsOffer(const std::string& remote, Clock::time_point now = Clock::now()) {
    Poll(now);
    return !id || (target == remote && (WaitingForOffer() || phase == Phase::Negotiating));
  }

  Phase Poll(Clock::time_point now = Clock::now()) {
    if (now >= deadline) {
      if (phase == Phase::WaitingForLogin) phase = Phase::LoginTimeout;
      else if (phase == Phase::Submitted) phase = Phase::ResponseTimeout;
      else if (phase == Phase::Received) phase = Phase::ReceivedTimeout;
    }
    return phase;
  }
};

}  // namespace minirtc

#endif
