/*
 * @Author: DI JUNKUN
 * @Date: 2025-01-03
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DATA_CHANNEL_RECEIVE_H_
#define _DATA_CHANNEL_RECEIVE_H_

#include <mutex>

#include "ice_agent.h"
#include "ikcp.h"
#include "media_channel.h"
#include "rtp_data_receiver.h"
#include "rtp_data_sender.h"
#include "rtp_packetizer.h"

namespace minirtc {

class DataChannelReceive : public MediaChannel,
                           public std::enable_shared_from_this<DataChannelReceive> {
 public:
  DataChannelReceive(TaskQueue& data_queue, const std::string& channel_name,
                     uint32_t ssrc, std::shared_ptr<IceAgent> ice_agent,
                     std::shared_ptr<IOStatistics> ice_io_statistics,
                     std::function<void(const char*, size_t)> on_receive_data,
                     bool use_reliable = false);
  virtual ~DataChannelReceive();

 public:
  void Initialize(rtp::PAYLOAD_TYPE payload_type);
  void Destroy();

  int OnReceiveRtpPacket(const char* data, size_t size);

  void OnSenderReport(const SenderReport& sender_report) {
    if (rtp_data_receiver_) {
      rtp_data_receiver_->OnSenderReport(sender_report);
    }
  }

 private:
  TaskQueue& data_queue_;
  std::string channel_name_;
  uint32_t ssrc_ = 0;
  bool use_reliable_ = false;
  const bool bulk_;
  bool ack_timer_pending_ = false;
  std::shared_ptr<IceAgent> ice_agent_ = nullptr;
  std::shared_ptr<IOStatistics> ice_io_statistics_ = nullptr;
  std::unique_ptr<RtpDataReceiver> rtp_data_receiver_ = nullptr;
  std::unique_ptr<RtpPacketizer> rtp_packetizer_ = nullptr;
  std::shared_ptr<RtpDataSender> rtp_data_sender_ = nullptr;
  std::function<void(const char*, size_t)> on_receive_data_ = nullptr;
  ikcpcb* kcp_ = nullptr;
  std::mutex kcp_mutex_;  // Protects all KCP operations

 private:
  bool InitKcpLocked();
  int OnKcpOutput(const char* data, int len);
  static int KcpOutputCallback(const char* buf, int len, ikcpcb* kcp,
                               void* user);

  void ReceiveKcpData(const char* data, size_t size);
};
}  // namespace minirtc

#endif
