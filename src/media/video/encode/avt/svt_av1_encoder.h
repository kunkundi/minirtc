/*
 * @Author: DI JUNKUN
 * @Date: 2025-06-06
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SVT_AV1_ENCODER_H_
#define _SVT_AV1_ENCODER_H_

#include <functional>
#include <memory>

#include "svt-av1/EbSvtAv1.h"
#include "svt-av1/EbSvtAv1Enc.h"
#include "svt-av1/EbSvtAv1Metadata.h"
#include "video_encoder.h"

namespace minirtc {

class SvtAv1Encoder : public MediaCodec {
 public:
  SvtAv1Encoder(std::shared_ptr<SystemClock> clock);
  ~SvtAv1Encoder();

  int Init(const MediaCodecConfig& config) override;
  static VideoResolutionLimits ResolutionLimits() {
    // Keep dimensions within AV1 Level 5.2 limits even at higher frame rates.
    return {8192, 4352};
  }
  VideoResolutionLimits GetEncoderResolutionLimits() const override { return ResolutionLimits(); }
  int Encode(const RawFrame& raw_frame,
             std::function<int(const EncodedFrame& encoded_frame)>
                 on_encoded_image) override;
  int ForceIdr() override;
  bool SupportsDetailRepeat() const override { return true; }
  int SetTargetBitrate(int bitrate) override;
  int GetResolution(int* width, int* height) const override;
  std::string GetEncoderName() const override;

  int ResetEncodeResolution(unsigned int width, unsigned int height);

 private:
  int Reconfigure(uint32_t frame_width, uint32_t frame_height);
  bool NeedsRateKeyFrame(int64_t now_ms) const;
  void Release();

 private:
  std::shared_ptr<SystemClock> clock_ = nullptr;
  EbComponentType* svt_av1_encoder_ = nullptr;
  uint32_t frame_width_ = 1280;
  uint32_t frame_height_ = 720;
  int key_frame_interval_ = 3000;
  int target_bitrate_ = MINIRTC_AVERAGE_BITRATE;
  int applied_bitrate_ = 0;
  int64_t last_key_frame_ms_ = 0;
  int64_t raise_since_ms_ = -1;
  int max_bitrate_ = kDefaultMaxEncoderBitrateBps;
  int max_payload_size_ = 1150;
  int max_fps_ = 60;
  int max_qp_ = 60;
  Av1EncoderLevel level_;
  MiniRtcVideoContentType video_content_type_ = MiniRtcVideoContentTypeScreenContent;
  MiniRtcVideoDegradationPreference video_degradation_preference_ =
      MiniRtcVideoDegradationPreferenceMaintainFrameRate;
  bool force_idr_ = false;
  unsigned int seq_ = 0;

  FILE* file_av1_ = nullptr;
  FILE* file_nv12_ = nullptr;
  std::string av1_file_name_;
  std::string nv12_file_name_;
  std::unique_ptr<uint8_t[]> chroma_planes_;
  size_t chroma_planes_capacity_ = 0;
};
}  // namespace minirtc

#endif
