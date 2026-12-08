/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-08
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NETWORK_INTERFACE_POLICY_H_
#define _NETWORK_INTERFACE_POLICY_H_

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace minirtc {

enum class NetworkInterfaceTier : uint8_t {
  PhysicalWired = 0,
  PhysicalWireless = 1,
  PhysicalOther = 2,
  VirtualOther = 3,
  TunOrProxy = 4,
};

struct LocalInterfaceCandidate {
  std::string address;
  std::string name;
  std::string description;
  uint32_t if_index = 0;
  bool is_ipv6 = false;
  bool is_link_local = false;
  bool is_hardware = false;
  bool is_wired = false;
  bool is_wireless = false;
  bool is_point_to_point = false;
  bool is_tunnel_or_virtual_type = false;
};

struct LocalAddressSelection {
  std::vector<std::string> addresses;
  size_t excluded_link_local = 0;
  size_t excluded_tun_or_proxy = 0;
};

namespace detail {

inline std::string ToLowerAscii(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (unsigned char ch : input) {
    out.push_back(static_cast<char>(std::tolower(ch)));
  }
  return out;
}

inline bool IsTokenSeparator(char ch) {
  const unsigned char uch = static_cast<unsigned char>(ch);
  return !std::isalnum(uch);
}

inline bool ContainsToken(std::string_view haystack, std::string_view token) {
  if (token.empty() || haystack.size() < token.size()) return false;
  size_t pos = 0;
  while ((pos = haystack.find(token, pos)) != std::string_view::npos) {
    const bool left_ok = pos == 0 || IsTokenSeparator(haystack[pos - 1]);
    const size_t end = pos + token.size();
    const bool right_ok =
        end == haystack.size() || IsTokenSeparator(haystack[end]);
    if (left_ok && right_ok) return true;
    ++pos;
  }
  return false;
}

inline bool StartsWithIgnoreCase(std::string_view value,
                                 std::string_view prefix) {
  if (value.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(value[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

inline bool ParseIpv4Octets(std::string_view ip, std::array<uint8_t, 4>& out) {
  if (ip.empty()) return false;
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

}  // namespace detail

// RFC 2544 benchmarking block 198.18.0.0/15, widely used as Fake-IP pool by
// Clash, Mihomo, sing-box, Surge, and Shadowrocket TUN modes.
inline bool IsFakeIpOrBenchmarkIpv4(std::string_view ip) {
  std::array<uint8_t, 4> octets{};
  if (!detail::ParseIpv4Octets(ip, octets)) return false;
  return octets[0] == 198 && (octets[1] == 18 || octets[1] == 19);
}

inline bool IsKnownTunOrProxyAdapterName(std::string_view name,
                                         std::string_view description = {}) {
  const std::string lower_name = detail::ToLowerAscii(name);
  const std::string lower_desc = detail::ToLowerAscii(description);

  static constexpr std::array<std::string_view, 18> kSubstrings = {
      "wintun",     "clash",      "mihomo",    "flclash",   "sing-tun",
      "sing-box",   "singbox",    "v2rayn",    "v2ray",     "nekoray",
      "hiddify",    "shadowrocket", "surge",   "wireguard", "tailscale",
      "zerotier",   "openvpn",    "mullvad",
  };
  for (std::string_view needle : kSubstrings) {
    if (lower_name.find(needle) != std::string_view::npos ||
        lower_desc.find(needle) != std::string_view::npos) {
      return true;
    }
  }

  static constexpr std::array<std::string_view, 4> kTokens = {
      "meta", "anyconnect", "nordlynx", "tun",
  };
  for (std::string_view token : kTokens) {
    if (detail::ContainsToken(lower_name, token) ||
        detail::ContainsToken(lower_desc, token)) {
      return true;
    }
  }

  static constexpr std::array<std::string_view, 6> kPrefixes = {
      "utun", "tun", "tap", "wg", "feth", "ppp",
  };
  for (std::string_view prefix : kPrefixes) {
    if (detail::StartsWithIgnoreCase(lower_name, prefix)) {
      return true;
    }
  }

  return false;
}

inline NetworkInterfaceTier ClassifyLocalInterface(
    const LocalInterfaceCandidate& iface) {
  if (IsFakeIpOrBenchmarkIpv4(iface.address) || iface.is_tunnel_or_virtual_type ||
      iface.is_point_to_point ||
      IsKnownTunOrProxyAdapterName(iface.name, iface.description)) {
    return NetworkInterfaceTier::TunOrProxy;
  }
  if (iface.is_hardware) {
    if (iface.is_wired) return NetworkInterfaceTier::PhysicalWired;
    if (iface.is_wireless) return NetworkInterfaceTier::PhysicalWireless;
    return NetworkInterfaceTier::PhysicalOther;
  }
  return NetworkInterfaceTier::VirtualOther;
}

inline LocalAddressSelection SelectOrderedLocalAddresses(
    const std::vector<LocalInterfaceCandidate>& candidates) {
  LocalAddressSelection selection;
  bool has_unscoped = false;
  for (const auto& candidate : candidates) {
    if (candidate.address.empty()) continue;
    if (!(candidate.is_ipv6 && candidate.is_link_local)) {
      has_unscoped = true;
      break;
    }
  }

  std::vector<LocalInterfaceCandidate> unscoped;
  unscoped.reserve(candidates.size());
  bool has_physical = false;
  bool has_non_fake = false;
  for (const auto& candidate : candidates) {
    if (candidate.address.empty()) continue;
    if (has_unscoped && candidate.is_ipv6 && candidate.is_link_local) {
      ++selection.excluded_link_local;
      continue;
    }
    const auto tier = ClassifyLocalInterface(candidate);
    if (tier == NetworkInterfaceTier::PhysicalWired ||
        tier == NetworkInterfaceTier::PhysicalWireless ||
        tier == NetworkInterfaceTier::PhysicalOther) {
      has_physical = true;
    }
    if (!IsFakeIpOrBenchmarkIpv4(candidate.address)) {
      has_non_fake = true;
    }
    unscoped.push_back(candidate);
  }

  std::vector<LocalInterfaceCandidate> retained;
  retained.reserve(unscoped.size());
  for (const auto& candidate : unscoped) {
    const auto tier = ClassifyLocalInterface(candidate);
    if ((has_physical && tier == NetworkInterfaceTier::TunOrProxy) ||
        (has_non_fake && IsFakeIpOrBenchmarkIpv4(candidate.address))) {
      ++selection.excluded_tun_or_proxy;
      continue;
    }
    retained.push_back(candidate);
  }

  std::stable_sort(retained.begin(), retained.end(),
                   [](const LocalInterfaceCandidate& a,
                      const LocalInterfaceCandidate& b) {
                     const auto tier_a =
                         static_cast<uint8_t>(ClassifyLocalInterface(a));
                     const auto tier_b =
                         static_cast<uint8_t>(ClassifyLocalInterface(b));
                     if (tier_a != tier_b) return tier_a < tier_b;
                     const bool fake_a = IsFakeIpOrBenchmarkIpv4(a.address);
                     const bool fake_b = IsFakeIpOrBenchmarkIpv4(b.address);
                     if (fake_a != fake_b) return !fake_a;
                     return false;
                   });

  std::unordered_set<std::string> seen;
  for (const auto& candidate : retained) {
    if (seen.insert(candidate.address).second) {
      selection.addresses.push_back(candidate.address);
    }
  }

  return selection;
}

}  // namespace minirtc

#endif  // _NETWORK_INTERFACE_POLICY_H_
