#include "data_channel_send.h"

#include <algorithm>
#include <chrono>
#include <limits>

#include "log.h"
#include "minirtc_types.h"

namespace {
// RtpPacketizerGeneric emits at most MAX_NALU_LEN payload bytes per RTP
// packet.  KCP output is a datagram, so allowing a KCP segment to exceed that
// limit would split one datagram into multiple RTP payloads.  The receiver
// passes every RTP payload directly to ikcp_input(), which cannot reassemble
// that second layer of fragmentation.
constexpr int kReliableDataKcpMtu = MAX_NALU_LEN;

uint32_t GetCurrentTimeMs() {
  using namespace std::chrono;
  return static_cast<uint32_t>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
          .count());
}
}  // namespace

namespace minirtc {

DataChannelSend::~DataChannelSend() { Destroy(); }

DataChannelSend::DataChannelSend(
    TaskQueue& data_queue, const std::string& channel_name,
    std::shared_ptr<IceAgent> ice_agent,
    std::shared_ptr<IOStatistics> ice_io_statistics, bool use_reliable,
    std::shared_ptr<BulkPacer> bulk_pacer)
    : data_queue_(data_queue),
      channel_name_(channel_name),
      use_reliable_(use_reliable),
      bulk_(use_reliable && IsBulkDataChannel(channel_name)),
      ice_agent_(ice_agent),
      ice_io_statistics_(ice_io_statistics),
      rtp_data_sender_(std::make_shared<RtpDataSender>(
          data_queue, ice_io_statistics, bulk_, std::move(bulk_pacer))) {}

void DataChannelSend::Initialize(rtp::PAYLOAD_TYPE payload_type,
                                 std::shared_ptr<PacedSender> packet_sender) {
  paced_sender_ = packet_sender;
  rtp_packetizer_ =
      RtpPacketizer::Create(payload_type, rtp_data_sender_->GetSsrc());

  rtp_data_sender_->SetSendDataFunc(send_packet_func_);
}

void DataChannelSend::Destroy() {
  if (rtp_data_sender_) rtp_data_sender_->Stop();
  std::lock_guard lock(kcp_mutex_);
  rtp_packetizer_.reset();
  if (kcp_) {
    ikcp_release(kcp_);
    kcp_ = nullptr;
  }
}

int DataChannelSend::SendData(const char* data, size_t size) {
  std::lock_guard lock(kcp_mutex_);
  if (!rtp_data_sender_ || !rtp_packetizer_) {
    LOG_ERROR("DataChannelSend not initialized");
    return -1;
  }

  std::vector<std::unique_ptr<RtpPacket>> rtp_packets = rtp_packetizer_->Build(
      reinterpret_cast<uint8_t*>(const_cast<char*>(data)),
      static_cast<uint32_t>(size), 0, true);
  return rtp_data_sender_->Enqueue(rtp_packets) ? 0 : -1;
}

int DataChannelSend::SendReliableData(const char* data, size_t size) {
  std::lock_guard lock(kcp_mutex_);
  if (!use_reliable_ || !InitKcpLocked() ||
      size > static_cast<size_t>(std::numeric_limits<int>::max()))
    return -1;

  const uint32_t now = GetCurrentTimeMs();
  if (bulk_) {
    const size_t segments = (size + kcp_->mss - 1) / kcp_->mss;
    if (segments > 2 * kBulkWindowSegments) return -1;
    const auto pending = ikcp_waitsnd(kcp_);
    if (pending + segments > 2 * kBulkWindowSegments) return MiniRtcSendWouldBlock;
    // After an idle second, probe again before reusing a fast path's rate.
    if (!pending && now - kcp_->current >= 1000) {
      bulk_rate_ = kInitialBulkBytesPerSecond;
      baseline_rtt_ = 0;
      bulk_startup_ = true;
    }
  }
  int ret = ikcp_send(kcp_, data, static_cast<int>(size));
  if (ret < 0) {
    LOG_ERROR("ikcp_send failed, ret={}", ret);
    return ret;
  }

  if (!bulk_) {
    ikcp_update(kcp_, now);
    if (kcp_->nsnd_que) ikcp_flush(kcp_);
  } else if (!kcp_->updated || (size <= kcp_->mss && kcp_->nsnd_que == 1)) {
    // Start an idle channel or a small feedback message without a timer hop.
    FlushBulkLocked(now);
  }
  ScheduleUpdateLocked(now);
  return 0;
}

bool DataChannelSend::InitKcpLocked() {
  if (kcp_) return true;
  if (!rtp_packetizer_) return false;

  uint32_t conv = GetSsrc();
  if (conv == 0) {
    conv =
        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(this) & 0xffffffffu);
    LOG_ERROR("KCP conv fallback to object address, channel={}", channel_name_);
  }

  kcp_ = ikcp_create(conv, this);
  if (!kcp_) {
    LOG_ERROR("Failed to create KCP for data channel [{}]", channel_name_);
    return false;
  }

