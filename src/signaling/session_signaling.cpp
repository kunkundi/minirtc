#include "session_signaling.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include "ice_server_config.h"
#include "log.h"
#include "join_failure.h"

namespace minirtc {
namespace {
using Json = nlohmann::json;
const char* SignalStatusToString(MiniRtcSignalStatus status) {
  switch (status) {
    case MiniRtcSignalConnecting:
      return "connecting";
    case MiniRtcSignalConnected:
      return "connected";
    case MiniRtcSignalFailed:
      return "failed";
    case MiniRtcSignalClosed:
      return "closed";
    case MiniRtcSignalReconnecting:
      return "reconnecting";
    case MiniRtcSignalServerRestarting:
      return "server_restarting";
    case MiniRtcSignalServerClosed:
      return "server_closed";
    case MiniRtcSignalTlsCertError:
      return "tls_cert_error";
    default:
      return "unknown";
  }
}

Json LegacyIce(const Json& message) {
  const auto it = message.find("turn");
  if (it == message.end() || !it->is_object()) return {};
  const auto& turn = *it;
  int64_t expires;
  if (!turn.contains("host") || !turn["host"].is_string() || !turn.contains("port") ||
      !turn["port"].is_number_integer() || turn["port"] < 1 || turn["port"] > 65535 ||
      !ReadIceExpiry(turn, expires) || !turn.contains("username") || !turn.contains("password"))
    return {};
  const std::string address =
      StunEndpoint{turn["host"].get<std::string>(), turn["port"].get<uint16_t>()}.ToString();
  Json ice{{"version", 1},
           {"id", "0"},
           {"expires_at", expires},
           {"servers", Json::array({{{"urls", Json::array({"turn:" + address + "?transport=udp",
                                                           "turn:" + address + "?transport=tcp"})},
                                     {"username", turn["username"]},
                                     {"credential", turn["password"]},
                                     {"expires_at", expires}},
                                    {{"urls", "stun:" + address}}})}};
  IceServerConfiguration parsed;
  return ParseIceServerConfiguration(ice, parsed) ? ice : Json{};
}
bool ValidId(const std::string& id) {
  return !id.empty() && id.size() <= 128 && id.find('\0') == std::string::npos;
}
}  // namespace

SessionSignaling::SessionSignaling(std::shared_ptr<SignalSender> sender, Callbacks callbacks)
    : sender_(std::move(sender)), callbacks_(std::move(callbacks)) {}

int SessionSignaling::SendJoinLocked(const std::string& transmission_id) {
  if (tracked_join_.id && tracked_join_.Poll() != MiniRtcJoinProgressWaitingForLogin) return 0;

  Json message = {
      {"type", "join_transmission"}, {"user_id", device_}, {"transmission_id", transmission_id}};
  if (join_delivery_enabled_) {
    const auto target = transmission_id.substr(0, transmission_id.find('@'));
    const auto id = std::to_string(tracked_join_.id ? tracked_join_.id : ++join_sequence_);
    outgoing_[target] = {id, std::chrono::steady_clock::now()};
    message["request_id"] = id;
  }

  const bool submitted = sender_ && sender_->Send(message.dump()) == 0;
  if (tracked_join_.id) {
    tracked_join_.submitted = submitted;
    tracked_join_.phase = submitted ? MiniRtcJoinProgressSubmitted : MiniRtcJoinProgressSendFailed;
    if (!submitted)
      outgoing_.erase(tracked_join_.target);
    else
      LOG_INFO("ID join attempt={} stage=submitted elapsed_ms={}", tracked_join_.id,
               tracked_join_.ElapsedMs());
  }
  if (submitted) {
    if (join_delivery_enabled_ && callbacks_.verify_transport) callbacks_.verify_transport();
    LOG_INFO("Sending join transmission request");
    LOG_DEBUG("[{}] Join transmission [{}]", device_,
              transmission_id.substr(0, transmission_id.find('@')));
  }

  return submitted || tracked_join_.id ? 0 : -1;
}

// Keep transport errors after handoff on the existing ICE callback path.
bool SessionSignaling::FailPendingOffer() {
  std::lock_guard lock(mutex_);
  tracked_join_.Poll();
  if (!tracked_join_.id || tracked_join_.phase == MiniRtcJoinProgressNegotiating) return true;
  if (!tracked_join_.WaitingForOffer()) return false;
  tracked_join_.phase = MiniRtcJoinProgressInvalidOffer;
  return true;
}

MiniRtcSignalStatus SessionSignaling::SetStatus(MiniRtcSignalStatus status) {
  std::lock_guard lock(mutex_);
  const auto previous = status_;
  if (status_seen_ && status == previous) return previous;
  status_ = status;
  status_seen_ = true;
  if (status == MiniRtcSignalConnected) {
    if (previous != status && !tracked_join_.WaitingForOffer()) outgoing_.clear();
    if (pending_join_) {
      auto target = std::move(*pending_join_);
      pending_join_.reset();
      SendJoinLocked(target);
    }
    ReplayLocked();
    return previous;
  }
  tracked_join_.Poll();
  if (status == MiniRtcSignalClosed || status == MiniRtcSignalFailed) pending_join_.reset();
  if (status == MiniRtcSignalClosed) {
    outgoing_.clear();
    legacy_ice_ = {};
    deliveries_.clear();
  }
  if (tracked_join_.Waiting()) {
    if (status == MiniRtcSignalTlsCertError)
      tracked_join_.phase = MiniRtcJoinProgressCertificateError;
    else if (tracked_join_.WaitingForOffer() || status == MiniRtcSignalFailed ||
             status == MiniRtcSignalClosed || status == MiniRtcSignalServerClosed)
      tracked_join_.phase = MiniRtcJoinProgressSignalInterrupted;
    if (!tracked_join_.Waiting()) pending_join_.reset();
  }
  return previous;
}

bool SessionSignaling::CommitOffer(const std::string& remote) {
  std::lock_guard lock(mutex_);
  if (!tracked_join_.AcceptsOffer(remote)) return false;
  if (tracked_join_.id) tracked_join_.phase = MiniRtcJoinProgressNegotiating;
  return true;
}

std::function<void()> SessionSignaling::FirstFrame(const std::string& remote,
                                                   const std::string& transmission) {
  std::lock_guard lock(mutex_);
  const auto it = outgoing_.find(remote);
  if (it == outgoing_.end() || remote != transmission) return {};
  return [sender = std::weak_ptr<SignalSender>(sender_), transmission, attempt = it->second] {
    if (auto transport = sender.lock()) {
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - attempt.submitted)
                               .count();
      transport->Send(Json{
          {"type", "join_first_frame"},
          {"transmission_id", transmission},
          {"request_id", attempt.id},
          {"elapsed_ms",
           elapsed}}.dump());
    }
  };
}

