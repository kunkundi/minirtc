/*
 * @Author: DI JUNKUN
 * @Date: 2025-03-06
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _RESOLUTION_ADAPTER_H_
#define _RESOLUTION_ADAPTER_H_

#include <cstdint>
#include <utility>
#include <vector>

#include "minirtc_types.h"
#include "raw_frame.h"
#include "resolution_bitrate_limits.h"

namespace minirtc {

class ResolutionAdapter {
 public:
  ResolutionAdapter(MiniRtcVideoQuality video_quality, int video_frame_rate,
                    MiniRtcVideoContentType video_content_type =
                        MiniRtcVideoContentTypeScreenContent,
                    MiniRtcVideoDegradationPreference video_degradation_preference =
                        MiniRtcVideoDegradationPreferenceMaintainResolution,
                    bool hevc = false);
  ~ResolutionAdapter();

 public:
  int GetResolution(int target_bitrate, int current_width, int current_height,
                    int* target_width, int* target_height);

  // Prefer 720p for the first desktop frame, respecting source and quality
  // limits. Other aspect ratios use the same pixel budget without upscaling.
  int GetStartupResolution(int source_width, int source_height,
                           int* target_width, int* target_height) const;

  static std::pair<int, int> MinimumResolution(int source_width, int source_height);

  int ResolutionDowngrade(const MiniRtcVideoFrame* video_frame, int target_width,
                          int target_height, MiniRtcVideoFrame* scaled_frame);

  int ResolutionDowngrade(const RawFrame& video_frame, int target_width,
                          int target_height, RawFrame& scaled_frame);

  std::pair<int, int> GetNextLowerResolution(int current_w, int current_h,
                                             int source_w, int source_h);
  std::pair<int, int> GetNextHigherResolution(int current_w, int current_h,
                                              int source_w, int source_h);

 public:
  std::vector<ResolutionBitrateLimits> GetBitrateLimits() const;
  int GetMaxPixelsForQuality() const;
  int FrameRateForBudget(int media_bps, int width, int height, int previous_fps,
                         int affordable_delta_fps = 0,
                         int64_t measured_delta_bits = 0) const;
  int MaxMediaBitrate(int width, int height) const;
  bool IsHighDetailBalancedHevc() const;

  int SetTargetBitrate(int bitrate);

  // Call under the transport's adaptation lock. Scaling scratch buffers and
  // the adapter lifetime remain untouched while the encoder queue uses them.
  void SetPreferences(MiniRtcVideoQuality quality, int frame_rate,
                      MiniRtcVideoDegradationPreference preference) {
    video_quality_ = quality;
    video_frame_rate_ = frame_rate;
    video_degradation_preference_ = preference;
  }

 private:
  std::vector<ResolutionBitrateLimits> GetBitrateLimits(int fps) const;
  int ScreenMotionBudget(double recommended_kbps_60, int pixels, int fps) const;
  std::vector<uint8_t> tmp_buffer_;
  std::vector<uint8_t> scale_scratch_buffer_;
  const bool hevc_;
  MiniRtcVideoQuality video_quality_;
  int video_frame_rate_;
  MiniRtcVideoContentType video_content_type_;
  MiniRtcVideoDegradationPreference video_degradation_preference_;
};
}  // namespace minirtc

#endif
