#include "aom_av1_encoder.h"

#include <algorithm>

#include "log.h"
#include "video_bitrate.h"

// #define SAVE_RECEIVED_NV12_STREAM
// #define SAVE_ENCODED_AV1_STREAM

#define SET_ENCODER_PARAM_OR_RETURN_ERROR(param_id, param_value) \
  do {                                                           \
    if (!SetEncoderControlParameters(param_id, param_value)) {   \
      return -1;                                                 \
    }                                                            \
  } while (0)

namespace minirtc {
namespace {
constexpr int kQpMin = 10;
constexpr int kQpMax = 30;
constexpr int kUsageProfile = AOM_USAGE_REALTIME;
constexpr int kBitDepth = 8;
constexpr int kLagInFrames = 0;  // No look ahead.
constexpr int kRtpTicksPerSecond = 90000;
}  // namespace

template <typename P>
bool AomAv1Encoder::SetEncoderControlParameters(int param_id, P param_value) {
  aom_codec_err_t error_code =
      aom_codec_control(&aom_av1_encoder_ctx_, param_id, param_value);
  if (error_code != AOM_CODEC_OK) {
    LOG_ERROR(
        "AomAv1Encoder::SetEncoderControlParameters returned {} on id: {}",
        (int)error_code, param_id);
  }
  return error_code == AOM_CODEC_OK;
}

int AomAv1Encoder::ResetEncodeResolution(unsigned int width,
                                         unsigned int height) {
  const auto size = PrepareEncodeResolution(width, height);
  if (size.first != int(width) || size.second != int(height)) return -1;
  // enc_config_set can succeed when the first frame at the new size would
  // exceed the sequence header. Only reconfigure in place within its bounds.
  // A new spatial layout also requires new operating points and references.
  if (mode_ == ScalabilityMode::kL1T1 && inited_ && frame_for_encode_ &&
      size.first <= config_.init_width &&
      size.second <= config_.init_height) {
    auto updated = aom_av1_encoder_config_;
    updated.g_w = width;
    updated.g_h = height;
    auto* image = aom_img_wrap(nullptr, AOM_IMG_FMT_NV12, width, height, 1, nullptr);
    if (!image) return -1;
    if (aom_codec_enc_config_set(&aom_av1_encoder_ctx_, &updated) == AOM_CODEC_OK) {
      aom_img_free(frame_for_encode_);
      frame_for_encode_ = image;
      aom_av1_encoder_config_ = updated;
      frame_width_ = width;
      frame_height_ = height;
      force_i_frame_.store(true);
      return 0;
    }
    aom_img_free(image);
  }
  auto config = config_;
  config.init_width = width;
  config.init_height = height;
  config.average_bitrate = target_bitrate_ * 1000;
  const int fps = input_fps_;
  if (Release() != 0 || Init(config) != 0) return -1;
  input_fps_ = fps;
  force_i_frame_.store(true);
  return 0;
}

AomAv1Encoder::AomAv1Encoder(std::shared_ptr<SystemClock> clock)
    : clock_(clock) {}

AomAv1Encoder::~AomAv1Encoder() {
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

int AomAv1Encoder::Init(const MediaCodecConfig& config) {
  const auto [width, height] =
      PrepareEncodeResolution(config.init_width, config.init_height);
  if (width == 0 || config.max_frame_rate <= 0 ||
      config.key_frame_interval <= 0) return -1;
  config_ = config;
  config_.init_width = width;
  config_.init_height = height;
  frame_width_ = width;
  frame_height_ = height;
  key_frame_interval_ = config.key_frame_interval;
  max_bitrate_ = config.max_bitrate;
  target_bitrate_ = std::max(1,
      ClampEncoderTargetBitrate(config.average_bitrate, max_bitrate_) / 1000);
  input_fps_ = config.max_frame_rate;
  seq_ = 0;
  next_temporal_id_ = 0;
  upper_active_ = upper_reference_ = false;
  mode_ = config.scalability_mode;
  // Very small captures stay at their original size. Keep temporal SVC.
  if (mode_ == ScalabilityMode::kL2T2 && std::min(width, height) < 180)
    mode_ = ScalabilityMode::kL1T2;
  disable_frame_dropping_ =
      mode_ != ScalabilityMode::kL1T1 ||
      config.video_degradation_preference ==
          MiniRtcVideoDegradationPreferenceMaintainFrameRate;

  // Initialize encoder configuration structure with default values
  aom_codec_err_t ret = aom_codec_enc_config_default(
      aom_codec_av1_cx(), &aom_av1_encoder_config_, kUsageProfile);
  if (ret != AOM_CODEC_OK) {
    LOG_ERROR("Failed to get config: {}", aom_codec_err_to_string(ret));
    return -1;
  }

  // Overwrite default config with input encoder settings & RTC-relevant values.
  aom_av1_encoder_config_.g_w = frame_width_;
  aom_av1_encoder_config_.g_h = frame_height_;
  aom_av1_encoder_config_.g_threads = 8;
  aom_av1_encoder_config_.g_timebase.num = 1;
  aom_av1_encoder_config_.g_timebase.den = kRtpTicksPerSecond;
  aom_av1_encoder_config_.rc_target_bitrate = target_bitrate_;
  aom_av1_encoder_config_.rc_dropframe_thresh =
      (!disable_frame_dropping_) ? 30 : 0;
  aom_av1_encoder_config_.g_input_bit_depth = kBitDepth;
  aom_av1_encoder_config_.kf_mode = AOM_KF_DISABLED;
  aom_av1_encoder_config_.rc_min_quantizer = kQpMin;
  aom_av1_encoder_config_.rc_max_quantizer =
      mode_ == ScalabilityMode::kL1T1 ? kQpMax : 56;
  aom_av1_encoder_config_.g_usage = kUsageProfile;
  aom_av1_encoder_config_.g_error_resilient = 0;
  aom_av1_encoder_config_.rc_undershoot_pct = 50;
  aom_av1_encoder_config_.rc_buf_initial_sz = 600;
  aom_av1_encoder_config_.rc_buf_optimal_sz = 600;
  aom_av1_encoder_config_.rc_buf_sz = 1000;
  // Low-latency settings.
  aom_av1_encoder_config_.rc_end_usage = AOM_CBR;
  aom_av1_encoder_config_.g_pass = AOM_RC_ONE_PASS;  // One-pass rate control
  aom_av1_encoder_config_.g_lag_in_frames = kLagInFrames;  // No look ahead
  aom_av1_encoder_config_.rc_overshoot_pct =
      EncoderOvershootPercent(target_bitrate_ * 1000, max_bitrate_);

  if (frame_for_encode_ != nullptr) {
    aom_img_free(frame_for_encode_);
    frame_for_encode_ = nullptr;
  }

  // Flag options: AOM_CODEC_USE_PSNR and AOM_CODEC_USE_HIGHBITDEPTH
  aom_codec_flags_t flags = 0;

  // Initialize an encoder instance.
  ret = aom_codec_enc_init(&aom_av1_encoder_ctx_, aom_codec_av1_cx(),
                           &aom_av1_encoder_config_, flags);
  if (ret != AOM_CODEC_OK) {
    LOG_ERROR("AomAv1Encoder::EncodeInit returned {} on aom_codec_enc_init",
              (int)ret);
    return -1;
  }
  inited_ = true;

  // Set control parameters
  SET_ENCODER_PARAM_OR_RETURN_ERROR(
      AOME_SET_CPUUSED,
      config.video_degradation_preference ==
              MiniRtcVideoDegradationPreferenceMaintainFrameRate
          ? 11
          : 8);  // 6 - 11; larger values favor throughput.
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_CDEF, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_TPL_MODEL, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_OBMC, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_WARPED_MOTION, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_GLOBAL_MOTION, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_FILTER_INTRA, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_SMOOTH_INTRA, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_TX64, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_PAETH_INTRA, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_CFL_INTRA, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_DELTAQ_MODE, 0);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_ORDER_HINT, 0);
  if (!config.UseDesktopRealtimeRateControl() ||
      !SetEncoderControlParameters(AV1E_SET_AQ_MODE, 0)) {
    SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_AQ_MODE, 3);
  }
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AOME_SET_MAX_INTRA_BITRATE_PCT, 300);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_COEFF_COST_UPD_FREQ, 2);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_MODE_COST_UPD_FREQ, 2);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_MV_COST_UPD_FREQ, 3);

  SET_ENCODER_PARAM_OR_RETURN_ERROR(
      AV1E_SET_TUNE_CONTENT,
      config.video_content_type == MiniRtcVideoContentTypeScreenContent
          ? AOM_CONTENT_SCREEN
          : AOM_CONTENT_DEFAULT);
  SET_ENCODER_PARAM_OR_RETURN_ERROR(
      AV1E_SET_ENABLE_PALETTE,
      config.video_content_type == MiniRtcVideoContentTypeScreenContent ? 1 : 0);

  SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ROW_MT, 1);
  // Both spatial layers must use the same superblock layout. With dynamic
  // sizing libaom 3.9 can choose different layouts across the 720p boundary.
  if (mode_ == ScalabilityMode::kL2T2)
    SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_SUPERBLOCK_SIZE,
                                      AOM_SUPERBLOCK_SIZE_64X64);
  if (mode_ != ScalabilityMode::kL1T1 &&
      !ConfigureLayers(target_bitrate_, EnableUpperLayer(target_bitrate_)))
    return -1;

  frame_for_encode_ = aom_img_wrap(nullptr, AOM_IMG_FMT_NV12, frame_width_,
                                   frame_height_, 1, nullptr);
  if (!frame_for_encode_) return -1;

