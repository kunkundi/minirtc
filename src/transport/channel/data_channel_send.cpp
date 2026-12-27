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
constexpr int kGuardedQueueMs = 4;
constexpr unsigned kMinBulkRate = 64 * 1024;
constexpr unsigned kMaxBulkRate = 512 * 1024 * 1024;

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
      ResetBulkFeedbackLocked();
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

void DataChannelSend::ResetBulkFeedbackLocked() {
  bulk_jitter_ms_ = 0;
  sample_min_rtt_ms_ = 0;
  recent_delivery_rate_ = 0;
  gap_samples_left_ = 0;
  bulk_pressure_ = false;
  bulk_flight_limit_ = kBulkWindowSegments;
  guarded_flight_limit_ = kBulkWindowSegments;
}

void DataChannelSend::UpdateBulkRateLocked(uint32_t now, unsigned delivered) {
  // snd_queue can empty long before snd_buf drains. Keep sampling those
  // ACKs, but never count an idle gap as delivery time.
  if (!ikcp_waitsnd(kcp_)) {
    sample_start_.reset();
    delivered_bytes_ = 0;
    sample_min_rtt_ms_ = 0;
    bulk_pressure_ = false;
    return;
  }
  const int32_t rtt = kcp_->rx_srtt;
  if (!delivered || rtt <= 0) return;
  const auto probe = rtp_data_sender_->OnBulkDelivery();
  const bool guarded_probe = probe == BulkPacer::ProbeMode::kGuarded;
  const bool data_only = probe == BulkPacer::ProbeMode::kDataOnly;
  if (!guarded_probe) guarded_flight_limit_ = kBulkWindowSegments;

  // Use the minimum over the previous and current five-second windows.
  // A route change can age out without raising the baseline on every ACK.
  if (!baseline_rtt_ || now - rtt_window_start_ >= 5000) {
    baseline_rtt_ = baseline_rtt_ ? recent_min_rtt_ : rtt;
    recent_min_rtt_ = rtt;
    rtt_window_start_ = now;
  }
  recent_min_rtt_ = std::min(recent_min_rtt_, rtt);
  baseline_rtt_ = std::min(baseline_rtt_, rtt);
  // Share stall recovery on short paths. Keep the existing conservative
  // feedback loop for interactive sessions with a longer baseline RTT.
  const bool low_rtt = baseline_rtt_ < 40;
  const bool smooth_delivery = data_only || low_rtt;
  if (smooth_delivery) {
    // The sequence span includes selectively acknowledged segments. If
    // three ACK batches passed a hole, trim the window for the next few
    // samples. A pause with no ACKs at all should not trigger this limit.
    const uint32_t span = kcp_->snd_nxt - kcp_->snd_una;
    if (low_rtt && span >= kcp_->nsnd_buf + 3 * kBulkAckBatch) {
      gap_samples_left_ = 12;
    }
    sample_min_rtt_ms_ =
        sample_min_rtt_ms_ ? std::min(sample_min_rtt_ms_, rtt) : rtt;
    // A burst of ACKs can erase KCP's RTT variance within milliseconds.
    // Retain recent excursions across delivery samples, not individual ACKs.
    bulk_jitter_ms_ = std::max(bulk_jitter_ms_, rtt - baseline_rtt_);
    // Allow a Wi-Fi stall before resending the entire flight. Fast retransmit
    // still handles individual gaps without waiting for this timeout.
    const int headroom =
        2 * std::clamp(bulk_jitter_ms_, low_rtt ? 85 : 70, 200);
    kcp_->rx_minrto = baseline_rtt_ + headroom;
    kcp_->rx_rto = std::max(kcp_->rx_rto, kcp_->rx_minrto);
  } else {
    kcp_->rx_minrto = baseline_rtt_ + 30;
    // The rolling baseline can cross the threshold during a transfer.
    ResetBulkFeedbackLocked();
  }

  // The first ACK establishes the left edge of the delivery interval.
  if (!sample_start_) {
    sample_start_ = now;
    return;
  }
  delivered_bytes_ += uint64_t(delivered) * kcp_->mss;
  const uint32_t elapsed = now - *sample_start_;
  // Guarded probes take smaller steps than the bucket's 50% every 25 ms.
  // After a cut, allow delayed ACKs to catch up before estimating delivery.
  const int startup_ms = guarded_probe ? 12 : 25;
  const int probe_ms = data_only ? (low_rtt ? 70 : 100) : 40;
  const int interval_ms = bulk_startup_ ? startup_ms : probe_ms;
  const int sample_ms = smooth_delivery
                            ? std::clamp(baseline_rtt_, interval_ms, 250)
                            : std::clamp(rtt, 40, 250);
  if (elapsed < static_cast<uint32_t>(sample_ms)) return;

  const uint64_t rate = delivered_bytes_ * 1000 / elapsed;
  sample_start_ = now;
  delivered_bytes_ = 0;
  if (smooth_delivery) {
    UpdatePacingLocked(rate, rtt, low_rtt, probe);
    return;
  }
  const int margin = std::clamp(baseline_rtt_ / 4, 10, 20);
  if (rtt > baseline_rtt_ + margin) {
    // Leave room for interactive traffic and use smaller probes after a cut.
    bulk_startup_ = false;
    bulk_rate_ = std::clamp<uint64_t>(rate * 85 / 100, kMinBulkRate, bulk_rate_);
  } else if (guarded_probe && kcp_->nsnd_buf > kBulkAckBatch &&
             uint64_t(kcp_->nsnd_buf - kBulkAckBatch) * kcp_->mss * 1000 >
                 rate * (baseline_rtt_ + kGuardedQueueMs)) {
    // Smoothed RTT lags a growing queue. Allow one delayed ACK batch and
    // 4 ms beyond the measured bandwidth-delay product. A short sample
    // can be noisy, so trim at most a quarter without ending startup.
    const unsigned floor = std::max(kMinBulkRate, bulk_rate_ * 3 / 4);
    bulk_rate_ = std::clamp<uint64_t>(rate * 85 / 100, floor, bulk_rate_);
  } else if (!bulk_paused_ && kcp_->nsnd_que) {
    // Grow only on demonstrated delivery. A short RTT alone says nothing
    // about capacity, particularly on a bandwidth-limited local link.
    const unsigned startup_gain = guarded_probe ? 115 : 130;
    const unsigned gain = bulk_startup_ ? startup_gain : 106;
    const auto target = std::min<uint64_t>(bulk_rate_, rate) * gain / 100;
    bulk_rate_ = std::clamp<uint64_t>(target, bulk_rate_, kMaxBulkRate);
  }
}

