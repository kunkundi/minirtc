/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-08
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PROXY_CONFIG_H_
#define _PROXY_CONFIG_H_

#include <array>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace minirtc {

enum class ProxyType : uint8_t {
  None = 0,
  Http = 1,
  Socks5 = 2,
};

struct ProxyConfig {
  ProxyType type = ProxyType::None;
  std::string host;
  int port = 0;
  std::string username;
  std::string password;

  bool enabled() const {
    return type != ProxyType::None && !host.empty() && port >= 1 &&
           port <= 65535;
  }

  bool operator==(const ProxyConfig& other) const {
    return type == other.type && host == other.host && port == other.port &&
           username == other.username && password == other.password;
  }
  bool operator!=(const ProxyConfig& other) const { return !(*this == other); }
};

inline std::string NormalizeProxyHost(std::string_view raw) {
  size_t begin = 0;
  while (begin < raw.size() &&
         std::isspace(static_cast<unsigned char>(raw[begin]))) {
    ++begin;
  }
  size_t end = raw.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(raw[end - 1]))) {
    --end;
  }
  std::string trimmed(raw.substr(begin, end - begin));
  if (trimmed.size() >= 2 && trimmed.front() == '[' &&
      trimmed.back() == ']') {
    return trimmed.substr(1, trimmed.size() - 2);
  }
  return trimmed;
}

inline bool IsValidProxyHost(std::string_view host) {
  if (host.empty() || host.size() > 253) return false;
  for (unsigned char ch : host) {
    if (std::isspace(ch) || ch < 0x20 || ch == 0x7f || ch == '/' ||
        ch == '\\' || ch == '@' || ch == '?' || ch == '#') {
      return false;
    }
  }
  return true;
}

inline bool IsValidProxyCredential(std::string_view value) {
  if (value.size() > 255) return false;
  for (unsigned char ch : value) {
    if (ch == '\r' || ch == '\n' || ch == '\0') return false;
  }
  return true;
}

inline bool ValidateProxyConfig(ProxyType type, std::string_view raw_host,
                                int port, std::string_view username,
                                std::string_view password,
                                ProxyConfig* out = nullptr) {
  if (type == ProxyType::None) {
    if (out) *out = ProxyConfig{};
    return true;
  }
  if (type != ProxyType::Http && type != ProxyType::Socks5) return false;
  const std::string host = NormalizeProxyHost(raw_host);
  if (!IsValidProxyHost(host) || port < 1 || port > 65535 ||
      !IsValidProxyCredential(username) || !IsValidProxyCredential(password)) {
    return false;
  }
  if (out) {
    out->type = type;
    out->host = host;
    out->port = port;
    out->username = std::string(username);
    out->password = std::string(password);
  }
  return true;
}

inline std::string BuildHttpProxyUri(const ProxyConfig& proxy) {
  if (proxy.type != ProxyType::Http || !proxy.enabled()) return {};
  const bool needs_brackets = proxy.host.find(':') != std::string::npos &&
                              proxy.host.front() != '[';
  std::string uri = "http://";
  if (needs_brackets) uri.push_back('[');
  uri += proxy.host;
  if (needs_brackets) uri.push_back(']');
  uri.push_back(':');
  uri += std::to_string(proxy.port);
  return uri;
}

inline std::vector<uint8_t> BuildSocks5Greeting(bool allow_user_pass) {
  if (allow_user_pass) return {0x05, 0x02, 0x00, 0x02};
  return {0x05, 0x01, 0x00};
}

inline std::vector<uint8_t> BuildSocks5UserPassAuth(std::string_view username,
                                                    std::string_view password) {
  if (username.size() > 255 || password.size() > 255) return {};
  std::vector<uint8_t> frame;
  frame.reserve(3 + username.size() + password.size());
  frame.push_back(0x01);  // RFC 1929 version
  frame.push_back(static_cast<uint8_t>(username.size()));
  frame.insert(frame.end(), username.begin(), username.end());
  frame.push_back(static_cast<uint8_t>(password.size()));
  frame.insert(frame.end(), password.begin(), password.end());
  return frame;
}

