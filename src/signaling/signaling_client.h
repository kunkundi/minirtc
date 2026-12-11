/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-11
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SIGNALING_CLIENT_H_
#define _SIGNALING_CLIENT_H_

#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "announcement_sync.h"
#include "client_diagnostics.h"
#include "minirtc.h"
#include "reconnect_login.h"
#include "session_signaling.h"
#include "../ws/signal_sender.h"

namespace minirtc {
class WsClient;
struct NetworkProxy;

// Internal WSS registration shared by the built-in RTC transport and device
// registrations that dispatch sessions elsewhere. No ICE worker or media peer.
class SignalingClient final : public SignalSender {
 public:
  using Json = nlohmann::json;
  struct Options {
    std::string server, identity, signaling_proxy, diagnostic_directory, log_directory;
    int port = 0;
    std::shared_ptr<const NetworkProxy> network_proxy;
    std::shared_ptr<AnnouncementSync> announcements;
    bool SetNetworkProxy(const std::string& url, const std::string& user, const std::string& password);
  };
  struct Callbacks {
    SessionSignaling::Callbacks sessions;
    MiniRtcOnSignalExchange exchange = nullptr;
    void* context = nullptr;
    std::function<void(const Json&)> logged_in;
    std::function<void(MiniRtcSignalStatus, const std::string&, bool transport_closed)> status;
    std::function<void(const std::string&, Json)> incoming;
    std::function<void(const std::string&)> notification;
  };

  ~SignalingClient();
  int Start(Options options, Callbacks callbacks);
  void Close();
  void ClearSessions();
  SessionSignaling* Sessions() const { return sessions_.get(); }
  int Send(const std::string& wire) override;
  int SendApplication(const char* data, size_t size);
  bool Started() const { return bool(socket_); }
  bool Authenticated() const { return authenticated_.load(); }
  void Reconnect();
  void Verify(bool resume = false);
  void Trace(const char* event);
  static int Exchange(MiniRtcOnSignalExchange callback, void* context, MiniRtcSignalExchangeStage stage,
                      const std::string& wire, SignalSender& sender);

 private:
  void Login();
  void Receive(const std::string& wire);
  void Status(MiniRtcSignalStatus status, bool transport_closed = false);
  void Notify(const Json& message);
  std::shared_ptr<SessionSignaling> sessions_;
  Options options_;
  Callbacks callbacks_;
  std::string uri_, device_;
  ClientDiagnostics diagnostics_;
  ReconnectLogin reconnect_;
  std::shared_ptr<WsClient> socket_;
  bool login_pending_ = false;  // Serialized WebSocket callbacks.
  std::atomic<bool> authenticated_{false};
};
}  // namespace minirtc

#endif
