#include "data_channel_receive.h"

#include <chrono>
#include <vector>

#include "bulk_data_channel.h"
#include "log.h"

namespace {
// Keep one complete KCP datagram inside one generic RTP payload.  See the
// matching setting in data_channel_send.cpp.
constexpr int kReliableDataKcpMtu = MAX_NALU_LEN;

uint32_t GetCurrentTimeMs() {
  using namespace std::chrono;
  return static_cast<uint32_t>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
          .count());
}
}  // namespace

namespace minirtc {

DataChannelReceive::DataChannelReceive(
    TaskQueue& data_queue, const std::string& channel_name, uint32_t ssrc,
    std::shared_ptr<IceAgent> ice_agent,
    std::shared_ptr<IOStatistics> ice_io_statistics,
    std::function<void(const char*, size_t)> on_receive_data, bool use_reliable)
    : data_queue_(data_queue),
      channel_name_(channel_name),
      ssrc_(ssrc),
      use_reliable_(use_reliable),
      bulk_(use_reliable && IsBulkDataChannel(channel_name)),
      ice_agent_(ice_agent),
      ice_io_statistics_(ice_io_statistics),
      on_receive_data_(on_receive_data) {}

DataChannelReceive::~DataChannelReceive() { Destroy(); }

void DataChannelReceive::Initialize(rtp::PAYLOAD_TYPE payload_type) {
  rtp_data_receiver_ = std::make_unique<RtpDataReceiver>(ice_io_statistics_);

  if (use_reliable_) {
    rtp_data_sender_ =
        std::make_shared<RtpDataSender>(data_queue_, ice_io_statistics_);
    rtp_packetizer_ = RtpPacketizer::Create(payload_type, ssrc_);

    rtp_data_sender_->SetSendDataFunc(send_packet_func_);
  }

  rtp_data_receiver_->SetOnReceiveData(
      [this](const char* data, size_t size) -> void {
        if (!use_reliable_) {
          if (on_receive_data_) {
            on_receive_data_(data, size);
          }
          return;
        }

        ReceiveKcpData(data, size);
      });

  rtp_data_receiver_->SetSendDataFunc([this](const char* data,
                                             size_t size) -> int {
    if (!ice_agent_) {
      LOG_ERROR("ice_agent_ is nullptr");
      return -1;
    }

    auto ice_state = ice_agent_->GetIceState();

    if (ICE_STATE_NULLPTR == ice_state || ICE_STATE_DESTROYED == ice_state) {
      LOG_ERROR("Ice is not connected, state = [{}]", (int)ice_state);
      return -2;
    }

    ice_io_statistics_->UpdateDataOutboundBytes((uint32_t)size);
    return ice_agent_->Send(data, size);
  });
}

void DataChannelReceive::Destroy() {
  if (rtp_data_sender_) rtp_data_sender_->Stop();
  std::lock_guard lock(kcp_mutex_);
  rtp_packetizer_.reset();
  if (kcp_) {
    ikcp_release(kcp_);
    kcp_ = nullptr;
  }
}

int DataChannelReceive::OnReceiveRtpPacket(const char* data, size_t size) {
  // RtpDataReceiver owns inbound byte and packet accounting.
  if (rtp_data_receiver_) {
    RtpPacket rtp_packet;
    rtp_packet.Build((uint8_t*)data, (uint32_t)size);
    rtp_data_receiver_->InsertRtpPacket(rtp_packet);
  }

  return 0;
}

bool DataChannelReceive::InitKcpLocked() {
  if (kcp_) return true;
  if (!rtp_packetizer_) return false;

  uint32_t conv = ssrc_;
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
  ikcp_nodelay(kcp_, 1, 10, 2, 1);
  ikcp_wndsize(kcp_, window, window);
  if (ikcp_setmtu(kcp_, kReliableDataKcpMtu) != 0) {
    LOG_ERROR("Failed to set KCP MTU for data channel [{}], mtu={}",
              channel_name_, kReliableDataKcpMtu);
    ikcp_release(kcp_);
    kcp_ = nullptr;
    return false;
  }
  kcp_->output = &DataChannelReceive::KcpOutputCallback;

  LOG_DEBUG("KCP initialized for data channel [{}], conv={}, ssrc={}",
           channel_name_, conv, ssrc_);
  return true;
}

int DataChannelReceive::OnKcpOutput(const char* data, int len) {
  if (!rtp_data_sender_ || !rtp_packetizer_) {
    LOG_ERROR("OnKcpOutput called before initialization");
    return -1;
  }

  std::vector<std::unique_ptr<RtpPacket>> rtp_packets =
      rtp_packetizer_->Build((uint8_t*)data, len, 0, true);

  if (rtp_packets.size() > 1) {
    LOG_ERROR(
        "KCP output segment split into {} RTP packets (violates rule 15), "
        "len={}, conv={}, channel={}",
        rtp_packets.size(), len, kcp_->conv, channel_name_);
  }

  return rtp_data_sender_->Enqueue(rtp_packets) ? len : -1;
}

int DataChannelReceive::KcpOutputCallback(const char* buf, int len, ikcpcb* kcp,
                                          void* user) {
  (void)kcp;
  if (!user || !buf || len <= 0) {
    return 0;
  }

  auto* self = static_cast<DataChannelReceive*>(user);
  return self->OnKcpOutput(buf, len);
}

void DataChannelReceive::ReceiveKcpData(const char* data, size_t size) {
  std::vector<std::vector<char>> received_messages;
  {
    std::lock_guard lock(kcp_mutex_);
    if (!InitKcpLocked()) return;
    const uint32_t now = GetCurrentTimeMs();
    const int result = ikcp_input(kcp_, data, static_cast<long>(size));
    if (result < 0) {
      LOG_ERROR("ikcp_input failed, ret={}, size={}, conv={}", result, size,
                kcp_->conv);
      return;
    }
    int length;
    while ((length = ikcp_peeksize(kcp_)) >= 0) {
      std::vector<char> message(static_cast<size_t>(length));
      if (ikcp_recv(kcp_, message.data(), length) < 0) break;
      received_messages.push_back(std::move(message));
    }

    // This half only emits ACKs and window advertisements. Flush after
    // draining so the peer sees the reopened window, including on a probe.
    ikcp_update(kcp_, now);
    if (!bulk_ || kcp_->probe || kcp_->ackcount >= kBulkAckBatch) {
      if (kcp_->ackcount || kcp_->probe) ikcp_flush(kcp_);
    } else if (kcp_->ackcount && !ack_timer_pending_) {
      ack_timer_pending_ = data_queue_.PostDelayedTask([weak = weak_from_this()] {
        if (auto self = weak.lock()) {
          std::lock_guard lock(self->kcp_mutex_);
          self->ack_timer_pending_ = false;
          if (self->kcp_ && self->kcp_->ackcount) ikcp_flush(self->kcp_);
        }
      }, 3);
      if (!ack_timer_pending_) ikcp_flush(kcp_);
    }
  }

  // Deliver all received messages outside the lock
  for (const auto& message : received_messages) {
    if (on_receive_data_) {
      on_receive_data_(message.data(), message.size());
    }
  }
}

}  // namespace minirtc
