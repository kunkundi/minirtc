// c++ -std=c++17 -Isrc tests/desktop_quality_policy_test.cpp -o desktop-quality-test
#include "transport/desktop_quality_policy.h"

#include <iostream>

int main() {
  using Policy = minirtc::DesktopQualityPolicy;
  int failures = 0;
  auto check = [&](bool ok, const char* message) {
    if (!ok) {
      std::cerr << "FAIL: " << message << '\n';
      ++failures;
    }
  };

  Policy motion, typing;
  for (int ms = 0; ms <= 300; ms += 50) {
    motion.OnDelta(ms, 6250, false);  // 1.5 Mbps at 30 fps, no QP.
    check(motion.LimitFrameRate(ms, 1000000, 30, false) == (ms < 300 ? 30 : 15),
          "sustained overshoot, not a short burst, buys more bits per picture");
    typing.OnDelta(ms, 100, true);
    check(typing.LimitFrameRate(ms, 200000, 60, true) == 60,
          "cheap updates on another stream keep their measured allowance");
  }
  for (int ms = 400; ms <= 10000; ms += 100) {
    motion.OnDelta(ms, 6250, false);
    const int fps = motion.LimitFrameRate(ms, 1000000, 30, false);
    check(fps == (ms < 3400 ? 15 : 18),
          "steady link recovers only affordable cadence without oscillating");
  }
  for (int ms = 10100; ms <= 13100; ms += 100) {
    motion.OnDelta(ms, 100, false);
    check(motion.LimitFrameRate(ms, 1000000, 30, false) == (ms < 13100 ? 18 : 30),
          "stable headroom restores the requested rate");
  }

  Policy quality, ordinary, severe;
  for (int ms = 0; ms <= 800; ms += 100) {
    // Same bytes, same allocation. A codec reporting high QP needs margin
    // before the rate controller starts dropping frames.
    quality.OnDelta(ms, 7500, true);
    ordinary.OnDelta(ms, 7500, false);
    check(quality.LimitFrameRate(ms, 1000000, 15, false) == (ms < 800 ? 15 : 11),
          "persistent QP pressure uses the measured delta budget");
    check(ordinary.LimitFrameRate(ms, 1000000, 15, false) == 15,
          "within-budget pictures without quality pressure keep their cadence");
    severe.OnDelta(ms, 15000, false);
    check(severe.LimitFrameRate(ms, 1000000, 30, true) ==
              (ms < 300 ? 30 : ms < 400 ? 12 : 5),
          "sustained congestion and expensive deltas enter the 5 fps tier");
  }
  check(severe.LimitFrameRate(800, 1000000, 3, true) == 3,
        "never exceed a lower application ceiling");
  check(severe.LimitFrameRate(800, 0, 30, true) == 30 &&
        severe.LimitFrameRate(801, 1000000, 30, true) == 30,
        "zero allocation leaves pausing to admission and clears old pressure");
  check(quality.LimitFrameRate(700, 1000000, 15, false) == 15,
        "clock reversal clears the old cap");

  Policy busy;
  for (int ms = 0; ms <= 800; ms += 100) {
    busy.OnDelta(ms, 25000, false);
    busy.LimitFrameRate(ms, 1000000, 30, false);
  }
  check(busy.LimitFrameRate(800, 1000000, 30, false) == 10 &&
        busy.LimitFrameRate(800, 1000000, 8, false) == 8,
        "preserve normal detail opportunities unless the original ceiling is lower");

  Policy sparse;
  for (int ms = 0; ms <= 3000; ms += 25) {
    if (ms % 500 == 0) sparse.OnDelta(ms, 25000, true);
    check(sparse.LimitFrameRate(ms, 1000000, 30, true) == 30,
          "ticks without fresh motion cannot turn an isolated edit into overload");
  }
  const auto low = Policy::PlanDetail(5, 67, true, true);
  const auto nine = Policy::PlanDetail(9, 67, true, true);
  check(low && low->delay_ms == 200 && low->attempts == 1 &&
        nine && nine->delay_ms == 112,
        "wait at least one frame interval before attempting detail");
  const auto idle = Policy::PlanDetail(8, 1000, true, true);
  check(idle && idle->delay_ms == 125 && !Policy::PlanDetail(8, 1000, false, true),
        "only the first idle capture after motion can replace a missed final capture");
  check(!Policy::PlanDetail(5, 33, true, true) && !Policy::PlanDetail(5, 1300, true, true) &&
        !Policy::PlanDetail(4, 67, true, true) && !Policy::PlanDetail(8, 67, true, false),
        "exclude continuous motion, stale captures and other low-rate modes");
  const auto normal = Policy::PlanDetail(10, 67, true, false);
  check(normal && normal->delay_ms == 100 && normal->attempts == 2 &&
        !Policy::PlanDetail(10, 1000, true, true),
        "keep normal cadence detail attempts and ignore periodic keepalives");
  check(Policy::FreshFeedback(2000, 200) && !Policy::FreshFeedback(2000, 199) &&
        !Policy::FreshFeedback(2000, -1) && !Policy::FreshFeedback(2000, 2001),
        "missing, stale and future feedback cannot authorize low-rate detail");
  check(Policy::DetailStillValid(5, 200, true) && !Policy::DetailStillValid(5, 200, false) &&
        !Policy::DetailStillValid(5, 125, true) && !Policy::DetailStillValid(5, 100, true) &&
        !Policy::DetailStillValid(15, 200, true) && Policy::DetailStillValid(15, 100, false),
        "recheck low-rate feedback and reject queued attempts across cadence changes");
  return failures ? 1 : 0;
}
