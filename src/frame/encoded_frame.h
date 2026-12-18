/*
 * @Author: DI JUNKUN
 * @Date: 2025-03-19
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ENCODED_FRAME_H_
#define _ENCODED_FRAME_H_

#include "video_frame.h"

namespace minirtc {

// One callback represents a whole temporal unit. spatial_id is the highest
// included spatial layer. In both T2 modes only T0 is used by later units.
enum class ScalabilityMode { kL1T1, kL1T2, kL2T2 };

struct VideoLayers {
  ScalabilityMode mode = ScalabilityMode::kL1T1;
  int spatial_id = 0;
  int temporal_id = 0;

  // The 1:2 AV1 spatial layer rounds up to an even NV12 dimension.
  static uint32_t HalfSize(uint32_t size) { return (size / 2 + 1) & ~1u; }
};

struct EncoderQualityStats {
  int qp = -1;
  int min_qp = 0;
  int max_qp = 0;
  bool is_average_qp = false;

  bool HasQp() const {
    return qp >= 0 && qp >= min_qp && qp <= max_qp && max_qp > min_qp;
  }

  float NormalizedQp() const {
    if (!HasQp()) {
      return -1.0f;
    }
    return static_cast<float>(qp - min_qp) /
           static_cast<float>(max_qp - min_qp);
  }
};

class EncodedFrame : public VideoFrame {
 public:
  EncodedFrame(const uint8_t *buffer, size_t size, uint32_t width,
               uint32_t height)
      : VideoFrame(buffer, size, width, height) {}
  EncodedFrame(const uint8_t *buffer, size_t size) : VideoFrame(buffer, size) {}
  EncodedFrame(size_t size, uint32_t width, uint32_t height)
      : VideoFrame(size, width, height) {}
  EncodedFrame() = default;
  ~EncodedFrame() = default;

  int64_t CapturedTimestamp() const { return captured_timestamp_us_; }

  void SetCapturedTimestamp(int64_t captured_timestamp_us) {
    captured_timestamp_us_ = captured_timestamp_us;
  }

  int64_t EncodedTimestamp() const { return encoded_timestamp_us_; }

  void SetEncodedTimestamp(int64_t encoded_timestamp_us) {
    encoded_timestamp_us_ = encoded_timestamp_us;
  }

  VideoFrameType FrameType() const { return frame_type_; }

  void SetFrameType(VideoFrameType frame_type) { frame_type_ = frame_type; }

  uint32_t EncodedWidth() const { return encoded_width_; }

  void SetEncodedWidth(uint32_t encoded_width) {
    encoded_width_ = encoded_width;
  }

  uint32_t EncodedHeight() const { return encoded_height_; }

  void SetEncodedHeight(uint32_t encoded_height) {
    encoded_height_ = encoded_height;
  }

  const EncoderQualityStats &QualityStats() const { return quality_stats_; }

  const VideoLayers &Layers() const { return layers_; }
  void SetLayers(VideoLayers layers) { layers_ = layers; }

  bool IsDiscardable() const {
    return frame_type_ == VideoFrameType::kVideoFrameDelta &&
           layers_.mode != ScalabilityMode::kL1T1 && layers_.temporal_id == 1;
  }

  void SetQp(int qp, int min_qp, int max_qp, bool is_average_qp) {
    quality_stats_.qp = qp;
    quality_stats_.min_qp = min_qp;
    quality_stats_.max_qp = max_qp;
    quality_stats_.is_average_qp = is_average_qp;
  }

 private:
  int64_t captured_timestamp_us_ = 0;
  int64_t encoded_timestamp_us_ = 0;
  VideoFrameType frame_type_ = VideoFrameType::kVideoFrameDelta;
  uint32_t encoded_width_ = 0;
  uint32_t encoded_height_ = 0;
  EncoderQualityStats quality_stats_;
  VideoLayers layers_;
};
}  // namespace minirtc

#endif
