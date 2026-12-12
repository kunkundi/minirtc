#include "signaling_client.h"

#include <array>
#include <chrono>
#include <exception>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "log.h"
#include "ws_client.h"

namespace minirtc {
namespace {
int64_t NowSeconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
}  // namespace

SignalingClient::~SignalingClient() { Close(); }

int SignalingClient::Start(Options options, Callbacks callbacks) {
  if (socket_ || !callbacks.status || !callbacks.incoming || !callbacks.logged_in) return -1;
  const auto address = ParseSignalServerAddress(options.server);
  if (!address) return -1;
  const int port = address->port.value_or(options.port);
  if (port < 1 || port > 65535) return -1;
  uri_ = address->Url(port);
  device_ = options.identity.substr(0, options.identity.find('@'));
  options_ = std::move(options);
  callbacks_ = std::move(callbacks);
  if (!options_.diagnostic_directory.empty()) {
    try {
      diagnostics_ =
          ClientDiagnostics::Open(options_.diagnostic_directory.c_str(), options_.server.c_str(), port);
    } catch (...) {
      diagnostics_ = {};
    }
  }
  socket_ = std::make_shared<WsClient>(
      [this](const std::string& wire) { Receive(wire); },
      [this](WsStatus status) {
        switch (status) {
          case WsOpening:
            Status(MiniRtcSignalConnecting);
            break;
          case WsOpened:
            Login();
            break;
          case WsReconnecting:
            Status(MiniRtcSignalReconnecting);
            break;
          case WsServerRestarting:
            Status(MiniRtcSignalServerRestarting);
            break;
          case WsClosed:
            Status(MiniRtcSignalClosed, true);
            break;
          case WsServerClosed:
            Status(MiniRtcSignalServerClosed, true);
            break;
          case WsFailed:
            diagnostics_.Failure("transport", {{"error_code", "SIGNAL_CONNECTION_FAILED"}});
            Status(MiniRtcSignalFailed, true);
            break;
          case WsTlsCertError:
            diagnostics_.Failure("transport", {{"error_code", "TLS_CERTIFICATE_ERROR"}});
            Status(MiniRtcSignalTlsCertError, true);
            break;
          default:
            break;
        }
      },
      options_.signaling_proxy,
      [this] {
        diagnostics_.Failure("transport", {{"error_code", "SIGNAL_CONNECTION_FAILED"}});
      },
      options_.network_proxy);
  auto sender = std::make_shared<CallbackSignalSender>([ws = socket_](const std::string& wire) {
    return ws->GetStatus() == WsOpened && ws->Send(wire) ? 0 : -1;
  });
  callbacks_.sessions.verify_transport = [ws = socket_] { ws->VerifyConnection(); };
  auto rejected = std::move(callbacks_.sessions.rejected);
  callbacks_.sessions.rejected = [this, rejected = std::move(rejected)](const std::string& target,
                                                                        MiniRtcConnectionStatus status,
                                                                        const Json& message) {
    diagnostics_.Failure("join", message);
    if (rejected) rejected(target, status, message);
  };
  sessions_ = std::make_shared<SessionSignaling>(std::move(sender), std::move(callbacks_.sessions));
  return socket_->Connect(uri_);
}

void SignalingClient::Close() {
  if (socket_) socket_->Shutdown();
}

void SignalingClient::ClearSessions() {
  if (sessions_) sessions_->ClearSessions();
}

void SignalingClient::Status(MiniRtcSignalStatus status, bool closed) {
  login_pending_ = false;
  authenticated_ = status == MiniRtcSignalConnected;
  if (closed || status == MiniRtcSignalFailed) ClearSessions();
  sessions_->SetStatus(status);
  callbacks_.status(status, closed);
}

int SignalingClient::Exchange(MiniRtcOnSignalExchange callback, void* context,
                              MiniRtcSignalExchangeStage stage, const std::string& wire,
                              SignalSender& sender) {
  if (!callback) return 0;
  std::array<char, 8192> response{};
  try {
    const int size =
        callback(stage, wire.data(), wire.size(), response.data(), response.size(), context);
    if (size == 0) return 0;
    if (size > 0 && static_cast<size_t>(size) <= response.size()) {
      const auto reply = Json::parse(response.data(), response.data() + size, nullptr, false);
      if (reply.is_object() && reply.contains("type") && reply["type"].is_string() &&
          sender.Send(std::string(response.data(), size)) == 0)
        return 1;
    }
  } catch (...) {
    LOG_ERROR("Signaling protocol adapter failed");
  }
  return -1;
}

void SignalingClient::Login() {
  login_pending_ = true;
  Json request = callbacks_.exchange ? Json{{"type", "login"}, {"user_id", options_.identity}}
                                     : reconnect_.Request(options_.identity, NowSeconds());
  if (!diagnostics_.id.empty()) request["diagnostic_id"] = diagnostics_.id;
  if (options_.announcements) options_.announcements->PrepareLogin(request, uri_, device_);
  request["join_delivery_version"] = 1;
  request["heartbeat_version"] = 1;
#if defined(__ANDROID__) || defined(__OHOS__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
  request["heartbeat_profile"] = "mobile";
#else
  request["heartbeat_profile"] = "desktop";
#endif
  request["session_resume_version"] = 1;
  request["ice_config_version"] = 1;
  if (options_.network_proxy) request["turn_tls"] = true;
  Trace("login_requested");
  const auto wire = request.dump();
  const int exchange = Exchange(callbacks_.exchange, callbacks_.context,
                                MiniRtcSignalExchangeStagePrepareLogin, wire, *this);
  if (exchange < 0 || (exchange == 0 && Send(wire) != 0)) {
    reconnect_.Clear();
    Status(MiniRtcSignalFailed);
  }
}

void SignalingClient::Receive(const std::string& wire) {
  // Runs on the transport worker. A malformed or partial message must never
  // throw out of this callback (it would unwind the WebSocket receive loop and
  // drop the device's registration). Contain all parsing/dispatch failures.
  try {
    ReceiveImpl(wire);
  } catch (const std::exception& error) {
    LOG_WARN("Ignored malformed signaling message: {}", error.what());
  }
}

void SignalingClient::ReceiveImpl(const std::string& wire) {
  auto message = Json::parse(wire, nullptr, false);
  if (message.is_discarded()) return;
  const int exchange = Exchange(callbacks_.exchange, callbacks_.context,
                                MiniRtcSignalExchangeStageIncomingMessage, wire, *this);
  if (exchange != 0) {
    if (exchange == -1) {
      reconnect_.Clear();
      Status(MiniRtcSignalFailed);
    }
    return;
  }
  if (!message.is_object() || !message.contains("type") || !message["type"].is_string()) {
    callbacks_.incoming(wire, std::move(message));
    return;
  }
  const auto& type = message["type"].get_ref<const std::string&>();
  if (type == "login") {
    if (!login_pending_) return;
    if (message.value("status", "") == "success") {
      const auto user = message.find("user_id");
      if (user == message.end() || !user->is_string()) return Status(MiniRtcSignalFailed);
      const auto& identity = user->get_ref<const std::string&>();
      const auto at = identity.find('@');
      const auto id = identity.substr(0, at);
      if (id.empty() || id.size() > 128 || identity.find('\0') != std::string::npos)
        return Status(MiniRtcSignalFailed);
      device_ = id;
      if (at != std::string::npos || options_.identity.substr(0, options_.identity.find('@')) != device_)
        options_.identity = identity;
      if (message.contains("heartbeat_seconds") && message["heartbeat_seconds"].is_number_integer())
        socket_->UseServerHeartbeat(message["heartbeat_seconds"].get<int>());
      if (options_.announcements) options_.announcements->LoggedIn(message, uri_, device_);
      if (!callbacks_.exchange) reconnect_.Accepted(message, options_.identity, NowSeconds());
      Trace("login_accepted");
      authenticated_ = true;  // A queued join may verify the socket from logged_in.
      sessions_->LoggedIn(device_, message);
      callbacks_.logged_in(message);
      Status(MiniRtcSignalConnected);
    } else if (message.value("status", "") == "fail") {
      diagnostics_.Failure("login", message);
      const auto code = message.value("error_code", "");
      if (code == "CREDENTIAL_SERVICE_BUSY" || code == "CREDENTIAL_RATE_LIMITED" ||
          code == "AUTHENTICATION_THROTTLED")
        socket_->RetryAfter(message.value("retry_after", 1));
      else if (!callbacks_.exchange && reconnect_.RetryPassword())
        Login();
      else
        Status(MiniRtcSignalFailed);
    }
    return;
  }
  if ((type == "change_password" || type == "revoke_reconnect_credential") &&
      message.value("status", "") == "success" && message.value("user_id", "") == device_)
    reconnect_.Clear();
  if (options_.announcements && (type == "announcement_catalog" || type == "announcement_body")) {
    Json reply;
    if (options_.announcements->Receive(message, reply)) {
      Notify(reply);
      return;
    }
  }
  if (authenticated_ && sessions_->Receive(message, wire)) return;
  callbacks_.incoming(wire, std::move(message));
}

void SignalingClient::Notify(const Json& message) {
  if (!message.is_null() && callbacks_.notification) callbacks_.notification(message.dump());
}

int SignalingClient::Send(const std::string& wire) {
  return socket_ && socket_->GetStatus() == WsOpened && socket_->Send(wire) ? 0 : -1;
}

int SignalingClient::SendApplication(const char* data, size_t size) {
  if (!data || !size || !socket_ || socket_->GetStatus() != WsOpened) return -1;
  if (options_.announcements && size <= 8192) {
    Json reply, wire;
    if (options_.announcements->Request(Json::parse(data, data + size, nullptr, false), reply, wire)) {
      if (!wire.is_null() && Send(wire.dump()) != 0) return -1;
      Notify(reply);
      return 0;
    }
  }
  return Send(std::string(data, size));
}

void SignalingClient::Reconnect() {
  if (authenticated_)
    socket_->VerifyConnection();
  else
    socket_->ForceReconnect();
}

void SignalingClient::Verify(bool resume) {
  if (resume)
    socket_->ResumeConnection();
  else if (authenticated_)
    socket_->VerifyConnection();
}

void SignalingClient::Trace(const char* event) {
#ifndef NDEBUG
  socket_->TraceSignal(event);
#endif
}

}  // namespace minirtc
