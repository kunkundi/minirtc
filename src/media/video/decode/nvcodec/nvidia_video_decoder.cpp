#include "nvidia_video_decoder.h"

#include "dav1d/dav1d_av1_decoder.h"
#include "sdr_color.h"

#include <atomic>
#include <mutex>
#include <new>
#include <utility>

#include "log.h"
#include "minirtc_types.h"
#include "openh264_decoder.h"
#ifdef _WIN32
#include "wmf/d3d11_video_decoder.h"
#endif

// #define SAVE_DECODED_NV12_STREAM
// #define SAVE_RECEIVED_H264_STREAM

#include "bitstream_parser.h"

namespace minirtc {

struct NvidiaDecodeContext {
  ~NvidiaDecodeContext() {
    if (handle) cuCtxDestroy_ld(handle);
  }
  CUcontext handle = nullptr;
};

struct NvidiaVideoDecoderState {
  // Destroy the decoder before releasing its context. Native frames can keep
  // both alive after the session closes or switches backends.
  std::shared_ptr<NvidiaDecodeContext> context;
  std::unique_ptr<NvDecoder> decoder;
};

namespace {

constexpr int64_t kDecoderRetryIntervalMs = 1000;

// All NVDEC streams use device 0. Parsers and surfaces remain per stream.
// A weak reference lets the last frame release the GPU context.
std::shared_ptr<NvidiaDecodeContext> AcquireDecodeContext() {
  static std::mutex mutex;
  static std::weak_ptr<NvidiaDecodeContext> cached;
  std::lock_guard<std::mutex> lock(mutex);
  if (auto context = cached.lock()) return context;

  CUdevice device;
  if (cuDeviceGet_ld(&device, 0) != CUDA_SUCCESS) return nullptr;
  auto context = std::make_shared<NvidiaDecodeContext>();
  if (cuCtxCreate_ld(&context->handle, 0, device) != CUDA_SUCCESS ||
      !context->handle) return nullptr;
  // cuCtxCreate makes the context current on this thread. Decode and readback
  // push it only for the duration of their work, including on other threads.
  if (cuCtxPopCurrent_ld(nullptr) != CUDA_SUCCESS) return nullptr;
  cached = context;
  return context;
}

class NvidiaNativeNv12Frame final {
 public:
  static NvidiaNativeNv12Frame* Create(
      std::shared_ptr<NvidiaVideoDecoderState> state, uint8_t* frame,
      uint32_t width, uint32_t height, uint32_t pitch) {
    if (!state || !state->decoder || !frame || width == 0 || height == 0 ||
        pitch < width) {
      return nullptr;
    }
    return new (std::nothrow) NvidiaNativeNv12Frame(
        std::move(state), frame, width, height, pitch);
  }

  MiniRtcNativeVideoFrame* Descriptor() { return &descriptor_; }

  void AddRef() { references_.fetch_add(1, std::memory_order_relaxed); }

