// c++ -std=c++17 -Isrc/common -Isrc/qos tests/lan_low_latency_pacer_test.cpp src/common/api/units/*.cc -o lan-pacer-test
#include "pacing_policy.h"

#include <iostream>

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

}  // namespace

int main() {
  using minirtc::webrtc::ComputePacingRate;
  using minirtc::webrtc::ComputeWireRtt;
  using minirtc::webrtc::DataRate;
  using minirtc::webrtc::TimeDelta;

  bool ok = true;

  // Pacing scales with the target across the full bitrate range.
  {
    const auto zero = DataRate::Zero();
    const auto low = DataRate::BitsPerSec(2'500'000);
    const auto nominal = DataRate::BitsPerSec(20'000'000);
    const auto high = DataRate::BitsPerSec(50'000'000);

    ok &= Expect(ComputePacingRate(zero, false, false, 0) == zero,
                 "zero target rate must remain zero");
    ok &= Expect(ComputePacingRate(nominal, false, false, 0) ==
                     DataRate::BitsPerSec(50'000'000),
                 "standard pacing rate must remain 2.5x target");
    ok &= Expect(ComputePacingRate(low, false, false, 0) ==
                     DataRate::BitsPerSec(6'250'000),
                 "low target rate must remain proportional");
    ok &= Expect(ComputePacingRate(high, false, false, 0) ==
                     DataRate::BitsPerSec(125'000'000),
                 "high target rate must preserve 2.5x pacing");
  }

  // Wire RTT calculation deducts RFC 8888 receiver feedback wait (ATO).
  {
    // 3 ms LAN + 20 ms receiver feedback wait => 23 ms feedback_rtt, 20 ms ATO => 3 ms wire RTT.
    const auto lan_wire = ComputeWireRtt(
        TimeDelta::Millis(23), TimeDelta::Millis(20));
    ok &= Expect(lan_wire == TimeDelta::Millis(3),
                 "wire RTT must deduct 20 ms receiver feedback wait");

    // Genuine 30 ms WAN + 20 ms ATO => 30 ms wire RTT.
    const auto wan_wire = ComputeWireRtt(
        TimeDelta::Millis(50), TimeDelta::Millis(20));
    ok &= Expect(wan_wire == TimeDelta::Millis(30),
                 "wire RTT must preserve genuine 30 ms WAN propagation delay");

    // 1/1024 s ATO rounding on sub-ms LAN clamps safely to 0 ms.
    const auto sub_ms = ComputeWireRtt(
        TimeDelta::Millis(0), TimeDelta::Millis(1));
    ok &= Expect(sub_ms == TimeDelta::Zero(),
                 "small ATO quantization overshoot should clamp to 0 ms");

    // An implausible ATO provides no wire RTT sample.
    const auto bad_ato = ComputeWireRtt(
        TimeDelta::Millis(50), TimeDelta::Millis(500));
    ok &= Expect(bad_ato.IsPlusInfinity(),
                 "oversized ATO must not supply a wire RTT sample");

    // Missing ATO provides no wire RTT sample.
    const auto no_ato = ComputeWireRtt(
        TimeDelta::Millis(25), TimeDelta::PlusInfinity());
    ok &= Expect(no_ato.IsPlusInfinity(),
                 "missing ATO must not supply a wire RTT sample");
  }

  return ok ? 0 : 1;
}