  const int window = bulk_ ? kBulkWindowSegments : 256;
  ikcp_nodelay(kcp_, 1, 10, bulk_ ? 3 : 2, 1);
  ikcp_wndsize(kcp_, window, window);
  // Allow a WAN RTT before the first sample. KCP adapts RTO on subsequent ACKs.
  if (bulk_) kcp_->rx_rto = 500;
  if (ikcp_setmtu(kcp_, kReliableDataKcpMtu) != 0) {
    LOG_ERROR("Failed to set KCP MTU for data channel [{}], mtu={}",
              channel_name_, kReliableDataKcpMtu);
    ikcp_release(kcp_);
    kcp_ = nullptr;
    return false;
  }
  kcp_->output = &DataChannelSend::KcpOutputCallback;

  LOG_DEBUG("KCP initialized for data channel [{}], conv={}, ssrc={}",
           channel_name_, conv, GetSsrc());
  return true;
}

int DataChannelSend::OnKcpOutput(const char* data, int len) {
  if (!rtp_data_sender_ || !rtp_packetizer_) {
    LOG_ERROR("OnKcpOutput called before initialization");
    return -1;
  }

  std::vector<std::unique_ptr<RtpPacket>> rtp_packets =
      rtp_packetizer_->Build((uint8_t*)data, len, 0, true);

  if (rtp_packets.size() > 1) {
    LOG_ERROR(
        "KCP output segment split into {} RTP packets (violates rule 15), "
        "len={}, conv={}",
        rtp_packets.size(), len, kcp_->conv);
  }

  return rtp_data_sender_->Enqueue(rtp_packets) ? len : -1;
}

int DataChannelSend::KcpOutputCallback(const char* buf, int len, ikcpcb* kcp,
                                       void* user) {
  (void)kcp;
  if (!user || !buf || len <= 0) {
    return 0;
  }

  auto* self = static_cast<DataChannelSend*>(user);
  return self->OnKcpOutput(buf, len);
}

int DataChannelSend::OnReceiveRtpPacket(const char* data, size_t size) {
  if (!use_reliable_) {
    return -1;
  }

  RtpPacket rtp_packet;
  rtp_packet.Build((uint8_t*)data, (uint32_t)size);

  std::lock_guard lock(kcp_mutex_);
  if (!InitKcpLocked()) return -1;
  const uint32_t now = GetCurrentTimeMs();
  kcp_->current = now;  // ikcp_input uses this timestamp for RTT samples.
  const auto outstanding = kcp_->nsnd_buf;
  int ret = ikcp_input(kcp_, (const char*)rtp_packet.Payload(),
                       static_cast<long>(rtp_packet.PayloadSize()));
  if (ret < 0) {
    LOG_ERROR("ikcp_input failed, ret={}, size={}, conv={}", ret, size,
              kcp_->conv);
    return -1;
  }

  if (bulk_) {
    UpdateBulkRateLocked(now, outstanding - kcp_->nsnd_buf);
  } else {
    ikcp_update(kcp_, now);
    if (kcp_->nsnd_que || kcp_->ackcount || kcp_->probe) ikcp_flush(kcp_);
  }
  ScheduleUpdateLocked(now);
  return 0;
}