#ifdef SAVE_RECEIVED_NV12_STREAM
  nv12_file_name_ = "received_nv12_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  if (!file_nv12_) file_nv12_ = fopen(nv12_file_name_.c_str(), "w+b");
  if (!file_nv12_) {
    LOG_ERROR("Fail to open {}", nv12_file_name_.c_str());
  }
#endif

#ifdef SAVE_ENCODED_AV1_STREAM
  av1_file_name_ = "encoded_av1_stream_" +
                   std::to_string(reinterpret_cast<uintptr_t>(this)) + ".obu";
  if (!file_av1_) file_av1_ = fopen(av1_file_name_.c_str(), "w+b");
  if (!file_av1_) {
    LOG_ERROR("Fail to open {}", av1_file_name_.c_str());
  }
#endif

  return 0;
}

int AomAv1Encoder::Encode(
    const RawFrame& raw_frame,
    std::function<int(const EncodedFrame& encoded_frame)> on_encoded_image) {
#ifdef SAVE_RECEIVED_NV12_STREAM
  fwrite(raw_frame.Buffer(), 1, raw_frame.Size(), file_nv12_);
#endif

  size_t bytes = 0;
  if (!raw_frame.Buffer() ||
      !GetNv12FrameSize(raw_frame.Width(), raw_frame.Height(), &bytes) ||
      raw_frame.Size() < bytes) return -1;

  if (!frame_for_encode_ || raw_frame.Width() != frame_width_ ||
      raw_frame.Height() != frame_height_) {
    if (AOM_CODEC_OK !=
        ResetEncodeResolution(raw_frame.Width(), raw_frame.Height())) {
      LOG_ERROR("Reset encode resolution failed");
      return -1;
    }
  }

  const bool upper = EnableUpperLayer(target_bitrate_);
  if (upper_active_ != upper && !ConfigureLayers(target_bitrate_, upper))
    return -1;
  const uint32_t duration = kRtpTicksPerSecond / input_fps_;
  timestamp_ += duration;

  frame_for_encode_->planes[AOM_PLANE_Y] = (unsigned char*)(raw_frame.Buffer());
  frame_for_encode_->planes[AOM_PLANE_U] =
      (unsigned char*)(raw_frame.Buffer() +
                       raw_frame.Width() * raw_frame.Height());
  frame_for_encode_->planes[AOM_PLANE_V] = nullptr;
  frame_for_encode_->stride[AOM_PLANE_Y] = raw_frame.Width();
  frame_for_encode_->stride[AOM_PLANE_U] = raw_frame.Width();
  frame_for_encode_->stride[AOM_PLANE_V] = 0;

  if (raw_frame.IsDetailRepeat() &&
      (force_i_frame_.load() || seq_ % key_frame_interval_ == 0)) return 0;
  const bool key = force_i_frame_.exchange(false) ||
                   seq_ % key_frame_interval_ == 0;
  ++seq_;
  const auto mode = mode_.load();
  // Resume S1 at T0, referencing only the current S0 when its old reference
  // chain is unavailable. No decoder refresh or encoder rebuild is needed.
  const int tid = key || (upper && !upper_reference_) ? 0 : next_temporal_id_;
  temporal_unit_.clear();
  key_output_ = false;
  // libaom needs one call per configured spatial layer, even at zero rate.
  const int layers = mode == ScalabilityMode::kL2T2 ? 2 : 1;
  const int highest_sid = upper ? 1 : 0;
  int qp = -1;
  for (int sid = 0; sid < layers; ++sid) {
    if (!EncodeLayer(sid, tid, key, duration)) {
      force_i_frame_.store(true);
      upper_reference_ = false;
      return -1;
    }
    // An inactive S1 must not overwrite S0's quality measurement.
    if (sid == highest_sid &&
        aom_codec_control(&aom_av1_encoder_ctx_, AOME_GET_LAST_QUANTIZER_64,
                          &qp) != AOM_CODEC_OK)
      qp = -1;
  }
  if (temporal_unit_.empty()) return 0;
  upper_reference_ = upper;
  next_temporal_id_ = mode == ScalabilityMode::kL1T1 ? 0 : 1 - tid;

  // The native packetizer carries one complete temporal unit per timestamp.
  // Account for both spatial frames once and mark only the last packet.
  const bool half = layers == 2 && !upper;
  if (on_encoded_image) {
    EncodedFrame frame(temporal_unit_.data(), temporal_unit_.size(),
                       frame_width_, frame_height_);
    frame.SetFrameType(key_output_ ? VideoFrameType::kVideoFrameKey
                                   : VideoFrameType::kVideoFrameDelta);
    frame.SetLayers({mode, highest_sid, tid});
    frame.SetEncodedWidth(half ? VideoLayers::HalfSize(frame_width_) : frame_width_);
    frame.SetEncodedHeight(half ? VideoLayers::HalfSize(frame_height_) : frame_height_);
    frame.SetCapturedTimestamp(raw_frame.CapturedTimestamp());
    frame.SetEncodedTimestamp(clock_->CurrentTime());
    if (qp >= 0) frame.SetQp(qp, 0, 63, false);
    on_encoded_image(frame);
#ifdef SAVE_ENCODED_AV1_STREAM
    fwrite(frame.Buffer(), 1, frame.Size(), file_av1_);
#endif
  }
  return 0;
}

