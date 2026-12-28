#ifndef _LAN_LOW_LATENCY_POLICY_H_
#define _LAN_LOW_LATENCY_POLICY_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

#include "api/units/data_rate.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"

namespace minirtc {

// Conservative policy for relaxing pacing bursts on verified healthy, low-RTT
// host-to-host UDP LAN paths while preserving immediate fallback on congestion,
// packet loss, RTT growth, or route changes.
class LanLowLatencyPolicy {
 public:
  static constexpr webrtc::TimeDelta kEnterMaxRtt =
      webrtc::TimeDelta::Millis(10);
  static constexpr webrtc::TimeDelta kExitMaxRtt =
      webrtc::TimeDelta::Millis(15);
  static constexpr webrtc::TimeDelta kCooldownAfterFallback =
      webrtc::TimeDelta::Seconds(2);
  // Allow four 250 ms feedback intervals before returning to normal pacing.
  static constexpr webrtc::TimeDelta kMaxFeedbackAge =
      webrtc::TimeDelta::Seconds(1);
  static constexpr webrtc::TimeDelta kMaxAtoOvershootTolerance =
      webrtc::TimeDelta::Millis(2);
  static constexpr webrtc::DataRate kMinPacingRate =
      webrtc::DataRate::BitsPerSec(100'000'000);
  static constexpr webrtc::DataSize kMaxBurstSize =
      webrtc::DataSize::Bytes(256 * 1000);
  static constexpr webrtc::TimeDelta kMaxHoldBackWindow =
      webrtc::TimeDelta::Millis(1);
  static constexpr webrtc::TimeDelta kDefaultMaxHoldBackWindow =
      webrtc::TimeDelta::Millis(5);
  static constexpr double kMinEncodingRateRatio = 0.99;

  struct Input {
    webrtc::Timestamp at_time = webrtc::Timestamp::MinusInfinity();
    bool relay_path = false;
    bool host_direct_path = false;
    bool first_feedback_received = false;
    webrtc::TimeDelta round_trip_time = webrtc::TimeDelta::PlusInfinity();
    bool rtt_above_limit = false;
    bool overusing = false;
    bool loss_decreasing = false;
    uint8_t fraction_loss = 0;
    int recent_settled_lost = 0;
    double encoding_rate_ratio = 1.0;
  };

  bool active() const { return active_; }

  void Reset() {
    active_ = false;
    cooldown_until_ = webrtc::Timestamp::MinusInfinity();
  }

  // Returns true when active() transitions between enabled and disabled.
  bool Evaluate(const Input& in, const char** transition_reason = nullptr) {
    const bool path_ok = in.host_direct_path && !in.relay_path;
    const bool feedback_ok = in.first_feedback_received &&
                             in.round_trip_time.IsFinite() &&
                             in.round_trip_time >= webrtc::TimeDelta::Zero() &&
                             !in.rtt_above_limit;
    const bool healthy = !in.overusing && !in.loss_decreasing &&
                         in.fraction_loss == 0 && in.recent_settled_lost == 0 &&
                         in.encoding_rate_ratio >= kMinEncodingRateRatio;

    if (active_) {
      if (path_ok && feedback_ok && healthy &&
          in.round_trip_time <= kExitMaxRtt) {
        return false;
      }
      active_ = false;
      if (path_ok && in.at_time.IsFinite()) {
        cooldown_until_ = in.at_time + kCooldownAfterFallback;
      }
      if (transition_reason) {
        if (!path_ok) {
          *transition_reason = "route_not_host_direct";
        } else if (in.overusing) {
          *transition_reason = "delay_overuse";
        } else if (in.fraction_loss > 0 || in.recent_settled_lost > 0) {
          *transition_reason = "packet_loss";
        } else if (in.loss_decreasing) {
          *transition_reason = "loss_based_decrease";
        } else if (in.encoding_rate_ratio < kMinEncodingRateRatio) {
          *transition_reason = "cwnd_pushback";
        } else if (!in.round_trip_time.IsFinite()) {
          *transition_reason = "wire_rtt_unavailable";
        } else {
          *transition_reason = "rtt_exceeded";
        }
      }
      return true;
    }

    const bool cooldown_expired =
        cooldown_until_.IsMinusInfinity() ||
        (in.at_time.IsFinite() && in.at_time >= cooldown_until_);
    if (path_ok && feedback_ok && healthy &&
        in.round_trip_time <= kEnterMaxRtt && cooldown_expired) {
      active_ = true;
      if (transition_reason) {
        *transition_reason = "healthy_host_direct_lan";
      }
      return true;
    }
    return false;
  }