void DataChannelSend::UpdateBulkRateLocked(uint32_t now, unsigned delivered) {
  // snd_queue can empty long before snd_buf drains. Keep sampling those
  // ACKs, but never count an idle gap as delivery time.
  if (!ikcp_waitsnd(kcp_)) {
    sample_start_.reset();
    delivered_bytes_ = 0;
    return;
  }
  const int32_t rtt = kcp_->rx_srtt;
  if (!delivered || rtt <= 0) return;
  const auto probe = rtp_data_sender_->OnBulkDelivery();
  const bool guarded_probe = probe == BulkPacer::ProbeMode::kGuarded;
  const bool data_only = probe == BulkPacer::ProbeMode::kDataOnly;

  // Use the minimum over the previous and current five-second windows.
  // A route change can age out without raising the baseline on every ACK.
  if (!baseline_rtt_ || now - rtt_window_start_ >= 5000) {
    baseline_rtt_ = baseline_rtt_ ? recent_min_rtt_ : rtt;
    recent_min_rtt_ = rtt;
    rtt_window_start_ = now;
  }
  recent_min_rtt_ = std::min(recent_min_rtt_, rtt);
  baseline_rtt_ = std::min(baseline_rtt_, rtt);
  // Keep KCP's 30 ms low-latency RTO floor as headroom above the path RTT
  // so a video burst need not trigger a burst of file retransmissions.
  kcp_->rx_minrto = baseline_rtt_ + 30;

  // The first ACK establishes the left edge of the delivery interval.
  if (!sample_start_) {
    sample_start_ = now;
    return;
  }
  delivered_bytes_ += uint64_t(delivered) * kcp_->mss;
  const uint32_t elapsed = now - *sample_start_;
  const int sample_ms = std::clamp(rtt, bulk_startup_ ? 4 : 40, 250);
  if (elapsed < static_cast<uint32_t>(sample_ms)) return;

  const uint64_t rate = delivered_bytes_ * 1000 / elapsed;
  sample_start_ = now;
  delivered_bytes_ = 0;
  // File-only links can absorb an extra ACK/timer interval. A single
  // delayed batch on Wi-Fi need not trigger the interactive latency cut.
  const int margin = data_only ? std::clamp(baseline_rtt_ / 2, 20, 40)
                               : std::clamp(baseline_rtt_ / 4, 10, 20);
  if (rtt > baseline_rtt_ + margin) {
    // Leave room for interactive traffic and use smaller probes after a cut.
    bulk_startup_ = false;
    bulk_rate_ = std::clamp<uint64_t>(rate * 85 / 100, 64 * 1024, bulk_rate_);
  } else if (guarded_probe && kcp_->nsnd_buf > kBulkAckBatch &&
             uint64_t(kcp_->nsnd_buf - kBulkAckBatch) * kcp_->mss * 1000 >
                 rate * (baseline_rtt_ + 4)) {
    // Smoothed RTT lags a growing queue. Allow one delayed ACK batch and
    // 4 ms beyond the measured bandwidth-delay product. A short sample
    // can be noisy, so trim at most a quarter without ending startup.
    const unsigned floor = std::max(64u * 1024, bulk_rate_ * 3 / 4);
    bulk_rate_ = std::clamp<uint64_t>(rate * 85 / 100, floor, bulk_rate_);
  } else if (!bulk_paused_ && kcp_->nsnd_que) {
    // Grow only on demonstrated delivery. A short RTT alone says nothing
    // about capacity, particularly on a bandwidth-limited local link.
    const unsigned startup_gain = guarded_probe ? 115 : (rtt < 10 ? 150 : 130);
    // Delivery counts payload, but the pacer charges wire bytes. After a
    // cut, 6% can be less than the framing cost and leave a file-only
    // sender stuck at its floor. Probe on ACKs while the queue is short.
    const unsigned gain = bulk_startup_ ? startup_gain : (data_only ? 125 : 106);
    const auto target = std::min<uint64_t>(bulk_rate_, rate) * gain / 100;
    bulk_rate_ = std::clamp<uint64_t>(target, bulk_rate_, 512ULL * 1024 * 1024);
  }
}

void DataChannelSend::FlushBulkLocked(uint32_t now) {
  const auto allowance = rtp_data_sender_->BulkAllowance(bulk_rate_, kcp_->mtu);
  if (!allowance) return;
  bulk_paused_ = *allowance == 0;
  // A zero allowance still services KCP timers for outstanding segments.
  if (bulk_paused_ && !kcp_->nsnd_buf) return;
  // Start KCP's retransmission clock close to the actual socket send. Leave
  // excess new segments in snd_queue, where their RTO has not started yet.
  const uint32_t flight = kcp_->snd_nxt - kcp_->snd_una;
  kcp_->snd_wnd = std::min<size_t>(kBulkWindowSegments, flight + *allowance);
  if (!kcp_->updated || static_cast<int32_t>(now - kcp_->ts_flush) >= 0) {
    ikcp_update(kcp_, now);
  } else if (!bulk_paused_ && kcp_->nsnd_que) {
    kcp_->current = now;
    ikcp_flush(kcp_);
  }
}

void DataChannelSend::ScheduleUpdateLocked(uint32_t now) {
  if (update_scheduled_ || ikcp_waitsnd(kcp_) == 0) return;
  // KCP time is modulo 2^32. Subtract before converting to a signed delay.
  int32_t delay;
  if (bulk_) {
    const uint32_t window = std::min<uint32_t>(kBulkWindowSegments, kcp_->rmt_wnd);
    const uint32_t flight = kcp_->snd_nxt - kcp_->snd_una;
    delay = !bulk_paused_ && kcp_->nsnd_que && flight < window ? 1 : 10;
  } else {
    delay = static_cast<int32_t>(ikcp_check(kcp_, now) - now);
  }
  update_scheduled_ = data_queue_.PostDelayedTask(
      [weak = weak_from_this()] {
        auto self = weak.lock();
        if (!self) return;
        std::lock_guard lock(self->kcp_mutex_);
        self->update_scheduled_ = false;
        if (!self->kcp_ || ikcp_waitsnd(self->kcp_) == 0) return;
        const uint32_t now = GetCurrentTimeMs();
        if (self->bulk_) self->FlushBulkLocked(now);
        else ikcp_update(self->kcp_, now);
        self->ScheduleUpdateLocked(now);
      },
      std::max<int32_t>(delay, 1));
}
}  // namespace minirtc
