// c++ -std=c++17 -Isrc/common -Isrc/ice tests/network_interface_and_proxy_test.cpp -o network_proxy_test

#include <iostream>
#include <string>
#include <vector>

#include "network_interface_policy.h"
#include "proxy_config.h"

namespace {

bool ExpectTrue(const char* name, bool value) {
  if (value) return true;
  std::cerr << "FAILED: " << name << '\n';
  return false;
}

bool ExpectEqual(const char* name, const std::string& actual,
                 const std::string& expected) {
  if (actual == expected) return true;
  std::cerr << "FAILED: " << name << " (got '" << actual << "', expected '"
            << expected << "')\n";
  return false;
}

}  // namespace

int main() {
  bool ok = true;

  // 1. Fake-IP and TUN adapter detection
  ok &= ExpectTrue("detects 198.18.0.1 Fake-IP",
                   minirtc::IsFakeIpOrBenchmarkIpv4("198.18.0.1"));
  ok &= ExpectTrue("detects 198.19.255.254 Fake-IP",
                   minirtc::IsFakeIpOrBenchmarkIpv4("198.19.255.254"));
  ok &= ExpectTrue("allows 198.20.0.1",
                   !minirtc::IsFakeIpOrBenchmarkIpv4("198.20.0.1"));
  ok &= ExpectTrue("allows LAN 192.168.1.10",
                   !minirtc::IsFakeIpOrBenchmarkIpv4("192.168.1.10"));
  ok &= ExpectTrue("detects Wintun adapter description",
                   minirtc::IsKnownTunOrProxyAdapterName(
                       "Meta", "Wintun Userspace Tunnel"));
  ok &= ExpectTrue("detects Mihomo/Clash/sing-tun adapters",
                   minirtc::IsKnownTunOrProxyAdapterName("Mihomo", "") &&
                       minirtc::IsKnownTunOrProxyAdapterName("sing-tun", ""));
  ok &= ExpectTrue(
      "does not misclassify Intel Ethernet with 'meta' absent",
      !minirtc::IsKnownTunOrProxyAdapterName(
          "Ethernet", "Intel(R) Ethernet Controller I225-V"));
  ok &= ExpectTrue("does not misclassify substring 'Metadata' as 'meta' token",
                   !minirtc::IsKnownTunOrProxyAdapterName(
                       "Ethernet", "Metadata Virtual Driver"));

  // 2. Priority ordering and TUN exclusion when physical adapters exist
  {
    std::vector<minirtc::LocalInterfaceCandidate> candidates;
    minirtc::LocalInterfaceCandidate tun;
    tun.address = "198.18.0.1";
    tun.name = "Meta";
    tun.description = "Wintun Userspace Tunnel";
    tun.is_tunnel_or_virtual_type = true;
    candidates.push_back(tun);

    minirtc::LocalInterfaceCandidate wifi;
    wifi.address = "192.168.50.88";
    wifi.name = "Wi-Fi";
    wifi.description = "Intel(R) Wi-Fi 6 AX201";
    wifi.is_hardware = true;
    wifi.is_wireless = true;
    candidates.push_back(wifi);

    minirtc::LocalInterfaceCandidate wired;
    wired.address = "192.168.50.10";
    wired.name = "Ethernet";
    wired.description = "Realtek PCIe GbE Family Controller";
    wired.is_hardware = true;
    wired.is_wired = true;
    candidates.push_back(wired);

    minirtc::LocalInterfaceCandidate link_local;
    link_local.address = "fe80::1234:5678:9abc:def0";
    link_local.name = "Ethernet";
    link_local.is_ipv6 = true;
    link_local.is_link_local = true;
    link_local.is_hardware = true;
    link_local.is_wired = true;
    candidates.push_back(link_local);

    const auto selected = minirtc::SelectOrderedLocalAddresses(candidates);
    ok &= ExpectTrue("two physical addresses retained",
                     selected.addresses.size() == 2);
    if (selected.addresses.size() == 2) {
      ok &= ExpectEqual("wired comes before Wi-Fi", selected.addresses[0],
                        "192.168.50.10");
      ok &= ExpectEqual("Wi-Fi comes second", selected.addresses[1],
                        "192.168.50.88");
    }
    ok &= ExpectTrue("excluded one TUN address",
                     selected.excluded_tun_or_proxy == 1);
    ok &= ExpectTrue("excluded one IPv6 link-local",
                     selected.excluded_link_local == 1);
  }

  // 3. Fallback when only VPN/TUN interfaces exist (no physical NIC available)
  {
    std::vector<minirtc::LocalInterfaceCandidate> candidates;
    minirtc::LocalInterfaceCandidate fake_tun;
    fake_tun.address = "198.18.0.1";
    fake_tun.name = "Clash";
    fake_tun.is_tunnel_or_virtual_type = true;
    candidates.push_back(fake_tun);

    minirtc::LocalInterfaceCandidate routed_vpn;
    routed_vpn.address = "10.8.0.2";
    routed_vpn.name = "wg0";
    routed_vpn.is_point_to_point = true;
    candidates.push_back(routed_vpn);

    const auto selected = minirtc::SelectOrderedLocalAddresses(candidates);
    ok &= ExpectTrue("VPN-only retains non-Fake-IP routed address",
                     selected.addresses.size() == 1);
    ok &= ExpectTrue("VPN-only excludes Fake-IP address",
                     selected.excluded_tun_or_proxy == 1);
    if (selected.addresses.size() == 1) {
      ok &= ExpectEqual("routed VPN address retained", selected.addresses[0],
                        "10.8.0.2");
    }

    std::vector<minirtc::LocalInterfaceCandidate> fake_only{fake_tun};
    const auto fallback_only = minirtc::SelectOrderedLocalAddresses(fake_only);
    ok &= ExpectTrue("Fake-IP-only host retains fallback address",
                     fallback_only.addresses.size() == 1 &&
                         fallback_only.excluded_tun_or_proxy == 0);
    if (fallback_only.addresses.size() == 1) {
      ok &= ExpectEqual("Fake-IP-only fallback keeps 198.18.0.1",
                        fallback_only.addresses[0], "198.18.0.1");
    }
  }

  // 4. Proxy validation and URI/SOCKS5 wire framing
  {
    minirtc::ProxyConfig cfg;
    ok &= ExpectTrue("rejects empty host for HTTP proxy",
                     !minirtc::ValidateProxyConfig(minirtc::ProxyType::Http, "",
                                                   7890, "", "", &cfg));
    ok &= ExpectTrue("rejects out-of-range port",
                     !minirtc::ValidateProxyConfig(minirtc::ProxyType::Socks5,
                                                   "127.0.0.1", 70000, "", "",
                                                   &cfg));
    ok &= ExpectTrue("rejects CRLF injection in username",
                     !minirtc::ValidateProxyConfig(minirtc::ProxyType::Http,
                                                   "127.0.0.1", 7890, "u\r\n",
                                                   "p", &cfg));
    ok &= ExpectTrue("accepts IPv6 proxy host with brackets",
                     minirtc::ValidateProxyConfig(minirtc::ProxyType::Http,
                                                  " [::1] ", 7890, "user",
                                                  "pass", &cfg));
    ok &= ExpectEqual("normalizes bracketed host", cfg.host, "::1");
    ok &= ExpectEqual("builds bracketed HTTP proxy URI",
                      minirtc::BuildHttpProxyUri(cfg), "http://[::1]:7890");

    const auto greeting = minirtc::BuildSocks5Greeting(true);
    ok &= ExpectTrue("SOCKS5 auth greeting framing",
                     greeting == std::vector<uint8_t>{0x05, 0x02, 0x00, 0x02});
    const auto auth = minirtc::BuildSocks5UserPassAuth("ab", "xyz");
    ok &= ExpectTrue("SOCKS5 RFC 1929 auth framing",
                     auth == std::vector<uint8_t>{0x01, 0x02, 'a', 'b', 0x03,
                                                  'x', 'y', 'z'});
    const auto connect_v4 =
        minirtc::BuildSocks5ConnectRequest("1.2.3.4", 9099);
    ok &= ExpectTrue(
        "SOCKS5 IPv4 CONNECT framing",
        connect_v4 == std::vector<uint8_t>{0x05, 0x01, 0x00, 0x01, 1, 2, 3, 4,
                                           0x23, 0x8b});
    const auto connect_domain =
        minirtc::BuildSocks5ConnectRequest("api.crossdesk.cn", 443);
    ok &= ExpectTrue("SOCKS5 domain CONNECT framing",
                     connect_domain.size() == 7 + 16 &&
                         connect_domain[3] == 0x03 && connect_domain[4] == 16);

    std::string host;
    uint16_t port = 0;
    ok &= ExpectTrue(
        "parses HTTP CONNECT IPv6 target",
        minirtc::ParseHttpConnectTarget("CONNECT [2001:db8::1]:9099 HTTP/1.1",
                                        host, port) &&
            host == "2001:db8::1" && port == 9099);
    ok &= ExpectEqual("Base64Encode matches RFC 4648",
                      minirtc::Base64Encode("minirtc:secret"),
                      "bWluaXJ0YzpzZWNyZXQ=");
  }

  return ok ? 0 : 1;
}
