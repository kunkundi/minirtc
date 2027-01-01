#include "amf_video_encoder.h"

#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <libyuv.h>

#include <components/VideoEncoderAV1.h>
#include <components/VideoEncoderHEVC.h>
#include <components/VideoEncoderVCE.h>
#include <components/ColorSpace.h>
#include <core/Buffer.h>
#include <core/Factory.h>

#include <atomic>
#include <chrono>

#include "av1_temporal_unit.h"
#include "d3d11_capture_feedback.h"
#include "encoder_input_timing.h"
#include "h264_bitstream_parser.h"
#include "wmf/wmf_utils.h"

namespace minirtc {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

amf::AMFFactory* AmfFactory() {
  static auto* const factory = []() -> amf::AMFFactory* {
    const auto library = LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) {
      const DWORD error = GetLastError();
      LOG_INFO("AMD AMF runtime unavailable (Windows error {})", error);
      return nullptr;
    }
    const auto init = reinterpret_cast<AMFInit_Fn>(
        GetProcAddress(library, AMF_INIT_FUNCTION_NAME));
    if (!init) {
      LOG_WARN("AMD AMF runtime does not export AMFInit");
      FreeLibrary(library);
      return nullptr;
    }
    amf::AMFFactory* factory = nullptr;
    const AMF_RESULT status = init(AMF_FULL_VERSION, &factory);
    if (status == AMF_OK && factory) {
      // Keep the driver module loaded for the lifetime of its interfaces.
      return factory;
    }
    LOG_WARN("AMD AMF runtime initialization failed (AMF status {})", static_cast<int>(status));
    FreeLibrary(library);
    return nullptr;
  }();
  return factory;
}

struct AmfCodec {
  const wchar_t* component;
  const char* name;
  const wchar_t* usage;
  amf_int64 low_latency;
  amf_int64 ultra_low_latency;
  const wchar_t* rate_control;
  amf_int64 cbr;
  const wchar_t* bitrate;
  const wchar_t* frame_rate;
  const wchar_t* frame_size;
  const wchar_t* input_color;
  const wchar_t* output_color;
  const wchar_t* gop;
  const wchar_t* profile;
  amf_int64 profile_value;
  const wchar_t* force_picture;
  amf_int64 key_picture;
  const wchar_t* insert_header;
  const wchar_t* query_timeout;
  const wchar_t* filler_data;
};

const AmfCodec& CodecProperties(VideoCodecType codec) {
  static constexpr AmfCodec avc{
      AMFVideoEncoderVCE_AVC, "AMD AMF (H.264)", AMF_VIDEO_ENCODER_USAGE,
      AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY, AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY,
      AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR,
      AMF_VIDEO_ENCODER_TARGET_BITRATE, AMF_VIDEO_ENCODER_FRAMERATE,
      AMF_VIDEO_ENCODER_FRAMESIZE, AMF_VIDEO_ENCODER_INPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_IDR_PERIOD, AMF_VIDEO_ENCODER_PROFILE, AMF_VIDEO_ENCODER_PROFILE_CONSTRAINED_BASELINE,
      AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR,
      AMF_VIDEO_ENCODER_INSERT_SPS, AMF_VIDEO_ENCODER_QUERY_TIMEOUT,
      AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE};
  static constexpr AmfCodec hevc{
      AMFVideoEncoder_HEVC, "AMD AMF (H.265)", AMF_VIDEO_ENCODER_HEVC_USAGE,
      AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY, AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY,
      AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR,
      AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, AMF_VIDEO_ENCODER_HEVC_FRAMERATE,
      AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, AMF_VIDEO_ENCODER_HEVC_PROFILE, AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN,
      AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR,
      AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT,
      AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE};
  static constexpr AmfCodec av1{
      AMFVideoEncoder_AV1, "AMD AMF (AV1)", AMF_VIDEO_ENCODER_AV1_USAGE,
      AMF_VIDEO_ENCODER_AV1_USAGE_LOW_LATENCY, AMF_VIDEO_ENCODER_AV1_USAGE_ULTRA_LOW_LATENCY,
      AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_CBR,
      AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, AMF_VIDEO_ENCODER_AV1_FRAMERATE,
      AMF_VIDEO_ENCODER_AV1_FRAMESIZE, AMF_VIDEO_ENCODER_AV1_INPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_AV1_GOP_SIZE, AMF_VIDEO_ENCODER_AV1_PROFILE, AMF_VIDEO_ENCODER_AV1_PROFILE_MAIN,
      AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE, AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_KEY,
      AMF_VIDEO_ENCODER_AV1_FORCE_INSERT_SEQUENCE_HEADER, AMF_VIDEO_ENCODER_AV1_QUERY_TIMEOUT,
      AMF_VIDEO_ENCODER_AV1_FILLER_DATA};
  if (codec == VideoCodecType::AV1) return av1;
  return codec == VideoCodecType::H265 ? hevc : avc;
}

