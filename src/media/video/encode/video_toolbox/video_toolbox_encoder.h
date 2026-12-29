/*
 * @Author: DI JUNKUN
 * @Date: 2025-05-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_TOOLBOX_ENCODER_H_
#define _VIDEO_TOOLBOX_ENCODER_H_

#include <VideoToolbox/VideoToolbox.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "media_codec.h"

namespace minirtc {

class VideoToolboxEncoder : public MediaCodec {
 public:
  explicit VideoToolboxEncoder(std::shared_ptr<SystemClock> clock,
                               VideoCodecType codec = VideoCodecType::H264);
  virtual ~VideoToolboxEncoder();

#if TARGET_OS_OSX
  static bool IsHardwareHevcSupported();
  bool SupportsInputFrameRateUpdates() const override { return !Software(); }
  bool PrefersAdmissionFrameRate() const override { return !Software(); }
  int SetInputFrameRate(int frame_rate) override;
  bool TryScaleNativeFrame(RawFrame& frame, uint32_t width, uint32_t height) override;
#endif

  int Init(const MediaCodecConfig& config) override;
  std::pair<int, int> PrepareEncodeResolution(int width, int height) override;

  int Encode(const RawFrame& raw_frame,
             std::function<int(const EncodedFrame&)> on_encoded_image) override;

  int ForceIdr() override;
  bool SupportsDetailRepeat() const override { return !Software(); }

  int SetTargetBitrate(int bitrate) override;

  int SetTargetFrameRate(int frame_rate) override;

  bool SupportsDynamicEncodingSpeedPriority() const override;

  bool SupportsNativeFrameInput(
      MiniRtcNativeVideoFrameType frame_type) const override {
    if (auto sw = Software()) return sw->SupportsNativeFrameInput(frame_type);
    return frame_type == MiniRtcNativeVideoFrameCVPixelBuffer;
  }

  int SetPrioritizeEncodingSpeedOverQuality(
      bool prioritize_speed) override;

  int GetResolution(int* width, int* height) const override;

  VideoResolutionLimits GetEncoderResolutionLimits() const override {
    if (auto sw = Software()) return sw->GetEncoderResolutionLimits();
    return {};
  }

  std::string GetEncoderName() const override;

 private:
  class Impl;
  std::shared_ptr<Impl> impl_;
#if TARGET_OS_OSX
  // The encode queue switches once. Transport readers can query the active
  // encoder without waiting for VideoToolbox to finish a session.
  std::shared_ptr<MediaCodec> software_;
  std::shared_ptr<MediaCodec> Software() const {
    return std::atomic_load(&software_);
  }
#else
  std::shared_ptr<MediaCodec> Software() const { return nullptr; }
#endif
  std::shared_ptr<MediaCodec> StartSoftware(int width, int height);
};
}  // namespace minirtc

#endif
