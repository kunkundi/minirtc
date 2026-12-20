// Direct-link regression coverage for CrossDesk #1184 / #1192.
// Build with xmake: xmake build probe_controller_recovery_test
#include "probe_controller.h"
#include "video_adaptation_policy.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <iostream>
#include <utility>
#include <vector>

namespace {

using minirtc::VideoAdaptationPolicy;
using minirtc::webrtc::BandwidthLimitedCause;
using minirtc::webrtc::DataRate;
using minirtc::webrtc::DataSize;
using minirtc::webrtc::ProbeClusterConfig;
using minirtc::webrtc::ProbeController;
using minirtc::webrtc::TimeDelta;
using minirtc::webrtc::Timestamp;

constexpr int64_t kStartMs = 1000;
constexpr int64_t kStepMs = 50;
constexpr int64_t kProbeDurationMs = 150;
constexpr int64_t kDropAtMs = 12000;
constexpr int kStartBps = 300'000;
constexpr int kCapBps = 25'000'000;
constexpr int kDroppedBps = 1'100'000;

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

void DeliverFeedback(ProbeController& pc, int64_t now_ms, int estimate_bps) {
  const Timestamp now = Timestamp::Millis(now_ms);
  pc.OnTransportFeedback(now, TimeDelta::Millis(5));
  pc.SetTransportLossSample(100, 0);
  pc.OnProbeHealthFeedback(now, now, DataRate::BitsPerSec(estimate_bps), false,
                           false, DataSize::Bytes(estimate_bps / 8));
}

// Drives a sparse direct-path desktop through probe completion and feedback.
// The estimate follows delivered probes, then takes one large drop outside
// ALR when run_drop is true, modelling an active desktop that never enters
// application-limited probing but still observes clean delivery afterwards.
struct DirectLinkRun {
  int final_estimate_bps = 0;
  bool dropped = false;
  int probes_started_after_drop = 0;
  int first_probe_bps_after_drop = 0;
  bool reached_cap_before_drop = false;
};

DirectLinkRun RunDirectLink(ProbeController& pc, bool run_drop,
                            int dropped_bps = kDroppedBps,
                            int64_t* out_drop_ms = nullptr) {
  pc.EnablePeriodicAlrProbing(true);
  pc.OnVideoPacketSent();
  (void)pc.OnNetworkAvailability(
      {Timestamp::Millis(kStartMs), /*network_available=*/true});

  struct ActiveProbe {
    int id;
    int target_bps;
    int64_t started_ms;
  };
  std::deque<ActiveProbe> active;
  auto queue = [&](const std::vector<ProbeClusterConfig>& probes,
                   int64_t now_ms) {
    for (const auto& probe : probes)
      active.push_back({probe.id,
                        static_cast<int>(probe.target_data_rate.bps()), now_ms});
  };

  int estimate_bps = kStartBps;
  DeliverFeedback(pc, kStartMs, estimate_bps);
  queue(pc.SetBitrates(DataRate::BitsPerSec(kStartBps),
                       DataRate::BitsPerSec(kStartBps),
                       DataRate::BitsPerSec(kCapBps), Timestamp::Millis(kStartMs)),
        kStartMs);

  DirectLinkRun result;
  for (int64_t now = kStartMs; now <= kStartMs + 18000; now += kStepMs) {
    std::vector<ActiveProbe> due;
    while (!active.empty() && now - active.front().started_ms >= kProbeDurationMs) {
      due.push_back(active.front());
      active.pop_front();
    }
    if (!due.empty()) {
      const Timestamp at = Timestamp::Millis(now);
      int delivered_target = 0;
      bool all_delivered = true;
      for (const auto& probe : due) {
        pc.OnProbeSent(probe.id, at);
        if (probe.target_bps <= kCapBps) {
          pc.OnProbeResult(probe.id, 1.0);
          delivered_target = std::max(delivered_target, probe.target_bps);
        } else {
          pc.OnProbeResult(probe.id, 0.80);
          all_delivered = false;
        }
      }
      DeliverFeedback(pc, now, all_delivered ? delivered_target : estimate_bps);
      if (all_delivered) {
        estimate_bps = delivered_target;
        queue(pc.SetEstimatedBitrate(DataRate::BitsPerSec(estimate_bps),
                                     BandwidthLimitedCause::kDelayBasedLimited,
                                     at),
              now);
      } else {
        pc.SetTransportLossSample(100, 20);
        estimate_bps = std::max(kStartBps, estimate_bps * 4 / 5);
        queue(pc.SetEstimatedBitrate(
                  DataRate::BitsPerSec(estimate_bps),
                  BandwidthLimitedCause::kLossLimitedBwe, at),
              now);
      }
    }

    if (run_drop && !result.dropped && now >= kStartMs + kDropAtMs) {
      // Large drop outside ALR: the active desktop stays above the 300 kbps
      // startup rate, which used to disable every further direct-path probe.
      result.dropped = true;
      if (out_drop_ms) *out_drop_ms = now;
      active.clear();
      estimate_bps = dropped_bps;
      DeliverFeedback(pc, now, estimate_bps);
      (void)pc.SetEstimatedBitrate(DataRate::BitsPerSec(estimate_bps),
                                   BandwidthLimitedCause::kDelayBasedLimited,
                                   Timestamp::Millis(now));
    }

    DeliverFeedback(pc, now, estimate_bps);
    auto probes = pc.Process(Timestamp::Millis(now), /*direct_recovery=*/true);
    if (result.dropped && !probes.empty()) {
      ++result.probes_started_after_drop;
      if (result.first_probe_bps_after_drop == 0)
        result.first_probe_bps_after_drop =
            static_cast<int>(probes.front().target_data_rate.bps());
    }
    queue(probes, now);

    if (!run_drop && now >= kStartMs + 3000) break;
    if (!run_drop && estimate_bps == kCapBps) break;
  }
  result.final_estimate_bps = estimate_bps;
  result.reached_cap_before_drop =
      !run_drop && result.final_estimate_bps == kCapBps;
  return result;
}

bool TestDirectStartupRamp() {
  ProbeController pc(true);
  const auto run = RunDirectLink(pc, /*run_drop=*/false);
  return Expect(run.reached_cap_before_drop,
                "direct startup probes should ramp from 300 kbps to cap");
}

bool TestDirectRecoveryAfterDropOutsideAlr() {
  ProbeController pc(true);
  const auto run = RunDirectLink(pc, /*run_drop=*/true);
  bool ok = true;
  ok &= Expect(run.dropped, "test must execute the large bandwidth drop");
  ok &= Expect(run.probes_started_after_drop > 0,
               "direct path must resume probing after a drop outside ALR");
  ok &= Expect(run.final_estimate_bps == kCapBps,
               "direct estimate must recover to the measured cap after drop");
  return ok;
}

bool TestDirectRecoveryAfterModerateDrop() {
  ProbeController pc(true);
  constexpr int kModerateBps = 19'000'000;
  // 25 -> 19 Mbps is a 24% cut, below the old 34% single-step arming
  // threshold. The recent peak must still trigger automatic recovery.
  const auto run = RunDirectLink(pc, /*run_drop=*/true, kModerateBps);
  bool ok = true;
  ok &= Expect(run.probes_started_after_drop > 0,
               "moderate drop must still arm automatic direct recovery");
  ok &= Expect(run.first_probe_bps_after_drop > kModerateBps &&
                   run.first_probe_bps_after_drop <= kCapBps,
               "recovery probe must stay bounded by the recent peak");
  ok &= Expect(run.final_estimate_bps == kCapBps,
               "direct estimate must climb back after a moderate drop");
  return ok;
}

bool TestManualProbeForRaisedVideoSettings() {
  ProbeController pc(true);
  const auto run = RunDirectLink(pc, /*run_drop=*/false);
  bool ok = true;
  ok &= Expect(run.reached_cap_before_drop,
               "manual probe test must start from a measured high estimate");

  // Model a sudden estimate cut like the one that used to strand resolution.
  constexpr int64_t drop_ms = 4000;
  DeliverFeedback(pc, drop_ms, kDroppedBps);
  (void)pc.SetEstimatedBitrate(DataRate::BitsPerSec(kDroppedBps),
                               BandwidthLimitedCause::kDelayBasedLimited,
                               Timestamp::Millis(drop_ms));

  // The first request after the drop must launch one bounded upward probe.
  auto probes = pc.RequestManualProbe(Timestamp::Millis(drop_ms + 10));
  ok &= Expect(probes.size() == 1,
               "raising video settings should start one direct probe");
  if (!probes.empty()) {
    ok &= Expect(probes.front().target_data_rate.bps() == kDroppedBps * 2,
                 "manual probe must stay at the ordinary ALR step");
  }
  // Respect the normal result wait and congestion backoff.
  ok &= Expect(pc.RequestManualProbe(Timestamp::Millis(drop_ms + 500)).empty(),
               "manual probe must not overlap an in-flight measurement");
  (void)pc.SetEstimatedBitrate(DataRate::BitsPerSec(kDroppedBps),
                               BandwidthLimitedCause::kLossLimitedBwe,
                               Timestamp::Millis(drop_ms + 1010));
  DeliverFeedback(pc, drop_ms + 1300, kDroppedBps);
  ok &= Expect(pc.RequestManualProbe(Timestamp::Millis(drop_ms + 1300)).empty(),
               "manual probe must defer to loss-limited backoff");
  return ok;
}

bool TestUpgradeFailureAtSourceCeiling() {
  VideoAdaptationPolicy::UpgradeFailure failure;
  constexpr int failed_pixels = 2560 * 1440;
  constexpr int larger_pixels = 3840 * 2160;
  constexpr int failed_bps = 8'000'000;
  constexpr int64_t failed_at = 1000;
  constexpr int64_t retry_at = 4000;
  failure.Record(failed_at, failed_pixels, failed_bps, /*encode_overload=*/false,
                 retry_at);

  bool ok = true;
  // At the source/video ceiling another 25% is impossible. After the trial
  // window the failed size must become eligible again without unlocking 4K.
  ok &= Expect(failure.Recovered(5000, failed_bps, retry_at, /*at_ceiling=*/true),
               "failed size should be retryable at the bitrate ceiling");
  ok &= Expect(failure.Limit(5000, failed_bps, larger_pixels, /*retry_at_ceiling=*/true) ==
                   failed_pixels,
               "ceiling retry must stay at the failed size, not jump larger");
  failure.OnSuccess(failed_pixels);
  ok &= Expect(failure.Limit(6000, failed_bps, larger_pixels, true) == larger_pixels,
               "successful retry must clear the failed-size limit");

  VideoAdaptationPolicy::UpgradeFailure encoder_limited;
  encoder_limited.Record(failed_at, failed_pixels, failed_bps,
                         /*encode_overload=*/true, retry_at);
  ok &= Expect(!encoder_limited.Recovered(5000, failed_bps, retry_at, true),
               "encoder overload must not be released by network probing");
  ok &= Expect(encoder_limited.Limit(5000, failed_bps, larger_pixels, true) <
                   failed_pixels,
               "encoder overload must keep restricting larger pictures");
  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestDirectStartupRamp();
  ok &= TestDirectRecoveryAfterDropOutsideAlr();
  ok &= TestDirectRecoveryAfterModerateDrop();
  ok &= TestManualProbeForRaisedVideoSettings();
  ok &= TestUpgradeFailureAtSourceCeiling();
  if (!ok) return 1;
  std::cout << "probe_controller_recovery_test passed\n";
  return 0;
}
