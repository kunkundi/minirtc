#include "turn_latency_probe.h"

#include <algorithm>
#include <array>
#include <asio.hpp>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <string>

#include "log.h"

namespace minirtc {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kProbeDeadline = std::chrono::milliseconds(500);
constexpr auto kUdpRetransmit = std::chrono::milliseconds(150);
constexpr auto kReachableTtl = std::chrono::minutes(5);
constexpr auto kUnreachableTtl = std::chrono::seconds(60);
constexpr int kTcpPenaltyMs = 20;
constexpr int kEarlyStopSlackMs = 50;
constexpr uint32_t kStunMagicCookie = 0x2112A442;

struct CachedLatency {
  int rtt_ms = kTurnUnreachable;
  Clock::time_point measured;
};

std::mutex& CacheMutex() {
  static std::mutex mutex;
  return mutex;
}

std::map<std::string, CachedLatency>& Cache() {
  static std::map<std::string, CachedLatency> cache;
  return cache;
}

std::string CacheKey(const IceServerEndpoint& endpoint) {
  return (endpoint.tcp ? "tcp/" : "udp/") + endpoint.host + "/" +
         std::to_string(endpoint.port);
}

bool LookupCache(const std::string& key, Clock::time_point now, int& rtt_ms) {
  std::lock_guard<std::mutex> lock(CacheMutex());
  auto it = Cache().find(key);
  if (it == Cache().end()) return false;
  const auto ttl = it->second.rtt_ms == kTurnUnreachable
                       ? Clock::duration(kUnreachableTtl)
                       : Clock::duration(kReachableTtl);
  if (now - it->second.measured > ttl) {
    Cache().erase(it);
    return false;
  }
  rtt_ms = it->second.rtt_ms;
  return true;
}

void StoreCache(const std::string& key, int rtt_ms, Clock::time_point now) {
  std::lock_guard<std::mutex> lock(CacheMutex());
  // Bounded by the relays signaling hands out; drop stale entries as we go.
  for (auto it = Cache().begin(); it != Cache().end();) {
    it = now - it->second.measured > kReachableTtl ? Cache().erase(it)
                                                   : std::next(it);
  }
  Cache()[key] = CachedLatency{rtt_ms, now};
}

using TransactionId = std::array<uint8_t, 12>;

TransactionId NewTransactionId() {
  thread_local std::mt19937 rng{std::random_device{}()};
  TransactionId id;
  for (auto& byte : id) byte = static_cast<uint8_t>(rng());
  return id;
}

std::array<uint8_t, 20> BindingRequest(const TransactionId& id) {
  std::array<uint8_t, 20> packet{};
  packet[1] = 0x01;  // Binding request, zero-length body.
  packet[4] = kStunMagicCookie >> 24;
  packet[5] = (kStunMagicCookie >> 16) & 0xff;
  packet[6] = (kStunMagicCookie >> 8) & 0xff;
  packet[7] = kStunMagicCookie & 0xff;
  std::memcpy(packet.data() + 8, id.data(), id.size());
  return packet;
}

// Any Binding response (success or error) proves the relay answers.
bool MatchesBindingResponse(const uint8_t* data, size_t size,
                            const TransactionId& id) {
  if (size < 20) return false;
  const uint16_t type = static_cast<uint16_t>(data[0] << 8 | data[1]);
  if (type != 0x0101 && type != 0x0111) return false;
  const uint32_t cookie = static_cast<uint32_t>(data[4]) << 24 |
                          static_cast<uint32_t>(data[5]) << 16 |
                          static_cast<uint32_t>(data[6]) << 8 | data[7];
  return cookie == kStunMagicCookie &&
         std::memcmp(data + 8, id.data(), id.size()) == 0;
}

int ElapsedMs(Clock::time_point since) {
  return static_cast<int>(std::max<int64_t>(
      1, std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() -
                                                               since)
             .count()));
}

class Probe {
 public:
  Probe(size_t count, int best_known_ms)
      : results_(count, kTurnUnreachable), best_ms_(best_known_ms) {}

  void AddUdp(size_t index, const asio::ip::udp::endpoint& target) {
    auto probe = std::make_shared<UdpProbe>(io_);
    probe->target = target;
    asio::error_code ec;
    probe->socket.open(target.protocol(), ec);
    // Windows rejects a receive on an unbound UDP socket (WSAEINVAL).
    if (!ec) {
      probe->socket.bind({target.protocol() == asio::ip::udp::v4()
                              ? asio::ip::address(asio::ip::address_v4::any())
                              : asio::ip::address(asio::ip::address_v6::any()),
                          0},
                         ec);
    }
    if (ec) return;
    udp_.push_back(probe);
    ++pending_;
    Receive(index, probe);
    SendBinding(probe);
    probe->retransmit.expires_after(kUdpRetransmit);
    probe->retransmit.async_wait([this, probe](const asio::error_code& error) {
      if (!error && !probe->done) SendBinding(probe);
    });
  }