int SessionSignaling::Disconnect(const std::string& transmission, const std::string& remote) {
  std::lock_guard lock(mutex_);
  return DisconnectLocked(transmission, remote);
}
int SessionSignaling::DisconnectLocked(const std::string& transmission, const std::string& remote) {
  if (status_ != MiniRtcSignalConnected) return -1;
  const Json departure{{"type", "disconnect_peer"},
                       {"user_id", device_},
                       {"transmission_id", transmission},
                       {"remote_user_id", remote}};
  return sender_->Send(departure.dump());
}

MiniRtcJoinProgress SessionSignaling::PollJoin(uint64_t id) {
  std::lock_guard lock(mutex_);
  if (!id || tracked_join_.id != id) return MiniRtcJoinProgressUnknown;
  const auto phase = tracked_join_.Poll();
  if (!tracked_join_.Waiting()) pending_join_.reset();
  return phase;
}

void SessionSignaling::CancelJoin(uint64_t id) {
  std::lock_guard lock(mutex_);
  if (!id || tracked_join_.id != id) return;
  tracked_join_.Poll();
  if (tracked_join_.Waiting()) tracked_join_.phase = MiniRtcJoinProgressCancelled;
  pending_join_.reset();
}

int SessionSignaling::Join(const std::string& transmission_id, uint64_t attempt_id,
                           uint32_t timeout_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (tracked_join_.id) return -1;  // A tracked viewer owns this peer until teardown.
  if (attempt_id) {
    if (pending_join_ || !outgoing_.empty()) return -1;
    const auto now = TrackedJoin::Clock::now();
    tracked_join_.id = attempt_id;
    tracked_join_.target = transmission_id.substr(0, transmission_id.find('@'));
    tracked_join_.started = now;
    tracked_join_.deadline = now + std::chrono::milliseconds(timeout_ms);
    tracked_join_.phase = MiniRtcJoinProgressWaitingForLogin;
  }
  if (MiniRtcSignalConnected == status_) {
    return SendJoinLocked(transmission_id);
  }

  if ((attempt_id && !status_seen_) || status_ == MiniRtcSignalConnecting ||
      status_ == MiniRtcSignalReconnecting ||
      status_ == MiniRtcSignalServerRestarting) {
    pending_join_ = transmission_id;
    LOG_INFO("Queue join transmission until signal login completes");
    return 0;
  }

  if (attempt_id) {
    tracked_join_.phase = status_ == MiniRtcSignalTlsCertError ? MiniRtcJoinProgressCertificateError
                                                               : MiniRtcJoinProgressSignalInterrupted;
    return 0;
  }
  LOG_ERROR("Signal server not connected, status = [{}]", SignalStatusToString(status_));
  return -1;
}

