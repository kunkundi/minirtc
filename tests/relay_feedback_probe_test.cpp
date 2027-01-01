// Exercise the production probe scheduler with a synthetic clock, no network.
// C++17 with SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_OFF, spdlog headers and
// src/{qos,common,log}. Link probe_controller.cc, packet_loss_tracker.cc,
// src/common/api/transport/network_types.cc and src/common/api/units/*.cc.
#include "probe_controller.h"

#include <iostream>

namespace {
using namespace minirtc;
using namespace minirtc::webrtc;

Timestamp At(int ms) { return Timestamp::Millis(ms); }

bool ok = true;
void Check(bool pass, const char* message) {
  if (!pass) std::cerr << "FAIL: " << message << '\n';
  ok &= pass;
}

int Start(ProbeController& p, bool relay = true) {
  p.SetRelayPath(relay);
  p.EnablePeriodicAlrProbing(true);
  (void)p.SetBitrates(DataRate::KilobitsPerSec(300), DataRate::KilobitsPerSec(1000),
                      DataRate::KilobitsPerSec(5000), At(0));
  Check(p.OnNetworkAvailability({At(0), true}).empty(), "wait for video");
  p.OnVideoPacketSent(At(0));
  const auto probes = p.Process(At(0));
  Check(!probes.empty(), "startup probe before feedback");
  if (probes.empty()) return -1;
  const int id = probes.back().id;
  p.OnProbeAborted(id);  // End startup retries, leaving ordinary ALR enabled.
  p.SetAlrStartTime(At(0));
  return id;
}

void Video(ProbeController& p, int first, int last) {
  for (int t = first; t <= last; t += 500) p.OnVideoPacketSent(At(t));
}

void FeedbackBoundary(int report_ms, bool blocked) {
  ProbeController p;
  const int first = Start(p);
  Video(p, 500, 3000);
  if (report_ms >= 0) p.OnTransportFeedback(At(report_ms), TimeDelta::Millis(60));
  Video(p, 3500, 4500);
  Check(p.Process(At(4999)).empty(), "ordinary ALR interval");
  p.OnVideoPacketSent(At(5000));
  const auto due = p.Process(At(5000));
  Check(due.empty() == blocked, "two-second feedback boundary");
  if (!blocked) return;
  p.OnTransportFeedback(At(5001), TimeDelta::Millis(60));
  const auto resumed = p.Process(At(5001));
  Check(resumed.size() == 1 && resumed.front().id == first + 1 &&
            resumed.front().target_data_rate == DataRate::KilobitsPerSec(1500),
        "a report releases the due probe without consuming an ID or timer");
  Check(p.Process(At(5002)).empty(), "no catch-up burst");
}

void DropProbe() {
  ProbeController p;
  Start(p);
  Video(p, 500, 4000);
  p.SetAlrStartTime(At(4000));  // Periodic ALR is not due until 9000 ms.
  (void)p.SetEstimatedBitrate(DataRate::KilobitsPerSec(400),
                              BandwidthLimitedCause::kDelayBasedLimited, At(4000));
  Video(p, 4500, 5000);
  Check(p.Process(At(5000)).empty(), "defer a pending drop probe too");
  p.OnTransportFeedback(At(5001), TimeDelta::Millis(60));
  Check(!p.Process(At(5001)).empty(), "drop opportunity survives the hold");
}
}  // namespace

int main() {
  FeedbackBoundary(-1, true);
  FeedbackBoundary(3000, true);
  FeedbackBoundary(3001, false);
  DropProbe();

  ProbeController direct;
  Start(direct, false);
  Video(direct, 500, 5000);
  Check(!direct.Process(At(5000)).empty(), "direct path unchanged");

  ProbeController upstream(true, RelayQosConfig::Upstream());
  Start(upstream);
  Video(upstream, 500, 5000);
  Check(!upstream.Process(At(5000)).empty(), "upstream profile unchanged");

  ProbeController idle;
  Start(idle);
  Video(idle, 500, 3500);
  Check(!idle.Process(At(5000)).empty(), "idle desktop is not stalled");

  ProbeController resumed;
  Start(resumed);
  Video(resumed, 500, 3500);
  resumed.OnVideoPacketSent(At(5000));
  Check(!resumed.Process(At(5000)).empty(), "new video run after a gap");

  ProbeController offline;
  Start(offline);
  Video(offline, 500, 4500);
  (void)offline.OnNetworkAvailability({At(4600), false});
  (void)offline.OnNetworkAvailability({At(4800), true});
  offline.OnVideoPacketSent(At(5000));
  Check(!offline.Process(At(5000)).empty(), "offline breaks video continuity");

  ProbeController paused;
  Start(paused);
  Video(paused, 500, 4500);
  paused.OnVideoSendPaused(true);
  Check(paused.Process(At(5000)).empty(), "pause suppresses probing");
  paused.OnVideoSendPaused(false);
  paused.OnVideoPacketSent(At(5001));
  Check(!paused.Process(At(5001)).empty(), "startup after resume");

  ProbeController rerouted;
  Start(rerouted);
  Video(rerouted, 500, 4500);
  rerouted.SetRelayPath(false);
  rerouted.SetRelayPath(true);
  rerouted.OnVideoPacketSent(At(5000));
  Check(!rerouted.Process(At(5000)).empty(), "route change breaks continuity");

  ProbeController held;
  Start(held);
  Video(held, 500, 5000);
  held.HoldProbesUntil(At(5500));
  held.OnTransportFeedback(At(5000), TimeDelta::Millis(60));
  Check(held.Process(At(5000)).empty(), "feedback cannot cancel an explicit hold");
  Check(!held.Process(At(5500)).empty(), "probe after explicit hold");
  return ok ? 0 : 1;
}
