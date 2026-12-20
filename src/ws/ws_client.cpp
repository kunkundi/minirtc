#include "ws_client.h"

#include "../common/verification_clock.h"
#include "socks5_handshake.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <random>
#include <thread>
#include <vector>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include <openssl/x509v3.h>
#include <utility>

#include "log.h"
#include "minirtc_types.h"

namespace minirtc {

#ifndef NDEBUG
namespace {
std::atomic<uint64_t> next_diagnostic_id{0};
}  // namespace
#endif

WsClient::WsClient(std::function<void(const std::string&)> on_receive_msg_cb,
                   std::function<void(WsStatus)> on_ws_status_cb, std::string proxy_uri,
                   std::function<void()> on_connect_failure, NetworkProxyPtr network_proxy)
    :
#ifndef NDEBUG
      diagnostic_id_(++next_diagnostic_id),
#endif
      proxy_uri_(network_proxy ? "http://" + network_proxy->authority : std::move(proxy_uri)),
      network_proxy_(std::move(network_proxy)),
      on_receive_msg_(on_receive_msg_cb), on_ws_status_(on_ws_status_cb),
      on_connect_failure_(std::move(on_connect_failure)) {}

namespace {
thread_local const WsClient* active_callback_client = nullptr;

std::chrono::milliseconds RandomJitter(int max_ms) {
  static thread_local std::mt19937 engine(std::random_device{}());
  return std::chrono::milliseconds(
      std::uniform_int_distribution<int>(0, max_ms)(engine));
}

void JoinThread(std::thread& thread) {
  if (!thread.joinable()) {
    return;
  }

  // A worker can temporarily own the last shared_ptr to WsClient. Never try to
  // join that worker from its own destructor path.
  if (thread.get_id() == std::this_thread::get_id()) {
    thread.detach();
    return;
  }

  thread.join();
}

}  // namespace

WsClient::~WsClient() { Shutdown(); }

void WsClient::Shutdown() {
  // A callback may request shutdown while another thread is already draining
  // it.
  if (active_callback_client == this && shutdown_) return;
  std::lock_guard<std::mutex> shutdown_lock(shutdown_mtx_);
  if (shutdown_.load() && !m_endpoint_ && !m_thread_.joinable() &&
      !ping_thread_.joinable() && !reconnect_thread_.joinable() &&
      !callback_thread_.joinable()) {
    return;
  }
  LOG_INFO("WebSocket shutdown started");
#ifndef NDEBUG
  const auto diagnostics = GetTransport().diagnostics;
  if (diagnostics) diagnostics->Event("client_shutdown_start");
#endif

  // Shutdown is terminal. In particular, wake and invalidate a delayed
  // reconnect before waiting for any worker so an obsolete client cannot be
  // revived after its PeerConnection has been destroyed.
  {
    std::lock_guard<std::mutex> lock(reconnect_mtx_);
    shutdown_ = true;
    queued_retry_.reset();
    reconnect_generation_.fetch_add(1);
  }
  StopPingLoop();
  reconnect_cv_.notify_all();
  callbacks_->ready.notify_all();

  std::vector<std::thread> reconnect_threads;
  {
    std::lock_guard<std::mutex> lock(pending_threads_mtx_);
    if (reconnect_thread_.joinable()) {
      reconnect_threads.push_back(std::move(reconnect_thread_));
    }
    for (auto& thread : pending_threads_) {
      reconnect_threads.push_back(std::move(thread));
    }
    pending_threads_.clear();
  }

  for (auto& thread : reconnect_threads) {
    JoinThread(thread);
  }
  LOG_DEBUG("WebSocket reconnect workers stopped");

  // A reconnect that was already running may have restarted the heartbeat.
  StopPingLoop();
  JoinThread(ping_thread_);
  LOG_DEBUG("WebSocket heartbeat worker stopped");

  if (m_endpoint_) {
    m_endpoint_->stop_perpetual();
    m_endpoint_->stop();
  }
  // stop() ends asynchronous network waits. An executing callback must still
  // finish before Close returns: PeerConnection callbacks capture their owner
  // by raw pointer, and DestroyPeer deletes that owner immediately afterwards.
  JoinThread(m_thread_);
  LOG_DEBUG("WebSocket I/O worker stopped");

  {
    std::lock_guard lock(callbacks_->mutex);
    callbacks_->stopping = true;
    callbacks_->jobs.clear();
    callbacks_->bytes = 0;
  }
  callbacks_->ready.notify_all();
  JoinThread(callback_thread_);
  {
    std::lock_guard lock(transport_mutex_);
    m_endpoint_.reset();
    connection_handle_.reset();
  }
  heartbeat_started_ = false;
  LOG_INFO("WebSocket shutdown completed");
#ifndef NDEBUG
  if (diagnostics) diagnostics->Event("client_shutdown_complete");
#endif
}

void WsClient::StopThreads() {
#ifndef NDEBUG
  const auto diagnostics = GetTransport().diagnostics;
  if (diagnostics) diagnostics->Event("workers_stop_start");
#endif
  StopPingLoop();

  JoinThread(ping_thread_);

  CleanupPendingThreads();

  if (m_endpoint_) {
    // stop_perpetual alone does not end run() while a handshake or timer is
    // still outstanding, which is what used to hang ReConnect here forever.
    m_endpoint_->stop_perpetual();
    m_endpoint_->stop();
  }
  JoinThread(m_thread_);
  InvalidateCallbacks();

  {
    std::lock_guard lock(transport_mutex_);
    m_endpoint_.reset();
    connection_handle_.reset();
  }
  heartbeat_started_ = false;
#ifndef NDEBUG
  if (diagnostics) diagnostics->Event("workers_stop_complete");
#endif
}

void WsClient::StartCallbacks() {
  if (callback_thread_.joinable()) return;
  auto queue = callbacks_;
  std::weak_ptr<WsClient> weak_self = shared_from_this();
  callback_thread_ = std::thread([queue, weak_self] {
    std::unique_lock lock(queue->mutex);
    while (!queue->stopping) {
      queue->ready.wait(
          lock, [&] { return queue->stopping || !queue->jobs.empty(); });
      if (queue->stopping) break;
      auto job = std::move(queue->jobs.front());
      queue->jobs.pop_front();
      queue->bytes -= job.bytes;
      if (job.generation != queue->generation) continue;
      queue->executing = true;
      lock.unlock();
      if (auto self = weak_self.lock()) {
        if (!self->shutdown_) {
          active_callback_client = self.get();
          const auto started = Clock::now();
          self->callback_queue_ms_ =
              std::chrono::duration_cast<std::chrono::milliseconds>(started -
                                                                    job.queued)
                  .count();
          try {
            job.run(*self);
          } catch (const std::exception&) {
            // Message bodies and parser errors can contain credentials.
            LOG_ERROR("WebSocket application callback failed");
            self->AsyncReConnect();
          } catch (...) {
            LOG_ERROR(
                "WebSocket application callback failed with unknown exception");
            self->AsyncReConnect();
          }
          self->callback_execution_ms_ =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  Clock::now() - started)
                  .count();
          if (self->callback_execution_ms_ >= 1000 ||
              self->callback_queue_ms_ >= 1000)
            LOG_WARN("WebSocket callback delayed: queue_ms={} execution_ms={}",
                     self->callback_queue_ms_.load(),
                     self->callback_execution_ms_.load());
          active_callback_client = nullptr;
        }
      }
      lock.lock();
      queue->executing = false;
      queue->ready.notify_all();
    }
  });
}