int SessionSignaling::Leave(const std::string& transmission_id) {
  std::lock_guard lock(mutex_);
  if (tracked_join_.Waiting()) tracked_join_.phase = MiniRtcJoinProgressCancelled;
  outgoing_.erase(transmission_id.substr(0, transmission_id.find('@')));
  if (pending_join_ || (tracked_join_.id && !tracked_join_.submitted)) {
    pending_join_.reset();
    return 0;
  }
  if (status_ != MiniRtcSignalConnected || !sender_) return -1;
  const Json message{{"type", "user_leave_transmission"},
                     {"user_id", device_},
                     {"transmission_id", transmission_id}};
  return sender_->Send(message.dump()) == 0 ? 0 : -1;
}

void SessionSignaling::LoggedIn(const std::string& device, const Json& login) {
  std::lock_guard lock(mutex_);
  if (device != device_) {
    ClearSessionsLocked();
    deliveries_.clear();
    device_ = device;
  }
  pending_.clear();
  // Login flags and legacy ICE are server-provided; read them defensively so a
  // type-mismatched field cannot throw out of the login callback.
  const auto int_flag = [&](const char* key) {
    const auto it = login.find(key);
    return it != login.end() && it->is_number_integer() ? it->get<int>() : 0;
  };
  join_delivery_enabled_ = int_flag("join_delivery_version") == 1;
  require_ice_ = int_flag("ice_config_version") == 1;
  try {
    legacy_ice_ = require_ice_ ? Json{} : LegacyIce(login);
  } catch (const std::exception& error) {
    LOG_WARN("Ignored malformed login ICE payload: {}", error.what());
    legacy_ice_ = {};
  }
}

void SessionSignaling::AssignDevice(const std::string& device) {
  std::lock_guard lock(mutex_);
  if (device == device_) return;
  ClearSessionsLocked();
  deliveries_.clear();
  device_ = device;
}

void SessionSignaling::ClearSessions() {
  std::lock_guard lock(mutex_);
  ClearSessionsLocked();
}

void SessionSignaling::ClearSessionsLocked() {
  ++revision_;
  active_.clear();
  pending_.clear();
  departures_.clear();
}

