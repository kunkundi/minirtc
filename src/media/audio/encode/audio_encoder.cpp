#include "audio_encoder.h"

#include <chrono>
#include <cstdlib>
#include <cstring>

#include "log.h"

#define MAX_PACKET_SIZE 4000

namespace minirtc {

AudioEncoder::AudioEncoder(int sample_rate, int channel_num, int frame_size,
                           MiniRtcAudioContentType content_type)
    : sample_rate_(sample_rate),
      channel_num_(channel_num),
      frame_size_(frame_size),
      content_type_(content_type) {}

AudioEncoder::~AudioEncoder() {
  if (opus_encoder_) {
    opus_encoder_destroy(opus_encoder_);
    opus_encoder_ = nullptr;
  }
}

int AudioEncoder::Init(const MediaCodecConfig& config) {
  if (opus_encoder_) {
    opus_encoder_destroy(opus_encoder_);
    opus_encoder_ = nullptr;
  }
  int err;
  const bool system_audio = content_type_ != MiniRtcAudioContentTypeSpeech;
  const int application =
      system_audio ? OPUS_APPLICATION_AUDIO : OPUS_APPLICATION_VOIP;
  opus_encoder_ = opus_encoder_create(sample_rate_, channel_num_, application,
                                      &err);
  if (err != OPUS_OK || opus_encoder_ == nullptr) {
    LOG_ERROR("Create opus encoder failed: {}", opus_strerror(err));
    return -1;
  }

  // Opus FEC mode 2 lets music use CELT while retaining in-band FEC for
  // speech. Mode 1 can force mixed playback into SILK/hybrid for redundancy.
  const int fec_mode = config.audio_fec_enabled ? (system_audio ? 2 : 1) : 0;
  if (opus_encoder_ctl(opus_encoder_, OPUS_SET_LSB_DEPTH(16)) != OPUS_OK ||
      opus_encoder_ctl(opus_encoder_, OPUS_SET_EXPERT_FRAME_DURATION(
                                          OPUS_FRAMESIZE_10_MS)) != OPUS_OK ||
      opus_encoder_ctl(opus_encoder_, OPUS_SET_INBAND_FEC(fec_mode)) !=
          OPUS_OK ||
      opus_encoder_ctl(opus_encoder_, OPUS_SET_PACKET_LOSS_PERC(
                                          config.audio_fec_enabled ? 10 : 0)) !=
          OPUS_OK ||
      ((config.audio_fec_enabled || channel_num_ == 2) &&
       opus_encoder_ctl(opus_encoder_, OPUS_SET_BITRATE(
           kBitratePerChannel * channel_num_)) != OPUS_OK)) {
    LOG_ERROR("Failed configuring Opus FEC / frame duration");
    opus_encoder_destroy(opus_encoder_);
    opus_encoder_ = nullptr;
    return -1;
  }

  return 0;
}

int AudioEncoder::Encode(
    const uint8_t* data, size_t size,
    EncodedAudioCallback on_encoded_audio_buffer) {
  if (!data || size == 0 || !on_encoded_audio_buffer) {
    return -1;
  }

  if (!opus_encoder_) {
    LOG_ERROR("Opus encoder not initialized");
    return -1;
  }

  const size_t expected = sizeof(opus_int16) * channel_num_ * frame_size_;
  if (size != expected) {
    LOG_ERROR("Input frame size mismatch: expected {} bytes, got {}", expected, size);
    return -1;
  }

  // Local output buffer (thread-safe)
  unsigned char out_data[MAX_PACKET_SIZE] = {0};

  int ret =
      opus_encode(opus_encoder_, reinterpret_cast<const opus_int16*>(data),
                  frame_size_, out_data, MAX_PACKET_SIZE);
  if (ret < 0) {
    LOG_ERROR("Opus encode failed: {}", opus_strerror(ret));
    return -1;
  }

  return on_encoded_audio_buffer(reinterpret_cast<char*>(out_data), ret,
                                 frame_size_);
}
}  // namespace minirtc