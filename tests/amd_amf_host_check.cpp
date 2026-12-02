#include <wels/codec_api.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

#include "amf/amd_h264_encoder.h"
#include "video_encoder_factory.h"

namespace {
void FillFrame(minirtc::RawFrame& raw, int index) {
  const int w = raw.Width(), h = raw.Height();
  for (int y = 0; y < h; ++y) {
    auto* row = raw.MutableBuffer() + size_t(y) * w;
    for (int x = 0; x < w; ++x) row[x] = (x / 32 + y / 32 + index) % 2 ? 190 : 48;
  }
  auto* uv = raw.MutableBuffer() + size_t(w) * h;
  for (size_t i = 0; i < size_t(w) * h / 2; i += 2) {
    uv[i] = 96;
    uv[i + 1] = 160;
  }
}
// Exercise both a successful level increase and recovery on drivers that
// reject Level 6.0. Read the level the remote decoder will actually see.
int CheckLevelChanges() {
  minirtc::AmdH264Session session;
  for (const auto width : {1920, 3840}) {
    const int height = width == 1920 ? 1080 : 2160;
    const int initial = width == 1920 ? 30 : 60;
    const int initial_level = width == 1920 ? 40 : 52;
    if (!session.Open(width, height, initial, 6000000, 3000)) return 77;
    std::vector<uint8_t> frame(size_t(width) * height * 3 / 2, 128);
    auto signaled_level = [&](int64_t pts) {
      int level = 0;
      if (!session.Encode(frame.data(), frame.size(), pts, true,
                          [&](const uint8_t* data, size_t size, int64_t, bool) {
                            for (size_t j = 0; j + 6 < size; ++j) {
                              if (!data[j] && !data[j + 1] && data[j + 2] == 1 &&
                                  (data[j + 3] & 31) == 7) {
                                level = data[j + 6];
                                break;
                              }
                            }
                          }))
        return 0;
      return level;
    };
    const int before = signaled_level(1000000);
    if (before < initial_level) return 9;
    const bool raised = session.SetFrameRate(120);
    const int after = signaled_level(1100000);
    std::printf("%dx%d from %d to 120 fps: change=%s, SPS level %d -> %d\n", width, height, initial,
                raised ? "accepted" : "rejected", before, after);
    if (after < (raised ? (width == 1920 ? 51 : 60) : initial_level)) return 9;
  }
  return 0;
}
}  // namespace

