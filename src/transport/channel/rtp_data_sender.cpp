#include "rtp_data_sender.h"

#include <algorithm>
#include <array>

#include "bulk_data_channel.h"

#include "common.h"

namespace minirtc {

RtpDataSender::RtpDataSender(TaskQueue& queue,
                             std::shared_ptr<IOStatistics> statistics, bool pace_bulk)
    : queue_(queue),
      statistics_(std::move(statistics)),
      ssrc_(GenerateUniqueSsrc()),
      pace_bulk_(pace_bulk),
      bytes_per_second_(kInitialBulkBytesPerSecond) {}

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
  // A KCP flush can retransmit an entire window in addition to the small
  // amount already admitted for pacing.
  const size_t capacity = pace_bulk_ ? 2 * kBulkWindowSegments : 1280;
  std::lock_guard lock(queue_mutex_);
  if (packets.size() > capacity - pending_.size()) return false;
  for (auto& packet : packets) pending_.push_back(std::move(packet));
  if (scheduled_) return true;
  if (pace_bulk_) next_batch_ = std::max(next_batch_, std::chrono::steady_clock::now());
  return ScheduleBatchLocked();
}

size_t RtpDataSender::BulkAllowance(unsigned bytes_per_second, unsigned mtu) {
  std::lock_guard lock(queue_mutex_);
  bytes_per_second_ = bytes_per_second;
  // KCP starts its RTT clock on admission. Even four queued packets can
  // look like tens of milliseconds of network delay at low rates.
  const auto now = std::chrono::steady_clock::now();
  if (next_batch_ > now + std::chrono::milliseconds(2)) return 0;
  const size_t target = 1 + bytes_per_second / (500 * mtu);
  return target - std::min(target, pending_.size());
}

bool RtpDataSender::ScheduleBatchLocked() {
  auto send = [self = shared_from_this()] { self->SendBatch(); };
  const auto now = std::chrono::steady_clock::now();
  if (pace_bulk_ && next_batch_ > now) {
    scheduled_ = queue_.PostDelayedHighPrecisionTask(
        std::move(send), std::chrono::ceil<std::chrono::microseconds>(next_batch_ - now));
  } else {
    scheduled_ = queue_.PostTask(std::move(send));
  }
  if (!scheduled_) pending_.clear();
  return scheduled_;
}

void RtpDataSender::SendBatch() {
  // Yield to other channels and KCP deadlines between bursts. Each channel
  // occupies at most one position on the connection's shared worker queue.
  std::array<std::unique_ptr<RtpPacket>, 96> batch;
  size_t count = 0;
  {
    std::lock_guard lock(queue_mutex_);
    // Amortize timer wakeups on a fast path while keeping a train below a
    // quarter millisecond of traffic, down to a single packet.
    const size_t limit = pace_bulk_
        ? std::clamp<size_t>(bytes_per_second_ / (4000 * MAX_NALU_LEN), 1, batch.size())
        : 16;
    size_t bytes = 0;
    while (count < limit && !pending_.empty()) {
      bytes += pending_.front()->Size();
      batch[count++] = std::move(pending_.front());
      pending_.pop_front();
    }
    if (pace_bulk_) {
      const auto service_time = std::chrono::microseconds(
          1000000ULL * bytes / bytes_per_second_);
      // Keep at most one batch of credit for a late wakeup. Charging from
      // the prior deadline avoids accumulating timer jitter on fast LANs.
      next_batch_ = std::max(next_batch_, std::chrono::steady_clock::now() - service_time)
                    + service_time;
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
