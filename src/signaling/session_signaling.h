/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-12
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SESSION_SIGNALING_H_
#define _SESSION_SIGNALING_H_

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>
#include "signaling.h"
#include "tracked_join.h"
#include "../ws/signal_sender.h"

namespace minirtc {
class SessionSignaling;

// A registration-scoped capability. Only the currently committed binding for
// this remote can publish observations or retire its ticket.
class SignalingSession : public std::enable_shared_from_this<SignalingSession> {
 public:
  void Activate();
  bool Observe(MiniRtcSessionEvent event);

 private:
  friend class SessionSignaling;
  std::weak_ptr<SessionSignaling> owner_;
  std::string remote_, transmission_, route_generation_, route_;
  nlohmann::json ticket_;
  uint64_t revision_ = 0, id_ = 0;
  bool accepting_ = true, activated_ = false, connected_ = false;
};

struct SessionNegotiation {
  std::string remote, transmission;
  nlohmann::json ice;
  // Empty for an incoming admission that needs us to generate the offer.
  std::optional<std::string> offer;
  nlohmann::json video_update;
};

class SessionSignaling : public std::enable_shared_from_this<SessionSignaling> {
 public:
  using Json = nlohmann::json;
  using Binding = std::shared_ptr<SignalingSession>;
  struct Callbacks {
    // Registration-only alternative to local negotiation and leave callbacks.
    std::function<int(const MiniRtcSessionSignal&)> route;
    // Commit the binding inside the owner's generation fence before publishing
    // the new peer.
    std::function<void(const SessionNegotiation&, const Binding&)> negotiate;
    std::function<void(const std::string&, const std::string&)> leave;
    std::function<void()> verify_transport;
    std::function<void(const std::string&, MiniRtcConnectionStatus, const Json&)> rejected;
  };
  SessionSignaling(std::shared_ptr<SignalSender> sender, Callbacks callbacks);
  void LoggedIn(const std::string& device, const Json& login);
  bool Receive(const Json& message, const std::string& wire = {});
  int ReportSessionEvent(uint64_t id, MiniRtcSessionEvent event);
  MiniRtcSignalStatus SetStatus(MiniRtcSignalStatus status);
  int Join(const std::string& target, uint64_t attempt_id, uint32_t timeout_ms);
  int Leave(const std::string& target);
  MiniRtcJoinProgress PollJoin(uint64_t id);
  void CancelJoin(uint64_t id);
  bool FailPendingOffer();
  bool CommitOffer(const std::string& remote);
  std::function<void()> FirstFrame(const std::string& remote, const std::string& transmission);
  int Disconnect(const std::string& transmission, const std::string& remote);
  void ClearSessions();
  void AssignDevice(const std::string& device);

 private:
  friend class SignalingSession;
  void ClearSessionsLocked();
  int DisconnectLocked(const std::string& transmission, const std::string& remote);
  void Route(const Binding& session, MiniRtcSessionSignalType type, const std::string& data);
  void Forward(const Json& message, const std::string& wire);
  bool ConsumeDelivery(const Json& message);
  void Reject(const Json& message);
  void StageTicket(const Json& message);
  void End(const Json& message);
  void Admit(const Json& message, bool offer);
  int SendJoinLocked(const std::string& transmission_id);
  void ReplayLocked();
  void Report(const SignalingSession& session, bool alive, bool with_route);
  void ReportRoute(const SignalingSession& session);
  std::shared_ptr<SignalSender> sender_;
  Callbacks callbacks_;
  std::mutex mutex_;
  uint64_t revision_ = 0;
  MiniRtcSignalStatus status_ = MiniRtcSignalClosed;
  bool status_seen_ = false, join_delivery_enabled_ = false;
  TrackedJoin tracked_join_;
  std::optional<std::string> pending_join_;
  struct JoinAttempt {
    std::string id;
    std::chrono::steady_clock::time_point submitted;
  };
  std::map<std::string, JoinAttempt> outgoing_;
  uint64_t join_sequence_ = 0;
  std::string device_;
  Json legacy_ice_;
  bool require_ice_ = false;
  std::map<std::string, Json> pending_;
  std::map<std::string, Binding> active_;
  std::map<std::string, Json> departures_;
  struct Delivery {
    std::string remote, id, token;
  };
  std::deque<Delivery> deliveries_;
};
}  // namespace minirtc

#endif
