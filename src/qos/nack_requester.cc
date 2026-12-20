/*
 *  Copyright (c) 2016 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "nack_requester.h"

#include <algorithm>

#include "log.h"
#include "video_recovery_timing.h"

namespace minirtc {
namespace {
constexpr int kMaxPacketAge = 10'000;
constexpr int kMaxNackPackets = 1000;
constexpr TimeDelta kDefaultRtt = TimeDelta::Millis(100);
constexpr TimeDelta kRttWindow = TimeDelta::Millis(1500);
constexpr TimeDelta kRepairWindow = TimeDelta::Seconds(5);
// Number of times a packet can be nacked before giving up. Nack is sent at most
// every RTT.
constexpr int kMaxNackRetries = 100;
constexpr int kMaxReorderedPackets = 128;
constexpr int kNumReorderingBuckets = 10;
constexpr TimeDelta kFailedSendRetryDelay = TimeDelta::Millis(20);
constexpr int64_t kMaxRttBasedDelayMs = 10;
constexpr int64_t kMaxReorderDelayMs = 25;
}  // namespace

NackRequester::NackInfo::NackInfo(uint16_t seq_num, uint16_t send_at_seq_num,
                                  Timestamp created_at_time, TimeDelta initial_delay)
    : seq_num(seq_num),
      send_at_seq_num(send_at_seq_num),
      created_at_time(created_at_time),
      first_request_time(created_at_time + initial_delay),
      sent_at_time(Timestamp::MinusInfinity()),
      last_send_attempt_time(Timestamp::MinusInfinity()),
      retries(0),
      send_pending(false) {}

NackRequester::NackRequester(std::shared_ptr<Clock> clock)
    : clock_(clock),
      reordering_histogram_(kNumReorderingBuckets, kMaxReorderedPackets),
      initialized_(false),
      rtt_(kDefaultRtt),
      has_rtt_sample_(false),
      keyframe_request_pending_(false),
      newest_seq_num_(0) {}

NackRequester::~NackRequester() {}

std::vector<uint16_t> NackRequester::ProcessNacks() {
  return GetNackBatch(kTimeOnly);
}

std::vector<uint16_t> NackRequester::OnReceivedPacket(uint16_t seq_num,
                                                      PacketSource source,
                                                      bool* missing_changed) {
  if (missing_changed) *missing_changed = false;
  if (!initialized_) {
    newest_seq_num_ = seq_num;
    initialized_ = true;
    return {};
  }

  if (seq_num == newest_seq_num_) return {};

  const bool is_recovered = source != PacketSource::kOriginal;
  const bool requested_tail = tail_request_ && tail_request_->sequence == seq_num;
  if (requested_tail) {
    if (source == PacketSource::kRtx)
      RecordRepair(tail_request_->first_sent, clock_->CurrentTime());
    tail_request_.reset();
  }

  if (AheadOf(newest_seq_num_, seq_num)) {
    // An out of order packet has been received.
    auto nack_list_it = nack_list_.find(seq_num);
    if (nack_list_it != nack_list_.end()) {
      const auto now = clock_->CurrentTime();
      const auto& info = nack_list_it->second;
      if (source == PacketSource::kRtx && !requested_tail &&
          info.first_sent_at_time.IsFinite()) {
        RecordRepair(info.first_sent_at_time, now);
        // Karn's algorithm. Only an unambiguous RTX measures one exchange.
        // FEC, speculative tail requests and retry trains cannot do so.
        if (info.retries == 1 && !info.send_pending &&
            now - info.sent_at_time <= RtxLifetime())
          UpdateRtt((now - info.sent_at_time).ms());
      }
      // Only an original packet filling a known hole measures reordering.
      // Do not train the wait on duplicates, FEC or retransmissions.
      if (!is_recovered) {
        const auto elapsed = now - info.created_at_time;
        if (elapsed >= TimeDelta::Zero() && elapsed < TimeDelta::Millis(250)) {
          recent_reordering_[next_reorder_sample_] = {now, elapsed.ms()};
          next_reorder_sample_ = (next_reorder_sample_ + 1) % recent_reordering_.size();
        }
      }
      nack_list_.erase(nack_list_it);
      if (missing_changed) *missing_changed = true;
    }
    if (!is_recovered) {
      UpdateReorderingStatistics(seq_num);
    }
    return {};
  }

  // A restored packet proves its media sequence arrived. When it leads the
  // original stream it also exposes any earlier holes, just like an original.
  // Otherwise a complete FEC/RTX frame can bypass a missing reference.
  if (missing_changed)
    *missing_changed = seq_num != static_cast<uint16_t>(newest_seq_num_ + 1);
  AddPacketsToNack(newest_seq_num_ + 1, seq_num);
  newest_seq_num_ = seq_num;

  // Are there any nacks that are waiting for this seq_num.
  return GetNackBatch(kSeqNumOnly);
}

void NackRequester::OnNackBatchSent(
    const std::vector<uint16_t>& nack_batch, bool send_successful) {
  const Timestamp sent_at = clock_->CurrentTime();
  for (uint16_t sequence_number : nack_batch) {
    auto it = nack_list_.find(sequence_number);
    if (it == nack_list_.end() || !it->second.send_pending) {
      continue;
    }

    it->second.send_pending = false;
    it->second.last_send_attempt_time = sent_at;
    if (!send_successful) {
      continue;
    }

    if (it->second.first_sent_at_time.IsInfinite())
      it->second.first_sent_at_time = sent_at;
    ++it->second.retries;
    it->second.sent_at_time = sent_at;
    if (it->second.retries >= kMaxNackRetries) {
      nack_list_.erase(it);
    }
  }
}

void NackRequester::OnTailNackSent(uint16_t sequence) {
  // Transport callbacks run unlocked. The reply may already have arrived.
  if (!initialized_ || sequence != static_cast<uint16_t>(newest_seq_num_ + 1))
    return;
  const auto now = clock_->CurrentTime();
  if (tail_request_ && tail_request_->sequence == sequence)
    tail_request_->last_sent = now;
  else
    tail_request_ = TailRequest{sequence, now, now};
}

bool NackRequester::ConsumeKeyFrameRequest() {
  const bool request_keyframe = keyframe_request_pending_;
  keyframe_request_pending_ = false;
  return request_keyframe;
}

bool NackRequester::ClearMissingRun(uint16_t end, uint16_t count,
                                    std::vector<uint16_t>& nack_batch) {
  // Use the following frame's hint only when the whole run was lost.
  // For partial pictures the assembler checks all observed fragment hints.
  if (!count || count > nack_list_.size()) return false;
  const uint16_t first = end - count;
  const auto begin = nack_list_.find(first);
  auto it = begin;
  for (uint16_t seq = first; seq != end; ++seq, ++it) {
    if (it == nack_list_.end() || it->first != seq) return false;
  }
  nack_list_.erase(begin, it);
  const auto in_run = [first, count](uint16_t seq) {
    return static_cast<uint16_t>(seq - first) < count;
  };
  nack_batch.erase(std::remove_if(nack_batch.begin(), nack_batch.end(), in_run),
                   nack_batch.end());
  if (tail_request_ && in_run(tail_request_->sequence)) tail_request_.reset();
  return true;
}

void NackRequester::ClearUpTo(uint16_t seq_num) {
  // The last packet of a completed or discarded picture can be a repair
  // or a late tail beyond the last sequence seen by OnReceivedPacket.
  if (!initialized_ || AheadOf(seq_num, newest_seq_num_)) {
    newest_seq_num_ = seq_num;
    initialized_ = true;
  }
  if (tail_request_ && AheadOrAt(seq_num, tail_request_->sequence))
    tail_request_.reset();
  nack_list_.erase(nack_list_.begin(), nack_list_.upper_bound(seq_num));
}

std::optional<Timestamp> NackRequester::FirstMissingTime(
    std::optional<uint16_t> through_sequence) const {
  const auto end = through_sequence ? nack_list_.upper_bound(*through_sequence)
                                    : nack_list_.end();
  std::optional<Timestamp> first;
  for (auto it = nack_list_.begin(); it != end; ++it) {
    if (!first || it->second.created_at_time < *first)
      first = it->second.created_at_time;
  }
  return first;
}

void NackRequester::ResetPathTiming() {
  reordering_histogram_ = Histogram(kNumReorderingBuckets, kMaxReorderedPackets);
  recent_reordering_ = {};
  recent_rtt_ = {};
  recent_repairs_ = {};
  rtt_ = kDefaultRtt;
  has_rtt_sample_ = false;
  rtt_deviation_ = TimeDelta::Zero();
  tail_request_.reset();
  // Media can continue across an ICE pair switch. Retain the holes and
  // retry limits, but do not attribute old exchanges to the new route.
  for (auto& entry : nack_list_)
    entry.second.first_sent_at_time = Timestamp::MinusInfinity();
}

void NackRequester::UpdateRtt(int64_t rtt_ms) {
  if (rtt_ms <= 0 || rtt_ms > 2000) {
    return;
  }
  recent_rtt_[next_rtt_sample_] = {clock_->CurrentTime(), rtt_ms};
  next_rtt_sample_ = (next_rtt_sample_ + 1) % recent_rtt_.size();
  if (has_rtt_sample_) {
    // Measure prediction error against the previous estimate. Keep the
    // fractional milliseconds so it decays to zero on a stable LAN.
    const auto error = (TimeDelta::Millis(rtt_ms) - rtt_).Abs();
    rtt_deviation_ = (rtt_deviation_ * 3 + error) / 4;
    rtt_ = TimeDelta::Millis((3 * rtt_.ms() + rtt_ms) / 4);
  } else {
    rtt_ = TimeDelta::Millis(rtt_ms);
    rtt_deviation_ = rtt_ / 2;
    has_rtt_sample_ = true;
  }
}

void NackRequester::RecordRepair(Timestamp first_sent, Timestamp now) {
  // Actual delivery time includes queuing and all retries. Keep this
  // independent of the RTT used to schedule retransmissions.
  if (now <= first_sent || now - first_sent > RtxLifetime()) return;
  recent_repairs_[next_repair_sample_] = {now, (now - first_sent).ms()};
  next_repair_sample_ = (next_repair_sample_ + 1) % recent_repairs_.size();
}

TimeDelta NackRequester::RecentRtt(Timestamp now) const {
  // WebRTC's CallStats supplies a short-window maximum to video receivers.
  int64_t high = 0;
  for (const auto& sample : recent_rtt_) {
    if (sample.received.IsFinite() && now >= sample.received &&
        now - sample.received <= kRttWindow)
      high = std::max(high, sample.delay_ms);
  }
  return TimeDelta::Millis(high);
}

TimeDelta NackRequester::RtxLifetime() const {
  // Follow the smoothed RTT (100 ms default before a sample). Paths below
  // ~140 ms keep the original one-second window.
  return TimeDelta::Millis(video_recovery::RtxLifetimeMs(rtt_.ms()));
}

bool NackRequester::HasRecentRtt(Timestamp now) const {
  if (!has_rtt_sample_) return false;
  const auto index =
      (next_rtt_sample_ + recent_rtt_.size() - 1) % recent_rtt_.size();
  const auto last = recent_rtt_[index].received;
  return last.IsFinite() && now >= last && now - last <= kRttWindow;
}

NackRequester::RepairTiming NackRequester::GetRepairTiming(Timestamp now) const {
  RepairTiming timing;
  timing.peak_rtt = RecentRtt(now);
  if (!timing.peak_rtt.IsZero()) {
    timing.deviation = rtt_deviation_;
    timing.exchange = std::max(timing.peak_rtt, rtt_ + timing.deviation * 2);
  }
  std::array<int64_t, kRepairSamples> delays;
  for (const auto& sample : recent_repairs_) {
    if (sample.received.IsFinite() && now >= sample.received &&
        now - sample.received <= kRepairWindow)
      delays[timing.samples++] = sample.delay_ms;
  }
  if (timing.samples) {
    // Nearest-rank P90 from the first accepted NACK, once per packet.
    auto high = delays.begin() + (9 * timing.samples - 1) / 10;
    std::nth_element(delays.begin(), high, delays.begin() + timing.samples);
    timing.p90_ms = *high;
  }
  return timing;
}

std::optional<Timestamp> NackRequester::ExpectedRepairTime(
    uint16_t through_sequence, Timestamp soft_deadline) const {
  const auto now = clock_->CurrentTime();
  if (!HasRecentRtt(now)) return std::nullopt;

  Timestamp first = Timestamp::MinusInfinity();
  Timestamp last = Timestamp::MinusInfinity();
  if (tail_request_ && tail_request_->sequence == through_sequence &&
      now >= tail_request_->last_sent &&
      now - tail_request_->first_sent < RtxLifetime()) {
    first = tail_request_->first_sent;
    last = tail_request_->last_sent;
  }
  const auto end = nack_list_.upper_bound(through_sequence);
  for (auto it = nack_list_.begin(); it != end; ++it) {
    const auto& info = it->second;
    if (!info.first_sent_at_time.IsFinite() || now < info.first_sent_at_time ||
        now - info.first_sent_at_time >= RtxLifetime())
      continue;
    // A speculative request can become a confirmed hole. Its delivery
    // clock still starts at the original request.
    const auto sent = tail_request_ && tail_request_->sequence == it->first
                          ? tail_request_->first_sent
                          : info.first_sent_at_time;
    first = std::max(first, sent);
    last = std::max(last, info.sent_at_time);
  }
  if (!last.IsFinite()) return std::nullopt;

  const auto timing = GetRepairTiming(now);
  auto eta = std::max(last + timing.exchange,
                      first + TimeDelta::Millis(timing.p90_ms));
  // A third request on a long route often arrives shortly before the
  // old soft FIR cap. Let its reply land, but never move the cap again
  // on later retries. The receiver also enforces the frame's hard limit.
  auto cap = soft_deadline + timing.exchange;
  if (rtt_ > TimeDelta::Millis(200) && last > first) {
    // Allow the sender's pacer to serialize the repair batch.
    eta += TimeDelta::Millis(20);
    cap = std::max(cap, first + rtt_ * 3 + TimeDelta::Millis(80));
  }
  return std::min(eta, cap);
}

void NackRequester::AddPacketsToNack(uint16_t seq_num_start,
                                     uint16_t seq_num_end) {
  // Remove old packets.
  auto it = nack_list_.lower_bound(seq_num_end - kMaxPacketAge);
  nack_list_.erase(nack_list_.begin(), it);

  uint16_t num_new_nacks = ForwardDiff(seq_num_start, seq_num_end);
  if (!num_new_nacks) return;
  if (nack_list_.size() + num_new_nacks > kMaxNackPackets) {
    nack_list_.clear();
    LOG_WARN("NACK list full, clearing NACK list and requesting keyframe.");
    keyframe_request_pending_ = true;
    return;
  }

  const auto now = clock_->CurrentTime();
  const auto delay = SendNackDelay(now);
  for (uint16_t seq_num = seq_num_start; seq_num != seq_num_end; ++seq_num) {
    nack_list_.insert_or_assign(
        seq_num, NackInfo(seq_num, seq_num + WaitNumberOfPackets(0.5), now, delay));
  }
}

int64_t NackRequester::ReorderWaitMs(Timestamp now) const {
  // A sequence-distance histogram alone cannot protect a timer-driven
  // NACK. Use a recent median so a single delayed packet adds no latency.
  std::array<int64_t, kReorderSamples> delays;
  size_t count = 0;
  for (const auto& sample : recent_reordering_) {
    if (sample.received.IsFinite() && now >= sample.received &&
        now - sample.received < TimeDelta::Seconds(2))
      delays[count++] = sample.delay_ms;
  }
  if (count < kReorderSamples / 2) return 0;
  // In a dense run of reordering the median requests about half of
  // the packets a second time. Only use the higher percentile when
  // the entire window is fresh. Still ignore the largest outlier.
  if (count == kReorderSamples &&
      now - recent_reordering_[next_reorder_sample_].received <=
          TimeDelta::Millis(300)) {
    const auto high = delays.end() - 2;
    std::nth_element(delays.begin(), high, delays.end());
    return std::min<int64_t>(*high, 65);
  }
  const auto middle = delays.begin() + (count - 1) / 2;
  std::nth_element(delays.begin(), middle, delays.begin() + count);
  return std::min(*middle, kMaxReorderDelayMs);
}

TimeDelta NackRequester::SendNackDelay(Timestamp now) const {
  const int64_t rtt_ms = has_rtt_sample_ ? rtt_.ms() : kDefaultRtt.ms();
  return TimeDelta::Millis(std::max(ReorderWaitMs(now),
                                    std::min(rtt_ms / 4, kMaxRttBasedDelayMs)));
}

Timestamp NackRequester::RetryAt(const NackInfo& info, Timestamp now,
                                 TimeDelta retry_rtt) const {
  Timestamp at = info.first_request_time;
  if (info.last_send_attempt_time.IsFinite())
    at = std::max(at, info.last_send_attempt_time + kFailedSendRetryDelay);
  if (info.sent_at_time.IsFinite()) {
    const auto multiplier =
        video_recovery::NackRetryRttMultiplier(has_rtt_sample_, info.retries);
    TimeDelta interval = retry_rtt * multiplier;
    if (info.retries <= 2 && has_rtt_sample_) {
      // A train of repairs also needs serialization time. Don't resend
      // the whole batch after a single packet's RTT. Split spare time
      // between the first two retries, reserving 1+1+2 RTTs and a return
      // trip for the fourth request. An isolated loss needs no extra slack.
      const auto wait = info.first_request_time - info.created_at_time;
      const auto deadline = TimeDelta::Millis(
          video_recovery::HardFrameRecoveryDeadlineMs(rtt_.ms()));
      const auto margin =
          std::max(TimeDelta::Zero(), (deadline - wait - retry_rtt * 5) / 2);
      const auto slack = nack_list_.size() > 1
                             ? std::min(margin, TimeDelta::Millis(30))
                             : TimeDelta::Zero();
      interval = std::max(interval + slack, wait);
    }
    if (info.retries == 3 && has_rtt_sample_ && rtt_ > TimeDelta::Millis(200)) {
      // When the hard limit saturates, shorten only the 2x backoff.
      // Reserve a return trip and processing time, respecting the RTT floor.
      const auto deadline = info.created_at_time + TimeDelta::Millis(
          video_recovery::HardFrameRecoveryDeadlineMs(rtt_.ms()));
      const auto available = deadline - info.sent_at_time - retry_rtt -
                             TimeDelta::Millis(20);
      interval = std::clamp(available, retry_rtt, interval);
    }
    // Preserve the first four fast repair opportunities. During a long
    // keyframe, repeated requests for an unrecoverable prefix can otherwise
    // occupy the feedback path for the entire assembly window.
    if (info.retries >= 4)
      interval = std::max(interval, TimeDelta::Millis(100));
    at = std::max(at, info.sent_at_time + interval);
  }
  // Keep the gap visible to frame assembly even after retries stop.
  if (std::max(at, now) >= info.created_at_time + RtxLifetime())
    return Timestamp::PlusInfinity();
  return at;
}

Timestamp NackRequester::NextNackTime() const {
  if (nack_list_.empty()) return Timestamp::PlusInfinity();
  const Timestamp now = clock_->CurrentTime();
  const auto retry_rtt = std::max(rtt_, RecentRtt(now));
  Timestamp next = Timestamp::PlusInfinity();
  for (const auto& [seq, info] : nack_list_) {
    if (!info.send_pending)
      next = std::min(next, RetryAt(info, now, retry_rtt));
  }
  return next;
}

std::vector<uint16_t> NackRequester::GetNackBatch(NackFilterOptions options) {
  // Called on worker_thread_.
  if (nack_list_.empty()) return {};

  bool consider_seq_num = options != kTimeOnly;
  bool consider_timestamp = options != kSeqNumOnly;
  Timestamp now = clock_->CurrentTime();
  // Compute the same retry interval for the timer and the send decision.
  // A recent spike still matters while the smoothed RTT catches up.
  const auto retry_rtt = std::max(rtt_, RecentRtt(now));
  std::vector<uint16_t> nack_batch;
  auto it = nack_list_.begin();
  while (it != nack_list_.end()) {
    if (it->second.send_pending) {
      ++it;
      continue;
    }
    const bool first_by_sequence =
        consider_seq_num && it->second.sent_at_time.IsInfinite() &&
        AheadOrAt(newest_seq_num_, it->second.send_at_seq_num);
    if ((consider_timestamp || first_by_sequence) &&
        now >= RetryAt(it->second, now, retry_rtt)) {
      nack_batch.emplace_back(it->second.seq_num);
      // Commit retry counters and send time only after the transport reports
      // that the RTCP datagram was accepted.
      it->second.send_pending = true;
      ++it;
      continue;
    }
    ++it;
  }
  return nack_batch;
}

void NackRequester::UpdateReorderingStatistics(uint16_t seq_num) {
  uint16_t diff = ReverseDiff(newest_seq_num_, seq_num);
  reordering_histogram_.Add(diff);
}

int NackRequester::WaitNumberOfPackets(float probability) const {
  if (reordering_histogram_.NumValues() == 0) return 0;
  return reordering_histogram_.InverseCdf(probability);
}
}  // namespace minirtc
