/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-08
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SOCKS5_LOCAL_BRIDGE_H_
#define _SOCKS5_LOCAL_BRIDGE_H_

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "asio/connect.hpp"
#include "asio/io_context.hpp"
#include "asio/ip/address.hpp"
#include "asio/ip/tcp.hpp"
#include "asio/read.hpp"
#include "asio/read_until.hpp"
#include "asio/streambuf.hpp"
#include "asio/write.hpp"
#include "log.h"
#include "proxy_config.h"

namespace minirtc {

// Lightweight loopback HTTP-CONNECT-to-SOCKS5 bridge running directly on
// WsClient's existing ASIO event loop. WebSocket++ speaks HTTP CONNECT natively;
// bridging locally lets WSS signaling traverse SOCKS5 proxies without modifying
// third-party WebSocket++ headers or spawning extra threads.
class Socks5LocalBridge : public std::enable_shared_from_this<Socks5LocalBridge> {
 public:
  static std::shared_ptr<Socks5LocalBridge> Create(asio::io_context& io,
                                                   const ProxyConfig& proxy,
                                                   std::string& auth_secret) {
    if (proxy.type != ProxyType::Socks5 || !proxy.enabled()) return nullptr;
    unsigned char raw_secret[16]{};
    if (RAND_bytes(raw_secret, sizeof(raw_secret)) != 1) return nullptr;
    static constexpr char kHex[] = "0123456789abcdef";
    auth_secret.clear();
    auth_secret.reserve(sizeof(raw_secret) * 2);
    for (unsigned char b : raw_secret) {
      auth_secret.push_back(kHex[(b >> 4) & 0x0f]);
      auth_secret.push_back(kHex[b & 0x0f]);
    }
    auto bridge = std::shared_ptr<Socks5LocalBridge>(
        new Socks5LocalBridge(io, proxy, auth_secret));
    if (!bridge->StartListening()) return nullptr;
    return bridge;
  }

  uint16_t local_port() const { return local_port_; }

  void Stop() {
    if (stopped_.exchange(true)) return;
    asio::error_code ec;
    acceptor_.close(ec);
    resolver_.cancel();
    local_socket_.close(ec);
    remote_socket_.close(ec);
  }

 private:
  using Tcp = asio::ip::tcp;

  Socks5LocalBridge(asio::io_context& io, const ProxyConfig& proxy,
                    const std::string& auth_secret)
      : acceptor_(io),
        local_socket_(io),
        remote_socket_(io),
        resolver_(io),
        proxy_(proxy),
        expected_auth_("Basic " + Base64Encode("minirtc:" + auth_secret)) {}

  bool StartListening() {
    asio::error_code ec;
    const Tcp::endpoint loopback(asio::ip::make_address_v4("127.0.0.1"), 0);
    acceptor_.open(loopback.protocol(), ec);
    if (ec) return false;
    acceptor_.bind(loopback, ec);
    if (ec) return false;
    acceptor_.listen(1, ec);
    if (ec) return false;
    local_port_ = acceptor_.local_endpoint(ec).port();
    if (ec || !local_port_) return false;
    acceptor_.async_accept(
        local_socket_, [self = shared_from_this()](const asio::error_code& e) {
          self->OnAccepted(e);
        });
    return true;
  }

  void Fail(const char* stage, const asio::error_code& ec = {}) {
    if (!stopped_) {
      if (ec) {
        LOG_WARN("SOCKS5 bridge {} failed: {}", stage, ec.message());
      } else {
        LOG_WARN("SOCKS5 bridge {} failed", stage);
      }
    }
    Stop();
  }

  void SendHttpErrorAndStop(const char* response_text) {
    if (stopped_) return;
    auto buf = std::make_shared<std::string>(response_text);
    asio::async_write(
        local_socket_, asio::buffer(*buf),
        [self = shared_from_this(), buf](const asio::error_code&, size_t) {
          self->Stop();
        });
  }

  void FailWithHttpError(const char* stage, const char* response_text,
                         const asio::error_code& ec = {}) {
    if (stopped_) return;
    if (ec) {
      LOG_WARN("SOCKS5 bridge {} failed: {}", stage, ec.message());
    } else {
      LOG_WARN("SOCKS5 bridge {} failed", stage);
    }
    asio::error_code close_ec;
    acceptor_.close(close_ec);
    resolver_.cancel();
    remote_socket_.close(close_ec);
    SendHttpErrorAndStop(response_text);
  }

