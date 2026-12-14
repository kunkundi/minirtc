#include "encoder_input_timing.h"
#include "resolution_adapter.h"
#include "video_toolbox_encoder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <optional>
#include <string_view>
#include <thread>

using namespace minirtc;

namespace {
constexpr int kWidth = 3456;
constexpr int kHeight = 2160;
constexpr int kBudgetBps = 240'000;

void DrawDesktop(RawFrame& frame, int text_rows) {
  auto* data = frame.MutableBuffer();
  std::fill_n(data, frame.Size(), 128);
  std::fill_n(data, kWidth * kHeight, 230);
  // Repeatable text-like detail makes the recovery IDR appreciably larger
  // than a delta, without capturing a display or opening a window.
  for (int y = 0; y < text_rows; ++y) {
    for (int x = 0; x < kWidth; ++x) {
      const uint32_t glyph = (x / 12 + (y / 28) * 123u) * 2654435761u;
      const bool stroke = (glyph >> ((x / 2 + y / 3) % 31)) & 1;
      if (y % 28 < 17 && x % 12 < 8 && stroke) data[y * kWidth + x] = 40;
    }
  }
}
}  // namespace

int main(int argc, char** argv) {
  using namespace std::chrono;
  const bool sparse = argc == 2 && std::string_view(argv[1]) == "--sparse";
  if (argc != 1 && !sparse) {
    std::cerr << "usage: video_toolbox_admission_rate_test [--sparse]\n";
    return 2;
  }
  constexpr int nominal_fps = 30;
  auto clock = std::make_shared<SystemClock>();
  std::atomic<size_t> key_bytes{0};
  std::atomic<int> first_delta_ms{-1};
  VideoToolboxEncoder encoder(clock, VideoCodecType::H265);
  MediaCodecConfig config;
  config.init_width = kWidth;
  config.init_height = kHeight;
  config.max_frame_rate = nominal_fps;
  config.init_bitrate = config.average_bitrate = 8'000'000;
  if (encoder.Init(config) != 0) {
    std::cerr << "Could not initialize hardware HEVC encoder\n";
    return 1;
  }
  ResolutionAdapter adapter(MiniRtcVideoQualityHigh, nominal_fps, config.video_content_type,
                            config.video_degradation_preference, true);
  const int low_fps = adapter.FrameRateForBudget(kBudgetBps, kWidth, kHeight, nominal_fps);
  if (low_fps != 5) {
    std::cerr << "Unexpected low-bandwidth admission rate: " << low_fps << '\n';
    return 1;
  }
  EncoderInputCadence cadence;
  if (cadence.Observe(0, nominal_fps, std::nullopt) != nominal_fps ||
      cadence.Observe(1, nominal_fps, low_fps) != low_fps ||
      cadence.Observe(2, nominal_fps, std::nullopt) != nominal_fps) {
    std::cerr << "Budget changes must update the cadence hint on the first frame\n";
    return 1;
  }
  cadence.Reset();
  RawFrame frame(size_t(kWidth) * kHeight * 3 / 2, kWidth, kHeight);
  DrawDesktop(frame, sparse ? 650 : 216);
  const auto start = steady_clock::now();
  // With additional queue rejections only one of five frames reaches Encode.
  const int input_fps = sparse ? 1 : low_fps;
  const int observation_seconds = sparse ? 85 : 12;
  for (int i = -2 * nominal_fps; i < observation_seconds * input_fps; ++i) {
    const int fps = i < 0 ? nominal_fps : input_fps;
    const int tick_ms = i * 1000 / fps;
    std::this_thread::sleep_until(start + milliseconds(2000 + tick_ms));
    if (i == 0 && (encoder.SetTargetBitrate(kBudgetBps) != 0 || encoder.ForceIdr() != 0))
      return 1;
    const auto budget_fps = i < 0 ? std::nullopt : std::optional<int>{low_fps};
    if (const auto hint = cadence.Observe(2000 + tick_ms, nominal_fps, budget_fps);
        hint && encoder.SupportsInputFrameRateUpdates() && encoder.SetInputFrameRate(*hint) != 0)
      return 1;
    const int row = sparse ? 730 + 12 * tick_ms / 1000 : 500 + 18 * tick_ms / 1000;
    std::fill_n(frame.MutableBuffer() + row * kWidth + 100, 100, 40);
    frame.SetCapturedTimestamp(clock->CurrentTimeUs());
    if (encoder.Encode(frame, [&, tick_ms](const EncodedFrame& output) {
          if (tick_ms < 0) return 0;
          if (output.FrameType() == VideoFrameType::kVideoFrameKey) {
            key_bytes = output.Size();
          } else if (key_bytes > 0) {
            int unset = -1;
            first_delta_ms.compare_exchange_strong(unset, tick_ms);
          }
          return 0;
        }) != 0)
      return 1;
    if (first_delta_ms >= 0) break;
  }
  if (first_delta_ms < 0)
    std::this_thread::sleep_until(start + seconds(2 + observation_seconds));
  std::cout << "admission_fps=" << low_fps << " input_fps=" << input_fps
            << " key_bytes=" << key_bytes.load()
            << " first_delta_ms=" << first_delta_ms.load() << '\n';
  const int recovery_limit_ms = sparse ? 30'000 : observation_seconds * 1000;
  return encoder.SupportsInputFrameRateUpdates() && first_delta_ms >= 0 &&
         first_delta_ms < recovery_limit_ms ? 0 : 1;
}
