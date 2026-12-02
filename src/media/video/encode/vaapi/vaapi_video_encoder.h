#pragma once

#include <atomic>
#include <chrono>

#include "media_codec.h"

namespace minirtc {

class VaapiVideoEncoder final : public MediaCodec {
 public:
  VaapiVideoEncoder(std::shared_ptr<SystemClock> clock, VideoCodecType codec);
  ~VaapiVideoEncoder() override;

  static bool IsSupported(VideoCodecType codec);

  int Init(const MediaCodecConfig& config) override;
  int Encode(const RawFrame& frame,
             std::function<int(const EncodedFrame&)> callback) override;
  int ForceIdr() override;
  int SetTargetBitrate(int bitrate) override;
  int GetResolution(int* width, int* height) const override;
  std::string GetEncoderName() const override;

 private:
  struct Context;
  int EncodeHardware(const RawFrame& frame,
                     const std::function<int(const EncodedFrame&)>& callback);
  int FallBackToSoftware(int width, int height);

  std::shared_ptr<SystemClock> clock_;
  const VideoCodecType codec_;
  MediaCodecConfig config_;
  std::unique_ptr<Context> hardware_;
  std::unique_ptr<MediaCodec> software_;
  std::atomic<bool> using_software_{false};
  int width_ = 0;
  int height_ = 0;
  int active_bitrate_ = 0;
  bool force_keyframe_ = true;
  std::chrono::steady_clock::time_point last_reconfigure_;
};

}  // namespace minirtc