// The stand-alone AMF check also works when the machine's WMF encoder is
// healthy. --factory visits the real selection path; 77 means another codec won.
int main(int argc, char** argv) {
  if (argc == 3 && std::strcmp(argv[2], "--level-changes") == 0) {
    minirtc::InitLogger(argv[1]);
    return CheckLevelChanges();
  }
  const bool failover = argc == 3 && std::strcmp(argv[2], "--factory-fallback") == 0;
  const bool factory = failover || (argc == 3 && std::strcmp(argv[2], "--factory") == 0);
  if (argc != 2 && !factory) return 2;
  minirtc::InitLogger(argv[1]);
  auto clock = std::make_shared<minirtc::SystemClock>();
  minirtc::MediaCodecConfig config;
  config.init_width = 1920;
  config.init_height = 1080;
  config.init_bitrate = 6000000;
  config.max_frame_rate = 60;
  config.video_degradation_preference = MiniRtcVideoDegradationPreference::MaintainFrameRate;
  std::unique_ptr<minirtc::MediaCodec> encoder;
  if (factory) {
    encoder = minirtc::VideoEncoderFactory::CreateInitializedVideoEncoder(
        clock, config, true, minirtc::VideoCodecType::H264);
    if (!encoder) return 3;
  } else {
    encoder = std::make_unique<minirtc::AmdH264Encoder>(clock);
    if (encoder->Init(config) != 0) return 77;
  }
  ISVCDecoder* handle = nullptr;
  if (WelsCreateDecoder(&handle) != 0 || !handle) return 4;
  std::unique_ptr<ISVCDecoder, decltype(&WelsDestroyDecoder)> decoder(handle, WelsDestroyDecoder);
  SDecodingParam params{};
  params.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
  if (decoder->Initialize(&params) != 0) return 4;

  int emitted = 0, decoded = 0, keyframes = 0, errors = 0;
  for (int i = 0; i < 180; ++i) {
    const bool full_hd = i < 100 || i >= 140;
    const int w = full_hd ? 1920 : 1280, h = full_hd ? 1080 : 720;
    minirtc::RawFrame raw(size_t(w) * h * 3 / 2, w, h);
    FillFrame(raw, i);
    // AMF uses 100 ns units. An unrepresentable timestamp exercises its real
    // failure path without resetting the GPU or disturbing other applications.
    const bool on_software = failover && i >= 120;
    raw.SetCapturedTimestamp(on_software ? std::numeric_limits<int64_t>::max() / 10 + 1 +
                                               (i - 120) * 16667LL
                                         : clock->CurrentTimeUs());
    if (encoder->PrepareEncodeResolutionForFrame(raw, w, h) != std::make_pair(w, h)) return 5;
    if (i == 60 && (encoder->SetTargetBitrate(4000000) || encoder->ForceIdr())) return 6;
    if (i == 80 && encoder->SetTargetFrameRate(60)) return 6;
    if (i == 90 && encoder->SetInputFrameRate(30)) return 6;
    if (i == 150 && encoder->SetInputFrameRate(60)) return 6;
    if (encoder->Encode(raw, [&](const minirtc::EncodedFrame& out) {
          ++emitted;
          const bool key = out.FrameType() == minirtc::kVideoFrameKey;
          keyframes += key;
          if (out.CapturedTimestamp() != raw.CapturedTimestamp() || out.EncodedWidth() != w ||
              out.EncodedHeight() != h ||
              ((i == 0 || i == 60 || i == 100 || i == 140 || (failover && i == 120)) && !key) ||
              ((i == 90 || (i == 150 && !on_software)) && key))
            ++errors;
          unsigned char* planes[3]{};
          SBufferInfo buffer{};
          if (decoder->DecodeFrameNoDelay(out.Buffer(), static_cast<int>(out.Size()), planes,
                                          &buffer) != dsErrorFree ||
              !buffer.iBufferStatus) {
            ++errors;
            return 0;
          }
          const auto& info = buffer.UsrData.sSystemBuffer;
          if (info.iWidth != w || info.iHeight != h) {
            ++errors;
            return 0;
          }
          // Check both ends of the image and both chroma planes. A cropped
          // or incorrectly pitched NV12 upload can still yield decodable H.264.
          for (const int y : {16, h - 12}) {
            if (std::abs(int(planes[0][y * info.iStride[0] + 16]) - raw.Buffer()[y * w + 16]) >
                    28 ||
                std::abs(int(planes[1][(y / 2) * info.iStride[1] + 8]) - 96) > 20 ||
                std::abs(int(planes[2][(y / 2) * info.iStride[1] + 8]) - 160) > 20)
              ++errors;
          }
          ++decoded;
          return 0;
        }) != 0)
      return 7;
    if (i == 0 && factory && encoder->GetEncoderName() != "AMD AMF (H.264, HW)") {
      std::printf("Factory selected %s; AMF path not exercised\n",
                  encoder->GetEncoderName().c_str());
      return 77;
    }
    if (emitted != i + 1 || decoded != i + 1) return 8;
    if (on_software && encoder->GetEncoderName() != "OpenH264 (H.264)") return 8;
    if (i == 59) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  decoder->Uninitialize();
  std::printf("%s: emitted=%d decoded=%d keys=%d errors=%d\n", encoder->GetEncoderName().c_str(),
              emitted, decoded, keyframes, errors);
  const char* expected = failover ? "OpenH264 (H.264)" : "AMD AMF (H.264, HW)";
  return errors == 0 && keyframes >= 3 && encoder->GetEncoderName() == expected ? 0 : 8;
}