  void OnAccepted(const asio::error_code& ec) {
    asio::error_code close_ec;
    acceptor_.close(close_ec);
    if (ec || stopped_) return;
    const auto peer = local_socket_.remote_endpoint(close_ec);
    if (close_ec || !peer.address().is_loopback()) {
      Stop();
      return;
    }
    asio::async_read_until(
        local_socket_, local_buf_, "\r\n\r\n",
        [self = shared_from_this()](const asio::error_code& err, size_t) {
          self->OnHttpConnectHeader(err);
        });
  }

  static bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) !=
          std::tolower(static_cast<unsigned char>(b[i]))) {
        return false;
      }
    }
    return true;
  }

  static std::string_view TrimAscii(std::string_view s) {
    while (!s.empty() &&
           (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
      s.remove_prefix(1);
    }
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
      s.remove_suffix(1);
    }
    return s;
  }

  void OnHttpConnectHeader(const asio::error_code& ec) {
    if (ec || stopped_) {
      Fail("read CONNECT", ec);
      return;
    }
    const size_t avail = local_buf_.size();
    std::string raw(avail, '\0');
    local_buf_.sgetn(raw.data(), static_cast<std::streamsize>(avail));
    const size_t header_end = raw.find("\r\n\r\n");
    if (header_end == std::string::npos || header_end > 8192) {
      SendHttpErrorAndStop("HTTP/1.1 400 Bad Request\r\n\r\n");
      return;
    }
    if (header_end + 4 < raw.size()) {
      pending_to_remote_.assign(
          raw.begin() + static_cast<std::ptrdiff_t>(header_end + 4),
          raw.end());
    }
    std::string_view headers(raw.data(), header_end);
    const size_t first_eol = headers.find("\r\n");
    const std::string_view request_line =
        first_eol == std::string_view::npos ? headers
                                            : headers.substr(0, first_eol);
    if (!ParseHttpConnectTarget(request_line, target_host_, target_port_)) {
      SendHttpErrorAndStop("HTTP/1.1 400 Bad Request\r\n\r\n");
      return;
    }
    bool authorized = false;
    size_t pos = first_eol == std::string_view::npos ? headers.size()
                                                     : first_eol + 2;
    while (pos < headers.size()) {
      const size_t next = headers.find("\r\n", pos);
      const std::string_view line = next == std::string_view::npos
                                        ? headers.substr(pos)
                                        : headers.substr(pos, next - pos);
      const size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        const std::string_view key = TrimAscii(line.substr(0, colon));
        const std::string_view val = TrimAscii(line.substr(colon + 1));
        if (EqualsIgnoreCase(key, "Proxy-Authorization") &&
            val == expected_auth_) {
          authorized = true;
          break;
        }
      }
      if (next == std::string_view::npos) break;
      pos = next + 2;
    }
    if (!authorized) {
      SendHttpErrorAndStop(
          "HTTP/1.1 407 Proxy Authentication Required\r\n\r\n");
      return;
    }
    resolver_.async_resolve(
        proxy_.host, std::to_string(proxy_.port),
        [self = shared_from_this()](const asio::error_code& err,
                                    Tcp::resolver::results_type results) {
          self->OnProxyResolved(err, std::move(results));
        });
  }

  void OnProxyResolved(const asio::error_code& ec,
                       Tcp::resolver::results_type results) {
    if (ec || stopped_) {
      FailWithHttpError("resolve SOCKS5 proxy",
                        "HTTP/1.1 502 Bad Gateway\r\n\r\n", ec);
      return;
    }
    asio::async_connect(
        remote_socket_, results,
        [self = shared_from_this()](const asio::error_code& err,
                                    const Tcp::endpoint&) {
          self->OnProxyConnected(err);
        });
  }

  void OnProxyConnected(const asio::error_code& ec) {
    if (ec || stopped_) {
      FailWithHttpError("connect SOCKS5 proxy",
                        "HTTP/1.1 502 Bad Gateway\r\n\r\n", ec);
      return;
    }
    const bool allow_auth =
        !proxy_.username.empty() || !proxy_.password.empty();
    auto greeting =
        std::make_shared<std::vector<uint8_t>>(BuildSocks5Greeting(allow_auth));
    asio::async_write(
        remote_socket_, asio::buffer(*greeting),
        [self = shared_from_this(), greeting](const asio::error_code& err,
                                              size_t) {
          if (err || self->stopped_) {
            self->Fail("write SOCKS5 greeting", err);
            return;
          }
          self->ReadSocks5MethodChoice();
        });
  }

  void ReadSocks5MethodChoice() {
    auto reply = std::make_shared<std::array<uint8_t, 2>>();
    asio::async_read(
        remote_socket_, asio::buffer(*reply),
        [self = shared_from_this(), reply](const asio::error_code& err,
                                           size_t) {
          if (err || self->stopped_) {
            self->Fail("read SOCKS5 method", err);
            return;
          }
          if ((*reply)[0] != 0x05) {
            self->Fail("invalid SOCKS5 version");
            return;
          }
          const uint8_t method = (*reply)[1];
          if (method == 0x00) {
            self->SendSocks5Connect();
            return;
          }
          if (method == 0x02 &&
              (!self->proxy_.username.empty() ||
               !self->proxy_.password.empty())) {
            self->SendSocks5UserPass();
            return;
          }
          self->Fail("SOCKS5 authentication method rejected");
        });
  }

  void SendSocks5UserPass() {
    auto auth = std::make_shared<std::vector<uint8_t>>(
        BuildSocks5UserPassAuth(proxy_.username, proxy_.password));
    if (auth->empty()) {
      Fail("encode SOCKS5 credentials");
      return;
    }
    asio::async_write(
        remote_socket_, asio::buffer(*auth),
        [self = shared_from_this(), auth](const asio::error_code& err,
                                          size_t) {
          if (err || self->stopped_) {
            self->Fail("write SOCKS5 auth", err);
            return;
          }
          auto reply = std::make_shared<std::array<uint8_t, 2>>();
          asio::async_read(
              self->remote_socket_, asio::buffer(*reply),
              [self, reply](const asio::error_code& read_err, size_t) {
                if (read_err || self->stopped_) {
                  self->Fail("read SOCKS5 auth status", read_err);
                  return;
                }
                if ((*reply)[0] != 0x01 || (*reply)[1] != 0x00) {
                  self->Fail("SOCKS5 username/password rejected");
                  return;
                }
                self->SendSocks5Connect();
              });
        });
  }

  std::vector<uint8_t> BuildConnectPacket() const {
    asio::error_code ec;
    const auto addr = asio::ip::make_address(target_host_, ec);
    if (!ec && addr.is_v6()) {
      std::vector<uint8_t> packet{0x05, 0x01, 0x00, 0x04};
      const auto bytes = addr.to_v6().to_bytes();
      packet.insert(packet.end(), bytes.begin(), bytes.end());
      packet.push_back(static_cast<uint8_t>((target_port_ >> 8) & 0xffu));
      packet.push_back(static_cast<uint8_t>(target_port_ & 0xffu));
      return packet;
    }
    return BuildSocks5ConnectRequest(target_host_, target_port_);
  }

  void SendSocks5Connect() {
    auto packet = std::make_shared<std::vector<uint8_t>>(BuildConnectPacket());
    if (packet->empty()) {
      Fail("build SOCKS5 CONNECT");
      return;
    }
    asio::async_write(
        remote_socket_, asio::buffer(*packet),
        [self = shared_from_this(), packet](const asio::error_code& err,
                                            size_t) {
          if (err || self->stopped_) {
            self->Fail("write SOCKS5 CONNECT", err);
            return;
          }
          self->ReadSocks5ConnectHeader();
        });
  }

  void ReadSocks5ConnectHeader() {
    auto hdr = std::make_shared<std::array<uint8_t, 4>>();
    asio::async_read(
        remote_socket_, asio::buffer(*hdr),
        [self = shared_from_this(), hdr](const asio::error_code& err, size_t) {
          if (err || self->stopped_) {
            self->Fail("read SOCKS5 CONNECT reply", err);
            return;
          }
          if ((*hdr)[0] != 0x05 || (*hdr)[1] != 0x00) {
            self->FailWithHttpError("SOCKS5 CONNECT rejected",
                                    "HTTP/1.1 502 Bad Gateway\r\n\r\n");
            return;
          }
          const uint8_t atyp = (*hdr)[3];
          if (atyp == 0x01) {
            self->DrainSocks5BoundAddress(6);
          } else if (atyp == 0x04) {
            self->DrainSocks5BoundAddress(18);
          } else if (atyp == 0x03) {
            auto len_byte = std::make_shared<std::array<uint8_t, 1>>();
            asio::async_read(
                self->remote_socket_, asio::buffer(*len_byte),
                [self, len_byte](const asio::error_code& read_err, size_t) {
                  if (read_err || self->stopped_) {
                    self->Fail("read SOCKS5 domain length", read_err);
                    return;
                  }
                  self->DrainSocks5BoundAddress(
                      static_cast<size_t>((*len_byte)[0]) + 2);
                });
          } else {
            self->Fail("unknown SOCKS5 ATYP");
          }
        });
  }

  void DrainSocks5BoundAddress(size_t bytes) {
    auto discard = std::make_shared<std::vector<uint8_t>>(bytes);
    asio::async_read(
        remote_socket_, asio::buffer(*discard),
        [self = shared_from_this(), discard](const asio::error_code& err,
                                             size_t) {
          if (err || self->stopped_) {
            self->Fail("read SOCKS5 bound address", err);
            return;
          }
          self->OnSocks5Established();
        });
  }

  void OnSocks5Established() {
    auto ok_reply = std::make_shared<std::string>(
        "HTTP/1.1 200 Connection Established\r\n\r\n");
    asio::async_write(
        local_socket_, asio::buffer(*ok_reply),
        [self = shared_from_this(), ok_reply](const asio::error_code& err,
                                              size_t) {
          if (err || self->stopped_) {
            self->Fail("write 200 Connection Established", err);
            return;
          }
          if (!self->pending_to_remote_.empty()) {
            auto leftover = std::make_shared<std::vector<uint8_t>>(
                std::move(self->pending_to_remote_));
            self->pending_to_remote_.clear();
            asio::async_write(
                self->remote_socket_, asio::buffer(*leftover),
                [self, leftover](const asio::error_code& werr, size_t) {
                  if (werr || self->stopped_) {
                    self->Stop();
                    return;
                  }
                  self->StartRelay();
                });
            return;
          }
          self->StartRelay();
        });
  }

  void StartRelay() {
    PumpLocalToRemote();
    PumpRemoteToLocal();
  }

  void PumpLocalToRemote() {
    local_socket_.async_read_some(
        asio::buffer(up_buf_),
        [self = shared_from_this()](const asio::error_code& ec, size_t n) {
          if (ec || n == 0 || self->stopped_) {
            self->Stop();
            return;
          }
          asio::async_write(
              self->remote_socket_, asio::buffer(self->up_buf_.data(), n),
              [self](const asio::error_code& werr, size_t) {
                if (werr || self->stopped_) {
                  self->Stop();
                  return;
                }
                self->PumpLocalToRemote();
              });
        });
  }

  void PumpRemoteToLocal() {
    remote_socket_.async_read_some(
        asio::buffer(down_buf_),
        [self = shared_from_this()](const asio::error_code& ec, size_t n) {
          if (ec || n == 0 || self->stopped_) {
            self->Stop();
            return;
          }
          asio::async_write(
              self->local_socket_, asio::buffer(self->down_buf_.data(), n),
              [self](const asio::error_code& werr, size_t) {
                if (werr || self->stopped_) {
                  self->Stop();
                  return;
                }
                self->PumpRemoteToLocal();
              });
        });
  }

  Tcp::acceptor acceptor_;
  Tcp::socket local_socket_;
  Tcp::socket remote_socket_;
  Tcp::resolver resolver_;
  ProxyConfig proxy_;
  std::string expected_auth_;
  uint16_t local_port_ = 0;
  std::atomic<bool> stopped_{false};
  asio::streambuf local_buf_;
  std::vector<uint8_t> pending_to_remote_;
  std::string target_host_;
  uint16_t target_port_ = 0;
  std::array<uint8_t, 8192> up_buf_{};
  std::array<uint8_t, 8192> down_buf_{};
};

}  // namespace minirtc

#endif  // _SOCKS5_LOCAL_BRIDGE_H_
