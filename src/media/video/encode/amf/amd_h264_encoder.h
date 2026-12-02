#pragma once

#include "amd_h264_session.h"
#include "h264_bitstream_parser.h"
#include "media_codec.h"

namespace minirtc {

class AmdH264Encoder final : public MediaCodec {
 public:
  explicit AmdH264Encoder(std::shared_ptr<SystemClock> clock) : clock_(std::move(clock)) {}
  int Init(const MediaCodecConfig& config) override {
    config_ = config;
    input_fps_ = config.max_frame_rate;
    return Open(config.init_width, config.init_height) ? 0 : -1;
  }
  int Encode(const RawFrame& raw, std::function<int(const EncodedFrame&)> send) override {
    if (raw.Width() > 8192 || raw.Height() > 8192) return -1;
    const int w = static_cast<int>(raw.Width());
    const int h = static_cast<int>(raw.Height());
    if ((w != width_ || h != height_) && !Open(w, h)) return -1;
    bool ok = session_.Encode(raw.Buffer(), raw.Size(), raw.CapturedTimestamp(), idr_,
                              [&](const uint8_t* data, size_t size, int64_t timestamp, bool key) {
                                EncodedFrame frame(data, size, width_, height_);
                                frame.SetEncodedWidth(width_);
                                frame.SetEncodedHeight(height_);
                                frame.SetFrameType(key ? kVideoFrameKey : kVideoFrameDelta);
                                frame.SetCapturedTimestamp(timestamp);
                                frame.SetEncodedTimestamp(clock_->CurrentTime());
                                parser_.ParseBitstream(data, size);
                                if (auto qp = parser_.GetLastSliceQp())
                                  frame.SetQp(*qp, 0, 51, false);
                                if (send) send(frame);
                              });
    if (ok) idr_ = false;
    return ok ? 0 : -1;
  }
  int ForceIdr() override {
    idr_ = true;
    return 0;
  }
  int SetTargetBitrate(int bitrate) override {
    if (!session_.SetBitrate(bitrate)) return -1;
    config_.init_bitrate = bitrate;
    return 0;
  }
  int SetTargetFrameRate(int fps) override {
    if (!session_.SetFrameRate(fps)) return -1;
    config_.max_frame_rate = input_fps_ = fps;
    return 0;
  }
  bool SupportsInputFrameRateUpdates() const override { return true; }
  int SetInputFrameRate(int fps) override {
    if (fps <= 0 || fps > config_.max_frame_rate || !session_.SetInputFrameRate(fps)) return -1;
    input_fps_ = fps;
    return 0;
  }
  int GetResolution(int* w, int* h) const override {
    if (!w || !h || !width_) return -1;
    *w = width_;
    *h = height_;
    return 0;
  }
  std::string GetEncoderName() const override { return "AMD AMF (H.264, HW)"; }

 private:
  bool Open(int w, int h) {
    if (!session_.Open(w, h, config_.max_frame_rate, config_.init_bitrate, config_.key_frame_interval) ||
        (input_fps_ != config_.max_frame_rate && !session_.SetInputFrameRate(input_fps_)))
      return false;
    width_ = w;
    height_ = h;
    idr_ = true;
    parser_.Reset();
    return true;
  }
  AmdH264Session session_;
  H264BitstreamParser parser_;
  const std::shared_ptr<SystemClock> clock_;
  MediaCodecConfig config_;
  int width_ = 0, height_ = 0;
  int input_fps_ = 0;
  bool idr_ = true;
};

}  // namespace minirtc
