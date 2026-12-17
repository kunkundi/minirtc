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

  // 3. Must stay inactive when RTT exceeds entry threshold (15 ms).
  {
    auto in = HealthyLanInput(1300, 20);
    ok &= Expect(!policy.Evaluate(in, &reason) && !policy.active(),
                 "must not enable when RTT > 15 ms");
  }

  // 4. Activates on healthy host-direct UDP LAN with RTT <= 15 ms.
  {
    auto in = HealthyLanInput(1400, 3);
    ok &= Expect(policy.Evaluate(in, &reason) && policy.active(),
                 "should enable on healthy host-direct LAN");
    ok &= Expect(reason && std::string(reason) == "healthy_host_direct_lan",
                 "enable transition reason mismatch");
  }

  // 5. Hysteresis: remains active up to 25 ms, exits immediately above 25 ms.
  {
    auto in = HealthyLanInput(1500, 24);
    ok &= Expect(!policy.Evaluate(in, &reason) && policy.active(),
                 "should remain active within RTT hysteresis band (<= 25 ms)");

    in = HealthyLanInput(1600, 26);
    ok &= Expect(policy.Evaluate(in, &reason) && !policy.active(),
                 "should exit immediately when RTT > 25 ms");
    ok &= Expect(reason && std::string(reason) == "rtt_exceeded",
                 "RTT exit reason mismatch");
  }

  // 6. Cooldown prevents rapid flapping for 1 second after health fallback.
  {
    auto in = HealthyLanInput(2000, 3);
    ok &= Expect(!policy.Evaluate(in, &reason) && !policy.active(),
                 "must stay disabled during 1 s cooldown");

    in = HealthyLanInput(2700, 3);
    ok &= Expect(policy.Evaluate(in, &reason) && policy.active(),
                 "should re-enable once 1 s cooldown expires");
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
    in.recent_settled_lost = 2;
    ok &= Expect(policy.Evaluate(in, &reason) && !policy.active(),
                 "must exit immediately on settled packet loss");
    ok &= Expect(reason && std::string(reason) == "packet_loss",
                 "packet loss exit reason mismatch");

    policy.Reset();
    ok &= Expect(policy.Evaluate(HealthyLanInput(3950, 3)) && policy.active(),
                 "should re-enable after reset");

    in = HealthyLanInput(3970, 3);
    in.fraction_loss = 2;
    ok &= Expect(!policy.Evaluate(in, &reason) && policy.active(),
                 "should tolerate up to 2/255 fraction loss");

    in = HealthyLanInput(3980, 3);
    in.fraction_loss = 3;
    ok &= Expect(policy.Evaluate(in, &reason) && !policy.active(),
                 "must exit when fraction loss exceeds 2/255");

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

  // 9. LAN route classification rejects public IPv6/IPv4 and CGNAT/overlay
  //    host candidates while allowing private/local IPv4/IPv6 and same-/64 IPv6.
  {
    ok &= Expect(
        LanLowLatencyPolicy::IsLanAddressPair("192.168.1.10", "192.168.1.20"),
        "RFC 1918 192.168/16 pair should be classified as LAN");
    ok &= Expect(LanLowLatencyPolicy::IsLanAddressPair("10.0.1.5", "10.0.2.8"),
                 "RFC 1918 10/8 pair should be classified as LAN");
    ok &= Expect(
        LanLowLatencyPolicy::IsLanAddressPair("172.16.0.1", "172.31.255.2"),
        "RFC 1918 172.16/12 pair should be classified as LAN");
    ok &= Expect(LanLowLatencyPolicy::IsLanAddressPair("127.0.0.1", "127.0.0.1"),
                 "IPv4 loopback should be classified as LAN");
    ok &= Expect(
        LanLowLatencyPolicy::IsLanAddressPair("169.254.1.1", "169.254.1.2"),
        "IPv4 link-local should be classified as LAN");
    ok &= Expect(
        !LanLowLatencyPolicy::IsLanAddressPair("100.64.0.1", "100.64.0.2"),
        "CGNAT/overlay 100.64/10 must not be classified as LAN");
    ok &= Expect(
        !LanLowLatencyPolicy::IsLanAddressPair("198.51.100.1", "203.0.113.2"),
        "public IPv4 host pair must not be classified as LAN");
    ok &= Expect(
        !LanLowLatencyPolicy::IsLanAddressPair("192.168.1.10", "203.0.113.2"),
        "private-to-public IPv4 pair must not be classified as LAN");

    ok &= Expect(LanLowLatencyPolicy::IsLanAddressPair("fe80::1%en0", "fe80::2"),
                 "IPv6 link-local pair should be classified as LAN");
    ok &= Expect(LanLowLatencyPolicy::IsLanAddressPair("fd12:3456::1", "fd12:3456::2"),
                 "IPv6 ULA pair should be classified as LAN");
    ok &= Expect(LanLowLatencyPolicy::IsLanAddressPair("::1", "::1"),
                 "IPv6 loopback should be classified as LAN");
    ok &= Expect(
        LanLowLatencyPolicy::IsLanAddressPair("::ffff:192.168.1.10",
                                              "::ffff:192.168.1.20"),
        "IPv4-mapped RFC 1918 pair should be classified as LAN");
    ok &= Expect(
        !LanLowLatencyPolicy::IsLanAddressPair("::ffff:192.168.1.10",
                                               "::ffff:8.8.8.8"),
        "IPv4-mapped public address must not be classified as LAN");
    ok &= Expect(
        LanLowLatencyPolicy::IsLanAddressPair("240e:3b1:1111:2222::10",
                                              "240e:3b1:1111:2222::20"),
        "global IPv6 pair in the same /64 LAN prefix should be classified as LAN");
    ok &= Expect(
        !LanLowLatencyPolicy::IsLanAddressPair("240e:3b1:1111:2222::10",
                                               "2408:8207:3333:4444::20"),
        "public WAN IPv6 host pair across different /64 prefixes must not be LAN");
    ok &= Expect(
        !LanLowLatencyPolicy::IsLanAddressPair("240e:3b1:1111:2222::10",
                                               "240e:3b1:1111:2223::20"),
        "global IPv6 pair in different /64 subnets must not be LAN");
    ok &= Expect(!LanLowLatencyPolicy::IsLanAddressPair("2001:db8:::1", "::1"),
                 "malformed IPv6 address must be rejected");
  }

  // 10. Wire RTT calculation deducts RFC 8888 receiver feedback wait (ATO).
  {
    // 3 ms LAN + 20 ms receiver feedback wait => 23 ms feedback_rtt, 20 ms ATO => 3 ms wire RTT.
    const auto lan_wire = LanLowLatencyPolicy::ComputeWireRtt(
        TimeDelta::Millis(23), TimeDelta::Millis(20));
    ok &= Expect(lan_wire == TimeDelta::Millis(3),
                 "wire RTT must deduct 20 ms receiver feedback wait");

    // Genuine 30 ms WAN + 20 ms ATO => 30 ms wire RTT (still triggers fallback).
    const auto wan_wire = LanLowLatencyPolicy::ComputeWireRtt(
        TimeDelta::Millis(50), TimeDelta::Millis(20));
    ok &= Expect(wan_wire == TimeDelta::Millis(30),
                 "wire RTT must preserve genuine 30 ms WAN propagation delay");

    // 1/1024 s ATO rounding on sub-ms LAN clamps safely to 0 ms.
    const auto sub_ms = LanLowLatencyPolicy::ComputeWireRtt(
        TimeDelta::Millis(0), TimeDelta::Millis(1));
    ok &= Expect(sub_ms == TimeDelta::Zero(),
                 "small ATO quantization overshoot should clamp to 0 ms");

    // An implausible ATO provides no wire RTT sample.
    const auto bad_ato = LanLowLatencyPolicy::ComputeWireRtt(
        TimeDelta::Millis(50), TimeDelta::Millis(500));
    ok &= Expect(bad_ato.IsPlusInfinity(),
                 "oversized ATO must not supply a wire RTT sample");

    // Missing ATO provides no wire RTT sample.
    const auto no_ato = LanLowLatencyPolicy::ComputeWireRtt(
        TimeDelta::Millis(25), TimeDelta::PlusInfinity());
    ok &= Expect(no_ato.IsPlusInfinity(),
                 "missing ATO must not supply a wire RTT sample");
  }

  return ok ? 0 : 1;
}
