#include "nvidia_video_encoder.h"

#include <algorithm>
#include <chrono>

#include "log.h"
#include "video_adaptation_policy.h"
#include "video_encoder_factory.h"
#ifdef _WIN32
#include "nv_encoder_d3d11.h"
#endif

// #define SAVE_RECEIVED_NV12_STREAM
// #define SAVE_ENCODED_H264_STREAM

namespace minirtc {
namespace {

bool IsRefreshPicture(const std::vector<uint8_t>& packet, bool hevc) {
  size_t start = 0, prefix = 0;
  while (h26x::FindStartCode(packet.data(), packet.size(), start, &start, &prefix)) {
    start += prefix;
    if (packet.size() - start < (hevc ? 3u : 2u)) return false;
    const int type = hevc ? (packet[start] >> 1) & 63 : packet[start] & 31;
    if (hevc && type <= 31) return type >= 16 && type <= 21;
    if (!hevc && type >= 1 && type <= 5) return type == 5;
  }
  return false;
}

void ConfigureDesktopBuffer(NV_ENC_RC_PARAMS& rc, bool balanced_hevc, uint32_t fps) {
  // Let slower HEVC cadence buy more bits per picture, leaving room for
  // headers and repairs within the 120 ms desktop admission deadline.
  unsigned divisor = balanced_hevc ? 16u : 6u;
  if (balanced_hevc && fps < VideoAdaptationPolicy::kBalancedMinimumFrameRate)
    divisor = std::max(10u, fps);
  rc.vbvBufferSize = std::max(1u, rc.averageBitRate / divisor);
  rc.vbvInitialDelay = rc.vbvBufferSize;
}

#ifdef _WIN32
// HEVC resize IDRs can overshoot their VBV on dense text. Target about
// half the queue deadline, with at least one frame at the admission rate.
bool ConfigureHevcUpgradeBuffer(NV_ENC_RC_PARAMS& rc, VideoCodecType codec,
                                const MediaCodecConfig& config, uint32_t fps) {
  if (codec != VideoCodecType::H265 || !config.UseDesktopRealtimeRateControl() ||
      config.video_degradation_preference != MiniRtcVideoDegradationPreferenceBalanced)
    return false;
  rc.vbvBufferSize = std::max(1u, rc.averageBitRate / std::clamp(fps, 10u, 16u));
  rc.vbvInitialDelay = rc.vbvBufferSize;
  return true;
}
#endif

// Only sampled at idle cadence. A change vetoes refinement before the first
// scroll after a pause. Never read back a GPU surface for this hint.
uint64_t IdleSignature(const RawFrame& frame) {
  const uint8_t* y = frame.Buffer();
  size_t stride = frame.Width();
  if (const auto* native = frame.NativeFrame()) {
    if (native->type != MiniRtcNativeVideoFrameCpuNv12)
      return reinterpret_cast<uintptr_t>(native->owner);
    y = native->payload.cpu_nv12.y_plane;
    stride = native->payload.cpu_nv12.y_stride;
  }
  uint64_t hash = 0;
  for (int row = 0; row < 18; ++row) {
    const auto* line = y + (row * frame.Height() / 18) * stride;
    for (int col = 0; col < 32; ++col)
      hash = hash * 131 + line[col * frame.Width() / 32];
  }
  return hash;
}

}  // namespace

NvidiaVideoEncoder::NvidiaVideoEncoder(std::shared_ptr<SystemClock> clock,
                                     VideoCodecType codec)
    : clock_(std::move(clock)),
      codec_(codec), codec_guid_(NvEncoderGuid(codec)) {}
NvidiaVideoEncoder::~NvidiaVideoEncoder() {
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

  if (nv12_data_) {
    free(nv12_data_);
    nv12_data_ = nullptr;
  }

  ReleaseEncoderResources();
}

void NvidiaVideoEncoder::ReleaseEncoderResources() {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
  last_upload_us_.store(-1, std::memory_order_relaxed);
#endif
  if (encoder_) {
    encoder_->DestroyEncoder();
    delete encoder_;
    encoder_ = nullptr;
#ifdef _WIN32
    directx_ = nullptr;
#endif
  }

  if (cuda_context_) {
    cuCtxDestroy_ld(cuda_context_);
    cuda_context_ = nullptr;
  }
}

int NvidiaVideoEncoder::Init(const MediaCodecConfig& config) {
  initial_config_ = config;
#ifdef _WIN32
  if (InitBackend(config, true) == 0) return 0;
#endif
  return InitBackend(config, false);
}

bool NvidiaVideoEncoder::UsesDesktopFrameBudget() const {
  return (codec_ == VideoCodecType::H264 || codec_ == VideoCodecType::H265) &&
         initial_config_.video_content_type == MiniRtcVideoContentTypeScreenContent;
}

bool NvidiaVideoEncoder::UsesBalancedDesktopHevc() const {
#ifdef _WIN32
  return codec_ == VideoCodecType::H265 &&
         initial_config_.UseDesktopRealtimeRateControl() &&
         initial_config_.video_degradation_preference ==
             MiniRtcVideoDegradationPreferenceBalanced &&
         initial_config_.max_frame_rate <= 60;
#else
  return false;
#endif
}

int NvidiaVideoEncoder::InitBackend(const MediaCodecConfig& config,
                                    bool use_directx, bool allow_layers) {
  // Keep the preset, rate control and VBV independent of the SVC opt-in.
  const bool balanced_hevc = UsesBalancedDesktopHevc();
  temporal_svc_ = false;
  frame_width_ = config.init_width;
  frame_height_ = config.init_height;
  key_frame_interval_ = config.key_frame_interval;
  max_bitrate_ = config.max_bitrate;
  average_bitrate_ = ClampEncoderTargetBitrate(
      config.average_bitrate, static_cast<int>(max_bitrate_));
  admission_fps_ = max_fps_ = config.max_frame_rate;
  max_delta_qp_ = kMotionDeltaQp;
  restore_desktop_buffer_ = false;
  last_input_ms_ = -1;
  idle_signature_.reset();
  // P2 preserves more scrolling text at a given AVC bitrate. Keep P1 for
  // high refresh rates, where even a small increase in encode time can
  // cause the capture queue to drop frames.
  const bool use_p2 = codec_ == VideoCodecType::H264 &&
                      config.UseDesktopRealtimeRateControl() && max_fps_ <= 60;
  const char* preset = balanced_hevc ? "P4" : use_p2 ? "P2" : "P1";
  preset_guid_ = balanced_hevc ? NV_ENC_PRESET_P4_GUID
                                  : use_p2 ? NV_ENC_PRESET_P2_GUID : NV_ENC_PRESET_P1_GUID;
  tuning_info_ = NV_ENC_TUNING_INFO::NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

  try {
    if (LoadNvEncodeApi() != 0) return -1;
#ifdef _WIN32
    const bool resizing = use_directx && directx_ != nullptr;
    const bool growing = resizing && !directx_->Fits(frame_width_, frame_height_);
    if (use_directx) {
      auto replacement = resizing
          ? directx_->Reopen(frame_width_, frame_height_)
          : NvEncoderD3D11::Create(frame_width_, frame_height_);
      if (resizing) ReleaseEncoderResources();
      directx_ = replacement.release();
      if (!directx_) return -1;
      encoder_ = directx_;
    } else
#endif
    {
      if (!CudaInitializer::Init()) return -1;
      int num_of_gpu = 0;
      if (cuDeviceGetCount_ld(&num_of_gpu) != CUDA_SUCCESS) return -1;
      if (index_of_gpu_ < 0 || index_of_gpu_ >= num_of_gpu) {
        LOG_ERROR("CUDA device {} unavailable ({} devices)", index_of_gpu_, num_of_gpu);
        return -1;
      }

      if (cuDeviceGet_ld(&cuda_device_, index_of_gpu_) != CUDA_SUCCESS) return -1;
      char device_name[80]{};
      cuDeviceGetName_ld(device_name, sizeof(device_name), cuda_device_);
      LOG_INFO("{} using [{}], preset {}, ultra-low latency", GetEncoderName(),
               device_name, preset);
      if (cuCtxCreate_ld(&cuda_context_, 0, cuda_device_) != CUDA_SUCCESS) return -1;

      encoder_ = new NvEncoderCuda(cuda_context_, frame_width_, frame_height_,
                                   buffer_format_, 0, false, false);
    }

    NV_ENC_INITIALIZE_PARAMS init_params = {NV_ENC_INITIALIZE_PARAMS_VER};
    NV_ENC_CONFIG encodeConfig = {NV_ENC_CONFIG_VER};
    init_params.encodeConfig = &encodeConfig;
    encoder_->CreateDefaultEncoderParams(&init_params, codec_guid_,
                                         preset_guid_, tuning_info_);

    const VideoResolutionLimits limits{
        encoder_->GetCapabilityValue(codec_guid_, NV_ENC_CAPS_WIDTH_MAX),
        encoder_->GetCapabilityValue(codec_guid_, NV_ENC_CAPS_HEIGHT_MAX)};
    const auto [width, height] =
        FitVideoResolution(config.init_width, config.init_height, 0, 0, limits);
    if (width == 0 || height == 0)
      NVENC_THROW_ERROR("Invalid NVENC resolution limits or input size",
                        NV_ENC_ERR_UNSUPPORTED_PARAM);
    resolution_limits_ = limits;
    frame_width_ = width;
    frame_height_ = height;
    // frame_width_min_ = encoder_->GetCapabilityValue(codec_guid_,
    //                                                 NV_ENC_CAPS_WIDTH_MIN);
    // frame_height_min_ = encoder_->GetCapabilityValue(codec_guid_,
    //                                                  NV_ENC_CAPS_HEIGHT_MIN);
    encode_level_max_ = encoder_->GetCapabilityValue(codec_guid_,
                                                     NV_ENC_CAPS_LEVEL_MAX);
    encode_level_min_ = encoder_->GetCapabilityValue(codec_guid_,
                                                     NV_ENC_CAPS_LEVEL_MIN);
    support_dynamic_resolution_ = encoder_->GetCapabilityValue(
        codec_guid_, NV_ENC_CAPS_SUPPORT_DYN_RES_CHANGE);
    support_dynamic_bitrate_ = encoder_->GetCapabilityValue(
        codec_guid_, NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE);

    init_params.darWidth = init_params.encodeWidth = frame_width_;
    init_params.darHeight = init_params.encodeHeight = frame_height_;
    init_params.frameRateNum = max_fps_;
    init_params.frameRateDen = 1;
    // must set max encode width and height otherwise will get crash when try to
    // reconfigure the resolution
    init_params.maxEncodeWidth = limits.max_width;
    init_params.maxEncodeHeight = limits.max_height;
#ifdef _WIN32
    if (directx_) {
      // NVENC reserves driver surfaces for this envelope, irrespective of the
      // size of the registered input texture. Grow it only for a larger source.
      init_params.maxEncodeWidth = frame_width_;
      init_params.maxEncodeHeight = frame_height_;
    }
#endif
    encodeConfig.gopLength = key_frame_interval_;
    encodeConfig.frameIntervalP = 1;
    encodeConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    // encodeConfig.rcParams.constQP.qpIntra = 20;
    // encodeConfig.rcParams.constQP.qpInterP = 23;
    // encodeConfig.rcParams.constQP.qpInterB = 25;
    const bool desktop = initial_config_.video_content_type ==
                         MiniRtcVideoContentTypeScreenContent;
    const bool realtime = initial_config_.UseDesktopRealtimeRateControl();
    if (desktop) {
      const bool single_pass = realtime && !balanced_hevc;
      encodeConfig.rcParams.multiPass = single_pass ? NV_ENC_MULTI_PASS_DISABLED
                                                   : NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
      LOG_INFO("{}: {} for desktop {}x{} at {} fps, preset {}", GetEncoderName(),
               single_pass ? "single-pass CBR" : "two-pass CBR (quarter resolution)",
               frame_width_, frame_height_, max_fps_, preset);
    }
    encodeConfig.rcParams.enableAQ = realtime ? 0 : 1;
    encodeConfig.rcParams.aqStrength = realtime ? 0 : 8;
    encodeConfig.rcParams.enableTemporalAQ = !realtime &&
        encoder_->GetCapabilityValue(codec_guid_, NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ) != 0;
    encodeConfig.rcParams.enableMinQP = 1;
    encodeConfig.rcParams.enableMaxQP = 1;
    encodeConfig.rcParams.minQP.qpIntra = 18;
    encodeConfig.rcParams.minQP.qpInterP = 20;
    encodeConfig.rcParams.minQP.qpInterB = 22;
    encodeConfig.rcParams.maxQP.qpIntra = 35;
    encodeConfig.rcParams.maxQP.qpInterP = 37;
    encodeConfig.rcParams.maxQP.qpInterB = 40;

    encodeConfig.rcParams.averageBitRate = average_bitrate_;
    encodeConfig.rcParams.vbvBufferSize = 0;
    encodeConfig.rcParams.maxBitRate = average_bitrate_;
    encodeConfig.rcParams.vbvInitialDelay = 0;
    if (UsesDesktopFrameBudget()) {
      // At 4K the normal 35/37 caps force even CBR to spend hundreds of
      // milliseconds on a single refresh or scroll. Allow transient higher
      // QP, retaining a quality bound while subsequent deltas refine text.
      encodeConfig.rcParams.maxQP.qpIntra = codec_ == VideoCodecType::H264 ? 44 : 45;
      encodeConfig.rcParams.maxQP.qpInterP = max_delta_qp_;
      ConfigureDesktopBuffer(encodeConfig.rcParams, balanced_hevc, max_fps_);
#ifdef _WIN32
      // Leave room for headers and other streams within the 120 ms pacer
      // deadline. The next rate update restores the regular desktop VBV.
      if (resizing) {
        auto& rc = encodeConfig.rcParams;
        restore_desktop_buffer_ = growing &&
            ConfigureHevcUpgradeBuffer(rc, codec_, initial_config_, max_fps_);
        if (!restore_desktop_buffer_) {
          rc.vbvBufferSize = std::max(1u, rc.averageBitRate / 10);
          rc.vbvInitialDelay = rc.vbvBufferSize;
        }
      }
#endif
    }
    encodeConfig.rcParams.enableLookahead = 0;
    // SDK 13 exposes SVC separately for each codec. The two newer codecs
    // store the maximum as a zero-based index, unlike H.264.
    temporal_svc_ = allow_layers && config.scalability_mode != ScalabilityMode::kL1T1 &&
        encoder_->GetCapabilityValue(codec_guid_, NV_ENC_CAPS_SUPPORT_TEMPORAL_SVC) &&
        encoder_->GetCapabilityValue(codec_guid_, NV_ENC_CAPS_NUM_MAX_TEMPORAL_LAYERS) >= 2;
    temporal_layers_.Reset(codec_, temporal_svc_ ? config.scalability_mode : ScalabilityMode::kL1T1);
    if (codec_ == VideoCodecType::AV1) {
      // Bound the sequence's advertised maximum dimensions and level to this
      // stream. A resize creates a new sequence and starts with a key frame.
      init_params.maxEncodeWidth = frame_width_;
      init_params.maxEncodeHeight = frame_height_;
      const auto& level = config.av1_level;
      max_fps_ = level.FrameRate(frame_width_, frame_height_, max_fps_);
      init_params.frameRateNum = max_fps_;
      auto& av1 = encodeConfig.encodeCodecConfig.av1Config;
      encodeConfig.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
      av1.chromaFormatIDC = 1;
      av1.inputBitDepth = av1.outputBitDepth = NV_ENC_BIT_DEPTH_8;
      if (temporal_svc_) {
        av1.enableTemporalSVC = 1;
        av1.numTemporalLayers = 2;
        av1.maxTemporalLayersMinus1 = 1;
      }
      av1.outputAnnexBFormat = 0;
      av1.disableSeqHdr = 0;
      av1.repeatSeqHdr = 1;
      av1.idrPeriod = encodeConfig.gopLength;
      av1.tier = NV_ENC_TIER_AV1_0;
      av1.level = level.number ? level.Index() : NV_ENC_LEVEL_AV1_AUTOSELECT;
      encodeConfig.rcParams.enableMinQP = encodeConfig.rcParams.enableMaxQP = 0;
      av1_sequence_ = {};
    } else if (codec_ == VideoCodecType::H265) {
      auto& hevc = encodeConfig.encodeCodecConfig.hevcConfig;
      encodeConfig.profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;
      hevc.chromaFormatIDC = 1;
      hevc.inputBitDepth = hevc.outputBitDepth = NV_ENC_BIT_DEPTH_8;
      if (temporal_svc_) {
        hevc.enableTemporalSVC = 1;
        hevc.numTemporalLayers = 2;
        hevc.maxTemporalLayersMinus1 = 1;
      }
      hevc.idrPeriod = encodeConfig.gopLength;
      hevc.disableSPSPPS = 0;
      hevc.repeatSPSPPS = 1;
      hevc.outputAUD = 1;
    } else {
      auto& h264 = encodeConfig.encodeCodecConfig.h264Config;
      h264.chromaFormatIDC = 1;
      h264.inputBitDepth = h264.outputBitDepth = NV_ENC_BIT_DEPTH_8;
      if (temporal_svc_) {
        h264.enableTemporalSVC = 1;
        h264.disableSVCPrefixNalu = 1;
        h264.numTemporalLayers = h264.maxTemporalLayers = 2;
        // Ampere with API 13 rejects even two temporal layers with fewer
        // than four DPB slots, including the ultra-low-latency default.
        h264.maxNumRefFrames = std::max(h264.maxNumRefFrames, 4u);
      }
      h264.idrPeriod = encodeConfig.gopLength;
      h264.level = max_fps_ > 60 ? NV_ENC_LEVEL_AUTOSELECT : NV_ENC_LEVEL_H264_52;
      h264.disableSPSPPS = 0;
      h264.repeatSPSPPS = 1;
    }

    encoder_->CreateEncoder(&init_params);
  } catch (const NVENCException& exception) {
    if (temporal_svc_) {
      LOG_WARN("NVENC rejected temporal coding, retrying without it: {}", exception.what());
      ReleaseEncoderResources();
      return InitBackend(config, use_directx, false);
    }
    LOG_ERROR("NVENC encoder init failed, status=[{}]: {}",
              static_cast<int>(exception.getErrorCode()), exception.what());
    ReleaseEncoderResources();
    return -1;
  } catch (const std::exception& exception) {
    LOG_ERROR("NVENC encoder init failed: {}", exception.what());
    ReleaseEncoderResources();
    return -1;
  } catch (...) {
    LOG_ERROR("NVENC encoder init failed with an unknown exception");
    ReleaseEncoderResources();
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

int NvidiaVideoEncoder::Encode(
    const RawFrame& raw_frame,
    std::function<int(const EncodedFrame& encoded_frame)> on_encoded_image) {
  // The encode queue owns backend transitions. Only complete, initialized
  // replacements are published to the statistics reader.
  if (const auto* native = raw_frame.NativeFrame();
      native && !SupportsNativeFrameInput(native->type)) {
    RawFrame cpu(*native);
    cpu.SetCapturedTimestamp(raw_frame.CapturedTimestamp());
    cpu.SetDetailRepeat(raw_frame.IsDetailRepeat());
    if (!cpu.MaterializeNativeFrame()) return -1;
    return Encode(cpu, std::move(on_encoded_image));
  }
  if (encoder_) {
#ifdef _WIN32
    struct ReleaseTexture {
      NvEncoderD3D11*& encoder;
      ~ReleaseTexture() { if (encoder) encoder->Finish(); }
    } release_texture{directx_};
    const bool was_directx = directx_ != nullptr;
#endif
    try {
      return EncodeHardware(raw_frame, on_encoded_image);
    } catch (const NVENCException& error) {
      LOG_WARN("NVENC failed while encoding {}x{}: {}", raw_frame.Width(),
               raw_frame.Height(), error.what());
#ifdef _WIN32
      const auto config = CurrentConfig(raw_frame.Width(), raw_frame.Height());
      ReleaseEncoderResources();
      seq_ = 0;
      next_frame_is_key_ = true;
      if (was_directx && InitBackend(config, false) == 0)
        return Encode(raw_frame, std::move(on_encoded_image));
#else
      if (codec_ != VideoCodecType::AV1) return -1;
      ReleaseEncoderResources();
#endif
    }
  }
  if (!fallback_) {
    const auto config = CurrentConfig(raw_frame.Width(), raw_frame.Height());
#ifdef _WIN32
    if (clock_->CurrentTimeMs() < retry_backend_at_ms_) return -1;
    std::shared_ptr<MediaCodec> replacement =
        VideoEncoderFactory::CreateWindowsFallbackEncoder(clock_, config, codec_);
    if (!replacement) {
      // A device reset can temporarily take down both NVENC and Media Foundation.
      const bool retry_hardware = retry_backend_at_ms_ != 0;
      retry_backend_at_ms_ = clock_->CurrentTimeMs() + 1000;
      if (retry_hardware && Init(config) == 0)
        return Encode(raw_frame, std::move(on_encoded_image));
      return -1;
    }
#else
    if (codec_ != VideoCodecType::AV1) return -1;
    std::shared_ptr<MediaCodec> replacement =
        VideoEncoderFactory::CreateInitializedVideoEncoder(clock_, config, false, codec_);
    if (!replacement) return -1;
#endif
    LOG_WARN("NVENC unavailable; continuing with {}",
             replacement->GetEncoderName());
    std::atomic_store(&fallback_, std::move(replacement));
    const auto size = fallback_->PrepareEncodeResolution(raw_frame.Width(), raw_frame.Height());
    if (size.first != int(raw_frame.Width()) || size.second != int(raw_frame.Height()))
      return -1;  // The next input is scaled for the replacement backend.
    // Re-enter to materialize the failed hardware input for the new encoder.
    return Encode(raw_frame, std::move(on_encoded_image));
  }
  return fallback_->Encode(raw_frame, std::move(on_encoded_image));
}

int NvidiaVideoEncoder::EncodeHardware(
    const RawFrame& raw_frame,
    const std::function<int(const EncodedFrame&)>& on_encoded_image,
    bool retry_idr) {

#ifdef SAVE_RECEIVED_NV12_STREAM
  if (const auto* native = raw_frame.NativeFrame()) {
    std::vector<uint8_t> packed(raw_frame.Size());
    if (native->copy_to_nv12(native->owner, packed.data(), packed.size()) == 0)
      fwrite(packed.data(), 1, packed.size(), file_nv12_);
  } else {
    fwrite(raw_frame.Buffer(), 1, raw_frame.Size(), file_nv12_);
  }
#endif

  if (raw_frame.Width() != frame_width_ ||
      raw_frame.Height() != frame_height_) {
    if (ResetEncodeResolution(raw_frame.Width(), raw_frame.Height()) != 0) return -1;
  }

  const bool key_frame = next_frame_is_key_ || seq_ % key_frame_interval_ == 0;
  if (key_frame && raw_frame.IsDetailRepeat()) return 0;
  if (UsesDesktopFrameBudget()) UpdateDesktopDetail(raw_frame, key_frame);
  const VideoFrameType frame_type =
      key_frame ? VideoFrameType::kVideoFrameKey : VideoFrameType::kVideoFrameDelta;

#ifdef SHOW_SUBMODULE_TIME_COST
  auto start = std::chrono::steady_clock::now();
#endif

  const MiniRtcNativeVideoFrame* native_frame = raw_frame.NativeFrame();
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
  using StageClock = std::chrono::steady_clock;
  const bool sample_timings = get_logger()->should_log(spdlog::level::debug);
  const auto upload_start = sample_timings ? StageClock::now() : StageClock::time_point{};
#endif
#ifdef _WIN32
  if (directx_) {
    // An unreadable capture surface is a dropped input, not a failed encoder.
    if (!directx_->Prepare(raw_frame)) return -1;
  } else
#endif
  {
    const NvEncInputFrame* encoder_inputframe = encoder_->GetNextInputFrame();
    if (native_frame && native_frame->type == MiniRtcNativeVideoFrameCpuNv12) {
      const auto& nv12 = native_frame->payload.cpu_nv12;
      NvEncoderCuda::CopyHostNv12PlanesToDeviceFrame(
          cuda_context_, nv12.y_plane, nv12.y_stride, nv12.uv_plane,
          nv12.uv_stride,
          reinterpret_cast<CUdeviceptr>(encoder_inputframe->inputPtr),
          encoder_inputframe->pitch, encoder_->GetEncodeWidth(),
          encoder_->GetEncodeHeight(), encoder_inputframe->chromaOffsets);
    } else {
      NvEncoderCuda::CopyToDeviceFrame(
          cuda_context_,
          (void*)raw_frame.Buffer(),  // NOLINT
          0, reinterpret_cast<CUdeviceptr>(encoder_inputframe->inputPtr),
          encoder_inputframe->pitch, encoder_->GetEncodeWidth(),
          encoder_->GetEncodeHeight(), CU_MEMORYTYPE_HOST,
          encoder_inputframe->bufferFormat, encoder_inputframe->chromaOffsets,
          encoder_inputframe->numChromaPlanes);
    }
  }
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
  const auto submit_start = sample_timings ? StageClock::now() : StageClock::time_point{};
#endif
  NV_ENC_PIC_PARAMS picture{};
  if (key_frame)
    picture.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
  encoder_->EncodeFrame(encoded_packets_, &picture, &encoded_packet_qps_);
#ifdef _WIN32
  if (directx_) directx_->Finish();
#endif
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
  if (sample_timings) {
    const auto submit_end = StageClock::now();
    last_upload_us_.store(std::chrono::duration_cast<std::chrono::microseconds>(
                              submit_start - upload_start).count(), std::memory_order_relaxed);
    last_submit_us_.store(std::chrono::duration_cast<std::chrono::microseconds>(
                              submit_end - submit_start).count(), std::memory_order_relaxed);
  } else {
    last_upload_us_.store(-1, std::memory_order_relaxed);
  }
#endif

  if (encoded_packets_.size() < 1) {
    return -1;
  }

  ++seq_;
  next_frame_is_key_ = false;
  for (size_t packet_index = 0; packet_index < encoded_packets_.size();
       ++packet_index) {
    const auto& packet = encoded_packets_[packet_index];
    auto packet_type = frame_type;
    bool av1_disposable = false;
    if (codec_ == VideoCodecType::AV1) {
      Av1TemporalUnit unit;
      if (!ReadAv1TemporalUnit(packet.data(), packet.size(), av1_sequence_, unit) ||
          !unit.has_picture ||
          (unit.key_frame && !unit.has_sequence) ||
          (unit.has_sequence && !initial_config_.av1_level.Allows(
              av1_sequence_.level_index, av1_sequence_.high_tier)))
        NVENC_THROW_ERROR("Invalid AV1 temporal unit or level", NV_ENC_ERR_GENERIC);
      packet_type = unit.key_frame ? kVideoFrameKey : kVideoFrameDelta;
      av1_disposable = unit.disposable;
    } else if (temporal_svc_) {
      packet_type = IsRefreshPicture(packet, codec_ == VideoCodecType::H265)
                        ? kVideoFrameKey : kVideoFrameDelta;
    }
    // On an enhancement slot the driver may defer a forced keyframe to
    // the following base slot. Retry the same capture before publishing it.
    if (key_frame && packet_type != kVideoFrameKey) {
      next_frame_is_key_ = true;
      if (!temporal_svc_ || !retry_idr || encoded_packets_.size() != 1)
        NVENC_THROW_ERROR("NVENC did not produce the requested keyframe", NV_ENC_ERR_GENERIC);
      return EncodeHardware(raw_frame, on_encoded_image, false);
    }
    if (on_encoded_image) {
      EncodedFrame encoded_frame(packet.data(), packet.size(),
                                 encoder_->GetEncodeWidth(),
                                 encoder_->GetEncodeHeight());

      encoded_frame.SetFrameType(packet_type);
      temporal_layers_.Annotate(encoded_frame, av1_disposable);
      encoded_frame.SetEncodedWidth(encoder_->GetEncodeWidth());
      encoded_frame.SetEncodedHeight(encoder_->GetEncodeHeight());
      encoded_frame.SetCapturedTimestamp(raw_frame.CapturedTimestamp());
      encoded_frame.SetEncodedTimestamp(clock_->CurrentTime());
      if (codec_ != VideoCodecType::AV1 && packet_index < encoded_packet_qps_.size()) {
        encoded_frame.SetQp(static_cast<int>(encoded_packet_qps_[packet_index]),
                            0, 51, true);
      }
      on_encoded_image(encoded_frame);
#ifdef SAVE_ENCODED_H264_STREAM
      fwrite((unsigned char*)packet.data(), 1, packet.size(), file_h264_);
#endif
    }
  }

#ifdef SHOW_SUBMODULE_TIME_COST
  auto encode_time_cost = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
  LOG_DEBUG("Encode time cost {}ms", encode_time_cost);
#endif

  return 0;
}

int NvidiaVideoEncoder::ForceIdr() {
  if (fallback_) return fallback_->ForceIdr();
  next_frame_is_key_ = true;

  return 0;
}

int NvidiaVideoEncoder::SetTargetBitrate(int bitrate) {
  if (fallback_) return fallback_->SetTargetBitrate(bitrate);
  if (!encoder_ || bitrate <= 0) {
    return -1;
  }

  const int target_bitrate =
      ClampEncoderTargetBitrate(bitrate, static_cast<int>(max_bitrate_));
  if (target_bitrate != bitrate) {
    LOG_WARN("NVENC target bitrate clamped: requested={} max={}", bitrate,
             max_bitrate_);
  }
  return ReconfigureRate(target_bitrate, max_fps_, max_delta_qp_);
}

void NvidiaVideoEncoder::UpdateDesktopDetail(const RawFrame& frame, bool key_frame) {
  const int64_t now_ms = clock_->CurrentTimeMs();
  const int64_t interval_ms = now_ms - last_input_ms_;
  const bool can_refine = !key_frame && last_input_ms_ >= 0 &&
      average_bitrate_ >= MINIRTC_MIN_BITRATE && !encoded_packets_.empty();
  uint32_t fps = admission_fps_;
  uint32_t qp = kMotionDeltaQp;
  if (can_refine && codec_ == VideoCodecType::H264 &&
      initial_config_.video_degradation_preference ==
          MiniRtcVideoDegradationPreferenceMaintainResolution &&
      interval_ms >= 65) {
    // A console can update at 8-15 Hz without ever becoming idle. Budget
    // at most 100 ms of media per update, in two steps to absorb jitter.
    // This changes NVENC's bit allocation, not capture or frame admission.
    const uint32_t budget_fps = interval_ms >= 100 ? 10 : 15;
    fps = std::min(fps, budget_fps);
    // Help coarse text recover after a small delta. Release the cap once
    // detail returns so the next large change can still compress freely.
    if (!encoded_packet_qps_.empty() && encoded_packet_qps_.back() >= 40 &&
        encoded_packets_.back().size() <= average_bitrate_ / (8 * budget_fps))
      qp = 40;
  }
  if (can_refine && frame.IsDetailRepeat() &&
      initial_config_.UseDesktopRealtimeRateControl() &&
      initial_config_.video_degradation_preference ==
          MiniRtcVideoDegradationPreferenceBalanced) {
    // The transport has verified both silence and spare capacity. Restore
    // motion settings on the very next real capture.
    fps = std::min(fps, 15u);
    qp = codec_ == VideoCodecType::H264 ? 40 : 38;
    idle_signature_.reset();
  } else if (can_refine && interval_ms >= 500) {
    // A static screen gets only one repeat per second. Verify it is
    // unchanged before spending more bits on the next repeat.
    const uint64_t signature = IdleSignature(frame);
    if (idle_signature_ == signature) {
      qp = max_delta_qp_;
      // Allow another step after spending at most 1/15 s of media.
      if (encoded_packets_.back().size() <= average_bitrate_ / (8 * 15))
        qp = std::max(36u, qp - 2);
    }
    idle_signature_ = signature;
  } else {
    idle_signature_.reset();
  }
  last_input_ms_ = now_ms;
  if (fps != max_fps_ || qp != max_delta_qp_ ||
      (restore_desktop_buffer_ && !key_frame))
    ReconfigureRate(average_bitrate_, fps, qp);
}

int NvidiaVideoEncoder::ReconfigureRate(uint32_t bitrate, uint32_t fps,
                                        uint32_t max_delta_qp) {
  NV_ENC_RECONFIGURE_PARAMS reconfig_params;
  memset(&reconfig_params, 0, sizeof(reconfig_params));
  reconfig_params.version = NV_ENC_RECONFIGURE_PARAMS_VER;
  NV_ENC_INITIALIZE_PARAMS init_params;
  NV_ENC_CONFIG encode_config = {NV_ENC_CONFIG_VER};
  init_params.encodeConfig = &encode_config;
  encoder_->GetInitializeParams(&init_params);
  init_params.frameRateDen = 1;
  init_params.frameRateNum = fps;
  encode_config.rcParams.averageBitRate = bitrate;
  encode_config.rcParams.maxBitRate = bitrate;
  if (UsesDesktopFrameBudget()) {
    encode_config.rcParams.maxQP.qpInterP = max_delta_qp;
    ConfigureDesktopBuffer(encode_config.rcParams, UsesBalancedDesktopHevc(), fps);
  }
  reconfig_params.reInitEncodeParams = init_params;
  reconfig_params.forceIDR = 0;
  try {
    if (!encoder_->Reconfigure(&reconfig_params)) return -1;
    average_bitrate_ = bitrate;
    max_fps_ = fps;
    max_delta_qp_ = max_delta_qp;
    restore_desktop_buffer_ = false;
    return 0;
  } catch (const NVENCException& error) {
    LOG_WARN("NVENC rate reconfiguration failed: {}", error.what());
    return -1;
  }
}

bool NvidiaVideoEncoder::SupportsInputFrameRateUpdates() const {
  return fallback_ ? fallback_->SupportsInputFrameRateUpdates() : UsesDesktopFrameBudget();
}

bool NvidiaVideoEncoder::PrefersAdmissionFrameRate() const {
  return fallback_ ? fallback_->PrefersAdmissionFrameRate() : UsesDesktopFrameBudget();
}

int NvidiaVideoEncoder::SetInputFrameRate(int fps) {
  if (fallback_) return fallback_->SetInputFrameRate(fps);
  if (!encoder_ || !UsesDesktopFrameBudget() || fps <= 0) return -1;
  // The transport passes the admission ceiling, not the measured idle
  // rate. Keep the per-picture budget aligned even below balanced cadence.
  const uint32_t rate = std::min(initial_config_.max_frame_rate,
      std::max(VideoAdaptationPolicy::kFrameRates.front(), fps));
  if (rate == admission_fps_) return 0;
  if (rate != max_fps_ && ReconfigureRate(average_bitrate_, rate, max_delta_qp_) != 0)
    return -1;
  admission_fps_ = rate;
  return 0;
}

int NvidiaVideoEncoder::DesktopDeltaFrameRate(int media_bps) const {
  // The transport checks screen content and path health before calling.
  // Read only immutable codec state and the published fallback here.
  if (std::atomic_load(&fallback_)) return 0;
  // Reserve more bits for scrolling text in AVC. At 30 updates/s the
  // nominal delta budgets are 1.8 Mbps for AVC and 1.2 Mbps for HEVC.
  if (codec_ == VideoCodecType::H264) return std::min(30, media_bps / 60000);
  if (codec_ == VideoCodecType::H265) return std::min(30, media_bps / 40000);
  return 0;
}

#ifdef _WIN32
int NvidiaVideoEncoder::SetTargetFrameRate(int fps) {
  return fallback_ ? fallback_->SetTargetFrameRate(fps) : -1;
}
#endif

MediaCodecConfig NvidiaVideoEncoder::CurrentConfig(unsigned width, unsigned height) const {
  auto config = initial_config_;
  config.init_width = width;
  config.init_height = height;
  config.init_bitrate = config.average_bitrate = average_bitrate_;
  return config;
}

int NvidiaVideoEncoder::ResetEncodeResolution(unsigned int width,
                                              unsigned int height) {
  if (!encoder_) {
    return -1;
  }

  if (width > static_cast<unsigned>(resolution_limits_.max_width) ||
      height > static_cast<unsigned>(resolution_limits_.max_height)) {
    LOG_ERROR(
        "Target resolution is too large for this hardware encoder, which "
        "[{}x{}] and support max resolution is [{}x{}]",
        width, height, resolution_limits_.max_width, resolution_limits_.max_height);
    NVENC_THROW_ERROR("Requested resolution exceeds NVENC capabilities",
                      NV_ENC_ERR_UNSUPPORTED_PARAM);
  }

  if (codec_ == VideoCodecType::AV1) {
    auto config = CurrentConfig(width, height);
    ReleaseEncoderResources();
    if (Init(config) != 0)
      NVENC_THROW_ERROR("Could not restart AV1 encoder after resize", NV_ENC_ERR_ENCODER_NOT_INITIALIZED);
    seq_ = 0;
    next_frame_is_key_ = true;
    return 0;
  }
#ifdef _WIN32
  if (directx_ && (!support_dynamic_resolution_ || !directx_->Fits(width, height))) {
    auto config = CurrentConfig(width, height);
    // Admission has already published the trial cadence before Encode().
    // Preserve it across the reopen until the next rate update.
    if (UsesDesktopFrameBudget()) config.max_frame_rate = admission_fps_;
    if (InitBackend(config, true) != 0)
      NVENC_THROW_ERROR("Could not reopen Direct3D encoder at the requested size",
                        NV_ENC_ERR_ENCODER_NOT_INITIALIZED);
    seq_ = 0;
    next_frame_is_key_ = true;
    return 0;
  }
#endif

  if (!support_dynamic_resolution_)
    NVENC_THROW_ERROR("NVENC does not support dynamic resolution", NV_ENC_ERR_UNSUPPORTED_PARAM);
  NV_ENC_RECONFIGURE_PARAMS reconfig_params;
  memset(&reconfig_params, 0, sizeof(reconfig_params));
  reconfig_params.version = NV_ENC_RECONFIGURE_PARAMS_VER;
  NV_ENC_INITIALIZE_PARAMS init_params = {NV_ENC_INITIALIZE_PARAMS_VER};
  NV_ENC_CONFIG encode_config = {NV_ENC_CONFIG_VER};
  init_params.encodeConfig = &encode_config;
  encoder_->GetInitializeParams(&init_params);

#ifdef _WIN32
  // A smaller picture can grow back inside an existing D3D11 allocation.
  // It needs the same refresh budget as a newly opened session.
  if (directx_ && (width > frame_width_ || height > frame_height_) &&
      ConfigureHevcUpgradeBuffer(encode_config.rcParams, codec_, initial_config_, max_fps_)) {
    reconfig_params.resetEncoder = 1;
    restore_desktop_buffer_ = true;
  }
#endif
  reconfig_params.reInitEncodeParams = init_params;
  reconfig_params.reInitEncodeParams.encodeWidth = width;
  reconfig_params.reInitEncodeParams.encodeHeight = height;
  reconfig_params.reInitEncodeParams.darWidth = width;
  reconfig_params.reInitEncodeParams.darHeight = height;
  reconfig_params.forceIDR = 1;

  if (!encoder_->Reconfigure(&reconfig_params)) {
    LOG_ERROR("Failed to reset resolution");
    return -1;
  }

  frame_width_ = width;
  frame_height_ = height;
  // The resolution reconfigure itself requests an IDR. Record that guarantee
  // so the first packet at the new dimensions is labelled as a key frame.
  next_frame_is_key_ = true;
  seq_ = 1;

  return 0;
}
}  // namespace minirtc