bool SessionSignaling::Receive(const Json& message, const std::string& wire) try {
  if (!message.is_object() || !message.contains("type") || !message["type"].is_string()) return false;
  const auto& type = message["type"].get_ref<const std::string&>();
  if (type == "join_delivery") return ConsumeDelivery(message);
  if (type == "session_ticket")
    StageTicket(message);
  else if (type == "user_leave_transmission")
    End(message);
  else if (type == "user_join_transmission") {
    const auto status = message.value("status", "");
    if (status == "success")
      Admit(message, false);
    else if (status == "failed")
      Reject(message);
  } else if (type == "offer") {
    if (!callbacks_.route) Admit(message, true);
  } else if (callbacks_.route &&
             (type == "answer" || type == "video_update" || type == "new_candidate" ||
              type == "new_candidate_mid")) {
    Forward(message, wire);
  } else if (type == "turn_credentials") {
    std::lock_guard lock(mutex_);
    if (!require_ice_ && message.value("status", "") == "success") {
      auto ice = LegacyIce(message);
      if (!ice.is_null()) legacy_ice_ = std::move(ice);
    }
  } else if (type != "session_resumed")
    return false;
  return true;
} catch (const std::exception& error) {
  // Consume malformed internal messages instead of forwarding them as app data.
  LOG_WARN("Ignored malformed session signal: {}", error.what());
  return true;
}

void SessionSignaling::Route(const Binding& session, MiniRtcSessionSignalType type,
                             const std::string& data) {
  const MiniRtcSessionSignal signal{type, session->id_, session->transmission_.c_str(),
                                    session->remote_.c_str(), data.empty() ? nullptr : data.data(),
                                    data.size()};
  try {
    if (callbacks_.route(signal) == 0) return;
  } catch (...) {
    LOG_WARN("Session routing callback failed");
  }
  session->Observe(MiniRtcSessionAborted);
}

void SessionSignaling::Forward(const Json& message, const std::string& wire) {
  std::unique_lock lock(mutex_);
  const auto it = active_.find(message.value("remote_user_id", ""));
  if (it == active_.end() || message.value("transmission_id", "") != it->second->transmission_) return;
  const auto session = it->second;
  lock.unlock();
  Route(session, MiniRtcSessionMessage, wire);
}

int SessionSignaling::ReportSessionEvent(uint64_t id, MiniRtcSessionEvent event) {
  if (!id || event < MiniRtcSessionConnected || event > MiniRtcSessionAborted) return -1;
  std::unique_lock lock(mutex_);
  const auto it = std::find_if(active_.begin(), active_.end(),
                               [id](const auto& entry) { return entry.second->id_ == id; });
  if (it == active_.end()) return -1;
  const auto session = it->second;
  lock.unlock();
  return session->Observe(event) ? 0 : -1;
}

bool SessionSignaling::ConsumeDelivery(const Json& message) {
  std::lock_guard lock(mutex_);
  if (!message.contains("request_id")) return tracked_join_.id != 0;
  const auto it = outgoing_.find(message.value("transmission_id", ""));
  if (it == outgoing_.end() || message.at("request_id") != it->second.id) return true;
  if (tracked_join_.id && tracked_join_.target == it->first) {
    tracked_join_.Poll();
    if (!tracked_join_.WaitingForOffer()) return true;
    if (message.value("status", "") == "received" && tracked_join_.phase == MiniRtcJoinProgressSubmitted)
      tracked_join_.phase = MiniRtcJoinProgressReceived;
  }
  return false;  // Also expose a matched delivery notice to the application.
}

void SessionSignaling::Reject(const Json& message) {
  const auto target = message.value("transmission_id", "");
  {
    std::lock_guard lock(mutex_);
    if (message.contains("request_id")) {
      const auto it = outgoing_.find(target);
      if (it == outgoing_.end() || message["request_id"] != it->second.id) return;
      outgoing_.erase(it);
    }
    if (tracked_join_.id) {
      tracked_join_.Poll();
      if (target != tracked_join_.target || !tracked_join_.WaitingForOffer()) return;
      tracked_join_.phase = MiniRtcJoinProgressRejected;
    }
  }
  if (callbacks_.rejected) callbacks_.rejected(target, ParseJoinFailure(message).status, message);
}

