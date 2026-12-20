#include "io_statistics.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

#define STATISTICAL_PERIOD 1000

namespace minirtc {
namespace {

constexpr uint32_t kMaxReportedBitrate = std::numeric_limits<uint32_t>::max();
constexpr uint64_t kBitrateScale = 8 * 1000;  // Bytes/ms to bits/s.

uint32_t TakeBitrate(std::atomic<uint64_t>& counter, uint32_t interval_ms) {
  const uint64_t bytes = counter.exchange(0, std::memory_order_relaxed);
  // Check the public report limit before scaling, so even a saturated
  // interval cannot wrap the intermediate product.
  if (bytes > uint64_t{kMaxReportedBitrate} * interval_ms / kBitrateScale) {
    return kMaxReportedBitrate;
  }
  return static_cast<uint32_t>(bytes * kBitrateScale / interval_ms);
}

uint32_t TotalBitrate(uint32_t video, uint32_t audio, uint32_t data) {
  const uint64_t sum = uint64_t{video} + audio + data;
  return static_cast<uint32_t>(std::min<uint64_t>(sum, kMaxReportedBitrate));
}

}  // namespace

IOStatistics::IOStatistics(
    std::function<void(const NetTrafficStats&)> io_report_callback)
    : io_report_callback_(io_report_callback) {
  interval_ = STATISTICAL_PERIOD;
}

IOStatistics::~IOStatistics() { Stop(); }

void IOStatistics::RecordRtt(double rtt_ms) {
  if (!std::isfinite(rtt_ms) || rtt_ms < 0 || rtt_ms > 2000) return;
  std::lock_guard lock(rtt_mutex_);
  rtt_total_ms_ += rtt_ms;
  ++rtt_sample_count_;
}

std::optional<double> IOStatistics::TakeRttMs() {
  std::lock_guard lock(rtt_mutex_);
  const auto average = rtt_sample_count_ != 0
                           ? std::optional<double>(rtt_total_ms_ /
                                                   rtt_sample_count_)
                           : std::nullopt;
  rtt_total_ms_ = 0;
  rtt_sample_count_ = 0;
  return average;
}

void IOStatistics::LossTracker::Record(uint32_t ssrc, uint16_t sequence) {
  auto& stream = streams[ssrc];
  if (!stream.highest) {
    stream.highest = sequence;
    ++sample.expected;
    return;
  }
  const uint16_t advance = sequence - *stream.highest;
  if (!advance) return;
  if (advance < 0x8000) {
    sample.expected += advance;
    sample.lost += advance - 1;
    stream.highest = sequence;
    stream.missing <<= advance;
    for (size_t i = 1; i < advance && i < stream.missing.size(); ++i)
      stream.missing.set(i);
  } else {
    const uint16_t age = *stream.highest - sequence;
    if (age < stream.missing.size() && stream.missing.test(age)) {
      stream.missing.reset(age);
      --sample.lost;
    }
  }
}

IOStatistics::LossSample IOStatistics::LossTracker::Take() {
  for (auto& [_, stream] : streams) stream.missing.reset();
  const auto result = sample;
  sample = {};
  return result;
}

void IOStatistics::Process() {
  while (running_) {
    std::unique_lock<std::mutex> lock(mtx_);
    cond_var_.wait_for(lock, std::chrono::milliseconds(interval_),
                       [this] { return !running_; });

    video_inbound_bitrate_ = TakeBitrate(video_inbound_bytes_, interval_);
    video_outbound_bitrate_ = TakeBitrate(video_outbound_bytes_, interval_);
    audio_inbound_bitrate_ = TakeBitrate(audio_inbound_bytes_, interval_);
    audio_outbound_bitrate_ = TakeBitrate(audio_outbound_bytes_, interval_);
    data_inbound_bitrate_ = TakeBitrate(data_inbound_bytes_, interval_);
    data_outbound_bitrate_ = TakeBitrate(data_outbound_bytes_, interval_);
    total_inbound_bitrate_ = TotalBitrate(
        video_inbound_bitrate_, audio_inbound_bitrate_, data_inbound_bitrate_);
    total_outbound_bitrate_ = TotalBitrate(
        video_outbound_bitrate_, audio_outbound_bitrate_, data_outbound_bitrate_);

    LossSample video, audio, data;
    {
      std::lock_guard loss_lock(loss_mutex_);
      video = video_loss_.Take();
      audio = audio_loss_.Take();
      data = data_loss_.Take();
    }
    const LossSample total{video.expected + audio.expected + data.expected,
                           video.lost + audio.lost + data.lost};

    if (io_report_callback_) {
      NetTrafficStats net_traffic_stats;
      net_traffic_stats.video_inbound_stats.bitrate = video_inbound_bitrate_;
      net_traffic_stats.video_inbound_stats.rtp_packet_count =
          video_inbound_rtp_pkt_cnt_.load();
      net_traffic_stats.video_inbound_stats.loss_rate = video.Rate();

      net_traffic_stats.video_outbound_stats.bitrate = video_outbound_bitrate_;
      net_traffic_stats.video_outbound_stats.rtp_packet_count =
          video_outbound_rtp_pkt_cnt_.load();

      net_traffic_stats.audio_inbound_stats.bitrate = audio_inbound_bitrate_;
      net_traffic_stats.audio_inbound_stats.rtp_packet_count =
          audio_inbound_rtp_pkt_cnt_.load();
      net_traffic_stats.audio_inbound_stats.loss_rate = audio.Rate();

      net_traffic_stats.audio_outbound_stats.bitrate = audio_outbound_bitrate_;
      net_traffic_stats.audio_outbound_stats.rtp_packet_count =
          audio_outbound_rtp_pkt_cnt_.load();

      net_traffic_stats.data_inbound_stats.bitrate = data_inbound_bitrate_;
      net_traffic_stats.data_inbound_stats.rtp_packet_count =
          data_inbound_rtp_pkt_cnt_.load();
      net_traffic_stats.data_inbound_stats.loss_rate = data.Rate();

      net_traffic_stats.data_outbound_stats.bitrate = data_outbound_bitrate_;
      net_traffic_stats.data_outbound_stats.rtp_packet_count =
          data_outbound_rtp_pkt_cnt_.load();

      net_traffic_stats.total_inbound_stats.bitrate = total_inbound_bitrate_;
      net_traffic_stats.total_inbound_stats.loss_rate = total.Rate();
      net_traffic_stats.total_inbound_stats.rtp_packet_count =
          net_traffic_stats.video_inbound_stats.rtp_packet_count +
          net_traffic_stats.audio_inbound_stats.rtp_packet_count +
          net_traffic_stats.data_inbound_stats.rtp_packet_count;

      net_traffic_stats.total_outbound_stats.bitrate = total_outbound_bitrate_;
      net_traffic_stats.total_outbound_stats.rtp_packet_count =
          net_traffic_stats.video_outbound_stats.rtp_packet_count +
          net_traffic_stats.audio_outbound_stats.rtp_packet_count +
          net_traffic_stats.data_outbound_stats.rtp_packet_count;

      io_report_callback_(net_traffic_stats);
    }
  }
}

void IOStatistics::Start() {
  if (!running_) {
    running_ = true;
    statistics_thread_ = std::thread(&IOStatistics::Process, this);
  }
}

void IOStatistics::Stop() {
  running_ = false;
  cond_var_.notify_one();
  if (statistics_thread_.joinable()) {
    statistics_thread_.join();
  }
}

void IOStatistics::UpdateVideoInboundBytes(uint32_t bytes) {
  video_inbound_bytes_ += bytes;
}

void IOStatistics::UpdateVideoOutboundBytes(uint32_t bytes) {
  video_outbound_bytes_ += bytes;
}

void IOStatistics::UpdateVideoPacketLossCount(uint16_t seq_num, uint32_t ssrc) {
  std::lock_guard lock(loss_mutex_);
  video_loss_.Record(ssrc, seq_num);
}

void IOStatistics::UpdateAudioInboundBytes(uint32_t bytes) {
  audio_inbound_bytes_ += bytes;
}

void IOStatistics::UpdateAudioOutboundBytes(uint32_t bytes) {
  audio_outbound_bytes_ += bytes;
}

void IOStatistics::UpdateAudioPacketLossCount(uint16_t seq_num, uint32_t ssrc) {
  std::lock_guard lock(loss_mutex_);
  audio_loss_.Record(ssrc, seq_num);
}

void IOStatistics::UpdateDataInboundBytes(uint32_t bytes) {
  data_inbound_bytes_ += bytes;
}

void IOStatistics::UpdateDataOutboundBytes(uint32_t bytes) {
  data_outbound_bytes_ += bytes;
}

void IOStatistics::UpdateDataPacketLossCount(uint16_t seq_num, uint32_t ssrc) {
  std::lock_guard lock(loss_mutex_);
  data_loss_.Record(ssrc, seq_num);
}

void IOStatistics::IncrementVideoInboundRtpPacketCount() {
  ++video_inbound_rtp_pkt_cnt_;
}

void IOStatistics::IncrementVideoOutboundRtpPacketCount() {
  ++video_outbound_rtp_pkt_cnt_;
}

void IOStatistics::IncrementAudioInboundRtpPacketCount() {
  ++audio_inbound_rtp_pkt_cnt_;
}

void IOStatistics::IncrementAudioOutboundRtpPacketCount() {
  ++audio_outbound_rtp_pkt_cnt_;
}

void IOStatistics::IncrementDataInboundRtpPacketCount() {
  ++data_inbound_rtp_pkt_cnt_;
}

void IOStatistics::IncrementDataOutboundRtpPacketCount() {
  ++data_outbound_rtp_pkt_cnt_;
}
}  // namespace minirtc