  static webrtc::DataRate ComputePacingRate(webrtc::DataRate target_rate,
                                            float default_multiplier,
                                            bool lan_direct_active) {
    const webrtc::DataRate standard = target_rate * default_multiplier;
    if (!lan_direct_active || target_rate <= webrtc::DataRate::Zero()) {
      return standard;
    }
    return std::max(standard, kMinPacingRate);
  }

  // Deduct the receiver's reported feedback hold time (RFC 8888 ATO) from
  // feedback_rtt so batching delays on the receiver do not inflate wire RTT.
  // Missing or inconsistent timing cannot qualify a path for LAN pacing.
  static webrtc::TimeDelta ComputeWireRtt(
      webrtc::TimeDelta feedback_rtt, webrtc::TimeDelta arrival_time_offset) {
    if (!feedback_rtt.IsFinite() || feedback_rtt < webrtc::TimeDelta::Zero() ||
        !arrival_time_offset.IsFinite() ||
        arrival_time_offset < webrtc::TimeDelta::Zero() ||
        arrival_time_offset - feedback_rtt > kMaxAtoOvershootTolerance) {
      return webrtc::TimeDelta::PlusInfinity();
    }
    return std::max(webrtc::TimeDelta::Zero(),
                    feedback_rtt - arrival_time_offset);
  }

  // Address eligibility filter. The selected ICE pair also needs an on-link route.
  // - IPv4: both in RFC 1918 private, link-local (169.254/16), or loopback
  //   (excludes public IPv4 and 100.64/10 CGNAT/overlay ranges).
  // - IPv6: both IPv4-mapped LAN, both local-scope (::1, fe80::/10, fc00::/7),
  //   or unicast addresses sharing a nonzero /64, even outside 2000::/3.
  static bool IsLanAddressPair(std::string_view local_ip,
                               std::string_view remote_ip) {
    local_ip = StripHostDecorations(local_ip);
    remote_ip = StripHostDecorations(remote_ip);
    std::array<uint8_t, 4> local_v4{};
    std::array<uint8_t, 4> remote_v4{};
    if (ParseIpv4(local_ip, &local_v4) && ParseIpv4(remote_ip, &remote_v4)) {
      return IsLanIpv4(local_v4) && IsLanIpv4(remote_v4);
    }
    std::array<uint8_t, 16> local_v6{};
    std::array<uint8_t, 16> remote_v6{};
    if (ParseIpv6(local_ip, &local_v6) && ParseIpv6(remote_ip, &remote_v6)) {
      return IsLanIpv6Pair(local_v6, remote_v6);
    }
    return false;
  }

 private:
  static std::string_view StripHostDecorations(std::string_view ip) {
    if (ip.size() >= 2 && ip.front() == '[' && ip.back() == ']') {
      ip = ip.substr(1, ip.size() - 2);
    }
    const size_t zone = ip.find('%');
    if (zone != std::string_view::npos) {
      ip = ip.substr(0, zone);
    }
    return ip;
  }