// RFC 6184, Table 5. Constrained Baseline has three equivalent SPS encodings.
bool IsConstrainedBaselineSps(const uint8_t* nalu, size_t size) {
  if (size < 4) return false;  // NAL header, profile_idc, constraint flags, level_idc.
  switch (nalu[1]) {
    case 0x42: return (nalu[2] & 0x4f) == 0x40;
    case 0x4d: return (nalu[2] & 0x8f) == 0x80;
    case 0x58: return (nalu[2] & 0xcf) == 0xc0;
    default: return false;
  }
}

class AmfVideoEncoder final : public MediaCodec {
 public:
  AmfVideoEncoder(std::shared_ptr<SystemClock> clock, VideoCodecType codec, ID3D11Device* device,
                  bool capture_device)
      : clock_(std::move(clock)), codec_(codec), properties_(CodecProperties(codec)),
        device_(device), capture_device_(capture_device) {}

  ~AmfVideoEncoder() override {
    ResetComponent();
    if (context_) context_->Terminate();
  }

  int Init(const MediaCodecConfig& config) override {
    std::lock_guard lock(mutex_);
    consecutive_failures_ = 0;
    config_ = config;
    if (!BindDevice(device_.Get())) {
      LOG_WARN("{} could not bind the {} D3D11 device", properties_.name,
               capture_device_ ? "capture" : "CPU upload");
      return -1;
    }
    return Configure(config.init_width, config.init_height, true) ? 0 : -1;
  }

  std::pair<int, int> PrepareEncodeResolution(int width, int height) override {
    std::lock_guard lock(mutex_);
    const auto size = FitToCaps(width, height);
    return EnsureConfigured(size.first, size.second) ? size_ : std::pair<int, int>{};
  }

  bool SupportsNativeFrameInput(MiniRtcNativeVideoFrameType type) const override {
    return capture_device_ && type == MiniRtcNativeVideoFrameD3D11Nv12;
  }

  VideoResolutionLimits GetEncoderResolutionLimits() const override {
    std::lock_guard lock(mutex_);
    return resolution_limits_;
  }

  std::string GetEncoderName() const override { return properties_.name; }

  bool HasPersistentHevcTimeout() const override {
    // The capture-adapter selector can still try WMF before software HEVC.
    return !capture_device_ && codec_ == VideoCodecType::H265 && consecutive_failures_ >= 2;
  }

  bool SupportsDetailRepeat() const override { return true; }

  int ForceIdr() override {
    std::lock_guard lock(mutex_);
    force_idr_ = true;
    return 0;
  }

  int SetTargetBitrate(int bitrate) override {
    if (bitrate <= 0) return -1;
    std::lock_guard lock(mutex_);
    bitrate = ClampEncoderTargetBitrate(bitrate, config_.max_bitrate);
    if (!component_ || component_->SetProperty(properties_.bitrate, amf_int64(bitrate)) != AMF_OK)
      return -1;
    config_.init_bitrate = bitrate;
    return 0;
  }

