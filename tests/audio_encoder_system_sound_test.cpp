// Standalone regression test: link the MiniRTC audio encoder/decoder and libopus.
#include "audio/decode/audio_decoder.h"
#include "audio/encode/audio_encoder.h"

#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <vector>

namespace {
constexpr int kRate = 48000;
constexpr int kSamples = 480;
constexpr int kFrames = 300;
constexpr double kPi = 3.14159265358979323846;
constexpr double kBassAmplitude = 9500;

double Phase(int sample, int frequency) {
  return 2 * kPi * frequency * sample / kRate;
}

bool CheckAudio(minirtc::AudioEncoder& encoder, bool fec, bool legacy_voip) {
  minirtc::MediaCodecConfig config;
  config.audio_fec_enabled = fec;
  minirtc::AudioDecoder decoder(kRate, 1, kSamples);
  minirtc::AudioDecoder lossy_decoder(kRate, 1, kSamples);
  if (encoder.Init(config) || decoder.Init() || lossy_decoder.Init()) return false;

  std::array<opus_int16, kSamples> input{};
  std::vector<uint8_t> packet;
  int decoded_samples = 0;
  int lossy_frames = 0;
  int lbrr_packets = 0;
  double bass_sin = 0;
  double bass_cos = 0;
  uint32_t samples_per_channel = 0;
  for (int frame = 0; frame < kFrames; ++frame) {
    for (int i = 0; i < kSamples; ++i) {
      const int sample = frame * kSamples + i;
      input[i] = static_cast<opus_int16>(
          kBassAmplitude * std::sin(Phase(sample, 55)) +
          4200 * std::sin(Phase(sample, 440)) +
          2000 * std::sin(Phase(sample, 880)));
    }
    if (encoder.Encode(reinterpret_cast<const uint8_t*>(input.data()),
                       input.size() * sizeof(input[0]),
                       [&](char* bytes, size_t size, uint32_t samples) {
                         packet.assign(bytes, bytes + size);
                         samples_per_channel = samples;
                         return 0;
                       }) != 0 ||
        packet.empty() || packet.size() > 1275 ||
        samples_per_channel != kSamples ||
        opus_packet_get_nb_samples(packet.data(), packet.size(), kRate) != kSamples)
      return false;
    lbrr_packets += opus_packet_has_lbrr(packet.data(), packet.size()) == 1;

    if (decoder.Decode(packet.data(), packet.size(), [&](uint8_t* pcm, int size) {
          for (int i = 0; i < size / static_cast<int>(sizeof(opus_int16)); ++i) {
            opus_int16 sample;
            std::memcpy(&sample, pcm + i * sizeof(sample), sizeof(sample));
            if (decoded_samples >= kRate) {
              bass_sin += sample * std::sin(Phase(decoded_samples, 55));
              bass_cos += sample * std::cos(Phase(decoded_samples, 55));
            }
            ++decoded_samples;
          }
        }) != 0)
      return false;

    // One isolated loss and one 3-frame burst; the decoder fills each gap
    // without changing the 10 ms PCM output frame size.
    if (frame == 100 || (frame >= 200 && frame < 203)) continue;
    if (lossy_decoder.DecodePacket(packet.data(), packet.size(), frame,
                                   frame * kSamples,
                                   [&](uint8_t*, int size) {
                                     if (size == static_cast<int>(sizeof(input)))
                                       ++lossy_frames;
                                   }) != 0)
      return false;
  }
  if (decoded_samples != kSamples * kFrames) return false;
  // Use quadrature to make the gain independent of codec delay. VOIP's input
  // high-pass removes bass even from packets that signal Opus fullband.
  const double gain = 2 * std::hypot(bass_sin, bass_cos) /
                      ((decoded_samples - kRate) * kBassAmplitude);
  const auto& stats = lossy_decoder.Stats();
  std::cout << (legacy_voip ? "Speech" : "SystemAudio")
            << " FEC=" << fec << " bass_gain=" << gain
            << " lbrr_packets=" << lbrr_packets << " lossy_frames=" << lossy_frames
            << " fec_attempts=" << stats.fec_attempts
            << " plc_frames=" << stats.plc_frames << '\n';
  const bool bass_ok = legacy_voip ? gain < 0.75 : gain > 0.75;
  return bass_ok && (fec ? lbrr_packets > 0 : lbrr_packets == 0) &&
         lossy_frames == kFrames && stats.fec_attempts == 2 &&
         stats.plc_frames == 2 && stats.discontinuities == 0;
}
}  // namespace

int main() {
  minirtc::AudioEncoder speech(kRate, 1, kSamples);
  minirtc::AudioEncoder playback(kRate, 1, kSamples,
                                  MiniRtcAudioContentType::SystemAudio);
  const bool playback_fec = CheckAudio(playback, true, false);
  const bool speech_fec = CheckAudio(speech, true, true);
  const bool playback_no_fec = CheckAudio(playback, false, false);
  const bool speech_no_fec = CheckAudio(speech, false, true);
  return playback_fec && speech_fec && playback_no_fec && speech_no_fec ? 0 : 1;
}
