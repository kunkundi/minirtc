#include "video_encoder_factory.h"

#include <exception>

#ifdef MINIRTC_USE_VAAPI
#include "vaapi/vaapi.h"
#endif

#include "avt/svt_av1_encoder.h"
#if !defined(MINIRTC_IOS)
#include "openh264/openh264_encoder.h"
#endif

#if defined(_WIN32) || defined(_WIN64)
#include "wmf/wmf_video_encoder.h"
#elif defined(__APPLE__)
#include "video_toolbox/video_toolbox_encoder.h"
#endif

#if USE_CUDA && (defined(_WIN32) || (defined(__linux__) && defined(__x86_64__)))
#define MINIRTC_HAS_CUDA_ENCODER 1
#include "nvcodec/nvidia_video_encoder.h"
#else
#define MINIRTC_HAS_CUDA_ENCODER 0
#endif

#if defined(__ANDROID__)
#include "android_codec_support.h"
#include "mediacodec/android_video_encoder.h"
#endif

#include "log.h"

#if defined(_WIN32) && defined(MINIRTC_USE_AMF)
#include "amf/amf_video_encoder.h"
#include "d3d11_capture_feedback.h"
#endif

namespace minirtc {

VideoEncoderFactory::VideoEncoderFactory() {}

VideoEncoderFactory::~VideoEncoderFactory() {}

std::unique_ptr<MediaCodec> VideoEncoderFactory::TryInitEncoder(
    std::unique_ptr<MediaCodec> encoder, const MediaCodecConfig& config) {
  if (!encoder) return nullptr;
  std::string name = "requested encoder";
  try {
    name = encoder->GetEncoderName();
    if (encoder->Init(config) == 0) return encoder;
    LOG_WARN("Encoder [{}] initialization failed", name);
  } catch (const std::exception& error) {
    LOG_WARN("Encoder [{}] initialization threw: {}", name, error.what());
  } catch (...) {
    LOG_WARN("Encoder [{}] initialization threw an unknown exception", name);
  }
  return nullptr;
}

std::unique_ptr<MediaCodec> VideoEncoderFactory::CreateVideoEncoder(
    std::shared_ptr<SystemClock> clock, bool hardware_acceleration,
    VideoCodecType codec_type) {
#if MINIRTC_HAS_CUDA_ENCODER
  if (hardware_acceleration &&
      (codec_type == VideoCodecType::H264 ||
       codec_type == VideoCodecType::H265 ||
       codec_type == VideoCodecType::AV1) &&
      CheckIsCudaEncodeSupported(codec_type)) {
    return std::make_unique<NvidiaVideoEncoder>(clock, codec_type);
  }
#endif
#ifdef MINIRTC_USE_VAAPI
  if (hardware_acceleration) {
    if (auto codec = vaapi::Encoder(clock, codec_type)) return codec;
  }
#endif
#if defined(__ANDROID__)
  if (hardware_acceleration && (codec_type == VideoCodecType::H264 ||
                                codec_type == VideoCodecType::AV1)) {
    return std::make_unique<AndroidVideoEncoder>(clock, codec_type);
  }
#endif
  if (hardware_acceleration &&
      (codec_type == VideoCodecType::H265 || codec_type == VideoCodecType::AV1)) {
#if MINIRTC_HAS_CUDA_ENCODER
    if (CheckIsCudaEncodeSupported(codec_type))
      return std::make_unique<NvidiaVideoEncoder>(clock, codec_type);
#endif
#if defined(_WIN32) || defined(_WIN64)
    if (WmfVideoEncoder::IsSupported(codec_type))
      return std::make_unique<WmfVideoEncoder>(clock, codec_type);
#elif defined(__APPLE__) && TARGET_OS_OSX
    if (codec_type == VideoCodecType::H265 && CheckIsHardwareAccelerationSupported(codec_type))
      return std::make_unique<VideoToolboxEncoder>(clock, codec_type);
#endif
  }
  if (codec_type == VideoCodecType::H265) {
#ifdef MINIRTC_USE_KVAZAAR
    return CreateKvazaarEncoder(clock);
#else
    return nullptr;
#endif
  }
  if (codec_type == VideoCodecType::AV1) {
    LOG_INFO("Using the SVT-AV1 software encoder");
    return std::make_unique<SvtAv1Encoder>(clock);
  }

  if (codec_type != VideoCodecType::H264) {
    LOG_ERROR("Unsupported video codec type [{}]",
              static_cast<int>(codec_type));
    return nullptr;
  }

#if defined(_WIN32) || defined(_WIN64)
  if (hardware_acceleration) {
#if USE_CUDA
    if (CheckIsCudaEncodeSupported()) {
      return std::make_unique<NvidiaVideoEncoder>(clock);
    }
#endif
    return std::make_unique<WmfVideoEncoder>(clock, codec_type);
  }
  return std::make_unique<OpenH264Encoder>(clock);
#elif defined(MINIRTC_IOS)
  if (!hardware_acceleration) {
    LOG_ERROR("Software H.264 encoding is unavailable on iOS");
    return nullptr;
  }
  return std::make_unique<VideoToolboxEncoder>(clock);
#elif defined(__APPLE__)
  if (hardware_acceleration) {
    return std::make_unique<VideoToolboxEncoder>(clock);
  }
  LOG_INFO("Hardware H.264 encoding disabled; using the OpenH264 encoder");
  return std::make_unique<OpenH264Encoder>(clock);
#elif defined(__linux__) && defined(__aarch64__)
  return std::make_unique<OpenH264Encoder>(OpenH264Encoder(clock));
#else
#if USE_CUDA
  if (hardware_acceleration) {
    if (CheckIsCudaEncodeSupported()) {
      return std::make_unique<NvidiaVideoEncoder>(clock);
    } else {
      return nullptr;
    }
  } else {
#endif
    return std::make_unique<OpenH264Encoder>(OpenH264Encoder(clock));
#if USE_CUDA
  }
#endif
#endif
}

std::unique_ptr<MediaCodec> VideoEncoderFactory::CreateInitializedVideoEncoder(
    std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config,
    bool hardware_acceleration, VideoCodecType codec_type) {
#if MINIRTC_HAS_CUDA_ENCODER
  if (hardware_acceleration &&
      (codec_type == VideoCodecType::H264 ||
       codec_type == VideoCodecType::H265 ||
       codec_type == VideoCodecType::AV1) &&
      CheckIsCudaEncodeSupported(codec_type)) {
    if (auto codec = TryInitEncoder(
            std::make_unique<NvidiaVideoEncoder>(clock, codec_type), config)) {
      return codec;
    }
  }
#endif
#ifdef MINIRTC_USE_VAAPI
  if (hardware_acceleration && (codec_type == VideoCodecType::H264 ||
                                codec_type == VideoCodecType::H265)) {
    if (!config.vaapi_encode_failed->load()) {
      if (auto va = vaapi::Encoder(clock, codec_type)) {
        if (auto codec = TryInitEncoder(std::move(va), config)) return codec;
        config.vaapi_encode_failed->store(true);
      }
    }
    return CreateLinuxFallbackEncoder(clock, config, codec_type);
  }
#endif
#if defined(_WIN32) || defined(_WIN64)
  if (codec_type == VideoCodecType::H264 ||
      codec_type == VideoCodecType::H265 || codec_type == VideoCodecType::AV1) {
    if (hardware_acceleration)
      return CreateWindowsCaptureEncoder(clock, config, codec_type);
    return TryInitEncoder(CreateVideoEncoder(clock, false, codec_type), config);
  }
#endif
  auto encoder = TryInitEncoder(
      CreateVideoEncoder(clock, hardware_acceleration, codec_type), config);
  if (encoder) {
    return encoder;
  }

#if defined(MINIRTC_IOS)
  // iOS has no software H.264 backend to fall back to.
  return nullptr;
#else
  if (!hardware_acceleration) return nullptr;

  return TryInitEncoder(CreateVideoEncoder(clock, false, codec_type), config);
#endif
}

#ifdef _WIN32
std::pair<std::shared_ptr<MediaCodec>, bool> VideoEncoderFactory::CreateWindowsCaptureAdapterEncoder(
    const std::shared_ptr<SystemClock>& clock, const MediaCodecConfig& config,
    VideoCodecType codec_type, ID3D11Device* device, bool try_amf) {
  if (!device) return {};
#if defined(MINIRTC_USE_AMF)
  if (try_amf && D3D11AdapterVendorId(device) == kAmdAdapterVendorId) {
    if (auto encoder = CreateAmfVideoEncoder(clock, codec_type, device, config))
      return {std::move(encoder), true};
    LOG_WARN("AMD capture-adapter AMF initialization failed for {} at {}x{}; trying Media Foundation",
             VideoCodecMime(codec_type), config.init_width, config.init_height);
  }
#else
  (void)try_amf;
#endif
  auto wmf = TryInitEncoder(std::make_unique<WmfVideoEncoder>(clock, codec_type, device), config);
  return {std::move(wmf), false};
}

std::unique_ptr<MediaCodec> VideoEncoderFactory::CreateWindowsDefaultEncoder(
    std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config, VideoCodecType codec_type) {
#if MINIRTC_HAS_CUDA_ENCODER
  if (CheckIsCudaEncodeSupported(codec_type)) {
    if (auto encoder = TryInitEncoder(std::make_unique<NvidiaVideoEncoder>(clock, codec_type), config))
      return encoder;
  }
#endif
  return CreateWindowsFallbackEncoder(clock, config, codec_type);
}

std::unique_ptr<MediaCodec> VideoEncoderFactory::CreateWindowsFallbackEncoder(
    std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config,
    VideoCodecType codec_type) {
  if (auto encoder = TryInitEncoder(
          std::make_unique<WmfVideoEncoder>(clock, codec_type), config)) {
    return encoder;
  }
  // The capture selector owns the final HEVC software transition, including
  // when this chain runs behind NVENC or a hardware open times out.
  if (codec_type == VideoCodecType::H265) {
#if defined(MINIRTC_USE_AMF)
    return CreateAmfVideoEncoder(clock, codec_type, nullptr, config);
#else
    return nullptr;
#endif
  }
  // For CPU H.264 and AV1, WmfVideoEncoder tries AMF both during Init and
  // after a running MFT fails, keeping a software fallback for AMF failures.
  return TryInitEncoder(CreateVideoEncoder(clock, false, codec_type), config);
}
#endif

#ifdef MINIRTC_USE_VAAPI
std::unique_ptr<MediaCodec> VideoEncoderFactory::CreateLinuxFallbackEncoder(
    std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config,
    VideoCodecType codec_type) {
#if MINIRTC_HAS_CUDA_ENCODER
  if (CheckIsCudaEncodeSupported(codec_type)) {
    if (auto codec = TryInitEncoder(
            std::make_unique<NvidiaVideoEncoder>(clock, codec_type), config))
      return codec;
  }
#endif
  if (codec_type != VideoCodecType::H264 && codec_type != VideoCodecType::H265)
    return nullptr;
  auto encoder =
      TryInitEncoder(CreateVideoEncoder(clock, false, codec_type), config);
  if (encoder)
    LOG_INFO("Linux {} software fallback: {}", VideoCodecMime(codec_type),
             encoder->GetEncoderName());
  return encoder;
}
#endif

bool VideoEncoderFactory::CheckIsHardwareAccelerationSupported(
    VideoCodecType codec_type) {
#ifdef MINIRTC_USE_VAAPI
  if (vaapi::Supported(codec_type, true)) return true;
#endif
#ifdef _WIN32
  if (codec_type != VideoCodecType::H264 && codec_type != VideoCodecType::H265 &&
      codec_type != VideoCodecType::AV1) return false;
#if MINIRTC_HAS_CUDA_ENCODER
  if (CheckIsCudaEncodeSupported(codec_type)) return true;
#endif
  if (WmfVideoEncoder::IsSupported(codec_type)) return true;
#if defined(MINIRTC_USE_AMF)
  return CreateAmfVideoEncoder(std::make_shared<SystemClock>(), codec_type, nullptr,
                               MediaCodecConfig{}) != nullptr;
#else
  return false;
#endif
#else
  if (codec_type == VideoCodecType::H265 || codec_type == VideoCodecType::AV1) {
#if MINIRTC_HAS_CUDA_ENCODER
    if (CheckIsCudaEncodeSupported(codec_type)) return true;
#endif
#if defined(__APPLE__) && TARGET_OS_OSX
    return codec_type == VideoCodecType::H265 && VideoToolboxEncoder::IsHardwareHevcSupported();
#elif defined(__ANDROID__)
    return codec_type == VideoCodecType::AV1 && !FindAndroidCodecs(codec_type, true).empty();
#else
    return false;
#endif
  }
#if defined(__ANDROID__)
  return !FindAndroidCodecs(codec_type, true).empty();
#else
  if (codec_type != VideoCodecType::H264) {
    return false;
  }
#if defined(__APPLE__)
  return true;
#elif defined(__linux__) && (defined(__x86_64__) || defined(__amd64__)) && \
    USE_CUDA
  return CheckIsCudaEncodeSupported();
#else
  return false;
#endif
#endif
#endif
}
}  // namespace minirtc
