/*
 * @Author: DI JUNKUN
 * @Date: 2023-11-24
 * Copyright (c) 2023 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _RTP_DATA_SENDER_H_
#define _RTP_DATA_SENDER_H_

#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>

#include "bulk_data_channel.h"

#include "io_statistics.h"
#include "rtp_packet.h"
#include "task_queue.h"

namespace minirtc {

class RtpDataSender : public std::enable_shared_from_this<RtpDataSender> {
 public:
  RtpDataSender(TaskQueue& queue, std::shared_ptr<IOStatistics> statistics,
                bool pace_bulk = false, std::shared_ptr<BulkPacer> bulk_pacer = nullptr);
  ~RtpDataSender();

  bool Enqueue(std::vector<std::unique_ptr<RtpPacket>>& packets);
  void SetSendDataFunc(std::function<int(const char*, size_t)> send);
  void Stop();
  BulkPacer::ProbeMode OnBulkDelivery() {
    return bulk_pacer_ ? bulk_pacer_->OnDelivery() : BulkPacer::ProbeMode::kNone;
  }
  // Capacity available for new KCP output, allowing about two ms of local pacing.
  // nullopt defers the entire flush. Zero permits only retransmission.
  std::optional<size_t> BulkAllowance(unsigned bytes_per_second, unsigned mtu);
  uint32_t GetSsrc() const { return ssrc_; }

 private:
  bool ScheduleBatchLocked();
  void SendBatch();

  TaskQueue& queue_;
  std::shared_ptr<IOStatistics> statistics_;
  const uint32_t ssrc_;
  std::mutex send_mutex_;
  std::function<int(const char*, size_t)> send_;
  std::mutex queue_mutex_;
  std::deque<std::unique_ptr<RtpPacket>> pending_;
  bool scheduled_ = false;
  const bool pace_bulk_;
  const std::shared_ptr<BulkPacer> bulk_pacer_;
  unsigned bytes_per_second_;
  std::chrono::steady_clock::time_point next_batch_{};
};
}  // namespace minirtc

#endif