  int SetTargetFrameRate(int fps) override {
    if (fps <= 0 || fps > 240) return -1;
    std::lock_guard lock(mutex_);
    config_.max_frame_rate = fps;
    return ChangeFrameRate(fps);
  }

  int SetInputFrameRate(int fps) override {
    if (fps <= 0 || fps > 240) return -1;
    std::lock_guard lock(mutex_);
    return ChangeFrameRate(fps);
  }

  bool SupportsInputFrameRateUpdates() const override { return true; }

  int GetResolution(int* width, int* height) const override {
    if (!width || !height) return -1;
    std::lock_guard lock(mutex_);
    *width = size_.first;
    *height = size_.second;
    return component_ ? 0 : -1;
  }

  int Encode(const RawFrame& raw, std::function<int(const EncodedFrame&)> callback) override {
    std::unique_lock lock(mutex_);
    const int width = static_cast<int>(raw.Width()), height = static_cast<int>(raw.Height());
    if (!raw.NativeFrame()) {
      size_t bytes = 0;
      if (!raw.Buffer() || !GetNv12FrameSize(raw.Width(), raw.Height(), &bytes) || raw.Size() < bytes)
        return -1;
    }
    if (raw.IsDetailRepeat() &&
        (force_idr_ || !config_.key_frame_interval || frame_number_ % config_.key_frame_interval == 0 ||
         !component_ || size_ != std::make_pair(width, height))) return 0;
    if (!EnsureConfigured(width, height)) return -1;
    amf::AMFSurfacePtr surface;
    if (!FillSurface(raw, surface)) {
      if (FAILED(device_->GetDeviceRemovedReason())) return FailEncoder("D3D11 device lost during upload");
      if (!raw.NativeFrame()) return FailEncoder("CPU frame upload failed");
      return raw.IsDetailRepeat() ? 0 : -1;
    }
    const auto timing = sample_clock_.Next(raw.CapturedTimestamp(), clock_->CurrentTimeUs(),
                                           raw.IsDetailRepeat() ? std::min(frame_rate_, 15)
                                                                : frame_rate_);
    surface->SetPts(timing.time_100ns);
    surface->SetDuration(timing.duration_100ns);
    const bool key_requested = force_idr_ || frame_number_ % config_.key_frame_interval == 0;
    if (key_requested && !RequestKeyFrame(surface)) return FailEncoder("keyframe request failed");
    // Request whole-picture QP for the existing budgeted desktop detail
    // refresh. Older drivers may accept the request but omit the result.
    const bool request_qp = !key_requested && PrioritizesHevcDetail() &&
        config_.UseDesktopRealtimeRateControl() &&
        surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_STATISTICS_FEEDBACK, true) == AMF_OK;
    if (component_->SubmitInput(surface) != AMF_OK) return FailEncoder("input submission failed");
    amf::AMFDataPtr data;
    const auto deadline = Clock::now() + std::chrono::milliseconds(250);
    while (Clock::now() < deadline) {
      const auto poll_started = Clock::now();
      const auto result = component_->QueryOutput(&data);
      if (result == AMF_OK && data) break;
      // Waiting cannot make progress if the encoder needs another input.
      if (result != AMF_REPEAT && result != AMF_OK) return FailEncoder("output query failed");
      if (Clock::now() - poll_started < std::chrono::microseconds(500)) WaitForOutput();
    }
    if (!data) return FailEncoder("output timed out");
    if (data->GetPts() != timing.time_100ns) return FailEncoder("unexpected output timestamp");
    amf::AMFBufferPtr buffer(data);
    if (!buffer || !buffer->GetNative() || !buffer->GetSize()) return FailEncoder("empty bitstream");
    const auto* bytes = static_cast<const uint8_t*>(buffer->GetNative());
    bool key_frame = false;
    if (!ValidateBitstream(bytes, buffer->GetSize(), key_frame) || (key_requested && !key_frame))
      return FailEncoder("invalid bitstream or missing keyframe");
    EncodedFrame encoded(bytes, buffer->GetSize(), raw.Width(), raw.Height());
    encoded.SetEncodedWidth(raw.Width());
    encoded.SetEncodedHeight(raw.Height());
    encoded.SetCapturedTimestamp(raw.CapturedTimestamp());
    encoded.SetEncodedTimestamp(clock_->CurrentTimeUs());
    encoded.SetFrameType(key_frame ? VideoFrameType::kVideoFrameKey : VideoFrameType::kVideoFrameDelta);
    if (codec_ == VideoCodecType::H264) {
      h264_parser_.ParseBitstream(bytes, buffer->GetSize());
      if (const auto qp = h264_parser_.GetLastSliceQp())
        encoded.SetQp(*qp, 0, 51, false, qp_limit_applied_ ? kDesktopMaxQp : -1);
    } else if (request_qp) {
      amf_int64 qp = -1;
      if (buffer->GetProperty(AMF_VIDEO_ENCODER_HEVC_STATISTIC_AVERAGE_QP, &qp) == AMF_OK &&
          qp >= 0 && qp <= 51)
        encoded.SetQp(static_cast<int>(qp), 0, 51, true,
                      !key_frame && qp_limit_applied_ ? kDesktopMaxQp : -1);
    }
    consecutive_failures_ = 0;
    force_idr_ = false;
    ++frame_number_;
    lock.unlock();
    if (callback) callback(encoded);
    return 0;
  }

 private:
  bool BindDevice(ID3D11Device* device) {
    auto* factory = AmfFactory();
    if (!factory || !device || (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED))
      return false;
    ComPtr<ID3D11DeviceContext> immediate;
    device->GetImmediateContext(&immediate);
    ComPtr<ID3D10Multithread> multithread;
    if (FAILED(immediate.As(&multithread))) return false;
    multithread->SetMultithreadProtected(TRUE);
    amf::AMFContextPtr context;
    if (factory->CreateContext(&context) != AMF_OK || !context ||
        context->InitDX11(device) != AMF_OK || context->GetDX11Device() != device) {
      if (context) context->Terminate();
      return false;
    }
    ResetComponent();
    if (context_) context_->Terminate();
    context_ = std::move(context);
    immediate_ = std::move(immediate);
    device_ = device;
    return true;
  }

  bool RecreateCpuDevice() {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D11Device> replacement;
    return SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
           SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                       D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                       D3D11_SDK_VERSION, &replacement, nullptr, nullptr)) &&
           BindDevice(replacement.Get());
  }

  template <typename T>
  bool SetProperty(amf::AMFComponent* component, const wchar_t* name, T value) const {
    const auto result = component->SetProperty(name, value);
    if (result == AMF_OK) return true;
    char property[96]{};
    WideCharToMultiByte(CP_UTF8, 0, name, -1, property, sizeof(property), nullptr, nullptr);
    LOG_WARN("{} rejected {} (AMF status {})", properties_.name,
             property, static_cast<int>(result));
    return false;
  }

  void ReadResolutionCaps(amf::AMFComponent* component) {
    amf::AMFCapsPtr caps;
    amf::AMFIOCapsPtr input;
    if (component->GetCaps(&caps) != AMF_OK || !caps ||
        caps->GetInputCaps(&input) != AMF_OK || !input) return;
    amf_int32 min_width = 0, max_width = 0, min_height = 0, max_height = 0;
    input->GetWidthRange(&min_width, &max_width);
    input->GetHeightRange(&min_height, &max_height);
    if (max_width < 2 || max_height < 2 || min_width > max_width || min_height > max_height)
      return;
    resolution_limits_ = {max_width, max_height};
    minimum_size_ = {std::max(2, min_width), std::max(2, min_height)};
  }

  std::pair<int, int> FitToCaps(int width, int height) const {
    return FitVideoResolution(width, height, 0, 0, resolution_limits_, 8192 * 8192);
  }

  bool PrioritizesHevcDetail() const {
    return codec_ == VideoCodecType::H265 &&
           config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
           config_.video_degradation_preference ==
               MiniRtcVideoDegradationPreferenceMaintainResolution;
  }

  bool Configure(int width, int height, bool fit_initial_size = false) {
    bool tuning_applied = false;
    if (ConfigureComponent(width, height, fit_initial_size, &tuning_applied)) return true;
    // Some drivers accept the optional properties but reject Init.
    if (!tuning_applied) return false;
    LOG_WARN("{} could not start with quality settings at {}x{}, retrying with defaults",
             properties_.name, width, height);
    return ConfigureComponent(width, height, fit_initial_size, nullptr);
  }

  bool ConfigureComponent(int width, int height, bool fit_initial_size, bool* tuning_applied) {
    if (!context_ || width < 2 || height < 2 || config_.key_frame_interval <= 0 ||
        config_.max_frame_rate <= 0 || config_.max_frame_rate > 240) return false;
    ResetComponent();
    amf::AMFComponentPtr component;
    auto result = AmfFactory()->CreateComponent(context_, properties_.component, &component);
    // Terminate before the AMF smart pointer releases the component, including
    // when a property or Init fails partway through configuration.
    auto terminate = [](amf::AMFComponent* failed) { failed->Terminate(); };
    std::unique_ptr<amf::AMFComponent, decltype(terminate)> terminate_on_failure(component, terminate);
    if (result != AMF_OK || !component) {
      LOG_WARN("{} unavailable (AMF status {})", properties_.name, static_cast<int>(result));
      return false;
    }
    const auto usage = config_.UseDesktopRealtimeRateControl()
                           ? properties_.ultra_low_latency : properties_.low_latency;
    if (!SetProperty(component, properties_.usage, usage)) return false;
    if (fit_initial_size) {
      ReadResolutionCaps(component);
      const auto size = FitToCaps(width, height);
      width = size.first;
      height = size.second;
    }
    size_t bytes = 0;
    if (width < minimum_size_.first || height < minimum_size_.second ||
        width > resolution_limits_.max_width || height > resolution_limits_.max_height ||
        !GetNv12FrameSize(width, height, &bytes))
      return false;
    const int fps = config_.av1_level.FrameRate(width, height, config_.max_frame_rate);
    const int bitrate = ClampEncoderTargetBitrate(config_.init_bitrate, config_.max_bitrate);
    if (tuning_applied && PrioritizesHevcDetail()) {
      *tuning_applied = SetProperty(component, AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET,
                                    amf_int64(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_QUALITY));
    }
    // AVC and HEVC document a maximum automatic period of 1000. For longer
    // intervals, Encode() already forces each IDR and inserts its headers.
    const int gop = codec_ != VideoCodecType::AV1 && config_.key_frame_interval > 1000
                        ? 0 : config_.key_frame_interval;
    if (!SetProperty(component, properties_.profile, properties_.profile_value) ||
        !SetProperty(component, properties_.rate_control, properties_.cbr) ||
        !SetProperty(component, properties_.bitrate, amf_int64(bitrate)) ||
        !SetProperty(component, properties_.frame_rate, AMFConstructRate(fps, 1)) ||
        !SetProperty(component, properties_.frame_size, AMFConstructSize(width, height)) ||
        !SetProperty(component, properties_.gop, amf_int64(gop)))
      return false;
    if (config_.video_content_type == MiniRtcVideoContentTypeScreenContent)
      SetProperty(component, properties_.filler_data, false);
    if (tuning_applied && config_.UseDesktopQualityPriority() && codec_ != VideoCodecType::AV1) {
      const auto property = codec_ == VideoCodecType::H265
                                ? AMF_VIDEO_ENCODER_HEVC_MAX_QP_P : AMF_VIDEO_ENCODER_MAX_QP;
      qp_limit_applied_ = SetProperty(component, property, amf_int64(kDesktopMaxQp));
      if (qp_limit_applied_) *tuning_applied = true;
    }
    // The capture GPU converter and libyuv's CPU path produce studio-range BT.601.
    const amf_int64 bt601 = AMF_VIDEO_CONVERTER_COLOR_PROFILE_601;
    if (!SetProperty(component, properties_.input_color, bt601) ||
        !SetProperty(component, properties_.output_color, bt601)) return false;
    if (codec_ == VideoCodecType::H264 &&
        !SetProperty(component, AMF_VIDEO_ENCODER_B_PIC_PATTERN, amf_int64(0)))
      return false;
    if (codec_ == VideoCodecType::AV1) {
      // The default requires 64x16 alignment, which excludes 1920x1080.
      if (!SetProperty(component, AMF_VIDEO_ENCODER_AV1_ALIGNMENT_MODE,
                       amf_int64(AMF_VIDEO_ENCODER_AV1_ALIGNMENT_MODE_NO_RESTRICTIONS))) return false;
      if (config_.av1_level.number && !SetProperty(component, AMF_VIDEO_ENCODER_AV1_LEVEL,
                                                 amf_int64(config_.av1_level.Index()))) return false;
    }
    result = component->Init(amf::AMF_SURFACE_NV12, width, height);
    if (result != AMF_OK) {
      LOG_WARN("{} rejected {}x{} (AMF status {})", properties_.name,
               width, height, static_cast<int>(result));
      return false;
    }
    component->SetProperty(properties_.query_timeout, amf_int64(4));
    if (!poll_timer_.IsValid())
      poll_timer_.Attach(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               TIMER_MODIFY_STATE | SYNCHRONIZE));
    component_ = std::move(component);
    terminate_on_failure.release();
    size_ = {width, height};
    frame_rate_ = fps;
    force_idr_ = true;
    return true;
  }

  bool EnsureConfigured(int width, int height) {
    if (HasPersistentHevcTimeout()) return false;
    if (component_ && size_ == std::make_pair(width, height)) return true;
    const bool device_lost = FAILED(device_->GetDeviceRemovedReason());
    if (device_lost && (capture_device_ || !RecreateCpuDevice())) {
      FailEncoder("D3D11 device unavailable");
      return false;
    }
    if (Configure(width, height)) return true;
    if (device_lost || consecutive_failures_ != 0 || FAILED(device_->GetDeviceRemovedReason()))
      FailEncoder("encoder could not reopen");
    return false;
  }

  int FailEncoder(const char* reason) {
    // Discard any queued output before accepting another PTS. Configure()
    // starts the replacement stream with a keyframe and fresh headers.
    ResetComponent();
    ++consecutive_failures_;
    LOG_WARN("{}: {}", properties_.name, reason);
    if (HasPersistentHevcTimeout())
      LOG_WARN("AMD AMF HEVC encoding stopped after repeated failures");
    return -1;
  }

  void ResetComponent() {
    if (component_) component_->Terminate();
    component_.Release();
    qp_limit_applied_ = false;
    size_ = {};
    frame_number_ = 0;
    av1_sequence_ = {};
    h264_parser_.Reset();
    sample_clock_.Reset();
  }

  int ChangeFrameRate(int fps) {
    if (!component_ || size_.first <= 0 || size_.second <= 0) return -1;
    fps = config_.av1_level.FrameRate(size_.first, size_.second, std::min(fps, config_.max_frame_rate));
    if (fps != frame_rate_ && component_->SetProperty(properties_.frame_rate, AMFConstructRate(fps, 1)) != AMF_OK)
      return -1;
    frame_rate_ = fps;
    return 0;
  }

  bool FillSurface(const RawFrame& raw, amf::AMFSurfacePtr& surface) {
    const auto* native = raw.NativeFrame();
    if (!native) return UploadCpuSurface(raw, surface);
    if (!SupportsNativeFrameInput(native->type)) return false;
    auto* texture = static_cast<ID3D11Texture2D*>(native->payload.d3d11_nv12.texture);
    if (!texture ||
        context_->AllocSurface(amf::AMF_MEMORY_DX11, amf::AMF_SURFACE_NV12,
                               raw.Width(), raw.Height(), &surface) != AMF_OK)
      return false;
    auto* plane = surface ? surface->GetPlaneAt(0) : nullptr;
    if (!plane) return false;
    auto* target = static_cast<ID3D11Texture2D*>(plane->GetNative());
    if (!target) return false;
    D3D11_TEXTURE2D_DESC desc{};
    target->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12 || desc.Width < raw.Width() || desc.Height < raw.Height()) return false;
    const D3D11_BOX box{0, 0, 0, raw.Width(), raw.Height(), 1};
    ComPtr<ID3D11Device> source_device;
    texture->GetDevice(&source_device);
    texture->GetDesc(&desc);
    ComPtr<IDXGIKeyedMutex> sync;
    if (source_device.Get() != device_.Get() || desc.Format != DXGI_FORMAT_NV12 ||
        desc.Width != raw.Width() || desc.Height != raw.Height() ||
        FAILED(texture->QueryInterface(IID_PPV_ARGS(&sync))) ||
        sync->AcquireSync(0, raw.IsDetailRepeat() ? 0 : 100) != S_OK)
      return false;
    // The encoder may keep its input for reference frames. Copy into an
    // AMF-owned surface before handing the capture slot back to its pool.
    immediate_->CopySubresourceRegion(target, 0, 0, 0, 0, texture, 0, &box);
    return SUCCEEDED(sync->ReleaseSync(0)) && SUCCEEDED(device_->GetDeviceRemovedReason());
  }

  bool UploadCpuSurface(const RawFrame& raw, amf::AMFSurfacePtr& surface) {
    const int width = static_cast<int>(raw.Width());
    const int height = static_cast<int>(raw.Height());
    const auto* pixels = raw.Buffer();
    if (context_->AllocSurface(amf::AMF_MEMORY_HOST, amf::AMF_SURFACE_NV12,
                               width, height, &surface) != AMF_OK || !surface)
      return false;

    auto* y = surface->GetPlaneAt(0);
    auto* uv = surface->GetPlaneAt(1);
    if (!y || !uv || y->GetHPitch() < width || uv->GetHPitch() < width ||
        y->GetHeight() < height || uv->GetHeight() < height / 2)
      return false;
    auto* y_pixels = static_cast<uint8_t*>(y->GetNative());
    auto* uv_pixels = static_cast<uint8_t*>(uv->GetNative());
    if (!y_pixels || !uv_pixels) return false;

    // AMF owns the plane offsets and padding, including during the DX11 upload.
    const auto* source_uv = pixels + static_cast<size_t>(width) * height;
    return libyuv::NV12Copy(pixels, width, source_uv, width, y_pixels, y->GetHPitch(),
                            uv_pixels, uv->GetHPitch(), width, height) == 0 &&
           surface->Convert(amf::AMF_MEMORY_DX11) == AMF_OK &&
           SUCCEEDED(device_->GetDeviceRemovedReason());
  }

  bool RequestKeyFrame(amf::AMFSurface* surface) const {
    return surface->SetProperty(properties_.force_picture, properties_.key_picture) == AMF_OK &&
           surface->SetProperty(properties_.insert_header, true) == AMF_OK &&
           (codec_ != VideoCodecType::H264 || surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true) == AMF_OK);
  }

  bool ValidateBitstream(const uint8_t* bytes, size_t size, bool& key) {
    if (codec_ == VideoCodecType::AV1) {
      Av1TemporalUnit unit;
      if (!ReadAv1TemporalUnit(bytes, size, av1_sequence_, unit) || !unit.has_picture ||
          !config_.av1_level.Allows(av1_sequence_.level_index, av1_sequence_.high_tier)) return false;
      key = unit.key_frame;
      return !key || unit.has_sequence;
    }
    const bool hevc = codec_ == VideoCodecType::H265;
    const auto nalus = wmf::AnnexBNalus(bytes, size, hevc);
    bool sps = false, pps = false, vps = !hevc, picture = false;
    for (const auto& nalu : nalus) {
      if (!hevc && nalu.type == 7 && !IsConstrainedBaselineSps(bytes + nalu.offset, nalu.size))
        return false;
      key |= nalu.IsKeySlice(hevc);
      picture |= hevc ? nalu.type <= 31 : (nalu.type == 1 || nalu.type == 5);
      sps |= nalu.type == (hevc ? 33 : 7);
      pps |= nalu.type == (hevc ? 34 : 8);
      vps |= hevc && nalu.type == 32;
    }
    return picture && (!key || (sps && pps && vps));
  }

  void WaitForOutput() {
    if (poll_timer_.IsValid()) {
      LARGE_INTEGER delay{};
      delay.QuadPart = -5'000;
      if (SetWaitableTimerEx(poll_timer_.Get(), &delay, 0, nullptr, nullptr, nullptr, 0) &&
          WaitForSingleObject(poll_timer_.Get(), 10) == WAIT_OBJECT_0) return;
      poll_timer_.Close();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  const std::shared_ptr<SystemClock> clock_;
  const VideoCodecType codec_;
  const AmfCodec& properties_;
  ComPtr<ID3D11Device> device_;
  const bool capture_device_;
  ComPtr<ID3D11DeviceContext> immediate_;
  amf::AMFContextPtr context_;
  amf::AMFComponentPtr component_;
  Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits> poll_timer_;
  mutable std::mutex mutex_;
  MediaCodecConfig config_;
  VideoResolutionLimits resolution_limits_{8192, 8192};
  std::pair<int, int> minimum_size_{2, 2};
  std::pair<int, int> size_;
  Av1Sequence av1_sequence_;
  H264BitstreamParser h264_parser_;
  EncoderSampleClock sample_clock_;
  std::atomic<unsigned> consecutive_failures_{0};
  uint64_t frame_number_ = 0;
  int frame_rate_ = 60;
  bool qp_limit_applied_ = false;
  bool force_idr_ = true;
};
}  // namespace