  static bool ParseIpv4(std::string_view text, std::array<uint8_t, 4>* out) {
    if (text.empty()) return false;
    size_t pos = 0;
    for (int part = 0; part < 4; ++part) {
      if (part > 0) {
        if (pos >= text.size() || text[pos] != '.') return false;
        ++pos;
      }
      if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') {
        return false;
      }
      int value = 0;
      int digits = 0;
      while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        value = value * 10 + (text[pos] - '0');
        if (++digits > 3 || value > 255) return false;
        ++pos;
      }
      (*out)[static_cast<size_t>(part)] = static_cast<uint8_t>(value);
    }
    return pos == text.size();
  }

  static bool ParseIpv6(std::string_view text, std::array<uint8_t, 16>* out) {
    if (text.size() < 2) return false;
    std::array<uint16_t, 8> head{};
    std::array<uint16_t, 8> tail{};
    size_t head_count = 0;
    size_t tail_count = 0;
    bool seen_double_colon = false;
    size_t pos = 0;

    if (text[0] == ':') {
      if (text[1] != ':') return false;
      seen_double_colon = true;
      pos = 2;
    }

    while (pos < text.size()) {
      // Check for an embedded IPv4 suffix (e.g. ::ffff:192.168.1.10).
      const size_t next_colon = text.find(':', pos);
      const std::string_view token = next_colon == std::string_view::npos
                                         ? text.substr(pos)
                                         : text.substr(pos, next_colon - pos);
      if (token.find('.') != std::string_view::npos) {
        if (next_colon != std::string_view::npos) return false;
        std::array<uint8_t, 4> v4{};
        if (!ParseIpv4(token, &v4)) return false;
        const uint16_t hi =
            static_cast<uint16_t>((static_cast<uint16_t>(v4[0]) << 8) | v4[1]);
        const uint16_t lo =
            static_cast<uint16_t>((static_cast<uint16_t>(v4[2]) << 8) | v4[3]);
        if (head_count + tail_count + 2 > 8) return false;
        if (seen_double_colon) {
          tail[tail_count++] = hi;
          tail[tail_count++] = lo;
        } else {
          head[head_count++] = hi;
          head[head_count++] = lo;
        }
        pos = text.size();
        break;
      }

      if (token.empty() || token.size() > 4) return false;
      uint16_t value = 0;
      for (char ch : token) {
        uint16_t nibble = 0;
        if (ch >= '0' && ch <= '9') {
          nibble = static_cast<uint16_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
          nibble = static_cast<uint16_t>(10 + (ch - 'a'));
        } else if (ch >= 'A' && ch <= 'F') {
          nibble = static_cast<uint16_t>(10 + (ch - 'A'));
        } else {
          return false;
        }
        value = static_cast<uint16_t>((value << 4) | nibble);
      }
      if (head_count + tail_count + 1 > 8) return false;
      if (seen_double_colon) {
        tail[tail_count++] = value;
      } else {
        head[head_count++] = value;
      }

      if (next_colon == std::string_view::npos) {
        pos = text.size();
        break;
      }
      pos = next_colon + 1;
      if (pos >= text.size()) return false;  // Trailing single ':'.
      if (text[pos] == ':') {
        if (seen_double_colon) return false;
        seen_double_colon = true;
        ++pos;
      }
    }

    if (!seen_double_colon) {
      if (head_count != 8) return false;
    } else if (head_count + tail_count >= 8) {
      return false;
    }

    out->fill(0);
    for (size_t i = 0; i < head_count; ++i) {
      (*out)[i * 2] = static_cast<uint8_t>(head[i] >> 8);
      (*out)[i * 2 + 1] = static_cast<uint8_t>(head[i] & 0xFF);
    }
    const size_t tail_start = 8 - tail_count;
    for (size_t i = 0; i < tail_count; ++i) {
      (*out)[(tail_start + i) * 2] = static_cast<uint8_t>(tail[i] >> 8);
      (*out)[(tail_start + i) * 2 + 1] = static_cast<uint8_t>(tail[i] & 0xFF);
    }
    return true;
  }

  static bool IsLanIpv4(const std::array<uint8_t, 4>& ip) {
    if (ip[0] == 10 || ip[0] == 127) return true;
    if (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) return true;
    if (ip[0] == 192 && ip[1] == 168) return true;
    if (ip[0] == 169 && ip[1] == 254) return true;
    return false;
  }

  static bool IsIpv4MappedIpv6(const std::array<uint8_t, 16>& ip) {
    for (size_t i = 0; i < 10; ++i) {
      if (ip[i] != 0) return false;
    }
    return ip[10] == 0xFF && ip[11] == 0xFF;
  }

  static bool IsLocalScopeIpv6(const std::array<uint8_t, 16>& ip) {
    // Loopback (::1)
    bool loopback = ip[15] == 1;
    for (size_t i = 0; i < 15 && loopback; ++i) {
      if (ip[i] != 0) loopback = false;
    }
    if (loopback) return true;
    // Link-local (fe80::/10)
    if (ip[0] == 0xFE && (ip[1] & 0xC0) == 0x80) return true;
    // Unique local address (fc00::/7)
    if ((ip[0] & 0xFE) == 0xFC) return true;
    return false;
  }

  static bool IsLanIpv6Pair(const std::array<uint8_t, 16>& local,
                            const std::array<uint8_t, 16>& remote) {
    if (IsIpv4MappedIpv6(local) && IsIpv4MappedIpv6(remote)) {
      const std::array<uint8_t, 4> local_v4{local[12], local[13], local[14],
                                            local[15]};
      const std::array<uint8_t, 4> remote_v4{remote[12], remote[13], remote[14],
                                             remote[15]};
      return IsLanIpv4(local_v4) && IsLanIpv4(remote_v4);
    }
    if (IsLocalScopeIpv6(local) && IsLocalScopeIpv6(remote)) {
      return true;
    }
    // Exclude multicast and ::/64 from the prefix match. The latter includes
    // ::, ::1 and IPv4-mapped addresses, which must not bypass the rules above.
    const auto prefix_end = local.begin() + 8;
    return local[0] != 0xFF &&
           std::equal(local.begin(), prefix_end, remote.begin()) &&
           std::any_of(local.begin(), prefix_end,
                       [](uint8_t byte) { return byte != 0; });
  }

  bool active_ = false;
  webrtc::Timestamp cooldown_until_ = webrtc::Timestamp::MinusInfinity();
};

}  // namespace minirtc

#endif  // _LAN_LOW_LATENCY_POLICY_H_
