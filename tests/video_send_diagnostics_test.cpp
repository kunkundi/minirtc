#include "../src/transport/video_send_diagnostics.h"

#include <iostream>

int main() {
  using Diagnostics = minirtc::VideoSendDiagnostics;
  using Trigger = Diagnostics::Trigger;
  bool ok = true;
  auto check = [&](bool pass, const char* message) {
    if (!pass) std::cerr << "FAIL: " << message << '\n';
    ok &= pass;
  };

  // Two streams can share a capture timestamp. The first packet may be
  // reported in a different aggregation window from the marker.
  Diagnostics a, b;
  a.OnEncoded(1000, 10, true, 20, Trigger::kRemoteFir);
  b.OnEncoded(1000, 12, true, 24, Trigger::kSettings);
  check(!a.OnPacketSent(1000, 35, true, false), "first packet is not a completion");
  check(!a.OnPacketSent(1000, 36, true, false), "duplicate first packet");
  const auto start = a.Take(40);
  check(start.pending == 1 && start.frames[1].first_packet.count == 1 &&
            start.frames[1].first_packet.total_ms == 25,
        "aggregate still starts at encode time");
  const auto single = b.OnPacketSent(1000, 44, true, true);
  check(single && single->trigger == Trigger::kSettings &&
            single->first_ms == 20 && single->last_ms == 20,
        "single-packet keyframe on another stream");
  const auto sent = a.OnPacketSent(1000, 94, false, true);
  check(sent && sent->trigger == Trigger::kRemoteFir &&
            sent->first_ms == 15 && sent->last_ms == 74,
        "queue timings follow the first packet and marker");
  check(!a.OnPacketSent(1000, 96, false, true) && !a.OnPacketDiscarded(1000),
        "completed frames report only once");
  const auto end = a.Take(100);
  check(!end.pending && end.frames[1].last_packet.total_ms == 84 &&
            end.frames[1].serialization.total_ms == 59,
        "preserve serialization and last-packet aggregates");

  a.OnEncoded(2000, 110, true, 112, Trigger::kStartup);
  const auto early = a.OnPacketDiscarded(2000);
  check(early && early->trigger == Trigger::kStartup &&
            early->first_ms == -1 && early->last_ms == -1,
        "discard before first send");
  a.OnEncoded(3000, 120, true, 125, Trigger::kViewport);
  a.OnPacketSent(3000, 141, true, false);
  const auto partial = a.OnPacketDiscarded(3000);
  check(partial && partial->first_ms == 16 && partial->last_ms == -1 &&
            !a.OnPacketDiscarded(3000) && !a.OnPacketSent(3000, 150, false, true),
        "a partial discard cannot later complete");
  a.OnEncoded(4000, 155, false, 158);
  check(!a.OnPacketSent(4000, 160, true, true), "no delta send trace");
  a.OnEncoded(5000, 162, false, 165);
  check(!a.OnPacketDiscarded(5000), "no delta discard trace");
  const auto drops = a.Take(170);
  check(drops.discarded == 3 && drops.frames[0].last_packet.count == 1 &&
            drops.frames[1].last_packet.count == 0,
        "both frame types contribute to existing counters");

  a.OnEncoded(6000, 180, true, 182);
  check(!a.OnPacketSent(6000, 204, false, true) &&
            !a.OnPacketSent(6000, 185, true, false) &&
            !a.OnPacketSent(6000, 206, false, true),
        "marker before first packet is untracked");
  a.OnEncoded(7000, 210, true, 214);
  a.OnPacketSent(7000, 222, true, false);
  check(!a.OnPacketSent(7000, 221, false, true), "backward marker timestamp");
  check(a.Take(230).untracked == 2, "invalid sends remain untracked");
  a.OnEncoded(8000, 230, true, 238);
  check(!a.OnPacketSent(8000, 235, true, true), "cannot send before enqueue");
  a.OnEncoded(9000, 250, true, 255);
  check(a.Take(5250).expired == 1 && !a.OnPacketSent(9000, 5251, true, true),
        "expired frame cannot complete");
  a.OnEncoded(10000, 5300, true, 5305);
  a.Reset();
  check(!a.OnPacketDiscarded(10000), "reset clears pending traces");
  if (ok) std::cout << "Video send diagnostics checks passed\n";
  return ok ? 0 : 1;
}