std::unique_ptr<MediaCodec> CreateAmfVideoEncoder(
    const std::shared_ptr<SystemClock>& clock, VideoCodecType codec,
    ID3D11Device* device, const MediaCodecConfig& config) {
  if (codec != VideoCodecType::H264 && codec != VideoCodecType::H265 &&
      codec != VideoCodecType::AV1) return nullptr;
  if (!AmfFactory()) return nullptr;
  if (device) {
    auto encoder = std::make_unique<AmfVideoEncoder>(clock, codec, device, true);
    if (encoder->Init(config) == 0) return encoder;
    return nullptr;
  }

  // CPU input still needs an AMD D3D11 device. Probe each adapter so an
  // integrated GPU without the requested codec cannot mask a discrete GPU.
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return nullptr;
  for (UINT index = 0;; ++index) {
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapters1(index, &adapter))) break;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc)) || desc.VendorId != kAmdAdapterVendorId) continue;
    constexpr UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    ComPtr<ID3D11Device> amd_device;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                 flags, nullptr, 0, D3D11_SDK_VERSION, &amd_device,
                                 nullptr, nullptr))) continue;
    auto encoder = std::make_unique<AmfVideoEncoder>(clock, codec, amd_device.Get(), false);
    if (encoder->Init(config) == 0) return encoder;
  }
  return nullptr;
}
}  // namespace minirtc
