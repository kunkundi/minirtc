/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-18
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ENCODER_TEMPORAL_LAYERS_H_
#define _ENCODER_TEMPORAL_LAYERS_H_

#include <atomic>

#include "h26x_bitstream.h"
#include "media_codec.h"

namespace minirtc::h26x {

// A driver can accept a temporal-layer request without actually applying it.
// Only omit a complete Annex B picture when every slice is non-reference.
// Keep parameter sets, refresh pictures, unknown NALs and incomplete units.
inline bool IsDisposablePicture(const uint8_t* data, size_t size, bool hevc) {
  size_t start = 0, prefix = 0;
  if (!FindStartCode(data, size, 0, &start, &prefix)) return false;
  for (size_t i = 0; i < start; ++i)
    if (data[i]) return false;
  bool has_slice = false;
  do {
    const size_t pos = start + prefix;
    if (size - pos < (hevc ? 3u : 2u) || (data[pos] & 0x80)) return false;
    if (hevc) {
      const int type = (data[pos] >> 1) & 63;
      // Only single-layer TRAIL_N, TSA_N and STSA_N pictures. A temporal
      // ID alone does not exclude references between enhancement pictures.
      if ((data[pos] & 1) || (data[pos + 1] & 0xf8) || !(data[pos + 1] & 7))
        return false;
      if (type == 0 || type == 2 || type == 4) {
        if ((data[pos + 1] & 7) != 2) return false;  // T1 only
        has_slice = true;
      } else if (type != 35 && type != 38 && type != 39 && type != 40) {
        return false;
      }
    } else {
      const int type = data[pos] & 31;
      if (type == 1) {
        if (data[pos] & 0x60) return false;  // nal_ref_idc
        has_slice = true;
      } else if (type != 6 && type != 9 && type != 12 && type != 14) {
        return false;
      }
    }
  } while (FindStartCode(data, size, start + prefix, &start, &prefix));
  return has_slice;
}

// HEVC's _N designation excludes references *within* a temporal sub-layer.
// A higher sub-layer could still depend on the picture. Verify that T1 is
// the highest layer in the SPS before permitting arbitrary T1 drops.
inline bool HasTwoHevcTemporalLayers(const uint8_t* data, size_t size) {
  size_t start = 0, prefix = 0;
  while (FindStartCode(data, size, start, &start, &prefix)) {
    start += prefix;
    if (size - start < 3) return false;
    const int type = (data[start] >> 1) & 63;
    if (type <= 31) break;
    if (type == 33)
      return ((data[start + 2] >> 1) & 7) == 1;  // sps_max_sub_layers_minus1
  }
  return false;
}

}  // namespace minirtc::h26x

namespace minirtc {

// The encoder queue owns the configuration. Statistics can read Active()
// concurrently. Do not advertise L1T2 until the driver emits a usable T1.
class EncoderTemporalLayers {
 public:
  void Reset(VideoCodecType codec, ScalabilityMode mode) {
    enabled_ = mode != ScalabilityMode::kL1T1;
    codec_ = codec;
    hevc_two_layers_ = false;
    active_.store(false);
  }

  bool Active() const { return active_.load(); }

  void Annotate(EncodedFrame& frame, bool av1_disposable = false) {
    if (!enabled_) return;
    const bool hevc = codec_ == VideoCodecType::H265;
    if (hevc && frame.FrameType() == kVideoFrameKey) {
      hevc_two_layers_ = h26x::HasTwoHevcTemporalLayers(frame.Buffer(), frame.Size());
      if (!hevc_two_layers_) active_.store(false);
    }
    if (hevc && !hevc_two_layers_) return;
    const bool disposable =
        frame.FrameType() == kVideoFrameDelta &&
        (codec_ == VideoCodecType::AV1
             ? av1_disposable
             : h26x::IsDisposablePicture(frame.Buffer(), frame.Size(), hevc));
    if (disposable) active_.store(true);
    if (Active()) frame.SetLayers({ScalabilityMode::kL1T2, 0, disposable ? 1 : 0});
  }

 private:
  bool enabled_ = false;
  VideoCodecType codec_ = VideoCodecType::H264;
  bool hevc_two_layers_ = false;
  std::atomic<bool> active_{false};
};

}  // namespace minirtc

#endif
