// c++ -std=c++17 -Isrc/common -Isrc/qos tests/lan_low_latency_pacer_test.cpp src/common/api/units/*.cc -o lan-pacer-test
#include "lan_low_latency_policy.h"

#include <iostream>
#include <string>

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

minirtc::LanLowLatencyPolicy::Input HealthyLanInput(int64_t at_ms,
                                                    int64_t rtt_ms = 3) {
  minirtc::LanLowLatencyPolicy::Input in;
  in.at_time = minirtc::webrtc::Timestamp::Millis(at_ms);
  in.relay_path = false;
  in.host_direct_path = true;
  in.first_feedback_received = true;
  in.round_trip_time = minirtc::webrtc::TimeDelta::Millis(rtt_ms);
  in.rtt_above_limit = false;
  in.overusing = false;
  in.loss_decreasing = false;
  in.fraction_loss = 0;
  in.recent_settled_lost = 0;
  in.encoding_rate_ratio = 1.0;
  return in;
}

}  // namespace

int main() {
  using minirtc::LanLowLatencyPolicy;
  using minirtc::webrtc::DataRate;
  using minirtc::webrtc::TimeDelta;

  bool ok = true;
  LanLowLatencyPolicy policy;
  const char* reason = nullptr;

  // 1. Must stay inactive before real transport feedback is received.
  {
    auto in = HealthyLanInput(1000, 2);
    in.first_feedback_received = false;
    ok &= Expect(!policy.Evaluate(in, &reason) && !policy.active(),
                 "must not enable before first transport feedback");
  }

  // 2. Must stay inactive on relay or non-host (e.g. srflx) P2P paths.
  {
    auto in = HealthyLanInput(1100, 3);
    in.host_direct_path = false;
    ok &= Expect(!policy.Evaluate(in, &reason) && !policy.active(),
                 "must not enable on non-host direct path");

    in = HealthyLanInput(1200, 3);
    in.relay_path = true;
    ok &= Expect(!policy.Evaluate(in, &reason) && !policy.active(),
                 "must not enable on relay path");
  }

  // 3. Must stay inactive when RTT exceeds entry threshold (10 ms).
  {
    auto in = HealthyLanInput(1300, 12);
    ok &= Expect(!policy.Evaluate(in, &reason) && !policy.active(),
                 "must not enable when RTT > 10 ms");
  }

  // 4. Activates on healthy host-direct UDP LAN with RTT <= 10 ms.
  {
    auto in = HealthyLanInput(1400, 3);
    ok &= Expect(policy.Evaluate(in, &reason) && policy.active(),
                 "should enable on healthy host-direct LAN");
    ok &= Expect(reason && std::string(reason) == "healthy_host_direct_lan",
                 "enable transition reason mismatch");
  }

  // 5. Hysteresis: remains active up to 15 ms, exits immediately above 15 ms.
  {
    auto in = HealthyLanInput(1500, 14);
    ok &= Expect(!policy.Evaluate(in, &reason) && policy.active(),
                 "should remain active within RTT hysteresis band (<= 15 ms)");

    in = HealthyLanInput(1600, 16);
    ok &= Expect(policy.Evaluate(in, &reason) && !policy.active(),
                 "should exit immediately when RTT > 15 ms");
    ok &= Expect(reason && std::string(reason) == "rtt_exceeded",
                 "RTT exit reason mismatch");
  }

  // 6. Cooldown prevents rapid flapping for 2 seconds after health fallback.
  {
    auto in = HealthyLanInput(3500, 3);
    ok &= Expect(!policy.Evaluate(in, &reason) && !policy.active(),
                 "must stay disabled during 2 s cooldown");

    in = HealthyLanInput(3600, 3);
    ok &= Expect(policy.Evaluate(in, &reason) && policy.active(),
                 "should re-enable once 2 s cooldown expires");
  }

  // 7. Immediate fallback on overuse, packet loss, cwnd pushback, or route switch.
  {
    auto in = HealthyLanInput(3700, 3);
    in.overusing = true;
    ok &= Expect(policy.Evaluate(in, &reason) && !policy.active(),
                 "must exit immediately on delay overuse");
    ok &= Expect(reason && std::string(reason) == "delay_overuse",
                 "overuse exit reason mismatch");

    // Reset simulates an ICE route reset and clears cooldown.
    policy.Reset();
    ok &= Expect(policy.Evaluate(HealthyLanInput(3800, 3)) && policy.active(),
                 "Reset should clear cooldown for fresh route");

    in = HealthyLanInput(3900, 3);
    in.recent_settled_lost = 1;
    ok &= Expect(policy.Evaluate(in, &reason) && !policy.active(),
                 "must exit immediately on settled packet loss");
    ok &= Expect(reason && std::string(reason) == "packet_loss",
                 "packet loss exit reason mismatch");

    policy.Reset();
    ok &= Expect(policy.Evaluate(HealthyLanInput(4000, 3)) && policy.active(),
                 "should re-enable after reset");

    in = HealthyLanInput(4100, 3);
    in.encoding_rate_ratio = 0.90;
    ok &= Expect(policy.Evaluate(in, &reason) && !policy.active(),
                 "must exit immediately on cwnd pushback");
    ok &= Expect(reason && std::string(reason) == "cwnd_pushback",
                 "cwnd pushback exit reason mismatch");

    policy.Reset();
    ok &= Expect(policy.Evaluate(HealthyLanInput(4200, 3)) && policy.active(),
                 "should re-enable after reset");

    in = HealthyLanInput(4300, 3);
    in.host_direct_path = false;
    ok &= Expect(policy.Evaluate(in, &reason) && !policy.active(),
                 "must exit immediately when route is no longer host-direct");
    ok &= Expect(reason && std::string(reason) == "route_not_host_direct",
                 "route exit reason mismatch");
  }

  // 8. Pacing rate calculation preserves standard 2.5x when inactive and
  //    applies 100 Mbps floor when active (without inventing rate at 0 bps).
  {
    const auto zero = DataRate::Zero();
    const auto low = DataRate::BitsPerSec(2'500'000);
    const auto nominal = DataRate::BitsPerSec(20'000'000);
    const auto high = DataRate::BitsPerSec(50'000'000);

    ok &= Expect(LanLowLatencyPolicy::ComputePacingRate(zero, 2.5f, true) ==
                     zero,
                 "zero target rate must remain zero in LAN mode");
    ok &= Expect(LanLowLatencyPolicy::ComputePacingRate(nominal, 2.5f, false) ==
                     DataRate::BitsPerSec(50'000'000),
                 "standard pacing rate must remain 2.5x target");
    ok &= Expect(LanLowLatencyPolicy::ComputePacingRate(low, 2.5f, true) ==
                     LanLowLatencyPolicy::kMinPacingRate,
                 "LAN mode should lift ALR startup pacing rate to 100 Mbps");
    ok &= Expect(LanLowLatencyPolicy::ComputePacingRate(nominal, 2.5f, true) ==
                     LanLowLatencyPolicy::kMinPacingRate,
                 "LAN mode should lift 20 Mbps target pacing rate to 100 Mbps");
    ok &= Expect(LanLowLatencyPolicy::ComputePacingRate(high, 2.5f, true) ==
                     DataRate::BitsPerSec(125'000'000),
                 "LAN mode should preserve 2.5x when it exceeds 100 Mbps");
  }

  return ok ? 0 : 1;
}
