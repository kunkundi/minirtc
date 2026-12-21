/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-21
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NETWORK_THREAD_H_
#define _NETWORK_THREAD_H_

#include <array>
#include <cstddef>
#include <cstdint>

namespace minirtc {

// Call once on entry to a dedicated network thread, never on a shared worker.
void SetCurrentNetworkThreadPriority(const char* name);

// Thread-local samples of timer dispatch, including time spent in other work
// on the same event loop. Both timestamps must use the same monotonic clock.
class NetworkWakeupStats {
 public:
  explicit NetworkWakeupStats(const char* name);
  ~NetworkWakeupStats();

  bool enabled() const { return enabled_; }
  void Record(int64_t deadline_us, int64_t now_us);

 private:
  void Report();

  const char* name_;
  const bool enabled_;
  std::array<int64_t, 512> samples_;
  size_t count_ = 0;
  int64_t report_at_us_ = 0;
  int64_t sum_us_ = 0;
  int64_t max_us_ = 0;
  int64_t max_deadline_us_ = 0;
};

}  // namespace minirtc

#endif