void DataChannelSend::UpdatePacingLocked(uint64_t rate, int32_t rtt, bool low_rtt,
                                        BulkPacer::ProbeMode probe) {
  const bool data_only = probe == BulkPacer::ProbeMode::kDataOnly;
  const bool guarded = probe == BulkPacer::ProbeMode::kGuarded;
  bulk_jitter_ms_ -= (bulk_jitter_ms_ + 7) / 8;
  const int margin = data_only ? std::clamp(baseline_rtt_ / 2, 20, 60) : 10;
  // The last ACK after a radio stall can have a high RTT even though the
  // queue drained earlier in this sample. Hold the rate until ACKs recover.
  const int queue_rtt = low_rtt ? sample_min_rtt_ms_ : rtt;
  sample_min_rtt_ms_ = 0;
  const unsigned minimum_rate =
      low_rtt ? bulk_rate_ * 2 / 3 : bulk_rate_ * 3 / 4;
  // A media allocation can temporarily limit file delivery. Avoid a second
  // cut in the file sender unless the RTT also shows queue growth.
  const bool slow_delivery =
      rate < minimum_rate &&
      (data_only || queue_rtt > baseline_rtt_ + kGuardedQueueMs);
  const bool pressure =
      kcp_->nsnd_que && (queue_rtt > baseline_rtt_ + margin || slow_delivery);
  const bool backoff = pressure && bulk_pressure_;
  const bool can_probe = !pressure && !bulk_paused_ && kcp_->nsnd_que &&
                         rtt <= baseline_rtt_ + margin;
  const unsigned previous_rate = bulk_rate_;
  if (backoff) {
    bulk_startup_ = false;
    // Cut by 10-25% even if the sample only contains a few delayed ACKs.
    const unsigned floor = std::max(kMinBulkRate, bulk_rate_ * 3 / 4);
    const unsigned ceiling = std::max(floor, bulk_rate_ - bulk_rate_ / 10);
    bulk_rate_ = std::clamp<uint64_t>(rate, floor, ceiling);
  } else if (can_probe) {
    // Limit growth by both the current pace and confirmed payload delivery.
    // Allow for framing and timer jitter without trusting an ACK burst.
    unsigned gain = bulk_startup_ ? 150 : 120;
    if (guarded) {
      const bool recovering = bulk_rate_ < recent_delivery_rate_ ||
                              rtt < baseline_rtt_ + margin / 2;
      gain = bulk_startup_ || recovering ? 115 : 106;
    } else if (!data_only) {
      gain = bulk_startup_ ? (rtt < 10 ? 150 : 130) : 120;
    } else if (low_rtt && !bulk_startup_) {
      if (bulk_rate_ < recent_delivery_rate_) {
        gain = 145;
      } else if (rtt < baseline_rtt_ + margin / 2) {
        gain = 135;
      }
    }
    const auto target = std::min(uint64_t(bulk_rate_) * gain,
                                 rate * (low_rtt ? gain + 15 : gain)) / 100;
    bulk_rate_ = std::clamp<uint64_t>(target, bulk_rate_, kMaxBulkRate);
  }
  bulk_pressure_ = pressure;

  // A faster probe must not immediately expand the flight window. Carry
  // recent delivery through one late sample, but drain on sustained pressure.
  uint64_t flight_rate = bulk_rate_;
  int queue_ms = 2 * margin;
  if (low_rtt) {
    recent_delivery_rate_ -= (recent_delivery_rate_ + 15) / 16;
    if (can_probe) {
      recent_delivery_rate_ = std::max<uint64_t>(
          recent_delivery_rate_, std::min<uint64_t>(rate, previous_rate));
    }
    const auto delivered =
        backoff ? rate : std::max<uint64_t>(recent_delivery_rate_, rate);
    flight_rate = std::min<uint64_t>(bulk_rate_, delivered);
    if (gap_samples_left_) {
      --gap_samples_left_;
      queue_ms = 3 * margin / 2;
    }
  } else {
    recent_delivery_rate_ = 0;
    gap_samples_left_ = 0;
  }
  // Keep only four ms of queue headroom during interactive probes. Count
  // unacknowledged packets separately from KCP's sequence window so a
  // single lost packet doesn't block all sends behind that gap.
  if (guarded) {
    // Allow up to 10% for wire overhead, bounded by the previous pace.
    // Drain at measured payload delivery when pressure persists.
    const uint64_t pace =
        backoff ? flight_rate
                : std::min<uint64_t>(flight_rate * 11 / 10, previous_rate);
    const auto bytes = pace * (baseline_rtt_ + kGuardedQueueMs) / 1000;
    guarded_flight_limit_ = std::clamp<uint64_t>(
        bytes / kcp_->mss + kBulkAckBatch, 2 * kBulkAckBatch, kBulkWindowSegments);
  }
  const auto bytes = flight_rate * (baseline_rtt_ + queue_ms) / 1000;
  bulk_flight_limit_ = std::clamp<uint64_t>(
      bytes / kcp_->mss, 4 * kBulkAckBatch, kBulkWindowSegments);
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
  const unsigned room = guarded_flight_limit_ > kcp_->nsnd_buf
                            ? guarded_flight_limit_ - kcp_->nsnd_buf
                            : 0;
  const size_t admitted = std::min<size_t>(room, *allowance);
  kcp_->snd_wnd = std::min<size_t>(bulk_flight_limit_, flight + admitted);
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
