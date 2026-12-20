/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-18
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PACING_POLICY_H_
#define _PACING_POLICY_H_

#include <algorithm>
#include <cstdint>

#include "api/units/data_rate.h"
#include "api/units/time_delta.h"

namespace minirtc::webrtc {

// Deduct the receiver's RFC 8888 feedback wait. Allow for ATO quantization,
// but never interpret missing or inconsistent timing as an empty queue.
inline TimeDelta ComputeWireRtt(
    TimeDelta feedback_rtt, TimeDelta arrival_time_offset) {
  constexpr auto kMaxAtoOvershootTolerance = TimeDelta::Millis(2);
  if (!feedback_rtt.IsFinite() || feedback_rtt < TimeDelta::Zero() ||
      !arrival_time_offset.IsFinite() ||
      arrival_time_offset < TimeDelta::Zero() ||
      arrival_time_offset - feedback_rtt > kMaxAtoOvershootTolerance) {
    return TimeDelta::PlusInfinity();
  }
  return std::max(TimeDelta::Zero(),
                  feedback_rtt - arrival_time_offset);
}

// Leave room for variable frame sizes. During recovery, reduce the
// headroom in proportion to the current estimate, including on fast paths.
inline DataRate ComputePacingRate(DataRate target, bool recovering,
                                  bool burst_hold, uint8_t fraction_loss) {
  if (!recovering) return target * 2.5;
  if (burst_hold) return target;
  return target * (fraction_loss >= 25 ? 1.25 : 1.5);
}

}  // namespace minirtc::webrtc

#endif