void SessionSignaling::StageTicket(const Json& message) {
  std::lock_guard lock(mutex_);
  if (status_ != MiniRtcSignalConnected || device_.empty()) return;
  const auto tx = message.value("transmission_id", "");
  const auto host = message.value("host_id", ""), guest = message.value("guest_id", "");
  const auto remote = device_ == host ? guest : host;
  const auto token = message.value("token", "");
  if (tx == host && (device_ == host || device_ == guest) && remote != device_ && ValidId(remote) &&
      token.size() == 64) {
    // A replayed ticket/grant pair may follow the next admission's ticket.
    const bool replay = std::any_of(deliveries_.begin(), deliveries_.end(), [&](const Delivery& d) {
      return d.remote == remote && d.token == token;
    });
    if (!replay || !pending_.count(remote)) pending_[remote] = message;
  }
}

void SessionSignaling::End(const Json& message) {
  std::unique_lock lock(mutex_);
  const auto remote = message.value("user_id", ""), tx = message.value("transmission_id", "");
  if (device_.empty() || remote == device_ || !ValidId(remote) || !ValidId(tx)) return;
  if (tx != device_ && tx != remote) return;
  pending_.erase(remote);
  tracked_join_.Poll();
  if (tracked_join_.WaitingForOffer() && tracked_join_.target == remote &&
      message.value("request_id", Json{}) == std::to_string(tracked_join_.id))
    tracked_join_.phase = MiniRtcJoinProgressRemoteLeft;
  if (callbacks_.route) {
    const auto it = active_.find(remote);
    if (it == active_.end() || it->second->transmission_ != tx) return;
    const auto session = it->second;
    lock.unlock();
    Route(session, MiniRtcSessionEnd, {});
    return;
  }
  lock.unlock();
  if (callbacks_.leave) callbacks_.leave(remote, tx);
}

void SessionSignaling::Admit(const Json& message, bool offer) {
  std::unique_lock lock(mutex_);
  if (status_ != MiniRtcSignalConnected) return;
  const auto tx = message.value("transmission_id", "");
  const auto remote = message.value(offer ? "remote_user_id" : "user_id", "");
  if (device_.empty() || !ValidId(remote) || remote == device_ || !ValidId(tx) ||
      (!offer && tx != device_))
    return;
  const auto delivery = !offer ? message.value("delivery_id", "") : "";
  if (!delivery.empty()) {
    // A receipt acknowledges delivery, independently of media setup. A retry
    // after a lost receipt must never start a second negotiation.
    sender_->Send(Json{{"type", "join_receipt"}, {"transmission_id", tx},
                       {"user_id", remote}, {"delivery_id", delivery}}.dump());
    const auto old = std::find_if(deliveries_.begin(), deliveries_.end(), [&](const Delivery& d) {
      return d.remote == remote && d.id == delivery;
    });
    const auto pending = pending_.find(remote);
    if (old != deliveries_.end()) {
      if (pending != pending_.end() && pending->second.at("token") == old->token) pending_.erase(pending);
      return;
    }
    deliveries_.push_back({remote, delivery, pending == pending_.end()
        ? "" : pending->second.at("token").get<std::string>()});
    if (deliveries_.size() > 256) deliveries_.pop_front();
  }
  SessionNegotiation setup{remote, tx, {}, {}, {}};
  if (offer) {
    if (tracked_join_.id &&
        (tracked_join_.target != tx || !tracked_join_.AcceptsOffer(remote) ||
         (message.contains("request_id") && message["request_id"] != std::to_string(tracked_join_.id))))
      return;
    if (!message.contains("sdp") || !message["sdp"].is_string() ||
        message["sdp"].get_ref<const std::string&>().empty()) {
      lock.unlock();
      FailPendingOffer();
      return;
    }
    setup.offer = message["sdp"].get<std::string>();
    if (message.contains("video_update")) setup.video_update = message["video_update"];
  }
  if (message.contains("ice"))
    setup.ice = message["ice"];
  else if (!require_ice_)
    setup.ice = message.contains("turn") ? LegacyIce(message) : legacy_ice_;

  auto session = std::make_shared<SignalingSession>();
  session->owner_ = shared_from_this();
  session->revision_ = revision_;
  session->remote_ = remote;
  session->transmission_ = tx;
  const auto generation = message.find("route_generation");
  if (generation != message.end() && generation->is_string() &&
      generation->get_ref<const std::string&>().size() == 32)
    session->route_generation_ = generation->get<std::string>();
  if (auto ticket = pending_.extract(remote); ticket)
    session->ticket_ = std::move(ticket.mapped());
  else if (offer) {
    auto current = active_.find(remote);
    if (current != active_.end()) session->ticket_ = current->second->ticket_;
  }
  if (callbacks_.route) {
    if (!setup.ice.is_object()) return;
    const auto ice = setup.ice.dump();
    // The registration commits the grant now. Its owner can select the media
    // endpoint asynchronously without retaining a signaling callback or lock.
    static std::atomic<uint64_t> next_id{0};
    session->id_ = ++next_id;
    session->accepting_ = false;
    departures_.erase(remote);
    active_[remote] = session;
    lock.unlock();
    Route(session, MiniRtcSessionStart, ice);
    return;
  }
  lock.unlock();
  try {
    if (callbacks_.negotiate) callbacks_.negotiate(setup, session);
  } catch (...) {
    LOG_WARN("Session admission callback failed");
  }
  lock.lock();
  session->accepting_ = false;
  if (session->revision_ == revision_ && !session->activated_ && !session->ticket_.is_null() &&
      delivery.empty())
    pending_.try_emplace(remote, std::move(session->ticket_));
}