void WsClient::InvalidateCallbacks() {
  std::unique_lock lock(callbacks_->mutex);
  ++callbacks_->generation;
  callbacks_->jobs.clear();
  callbacks_->bytes = 0;
  if (active_callback_client != this)
    callbacks_->ready.wait(lock, [&] {
      // A callback can initiate Shutdown while a reconnect is draining it.
      // Shutdown owns the final join, and Connect rejects terminal shutdown.
      return !callbacks_->executing || shutdown_.load();
    });
}

bool WsClient::QueueCallback(std::function<void(WsClient&)> callback,
                             size_t bytes) {
  std::lock_guard lock(callbacks_->mutex);
  if (shutdown_ || callbacks_->stopping) return false;
  // Reserve a few slots for connection status transitions during overload.
  const size_t limit = bytes ? 128 : 144;
  if (callbacks_->jobs.size() >= limit ||
      bytes > 1024 * 1024 - callbacks_->bytes)
    return false;
  callbacks_->jobs.push_back(
      {callbacks_->generation, Clock::now(), bytes, std::move(callback)});
  callbacks_->bytes += bytes;
  callbacks_->ready.notify_one();
  return true;
}

void WsClient::CleanupPendingThreads() {
  // Increment generation to signal all pending threads to exit.
  {
    std::lock_guard<std::mutex> lock(reconnect_mtx_);
    reconnect_generation_.fetch_add(1);
  }
  reconnect_cv_.notify_all();

  std::vector<std::thread> pending_threads;
  {
    std::lock_guard<std::mutex> lock(pending_threads_mtx_);
    pending_threads.swap(pending_threads_);
  }

  for (auto& thread : pending_threads) {
    JoinThread(thread);
  }
}

