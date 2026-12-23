/*
 * @Author: DI JUNKUN
 * @Date: 2023-11-24
 * Copyright (c) 2023 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AUDIO_ENCODER_H_
#define _AUDIO_ENCODER_H_

#include <functional>
#include <vector>

#include "media_codec.h"
#include "opus/opus.h"

namespace minirtc {

class AudioEncoder : public MediaCodec {
 public:
  static constexpr int kBitratePerChannel = 32000;
  static constexpr int Channels(MiniRtcAudioContentType type) {
    return type == MiniRtcAudioContentTypeStereoSystemAudio ? 2 : 1;
  }
  explicit AudioEncoder(MiniRtcAudioContentType type)
      : AudioEncoder(48000, Channels(type), 480, type) {}
  AudioEncoder(int sample_rate, int channel_num, int frame_size,
               MiniRtcAudioContentType content_type = MiniRtcAudioContentTypeSpeech);
  virtual ~AudioEncoder();

  int Init(const MediaCodecConfig& config) override;

  int Encode(const uint8_t* data, size_t size,
             EncodedAudioCallback on_encoded_audio_buffer) override;

  std::string GetEncoderName() const override { return "Opus"; }

 private:
  OpusEncoder* opus_encoder_ = nullptr;
  int sample_rate_ = 48000;
  int channel_num_ = 1;
  int frame_size_ = 480;
  MiniRtcAudioContentType content_type_;
};
}  // namespace minirtc

#endif  // _AUDIO_ENCODER_H_
