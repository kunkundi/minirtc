/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-30
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include <kvazaar.h>

#include <algorithm>
#include <atomic>
#include <cstring>

#include "libyuv.h"
#include "video_encoder_factory.h"
#include "video_frame_rate.h"

namespace minirtc {
namespace {

// Kvazaar reads complete 8x8 coding units. Replicate the last visible
// column/row in the padding and let the SPS signal the original dimensions.
void ExtendPlane(uint8_t* data, int stride, int width, int height, int rows) {
  if (width < stride) {
    for (int i = 0; i < height; ++i) {
      auto* row = data + i * stride;
      std::fill(row + width, row + stride, row[width - 1]);
    }
  }
  for (int i = height; i < rows; ++i)
    std::memcpy(data + i * stride, data + (height - 1) * stride, stride);
}

bool CopyPicture(const RawFrame& input, kvz_picture& pic) {
  const int w = input.Width(), h = input.Height();
  MiniRtcCpuNv12Frame planes;
  if (!input.GetCpuNv12(planes)) return false;
  const int stride = pic.stride;
  if (libyuv::NV12ToI420(planes.y_plane, planes.y_stride, planes.uv_plane,
                         planes.uv_stride, pic.y, stride, pic.u, stride / 2,
                         pic.v, stride / 2, w, h))
    return false;
  ExtendPlane(pic.y, stride, w, h, pic.height);
  ExtendPlane(pic.u, stride / 2, w / 2, h / 2, pic.height / 2);
  ExtendPlane(pic.v, stride / 2, w / 2, h / 2, pic.height / 2);
  pic.pts = input.CapturedTimestamp();
  return true;
}

class KvazaarEncoder final : public MediaCodec {
 public:
  explicit KvazaarEncoder(std::shared_ptr<SystemClock> clock)
      : clock_(std::move(clock)) {}
  ~KvazaarEncoder() override {
    if (encoder_) api_->encoder_close(encoder_);
  }

  int Init(const MediaCodecConfig& config) override {
    max_bitrate_ = config.max_bitrate;
    interval_ = std::clamp(config.key_frame_interval, 1, 32767);
    const auto [w, h] =
        PrepareEncodeResolution(config.init_width, config.init_height);
    if (!api_ || !w || SetTargetBitrate(config.init_bitrate) ||
        SetTargetFrameRate(config.max_frame_rate))
      return -1;
    return Open(w, h, bitrate_, fps_) ? 0 : -1;
  }

  std::string GetEncoderName() const override { return "Kvazaar (H.265)"; }
  VideoResolutionLimits GetEncoderResolutionLimits() const override {
    return {8192, 8192};
  }
  int GetResolution(int* width, int* height) const override {
    const uint64_t size = resolution_.load();
    if (width) *width = static_cast<int>(size >> 32);
    if (height) *height = static_cast<int>(size & 0xffffffffU);
    return size ? 0 : -1;
  }
  bool SupportsNativeFrameInput(
      MiniRtcNativeVideoFrameType type) const override {
    return type == MiniRtcNativeVideoFrameCpuNv12;
  }
  int ForceIdr() override {
    force_ = true;
    return 0;
  }
  int SetTargetBitrate(int bitrate) override {
    if (bitrate <= 0 || max_bitrate_ <= 0) return -1;
    bitrate_ = ClampEncoderTargetBitrate(bitrate, max_bitrate_);
    return 0;
  }
  int SetTargetFrameRate(int fps) override {
    if (fps < 1 || fps > kMaxVideoFrameRate) return -1;
    fps_ = fps;
    return 0;
  }

