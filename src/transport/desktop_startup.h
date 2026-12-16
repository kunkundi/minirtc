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
  struct Limit {
    int pixels = 0;
    size_t bytes = 0;
  };

  static constexpr Limit kRelay{960 * 540, 26 * 1024};
  static constexpr Limit kWeak{640 * 360, 22 * 1024};
  static constexpr Limit kVeryWeak{480 * 270, 14 * 1024};
  static constexpr Limit kFloor{320 * 180, 9 * 1024};
  static constexpr int64_t kEncodeTimeoutMs = 1500;
  static constexpr int64_t kProbeGuardMs = 200;

  static Limit InitialLimit(bool relay, int64_t bps, int64_t rtt_ms) {
    // ICE measures latency before the first bandwidth report. A relay
    // starting rate can substantially overestimate a cellular downlink.
    if ((bps > 0 && bps < 400'000) || rtt_ms >= 180) return kVeryWeak;
    if ((bps > 0 && bps < 800'000) || rtt_ms >= 90)
      return kWeak;
    if (relay || rtt_ms >= 60) return kRelay;
    return {};
  }

  // Only a receiver refresh request or an abandoned IDR can step down a
  // picture already sent. A local ForceIdr (e.g. a monitor switch) cannot.
  void RequestRetry(int64_t now_ms) {
    if (pending || retry || now_ms >= recovery_until_ms || retries >= 3) return;
    retry = true;
  }

  void StepDown(Limit current) {
    const Limit next = sent_pixels > kWeak.pixels       ? kWeak
                       : sent_pixels > kVeryWeak.pixels ? kVeryWeak
                                                        : kFloor;
    limit.pixels = std::min(sent_pixels, next.pixels);
    limit.bytes = std::min(limit.bytes, next.bytes);
    if (current.pixels) {
      limit.pixels = std::min(limit.pixels, current.pixels);
      limit.bytes = std::min(limit.bytes, current.bytes);
    }
    ++retries;
    retry = false;
  }

  int64_t OnQueued(int64_t now_ms, int pixels, size_t bytes, int64_t bps,
                   int64_t rtt_ms) {
    sent_pixels = pixels;
    if (!recovery_until_ms)
      recovery_until_ms = now_ms + video_recovery::kKeyframeAssemblyLimitMs;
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
  int oversizes = 0;
  int sent_pixels = 0;
  int64_t started_ms = 0;
  int64_t guard_until_ms = 0;
  int64_t settle_until_ms = 0;
  int64_t recovery_until_ms = 0;
  Limit limit;
};

}  // namespace minirtc

#endif
