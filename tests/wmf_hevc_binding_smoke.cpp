// Run on a Windows machine with a hardware HEVC encoder. The synthetic
// source exercises startup and format changes, including on dual AMD GPUs.
#include "wmf_video_encoder.h"

#include <algorithm>
#include <iostream>
#include <vector>

#include "wmf/wmf_utils.h"

namespace {
using namespace minirtc;

bool EncodeFrames(WmfVideoEncoder& encoder, int width, int height, int count) {
  const size_t luma_size = size_t(width) * height;
  std::vector<uint8_t> nv12(luma_size + luma_size / 2, 128);
  for (int i = 0; i < count; ++i) {
    const bool key_requested = i == 0 || i == count / 2;
    if (key_requested && encoder.ForceIdr() != 0) return false;
    for (int y = 0; y < height; ++y) {
      const auto luma = static_cast<uint8_t>(32 + (y / 16 + i) % 12 * 16);
      std::fill_n(nv12.data() + size_t(y) * width, width, luma);
    }
    RawFrame raw(nv12.data(), nv12.size(), width, height);
    raw.SetCapturedTimestamp(1 + i * 16667);
    int outputs = 0;
    bool valid = false;
    const int status = encoder.Encode(raw, [&](const EncodedFrame& frame) {
      ++outputs;
      bool picture = false;
      bool key = false;
      unsigned headers = 0;
      for (const auto& nalu : wmf::AnnexBNalus(frame.Buffer(), frame.Size(), true)) {
        picture |= nalu.type <= 31;
        key |= nalu.IsKeySlice(true);
        if (nalu.type >= 32 && nalu.type <= 34) headers |= 1u << (nalu.type - 32);
      }
      valid = picture && frame.EncodedWidth() == raw.Width() &&
              frame.EncodedHeight() == raw.Height() &&
              frame.CapturedTimestamp() == raw.CapturedTimestamp() &&
              (!key_requested || key) && (!key || headers == 7);
      return 0;
    });
    if (status != 0 || outputs != 1 || !valid) {
      std::cerr << "Failed frame " << i << " (" << width << "x" << height
                << "): status=" << status << ", outputs=" << outputs << '\n';
      return false;
    }
    if (i == count / 2 && encoder.SetTargetBitrate(1709088) != 0) return false;
  }
  return true;
}
}  // namespace

int main() {
  if (!WmfVideoEncoder::IsSupported(VideoCodecType::H265)) return 1;
  WmfVideoEncoder encoder(std::make_shared<SystemClock>(), VideoCodecType::H265);
  MediaCodecConfig config;
  config.init_width = 3840;
  config.init_height = 2160;
  config.init_bitrate = 854544;
  config.max_frame_rate = 60;
  config.key_frame_interval = 8;
  if (encoder.Init(config) != 0 || !EncodeFrames(encoder, 3840, 2160, 24) ||
      encoder.SetTargetFrameRate(30) != 0 || encoder.SetInputFrameRate(24) != 0 ||
      encoder.PrepareEncodeResolution(1920, 1080) != std::make_pair(1920, 1080) ||
      !EncodeFrames(encoder, 1920, 1080, 12) || encoder.HasPersistentHevcTimeout())
    return 1;
  std::cout << "WMF HEVC passed: 24 4K and 12 1080p frames, "
               "timestamps, IDR headers, bitrate and frame-rate updates\n";
}