  // Connect time alone is meaningless behind transparent proxies, which accept
  // locally. Time a STUN Binding round trip over the established connection.
  void AddTcp(size_t index, const asio::ip::tcp::endpoint& target) {
    auto probe = std::make_shared<TcpProbe>(io_);
    tcp_.push_back(probe);
    ++pending_;
    probe->socket.async_connect(
        target, [this, index, probe](const asio::error_code& error) {
          if (error == asio::error::operation_aborted) return;
          if (error) return Finish();
          probe->attempt = {NewTransactionId(), Clock::now()};
          probe->request = BindingRequest(probe->attempt.id);
          asio::async_write(probe->socket, asio::buffer(probe->request),
                            [](const asio::error_code&, size_t) {});
          asio::async_read(
              probe->socket, asio::buffer(probe->response),
              [this, index, probe](const asio::error_code& error, size_t size) {
                if (error == asio::error::operation_aborted) return;
                if (!error && MatchesBindingResponse(probe->response.data(),
                                                     size, probe->attempt.id))
                  Reply(index, ElapsedMs(probe->attempt.sent));
                Finish();
              });
        });
  }

  // Runs until every probe settles or the deadline passes. Once any relay is
  // known to answer, a relay slower than twice that round trip (plus slack)
  // can only rank behind it, so stop waiting at that point. Relays still
  // silent then count as unreachable, which ranks them last either way.
  std::vector<int> Run() {
    const auto deadline = started_ + kProbeDeadline;
    while (pending_ > 0) {
      auto stop = deadline;
      if (best_ms_ != kTurnUnreachable) {
        stop = std::min(stop, started_ + std::chrono::milliseconds(
                                             2 * best_ms_ + kEarlyStopSlackMs));
      }
      const auto now = Clock::now();
      if (now >= stop) break;
      io_.run_one_for(stop - now);
    }
    asio::error_code ignored;
    for (auto& probe : udp_) {
      probe->retransmit.cancel();
      probe->socket.close(ignored);
    }
    for (auto& probe : tcp_) probe->socket.close(ignored);
    return results_;
  }

 private:
  struct Attempt {
    TransactionId id;
    Clock::time_point sent;
  };

  struct UdpProbe {
    explicit UdpProbe(asio::io_context& io) : socket(io), retransmit(io) {}
    asio::ip::udp::socket socket;
    asio::steady_timer retransmit;
    asio::ip::udp::endpoint target;
    asio::ip::udp::endpoint sender;
    std::array<uint8_t, 512> buffer{};
    std::vector<Attempt> attempts;
    bool done = false;
  };

  struct TcpProbe {
    explicit TcpProbe(asio::io_context& io) : socket(io) {}
    asio::ip::tcp::socket socket;
    Attempt attempt;
    std::array<uint8_t, 20> request{};
    std::array<uint8_t, 20> response{};  // The header suffices to match.
  };

  void SendBinding(const std::shared_ptr<UdpProbe>& probe) {
    Attempt attempt{NewTransactionId(), Clock::now()};
    auto packet =
        std::make_shared<std::array<uint8_t, 20>>(BindingRequest(attempt.id));
    probe->attempts.push_back(attempt);
    probe->socket.async_send_to(asio::buffer(*packet), probe->target,
                                [packet](const asio::error_code&, size_t) {});
  }

  void Receive(size_t index, const std::shared_ptr<UdpProbe>& probe) {
    probe->socket.async_receive_from(
        asio::buffer(probe->buffer), probe->sender,
        [this, index, probe](const asio::error_code& error, size_t size) {
          if (error == asio::error::operation_aborted || probe->done) return;
          if (!error && probe->sender == probe->target) {
            for (const auto& attempt : probe->attempts) {
              if (!MatchesBindingResponse(probe->buffer.data(), size,
                                          attempt.id))
                continue;
              Reply(index, ElapsedMs(attempt.sent));
              return Settle(probe);
            }
          }
          // Windows reports an ICMP port unreachable as a reset; keep
          // listening so the retransmit still gets its chance.
          if (error && error != asio::error::connection_reset &&
              error != asio::error::connection_refused)
            return Settle(probe);
          Receive(index, probe);
        });
  }

