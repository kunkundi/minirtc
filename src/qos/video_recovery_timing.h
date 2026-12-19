/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_RECOVERY_TIMING_H_
#define _VIDEO_RECOVERY_TIMING_H_

#include <algorithm>
#include <cstdint>

namespace minirtc {
namespace video_recovery {

constexpr int64_t kDecodeOutputTimeoutMs = 2000;
// Shortest repair window, used on low-RTT paths and before an RTT sample.
constexpr int64_t kRtxLifetimeMs = 1000;
// Longest repair window. The sender keeps every packet repairable for this
// long so that the receiver alone decides, from its own RTT, when to stop.
constexpr int64_t kMaxRtxLifetimeMs = 2500;
constexpr int64_t kDeltaAssemblyLimitMs = 1500;
constexpr int64_t kKeyframeAssemblyLimitMs = 5000;

// Reserve four attempts and the final reply on 200-500 ms paths. The
// receiver shortens the last backoff when the upper bound takes effect.
constexpr int64_t RtxLifetimeMs(int64_t rtt_ms) {
  return std::clamp<int64_t>(5 * rtt_ms + 300, kRtxLifetimeMs,
                             kMaxRtxLifetimeMs);
}

// `successful_nack_count` is the number of successful NACK transmissions for
// one missing packet.  Once an RTT sample exists, keep the early recovery
// attempts close together: a 1x/1x/2x schedule gives a lossy TURN path four
// transmission opportunities before the frame recovery deadline.  Capping at
// 2x RTT keeps the later duplicate-request rate bounded.
constexpr int NackRetryRttMultiplier(bool has_rtt_sample,
                                     int successful_nack_count) {
  if (successful_nack_count <= 0) {
    return 1;
  }
  if (has_rtt_sample) {
    return successful_nack_count <= 2 ? 1 : 2;
  }

  // Before a Karn-safe RTT sample exists, preserve the conservative bootstrap
  // behavior based on the 100 ms default RTT.
  const int backoff_shift = std::min(successful_nack_count, 3);
  return 1 << backoff_shift;
}

constexpr int64_t SoftFrameRecoveryDeadlineMs(int64_t rtt_ms) {
  return std::clamp<int64_t>(2 * rtt_ms + 30, 100, 500);
}

constexpr int64_t SoftFirConfirmationDelayMs(int64_t rtt_ms) {
  // A soft deadline is an early warning, not proof that recovery has failed.
  // Leave enough time for the next aggressive NACK/RTX exchange to complete
  // before requesting a large key frame.  Bound the delay so low-RTT paths do
  // not emit FIR for a packet that was already in flight, while high-RTT paths
  // still retain useful time before the hard deadline.
  return std::clamp<int64_t>(rtt_ms, 30, 150);
}

constexpr int64_t HardFrameRecoveryDeadlineMs(int64_t rtt_ms) {
  // The measured-RTT retry schedule sends at approximately 0x, 1x, 2x and 4x
  // RTT.  Reserve one more RTT plus processing margin for the final RTX to
  // return before abandoning the frame.  The previous 4x+80 deadline could
  // expire before that last recovery response arrived.
  // Keep the floor well above SoftFrameRecoveryDeadlineMs +
  // SoftFirConfirmationDelayMs so a low-RTT loss still gets the normal
  // soft-warning -> FIR escalation path, and above the 200 ms sparse-desktop
  // discovery window (HardFrameRecoveryDeadlineMs(0) is used for that).
  return std::clamp<int64_t>(5 * rtt_ms + 80, 250, RtxLifetimeMs(rtt_ms));
}

// A delta frame's total assembly budget must outlive its repair deadline,
// otherwise a high-RTT path abandons the frame before the last RTX can land.
constexpr int64_t DeltaAssemblyLimitMs(int64_t rtt_ms) {
  return std::max<int64_t>(kDeltaAssemblyLimitMs,
                           HardFrameRecoveryDeadlineMs(rtt_ms) + 250);
}

}  // namespace video_recovery
}  // namespace minirtc

#endif
