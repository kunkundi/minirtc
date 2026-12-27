/*
 * @Author: DI JUNKUN
 * @Date: 2025-01-03
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DATA_CHANNEL_SEND_H_
#define _DATA_CHANNEL_SEND_H_

#include <mutex>
#include <optional>

#include "bulk_data_channel.h"
#include "ice_agent.h"
#include "ikcp.h"
#include "media_channel.h"
#include "paced_sender.h"
#include "rtp_data_sender.h"
#include "rtp_packetizer.h"

namespace minirtc {

class DataChannelSend : public MediaChannel,
                        public std::enable_shared_from_this<DataChannelSend> {
 public:
  DataChannelSend(TaskQueue& data_queue, const std::string& channel_name,
                  std::shared_ptr<IceAgent> ice_agent,
                  std::shared_ptr<IOStatistics> ice_io_statistics,
                  bool use_reliable = false,
                  std::shared_ptr<BulkPacer> bulk_pacer = nullptr);
  virtual ~DataChannelSend();

 public:
  void Initialize(rtp::PAYLOAD_TYPE payload_type,
                  std::shared_ptr<PacedSender> packet_sender) override;
  void Destroy() override;

  uint32_t GetSsrc() override {
    if (rtp_data_sender_) {
      return rtp_data_sender_->GetSsrc();
    }
    return 0;
  }

  int SendData(const char* data, size_t size) override;

  int SendReliableData(const char* data, size_t size) override;

  void OnReceiverReport(const ReceiverReport& receiver_report) override {}

  int OnReceiveRtpPacket(const char* data, size_t size) override;

 private:
  TaskQueue& data_queue_;
  std::string channel_name_;
  bool use_reliable_ = false;
  const bool bulk_;
  unsigned bulk_rate_ = kInitialBulkBytesPerSecond;
  std::optional<uint32_t> sample_start_;
  uint64_t delivered_bytes_ = 0;
  int32_t baseline_rtt_ = 0;
  int32_t recent_min_rtt_ = 0;
  uint32_t rtt_window_start_ = 0;
  bool bulk_startup_ = true;
  bool bulk_paused_ = false;
  int32_t bulk_jitter_ms_ = 0;
  int32_t sample_min_rtt_ms_ = 0;
  unsigned recent_delivery_rate_ = 0;
  unsigned gap_samples_left_ = 0;
  bool bulk_pressure_ = false;
  unsigned bulk_flight_limit_ = kBulkWindowSegments;
  unsigned guarded_flight_limit_ = kBulkWindowSegments;
  void ResetBulkFeedbackLocked();
  void UpdateBulkRateLocked(uint32_t now, unsigned delivered);
  void UpdatePacingLocked(uint64_t rate, int32_t rtt, bool low_rtt,
                          BulkPacer::ProbeMode probe);
  void FlushBulkLocked(uint32_t now);
  std::shared_ptr<PacedSender> paced_sender_ = nullptr;
  std::shared_ptr<IceAgent> ice_agent_ = nullptr;
  std::shared_ptr<IOStatistics> ice_io_statistics_ = nullptr;
  std::unique_ptr<RtpPacketizer> rtp_packetizer_ = nullptr;
  std::shared_ptr<RtpDataSender> rtp_data_sender_ = nullptr;
  ikcpcb* kcp_ = nullptr;
  std::mutex kcp_mutex_;  // Protects all KCP operations

 private:
  bool InitKcpLocked();
  void ScheduleUpdateLocked(uint32_t now);
  bool update_scheduled_ = false;
  int OnKcpOutput(const char* data, int len);
  static int KcpOutputCallback(const char* buf, int len, ikcpcb* kcp,
                               void* user);
};
}  // namespace minirtc

#endif
