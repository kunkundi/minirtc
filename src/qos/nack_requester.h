/*
 * @Author: DI JUNKUN
 * @Date: 2025-02-12
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NACK_REQUESTER_H_
#define _NACK_REQUESTER_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include "api/clock/clock.h"
#include "api/units/timestamp.h"
#include "histogram.h"
#include "rtc_base/numerics/sequence_number_util.h"

namespace minirtc {

using namespace webrtc;

class NackRequester {
 private:
  // Which fields to consider when deciding which packet to nack in
  // GetNackBatch.
  enum NackFilterOptions { kSeqNumOnly, kTimeOnly };

  struct NackInfo {
    NackInfo(uint16_t seq_num, uint16_t send_at_seq_num,
             Timestamp created_at_time);

    bool Expired(Timestamp at) const;

    uint16_t seq_num;
    uint16_t send_at_seq_num;
    Timestamp created_at_time;
    Timestamp sent_at_time;
    Timestamp last_send_attempt_time;
    int retries;
    bool send_pending;
    int tail_attempts = 0;
  };

 public:
  explicit NackRequester(std::shared_ptr<Clock> clock);
  ~NackRequester();

 public:
  enum class PacketSource { kOriginal, kRtx, kFec };
  // Query before OnReceivedPacket removes the hole. A leading repair
  // prevents a gap, an old sequence with no pending hole is a duplicate.
  std::optional<int64_t> FecRecoveryDelayMs(uint16_t sequence) const;
  std::vector<uint16_t> OnReceivedPacket(uint16_t seq_num, PacketSource source,
                                         bool* missing_changed = nullptr);

  struct RetryDeadline {
    uint16_t first;
    uint16_t last;
    Timestamp deadline;
  };
  // A possible missing marker is not a confirmed gap. Only the frame
  // assembler can tell whether probing the next sequence is appropriate.
  void SetTailRequest(uint16_t last, Timestamp earliest, Timestamp deadline);
  void CancelTailRequest() { tail_.reset(); }
  std::vector<uint16_t> ProcessNacks(
      std::optional<RetryDeadline> limit = std::nullopt);
  Timestamp NextNackTime(std::optional<RetryDeadline> limit = std::nullopt) const;
  void OnNackBatchSent(const std::vector<uint16_t>& nack_batch,
                       bool send_successful);
  bool ConsumeKeyFrameRequest();
  bool HasPendingNacks() const { return !nack_list_.empty(); }
  std::optional<Timestamp> FirstMissingTime(
      std::optional<uint16_t> through_sequence = std::nullopt) const;
  int64_t RttMs() const { return rtt_.ms(); }
  bool HasRttSample() const { return has_rtt_sample_; }
  void UpdateRtt(int64_t rtt_ms);
  void ClearUpTo(uint16_t seq_num);

 private:
  void AddPacketsToNack(uint16_t seq_num_start, uint16_t seq_num_end);
  std::vector<uint16_t> GetNackBatch(
      NackFilterOptions options, std::optional<RetryDeadline> limit = std::nullopt);
  void UpdateReorderingStatistics(uint16_t seq_num);
  int WaitNumberOfPackets(float probability) const;
  // First-NACK delay, scaled by the measured RTT. Called with the requester
  // state consistent (same thread as the packet handlers).
  TimeDelta SendNackDelay() const;
  Timestamp RetryAt(const NackInfo& info, Timestamp now,
                    const std::optional<RetryDeadline>& limit) const;
  Timestamp TailNackTime(Timestamp now) const;

 private:
  std::shared_ptr<Clock> clock_;
  std::map<uint16_t, NackInfo, DescendingSeqNumComp<uint16_t>> nack_list_;
  std::optional<NackInfo> tail_;
  Timestamp tail_deadline_ = Timestamp::PlusInfinity();
  Histogram reordering_histogram_;
  bool initialized_;
  TimeDelta rtt_;
  bool has_rtt_sample_;
  bool keyframe_request_pending_;
  uint16_t newest_seq_num_;
};
}  // namespace minirtc

#endif
