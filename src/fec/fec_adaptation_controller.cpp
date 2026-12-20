#include "fec_adaptation_controller.h"

#include <algorithm>
#include <cmath>

namespace minirtc {
const char *FecDecisionName(FecDecision reason) {
  switch (reason) {
  case FecDecision::kOff:
    return "off";
  case FecDecision::kFixed:
    return "fixed";
  case FecDecision::kStartup:
    return "startup";
  case FecDecision::kHealthy:
    return "healthy";
  case FecDecision::kLoss:
    return "loss";
  case FecDecision::kBurstLoss:
    return "burst_loss";
  case FecDecision::kRecoveryFeedback:
    return "recovery_feedback";
  case FecDecision::kCongested:
    return "congested";
  case FecDecision::kStale:
    return "stale";
  case FecDecision::kInsufficientSamples:
    return "insufficient-samples";
  }
  return "unknown";
}
void FecFeedbackTracker::Prune(int64_t now_ms) {
  while (!packets_.empty() &&
         (packets_.size() > kMaxPackets ||
          now_ms - packets_.begin()->second.sent_ms > 5000 ||
          now_ms < packets_.begin()->second.sent_ms))
    packets_.erase(packets_.begin());
}
void FecFeedbackTracker::Register(int64_t id, uint32_t ssrc, FecPacketKind kind,
                                  size_t bytes, size_t payload_bytes,
                                  int64_t now_ms) {
  packets_.insert_or_assign(
      id, Packet{ssrc, kind, bytes, std::min(bytes, payload_bytes), now_ms});
  Prune(now_ms);
}
void FecFeedbackTracker::Commit(int64_t id) {
  auto it = packets_.find(id);
  if (it != packets_.end())
    it->second.committed = true;
}
void FecFeedbackTracker::Remove(int64_t id) { packets_.erase(id); }
void FecFeedbackTracker::Feedback(int64_t id, bool received, int64_t now_ms) {
  auto it = packets_.find(id);
  if (it == packets_.end())
    return;
  auto &p = it->second;
  // Repeated loss reports cannot refresh freshness or grow the denominator.
  if (p.first_feedback_ms >= 0 && (!received || p.received))
    return;
  if (p.first_feedback_ms < 0)
    p.first_feedback_ms = now_ms;
  p.received |= received;
  p.generation = ++generation_;
}
std::map<uint32_t, FecFeedbackSnapshot>
FecFeedbackTracker::Snapshot(int64_t now_ms, int64_t rtt_ms) {
  Prune(now_ms);
  std::map<uint32_t, FecFeedbackSnapshot> result;
  std::map<uint32_t, size_t> runs;
  std::map<uint32_t, size_t> payloads, media_bytes;
  // Wait after a negative report for reordering, but do not wait a full RTT.
  const int64_t grace = std::clamp<int64_t>(rtt_ms / 4, 20, 100);
  const int64_t end = now_ms - grace;
  // Count newest first. Near the video bitrate floor a long-RTT stream
  // may send fewer than 40 packets per second. Extend only its loss sample
  // to at most two seconds, keeping wire rates on the one-second window.
  for (auto it = packets_.rbegin(); it != packets_.rend(); ++it) {
    const auto &p = it->second;
    if (!p.committed)
      continue;
    auto &s = result[p.ssrc];
    if (now_ms - p.sent_ms < 1000 && now_ms >= p.sent_ms) {
      s.sent_bps[static_cast<size_t>(p.kind)] += int64_t(p.bytes) * 8;
      if (p.kind == FecPacketKind::kMedia) {
        payloads[p.ssrc] += p.payload;
        media_bytes[p.ssrc] += p.bytes;
      }
    }
    if (p.kind != FecPacketKind::kMedia)
      continue;
    // Original observation time stays unchanged on a late positive report.
    s.last_feedback_ms = std::max(s.last_feedback_ms, p.first_feedback_ms);
    s.feedback_generation = std::max(s.feedback_generation, p.generation);
    const bool extend = rtt_ms > 75 && s.samples < 40 &&
                        s.last_feedback_ms >= end - 1000;
    if (p.first_feedback_ms < end - (extend ? 2000 : 1000) || p.first_feedback_ms > end ||
        p.first_feedback_ms < 0) {
      runs[p.ssrc] = 0;
      continue;
    }
    ++s.samples;
    if (!p.received) {
      ++s.lost;
      s.max_loss_run = std::max(s.max_loss_run, ++runs[p.ssrc]);
    } else {
      runs[p.ssrc] = 0;
    }
  }
  for (auto &item : result) {
    if (media_bytes[item.first])
      item.second.payload_fraction =
          double(payloads[item.first]) / media_bytes[item.first];
  }
  return result;
}
void FecFeedbackTracker::Reset() {
  packets_.clear();
  ++generation_;
}

namespace {
constexpr uint32_t kRecoveryTag = 0xf1000000;
constexpr int64_t kReportLifetimeMs = 2500;  // Allow one missed one-second RR.

// Conservative initial bands, exercised by erasure/trace tests. These are
// deployment tuning parameters, not a guarantee that r/k == loss rate.
double LossBandRatio(const FecFeedbackSnapshot &f, int64_t rtt_ms) {
  const double p = f.loss_rate();
  double desired = p < 0.005   ? 0
                   : p < 0.015 ? 0.05
                   : p < 0.03  ? 0.10
                   : p < 0.05  ? 0.15
                   : p < 0.08  ? 0.20
                               : 0.25;
  if (p >= 0.005 && (rtt_ms >= 100 || f.max_loss_run >= 3))
    desired = std::min(0.25, desired + 0.05);
  return desired;
}
}  // namespace

uint32_t FecRecoveryReport::Encode(int64_t lost, uint64_t repairs,
                                   uint64_t recovered, uint64_t total_delay_ms) {
  // Intervals can straddle a repair or a late original. Skip inconsistent
  // or sparse samples instead of turning them into a perfect recovery rate.
  if (lost < 2 || repairs < 8 || recovered > uint64_t(lost) || recovered > repairs)
    return 0;
  const uint32_t coverage = uint32_t(100 * recovered / lost);
  const uint32_t unused = uint32_t(100 * (repairs - recovered) / repairs);
  const uint32_t delay = recovered
      ? uint32_t(std::min<uint64_t>(255, total_delay_ms / recovered)) : 0;
  return kRecoveryTag | (coverage << 16) | (unused << 8) | delay;
}

std::optional<FecRecoveryReport> FecRecoveryReport::Parse(uint32_t word) {
  FecRecoveryReport r{uint8_t(word >> 16), uint8_t(word >> 8), uint8_t(word)};
  if ((word & 0xff000000) != kRecoveryTag || r.recovered_percent > 100 ||
      r.unused_percent > 100 ||
      (r.unused_percent == 100 && (r.recovered_percent || r.delay_ms)))
    return std::nullopt;
  return r;
}

void FecAdaptationController::OnRecoveryReport(uint32_t word,
                                               uint32_t highest_sequence,
                                               int64_t now_ms) {
  // A duplicate or reordered RR must not extend the lifetime of a sample.
  const uint32_t advance = highest_sequence - report_sequence_;
  if (report_ms_ >= 0 && (!advance || advance >= 0x80000000u)) return;
  report_sequence_ = highest_sequence;
  report_ms_ = now_ms;
  recovery_ = FecRecoveryReport::Parse(word);
}

void FecAdaptationController::Reset() { *this = FecAdaptationController(); }
FecProtectionConfig
FecAdaptationController::Update(FecMode mode, const FecNetworkSnapshot &n) {
  if (mode != mode_ || (last_update_ms_ >= 0 && n.now_ms < last_update_ms_)) {
    const auto version = version_;
    Reset();
    version_ = version;
    mode_ = mode;
  }
  // Urgent congestion/zero budget bypasses the normal control cadence.
  const bool urgent = n.congested || n.queue_ms >= 100 || n.transport_bps <= 0;
  const bool fast_rtx = n.rtx_available && n.rtt_ms > 0 && n.rtt_ms < 20;
  if (!urgent && !(current_.keyframe_only && !fast_rtx) &&
      last_update_ms_ >= 0 && n.now_ms - last_update_ms_ < 200)
    return current_;
  const bool falling =
      previous_bitrate_ > 0 && n.transport_bps < previous_bitrate_ * 8 / 10;
  const bool growing_queue =
      n.queue_ms >= 40 && n.queue_ms > previous_queue_ms_ + 10;
  if (urgent || falling || growing_queue)
    congestion_until_ms_ = n.now_ms + 1000;
  previous_bitrate_ = n.transport_bps;
  previous_queue_ms_ = n.queue_ms;
  last_update_ms_ = n.now_ms;
  FecDecision reason = FecDecision::kStartup;
  double desired = ratio_;
  const auto &f = n.feedback;
  const int64_t stale_ms =
      std::max<int64_t>(2000, 3 * std::clamp<int64_t>(n.rtt_ms, 0, 2000));
  const bool fresh = f.last_feedback_ms >= 0 &&
                     n.now_ms >= f.last_feedback_ms &&
                     n.now_ms - f.last_feedback_ms <= stale_ms;
  // rs-v1 repairs at most four erasures per block. When most losses are
  // in a single long run and RTX can return quickly, keep some parity for
  // isolated losses and leave more of the shared repair budget for NACKs.
  const bool long_burst_fast_rtx = n.rtx_available && n.rtt_ms > 0 &&
                                   n.rtt_ms <= 75 && f.max_loss_run >= 8 &&
                                   f.max_loss_run * 2 >= f.lost;
  if (mode == FecMode::kOff) {
    desired = 0;
    reason = FecDecision::kOff;
  } else if (urgent || n.now_ms < congestion_until_ms_) {
    const bool repair_needed =
        fresh && f.samples >= 40 && f.loss_rate() >= 0.02;
    const bool blocked =
        n.congested || n.queue_ms >= 250 || n.transport_bps <= 0;
    // A falling GCC rate already reduces the wire budget. Preserve parity
    // for measured losses if the local queue has drained.
    if (blocked) desired = 0;
    else if (!repair_needed) desired = std::min(ratio_, 0.05);
    else if (n.queue_ms >= 40 || long_burst_fast_rtx) desired = 0.10;
    else desired = std::max(0.10, LossBandRatio(f, n.rtt_ms));
    reason = FecDecision::kCongested;
  } else if (mode == FecMode::kFixed) {
    desired = 0.25;
    reason = FecDecision::kFixed;
  } else if (!fresh || f.samples < 40) {
    desired = std::min(ratio_, 0.10);
    reason = !fresh ? FecDecision::kStale : FecDecision::kInsufficientSamples;
  } else {
    desired = LossBandRatio(f, n.rtt_ms);
    reason = desired == 0 ? FecDecision::kHealthy : FecDecision::kLoss;
    if (long_burst_fast_rtx) {
      desired = std::min(desired, 0.10);
      reason = FecDecision::kBurstLoss;
    } else if (desired > 0 && recovery_ && n.now_ms >= report_ms_ &&
               n.now_ms - report_ms_ <= kReportLifetimeMs && n.rtt_ms > 0) {
      // Adjust one loss band at most. Let RTX take over when parity rarely
      // helps or arrives after a short round trip. On long paths, add parity
      // only if it is being used promptly and losses remain uncovered.
      const auto &r = *recovery_;
      if (n.rtx_available && n.rtt_ms <= 75 && desired > 0.05 &&
          ((r.recovered_percent < 25 && r.unused_percent >= 90) ||
           r.delay_ms >= n.rtt_ms)) {
        desired = std::max(0.05, desired - 0.05);
        reason = FecDecision::kRecoveryFeedback;
      } else if (n.rtt_ms > 75 && desired < 0.25 && r.recovered_percent < 60 &&
                 r.unused_percent <= 50 && r.delay_ms < n.rtt_ms) {
        desired = std::min(0.25, desired + 0.05);
        reason = FecDecision::kRecoveryFeedback;
      }
    }
  }
  const bool immediate = mode != FecMode::kAdaptive || !fresh ||
                         f.samples < 40 || reason == FecDecision::kCongested;
  if (immediate) {
    ratio_ = desired;
    candidate_ = -1;
    confirmation_count_ = 0;
  } else if (desired != ratio_) {
    if (candidate_ != desired) {
      candidate_ = desired;
      candidate_since_ms_ = n.now_ms;
      confirmation_count_ = 0;
    }
    if (f.feedback_generation != last_feedback_generation_)
      ++confirmation_count_;
    if ((desired > ratio_ && confirmation_count_ >= 2) ||
        (desired < ratio_ && n.now_ms - candidate_since_ms_ >= 3000 &&
         confirmation_count_ >= 2)) {
      ratio_ = desired;
      candidate_ = -1;
    }
  } else {
    candidate_ = -1;
    confirmation_count_ = 0;
  }
  last_feedback_generation_ = f.feedback_generation;
  current_.version = ++version_;
  current_.source_ratio = ratio_;
  current_.keyframe_priority = mode == FecMode::kAdaptive;
  // Match WebRTC hybrid NACK/FEC's low-RTT delta policy. Keep protecting
  // refreshes and restore delta parity if RTX or fresh feedback disappears.
  current_.keyframe_only = mode == FecMode::kAdaptive && fast_rtx && fresh &&
                           f.samples >= 40 && ratio_ > 0;
  current_.reason = reason;
  return current_;
}

namespace {
constexpr int kMaxWireBps = 1'000'000'000;

double SourceRatio(double ratio) {
  return std::isfinite(ratio) ? std::clamp(ratio, 0.0, 0.25) : 0;
}

double PlannedRatio(const FecProtectionConfig& config) {
  const double ratio = SourceRatio(config.source_ratio);
  // A keyframe-only stream needs burst credit but should not reserve its
  // peak block ratio for every delta. Reserve the smallest nonzero band.
  return config.keyframe_only ? std::min(ratio, 0.05) : ratio;
}

double PayloadFraction(double fraction) {
  return std::isfinite(fraction) ? std::clamp(fraction, 0.05, 1.0) : 0.94;
}

double MediaFraction(double ratio, double measured) {
  const double protection = std::max(std::isfinite(measured) ? measured : 0.0,
                                     ratio / (1 + ratio));
  return 1 - std::min(protection, 0.5);
}
}  // namespace

int MaxWireBitrateForMedia(int media_bps, const FecProtectionConfig &config,
                           double fraction, double measured_protection_fraction) {
  const double media = std::ceil(std::max(0, media_bps) / PayloadFraction(fraction));
  const double wire = std::ceil(media / MediaFraction(
      PlannedRatio(config), measured_protection_fraction));
  return static_cast<int>(std::min<double>(wire, kMaxWireBps));
}

FecProtectionConfig AllocateFecBudget(FecProtectionConfig c, int64_t bps,
                                      double fraction,
                                      double measured_protection_fraction) {
  bps = std::clamp<int64_t>(bps, 0, kMaxWireBps);
  c.source_ratio = SourceRatio(c.source_ratio);
  fraction = PayloadFraction(fraction);
  const double planned = PlannedRatio(c);
  const double media_fraction =
      MediaFraction(planned, measured_protection_fraction);
  const int64_t media = std::max(bps - bps / 2,
                               static_cast<int64_t>(bps * media_fraction));
  // Keep the requested FEC/source ratio inside the combined allowance. The
  // remaining measured protection cost is reserved for retransmissions.
  c.fec_bitrate_bps = std::min<int64_t>(bps - media,
                                      media * planned);
  c.rtx_bitrate_bps = bps - media - c.fec_bitrate_bps;
  c.media_bitrate_bps = static_cast<int64_t>(media * fraction);
  return c;
}
void FecRateBudget::Refill(int64_t now_ms) {
  if (last_ms_ >= 0 && now_ms >= last_ms_ && rate_bps_ > 0)
    credit_ = std::min(
        max_credit_, credit_ + double(std::min<int64_t>(now_ms - last_ms_, 1000)) *
                              rate_bps_ / 8000);
  if (now_ms < last_ms_)
    credit_ = 0;
  last_ms_ = now_ms;
}
void FecRateBudget::SetMaxBurstBytes(size_t bytes) {
  max_credit_ = static_cast<double>(bytes);
  credit_ = std::min(credit_, max_credit_);
}
void FecRateBudget::SetRate(int64_t bps, int64_t now_ms) {
  Refill(now_ms);
  bps = std::clamp<int64_t>(bps, 0, 1000000000);
  if (credit_ > 0 && rate_bps_ > 0 && bps < rate_bps_)
    credit_ *= double(bps) / rate_bps_;
  if (!bps)
    credit_ = 0;
  rate_bps_ = bps;
}
std::optional<int64_t> FecRateBudget::WaitMs(size_t bytes, int64_t now_ms) {
  if (rate_bps_ < 0) return 0;
  if (!rate_bps_ || bytes > max_credit_) return std::nullopt;
  Refill(now_ms);
  if (bytes <= credit_) return 0;
  return static_cast<int64_t>(std::ceil((bytes - credit_) * 8000 / rate_bps_));
}
bool FecRateBudget::Consume(size_t bytes, int64_t now_ms, bool preparing_repair) {
  if (rate_bps_ < 0)
    return true;
  Refill(now_ms);
  // RS generation can run one clock tick ahead of transmission. Charge
  // that tick as debt, including when a whole block arrives in one tick.
  // The pacer's stream and aggregate budgets still require accrued credit.
  const double lead = preparing_repair ? std::min(max_credit_, rate_bps_ / 8000.0) : 0;
  if (bytes > max_credit_ || bytes > credit_ + lead)
    return false;
  credit_ -= bytes;
  return true;
}
} // namespace minirtc
