#ifndef _CONGESTION_CONTROL_H_
#define _CONGESTION_CONTROL_H_

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>

#include "acknowledged_bitrate_estimator_interface.h"
#include "alr_detector.h"
#include "api/transport/network_control.h"
#include "api/transport/network_types.h"
#include "bitrate_limits.h"
#include "delay_based_bwe.h"
#include "delivery_rate_limiter.h"
#include "packet_loss_tracker.h"
#include "probe_bitrate_estimator.h"
#include "probe_controller.h"
#include "send_side_bandwidth_estimation.h"

namespace minirtc {

using namespace webrtc;

class CongestionControl {
 public:
  explicit CongestionControl(StartingBitrates starting_bitrates = {},
                             bool disable_receiver_padding_probing = true,
                             RelayQosConfig relay_config =
                                 RelayQosConfig::FromEnvironment(),
                             int max_network_bps = kDefaultMaxNetworkBitrateBps);
  ~CongestionControl();

 public:
  NetworkControlUpdate OnNetworkAvailability(NetworkAvailability msg);

  NetworkControlUpdate OnProcessInterval(ProcessInterval msg);

  NetworkControlUpdate OnTransportPacketsFeedback(
      TransportPacketsFeedback report);

  void OnSentPacket(size_t bytes_sent, Timestamp at_time,
                    int probe_cluster_id = PacedPacketInfo::kNotAProbe,
                    bool is_video = false,
                    DataSize data_in_flight = DataSize::Zero(),
                    bool is_keyframe = false);

  void HoldProbesUntil(Timestamp until) {
    probe_controller_->HoldProbesUntil(until);
  }
  std::vector<ProbeClusterConfig> RequestManualProbe(Timestamp at_time) {
    return probe_controller_->RequestManualProbe(at_time);
  }
  void OnProbeCompleted(int cluster_id, int sent_packets, Timestamp at_time);
  void OnProbeAborted(int cluster_id, Timestamp at_time, const char* reason);
  void OnVideoSendPaused(bool paused, Timestamp at_time);
  void SetMaxTotalAllocatedBitrate(DataRate bitrate);
  PacerConfig GetPacingRates(Timestamp at_time) const;
  // Read on the controller queue before posting an encoder allocation.
  std::optional<DataRate> VideoResumeLimit(Timestamp at_time) const;

  NetworkControlUpdate SetRelayPath(bool relay_path, Timestamp at_time,
                                    bool route_changed = false);

  bool IsPacerLimited() const { return pacer_limited_; }

  bool IsOverusing() const {
    return delay_based_bwe_->last_state() == BandwidthUsage::kBwOverusing;
  }

  void MaybeTriggerOnNetworkChanged(NetworkControlUpdate* update,
                                    Timestamp at_time);

 private:
  void ClampConstraints();
  std::vector<ProbeClusterConfig> ResetConstraints(
      TargetRateConstraints new_constraints);
  void UpdatePacketLoss(Timestamp at_time);
  void ResetDirectFeedback();
  void UpdatePacerDemand(const ProcessInterval& msg);
  std::optional<int64_t> ApplicationLimitedStart() const;

 private:
  const RelayQosConfig relay_config_;
  const bool wait_for_video_;
  const std::unique_ptr<ProbeController> probe_controller_;

  std::unique_ptr<SendSideBandwidthEstimation> bandwidth_estimation_;
  std::unique_ptr<AlrDetector> alr_detector_;
  std::unique_ptr<ProbeBitrateEstimator> probe_bitrate_estimator_;
  std::unique_ptr<DelayBasedBwe> delay_based_bwe_;
  std::unique_ptr<AcknowledgedBitrateEstimatorInterface>
      acknowledged_bitrate_estimator_;

  std::optional<TargetRateConstraints> initial_constraints_;
  StartingBitrates starting_bitrates_;

  DataRate min_target_rate_ = DataRate::Zero();
  DataRate min_data_rate_ = DataRate::Zero();
  DataRate max_data_rate_ = DataRate::PlusInfinity();
  std::optional<DataRate> starting_rate_;

  Timestamp next_loss_update_ = Timestamp::MinusInfinity();
  int lost_packets_since_last_loss_update_ = 0;
  int expected_packets_since_last_loss_update_ = 0;
  PacketLossTracker loss_tracker_;

  struct PendingProbe {
    int id;
    DataRate bitrate;
  };
  std::optional<PendingProbe> pending_relay_probe_;

  std::deque<int64_t> feedback_max_rtts_;

  DataRate last_loss_based_target_rate_;
  DataRate last_pushback_target_rate_ = DataRate::Zero();
  DataRate last_stable_target_rate_ = DataRate::Zero();
  LossBasedState last_loss_base_state_ = LossBasedState::kDelayBasedEstimate;

  uint8_t last_estimated_fraction_loss_ = 0;
  Timestamp burst_hold_until_ = Timestamp::MinusInfinity();
  Timestamp backlog_since_ = Timestamp::MinusInfinity();
  Timestamp pacer_limited_until_ = Timestamp::MinusInfinity();
  bool pacer_limited_ = false;
  Timestamp alr_queue_until_ = Timestamp::MinusInfinity();
  DeliveryRateLimiter delivery_limiter_;
  DataRate alr_pacing_limit_ = DataRate::PlusInfinity();
  bool burst_hold_active_ = false;
  TimeDelta last_estimated_round_trip_time_ = TimeDelta::PlusInfinity();
  Timestamp last_feedback_time_ = Timestamp::MinusInfinity();
  TimeDelta last_wire_rtt_ = TimeDelta::PlusInfinity();
  TimeDelta direct_min_rtt_ = TimeDelta::PlusInfinity();
  Timestamp clean_direct_since_ = Timestamp::MinusInfinity();
  Timestamp last_video_send_ = Timestamp::MinusInfinity();
  Timestamp resume_until_ = Timestamp::MinusInfinity();
  Timestamp first_video_send_ = Timestamp::MinusInfinity();

  bool previously_in_alr_ = false;
  bool last_reported_in_alr_ = false;
  bool relay_path_ = false;
  std::optional<BandwidthLimitedCause> last_probe_limited_cause_;
  Timestamp last_diagnostic_time_ = Timestamp::MinusInfinity();
  DataSize outstanding_data_ = DataSize::Zero();
  std::optional<DataSize> current_data_window_;
  double encoding_rate_ratio_ = 1.0;
};
}  // namespace minirtc

#endif
