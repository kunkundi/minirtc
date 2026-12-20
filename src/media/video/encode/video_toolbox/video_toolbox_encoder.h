/*
 * @Author: DI JUNKUN
 * @Date: 2025-05-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_TOOLBOX_ENCODER_H_
#define _VIDEO_TOOLBOX_ENCODER_H_

#include <VideoToolbox/VideoToolbox.h>

#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "media_codec.h"

namespace minirtc {

class VideoToolboxEncoder : public MediaCodec {
 public:
  explicit VideoToolboxEncoder(std::shared_ptr<SystemClock> clock,
                               VideoCodecType codec = VideoCodecType::H264);
  virtual ~VideoToolboxEncoder();

#if TARGET_OS_OSX
  static bool IsHardwareHevcSupported();
  bool SupportsInputFrameRateUpdates() const override { return true; }
  bool PrefersAdmissionFrameRate() const override { return true; }
  int SetInputFrameRate(int frame_rate) override;
  bool TryScaleNativeFrame(RawFrame& frame, uint32_t width, uint32_t height) override;
#endif

  int Init(const MediaCodecConfig& config) override;
  std::pair<int, int> PrepareEncodeResolution(int width, int height) override;

  int Encode(const RawFrame& raw_frame,
             std::function<int(const EncodedFrame&)> on_encoded_image) override;

  int ForceIdr() override;
  bool SupportsDetailRepeat() const override { return true; }

  int SetTargetBitrate(int bitrate) override;

  int SetTargetFrameRate(int frame_rate) override;

  bool SupportsDynamicEncodingSpeedPriority() const override;

  bool SupportsNativeFrameInput(
      MiniRtcNativeVideoFrameType frame_type) const override {
    return frame_type == MiniRtcNativeVideoFrameCVPixelBuffer;
  }

  int SetPrioritizeEncodingSpeedOverQuality(
      bool prioritize_speed) override;

  int GetResolution(int* width, int* height) const override;

  std::string GetEncoderName() const override;

 private:
  static void OutputCallback(void* outputCallbackRefCon,
                             void* sourceFrameRefCon, OSStatus status,
                             VTEncodeInfoFlags infoFlags,
                             CMSampleBufferRef sampleBuffer);

 private:
  std::shared_ptr<SystemClock> clock_;
  VTCompressionSessionRef encoding_session_ = nullptr;
  std::function<int(const EncodedFrame&)> on_encoded_image_cb_;

  int frame_width_ = 2880;
  int frame_height_ = 1800;
  int max_fps_ = 60;
  int target_bitrate_ = MINIRTC_AVERAGE_BITRATE;
  int key_frame_interval_ = 3000;

  bool force_idr_ = false;
  unsigned int seq_ = 0;

 private:
  class Impl;
  std::shared_ptr<Impl> impl_;
};
}  // namespace minirtc

#endif
