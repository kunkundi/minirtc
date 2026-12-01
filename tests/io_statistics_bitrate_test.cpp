// c++ -std=c++17 -pthread -Isrc/statistics tests/io_statistics_bitrate_test.cpp src/statistics/io_statistics.cpp -o bitrate-test
#include "io_statistics.h"

#include <array>
#include <chrono>
#include <future>
#include <iostream>
#include <limits>

namespace {
using Stats = minirtc::IOStatistics;
using Rates = std::array<uint32_t, 8>;

bool CheckIntervals(void (*add_bytes)(Stats&), const Rates& expected) {
  std::array<Rates, 2> intervals{};
  std::promise<void> complete;
  auto done = complete.get_future();
  size_t count = 0;
  Stats stats([&](const Stats::NetTrafficStats& report) {
    if (count == intervals.size()) return;
    intervals[count++] = {
        report.video_inbound_stats.bitrate, report.video_outbound_stats.bitrate,
        report.audio_inbound_stats.bitrate, report.audio_outbound_stats.bitrate,
        report.data_inbound_stats.bitrate, report.data_outbound_stats.bitrate,
        report.total_inbound_stats.bitrate, report.total_outbound_stats.bitrate};
    if (count == intervals.size()) complete.set_value();
  });
  add_bytes(stats);
  stats.Start();
  const bool received = done.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
  stats.Stop();
  if (!received) {
    std::cerr << "Timed out waiting for two statistics reports\n";
    return false;
  }
  bool ok = true;
  for (size_t i = 0; i < expected.size(); ++i) {
    if (intervals[0][i] != expected[i] || intervals[1][i] != 0) {
      std::cerr << "Rate " << i << ": expected " << expected[i] << " then 0, got "
                << intervals[0][i] << " then " << intervals[1][i] << '\n';
      ok = false;
    }
  }
  return ok;
}
}  // namespace

int main() {
  const bool rates_ok = CheckIntervals([](Stats& stats) {
    stats.UpdateVideoInboundBytes(2'375'000);  // Reported 19 Mbps stream.
    stats.UpdateVideoOutboundBytes(2'500'000);
    stats.UpdateAudioInboundBytes(536'870);   // Either side of 2^32 / 8000.
    stats.UpdateAudioOutboundBytes(536'871);
    stats.UpdateDataInboundBytes(750'000);
    stats.UpdateDataOutboundBytes(1'250'000);
  }, {19'000'000, 20'000'000, 4'294'960, 4'294'968,
      6'000'000, 10'000'000, 29'294'960, 34'294'968});

  constexpr uint32_t max_rate = std::numeric_limits<uint32_t>::max();
  const bool limits_ok = CheckIntervals([](Stats& stats) {
    stats.UpdateVideoInboundBytes(300'000'000);
    stats.UpdateAudioInboundBytes(300'000'000);  // Only the total exceeds 32 bits.
    stats.UpdateVideoOutboundBytes(std::numeric_limits<uint32_t>::max());
    stats.UpdateVideoOutboundBytes(1);         // More than 32 bits of interval bytes.
    stats.UpdateAudioOutboundBytes(536'870'911);
    stats.UpdateDataOutboundBytes(536'870'912);
  }, {2'400'000'000u, max_rate, 2'400'000'000u, 4'294'967'288u, 0, max_rate,
      max_rate, max_rate});
  return rates_ok && limits_ok ? 0 : 1;
}
