#include "aom_av1_encoder.h"

#include <chrono>
#include <cmath>

#include "log.h"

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
constexpr int kMinQindex = 58;  // Min qindex threshold for QP scaling.
constexpr int kMaxQindex = 80;  // Max qindex threshold for QP scaling.
constexpr int kBitDepth = 8;
constexpr int kLagInFrames = 0;  // No look ahead.
constexpr int kRtpTicksPerSecond = 90000;
constexpr double kMinimumFrameRate = 1.0;
}  // namespace

static aom_superblock_size_t GetSuperblockSize(int width, int height,
                                               int threads) {
  int resolution = width * height;
  if (threads >= 4 && resolution >= 960 * 540 && resolution < 1920 * 1080)
    return AOM_SUPERBLOCK_SIZE_64X64;
  else
    return AOM_SUPERBLOCK_SIZE_DYNAMIC;
}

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

int AomAv1Encoder::NumberOfThreads(int width, int height, int number_of_cores) {
  // Keep the number of encoder threads equal to the possible number of
  // column/row tiles, which is (1, 2, 4, 8). See comments below for
  // AV1E_SET_TILE_COLUMNS/ROWS.
  if (width * height > 1280 * 720 && number_of_cores > 8) {
    return 8;
  } else if (width * height >= 640 * 360 && number_of_cores > 4) {
    return 4;
  } else if (width * height >= 320 * 180 && number_of_cores > 2) {
    return 2;
  } else {
// Use 2 threads for low res on ARM.
#if defined(WEBRTC_ARCH_ARM) || defined(WEBRTC_ARCH_ARM64) || \
    defined(WEBRTC_ANDROID)
    if (width * height >= 320 * 180 && number_of_cores > 2) {
      return 2;
    }
#endif
    // 1 thread less than VGA.
    return 1;
  }
}

int AomAv1Encoder::GetCpuSpeed(int width, int height) {
  if (width * height <= 320 * 180)
    return 6;
  else if (width * height <= 640 * 360)
    return 7;
  else if (width * height <= 1280 * 720)
    return 8;
  else
    return 9;
}

int AomAv1Encoder::ResetEncodeResolution(unsigned int width,
                                         unsigned int height) {
  const auto size = PrepareEncodeResolution(width, height);
  if (size.first != int(width) || size.second != int(height)) return -1;
  // enc_config_set can succeed when the first frame at the new size would
  // exceed the sequence header. Only reconfigure in place within its bounds.
  if (inited_ && frame_for_encode_ && size.first <= config_.init_width &&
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
  if (Release() != 0 || Init(config) != 0) return -1;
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

  delete[] encoded_frame_;
  encoded_frame_ = nullptr;

  Release();
}

int AomAv1Encoder::Init(const MediaCodecConfig& config) {
  const auto [width, height] = PrepareEncodeResolution(config.init_width, config.init_height);
  if (width == 0) return -1;
  config_ = config;
  config_.init_width = width;
  config_.init_height = height;
  frame_width_ = width;
  frame_height_ = height;
  key_frame_interval_ = config.key_frame_interval;
  max_bitrate_ = config.max_bitrate;
  target_bitrate_ =
      ClampEncoderTargetBitrate(config.average_bitrate, max_bitrate_) / 1000;
  max_payload_size_ = config.max_payload_size;
  max_fps_ = config.max_frame_rate;
  disable_frame_dropping_ =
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
  aom_av1_encoder_config_.rc_max_quantizer = kQpMax;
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

  // if (aom_av1_encoder_config_.g_threads == 8) {
  //   // Values passed to AV1E_SET_TILE_ROWS and AV1E_SET_TILE_COLUMNS are
  //   log2()
  //   // based.
  //   // Use 4 tile columns x 2 tile rows for 8 threads.
  //   SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_TILE_ROWS, 4);
  //   SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_TILE_COLUMNS, 4);
  // } else if (aom_av1_encoder_config_.g_threads == 4) {
  //   // Use 2 tile columns x 2 tile rows for 4 threads.
  //   SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_TILE_ROWS, 2);
  //   SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_TILE_COLUMNS, 1);
  // } else {
  //   SET_ENCODER_PARAM_OR_RETURN_ERROR(
  //       AV1E_SET_TILE_COLUMNS,
  //       static_cast<int>(log2(aom_av1_encoder_config_.g_threads)));
  // }

  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_TILE_COLUMNS, cfg_.g_threads >>
  // 1); SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ROW_MT, 1);

  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_OBMC, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_NOISE_SENSITIVITY, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_WARPED_MOTION, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_GLOBAL_MOTION, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_REF_FRAME_MVS, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(
  //     AV1E_SET_SUPERBLOCK_SIZE,
  //     GetSuperblockSize(frame_width_, frame_height_,
  //                       aom_av1_encoder_config_.g_threads));
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_CFL_INTRA, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_SMOOTH_INTRA, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_ANGLE_DELTA, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_FILTER_INTRA, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_INTRA_DEFAULT_TX_ONLY, 1);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_DISABLE_TRELLIS_QUANT, 1);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_DIST_WTD_COMP, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_DIFF_WTD_COMP, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_DUAL_FILTER, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_INTERINTRA_COMP, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_INTERINTRA_WEDGE, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_INTRA_EDGE_FILTER, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_INTRABC, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_MASKED_COMP, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_PAETH_INTRA, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_QM, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_RECT_PARTITIONS, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_RESTORATION, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_SMOOTH_INTERINTRA, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_ENABLE_TX64, 0);
  // SET_ENCODER_PARAM_OR_RETURN_ERROR(AV1E_SET_MAX_REFERENCE_FRAMES, 3);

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
  av1_file_name_ = "encoded_h264_stream_" +
                   std::to_string(reinterpret_cast<uintptr_t>(this)) + ".ivf";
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
  if (raw_frame.IsDetailRepeat() &&
      (!frame_for_encode_ || raw_frame.Width() != frame_width_ ||
       raw_frame.Height() != frame_height_ || force_i_frame_.load() ||
       !key_frame_interval_ || seq_ % key_frame_interval_ == 0)) return 0;
