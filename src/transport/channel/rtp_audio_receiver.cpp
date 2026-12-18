#include "rtp_audio_receiver.h"

#include <algorithm>
#include <cmath>

#include "common.h"
#include "opus_red.h"

namespace minirtc {

RtpAudioReceiver::RtpAudioReceiver() {}

RtpAudioReceiver::RtpAudioReceiver(
    uint32_t remote_ssrc, std::shared_ptr<SystemClock> clock,
    std::shared_ptr<IOStatistics> io_statistics, bool red_enabled)
    : io_statistics_(io_statistics),
      clock_(clock),
      ssrc_(red_enabled ? GenerateUniqueSsrc() : 0),
      remote_ssrc_(remote_ssrc),
      red_enabled_(red_enabled) {}

RtpAudioReceiver::~RtpAudioReceiver() {
  if (ssrc_) SSRCManager::Instance().DeleteSsrc(ssrc_);
}

void RtpAudioReceiver::InsertRtpPacket(RtpPacket& rtp_packet) {
  const bool red = rtp_packet.PayloadType() == opus_red::kPayloadType;
  const auto* data = rtp_packet.Payload();
  size_t size = rtp_packet.PayloadSize();
  const auto previous = red ? opus_red::Parse(data, size)
                            : opus_red::RedundantBlock{};
  if (red && (!red_enabled_ || !previous.bytes)) return;
  const uint16_t sequence = rtp_packet.SequenceNumber();
  const uint32_t timestamp = rtp_packet.Timestamp();
  if (clock_) {
    if (red_enabled_)
      UpdateReceiverReport(sequence, timestamp, clock_->CurrentTimeUs());
    last_mapped_capture_time_us_.store(rtp_timestamp_mapper_.ToLocalTimeUs(
        rtp_packet.Timestamp(), clock_->CurrentTimeUs()));
  }

  last_recv_bytes_ = (uint32_t)rtp_packet.Size();
  total_rtp_payload_recv_ += (uint32_t)rtp_packet.PayloadSize();
  total_rtp_packets_recv_++;

  if (io_statistics_) {
    io_statistics_->UpdateAudioInboundBytes(last_recv_bytes_);
    io_statistics_->IncrementAudioInboundRtpPacketCount();
    io_statistics_->UpdateAudioPacketLossCount(rtp_packet.SequenceNumber(), rtp_packet.Ssrc());
  }

  if (!on_receive_data_) return;
  // Count only the actual RTP packet above. The per-stream jitter buffer
  // suppresses redundant copies and presents both blocks in media order.
  if (red) {
    data += opus_red::kHeaderBytes;
    on_receive_data_(reinterpret_cast<const char*>(data), previous.bytes,
                     uint16_t(sequence - previous.distance),
                     timestamp - previous.distance * opus_red::kFrameTicks,
                     previous.distance);
    data += previous.bytes;
    size -= opus_red::kHeaderBytes + previous.bytes;
  }
  on_receive_data_(reinterpret_cast<const char*>(data), size, sequence, timestamp, 0);
}

void RtpAudioReceiver::OnSenderReport(const SenderReport& sender_report) {
  if (!clock_ || sender_report.SenderSsrc() != remote_ssrc_ ||
      sender_report.NtpTimestamp() == 0) {
    return;
  }

  rtp_timestamp_mapper_.UpdateFromSenderReport(
      sender_report.Timestamp(),
      clock_->NtpToMonotonicTimeUs(sender_report.NtpTimestamp()));
  std::lock_guard lock(report_mutex_);
  last_sr_ = sender_report.CompactNtpTimestamp();
  last_sender_report_arrival_ntp_ =
      SystemClock::CompactNtp(clock_->CurrentNtpTime());
}

void RtpAudioReceiver::SetSendDataFunc(
    std::function<int(const char*, size_t)> data_send_func) {
  data_send_func_ = data_send_func;
}

void RtpAudioReceiver::UpdateReceiverReport(uint16_t sequence, uint32_t timestamp,
                                            int64_t now_us) {
  if (!data_send_func_) return;
  std::unique_lock lock(report_mutex_);
  if (!received_mask_ || now_us < last_arrival_us_ ||
      now_us - last_arrival_us_ > 2'000'000) {
    // Packets preceding this baseline cannot fill holes in this epoch.
    received_mask_ = ~uint64_t{0};
    highest_ = reported_highest_ = sequence;
    lost_ = reported_lost_ = 0;
    last_arrival_us_ = last_report_us_ = now_us;
    last_timestamp_ = timestamp;
    jitter_ = 0;
    return;
  }

  // Track unique primary packets in an extended sequence space. A late
  // original corrects the loss count once, even across a report boundary.
  const uint16_t advance = uint16_t(sequence - highest_);
  if (!advance) return;
  if (advance < 0x8000) {
    received_mask_ = advance < 64 ? (received_mask_ << advance) | 1 : 1;
    highest_ += advance;
    lost_ += advance - 1;
  } else {
    const uint16_t age = uint16_t(highest_ - sequence);
    if (age >= 64 || (received_mask_ & (uint64_t{1} << age))) return;
    received_mask_ |= uint64_t{1} << age;
    if (lost_ > 0) --lost_;
  }
  const auto transit = (now_us - last_arrival_us_) * 48 / 1000 -
                       int32_t(timestamp - last_timestamp_);
  jitter_ += (std::abs(transit) - jitter_) / 16;
  last_timestamp_ = timestamp;
  last_arrival_us_ = now_us;
  const int64_t expected = highest_ - reported_highest_;
  const int64_t elapsed_us = now_us - last_report_us_;
  if (elapsed_us < 400'000 || expected < 40) return;

  // Three settled losses can justify protection before the usual one-second
  // report. Ignore holes in the newest 100 ms for this timing decision.
  // The report itself always counts all original RTP packets in the interval.
  const int64_t interval_lost = lost_ - reported_lost_;
  const auto fraction = static_cast<uint8_t>(
      std::clamp<int64_t>(interval_lost * 256 / expected, 0, 255));
  constexpr uint64_t kRecent = (uint64_t{1} << 11) - 1;
  auto holes = ~received_mask_ & kRecent;
  const bool early = elapsed_us < 900'000;
  if (early || (holes && elapsed_us < 1'250'000 &&
                (elapsed_us < 1'100'000 || fraction >= opus_red::kLossThreshold))) {
    int64_t confirmed = interval_lost;
    for (; holes; holes &= holes - 1) --confirmed;
    if (confirmed < (early ? 3 : 2)) return;
  }

  const auto now = SystemClock::CompactNtp(clock_->CurrentNtpTime());
  RtcpReportBlock block;
  block.SetMediaSsrc(remote_ssrc_);
  block.SetExtHighestSeqNum(uint32_t(highest_));
  block.SetCumulativeLost(int32_t(std::min<int64_t>(lost_, 0x7fffff)));
  block.SetFractionLost(fraction);
  if (fraction >= opus_red::kLossThreshold)
    block.SetProfileExtension(opus_red::DistanceHint(received_mask_));
  block.SetJitter(uint32_t(jitter_));
  block.SetLastSr(last_sr_);
  block.SetDelayLastSr(last_sr_ ? now - last_sender_report_arrival_ntp_ : 0);
  last_report_us_ = now_us;
  reported_highest_ = highest_;
  reported_lost_ = lost_;
  lock.unlock();

  ReceiverReport rr;
  rr.SetSenderSsrc(ssrc_);
  rr.SetReportBlock(block);
  if (rr.Build())
    data_send_func_(reinterpret_cast<const char*>(rr.Buffer()), rr.Size());
}
}  // namespace minirtc
