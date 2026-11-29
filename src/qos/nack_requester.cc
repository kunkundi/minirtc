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
// Upper bound for the first NACK of a missing packet. WebRTC's historical
// default of 10 ms exists to absorb reordering, but GetNackBatch already gates
// on the reordering histogram (send_at_seq_num / WaitNumberOfPackets), so the
// full delay is pure added latency on a short path: the repair cannot start
// until it expires. Scale it with the measured RTT instead and keep the old
// value only as a cap for long/high-variance paths.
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
                                                      bool is_recovered,
                                                      bool* missing_changed) {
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
      if (is_recovered && nack_list_it->second.retries == 1 &&
          !nack_list_it->second.sent_at_time.IsInfinite()) {
        const int64_t rtt_sample_ms =
            (clock_->CurrentTime() - nack_list_it->second.sent_at_time).ms();
        UpdateRtt(rtt_sample_ms);
      }
      nack_list_.erase(nack_list_it);
      if (missing_changed) *missing_changed = true;
    }
    if (!is_recovered) {
      UpdateReorderingStatistics(seq_num);
    }
    return {};
  }

  if (is_recovered) {
    recovered_list_.insert(seq_num);

    // Remove old ones so we don't accumulate recovered packets.
    auto it = recovered_list_.lower_bound(seq_num - kMaxPacketAge);
    if (it != recovered_list_.begin())
      recovered_list_.erase(recovered_list_.begin(), it);

    // Do not send nack for packets recovered by FEC or RTX.
    return {};
  }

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

    ++it->second.retries;
    it->second.sent_at_time = sent_at;
    if (it->second.retries >= kMaxNackRetries) {
      nack_list_.erase(it);
    }
  }
}

bool NackRequester::ConsumeKeyFrameRequest() {
  const bool request_keyframe = keyframe_request_pending_;
  keyframe_request_pending_ = false;
  return request_keyframe;
}

void NackRequester::ClearUpTo(uint16_t seq_num) {
  nack_list_.erase(nack_list_.begin(), nack_list_.upper_bound(seq_num));
  recovered_list_.erase(recovered_list_.begin(),
                        recovered_list_.upper_bound(seq_num));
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
    // Do not send nack for packets that are already recovered by FEC or RTX
    if (recovered_list_.find(seq_num) != recovered_list_.end()) continue;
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

Timestamp NackRequester::RetryAt(const NackInfo& info) const {
  Timestamp at = info.created_at_time + SendNackDelay();
  if (info.last_send_attempt_time.IsFinite())
    at = std::max(at, info.last_send_attempt_time + kFailedSendRetryDelay);
  if (info.sent_at_time.IsFinite()) {
    const auto multiplier =
        video_recovery::NackRetryRttMultiplier(has_rtt_sample_, info.retries);
    at = std::max(at, info.sent_at_time + rtt_ * multiplier);
  }
  return at;
}

Timestamp NackRequester::NextNackTime() const {
  Timestamp next = Timestamp::PlusInfinity();
  for (const auto& [seq, info] : nack_list_) {
    if (!info.send_pending) next = std::min(next, RetryAt(info));
  }
  return next;
}

std::vector<uint16_t> NackRequester::GetNackBatch(NackFilterOptions options) {
  // Called on worker_thread_.

  bool consider_seq_num = options != kTimeOnly;
  bool consider_timestamp = options != kSeqNumOnly;
  Timestamp now = clock_->CurrentTime();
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
        now >= RetryAt(it->second)) {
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