void WsClient::SpreadServerRestartLocked() {
  // Give the replacement server time to start, then spread the first wave
  // across 90 seconds. Keep any longer delay required by the login service.
  const auto now = Clock::now();
  reconnect_at_ = std::max(reconnect_at_, now + std::chrono::seconds(5)) +
                  RandomJitter(90'000);
  waiting_request_ = ReconnectRequest::ServerRestart;
  resume_can_skip_delay_ = false;
  const auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(
      reconnect_at_ - now);
  LOG_INFO("Server restart: signaling retry in {} ms", delay.count());
}

void WsClient::ScheduleReconnect(ReconnectRequest request) {
  // Serialize a forced wake with both scheduling and entering the wait, so a
  // click just before the worker starts waiting cannot be lost.
  std::lock_guard<std::mutex> schedule_lock(reconnect_mtx_);
  if (shutdown_) {
    return;
  }
  if (request == ReconnectRequest::Manual) {
    reconnect_attempts_ = 0;
  } else if (request == ReconnectRequest::ServerRestart &&
             reconnect_phase_ != ReconnectPhase::ReplacingEndpoint) {
    SetStatus(WsServerRestarting);
  }

  if (reconnect_phase_ == ReconnectPhase::Waiting) {
    if (request == ReconnectRequest::Manual) {
      waiting_request_ = request;
      reconnect_at_ = Clock::now();
      reconnect_cv_.notify_all();
    } else if (request == ReconnectRequest::ServerRestart &&
               waiting_request_ == ReconnectRequest::Automatic) {
      // A heartbeat failure may have scheduled an ordinary retry first.
      SpreadServerRestartLocked();
    }
  } else if (reconnect_phase_ == ReconnectPhase::Connecting) {
    // The new endpoint can close before Connect() returns to its worker.
    if (request == ReconnectRequest::ServerRestart ||
        (request == ReconnectRequest::Automatic && !queued_retry_)) {
      queued_retry_ = request;
    }
  } else if (reconnect_phase_ == ReconnectPhase::Idle) {
    StartReconnectLocked(request);
  }
}

void WsClient::StartReconnectLocked(ReconnectRequest request) {
  const int retry_floor = retry_floor_seconds_.exchange(0);
  resume_can_skip_delay_ = request == ReconnectRequest::Automatic &&
                           retry_floor == 0 && tls_failure_count_ == 0;
  bool resume_probe_failed;
  {
    std::lock_guard lock(ping_mtx_);
    resume_probe_failed = resume_probe_deadline_ != Clock::time_point::max();
    resume_probe_deadline_ = Clock::time_point::max();
  }
  int delay_seconds = 0;
  if (request != ReconnectRequest::Manual) {
    const int attempt = std::min(reconnect_attempts_.load() + 1, 6);
    reconnect_attempts_ = attempt;
    delay_seconds = std::max(retry_floor, std::min(1 << attempt, 60));
    LOG_INFO("Scheduling signaling reconnect: attempt={} base_seconds={}",
             attempt, delay_seconds);
  }
  reconnect_phase_ = ReconnectPhase::Waiting;
  waiting_request_ = request;
  queued_retry_.reset();
  const auto scheduled_at = Clock::now();
  reconnect_at_ = scheduled_at;
  if (request == ReconnectRequest::ServerRestart) {
    reconnect_at_ += std::chrono::seconds(delay_seconds);
    SpreadServerRestartLocked();
  } else if (request == ReconnectRequest::Automatic &&
             !(resume_probe_failed && resume_can_skip_delay_)) {
    const auto base = std::chrono::seconds(delay_seconds);
    const int base_ms = delay_seconds * 1000;
    reconnect_at_ += base + RandomJitter(base_ms / 2);
  }
  const auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(
      reconnect_at_ - scheduled_at);

#ifndef NDEBUG
  LOG_INFO("Will retry connection after {} ms (base backoff: {} seconds) "
           "client={} attempt={}", delay.count(), delay_seconds,
           diagnostic_id_, diagnostic_attempt_.load());
  const auto diagnostics = GetTransport().diagnostics;
  if (diagnostics) diagnostics->Event("retry_scheduled");
#else
  LOG_INFO("Will retry connection after {} ms (base backoff: {} seconds)",
           delay.count(), delay_seconds);
#endif

  // capture current generation to detect cancellation
  uint64_t current_generation = reconnect_generation_.load();

  std::weak_ptr<WsClient> weak_self = shared_from_this();
  std::thread reconnect_thread([weak_self,
#ifndef NDEBUG
                                scheduled_at, delay, diagnostics,
#endif
                                current_generation]() {
    if (auto self = weak_self.lock()) {
      // Keep certificate failures visible during backoff instead of immediately
      // replacing the actionable error with a generic reconnecting status.
      if (self->GetStatus() != WsTlsCertError) {
        self->SetStatus(WsReconnecting);
      }
      {
        std::unique_lock<std::mutex> lock(self->reconnect_mtx_);
        while (!self->shutdown_ &&
               self->reconnect_generation_ == current_generation &&
               Clock::now() < self->reconnect_at_) {
          const auto deadline = self->reconnect_at_;
          self->reconnect_cv_.wait_until(lock, deadline);
        }

        // Generation changed or shutdown started; cancel this attempt.
        if (self->shutdown_ ||
            self->reconnect_generation_.load() != current_generation) {
          self->reconnect_phase_ = ReconnectPhase::Idle;
          return;
        }
        self->reconnect_phase_ = ReconnectPhase::ReplacingEndpoint;
      }

#ifndef NDEBUG
      if (diagnostics) diagnostics->Event("retry_started");
      LOG_INFO("Signaling retry wait: client={} attempt={} planned_ms={} actual_ms={}",
               self->diagnostic_id_, self->diagnostic_attempt_.load(), delay.count(),
               std::chrono::duration_cast<std::chrono::milliseconds>(
                   Clock::now() - scheduled_at).count());
#endif
      int result = -1;
      try {
        result = self->ReConnect();
      } catch (const std::exception& error) {
        LOG_ERROR("Signaling reconnect threw: {}", error.what());
        self->StopThreads();
      } catch (...) {
        LOG_ERROR("Signaling reconnect threw an unknown exception");
        self->StopThreads();
      }
      std::lock_guard<std::mutex> lock(self->reconnect_mtx_);
      self->reconnect_phase_ = ReconnectPhase::Idle;
      if (!self->shutdown_ && (result != 0 || self->queued_retry_)) {
        self->StartReconnectLocked(
            self->queued_retry_.value_or(ReconnectRequest::Automatic));
      }
    }
  });

  // The caller holds reconnect_mtx_ until publication, so Shutdown cannot
  // invalidate scheduling and collect workers in the middle of this handoff.
  std::lock_guard<std::mutex> lock(pending_threads_mtx_);
  if (reconnect_thread_.joinable()) {
    pending_threads_.push_back(std::move(reconnect_thread_));
  }
  reconnect_thread_ = std::move(reconnect_thread);
}

void WsClient::RegisterHandlers() {
  m_endpoint_->set_error_channels(websocketpp::log::elevel::none);
  m_endpoint_->set_access_channels(websocketpp::log::alevel::none);

  std::weak_ptr<WsClient> weak_self = shared_from_this();
  m_endpoint_->set_tls_init_handler(
      [weak_self](websocketpp::connection_hdl hdl) {
        if (auto self = weak_self.lock()) {
          return self->OnTlsInit(hdl);
        }
        return ssl_context_ptr();
      });
  m_endpoint_->set_open_handler([weak_self, endpoint = m_endpoint_.get()](
                                    websocketpp::connection_hdl hdl) {
    if (auto self = weak_self.lock()) {
      self->OnOpen(endpoint, hdl);
    }
  });
  m_endpoint_->set_fail_handler([weak_self, endpoint = m_endpoint_.get()](
                                    websocketpp::connection_hdl hdl) {
    if (auto self = weak_self.lock()) {
      self->OnFail(endpoint, hdl);
    }
  });
  m_endpoint_->set_close_handler([weak_self, endpoint = m_endpoint_.get()](
                                     websocketpp::connection_hdl hdl) {
    if (auto self = weak_self.lock()) {
      self->OnClose(endpoint, hdl);
    }
  });
  m_endpoint_->set_ping_handler(
      [weak_self](websocketpp::connection_hdl hdl, std::string msg) {
        if (auto self = weak_self.lock()) {
          return self->OnPing(hdl, msg);
        }
        return false;
      });
  m_endpoint_->set_pong_handler(
      [weak_self](websocketpp::connection_hdl hdl, std::string msg) {
        if (auto self = weak_self.lock()) {
          return self->OnPong(hdl, msg);
        }
        return false;
      });
  // PingLoop owns a steady-clock deadline. websocketpp restarts its pong timer
  // for every ping and cancels it for any pong, including unrelated replies.
  m_endpoint_->set_pong_timeout(0);
  m_endpoint_->set_message_handler(
      [weak_self](websocketpp::connection_hdl hdl, client::message_ptr msg) {
        if (auto self = weak_self.lock()) {
          self->OnMessage(hdl, msg);
        }
      });
}

int WsClient::Connect(const std::string& uri) {
  if (shutdown_) {
    return -1;
  }

  LOG_INFO("Connecting WebSocket");

  StopThreads();
  uri_ = uri;

  StartCallbacks();
  tls_failure_count_ = 0;
#ifndef NDEBUG
  const auto diagnostics = std::make_shared<WsConnectionDiagnostics>(
      diagnostic_id_, ++diagnostic_attempt_);
  diagnostics->Event("connect_start");
  const websocketpp::uri target(uri);
  diagnostics->Target(target.get_host(), target.get_port());
  LOG_INFO("Signaling timeouts: client={} attempt={} tls_ms={} shutdown_ms={}",
           diagnostic_id_, diagnostic_attempt_.load(),
           long(WsClientConfig::transport_config::timeout_socket_post_init),
           long(WsClientConfig::transport_config::timeout_socket_shutdown));
#endif
  // Shutdown and the next retry can stop any published endpoint. Initialize
  // its I/O service first so that a setup exception leaves teardown safe.
  auto endpoint = std::make_shared<client>();
  endpoint->init_asio();
  endpoint->set_tcp_connect_handler(WsClientConfig::ConnectResolved);
  endpoint->start_perpetual();
  {
    std::lock_guard lock(transport_mutex_);
#ifndef NDEBUG
    diagnostics_ = diagnostics;
#endif
    m_endpoint_ = endpoint;
  }
  socks_status_ = 0;
  SetStatus(WsOpening);

  RegisterHandlers();
  {
    std::lock_guard lock(reconnect_mtx_);
    // StopThreads has drained the retired endpoint and its callbacks. Only
    // failures from this point on should rearm an in-flight reconnect.
    if (reconnect_phase_ == ReconnectPhase::ReplacingEndpoint)
      reconnect_phase_ = ReconnectPhase::Connecting;
  }
  // Keep the endpoint alive while run() unwinds, including when the final
  // WsClient reference is released by a callback on this worker.
  m_thread_ = std::thread([endpoint = m_endpoint_]() { endpoint->run(); });

  websocketpp::lib::error_code ec;
  auto con = m_endpoint_->get_connection(uri, ec);
  if (!ec && con && !proxy_uri_.empty()) {
    const auto target = con->get_uri();
    // WebSocket++ 0.8.2 strips IPv6 brackets when forming the CONNECT authority.
    // In tunnel mode DNS resolves the proxy, so retain the brackets on the wire.
    if (target->get_host().find(':') != std::string::npos) {
      con->set_uri(std::make_shared<websocketpp::uri>(target->get_secure(),
          "[" + target->get_host() + "]", target->get_port(), target->get_resource()));
    }
    con->set_proxy(proxy_uri_, ec);
    if (!ec && network_proxy_ && network_proxy_->socks5) {
      con->set_proxy_handshake([weak = weak_from_this(), proxy = network_proxy_, host = target->get_host(),
                                port = target->get_port()](auto& socket, auto done) {
        std::make_shared<Socks5Handshake>(socket, proxy, host, port,
            [weak, done](std::error_code ec, int code) {
              if (auto self = weak.lock()) self->socks_status_ = code;
              done(ec);
            })->Start();
      });
    } else if (!ec && network_proxy_ && !network_proxy_->username.empty())
      con->set_proxy_basic_auth(network_proxy_->username, network_proxy_->password, ec);
  }
  if (ec || !con) {
#ifndef NDEBUG
    diagnostics->Event("connection_setup_failed", ec);
#endif
    LOG_ERROR("get_connection error: {}", ec.message());
    StopThreads();
    if (on_connect_failure_) QueueCallback([](WsClient& self) { self.on_connect_failure_(); });
    return -1;
  }

#ifndef NDEBUG
  con->set_tls_diagnostic_handler(
      [diagnostics](const char* event,
                    const websocketpp::lib::asio::error_code& error) {
        diagnostics->Event(event, error);
      });
  std::weak_ptr<client::connection_type> weak_connection = con;
  con->set_tcp_pre_init_handler(
      [diagnostics, weak_connection](websocketpp::connection_hdl) {
        diagnostics->Event("tcp_connected");
        try {
          if (const auto connection = weak_connection.lock()) {
            websocketpp::lib::asio::error_code local_error, remote_error;
            const auto local = connection->get_raw_socket().local_endpoint(local_error);
            const auto remote = connection->get_raw_socket().remote_endpoint(remote_error);
            const auto address = [](const auto& endpoint) {
              return "[" + endpoint.address().to_string() + "]:" +
                     std::to_string(endpoint.port());
            };
            diagnostics->Endpoints(local_error ? "unavailable" : address(local),
                                   remote_error ? "unavailable" : address(remote));
          }
        } catch (...) {}
      });
  diagnostics->Event("connect_dispatched");
#endif
  SetStatus(WsConnecting);
  m_endpoint_->connect(con);
  return 0;
}

int WsClient::ReConnect() {
  if (shutdown_) {
    return -1;
  }

  // ScheduleReconnect serializes attempts and publishes WsReconnecting before
  // its backoff wait; that status must not prevent the actual connection work.
  LOG_INFO("Reconnecting WebSocket...");
  if (ws_status_ != WsReconnecting) {
    SetStatus(WsReconnecting);
  }

  websocketpp::lib::error_code ec;
  const auto transport = GetTransport();
  if (transport.endpoint && !transport.handle.expired()) {
    auto con = transport.endpoint->get_con_from_hdl(transport.handle, ec);
    if (!ec && con && con->get_state() == websocketpp::session::state::open) {
      transport.endpoint->close(transport.handle,
                                websocketpp::close::status::going_away,
                                "Reconnect", ec);
    }
  }

  return Connect(uri_);
}

void WsClient::RetryAfter(int seconds) {
  retry_floor_seconds_ = std::clamp(seconds, 1, 900);
  AsyncReConnect();
}

void WsClient::AsyncReConnect() {
  if (shutdown_) {
    return;
  }

  ScheduleReconnect(ReconnectRequest::Automatic);
}

void WsClient::ForceReconnect() {
  LOG_INFO("Forcing a signaling reconnect");
  ScheduleReconnect(ReconnectRequest::Manual);
}

void WsClient::Close() {
  Shutdown();
}

WsClient::Transport WsClient::GetTransport() {
  std::lock_guard lock(transport_mutex_);
#ifndef NDEBUG
  return {m_endpoint_, connection_handle_, diagnostics_};
#else
  return {m_endpoint_, connection_handle_};
#endif
}

#ifndef NDEBUG
void WsClient::TraceSignal(const char* event) {
  if (const auto diagnostics = GetTransport().diagnostics)
    diagnostics->Event(event);
}
#endif

bool WsClient::Send(const std::string& message) {
  websocketpp::lib::error_code ec;
  const auto transport = GetTransport();
  if (!transport.endpoint) {
    LOG_WARN("Send failed: WebSocket endpoint is unavailable");
    return false;
  }
  auto con = transport.endpoint->get_con_from_hdl(transport.handle, ec);
  if (ec || !con || con->get_state() != websocketpp::session::state::open) {
    LOG_WARN("Send failed: not connected or error: {}", ec.message());
    return false;
  }
  transport.endpoint->send(transport.handle, message,
                           websocketpp::frame::opcode::text, ec);
  if (ec) {
    // Signaling payloads may contain passwords or reconnect bearer tokens.
    LOG_ERROR("Sending message error: {}", ec.message());
    return false;
  }
  return true;
}

WsStatus WsClient::GetStatus() { return ws_status_; }

void WsClient::SetStatus(WsStatus status) {
  std::lock_guard lock(transport_mutex_);
  if (ws_status_ == WsServerRestarting) {
    // Each new endpoint invalidates queued callbacks. Reannounce the reason
    // when it starts, and keep it visible until open or a certificate error.
    if (status == WsOpening) status = WsServerRestarting;
    else if (status == WsConnecting || status == WsReconnecting ||
             status == WsServerRestarting) return;
  }
  ws_status_ = status;
  if (!shutdown_ && on_ws_status_) {
    QueueCallback([status](WsClient& self) { self.on_ws_status_(status); });
  }
}

void WsClient::StopPingLoop() {
  std::lock_guard lock(ping_mtx_);
  running_ = false;
  cond_var_.notify_all();
}

void WsClient::RestartPingThread(websocketpp::connection_hdl hdl) {
  if (shutdown_) {
    return;
  }

  if (ping_thread_.joinable()) {
    StopPingLoop();
    JoinThread(ping_thread_);
  }

  {
    std::lock_guard<std::mutex> lock(ping_mtx_);
    pending_ping_payload_.clear();
    server_heartbeat_seconds_ = 0;
    verify_requested_ = false;
    resume_probe_deadline_ = Clock::time_point::max();
    connection_opened_at_ = last_server_activity_ = Clock::now();
    next_heartbeat_report_ = connection_opened_at_ + std::chrono::seconds(60);
    connection_stable_ = false;
    last_pong_rtt_ms_ = 0;
  }
  running_ = true;
  websocketpp::lib::error_code ec;
  auto connection = m_endpoint_->get_con_from_hdl(hdl, ec);
  const auto peer = ec ? asio::ip::tcp::endpoint{} : connection->get_raw_socket().remote_endpoint(ec);
  ping_thread_ = std::thread(&WsClient::PingLoop, this, hdl, peer);
  heartbeat_started_ = true;
}

void WsClient::UseServerHeartbeat(int seconds) {
  if (seconds != 20 && seconds != 60) return;
  std::lock_guard lock(ping_mtx_);
  server_heartbeat_seconds_ = seconds;
  last_server_activity_ = Clock::now();
  cond_var_.notify_all();
}

void WsClient::VerifyConnection() {
  std::lock_guard lock(ping_mtx_);
  if (pending_ping_payload_.empty()) verify_requested_ = true;
  cond_var_.notify_all();
}

void WsClient::ResumeConnection() {
  std::lock_guard reconnect_lock(reconnect_mtx_);
  if (shutdown_) return;
  if (reconnect_phase_ == ReconnectPhase::Waiting && resume_can_skip_delay_) {
    LOG_DEBUG("Waking signaling retry after app resume");
    reconnect_at_ = Clock::now();
    reconnect_cv_.notify_all();
    return;
  }
  if (reconnect_phase_ != ReconnectPhase::Idle || ws_status_ != WsOpened) return;

  std::lock_guard ping_lock(ping_mtx_);
  if (!running_) return;
  // Reuse an outstanding ping if the app was suspended while waiting for it.
  constexpr auto kResumePongTimeout = std::chrono::seconds(3);
  resume_probe_deadline_ = std::min(resume_probe_deadline_, Clock::now() + kResumePongTimeout);
  if (pending_ping_payload_.empty()) verify_requested_ = true;
  cond_var_.notify_all();
}

void WsClient::PingLoop(websocketpp::connection_hdl hdl, asio::ip::tcp::endpoint peer) {
  constexpr auto kWarningTimeout = std::chrono::seconds(5);
  constexpr auto kPongTimeout = std::chrono::seconds(15);
  const auto interval = std::chrono::seconds(ping_interval_seconds_);
  auto next_ping = Clock::now() + interval;
  const auto endpoint = m_endpoint_;
  std::weak_ptr<WsClient> weak_self = shared_from_this();
#if !defined(__ANDROID__) && !(defined(__APPLE__) && TARGET_OS_IPHONE)
  // A connected UDP socket asks the kernel for the selected local route. No
  // datagram is written. This also works in headless desktop hosts without a
  // GUI event loop or permission to subscribe to platform connectivity events.
  const auto source_address = [&] {
    asio::error_code ec;
    asio::ip::udp::socket route(endpoint->get_io_service());
    route.connect(asio::ip::udp::endpoint(peer.address(), peer.port()), ec);
    if (!ec) return route.local_endpoint(ec).address();
    return asio::ip::address{};
  };
  auto source = peer.port() ? source_address() : asio::ip::address{};
  auto next_route_check = Clock::now() + std::chrono::seconds(5);
  auto previous_wall_check = std::chrono::system_clock::now();
#endif
  std::unique_lock lock(ping_mtx_);
  while (running_) {
    // A missing server probe can mean a silently lost mobile route. Send a
    // single client probe only after the negotiated interval plus loop slack.
    auto deadline = server_heartbeat_seconds_
        ? last_server_activity_ + std::chrono::seconds(server_heartbeat_seconds_ + 12)
        : next_ping;
    if (!verify_requested_ && Clock::now() < deadline) {
#if !defined(__ANDROID__) && !(defined(__APPLE__) && TARGET_OS_IPHONE)
      if (server_heartbeat_seconds_ && peer.port()) {
        if (Clock::now() >= next_route_check) {
          const auto wall = std::chrono::system_clock::now();
          const auto current = source_address();
          verify_requested_ = current != source || wall - previous_wall_check > std::chrono::seconds(10);
          previous_wall_check = wall;
          source = current;
          next_route_check = Clock::now() + std::chrono::seconds(5);
          if (verify_requested_) continue;
        }
        deadline = std::min(deadline, next_route_check);
      }
#endif
      cond_var_.wait_until(lock, deadline);
      continue;
    }
    verify_requested_ = false;
    if (!running_) break;
    ping_queued_at_ = Clock::now();
    ping_dispatched_at_ = {};
    ping_send_failed_ = false;
    next_ping = ping_queued_at_ + interval;
    pending_ping_payload_ = std::to_string(++ping_sequence_);
    const auto payload = pending_ping_payload_;
    endpoint->get_io_service().post([weak_self, endpoint, hdl, payload] {
      auto self = weak_self.lock();
      if (!self) return;
      std::lock_guard lock(self->ping_mtx_);
      if (!self->running_ || self->pending_ping_payload_ != payload) return;
      self->ping_dispatched_at_ = Clock::now();
      websocketpp::lib::error_code ec;
      endpoint->ping(hdl, payload, ec);
      if (ec) {
        LOG_WARN("WebSocket ping dispatch failed: {}", ec.message());
        self->ping_send_failed_ = true;
        self->cond_var_.notify_all();
      }
    });
    auto warn_at = ping_queued_at_ + kWarningTimeout;
    while (running_ && !ping_send_failed_ && !pending_ping_payload_.empty()) {
      const auto deadline = std::min(ping_queued_at_ + kPongTimeout, resume_probe_deadline_);
      const auto now = Clock::now();
      if (now >= deadline) {
        LOG_WARN(
            "Pong timeout exceeded: seq={} dispatched={} last_rtt_ms={}; "
            "reconnecting",
            ping_sequence_, ping_dispatched_at_ != Clock::time_point{},
            last_pong_rtt_ms_);
        break;
      }
      if (now >= warn_at) {
        const auto queue_ms = ping_dispatched_at_ == Clock::time_point{} ? -1 :
            std::chrono::duration_cast<std::chrono::milliseconds>(
                ping_dispatched_at_ - ping_queued_at_).count();
        LOG_WARN("WebSocket heartbeat delayed: seq={} io_queue_ms={} "
                 "callback_queue_ms={} callback_execution_ms={} timeout_ms={}",
                 ping_sequence_, queue_ms, callback_queue_ms_.load(),
                 callback_execution_ms_.load(),
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     deadline - ping_queued_at_).count());
        warn_at = Clock::time_point::max();
      }
      cond_var_.wait_until(lock, std::min(warn_at, deadline));
    }
    if (ping_send_failed_ || !pending_ping_payload_.empty()) break;
  }
  pending_ping_payload_.clear();
  const bool connection_lost = running_.exchange(false);
  lock.unlock();
  if (connection_lost && !shutdown_) AsyncReConnect();
}