  int Encode(const RawFrame& input,
             std::function<int(const EncodedFrame&)> callback) override {
    if (input.IsDetailRepeat()) return 0;
    const int w = input.Width(), h = input.Height();
    if (!api_ || !interval_ || !w || !h ||
        PrepareEncodeResolution(w, h) != std::make_pair(w, h))
      return -1;
    const int bitrate = bitrate_, fps = fps_;
    const bool refresh = force_.exchange(false);
    // Kvazaar 2.3 has no live rate or force-IDR API. Coalesce small budget
    // changes and reopen at refresh points instead of forcing an IDR per tick.
    const auto elapsed = clock_->CurrentTimeMs() - last_open_ms_;
    const bool rate_change =
        (elapsed >= 1000 && bitrate <= applied_bitrate_ / 2) ||
        (elapsed >= 2000 &&
         (fps != applied_fps_ ||
          std::abs(bitrate - applied_bitrate_) >= applied_bitrate_ / 5));
    if (!encoder_ || resolution_.load() != PackSize(w, h) ||
        (!first_ && (refresh || rate_change))) {
      if (!Open(w, h, bitrate, fps)) return -1;
    }
    std::unique_ptr<kvz_picture, decltype(api_->picture_free)> picture(
        api_->picture_alloc((w + 7) & ~7, (h + 7) & ~7), api_->picture_free);
    if (!picture || !CopyPicture(input, *picture)) {
      if (refresh) force_ = true;
      return -1;
    }
    kvz_frame_info info{};
    kvz_data_chunk* head = nullptr;
    uint32_t length = 0;
    const int ok = api_->encoder_encode(encoder_, picture.get(), &head, &length,
                                        nullptr, nullptr, &info);
    std::unique_ptr<kvz_data_chunk, decltype(api_->chunk_free)> chunks(
        head, api_->chunk_free);
    const bool key = info.nal_unit_type == KVZ_NAL_IDR_W_RADL ||
                     info.nal_unit_type == KVZ_NAL_IDR_N_LP;
    if (!ok || !head || !length || (first_ && !key)) {
      LOG_ERROR("Kvazaar failed to encode {}x{}", w, h);
      force_ = true;
      first_ = false;
      return -1;
    }
    first_ = false;
    EncodedFrame frame(length, w, h);
    auto* out = frame.MutableBuffer();
    size_t pos = 0;
    for (auto* chunk = head; chunk; chunk = chunk->next) {
      if (chunk->len > sizeof(chunk->data) || chunk->len > length - pos)
        return -1;
      std::memcpy(out + pos, chunk->data, chunk->len);
      pos += chunk->len;
    }
    if (pos != length) return -1;
    frame.SetFrameType(key ? kVideoFrameKey : kVideoFrameDelta);
    frame.SetEncodedWidth(w);
    frame.SetEncodedHeight(h);
    frame.SetCapturedTimestamp(input.CapturedTimestamp());
    frame.SetEncodedTimestamp(clock_->CurrentTime());
    frame.SetQp(info.qp, 0, 51, false);
    if (callback) callback(frame);
    return 0;
  }

 private:
  static uint64_t PackSize(int width, int height) {
    return (static_cast<uint64_t>(width) << 32) | static_cast<uint32_t>(height);
  }

  bool Open(int w, int h, int bitrate, int fps) {
    std::unique_ptr<kvz_config, decltype(api_->config_destroy)> config(
        api_->config_alloc(), api_->config_destroy);
    if (!config || !api_->config_init(config.get())) return false;
    config->enable_logging_output = 0;
    if (!api_->config_parse(config.get(), "preset", "ultrafast") ||
        !api_->config_parse(config.get(), "gop", "0"))
      return false;
    config->width = w;
    config->height = h;
    config->level = 51;
    config->framerate = config->framerate_num = fps;
    config->framerate_denom = 1;
    config->target_bitrate = bitrate;
    config->rc_algorithm = KVZ_LAMBDA;
    config->intra_period = interval_;
    config->vps_period = 1;
    config->add_encoder_info = 0;
    config->hash = KVZ_HASH_NONE;
    // One input, one access unit. The native VA decoder handles I/P slices
    // without tiles or wavefront entry points.
    config->bipred = 0;
    config->owf = 0;
    config->wpp = 0;
    config->threads = 0;
    if (encoder_) api_->encoder_close(encoder_);
    encoder_ = api_->encoder_open(config.get());
    if (!encoder_) {
      resolution_.store(0);
      LOG_ERROR("Kvazaar initialization failed for {}x{} at {} fps, {} bps", w,
                h, fps, bitrate);
      return false;
    }
    resolution_.store(PackSize(w, h));
    applied_bitrate_ = bitrate;
    applied_fps_ = fps;
    last_open_ms_ = clock_->CurrentTimeMs();
    first_ = true;
    return true;
  }

  std::shared_ptr<SystemClock> clock_;
  const kvz_api* api_ = kvz_api_get(8);
  kvz_encoder* encoder_ = nullptr;
  std::atomic<uint64_t> resolution_{0};
  int max_bitrate_ = 0, interval_ = 0;
  int applied_bitrate_ = 0, applied_fps_ = 0;
  int64_t last_open_ms_ = 0;
  bool first_ = true;
  std::atomic<bool> force_{false};
  std::atomic<int> bitrate_{0}, fps_{0};
};

}  // namespace

std::unique_ptr<MediaCodec> VideoEncoderFactory::CreateKvazaarEncoder(
    std::shared_ptr<SystemClock> clock) {
  return std::make_unique<KvazaarEncoder>(std::move(clock));
}

}  // namespace minirtc
