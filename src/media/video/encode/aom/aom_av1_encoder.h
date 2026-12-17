/*
 * @Author: DI JUNKUN
 * @Date: 2024-03-01
 * Copyright (c) 2024 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AOM_AV1_ENCODER_H_
#define _AOM_AV1_ENCODER_H_

#include <atomic>
#include <functional>
#include <vector>

#include "aom/aom_codec.h"
#include "aom/aom_encoder.h"
#include "aom/aomcx.h"
#include "media_codec.h"

namespace minirtc {

class AomAv1Encoder : public MediaCodec {
 public:
  AomAv1Encoder(std::shared_ptr<SystemClock> clock);
  virtual ~AomAv1Encoder();

 public:
  int Init(const MediaCodecConfig& config) override;
  VideoResolutionLimits GetEncoderResolutionLimits() const override {
    // libaom accepts 16-bit frame dimensions minus one.
    return {65536, 65536};
  }

  int Encode(const RawFrame& raw_frame,
             std::function<int(const EncodedFrame& encoded_frame)>
                 on_encoded_image) override;

  int ForceIdr() override;

  int SetTargetBitrate(int bitrate) override;

  void SetSpatialLayerLimit(int spatial_id) override {
    allow_upper_layer_ = spatial_id > 0;
  }
  bool SupportsInputFrameRateUpdates() const override { return true; }
  bool PrefersAdmissionFrameRate() const override { return true; }
  int SetInputFrameRate(int frame_rate) override;

  int GetResolution(int* width, int* height) const override {
    if (seq_ == 0) {
      return -1;
    }

    *width = frame_width_;
    *height = frame_height_;
    return 0;
  }

  std::string GetEncoderName() const override {
    switch (mode_.load()) {
      case ScalabilityMode::kL2T2: return "libaom (AV1 L2T2)";
      case ScalabilityMode::kL1T2: return "libaom (AV1 L1T2)";
      default: return "LibAOM (AV1)";
    }
  }

 private:
  template <typename P>
  bool SetEncoderControlParameters(int param_id, P param_value);
  bool EnableUpperLayer(int kbps) const;
  bool ConfigureLayers(int kbps, bool upper);
  bool EncodeLayer(int sid, int tid, bool key, uint32_t duration);

  int ResetEncodeResolution(unsigned int width, unsigned int height);

  int Release();

 private:
  std::shared_ptr<SystemClock> clock_ = nullptr;
  uint32_t frame_width_ = 1280;
  uint32_t frame_height_ = 720;
  int key_frame_interval_ = 3000;
  int target_bitrate_ = MINIRTC_AVERAGE_BITRATE / 1000;
  int max_bitrate_ = kDefaultMaxEncoderBitrateBps;
  int input_fps_ = 30;
  std::atomic<ScalabilityMode> mode_{ScalabilityMode::kL1T1};
  bool allow_upper_layer_ = true;
  bool upper_active_ = false;
  bool upper_reference_ = false;
  int next_temporal_id_ = 0;
  bool key_output_ = false;
  std::vector<uint8_t> temporal_unit_;

  FILE* file_av1_ = nullptr;
  FILE* file_nv12_ = nullptr;
  std::string av1_file_name_;
  std::string nv12_file_name_;
  unsigned int seq_ = 0;

  // aom av1 encoder
  aom_image_t* frame_for_encode_ = nullptr;
  aom_codec_ctx_t aom_av1_encoder_ctx_;
  aom_codec_enc_cfg_t aom_av1_encoder_config_;
  bool disable_frame_dropping_ = true;
  MediaCodecConfig config_;
  bool inited_ = false;
  int64_t timestamp_ = 0;
  std::atomic<bool> force_i_frame_{false};
};
}  // namespace minirtc

#endif
