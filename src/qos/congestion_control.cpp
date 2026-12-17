#include "congestion_control.h"

#include <algorithm>
#include <numeric>
#include <vector>

#include "bitrate_limits.h"
#include "log.h"
#include "pacing_controller.h"

namespace minirtc {
namespace {
constexpr int64_t kLossUpdateInterval = 1000;
constexpr TimeDelta kDirectFeedbackTimeout = TimeDelta::Seconds(1);
constexpr TimeDelta kDirectRecoveryWindow = TimeDelta::Seconds(1);
constexpr TimeDelta kDirectRttHeadroom = TimeDelta::Millis(15);
constexpr TimeDelta kLowQueueDelay = TimeDelta::Millis(5);
constexpr TimeDelta kDirectMaxRtt = TimeDelta::Millis(250);
constexpr TimeDelta kVideoIdleThreshold = TimeDelta::Millis(1500);
constexpr TimeDelta kResumeFeedbackWindow = TimeDelta::Millis(250);
constexpr DataRate kRefreshAllowance = DataRate::KilobitsPerSec(1500);

// Pacing-rate relative to our target send rate.
// Multiplicative factor that is applied to the target bitrate to calculate
// the number of bytes that can be transmitted per interval.
// Increasing this factor will result in lower delays in cases of bitrate
// overshoots from the encoder.
constexpr float kDefaultPaceMultiplier = 2.5f;

}  // namespace

BandwidthLimitedCause GetBandwidthLimitedCause(LossBasedState loss_based_state,
                                               bool is_rtt_above_limit,
                                               BandwidthUsage bandwidth_usage) {
  if (bandwidth_usage == BandwidthUsage::kBwOverusing ||
      bandwidth_usage == BandwidthUsage::kBwUnderusing) {
    return BandwidthLimitedCause::kDelayBasedLimitedDelayIncreased;
  } else if (is_rtt_above_limit) {
    return BandwidthLimitedCause::kRttBasedBackOffHighRtt;
  }
  switch (loss_based_state) {
    case LossBasedState::kDecreasing:
      // Probes may not be sent in this state.
      return BandwidthLimitedCause::kLossLimitedBwe;
    case webrtc::LossBasedState::kIncreaseUsingPadding:
      // Probes may not be sent in this state.
      return BandwidthLimitedCause::kLossLimitedBwe;
    case LossBasedState::kIncreasing:
      // Probes may be sent in this state.
      return BandwidthLimitedCause::kLossLimitedBweIncreasing;
    case LossBasedState::kDelayBasedEstimate:
      return BandwidthLimitedCause::kDelayBasedLimited;
    default:
      return BandwidthLimitedCause::kLossLimitedBwe;
  }
}

CongestionControl::CongestionControl(StartingBitrates starting_bitrates,
                                     bool disable_receiver_padding_probing,
                                     RelayQosConfig relay_config, int max_network_bps)
    : relay_config_(relay_config),
      wait_for_video_(disable_receiver_padding_probing),
      probe_controller_(new ProbeController(disable_receiver_padding_probing,
                                            relay_config)),
      bandwidth_estimation_(new SendSideBandwidthEstimation()),
      alr_detector_(new AlrDetector()),
      probe_bitrate_estimator_(new ProbeBitrateEstimator()),
      delay_based_bwe_(new DelayBasedBwe()),
      acknowledged_bitrate_estimator_(
          AcknowledgedBitrateEstimatorInterface::Create()),
      last_loss_based_target_rate_(DataRate::Zero()) {
  starting_bitrates_ = starting_bitrates;
  TargetRateConstraints constraints;
  constraints.min_data_rate = DataRate::BitsPerSec(300000);
  constraints.max_data_rate =
      DataRate::BitsPerSec(max_network_bps);
  constraints.starting_rate =
      DataRate::BitsPerSec(starting_bitrates_.direct_bps);
  initial_constraints_ = constraints;
  probe_controller_->EnablePeriodicAlrProbing(true);
}

CongestionControl::~CongestionControl() {}

NetworkControlUpdate CongestionControl::SetRelayPath(bool relay_path,
                                                     Timestamp at_time,
                                                     bool route_changed,
                                                     bool host_direct_path) {
  NetworkControlUpdate update;
  const bool normalized_host_direct = host_direct_path && !relay_path;
  if (relay_path_ == relay_path &&
      host_direct_path_ == normalized_host_direct && !route_changed) {
    return update;
  }
  relay_path_ = relay_path;
  host_direct_path_ = normalized_host_direct;
  ResetDirectFeedback();
  lan_low_latency_policy_.Reset();
  probe_controller_->SetRelayPath(relay_path);
  const DataRate start =
      DataRate::BitsPerSec(relay_path ? starting_bitrates_.relay_bps
                                      : starting_bitrates_.direct_bps);
  bandwidth_estimation_->OnRouteChange(
      relay_path ? relay_config_.loss_recovery_max_increase : 1.3);
  if (relay_path) {
    LOG_INFO("Relay QoS: probe_duration_ms={} probe_delta_ms={} "
             "loss_recovery_max_increase={} probe_settle_ms={} "
             "further_probe_scale={} startup_retries={} startup_window_ms={} "
             "continuation_observation_ms={} failed_probe_backoff_ms={}",
             relay_config_.probe_duration_ms,
             relay_config_.probe_delta_ms,
             relay_config_.loss_recovery_max_increase,
             relay_config_.probe_settle_ms, relay_config_.further_probe_scale,
             relay_config_.initial_retry_limit,
             relay_config_.initial_retry_window_ms,
             relay_config_.continuation_observation_ms,
             relay_config_.failed_probe_backoff_ms);
  }
  if (initial_constraints_) {
    initial_constraints_->starting_rate = start;
    return update;
  }

  // A new ICE path has its own capacity and timing. Never carry a relay's
  // loss/delay history or probe results onto a direct path (or vice versa).
  acknowledged_bitrate_estimator_ =
      AcknowledgedBitrateEstimatorInterface::Create();
  delay_based_bwe_ = std::make_unique<DelayBasedBwe>();
  probe_bitrate_estimator_ = std::make_unique<ProbeBitrateEstimator>();
  alr_detector_ = std::make_unique<AlrDetector>();
  probe_controller_->Reset(at_time);
  loss_tracker_.Reset(at_time);
  pending_relay_probe_.reset();
  feedback_max_rtts_.clear();
  next_loss_update_ = Timestamp::MinusInfinity();
  lost_packets_since_last_loss_update_ = 0;
  expected_packets_since_last_loss_update_ = 0;
  previously_in_alr_ = false;
  first_feedback_received_ = false;
  last_diagnostic_time_ = Timestamp::MinusInfinity();
  outstanding_data_ = DataSize::Zero();
  current_data_window_.reset();
  encoding_rate_ratio_ = 1.0;
  TargetRateConstraints constraints;
  constraints.at_time = at_time;
  constraints.min_data_rate = min_data_rate_;
  constraints.max_data_rate = max_data_rate_;
  constraints.starting_rate = start;
  update.probe_cluster_configs = ResetConstraints(constraints);
  MaybeTriggerOnNetworkChanged(&update, at_time);
  // Also publish when the new route happens to start at the previous target.
  update.pacer_config = GetPacingRates(at_time);
  LOG_INFO(
      "Congestion-control route reset: path={} host_direct={} "
      "starting_bitrate_bps={}",
      relay_path ? "relay" : "direct", host_direct_path_, start.bps());
  return update;
}

NetworkControlUpdate CongestionControl::OnNetworkAvailability(
    NetworkAvailability msg) {
  NetworkControlUpdate update;
  if (!msg.network_available) {
    pending_relay_probe_.reset();
    ResetDirectFeedback();
  }
  update.probe_cluster_configs = probe_controller_->OnNetworkAvailability(msg);
  return update;
}

void CongestionControl::UpdateStartupPacing(Timestamp now,
                                            NetworkControlUpdate* update) {
  if (!startup_pacing_limit_ || !first_video_send_.IsFinite()) return;

  // Sample the first picture before adding a probe to the same queue.
  // A sparse sender or a missing report must not block probing forever.
  const auto elapsed = now - first_video_send_;
  const auto ack = acknowledged_bitrate_estimator_->bitrate();
  const auto start = *starting_rate_;
  const auto old_limit = startup_pacing_limit_;
  const bool rising = now < burst_hold_until_ ||
      delay_based_bwe_->last_state() == BandwidthUsage::kBwOverusing;
  if (*startup_pacing_limit_ == start && ack && rising && *ack < start * 0.85) {
    // Leave the capacity estimate to GCC. Pace the large refresh at the
    // measured delivery rate while the delay detector catches up.
    startup_pacing_limit_ = std::max(min_data_rate_, *ack);
    burst_hold_until_ = std::max(burst_hold_until_, now + TimeDelta::Seconds(2));
  }
  if (elapsed >= TimeDelta::Millis(1500) ||
      (*startup_pacing_limit_ == start && (ack || elapsed >= TimeDelta::Millis(250)))) {
    probe_controller_->OnVideoPacketSent();
    // Padding has its own probe rate. Do not also send the rest of the
    // first picture at 2.5x until the probe has shown some headroom.
    if (elapsed >= TimeDelta::Millis(500) ||
        bandwidth_estimation_->target_rate() >= start * 1.25)
      startup_pacing_limit_.reset();
  }
  if (startup_pacing_limit_ != old_limit)
    update->pacer_config = GetPacingRates(now);
}

NetworkControlUpdate CongestionControl::OnProcessInterval(ProcessInterval msg) {
  NetworkControlUpdate update;
  if (msg.data_in_flight) outstanding_data_ = *msg.data_in_flight;
  probe_bitrate_estimator_->RemoveExpiredClusters(msg.at_time);
  if (initial_constraints_) {
    // Configuration has no clock until the first process tick. Using its
    // placeholder infinity would bypass startup limits and queue expiry if
    // the network became available before this tick.
    initial_constraints_->at_time = msg.at_time;
    update.probe_cluster_configs = ResetConstraints(*initial_constraints_);
    initial_constraints_.reset();
  }

  bandwidth_estimation_->UpdateEstimate(msg.at_time);
  std::optional<int64_t> start_time_ms =
      alr_detector_->GetApplicationLimitedRegionStartTime();
  // A static desktop normally updates once a second. Arm a temporary
  // pacing limit only after a missed update. Let fresh video feedback
  // release it sooner than the maximum wait for the first report.
  if (wait_for_video_ && !relay_path_ && last_video_send_.IsFinite() &&
      msg.at_time - last_video_send_ >= kVideoIdleThreshold)
    resume_until_ = msg.at_time + kResumeFeedbackWindow;

  // During inactivity an allocation change can remove the video
  // ceiling. Do not put a periodic ALR cluster at the old peak in
  // front of the first new picture.
  if (start_time_ms && resume_until_.IsFinite() && starting_rate_ &&
      bandwidth_estimation_->target_rate() >= *starting_rate_)
    start_time_ms = std::max(*start_time_ms, resume_until_.ms());
  probe_controller_->SetAlrStartTime(
      start_time_ms
          ? std::optional<Timestamp>(Timestamp::Millis(*start_time_ms))
          : std::nullopt);

  UpdateStartupPacing(msg.at_time, &update);
  // Publish the current estimate before evaluating periodic ALR probes.
  MaybeTriggerOnNetworkChanged(&update, msg.at_time);
  const bool direct_recovery =
      clean_direct_since_.IsFinite() &&
      msg.at_time - clean_direct_since_ >= kDirectRecoveryWindow &&
      msg.at_time >= last_feedback_time_ &&
      msg.at_time - last_feedback_time_ < kDirectFeedbackTimeout &&
      msg.at_time - last_video_send_ < kDirectFeedbackTimeout &&
      !loss_tracker_.recent().lost && !last_estimated_fraction_loss_ &&
      encoding_rate_ratio_ >= LanLowLatencyPolicy::kMinEncodingRateRatio;
  auto probes = probe_controller_->Process(msg.at_time, direct_recovery);
  update.probe_cluster_configs.insert(update.probe_cluster_configs.end(),
                                      probes.begin(), probes.end());

  if (msg.at_time - last_diagnostic_time_ >= TimeDelta::Seconds(1)) {
    last_diagnostic_time_ = msg.at_time;
    const auto ack = acknowledged_bitrate_estimator_->bitrate();
    const auto loss = loss_tracker_.recent();
    const auto pacing = GetPacingRates(msg.at_time);
    LOG_DEBUG("BWE state: target_bps={} ack_bps={} in_alr={} limited_cause={} "
              "settled_lost={} settled_packets={} pacing_bps={} padding_bps={} "
              "feedback={} lan_direct={}",
              last_loss_based_target_rate_.bps(), ack ? ack->bps() : 0,
              start_time_ms.has_value(),
              last_probe_limited_cause_ ? static_cast<int>(*last_probe_limited_cause_) : -1,
              loss.lost, loss.packets, pacing.data_rate().bps(),
              pacing.pad_rate().bps(), first_feedback_received_,
              lan_low_latency_policy_.active());
    probe_controller_->LogState(msg.at_time);
  }

  return update;
}

void CongestionControl::ClampConstraints() {
  min_data_rate_ = std::max(min_target_rate_, kCongestionControllerMinBitrate);
  if (max_data_rate_ < min_data_rate_) {
    LOG_WARN("max bitrate smaller than min bitrate");
    max_data_rate_ = min_data_rate_;
  }
  if (starting_rate_ && starting_rate_ < min_data_rate_) {
    LOG_WARN("start bitrate smaller than min bitrate");
    starting_rate_ = min_data_rate_;
  }
}

std::vector<ProbeClusterConfig> CongestionControl::ResetConstraints(
    TargetRateConstraints new_constraints) {
  min_target_rate_ = new_constraints.min_data_rate.value_or(DataRate::Zero());
  max_data_rate_ =
      new_constraints.max_data_rate.value_or(DataRate::PlusInfinity());
  starting_rate_ = new_constraints.starting_rate;
  ClampConstraints();
  // Do not hard-cap direct pacing to the conservative starting bitrate during
  // startup; let the default pacing multiplier drain initial keyframes smoothly
  // while congestion signals (overuse / loss) still throttle impaired links.
  startup_pacing_limit_ = std::nullopt;

  bandwidth_estimation_->SetBitrates(starting_rate_, min_data_rate_,
                                     max_data_rate_, new_constraints.at_time);

  if (starting_rate_) delay_based_bwe_->SetStartBitrate(*starting_rate_);
  delay_based_bwe_->SetMinBitrate(min_data_rate_);

  return probe_controller_->SetBitrates(
      min_data_rate_, starting_rate_.value_or(DataRate::Zero()), max_data_rate_,
      new_constraints.at_time);
}

void CongestionControl::OnSentPacket(size_t bytes_sent, Timestamp at_time,
                                     int probe_cluster_id, bool is_video,
                                     DataSize data_in_flight, bool is_keyframe) {
  outstanding_data_ = data_in_flight;
  SentPacket sent_packet;
  sent_packet.send_time = at_time;
  sent_packet.size = DataSize::Bytes(bytes_sent);
  sent_packet.data_in_flight = data_in_flight;
  bandwidth_estimation_->OnSentPacket(sent_packet);
  if (probe_cluster_id != PacedPacketInfo::kNotAProbe &&
      probe_controller_->IsProbeResultValid(probe_cluster_id)) {
    probe_controller_->OnProbeSent(probe_cluster_id, at_time);
    probe_bitrate_estimator_->OnProbePacketSent(
        probe_cluster_id, DataSize::Bytes(bytes_sent), at_time);
  }
  if (is_video) {
    last_video_send_ = at_time;
    if (!first_video_send_.IsFinite()) first_video_send_ = at_time;
    if (!startup_pacing_limit_) probe_controller_->OnVideoPacketSent();
    // Sample a slow first picture as soon as ACKs limit its pacing, or
    // after the initial probe becomes eligible. Leave fast starts alone.
    if (is_keyframe && !relay_path_ && wait_for_video_ &&
        (at_time - first_video_send_ > TimeDelta::Millis(250) ||
         (startup_pacing_limit_ && *startup_pacing_limit_ < *starting_rate_)))
      delivery_limiter_.OnKeyframePacket(at_time);
  }
  alr_detector_->OnBytesSent(bytes_sent, at_time.ms());
  acknowledged_bitrate_estimator_->SetAlr(
      alr_detector_->GetApplicationLimitedRegionStartTime().has_value());
}

void CongestionControl::OnProbeCompleted(int cluster_id, int sent_packets,
                                         Timestamp at_time) {
  if (!probe_controller_->IsProbeResultValid(cluster_id)) return;
  const auto coverage = probe_bitrate_estimator_->OnProbeCompleted(
      cluster_id, sent_packets, at_time);
  if (coverage) probe_controller_->OnProbeResult(cluster_id, *coverage);
}

void CongestionControl::OnProbeAborted(int cluster_id, Timestamp at_time,
                                       const char* reason) {
  probe_controller_->OnProbeAborted(cluster_id);
  probe_bitrate_estimator_->OnProbeAborted(cluster_id);
  if (pending_relay_probe_ && pending_relay_probe_->id == cluster_id)
    pending_relay_probe_.reset();
  LOG_DEBUG("Probe aborted: id={} at_ms={} reason={}", cluster_id, at_time.ms(),
            reason);
}

void CongestionControl::OnVideoSendPaused(bool paused, Timestamp /*at_time*/) {
  probe_controller_->OnVideoSendPaused(paused);
  if (paused) {
    pending_relay_probe_.reset();
    ResetDirectFeedback();
  }
}

void CongestionControl::ResetDirectFeedback() {
  burst_hold_until_ = Timestamp::MinusInfinity();
  alr_queue_until_ = Timestamp::MinusInfinity();
  delivery_limiter_ = {};
  alr_pacing_limit_ = DataRate::PlusInfinity();
  burst_hold_active_ = false;
  last_feedback_time_ = Timestamp::MinusInfinity();
  last_wire_rtt_ = direct_min_rtt_ = TimeDelta::PlusInfinity();
  resume_until_ = Timestamp::MinusInfinity();
  clean_direct_since_ = last_video_send_ = Timestamp::MinusInfinity();
  first_video_send_ = Timestamp::MinusInfinity();
  // A pause during the first picture invalidates its temporary ACK cap.
  // Leave a completed startup alone.
  if (startup_pacing_limit_) startup_pacing_limit_ = starting_rate_;
}

void CongestionControl::SetMaxTotalAllocatedBitrate(DataRate bitrate) {
  probe_controller_->SetMaxTotalAllocatedBitrate(bitrate);
}

void CongestionControl::UpdatePacketLoss(Timestamp at_time) {
  const auto sample =
      loss_tracker_.Advance(at_time, bandwidth_estimation_->round_trip_time());
  expected_packets_since_last_loss_update_ += sample.packets;
  lost_packets_since_last_loss_update_ += sample.lost;
  const auto recent = loss_tracker_.recent();
  probe_controller_->SetTransportLossSample(recent.packets, recent.lost);
  if (at_time >= next_loss_update_ &&
      expected_packets_since_last_loss_update_ > 0) {
    next_loss_update_ = at_time + TimeDelta::Millis(kLossUpdateInterval);
    if (lost_packets_since_last_loss_update_ > 0) {
      LOG_DEBUG("BWE settled loss: lost={} packets={} loss_grace_ms={}",
                lost_packets_since_last_loss_update_,
                expected_packets_since_last_loss_update_,
                PacketLossTracker::GracePeriod(
                    bandwidth_estimation_->round_trip_time())
                    .ms());
    }
    bandwidth_estimation_->UpdatePacketsLost(
        lost_packets_since_last_loss_update_,
        expected_packets_since_last_loss_update_, at_time);
    expected_packets_since_last_loss_update_ = 0;
    lost_packets_since_last_loss_update_ = 0;
  }
}

NetworkControlUpdate CongestionControl::OnTransportPacketsFeedback(
    TransportPacketsFeedback report) {
  if (report.packet_feedbacks.empty()) {
    // TODO(bugs.webrtc.org/10125): Design a better mechanism to safe-guard
    // against building very large network queues.
    return NetworkControlUpdate();
  }
  first_feedback_received_ = true;
  outstanding_data_ = report.data_in_flight;
  loss_tracker_.OnFeedback(report);

  TimeDelta max_feedback_rtt = TimeDelta::MinusInfinity();
  TimeDelta min_propagation_rtt = TimeDelta::PlusInfinity();
  TimeDelta min_wire_rtt = TimeDelta::PlusInfinity();
  Timestamp max_recv_time = Timestamp::MinusInfinity();

  std::vector<PacketResult> feedbacks = report.ReceivedWithSendInfo();
  for (const auto& feedback : feedbacks)
    max_recv_time = std::max(max_recv_time, feedback.receive_time);

  for (const auto& feedback : feedbacks) {
    if (!feedback.receive_time.IsFinite()) continue;
    TimeDelta feedback_rtt =
        report.feedback_time - feedback.sent_packet.send_time;
    TimeDelta min_pending_time = max_recv_time - feedback.receive_time;
    TimeDelta propagation_rtt = feedback_rtt - min_pending_time;
    max_feedback_rtt = std::max(max_feedback_rtt, feedback_rtt);
    min_propagation_rtt = std::min(min_propagation_rtt, propagation_rtt);
    min_wire_rtt = std::min(
        min_wire_rtt, LanLowLatencyPolicy::ComputeWireRtt(
                          feedback_rtt, feedback.arrival_time_offset));
  }
  const bool direct_video =
      !relay_path_ && report.feedback_time >= last_video_send_ &&
      report.feedback_time - last_video_send_ < kDirectFeedbackTimeout;
  // A refresh sent into an outage can bridge two sparse traffic windows.
  // Its missing bytes then depress the ACK rate for several seconds. Start
  // a fresh sample only on confirmed loss after ALR and a drained path.
  // Retain the loss, delay and congestion window signals across the gap.
  if (direct_video && wait_for_video_ && previously_in_alr_ &&
      last_feedback_time_.IsFinite() &&
      report.feedback_time - last_feedback_time_ >= TimeDelta::Millis(350) &&
      report.feedback_time - last_feedback_time_ < TimeDelta::Seconds(3) &&
      direct_min_rtt_.IsFinite() && min_wire_rtt.IsFinite() &&
      min_wire_rtt <= direct_min_rtt_ + kLowQueueDelay &&
      report.packet_feedbacks.size() >= 40 &&
      feedbacks.size() * 5 <= report.packet_feedbacks.size()) {
    acknowledged_bitrate_estimator_ =
        AcknowledgedBitrateEstimatorInterface::Create();
    acknowledged_bitrate_estimator_->SetAlr(
        alr_detector_->GetApplicationLimitedRegionStartTime().has_value());
  }
  const bool feedback_gap = report.feedback_time < last_feedback_time_ ||
      report.feedback_time - last_feedback_time_ >= kDirectFeedbackTimeout;
  const auto previous_wire_rtt =
      feedback_gap ? TimeDelta::PlusInfinity() : last_wire_rtt_;
  if (feedback_gap) {
    direct_min_rtt_ = TimeDelta::PlusInfinity();
    delivery_limiter_ = {};
    clean_direct_since_ = Timestamp::MinusInfinity();
  }
  last_wire_rtt_ = min_wire_rtt;
  last_feedback_time_ = report.feedback_time;

  if (max_feedback_rtt.IsFinite()) {
    feedback_max_rtts_.push_back(max_feedback_rtt.ms());
    const size_t kMaxFeedbackRttWindow = 32;
    if (feedback_max_rtts_.size() > kMaxFeedbackRttWindow)
      feedback_max_rtts_.pop_front();
    // TODO(srte): Use time since last unacknowledged packet.
    bandwidth_estimation_->UpdatePropagationRtt(report.feedback_time,
                                                min_propagation_rtt);
  }
  if (!feedback_max_rtts_.empty()) {
    const int64_t sum_rtt_ms = std::accumulate(
        feedback_max_rtts_.begin(), feedback_max_rtts_.end(), int64_t{0});
    delay_based_bwe_->OnRttUpdate(
        TimeDelta::Millis(sum_rtt_ms / feedback_max_rtts_.size()));
  }
  if (min_propagation_rtt.IsFinite()) {
    bandwidth_estimation_->UpdateRtt(min_propagation_rtt, report.feedback_time);
  }
  // Process ticks may settle pending losses, but only an actual transport
  // report refreshes the evidence required for relay probe continuation.
  probe_controller_->OnTransportFeedback(
      report.feedback_time, bandwidth_estimation_->round_trip_time());
  std::optional<int64_t> alr_start_time =
      alr_detector_->GetApplicationLimitedRegionStartTime();

  if (previously_in_alr_ && !alr_start_time.has_value()) {
    acknowledged_bitrate_estimator_->SetAlrEndedTime(report.feedback_time);
    probe_controller_->SetAlrEndedTime(report.feedback_time);
  }
  previously_in_alr_ = alr_start_time.has_value();

  const auto sorted_feedback = report.SortedByReceiveTime();
  acknowledged_bitrate_estimator_->IncomingPacketFeedbackVector(
      sorted_feedback);
  auto acknowledged_bitrate = acknowledged_bitrate_estimator_->bitrate();
  bandwidth_estimation_->SetAcknowledgedRate(acknowledged_bitrate,
                                             report.feedback_time);
  for (const auto& feedback : sorted_feedback) {
    const int id = feedback.sent_packet.pacing_info.probe_cluster_id;
    if (id != PacedPacketInfo::kNotAProbe &&
        probe_controller_->IsProbeResultValid(id)) {
      // Feedback may reach the CC queue before the successful-send task.
      // It also proves transmission, using the recorded send timestamp.
      probe_controller_->OnProbeSent(id, feedback.sent_packet.send_time);
      probe_bitrate_estimator_->HandleProbeAndEstimateBitrate(
          feedback, report.feedback_time);
    }
  }

  int probe_id = -1;
  int rejected_probe_id = -1;
  double received_fraction = 0;
  auto probe_bitrate =
      probe_bitrate_estimator_->FetchAndResetLastEstimatedBitrate(
          &probe_id, &received_fraction, &rejected_probe_id);
  if (rejected_probe_id >= 0) {
    probe_controller_->OnProbeResultRejected(rejected_probe_id);
    if (pending_relay_probe_ && pending_relay_probe_->id == rejected_probe_id)
      pending_relay_probe_.reset();
  }
  if (probe_bitrate && !probe_controller_->IsProbeResultValid(probe_id))
    probe_bitrate.reset();
  if (probe_bitrate)
    probe_controller_->OnProbeResult(probe_id, received_fraction);
  if (relay_path_ && relay_config_.probe_settle_ms > 0) {
    // Partial relay feedback is only a candidate. Adopt it after the full
    // send and sufficient actual receipts; another probe additionally waits
    // for the following loss feedback to settle.
    if (probe_bitrate &&
        (!pending_relay_probe_ || probe_id >= pending_relay_probe_->id))
      pending_relay_probe_ = PendingProbe{probe_id, *probe_bitrate};
    probe_bitrate.reset();
  }

  UpdatePacketLoss(report.feedback_time);
  int adopted_relay_probe_id = -1;
  if (pending_relay_probe_ && probe_controller_->IsProbeResultReady(
                                  pending_relay_probe_->id,
                                  report.feedback_time)) {
    probe_bitrate = pending_relay_probe_->bitrate;
    adopted_relay_probe_id = pending_relay_probe_->id;
  }
  // Upstream's lower bound protects against an incomplete low probe without
  // deferring valid estimates or requiring normal media to fill the link.
  if (probe_bitrate && acknowledged_bitrate) {
    probe_bitrate =
        std::max(*probe_bitrate, std::min(delay_based_bwe_->last_estimate(),
                                          *acknowledged_bitrate * 0.85));
  }

  NetworkControlUpdate update;

  const auto target = bandwidth_estimation_->target_rate();
  const bool below_start = starting_rate_ && target < *starting_rate_;
  // A single packet's serialization delay can put every report beyond
  // the RTT cutoff. Allow recovery up to the starting rate on longer
  // paths with a fresh baseline and very little queue growth.
  const bool long_path = min_wire_rtt > kDirectMaxRtt;
  const auto headroom =
      host_direct_path_ || long_path ? kLowQueueDelay : kDirectRttHeadroom;
  const bool low_delay = direct_video &&
      ((host_direct_path_ && min_wire_rtt <= LanLowLatencyPolicy::kExitMaxRtt) ||
       (direct_min_rtt_.IsFinite() && min_wire_rtt < kDirectFeedbackTimeout &&
        (!long_path || (wait_for_video_ && below_start)) &&
        min_wire_rtt <= direct_min_rtt_ + headroom));
  if (direct_video) direct_min_rtt_ = std::min(direct_min_rtt_, min_wire_rtt);
  const bool queue_growing = direct_video && min_wire_rtt.IsFinite() &&
      min_wire_rtt > direct_min_rtt_ + kDirectRttHeadroom;
  if (queue_growing)
    burst_hold_until_ = std::max(burst_hold_until_,
                                  report.feedback_time + TimeDelta::Millis(250));
  const bool no_pushback =
      !bandwidth_estimation_->IsRttAboveLimit() &&
      encoding_rate_ratio_ >= LanLowLatencyPolicy::kMinEncodingRateRatio &&
      (!current_data_window_ || outstanding_data_ <= *current_data_window_);
  const auto recent = loss_tracker_.recent();
  // An idle screen can retain a high estimate across a link change. Only
  // distrust that peak when ordinary packets see both queue growth and
  // settled loss. Random loss on a fast LAN alone is insufficient.
  if (queue_growing && wait_for_video_ && alr_start_time &&
      min_wire_rtt > direct_min_rtt_ * 1.4 &&
      recent.packets >= 20 && recent.lost * 50 >= recent.packets) {
    alr_queue_until_ = report.feedback_time + TimeDelta::Millis(500);
    burst_hold_until_ = std::max(burst_hold_until_, alr_queue_until_);
  }
  std::optional<DataRate> delivery_capacity;
  if (direct_video && wait_for_video_ && min_wire_rtt.IsFinite() &&
      direct_min_rtt_ < kDirectFeedbackTimeout &&
      report.feedback_time - last_video_send_ < TimeDelta::Millis(100)) {
    // On an abrupt rate cut, packets can accumulate for several reports
    // before a later receipt exposes the first sequence gap. Allow for the
    // propagation delay, one feedback interval and small frame bursts.
    const bool excess_in_flight = outstanding_data_ >= std::max(
        DataSize::Bytes(12000), target * (direct_min_rtt_ + TimeDelta::Millis(60)));
    if (report.feedback_time < resume_until_) {
      if (min_wire_rtt <= TimeDelta::Millis(40) &&
          min_wire_rtt <= direct_min_rtt_ + kLowQueueDelay &&
          sorted_feedback.size() == report.packet_feedbacks.size() &&
          DeliveryRateLimiter::StartupTrainDelivered(sorted_feedback))
        resume_until_ = report.feedback_time;
      else
        delivery_limiter_.OnRefresh(report.feedback_time);
    }
    delivery_capacity = delivery_limiter_.OnFeedback(
        report.feedback_time, sorted_feedback, report.packet_feedbacks.size(),
        min_wire_rtt - direct_min_rtt_, target, min_data_rate_,
        probe_bitrate ? std::nullopt : acknowledged_bitrate, excess_in_flight);
  }
  // Temporary pushback can expire before a long path returns feedback
  // at the reduced rate. Back off AIMD only when a queue, severe settled
  // loss and both delivery estimates independently confirm the cut.
  if (!delivery_capacity && wait_for_video_ && queue_growing && !probe_bitrate &&
      recent.packets >= 40 && recent.lost * 5 >= recent.packets &&
      acknowledged_bitrate) {
    const auto delivered = std::max(
        *acknowledged_bitrate, delivery_limiter_.PushbackLimit(report.feedback_time));
    if (delivered < target * 0.5) delivery_capacity = delivered;
  }
  const bool clean_feedback = low_delay && no_pushback &&
      feedbacks.size() == report.packet_feedbacks.size() &&
      !recent.lost && !bandwidth_estimation_->fraction_loss();
  // A delay step on a sparse desktop can turn the idle ACK rate into an
  // AIMD ceiling. Allow extra confirmation only after successive reports
  // show a level RTT at the new delay without any missing packets.
  const bool level_rtt = wait_for_video_ && previous_wire_rtt.IsFinite() &&
      min_wire_rtt.IsFinite() && direct_min_rtt_ <= kDirectMaxRtt &&
      min_wire_rtt > direct_min_rtt_ + kDirectRttHeadroom &&
      min_wire_rtt <= direct_min_rtt_ + TimeDelta::Millis(200) &&
      (min_wire_rtt - previous_wire_rtt).Abs() <= kLowQueueDelay &&
      !bandwidth_estimation_->fraction_loss() && !recent.lost &&
      feedbacks.size() == report.packet_feedbacks.size();
  const bool mild_jitter = direct_video && no_pushback &&
      (level_rtt || (min_wire_rtt <= TimeDelta::Millis(200) &&
                     min_wire_rtt <= direct_min_rtt_ + TimeDelta::Millis(60))) &&
      recent.packets >= 20 && recent.lost * 100 <= recent.packets * 8 &&
      outstanding_data_ <= std::max(DataSize::Bytes(4800),
          target * (direct_min_rtt_ + TimeDelta::Millis(60)));
  const bool clean_alr = clean_feedback &&
      bandwidth_estimation_->loss_based_state() != LossBasedState::kDecreasing;
  // Both media and feedback can arrive out of order. Require an actual
  // correction and a recent drain, even when the current RTT is high.
  // On long paths above the startup budget, insist on low delay to
  // avoid delaying backoff for another RTT when the link is saturated.
  const bool require_low_delay = !below_start && direct_min_rtt_ > kDirectMaxRtt;
  const bool reordered = direct_video && wait_for_video_ && no_pushback &&
      min_wire_rtt.IsFinite() &&
      min_wire_rtt <= direct_min_rtt_ + TimeDelta::Millis(160) &&
      recent.packets >= 12 && recent.lost * 100 <= recent.packets * 15 &&
      delivery_limiter_.ReorderingWithoutBacklog(report.feedback_time,
                                                 require_low_delay);
  if (direct_video && wait_for_video_ && probe_bitrate && *probe_bitrate < target) {
    // A late tail can revise a successful ALR probe down to a fraction
    // of the current rate. On an already constrained path, let ordinary
    // media confirm such a drop instead of adopting a single noisy probe.
    const bool delayed_tail = alr_start_time && no_pushback && below_start &&
        *probe_bitrate * 2 < target &&
        received_fraction >= 0.95 && recent.packets >= 20 && !recent.lost &&
        delay_based_bwe_->last_state() != BandwidthUsage::kBwOverusing;
    if (reordered || delayed_tail) {
      probe_controller_->OnProbeResultRejected(probe_id);
      probe_bitrate.reset();
    }
  }
  const bool sparse_screen = alr_start_time && (clean_alr || mild_jitter) &&
      acknowledged_bitrate && *acknowledged_bitrate < target * (below_start ? 0.7 : 0.5);
  // A lossless step can influence nearly a full trendline window at 30 fps.
  // Recheck the conditions on every report, even within that window.
  auto backoff_confirmation = TimeDelta::Zero();
  if (sparse_screen || reordered) {
    const bool sparse_jitter =
        (sparse_screen && level_rtt) || (reordered && alr_start_time);
    backoff_confirmation = TimeDelta::Millis(sparse_jitter ? 650 : 350);
  }
  // Only accelerate an existing delay backoff. Keep the full ACK window for
  // loss control, probing and normal growth.
  auto delay_rate = acknowledged_bitrate;
  if (delay_rate && !sorted_feedback.empty() &&
      delay_based_bwe_->last_state() == BandwidthUsage::kBwOverusing) {
    if (auto recent = acknowledged_bitrate_estimator_->PeekRate())
      delay_rate = std::min(*delay_rate, *recent);
  }
  // A new burst can already be filling a narrower link while the ACK
  // estimator still measures a mostly idle screen. Use the current train
  // for delay control only, without changing loss control or probe history.
  if (direct_video && wait_for_video_ && alr_start_time && delay_rate) {
    const auto train = delivery_limiter_.RecentDelivery(report.feedback_time);
    if (train && *train < target && *delay_rate < *train * 0.7)
      delay_rate = *train;
  }
  auto result = delay_based_bwe_->IncomingPacketFeedbackVector(
      report, delay_rate, probe_bitrate, alr_start_time.has_value(),
      backoff_confirmation);
  if (sparse_screen && level_rtt &&
      result.delay_detector_state == BandwidthUsage::kBwOverusing) {
    // Validate delivery at the new RTT before releasing a full screen burst.
    delivery_limiter_.OnRefresh(report.feedback_time);
  }

  if (delivery_capacity && !result.probe &&
      (!result.updated || result.target_bitrate > *delivery_capacity * 1.5)) {
    result.target_bitrate =
        delay_based_bwe_->TriggerOveruse(report.feedback_time, *delivery_capacity);
    result.updated = true;
    LOG_DEBUG("Media delivery backoff: capacity_bps={} target_bps={}",
              delivery_capacity->bps(), result.target_bitrate.bps());
  }
  // Preserve the recovery timer across isolated wireless losses only
  // after startup. Keep the first refresh on the strict pacing policy.
  // Recovery probes still require a settled, loss-free sample.
  const bool steady_lan = host_direct_path_ && direct_video && wait_for_video_ &&
      report.feedback_time - first_video_send_ >= kDirectRecoveryWindow &&
      no_pushback && min_wire_rtt <= TimeDelta::Millis(35) &&
      min_wire_rtt <= direct_min_rtt_ + TimeDelta::Millis(20) &&
      recent.packets >= 20 && recent.lost * 20 <= recent.packets;
  if ((!clean_feedback && !steady_lan) ||
      result.delay_detector_state != BandwidthUsage::kBwNormal) {
    clean_direct_since_ = Timestamp::MinusInfinity();
  } else if (!clean_direct_since_.IsFinite()) {
    clean_direct_since_ = report.feedback_time;
  } else if (clean_feedback && report.feedback_time < burst_hold_until_ &&
             report.feedback_time - clean_direct_since_ >= TimeDelta::Millis(200) &&
             loss_tracker_.recent().packets >= 20 && !queue_growing) {
    // A large refresh can take several seconds at the minimum rate. Restore
    // pacing headroom once a settled window and fresh feedback agree that
    // the queue drained. Loss-based rate control still limits the ramp-up.
    burst_hold_until_ = report.feedback_time;
  }

  // A short train of full-sized packets can exercise the initial rate
  // before the throughput window is full. Permit a probe, but only lift
  // the startup cap on a well received result with room to spare.
  if (startup_pacing_limit_ && *startup_pacing_limit_ == *starting_rate_ &&
      host_direct_path_ && clean_feedback &&
      min_wire_rtt <= LanLowLatencyPolicy::kEnterMaxRtt &&
      min_wire_rtt <= direct_min_rtt_ + TimeDelta::Millis(3) &&
      report.feedback_time >= burst_hold_until_ &&
      result.delay_detector_state == BandwidthUsage::kBwNormal) {
    if (result.updated && result.probe && received_fraction >= 0.95 &&
        result.target_bitrate >= *starting_rate_ * 1.25) {
      startup_pacing_limit_.reset();
    } else if (!acknowledged_bitrate &&
               DeliveryRateLimiter::StartupTrainDelivered(sorted_feedback)) {
      probe_controller_->OnVideoPacketSent();
    }
  }
  if (result.updated) {
    if (result.probe) {
      if (adopted_relay_probe_id >= 0) {
        probe_controller_->OnProbeResultAdopted(
            adopted_relay_probe_id, report.feedback_time, result.target_bitrate);
        LOG_DEBUG("Relay probe adopted: id={} bitrate_bps={}",
                  adopted_relay_probe_id, result.target_bitrate.bps());
        pending_relay_probe_.reset();
      }
      bandwidth_estimation_->SetSendBitrate(result.target_bitrate,
                                            report.feedback_time);
    }
    // Since SetSendBitrate now resets the delay-based estimate, we have to
    // call UpdateDelayBasedEstimate after SetSendBitrate.
    bandwidth_estimation_->UpdateDelayBasedEstimate(report.feedback_time,
                                                    result.target_bitrate);
  }
  // A failed padding train can outweigh several seconds of sparse desktop
  // traffic. Its loss still gates probing, pacing and LAN mode above. Do
  // not fit the sustained media loss model to that synthetic burst. Keep
  // real media carried by probes and the relay's existing recovery policy.
  if (!relay_path_) {
    auto& packets = report.packet_feedbacks;
    packets.erase(std::remove_if(packets.begin(), packets.end(),
                                 [](const PacketResult& packet) {
                                   return packet.sent_packet.probe_padding;
                                 }),
                  packets.end());
  }
  const bool clean_path = clean_feedback && clean_direct_since_.IsFinite() &&
      report.feedback_time - clean_direct_since_ >= kDirectRecoveryWindow &&
      !queue_growing && report.feedback_time >= burst_hold_until_ &&
      loss_tracker_.recent().packets >= 20;
  std::optional<DataRate> validated_probe;
  if (clean_path && result.probe && received_fraction >= 0.95 &&
      last_loss_base_state_ == LossBasedState::kIncreasing)
    validated_probe = result.target_bitrate;
  if (!report.packet_feedbacks.empty() || validated_probe) {
    const bool uncongested = direct_video && no_pushback && min_wire_rtt <= kDirectMaxRtt &&
        min_wire_rtt <= direct_min_rtt_ + kLowQueueDelay &&
        result.delay_detector_state == BandwidthUsage::kBwNormal;
    bandwidth_estimation_->UpdateLossBasedEstimator(
        report, clean_path && alr_start_time, validated_probe,
        alr_start_time.has_value(), uncongested);
  }
  Timestamp latest_send_time = Timestamp::MinusInfinity();
  DataSize non_probe_received = DataSize::Zero();
  const auto observation_start = probe_controller_->ProbeObservationStartTime();
  for (const auto& feedback : feedbacks) {
    latest_send_time = std::max(latest_send_time, feedback.sent_packet.send_time);
    if (feedback.sent_packet.send_time > observation_start &&
        feedback.sent_packet.pacing_info.probe_cluster_id ==
            PacedPacketInfo::kNotAProbe)
      non_probe_received += feedback.sent_packet.size;
  }
  probe_controller_->OnProbeHealthFeedback(
      report.feedback_time, latest_send_time, bandwidth_estimation_->target_rate(),
      queue_growing || result.delay_detector_state == BandwidthUsage::kBwOverusing,
      alr_start_time.has_value(), non_probe_received);
  if (!feedback_max_rtts_.empty()) {
    const auto window =
        TimeDelta::Millis(*std::min_element(feedback_max_rtts_.begin(),
                                            feedback_max_rtts_.end())) +
        TimeDelta::Millis(350);
    const DataSize measured = bandwidth_estimation_->target_rate() * window;
    current_data_window_ =
        std::max(DataSize::Bytes(3000),
                 current_data_window_ ? (measured + *current_data_window_) / 2
                                      : measured);
  }
  MaybeTriggerOnNetworkChanged(&update, report.feedback_time);

  if (result.recovered_from_overuse) {
    probe_controller_->SetAlrStartTime(
        alr_start_time
            ? std::optional<Timestamp>(Timestamp::Millis(*alr_start_time))
            : std::nullopt);
    auto probes = probe_controller_->RequestProbe(report.feedback_time);
    update.probe_cluster_configs.insert(update.probe_cluster_configs.end(),
                                        probes.begin(), probes.end());
  }

  return update;
}

void CongestionControl::MaybeTriggerOnNetworkChanged(
    NetworkControlUpdate* update, Timestamp at_time) {
  UpdatePacketLoss(at_time);
  uint8_t fraction_loss = bandwidth_estimation_->fraction_loss();
  TimeDelta round_trip_time = bandwidth_estimation_->round_trip_time();
  DataRate loss_based_target_rate = bandwidth_estimation_->target_rate();
  LossBasedState loss_based_state = bandwidth_estimation_->loss_based_state();
  // Apply WebRTC's congestion-window pushback to the encoder only. Pacing,
  // probing and ALR continue to use the network estimate, so a slow encoder
  // cannot become a permanent capacity ceiling.
  if (current_data_window_ && !current_data_window_->IsZero()) {
    const double fill = outstanding_data_.bytes<double>() /
                        current_data_window_->bytes<double>();
    if (fill > 1.5)
      encoding_rate_ratio_ *= 0.9;
    else if (fill > 1.0)
      encoding_rate_ratio_ *= 0.95;
    else if (fill < 0.1)
      encoding_rate_ratio_ = 1.0;
    else
      encoding_rate_ratio_ = std::min(1.0, encoding_rate_ratio_ * 1.05);
  }
  auto pushback_target_rate = std::min(
      {loss_based_target_rate, delivery_limiter_.PushbackLimit(at_time),
       std::max(min_data_rate_, loss_based_target_rate * encoding_rate_ratio_)});

  const bool in_alr =
      alr_detector_->GetApplicationLimitedRegionStartTime().has_value();
  // A periodic ALR probe has its own send rate. Defer it while ordinary
  // media shows a queue building below the current estimate.
  const auto limited_cause =
      delivery_limiter_.HoldProbes(at_time, loss_based_target_rate)
          ? BandwidthLimitedCause::kDelayBasedLimitedDelayIncreased
          : GetBandwidthLimitedCause(loss_based_state,
                                     bandwidth_estimation_->IsRttAboveLimit(),
                                     delay_based_bwe_->last_state());
  const bool cause_changed = last_probe_limited_cause_ != limited_cause;

  // The fraction reported by the loss controller lags the settled feedback.
  // Hold pacing close to the estimate through a large recovery picture, even
  // when a few clean feedback reports arrive halfway through that picture.
  const auto recent = loss_tracker_.recent();
  if (!relay_path_ && recent.packets >= 40 &&
      recent.lost * 10 >= recent.packets)
    burst_hold_until_ = at_time + TimeDelta::Seconds(2);
  const bool hold = !relay_path_ && at_time < burst_hold_until_;
  const bool hold_changed = hold != burst_hold_active_;
  burst_hold_active_ = hold;
  // Pace a refresh against the observed delivery rate while the GCC
  // estimate is stale. A sparse ACK rate is not a capacity measurement:
  // allow for a refresh burst and leave the BWE untouched.
  const DataRate old_limit = alr_pacing_limit_;
  alr_pacing_limit_ = DataRate::PlusInfinity();
  if (hold && in_alr && at_time < alr_queue_until_ && starting_rate_) {
    const auto ack = acknowledged_bitrate_estimator_->bitrate();
    if (ack && *ack * 2 < loss_based_target_rate &&
        loss_based_target_rate > *starting_rate_)
      alr_pacing_limit_ = std::max(*starting_rate_, *ack * 1.25);
  }

  if (auto resume = VideoResumeLimit(at_time))
    alr_pacing_limit_ = std::min(alr_pacing_limit_, *resume);
  // Sending the first part of a refresh can end ALR. Keep the limit long
  // enough to see feedback from that picture, then retire the sample.
  if (!relay_path_ && wait_for_video_ && in_alr && last_video_send_.IsFinite() &&
      direct_min_rtt_.IsFinite() && last_wire_rtt_.IsFinite() &&
      at_time >= last_feedback_time_ &&
      at_time - last_feedback_time_ < kDirectFeedbackTimeout) {
    const auto queue_delay = last_wire_rtt_ - direct_min_rtt_;
    if (recent.packets >= 20 && (recent.lost || queue_delay <= kDirectRttHeadroom))
      delivery_limiter_.OnRefresh(at_time);

    // When an idle screen starts moving, a queue can grow for a full
    // RTT before we see loss. Outside low-latency LAN mode, pace a
    // high estimate against the startup budget as soon as this happens.
    // Allow at least twice the sparse ACK rate while it catches up.
    const bool lossy = recent.packets >= 20 && recent.lost * 50 >= recent.packets;
    const bool untested = starting_rate_ &&
        loss_based_target_rate > *starting_rate_ * 2 &&
        !lan_low_latency_policy_.active() && queue_delay > kLowQueueDelay;
    if (starting_rate_ &&
        (lossy || untested || queue_delay > TimeDelta::Millis(35))) {
      const auto ack = acknowledged_bitrate_estimator_->bitrate();
      if (ack && *ack * 4 < loss_based_target_rate &&
          (untested || *ack * 5 < *starting_rate_ || recent.lost ||
           delivery_limiter_.ReorderingWithoutBacklog(at_time))) {
        const auto allowance = untested && !lossy
                                   ? *starting_rate_
                                   : std::min(*starting_rate_, kRefreshAllowance);
        alr_pacing_limit_ =
            std::min(alr_pacing_limit_, std::max(allowance, *ack * 2));
        // Limit the encoder as well if the delay detector reports overuse.
        if (delay_based_bwe_->last_state() == BandwidthUsage::kBwOverusing)
          pushback_target_rate =
              std::min(pushback_target_rate, std::max(*starting_rate_, *ack * 2));
      }
    }
  }

  const auto stable_target_rate = std::min(
      bandwidth_estimation_->GetEstimatedLinkCapacity(), pushback_target_rate);
  const bool fresh_feedback =
      last_feedback_time_.IsFinite() && at_time >= last_feedback_time_ &&
      at_time - last_feedback_time_ <= LanLowLatencyPolicy::kMaxFeedbackAge;
  const TimeDelta lan_wire_rtt =
      fresh_feedback ? last_wire_rtt_ : TimeDelta::PlusInfinity();
  LanLowLatencyPolicy::Input lan_input;
  lan_input.at_time = at_time;
  lan_input.relay_path = relay_path_;
  lan_input.host_direct_path = host_direct_path_;
  // A single fast probe reply does not qualify an AP for a 100 Mbps
  // media burst. Wait for the first settled sample before relaxing pacing.
  // Once active, sparse screens do not have to keep filling that window.
  lan_input.first_feedback_received =
      first_feedback_received_ && loss_based_target_rate >=
          DataRate::BitsPerSec(starting_bitrates_.direct_bps) &&
      (lan_low_latency_policy_.active() || recent.packets >= 20);
  lan_input.round_trip_time = lan_wire_rtt;
  lan_input.rtt_above_limit = bandwidth_estimation_->IsRttAboveLimit();
  lan_input.overusing =
      delay_based_bwe_->last_state() == BandwidthUsage::kBwOverusing;
  lan_input.loss_decreasing =
      hold || loss_based_state != LossBasedState::kDelayBasedEstimate;
  lan_input.fraction_loss = fraction_loss;
  lan_input.recent_settled_lost = loss_tracker_.recent().lost;
  lan_input.encoding_rate_ratio = encoding_rate_ratio_;
  const char* lan_transition_reason = nullptr;
  const bool lan_direct_changed =
      lan_low_latency_policy_.Evaluate(lan_input, &lan_transition_reason);
  // Entering LAN mode already requires settled, low-delay feedback. A
  // refresh armed by ALR or a keyframe must not undo that qualification.
  DataRate refresh_floor = DataRate::Zero();
  if (lan_low_latency_policy_.active()) {
    refresh_floor = DataRate::PlusInfinity();
  } else if (!relay_path_ && fresh_feedback && !hold && !fraction_loss &&
             !recent.lost && recent.packets >= 20 &&
             clean_direct_since_.IsFinite() &&
             at_time - clean_direct_since_ >= kDirectRecoveryWindow &&
             last_wire_rtt_ <= direct_min_rtt_ + kLowQueueDelay &&
             loss_based_state == LossBasedState::kDelayBasedEstimate) {
    // For a clean direct path use its sustained capacity, not a probe peak.
    refresh_floor = stable_target_rate * 1.25;
  }
  alr_pacing_limit_ = std::min(
      alr_pacing_limit_,
      delivery_limiter_.PacingLimit(at_time, loss_based_target_rate,
                                    refresh_floor));
  // An AP can absorb the padding probe but not an IDR paced at 2.5x its
  // measured rate. Keep a small margin until media feedback confirms an
  // empty queue, or the first loss window has had time to settle.
  if (wait_for_video_ && !relay_path_ && starting_rate_ &&
      loss_based_target_rate > *starting_rate_ && first_video_send_.IsFinite() &&
      at_time - first_video_send_ < TimeDelta::Millis(300) &&
      (!clean_direct_since_.IsFinite() || hold || recent.lost ||
       last_wire_rtt_ > direct_min_rtt_ + kLowQueueDelay)) {
    alr_pacing_limit_ = std::min(alr_pacing_limit_, loss_based_target_rate * 1.15);
  }
  if (lan_direct_changed) {
    LOG_INFO(
        "LAN low-latency pacing {}: reason={} wire_rtt_ms={} bwe_rtt_ms={} "
        "target_bps={} fraction_loss={} settled_lost={}",
        lan_low_latency_policy_.active() ? "enabled" : "disabled",
        lan_transition_reason ? lan_transition_reason : "unknown",
        lan_wire_rtt.IsFinite() ? lan_wire_rtt.ms() : -1,
        round_trip_time.IsFinite() ? round_trip_time.ms() : -1,
        loss_based_target_rate.bps(), static_cast<int>(fraction_loss),
        lan_input.recent_settled_lost);
  }

  if ((loss_based_target_rate != last_loss_based_target_rate_) ||
      cause_changed || in_alr != last_reported_in_alr_ ||
      (loss_based_state != last_loss_base_state_) ||
      (fraction_loss != last_estimated_fraction_loss_) ||
      (round_trip_time != last_estimated_round_trip_time_) ||
      (pushback_target_rate != last_pushback_target_rate_) ||
      (stable_target_rate != last_stable_target_rate_)) {
    last_loss_based_target_rate_ = loss_based_target_rate;
    last_pushback_target_rate_ = pushback_target_rate;
    last_estimated_fraction_loss_ = fraction_loss;
    last_estimated_round_trip_time_ = round_trip_time;
    last_stable_target_rate_ = stable_target_rate;
    last_loss_base_state_ = loss_based_state;
    last_reported_in_alr_ = in_alr;

    alr_detector_->SetEstimatedBitrate(loss_based_target_rate.bps());

    TimeDelta bwe_period = delay_based_bwe_->GetExpectedBwePeriod();

    TargetTransferRate target_rate_msg;
    target_rate_msg.at_time = at_time;
    target_rate_msg.target_rate = loss_based_target_rate;
    target_rate_msg.cwnd_reduce_ratio =
        loss_based_target_rate.IsZero()
            ? 0.0
            : 1.0 - pushback_target_rate.bps<double>() /
                        loss_based_target_rate.bps<double>();
    target_rate_msg.stable_target_rate = stable_target_rate;
    target_rate_msg.network_estimate.at_time = at_time;
    target_rate_msg.network_estimate.bandwidth = loss_based_target_rate;
    target_rate_msg.network_estimate.round_trip_time = round_trip_time;
    target_rate_msg.network_estimate.loss_rate_ratio = fraction_loss / 255.0f;
    target_rate_msg.network_estimate.bwe_period = bwe_period;
    target_rate_msg.network_estimate.in_alr = in_alr;

    update->target_rate = target_rate_msg;

    last_probe_limited_cause_ = limited_cause;
    auto probes = probe_controller_->SetEstimatedBitrate(
        loss_based_target_rate, limited_cause, at_time);
    update->probe_cluster_configs.insert(update->probe_cluster_configs.end(),
                                         probes.begin(), probes.end());
    update->pacer_config = GetPacingRates(at_time);
  } else if (lan_direct_changed || hold_changed || old_limit != alr_pacing_limit_) {
    update->pacer_config = GetPacingRates(at_time);
  }
}

std::optional<DataRate> CongestionControl::VideoResumeLimit(
    Timestamp at_time) const {
  if (!starting_rate_ || at_time >= resume_until_) return std::nullopt;
  return std::min(*starting_rate_, kRefreshAllowance);
}

PacerConfig CongestionControl::GetPacingRates(Timestamp at_time) const {
  // Screen content arrives as large per-frame bursts: one delta frame can be
  // several times the average frame, and a key frame can exceed a full second
  // of budget. Pacing needs headroom to drain that burst, otherwise a single
  // frame's transmission time approaches the frame interval and the pacer
  // queue holds a standing delay until desktop frame admission (80 ms
  // expected / 100 ms oldest packet) starts dropping frames.
  // During loss recovery, a burst at 2.5x capacity can overflow a small AP
  // buffer before a single feedback interval has elapsed. Keep headroom for
  // repairs but space the packets out. Avoid a fixed minimum burst rate:
  // it can exceed a constrained link for the entire duration of an IDR.
  const bool lan_direct_active = lan_low_latency_policy_.active();
  DataRate pacing_rate = LanLowLatencyPolicy::ComputePacingRate(
      last_loss_based_target_rate_, kDefaultPaceMultiplier, lan_direct_active);
  if (startup_pacing_limit_)
    pacing_rate = std::min(pacing_rate, *startup_pacing_limit_);
  pacing_rate = std::min(pacing_rate, alr_pacing_limit_);
  const bool impaired = burst_hold_active_ || last_estimated_fraction_loss_ >= 5;
  // At a fraction of the startup rate, full-sized bursts can provoke
  // another delay cut even when the average screen traffic fits.
  const bool slow_direct_video = !relay_path_ && last_video_send_.IsFinite() &&
      starting_rate_ && last_loss_based_target_rate_ < *starting_rate_;
  const bool recovering =
      impaired || slow_direct_video ||
      last_loss_base_state_ != LossBasedState::kDelayBasedEstimate;
  if (recovering && !relay_path_) {
    // Never clamp pacing to 1.0x target_rate on direct video: a single 4K
    // delta frame (~40 KB) at 3-4 Mbps takes >80 ms and triggers continuous
    // pacer admission drops.
    const double headroom = burst_hold_active_ ? 1.0
                           : last_estimated_fraction_loss_ >= 25 ? 1.25
                                                                  : 1.5;
    pacing_rate = std::min(pacing_rate, last_loss_based_target_rate_ * headroom);
  }
  // Loss recovery padding can otherwise refill the same queue while a
  // burst is still being repaired. Once loss subsides, resume validation.
  const DataRate padding_rate =
      !impaired && last_loss_base_state_ == LossBasedState::kIncreaseUsingPadding
          ? last_pushback_target_rate_
          : DataRate::Zero();
  PacerConfig msg;
  msg.at_time = at_time;
  msg.time_window = TimeDelta::Seconds(1);
  msg.data_window = pacing_rate * msg.time_window;
  msg.pad_window = padding_rate * msg.time_window;
  // Cap burst size to 63 KB (standard WebRTC) to prevent Wi-Fi AP buffer
  // overflow and sudden packet loss bursts on 4K keyframes.
  msg.max_burst_size = PacingController::kMaxBurstSize;
  if (recovering || startup_pacing_limit_ || alr_pacing_limit_.IsFinite())
    msg.max_burst_size = std::clamp(pacing_rate * TimeDelta::Millis(5),
                                    DataSize::Bytes(2400), PacingController::kMaxBurstSize);
  const bool healthy_direct = !relay_path_ && !recovering;
  msg.max_hold_back_window =
      (lan_direct_active || healthy_direct)
          ? LanLowLatencyPolicy::kMaxHoldBackWindow
          : LanLowLatencyPolicy::kDefaultMaxHoldBackWindow;
  return msg;
}
}  // namespace minirtc
