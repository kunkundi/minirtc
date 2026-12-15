/*
 * @Author: DI JUNKUN
 * @Date: 2024-09-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WS_CLIENT_H_
#define _WS_CLIENT_H_

#include "../common/network_proxy.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "websocketpp/client.hpp"
#include "websocketpp/common/memory.hpp"
#include "websocketpp/config/asio_client.hpp"
#ifndef NDEBUG
#include "ws_connection_diagnostics.h"
#endif

struct WsClientConfig : websocketpp::config::asio_tls_client {
  struct transport_config
      : websocketpp::config::asio_tls_client::transport_config {
    static const long timeout_socket_post_init = 10000;
  };
  using transport_type =
      websocketpp::transport::asio::endpoint<transport_config>;

  static bool ConnectResolved(transport_type::transport_con_ptr connection,
                              asio::ip::tcp::resolver::iterator addresses,
                              websocketpp::transport::connect_handler complete);
};
typedef websocketpp::client<WsClientConfig> client;
typedef websocketpp::lib::shared_ptr<websocketpp::lib::asio::ssl::context>
    ssl_context_ptr;

enum WsStatus {
  WsOpening = 0,
  WsOpened,
  WsConnecting,
  WsFailed,
  WsClosed,
  WsReconnecting,
  WsServerClosed,
  WsTlsCertError,
  WsServerRestarting
};

namespace minirtc {

class WsClient : public std::enable_shared_from_this<WsClient> {
 public:
  WsClient(std::function<void(const std::string&)> on_receive_msg_cb,
           std::function<void(WsStatus)> on_ws_status_cb, std::string proxy_uri = {},
           std::function<void()> on_connect_failure = {}, NetworkProxyPtr network_proxy = {});

  ~WsClient();

 public:
  void Shutdown();

  int Connect(const std::string& uri);
  // Install before Connect. A probe completes once and never starts login or retries.
  void SetProbeCallback(std::function<void(int)> callback) { probe_callback_ = std::move(callback); }

  int ReConnect();

  // Reset the backoff ladder and retry now. Used when the user explicitly asks
  // signaling to reconnect instead of waiting out the exponential delay.
  void ForceReconnect();

  void AsyncReConnect();
  void RetryAfter(int seconds);
  void UseServerHeartbeat(int seconds);
  void VerifyConnection();
  void ResumeConnection();

  void Close();

  bool Send(const std::string& message);

  WsStatus GetStatus();

#ifndef NDEBUG
  uint64_t DiagnosticId() const { return diagnostic_id_; }
  void TraceSignal(const char* event);
#endif

  ssl_context_ptr OnTlsInit(websocketpp::connection_hdl hdl);

  bool OnTlsVerify(bool preverified,
                   websocketpp::lib::asio::ssl::verify_context& ctx,
                   bool network_time = false);

  void OnOpen(client* c, websocketpp::connection_hdl hdl);

  void OnFail(client* c, websocketpp::connection_hdl hdl);

  void OnClose(client* c, websocketpp::connection_hdl hdl);

  bool OnPing(websocketpp::connection_hdl hdl, std::string msg);

  bool OnPong(websocketpp::connection_hdl hdl, std::string msg);

  void OnMessage(websocketpp::connection_hdl hdl, client::message_ptr msg);

  static void* CreateTurnTlsContext();
 private:
  static void LoadTlsSystemRootCertificates(SSL_CTX* ssl_ctx);

  static bool VerifyTlsWithSystemTrust(X509_STORE_CTX* store_ctx,
                                       const std::string& uri);

  static bool LogTlsVerificationError(X509_STORE_CTX* store_ctx);

  using Clock = std::chrono::steady_clock;
  struct Callback {
    uint64_t generation;
    Clock::time_point queued;
    size_t bytes;
    std::function<void(WsClient&)> run;
  };
  struct CallbackQueue {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Callback> jobs;
    uint64_t generation = 0;
    size_t bytes = 0;
    bool executing = false;
    bool stopping = false;
  };
  void StartCallbacks();
  void InvalidateCallbacks();
  bool QueueCallback(std::function<void(WsClient&)> callback, size_t bytes = 0);
  void RegisterHandlers();

  void StopThreads();

  void StopPingLoop();
  void RestartPingThread(websocketpp::connection_hdl hdl);

  void PingLoop(websocketpp::connection_hdl hdl, asio::ip::tcp::endpoint peer);

  void SetStatus(WsStatus status);

  void CleanupPendingThreads();

  enum class ReconnectRequest { Automatic, ServerRestart, Manual };
  void ScheduleReconnect(ReconnectRequest request);
  void StartReconnectLocked(ReconnectRequest request);
  void SpreadServerRestartLocked();

 private:
  struct Transport {
    std::shared_ptr<client> endpoint;
    websocketpp::connection_hdl handle;
#ifndef NDEBUG
    std::shared_ptr<WsConnectionDiagnostics> diagnostics;
#endif
  };
  Transport GetTransport();
  std::mutex transport_mutex_;
  // Also owned by the I/O worker until run() returns.
  std::shared_ptr<client> m_endpoint_;
  websocketpp::connection_hdl connection_handle_;
#ifndef NDEBUG
  const uint64_t diagnostic_id_;
  std::atomic<uint64_t> diagnostic_attempt_{0};
  std::shared_ptr<WsConnectionDiagnostics> diagnostics_;
#endif

  std::thread m_thread_;
  std::thread ping_thread_;
  std::thread reconnect_thread_;
  std::vector<std::thread> pending_threads_;
  std::mutex pending_threads_mtx_;
  std::condition_variable reconnect_cv_;
  std::mutex reconnect_mtx_;
  // Protected by reconnect_mtx_. A force request wakes an existing delay but
  // does not start a second connection while the worker is already connecting.
  enum class ReconnectPhase { Idle, Waiting, ReplacingEndpoint, Connecting };
  ReconnectPhase reconnect_phase_ = ReconnectPhase::Idle;
  std::optional<ReconnectRequest> queued_retry_;
  ReconnectRequest waiting_request_ = ReconnectRequest::Automatic;
  Clock::time_point reconnect_at_{};
  bool resume_can_skip_delay_ = false;
  std::mutex shutdown_mtx_;

  const std::string proxy_uri_;
  const NetworkProxyPtr network_proxy_;
  std::function<void(int)> probe_callback_;
  bool probe_reported_ = false;
  int socks_status_ = 0;
  std::string uri_;
  std::shared_ptr<CallbackQueue> callbacks_ = std::make_shared<CallbackQueue>();
  std::thread callback_thread_;
  std::atomic<int64_t> callback_queue_ms_{0}, callback_execution_ms_{0};

  std::atomic<bool> running_{false};
  std::mutex ping_mtx_;
  std::condition_variable cond_var_;

  std::atomic<bool> heartbeat_started_{false};
  unsigned int ping_interval_seconds_ = 3;
  int server_heartbeat_seconds_ = 0;
  bool verify_requested_ = false;
  Clock::time_point resume_probe_deadline_ = Clock::time_point::max();
  Clock::time_point last_server_activity_{};
  // Protected by ping_mtx_. A new ping is sent only after the matching pong.
  std::string pending_ping_payload_;
  uint64_t ping_sequence_ = 0;
  Clock::time_point connection_opened_at_{}, ping_queued_at_{},
      ping_dispatched_at_{};
  Clock::time_point next_heartbeat_report_{};
  int64_t last_pong_rtt_ms_ = 0;
  bool ping_send_failed_ = false, connection_stable_ = false;

  std::atomic<WsStatus> ws_status_{WsStatus::WsClosed};
  std::atomic<bool> shutdown_{false};
  std::atomic<int> reconnect_attempts_{0}, retry_floor_seconds_{0};
  std::atomic<int> tls_failure_count_{0};
  std::atomic<uint64_t> reconnect_generation_{0};

  std::function<void(const std::string&)> on_receive_msg_ = nullptr;
  std::function<void(WsStatus)> on_ws_status_ = nullptr;
  std::function<void()> on_connect_failure_;
};

}  // namespace minirtc
#endif
