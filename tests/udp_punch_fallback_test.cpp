#include <cassert>
#include <iostream>
#include <queue>
#include <string>
#include <vector>

#include "ice_utils.h"
#include "punch_config.h"
#include "punch_coordinator.h"
#include "punch_protocol.h"
#include "punch_scheduler.h"

namespace {

using namespace minirtc;
using namespace minirtc::punch;

PunchConfig MakeConfig() {
  PunchConfig c;
  c.mode = PunchMode::PoolWide;
  return c;
}

PunchMappingSnapshot MakeSnapshot(uint64_t socket, const std::string& local_ip,
                                  uint16_t local_port,
                                  const std::string& foundation,
                                  const std::string& mapped_ip,
                                  const std::vector<std::pair<std::string, uint16_t>>& server_ports,
                                  int64_t now_ms) {
  PunchMappingSnapshot s;
  s.socket = socket;
  s.generation = 1;
  s.local_ip = local_ip;
  s.local_port = local_port;
  s.foundation = foundation;
  s.component = 1;
  uint32_t seq = 1;
  for (const auto& [server_ip, mapped_port] : server_ports) {
    s.samples.push_back(
        {socket, 1, server_ip, mapped_ip, 3478, mapped_port, now_ms - 200, seq++});
  }
  return s;
}

void TestSdpCapabilities() {
  const std::string full =
      "v=0\r\n"
      "a=x-minirtc-udp-punch:1\r\n"
      "a=x-minirtc-udp-punch-retry:1\r\n"
      "a=x-minirtc-udp-punch-fallback:1\r\n";
  assert(SupportsUdpPunch(full));
  assert(SupportsUdpPunchRetry(full));
  assert(SupportsUdpPunchFallback(full));

  // Missing retry disables fallback.
  const std::string no_retry =
      "v=0\r\n"
      "a=x-minirtc-udp-punch:1\r\n"
      "a=x-minirtc-udp-punch-fallback:1\r\n";
  assert(!SupportsUdpPunchFallback(no_retry));

  // Duplicate or unknown version disables fallback.
  const std::string dup =
      full + "a=x-minirtc-udp-punch-fallback:1\r\n";
  assert(!SupportsUdpPunchFallback(dup));
  const std::string bad_ver =
      "a=x-minirtc-udp-punch:1\r\n"
      "a=x-minirtc-udp-punch-retry:1\r\n"
      "a=x-minirtc-udp-punch-fallback:2\r\n";
  assert(!SupportsUdpPunchFallback(bad_ver));

  const std::string preserved = PreserveUdpPunchCapability(full, "v=0\n");
  assert(SupportsUdpPunch(preserved));
  assert(SupportsUdpPunchRetry(preserved));
  assert(SupportsUdpPunchFallback(preserved));
}

void TestClassificationAndSelection() {
  const int64_t now = 10000;
  auto single = MakeSnapshot(1, "10.0.0.20", 52697, "f1", "203.0.113.20",
                             {{"192.0.2.1", 52697}}, now);
  auto stable = MakeSnapshot(2, "192.168.1.10", 58670, "f2", "198.51.100.10",
                             {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto dependent = MakeSnapshot(3, "10.0.0.20", 64245, "f3", "203.0.113.20",
                                {{"192.0.2.1", 64245}, {"192.0.2.2", 11740}}, now);

  assert(ClassifyPunchMapping(single, 1, now, 15000, false) == PunchMapping::Unknown);
  assert(ClassifyPunchMapping(single, 1, now, 15000, true) == PunchMapping::SingleSampleObserved);
  assert(ClassifyPunchMapping(stable, 1, now, 15000, false) == PunchMapping::StableObserved);
  assert(ClassifyPunchMapping(dependent, 1, now, 15000, false) == PunchMapping::DependentObserved);

  // Selection without fallback rejects single-sample.
  assert(!SelectPunchMapping({single}, "10.0.0.20", 52697, 1, now, 15000, false).has_value());
  // Selection with fallback accepts single-sample, but prefers stable/dependent on same path.
  auto chosen_single = SelectPunchMapping({single}, "10.0.0.20", 52697, 1, now, 15000, true);
  assert(chosen_single.has_value() && chosen_single->socket == 1);

  auto same_ip_single = MakeSnapshot(4, "10.0.0.20", 50000, "f4", "203.0.113.20",
                                     {{"192.0.2.1", 50000}}, now);
  auto same_ip_dep = MakeSnapshot(5, "10.0.0.20", 50001, "f5", "203.0.113.20",
                                  {{"192.0.2.1", 50001}, {"192.0.2.2", 12345}}, now);
  auto chosen_pref = SelectPunchMapping({same_ip_single, same_ip_dep},
                                        "10.0.0.20", 60000, 1, now, 15000, true);
  assert(chosen_pref.has_value() && chosen_pref->socket == 5);
}

void TestPlanMatrixAndRoleSwap() {
  const int64_t now = 10000;
  const auto cfg = MakeConfig();
  auto offer_stable = MakeSnapshot(1, "192.168.1.10", 58670, "f1", "198.51.100.10",
                                   {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto answer_stable = MakeSnapshot(2, "10.0.0.20", 52697, "f2", "203.0.113.20",
                                    {{"192.0.2.1", 52697}, {"192.0.2.2", 52697}}, now);
  auto offer_dep = MakeSnapshot(5, "192.168.1.10", 64245, "f5", "198.51.100.10",
                                {{"192.0.2.1", 64245}, {"192.0.2.2", 11740}}, now);
  auto answer_dep = MakeSnapshot(3, "10.0.0.20", 64245, "f3", "203.0.113.20",
                                 {{"192.0.2.1", 64245}, {"192.0.2.2", 11740}}, now);
  auto answer_single = MakeSnapshot(4, "10.0.0.20", 52697, "f4", "203.0.113.20",
                                    {{"192.0.2.1", 52697}}, now);

  // Backward compatibility: legacy pool-wide-retry still rejects Stable+Stable.
  auto legacy_a = PunchHello(offer_stable, cfg, 1, now, 25000, true, false);
  auto legacy_b = PunchHello(answer_stable, cfg, 1, now, 25000, true, false);
  assert(legacy_a && legacy_b);
  assert((*legacy_a)["mode"] == "pool-wide-retry");
  assert(!MakePunchPlan(*legacy_a, *legacy_b).has_value());
  assert(!ShouldSwapPunchRolesOnRetry(*legacy_a, *legacy_b));

  // Fallback mode: Stable + Stable succeeds with offer as attempt-1 anchor and swap_on_retry=true.
  auto fb_offer_stable = PunchHello(offer_stable, cfg, 1, now, 25000, true, true);
  auto fb_offer_dep = PunchHello(offer_dep, cfg, 1, now, 25000, true, true);
  auto fb_answer_stable = PunchHello(answer_stable, cfg, 1, now, 25000, true, true);
  auto fb_answer_dep = PunchHello(answer_dep, cfg, 1, now, 25000, true, true);
  auto fb_answer_single = PunchHello(answer_single, cfg, 1, now, 25000, true, true);
  assert(fb_offer_stable && fb_offer_dep && fb_answer_stable && fb_answer_dep &&
         fb_answer_single);
  assert((*fb_offer_stable)["mode"] == "pool-wide-fallback");

  auto plan_ss = MakePunchPlan(*fb_offer_stable, *fb_answer_stable);
  assert(plan_ss.has_value());
  assert((*plan_ss)["anchor"] == "offer");
  assert((*plan_ss)["anchor_endpoint"]["ip"] == "198.51.100.10");
  assert((*plan_ss)["anchor_endpoint"]["port"] == 58670);
  assert((*plan_ss)["peer_ip"] == "203.0.113.20");
  assert(ShouldSwapPunchRolesOnRetry(*fb_offer_stable, *fb_answer_stable));

  // Stable + Dependent: anchor is Stable, NO role swap on retry.
  auto plan_sd = MakePunchPlan(*fb_offer_stable, *fb_answer_dep);
  assert(plan_sd.has_value() && (*plan_sd)["anchor"] == "offer");
  assert(!ShouldSwapPunchRolesOnRetry(*fb_offer_stable, *fb_answer_dep));

  // Dependent + Stable: anchor is answer, NO role swap on retry.
  auto plan_ds = MakePunchPlan(*fb_answer_dep, *fb_offer_stable);
  assert(plan_ds.has_value() && (*plan_ds)["anchor"] == "answer");
  assert(!ShouldSwapPunchRolesOnRetry(*fb_answer_dep, *fb_offer_stable));

  // Stable + SingleSample: anchor is Stable, role swap enabled on retry.
  auto plan_s1 = MakePunchPlan(*fb_offer_stable, *fb_answer_single);
  assert(plan_s1.has_value() && (*plan_s1)["anchor"] == "offer");
  assert(ShouldSwapPunchRolesOnRetry(*fb_offer_stable, *fb_answer_single));

  // SingleSample + Stable: anchor is answer, role swap enabled on retry.
  auto plan_1s = MakePunchPlan(*fb_answer_single, *fb_offer_stable);
  assert(plan_1s.has_value() && (*plan_1s)["anchor"] == "answer");
  assert(ShouldSwapPunchRolesOnRetry(*fb_answer_single, *fb_offer_stable));

  // Dependent + SingleSample: SingleSample anchors, NO role swap on retry.
  auto plan_d1 = MakePunchPlan(*fb_offer_dep, *fb_answer_single);
  assert(plan_d1.has_value());
  assert((*plan_d1)["anchor"] == "answer");
  assert((*plan_d1)["anchor_endpoint"]["ip"] == "203.0.113.20");
  assert((*plan_d1)["anchor_endpoint"]["port"] == 52697);
  assert((*plan_d1)["peer_ip"] == "198.51.100.10");
  assert(!ShouldSwapPunchRolesOnRetry(*fb_offer_dep, *fb_answer_single));

  // SingleSample + Dependent: SingleSample anchors, NO role swap on retry.
  auto plan_1d = MakePunchPlan(*fb_answer_single, *fb_offer_dep);
  assert(plan_1d.has_value());
  assert((*plan_1d)["anchor"] == "offer");
  assert((*plan_1d)["anchor_endpoint"]["ip"] == "203.0.113.20");
  assert((*plan_1d)["anchor_endpoint"]["port"] == 52697);
  assert((*plan_1d)["peer_ip"] == "198.51.100.10");
  assert(!ShouldSwapPunchRolesOnRetry(*fb_answer_single, *fb_offer_dep));

  // Legacy pool-wide-retry rejects Dependent + SingleSample / SingleSample + Dependent.
  assert(!PunchHello(answer_single, cfg, 1, now, 25000, true, false).has_value());
  auto legacy_dep = PunchHello(answer_dep, cfg, 1, now, 25000, true, false);
  assert(legacy_dep.has_value() && (*legacy_dep)["mode"] == "pool-wide-retry");
  Json legacy_single = *fb_answer_single;
  legacy_single["mode"] = "pool-wide-retry";
  assert(!MakePunchPlan(*legacy_dep, legacy_single).has_value());
  assert(!MakePunchPlan(legacy_single, *legacy_dep).has_value());
  assert(!ShouldSwapPunchRolesOnRetry(*legacy_dep, legacy_single));
  assert(!ShouldSwapPunchRolesOnRetry(legacy_single, *legacy_dep));
  assert(!MakePunchPlan(*legacy_a, legacy_single).has_value());
  assert(!MakePunchPlan(legacy_single, *legacy_a).has_value());
  assert(!ShouldSwapPunchRolesOnRetry(*legacy_a, legacy_single));
  assert(!ShouldSwapPunchRolesOnRetry(legacy_single, *legacy_a));

  // Ineligible pairs remain rejected (no reliable anchor).
  assert(!MakePunchPlan(*fb_answer_dep, *fb_answer_dep).has_value());
  assert(!ShouldSwapPunchRolesOnRetry(*fb_answer_dep, *fb_answer_dep));
  assert(!MakePunchPlan(*fb_answer_single, *fb_answer_single).has_value());
  assert(!ShouldSwapPunchRolesOnRetry(*fb_answer_single, *fb_answer_single));
}

void TestNegotiationHandshakeStableStable() {
  const int64_t now = 10000;
  const int64_t deadline = now + 25000;
  const auto cfg = MakeConfig();
  auto offer_snap = MakeSnapshot(1, "192.168.1.10", 58670, "f1", "198.51.100.10",
                                 {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto answer_snap = MakeSnapshot(2, "10.0.0.20", 52697, "f2", "203.0.113.20",
                                  {{"192.0.2.1", 52697}, {"192.0.2.2", 52697}}, now);

  auto offer_hello = PunchHello(offer_snap, cfg, 1, now, 25000, true, true);
  auto answer_hello = PunchHello(answer_snap, cfg, 1, now, 25000, true, true);
  assert(offer_hello && answer_hello);

  Keys keys{};
  for (size_t i = 0; i < 32; ++i) {
    keys.offer_control[i] = static_cast<uint8_t>(i + 1);
    keys.answer_control[i] = static_cast<uint8_t>(i + 33);
    keys.offer_probe[i] = static_cast<uint8_t>(i + 65);
    keys.answer_probe[i] = static_cast<uint8_t>(i + 97);
  }
  const Id gen = GenerationId(GenerationContext("ufragA", "ufragB"));

  std::queue<Bytes> to_answer, to_offer;
  bool offer_started = false, answer_started = false;
  std::string offer_anchor, answer_anchor;

  PunchNegotiation::Hooks offer_hooks;
  offer_hooks.send = [&](const Bytes& b) { to_answer.push(b); };
  offer_hooks.plan = [](const Json& l, const Json& r) { return MakePunchPlan(l, r); };
  offer_hooks.prepare = [&](const Json& p) {
    offer_anchor = p["anchor"].get<std::string>();
    return true;
  };
  offer_hooks.start = [&](const Id&, const Json&, int64_t) { offer_started = true; };
  offer_hooks.random_round = [](Id& r) {
    r.fill(0x42);
    return true;
  };

  PunchNegotiation::Hooks answer_hooks;
  answer_hooks.send = [&](const Bytes& b) { to_offer.push(b); };
  answer_hooks.plan = [](const Json& l, const Json& r) { return MakePunchPlan(r, l); };
  answer_hooks.prepare = [&](const Json& p) {
    answer_anchor = p["anchor"].get<std::string>();
    return true;
  };
  answer_hooks.start = [&](const Id&, const Json&, int64_t) { answer_started = true; };
  answer_hooks.random_round = [](Id& r) {
    r.fill(0x24);
    return true;
  };

  PunchNegotiation offer_neg(true, gen, keys, std::move(offer_hooks));
  PunchNegotiation answer_neg(false, gen, keys, std::move(answer_hooks));
  assert(offer_neg.Begin(*offer_hello, now, deadline));
  assert(answer_neg.Begin(*answer_hello, now, deadline));

  for (int step = 0; step < 16 && (!to_answer.empty() || !to_offer.empty()); ++step) {
    while (!to_answer.empty()) {
      auto pkt = std::move(to_answer.front());
      to_answer.pop();
      answer_neg.Receive(pkt.data(), pkt.size(), now + step * 10);
    }
    while (!to_offer.empty()) {
      auto pkt = std::move(to_offer.front());
      to_offer.pop();
      offer_neg.Receive(pkt.data(), pkt.size(), now + step * 10);
    }
  }

  assert(offer_started && answer_started);
  assert(offer_anchor == "offer" && answer_anchor == "offer");
}

}  // namespace

int main() {
  TestSdpCapabilities();
  TestClassificationAndSelection();
  TestPlanMatrixAndRoleSwap();
  TestNegotiationHandshakeStableStable();
  std::cout << "udp_punch_fallback_test: ALL PASSED\n";
  return 0;
}
