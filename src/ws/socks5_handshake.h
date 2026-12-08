/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-09
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SOCKS5_HANDSHAKE_H_
#define _SOCKS5_HANDSHAKE_H_

#include <asio.hpp>
#include <array>
#include <functional>
#include <memory>
#include <vector>

#include "../common/network_proxy.h"
#include "log.h"

namespace minirtc {

class Socks5Handshake : public std::enable_shared_from_this<Socks5Handshake> {
 public:
  using Completion = std::function<void(std::error_code, int)>;
  Socks5Handshake(asio::ip::tcp::socket& socket, NetworkProxyPtr proxy,
                  std::string host, uint16_t port, Completion done)
      : socket_(socket), proxy_(std::move(proxy)), host_(std::move(host)),
        port_(port), done_(std::move(done)) {}
  void Start() {
    const uint8_t method = proxy_->username.empty() ? 0 : 2;
    Send({5, 1, method}, &Socks5Handshake::ReadMethod);
  }

 private:
  using Next = void (Socks5Handshake::*)();
  auto Advance(Next next) {
    return [self = shared_from_this(), next](std::error_code ec, size_t) {
      if (ec) self->done_(ec, 0);
      else (self.get()->*next)();
    };
  }
  void Send(std::vector<uint8_t> packet, Next next) {
    out_ = std::move(packet);
    asio::async_write(socket_, asio::buffer(out_), Advance(next));
  }
  void Read(size_t size, Next next) {
    asio::async_read(socket_, asio::buffer(in_.data(), size), Advance(next));
  }
  void ReadMethod() { Read(2, &Socks5Handshake::Method); }
  void Method() {
    if (in_[0] != 5 || in_[1] != (proxy_->username.empty() ? 0 : 2))
      return Fail("method", in_[1]);
    if (in_[1] == 0) return Connect();
    std::vector<uint8_t> auth{1, static_cast<uint8_t>(proxy_->username.size())};
    auth.insert(auth.end(), proxy_->username.begin(), proxy_->username.end());
    auth.push_back(static_cast<uint8_t>(proxy_->password.size()));
    auth.insert(auth.end(), proxy_->password.begin(), proxy_->password.end());
    Send(std::move(auth), &Socks5Handshake::ReadAuth);
  }
  void ReadAuth() { Read(2, &Socks5Handshake::Auth); }
  void Auth() {
    if (in_[0] != 1 || in_[1] != 0) return Fail("authentication", in_[1]);
    Connect();
  }
  void Connect() {
    std::vector<uint8_t> command{5, 1, 0};
    std::error_code ec;
    const auto ip = asio::ip::make_address(host_, ec);
    if (ec) {
      if (host_.empty() || host_.size() > 255) return Fail("hostname", 0);
      command.push_back(3);
      command.push_back(static_cast<uint8_t>(host_.size()));
      command.insert(command.end(), host_.begin(), host_.end());
    } else if (ip.is_v4()) {
      command.push_back(1);
      const auto bytes = ip.to_v4().to_bytes();
      command.insert(command.end(), bytes.begin(), bytes.end());
    } else {
      command.push_back(4);
      const auto bytes = ip.to_v6().to_bytes();
      command.insert(command.end(), bytes.begin(), bytes.end());
    }
    command.push_back(static_cast<uint8_t>(port_ >> 8));
    command.push_back(static_cast<uint8_t>(port_));
    Send(std::move(command), &Socks5Handshake::ReadReply);
  }
  void ReadReply() { Read(4, &Socks5Handshake::Reply); }
  void Reply() {
    if (in_[0] != 5 || in_[1] != 0 || in_[2] != 0) return Fail("CONNECT", in_[1]);
    switch (in_[3]) {
      case 1: return Read(6, &Socks5Handshake::Complete);
      case 4: return Read(18, &Socks5Handshake::Complete);
      case 3: return Read(1, &Socks5Handshake::ReadDomain);
      default: return Fail("address", in_[3]);
    }
  }
  void ReadDomain() { Read(in_[0] + 2, &Socks5Handshake::Complete); }
  void Complete() { done_({}, 0); }
  void Fail(const char* stage, uint8_t status) {
    LOG_WARN("SOCKS5 {} failed (code {})", stage, static_cast<int>(status));
    done_(std::make_error_code(std::errc::protocol_error), -1000 - status);
  }

  asio::ip::tcp::socket& socket_;
  NetworkProxyPtr proxy_;
  std::string host_;
  uint16_t port_;
  Completion done_;
  std::array<uint8_t, 257> in_{};
  std::vector<uint8_t> out_;
};

}  // namespace minirtc
#endif
