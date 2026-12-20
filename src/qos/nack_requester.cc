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
// Number of times a packet can be nacked before giving up. Nack is sent at most
// every RTT.
constexpr int kMaxNackRetries = 100;
constexpr int kMaxReorderedPackets = 128;
constexpr int kNumReorderingBuckets = 10;
constexpr TimeDelta kFailedSendRetryDelay = TimeDelta::Millis(20);
constexpr int kMaxTailNackAttempts = 3;
// Timer fallback when reordering or a leading repair defers the first NACK.
constexpr int64_t kMaxSendNackDelayMs = 10;
}  // namespace

NackRequester::NackInfo::NackInfo(uint16_t seq_num, uint16_t send_at_seq_num,
                                  Timestamp created_at_time)
    : seq_num(seq_num),
      send_at_seq_num(send_at_seq_num),
      created_at_time(created_at_time),
      sent_at_time(Timestamp::MinusInfinity()),
      last_send_attempt_time(Timestamp::MinusInfinity()),
      retries(0),
      send_pending(false) {}

bool NackRequester::NackInfo::Expired(Timestamp at) const {
  return at >= created_at_time + TimeDelta::Millis(video_recovery::kRtxLifetimeMs);
}

NackRequester::NackRequester(std::shared_ptr<Clock> clock)
    : clock_(clock),
      reordering_histogram_(kNumReorderingBuckets, kMaxReorderedPackets),
      initialized_(false),
      rtt_(kDefaultRtt),
      has_rtt_sample_(false),
      keyframe_request_pending_(false),
      newest_seq_num_(0) {}

NackRequester::~NackRequester() {}

std::vector<uint16_t> NackRequester::ProcessNacks(
    std::optional<RetryDeadline> limit) {
  return GetNackBatch(kTimeOnly, limit);
}

std::optional<int64_t> NackRequester::FecRecoveryDelayMs(uint16_t sequence) const {
  if (!initialized_ || AheadOf(sequence, newest_seq_num_)) {
    return 0;
  }
  const auto it = nack_list_.find(sequence);
  if (it == nack_list_.end()) return std::nullopt;
  return std::max<int64_t>(0, (clock_->CurrentTime() - it->second.created_at_time).ms());
}

std::vector<uint16_t> NackRequester::OnReceivedPacket(uint16_t seq_num,
                                                      PacketSource source,
                                                      bool* missing_changed) {
  const bool is_recovered = source != PacketSource::kOriginal;
  if (missing_changed) *missing_changed = false;
  if (!initialized_) {
    newest_seq_num_ = seq_num;
    initialized_ = true;
    return {};
  }

  if (seq_num == newest_seq_num_) return {};

  if (AheadOf(newest_seq_num_, seq_num)) {
    // An out of order packet has been received.
    auto nack_list_it = nack_list_.find(seq_num);
    if (nack_list_it != nack_list_.end()) {
      // Karn's algorithm: an RTX received after more than one successful NACK
      // cannot be attributed to a specific request. Sampling from the first
      // request in that case folds retransmission backoff into the RTT and can
      // keep subsequent frames blocked for seconds.
      const auto& info = nack_list_it->second;
      if (source == PacketSource::kRtx && info.retries == 1 &&
          !info.tail_attempts && !info.send_pending &&
          info.sent_at_time.IsFinite()) {
        const int64_t rtt_sample_ms =
            (clock_->CurrentTime() - info.sent_at_time).ms();
        UpdateRtt(rtt_sample_ms);
      }
      if (!is_recovered) UpdateReorderingStatistics(seq_num);
      nack_list_.erase(nack_list_it);
      if (missing_changed) *missing_changed = true;
    }
    return {};
  }

  // Restored media advances the same sequence space as originals. A leading
  // repair also proves that any earlier, unseen packets are missing.
  if (missing_changed)
    *missing_changed = seq_num != static_cast<uint16_t>(newest_seq_num_ + 1);
  AddPacketsToNack(newest_seq_num_ + 1, seq_num);
  tail_.reset();
  newest_seq_num_ = seq_num;

  // More repairs from this block may follow synchronously. The timer will
  // request any remaining holes after the normal reordering delay.
  if (is_recovered) return {};
  return GetNackBatch(kSeqNumOnly);
}

void NackRequester::SetTailRequest(uint16_t last, Timestamp earliest,
                                   Timestamp deadline) {
  if (!initialized_ || last != newest_seq_num_ || !nack_list_.empty()) {
    tail_.reset();
    return;
  }
  const uint16_t next = last + 1;
  if (!tail_) tail_.emplace(next, next, earliest);
  tail_->created_at_time = earliest;
  tail_deadline_ = deadline;
}

Timestamp NackRequester::TailNackTime(Timestamp now) const {
  if (!tail_ || tail_->send_pending ||
      tail_->tail_attempts >= kMaxTailNackAttempts)
    return Timestamp::PlusInfinity();
  auto at = tail_->created_at_time;
  if (tail_->last_send_attempt_time.IsFinite()) {
    const auto interval = std::max(TimeDelta::Millis(30), rtt_);
    at = std::max(at, tail_->last_send_attempt_time + interval);
  }
  if (std::max(at, now) + rtt_ > tail_deadline_)
    return Timestamp::PlusInfinity();
  return at;
}

