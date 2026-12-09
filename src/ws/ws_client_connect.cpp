#include "ws_client.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

namespace {

using Tcp = asio::ip::tcp;
using Connection = WsClientConfig::transport_type::transport_con_ptr;
using Completion = websocketpp::transport::connect_handler;
using Timer = WsClientConfig::transport_type::timer_ptr;

// Keep the resolver's first choice and the relative order within each family.
std::vector<Tcp::endpoint> InterleaveAddresses(Tcp::resolver::iterator it) {
  const bool prefer_ipv6 = it->endpoint().address().is_v6();
  std::array<std::vector<Tcp::endpoint>, 2> families;
  for (; it != Tcp::resolver::iterator(); ++it) {
    const auto address = it->endpoint();
    auto& family = families[address.address().is_v6() == prefer_ipv6 ? 0 : 1];
    family.push_back(address);
  }

  std::vector<Tcp::endpoint> ordered;
  ordered.reserve(families[0].size() + families[1].size());
  for (size_t i = 0; i < std::max(families[0].size(), families[1].size()); ++i) {
    for (const auto& family : families) {
      if (i < family.size()) ordered.push_back(family[i]);
    }
  }
  return ordered;
}

// DNS, proxy negotiation and TLS stay with WebSocket++. Only the TCP sockets
// compete. Its resolver, timers and our connect handlers use the same strand.
class ConnectRace : public std::enable_shared_from_this<ConnectRace> {
 public:
  ConnectRace(Connection connection, Tcp::resolver::iterator addresses,
              Completion complete)
      : connection_(std::move(connection)),
        addresses_(InterleaveAddresses(addresses)),
        complete_(std::move(complete)) {}

  void StartNext() {
    const size_t index = attempts_.size();
    auto& attempt = attempts_.emplace_back(connection_->get_next_layer().get_executor());
    ++pending_;
    // Give late candidates their own TCP timeout even on long resolver lists.
    attempt.timeout = connection_->set_timer(
        WsClientConfig::transport_config::timeout_connect,
        [self = shared_from_this(), index](std::error_code ec) {
          if (!ec) self->OnConnect(index, websocketpp::transport::error::timeout);
        });
    attempt.socket.async_connect(addresses_[index], connection_->get_strand()->wrap(
        [self = shared_from_this(), index](std::error_code ec) {
          self->OnConnect(index, ec);
        }));

    if (delay_) delay_->cancel();
    if (attempts_.size() < addresses_.size()) {
      // An immediate failure can advance the queue before this timer runs.
      constexpr long kAttemptDelayMs = 250;
      delay_ = connection_->set_timer(kAttemptDelayMs,
          [self = shared_from_this(), next = attempts_.size()](std::error_code ec) {
            if (!ec && self->complete_ && self->attempts_.size() == next) {
              self->StartNext();
            }
          });
    }
  }

 private:
  void OnConnect(size_t index, std::error_code ec) {
    auto& attempt = attempts_[index];
    if (!complete_ || !attempt.timeout) return;
    attempt.timeout->cancel();
    attempt.timeout.reset();
    --pending_;
    if (!ec) {
      connection_->get_next_layer() = std::move(attempt.socket);
      Finish({});
      return;
    }
    std::error_code ignored;
    attempt.socket.close(ignored);
    if (index + 1 == attempts_.size() && attempts_.size() < addresses_.size()) {
      StartNext();
    } else if (pending_ == 0) {
      Finish(ec);
    }
  }

  void Finish(std::error_code ec) {
    auto complete = std::exchange(complete_, {});
    if (delay_) delay_->cancel();
    std::error_code ignored;
    for (auto& attempt : attempts_) {
      if (attempt.timeout) attempt.timeout->cancel();
      attempt.socket.close(ignored);
    }
    complete(ec);
  }

  struct Attempt {
    explicit Attempt(Tcp::socket::executor_type executor) : socket(executor) {}
    Tcp::socket socket;
    Timer timeout;
  };

  Connection connection_;
  std::vector<Tcp::endpoint> addresses_;
  Completion complete_;
  std::deque<Attempt> attempts_;
  size_t pending_ = 0;
  Timer delay_;
};

}  // namespace

bool WsClientConfig::ConnectResolved(Connection connection,
                                     Tcp::resolver::iterator addresses,
                                     Completion complete) {
  const Tcp::resolver::iterator end;
  if (addresses == end || std::next(addresses) == end) return false;
  std::make_shared<ConnectRace>(std::move(connection), addresses,
                                std::move(complete))->StartNext();
  return true;
}
