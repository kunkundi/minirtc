#include "web_media_handler.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include "log.h"
#include "rtp_defines.h"

namespace minirtc {
namespace {
constexpr size_t kMaxQueuedBytes = 1024 * 1024;
constexpr int kKeyframeDeadlineMs = 2000;
constexpr size_t kMaxCacheBytes = 2 * 1024 * 1024;
constexpr size_t kPacketOverhead = 64;
// Negotiated in DataChannelConnection::AddVideo. Timestamp at pacer departure,
// so browser delay estimation does not mistake our pacing for network queuing.
constexpr uint8_t kAbsSendTimeId = WebVideoFeedback::kAbsSendTimeId;
void AddSendTimeExtension(::rtc::Message& packet) {
  if (packet.size() < 12) return;
  auto* p = reinterpret_cast<uint8_t*>(packet.data());
  const size_t offset = 12 + (p[0] & 15) * 4;
  if ((p[0] & 16) || offset > packet.size()) return;
  packet.insert(packet.begin() + offset, 8, std::byte{0});
  p = reinterpret_cast<uint8_t*>(packet.data());
  p[0] |= 16;
  p[offset] = 0xbe;
  p[offset + 1] = 0xde;
  p[offset + 3] = 1;
  p[offset + 4] = (kAbsSendTimeId << 4) | 2;
}
void StampSendTime(::rtc::Message& packet) {
  auto* p = reinterpret_cast<uint8_t*>(packet.data());
  const size_t offset = 12 + (p[0] & 15) * 4;
  if (!(p[0] & 16) || offset + 8 > packet.size() || p[offset] != 0xbe ||
      p[offset + 1] != 0xde || p[offset + 4] != ((kAbsSendTimeId << 4) | 2))
    return;
  // Absolute Send Time is the middle 24 bits of NTP (6.18). The Unix/NTP
  // epoch difference is an exact multiple of its 64-second wrap interval.
  const uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const uint32_t stamp =
      ((us / 1000000 & 63) << 18) | ((us % 1000000 << 18) / 1000000);
  p[offset + 5] = stamp >> 16;
  p[offset + 6] = stamp >> 8;
  p[offset + 7] = stamp;
}
uint16_t Read16(const uint8_t* p) { return uint16_t(p[0]) << 8 | p[1]; }
uint32_t Read32(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 |
         p[3];
}
uint64_t PacketKey(uint32_t ssrc, uint16_t seq) {
  return uint64_t(ssrc) << 16 | seq;
}
size_t PayloadOffset(const ::rtc::Message& packet) {
  const auto* p = reinterpret_cast<const uint8_t*>(packet.data());
  if (packet.size() < 12) return 0;
  size_t offset = 12 + (p[0] & 15) * 4;
  if (p[0] & 16) {
    if (offset + 4 > packet.size()) return 0;
    offset += 4 + Read16(p + offset + 2) * 4;
  }
  return offset < packet.size() ? offset : 0;
}

// RFC 4588: preserve the marker, media timestamp and CSRCs. The RTX stream
// gets a fresh sequence at departure, even for another retry of the same OSN.
::rtc::message_ptr BuildRtx(const ::rtc::Message& original,
                            const WebVideoFeedback& feedback) {
  const auto offset = PayloadOffset(original);
  if (!offset) return nullptr;
  auto packet = std::make_shared<::rtc::Message>(original);
  if ((original.front() & std::byte{0x20}) != std::byte{0}) {
    const size_t padding = std::to_integer<uint8_t>(original.back());
    if (!padding || padding >= original.size() - offset) return nullptr;
    packet->resize(original.size() - padding);
  }
  packet->insert(packet->begin() + offset, {original[2], original[3]});
  auto* p = reinterpret_cast<uint8_t*>(packet->data());
  p[0] &= ~0x20;
  p[1] = (p[1] & 0x80) | feedback.rtx_pt;
  p[8] = feedback.rtx_ssrc >> 24;
  p[9] = feedback.rtx_ssrc >> 16;
  p[10] = feedback.rtx_ssrc >> 8;
  p[11] = feedback.rtx_ssrc;
  packet->stream = feedback.rtx_ssrc;
  return packet;
}

bool IsKeyFrame(const ::rtc::Message& packet) {
  const auto* p = reinterpret_cast<const uint8_t*>(packet.data());
  size_t offset = PayloadOffset(packet);
  if (!offset) return false;
  const auto pt = p[1] & 0x7f;
  if (pt == rtp::AV1) {
    // The first RTP packet of a new coded video sequence has N=1 and Z=0.
    return packet.size() - offset > 1 && (p[offset] & 0x88) == 0x08;
  }
  const bool hevc = pt == rtp::H265;
  const size_t header_size = hevc ? 2 : 1;
  const auto nal_type = [hevc](uint8_t first) {
    return hevc ? (first >> 1) & 0x3f : first & 0x1f;
  };
  const auto is_random_access = [hevc](int type) {
    return hevc ? type >= 16 && type <= 21 : type == 5;
  };
  if (packet.size() - offset < header_size) return false;
  const int type = nal_type(p[offset]);
  if (is_random_access(type)) return true;
  offset += header_size;
  if (type == (hevc ? 49 : 28) && offset < packet.size()) {
    const uint8_t fu = p[offset];
    return (fu & 0x80) && is_random_access(fu & (hevc ? 0x3f : 0x1f));
  }
  if (type == (hevc ? 48 : 24)) {
    while (offset + 2 <= packet.size()) {
      const size_t size = Read16(p + offset);
      offset += 2;
      if (size < header_size || size > packet.size() - offset) break;
      if (is_random_access(nal_type(p[offset]))) return true;
      offset += size;
    }
  }
  return false;
}
}  // namespace

int64_t WebMediaHandler::NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

WebMediaHandler::WebMediaHandler(int max_network_bps) : qos_(NowMs(), max_network_bps) {
  budget_ = qos_.Update(NowMs(), 0);
  worker_ = std::thread([this] { Run(); });
}
WebMediaHandler::~WebMediaHandler() { Stop(); }

void WebMediaHandler::Stop() {
  {
    std::lock_guard lock(mutex_);
    stopped_ = true;
  }
  wake_.notify_all();
  if (worker_.joinable()) worker_.join();
  std::lock_guard lock(mutex_);
  packets_.clear();
  cache_.clear();
  queued_bytes_ = cache_bytes_ = 0;
}

void WebMediaHandler::RegisterStream(
    uint32_t ssrc, std::shared_ptr<::rtc::RtcpSrReporter> reporter,
    WebVideoFeedback feedback) {
  std::lock_guard lock(mutex_);
  auto [it, inserted] = streams_.try_emplace(ssrc);
  auto& stream = it->second;
  if (!inserted) {
    // Pending packets and cached repairs use the previous SDP mapping.
    DiscardStreamPacketsLocked(ssrc);
    stream.waiting_for_keyframe = stream.request_keyframe = true;
  }
  stream.reporter = std::move(reporter);
  stream.feedback = feedback;
  // Keep the sequence for the same SSRC even if RTX is temporarily disabled.
  if (feedback.rtx_ssrc) {
    auto config = std::make_shared<::rtc::RtpPacketizationConfig>(
        feedback.rtx_ssrc, stream.reporter ? stream.reporter->rtpConfig->cname : "",
        feedback.rtx_pt, 90000);
    if (stream.rtx_sequence_ssrc != feedback.rtx_ssrc) {
      stream.rtx_sequence_ssrc = feedback.rtx_ssrc;
      stream.next_rtx_sequence = config->sequenceNumber;
    }
    stream.rtx_reporter = std::make_shared<::rtc::RtcpSrReporter>(config);
  } else {
    stream.rtx_reporter.reset();
  }
}

int WebMediaHandler::QueueDelayLocked(int64_t now_ms) const {
  if (packets_.empty()) return 0;
  // Repairs are prepended, media is appended in arrival order. Only the
  // repair prefix and the first media packet can contain the oldest packet.
  int64_t oldest_ms = packets_.front().enqueued_ms;
  for (const auto& packet : packets_) {
    oldest_ms = std::min(oldest_ms, packet.enqueued_ms);
    if (!packet.repair) break;
  }
  const int64_t drain_ms =
      queued_bytes_ * 8000 / std::max(1, budget_.network_bps);
  return static_cast<int>(std::min<int64_t>(
      10000, std::max(drain_ms, now_ms - oldest_ms)));
}

int WebMediaHandler::QueueDelayMs() {
  std::lock_guard lock(mutex_);
  return QueueDelayLocked(NowMs());
}

void WebMediaHandler::ObserveSenderReport(const ::rtc::message_ptr& message) {
  if (!message || message->size() < 28) return;
  const auto* p = reinterpret_cast<const uint8_t*>(message->data());
  if (p[1] != 200) return;
  std::lock_guard lock(mutex_);
  auto stream = streams_.find(Read32(p + 4));
  if (stream == streams_.end() || stopped_) return;
  auto& reports = stream->second.sender_reports;
  if (reports.size() >= 16) reports.clear();
  reports[Read32(p + 10)] = NowMs();
}

bool WebMediaHandler::CanEncode(uint32_t ssrc) {
  std::lock_guard lock(mutex_);
  const auto it = streams_.find(ssrc);
  if (stopped_ || it == streams_.end()) return false;
  const auto now = NowMs();
  if (!media_started_) {
    qos_.Start(now);
    media_started_ = true;
  }
  it->second.active_ms = now;
  return QueueDelayLocked(now) < 50;
}

bool WebMediaHandler::AdmitAudio(size_t payload_size) {
  std::lock_guard lock(mutex_);
  const size_t cost = payload_size + 12 + kPacketOverhead;
  if (stopped_ || audio_tokens_ < cost) return false;
  audio_tokens_ -= cost;
  // Audio is sent immediately; debit the aggregate pacer instead of adding
  // delay to speech. Video repays at most one audio packet of token debt.
  tokens_ -= cost;
  return true;
}

size_t WebMediaHandler::KeyframeBudgetBytes(int bitrate_bps) {
  return std::min<size_t>(kMaxQueuedBytes,
                          int64_t(std::max(0, bitrate_bps)) * kKeyframeDeadlineMs / 8000);
}

void WebMediaHandler::SetFrameDeadline(int deadline_ms) {
  std::lock_guard lock(mutex_);
  frame_deadline_ms_ = std::clamp(deadline_ms, 250, 1000);
}

bool WebMediaHandler::TakeKeyFrameRequest(uint32_t ssrc) {
  std::lock_guard lock(mutex_);
  auto it = streams_.find(ssrc);
  if (it == streams_.end()) return false;
  auto& stream = it->second;
  const auto now = NowMs();
  if ((!stream.request_keyframe && !stream.waiting_for_keyframe) ||
      (stream.last_keyframe_request_ms >= 0 &&
       now - stream.last_keyframe_request_ms < 500))
    return false;
  stream.last_keyframe_request_ms = now;
  stream.request_keyframe = false;
  return true;
}

WebQosController::Budget WebMediaHandler::Budget(uint32_t ssrc) {
  std::lock_guard lock(mutex_);
  auto budget = budget_;
  if (ssrc) {
    const auto now = NowMs();
    int active = 0;
    for (const auto& [id, state] : streams_)
      if (state.active_ms >= 0 && now - state.active_ms < 1000) ++active;
    budget.video_bps = std::max(16000, budget.video_bps / std::max(1, active));
    const auto it = streams_.find(ssrc);
    if (it != streams_.end()) {
      budget.decode_scale *= it->second.recovery_scale;
      budget.keyframe_scale = it->second.keyframe_scale;
    }
  }
  return budget;
}

bool WebMediaHandler::OnTelemetry(int64_t lost, int64_t expected, int rtt_ms,
                                  double jitter_ms, double decode_ms,
                                  double fps, bool frozen, int received_bps) {
  std::lock_guard lock(mutex_);
  if (stopped_) return false;
  const auto now = NowMs();
  if (!qos_.OnTelemetry(lost, expected, rtt_ms, jitter_ms, decode_ms, fps,
                        frozen, now, received_bps))
    return false;
  if (frozen) {
    for (auto& [ssrc, stream] : streams_) {
      if (stream.last_freeze_request_ms < 0 ||
          now - stream.last_freeze_request_ms >= 2000) {
        stream.request_keyframe = true;
        stream.last_freeze_request_ms = now;
      }
    }
  }
  return true;
}

void WebMediaHandler::RecoverLocked(uint32_t ssrc, int64_t now_ms,
                                    bool oversized, bool keyframe) {
  auto& stream = streams_.at(ssrc);
  stream.waiting_for_keyframe = stream.request_keyframe = true;
  if (oversized) {
    stream.recovery_scale = std::max(0.125, stream.recovery_scale * 0.5);
    stream.last_recovery_ms = now_ms;
  }
  if (oversized && keyframe) {
    qos_.OnKeyFrameBlocked(now_ms);
    if (stream.last_keyframe_failure_ms < 0 ||
        now_ms - stream.last_keyframe_failure_ms >= 1000) {
      if (++stream.blocked_keyframes >= 2)
        stream.keyframe_scale = std::max(0.125, stream.keyframe_scale * 0.5);
      stream.last_keyframe_failure_ms = now_ms;
      stream.keyframe_failure_bps = budget_.network_bps;
    }
  }
  DiscardStreamPacketsLocked(ssrc);
}

void WebMediaHandler::DiscardStreamPacketsLocked(uint32_t ssrc) {
  for (auto it = packets_.begin(); it != packets_.end();) {
    if (it->ssrc == ssrc) {
      queued_bytes_ -= it->message->size() + kPacketOverhead;
      it = packets_.erase(it);
    } else
      ++it;
  }
  for (auto it = cache_.begin(); it != cache_.end();) {
    if (it->second.packet.ssrc == ssrc) {
      cache_bytes_ -= it->second.packet.message->size();
      it = cache_.erase(it);
    } else
      ++it;
  }
}

void WebMediaHandler::outgoing(::rtc::message_vector& messages,
                               const ::rtc::message_callback& send) {
  std::lock_guard lock(mutex_);
  if (stopped_) {
    messages.clear();
    return;
  }
  const auto now = NowMs();
  // A packetizer invocation contains one complete encoded access unit.
  size_t bytes = 0;
  uint32_t ssrc = 0;
  bool keyframe = false;
  for (const auto& message : messages) {
    if (message->type == ::rtc::Message::Control || message->size() < 12)
      continue;
    ssrc = Read32(reinterpret_cast<const uint8_t*>(message->data()) + 8);
    const auto stream = streams_.find(ssrc);
    if (stream != streams_.end() && stream->second.feedback.abs_send_time)
      AddSendTimeExtension(*message);
    bytes += message->size() + kPacketOverhead;
    keyframe |= IsKeyFrame(*message);
  }
  auto it = streams_.find(ssrc);
  const int deadline_ms = keyframe ? kKeyframeDeadlineMs : frame_deadline_ms_;
  bool accept = it != streams_.end() && bytes > 0 &&
                (!it->second.waiting_for_keyframe || keyframe);
  if (accept &&
      (bytes + queued_bytes_ > kMaxQueuedBytes ||
       (bytes + queued_bytes_) * 8000 / std::max(1, budget_.network_bps) >
           deadline_ms)) {
    if (it->second.last_recovery_ms < 0 ||
        now - it->second.last_recovery_ms >= 1000)
      LOG_DEBUG("Web frame exceeds pacer budget: ssrc={} keyframe={} "
                "bytes={} queued={} network={} deadline_ms={}",
                ssrc, keyframe, bytes, queued_bytes_, budget_.network_bps,
                deadline_ms);
    RecoverLocked(ssrc, now, true, keyframe);
    accept = false;
  }
  if (accept && keyframe) {
    DiscardStreamPacketsLocked(ssrc);
    it->second.waiting_for_keyframe = it->second.request_keyframe = false;
    it->second.blocked_keyframes = 0;
    // A complete recovery frame fits again. Keeping a historic pacer penalty
    // would lower FPS and inflate per-frame encoder budgets indefinitely.
    it->second.recovery_scale = 1;
  }
  for (auto msg = messages.begin(); msg != messages.end();) {
    if ((*msg)->type == ::rtc::Message::Control) {
      // Control packets bypass pacing. SR accounting happens at departure in
      // Run.
      ++msg;
      continue;
    }
    if (accept && (*msg)->size() >= 12) {
      queued_bytes_ += (*msg)->size() + kPacketOverhead;
      packets_.push_back({*msg, send, ssrc, now, now + deadline_ms});
    }
    msg = messages.erase(msg);
  }
  wake_.notify_one();
}

void WebMediaHandler::RequestRepairLocked(uint32_t ssrc, uint16_t sequence,
                                          int64_t now_ms) {
  const auto& feedback = streams_.at(ssrc).feedback;
  if (!feedback.nack) return;
  ++nack_count_;
  auto it = cache_.find(PacketKey(ssrc, sequence));
  if (it == cache_.end()) return;
  auto& cached = it->second;
  const size_t cost = cached.packet.message->size() + kPacketOverhead +
                      (feedback.rtx_ssrc ? 2 : 0);
  if (cached.repairs >= 2 || now_ms - cached.sent_ms > 600 ||
      cached.packet.deadline_ms <= now_ms ||
      (cached.last_repair_ms >= 0 &&
       now_ms - cached.last_repair_ms < std::max(30, budget_.rtt_ms)) ||
      repair_tokens_ < cost || queued_bytes_ + cost > kMaxQueuedBytes)
    return;
  auto packet = cached.packet;
  // Never rewrite authenticated headers on a legacy same-index retry.
  packet.message = feedback.rtx_ssrc
      ? BuildRtx(*cached.packet.message, feedback)
      : std::make_shared<::rtc::Message>(*cached.packet.message);
  if (!packet.message) return;
  const size_t wire_cost = packet.message->size() + kPacketOverhead;
  repair_tokens_ -= wire_cost;
  cached.last_repair_ms = now_ms;
  ++cached.repairs;
  packet.repair = true;
  packet.enqueued_ms = now_ms;
  packets_.push_front(std::move(packet));
  queued_bytes_ += wire_cost;
  wake_.notify_one();
}

void WebMediaHandler::HandleRtcpLocked(const uint8_t* data, size_t size,
                                       int64_t now_ms) {
  for (size_t offset = 0; offset + 4 <= size;) {
    const auto* p = data + offset;
    const size_t length = (static_cast<size_t>(Read16(p + 2)) + 1) * 4;
    if ((p[0] >> 6) != 2 || length < 4 || length > size - offset) return;
    size_t payload_size = length;
    if (p[0] & 32) {
      const size_t padding = p[length - 1];
      if (!padding || padding > length - 4) return;
      payload_size -= padding;
    }
    const int count = p[0] & 31;
    if (p[1] == 201 || p[1] == 200) {
      const size_t first = p[1] == 201 ? 8 : 28;
      for (int i = 0; i < count && first + (i + 1) * 24 <= payload_size; ++i) {
        const auto* block = p + first + i * 24;
        auto it = streams_.find(Read32(block));
        if (it == streams_.end()) continue;
        auto& stream = it->second;
        const uint32_t sequence = Read32(block + 8);
        int32_t lost = int32_t(Read32(block + 4) & 0xffffff);
        if (lost & 0x800000) lost -= 0x1000000;
        int rtt_ms = 0;
        const auto sr = stream.sender_reports.find(Read32(block + 16));
        if (sr != stream.sender_reports.end()) {
          const int64_t rtt =
              now_ms - sr->second - int64_t(Read32(block + 20)) * 1000 / 65536;
          if (rtt > 0 && rtt <= 10000) rtt_ms = static_cast<int>(rtt);
        }
        const uint32_t expected = sequence - stream.reported_sequence;
        if (stream.has_report && expected > 0 && expected <= 1000000)
          qos_.OnReceiverReport(int64_t(lost) - stream.reported_loss, expected,
                                rtt_ms, now_ms);
        else if (!stream.has_report || rtt_ms > 0)
          qos_.OnReceiverReport(0, 0, rtt_ms, now_ms);
        if (!stream.has_report || (expected > 0 && expected <= 1000000)) {
          stream.has_report = true;
          stream.reported_sequence = sequence;
          stream.reported_loss = lost;
        }
      }
    } else if (p[1] == 206 && count == 15 && payload_size >= 20 &&
               p[12] == 'R' && p[13] == 'E' && p[14] == 'M' && p[15] == 'B') {
      const size_t sources = p[16];
      if (20 + sources * 4 <= payload_size) {
        bool relevant = false;
        for (size_t i = 0; i < sources; ++i)
          relevant |= streams_.count(Read32(p + 20 + i * 4)) != 0;
        if (relevant) {
          const unsigned exponent = p[17] >> 2;
          const uint64_t mantissa =
              (uint32_t(p[17] & 3) << 16) | Read16(p + 18);
          const uint64_t rate =
              exponent >= 32 ? uint64_t(INT32_MAX) : mantissa << exponent;
          qos_.OnReceiverEstimate(
              static_cast<int>(std::min<uint64_t>(rate, INT32_MAX)), now_ms);
        }
      }
    } else if (p[1] == 206 && payload_size >= 12) {
      if (count == 1) {
        auto it = streams_.find(Read32(p + 8));
        if (it != streams_.end()) it->second.request_keyframe = true;
      } else if (count == 4) {
        for (size_t i = 12; i + 8 <= payload_size; i += 8) {
          auto it = streams_.find(Read32(p + i));
          if (it != streams_.end()) it->second.request_keyframe = true;
        }
      }
    } else if (p[1] == 205 && count == 1 && payload_size >= 16) {
      const uint32_t ssrc = Read32(p + 8);
      if (streams_.count(ssrc)) {
        for (size_t i = 12; i + 4 <= payload_size; i += 4) {
          const uint16_t seq = Read16(p + i), mask = Read16(p + i + 2);
          RequestRepairLocked(ssrc, seq, now_ms);
          for (int bit = 0; bit < 16; ++bit)
            if (mask & (1 << bit))
              RequestRepairLocked(ssrc, seq + bit + 1, now_ms);
        }
      }
    }
    offset += length;
  }
}

void WebMediaHandler::incoming(::rtc::message_vector& messages,
                               const ::rtc::message_callback&) {
  std::lock_guard lock(mutex_);
  if (stopped_) return;
  for (const auto& message : messages)
    if (message->type == ::rtc::Message::Control)
      HandleRtcpLocked(reinterpret_cast<const uint8_t*>(message->data()),
                       message->size(), NowMs());
}

void WebMediaHandler::Run() {
  auto previous = NowMs();
  auto last_log = previous;
  std::unique_lock lock(mutex_);
  while (!stopped_) {
    wake_.wait_for(lock, std::chrono::milliseconds(5));
    if (stopped_) break;
    const auto now = NowMs();
    const int delay = QueueDelayLocked(now);
    if (media_started_) budget_ = qos_.Update(now, delay);
    const double elapsed = std::clamp<int64_t>(now - previous, 0, 50) / 1000.0;
    previous = now;
    const double bytes_per_second = budget_.network_bps / 8.0;
    audio_tokens_ =
        std::min(1200.0, audio_tokens_ + budget_.audio_bps / 8.0 * elapsed);
    // At most 10 ms of credit (or two MTU-sized packets), even after idle.
    tokens_ = std::min(std::max(2400.0, bytes_per_second * 0.01),
                       tokens_ + bytes_per_second * elapsed);
    repair_tokens_ =
        std::min(std::max(1500.0, bytes_per_second * 0.04),
                 repair_tokens_ + bytes_per_second * 0.20 * elapsed);
    for (auto it = cache_.begin(); it != cache_.end();) {
      if (now - it->second.sent_ms > 600 ||
          it->second.packet.deadline_ms <= now ||
          cache_bytes_ > kMaxCacheBytes) {
        cache_bytes_ -= it->second.packet.message->size();
        it = cache_.erase(it);
      } else
        ++it;
    }
    for (auto& [ssrc, state] : streams_) {
      if (state.keyframe_scale < 1 && !state.waiting_for_keyframe &&
          now - state.last_keyframe_failure_ms > 5000 && delay < 50 &&
          budget_.network_bps > state.keyframe_failure_bps * 1.5 &&
          budget_.loss_ratio <= 0.02 && budget_.feedback_age_ms < 1500) {
        state.keyframe_scale = std::min(1.0, state.keyframe_scale * 2);
        state.last_keyframe_failure_ms = now;
      }
    }
    while (!packets_.empty() && !stopped_) {
      if (packets_.front().deadline_ms <= now) {
        if (packets_.front().repair) {
          queued_bytes_ -= packets_.front().message->size() + kPacketOverhead;
          packets_.pop_front();
        } else {
          RecoverLocked(packets_.front().ssrc, now, true);
        }
        continue;
      }
      const size_t cost = packets_.front().message->size() + kPacketOverhead;
      if (tokens_ < cost) break;
      auto packet = std::move(packets_.front());
      packets_.pop_front();
      queued_bytes_ -= cost;
      tokens_ -= cost;
      auto& stream = streams_.at(packet.ssrc);
      const bool rtx = packet.repair && stream.feedback.rtx_ssrc;
      if ((!packet.repair || rtx) && stream.feedback.abs_send_time)
        StampSendTime(*packet.message);
      auto* p = reinterpret_cast<uint8_t*>(packet.message->data());
      if (rtx) {
        const uint16_t sequence = stream.next_rtx_sequence++;
        p[2] = sequence >> 8;
        p[3] = sequence & 0xff;
      } else if (!packet.repair) {
        // Discarded unsent frames must not create RTP gaps and artificial loss
        // feedback. Only original packets advance the media sequence.
        if (!stream.sequence_started) {
          stream.next_sequence = Read16(p + 2);
          stream.sequence_started = true;
        }
        const uint16_t sequence = stream.next_sequence++;
        p[2] = sequence >> 8;
        p[3] = sequence & 0xff;
        if (stream.feedback.nack) {
          const uint64_t key = PacketKey(packet.ssrc, sequence);
          auto& cached = cache_[key];
          if (cached.packet.message) cache_bytes_ -= cached.packet.message->size();
          cached = {packet, now};
          cache_bytes_ += packet.message->size();
        }
      }
      auto reporter = packet.repair ? (rtx ? stream.rtx_reporter : nullptr)
                                    : stream.reporter;
      lock.unlock();
      bool failed = false;
      try {
        packet.send(packet.message);
        if (reporter) {
          ::rtc::message_vector sent{packet.message};
          reporter->outgoing(sent, [this, &packet](::rtc::message_ptr report) {
            ObserveSenderReport(report);
            packet.send(std::move(report));
          });
        }
      } catch (const std::exception&) {
        failed = true;
      }
      lock.lock();
      if (!failed) {
        qos_.OnPacketSent(cost);
        if (rtx) {
          ++rtx_count_;
          rtx_bytes_ += cost;
        } else if (packet.repair) {
          ++legacy_repairs_;
        } else {
          ++media_count_;
        }
      } else {
        RecoverLocked(packet.ssrc, now, false);
      }
    }
    if (now - last_log >= 5000 && !streams_.empty()) {
      LOG_DEBUG(
          "Web QoS: network={} video={} fps={} queue_ms={} loss={} rtt={} "
          "receiver={} "
          "feedback_age={} media_packets={} nack_pps={:.2f} rtx_packets={} "
          "rtx_bps={} legacy_repairs={}",
          budget_.network_bps, budget_.video_bps, budget_.max_fps, delay,
          budget_.loss_ratio, budget_.rtt_ms, budget_.receiver_bps,
          budget_.feedback_age_ms, media_count_, nack_count_ * 1000.0 / (now - last_log),
          rtx_count_, rtx_bytes_ * 8000 / (now - last_log), legacy_repairs_);
      media_count_ = nack_count_ = rtx_count_ = rtx_bytes_ = legacy_repairs_ = 0;
      last_log = now;
    }
  }
}

}  // namespace minirtc
