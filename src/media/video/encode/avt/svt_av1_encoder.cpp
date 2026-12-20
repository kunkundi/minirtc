#include "svt_av1_encoder.h"

#include <algorithm>
#include <limits>
#include <new>

#include "libyuv.h"
#include "log.h"

// #define SAVE_RECEIVED_NV12_STREAM
// #define SAVE_ENCODED_AV1_STREAM

namespace minirtc {
namespace {

constexpr int64_t kMinBitrateKeyFrameIntervalMs = 2000;
constexpr int kMaxSvtBitrateBps = 100'000'000;

}  // namespace

SvtAv1Encoder::SvtAv1Encoder(std::shared_ptr<SystemClock> clock)
    : clock_(clock) {}

SvtAv1Encoder::~SvtAv1Encoder() {
#ifdef SAVE_RECEIVED_NV12_STREAM
  if (file_nv12_) {
    fflush(file_nv12_);
    fclose(file_nv12_);
    file_nv12_ = nullptr;
  }
#endif

#ifdef SAVE_ENCODED_AV1_STREAM
  if (file_av1_) {
    fflush(file_av1_);
    fclose(file_av1_);
    file_av1_ = nullptr;
  }
#endif
  Release();
}

void SvtAv1Encoder::Release() {
  if (svt_av1_encoder_) {
    EbBufferHeaderType stream_header_buffer{};
    stream_header_buffer.pic_type = EB_AV1_INVALID_PICTURE;
    stream_header_buffer.flags = EB_BUFFERFLAG_EOS;
    svt_av1_enc_send_picture(svt_av1_encoder_, &stream_header_buffer);
    svt_av1_enc_deinit(svt_av1_encoder_);
    svt_av1_enc_deinit_handle(svt_av1_encoder_);
    svt_av1_encoder_ = nullptr;
  }
}

int SvtAv1Encoder::Init(const MediaCodecConfig& config) {
  const auto [width, height] = PrepareEncodeResolution(config.init_width, config.init_height);
  if (width == 0) return -1;
  frame_width_ = width;
  frame_height_ = height;
  max_bitrate_ = config.max_bitrate;
  target_bitrate_ =
      ClampEncoderTargetBitrate(config.average_bitrate, max_bitrate_);
  max_fps_ = config.max_frame_rate;
  temporal_layers_ = config.scalability_mode != ScalabilityMode::kL1T1;
  level_ = config.av1_level;
  key_frame_interval_ = config.key_frame_interval;
  max_payload_size_ = config.max_payload_size;
  video_content_type_ = config.video_content_type;
  video_degradation_preference_ = config.video_degradation_preference;

#ifdef SAVE_RECEIVED_NV12_STREAM
  nv12_file_name_ = "received_nv12_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  file_nv12_ = fopen(nv12_file_name_.c_str(), "w+b");
  if (!file_nv12_) {
    LOG_ERROR("Fail to open {}", nv12_file_name_.c_str());
  }
#endif

#ifdef SAVE_ENCODED_AV1_STREAM
  av1_file_name_ = "encoded_h264_stream_" +
                   std::to_string(reinterpret_cast<uintptr_t>(this)) + ".ivf";
  file_av1_ = fopen(av1_file_name_.c_str(), "w+b");
  if (!file_av1_) {
    LOG_ERROR("Fail to open {}", av1_file_name_.c_str());
  }
#endif
  return Reconfigure(frame_width_, frame_height_);
}

int SvtAv1Encoder::Reconfigure(uint32_t frame_width, uint32_t frame_height) {
  Release();
  EbSvtAv1EncConfiguration config{};
  EbErrorType ret = svt_av1_enc_init_handle(&svt_av1_encoder_, &config);
  if (ret != EB_ErrorNone) {
    LOG_ERROR("Fail to init svt_av1_encoder_");
    return -1;
  }

  // Set default config
  frame_width_ = frame_width;
  frame_height_ = frame_height;
  config.source_width = frame_width_;
  config.source_height = frame_height_;
  config.encoder_color_format = EB_YUV420;
  config.encoder_bit_depth = 8;
  config.frame_rate_numerator = max_fps_;
  config.frame_rate_denominator = 1;
  // SVT-AV1 3.x rejects AQ=0 with CBR. Keep the library's supported AQ
  // configuration for this single-pass, low-delay encoder under either policy.
  config.rate_control_mode = SVT_AV1_RC_MODE_CBR;
  config.pred_structure = SVT_AV1_PRED_LOW_DELAY_B;
  config.target_bit_rate = target_bitrate_;
  config.over_shoot_pct =
      EncoderOvershootPercent(target_bitrate_, max_bitrate_);
  config.max_qp_allowed = 60;
  config.min_qp_allowed = 10;
  config.intra_period_length = key_frame_interval_;
  config.screen_content_mode =
      video_content_type_ == MiniRtcVideoContentTypeScreenContent ? 1 : 0;
  // config.intra_refresh_type = SVT_AV1_KF_REFRESH;
  if (level_.number) {
    config.level = level_.number;
    config.frame_rate_numerator = level_.FrameRate(frame_width_, frame_height_, max_fps_);
  } else {
    config.level = max_fps_ > 60 ? 0 : 52;
  }
  // A negotiated AV1 level can lower the frame rate at this resolution.
  const bool prefer_speed =
      video_degradation_preference_ ==
          MiniRtcVideoDegradationPreferenceMaintainFrameRate ||
      (video_degradation_preference_ ==
           MiniRtcVideoDegradationPreferenceBalanced &&
       config.frame_rate_numerator > 60);
  // Keep M8 on small desktops. Above a 720p30 pixel rate, use M9 to
  // leave time for scaling and pacing without the full M10 quality tradeoff.
  const bool busy_desktop =
      video_content_type_ == MiniRtcVideoContentTypeScreenContent &&
      video_degradation_preference_ == MiniRtcVideoDegradationPreferenceBalanced &&
      int64_t(frame_width_) * frame_height_ * config.frame_rate_numerator >
          1280 * 720 * 30;
  config.enc_mode = prefer_speed ? ENC_M10 : (busy_desktop ? ENC_M9 : ENC_M8);
  // config.qp = 63;
  // config.sframe_dist = key_frame_interval_;

  ret = svt_av1_enc_set_parameter(svt_av1_encoder_, &config);
  if (ret != EB_ErrorNone) {
    LOG_ERROR("svt_av1_enc_set_parameter failed, return {}",
              static_cast<int>(ret));
    svt_av1_enc_deinit_handle(svt_av1_encoder_);
    svt_av1_encoder_ = nullptr;
    return -1;
  }

  ret = svt_av1_enc_init(svt_av1_encoder_);
  if (ret != EB_ErrorNone) {
    LOG_ERROR("svt_av1_enc_init failed, return {}", static_cast<int>(ret));
    svt_av1_enc_deinit_handle(svt_av1_encoder_);
    svt_av1_encoder_ = nullptr;
    return -1;
  }

  // A reconfigured SVT instance starts a new coded sequence. Make the
  // requirement explicit and restart the periodic key-frame interval.
  applied_bitrate_ = target_bitrate_;
  raise_since_ms_ = -1;
  force_idr_ = true;
  seq_ = 0;

  return 0;
}

bool SvtAv1Encoder::NeedsRateKeyFrame(int64_t now_ms) const {
  const int64_t elapsed = now_ms - last_key_frame_ms_;
  if (video_content_type_ != MiniRtcVideoContentTypeScreenContent)
    return elapsed >= kMinBitrateKeyFrameIntervalMs;

  // Do not turn every small allocation change into a desktop refresh.
  // Honor significant cuts promptly. Admission still follows the lower
  // budget between synchronization points.
  if (target_bitrate_ <= applied_bitrate_ / 2) return elapsed >= 1000;
  if (target_bitrate_ <= applied_bitrate_ - applied_bitrate_ / 10)
    return elapsed >= kMinBitrateKeyFrameIntervalMs;

  // Wait for sustained headroom before spending it on a new reference.
  if (raise_since_ms_ < 0) return false;
  const bool large_raise = target_bitrate_ >= 2 * applied_bitrate_;
  return elapsed >= (large_raise ? kMinBitrateKeyFrameIntervalMs : 4000) &&
         now_ms - raise_since_ms_ >= (large_raise ? 750 : 2000);
}

int SvtAv1Encoder::Encode(
    const RawFrame& raw_frame,
    std::function<int(const EncodedFrame& encoded_frame)> on_encoded_image) {
  const auto width = raw_frame.Width();
  const auto height = raw_frame.Height();
  size_t frame_size = 0;
  if (!raw_frame.Buffer() || !GetNv12FrameSize(width, height, &frame_size) ||
      raw_frame.Size() < frame_size ||
      frame_size > std::numeric_limits<uint32_t>::max()) {
    return -1;
  }
  const size_t pixels = static_cast<size_t>(width) * height;
  const size_t chroma_bytes = frame_size - pixels;
  if (chroma_planes_capacity_ < chroma_bytes) {
    std::unique_ptr<uint8_t[]> buffer(new (std::nothrow) uint8_t[chroma_bytes]);
    if (!buffer) return -1;
    chroma_planes_ = std::move(buffer);
    chroma_planes_capacity_ = chroma_bytes;
  }

  if (!svt_av1_encoder_ || width != frame_width_ || height != frame_height_) {
    if (raw_frame.IsDetailRepeat()) return 0;
    const auto size = PrepareEncodeResolution(width, height);
    if (size.first != int(width) || size.second != int(height)) return -1;
    if (ResetEncodeResolution(width, height) != 0) {
      return -1;
    }
  }

#ifdef SAVE_RECEIVED_NV12_STREAM
  fwrite(raw_frame.Buffer(), 1, raw_frame.Size(), file_nv12_);
#endif

  EbSvtIOFormat picture{};
  // Both layouts use contiguous Y rows with stride equal to width. SVT copies
  // the input during send_picture() while raw_frame is alive. Its C API takes
  // a mutable pointer, but reads the source plane. Only UV needs staging.
  picture.luma = const_cast<uint8_t*>(raw_frame.Buffer());
  picture.cb = chroma_planes_.get();
  picture.cr = picture.cb + pixels / 4;
  picture.y_stride = width;
  picture.cb_stride = picture.cr_stride = width / 2;
  libyuv::SplitUVPlane(raw_frame.Buffer() + pixels, width, picture.cb, width / 2,
                       picture.cr, width / 2, width / 2, height / 2);

  EbBufferHeaderType input{};
  input.size = sizeof(input);
  input.p_buffer = reinterpret_cast<uint8_t*>(&picture);
  input.n_filled_len = static_cast<uint32_t>(frame_size);
  input.pts = raw_frame.CapturedTimestamp();
  bool key_frame = force_idr_ ||
                   (key_frame_interval_ > 0 && seq_ % key_frame_interval_ == 0);

  if (key_frame && raw_frame.IsDetailRepeat()) return 0;

  // SVT 3.0.2 copies RATE_CHANGE_EVENT during send_picture and applies it
  // only on a key frame. Coalesce requests between key frames.
  SvtAv1RateInfo rate_info{};
  EbPrivDataNode rate_event{RATE_CHANGE_EVENT, &rate_info, sizeof(rate_info),
                            nullptr};
  if (target_bitrate_ != applied_bitrate_ &&
      (key_frame || (!raw_frame.IsDetailRepeat() &&
                     NeedsRateKeyFrame(clock_->CurrentTimeMs())))) {
    rate_info.target_bit_rate = target_bitrate_;
    input.p_app_private = &rate_event;
    key_frame = true;
  }
  input.pic_type = key_frame ? EB_AV1_KEY_PICTURE : EB_AV1_INVALID_PICTURE;
  const EbErrorType ret = svt_av1_enc_send_picture(svt_av1_encoder_, &input);
  if (ret != EB_ErrorNone) {
    LOG_ERROR("Failed to send picture");
    return -1;
  }

  if (key_frame) {
    if (applied_bitrate_ != target_bitrate_)
      LOG_DEBUG("SVT-AV1 rate change at keyframe: previous_bps={} target_bps={}",
                applied_bitrate_, target_bitrate_);
    applied_bitrate_ = target_bitrate_;
    raise_since_ms_ = -1;
    last_key_frame_ms_ = clock_->CurrentTimeMs();
  }
  ++seq_;
  force_idr_ = false;

  EbBufferHeaderType* output_packet = nullptr;

  EbErrorType packet_ret =
      svt_av1_enc_get_packet(svt_av1_encoder_, &output_packet, 0);
  if (packet_ret == EB_NoErrorEmptyQueue) {
    LOG_DEBUG("No packet available");
    return 0;
  }
  if (packet_ret != EB_ErrorNone) {
    LOG_ERROR("Failed to get packet");
    return -1;
  }

  if (output_packet && output_packet->n_filled_len > 0) {
    if (on_encoded_image) {
      EncodedFrame encoded_frame(output_packet->p_buffer,
                                 output_packet->n_filled_len, frame_width_,
                                 frame_height_);
      encoded_frame.SetFrameType((output_packet->pic_type == EB_AV1_KEY_PICTURE)
                                     ? kVideoFrameKey
                                     : kVideoFrameDelta);
      // Low-delay SVT normally has three prediction levels. Collapse all
      // reference pictures into T0, including the middle prediction level.
      if (temporal_layers_) {
        const bool disposable = output_packet->temporal_layer_index > 0 &&
                                output_packet->pic_type == EB_AV1_NON_REF_PICTURE;
        encoded_frame.SetLayers({ScalabilityMode::kL1T2, 0, disposable ? 1 : 0});
      }
      encoded_frame.SetEncodedWidth(frame_width_);
      encoded_frame.SetEncodedHeight(frame_height_);
      encoded_frame.SetCapturedTimestamp(raw_frame.CapturedTimestamp());
      encoded_frame.SetEncodedTimestamp(clock_->CurrentTime());
      encoded_frame.SetQp(static_cast<int>(output_packet->avg_qp), 0, 63,
                          true);
      on_encoded_image(encoded_frame);
#ifdef SAVE_ENCODED_AV1_STREAM
      fwrite(encoded_frame.Buffer(), 1, encoded_frame.Size(), file_av1_);
#endif
    }
  }

  if (output_packet) {
    svt_av1_enc_release_out_buffer(&output_packet);
  }
  output_packet = nullptr;

  return 0;
}

int SvtAv1Encoder::ForceIdr() {
  force_idr_ = true;
  return 0;
}

int SvtAv1Encoder::SetTargetBitrate(int bitrate) {
  if (!svt_av1_encoder_ || bitrate <= 0) {
    return -1;
  }
  const int target_bitrate =
      ClampEncoderTargetBitrate(bitrate, max_bitrate_);
  if (target_bitrate != bitrate) {
    LOG_WARN("SVT-AV1 target bitrate clamped: requested={} max={}", bitrate,
             max_bitrate_);
  }

  // An invalid rate event makes SVT end the stream. Reject it at the setter.
  if (target_bitrate <= 0 || target_bitrate > kMaxSvtBitrateBps) return -1;
  target_bitrate_ = target_bitrate;
  if (target_bitrate_ < applied_bitrate_ + applied_bitrate_ / 4) {
    raise_since_ms_ = -1;
  } else if (raise_since_ms_ < 0) {
    raise_since_ms_ = clock_->CurrentTimeMs();
  }
  return 0;
}

int SvtAv1Encoder::GetResolution(int* width, int* height) const {
  if (width) *width = frame_width_;
  if (height) *height = frame_height_;
  return 0;
}

std::string SvtAv1Encoder::GetEncoderName() const {
  return temporal_layers_ ? "SVT-AV1 (AV1 L1T2)" : "SVT-AV1 (AV1)";
}

int SvtAv1Encoder::ResetEncodeResolution(unsigned int width,
                                         unsigned int height) {
  LOG_INFO("Reset encode resolution from [{}x{}] to [{}x{}]]", frame_width_,
           frame_height_, width, height);

  return Reconfigure(width, height);
}
}  // namespace minirtc
