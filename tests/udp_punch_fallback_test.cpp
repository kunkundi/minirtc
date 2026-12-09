#include <iostream>
#include <queue>
#include <string>
#include <vector>

#include "ice_utils.h"
#include "punch_config.h"
#include "punch_coordinator.h"
#include "punch_protocol.h"
#include "punch_scheduler.h"

// Keep test assertions active after the library headers use the build's NDEBUG.
#undef NDEBUG
#include <cassert>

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
      "a=x-minirtc-udp-punch-stable-pair:1\r\n";
  assert(SupportsUdpPunch(full));
  assert(SupportsUdpPunchRetry(full));
  assert(SupportsUdpPunchStablePair(full));

  // Missing retry disables fallback.
  const std::string no_retry =
      "v=0\r\n"
      "a=x-minirtc-udp-punch:1\r\n"
      "a=x-minirtc-udp-punch-stable-pair:1\r\n";
  assert(!SupportsUdpPunchStablePair(no_retry));

  // Duplicate or unknown version disables fallback.
  const std::string dup =
      full + "a=x-minirtc-udp-punch-stable-pair:1\r\n";
  assert(!SupportsUdpPunchStablePair(dup));
  const std::string bad_ver =
      "a=x-minirtc-udp-punch:1\r\n"
      "a=x-minirtc-udp-punch-retry:1\r\n"
      "a=x-minirtc-udp-punch-stable-pair:2\r\n";
  assert(!SupportsUdpPunchStablePair(bad_ver));

  const std::string preserved = PreserveUdpPunchCapability(full, "v=0\n");
  assert(SupportsUdpPunch(preserved));
  assert(SupportsUdpPunchRetry(preserved));
  assert(SupportsUdpPunchStablePair(preserved));
}

void TestClassificationAndSelection() {
  const int64_t now = 10000;
  auto single = MakeSnapshot(1, "10.0.0.20", 52697, "f1", "203.0.113.20",
                             {{"192.0.2.1", 52697}}, now);
  auto stable = MakeSnapshot(2, "192.168.1.10", 58670, "f2", "198.51.100.10",
                             {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto dependent = MakeSnapshot(3, "10.0.0.20", 64245, "f3", "203.0.113.20",
                                {{"192.0.2.1", 64245}, {"192.0.2.2", 11740}}, now);

  assert(ClassifyPunchMapping(single, 1, now) == PunchMapping::Unknown);
  assert(ClassifyPunchMapping(stable, 1, now) == PunchMapping::StableObserved);
  assert(ClassifyPunchMapping(dependent, 1, now) == PunchMapping::DependentObserved);
  assert(!SelectPunchMapping({single}, "10.0.0.20", 52697, 1, now));
}

void TestPlanMatrix() {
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

  const auto stable_a = PunchHello(offer_stable, cfg, 1, now, 25000, true);
  const auto stable_b = PunchHello(answer_stable, cfg, 1, now, 25000, true);
  const auto dep_a = PunchHello(offer_dep, cfg, 1, now, 25000, true);
  const auto dep_b = PunchHello(answer_dep, cfg, 1, now, 25000, true);
  assert(stable_a && stable_b && dep_a && dep_b);
  assert((*stable_a)["mode"] == "pool-wide-retry");
  assert(!MakePunchPlan(*stable_a, *stable_b));

  const auto plan_ss = MakePunchPlan(*stable_a, *stable_b, true);
  assert(plan_ss && (*plan_ss)["max_attempts"] == 1);
  assert((*plan_ss)["anchor"] == "offer");
  assert((*plan_ss)["anchor_endpoint"]["ip"] == "198.51.100.10");
  assert((*plan_ss)["anchor_endpoint"]["port"] == 58670);
  assert((*plan_ss)["peer_ip"] == "203.0.113.20");

  const auto plan_sd = MakePunchPlan(*stable_a, *dep_b, true);
  const auto plan_ds = MakePunchPlan(*dep_a, *stable_b, true);
  assert(plan_sd && (*plan_sd)["anchor"] == "offer");
  assert(plan_ds && (*plan_ds)["anchor"] == "answer");
  assert(plan_sd == MakePunchPlan(*stable_a, *dep_b));
  assert(plan_ds == MakePunchPlan(*dep_a, *stable_b));
  assert(!MakePunchPlan(*dep_a, *dep_b, true));
  assert(!PunchHello(answer_single, cfg, 1, now, 25000, true));
}

void TestNegotiationHandshakeStableStable() {
  const int64_t now = 10000;
  const int64_t deadline = now + 25000;
  const auto cfg = MakeConfig();
  auto offer_snap = MakeSnapshot(1, "192.168.1.10", 58670, "f1", "198.51.100.10",
                                 {{"192.0.2.1", 58670}, {"192.0.2.2", 58670}}, now);
  auto answer_snap = MakeSnapshot(2, "10.0.0.20", 52697, "f2", "203.0.113.20",
                                  {{"192.0.2.1", 52697}, {"192.0.2.2", 52697}}, now);

  auto offer_hello = PunchHello(offer_snap, cfg, 1, now, 25000, true);
  auto answer_hello = PunchHello(answer_snap, cfg, 1, now, 25000, true);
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
  offer_hooks.plan = [](const Json& l, const Json& r) { return MakePunchPlan(l, r, true); };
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
  answer_hooks.plan = [](const Json& l, const Json& r) { return MakePunchPlan(r, l, true); };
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

  for (int64_t t = now; t < deadline && !(offer_started && answer_started); t += 10) {
    offer_neg.Tick(t);
    answer_neg.Tick(t);
    while (!to_answer.empty()) {
      auto pkt = std::move(to_answer.front());
      to_answer.pop();
      answer_neg.Receive(pkt.data(), pkt.size(), t);
    }
    while (!to_offer.empty()) {
      auto pkt = std::move(to_offer.front());
      to_offer.pop();
      offer_neg.Receive(pkt.data(), pkt.size(), t);
    }
  }

  assert(offer_started && answer_started);
  assert(offer_anchor == "offer" && answer_anchor == "offer");
}

}  // namespace

int main() {
  TestSdpCapabilities();
  TestClassificationAndSelection();
  TestPlanMatrix();
  TestNegotiationHandshakeStableStable();
  std::cout << "udp_punch_fallback_test: ALL PASSED\n";
  return 0;
}