inline bool TryParseIpv4Binary(std::string_view ip,
                               std::array<uint8_t, 4>& out) {
  size_t pos = 0;
  for (size_t part = 0; part < 4; ++part) {
    if (pos >= ip.size()) return false;
    size_t dot = (part < 3) ? ip.find('.', pos) : ip.size();
    if (part < 3 && dot == std::string_view::npos) return false;
    const size_t len = dot - pos;
    if (len == 0 || len > 3) return false;
    uint32_t val = 0;
    for (size_t i = pos; i < dot; ++i) {
      const char ch = ip[i];
      if (ch < '0' || ch > '9') return false;
      val = val * 10u + static_cast<uint32_t>(ch - '0');
    }
    if (val > 255u) return false;
    out[part] = static_cast<uint8_t>(val);
    pos = dot + 1;
  }
  return pos == ip.size() + 1;
}

inline std::vector<uint8_t> BuildSocks5ConnectRequest(std::string_view host,
                                                      uint16_t port) {
  std::string normalized = NormalizeProxyHost(host);
  if (normalized.empty() || normalized.size() > 255 || port == 0) return {};
  std::vector<uint8_t> frame{0x05, 0x01, 0x00};  // VER=5, CMD=CONNECT, RSV=0
  std::array<uint8_t, 4> ipv4{};
  if (TryParseIpv4Binary(normalized, ipv4)) {
    frame.push_back(0x01);  // IPv4
    frame.insert(frame.end(), ipv4.begin(), ipv4.end());
  } else {
    frame.push_back(0x03);  // DOMAINNAME (handles hostnames & IPv6 without OS headers)
    frame.push_back(static_cast<uint8_t>(normalized.size()));
    frame.insert(frame.end(), normalized.begin(), normalized.end());
  }
  frame.push_back(static_cast<uint8_t>((port >> 8) & 0xffu));
  frame.push_back(static_cast<uint8_t>(port & 0xffu));
  return frame;
}

inline bool ParseHttpConnectTarget(std::string_view request_line,
                                   std::string& host, uint16_t& port) {
  if (request_line.rfind("CONNECT ", 0) != 0) return false;
  std::string_view rest = request_line.substr(8);
  const size_t space = rest.find(' ');
  if (space == std::string_view::npos) return false;
  const std::string_view target = rest.substr(0, space);
  std::string_view host_part;
  std::string_view port_part;
  if (!target.empty() && target.front() == '[') {
    const size_t close = target.find(']');
    if (close == std::string_view::npos || close + 2 >= target.size() ||
        target[close + 1] != ':') {
      return false;
    }
    host_part = target.substr(1, close - 1);
    port_part = target.substr(close + 2);
  } else {
    const size_t colon = target.rfind(':');
    if (colon == std::string_view::npos || colon == 0 ||
        colon + 1 >= target.size()) {
      return false;
    }
    host_part = target.substr(0, colon);
    port_part = target.substr(colon + 1);
  }
  uint32_t parsed_port = 0;
  for (char ch : port_part) {
    if (ch < '0' || ch > '9') return false;
    parsed_port = parsed_port * 10u + static_cast<uint32_t>(ch - '0');
    if (parsed_port > 65535u) return false;
  }
  if (!IsValidProxyHost(host_part) || parsed_port == 0) return false;
  host = std::string(host_part);
  port = static_cast<uint16_t>(parsed_port);
  return true;
}

inline std::string Base64Encode(std::string_view input) {
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((input.size() + 2) / 3) * 4);
  for (size_t i = 0; i < input.size(); i += 3) {
    const uint32_t b0 = static_cast<unsigned char>(input[i]);
    const uint32_t b1 =
        (i + 1 < input.size()) ? static_cast<unsigned char>(input[i + 1]) : 0u;
    const uint32_t b2 =
        (i + 2 < input.size()) ? static_cast<unsigned char>(input[i + 2]) : 0u;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kAlphabet[(triple >> 18) & 0x3fu]);
    out.push_back(kAlphabet[(triple >> 12) & 0x3fu]);
    out.push_back((i + 1 < input.size()) ? kAlphabet[(triple >> 6) & 0x3fu]
                                         : '=');
    out.push_back((i + 2 < input.size()) ? kAlphabet[triple & 0x3fu] : '=');
  }
  return out;
}

}  // namespace minirtc

#endif  // _PROXY_CONFIG_H_