bool AomAv1Encoder::EnableUpperLayer(int kbps) const {
  if (mode_ != ScalabilityMode::kL2T2 || !allow_upper_layer_) return false;
  const int pixels = frame_width_ * frame_height_;
  const int recommended =
      config_.video_content_type == MiniRtcVideoContentTypeScreenContent
          ? video_bitrate::ScreenRates(pixels, input_fps_).recommended_bps
          : video_bitrate::RealtimeRate(pixels);
  // Leave a gap between activation and suspension to absorb BWE noise.
  return kbps * 1000 >= std::max(60000, recommended * (upper_active_ ? 3 : 4) / 10);
}

bool AomAv1Encoder::ConfigureLayers(int kbps, bool upper) {
  aom_svc_params_t svc{};
  svc.number_spatial_layers = mode_ == ScalabilityMode::kL2T2 ? 2 : 1;
  svc.number_temporal_layers = 2;
  svc.framerate_factor[0] = 2;
  svc.framerate_factor[1] = 1;
  // Spatial allocations are additive. Within each spatial layer libaom
  // expects *cumulative* rates for T0 (60%) and T0+T1 (100%).
  const int base_kbps = upper ? kbps / 3 : kbps;
  for (int sid = 0; sid < svc.number_spatial_layers; ++sid) {
    svc.scaling_factor_num[sid] = 1;
    svc.scaling_factor_den[sid] = svc.number_spatial_layers - sid;
    const int rate = sid == 0 ? base_kbps : kbps - base_kbps;
    for (int tid = 0; tid < 2; ++tid) {
      const int i = 2 * sid + tid;
      svc.min_quantizers[i] = aom_av1_encoder_config_.rc_min_quantizer;
      svc.max_quantizers[i] = aom_av1_encoder_config_.rc_max_quantizer;
      svc.layer_target_bitrate[i] = tid ? rate : (rate * 3 + 4) / 5;
    }
  }
  if (!SetEncoderControlParameters(AV1E_SET_SVC_PARAMS, &svc)) return false;
  if (!upper) upper_reference_ = false;
  upper_active_ = upper;
  return true;
}

