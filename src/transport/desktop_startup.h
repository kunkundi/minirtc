/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-21
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DESKTOP_STARTUP_H_
#define _DESKTOP_STARTUP_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "video_recovery_timing.h"

namespace minirtc {

// Per display, owned by the sender lock. A cap of zero leaves the established
// desktop policy in control. These are pixel counts, also for portrait screens.
struct DesktopStartup {
  static constexpr int kRelayPixels = 960 * 540;
  static constexpr int kWeakPixels = 640 * 360;
  static constexpr int kVeryWeakPixels = 480 * 270;
  static constexpr int kFloorPixels = 320 * 180;
  static constexpr int64_t kEncodeTimeoutMs = 1500;
  static constexpr int64_t kProbeGuardMs = 200;
  // Only early refresh requests can step down the startup resolution.
  static constexpr int64_t kRecoveryWindowMs = 5000;

  static int InitialPixelLimit(bool relay, int64_t bps, int64_t rtt_ms) {
    // ICE measures latency before the first bandwidth report. A relay
    // starting rate can substantially overestimate a cellular downlink.
    if ((bps > 0 && bps < 400'000) || rtt_ms >= 180) return kVeryWeakPixels;
    if ((bps > 0 && bps < 800'000) || rtt_ms >= 90)
      return kWeakPixels;
    if (relay || rtt_ms >= 60) return kRelayPixels;
    return 0;
  }

  // A local ForceIdr (e.g. a monitor switch) must not step down the picture.
  void RequestRetry(int64_t now_ms) {
    if (pending || retry || now_ms >= recovery_until_ms || retries >= 3) return;
    retry = true;
  }

  void StepDown(int current_limit) {
    const int next = sent_pixels > kWeakPixels       ? kWeakPixels
                     : sent_pixels > kVeryWeakPixels ? kVeryWeakPixels
                                                     : kFloorPixels;
    pixel_limit = std::min(sent_pixels, next);
    if (current_limit) pixel_limit = std::min(pixel_limit, current_limit);
    ++retries;
    retry = false;
  }

  int64_t OnQueued(int64_t now_ms, int pixels, size_t bytes, int64_t bps,
                   int64_t rtt_ms) {
    sent_pixels = pixels;
    if (!recovery_until_ms)
      recovery_until_ms = now_ms + kRecoveryWindowMs;
    // A short guard covers asynchronous packetization. Then the actual
    // pacer backlog controls admission. Leave the receiver's repair window
    // open before a full-size refresh can supersede its outstanding RTX.
    // Use a conservative estimate only for this timer, never for GCC or
    // the encoder. The first allocation may still be a configured default.
    constexpr int64_t estimate = 250'000;
    const int64_t wire_bps = bps > 0 ? std::min(bps, estimate) : estimate;
    const int64_t wire_ms = int64_t(bytes) * 8000 / wire_bps;
    const int64_t repair_ms =
        video_recovery::HardFrameRecoveryDeadlineMs(rtt_ms > 0 ? rtt_ms : 100);
    const int64_t hold_ms = std::min<int64_t>(wire_ms + repair_ms, 1500);
    // A second FIR may still refer to a delta behind the failed picture.
    // Keep it from replacing the retry before its own packets can arrive.
    guard_until_ms = now_ms + (retries ? std::clamp<int64_t>(wire_ms, 40, 500) : 40);
    settle_until_ms = now_ms + hold_ms;
    return hold_ms;
  }

  bool attempted = false;
  bool pending = false;
  bool retry = false;
  int retries = 0;
  int pixel_limit = 0;
  int sent_pixels = 0;
  int64_t started_ms = 0;
  int64_t guard_until_ms = 0;
  int64_t settle_until_ms = 0;
  int64_t recovery_until_ms = 0;
};

}  // namespace minirtc

#endif
