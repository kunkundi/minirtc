/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-18
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _BITRATE_ALLOCATOR_H_
#define _BITRATE_ALLOCATOR_H_

#include <cstdint>
#include <limits>
#include <vector>

namespace minirtc {

// One allocation per connection update. All rates include transport overhead
// and protection. Callers retain ownership of the active streams.
class BitrateAllocator {
 public:
  struct Stream {
    int min_bps = 0;  // Admission cost in wire bits per second.
    int max_bps = std::numeric_limits<int>::max();  // Zero disables the stream.
    int weight = 1;  // Relative share above the minimum.
    int allocated_bps = 0;
    bool paused = false;  // Persist across ticks to avoid toggling on recovery.
  };

  // Other traffic includes measured audio, control and the file reservation.
  // The guaranteed audio reserve is already included in that total.
  static int64_t VideoBudget(int64_t target_bps, int64_t audio_reserve_bps,
                             int64_t other_bps, int video_limit_bps);

  // Pass each active stream once. Updates allocated_bps and reorders the list.
  static void Allocate(int64_t budget_bps, std::vector<Stream*>& streams);
};

}  // namespace minirtc

#endif
