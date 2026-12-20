#include "openh264_encoder.h"
#include "video_frame_rate.h"

#include <algorithm>
#include <chrono>

#include "libyuv.h"
#include "log.h"

// #define SAVE_RECEIVED_NV12_STREAM
// #define SAVE_ENCODED_H264_STREAM

namespace minirtc {

static void Nv12ToI420(unsigned char* Src_data, int src_width, int src_height,
                       unsigned char* Dst_data) {
  // NV12
  int NV12_Y_Size = src_width * src_height;

  // YUV420
  int I420_Y_Size = src_width * src_height;
  int I420_U_Size = (src_width >> 1) * (src_height >> 1);
  int I420_V_Size = I420_U_Size;

  // src: buffer address of Y channel and UV channel
  unsigned char* Y_data_Src = Src_data;
  unsigned char* UV_data_Src = Src_data + NV12_Y_Size;
  int src_stride_y = src_width;
  int src_stride_uv = src_width;

  // dst: buffer address of Y channel、U channel and V channel
  unsigned char* Y_data_Dst = Dst_data;
  unsigned char* U_data_Dst = Dst_data + I420_Y_Size;
  unsigned char* V_data_Dst = Dst_data + I420_Y_Size + I420_V_Size;
  int Dst_Stride_Y = src_width;
  int Dst_Stride_U = src_width >> 1;
  int Dst_Stride_V = Dst_Stride_U;

  libyuv::NV12ToI420(
      (const uint8_t*)Y_data_Src, src_stride_y, (const uint8_t*)UV_data_Src,
      src_stride_uv, (uint8_t*)Y_data_Dst, Dst_Stride_Y, (uint8_t*)U_data_Dst,
      Dst_Stride_U, (uint8_t*)V_data_Dst, Dst_Stride_V, src_width, src_height);
}

OpenH264Encoder::OpenH264Encoder(std::shared_ptr<SystemClock> clock)
    : clock_(clock) {}

OpenH264Encoder::~OpenH264Encoder() {
  if (encoded_frame_) {
    delete[] encoded_frame_;
    encoded_frame_ = nullptr;
  }

#ifdef SAVE_RECEIVED_NV12_STREAM
  if (file_nv12_) {
    fflush(file_nv12_);
    fclose(file_nv12_);
    file_nv12_ = nullptr;
  }
#endif

#ifdef SAVE_ENCODED_H264_STREAM
  if (file_h264_) {
    fflush(file_h264_);
    fclose(file_h264_);
    file_h264_ = nullptr;
  }
#endif

  if (yuv420p_frame_) {
    delete[] yuv420p_frame_;
    yuv420p_frame_ = nullptr;
  }

  Release();
}

int OpenH264Encoder::InitEncoderParams(int width, int height) {
  int ret = 0;

  if (!openh264_encoder_) {
    LOG_ERROR("Invalid openh264 encoder");
    return -1;
  }

  ret = openh264_encoder_->GetDefaultParams(&encoder_params_);
  encoder_params_.iUsageType =
      video_content_type_ == MiniRtcVideoContentTypeScreenContent
          ? SCREEN_CONTENT_REAL_TIME
          : CAMERA_VIDEO_REAL_TIME;

  encoder_params_.iPicWidth = width;
  encoder_params_.iPicHeight = height;
  encoder_params_.iTargetBitrate = target_bitrate_;
  // OpenH264's iMaxBitrate is a short-term peak limit. Keep the OpenH264 limit
  // unspecified and enforce the configured ceiling before SetTargetBitrate.
  encoder_params_.iMaxBitrate = UNSPECIFIED_BIT_RATE;
  encoder_params_.iRCMode = RC_BITRATE_MODE;
  // OpenH264 also disables AQ during validation for SCREEN_CONTENT_REAL_TIME.
  if (desktop_realtime_rate_control_) encoder_params_.bEnableAdaptiveQuant = false;
  encoder_params_.fMaxFrameRate = expected_fps_;
  encoder_params_.iComplexityMode =
      video_degradation_preference_ ==
              MiniRtcVideoDegradationPreferenceMaintainFrameRate
          ? LOW_COMPLEXITY
          : MEDIUM_COMPLEXITY;
  // Frame-rate priority lowers resolution before the encoder is allowed to
  // skip. Quality and balanced modes let rate control reduce temporal output
  // before spending more bandwidth on every captured frame.
  encoder_params_.bEnableFrameSkip =
      video_degradation_preference_ !=
      MiniRtcVideoDegradationPreferenceMaintainFrameRate;
  encoder_params_.uiIntraPeriod = key_frame_interval_;
  encoder_params_.eSpsPpsIdStrategy = SPS_LISTING;
  encoder_params_.uiMaxNalSize = max_payload_size_;
  encoder_params_.iMinQp = 18;
  encoder_params_.iMaxQp = 44;
  // Threading model: use auto.
  //  0: auto (dynamic imp. internal encoder)
  //  1: single thread (default value)
  // >1: number of threads
  encoder_params_.iMultipleThreadIdc =
      std::min((int)std::thread::hardware_concurrency() / 2, 8);
  // AVC stays on a single SSRC. L1T2 needs one reference buffer for T0.
  encoder_params_.iTemporalLayerNum = temporal_layers_;
  if (temporal_layers_ == 2) {
    encoder_params_.iNumRefFrame = 1;
    encoder_params_.bPrefixNalAddingCtrl = false;
  }
  encoder_params_.sSpatialLayers[0].iVideoWidth = encoder_params_.iPicWidth;
  encoder_params_.sSpatialLayers[0].iVideoHeight = encoder_params_.iPicHeight;
  encoder_params_.sSpatialLayers[0].fFrameRate = encoder_params_.fMaxFrameRate;
  encoder_params_.sSpatialLayers[0].iSpatialBitrate =
      encoder_params_.iTargetBitrate;
  encoder_params_.sSpatialLayers[0].iMaxSpatialBitrate =
      encoder_params_.iMaxBitrate;
  encoder_params_.sSpatialLayers[0].uiLevelIdc = max_fps_ > 60 ? LEVEL_UNKNOWN : LEVEL_5_2;

  // SingleNalUnit
  encoder_params_.sSpatialLayers[0].sSliceArgument.uiSliceNum = 0;
  encoder_params_.sSpatialLayers[0].sSliceArgument.uiSliceMode =
      SM_FIXEDSLCNUM_SLICE;  // enabled dynamic slicing for multi-thread
  // encoder_params_.sSpatialLayers[0].sSliceArgument.uiSliceSizeConstraint =
  //     static_cast<unsigned int>(max_payload_size_);

  return ret;
}

int OpenH264Encoder::ResetEncodeResolution(unsigned int width,
                                           unsigned int height) {
  const auto size = PrepareEncodeResolution(width, height);
  if (size.first != int(width) || size.second != int(height)) return -1;
  if (openh264_encoder_) {
    openh264_encoder_->Uninitialize();
    frame_width_ = frame_height_ = 0;
  } else {
    LOG_ERROR("Invalid openh264 encoder");
    return -1;
  }

  if (0 != InitEncoderParams(width, height)) {
    LOG_ERROR("Reset encoder params [{}x{}] failed", width, height);
    return -1;
  }

  if (0 != openh264_encoder_->InitializeExt(&encoder_params_)) {
    LOG_ERROR("Reset encoder resolution [{}x{}] failed", width, height);
    return -1;
  }

  // Restart the GOP so Encode() requests an IDR from the newly initialized
  // encoder, rather than relying on a request made against the old instance.
  frame_width_ = width;
  frame_height_ = height;
  seq_ = 0;

  return 0;
}

int OpenH264Encoder::Init(const MediaCodecConfig& config) {
  const auto [width, height] = PrepareEncodeResolution(config.init_width, config.init_height);
  if (width == 0) return -1;
  frame_width_ = width;
  frame_height_ = height;
  key_frame_interval_ = config.key_frame_interval;
  max_bitrate_ = config.max_bitrate;
  target_bitrate_ =
      ClampEncoderTargetBitrate(config.init_bitrate, max_bitrate_);
  max_payload_size_ = config.max_payload_size;
  expected_fps_ = max_fps_ = config.max_frame_rate;
  desktop_realtime_rate_control_ = config.UseDesktopRealtimeRateControl();
  video_content_type_ = config.video_content_type;
  video_degradation_preference_ = config.video_degradation_preference;
  temporal_layers_ = config.scalability_mode == ScalabilityMode::kL1T2 ? 2 : 1;

  // Create encoder.
  if (WelsCreateSVCEncoder(&openh264_encoder_) != 0) {
    LOG_ERROR("Failed to create OpenH264 encoder");
    return -1;
  }

  long ret = -1;
  int trace_level = WELS_LOG_QUIET;
  ret = openh264_encoder_->SetOption(ENCODER_OPTION_TRACE_LEVEL, &trace_level);
  if (ret != cmResultSuccess) {
    LOG_ERROR("Failed to set encoder trace level");
  }

  // Create encoder parameters based on the layer configuration.
  InitEncoderParams(frame_width_, frame_height_);

  ret = openh264_encoder_->InitializeExt(&encoder_params_);
  if (ret != cmResultSuccess && temporal_layers_ > 1) {
    LOG_WARN("OpenH264 rejected L1T2, retrying with a single layer");
    temporal_layers_ = 1;
    InitEncoderParams(frame_width_, frame_height_);
    ret = openh264_encoder_->InitializeExt(&encoder_params_);
  }
  if (ret != cmResultSuccess) {
    LOG_ERROR("Failed to initialize OpenH264 encoder");
    return -1;
  }

  video_format_ = EVideoFormatType::videoFormatI420;
  ret = openh264_encoder_->SetOption(ENCODER_OPTION_DATAFORMAT, &video_format_);
  if (ret != cmResultSuccess) {
    LOG_ERROR("Failed to set encoder data format");
    return -1;
  }

#ifdef SAVE_RECEIVED_NV12_STREAM
  nv12_file_name_ = "received_nv12_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  file_nv12_ = fopen(nv12_file_name_.c_str(), "w+b");
  if (!file_nv12_) {
    LOG_WARN("Fail to open {}", nv12_file_name_.c_str());
  }
#endif

#ifdef SAVE_ENCODED_H264_STREAM
  h264_file_name_ = "encoded_h264_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".h264";
  file_h264_ = fopen(h264_file_name_.c_str(), "w+b");
  if (!file_h264_) {
    LOG_WARN("Fail to open {}", h264_file_name_.c_str());
  }
#endif

  return 0;
}

int OpenH264Encoder::Encode(
    const RawFrame& raw_frame,
    std::function<int(const EncodedFrame& encoded_frame)> on_encoded_image) {
  if (!openh264_encoder_) {
    LOG_ERROR("Invalid openh264 encoder");
    return -1;
  }

#ifdef SAVE_RECEIVED_NV12_STREAM
  if (file_nv12_) {
    fwrite(raw_frame.Buffer(), 1, raw_frame.Size(), file_nv12_);
  }
#endif

  const size_t needed_yuv_size =
      static_cast<size_t>(raw_frame.Width()) * raw_frame.Height() * 3 / 2;
  if (!yuv420p_frame_ || yuv420p_frame_capacity_ < needed_yuv_size) {
    delete[] yuv420p_frame_;
    yuv420p_frame_capacity_ = needed_yuv_size;
    yuv420p_frame_ = new unsigned char[yuv420p_frame_capacity_];
  }

  if (!encoded_frame_) {
    encoded_frame_capacity_ =
        std::max(static_cast<size_t>(raw_frame.Size()), (size_t)1024);
    encoded_frame_ = new unsigned char[encoded_frame_capacity_];
  }

  if (raw_frame.Width() != frame_width_ ||
      raw_frame.Height() != frame_height_) {
    if (ResetEncodeResolution(raw_frame.Width(), raw_frame.Height()) != 0) {
      LOG_ERROR("Failed to reset encoder resolution to {}x{}",
                raw_frame.Width(), raw_frame.Height());
      return -1;
    }
  }

  Nv12ToI420((unsigned char*)raw_frame.Buffer(), raw_frame.Width(),
             raw_frame.Height(), yuv420p_frame_);

  if (raw_frame.IsDetailRepeat() && seq_ % key_frame_interval_ == 0) return 0;
  if (0 == seq_++ % key_frame_interval_) {
    if (ForceIdr() != 0) {
      LOG_ERROR("Failed to request OpenH264 IDR frame");
      return -1;
    }
  }

  raw_frame_ = {0};
  raw_frame_.iPicWidth = encoder_params_.iPicWidth;
  raw_frame_.iPicHeight = encoder_params_.iPicHeight;
  raw_frame_.iColorFormat = EVideoFormatType::videoFormatI420;
  // MiniRTC timestamps are microseconds; OpenH264 rate control expects ms.
  // Keep the original timestamp on EncodedFrame for RTP and latency tracking.
  raw_frame_.uiTimeStamp = raw_frame.CapturedTimestamp() / 1000;

  raw_frame_.iStride[0] = encoder_params_.iPicWidth;
  raw_frame_.iStride[1] = raw_frame_.iStride[2] =
      encoder_params_.iPicWidth >> 1;
  raw_frame_.pData[0] = (unsigned char*)yuv420p_frame_;
  raw_frame_.pData[1] = raw_frame_.pData[0] +
                        encoder_params_.iPicWidth * encoder_params_.iPicHeight;
  raw_frame_.pData[2] =
      raw_frame_.pData[1] +
      (encoder_params_.iPicWidth * encoder_params_.iPicHeight >> 2);

  SFrameBSInfo info;
  memset(&info, 0, sizeof(SFrameBSInfo));

  int enc_ret = openh264_encoder_->EncodeFrame(&raw_frame_, &info);
  if (enc_ret != 0) {
    LOG_ERROR("OpenH264 frame encoding failed, EncodeFrame returned {}",
              enc_ret);
    return -1;
  }

  const VideoFrameType frame_type =
      info.eFrameType == videoFrameTypeIDR ||
              info.eFrameType == videoFrameTypeI
          ? VideoFrameType::kVideoFrameKey
          : VideoFrameType::kVideoFrameDelta;

  if (info.eFrameType == videoFrameTypeSkip) {
    return 0;
  }

  // Read actual VCL output. Frame skips, IDRs and rate changes can all
  // invalidate an input-frame counter as a predictor of the temporal id.
  bool enhancement = temporal_layers_ == 2 &&
                     frame_type == VideoFrameType::kVideoFrameDelta;
  bool has_vcl = false;
  size_t required_capacity = 0;
  for (int layer = 0; layer < info.iLayerNum; ++layer) {
    const SLayerBSInfo& layerInfo = info.sLayerInfo[layer];
    if (layerInfo.uiLayerType == VIDEO_CODING_LAYER) {
      has_vcl = true;
      enhancement &= layerInfo.uiTemporalId == 1;
    }
    for (int nal = 0; nal < layerInfo.iNalCount; ++nal) {
      required_capacity += layerInfo.pNalLengthInByte[nal];
    }
  }

  if (required_capacity == 0) {
    return 0;
  }

  if (encoded_frame_capacity_ < required_capacity) {
    delete[] encoded_frame_;
    encoded_frame_capacity_ = required_capacity;
    encoded_frame_ = new unsigned char[encoded_frame_capacity_];
  }

  size_t encoded_frame_size = 0;
  for (int layer = 0; layer < info.iLayerNum; ++layer) {
    const SLayerBSInfo& layerInfo = info.sLayerInfo[layer];
    size_t layer_len = 0;
    for (int nal = 0; nal < layerInfo.iNalCount; ++nal) {
      layer_len += layerInfo.pNalLengthInByte[nal];
    }
    if (layer_len > 0 && layerInfo.pBsBuf) {
      memcpy(encoded_frame_ + encoded_frame_size, layerInfo.pBsBuf, layer_len);
      encoded_frame_size += layer_len;
    }
  }
  encoded_frame_size_ = encoded_frame_size;

  SEncoderStatistics encoder_statistics{};
  const bool has_qp =
      openh264_encoder_->GetOption(ENCODER_OPTION_GET_STATISTICS,
                                   &encoder_statistics) == cmResultSuccess;

  if (on_encoded_image && encoded_frame_size_ > 0) {
    EncodedFrame encoded_frame(encoded_frame_, encoded_frame_size_,
                               raw_frame_.iPicWidth, raw_frame_.iPicHeight);
    encoded_frame.SetFrameType(frame_type);
    if (temporal_layers_ == 2)
      encoded_frame.SetLayers({ScalabilityMode::kL1T2, 0,
                               has_vcl && enhancement ? 1 : 0});
    encoded_frame.SetEncodedWidth(raw_frame_.iPicWidth);
    encoded_frame.SetEncodedHeight(raw_frame_.iPicHeight);
    encoded_frame.SetCapturedTimestamp(raw_frame.CapturedTimestamp());
    encoded_frame.SetEncodedTimestamp(clock_->CurrentTime());
    if (has_qp) {
      encoded_frame.SetQp(static_cast<int>(encoder_statistics.uiAverageFrameQP),
                          0, 51, true);
    }
    on_encoded_image(encoded_frame);
#ifdef SAVE_ENCODED_H264_STREAM
    if (file_h264_) {
      fwrite(encoded_frame_, 1, encoded_frame_size_, file_h264_);
    }
#endif
  }

  return 0;
}

int OpenH264Encoder::ForceIdr() {
  if (openh264_encoder_) {
    return openh264_encoder_->ForceIntraFrame(true);
  }

  return 0;
}

int OpenH264Encoder::SetTargetBitrate(int bitrate) {
  if (!openh264_encoder_ || bitrate <= 0) {
    return -1;
  }

  const int new_target_bitrate =
      ClampEncoderTargetBitrate(bitrate, max_bitrate_);
  if (new_target_bitrate != bitrate) {
    LOG_WARN("OpenH264 target bitrate clamped: requested={} max={}", bitrate,
             max_bitrate_);
  }
  SBitrateInfo target_bitrate{};
  target_bitrate.iLayer = SPATIAL_LAYER_ALL;
  target_bitrate.iBitrate = new_target_bitrate;
  const int result = openh264_encoder_->SetOption(ENCODER_OPTION_BITRATE,
                                                   &target_bitrate);
  if (result != cmResultSuccess) {
    LOG_ERROR("Failed to set OpenH264 target bitrate: {}",
              new_target_bitrate);
    return result;
  }

  target_bitrate_ = new_target_bitrate;
  encoder_params_.iTargetBitrate = new_target_bitrate;
  encoder_params_.sSpatialLayers[0].iSpatialBitrate = new_target_bitrate;
  return 0;
}

int OpenH264Encoder::SetTargetFrameRate(int frame_rate) {
  const int result = SetExpectedFrameRate(frame_rate);
  if (result == cmResultSuccess) max_fps_ = frame_rate;
  return result;
}

int OpenH264Encoder::SetInputFrameRate(int frame_rate) {
  if (!SupportsInputFrameRateUpdates()) return -1;
  // Otherwise bitrate control divides the reduced budget by the capture
  // ceiling and skips frames a second time after admission has slowed.
  return SetExpectedFrameRate(std::min(frame_rate, max_fps_));
}

int OpenH264Encoder::SetExpectedFrameRate(int frame_rate) {
  if (!openh264_encoder_ || frame_rate < 1 || frame_rate > kMaxVideoFrameRate) return -1;
  if (frame_rate == expected_fps_) return 0;
  float fps = static_cast<float>(frame_rate);
  const int result =
      openh264_encoder_->SetOption(ENCODER_OPTION_FRAME_RATE, &fps);
  if (result != cmResultSuccess) return result;
  expected_fps_ = frame_rate;
  encoder_params_.fMaxFrameRate = fps;
  encoder_params_.sSpatialLayers[0].fFrameRate = fps;
  return 0;
}

int OpenH264Encoder::Release() {
  if (openh264_encoder_) {
    openh264_encoder_->Uninitialize();
    WelsDestroySVCEncoder(openh264_encoder_);
    openh264_encoder_ = nullptr;
  }

  return 0;
}
}  // namespace minirtc