void SignalingSession::Activate() {
  if (auto owner = owner_.lock()) {
    std::lock_guard lock(owner->mutex_);
    if (!accepting_ || activated_ || revision_ != owner->revision_) return;
    activated_ = true;
    owner->departures_.erase(remote_);
    owner->active_[remote_] = shared_from_this();
  }
}

bool SignalingSession::Observe(MiniRtcSessionEvent event) {
  const auto owner = owner_.lock();
  if (!owner) return false;
  std::lock_guard lock(owner->mutex_);
  const auto it = owner->active_.find(remote_);
  if (it == owner->active_.end() || it->second.get() != this) return false;
  if (event == MiniRtcSessionClosed || event == MiniRtcSessionAborted) {
    if (event == MiniRtcSessionAborted) owner->DisconnectLocked(transmission_, remote_);
    owner->Report(*this, false, false);
    owner->active_.erase(it);
  } else if (event == MiniRtcSessionConnected) {
    if (!connected_) {
      connected_ = true;
      owner->Report(*this, true, false);
    }
  } else if (!route_generation_.empty()) {
    const char* route = event == MiniRtcSessionRelay ? "relay" : "direct";
    if (route_ != route) {
      route_ = route;
      owner->ReportRoute(*this);
    }
  }
  return true;
}

void SessionSignaling::Report(const SignalingSession& session, bool alive, bool with_route) {
  if (session.ticket_.is_null()) return;
  auto report = session.ticket_;
  report["type"] = "session_report";
  report["alive"] = alive;
  if (with_route && !session.route_.empty()) {
    report["route"] = session.route_;
    report["route_generation"] = session.route_generation_;
  }
  if (status_ == MiniRtcSignalConnected && sender_->Send(report.dump()) == 0) return;
  if (!alive) departures_[session.remote_] = std::move(report);
}

void SessionSignaling::ReportRoute(const SignalingSession& s) {
  if (status_ != MiniRtcSignalConnected) return;
  const Json report{{"type", "session_route"},
                    {"transmission_id", s.transmission_},
                    {"remote_user_id", s.remote_},
                    {"route_generation", s.route_generation_},
                    {"route", s.route_}};
  sender_->Send(report.dump());
}

void SessionSignaling::ReplayLocked() {
  for (auto it = departures_.begin(); it != departures_.end();) {
    if (sender_->Send(it->second.dump()) == 0)
      it = departures_.erase(it);
    else
      ++it;
  }
  for (const auto& [remote, s] : active_) {
    if (s->connected_ && !s->ticket_.is_null())
      Report(*s, true, true);
    else if (s->ticket_.is_null() && !s->route_.empty())
      ReportRoute(*s);
  }
}
}  // namespace minirtc
