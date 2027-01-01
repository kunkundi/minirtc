#include "video_decoder_factory.h"

#include <exception>

#ifdef MINIRTC_USE_VAAPI
#include "vaapi/vaapi.h"
#endif

#include "dav1d/dav1d_av1_decoder.h"
#if defined(_WIN32) || defined(_WIN64)
#include "wmf/d3d11_video_decoder.h"
#endif
#if !defined(MINIRTC_IOS)
#include "openh264/openh264_decoder.h"
#endif

#if defined(__APPLE__)
#include <CoreMedia/CoreMedia.h>
#include <TargetConditionals.h>
#include <VideoToolbox/VideoToolbox.h>

#include "video_toolbox/video_toolbox_decoder.h"
#endif

#if USE_CUDA &&                            \
    (defined(_WIN32) || defined(_WIN64) || \
     (defined(__linux__) && (defined(__x86_64__) || defined(__amd64__))))
#define MINIRTC_HAS_CUDA_DECODER 1
#include "nvcodec/nvidia_video_decoder.h"
#else
#define MINIRTC_HAS_CUDA_DECODER 0
#endif

#if defined(__ANDROID__)
#include "android_codec_support.h"
#include "mediacodec/android_video_decoder.h"
#endif

#include "log.h"
#if defined(__OHOS__)
#include "harmony/harmony_video_decoder.h"
#endif

