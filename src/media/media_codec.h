/*
 * @Author: DI JUNKUN
 * @Date: 2025-05-14
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MEDIA_CODEC_H_
#define _MEDIA_CODEC_H_

#include <stdio.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "audio_frame.h"
#include "clock/system_clock.h"
#include "decoded_frame.h"
#include "encoded_frame.h"
#include "log.h"
#include "media_codec.h"
#include "minirtc_types.h"
#include "raw_frame.h"
#include "received_frame.h"
#include "resolution_adapter/video_resolution_limit.h"
#include "bitrate_limits.h"

#define MINIRTC_INIT_WIDTH 1920
#define MINIRTC_INIT_HEIGHT 1080
#define MINIRTC_INIT_BITRATE 1'000'000
#define MINIRTC_MIN_BITRATE 1'000'000
#define MINIRTC_AVERAGE_BITRATE 2'500'000
#define MINIRTC_MIN_FRAME_RATE 15
#define MINIRTC_MAX_FRAME_RATE 60
#define MINIRTC_KEY_FRAME_INTERVAL 3000
#define MINIRTC_MAX_PAYLOAD_SIZE 1150

namespace minirtc {

using EncodedAudioCallback =
    std::function<int(char* encoded_audio_buffer, size_t size,
                      uint32_t samples_per_channel)>;

// An actual media format after negotiation. Peer preferences live in MiniRtcVideoCodec.
enum class VideoCodecType : uint8_t { H264, AV1, H265 };

// Quality-priority desktop deltas. H.264/HEVC use 0..51, SVT-AV1 uses
// 0..63. Leave the encoder's lower bound and bitrate control in effect.
inline constexpr int kDesktopMaxQp = 30;
inline constexpr int kDesktopAv1MaxQp = 36;

inline const char* VideoCodecMime(VideoCodecType type) {
  switch (type) {
    case VideoCodecType::H264: return "video/avc";
    case VideoCodecType::H265: return "video/hevc";
    case VideoCodecType::AV1: return "video/av01";
  }
  return nullptr;
}

struct Av1EncoderLevel {
  int number = 0;  // SVT uses 31 for level 3.1. Zero keeps the encoder default.
  int max_display_rate = 0;

  int FrameRate(int width, int height, int ceiling) const {
    if (!number) return ceiling;
    const int64_t pixels = int64_t(width) * height;
    return std::clamp<int64_t>(max_display_rate / pixels, 1, ceiling);
  }

  // AV1 signals level 2.0 as index 0, with four indices per major level.
  int Index() const { return (number / 10 - 2) * 4 + number % 10; }
  bool Allows(int index, bool high_tier) const {
    return !number || (!high_tier && index <= Index());
  }
};

class MediaCodecConfig {
 public:
  MediaCodecConfig()
      : init_width(MINIRTC_INIT_WIDTH),
        init_height(MINIRTC_INIT_HEIGHT),
        init_bitrate(MINIRTC_INIT_BITRATE),
        min_bitrate(MINIRTC_MIN_BITRATE),
        average_bitrate(MINIRTC_AVERAGE_BITRATE),
        max_bitrate(kDefaultMaxEncoderBitrateBps),
        min_frame_rate(MINIRTC_MIN_FRAME_RATE),
        max_frame_rate(MINIRTC_MAX_FRAME_RATE),
        key_frame_interval(MINIRTC_KEY_FRAME_INTERVAL),
        max_payload_size(MINIRTC_MAX_PAYLOAD_SIZE),
        video_content_type(MiniRtcVideoContentTypeScreenContent),
        video_degradation_preference(
            MiniRtcVideoDegradationPreferenceMaintainResolution) {}
  ~MediaCodecConfig() {}

  bool UseDesktopRealtimeRateControl() const {
    return desktop_realtime_rate_control &&
           video_content_type == MiniRtcVideoContentTypeScreenContent;
  }

  bool UseDesktopQualityPriority() const {
    return UseDesktopRealtimeRateControl() &&
           video_degradation_preference ==
               MiniRtcVideoDegradationPreferenceMaintainResolution;
  }

  bool desktop_realtime_rate_control = true;
  bool audio_fec_enabled = false;
#ifdef MINIRTC_USE_VAAPI
  // A transport copies its configuration for each display and live settings
  // change. Share the fault only within that connection, never with decoders.
  std::shared_ptr<std::atomic_bool> vaapi_encode_failed =
      std::make_shared<std::atomic_bool>(false);
#endif
  Av1EncoderLevel av1_level;
  int init_width;
  int init_height;
  int init_bitrate;
  int min_bitrate;
  int average_bitrate;
  int max_bitrate;
  int min_frame_rate;
  int max_frame_rate;
  int key_frame_interval;
  int max_payload_size;
  MiniRtcVideoContentType video_content_type;
  MiniRtcVideoDegradationPreference video_degradation_preference;
};

class MediaCodec {
 public:
  MediaCodec() {}
  virtual ~MediaCodec() {}

 public:
  virtual int Init() {
    LOG_INFO("Not implemented");
    return 0;
  }

  virtual int Init(const MediaCodecConfig& config) {
    LOG_INFO("Not implemented");
    return 0;
  }

  virtual int Encode(
      const RawFrame& raw_frame,
      std::function<int(const EncodedFrame& encoded_frame)> on_encoded_image) {
    // Video encoders that rebuild themselves when the input dimensions change
    // must guarantee that the first frame emitted at the new resolution is a
    // key frame carrying the codec configuration needed by the decoder.
    LOG_INFO("Not implemented");
    return 0;
  }

  // A deferred decoder error may report nullptr after Decode returned.
  // The transport consumes that signal and never forwards it to the viewer.
  virtual int Decode(
      std::unique_ptr<ReceivedFrame> received_frame,
      std::function<void(const DecodedFrame*)> on_receive_decoded_frame) {
    LOG_INFO("Not implemented");
    return 0;
  }

  virtual int Encode(const uint8_t* data, size_t size,
                     EncodedAudioCallback on_encoded_audio_buffer) {
    LOG_INFO("Not implemented");
    return 0;
  }

  virtual int Decode(
      const uint8_t* data, size_t size,
      std::function<void(uint8_t*, int)> on_receive_decoded_frame) {
    LOG_INFO("Not implemented");
    return 0;
  }

  // Invoked on the decode queue before a fresh keyframe if outstanding
  // asynchronous submissions stopped completing.
  virtual void RecoverAtKeyFrame() {}

  virtual int ForceIdr() { return 0; }

  virtual int SetTargetBitrate(int bitrate) { return 0; }

  // Keep encoder rate control aligned with admission when a transport adapts
  // FPS. Unsupported encoders retain their configured rate.
  virtual int SetTargetFrameRate(int frame_rate) { return -1; }

  // Prepare a ceiling-only update on the encode queue. An empty callback
  // requires a replacement encoder. Apply only after all streams are ready.
  virtual std::function<void()> PrepareFrameRateLimitUpdate(int frame_rate) {
    return {};
  }

  // Advisory rate of frames actually admitted to Encode(), independent of the
  // configured capture ceiling. Implementations must not rebuild their codec
  // for routine measurement updates. Unsupported encoders keep their settings.
  virtual bool SupportsInputFrameRateUpdates() const { return false; }
  // Some encoders budget each picture from the admission ceiling even when
  // idle capture or queue drops temporarily reduce the measured input rate.
  virtual bool PrefersAdmissionFrameRate() const { return false; }
  virtual int SetInputFrameRate(int frame_rate) { return -1; }

  // Queried on the encode queue. Opt in only if a detail repeat can be
  // skipped without consuming a refresh request or restarting the encoder.
  virtual bool SupportsDetailRepeat() const { return false; }

  virtual bool SupportsDynamicEncodingSpeedPriority() const { return false; }

  virtual bool SupportsNativeFrameInput(
      MiniRtcNativeVideoFrameType frame_type) const {
    (void)frame_type;
    return false;
  }

  // Called on the encode queue. A failed native resize leaves the input intact
  // for the transport's CPU scaler.
  virtual bool TryScaleNativeFrame(RawFrame& frame, uint32_t width, uint32_t height) {
    return frame.TryScaleNativeFrame(width, height);
  }

  // Hardware encoders that can separate their internal stages report how long
  // the last Encode() spent copying the frame into device memory and in the
  // encoder call itself. Everything else returns false, which keeps the caller
  // from attributing the whole call to one stage. Not part of the render or
  // media contract: diagnostics only, no behaviour depends on it.
  virtual bool GetLastEncodeStageTimingUs(int64_t* upload_us,
                                          int64_t* submit_us) const {
    (void)upload_us;
    (void)submit_us;
    return false;
  }

  virtual int SetPrioritizeEncodingSpeedOverQuality(bool prioritize_speed) {
    return -1;
  }

  virtual int GetResolution(int* width, int* height) const { return 0; }

  // Queried on the encode queue. Backends can report device/codec-specific
  // limits as soon as Init succeeds, before the first encoded frame.
  virtual VideoResolutionLimits GetEncoderResolutionLimits() const { return {}; }

  // Called before scaling on the encode queue, outside transport locks. An
  // encoder can negotiate the actual format here. An empty size drops the frame.
  virtual std::pair<int, int> PrepareEncodeResolution(int width, int height) {
    return FitVideoResolution(width, height, 0, 0, GetEncoderResolutionLimits());
  }
  virtual std::pair<int, int> PrepareEncodeResolutionForFrame(
      const RawFrame&, int width, int height) {
    return PrepareEncodeResolution(width, height);
  }

  virtual std::string GetEncoderName() const { return ""; }

  virtual std::string GetDecoderName() const { return ""; }

  // The Windows capture selector must retire a stalled worker, including
  // a Media Foundation fallback behind another encoder.
  virtual bool WorkerStalled() const { return false; }

  // May be queried by the statistics thread while encoding.
  virtual bool HasPersistentHevcTimeout() const { return false; }
};
}  // namespace minirtc

#endif
