#ifndef _LAN_LOW_LATENCY_POLICY_H_
#define _LAN_LOW_LATENCY_POLICY_H_

#include <algorithm>
#include <cstdint>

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

 private:
  bool active_ = false;
  webrtc::Timestamp cooldown_until_ = webrtc::Timestamp::MinusInfinity();
};

}  // namespace minirtc

#endif  // _LAN_LOW_LATENCY_POLICY_H_