namespace {
bool ConfigureServerIdentity(X509_VERIFY_PARAM* params,
                             const std::string& uri) {
  // Use the original WSS target even when DNS or a proxy selects another peer.
  // WebSocket++ removes the port and the brackets around IPv6 literals.
  const websocketpp::uri target(uri);
  if (!params || !target.get_valid() || !target.get_secure()) return false;
  const auto& host = target.get_host();
  // OpenSSL interprets an empty name as disabling checks and a leading dot
  // as a request to match any subdomain.
  if (host.empty() || host.front() == '.' || host.find('*') != std::string::npos ||
      host.find('\0') != std::string::npos) {
    return false;
  }

  // An invalid IP literal must not fall back to matching a DNS SAN.
  if (host.find(':') != std::string::npos ||
      host.find_first_not_of("0123456789.") == std::string::npos) {
    return X509_VERIFY_PARAM_set1_ip_asc(params, host.c_str()) == 1;
  }
  X509_VERIFY_PARAM_set_hostflags(params,
                                  X509_CHECK_FLAG_NEVER_CHECK_SUBJECT |
                                      X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
  return X509_VERIFY_PARAM_set1_host(params, host.data(), host.size()) == 1;
}

bool CheckCertificateTime(X509_STORE_CTX* store, MiniRtcVerificationClock clock) {
  VerificationTime time;
  X509* cert = X509_STORE_CTX_get_current_cert(store);
  if (!cert || !time.Read(clock)) return false;
  time_t from = static_cast<time_t>(time.earliest);
  time_t to = static_cast<time_t>(time.latest);
  if (X509_cmp_time(X509_get0_notBefore(cert), &from) != -1)
    X509_STORE_CTX_set_error(store, X509_V_ERR_CERT_NOT_YET_VALID);
  else if (X509_cmp_time(X509_get0_notAfter(cert), &to) != 1)
    X509_STORE_CTX_set_error(store, X509_V_ERR_CERT_HAS_EXPIRED);
  else
    return true;
  return false;
}
}  // namespace

ssl_context_ptr WsClient::OnTlsInit(websocketpp::connection_hdl) {
  namespace asio = websocketpp::lib::asio;
  try {
    auto ctx = std::make_shared<asio::ssl::context>(asio::ssl::context::sslv23);
    ctx->set_options(
        asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 |
        asio::ssl::context::no_sslv3 | asio::ssl::context::single_dh_use);
    ctx->set_verify_mode(asio::ssl::verify_peer |
                         asio::ssl::verify_fail_if_no_peer_cert);

    auto* params = SSL_CTX_get0_param(ctx->native_handle());
    if (!ConfigureServerIdentity(params, uri_)) {
      LOG_ERROR("Failed to configure signaling TLS server identity");
      return {};
    }
    LoadTlsSystemRootCertificates(ctx->native_handle());

    const auto clock = proxy_uri_.empty() ? verification_clock.load() : nullptr;
    VerificationTime time;
    const bool available = time.Read(clock);
    if (available) {
      X509_VERIFY_PARAM_set_time(params, static_cast<time_t>(time.earliest));
    }
    std::weak_ptr<WsClient> weak_self = shared_from_this();
    ctx->set_verify_callback(
        [weak_self, clock, available](bool preverified, asio::ssl::verify_context& ctx) {
          if (auto self = weak_self.lock()) {
            // Reject a clock change during the handshake. Each certificate
            // must cover the full current uncertainty interval.
            if (self->proxy_uri_.empty() && clock != verification_clock.load()) return false;
            if (clock && !available) return false;
            if (clock && preverified)
              preverified = CheckCertificateTime(ctx.native_handle(), clock);
            return self->OnTlsVerify(preverified, ctx, clock != nullptr);
          }
          return false;
        });
    return ctx;
  } catch (const std::exception& e) {
    LOG_ERROR("TLS init error: {}", e.what());
    return {};
  }
}

bool WsClient::OnTlsVerify(bool preverified,
                           websocketpp::lib::asio::ssl::verify_context& ctx,
                           bool network_time) {
  if (!network_time && !preverified &&
      VerifyTlsWithSystemTrust(ctx.native_handle(), uri_)) {
    tls_failure_count_ = 0;
    return true;
  }

  if (!preverified) {
#if defined(__ANDROID__)
    LogTlsVerificationError(ctx.native_handle());
    SetStatus(WsTlsCertError);
#else
    if (LogTlsVerificationError(ctx.native_handle())) {
      SetStatus(WsTlsCertError);
    }
#endif
    tls_failure_count_++;
  } else {
    tls_failure_count_ = 0;
  }
  return preverified;
}

void WsClient::OnOpen(client* c, websocketpp::connection_hdl hdl) {
  // Ignore callbacks during shutdown or from a replaced endpoint.
  if (shutdown_ || c != GetTransport().endpoint.get()) {
    return;
  }
  if (probe_callback_) {
    if (!probe_reported_) { probe_reported_ = true; probe_callback_(MiniRtcProxyWssReady); }
    return;
  }
  LOG_INFO("WebSocket connection opened");
#ifndef NDEBUG
  TraceSignal("websocket_open");
#endif
  {
    std::lock_guard lock(transport_mutex_);
    connection_handle_ = hdl;
  }
  SetStatus(WsOpened);
  tls_failure_count_ = 0;
  RestartPingThread(hdl);
}

void WsClient::OnFail(client* c, websocketpp::connection_hdl hdl) {
  if (shutdown_ || c != GetTransport().endpoint.get()) {
    return;
  }
  auto con = c->get_con_from_hdl(hdl);
  if (con && con->get_proxy_status() >= 300)
    LOG_WARN("Signaling proxy CONNECT rejected: HTTP {}", con->get_proxy_status());
  if (probe_callback_) {
    if (!probe_reported_) {
      probe_reported_ = true;
      const int http = con ? con->get_proxy_status() : 0;
      probe_callback_(http >= 300 ? http : socks_status_ ? socks_status_ : tls_failure_count_.load() ? MiniRtcProxyCertificateFailed :
          MiniRtcProxyConnectionFailed);
    }
    return;
  }
  std::string error_msg = con ? con->get_ec().message() : "unknown";
  websocketpp::lib::error_code ec =
      con ? con->get_ec() : websocketpp::lib::error_code();
#ifndef NDEBUG
  if (const auto diagnostics = GetTransport().diagnostics)
    diagnostics->Event("websocket_failed", ec);
#endif

  const bool certificate_failed = tls_failure_count_.load() > 0;
  // Record the failed attempt before retrying. Manual reconnects and
  // server-requested delays share the retry machinery but are not failures.
  if (!certificate_failed && on_connect_failure_)
    QueueCallback([](WsClient& self) { self.on_connect_failure_(); });
  // WebSocket++ may overwrite this during shutdown. Debug builds preserve the
  // original handshake result separately through the diagnostic observer.
  const auto transport_error = con ? con->get_transport_ec()
                                  : websocketpp::lib::asio::error_code();
  // Fixed fields are safe for credential-filtered controller diagnostics.
#ifndef NDEBUG
  LOG_WARN("Signaling transport failure: category={} code={} transport_category={} "
           "transport_code={} certificate_failed={} client={} attempt={} "
           "transport_error_phase=post_shutdown",
           ec.category().name(), ec.value(), transport_error.category().name(),
           transport_error.value(), certificate_failed, diagnostic_id_,
           diagnostic_attempt_.load());
#else
  LOG_WARN("Signaling transport failure: category={} code={} transport_category={} "
           "transport_code={} certificate_failed={}",
           ec.category().name(), ec.value(), transport_error.category().name(),
           transport_error.value(), certificate_failed);
#endif
  bool is_tls_error = certificate_failed;
  if (con) {
    std::string ec_msg = error_msg;
    std::transform(ec_msg.begin(), ec_msg.end(), ec_msg.begin(), ::tolower);

    if (ec_msg.find("ssl") != std::string::npos ||
        ec_msg.find("tls") != std::string::npos ||
        ec_msg.find("certificate") != std::string::npos ||
        ec_msg.find("handshake") != std::string::npos ||
        ec_msg.find("verify") != std::string::npos) {
      is_tls_error = true;
    }

    if (ec.category() == websocketpp::lib::asio::error::get_ssl_category()) {
      is_tls_error = true;
    }
  }

  if (is_tls_error) {
    LOG_ERROR("TLS connection failed: {} (TLS failure count: {})", error_msg,
              tls_failure_count_.load());

    if (certificate_failed) {
      if (GetStatus() != WsTlsCertError) {
        SetStatus(WsTlsCertError);
      }
      LOG_WARN(
          "Server certificate verification failed; retrying automatically "
          "with certificate verification enabled");
    }

    if (!shutdown_) AsyncReConnect();
  } else {
    LOG_WARN("Connection failed (non-TLS error): {}", error_msg);
    if (!shutdown_) {
      AsyncReConnect();
    }
  }
}

void WsClient::OnClose(client* c, websocketpp::connection_hdl hdl) {
  if (probe_callback_) return;
  if (c != GetTransport().endpoint.get()) {
    return;
  }
  auto con = c->get_con_from_hdl(hdl);
#ifndef NDEBUG
  if (const auto diagnostics = GetTransport().diagnostics)
    diagnostics->Event("websocket_closed",
                       con ? con->get_ec() : websocketpp::lib::error_code{});
#endif
  const websocketpp::close::status::value close_code =
      con ? con->get_remote_close_code()
          : websocketpp::close::status::blank;
  const bool server_restart =
      close_code == websocketpp::close::status::service_restart ||
      (close_code == websocketpp::close::status::going_away &&
       con->get_remote_close_reason() == "Server shutdown");
  LOG_WARN("Signaling transport closed: code={}", static_cast<int>(close_code));
  StopPingLoop();
  if (server_restart || ws_status_ != WsReconnecting) {
    ScheduleReconnect(server_restart ? ReconnectRequest::ServerRestart
                                     : ReconnectRequest::Automatic);
  }
}

bool WsClient::OnPing(websocketpp::connection_hdl hdl, std::string) {
  std::lock_guard lock(ping_mtx_);
  auto transport = GetTransport();
  if (hdl.owner_before(transport.handle) || transport.handle.owner_before(hdl)) return false;
  last_server_activity_ = Clock::now();
  if (!connection_stable_ && last_server_activity_ - connection_opened_at_ >= std::chrono::seconds(60)) {
    connection_stable_ = true;
    reconnect_attempts_ = 0;
  }
  cond_var_.notify_all();
  return true;
}

bool WsClient::OnPong(websocketpp::connection_hdl hdl, std::string msg) {
  std::lock_guard<std::mutex> lock(ping_mtx_);
  const auto transport = GetTransport();
  if (!running_ || pending_ping_payload_.empty() ||
      hdl.owner_before(transport.handle) ||
      transport.handle.owner_before(hdl) || msg != pending_ping_payload_) {
    return true;
  }
  const auto now = Clock::now();
  last_server_activity_ = now;
  last_pong_rtt_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(
                          now - ping_queued_at_)
                          .count();
  if (!connection_stable_ &&
      now - connection_opened_at_ >= std::chrono::seconds(60)) {
    connection_stable_ = true;
    reconnect_attempts_ = 0;
    LOG_INFO("Signaling connection stable; reconnect backoff reset");
  }
  if (now >= next_heartbeat_report_ || last_pong_rtt_ms_ >= 5000) {
    const auto queue_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              ping_dispatched_at_ - ping_queued_at_)
                              .count();
    LOG_DEBUG(
        "WebSocket heartbeat: seq={} rtt_ms={} io_queue_ms={} "
        "callback_queue_ms={} callback_execution_ms={}",
        ping_sequence_, last_pong_rtt_ms_, queue_ms, callback_queue_ms_.load(),
        callback_execution_ms_.load());
    next_heartbeat_report_ = now + std::chrono::seconds(60);
  }
  pending_ping_payload_.clear();
  resume_probe_deadline_ = Clock::time_point::max();
  cond_var_.notify_all();
  return true;
}

void WsClient::OnMessage(websocketpp::connection_hdl hdl, client::message_ptr msg) {
  if (probe_callback_) return;
  {
    std::lock_guard lock(ping_mtx_);
    const auto transport = GetTransport();
    if (hdl.owner_before(transport.handle) || transport.handle.owner_before(hdl)) return;
    last_server_activity_ = Clock::now();
    cond_var_.notify_all();
  }
  if (!on_receive_msg_ || shutdown_) return;
  const auto& payload = msg->get_payload();
  if (!QueueCallback(
          [payload](WsClient& self) { self.on_receive_msg_(payload); },
          payload.size())) {
    LOG_WARN("WebSocket application queue full; reconnecting");
    AsyncReConnect();
  }
}
}  // namespace minirtc