void NackRequester::OnNackBatchSent(
    const std::vector<uint16_t>& nack_batch, bool send_successful) {
  const Timestamp sent_at = clock_->CurrentTime();
  for (uint16_t sequence_number : nack_batch) {
    auto it = nack_list_.find(sequence_number);
    NackInfo* info = it == nack_list_.end() ? nullptr : &it->second;
    if (tail_ && tail_->seq_num == sequence_number) info = &*tail_;
    if (!info || !info->send_pending) continue;
    info->send_pending = false;
    info->last_send_attempt_time = sent_at;
    if (!send_successful) continue;
    ++info->retries;
    info->sent_at_time = sent_at;
    if (info->retries >= kMaxNackRetries && it != nack_list_.end())
      nack_list_.erase(it);
  }
}

bool NackRequester::ConsumeKeyFrameRequest() {
  const bool request_keyframe = keyframe_request_pending_;
  keyframe_request_pending_ = false;
  return request_keyframe;
}

void NackRequester::ClearUpTo(uint16_t seq_num) {
  if (!initialized_ || AheadOrAt(seq_num, newest_seq_num_)) {
    initialized_ = true;
    newest_seq_num_ = seq_num;
    tail_.reset();
  }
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

void NackRequester::UpdateRtt(int64_t rtt_ms) {
  if (rtt_ms <= 0 || rtt_ms > 2000) {
    return;
  }
  if (has_rtt_sample_) {
    rtt_ = TimeDelta::Millis((3 * rtt_.ms() + rtt_ms) / 4);
  } else {
    rtt_ = TimeDelta::Millis(rtt_ms);
    has_rtt_sample_ = true;
  }
}

void NackRequester::AddPacketsToNack(uint16_t seq_num_start,
                                     uint16_t seq_num_end) {
  // Remove old packets.
  auto it = nack_list_.lower_bound(seq_num_end - kMaxPacketAge);
  nack_list_.erase(nack_list_.begin(), it);

  uint16_t num_new_nacks = ForwardDiff(seq_num_start, seq_num_end);
  if (nack_list_.size() + num_new_nacks > kMaxNackPackets) {
    nack_list_.clear();
    LOG_WARN("NACK list full, clearing NACK list and requesting keyframe.");
    keyframe_request_pending_ = true;
    return;
  }

  for (uint16_t seq_num = seq_num_start; seq_num != seq_num_end; ++seq_num) {
    // An actual gap can be exposed while the speculative request is in
    // flight. Keep its send state but date the gap from confirmation.
    if (tail_ && seq_num == tail_->seq_num && tail_->tail_attempts) {
      tail_->created_at_time = clock_->CurrentTime();
      nack_list_.insert_or_assign(seq_num, *tail_);
      continue;
    }
    nack_list_.insert_or_assign(
        seq_num, NackInfo(seq_num, seq_num + WaitNumberOfPackets(0.5),
                          clock_->CurrentTime()));
  }
}

TimeDelta NackRequester::SendNackDelay() const {
  const int64_t rtt_ms = has_rtt_sample_ ? rtt_.ms() : kDefaultRtt.ms();
  return TimeDelta::Millis(
      std::clamp<int64_t>(rtt_ms / 4, 0, kMaxSendNackDelayMs));
}

Timestamp NackRequester::RetryAt(
    const NackInfo& info, Timestamp now,
    const std::optional<RetryDeadline>& limit) const {
  Timestamp at = info.created_at_time + SendNackDelay();
  if (info.last_send_attempt_time.IsFinite())
    at = std::max(at, info.last_send_attempt_time + kFailedSendRetryDelay);
  if (info.sent_at_time.IsFinite()) {
    const auto multiplier =
        video_recovery::NackRetryRttMultiplier(has_rtt_sample_, info.retries);
    at = std::max(at, info.sent_at_time + rtt_ * multiplier);
    // Keep the hole blocking dependent frames while a reply is in flight.
    // A first request or a gap outside a known frame keeps its usual timing.
    if (limit && has_rtt_sample_ && AheadOrAt(info.seq_num, limit->first) &&
        AheadOrAt(limit->last, info.seq_num) &&
        std::max(at, now) + rtt_ > limit->deadline)
      return Timestamp::PlusInfinity();
  }
  // Keep the gap visible to frame assembly after the repair window closes.
  if (info.Expired(std::max(at, now))) return Timestamp::PlusInfinity();
  return at;
}

Timestamp NackRequester::NextNackTime(std::optional<RetryDeadline> limit) const {
  const auto now = clock_->CurrentTime();
  Timestamp next = TailNackTime(now);
  for (const auto& [seq, info] : nack_list_) {
    if (!info.send_pending) next = std::min(next, RetryAt(info, now, limit));
  }
  return next;
}

std::vector<uint16_t> NackRequester::GetNackBatch(
    NackFilterOptions options, std::optional<RetryDeadline> limit) {
  // Called on worker_thread_.

  const bool by_time = options == kTimeOnly;
  Timestamp now = clock_->CurrentTime();
  std::vector<uint16_t> nack_batch;
  if (by_time && now >= TailNackTime(now)) {
    ++tail_->tail_attempts;
    tail_->send_pending = true;
    nack_batch.push_back(tail_->seq_num);
  }
  for (auto& [seq, info] : nack_list_) {
    if (info.send_pending || (!by_time && info.Expired(now))) continue;
    if (!by_time && (info.sent_at_time.IsFinite() ||
                     !AheadOrAt(newest_seq_num_, info.send_at_seq_num))) {
      continue;
    }
    // Once an original packet clears the reordering threshold, request the
    // gap immediately. Even a failed send must still respect the retry delay.
    if ((by_time || info.last_send_attempt_time.IsFinite()) &&
        now < RetryAt(info, now, limit)) {
      continue;
    }
    nack_batch.emplace_back(seq);
    // Commit retry counters and send time only after the transport reports
    // that the RTCP datagram was accepted.
    info.send_pending = true;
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
