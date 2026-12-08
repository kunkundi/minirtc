/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-09
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NETWORK_PROXY_H_
#define _NETWORK_PROXY_H_

#include <asio/ip/address.hpp>
#include <memory>
#include "signal_server_address.h"

namespace minirtc {
struct NetworkProxy {
  std::string host, authority, username, password;
  int port = 0;
  bool socks5 = false;
  std::string Url() const {
    return host.empty() ? "" : (socks5 ? "socks5://" : "http://") + authority;
  }
};
using NetworkProxyPtr = std::shared_ptr<const NetworkProxy>;

inline std::optional<NetworkProxy> ParseNetworkProxy(std::string_view input) {
  std::string_view authority = input;
  const auto start = authority.find_first_not_of(" \t");
  if (start == std::string_view::npos) {
    return NetworkProxy{};
  }
  std::string text(authority.substr(start, authority.find_last_not_of(" \t") - start + 1));
  for (auto& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  authority = text;
  const bool socks = authority.substr(0, 9) == "socks5://";
  const std::string_view scheme = socks ? "socks5://" : "http://";
  const bool has_scheme = authority.substr(0, scheme.size()) == scheme;
  if (has_scheme) {
    authority.remove_prefix(scheme.size());
    if (!authority.empty() && authority.back() == '/') authority.remove_suffix(1);
  }
  if (authority.find_first_of("/?@#\\ \t\r\n") != std::string_view::npos) return std::nullopt;
  const auto parsed = minirtc::ParseSignalServerAddress(authority);
  if (!parsed || (!has_scheme && !parsed->port)) return std::nullopt;
  std::string host = parsed->host;
  if (host.front() == '[') {
    asio::error_code error;
    const auto ip = asio::ip::make_address_v6(host.substr(1, host.size() - 2), error);
    if (error) return std::nullopt;
    host = "[" + ip.to_string() + "]";
  }
  NetworkProxy result;
  result.socks5 = socks;
  result.host = host.front() == '[' ? host.substr(1, host.size() - 2) : host;
  result.port = parsed->port.value_or(socks ? 1080 : 80);
  result.authority = host + ":" + std::to_string(result.port);
  return result;
}
inline NetworkProxyPtr MakeNetworkProxy(const char* url, const char* username, const char* password) {
  if (!url) return {};
  auto proxy = ParseNetworkProxy(url);
  if (!proxy || proxy->host.empty()) return {};
  proxy->username = username ? username : "";
  proxy->password = password ? password : "";
  if (proxy->username.size() > 255 || proxy->password.size() > 255 ||
      (proxy->username.empty() && !proxy->password.empty()) ||
      (proxy->socks5 && !proxy->username.empty() && proxy->password.empty()) ||
      (!proxy->socks5 && proxy->username.find(':') != std::string::npos)) return {};
  return std::make_shared<const NetworkProxy>(std::move(*proxy));
}
}  // namespace minirtc

#endif