#ifdef SAVE_RECEIVED_NV12_STREAM
  fwrite(raw_frame.Buffer(), 1, raw_frame.Size(), file_nv12_);
#endif

  aom_codec_err_t ret = AOM_CODEC_OK;

  if (!encoded_frame_) {
    encoded_frame_capacity_ = raw_frame.Size();
    encoded_frame_ = new uint8_t[encoded_frame_capacity_];
  }

  if (encoded_frame_capacity_ < raw_frame.Size()) {
    encoded_frame_capacity_ = raw_frame.Size();
    delete[] encoded_frame_;
    encoded_frame_ = new uint8_t[encoded_frame_capacity_];
  }

  if (!frame_for_encode_ || raw_frame.Width() != frame_width_ ||
      raw_frame.Height() != frame_height_) {
    if (AOM_CODEC_OK !=
        ResetEncodeResolution(raw_frame.Width(), raw_frame.Height())) {
      LOG_ERROR("Reset encode resolution failed");
      return -1;
    }
  }

  const uint32_t duration =
      (uint32_t)(kRtpTicksPerSecond / static_cast<float>(max_fps_));
  timestamp_ += duration;

  frame_for_encode_->planes[AOM_PLANE_Y] = (unsigned char*)(raw_frame.Buffer());
  frame_for_encode_->planes[AOM_PLANE_U] =
      (unsigned char*)(raw_frame.Buffer() +
                       raw_frame.Width() * raw_frame.Height());
  frame_for_encode_->planes[AOM_PLANE_V] = nullptr;
  frame_for_encode_->stride[AOM_PLANE_Y] = raw_frame.Width();
  frame_for_encode_->stride[AOM_PLANE_U] = raw_frame.Width();
  frame_for_encode_->stride[AOM_PLANE_V] = 0;

  const bool force_key_frame = !raw_frame.IsDetailRepeat() && force_i_frame_.exchange(false);
  if (0 == seq_++ % key_frame_interval_ || force_key_frame) {
    force_i_frame_flags_ = AOM_EFLAG_FORCE_KF;
  } else {
    force_i_frame_flags_ = 0;
  }

  // Encode a frame. The presentation timestamp `pts` should not use real
  // timestamps from frames or the wall clock, as that can cause the rate
  // controller to misbehave.
  ret = aom_codec_encode(&aom_av1_encoder_ctx_, frame_for_encode_, timestamp_,
                         duration, force_i_frame_flags_);
  if (ret != AOM_CODEC_OK) {
    if (force_key_frame) {
      force_i_frame_.store(true);
    }
    LOG_ERROR("Encode failed: {}, {}",
              aom_codec_error_detail(&aom_av1_encoder_ctx_),
              aom_codec_build_config());
    return -1;
  }

  aom_codec_iter_t iter = nullptr;
  while (const aom_codec_cx_pkt_t* pkt =
             aom_codec_get_cx_data(&aom_av1_encoder_ctx_, &iter)) {
    if (pkt->kind == AOM_CODEC_CX_FRAME_PKT && pkt->data.frame.sz > 0) {
      memcpy(encoded_frame_, pkt->data.frame.buf, pkt->data.frame.sz);
      encoded_frame_size_ = pkt->data.frame.sz;

      int qp = -1;
      const bool has_qp =
          aom_codec_control(&aom_av1_encoder_ctx_,
                            AOME_GET_LAST_QUANTIZER_64, &qp) == AOM_CODEC_OK;

      if (on_encoded_image) {
        EncodedFrame encoded_frame(encoded_frame_, encoded_frame_size_,
                                   raw_frame.Width(), raw_frame.Height());
        encoded_frame.SetFrameType(
            (pkt->data.frame.flags & AOM_FRAME_IS_KEY)
                ? VideoFrameType::kVideoFrameKey
                : VideoFrameType::kVideoFrameDelta);
        encoded_frame.SetEncodedWidth(raw_frame.Width());
        encoded_frame.SetEncodedHeight(raw_frame.Height());
        encoded_frame.SetCapturedTimestamp(raw_frame.CapturedTimestamp());
        encoded_frame.SetEncodedTimestamp(clock_->CurrentTime());
        if (has_qp) {
          encoded_frame.SetQp(qp, 0, 63, false, kQpMax);
        }
        on_encoded_image(encoded_frame);
#ifdef SAVE_ENCODED_AV1_STREAM
        fwrite(encoded_frame_, 1, encoded_frame_size_, file_av1_);
#endif
      }
    }
  }

  return 0;
}

int AomAv1Encoder::ForceIdr() {
  force_i_frame_ = true;
  return 0;
}

int AomAv1Encoder::SetTargetBitrate(int bitrate) {
  if (bitrate <= 0) {
    return -1;
  }
  const int clamped_bitrate =
      ClampEncoderTargetBitrate(bitrate, max_bitrate_);
  if (clamped_bitrate != bitrate) {
    LOG_WARN("AOM AV1 target bitrate clamped: requested={} max={}", bitrate,
             max_bitrate_);
  }
  const int target_bitrate_kbps = clamped_bitrate / 1000;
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
