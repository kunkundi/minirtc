#include "data_channel_send.h"

#include <chrono>
#include <limits>

#include "log.h"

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
    std::shared_ptr<IOStatistics> ice_io_statistics, bool use_reliable)
    : data_queue_(data_queue),
      channel_name_(channel_name),
      ice_agent_(ice_agent),
      ice_io_statistics_(ice_io_statistics),
      use_reliable_(use_reliable),
      rtp_data_sender_(
          std::make_shared<RtpDataSender>(data_queue, ice_io_statistics)) {}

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

  int ret = ikcp_send(kcp_, data, static_cast<int>(size));
  if (ret < 0) {
    LOG_ERROR("ikcp_send failed, ret={}", ret);
    return ret;
  }

  const uint32_t now = GetCurrentTimeMs();
  ikcp_update(kcp_, now);
  if (kcp_->nsnd_que) ikcp_flush(kcp_);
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

  ikcp_nodelay(kcp_, 1, 10, 2, 1);
  ikcp_wndsize(kcp_, 256, 256);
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
  int ret = ikcp_input(kcp_, (const char*)rtp_packet.Payload(),
                       static_cast<long>(rtp_packet.PayloadSize()));
  if (ret < 0) {
    LOG_ERROR("ikcp_input failed, ret={}, size={}, conv={}", ret, size,
              kcp_->conv);
    return -1;
  }

  ikcp_update(kcp_, now);
  if (kcp_->nsnd_que || kcp_->ackcount || kcp_->probe) ikcp_flush(kcp_);
  ScheduleUpdateLocked(now);
  return 0;
}

void DataChannelSend::ScheduleUpdateLocked(uint32_t now) {
  if (update_scheduled_ || ikcp_waitsnd(kcp_) == 0) return;
  // KCP time is modulo 2^32. Subtract before converting to a signed delay.
  const int32_t delay = static_cast<int32_t>(ikcp_check(kcp_, now) - now);
  update_scheduled_ = data_queue_.PostDelayedTask(
      [weak = weak_from_this()] {
        auto self = weak.lock();
        if (!self) return;
        std::lock_guard lock(self->kcp_mutex_);
        self->update_scheduled_ = false;
        if (!self->kcp_ || ikcp_waitsnd(self->kcp_) == 0) return;
        const uint32_t now = GetCurrentTimeMs();
        ikcp_update(self->kcp_, now);
        self->ScheduleUpdateLocked(now);
      },
      std::max<int32_t>(delay, 1));
}
}  // namespace minirtc
