/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-22
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_ENCODER_FACTORY_H_
#define _VIDEO_ENCODER_FACTORY_H_

#include <memory>

#include "media_codec.h"

#ifdef _WIN32
struct ID3D11Device;
#endif

namespace minirtc {

class VideoEncoderFactory {
 public:
  VideoEncoderFactory();
  ~VideoEncoderFactory();

  // Select an uninitialized backend. Sessions should use the initialized
  // factory below so a failed Init() advances to the next backend.
  static std::unique_ptr<MediaCodec> CreateVideoEncoder(
      std::shared_ptr<SystemClock> clock, bool hardware_acceleration,
      VideoCodecType codec_type);

  static std::unique_ptr<MediaCodec> CreateInitializedVideoEncoder(
      std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config,
      bool hardware_acceleration, VideoCodecType codec_type);

#ifdef _WIN32
  static std::unique_ptr<MediaCodec> CreateWindowsDefaultEncoder(
      std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config,
      VideoCodecType codec_type);
  // Continue with the negotiated codec when neither NVENC input path is usable.
  static std::unique_ptr<MediaCodec> CreateWindowsFallbackEncoder(
      std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config,
      VideoCodecType codec_type);
  // Returns the capture-adapter encoder and whether it selected AMF.
  static std::pair<std::shared_ptr<MediaCodec>, bool> CreateWindowsCaptureAdapterEncoder(
      const std::shared_ptr<SystemClock>& clock, const MediaCodecConfig& config,
      VideoCodecType codec_type, ID3D11Device* device, bool try_amf);
#endif

#ifdef MINIRTC_USE_VAAPI
  // Preserve the negotiated format after VA-API startup or runtime failures.
  static std::unique_ptr<MediaCodec> CreateLinuxFallbackEncoder(
      std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config,
      VideoCodecType codec_type);
#endif

  static bool CheckIsHardwareAccelerationSupported(VideoCodecType codec_type);

 private:
#ifdef MINIRTC_USE_KVAZAAR
  static std::unique_ptr<MediaCodec> CreateKvazaarEncoder(
      std::shared_ptr<SystemClock> clock);
#endif
#ifdef _WIN32
  static std::unique_ptr<MediaCodec> CreateWindowsCaptureEncoder(
      std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config, VideoCodecType codec_type);
#endif
  static std::unique_ptr<MediaCodec> TryInitEncoder(
      std::unique_ptr<MediaCodec> encoder, const MediaCodecConfig& config);
};
}  // namespace minirtc

#endif
