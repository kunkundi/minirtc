/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WMF_VIDEO_ENCODER_H_
#define _WMF_VIDEO_ENCODER_H_

#include "media_codec.h"

struct ID3D11Device;

namespace minirtc {

// Prefers hardware MFTs. CPU H.264 and AV1 try AMF before software encoding.
// Accepts packed NV12 or capture-device DXGI
// surfaces when bound to an adapter. Outputs Annex B H.264/HEVC or low-overhead AV1 OBUs.
class WmfVideoEncoder final : public MediaCodec {
 public:
  WmfVideoEncoder(std::shared_ptr<SystemClock> clock, VideoCodecType codec,
                  ID3D11Device* capture_device = nullptr);
  ~WmfVideoEncoder() override;
  static bool IsSupported(VideoCodecType codec);
  int Init(const MediaCodecConfig& config) override;
  VideoResolutionLimits GetEncoderResolutionLimits() const override;
  std::pair<int, int> PrepareEncodeResolution(int width, int height) override;
  int Encode(const RawFrame& frame,
             std::function<int(const EncodedFrame&)> callback) override;
  int ForceIdr() override;
  bool SupportsDetailRepeat() const override { return true; }
  int SetTargetBitrate(int bitrate) override;
  int SetTargetFrameRate(int frame_rate) override;
  void UpdateCaptureFrameRateLimit(int frame_rate);
  bool SupportsInputFrameRateUpdates() const override;
  bool SupportsNativeFrameInput(MiniRtcNativeVideoFrameType type) const override;
  int SetInputFrameRate(int frame_rate) override;
  int GetResolution(int* width, int* height) const override;
  std::string GetEncoderName() const override;
  bool HasPersistentHevcTimeout() const override;
  bool WorkerStalled() const override;

 private:
  int Init(const MediaCodecConfig& config, bool allow_cpu_amf);
  class Impl;
  std::unique_ptr<Impl> impl_;
  EncoderResolutionSelector resolution_selector_;
};
}  // namespace minirtc
#endif