  void Settle(const std::shared_ptr<UdpProbe>& probe) {
    probe->done = true;
    probe->retransmit.cancel();
    Finish();
  }

  void Reply(size_t index, int rtt_ms) {
    results_[index] = rtt_ms;
    if (best_ms_ == kTurnUnreachable || rtt_ms < best_ms_) best_ms_ = rtt_ms;
  }

  void Finish() { --pending_; }

  asio::io_context io_;
  const Clock::time_point started_ = Clock::now();
  std::vector<int> results_;
  int best_ms_;
  std::vector<std::shared_ptr<UdpProbe>> udp_;
  std::vector<std::shared_ptr<TcpProbe>> tcp_;
  size_t pending_ = 0;
};

std::vector<size_t> OrderIndicesByLatency(
    const std::vector<IceServerEndpoint>& endpoints,
    const std::vector<int>& latencies_ms) {
  std::vector<size_t> order(endpoints.size());
  std::iota(order.begin(), order.end(), 0);
  const auto cost = [&](size_t index) -> int64_t {
    const int rtt =
        index < latencies_ms.size() ? latencies_ms[index] : kTurnUnreachable;
    if (rtt == kTurnUnreachable) return INT64_MAX;
    return static_cast<int64_t>(rtt) +
           (endpoints[index].tcp ? kTcpPenaltyMs : 0);
  };
  std::stable_sort(order.begin(), order.end(),
                   [&](size_t a, size_t b) { return cost(a) < cost(b); });
  return order;
}

}  // namespace

std::vector<IceServerEndpoint> OrderTurnServersByLatency(
    const std::vector<IceServerEndpoint>& endpoints,
    const std::vector<int>& latencies_ms) {
  std::vector<IceServerEndpoint> result;
  result.reserve(endpoints.size());
  for (const auto index : OrderIndicesByLatency(endpoints, latencies_ms))
    result.push_back(endpoints[index]);
  return result;
}

std::vector<IceServerEndpoint> RankTurnServerEndpoints(
    const std::vector<IceServerEndpoint>& endpoints) {
  if (endpoints.size() < 2) return endpoints;

  const auto started = Clock::now();
  std::vector<int> latencies(endpoints.size(), kTurnUnreachable);
  std::vector<bool> cached(endpoints.size(), false);
  int best_cached = kTurnUnreachable;
  for (size_t i = 0; i < endpoints.size(); ++i) {
    cached[i] = LookupCache(CacheKey(endpoints[i]), started, latencies[i]);
    if (cached[i] && latencies[i] != kTurnUnreachable &&
        (best_cached == kTurnUnreachable || latencies[i] < best_cached))
      best_cached = latencies[i];
  }

  Probe probe(endpoints.size(), best_cached);
  size_t probed = 0;
  for (size_t i = 0; i < endpoints.size(); ++i) {
    if (cached[i]) continue;
    asio::error_code ec;
    const auto address = asio::ip::make_address(endpoints[i].host, ec);
    if (ec) continue;
    ++probed;
    if (endpoints[i].tcp) {
      probe.AddTcp(i, {address, endpoints[i].port});
    } else {
      probe.AddUdp(i, {address, endpoints[i].port});
    }
  }

  if (probed > 0) {
    const auto measured = probe.Run();
    const auto now = Clock::now();
    for (size_t i = 0; i < endpoints.size(); ++i) {
      if (cached[i]) continue;
      latencies[i] = measured[i];
      StoreCache(CacheKey(endpoints[i]), latencies[i], now);
    }
  }

  const auto order = OrderIndicesByLatency(endpoints, latencies);
  std::vector<IceServerEndpoint> ranked;
  ranked.reserve(endpoints.size());
  std::string summary;
  for (const auto i : order) {
    ranked.push_back(endpoints[i]);
    LOG_DEBUG("TURN/{} relay [{}:{}] latency {} ms{}",
              endpoints[i].tcp ? "TCP" : "UDP", endpoints[i].host,
              endpoints[i].port, latencies[i], cached[i] ? " (cached)" : "");
    if (!summary.empty()) summary += ", ";
    summary += endpoints[i].tcp ? "tcp " : "udp ";
    summary += latencies[i] != kTurnUnreachable
                   ? std::to_string(latencies[i]) + "ms"
                   : "no reply";
    if (cached[i]) summary += "*";
  }
  LOG_INFO("TURN relays ranked by latency ({} probed, {} ms, * cached): {}",
           probed, ElapsedMs(started), summary);
  return ranked;
}

}  // namespace minirtc
