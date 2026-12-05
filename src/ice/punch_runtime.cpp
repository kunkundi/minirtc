#include "punch_runtime.h"

#include <openssl/rand.h>

#include <algorithm>

#include "log.h"
#include "nice/interfaces.h"
#include "nice/punch.h"

namespace minirtc {
using namespace punch;
namespace {
constexpr uint32_t kAckReserve = 32;
constexpr int64_t kInterfaceCheckIntervalUs = 100000;
NiceAddress Address(const std::string& ip, uint16_t port) {
  NiceAddress a;
  nice_address_init(&a);
  if (nice_address_set_from_string(&a, ip.c_str()))
    nice_address_set_port(&a, port);
  return a;
}
std::string Ip(const NiceAddress& a) {
  char ip[NICE_ADDRESS_STRING_LEN] = {};
  nice_address_to_string(&a, ip);
  return ip;
}
std::string Nonce(const Probe& p) {
  return std::string(reinterpret_cast<const char*>(p.nonce.data()),
                     p.nonce.size());
}
}  // namespace
PunchRuntime::PunchRuntime(NiceAgent* a, guint stream, bool offer,
                           uint64_t epoch, const PunchConfig& config,
                           const Keys& keys, Id generation,
                           PunchMappingSnapshot snapshot, int64_t deadline,
                           uint64_t log_id, bool retry_enabled,
                           bool fallback_enabled)
    : agent_(a),
      stream_(stream),
      offer_(offer),
      retry_enabled_(retry_enabled),
      fallback_enabled_(fallback_enabled),
      epoch_(epoch),
      log_id_(log_id),
      local_config_(config),
      agreed_(config),
      keys_(keys),
      generation_(generation),
      snapshot_(std::move(snapshot)),
      original_deadline_(deadline) {
  base_ = Address(snapshot_.local_ip, snapshot_.local_port);
  base_interface_ = QueryBaseInterface();
  base_interface_alive_ = base_interface_ != 0;
  PunchNegotiation::Hooks hooks;
  hooks.send = [this](const Bytes& b) {
    ++control_tx_;
    const int sent =
        nice_agent_send(agent_, stream_, 1, static_cast<guint>(b.size()),
                        reinterpret_cast<const gchar*>(b.data()));
    if (sent != static_cast<int>(b.size())) ++control_tx_errors_;
  };
  hooks.remote_hello = [this](const Json& hello, int64_t now) {
    LOG_DEBUG("ICE punch session={:016x} event=peer-hello", log_id_);
    remote_hello_ = hello;
    int64_t age = 0;
    for (const auto& sample : hello["samples"])
      age = std::max(age, sample["age_ms"].get<int64_t>());
    remote_snapshot_deadline_ =
        now + local_config_.mapping_sample_max_age_ms - age;
  };
  hooks.plan = [this](const Json& local, const Json& remote) {
    return offer_ ? MakePunchPlan(local, remote) : MakePunchPlan(remote, local);
  };
  hooks.prepare = [this](const Json& p) { return Prepare(p); };
  hooks.poll_prepare = [this]() { return PrepareBatch(); };
  hooks.start = [this](const Id& id, const Json&, int64_t t) { Start(id, t); };
  hooks.stage_changed = [this](const char* stage) {
    LOG_DEBUG("ICE punch session={:016x} event=stage stage={}", log_id_, stage);
  };
  hooks.stop = [this](const std::string& reason) { Stop(reason, false); };
  hooks.random_round = [](Id& r) {
    return RAND_bytes(r.data(), static_cast<int>(r.size())) == 1;
  };
  negotiation_ = std::make_unique<PunchNegotiation>(offer, generation, keys,
                                                    std::move(hooks));
}
PunchRuntime::~PunchRuntime() { Stop("disconnect", false); }
bool PunchRuntime::Begin(int64_t now) {
  LOG_DEBUG(
      "ICE punch session={:016x} event=begin sdp_role={} base={}:{} "
      "samples={} remaining_ms={} retry={} fallback={}",
      log_id_, offer_ ? "offer" : "answer", snapshot_.local_ip,
      snapshot_.local_port, snapshot_.samples.size(), original_deadline_ - now,
      retry_enabled_, fallback_enabled_);
  auto hello = PunchHello(snapshot_, local_config_, epoch_, now,
                          original_deadline_ - now, retry_enabled_,
                          fallback_enabled_);
  if (!hello) {
    Stop("ineligible", false);
    return false;
  }
  local_hello_ = *hello;
  return negotiation_->Begin(*hello, now, original_deadline_);
}
guint PunchRuntime::QueryBaseInterface() {
  const auto started = g_get_monotonic_time();
  const auto index = nice_interfaces_get_if_index_by_addr(&base_);
  last_interface_query_us_ = started;
  return index;
}
bool PunchRuntime::BaseAlive(bool refresh_interface) {
  const auto started = g_get_monotonic_time();
  // Windows interface lookup can take several milliseconds. Refresh it on a
  // bounded interval, and at preparation/probe boundaries. Candidate identity
  // is still checked on every call; backend opens/sends also validate the base.
  if (refresh_interface ||
      started - last_interface_query_us_ >= kInterfaceCheckIntervalUs) {
    base_interface_alive_ = QueryBaseInterface() == base_interface_;
  }
  bool found = false;
  if (base_interface_ && base_interface_alive_) {
    GSList* candidates = nice_agent_get_local_candidates(agent_, stream_, 1);
    for (auto* i = candidates; i; i = i->next) {
      const auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_HOST &&
          c->transport == NICE_CANDIDATE_TRANSPORT_UDP &&
          nice_address_equal(&c->addr, &base_) &&
          c->foundation == snapshot_.foundation)
        found = true;
    }
    g_slist_free_full(candidates,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  }
  return found;
}
bool PunchRuntime::Prepare(const Json& p) {
  const auto now = g_get_monotonic_time() / 1000;
  const bool observation_valid =
      ClassifyPunchMapping(snapshot_, epoch_, now,
                           local_config_.mapping_sample_max_age_ms,
                           fallback_enabled_) != PunchMapping::Unknown;
  const auto reject = [this](const char* reason) {
    LOG_DEBUG("ICE punch session={:016x} event=prepare-failed reason={}",
             log_id_, reason);
    return false;
  };
  if (stopped_ || prepare_socket_count_ || !endpoints_.empty())
    return reject("already-prepared");
  if (!BaseAlive(true)) return reject("base-unavailable");
  if (!observation_valid) return reject("local-mapping-unusable");
  if (now >= remote_snapshot_deadline_) return reject("peer-mapping-expired");
  pool_ = (p["anchor"] == "offer") != offer_;
  anchor_ = Address(p["anchor_endpoint"]["ip"], p["anchor_endpoint"]["port"]);
  peer_ip_ = pool_ ? Ip(anchor_) : p["peer_ip"].get<std::string>();
  swap_on_retry_ =
      retry_enabled_ && fallback_enabled_ &&
      ShouldSwapPunchRolesOnRetry(offer_ ? local_hello_ : remote_hello_,
                                  offer_ ? remote_hello_ : local_hello_);
  if (swap_on_retry_ && !pool_) {
    retry_anchor_ = Address(remote_hello_["samples"][0]["ip"],
                            remote_hello_["samples"][0]["port"]);
  }
  // HELLO metadata cannot authorize a third party: require the agreed peer IP
  // and anchor endpoint to exist in the current generation's ICE candidates.
  bool known_ip = false, known_anchor = !pool_;
  GSList* remote = nice_agent_get_remote_candidates(agent_, stream_, 1);
  for (auto* i = remote; i; i = i->next) {
    const auto* c = static_cast<NiceCandidate*>(i->data);
    if (c->type == NICE_CANDIDATE_TYPE_RELAYED ||
        c->transport != NICE_CANDIDATE_TRANSPORT_UDP)
      continue;
    if (Ip(c->addr) == peer_ip_) {
      known_ip = true;
      excluded_ports_.insert(nice_address_get_port(&c->addr));
    }
    if (nice_address_equal(&c->addr, &anchor_)) known_anchor = true;
  }
  g_slist_free_full(remote,
                    reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  if (!known_ip) return reject("peer-ip-missing");
  if (!known_anchor) return reject("anchor-candidate-missing");
  round_ = negotiation_->round();
  const auto& b = p["budget"];
  agreed_.pool_size = b["pool_size"];
  agreed_.target_port_count = b["target_port_count"];
  agreed_.probe_pps = b["probe_pps"];
  agreed_.burst_packets = b["burst_packets"];
  agreed_.pool_probe_rounds = b["pool_probe_rounds"];
  agreed_.round_duration_ms = p["duration_ms"];
  agreed_.ice_finish_reserve_ms = b["ice_finish_reserve_ms"];
  agreed_.probe_packet_budget = b["probe_packet_budget"];
  agreed_.control_packet_budget = b["control_packet_budget"];
  agreed_.promoted_endpoint_limit = b["promoted_endpoint_limit"];
  if (!agreed_.Validate() ||
      !MakePunchDeadlines(now, original_deadline_, agreed_.round_duration_ms,
                          agreed_.ice_finish_reserve_ms)
           .probe)
    return reject("budget-or-window");
  lease_ = std::make_unique<PunchRoundLease>(PunchProcessBudget::Shared());
  if (!lease_->id()) return reject("process-budget");
  if (!pool_) {
    // Sample only what the PROBE allowance can send, before sorting. Cutting
    // a sorted larger sample would systematically omit high-numbered ports.
    const auto count =
        std::min(agreed_.target_port_count,
                 PunchProbeBudget::ProbeLimit(agreed_, kAckReserve));
    ports_ = SamplePunchPorts(count, excluded_ports_, SecurePunchRandom);
    if (ports_.size() != count) return reject("port-sampling");
    excluded_ports_.insert(ports_.begin(), ports_.end());
  }
  prepare_socket_count_ = pool_ ? agreed_.sockets() : 1;
  LOG_DEBUG(
      "ICE punch session={:016x} event=prepare role={} anchor={}:{} "
      "socket_target={} sampled_ports={} swap_on_retry={}",
      log_id_, pool_ ? "pool" : "anchor", Ip(anchor_),
      nice_address_get_port(&anchor_), prepare_socket_count_, ports_.size(),
      swap_on_retry_);
  return true;
}
PunchNegotiation::Preparation PunchRuntime::PrepareBatch() {
  return OpenEndpointsBatch(true);
}
PunchNegotiation::Preparation PunchRuntime::OpenEndpointsBatch(
    bool check_mapping) {
  using Result = PunchNegotiation::Preparation;
  // A socket open cannot be preempted. Yield after at most 4 ms or 8 opens
  // so media I/O and feedback get a dispatch between allocation batches.
  constexpr int64_t kBatchBudgetUs = 4000;
  constexpr uint32_t kBatchSocketLimit = 8;
  const int64_t started = g_get_monotonic_time();
  const int64_t now = started / 1000;
  if (stopped_) return Result::Failed;
  if (check_mapping) {
    const bool observation_valid =
        ClassifyPunchMapping(snapshot_, epoch_, now,
                             local_config_.mapping_sample_max_age_ms,
                             fallback_enabled_) != PunchMapping::Unknown;
    if (now >= original_deadline_ || now >= remote_snapshot_deadline_ ||
        !observation_valid) {
      LOG_DEBUG(
          "ICE punch session={:016x} event=prepare-failed reason=expired "
          "window_ms={} peer_mapping_ms={} local_mapping_valid={}",
          log_id_, original_deadline_ - now, remote_snapshot_deadline_ - now,
          observation_valid);
      return Result::Failed;
    }
  } else {
    // Role-swap retry passes check_mapping=false because attempt 2 starts
    // after ~12-15s of attempt 1 + drain, which can exceed the initial 15s
    // STUN sample age window while the base socket remains verified active
    // within original_deadline_.
    if (now >= original_deadline_ || !BaseAlive(true)) {
      return Result::Failed;
    }
  }
  // Only polled by Tick(), which has already validated the base for this
  // dispatch. Repeating it here doubles the interface/candidate query work.
  if (nice_agent_get_component_state(agent_, stream_, 1) ==
      NICE_COMPONENT_STATE_CONNECTED)
    return Result::Pending;  // A normal recheck cannot authorize new sockets.
  uint32_t opened = 0;
  while (endpoints_.size() < prepare_socket_count_ &&
         opened < kBatchSocketLimit) {
    Endpoint e{};
    e.id = nice_agent_punch_open_v1(agent_, stream_, 1, epoch_, &base_, pool_,
                                    &e.bound);
    if (!e.id) {
      LOG_DEBUG(
          "ICE punch session={:016x} event=prepare-failed reason=socket-open "
          "opened={} target={}",
          log_id_, endpoints_.size(), prepare_socket_count_);
      return Result::Failed;
    }
    // Stop closes partial allocations before READY.
    endpoints_.push_back(e);
    ++opened;
    const int64_t finished = g_get_monotonic_time();
    if (finished - started >= kBatchBudgetUs) break;
  }
  const int64_t finished = g_get_monotonic_time();
  if (finished / 1000 >= original_deadline_ ||
      (check_mapping && finished / 1000 >= remote_snapshot_deadline_)) {
    return Result::Failed;
  }
  return endpoints_.size() < prepare_socket_count_ ? Result::Pending
                                                   : Result::Ready;
}
void PunchRuntime::Start(const Id& round, int64_t now) {
  if (stopped_ || budget_) return;
  const bool observation_valid =
      ClassifyPunchMapping(snapshot_, epoch_, now,
                           local_config_.mapping_sample_max_age_ms,
                           fallback_enabled_) != PunchMapping::Unknown;
  if (!observation_valid || now >= remote_snapshot_deadline_ ||
      !BaseAlive(true)) {
    Stop("ineligible");
    return;
  }
  round_ = round;
  deadlines_ =
      MakePunchDeadlines(now, original_deadline_, agreed_.round_duration_ms,
                         agreed_.ice_finish_reserve_ms);
  if (!deadlines_.probe) {
    Stop("timeout");
    return;
  }
  attempt_ = 1;
  budget_ = std::make_unique<PunchProbeBudget>(agreed_, now, retry_enabled_,
                                               kAckReserve);
  schedule_ = std::make_unique<PunchRoundRobin>(
      pool_ ? endpoints_.size() : ports_.size(),
      pool_ ? agreed_.pool_probe_rounds : 1, now);
  LOG_DEBUG(
      "ICE punch session={:016x} event=start role={} sockets={} ports={} "
      "attempt={} swap_on_retry={}",
      log_id_, pool_ ? "pool" : "anchor", endpoints_.size(), ports_.size(),
      attempt_, swap_on_retry_);
}
void PunchRuntime::Drain() {
  if (draining_ || stopped_) return;
  draining_ = true;
  // Stop new PROBEs only. Keep sockets, pending nonces and the rate-limited
  // ACK sender alive until finish, including replies to the final burst.
  schedule_.reset();
}
bool PunchRuntime::StartRetry(int64_t now) {
  if (!retry_enabled_ || attempt_ != 1) return false;
  // No new HELLO or authentication scope: share the original ICE deadline and
  // replay state. Fallback swaps roles when both peers can anchor so the peer
  // is probed as anchor when the first direction did not converge.
  if (original_deadline_ - now < agreed_.ice_finish_reserve_ms + 1000) {
    return false;
  }
  if (!BaseAlive(true)) {
    Stop("interface-change");
    return false;
  }
  const auto deadlines =
      MakePunchDeadlines(now, original_deadline_, agreed_.round_duration_ms,
                         agreed_.ice_finish_reserve_ms);
  if (!deadlines.probe) return false;
  const bool next_pool = swap_on_retry_ ? !pool_ : pool_;
  if (swap_on_retry_ && next_pool) {
    // Verify the swapped anchor exists in remote_candidates (required by
    // nice_agent_punch_promote) before switching roles; cancel symmetrically
    // if still missing after attempt 1.
    bool known_retry_anchor = false;
    GSList* remote = nice_agent_get_remote_candidates(agent_, stream_, 1);
    for (auto* i = remote; i; i = i->next) {
      const auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_RELAYED ||
          c->transport != NICE_CANDIDATE_TRANSPORT_UDP)
        continue;
      if (nice_address_equal(&c->addr, &retry_anchor_)) {
        known_retry_anchor = true;
        break;
      }
    }
    g_slist_free_full(remote,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    if (!known_retry_anchor) {
      LOG_DEBUG(
          "ICE punch session={:016x} event=retry-failed "
          "reason=retry-anchor-missing",
          log_id_);
      Stop("ineligible", true);
      return false;
    }
  }
  std::vector<uint16_t> sampled_ports;
  if (!next_pool) {
    const auto count =
        std::min(agreed_.target_port_count, budget_->probe_limit());
    sampled_ports = SamplePunchPorts(count, excluded_ports_, SecurePunchRandom);
    if (sampled_ports.size() != count) {
      return false;
    }
  }
  if (!budget_->NextAttempt()) return false;
  LOG_DEBUG(
      "ICE punch session={:016x} event=retry finished_attempt={} next_role={} "
      "probes_tx={} probes_rx={} acks_tx={} acks_matched={} promoted={} "
      "swap={}",
      log_id_, attempt_, next_pool ? "pool" : "anchor", probes_tx_, probes_rx_,
      acks_tx_, acks_matched_, promoted_, swap_on_retry_);
  ++attempt_;
  deadlines_ = deadlines;
  draining_ = false;
  if (swap_on_retry_) {
    nice_agent_punch_stop(agent_, stream_, 1, epoch_, TRUE);
    endpoints_.clear();
    outstanding_.clear();
    acks_.clear();
    ack_cache_.clear();
    schedule_.reset();
    pool_ = next_pool;
    if (pool_) {
      ports_.clear();
      anchor_ = retry_anchor_;
    } else {
      ports_ = std::move(sampled_ports);
      excluded_ports_.insert(ports_.begin(), ports_.end());
    }
    prepare_socket_count_ = pool_ ? agreed_.sockets() : 1;
    retry_preparing_ = true;
    return true;
  }
  if (!pool_) {
    ports_ = std::move(sampled_ports);
    excluded_ports_.insert(ports_.begin(), ports_.end());
  }
  // Sequence numbers, replay windows, pending replies and promotion limits
  // span both attempts. A late first-attempt reply can still establish ICE.
  schedule_ = std::make_unique<PunchRoundRobin>(
      pool_ ? endpoints_.size() : ports_.size(),
      pool_ ? agreed_.pool_probe_rounds : 1, now);
  return true;
}
void PunchRuntime::Stop(const std::string& reason, bool notify) {
  if (stopped_) return;
  stopped_ = true;
  retry_preparing_ = false;
  if (negotiation_) negotiation_->Stop(reason, notify);
  LOG_DEBUG(
      "ICE punch session={:016x} event=stop reason={} attempt={} sockets={} "
      "control_tx_attempts={} control_tx_errors={} control_rx={} direct_rx={} "
      "probes_tx={} probes_rx={} acks_tx={} acks_matched={} "
      "direct_tx_errors={} promoted={} promotion_failures={}",
      log_id_, reason, attempt_, endpoints_.size(), control_tx_,
      control_tx_errors_, control_rx_, direct_rx_, probes_tx_, probes_rx_,
      acks_tx_, acks_matched_, send_errors_, promoted_, promotion_failures_);
  nice_agent_punch_stop(agent_, stream_, 1, epoch_, TRUE);
  if (lease_) lease_->Reset();
  acks_.clear();
  ack_cache_.clear();
  outstanding_.clear();
  schedule_.reset();
  keys_.Clear();
}
bool PunchRuntime::DirectSelected() {
  NiceCandidate *local = nullptr, *remote = nullptr;
  if (!nice_agent_get_selected_pair(agent_, stream_, 1, &local, &remote) ||
      !local || !remote || local->type == NICE_CANDIDATE_TYPE_RELAYED ||
      remote->type == NICE_CANDIDATE_TYPE_RELAYED)
    return false;
  Stop("direct_selected", false);
  return true;
}
bool PunchRuntime::Tick(int64_t now) {
  if (stopped_) return false;
  if (DirectSelected()) return false;
  if (now >= original_deadline_) {
    Stop("timeout");
    return false;
  }
  if (!BaseAlive()) {
    Stop("interface-change");
    return false;
  }
  negotiation_->Tick(now);
  if (stopped_) return false;
  if (!budget_) return true;
  if (retry_preparing_) {
    if (now >= deadlines_.probe) {
      Stop("timeout");
      return false;
    }
    const auto prep = OpenEndpointsBatch(false);
    if (prep == PunchNegotiation::Preparation::Failed) {
      Stop("resources");
      return false;
    }
    if (prep == PunchNegotiation::Preparation::Pending) return true;
    retry_preparing_ = false;
    schedule_ = std::make_unique<PunchRoundRobin>(
        pool_ ? endpoints_.size() : ports_.size(),
        pool_ ? agreed_.pool_probe_rounds : 1, now);
  }
  if (now >= deadlines_.finish) {
    if (!StartRetry(now)) {
      Stop("timeout");
      return false;
    }
    if (retry_preparing_) return true;
  }
  if (!draining_ &&
      (now >= deadlines_.probe || budget_->exhausted() || schedule_->done())) {
    Drain();
  }
  // At most one bounded burst per event-loop dispatch, ACKs before new probes.
  for (uint32_t i = 0; i < agreed_.burst_packets; ++i) {
    if (!acks_.empty()) {
      auto& ack = acks_.front();
      if (!Emit(ack.handle, ack.to, ack.bytes, now, true)) break;
      if (pool_) Promote(ack.handle);
      acks_.pop_front();
      continue;
    }
    if (draining_) break;
    const auto next = schedule_->Peek(now);
    if (!next) break;
    auto& endpoint = endpoints_[pool_ ? *next : 0];
    if (endpoint.promoted) {
      schedule_->Commit(now);
      continue;
    }
    auto to = pool_ ? anchor_ : Address(peer_ip_, ports_[*next]);
    Probe probe;
    probe.socket = endpoint.id;
    if (RAND_bytes(probe.nonce.data(), static_cast<int>(probe.nonce.size())) !=
            1 ||
        !sequence_) {
      Stop("resources");
      break;
    }
    auto bytes = Encode(
        {Kind::Probe, generation_, round_, sequence_, ProbePayload(probe)},
        offer_ ? keys_.offer_probe : keys_.answer_probe);
    if (!Emit(endpoint.id, to, bytes, now, false)) break;
    ++sequence_;
    outstanding_.emplace(Nonce(probe), Outstanding{endpoint.id, to});
    schedule_->Commit(now);
  }
  return !stopped_;
}
bool PunchRuntime::Emit(uint64_t handle, const NiceAddress& to,
                        const Bytes& bytes, int64_t now, bool ack) {
  if (stopped_ || !lease_ || !lease_->id() || !budget_ || bytes.empty() ||
      now >= deadlines_.finish ||
      (!ack && (draining_ || now >= deadlines_.probe)))
    return false;
  // Check local availability before process arbitration; deferred scheduling
  // is not a send attempt. Both token debits happen on this owning context.
  if (!budget_->Ready(now, ack)) return false;
  if (!PunchProcessBudget::Shared().Take(lease_->id(), ack, now)) return false;
  if (!budget_->Take(now, ack)) return false;
  const int sent = nice_agent_punch_send(agent_, stream_, 1, epoch_, handle,
                                         &to, bytes.data(), bytes.size());
  if (sent != static_cast<int>(bytes.size())) {
    ++send_errors_;
  } else if (ack) {
    ++acks_tx_;
  } else {
    ++probes_tx_;
  }
  return true;  // Attempt committed even if the kernel rejects the send.
}
bool PunchRuntime::Promote(uint64_t id) {
  if (!pool_ || stopped_) return false;
  auto it = std::find_if(endpoints_.begin(), endpoints_.end(),
                         [&](const Endpoint& e) { return e.id == id; });
  if (it == endpoints_.end() || it->promoted ||
      promoted_ >= agreed_.promoted_endpoint_limit)
    return false;
  if (!nice_agent_punch_promote(agent_, stream_, 1, epoch_, id, &anchor_)) {
    if (++promotion_failures_ == 1)
      LOG_DEBUG(
          "ICE punch session={:016x} event=promotion-failed local_port={} "
          "anchor={}:{}",
          log_id_, nice_address_get_port(&it->bound), Ip(anchor_),
          nice_address_get_port(&anchor_));
    return false;
  }
  it->promoted = true;
  ++promoted_;
  LOG_DEBUG(
      "ICE punch session={:016x} event=promoted local_port={} anchor={}:{}",
      log_id_, nice_address_get_port(&it->bound), Ip(anchor_),
      nice_address_get_port(&anchor_));
  return true;
}
void PunchRuntime::Control(const uint8_t* data, size_t size, int64_t now) {
  if (stopped_) return;
  ++control_rx_;
  negotiation_->Receive(data, size, now);
}
void PunchRuntime::Direct(uint64_t epoch, uint64_t handle,
                          const NiceCandidate* packet, const uint8_t* bytes,
                          size_t size, int64_t now) {
  if (stopped_ || retry_preparing_ || !budget_ || now >= deadlines_.finish ||
      epoch != epoch_ || !packet)
    return;
  ++direct_rx_;
  auto it = std::find_if(endpoints_.begin(), endpoints_.end(),
                         [&](const Endpoint& e) { return e.id == handle; });
  if (it == endpoints_.end() ||
      !nice_address_equal(&it->bound, &packet->base_addr) ||
      Ip(packet->addr) != peer_ip_ ||
      (pool_ && !nice_address_equal(&packet->addr, &anchor_)))
    return;
  auto p = Decode(bytes, size, offer_ ? keys_.answer_probe : keys_.offer_probe,
                  Domain::Probe, generation_);
  if (!p || p->round != round_) {
    return;
  }
  const auto replay =
      probe_replay_.Accept(p->sequence, Bytes(bytes, bytes + size));
  if (replay == ReplayWindow::Result::TooOld ||
      replay == ReplayWindow::Result::Conflict)
    return;
  const auto probe = *ParseProbe(p->payload);
  if (p->kind == Kind::Ack) {
    auto found = outstanding_.find(Nonce(probe));
    if (found == outstanding_.end() || found->second.handle != handle ||
        probe.socket != handle ||
        !nice_address_equal(&found->second.destination, &packet->addr))
      return;
    outstanding_.erase(found);
    ++acks_matched_;
    Promote(handle);
  } else {
    if (++probes_rx_ == 1)
      LOG_DEBUG(
          "ICE punch session={:016x} event=first-valid-probe local_port={} "
          "peer={}:{}",
          log_id_, nice_address_get_port(&it->bound), Ip(packet->addr),
          nice_address_get_port(&packet->addr));
    if (acks_.size() >= 8 || !sequence_) return;
    const auto cached = ack_cache_.find(p->sequence);
    if (cached != ack_cache_.end()) {
      acks_.push_back(cached->second);
      return;
    }
    auto ack = Encode({Kind::Ack, generation_, round_, sequence_++, p->payload},
                      offer_ ? keys_.offer_probe : keys_.answer_probe);
    Ack response{handle, packet->addr, std::move(ack)};
    if (ack_cache_.size() == 256) ack_cache_.erase(ack_cache_.begin());
    ack_cache_.emplace(p->sequence, response);
    acks_.push_back(std::move(response));
  }
}
}  // namespace minirtc