bool AomAv1Encoder::EncodeLayer(int sid, int tid, bool key, uint32_t duration) {
  const bool active = sid == 0 || upper_active_;
  if (mode_ != ScalabilityMode::kL1T1) {
    aom_svc_layer_id_t id{sid, tid};
    aom_svc_ref_frame_config_t refs{};
    // WebRTC full SVC pattern. Slots 0/1 retain each spatial layer's T0.
    // Slot 2 carries S0T1 to S1T1 only. No later unit depends on T1.
    if (active) {
      if (!key && (sid == 0 || upper_reference_)) {
        refs.reference[0] = 1;  // LAST
        refs.ref_idx[0] = sid;
      }
      if (sid == 1) {
        refs.reference[3] = 1;  // GOLDEN
        refs.ref_idx[3] = tid == 0 ? 0 : 2;
      }
      if (tid == 0) refs.refresh[sid] = 1;
      else if (sid == 0 && upper_active_) refs.refresh[2] = 1;
    }
    if (!SetEncoderControlParameters(AV1E_SET_SVC_LAYER_ID, &id) ||
        !SetEncoderControlParameters(AV1E_SET_SVC_REF_FRAME_CONFIG, &refs))
      return false;
  }
  const int flags = key && sid == 0 ? AOM_EFLAG_FORCE_KF : 0;
  if (aom_codec_encode(&aom_av1_encoder_ctx_, frame_for_encode_, timestamp_,
                       duration, flags) != AOM_CODEC_OK) {
    LOG_ERROR("AV1 encode failed on S{}T{}: {}", sid, tid,
              aom_codec_error(&aom_av1_encoder_ctx_));
    return false;
  }
  const size_t start = temporal_unit_.size();
  aom_codec_iter_t iter = nullptr;
  while (const auto* pkt = aom_codec_get_cx_data(&aom_av1_encoder_ctx_, &iter)) {
    if (pkt->kind != AOM_CODEC_CX_FRAME_PKT || !pkt->data.frame.sz || !active)
      continue;
    if (sid == 0) key_output_ = (pkt->data.frame.flags & AOM_FRAME_IS_KEY) != 0;
    const auto* data = static_cast<const uint8_t*>(pkt->data.frame.buf);
    temporal_unit_.insert(temporal_unit_.end(), data, data + pkt->data.frame.sz);
  }
  return !active || temporal_unit_.size() > start || !disable_frame_dropping_;
}

