#include "rtp_data_sender.h"

#include <array>

#include "common.h"

namespace minirtc {

RtpDataSender::RtpDataSender(TaskQueue& queue,
                             std::shared_ptr<IOStatistics> statistics)
    : queue_(queue),
      statistics_(std::move(statistics)),
      ssrc_(GenerateUniqueSsrc()) {}

RtpDataSender::~RtpDataSender() { SSRCManager::Instance().DeleteSsrc(ssrc_); }

void RtpDataSender::SetSendDataFunc(
    std::function<int(const char*, size_t)> send) {
  std::lock_guard lock(send_mutex_);
  send_ = std::move(send);
}

void RtpDataSender::Stop() {
  SetSendDataFunc(nullptr);
  std::lock_guard lock(queue_mutex_);
  pending_.clear();
}

bool RtpDataSender::Enqueue(std::vector<std::unique_ptr<RtpPacket>>& packets) {
  if (packets.empty()) return true;
  constexpr size_t kMaxQueuedPackets = 1280;
  std::lock_guard lock(queue_mutex_);
  if (packets.size() > kMaxQueuedPackets - pending_.size()) return false;
  for (auto& packet : packets) pending_.push_back(std::move(packet));
  return scheduled_ || ScheduleBatchLocked();
}

bool RtpDataSender::ScheduleBatchLocked() {
  scheduled_ =
      queue_.PostTask([self = shared_from_this()] { self->SendBatch(); });
  if (!scheduled_) pending_.clear();
  return scheduled_;
}

void RtpDataSender::SendBatch() {
  // Yield to other channels and KCP deadlines between bursts. Each channel
  // occupies at most one position on the connection's shared worker queue.
  std::array<std::unique_ptr<RtpPacket>, 16> batch;
  size_t count = 0;
  {
    std::lock_guard lock(queue_mutex_);
    while (count < batch.size() && !pending_.empty()) {
      batch[count++] = std::move(pending_.front());
      pending_.pop_front();
    }
  }
  bool disconnected = false;
  {
    std::lock_guard lock(send_mutex_);
    for (size_t i = 0; send_ && i < count; ++i) {
      const auto& packet = batch[i];
      const int result =
          send_(reinterpret_cast<const char*>(packet->Buffer().data()),
                packet->Size());
      if (result == -2) {
        disconnected = true;
        break;
      }
      if (result >= 0 && statistics_)
        statistics_->IncrementDataOutboundRtpPacketCount();
    }
  }
  std::lock_guard lock(queue_mutex_);
  if (disconnected) pending_.clear();
  scheduled_ = false;
  if (!pending_.empty()) ScheduleBatchLocked();
}
}  // namespace minirtc
