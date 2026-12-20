#include "rtp_video_receiver.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <vector>

#include "common.h"
#include "fir.h"
#include "log.h"
#include "nack.h"
#include "rtcp_sender.h"
#include "rtp_header_extension.h"
#include "video_recovery_timing.h"

// #define SAVE_RTP_RECV_STREAM

#define NV12_BUFFER_SIZE (1280 * 720 * 3 / 2)

namespace minirtc {
namespace {

constexpr uint32_t kMaxPacketsPerFrame = 4096;
// A still desktop can send only keepalives. Keep the same bandwidth floor
// as the sender's congestion controller for the first burst after idle.
constexpr int kMinFeedbackEstimateBps = 300000;
// A worst-case NACK needs one four-byte PID/BLP field per packet id. Keeping a
// batch at 256 ids guarantees that one feedback block fits in the 1200-byte
// RTCP sender buffer, so every transport result maps to exactly one id batch.
constexpr size_t kMaxNackIdsPerRtcpPacket = 256;

uint32_t FramePacketCount(uint16_t start_sequence_number,
                          uint16_t end_sequence_number) {
  const uint32_t packet_count =
      static_cast<uint16_t>(end_sequence_number - start_sequence_number) + 1u;
  return packet_count <= kMaxPacketsPerFrame ? packet_count : 0;
}

uint16_t SequenceNumberAt(uint16_t start_sequence_number, uint32_t offset) {
  return static_cast<uint16_t>(start_sequence_number + offset);
}

// Near the 300 kbps floor, audio and repair traffic can leave less than
// 200 kbps for a 150 KiB desktop IDR. Let it finish only while it is the
// sole pending picture. The RTT-based no-progress timeout still applies.
constexpr int64_t FrameAssemblyLimitMs(bool keyframe, bool sole_pending,
                                       int64_t delta_limit_ms) {
  if (!keyframe) return delta_limit_ms;
  return sole_pending ? 8000 : video_recovery::kKeyframeAssemblyLimitMs;
}

// Native HEVC negotiates zero DONL. Validate the complete AP before
// allowing any of its NALs to affect frame boundaries or synchronization.
template <typename Visit>
bool VisitHevcAggregation(const uint8_t* data, size_t size, Visit visit) {
  size_t offset = 2;
  size_t units = 0;
  while (offset < size) {
    if (size - offset < 2) return false;
    const size_t length = (size_t(data[offset]) << 8) | data[offset + 1];
    offset += 2;
    if (length < 3 || length > size - offset) return false;
    const uint8_t* nal = data + offset;
    const uint8_t type = (nal[0] >> 1) & 63;
    if ((nal[0] & 0x80) || !(nal[1] & 7) || type >= 48 ||
        (units && type == 35)) return false;
    visit(nal, length, type);
    ++units;
    offset += length;
  }
  return units >= 2;
}

bool IsH264KeyFrame(const uint8_t* data, size_t size) {
  if (!data) {
    return false;
  }
  for (size_t offset = 0; offset + 3 < size; ++offset) {
    size_t nal_offset = 0;
    if (data[offset] == 0 && data[offset + 1] == 0 &&
        data[offset + 2] == 1) {
      nal_offset = offset + 3;
    } else if (offset + 4 < size && data[offset] == 0 &&
               data[offset + 1] == 0 && data[offset + 2] == 0 &&
               data[offset + 3] == 1) {
      nal_offset = offset + 4;
    }
    if (nal_offset != 0 && nal_offset < size &&
        (data[nal_offset] & 0x1f) == rtp::IDR) {
      return true;
    }
  }
  return false;
}

// Only the first packet of a base picture may describe a preceding run.
uint16_t PreviousDiscardablePackets(RtpPacket& packet) {
  uint32_t hint;
  if (!packet.GetExtension24(rtp::kDiscardableFrameExtensionId, &hint) ||
      !hint || (hint & rtp::kMaxDiscardablePackets)) return 0;
  const auto* data = packet.Payload();
  const size_t size = packet.PayloadSize();
  if (packet.PayloadType() == rtp::H264 && size >= 2) {
    const auto type = data[0] & 31;
    if (type == rtp::NALU || (type == rtp::FU_A && size > 2 && (data[1] & 0x80)))
      return hint >> 12;
  } else if (packet.PayloadType() == rtp::H265 && size >= 3) {
    const auto type = (data[0] >> 1) & 63;
    if (type == 35) return hint >> 12;
    bool aud = false;
    if (type == 48 &&
        VisitHevcAggregation(data, size, [&](const uint8_t*, size_t, uint8_t nal) {
          aud |= nal == 35;
        }) && aud) return hint >> 12;
  }
  return 0;
}

// A fragment alone cannot establish the reference status of missing slices.
// Use only a negotiated, frame-wide encoder decision with consistent bounds.
std::optional<std::pair<uint16_t, uint16_t>> DiscardableRange(
    const RtpPacket& packet, bool start, bool end) {
  uint32_t hint;
  if (!packet.GetExtension24(rtp::kDiscardableFrameExtensionId, &hint))
    return std::nullopt;
  const uint16_t index = hint >> 12;
  const uint16_t count = hint & rtp::kMaxDiscardablePackets;
  if (index >= count || start != (index == 0) || end != (index + 1 == count) ||
      packet.Marker() != end)
    return std::nullopt;
  const uint16_t first = packet.SequenceNumber() - index;
  return std::make_pair(first, static_cast<uint16_t>(first + count - 1));
}

}  // namespace

RtpVideoReceiver::RtpVideoReceiver(std::shared_ptr<SystemClock> clock)
    : RtpVideoReceiver(std::move(clock), nullptr) {}

RtpVideoReceiver::RtpVideoReceiver(std::shared_ptr<SystemClock> clock,
                                   std::shared_ptr<IOStatistics> io_statistics,
                                   std::shared_ptr<VideoFeedback> feedback)
    : io_statistics_(io_statistics),
      is_running_(true),
      ssrc_(GenerateUniqueSsrc()),
      system_clock_(clock),
      clock_(webrtc::Clock::GetWebrtcClockShared(clock)),
      feedback_(std::move(feedback)),
      rtcp_sender_(std::make_unique<RtcpSender>(
          [this](const uint8_t* buffer, size_t size) -> int {
            if (!data_send_func_ || rtcp_stop_.load()) {
              return -1;
            }
            return data_send_func_((const char*)buffer, size);
          },
          1200)),
      nack_(std::make_unique<NackRequester>(clock_)) {
  SetThreadName("RtpVideoReceiver");
  last_recovery_stats_log_ms_ = clock_->CurrentTime().ms();
  if (!feedback_) {
    feedback_ = std::make_shared<VideoFeedback>(
        clock_, [this](const char* data, size_t size) {
          if (rtcp_stop_.load() || !data_send_func_) return -1;
          return data_send_func_(data, size);
        });
  }
  rtcp_thread_ = std::thread(&RtpVideoReceiver::RtcpThread, this);

#ifdef SAVE_RTP_RECV_STREAM
  file_rtp_recv_ = fopen("rtp_recv_stream.h264", "w+b");
  if (!file_rtp_recv_) {
    LOG_WARN("Fail to open rtp_recv_stream.h264");
  }
#endif
}

RtpVideoReceiver::~RtpVideoReceiver() {
  StopRtcp();
  Stop();
  // Join the standalone worker that captures this before tearing down
  // receiver state. Other screens retain their shared feedback worker.
  feedback_.reset();
  MaybeLogRecoveryStats(true);

  SSRCManager::Instance().DeleteSsrc(ssrc_);

  delete[] nv12_data_;

  incomplete_h264_frame_list_.clear();
  incomplete_av1_frame_list_.clear();
  incomplete_h265_packets_.clear();
  incomplete_frame_list_.clear();

  {
    std::lock_guard<std::mutex> lock(pending_frames_mtx_);
    pending_frames_.clear();
  }

#ifdef SAVE_RTP_RECV_STREAM
  if (file_rtp_recv_) {
    fflush(file_rtp_recv_);
    fclose(file_rtp_recv_);
    file_rtp_recv_ = nullptr;
  }
#endif
}

bool RtpVideoReceiver::RestoreMediaPacketFromRtx(RtpPacket& rtx_packet,
                                                 RtpPacket& media_packet,
                                                 bool& fec_source) {
  fec_source = false;
  const uint32_t media_ssrc = remote_ssrc_.load();
  if (rtx_packet.PayloadType() != rtx_pt_ ||
      rtx_packet.PayloadSize() <= 2 || rtx_packet.HeaderSize() < kFixedHeaderSize ||
      media_ssrc == 0 || media_payload_type_ == rtp::PAYLOAD_TYPE::UNDEFINED ||
      media_payload_type_ == rtx_pt_) {
    return false;
  }

  const uint8_t* rtx_payload = rtx_packet.Payload();
  const uint16_t original_sequence_number =
      static_cast<uint16_t>((rtx_payload[0] << 8) | rtx_payload[1]);
  const CopyOnWriteBuffer rtx_buffer = rtx_packet.Buffer();
  const size_t header_size = rtx_packet.HeaderSize();
  const size_t padding_size = rtx_packet.padding_size();

  std::vector<uint8_t> media_buffer;
  media_buffer.reserve(rtx_packet.Size() - 2);
  media_buffer.insert(media_buffer.end(), rtx_buffer.data(),
                      rtx_buffer.data() + header_size);
  media_buffer.insert(media_buffer.end(), rtx_payload + 2,
                      rtx_payload + rtx_packet.PayloadSize());
  // Padding belongs to the retransmission, not the protected media.
  media_buffer[0] &= ~0x20;
  media_buffer[1] = static_cast<uint8_t>(
      (media_buffer[1] & 0x80) | static_cast<uint8_t>(media_payload_type_));
  media_buffer[2] = static_cast<uint8_t>(original_sequence_number >> 8);
  media_buffer[3] = static_cast<uint8_t>(original_sequence_number);
  media_buffer[8] = static_cast<uint8_t>(media_ssrc >> 24);
  media_buffer[9] = static_cast<uint8_t>(media_ssrc >> 16);
  media_buffer[10] = static_cast<uint8_t>(media_ssrc >> 8);
  media_buffer[11] = static_cast<uint8_t>(media_ssrc);

  if (!media_packet.Build(media_buffer.data(), media_buffer.size())) return false;

  // Legacy RTX with a rewritten AST can still repair its own packet, but
  // must not supply a different source symbol to the RS decoder.
  if (abs_send_time_ext_id_) {
    const auto stamp = rtp::RtxOriginalSendTime(
        rtx_buffer.data() + rtx_packet.Size() - padding_size, padding_size);
    if (stamp)
      fec_source = media_packet.UpdateAbsoluteSendTimestamp(*abs_send_time_ext_id_, *stamp);
  } else {
    fec_source = !rtx_packet.HasExtension() && !rtx_packet.HasPadding();
  }
  return true;
}

template <typename Packet>
bool RtpVideoReceiver::StoreFrameFragment(std::map<uint16_t, Packet>& fragments,
                                          const Packet& packet, bool is_keyframe,
                                          bool is_start, bool is_end) {
  const uint32_t timestamp = packet.Timestamp();
  const uint16_t sequence_number = packet.SequenceNumber();
  std::lock_guard<std::mutex> lock(pending_frames_mtx_);
  // The recovery thread may have retired this frame during packet processing.
  if (IsFrameTimestampObsoleteLocked(timestamp)) return false;
  PendingFrame& pending_frame = pending_frames_[timestamp];
  if (pending_frame.is_complete) return false;
  auto [it, inserted] = fragments.try_emplace(sequence_number, packet);
  if (!inserted) {
    if (it->second.Timestamp() == timestamp) return false;
    it->second = packet;  // Sequence number reused by a different frame.
  }
  // A previously missing fragment advances assembly even after the tail arrived.
  pending_frame.last_progress_time = clock_->CurrentTime().ms();
  if (!pending_frame.last_sequence_number) {
    RequestProcess();  // Arm recovery even if no further fragment arrives.
    pending_frame.arrival_time = pending_frame.last_progress_time;
    pending_frame.request_generation =
        keyframe_request_generation_.load(std::memory_order_relaxed);
  }
  pending_frame.is_keyframe |= is_keyframe;
  pending_frame.tail_received |= is_end;
  if (discardable_hint_ && !pending_frame.is_keyframe &&
      abs_send_time_ext_id_ != rtp::kDiscardableFrameExtensionId) {
    const auto range = DiscardableRange(packet, is_start, is_end);
    if (!pending_frame.last_sequence_number)
      pending_frame.discardable_range = range;
    else if (range != pending_frame.discardable_range)
      pending_frame.discardable_range.reset();
  }
  if (!pending_frame.last_sequence_number.has_value() ||
      webrtc::AheadOf(sequence_number,
                      *pending_frame.last_sequence_number)) {
    pending_frame.last_sequence_number = sequence_number;
    // The old retry timer may already be exhausted. Arm the new tail's
    // silence window without restarting the frame's recovery deadlines.
    if (pending_frame.tail_nack_attempt_ms && pending_frame.NeedsTail() &&
        !pending_frame.soft_fir_requested)
      RequestProcess();
    pending_frame.tail_nack_attempts = 0;
    pending_frame.tail_nack_attempt_ms.reset();
  }
  return true;
}

bool RtpVideoReceiver::GetFrameSequenceRange(
    uint32_t timestamp, const char* codec_name,
    uint16_t* start_sequence_number, uint16_t* end_sequence_number,
    uint32_t* packet_count) {
  if (!start_sequence_number || !end_sequence_number || !packet_count) {
    return false;
  }

  auto start_it = fua_start_sequence_numbers_.find(timestamp);
  auto end_it = fua_end_sequence_numbers_.find(timestamp);
  if (start_it == fua_start_sequence_numbers_.end() ||
      end_it == fua_end_sequence_numbers_.end()) {
    return false;
  }

  *start_sequence_number = start_it->second;
  *end_sequence_number = end_it->second;
  *packet_count =
      FramePacketCount(*start_sequence_number, *end_sequence_number);
  if (*packet_count == 0) {
    LOG_WARN("Invalid {} frame sequence range [{} -> {}], timestamp {}",
             codec_name, *start_sequence_number, *end_sequence_number,
             timestamp);
    return false;
  }
  return true;
}

void RtpVideoReceiver::CommitPendingFrame(
    uint32_t timestamp, std::unique_ptr<ReceivedFrame> frame,
    bool is_keyframe, uint16_t end_sequence_number,
    bool require_existing_entry) {
  std::unique_lock<std::mutex> lock(pending_frames_mtx_);
  auto pending_it = pending_frames_.find(timestamp);
  if (require_existing_entry && pending_it == pending_frames_.end()) {
    return;
  }
  if (pending_it == pending_frames_.end()) {
    pending_it = pending_frames_.try_emplace(timestamp).first;
  }
  PendingFrame& pending_frame = pending_it->second;
  if (!pending_frame.last_sequence_number) {
    pending_frame.arrival_time = clock_->CurrentTime().ms();
    pending_frame.request_generation =
        keyframe_request_generation_.load(std::memory_order_relaxed);
  }
  // Completing a repair must not re-arm the warning or FIR for this frame.
  // A complete picture is playable once earlier references have arrived.
  // It must never be skipped to clear an unrelated gap.
  pending_frame.discardable_range.reset();
  pending_frame.frame = std::move(frame);
  pending_frame.is_complete = true;
  pending_frame.is_keyframe = is_keyframe;
  pending_frame.last_sequence_number = end_sequence_number;
  lock.unlock();
  // A completed frame may be ready before its recovery deadline.
  RequestProcess();
}

void RtpVideoReceiver::ClearFrameMarkers(uint32_t timestamp) {
  fua_start_sequence_numbers_.erase(timestamp);
  fua_end_sequence_numbers_.erase(timestamp);
}

void RtpVideoReceiver::EnsureFrameBufferCapacity(size_t required_capacity) {
  if (nv12_data_ && frame_buffer_capacity_ >= required_capacity) {
    return;
  }
  delete[] nv12_data_;
  frame_buffer_capacity_ =
      std::max(required_capacity, static_cast<size_t>(NV12_BUFFER_SIZE));
  nv12_data_ = new uint8_t[frame_buffer_capacity_];
}

std::unique_ptr<ReceivedFrame> RtpVideoReceiver::CreateReceivedFrame(
    const uint8_t* data, size_t size, uint32_t timestamp) {
  auto frame = std::make_unique<ReceivedFrame>(data, size);
  const int64_t received_time_us = system_clock_->CurrentTimeUs();
  frame->SetReceivedTimestamp(received_time_us);
  frame->SetCapturedTimestamp(
      rtp_timestamp_mapper_.Estimate(timestamp, received_time_us).value_or(0));
  return frame;
}

void RtpVideoReceiver::SetFecEnabled(bool enabled, bool allow_span,
                                     bool allow_interleave) {
  std::lock_guard<std::mutex> lock(fec_mtx_);
  fec_receiver_.reset();
  if (enabled && RtxEnabled())
    fec_receiver_ = std::make_unique<RtpFecReceiver>(
        remote_ssrc_.load(), rtx_ssrc_.load(), uint8_t(media_payload_type_),
        allow_span, allow_interleave);
}

void RtpVideoReceiver::InsertRtpPacket(RtpPacket& packet,
                                       webrtc::Timestamp arrival) {
  // Count each received RTP packet before RTX restoration or FEC reconstruction.
  if (io_statistics_) {
    io_statistics_->UpdateVideoInboundBytes(static_cast<uint32_t>(packet.Size()));
    io_statistics_->IncrementVideoInboundRtpPacketCount();
  }
  using Source = NackRequester::PacketSource;
  const bool repair = packet.PayloadType() == rtp::RS_FEC;
  const bool rtx = packet.PayloadType() == rtx_pt_;
  const uint32_t auxiliary_ssrc = rtx_ssrc_.load();
  if ((repair || rtx) && (!auxiliary_ssrc || packet.Ssrc() != auxiliary_ssrc)) {
    if (rtx) LOG_WARN("Dropping unnegotiated RTX packet from SSRC {}", packet.Ssrc());
    return;
  }

  RtpPacket restored_rtx;
  bool fec_source = packet.PayloadType() == media_payload_type_ &&
                    packet.Ssrc() == remote_ssrc_.load();
  const bool valid_media =
      !rtx || RestoreMediaPacketFromRtx(packet, restored_rtx, fec_source);
  if (!valid_media)
    LOG_WARN("Failed to restore media packet from RTX SSRC {}", packet.Ssrc());
  auto& media = rtx ? restored_rtx : packet;
  const bool obsolete =
      (repair || rtx) && IsFrameTimestampObsolete(packet.Timestamp());
  FecSymbols recovered;
  {
    std::lock_guard<std::mutex> lock(fec_mtx_);
    if (repair && !fec_receiver_) return;
    if (fec_receiver_ && !obsolete && (repair || fec_source)) {
      recovered = fec_receiver_->AddPacket(
          media.Buffer().data(), media.Size(), clock_->CurrentTime().ms());
    }
  }
  // FEC, RTX and padding share the auxiliary sequence space. Report actual
  // arrivals, including late repairs, so successful RTX is not misreported as
  // loss between two repair packets. Reconstructed media is never fed to BWE.
  if (repair || rtx) {
    webrtc::RtpPacketReceived received;
    if (received.Build(packet.Buffer().data(), packet.Size())) {
      received.set_arrival_time(arrival);
      received.set_payload_type_frequency(kVideoPayloadTypeFrequency);
      received.SetAbsoluteSendTimeExtensionId(abs_send_time_ext_id_);
      feedback_->Report(received);
    }
  }
  for (const auto& bytes : recovered) {
    RtpPacket restored;
    if (restored.Build(bytes.data(), static_cast<uint32_t>(bytes.size())))
      InsertMediaPacket(restored, Source::kFec, arrival);
  }
  if (!repair && valid_media)
    InsertMediaPacket(media, rtx ? Source::kRtx : Source::kOriginal, arrival);
}

void RtpVideoReceiver::InsertMediaPacket(RtpPacket& media_packet,
                                         NackRequester::PacketSource source,
                                         webrtc::Timestamp arrival) {
  const bool is_rtx = source == NackRequester::PacketSource::kRtx;
  const bool is_recovered = source != NackRequester::PacketSource::kOriginal;
  const rtp::PAYLOAD_TYPE payload_type = media_packet.PayloadType();
  const bool is_media_payload = payload_type == media_payload_type_;
  const bool is_media_padding = !is_recovered &&
      static_cast<uint8_t>(payload_type) ==
          static_cast<uint8_t>(media_payload_type_) - 1;
  if (!is_media_payload && !is_media_padding) return;

  webrtc::RtpPacketReceived rtp_packet_received;
  if (!rtp_packet_received.Build(media_packet.Buffer().data(),
                                 media_packet.Size())) {
    return;
  }
  rtp_packet_received.set_arrival_time(arrival);
  // ICE does not expose IP ECN marks. Keep the same Not-ECT default as RTX/FEC.
  rtp_packet_received.set_recovered(is_recovered);
  rtp_packet_received.set_payload_type_frequency(kVideoPayloadTypeFrequency);
  rtp_packet_received.SetAbsoluteSendTimeExtensionId(
      abs_send_time_ext_id_);

  if (!is_recovered) {
    // Congestion feedback describes wire arrivals. A large IDR can keep
    // arriving after its assembly deadline. Hiding those packets from BWE
    // would stall ACKs precisely when the sender needs to drain the queue.
    feedback_->Report(rtp_packet_received);
    // Probe padding uses the RTX sequence space, separate from media.
    if (is_media_padding && media_packet.Ssrc() != remote_ssrc_.load()) return;
  }

  if (!is_recovered) {
    std::lock_guard<std::mutex> stats_lock(receiver_stats_mtx_);
    const webrtc::Timestamp now = arrival;
    uint16_t sequence_number = media_packet.SequenceNumber();
    --cumulative_loss_;
    if (!last_receive_time_.has_value()) {
      extended_high_seq_num_ = uint32_t(sequence_number) - 1;
      last_extended_high_seq_num_ = extended_high_seq_num_;
      last_receive_time_ = now;
    }

    // Late arrivals count toward received packets but cannot move the
    // extended highest sequence backwards, including across a 16-bit wrap.
    const auto advance = uint16_t(sequence_number - extended_high_seq_num_);
    if (advance < 0x8000) {
      cumulative_loss_ += advance;
      extended_high_seq_num_ += advance;
    }

    if (rtp_packet_received.Timestamp() != last_received_timestamp_) {
      webrtc::TimeDelta receive_diff = now - *last_receive_time_;
      uint32_t receive_diff_rtp =
          (receive_diff * rtp_packet_received.payload_type_frequency())
              .seconds<uint32_t>();
      int32_t time_diff_samples =
          receive_diff_rtp -
          (rtp_packet_received.Timestamp() - last_received_timestamp_);

      ReviseFrequencyAndJitter(rtp_packet_received.payload_type_frequency());

      // lib_jingle sometimes deliver crazy jumps in TS for the same stream.
      // If this happens, don't update jitter value. Use 5 secs video frequency
      // as the threshold.
      if (time_diff_samples < 5 * kVideoPayloadTypeFrequency &&
          time_diff_samples > -5 * kVideoPayloadTypeFrequency) {
        // Note we calculate in Q4 to avoid using float.
        int32_t jitter_diff_q4 =
            (std::abs(time_diff_samples) << 4) - jitter_q4_;
        jitter_q4_ += ((jitter_diff_q4 + 8) >> 4);
      }

      jitter_ = jitter_q4_ >> 4;
    }

    last_received_timestamp_ = rtp_packet_received.Timestamp();
    last_receive_time_ = now;
    has_received_media_packet_.store(true);
  }

  if (io_statistics_ && !is_recovered) {
    io_statistics_->UpdateVideoPacketLossCount(media_packet.SequenceNumber(), media_packet.Ssrc());
  }

  std::unique_lock assembly_lock(frame_assembly_mtx_);
  if (is_media_payload &&
      IsFrameTimestampObsolete(media_packet.Timestamp())) {
    recovery_obsolete_packets_.fetch_add(1, std::memory_order_relaxed);
    if (is_rtx)
      recovery_late_rtx_packets_.fetch_add(1, std::memory_order_relaxed);
    if (RtxEnabled()) {
      // Skip the discarded tail without requesting it again when the
      // next picture arrives. Never feed obsolete data to the assembler.
      std::lock_guard<std::mutex> lock(nack_mtx_);
      nack_->ClearUpTo(media_packet.SequenceNumber());
    }
    return;
  }
  if (is_rtx)
    recovery_accepted_rtx_packets_.fetch_add(1, std::memory_order_relaxed);

  // Sequence tracking is a transport concern and must happen after RTP
  // validation but before codec depacketization. Otherwise one malformed
  // payload hides its sequence number from NACK and can stall discovery of all
  // following losses. A corrupt payload is handled below by switching to a
  // keyframe rather than retransmitting the same bytes forever.
  std::vector<uint16_t> nack_batch;
  uint16_t previous_discardable = 0;
  bool request_keyframe = false;
  if (RtxEnabled()) {
    std::lock_guard<std::mutex> lock(nack_mtx_);
    bool missing_changed;
    nack_batch = nack_->OnReceivedPacket(media_packet.SequenceNumber(),
                                         source, &missing_changed);
    if (is_media_payload && discardable_hint_ &&
        abs_send_time_ext_id_ != rtp::kDiscardableFrameExtensionId &&
        nack_->HasPendingNacks()) {
      previous_discardable = PreviousDiscardablePackets(media_packet);
      if (nack_->ClearMissingRun(media_packet.SequenceNumber(),
                                 previous_discardable, nack_batch)) {
        recovery_skipped_enhancement_frames_.fetch_add(1, std::memory_order_relaxed);
        missing_changed = true;
        previous_discardable = 0;
      }
    }
    if (missing_changed) RequestProcess();
    request_keyframe = nack_->ConsumeKeyFrameRequest();
  }
  if (is_media_payload && !AssembleMediaPacket(media_packet))
    request_keyframe = true;
  if (previous_discardable) {
    // Keep a partial T1 eligible for recovery during its grace period.
    // Its T0 header can arrive either before or after the T1 is retired.
    std::lock_guard pending_lock(pending_frames_mtx_);
    auto it = pending_frames_.find(media_packet.Timestamp());
    if (it != pending_frames_.end()) {
      const uint16_t end = media_packet.SequenceNumber();
      it->second.previous_discardable_range =
          std::make_pair(uint16_t(end - previous_discardable), uint16_t(end - 1));
    }
  }
  if (request_keyframe) {
    // Publish the broken chain before Process can see a cleared NACK list.
    std::lock_guard pending_lock(pending_frames_mtx_);
    awaiting_keyframe_ = true;
  }
  assembly_lock.unlock();
  SendPreparedNackBatch(std::move(nack_batch));
  if (request_keyframe) {
    SendKeyFrameRequest(false);
    RequestProcess();
  }
}

bool RtpVideoReceiver::AssembleMediaPacket(RtpPacket& media_packet) {
  const auto payload_type = media_packet.PayloadType();
  if (payload_type == rtp::H265) {
    ProcessH265RtpPacket(media_packet);
  } else if (payload_type == rtp::PAYLOAD_TYPE::AV1) {
    RtpPacketAv1 rtp_packet_av1;
    if (!rtp_packet_av1.Build(media_packet.Buffer().data(),
                              media_packet.Size()) ||
        !rtp_packet_av1.GetFrameHeaderInfo()) {
      LOG_WARN("Invalid AV1 RTP payload at sequence {}",
               media_packet.SequenceNumber());
      return false;
    }
#ifdef SAVE_RTP_RECV_STREAM
    fwrite((unsigned char*)rtp_packet_av1.Payload(), 1,
           rtp_packet_av1.PayloadSize(), file_rtp_recv_);
#endif
    CheckIsAv1FrameCompleted(rtp_packet_av1);
  } else if (payload_type == rtp::PAYLOAD_TYPE::H264) {
    RtpPacketH264 rtp_packet_h264;
    if (!rtp_packet_h264.Build(media_packet.Buffer().data(),
                               media_packet.Size()) ||
        !rtp_packet_h264.GetFrameHeaderInfo()) {
      LOG_WARN("Invalid H264 RTP payload at sequence {}",
               media_packet.SequenceNumber());
      return false;
    }
#ifdef SAVE_RTP_RECV_STREAM
    fwrite((unsigned char*)rtp_packet_h264.Payload(), 1,
           rtp_packet_h264.PayloadSize(), file_rtp_recv_);
#endif
    ProcessH264RtpPacket(rtp_packet_h264);
  }
  return true;
}

void RtpVideoReceiver::ProcessH265RtpPacket(RtpPacket& packet) {
  const uint8_t* payload = packet.Payload();
  const size_t size = packet.PayloadSize();
  if (size < 3 || (payload[0] & 0x80) || !(payload[1] & 7)) return;
  const uint8_t type = (payload[0] >> 1) & 63;
  const bool fu = type == 49;
  if (type > 49) return;
  if (fu &&
      (size < 4 || (payload[2] & 63) >= 48 || (payload[2] & 0xc0) == 0xc0))
    return;
  const uint32_t ts = packet.Timestamp();
  const uint16_t seq = packet.SequenceNumber();
  const uint8_t nal_type = fu ? payload[2] & 63 : type;
  bool starts_frame = type == 35;
  bool has_irap = nal_type >= 16 && nal_type <= 21;
  if (type == 48 &&
      !VisitHevcAggregation(payload, size, [&](const uint8_t*, size_t, uint8_t nal) {
        starts_frame |= nal == 35;
        has_irap |= nal >= 16 && nal <= 21;
      })) return;
  if (!StoreFrameFragment(incomplete_h265_packets_, packet, has_irap,
                          starts_frame, packet.Marker()))
    return;
  if (starts_frame) fua_start_sequence_numbers_[ts] = seq;
  if (packet.Marker()) fua_end_sequence_numbers_[ts] = seq;

  uint16_t start, end;
  uint32_t count;
  if (!GetFrameSequenceRange(ts, "H265", &start, &end, &count)) return;
  size_t capacity = 0;
  for (uint32_t i = 0; i < count; ++i) {
    auto it = incomplete_h265_packets_.find(SequenceNumberAt(start, i));
    if (it == incomplete_h265_packets_.end() || it->second.Timestamp() != ts)
      return;
    capacity += it->second.PayloadSize() + 4;
  }

  std::vector<uint8_t> frame;
  frame.reserve(capacity);
  bool keyframe = false;
  std::optional<uint16_t> open_fu;
  for (uint32_t i = 0; i < count; ++i) {
    auto& part = incomplete_h265_packets_.at(SequenceNumberAt(start, i));
    const auto* data = part.Payload();
    size_t length = part.PayloadSize();
    if (((data[0] >> 1) & 63) == 48) {
      if (open_fu ||
          !VisitHevcAggregation(data, length,
              [&](const uint8_t* bytes, size_t n, uint8_t nal) {
                frame.insert(frame.end(), {0, 0, 0, 1});
                frame.insert(frame.end(), bytes, bytes + n);
                keyframe |= nal >= 16 && nal <= 21;
              })) return;
      continue;
    }
    const bool fragment = ((data[0] >> 1) & 63) == 49;
    const uint8_t nal = fragment ? data[2] & 63 : (data[0] >> 1) & 63;
    const bool starts_nal = !fragment || (data[2] & 0x80);
    const uint8_t header = (data[0] & 0x81) | (nal << 1);
    const uint16_t identity = (header << 8) | data[1];
    if (starts_nal) {
      if (open_fu) return;
      frame.insert(frame.end(), {0, 0, 0, 1, header, data[1]});
      keyframe |= nal >= 16 && nal <= 21;
      if (fragment) open_fu = identity;
    } else if (open_fu != identity) {
      return;
    }
    if (fragment && (data[2] & 0x40)) open_fu.reset();
    frame.insert(frame.end(), data + (fragment ? 3 : 2), data + length);
  }
  if (open_fu) return;
  for (uint32_t i = 0; i < count; ++i)
    incomplete_h265_packets_.erase(SequenceNumberAt(start, i));
  ClearFrameMarkers(ts);
  CommitPendingFrame(ts, CreateReceivedFrame(frame.data(), frame.size(), ts),
                     keyframe, end, true);
}

void RtpVideoReceiver::ProcessH264RtpPacket(RtpPacketH264& rtp_packet_h264) {
  const auto nalu_type = rtp_packet_h264.NalUnitType();
  if (nalu_type == rtp::NALU) {
    // GetFrameHeaderInfo already stripped the native wrapper. The payload
    // contains the original Annex B start codes and NAL headers.
    const auto* data = rtp_packet_h264.Payload();
    const size_t size = rtp_packet_h264.PayloadSize();
    const auto timestamp = rtp_packet_h264.Timestamp();
    CommitPendingFrame(timestamp, CreateReceivedFrame(data, size, timestamp),
                       IsH264KeyFrame(data, size),
                       rtp_packet_h264.SequenceNumber(), false);
  } else if (nalu_type == rtp::FU_A) {
    CheckIsH264FrameCompleted(rtp_packet_h264, rtp_packet_h264.FuAStart(),
                              rtp_packet_h264.FuAEnd());
  }
}

bool RtpVideoReceiver::CheckIsH264FrameCompleted(RtpPacketH264& rtp_packet_h264,
                                                 bool is_start, bool is_end) {
  uint32_t timestamp = rtp_packet_h264.Timestamp();
  uint16_t seq = rtp_packet_h264.SequenceNumber();
  uint16_t start_seq, end_seq;
  uint32_t packet_count;

  // Older senders have no fragment hint. Check their first payload as before.
  const bool keyframe_hint = rtp_packet_h264.FuNalUnitType() == rtp::IDR ||
      (is_start && IsH264KeyFrame(rtp_packet_h264.Payload(),
                                  rtp_packet_h264.PayloadSize()));
  if (!StoreFrameFragment(incomplete_h264_frame_list_, rtp_packet_h264,
                          keyframe_hint, is_start, is_end)) return false;

  if (is_start) {
    fua_start_sequence_numbers_[timestamp] = seq;
  }

  if (is_end) {
    fua_end_sequence_numbers_[timestamp] = seq;
  }

  if (!GetFrameSequenceRange(timestamp, "H264", &start_seq, &end_seq,
                             &packet_count)) {
    return false;
  }

  for (uint32_t offset = 0; offset < packet_count; ++offset) {
    const uint16_t sequence_number = SequenceNumberAt(start_seq, offset);
    auto packet_it = incomplete_h264_frame_list_.find(sequence_number);
    if (packet_it == incomplete_h264_frame_list_.end() ||
        packet_it->second.Timestamp() != timestamp) {
      return false;
    }
  }

  return PopCompleteFrame(start_seq, end_seq, packet_count, timestamp);
}

bool RtpVideoReceiver::PopCompleteFrame(uint16_t start_seq, uint16_t end_seq,
                                        uint32_t packet_count,
                                        uint32_t timestamp) {
  size_t complete_frame_size = 0;

  for (uint32_t offset = 0; offset < packet_count; ++offset) {
    const uint16_t seq = SequenceNumberAt(start_seq, offset);
    auto packet_it = incomplete_h264_frame_list_.find(seq);
    if (packet_it != incomplete_h264_frame_list_.end()) {
      complete_frame_size += packet_it->second.PayloadSize();
    }
  }

  // Like a single-packet frame, the concatenated fragments already contain
  // the full Annex B access unit, including its first NAL header.
  EnsureFrameBufferCapacity(complete_frame_size);
  uint8_t* dest = nv12_data_;
  for (uint32_t offset = 0; offset < packet_count; ++offset) {
    const uint16_t seq = SequenceNumberAt(start_seq, offset);
    auto packet_it = incomplete_h264_frame_list_.find(seq);
    if (packet_it != incomplete_h264_frame_list_.end()) {
      size_t payload_size = packet_it->second.PayloadSize();
      memcpy(dest, packet_it->second.Payload(), payload_size);
      dest += payload_size;
      incomplete_h264_frame_list_.erase(packet_it);
    }
  }

  std::unique_ptr<ReceivedFrame> received_frame = CreateReceivedFrame(
      nv12_data_, static_cast<size_t>(dest - nv12_data_), timestamp);
  const bool is_keyframe =
      IsH264KeyFrame(received_frame->Buffer(), received_frame->Size());

  ClearFrameMarkers(timestamp);
  CommitPendingFrame(timestamp, std::move(received_frame), is_keyframe,
                     end_seq, true);
  return true;
}

bool RtpVideoReceiver::CheckIsAv1FrameCompleted(RtpPacketAv1& rtp_packet_av1) {
  uint32_t timestamp = rtp_packet_av1.Timestamp();
  uint16_t seq = rtp_packet_av1.SequenceNumber();
  uint16_t start_seq, end_seq;
  uint32_t packet_count;

  if (!StoreFrameFragment(incomplete_av1_frame_list_, rtp_packet_av1,
                          rtp_packet_av1.IsKeyFrame(),
                          rtp_packet_av1.Av1FrameStart(), rtp_packet_av1.Av1FrameEnd()))
    return false;

  if (rtp_packet_av1.Av1FrameStart()) {
    fua_start_sequence_numbers_[timestamp] = seq;
  }
  if (rtp_packet_av1.Av1FrameEnd()) {
    fua_end_sequence_numbers_[timestamp] = seq;
  }

  if (!GetFrameSequenceRange(timestamp, "AV1", &start_seq, &end_seq,
                             &packet_count)) {
    return false;
  }

  for (uint32_t offset = 0; offset < packet_count; ++offset) {
    const uint16_t sequence_number = SequenceNumberAt(start_seq, offset);
    auto packet_it = incomplete_av1_frame_list_.find(sequence_number);
    if (packet_it == incomplete_av1_frame_list_.end() ||
        packet_it->second.Timestamp() != timestamp) {
      return false;
    }
  }

  // Pop complete AV1 frame
  const bool is_keyframe =
      incomplete_av1_frame_list_.find(start_seq)->second.IsKeyFrame();
  size_t complete_frame_size = 0;
  for (uint32_t offset = 0; offset < packet_count; ++offset) {
    const uint16_t s = SequenceNumberAt(start_seq, offset);
    complete_frame_size +=
        incomplete_av1_frame_list_.find(s)->second.PayloadSize();
  }

  EnsureFrameBufferCapacity(complete_frame_size);

  uint8_t* dest = nv12_data_;
  for (uint32_t offset = 0; offset < packet_count; ++offset) {
    const uint16_t s = SequenceNumberAt(start_seq, offset);
    auto packet_it = incomplete_av1_frame_list_.find(s);
    const size_t payload_size = packet_it->second.PayloadSize();
    memcpy(dest, packet_it->second.Payload(), payload_size);
    dest += payload_size;
    incomplete_av1_frame_list_.erase(packet_it);
  }

  std::unique_ptr<ReceivedFrame> received_frame =
      CreateReceivedFrame(nv12_data_, complete_frame_size, timestamp);

  ClearFrameMarkers(timestamp);
  CommitPendingFrame(timestamp, std::move(received_frame), is_keyframe,
                     end_seq, true);
  return true;
}

void RtpVideoReceiver::SetSendDataFunc(
    std::function<int(const char*, size_t)> data_send_func) {
  data_send_func_ = data_send_func;
}

int RtpVideoReceiver::SendRtcpRR(ReceiverReport& rtcp_rr) {
  if (!data_send_func_) {
    LOG_ERROR("data_send_func_ is nullptr");
    return -1;
  }

  if (data_send_func_((const char*)rtcp_rr.Buffer(), rtcp_rr.Size())) {
    LOG_ERROR("Send RR failed");
    return -1;
  }

  return 0;
}

TimeDelta AtoToTimeDelta(uint16_t receive_info) {
  // receive_info
  // +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
  // |R|ECN|  Arrival time offset    |
  // +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
  const uint16_t ato = receive_info & 0x1FFF;
  if (ato == 0x1FFE) {
    return TimeDelta::PlusInfinity();
  }
  if (ato == 0x1FFF) {
    return TimeDelta::MinusInfinity();
  }
  return TimeDelta::Seconds(ato) / 1024;
}

void RtpVideoReceiver::ProcessPendingNacks() {
  if (!RtxEnabled() || !nack_) {
    return;
  }

  std::vector<uint16_t> nack_batch;
  {
    std::lock_guard<std::mutex> lock(nack_mtx_);
    nack_batch = nack_->ProcessNacks();
    if (nack_batch.empty()) {
      ScheduleNextNackLocked();
      return;
    }
  }
  // Never execute the transport callback while holding NACK state. This keeps
  // packet ingestion and shutdown independent from a slow RTCP send.
  SendPreparedNackBatch(std::move(nack_batch));
}

void RtpVideoReceiver::ScheduleNextNackLocked() {
  const auto next = nack_->NextNackTime();
  if (next.IsFinite()) {
    const auto delay = (next - clock_->CurrentTime()).us();
    RequestProcess(
        std::chrono::milliseconds(std::max<int64_t>(1, (delay + 999) / 1000)));
  }
}

RtpVideoReceiver::FrameRecoveryTiming
RtpVideoReceiver::GetFrameRecoveryTiming() {
  if (!RtxEnabled()) {
    // Without an RTX stream there is no repair path. Escalate promptly and
    // avoid holding complete newer frames behind an unrecoverable gap.
    return {80, 0, 200};
  }
  std::lock_guard<std::mutex> lock(nack_mtx_);
  if (!nack_ || !nack_->HasRttSample()) {
    // Remote desktop favors a fresh synchronization point over preserving an
    // old damaged frame. The previous two-second recovery window released
    // newer frames in large bursts, inflating decoded FPS while the viewer saw
    // long freezes. Leave enough time for an initial RTX exchange, but request
    // a key frame promptly when no RTT sample is available yet.
    return {200, 100, 600};
  }
  const int64_t rtt_ms = std::max<int64_t>(nack_->RttMs(), 1);
  recovery_rtt_ms_.store(rtt_ms, std::memory_order_relaxed);
  const int64_t soft_deadline_ms =
      video_recovery::SoftFrameRecoveryDeadlineMs(rtt_ms);
  const int64_t soft_fir_confirmation_delay_ms =
      video_recovery::SoftFirConfirmationDelayMs(rtt_ms);
  const int64_t hard_deadline_ms =
      video_recovery::HardFrameRecoveryDeadlineMs(rtt_ms);
  return {soft_deadline_ms, soft_fir_confirmation_delay_ms,
          hard_deadline_ms, video_recovery::DeltaAssemblyLimitMs(rtt_ms),
          video_recovery::TailNackRetryIntervalMs(rtt_ms), rtt_ms};
}

void RtpVideoReceiver::ResetPathTiming() {
  std::lock_guard<std::mutex> lock(nack_mtx_);
  nack_->ResetPathTiming();
  last_nack_copy_ = Timestamp::MinusInfinity();
  playout_timing_.Reset();
  recovery_rtt_ms_.store(0, std::memory_order_relaxed);
  if (nack_->HasPendingNacks()) RequestProcess();
}

void RtpVideoReceiver::OnRttUpdate(int64_t rtt_ms) {
  if (!RtxEnabled()) {
    return;
  }
  std::lock_guard<std::mutex> lock(nack_mtx_);
  if (nack_) {
    nack_->UpdateRtt(rtt_ms);
    if (nack_->HasRttSample()) {
      const auto rtt = std::max<int64_t>(nack_->RttMs(), 1);
      if (recovery_rtt_ms_.exchange(rtt, std::memory_order_relaxed) != rtt) {
        std::lock_guard pending_lock(pending_frames_mtx_);
        if (nack_->HasPendingNacks() || !pending_frames_.empty())
          RequestProcess();
      }
    }
  }
}

void RtpVideoReceiver::MaybeLogRecoveryStats(bool force) {
  constexpr int64_t kRecoveryStatsIntervalMs = 5000;
  const int64_t now_ms = clock_->CurrentTime().ms();
  const int64_t interval_ms = now_ms - last_recovery_stats_log_ms_;
  if (!force && interval_ms < kRecoveryStatsIntervalMs) {
    return;
  }
  last_recovery_stats_log_ms_ = now_ms;
  {
    std::lock_guard<std::mutex> lock(fec_mtx_);
    if (fec_receiver_) {
      const auto& fec = fec_receiver_->Stats();
      LOG_DEBUG(
          "FEC receive: channel={} source={} repair={} recovered={} expired={} "
          "rejected={} codec_errors={}",
          log_context_, fec.source_packets, fec.repair_packets,
          fec.recovered_packets, fec.expired_blocks, fec.rejected_packets,
          fec.codec_errors);
    }
  }

  const auto take = [](std::atomic<uint64_t>& counter) {
    return counter.exchange(0, std::memory_order_relaxed);
  };
  const uint64_t completed_frames = take(recovery_completed_frames_);
  const uint64_t discarded_frames = take(recovery_discarded_frames_);
  const uint64_t skipped_t1 = take(recovery_skipped_enhancement_frames_);
  const uint64_t soft_stalls = take(recovery_soft_stalls_);
  const uint64_t hard_timeouts = take(recovery_hard_timeouts_);
  const uint64_t admission_stalls = take(recovery_admission_stalls_);
  const uint64_t obsolete_packets = take(recovery_obsolete_packets_);
  const uint64_t accepted_rtx_packets =
      take(recovery_accepted_rtx_packets_);
  const uint64_t late_rtx_packets = take(recovery_late_rtx_packets_);
  const uint64_t fir_sent = take(recovery_fir_sent_);
  const uint64_t fir_suppressed = take(recovery_fir_suppressed_);
  const uint64_t fir_failed = take(recovery_fir_failed_);
  const uint64_t soft_fir_sent = take(recovery_soft_fir_sent_);
  const uint64_t soft_fir_avoided = take(recovery_soft_fir_avoided_);
  const uint64_t soft_fir_repaired = take(recovery_soft_fir_repaired_);
  const uint64_t soft_fir_repair_total_ms =
      take(recovery_soft_fir_repair_total_ms_);
  const uint64_t soft_fir_repair_max_ms =
      take(recovery_soft_fir_repair_max_ms_);
  const int64_t soft_fir_repair_avg_ms = soft_fir_repaired != 0
      ? static_cast<int64_t>(soft_fir_repair_total_ms / soft_fir_repaired)
      : -1;
  const uint64_t fir_responses = take(recovery_fir_responses_);
  const uint64_t fir_response_total_ms =
      take(recovery_fir_response_total_ms_);
  const uint64_t fir_response_max_ms =
      take(recovery_fir_response_max_ms_);
  const int64_t fir_response_avg_ms =
      fir_responses != 0
          ? static_cast<int64_t>(fir_response_total_ms / fir_responses)
          : -1;

  const bool has_recovery_activity =
      discarded_frames != 0 || skipped_t1 != 0 || soft_stalls != 0 || hard_timeouts != 0 ||
      obsolete_packets != 0 || accepted_rtx_packets != 0 || fir_sent != 0 ||
      fir_suppressed != 0 || fir_failed != 0 || soft_fir_sent != 0 ||
      soft_fir_avoided != 0 || soft_fir_repaired != 0 || fir_responses != 0 ||
      admission_stalls != 0;
  if (!has_recovery_activity) {
    return;
  }

  const FrameRecoveryTiming recovery_timing = GetFrameRecoveryTiming();
  int64_t rtt_ms = -1;
  NackRequester::RepairTiming repair;
  {
    std::lock_guard<std::mutex> lock(nack_mtx_);
    if (nack_ && nack_->HasRttSample()) {
      rtt_ms = nack_->RttMs();
      repair = nack_->GetRepairTiming(clock_->CurrentTime());
    }
  }

  if (hard_timeouts != 0) {
    LOG_WARN(
        "Video recovery degraded: channel={} media_ssrc={} interval_ms={} "
        "rtt_ms={} soft_deadline_ms={} soft_fir_delay_ms={} "
        "hard_deadline_ms={} completed_frames={} "
        "discarded_frames={} skipped_t1={} soft_stalls={} hard_timeouts={} "
        "obsolete_packets={} accepted_rtx_packets={} late_rtx_packets={} "
        "fir_pending={} fir_sent={} fir_suppressed={} fir_failed={} "
        "soft_fir_sent={} soft_fir_avoided={} soft_fir_repaired={} "
        "soft_fir_repair_avg_ms={} soft_fir_repair_max_ms={} "
        "fir_response_count={} fir_response_avg_ms={} fir_response_max_ms={} "
        "admission_stalls={} rtt_peak_ms={} rtt_deviation_ms={} "
        "rtx_exchange_ms={} repair_p90_ms={} repair_samples={}",
        log_context_, remote_ssrc_.load(), interval_ms, rtt_ms,
        recovery_timing.soft_deadline_ms,
        recovery_timing.soft_fir_confirmation_delay_ms,
        recovery_timing.hard_deadline_ms, completed_frames,
        discarded_frames, skipped_t1, soft_stalls, hard_timeouts, obsolete_packets,
        accepted_rtx_packets, late_rtx_packets,
        keyframe_request_pending_.load(std::memory_order_relaxed), fir_sent,
        fir_suppressed, fir_failed, soft_fir_sent, soft_fir_avoided,
        soft_fir_repaired, soft_fir_repair_avg_ms, soft_fir_repair_max_ms,
        fir_responses, fir_response_avg_ms, fir_response_max_ms,
        admission_stalls, repair.peak_rtt.ms(), repair.deviation.ms(),
        repair.exchange.ms(), repair.p90_ms, repair.samples);
  } else {
    LOG_DEBUG(
        "Video recovery activity: channel={} media_ssrc={} interval_ms={} "
        "rtt_ms={} soft_deadline_ms={} soft_fir_delay_ms={} "
        "hard_deadline_ms={} completed_frames={} "
        "discarded_frames={} skipped_t1={} soft_stalls={} hard_timeouts={} "
        "obsolete_packets={} accepted_rtx_packets={} late_rtx_packets={} "
        "fir_pending={} fir_sent={} fir_suppressed={} fir_failed={} "
        "soft_fir_sent={} soft_fir_avoided={} soft_fir_repaired={} "
        "soft_fir_repair_avg_ms={} soft_fir_repair_max_ms={} "
        "fir_response_count={} fir_response_avg_ms={} fir_response_max_ms={} "
        "admission_stalls={} rtt_peak_ms={} rtt_deviation_ms={} "
        "rtx_exchange_ms={} repair_p90_ms={} repair_samples={}",
        log_context_, remote_ssrc_.load(), interval_ms, rtt_ms,
        recovery_timing.soft_deadline_ms,
        recovery_timing.soft_fir_confirmation_delay_ms,
        recovery_timing.hard_deadline_ms, completed_frames,
        discarded_frames, skipped_t1, soft_stalls, hard_timeouts, obsolete_packets,
        accepted_rtx_packets, late_rtx_packets,
        keyframe_request_pending_.load(std::memory_order_relaxed), fir_sent,
        fir_suppressed, fir_failed, soft_fir_sent, soft_fir_avoided,
        soft_fir_repaired, soft_fir_repair_avg_ms, soft_fir_repair_max_ms,
        fir_responses, fir_response_avg_ms, fir_response_max_ms,
        admission_stalls, repair.peak_rtt.ms(), repair.deviation.ms(),
        repair.exchange.ms(), repair.p90_ms, repair.samples);
  }
}

bool RtpVideoReceiver::IsReceivingKeyFrame() {
  const int64_t now_ms = clock_->CurrentTime().ms();
  const auto timing = GetFrameRecoveryTiming();
  std::lock_guard<std::mutex> lock(pending_frames_mtx_);
  for (const auto& [_, frame] : pending_frames_) {
    if (frame.is_keyframe &&
        (frame.is_complete ||
         (now_ms - frame.arrival_time <=
              FrameAssemblyLimitMs(true, pending_frames_.size() == 1,
                                   timing.delta_assembly_limit_ms) &&
          now_ms - frame.last_progress_time <= timing.soft_deadline_ms)))
      return true;
  }
  return false;
}

void RtpVideoReceiver::MaybeRetryKeyFrameRequest() {
  const int64_t now_ms = clock_->CurrentTime().ms();
  bool awaiting_keyframe = false;
  {
    std::lock_guard<std::mutex> lock(pending_frames_mtx_);
    awaiting_keyframe = awaiting_keyframe_;
    if (awaiting_keyframe && RtxEnabled() && pending_frames_.size() == 1) {
      const auto& frame = pending_frames_.begin()->second;
      // A new IDR retires the old RTX history. Let the keyframe's own
      // repair and FIR deadlines run before the periodic retry takes over.
      if (frame.is_keyframe && frame.NeedsTail() && !frame.soft_fir_requested)
        return;
    }
  }
  if (!awaiting_keyframe) {
    return;
  }

  if (now_ms >=
      next_keyframe_request_ms_.load(std::memory_order_relaxed)) {
    SendKeyFrameRequest(false);
  }
  const auto next = next_keyframe_request_ms_.load(std::memory_order_relaxed);
  if (next > now_ms) RequestProcess(std::chrono::milliseconds(next - now_ms));
}

void RtpVideoReceiver::OnCompleteRecoveryFrame(uint32_t timestamp,
                                              bool is_keyframe,
                                              int64_t now_ms,
                                              uint64_t request_generation) {
  if (!keyframe_request_pending_.load(std::memory_order_acquire) &&
      !keyframe_request_in_flight_.load(std::memory_order_acquire)) {
    return;
  }
  std::lock_guard<std::mutex> lock(rtcp_sender_mtx_);
  std::lock_guard<std::mutex> pending_lock(pending_frames_mtx_);
  if (is_keyframe && !awaiting_keyframe_ &&
      request_generation ==
          keyframe_request_generation_.load(std::memory_order_relaxed) &&
      now_ms >= last_keyframe_request_ms_ &&
      (!keyframe_request_timestamp_floor_ ||
       !webrtc::AheadOf(*keyframe_request_timestamp_floor_, timestamp))) {
    keyframe_request_in_flight_.store(false, std::memory_order_release);
  }
  if (!keyframe_request_pending_.load(std::memory_order_relaxed)) return;
  const int64_t request_started_ms =
      keyframe_request_started_ms_.load(std::memory_order_relaxed);
  // Process clears awaiting_keyframe_ while accepting a synchronization
  // frame. A new explicit request may have re-entered that state before this
  // completion gets the send lock, even within the same clock millisecond.
  // An older keyframe also cannot close a newer soft frame's recovery event.
  if (awaiting_keyframe_ || now_ms < request_started_ms ||
      (soft_keyframe_request_timestamp_ &&
       webrtc::AheadOf(*soft_keyframe_request_timestamp_, timestamp)) ||
      (!is_keyframe && soft_keyframe_request_timestamp_ != timestamp)) {
    return;
  }
  if (!keyframe_request_pending_.exchange(false,
                                           std::memory_order_acq_rel)) {
    return;
  }
  keyframe_request_started_ms_.store(0, std::memory_order_relaxed);
  soft_keyframe_request_timestamp_.reset();
  // Keep the FIR send cooldown. Finishing a soft repair must not cause another
  // request merely to tidy up an already healthy decoder reference chain.

  const uint64_t response_ms =
      static_cast<uint64_t>(now_ms - request_started_ms);
  auto& completed = is_keyframe ? recovery_fir_responses_
                               : recovery_soft_fir_repaired_;
  auto& total_ms = is_keyframe ? recovery_fir_response_total_ms_
                              : recovery_soft_fir_repair_total_ms_;
  auto& max_ms = is_keyframe ? recovery_fir_response_max_ms_
                            : recovery_soft_fir_repair_max_ms_;
  completed.fetch_add(1, std::memory_order_relaxed);
  total_ms.fetch_add(response_ms, std::memory_order_relaxed);
  uint64_t previous_max = max_ms.load(std::memory_order_relaxed);
  while (previous_max < response_ms &&
         !max_ms.compare_exchange_weak(
             previous_max, response_ms, std::memory_order_relaxed)) {
  }
  if (is_keyframe && response_ms >= 500) {
    LOG_INFO("Delayed recovery keyframe: channel={} ssrc={} rtp_ts={} first_fir_age_ms={}",
             log_context_, remote_ssrc_.load(), timestamp, response_ms);
  }
  LOG_DEBUG("Video recovery completed: channel={} ssrc={} rtp_ts={} outcome={} "
            "first_fir_age_ms={} last_fir_age_ms={}",
            log_context_, remote_ssrc_.load(), timestamp, is_keyframe ? "keyframe" : "repaired_without_keyframe",
            response_ms, now_ms - last_keyframe_request_ms_);
}

void RtpVideoReceiver::DropFrameAssembly(uint32_t timestamp) {
  std::lock_guard<std::mutex> lock(frame_assembly_mtx_);
  ClearFrameMarkers(timestamp);

  for (auto it = incomplete_h264_frame_list_.begin();
       it != incomplete_h264_frame_list_.end();) {
    if (it->second.Timestamp() == timestamp) {
      it = incomplete_h264_frame_list_.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = incomplete_h265_packets_.begin(); it != incomplete_h265_packets_.end();) {
    if (it->second.Timestamp() == timestamp) it = incomplete_h265_packets_.erase(it);
    else ++it;
  }
  for (auto it = incomplete_av1_frame_list_.begin();
       it != incomplete_av1_frame_list_.end();) {
    if (it->second.Timestamp() == timestamp) {
      it = incomplete_av1_frame_list_.erase(it);
    } else {
      ++it;
    }
  }
}

bool RtpVideoReceiver::IsFrameTimestampObsolete(uint32_t timestamp) {
  std::lock_guard<std::mutex> lock(pending_frames_mtx_);
  return IsFrameTimestampObsoleteLocked(timestamp);
}

bool RtpVideoReceiver::IsFrameTimestampObsoleteLocked(uint32_t timestamp) const {
  const bool already_completed =
      last_complete_frame_ts_.has_value() &&
      !webrtc::AheadOf(timestamp, *last_complete_frame_ts_);
  const bool already_discarded =
      last_discarded_frame_ts_.has_value() &&
      !webrtc::AheadOf(timestamp, *last_discarded_frame_ts_);
  return already_completed || already_discarded;
}

void RtpVideoReceiver::MarkFrameDiscardedLocked(uint32_t timestamp) {
  if (!last_discarded_frame_ts_.has_value() ||
      webrtc::AheadOf(timestamp, *last_discarded_frame_ts_)) {
    last_discarded_frame_ts_ = timestamp;
  }
}

RtpVideoReceiver::RecoverySchedule RtpVideoReceiver::GetRecoveryScheduleLocked(
    const PendingFrame& frame, const FrameRecoveryTiming& timing,
    webrtc::Timestamp now, int64_t recovery_age_ms, bool has_blocking_nacks,
    bool waiting_for_sync) const {
  RecoverySchedule schedule{
      timing.soft_deadline_ms,
      timing.soft_deadline_ms + timing.soft_fir_confirmation_delay_ms,
      std::nullopt};
  if (!RtxEnabled() || !nack_ || frame.soft_fir_requested) return schedule;

  const auto last = frame.last_sequence_number;
  const bool sole_tail = pending_frames_.size() == 1 && frame.NeedsTail();
  const bool key_tail = sole_tail && frame.is_keyframe;
  // Keep the speculative tail request available after escalation as well:
  // when a lost request or reply leaves the frame missing only its tail,
  // there is no NACK list entry for the timer to retry.
  if (sole_tail && (key_tail || !nack_->HasPendingNacks()) &&
      nack_->IsNewestPacket(*last)) {
    schedule.tail_nack = static_cast<uint16_t>(*last + 1);
    // Each new speculative sequence needs its own interval of silence,
    // even if an earlier fragment already triggered recovery.
    if (nack_->HasRecentRtt(now)) {
      schedule.warning_ms = std::min(schedule.warning_ms,
                                     timing.soft_fir_confirmation_delay_ms);
    }
  }
  if (!frame.recovery_escalated) return schedule;
  if (waiting_for_sync && !key_tail) return schedule;
  if (key_tail && awaiting_keyframe_ && nack_->HasRecentRtt(now)) {
    // Periodic FIR was eligible as soon as progress stopped for one soft
    // window. Only a measured repair in flight can defer it past that point.
    schedule.fir_delay_ms = timing.soft_deadline_ms;
  }
  if (has_blocking_nacks && !key_tail) {
    const auto spare = timing.hard_deadline_ms - schedule.fir_delay_ms - 75;
    schedule.fir_delay_ms += std::min(3 * nack_->ReorderWaitMs(now),
                                      std::max<int64_t>(0, spare));
  }

  const bool tail = !frame.is_complete && !has_blocking_nacks;
  if ((!frame.is_keyframe || key_tail) && last) {
    // Include the possible marker immediately beyond the last fragment for
    // timing only. It does not advance sequence tracking or create retries.
    const uint16_t through = (tail || key_tail) && !frame.tail_received
                                 ? static_cast<uint16_t>(*last + 1)
                                 : *last;
    const auto start = webrtc::Timestamp::Millis(now.ms() - recovery_age_ms);
    const auto repair = nack_->ExpectedRepairTime(
        through, start + webrtc::TimeDelta::Millis(schedule.fir_delay_ms));
    if (repair) {
      schedule.fir_delay_ms = std::clamp((*repair - start).ms(),
                                         schedule.fir_delay_ms,
                                         timing.hard_deadline_ms);
    }
  }
  // A soft FIR must leave at least one exchange before the hard deadline.
  // Process() checks the hard timeout first, so a FIR delay at or past the
  // deadline is never executed and the frame is dropped without a FIR. This
  // also lets a tail-only frame escalate at the normal soft delay instead of
  // waiting for the next picture (which may be far away on a static desktop).
  schedule.fir_delay_ms = video_recovery::BoundedSoftFirDelayMs(
      schedule.fir_delay_ms, timing.hard_deadline_ms,
      timing.tail_nack_retry_ms);
  return schedule;
}

bool RtpVideoReceiver::WaitForPlayoutLocked(PendingFrame& ready, int64_t now_ms) {
  // Schedule once, before taking a decoder slot. Packet arrivals and NACK
  // timers can wake this thread while a frame is waiting.
  if (!playout_ || !playout_->Enabled()) {
    playout_timing_.Reset();
    return false;
  }
  // Bypass recovery and keyframes without erasing the jitter history.
  if (ready.is_keyframe || ready.recovery_escalated || !ready.frame) return false;
  const bool bypassing = playout_->Bypassing(now_ms);
  if (!ready.playout_due_ms) {
    // Keep sampling during input bypass so it doesn't look like a capture
    // gap longer than 250 ms to the jitter estimator.
    const auto arrived = ready.frame->ReceivedTimestamp() / 1000;
    const auto delay = playout_timing_.DelayMs(
        ready.frame->CapturedTimestamp() / 1000, arrived);
    // Subtract any time spent waiting for an earlier frame or the decoder.
    ready.playout_due_ms = bypassing
        ? now_ms
        : now_ms + std::clamp<int64_t>(
              arrived + delay - system_clock_->CurrentTimeMs(), 0, delay);
  }
  if (bypassing || *ready.playout_due_ms <= now_ms) return false;
  RequestProcess(std::chrono::milliseconds(*ready.playout_due_ms - now_ms));
  return true;
}

bool RtpVideoReceiver::Process() {
  if (!is_running_.load()) {
    return false;
  }

  ProcessPendingNacks();
  MaybeLogRecoveryStats();
  MaybeRetryKeyFrameRequest();

  const FrameRecoveryTiming recovery_timing = GetFrameRecoveryTiming();
  const int64_t skip_grace_ms =
      video_recovery::DiscardableSkipGraceMs(recovery_timing.rtt_ms);
  while (true) {
    std::unique_ptr<ReceivedFrame> completed_frame;
    uint32_t dropped_timestamp = 0;
    bool dropped_frame = false;
    bool recovery_timed_out = false;
    std::optional<FailedKeyFrame> failed_keyframe;
    bool soft_stall_started = false;
    std::optional<uint16_t> tail_nack;
    bool request_soft_fir = false;
    bool completed_keyframe = false;
    uint32_t recovery_timestamp = 0;
    uint64_t recovery_request_generation = 0;
    bool soft_fir_avoided = false;
    bool skipped_enhancement = false;
    const auto now = clock_->CurrentTime();
    const int64_t now_ms = now.ms();

    {
      // Packet ingestion clears a NACK and inserts its frame under the same
      // assembly lock. A later delta must not slip between those operations.
      std::lock_guard assembly_lock(frame_assembly_mtx_);
      std::lock_guard<std::mutex> nack_lock(nack_mtx_);
      std::lock_guard<std::mutex> pending_lock(pending_frames_mtx_);
      if (pending_frames_.empty()) {
        break;
      }
      auto it = pending_frames_.begin();
      recovery_timestamp = it->first;
      recovery_request_generation = it->second.request_generation;
      const int64_t frame_age_ms = now_ms - it->second.arrival_time;
      const int64_t assembly_limit_ms = FrameAssemblyLimitMs(
          it->second.is_keyframe, pending_frames_.size() == 1,
          recovery_timing.delta_assembly_limit_ms);
      const auto& pending = it->second;
      // Once T0 is at the front, its pacer-stamped run can retire a missing
      // T1 suffix. Never clear an earlier reference loss along with it.
      if (pending.previous_discardable_range && RtxEnabled() &&
          !nack_->FirstMissingTime(
              static_cast<uint16_t>(pending.previous_discardable_range->first - 1))) {
        nack_->ClearUpTo(pending.previous_discardable_range->second);
        it->second.previous_discardable_range.reset();
      }
      const auto missing_since =
          nack_ ? nack_->FirstMissingTime(it->second.last_sequence_number)
                : std::nullopt;
      const bool has_blocking_nacks = missing_since.has_value();
      int64_t recovery_age_ms =
          missing_since
              ? now_ms - missing_since->ms()
              : (!it->second.is_complete
                     ? now_ms - it->second.last_progress_time
                     : frame_age_ms);
      // ClearUpTo and the retired timestamp both cover all earlier pictures.
      // Never advance either past a gap outside this enhancement frame.
      // With RTX enabled, video_channel_send.cpp puts padding on rtx_ssrc_
      // so it cannot consume sequence numbers in the media range.
      const bool can_skip = pending.discardable_range && !pending.is_keyframe &&
          !pending.is_complete && RtxEnabled() &&
          !nack_->FirstMissingTime(
              static_cast<uint16_t>(pending.discardable_range->first - 1));
      const bool skip_grace_elapsed =
          skip_grace_ms == 0 || frame_age_ms >= skip_grace_ms;
      const bool assembling_keyframe = pending.is_keyframe && !pending.is_complete;
      if (assembling_keyframe && has_blocking_nacks) {
        // An old gap must not consume the budget of a progressing IDR.
        recovery_age_ms =
            std::min(recovery_age_ms, now_ms - pending.last_progress_time);
      }
      const bool expired = frame_age_ms > assembly_limit_ms ||
                           recovery_age_ms > recovery_timing.hard_deadline_ms;
      const bool waiting_for_sync =
          awaiting_keyframe_ || !last_complete_frame_ts_;
      const auto schedule = GetRecoveryScheduleLocked(
          pending, recovery_timing, now, recovery_age_ms, has_blocking_nacks,
          waiting_for_sync);
      const bool is_older_than_decoded_frame =
          last_complete_frame_ts_.has_value() &&
          !webrtc::AheadOf(it->first, *last_complete_frame_ts_);
      bool newer_complete_keyframe_available = false;
      // A complete synchronization point supersedes a broken chain even
      // before the repair warning. Preserve playable deltas unless decoder
      // backpressure has already exhausted their latency budget.
      const bool stale_at_decoder = pending.admission_blocked_since_ms &&
          frame_age_ms >= recovery_timing.soft_deadline_ms;
      if (stale_at_decoder ||
          ((!pending.is_complete || has_blocking_nacks || waiting_for_sync ||
            pending.recovery_escalated || frame_age_ms > assembly_limit_ms) &&
           !(pending.is_complete && pending.is_keyframe))) {
        for (auto keyframe_it = std::next(it);
             keyframe_it != pending_frames_.end(); ++keyframe_it) {
          if (keyframe_it->second.is_complete &&
              keyframe_it->second.is_keyframe) {
            if (nack_ && keyframe_it->second.last_sequence_number)
              nack_->ClearUpTo(*keyframe_it->second.last_sequence_number);
            newer_complete_keyframe_available = true;
            break;
          }
        }
      }

      if (is_older_than_decoded_frame) {
        dropped_timestamp = it->first;
        dropped_frame = true;
        pending_frames_.erase(it);
      } else if (can_skip && !newer_complete_keyframe_available &&
                 (expired || (pending_frames_.size() > 1 && skip_grace_elapsed))) {
        skipped_enhancement = true;
        dropped_timestamp = it->first;
        dropped_frame = true;
        // Unsent T1 fragments never occupy media sequence numbers. The
        // next IDR may already use the planned suffix for its own packets.
        nack_->ClearUpTo(*pending.last_sequence_number);
        MarkFrameDiscardedLocked(dropped_timestamp);
        pending_frames_.erase(it);
      } else if (newer_complete_keyframe_available) {
        // Present the newer synchronization point without waiting for repair.
        awaiting_keyframe_ = true;
        dropped_timestamp = it->first;
        dropped_frame = true;
        MarkFrameDiscardedLocked(dropped_timestamp);
        pending_frames_.erase(it);
      } else if (it->second.is_complete && awaiting_keyframe_ &&
                 !it->second.is_keyframe) {
        // An incomplete frame may still be missing its IDR header. Preserve
        // that repair opportunity; only discard known complete deltas here.
        dropped_timestamp = it->first;
        dropped_frame = true;
        if (nack_ && it->second.last_sequence_number)
          nack_->ClearUpTo(*it->second.last_sequence_number);
        MarkFrameDiscardedLocked(dropped_timestamp);
        pending_frames_.erase(it);
      } else if (it->second.is_complete &&
                 video_recovery::ShouldDeliverCompleteFrame(
                     it->second.is_keyframe, awaiting_keyframe_,
                     has_blocking_nacks, frame_age_ms, assembly_limit_ms,
                     recovery_timing.hard_deadline_ms)) {
        if (WaitForPlayoutLocked(it->second, now_ms)) break;
        if (frame_admission_ && !frame_admission_(it->second.is_keyframe)) {
          recovery_admission_stalls_.fetch_add(1, std::memory_order_relaxed);
          // Completion normally wakes us. Keep a fallback for lost output
          // callbacks and capacity held by other displays on the shared queue.
          RequestProcess(std::chrono::milliseconds(5));
          auto& since = it->second.admission_blocked_since_ms;
          if (!since) since = now_ms;
          if (!it->second.is_keyframe ||
              now_ms - *since < video_recovery::kDecodeOutputTimeoutMs) break;
          recovery_timed_out = true;
        } else {
          // All packets of this keyframe have been assembled. Earlier losses
          // cannot invalidate it or the deltas that reference it.
          if (it->second.is_keyframe && nack_ && it->second.last_sequence_number) {
            nack_->ClearUpTo(*it->second.last_sequence_number);
          }
          awaiting_keyframe_ = false;
          soft_fir_avoided = it->second.recovery_escalated &&
                             !it->second.soft_fir_requested;
          last_complete_frame_ts_ = it->first;
          completed_keyframe = it->second.is_keyframe;
          completed_frame = std::move(it->second.frame);
          pending_frames_.erase(it);
        }
      } else if (expired) {
        recovery_timed_out = true;
      } else if (!it->second.recovery_escalated &&
                 recovery_age_ms > schedule.warning_ms) {
        // Treat the soft deadline as a warning first. A short confirmation
        // window gives the aggressive NACK schedule one more chance to finish
        // without paying for an unnecessary full key frame.
        it->second.recovery_escalated = true;
        soft_stall_started = true;
        tail_nack = schedule.tail_nack;
      } else if (it->second.recovery_escalated &&
                 !it->second.soft_fir_requested && schedule.tail_nack &&
                 (pending.tail_nack_attempt_ms ||
                  recovery_age_ms > schedule.warning_ms) &&
                 video_recovery::TailNackRetryDue(
                     it->second.tail_nack_attempt_ms.has_value(),
                     it->second.tail_nack_attempt_ms.value_or(0), now_ms,
                     recovery_timing.tail_nack_retry_ms,
                     it->second.tail_nack_attempts)) {
        // The tail packet has no NACK list entry until a later packet arrives.
        // Retry the speculative request instead of waiting for the next frame
        // or the hard timeout, which previously abandoned the frame with
        // `missing=false`.
        tail_nack = schedule.tail_nack;
      } else if (it->second.recovery_escalated &&
                 !it->second.soft_fir_requested &&
                 !can_skip &&
                 recovery_age_ms > schedule.fir_delay_ms) {
        it->second.soft_fir_requested = true;
        request_soft_fir = true;
        LOG_DEBUG("Video frame recovery FIR: channel={} timestamp={} "
                  "keyframe={} frame_age_ms={} recovery_age_ms={} missing={} "
                  "fir_delay_ms={} hard_deadline_ms={}",
                  log_context_, it->first, it->second.is_keyframe, frame_age_ms,
                  recovery_age_ms, has_blocking_nacks, schedule.fir_delay_ms,
                  recovery_timing.hard_deadline_ms);
      } else {
        int64_t threshold = recovery_timing.hard_deadline_ms;
        if (!it->second.recovery_escalated) {
          threshold = schedule.warning_ms;
        } else if (!it->second.soft_fir_requested) {
          if (!can_skip) threshold = schedule.fir_delay_ms;
          if (schedule.tail_nack &&
              it->second.tail_nack_attempts <
                  video_recovery::kMaxTailNackAttempts) {
            // Wake for the next speculative tail request rather than waiting
            // until the FIR deadline to send it.
            const int64_t tail_threshold = pending.tail_nack_attempt_ms
                ? recovery_age_ms + (*pending.tail_nack_attempt_ms +
                                     recovery_timing.tail_nack_retry_ms - now_ms)
                : schedule.warning_ms;
            threshold = std::min(threshold, tail_threshold);
          }
        }
        auto delay_ms = std::min(assembly_limit_ms - frame_age_ms,
                                 threshold - recovery_age_ms) + 1;
        if (can_skip && pending_frames_.size() > 1) {
          // Wake at the inclusive grace deadline even if no more packets arrive.
          delay_ms = std::min(delay_ms, skip_grace_ms - frame_age_ms);
        }
        RequestProcess(
            std::chrono::milliseconds(std::max<int64_t>(1, delay_ms)));
        break;
      }

      if (recovery_timed_out) {
        if (it->second.is_keyframe) {
          failed_keyframe = FailedKeyFrame{it->second.arrival_time,
                                          it->second.request_generation,
                                          it->first};
        }
        dropped_timestamp = it->first;
        dropped_frame = true;
        LOG_DEBUG("Video frame recovery timeout: channel={} timestamp={} "
                  "keyframe={} frame_age_ms={} recovery_age_ms={} missing={} "
                  "tail_attempts={}",
                  log_context_, it->first, it->second.is_keyframe, frame_age_ms,
                  recovery_age_ms, has_blocking_nacks,
                  it->second.tail_nack_attempts);
        awaiting_keyframe_ = true;
        if (nack_ && it->second.last_sequence_number.has_value()) {
          // Only abandon losses that can affect this frame. Newer frames,
          // especially an in-flight keyframe, retain their retransmission
          // state.
          nack_->ClearUpTo(*it->second.last_sequence_number);
        }
        pending_frames_.erase(it);
        // A hard timeout is an explicit decision to abandon this timestamp.
        // Remember it before releasing the lock so late fragments cannot
        // recreate the same pending frame and time out a second time.
        MarkFrameDiscardedLocked(dropped_timestamp);
      }
    }

    if (skipped_enhancement) {
      recovery_skipped_enhancement_frames_.fetch_add(
          1, std::memory_order_relaxed);
    }
    if (dropped_frame) {
      recovery_discarded_frames_.fetch_add(1, std::memory_order_relaxed);
      DropFrameAssembly(dropped_timestamp);
    }

    if (soft_fir_avoided) {
      recovery_soft_fir_avoided_.fetch_add(1,
                                            std::memory_order_relaxed);
    }

    if (recovery_timed_out) {
      recovery_hard_timeouts_.fetch_add(1, std::memory_order_relaxed);
      if (failed_keyframe ||
          now_ms >=
              next_keyframe_request_ms_.load(std::memory_order_relaxed)) {
        SendKeyFrameRequest(false, failed_keyframe);
      }
      RequestProcess();
      return false;
    }

    if (soft_stall_started || tail_nack) {
      if (tail_nack) {
        // Failed sends consume an attempt too. Only successful requests
        // should contribute to the expected RTX arrival time.
        const bool sent = SendNack({*tail_nack});
        std::lock_guard<std::mutex> nack_lock(nack_mtx_);
        std::lock_guard<std::mutex> pending_lock(pending_frames_mtx_);
        auto frame_it = pending_frames_.find(recovery_timestamp);
        if (frame_it != pending_frames_.end() && frame_it->second.NeedsTail() &&
            uint16_t(*frame_it->second.last_sequence_number + 1) == *tail_nack) {
          if (sent) nack_->OnTailNackSent(*tail_nack);
          ++frame_it->second.tail_nack_attempts;
          frame_it->second.tail_nack_attempt_ms = clock_->CurrentTime().ms();
        }
      }
      if (soft_stall_started)
        recovery_soft_stalls_.fetch_add(1, std::memory_order_relaxed);
      RequestProcess();
      return false;
    }

    if (request_soft_fir) {
      if (now_ms >=
          next_keyframe_request_ms_.load(std::memory_order_relaxed)) {
        if (SendKeyFrameRequest(false, std::nullopt, recovery_timestamp)) {
          recovery_soft_fir_sent_.fetch_add(1,
                                             std::memory_order_relaxed);
        }
      }
      RequestProcess();
      return false;
    }

    if (dropped_frame) {
      continue;
    }

    if (completed_frame) {
      OnCompleteRecoveryFrame(recovery_timestamp, completed_keyframe, now_ms,
                              recovery_request_generation);
      recovery_completed_frames_.fetch_add(1, std::memory_order_relaxed);
      if (on_receive_complete_frame_) {
        completed_frame->SetKeyFrame(completed_keyframe);
        on_receive_complete_frame_(std::move(completed_frame));
      }
    }
  }

  return true;
}

void RtpVideoReceiver::ReviseFrequencyAndJitter(int payload_type_frequency) {
  if (payload_type_frequency == last_payload_type_frequency_) {
    return;
  }

  if (payload_type_frequency != 0) {
    if (last_payload_type_frequency_ != 0) {
      // Value in "jitter_q4_" variable is a number of samples.
      // I.e. jitter = timestamp (s) * frequency (Hz).
      // Since the frequency has changed we have to update the number of
      // samples accordingly. The new value should rely on a new frequency.

      // If we don't do such procedure we end up with the number of samples
      // that cannot be converted into TimeDelta correctly (i.e. jitter =
      // jitter_q4_ >> 4 / payload_type_frequency). In such case, the number
      // of samples has a "mix".

      // Doing so we pretend that everything prior and including the current
      // packet were computed on packet's frequency.
      jitter_q4_ = static_cast<int>(static_cast<uint64_t>(jitter_q4_) *
                                    payload_type_frequency /
                                    last_payload_type_frequency_);
    }
    // If last_payload_type_frequency_ is not present, the jitter_q4_
    // variable has its initial value.

    // Keep last_payload_type_frequency_ up to date and non-zero (set).
    last_payload_type_frequency_ = payload_type_frequency;
  }
}

void RtpVideoReceiver::SendRR() {
  const uint32_t now =
      SystemClock::CompactNtp(system_clock_->CurrentNtpTime());
  ReceiverReport rtcp_rr;
  RtcpReportBlock report;

  {
    std::lock_guard<std::mutex> stats_lock(receiver_stats_mtx_);

    // RFC 3550 section 6.4.1 uses an eight-bit fixed-point fraction.
    // Reordered originals can reduce the cumulative count between reports.
    const int64_t exp_since_last =
        extended_high_seq_num_ - last_extended_high_seq_num_;
    const int64_t lost_since_last =
        int64_t(cumulative_loss_) - last_report_cumulative_loss_;
    fraction_lost_ = exp_since_last > 0
        ? static_cast<uint8_t>(std::clamp<int64_t>(
              lost_since_last * 256 / exp_since_last, 0, 255))
        : 0;

    cumulative_lost_ = cumulative_loss_ + cumulative_loss_rtcp_offset_;
    if (cumulative_lost_ < 0) {
      // Clamp to zero. Work around to accommodate for senders that misbehave
      // with negative cumulative loss.
      cumulative_lost_ = 0;
      cumulative_loss_rtcp_offset_ = -cumulative_loss_;
    }
    if (cumulative_lost_ > 0x7fffff) {
      // Packets lost is a 24 bit signed field, and thus should be clamped, as
      // described in RFC 3550 appendix A.3.
      cumulative_lost_ = 0x7fffff;
    }

    const uint32_t delay_since_last_sr =
        last_remote_ntp_timestamp != 0
            ? now - last_arrival_ntp_timestamp
            : 0;

    report.SetMediaSsrc(remote_ssrc_.load());
    report.SetFractionLost(fraction_lost_);
    report.SetCumulativeLost(cumulative_lost_);
    report.SetExtHighestSeqNum(extended_high_seq_num_);
    report.SetJitter(jitter_);
    report.SetLastSr(last_remote_ntp_timestamp);
    report.SetDelayLastSr(delay_since_last_sr);
    rtcp_rr.SetSenderSsrc(ssrc_);
    rtcp_rr.SetReportBlock(report);

    last_extended_high_seq_num_ = extended_high_seq_num_;
    last_report_cumulative_loss_ = cumulative_loss_;
  }

  rtcp_rr.Build();
  SendRtcpRR(rtcp_rr);
}

void RtpVideoReceiver::StopRtcp() {
  is_running_.store(false);
  if (rtcp_stop_.load()) {
    return;
  }

  {
    std::lock_guard lock(rtcp_mtx_);
    rtcp_stop_.store(true);
  }
  rtcp_cv_.notify_all();
  if (rtcp_thread_.joinable()) {
    rtcp_thread_.join();
  }
}

VideoFeedback::VideoFeedback(std::shared_ptr<webrtc::Clock> clock,
                             std::function<int(const char*, size_t)> send)
    : clock_(std::move(clock)),
      ssrc_(GenerateUniqueSsrc()),
      sender_([send = std::move(send)](const uint8_t* data, size_t size) {
        return send(reinterpret_cast<const char*>(data), size);
      }, 1200),
      controller_(clock_, [this](std::vector<std::unique_ptr<RtcpPacket>> packets) {
        // ReceiveSideCongestionController serializes the send callback.
        for (auto& packet : packets) {
          packet->SetSenderSsrc(ssrc_);
          sender_.AppendPacket(*packet);
          if (!sender_.Send()) LOG_WARN("Failed sending congestion feedback");
        }
      }, [](int64_t, std::vector<uint32_t>) {}) {
  controller_.OnBitrateChanged(kMinFeedbackEstimateBps);
  worker_ = std::thread(&VideoFeedback::Run, this);
}

VideoFeedback::~VideoFeedback() {
  {
    std::lock_guard lock(mutex_);
    stopped_ = true;
  }
  cv_.notify_one();
  worker_.join();
  SSRCManager::Instance().DeleteSsrc(ssrc_);
}

void VideoFeedback::Report(const webrtc::RtpPacketReceived& packet) {
  controller_.OnReceivedPacket(packet, MediaType::VIDEO);
  std::lock_guard lock(mutex_);
  // A frame end can advance the deadline even when earlier packets are
  // already pending. Coalesce markers until the worker checks it again.
  const bool wake = !pending_bytes_ || (packet.Marker() && !pending_marker_);
  pending_marker_ |= packet.Marker();
  pending_bytes_ += packet.size();
  if (wake) cv_.notify_one();
}

void VideoFeedback::Run() {
  constexpr auto interval = TimeDelta::Millis(200);
  int64_t estimate_bps = kMinFeedbackEstimateBps;
  auto sample_start = Timestamp::Zero();
  size_t sample_bytes = 0;
  auto delay = TimeDelta::PlusInfinity();
  while (true) {
    std::unique_lock lock(mutex_);
    const auto ready = [&] {
      return stopped_ || pending_marker_ || (delay.IsInfinite() && pending_bytes_);
    };
    auto wait = delay;
    if (sample_bytes) {
      wait = std::min(wait, sample_start + interval - clock_->CurrentTime());
    }
    if (wait.IsInfinite()) {
      cv_.wait(lock, ready);
    } else if (wait > TimeDelta::Zero()) {
      cv_.wait_for(lock, std::chrono::microseconds(wait.us()), ready);
    }
    if (stopped_) return;
    pending_marker_ = false;
    const auto bytes = std::exchange(pending_bytes_, 0);
    lock.unlock();

    const auto now = clock_->CurrentTime();
    if (!sample_bytes) sample_start = now;
    sample_bytes += bytes;
    const auto elapsed = now - sample_start;
    if (sample_bytes) {
      // A partial window can already prove a higher rate. Decay by at most
      // 25% per complete window so sparse refreshes don't starve feedback.
      const auto rate = DataSize::Bytes(sample_bytes) / std::max(interval, elapsed);
      const int64_t floor_bps = elapsed < interval
          ? estimate_bps
          : std::max<int64_t>(kMinFeedbackEstimateBps, estimate_bps * 3 / 4);
      const auto next_bps = std::clamp<int64_t>(
          rate.bps(), floor_bps, std::numeric_limits<int>::max());
      if (next_bps != estimate_bps) {
        estimate_bps = next_bps;
        controller_.OnBitrateChanged(static_cast<int>(estimate_bps));
      }
    }
    if (elapsed >= interval) sample_bytes = 0;
    // Flush the last packet of a probe even when no new packets arrive.
    delay = std::max(controller_.MaybeProcess(), TimeDelta::Millis(1));
  }
}

void RtpVideoReceiver::RtcpThread() {
  while (!rtcp_stop_.load()) {
    std::unique_lock lock(rtcp_mtx_);
    if (rtcp_cv_.wait_for(lock, std::chrono::milliseconds(rtcp_scheduler_interval_ms_),
                          [this] { return rtcp_stop_.load(); })) break;
    lock.unlock();
    {
      std::lock_guard fec_lock(fec_mtx_);
      if (fec_receiver_) fec_receiver_->Expire(clock_->CurrentTime().ms());
    }
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       now - last_send_rtcp_rr_ts_)
                       .count();
    if (elapsed >= rtcp_rr_interval_ms_ &&
        has_received_media_packet_.load()) {
      SendRR();
      last_send_rtcp_rr_ts_ = now;
    }
  }
}

/******************************************************************************/

bool RtpVideoReceiver::SendNack(const std::vector<uint16_t>& nack_list) {
  if (!RtxEnabled() || nack_list.empty() || rtcp_stop_.load()) {
    return false;
  }

  webrtc::rtcp::Nack nack;
  nack.SetSenderSsrc(ssrc_);
  nack.SetMediaSsrc(remote_ssrc_.load());
  nack.SetPacketIds(nack_list);

  std::lock_guard<std::mutex> lock(rtcp_sender_mtx_);
  rtcp_sender_->AppendPacket(nack);
  return rtcp_sender_->Send();
}

void RtpVideoReceiver::SendPreparedNackBatch(
    std::vector<uint16_t> nack_batch) {
  if (nack_batch.empty()) {
    return;
  }

  for (size_t offset = 0; offset < nack_batch.size();
       offset += kMaxNackIdsPerRtcpPacket) {
    const size_t end =
        std::min(nack_batch.size(), offset + kMaxNackIdsPerRtcpPacket);
    std::vector<uint16_t> datagram_batch(nack_batch.begin() + offset,
                                         nack_batch.begin() + end);
    const bool send_successful = SendNack(datagram_batch);
    bool repeat = false;
    {
      std::lock_guard<std::mutex> lock(nack_mtx_);
      if (nack_) {
        nack_->OnNackBatchSent(datagram_batch, send_successful);
        ScheduleNextNackLocked();
        // Losing a feedback datagram costs another round trip. Protect
        // small gaps on long paths with one extra RTCP datagram, capped
        // at ten per second. The sender suppresses pending and recent RTX.
        const auto now = clock_->CurrentTime();
        if (send_successful && nack_batch.size() <= 4 &&
            nack_->HasRecentRtt(now) && nack_->RttMs() >= 150 &&
            now >= last_nack_copy_ + TimeDelta::Millis(100)) {
          last_nack_copy_ = now;
          repeat = true;
        }
      }
    }
    if (repeat) SendNack(datagram_batch);
    if (!send_successful && !rtcp_stop_.load()) {
      LOG_WARN("Failed sending NACK datagram containing {} packets",
               datagram_batch.size());
    }
  }
}

bool RtpVideoReceiver::SendKeyFrameRequest(
    bool enter_awaiting_state,
    std::optional<FailedKeyFrame> failed_keyframe,
    std::optional<uint32_t> soft_frame_timestamp) {
  if (enter_awaiting_state) {
    std::lock_guard<std::mutex> lock(pending_frames_mtx_);
    awaiting_keyframe_ = true;
  }

  std::lock_guard<std::mutex> lock(rtcp_sender_mtx_);
  // Apply the same guard to soft/hard timeouts and periodic retries. A
  // superseded partial delta must not replace a keyframe still arriving.
  if (IsReceivingKeyFrame()) {
    recovery_fir_suppressed_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  const int64_t now_ms = clock_->CurrentTime().ms();
  // A fixed 1.5 s retry meant a viewer could wait a full second and a half for
  // a second synchronization point when the first FIR or key frame was lost.
  // Scale the retry with the path instead. A key frame that is actually making
  // progress still suppresses the retry below (IsReceivingKeyFrame), so slow
  // TURN paths keep their single large frame without extra requests.
  const int64_t measured_rtt_ms =
      recovery_rtt_ms_.load(std::memory_order_relaxed);
  const int64_t fir_retry_interval_ms =
      measured_rtt_ms > 0 ? std::max<int64_t>(300, 3 * measured_rtt_ms) : 600;
  constexpr int64_t kFailedFirRetryIntervalMs = 500;
  // A keyframe received after the latest FIR has now been explicitly
  // abandoned. Retry it without waiting for the normal in-flight allowance.
  // Recheck under the send lock: an older failure must not bypass a newer
  // request's cooldown or a completed request. IsReceivingKeyFrame above
  // still protects any newer keyframe making forward progress.
  const bool retry_failed_keyframe =
      failed_keyframe &&
      keyframe_request_in_flight_.load(std::memory_order_relaxed) &&
      failed_keyframe->request_generation ==
          keyframe_request_generation_.load(std::memory_order_relaxed) &&
      failed_keyframe->arrival_ms >= last_keyframe_request_ms_ &&
      (!keyframe_request_timestamp_floor_ ||
       !webrtc::AheadOf(*keyframe_request_timestamp_floor_,
                       failed_keyframe->timestamp));
  if (now_ms <
          next_keyframe_request_ms_.load(std::memory_order_relaxed) &&
      !retry_failed_keyframe) {
    recovery_fir_suppressed_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  const bool request_already_pending =
      keyframe_request_pending_.load(std::memory_order_acquire);

  ++sequence_number_fir_;
  webrtc::rtcp::Fir fir;
  fir.SetSenderSsrc(ssrc_);
  fir.AddRequestTo(remote_ssrc_.load(), sequence_number_fir_);

  {
    std::lock_guard<std::mutex> pending_lock(pending_frames_mtx_);
    keyframe_request_timestamp_floor_ = last_complete_frame_ts_;
    for (const auto timestamp : {last_discarded_frame_ts_,
                                 soft_frame_timestamp}) {
      if (timestamp && (!keyframe_request_timestamp_floor_ ||
                        webrtc::AheadOf(*timestamp,
                                       *keyframe_request_timestamp_floor_))) {
        keyframe_request_timestamp_floor_ = timestamp;
      }
    }
    keyframe_request_generation_.fetch_add(1, std::memory_order_relaxed);
  }
  // Consume the old attempt even if the transport rejects this retry. A
  // duplicate failure must respect the normal send-failure backoff below.
  keyframe_request_in_flight_.store(false, std::memory_order_release);
  rtcp_sender_->AppendPacket(fir);
  if (!rtcp_sender_->Send()) {
    next_keyframe_request_ms_.store(now_ms + kFailedFirRetryIntervalMs,
                                    std::memory_order_relaxed);
    recovery_fir_failed_.fetch_add(1, std::memory_order_relaxed);
    LOG_WARN("Failed sending FIR for media SSRC {}", remote_ssrc_.load());
    return false;
  }

  if (!request_already_pending) {
    keyframe_request_started_ms_.store(now_ms, std::memory_order_relaxed);
    soft_keyframe_request_timestamp_ = soft_frame_timestamp;
    keyframe_request_pending_.store(true, std::memory_order_release);
  }
  next_keyframe_request_ms_.store(now_ms + fir_retry_interval_ms,
                                  std::memory_order_relaxed);
  last_keyframe_request_ms_ = now_ms;
  keyframe_request_in_flight_.store(true, std::memory_order_release);
  if (retry_failed_keyframe) {
    LOG_DEBUG("Retry FIR after failed keyframe: channel={} frame_age_ms={}",
              log_context_, now_ms - failed_keyframe->arrival_ms);
  }
  recovery_fir_sent_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void RtpVideoReceiver::RequestKeyFrame() {
  SendKeyFrameRequest(true);
  RequestProcess();
}

void RtpVideoReceiver::OnSenderReport(const SenderReport& sender_report) {
  if (!system_clock_ || sender_report.SenderSsrc() != remote_ssrc_.load() ||
      sender_report.NtpTimestamp() == 0) {
    return;
  }

  const uint64_t ntp_timestamp = sender_report.NtpTimestamp();
  rtp_timestamp_mapper_.UpdateSenderReport(
      sender_report.Timestamp(), system_clock_->NtpToUtcTimeUs(ntp_timestamp),
      system_clock_->CurrentTimeUs());

  std::lock_guard<std::mutex> stats_lock(receiver_stats_mtx_);
  remote_ssrc = sender_report.SenderSsrc();
  last_remote_ntp_timestamp = sender_report.CompactNtpTimestamp();
  last_remote_rtp_timestamp = sender_report.Timestamp();
  last_arrival_timestamp = clock_->CurrentTime().ms();
  last_arrival_ntp_timestamp =
      SystemClock::CompactNtp(system_clock_->CurrentNtpTime());
  packets_sent = sender_report.SenderPacketCount();
  bytes_sent = sender_report.SenderOctetCount();
  reports_count++;
}
}  // namespace minirtc