  void Release() {
    if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

 private:
  NvidiaNativeNv12Frame(std::shared_ptr<NvidiaVideoDecoderState> state,
                         uint8_t* frame, uint32_t width, uint32_t height,
                         uint32_t pitch)
      : state_(std::move(state)), frame_(frame) {
    descriptor_.struct_size = sizeof(descriptor_);
    descriptor_.type = MiniRtcNativeVideoFrameCudaNv12;
    descriptor_.width = width;
    descriptor_.height = height;
    descriptor_.payload.cuda_nv12 = {
        reinterpret_cast<uint64_t>(frame_),
        reinterpret_cast<uint64_t>(frame_) +
            static_cast<uint64_t>(pitch) * height,
        pitch, pitch, state_->context->handle};
    descriptor_.owner = this;
    descriptor_.retain = &RetainOwner;
    descriptor_.release = &ReleaseOwner;
    descriptor_.copy_to_nv12 = &CopyToNv12;
  }

  ~NvidiaNativeNv12Frame() {
    if (state_ && state_->decoder && frame_) {
      state_->decoder->UnlockFrame(&frame_);
    }
  }

  static void RetainOwner(void* owner) {
    static_cast<NvidiaNativeNv12Frame*>(owner)->AddRef();
  }

  static void ReleaseOwner(void* owner) {
    static_cast<NvidiaNativeNv12Frame*>(owner)->Release();
  }

  static int CopyToNv12(void* owner, uint8_t* destination,
                        size_t destination_size) {
    auto* native = static_cast<NvidiaNativeNv12Frame*>(owner);
    if (!native || !destination ||
        destination_size < static_cast<size_t>(native->descriptor_.width) *
                               native->descriptor_.height * 3U / 2U ||
        !native->state_ ||
        !native->state_->context->handle || !native->frame_) {
      return -1;
    }

    if (cuCtxPushCurrent_ld(native->state_->context->handle) != CUDA_SUCCESS) {
      return -1;
    }

    CUDA_MEMCPY2D copy{};
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice =
        static_cast<CUdeviceptr>(
            native->descriptor_.payload.cuda_nv12.y_device_pointer);
    copy.srcPitch = native->descriptor_.payload.cuda_nv12.y_stride;
    copy.dstMemoryType = CU_MEMORYTYPE_HOST;
    copy.dstHost = destination;
    copy.dstPitch = native->descriptor_.width;
    copy.WidthInBytes = native->descriptor_.width;
    copy.Height = native->descriptor_.height;
    CUresult result = cuMemcpy2D_ld(&copy);
    if (result == CUDA_SUCCESS) {
      copy.srcDevice =
          static_cast<CUdeviceptr>(
              native->descriptor_.payload.cuda_nv12.uv_device_pointer);
      copy.srcPitch = native->descriptor_.payload.cuda_nv12.uv_stride;
      copy.dstHost = destination +
                     static_cast<size_t>(native->descriptor_.width) *
                         native->descriptor_.height;
      copy.Height = native->descriptor_.height / 2U;
      result = cuMemcpy2D_ld(&copy);
    }
    CUcontext popped_context = nullptr;
    const CUresult pop_result = cuCtxPopCurrent_ld(&popped_context);
    return result == CUDA_SUCCESS && pop_result == CUDA_SUCCESS ? 0 : -1;
  }

  std::atomic<uint32_t> references_{1};
  std::shared_ptr<NvidiaVideoDecoderState> state_;
  uint8_t* frame_ = nullptr;
  MiniRtcNativeVideoFrame descriptor_{};
};

}  // namespace

NvidiaVideoDecoder::NvidiaVideoDecoder(std::shared_ptr<SystemClock> clock,
                                       bool native_video_output, VideoCodecType codec)
    : clock_(std::move(clock)), codec_(codec),
      native_video_output_(native_video_output) {}
NvidiaVideoDecoder::~NvidiaVideoDecoder() {
#ifdef SAVE_DECODED_NV12_STREAM
  if (file_nv12_) {
    fflush(file_nv12_);
    fclose(file_nv12_);
    file_nv12_ = nullptr;
  }
#endif

#ifdef SAVE_RECEIVED_H264_STREAM
  if (file_h264_) {
    fflush(file_h264_);
    fclose(file_h264_);
    file_h264_ = nullptr;
  }
#endif

  state_.reset();

  if (decoded_frame_) {
    delete decoded_frame_;
  }
}

int NvidiaVideoDecoder::Init() {
  if (LoadNvDecodeApi() != 0 || !CudaInitializer::Init()) return -1;
  auto state = std::make_shared<NvidiaVideoDecoderState>();
  state->context = AcquireDecodeContext();
  if (!state->context) return -1;

  // Size the pool from the first sequence and recreate it on growth,
  // for example when a preview becomes the focused stream.
  state->decoder = std::make_unique<NvDecoder>(
      state->context->handle, native_video_output_, CudaDecoderCodec(codec_), true);
  state_ = std::move(state);

  if (!decoded_frame_ && !native_video_output_) {
    decoded_frame_ = new DecodedFrame(frame_width_ * frame_height_ * 3 / 2,
                                      frame_width_, frame_height_);
  }
  if (native_video_output_) {
    LOG_INFO("NVIDIA native CUDA NV12 output enabled");
  }

#ifdef SAVE_DECODED_NV12_STREAM
  nv12_file_name_ = "decoded_nv12_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  file_nv12_ = fopen(nv12_file_name_.c_str(), "w+b");
  if (!file_nv12_) {
    LOG_WARN("Fail to open {}", nv12_file_name_.c_str());
  }
#endif

#ifdef SAVE_RECEIVED_H264_STREAM
  h264_file_name_ = "received_h264_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".h264";
  file_h264_ = fopen(h264_file_name_.c_str(), "w+b");
  if (!file_h264_) {
    LOG_WARN("Fail to open {}", h264_file_name_.c_str());
  }
#endif

  return 0;
}

void NvidiaVideoDecoder::StartFallback() {
  // Free the failed backend before allocating its replacement. A Windows
  // installation without an HEVC MFT may have no other HEVC decoder.
  state_.reset();
  retry_after_ms_ = clock_->CurrentTimeMs() + kDecoderRetryIntervalMs;
  std::unique_ptr<MediaCodec> decoder;
  if (codec_ == VideoCodecType::H265) {
#ifdef _WIN32
    decoder = std::make_unique<D3D11VideoDecoder>(
        clock_, native_video_output_, codec_);
#else
    return;
#endif
  } else if (codec_ == VideoCodecType::AV1) {
    decoder = std::make_unique<Dav1dAv1Decoder>(clock_, native_video_output_);
  } else {
    decoder = std::make_unique<OpenH264Decoder>(clock_, native_video_output_);
  }
  if (decoder->Init() != 0) {
    LOG_WARN("NVDEC fallback unavailable; delaying decoder restart");
    return;
  }
  fallback_ = std::move(decoder);
  using_fallback_.store(true, std::memory_order_release);
  LOG_WARN("Using {} after NVDEC runtime failure; requesting a key frame",
           fallback_->GetDecoderName());
}

int NvidiaVideoDecoder::Decode(
    std::unique_ptr<ReceivedFrame> received_frame,
    std::function<void(const DecodedFrame*)> on_receive_decoded_frame) {
  if (!received_frame) return -1;
  if (fallback_) {
    return fallback_->Decode(std::move(received_frame),
                             std::move(on_receive_decoded_frame));
  }
  if (!state_) {
    // Suppress key-frame requests while GPU resources are unavailable.
    if (!retry_after_ms_) return -1;
    if (clock_->CurrentTimeMs() < retry_after_ms_) return 0;
    if (!received_frame->IsKeyFrame()) return -1;
    retry_after_ms_ = clock_->CurrentTimeMs() + kDecoderRetryIntervalMs;
    try {
      if (Init() != 0) return -1;
    } catch (const std::exception& error) {
      LOG_WARN("NVDEC restart failed: {}", error.what());
      return -1;
    }
  }

  const uint8_t* data = received_frame->Buffer();
  size_t size = received_frame->Size();

#ifdef SAVE_RECEIVED_H264_STREAM
  fwrite((unsigned char*)data, 1, size, file_h264_);
#endif

  int num_frame_returned = 0;
  try {
    const NvDecoder::FrameTiming timing{received_frame->CapturedTimestamp(),
                                        received_frame->ReceivedTimestamp()};
    // MiniRTC delivers complete access units. Parse this picture now so its
    // decode surface keeps these timestamps until the display callback.
    num_frame_returned = state_->decoder->Decode(
        data, (int)size, CUVID_PKT_ENDOFPICTURE, 0, &timing);
  } catch (const NVDECException& error) {
    LOG_WARN("NVDEC runtime failure, code={}: {}",
             static_cast<int>(error.getErrorCode()), error.what());
    if (codec_ == VideoCodecType::H265 &&
        error.getErrorCode() != CUDA_ERROR_OUT_OF_MEMORY) return -1;
    StartFallback();
    // The transport requests a new key frame on a negative decode result.
    return -1;
  } catch (const std::bad_alloc&) {
    StartFallback();
    return -1;
  }
  for (size_t i = 0; i < num_frame_returned; ++i) {
    cudaVideoSurfaceFormat format = state_->decoder->GetOutputFormat();
    if (codec_ != VideoCodecType::H264 && format != cudaVideoSurfaceFormat_NV12) {
      LOG_ERROR("NVDEC stream does not use 8-bit NV12");
      return -1;
    }
    if (format == cudaVideoSurfaceFormat_NV12) {
      NvDecoder::FrameTiming timing;
      uint8_t* decoded_frame_buffer =
          native_video_output_ ? state_->decoder->GetLockedFrame(nullptr, &timing)
                               : state_->decoder->GetFrame(nullptr, &timing);
      frame_width_ = state_->decoder->GetWidth();
      frame_height_ = state_->decoder->GetHeight();
      const auto& signal = state_->decoder->GetVideoFormatInfo().video_signal_description;
      const SdrColor color{signal.video_full_range_flag != 0, signal.matrix_coefficients == 1};
      if (decoded_frame_buffer) {
        if (on_receive_decoded_frame) {
          if (native_video_output_) {
            auto* native_frame = NvidiaNativeNv12Frame::Create(
                state_, decoded_frame_buffer, frame_width_, frame_height_,
                state_->decoder->GetDeviceFramePitch());
            if (!native_frame) {
              state_->decoder->UnlockFrame(&decoded_frame_buffer);
              LOG_ERROR("Failed to wrap native NVIDIA NV12 frame");
              return -1;
            }

            const auto release = [](NvidiaNativeNv12Frame* frame) { frame->Release(); };
            std::unique_ptr<NvidiaNativeNv12Frame, decltype(release)> owner(native_frame, release);
            const size_t size = static_cast<size_t>(frame_width_) * frame_height_ * 3U / 2U;
            DecodedFrame native_decoded_frame = color.NeedsConversion()
                ? DecodedFrame(size, frame_width_, frame_height_) : DecodedFrame{};
            const auto* descriptor = native_frame->Descriptor();
            if (color.NeedsConversion()) {
              auto* pixels = native_decoded_frame.MutableBuffer();
              if (descriptor->copy_to_nv12(descriptor->owner, pixels, size) != 0) return -1;
              color.Normalize(pixels, frame_width_, frame_height_);
            } else {
              native_decoded_frame.SetNativeFrame(descriptor);
            }
            native_decoded_frame.SetSize(size);
            native_decoded_frame.SetWidth(frame_width_);
            native_decoded_frame.SetHeight(frame_height_);
            native_decoded_frame.SetDecodedWidth(frame_width_);
            native_decoded_frame.SetDecodedHeight(frame_height_);
            native_decoded_frame.SetReceivedTimestamp(timing.received_us);
            native_decoded_frame.SetCapturedTimestamp(timing.captured_us);
            native_decoded_frame.SetDecodedTimestamp(clock_->CurrentTime());
            on_receive_decoded_frame(&native_decoded_frame);
            continue;
          }

          decoded_frame_->UpdateBuffer(decoded_frame_buffer,
                                       frame_width_ * frame_height_ * 3 / 2);
          color.Normalize(decoded_frame_->MutableBuffer(), frame_width_, frame_height_);
          decoded_frame_->SetWidth(frame_width_);
          decoded_frame_->SetHeight(frame_height_);
          decoded_frame_->SetDecodedWidth(frame_width_);
          decoded_frame_->SetDecodedHeight(frame_height_);
          decoded_frame_->SetReceivedTimestamp(timing.received_us);
          decoded_frame_->SetCapturedTimestamp(timing.captured_us);
          decoded_frame_->SetDecodedTimestamp(clock_->CurrentTime());
#ifdef SAVE_DECODED_NV12_STREAM
          fwrite((unsigned char*)decoded_frame_->Buffer(), 1,
                 decoded_frame_->Size(), file_nv12_);
#endif
          on_receive_decoded_frame(decoded_frame_);
        } else if (native_video_output_) {
          state_->decoder->UnlockFrame(&decoded_frame_buffer);
        }
      }
    }
  }

  return 0;
}
}  // namespace minirtc