namespace minirtc {

VideoDecoderFactory::VideoDecoderFactory() {}

VideoDecoderFactory::~VideoDecoderFactory() {}

std::unique_ptr<MediaCodec> VideoDecoderFactory::TryInitDecoder(
    std::unique_ptr<MediaCodec> decoder) {
  if (!decoder) return nullptr;
  std::string name = "requested decoder";
  try {
    name = decoder->GetDecoderName();
    if (decoder->Init() == 0) return decoder;
    LOG_WARN("Decoder [{}] initialization failed", name);
  } catch (const std::exception& error) {
    LOG_WARN("Decoder [{}] initialization threw: {}", name, error.what());
  } catch (...) {
    LOG_WARN("Decoder [{}] initialization threw an unknown exception", name);
  }
  return nullptr;
}

std::unique_ptr<MediaCodec> VideoDecoderFactory::CreateVideoDecoder(
    std::shared_ptr<SystemClock> clock, bool hardware_acceleration,
    VideoCodecType codec_type, bool native_video_output) {
#if MINIRTC_HAS_CUDA_DECODER
  if (hardware_acceleration &&
      (codec_type == VideoCodecType::H264 ||
       codec_type == VideoCodecType::H265 ||
       codec_type == VideoCodecType::AV1) &&
      CheckIsCudaDecodeSupported(CudaDecoderCodec(codec_type))) {
    return std::make_unique<NvidiaVideoDecoder>(clock, native_video_output,
                                                codec_type);
  }
#endif
#ifdef MINIRTC_USE_VAAPI
  if (hardware_acceleration) {
    if (auto codec = vaapi::Decoder(clock, codec_type, native_video_output)) return codec;
  }
#endif
#if defined(__OHOS__)
  if (hardware_acceleration &&
      (codec_type == VideoCodecType::H264 || codec_type == VideoCodecType::H265 ||
       codec_type == VideoCodecType::AV1))
    return std::make_unique<HarmonyVideoDecoder>(clock, codec_type, native_video_output);
#endif
#if defined(__ANDROID__)
  if (hardware_acceleration && (codec_type == VideoCodecType::H264 ||
                                codec_type == VideoCodecType::H265 ||
                                codec_type == VideoCodecType::AV1)) {
    return std::make_unique<AndroidVideoDecoder>(clock, codec_type,
                                                 native_video_output);
  }
#endif
  if ((codec_type == VideoCodecType::H265 || codec_type == VideoCodecType::AV1) &&
      hardware_acceleration) {
#if MINIRTC_HAS_CUDA_DECODER
    if (CheckIsCudaDecodeSupported(CudaDecoderCodec(codec_type)))
      return std::make_unique<NvidiaVideoDecoder>(clock, native_video_output,
                                                  codec_type);
#endif
#if defined(_WIN32) || defined(_WIN64)
    if (D3D11VideoDecoder::IsSupported(codec_type))
      return std::make_unique<D3D11VideoDecoder>(clock, native_video_output,
                                                 codec_type);
#elif defined(__APPLE__) && (TARGET_OS_OSX || TARGET_OS_IOS)
    if (CheckIsHardwareAccelerationSupported(codec_type))
      return std::make_unique<VideoToolboxDecoder>(clock, native_video_output,
                                                   codec_type);
#endif
  }
  if (codec_type == VideoCodecType::H265) return nullptr;
  if (codec_type == VideoCodecType::AV1) {
    return std::make_unique<Dav1dAv1Decoder>(clock, native_video_output);
  }

  if (codec_type != VideoCodecType::H264) {
    LOG_ERROR("Unsupported video codec type [{}]",
              static_cast<int>(codec_type));
    return nullptr;
  }

#if defined(MINIRTC_IOS)
  // Simulator VideoToolbox can decode in software without hardware support.
#if !TARGET_OS_SIMULATOR
  if (!hardware_acceleration ||
      !CheckIsHardwareAccelerationSupported(VideoCodecType::H264)) {
    LOG_ERROR("VideoToolbox H.264 decoding is unavailable or disabled on iOS");
    return nullptr;
  }
#endif
  return std::make_unique<VideoToolboxDecoder>(clock, native_video_output);
#else
#if defined(__APPLE__)
  if (hardware_acceleration &&
      CheckIsHardwareAccelerationSupported(VideoCodecType::H264)) {
    return std::make_unique<VideoToolboxDecoder>(clock, native_video_output);
  }
  LOG_INFO("Hardware H.264 decoding {}; using the OpenH264 decoder",
           hardware_acceleration ? "is unavailable" : "is disabled");
#elif defined(_WIN32) || defined(_WIN64)
  if (hardware_acceleration) {
#if MINIRTC_HAS_CUDA_DECODER
    if (CheckIsCudaDecodeSupported())
      return std::make_unique<NvidiaVideoDecoder>(clock, native_video_output);
#endif
    return std::make_unique<D3D11VideoDecoder>(clock, native_video_output,
                                               codec_type);
  }
#elif MINIRTC_HAS_CUDA_DECODER
  if (hardware_acceleration && CheckIsCudaDecodeSupported()) {
    return std::make_unique<NvidiaVideoDecoder>(clock, native_video_output);
  }
#endif
  return std::make_unique<OpenH264Decoder>(clock, native_video_output);
#endif
}

std::unique_ptr<MediaCodec> VideoDecoderFactory::CreateInitializedVideoDecoder(
    std::shared_ptr<SystemClock> clock, bool hardware_acceleration,
    VideoCodecType codec_type, bool native_video_output) {
#if MINIRTC_HAS_CUDA_DECODER
  if (hardware_acceleration &&
      (codec_type == VideoCodecType::H264 ||
       codec_type == VideoCodecType::H265 ||
       codec_type == VideoCodecType::AV1) &&
      CheckIsCudaDecodeSupported(CudaDecoderCodec(codec_type))) {
    if (auto codec = TryInitDecoder(std::make_unique<NvidiaVideoDecoder>(
            clock, native_video_output, codec_type))) {
      return codec;
    }
  }
#endif
#ifdef MINIRTC_USE_VAAPI
  if (hardware_acceleration && (codec_type == VideoCodecType::H264 ||
                                codec_type == VideoCodecType::H265)) {
    if (auto codec = TryInitDecoder(
            vaapi::Decoder(clock, codec_type, native_video_output)))
      return codec;
    return CreateLinuxFallbackDecoder(clock, codec_type, native_video_output);
  }
#endif
#if defined(_WIN32) || defined(_WIN64)
  if (codec_type == VideoCodecType::H264 ||
      codec_type == VideoCodecType::H265 || codec_type == VideoCodecType::AV1) {
    if (hardware_acceleration) {
#if MINIRTC_HAS_CUDA_DECODER
      if (CheckIsCudaDecodeSupported(CudaDecoderCodec(codec_type))) {
        if (auto decoder = TryInitDecoder(std::make_unique<NvidiaVideoDecoder>(
                clock, native_video_output, codec_type))) {
          return decoder;
        }
      }
#endif
      if (auto decoder = TryInitDecoder(std::make_unique<D3D11VideoDecoder>(
              clock, native_video_output, codec_type))) {
        return decoder;
      }
    }
    if (codec_type == VideoCodecType::H265) return nullptr;
    return TryInitDecoder(CreateVideoDecoder(clock, false, codec_type, native_video_output));
  }
#endif
  auto decoder = TryInitDecoder(CreateVideoDecoder(
      clock, hardware_acceleration, codec_type, native_video_output));
  if (decoder) return decoder;
  if (hardware_acceleration && codec_type == VideoCodecType::AV1)
    return TryInitDecoder(std::make_unique<Dav1dAv1Decoder>(clock, native_video_output));
#if !defined(MINIRTC_IOS)
  if (hardware_acceleration && codec_type == VideoCodecType::H264) {
    return TryInitDecoder(
        CreateVideoDecoder(clock, false, codec_type, native_video_output));
  }
#endif
  return nullptr;
}

#ifdef MINIRTC_USE_VAAPI
std::unique_ptr<MediaCodec> VideoDecoderFactory::CreateLinuxFallbackDecoder(
    std::shared_ptr<SystemClock> clock, VideoCodecType codec_type,
    bool native_video_output) {
#if MINIRTC_HAS_CUDA_DECODER
  if (CheckIsCudaDecodeSupported(CudaDecoderCodec(codec_type))) {
    if (auto codec = TryInitDecoder(std::make_unique<NvidiaVideoDecoder>(
            clock, native_video_output, codec_type)))
      return codec;
  }
#endif
  if (codec_type != VideoCodecType::H264) return nullptr;
  return TryInitDecoder(
      CreateVideoDecoder(clock, false, codec_type, native_video_output));
}
#endif

bool VideoDecoderFactory::CheckIsHardwareAccelerationSupported(
    VideoCodecType codec_type) {
#ifdef MINIRTC_USE_VAAPI
  if (vaapi::Supported(codec_type, false)) return true;
#endif
  if (codec_type == VideoCodecType::H265 || codec_type == VideoCodecType::AV1) {
#if MINIRTC_HAS_CUDA_DECODER
    if (CheckIsCudaDecodeSupported(CudaDecoderCodec(codec_type))) return true;
#endif
#if defined(_WIN32) || defined(_WIN64)
    return D3D11VideoDecoder::IsSupported(codec_type);
#elif defined(__APPLE__) && (TARGET_OS_OSX || TARGET_OS_IOS)
    if (codec_type == VideoCodecType::AV1) {
#if TARGET_OS_SIMULATOR
      return false;
#else
      if (__builtin_available(macOS 14.0, iOS 17.0, *))
        return VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1);
      return false;
#endif
    }
    return VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC);
#elif defined(__ANDROID__)
    return !FindAndroidCodecs(codec_type, false).empty();
#elif defined(__OHOS__)
    return HarmonyVideoDecoder::Supported(codec_type);
#else
    return false;
#endif
  }
#if defined(__OHOS__)
  return HarmonyVideoDecoder::Supported(codec_type);
#endif
#if defined(__ANDROID__)
  return !FindAndroidCodecs(codec_type, false).empty();
#else
  if (codec_type != VideoCodecType::H264) {
    return false;
  }
#if defined(_WIN32) || defined(_WIN64)
#if MINIRTC_HAS_CUDA_DECODER
  if (CheckIsCudaDecodeSupported()) return true;
#endif
  return D3D11VideoDecoder::IsSupported(codec_type);
#elif defined(__APPLE__)
  return VTIsHardwareDecodeSupported(kCMVideoCodecType_H264);
#elif MINIRTC_HAS_CUDA_DECODER
  return CheckIsCudaDecodeSupported();
#else
  return false;
#endif
#endif
}

}  // namespace minirtc