int AomAv1Encoder::SetInputFrameRate(int frame_rate) {
  if (frame_rate <= 0) return -1;
  input_fps_ = std::min(frame_rate, config_.max_frame_rate);
  return 0;
}

int AomAv1Encoder::ForceIdr() {
  force_i_frame_ = true;
  return 0;
}

int AomAv1Encoder::SetTargetBitrate(int bitrate) {
  if (!inited_ || bitrate <= 0) {
    return -1;
  }
  const int clamped_bitrate =
      ClampEncoderTargetBitrate(bitrate, max_bitrate_);
  if (clamped_bitrate != bitrate) {
    LOG_WARN("AOM AV1 target bitrate clamped: requested={} max={}", bitrate,
             max_bitrate_);
  }
  const int target_bitrate_kbps = std::max(1, clamped_bitrate / 1000);
  aom_codec_enc_cfg_t updated_config = aom_av1_encoder_config_;
  updated_config.rc_target_bitrate = target_bitrate_kbps;
  updated_config.rc_overshoot_pct =
      EncoderOvershootPercent(clamped_bitrate, max_bitrate_);
  aom_codec_err_t error_code =
      aom_codec_enc_config_set(&aom_av1_encoder_ctx_, &updated_config);
  if (error_code != AOM_CODEC_OK) {
    LOG_ERROR("Set bitrate failed, return {}", (int)error_code);
    return -1;
  }

  if (mode_ != ScalabilityMode::kL1T1 &&
      !ConfigureLayers(target_bitrate_kbps, EnableUpperLayer(target_bitrate_kbps))) {
    aom_codec_enc_config_set(&aom_av1_encoder_ctx_, &aom_av1_encoder_config_);
    return -1;
  }
  target_bitrate_ = target_bitrate_kbps;
  aom_av1_encoder_config_ = updated_config;
  return 0;
}

int AomAv1Encoder::Release() {
  if (frame_for_encode_ != nullptr) {
    aom_img_free(frame_for_encode_);
    frame_for_encode_ = nullptr;
  }
  if (inited_) {
    if (aom_codec_destroy(&aom_av1_encoder_ctx_)) {
      return -1;
    }
    inited_ = false;
  }

  return 0;
}
}  // namespace minirtc
