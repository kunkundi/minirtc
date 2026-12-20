/*
 * @Author: DI JUNKUN
 * @Date: 2025-02-12
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NACK_REQUESTER_H_
#define _NACK_REQUESTER_H_

#include <array>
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
             Timestamp created_at_time, TimeDelta initial_delay);

    uint16_t seq_num;
    uint16_t send_at_seq_num;
    Timestamp created_at_time;
    Timestamp first_request_time;
    Timestamp first_sent_at_time = Timestamp::MinusInfinity();
    Timestamp sent_at_time;
    Timestamp last_send_attempt_time;
    int retries;
    bool send_pending;
  };

 public:
  explicit NackRequester(std::shared_ptr<Clock> clock);
  ~NackRequester();

 public:
  enum class PacketSource { kOriginal, kRtx, kFec };
  struct RepairTiming {
    TimeDelta peak_rtt = TimeDelta::Zero();
    TimeDelta deviation = TimeDelta::Zero();
    TimeDelta exchange = TimeDelta::Zero();
    int64_t p90_ms = 0;
    size_t samples = 0;
  };

  std::vector<uint16_t> OnReceivedPacket(uint16_t seq_num, PacketSource source,
                                         bool* missing_changed = nullptr);

  std::vector<uint16_t> ProcessNacks();
  Timestamp NextNackTime() const;
  void OnNackBatchSent(const std::vector<uint16_t>& nack_batch,
                       bool send_successful);
  void OnTailNackSent(uint16_t sequence);
  RepairTiming GetRepairTiming(Timestamp now) const;
  bool HasRecentRtt(Timestamp now) const;
  std::optional<Timestamp> ExpectedRepairTime(
      uint16_t through_sequence, Timestamp soft_deadline) const;
  void ResetPathTiming();
  bool ConsumeKeyFrameRequest();
  bool HasPendingNacks() const { return !nack_list_.empty(); }
  bool IsNewestPacket(uint16_t sequence) const {
    return initialized_ && sequence == newest_seq_num_;
  }
  std::optional<Timestamp> FirstMissingTime(
      std::optional<uint16_t> through_sequence = std::nullopt) const;
  int64_t RttMs() const { return rtt_.ms(); }
  int64_t ReorderWaitMs(Timestamp now) const;
  bool HasRttSample() const { return has_rtt_sample_; }
  void UpdateRtt(int64_t rtt_ms);
  void ClearUpTo(uint16_t seq_num);
  bool ClearMissingRun(uint16_t end, uint16_t count,
                       std::vector<uint16_t>& nack_batch);

 private:
  void AddPacketsToNack(uint16_t seq_num_start, uint16_t seq_num_end);
  std::vector<uint16_t> GetNackBatch(NackFilterOptions options);
  void RecordRepair(Timestamp first_sent, Timestamp now);
  TimeDelta RecentRtt(Timestamp now) const;
  TimeDelta RtxLifetime() const;
  void UpdateReorderingStatistics(uint16_t seq_num);
  int WaitNumberOfPackets(float probability) const;
  TimeDelta SendNackDelay(Timestamp now) const;
  Timestamp RetryAt(const NackInfo& info, Timestamp now,
                    TimeDelta retry_rtt) const;

 private:
  std::shared_ptr<Clock> clock_;
  std::map<uint16_t, NackInfo, DescendingSeqNumComp<uint16_t>> nack_list_;
  Histogram reordering_histogram_;
  struct DelaySample {
    Timestamp received = Timestamp::MinusInfinity();
    int64_t delay_ms = 0;
  };
  struct TailRequest {
    uint16_t sequence;
    Timestamp first_sent;
    Timestamp last_sent;
  };
  static constexpr size_t kReorderSamples = 8;
  static constexpr size_t kRepairSamples = 16;
  std::array<DelaySample, kReorderSamples> recent_reordering_{};
  size_t next_reorder_sample_ = 0;
  std::optional<TailRequest> tail_request_;
  std::array<DelaySample, 8> recent_rtt_{};
  std::array<DelaySample, kRepairSamples> recent_repairs_{};
  size_t next_rtt_sample_ = 0;
  size_t next_repair_sample_ = 0;
  TimeDelta rtt_deviation_ = TimeDelta::Zero();
  bool initialized_;
  TimeDelta rtt_;
  bool has_rtt_sample_;
  bool keyframe_request_pending_;
  uint16_t newest_seq_num_;
};
}  // namespace minirtc

#endif
