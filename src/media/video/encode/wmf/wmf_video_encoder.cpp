#include "wmf_video_encoder.h"

#include <codecapi.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi.h>
#include <strmif.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <tuple>

#include "amd_hevc_adapter.h"
#ifdef MINIRTC_USE_AMF
#include "amf/amf_video_encoder.h"
#endif
#include "av1_temporal_unit.h"
#include "avt/svt_av1_encoder.h"
#include "d3d11_capture_feedback.h"
#include "encoder_input_timing.h"
#include "h264_bitstream_parser.h"
#include "video_encoder_factory.h"
#include "video_frame_cadence.h"
#include "wmf_encoder_burst_control.h"
#include "wmf/wmf_utils.h"

namespace minirtc {
namespace {
using wmf::ComPtr;
constexpr VideoResolutionLimits kWmfResolutionLimits{8192, 8192};

// One reader per transform. Encode waits for one notification at a time;
// the MF callback never references the encoder or its current frame.
class MftEventReader final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          IMFAsyncCallback> {
 public:
  explicit MftEventReader(IMFMediaEventGenerator* source) : source_(source) {}

  HRESULT Next(std::chrono::steady_clock::time_point deadline,
               ComPtr<IMFMediaEvent>& event) {
    if (!source_) return MF_E_SHUTDOWN;
    HRESULT hr = source_->BeginGetEvent(this, nullptr);
    if (FAILED(hr)) return hr;
    std::unique_lock lock(mutex_);
    if (!ready_.wait_until(lock, deadline, [this] { return completed_; })) {
      // Reset will shut down this transform. Break the reference back to it
      // even if a stalled driver never delivers the pending notification.
      source_.Reset();
      return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
    }
    event = std::move(event_);
    completed_ = false;
    return SUCCEEDED(status_) && !event ? E_UNEXPECTED : status_;
  }

  STDMETHODIMP GetParameters(DWORD* flags, DWORD* queue) override {
    // The default MF queue is serial. An unrelated work item can block both
    // NeedInput and HaveOutput. Next keeps only one request outstanding per MFT.
    *flags = 0;
    *queue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
    return S_OK;
  }

  STDMETHODIMP Invoke(IMFAsyncResult* result) override {
    ComPtr<IMFMediaEventGenerator> source;
    {
      std::lock_guard lock(mutex_);
      source = source_;
    }
    if (!source) return S_OK;
    ComPtr<IMFMediaEvent> event;
    const HRESULT hr = source->EndGetEvent(result, &event);
    {
      std::lock_guard lock(mutex_);
      event_ = std::move(event);
      status_ = hr;
      completed_ = true;
    }
    ready_.notify_one();
    return S_OK;
  }

 private:
  ComPtr<IMFMediaEventGenerator> source_;
  ComPtr<IMFMediaEvent> event_;
  std::mutex mutex_;
  std::condition_variable ready_;
  bool completed_ = false;
  HRESULT status_ = S_OK;
};

HRESULT SetUint(ICodecAPI* api, const GUID& key, ULONG value) {
  VARIANT variant{};
  variant.vt = VT_UI4;
  variant.ulVal = value;
  return api->SetValue(&key, &variant);
}

HRESULT EnumerateEncoders(VideoCodecType codec, IMFActivate*** activates, UINT32* count,
                          ID3D11Device* capture_device = nullptr) {
  MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, MFVideoFormat_NV12};
  MFT_REGISTER_TYPE_INFO output{MFMediaType_Video,
                                wmf::VideoSubtype(codec)};
  if (capture_device) {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    ComPtr<IMFAttributes> attributes;
    HRESULT hr = capture_device->QueryInterface(IID_PPV_ARGS(&dxgi));
    if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetDesc(&desc);
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attributes, 1);
    if (SUCCEEDED(hr)) hr = attributes->SetBlob(MFT_ENUM_ADAPTER_LUID,
        reinterpret_cast<const UINT8*>(&desc.AdapterLuid), sizeof(desc.AdapterLuid));
    if (FAILED(hr)) return hr;
    // Keep the legacy CPU/NVENC paths loadable on systems predating MFTEnum2.
    const auto enumerate = reinterpret_cast<decltype(&MFTEnum2)>(
        GetProcAddress(GetModuleHandleW(L"mfplat.dll"), "MFTEnum2"));
    if (!enumerate) return E_NOTIMPL;
    return enumerate(MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &input, &output,
        attributes.Get(), activates, count);
  }
  return MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                   MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &input,
                   &output, activates, count);
}

bool ValidConfig(const MediaCodecConfig& config) {
  size_t size = 0;
  return config.init_width > 0 && config.init_height > 0 &&
         config.init_width <= 8192 && config.init_height <= 8192 &&
         GetNv12FrameSize(config.init_width, config.init_height, &size) &&
         config.init_bitrate > 0 && config.max_bitrate > 0 &&
         config.max_frame_rate > 0 && config.max_frame_rate <= 240 &&
         config.key_frame_interval > 0;
}

// Resources that must move together when adopting a prepared HEVC stream.
struct WmfTransform {
  ComPtr<ID3D11Device> encoder_device_;
  ComPtr<IMFDXGIDeviceManager> device_manager_;
  ComPtr<IMFVideoSampleAllocatorEx> surface_allocator_;
  ComPtr<IMFTransform> encoder_;
  ComPtr<MftEventReader> event_reader_;
  Microsoft::WRL::Wrappers::HandleT<
      Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits> output_poll_timer_;
  ComPtr<ICodecAPI> api_;
  DWORD input_id_ = 0, output_id_ = 0;
  unsigned input_credit_ = 0;
  bool buffer_initialization_write_attempted_ = false;
  bool sample_qp_disabled_ = false;
  bool qp_limit_applied_ = false;
};
}  // namespace

class WmfVideoEncoder::Impl : public WmfTransform {
 public:
  Impl(std::shared_ptr<SystemClock> clock, VideoCodecType codec, ID3D11Device* device)
      : clock_(std::move(clock)), codec_(codec), capture_device_(device),
        capture_vendor_(D3D11AdapterVendorId(device)) {}
  ~Impl() {
    worker_.Call([this] {
      Reset();
      fallback_.reset();
    });
  }

  void Reset() {
    ++transform_generation_;
    active_amd_pair_.reset();
    event_reader_.Reset();
    output_poll_timer_.Close();
    api_.Reset();
    wmf::ShutdownTransform(encoder_);
    surface_allocator_.Reset();
    device_manager_.Reset();
    encoder_device_.Reset();
    input_credit_ = 0;
    for (auto& header : parameter_sets_) header.clear();
    parser_.Reset();
    av1_sequence_ = {};
    av1_packaging_ = Av1Packaging::Unknown;
    sequence_ = 0;
    burst_control_.Reset(buffer_duration_ms_);
    last_buffer_log_ms_ = -1;
    last_buffer_observation_bitrate_ = 0;
    last_buffer_request_bitrate_ = 0;
    opening_bitrate_ = config_.init_bitrate;
    buffer_initialization_write_attempted_ = false;
    sample_qp_disabled_ = false;
    qp_limit_applied_ = false;
    buffer_control_requested_ = false;
    force_idr_ = true;
    sample_clock_.Reset();
  }

  bool CanRetryEncoder(int width, int height) {
    if (retry_after_ == std::chrono::steady_clock::time_point{}) return true;
    if (width == config_.init_width && height == config_.init_height &&
        std::chrono::steady_clock::now() < retry_after_) return false;
    retry_after_ = {};
    reconfigure_ = true;
    return true;
  }

  bool IsDesktopH26x() const {
    return config_.video_content_type == MiniRtcVideoContentTypeScreenContent &&
           (codec_ == VideoCodecType::H264 || codec_ == VideoCodecType::H265);
  }

  bool UsingCpuAmf() const { return cpu_amf_limits_.load().max_width > 0; }

  bool TryCpuAmf(int width, int height) {
#ifdef MINIRTC_USE_AMF
    if (!capture_device_ && (codec_ == VideoCodecType::H264 || codec_ == VideoCodecType::AV1)) {
      config_.init_width = width;
      config_.init_height = height;
      fallback_ = CreateAmfVideoEncoder(clock_, codec_, nullptr, config_);
      if (fallback_) {
        std::atomic_store(&fallback_name_,
                          std::make_shared<const std::string>(fallback_->GetEncoderName()));
        fallback_->SetInputFrameRate(input_frame_rate_);
        const auto caps = fallback_->GetEncoderResolutionLimits();
        cpu_amf_limits_.store({std::min(caps.max_width, kWmfResolutionLimits.max_width),
                               std::min(caps.max_height, kWmfResolutionLimits.max_height)});
        LOG_INFO("Using {} for CPU input after Media Foundation failed", fallback_->GetEncoderName());
        return true;
      }
    }
#endif
    return false;
  }

  bool StartSoftwareFallback(int width, int height) {
    cpu_amf_limits_.store({0, 0});
    fallback_.reset();
    std::atomic_store(&fallback_name_, std::shared_ptr<const std::string>{});
    config_.init_width = width;
    config_.init_height = height;
    config_.average_bitrate = config_.init_bitrate;
    auto software = VideoEncoderFactory::CreateVideoEncoder(clock_, false, codec_);
    if (!software || software->Init(config_) != 0) {
      retry_after_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      LOG_WARN("Software {} initialization failed at {}x{}", CodecName(), width, height);
      return false;
    }
    if (codec_ == VideoCodecType::H264) software->SetTargetFrameRate(input_frame_rate_);
    using_svt_ = codec_ == VideoCodecType::AV1;
    fallback_ = std::move(software);
    std::atomic_store(&fallback_name_,
                      std::make_shared<const std::string>(fallback_->GetEncoderName()));
    LOG_INFO("Using {} for CPU input", fallback_->GetEncoderName());
    // Keep the new backend if this frame needs scaling. The next frame will
    // use its published resolution limits.
    return fallback_->PrepareEncodeResolution(width, height) == std::make_pair(width, height);
  }

  void ConfigureBufferControl(const char* phase, bool verify_current) {
    if (!buffer_control_requested_) return;
    // Capability and writability are configuration-dependent. An optional
    // property rejected before media types are negotiated must not poison the
    // live encoder. These three initialization phases are the only retries;
    // frame processing retains the bounded dynamic failure cache.
    const HRESULT support_hr = api_->IsSupported(&CODECAPI_AVEncCommonBufferSize);
    const bool supported = support_hr == S_OK;
    HRESULT range_hr = E_NOTIMPL;
    VARTYPE minimum_type = VT_EMPTY, maximum_type = VT_EMPTY,
            step_type = VT_EMPTY;
    std::optional<WmfEncoderBurstControl::Range> range;
    if (supported) {
      VARIANT minimum{}, maximum{}, step{};
      range_hr = api_->GetParameterRange(
          &CODECAPI_AVEncCommonBufferSize, &minimum, &maximum, &step);
      minimum_type = minimum.vt;
      maximum_type = maximum.vt;
      step_type = step.vt;
      if (range_hr == S_OK && minimum.vt == VT_UI4 && maximum.vt == VT_UI4 &&
          (step.vt == VT_UI4 || step.vt == VT_EMPTY) &&
          minimum.ulVal <= maximum.ulVal &&
          maximum.ulVal > 0)
        range = WmfEncoderBurstControl::Range{
            minimum.ulVal, maximum.ulVal,
            step.vt == VT_EMPTY ? 1u : step.ulVal};
      VariantClear(&minimum);
      VariantClear(&maximum);
      VariantClear(&step);
    }
    burst_control_.Configure(supported, range);
    LOG_DEBUG("WMF encoder burst control: phase={} buffer_ms={} "
              "initial_buffer_ms={} recovery_buffer_ms={} "
              "target_bps={} supported={} "
              "support_status=0x{:08x} range_known={} range_min={} "
              "range_max={} range_step={} range_status=0x{:08x} "
              "range_types={}/{}/{}",
              phase, buffer_duration_ms_, initial_buffer_duration_ms_,
              std::max(buffer_duration_ms_,
                       WmfEncoderBurstControl::kRecoveryBufferMs),
              config_.init_bitrate, supported,
              static_cast<uint32_t>(support_hr),
              range.has_value(), range ? range->minimum : 0,
              range ? range->maximum : 0, range ? range->step : 0,
              static_cast<uint32_t>(range_hr), minimum_type, maximum_type,
              step_type);
    const auto request = burst_control_.InitialRequest(
        config_.init_bitrate, initial_buffer_duration_ms_);
    if (!request) return;
    if (verify_current) {
      VARIANT readback{};
      const HRESULT read_hr =
          api_->GetValue(&CODECAPI_AVEncCommonBufferSize, &readback);
      const auto actual = read_hr == S_OK && readback.vt == VT_UI4
          ? std::optional<uint32_t>(readback.ulVal) : std::nullopt;
      const VARTYPE read_type = readback.vt;
      VariantClear(&readback);
      const bool confirmed =
          burst_control_.VerifyInitialization(*request, actual);
      LOG_DEBUG("WMF encoder buffer verification: phase={} requested_bytes={} "
                "readback_bytes={} readback_known={} confirmed={} "
                "readback_status=0x{:08x} readback_type={}",
                phase, request->bytes, actual.value_or(0), actual.has_value(),
                confirmed, static_cast<uint32_t>(read_hr), read_type);
      if (confirmed) {
        // Preserve a valid early setting even when a static MFT stops allowing
        // writes after type negotiation; do not overwrite it just to verify it.
        LogBufferState(phase, config_.init_bitrate);
        return;
      }
    }
    UpdateBufferSize(config_.init_bitrate, true, phase);
  }

  void LogBufferState(const char* phase, int bitrate) {
    const auto actual = burst_control_.observed_bytes();
    // This is a property observation, not proof of bitstream HRD compliance or
    // a per-frame cap. Fixed bytes have a different duration after BWE changes.
    LOG_INFO("WMF encoder buffer state: encoder={} phase={} policy={} "
              "dynamic_capability={} writes_enabled={} "
              "initial_confirmed={} initial_bytes={} initial_bps={} "
              "last_requested_bytes={} last_request_bps={} "
              "readback_known={} readback_bytes={} target_bps={} "
              "readback_equivalent_ms={:.3f} recovery_only={} "
              "verification_scope=property",
              static_cast<void*>(encoder_.Get()), phase,
              burst_control_.policy_name(), burst_control_.dynamic_state_name(),
              burst_control_.writes_enabled(), burst_control_.initial_confirmed(),
              burst_control_.initial_bytes().value_or(0), opening_bitrate_,
              burst_control_.requested_bytes().value_or(0),
              last_buffer_request_bitrate_, actual.has_value(),
              actual.value_or(0), bitrate,
              actual && bitrate > 0 ? double(*actual) * 8000 / bitrate : 0.0,
              burst_control_.tighter_failed());
    last_buffer_log_ms_ = clock_->CurrentTimeMs();
    last_buffer_observation_bitrate_ = bitrate;
  }

  void ObserveBufferSize(int bitrate, bool keyframe) {
    const int64_t now_ms = clock_->CurrentTimeMs();
    // BWE can update many times per second. Bound read-only property queries
    // and state logs even when bitrate changes; encoded IDRs are still checked.
    const int interval_ms = bitrate == last_buffer_observation_bitrate_
                                ? 5000 : 1000;
    if (!keyframe && last_buffer_log_ms_ >= 0 &&
        now_ms - last_buffer_log_ms_ < interval_ms)
      return;
    // Read-only monitoring continues after writes stop, including after an
    // encoded IDR. It detects late/unknown readback without retrying SetValue.
    VARIANT readback{};
    const HRESULT hr = api_->GetValue(&CODECAPI_AVEncCommonBufferSize, &readback);
    burst_control_.ObserveRuntime(hr == S_OK && readback.vt == VT_UI4
        ? std::optional<uint32_t>(readback.ulVal) : std::nullopt);
    LOG_DEBUG("WMF encoder buffer observation: status=0x{:08x} type={}",
              static_cast<uint32_t>(hr), readback.vt);
    VariantClear(&readback);
    LogBufferState("runtime_observation", bitrate);
  }

  void UpdateBufferSize(int bitrate, bool keyframe,
                        const char* phase = "dynamic") {
    if (!api_ || !buffer_control_requested_) return;
    const bool initializing = std::strcmp(phase, "dynamic") != 0;
    if (initializing && !burst_control_.writes_enabled()) return;
    if (!initializing && sequence_ == 0) {
      // The negotiated initial allowance includes the first IDR, including an
      // explicit initialization experiment. Probe runtime changes after output.
      ObserveBufferSize(bitrate, false);
      return;
    }
    // At most one tighter attempt and one legacy fallback. Driver capability
    // and failures are cached for this MFT; optional writes never reconfigure
    // it or prevent a pending keyframe from being encoded.
    for (int attempt = 0; attempt < (initializing ? 1 : 2); ++attempt) {
      const auto request = initializing
          ? burst_control_.InitialRequest(bitrate, initial_buffer_duration_ms_)
          : burst_control_.Next(bitrate, keyframe);
      if (!request) {
        if (!initializing) ObserveBufferSize(bitrate, false);
        return;
      }
      const HRESULT writable =
          api_->IsModifiable(&CODECAPI_AVEncCommonBufferSize);
      if (initializing && writable != S_FALSE)
        buffer_initialization_write_attempted_ = true;
      const HRESULT hr = writable == S_FALSE
          ? E_ACCESSDENIED
          : SetUint(api_.Get(), CODECAPI_AVEncCommonBufferSize, request->bytes);
      VARIANT readback{};
      const HRESULT read_hr =
          api_->GetValue(&CODECAPI_AVEncCommonBufferSize, &readback);
      const auto actual = read_hr == S_OK && readback.vt == VT_UI4
          ? std::optional<uint32_t>(readback.ulVal) : std::nullopt;
      const VARTYPE read_type = readback.vt;
      VariantClear(&readback);
      // ICodecAPI::SetValue can return S_FALSE for a read-only property;
      // that is not an accepted write even though SUCCEEDED(S_FALSE) is true.
      bool retry = false;
      if (initializing)
        burst_control_.CompleteInitialization(*request, hr == S_OK, actual);
      else
        retry = burst_control_.Complete(*request, hr == S_OK, actual);
      last_buffer_request_bitrate_ = bitrate;
      const bool readback_mismatch = actual &&
          !WmfEncoderBurstControl::ReadbackSatisfies(*request, *actual);
      // Log each bounded write, including successful bitrate-driven changes.
      // Read-only steady-state observations remain rate limited.
      LOG_DEBUG("WMF encoder buffer: phase={} target_bps={} requested_bytes={} "
                  "readback_bytes={} "
                  "readback_known={} readback_mismatch={} buffer_ms={} "
                  "keyframe={} write_accepted={} "
                  "status=0x{:08x} modifiable_status=0x{:08x} "
                  "readback_status=0x{:08x} readback_type={} "
                  "legacy_fallback={} request_confirmed={}",
                  phase, bitrate, request->bytes, actual.value_or(0),
                  actual.has_value(),
                  readback_mismatch,
                  request->duration_ms, keyframe, hr == S_OK,
                  static_cast<uint32_t>(hr), static_cast<uint32_t>(writable),
                  static_cast<uint32_t>(read_hr), read_type,
                  burst_control_.tighter_failed(),
                  hr == S_OK && actual && !readback_mismatch);
      LogBufferState(phase, bitrate);
      if (!retry) return;
    }
  }

  HRESULT Configure(IMFActivate* activation, ID3D11Device* encoder_device,
                    bool configure_buffer,
                    bool* applied_tuning = nullptr,
                    bool* applied_reference_limit = nullptr) {
    WCHAR vendor[32]{};
    const bool has_vendor = SUCCEEDED(activation->GetString(
        MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, vendor, ARRAYSIZE(vendor), nullptr));
    const bool is_quick_sync = has_vendor && _wcsicmp(vendor, L"VEN_8086") == 0;
    const bool is_amd = capture_vendor_ == kAmdAdapterVendorId ||
                        (has_vendor && _wcsicmp(vendor, L"VEN_1002") == 0);
    const bool screen_content =
        config_.video_content_type == MiniRtcVideoContentTypeScreenContent;
    const bool amd_quality_hevc = is_amd && screen_content && codec_ == VideoCodecType::H265 &&
        config_.video_degradation_preference == MiniRtcVideoDegradationPreferenceMaintainResolution;
    quick_sync_desktop_ = is_quick_sync && screen_content &&
        (codec_ == VideoCodecType::H264 || codec_ == VideoCodecType::H265);
    // Avoid dynamic HRD limits on Intel. They can truncate AVC or reject
    // an entire HEVC picture. HEVC uses a static allowance below.
    // AMD HEVC can latch the small startup buffer even as MeanBitRate
    // increases. Leave buffer sizing to the driver for resolution priority.
    buffer_control_requested_ = configure_buffer && buffer_duration_ms_ > 0 &&
        screen_content && !quick_sync_desktop_ && !amd_quality_hevc;
    if (!buffer_control_requested_) burst_control_.Reset(0);
    HRESULT hr = activation->ActivateObject(IID_PPV_ARGS(&encoder_));
    if (FAILED(hr)) return hr;
    ComPtr<IMFAttributes> attributes;
    hr = encoder_->GetAttributes(&attributes);
    if (FAILED(hr)) return hr;
    if (MFGetAttributeUINT32(attributes.Get(), MF_TRANSFORM_ASYNC, FALSE)) {
      hr = attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
      if (FAILED(hr)) return hr;
      ComPtr<IMFMediaEventGenerator> events;
      hr = encoder_.As(&events);
      if (FAILED(hr)) return hr;
      event_reader_ = Microsoft::WRL::Make<MftEventReader>(events.Get());
      if (!event_reader_) return E_OUTOFMEMORY;
    }
    if (encoder_device) {
      if (!MFGetAttributeUINT32(attributes.Get(), MF_SA_D3D11_AWARE, FALSE))
        return MF_E_UNSUPPORTED_D3D_TYPE;
      if (encoder_device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
        return MF_E_UNSUPPORTED_D3D_TYPE;
      ComPtr<ID3D11DeviceContext> immediate;
      ComPtr<ID3D10Multithread> multithread;
      encoder_device->GetImmediateContext(&immediate);
      hr = immediate.As(&multithread);
      if (FAILED(hr)) return hr;
      multithread->SetMultithreadProtected(TRUE);
      UINT token = 0;
      hr = MFCreateDXGIDeviceManager(&token, &device_manager_);
      if (SUCCEEDED(hr)) hr = device_manager_->ResetDevice(encoder_device, token);
      if (SUCCEEDED(hr)) hr = encoder_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
          reinterpret_cast<ULONG_PTR>(device_manager_.Get()));
      if (FAILED(hr)) return hr;
      encoder_device_ = encoder_device;
    }
    DWORD inputs = 0, outputs = 0;
    hr = encoder_->GetStreamCount(&inputs, &outputs);
    if (FAILED(hr) || inputs != 1 || outputs != 1) return E_UNEXPECTED;
    input_id_ = output_id_ = 0;
    hr = encoder_->GetStreamIDs(1, &input_id_, 1, &output_id_);
    if (FAILED(hr) && hr != E_NOTIMPL) return hr;
    hr = encoder_.As(&api_);
    if (FAILED(hr)) return hr;
    hr = SetUint(api_.Get(), CODECAPI_AVEncCommonRateControlMode,
                 eAVEncCommonRateControlMode_CBR);
    if (FAILED(hr)) return hr;
#ifdef CODECAPI_AVEncVideoEnableSpatialAdaptiveQuantization
    if (applied_tuning && config_.UseDesktopRealtimeRateControl() &&
        api_->IsSupported(&CODECAPI_AVEncVideoEnableSpatialAdaptiveQuantization) == S_OK) {
      VARIANT aq{};
      aq.vt = VT_BOOL;
      aq.boolVal = VARIANT_FALSE;
      *applied_tuning = SUCCEEDED(api_->SetValue(
          &CODECAPI_AVEncVideoEnableSpatialAdaptiveQuantization, &aq));
    }
#endif
    // MaxQP is a static MFT option. Retry without optional tuning if a
    // driver accepts the property but rejects the subsequent media type.
#ifdef CODECAPI_AVEncVideoMaxQP
    // Quick Sync can accept a low MaxQP but truncate the first AVC picture.
    if (applied_tuning && !quick_sync_desktop_ && config_.UseDesktopQualityPriority() &&
        codec_ != VideoCodecType::AV1 &&
        api_->IsSupported(&CODECAPI_AVEncVideoMaxQP) == S_OK &&
        SetUint(api_.Get(), CODECAPI_AVEncVideoMaxQP, kDesktopMaxQp) == S_OK) {
      qp_limit_applied_ = true;
      *applied_tuning = true;
    }
#endif
    VARIANT low_latency{};
    low_latency.vt = VT_BOOL;
    low_latency.boolVal = VARIANT_TRUE;
    api_->SetValue(&CODECAPI_AVLowLatencyMode, &low_latency);
    SetUint(api_.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    SetUint(api_.Get(), CODECAPI_AVEncMPVGOPSize, config_.key_frame_interval);
    ULONG quality_vs_speed = 0;
    if (applied_tuning && (quick_sync_desktop_ || amd_quality_hevc)) {
      switch (config_.video_degradation_preference) {
        case MiniRtcVideoDegradationPreferenceMaintainResolution:
          quality_vs_speed = 70;
          break;
        case MiniRtcVideoDegradationPreferenceBalanced:
          quality_vs_speed = 50;
          break;
        case MiniRtcVideoDegradationPreferenceMaintainFrameRate:
          break;
      }
    }
    const auto set_quality_vs_speed = [&] {
      const HRESULT result = SetUint(api_.Get(), CODECAPI_AVEncCommonQualityVsSpeed,
                                     quality_vs_speed);
      if (quality_vs_speed > 0 && result == S_OK) *applied_tuning = true;
      return result;
    };
    HRESULT speed_hr = set_quality_vs_speed();

    const bool limit_references = applied_reference_limit && quick_sync_desktop_ &&
        codec_ == VideoCodecType::H265 &&
        config_.video_degradation_preference == MiniRtcVideoDegradationPreferenceBalanced;
    const auto set_reference_limit = [&] {
      *applied_reference_limit =
          SetUint(api_.Get(), CODECAPI_AVEncVideoMaxNumRefFrame, 1) == S_OK;
    };
    if (limit_references) set_reference_limit();

    // Offer the optional HRD setting before media-type negotiation, when an
    // MFT can still accept static options. Recheck after stream start rather
    // than assuming
    // SetValue(S_OK) or an early readback proves the live HRD configuration.
    ConfigureBufferControl("before_types", false);

    ComPtr<IMFMediaType> output, input;
    hr = MFCreateMediaType(&output);
    if (FAILED(hr)) return hr;
    output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    output->SetGUID(MF_MT_SUBTYPE,
                    wmf::VideoSubtype(codec_));
    output->SetUINT32(MF_MT_AVG_BITRATE, config_.init_bitrate);
    output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    // AVC Baseline also forbids B pictures if the driver ignores the
    // B-picture property. HEVC Main is the negotiated 8-bit 4:2:0 profile.
    const UINT32 profile = codec_ == VideoCodecType::AV1 ? UINT32(eAVEncAV1VProfile_Main_420_8)
                           : codec_ == VideoCodecType::H265 ? UINT32(eAVEncH265VProfile_Main_420_8)
                                 : UINT32(eAVEncH264VProfile_Base);
    output->SetUINT32(MF_MT_MPEG2_PROFILE, profile);
    if (codec_ == VideoCodecType::AV1 && config_.av1_level.number)
      output->SetUINT32(MF_MT_MPEG2_LEVEL, config_.av1_level.Index());
    MFSetAttributeSize(output.Get(), MF_MT_FRAME_SIZE, config_.init_width,
                       config_.init_height);
    quality_fps_limit_ = 0;
    const auto preference = config_.video_degradation_preference;
    if (applied_tuning && quick_sync_desktop_ && cadence_changes_supported_ &&
        (preference == MiniRtcVideoDegradationPreferenceMaintainResolution ||
         (preference == MiniRtcVideoDegradationPreferenceBalanced && codec_ == VideoCodecType::H265))) {
      quality_fps_limit_ = FrameRateForBitrate(config_.init_bitrate);
      if (quality_fps_limit_ < config_.max_frame_rate) *applied_tuning = true;
    }
    const int fps = codec_ == VideoCodecType::AV1
        ? config_.av1_level.FrameRate(config_.init_width, config_.init_height, config_.max_frame_rate)
        : FrameRateCeiling();
    MFSetAttributeRatio(output.Get(), MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(output.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    hr = encoder_->SetOutputType(output_id_, output.Get(), 0);
    if (FAILED(hr)) return hr;
    hr = MFCreateMediaType(&input);
    if (FAILED(hr)) return hr;
    output->CopyAllItems(input.Get());
    input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    input->DeleteItem(MF_MT_MPEG2_PROFILE);
    input->DeleteItem(MF_MT_MPEG2_LEVEL);
    input->DeleteItem(MF_MT_AVG_BITRATE);
    input->SetUINT32(MF_MT_DEFAULT_STRIDE, config_.init_width);
    hr = encoder_->SetInputType(input_id_, input.Get(), 0);
    if (FAILED(hr)) return hr;
    if (capture_device_) {
      hr = MFCreateVideoSampleAllocatorEx(IID_PPV_ARGS(&surface_allocator_));
      if (SUCCEEDED(hr)) hr = surface_allocator_->SetDirectXManager(device_manager_.Get());
      if (SUCCEEDED(hr)) hr = surface_allocator_->InitializeSampleAllocatorEx(
          2, 8, nullptr, input.Get());
      if (FAILED(hr)) return hr;
    }
    if (speed_hr != S_OK) speed_hr = set_quality_vs_speed();
    if (limit_references && !*applied_reference_limit) set_reference_limit();
    hr = SetUint(api_.Get(), CODECAPI_AVEncCommonMeanBitRate,
                 config_.init_bitrate);
    if (FAILED(hr)) return hr;
    // At very low rates the Intel HEVC default HRD can reject even a
    // maximum-QP desktop IDR (MEError on every open). Reserve half a bit
    // per pixel for that picture without raising the media target.
    // At high rates a new stream can spend most of a second's budget on
    // the IDR and its first delta. Limit that burst at negotiation time,
    // keeping the same per-pixel minimum and the driver-default retry.
    const int pixels = config_.init_width * config_.init_height;
    const bool limit_refresh =
        (IsFixedSizeDesktop() || preference == MiniRtcVideoDegradationPreferenceBalanced) &&
        config_.init_bitrate >= pixels;
    if (configure_buffer && quick_sync_desktop_ && codec_ == VideoCodecType::H265 &&
        (4LL * config_.init_bitrate < pixels || limit_refresh)) {
      constexpr int64_t kRefreshBufferMs = 480;
      const int bytes = std::max(pixels / 16, static_cast<int>(
          kRefreshBufferMs * config_.init_bitrate / 8000));
      const auto status = SetUint(api_.Get(), CODECAPI_AVEncCommonBufferSize,
                                  bytes);
      buffer_initialization_write_attempted_ = status == S_OK;
      LOG_DEBUG("Quick Sync HEVC IDR allowance: bytes={} bitrate={} status=0x{:08x}",
                bytes, config_.init_bitrate, static_cast<uint32_t>(status));
    }
    ConfigureBufferControl("types_ready", true);
    hr = encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) return hr;
    hr = encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) return hr;
    if (!event_reader_ && is_amd) {
      output_poll_timer_.Attach(CreateWaitableTimerExW(
          nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
          TIMER_MODIFY_STATE | SYNCHRONIZE));
    }
    VARIANT speed{};
    const HRESULT read_hr = api_->GetValue(&CODECAPI_AVEncCommonQualityVsSpeed,
                                           &speed);
    LOG_INFO("WMF encoder speed: requested={} readback={} set_status=0x{:08x}",
             quality_vs_speed,
             read_hr == S_OK && speed.vt == VT_UI4 ? int64_t(speed.ulVal) : -1,
             static_cast<uint32_t>(speed_hr));
    VariantClear(&speed);
    if (quick_sync_desktop_ && codec_ == VideoCodecType::H265) {
      VARIANT references{};
      const HRESULT status = api_->GetValue(&CODECAPI_AVEncVideoMaxNumRefFrame,
                                            &references);
      LOG_INFO("Quick Sync HEVC reference frames: requested={} readback={}",
               limit_references ? "1" : "driver_default",
               status == S_OK && references.vt == VT_UI4 ? int64_t(references.ulVal) : -1);
      VariantClear(&references);
    }
    ConfigureBufferControl("streaming", true);
    if (!buffer_control_requested_)
      LogBufferState("without_optional_buffer", config_.init_bitrate);
    StartCadence(config_.init_bitrate, fps);
    if (quality_fps_limit_ > 0 && fps < config_.max_frame_rate)
      LOG_INFO("Quick Sync {} quality frame rate: {} fps for {}x{} at {} bps (ceiling {} fps)",
               CodecName(), fps, config_.init_width, config_.init_height,
               config_.init_bitrate, config_.max_frame_rate);
    bitrate_read_only_ = false;
    last_rate_restart_ms_ = -1;
    return S_OK;
  }

  void StartCadence(int bitrate, int fps) {
    streaming_bitrate_ = bitrate;
    streaming_fps_ = candidate_fps_ = fps;
    rate_change_since_ms_ = -1;
    last_keyframe_ms_ = -1;
    last_keyframe_bytes_ = 0;
    delta_bytes_since_keyframe_ = 0;
    recent_delta_sizes_ = {};
    quality_cadence_ = {};
    last_fps_hint_ms_ = -1;
    recovery_frames_ = 0;
  }

  const char* CodecName() const {
    if (codec_ == VideoCodecType::AV1) return "AV1";
    return codec_ == VideoCodecType::H265 ? "H.265" : "H.264";
  }

  HRESULT OpenCandidate(const wmf::EncoderCandidate& candidate) {
    auto* activation = candidate.activation.Get();
    ComPtr<ID3D11Device> encoder_device = capture_device_;
    if (capture_vendor_ == kIntelAdapterVendorId &&
        (codec_ == VideoCodecType::H264 || codec_ == VideoCodecType::H265) &&
        config_.video_content_type == MiniRtcVideoContentTypeScreenContent) {
      // Starting or restarting a Quick Sync MFT on the capture device
      // can invalidate the capture pool's keyed mutexes. Each transform gets
      // its own device on the same adapter, including a prepared replacement.
      ComPtr<IDXGIDevice> dxgi_device;
      ComPtr<IDXGIAdapter> adapter;
      HRESULT hr = capture_device_.As(&dxgi_device);
      if (SUCCEEDED(hr)) hr = dxgi_device->GetAdapter(&adapter);
      if (FAILED(hr)) return hr;
      hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                             D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                             D3D11_SDK_VERSION, encoder_device.ReleaseAndGetAddressOf(),
                             nullptr, nullptr);
      if (FAILED(hr)) return hr;
    } else if (candidate.adapter) {
      const HRESULT hr = D3D11CreateDevice(candidate.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN,
          nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
          &encoder_device, nullptr, nullptr);
      if (FAILED(hr)) {
        LOG_WARN("Could not create AMD HEVC D3D11 device (0x{:08x})", static_cast<uint32_t>(hr));
        return MF_E_UNSUPPORTED_D3D_TYPE;
      }
    }
    bool applied_tuning = false;
    bool applied_reference_limit = false;
    const auto retry = [&](bool configure_buffer, bool* tuning = nullptr) {
      Reset();
      const HRESULT shutdown_hr = activation->ShutdownObject();
      return FAILED(shutdown_hr) ? shutdown_hr
                                 : Configure(activation, encoder_device.Get(), configure_buffer, tuning);
    };
    HRESULT hr = Configure(activation, encoder_device.Get(), !use_driver_buffer_,
                           &applied_tuning, &applied_reference_limit);
    if (FAILED(hr) && applied_reference_limit) {
      // A driver can accept the limit but reject the stream. Keep the
      // balanced quality/speed preset on the retry with driver defaults.
      applied_tuning = false;
      hr = retry(!use_driver_buffer_, &applied_tuning);
    }
    if (FAILED(hr) && applied_tuning) hr = retry(!use_driver_buffer_);
    if (FAILED(hr) && buffer_initialization_write_attempted_) {
      // Even an accepted optional property can make subsequent media-type
      // negotiation or stream start fail. Reactivate this same MFT once
      // with no HRD writes before falling back to another encoder. This
      // path runs only during initialization, never for dynamic updates.
      LOG_DEBUG("WMF encoder retry without optional buffer control: "
                "initialization_status=0x{:08x}",
                static_cast<uint32_t>(hr));
      hr = retry(false);
    }
    if (FAILED(hr)) {
      Reset();
      activation->ShutdownObject();
      return hr;
    }
    WCHAR name[256]{};
    activation->GetString(MFT_FRIENDLY_NAME_Attribute, name, 256, nullptr);
    char utf8[1024]{};
    WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8), nullptr,
                        nullptr);
    LOG_INFO("Media Foundation hardware {} encoder: {}",
             CodecName(), utf8);
    if (candidate.adapter) {
      active_amd_pair_ = candidate.pair;
      DXGI_ADAPTER_DESC1 desc{};
      if (SUCCEEDED(candidate.adapter->GetDesc1(&desc))) {
        char device_name[256]{};
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, device_name,
                            sizeof(device_name), nullptr, nullptr);
        LOG_INFO("Bound AMD HEVC MFT to D3D11 adapter {} (LUID {:08x}:{:08x})",
                 device_name, static_cast<uint32_t>(desc.AdapterLuid.HighPart),
                 static_cast<uint32_t>(desc.AdapterLuid.LowPart));
      }
    }
    activation->DetachObject();
    return S_OK;
  }

  HRESULT Initialize() {
    Reset();
    const auto size = std::make_pair(config_.init_width, config_.init_height);
    if (failed_amd_size_ != size) {
      failed_amd_pairs_.clear();
      failed_amd_size_ = size;
    }
    if (FAILED(worker_.Status())) return worker_.Status();
    IMFActivate** activations = nullptr;
    UINT32 count = 0;
    HRESULT hr = EnumerateEncoders(codec_, &activations, &count, capture_device_.Get());
    if (FAILED(hr)) return hr;
    std::vector<wmf::EncoderCandidate> candidates(count);
    for (UINT32 i = 0; i < count; ++i) candidates[i].activation.Attach(activations[i]);
    CoTaskMemFree(activations);
    if (codec_ == VideoCodecType::H265 && !capture_device_)
      wmf::BindAmdHevcAdapters(candidates);

    reconfigure_ = false;
    bool format_rejected = false;
    hr = MF_E_TOPO_CODEC_NOT_FOUND;
    for (const auto& candidate : candidates) {
      if (candidate.adapter && std::find(failed_amd_pairs_.begin(), failed_amd_pairs_.end(),
                                         candidate.pair) != failed_amd_pairs_.end())
        continue;
      hr = OpenCandidate(candidate);
      if (abandoned_) return E_ABORT;
      if (SUCCEEDED(hr)) return hr;
      format_rejected |= hr == MF_E_INVALIDMEDIATYPE || hr == E_INVALIDARG ||
                         hr == E_OUTOFMEMORY;
      LOG_DEBUG("Hardware {} MFT initialization failed: 0x{:08x}",
                CodecName(), static_cast<uint32_t>(hr));
    }
    // An unavailable adapter must not mask a size rejection on another GPU.
    return format_rejected ? MF_E_INVALIDMEDIATYPE : hr;
  }

  unsigned CacheHeaders(const uint8_t* data,
                        const std::vector<wmf::Nalu>& nalus,
                        unsigned already_present = 0) {
    // HEVC uses consecutive VPS/SPS/PPS types 32..34, AVC uses SPS/PPS 7..8.
    const bool hevc = codec_ == VideoCodecType::H265;
    unsigned present = 0;
    for (const auto& nalu : nalus) {
      const int index = nalu.type - (hevc ? 32 : 7);
      if (index < 0 || index >= (hevc ? 3 : 2)) continue;
      if (already_present & (1u << index)) continue;
      present |= 1u << index;
      auto& header = parameter_sets_[index];
      header = {0, 0, 0, 1};
      header.insert(header.end(), data + nalu.offset,
                    data + nalu.offset + nalu.size);
    }
    return present;
  }

  enum class Av1Packaging { Unknown, Obu, Ivf };

  HRESULT UnwrapAv1(std::vector<uint8_t>& bytes) {
    // Intel MFTs can emit IVF, even when MF_MT_SUBTYPE is AV01. Some sessions
    // start directly with an IVF frame record instead of repeating DKIF.
    size_t offset = 0;
    if (bytes.size() >= 4 && std::memcmp(bytes.data(), "DKIF", 4) == 0) {
      if (bytes.size() < 32 || bytes[4] || bytes[5] ||
          std::memcmp(bytes.data() + 8, "AV01", 4) != 0)
        return MF_E_INVALID_STREAM_DATA;
      offset = bytes[6] | (size_t(bytes[7]) << 8);
      if (offset < 32 || offset > bytes.size()) return MF_E_INVALID_STREAM_DATA;
      av1_packaging_ = Av1Packaging::Ivf;
      if (offset == bytes.size()) return S_FALSE;
    }

    if (av1_packaging_ == Av1Packaging::Obu) return S_OK;
    const size_t remaining = bytes.size() - offset;
    if (remaining > 12) {
      const auto* p = bytes.data() + offset;
      const uint32_t length = uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
                              (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
      if (length == remaining - 12) {
        // An unlabelled first record must also contain a valid AV1 picture
        // or sequence. A coincidental length prefix alone is ambiguous.
        Av1Sequence sequence;
        Av1TemporalUnit unit;
        if (av1_packaging_ == Av1Packaging::Ivf ||
            (ReadAv1TemporalUnit(p + 12, length, sequence, unit) &&
             (unit.has_sequence || unit.has_picture))) {
          av1_packaging_ = Av1Packaging::Ivf;
          bytes.erase(bytes.begin(), bytes.begin() + offset + 12);
          return S_OK;
        }
      }
    }
    if (av1_packaging_ == Av1Packaging::Ivf) return MF_E_INVALID_STREAM_DATA;
    av1_packaging_ = Av1Packaging::Obu;
    return S_OK;
  }

  HRESULT PrepareAv1(std::vector<uint8_t>& bytes, bool& key) {
    const HRESULT unwrapped = UnwrapAv1(bytes);
    if (unwrapped != S_OK) return unwrapped;
    Av1TemporalUnit unit;
    if (!ReadAv1TemporalUnit(bytes.data(), bytes.size(), av1_sequence_, unit))
      return MF_E_INVALID_STREAM_DATA;
    if (!unit.has_picture) return S_FALSE;
    key = unit.key_frame;
    if (force_idr_ && !key) return MF_E_INVALID_STREAM_DATA;
    if (key && av1_sequence_.obu.empty()) {
      // Some MFTs publish the sequence in the output media type only.
      ComPtr<IMFMediaType> type;
      UINT32 length = 0;
      if (FAILED(encoder_->GetOutputCurrentType(output_id_, &type)) ||
          FAILED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &length)) ||
          !length) return MF_E_INVALID_STREAM_DATA;
      std::vector<uint8_t> header(length);
      if (FAILED(type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(), length, nullptr)))
        return MF_E_INVALID_STREAM_DATA;
      const size_t offset = length >= 4 && header[0] == 0x81 ? 4 : 0;
      Av1TemporalUnit config;
      if (!ReadAv1TemporalUnit(header.data() + offset, length - offset, av1_sequence_, config) ||
          !config.has_sequence) return MF_E_INVALID_STREAM_DATA;
    }
    if (av1_sequence_.obu.empty() ||
        !config_.av1_level.Allows(av1_sequence_.level_index, av1_sequence_.high_tier))
      return MF_E_INVALID_STREAM_DATA;
    if (key && !unit.has_sequence)
      bytes.insert(bytes.begin(), av1_sequence_.obu.begin(), av1_sequence_.obu.end());
    return S_OK;
  }

  HRESULT PrepareNalus(std::vector<uint8_t>& bytes, bool& key) {
    const bool hevc = codec_ == VideoCodecType::H265;
    const auto nalus = wmf::AnnexBNalus(bytes.data(), bytes.size(), hevc);
    if (nalus.empty()) return MF_E_INVALID_STREAM_DATA;
    key =
        std::any_of(nalus.begin(), nalus.end(),
                    [&](const auto& nalu) { return nalu.IsKeySlice(hevc); });
    const unsigned present = CacheHeaders(bytes.data(), nalus);
    if (hevc && std::none_of(nalus.begin(), nalus.end(),
                              [](const auto& nalu) { return nalu.type <= 31; }))
      return S_FALSE;  // Parameter sets can precede the coded picture.
    if (force_idr_ && !key) return MF_E_INVALID_STREAM_DATA;
    if (quick_sync_desktop_ && hevc && nalus.back().type <= 31) {
      // Intel CBR can fill the rest of a small desktop access unit with
      // Annex B trailing_zero_8bits. Sending those as slice fragments costs
      // both airtime and repairs. Keep the payload and short suffix intact.
      const size_t slice = nalus.back().offset;
      size_t end = bytes.size();
      while (end > slice + 3 && bytes[end - 1] == 0) --end;
      if (bytes.size() - end >= 16) bytes.resize(end + 2);
    }
    const int count = hevc ? 3 : 2;
    if (key && present != (1u << count) - 1) {
      ComPtr<IMFMediaType> type;
      UINT32 size = 0;
      if (std::any_of(parameter_sets_.begin(), parameter_sets_.begin() + count,
                      [](const auto& header) { return header.empty(); }) &&
          SUCCEEDED(encoder_->GetOutputCurrentType(output_id_, &type)) &&
          SUCCEEDED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size))) {
        std::vector<uint8_t> header(size);
        if (SUCCEEDED(type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(),
                                    size, nullptr)))
          CacheHeaders(header.data(),
                       wmf::AnnexBNalus(header.data(), size, hevc), present);
      }
      std::vector<uint8_t> headers;
      for (int i = 0; i < count; ++i) {
        const auto& header = parameter_sets_[i];
        if (header.empty()) return MF_E_INVALID_STREAM_DATA;
        headers.insert(headers.end(), header.begin(), header.end());
      }
      bytes.insert(bytes.begin(), headers.begin(), headers.end());
    }
    return S_OK;
  }

  std::optional<int> ReadSampleQp(IMFSample* sample) {
    if (sample_qp_disabled_) return std::nullopt;
    UINT64 value = 0;
    const HRESULT hr = sample->GetUINT64(MFSampleExtension_VideoEncodeQP, &value);
    // Quick Sync reuses output samples and can leave an existing QP
    // untouched. Consume only this attribute before returning the sample
    // to the pool. If cleanup fails, later values on this MFT may be stale.
    if (quick_sync_desktop_ && hr != MF_E_ATTRIBUTENOTFOUND &&
        sample->DeleteItem(MFSampleExtension_VideoEncodeQP) != S_OK) {
      sample_qp_disabled_ = true;
      return std::nullopt;
    }
    if (hr != S_OK || value > 51) return std::nullopt;
    return static_cast<int>(value);
  }

  HRESULT ReadFrame(IMFSample* sample, const RawFrame& raw,
                    std::vector<EncodedFrame>& frames) {
    // Clear the attribute even when only parameter sets are returned.
    auto qp = quick_sync_desktop_ ? ReadSampleQp(sample) : std::nullopt;
    std::vector<uint8_t> bytes;
    HRESULT hr = wmf::ReadBytes(sample, bytes);
    if (FAILED(hr)) return hr;
    bool key = false;
    hr = codec_ == VideoCodecType::AV1 ? PrepareAv1(bytes, key) : PrepareNalus(bytes, key);
    if (hr != S_OK) return hr;
    EncodedFrame frame(bytes.data(), bytes.size(), raw.Width(), raw.Height());
    frame.SetEncodedWidth(raw.Width());
    frame.SetEncodedHeight(raw.Height());
    frame.SetFrameType(key ? kVideoFrameKey : kVideoFrameDelta);
    frame.SetCapturedTimestamp(raw.CapturedTimestamp());
    frame.SetEncodedTimestamp(clock_->CurrentTime());
    if (codec_ == VideoCodecType::H264) {
      parser_.ParseBitstream(bytes.data(), bytes.size());
      if (const auto slice_qp = parser_.GetLastSliceQp())
        qp = slice_qp;
      else if (!quick_sync_desktop_)
        qp = ReadSampleQp(sample);
    }
    if (qp) frame.SetQp(*qp, 0, 51, false, qp_limit_applied_ ? kDesktopMaxQp : -1);
    frames.push_back(std::move(frame));
    if (key) {
      last_keyframe_ms_ = clock_->CurrentTimeMs();
      last_keyframe_bytes_ = bytes.size();
      delta_bytes_since_keyframe_ = 0;
      recent_delta_sizes_ = {};
    } else {
      delta_bytes_since_keyframe_ += bytes.size();
      if (quick_sync_desktop_ && codec_ == VideoCodecType::H265)
        last_delta_ms_ = clock_->CurrentTimeMs();
      recent_delta_sizes_ = {bytes.size(), recent_delta_sizes_[0],
                             recent_delta_sizes_[1]};
    }
    if (buffer_control_requested_)
      ObserveBufferSize(config_.init_bitrate, key);
    force_idr_ = false;
    return S_OK;
  }

  // Give the asynchronous MFT a private surface so the capture slot can be
  // reused or read by another viewer immediately after the copy.
  HRESULT CreateSurfaceSample(const RawFrame& raw, LONGLONG time, LONGLONG duration,
                              ComPtr<IMFSample>& sample) {
    HRESULT hr = surface_allocator_->AllocateSample(&sample);
    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMFDXGIBuffer> dxgi;
    ComPtr<ID3D11Texture2D> target;
    UINT index = 0;
    if (SUCCEEDED(hr)) hr = sample->GetBufferByIndex(0, &buffer);
    if (SUCCEEDED(hr)) hr = buffer.As(&dxgi);
    if (SUCCEEDED(hr)) hr = dxgi->GetResource(IID_PPV_ARGS(&target));
    if (SUCCEEDED(hr)) hr = dxgi->GetSubresourceIndex(&index);
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC target_desc{};
    target->GetDesc(&target_desc);
    ComPtr<ID3D11Device> target_device;
    target->GetDevice(&target_device);
    if (target_device.Get() != encoder_device_.Get() ||
        target_desc.Format != DXGI_FORMAT_NV12 || target_desc.Width < raw.Width() ||
        target_desc.Height < raw.Height()) return E_INVALIDARG;
    ComPtr<ID3D11DeviceContext> context;
    target_device->GetImmediateContext(&context);
    if (const auto* native = raw.NativeFrame()) {
      if (native->type != MiniRtcNativeVideoFrameD3D11Nv12) return E_INVALIDARG;
      auto* texture = static_cast<ID3D11Texture2D*>(native->payload.d3d11_nv12.texture);
      ComPtr<ID3D11Device> device;
      texture->GetDevice(&device);
      D3D11_TEXTURE2D_DESC desc{};
      texture->GetDesc(&desc);
      if (device.Get() != capture_device_.Get() || desc.Format != DXGI_FORMAT_NV12 ||
          desc.Width != raw.Width() || desc.Height != raw.Height()) return E_INVALIDARG;
      // Import only while the source frame owns the slot. No capture texture
      // stays open on this device while the MFT is restarted or shut down.
      ComPtr<ID3D11Texture2D> imported;
      if (target_device.Get() != device.Get()) {
        hr = target_device->OpenSharedResource(native->payload.d3d11_nv12.shared_handle,
                                                IID_PPV_ARGS(&imported));
        if (FAILED(hr)) return hr;
        texture = imported.Get();
      }
      ComPtr<IDXGIKeyedMutex> mutex;
      hr = texture->QueryInterface(IID_PPV_ARGS(&mutex));
      if (FAILED(hr)) return hr;
      hr = mutex->AcquireSync(0, raw.IsDetailRepeat() ? 0 : 100);
      if (raw.IsDetailRepeat() && hr == WAIT_TIMEOUT) return S_FALSE;
      if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
      context->CopySubresourceRegion(target.Get(), index, 0, 0, 0, texture, 0, nullptr);
      hr = mutex->ReleaseSync(0);
      if (FAILED(hr)) return hr;
    } else {
      // Occasional CPU-composited cursor frames should not recreate the encoder.
      if (target_desc.Width != raw.Width() || target_desc.Height != raw.Height())
        return wmf::CreateSample(raw.Buffer(), size_t(raw.Width()) * raw.Height() * 3 / 2,
                                 time, duration, sample);
      context->UpdateSubresource(target.Get(), index, nullptr, raw.Buffer(), raw.Width(), 0);
    }
    hr = target_device->GetDeviceRemovedReason();
    if (SUCCEEDED(hr)) hr = buffer->SetCurrentLength(static_cast<DWORD>(raw.Width() * raw.Height() * 3 / 2));
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(time);
    return SUCCEEDED(hr) ? sample->SetSampleDuration(duration) : hr;
  }

  bool IsFixedSizeDesktop() const {
    return quick_sync_desktop_ && codec_ == VideoCodecType::H265 &&
           config_.video_degradation_preference ==
               MiniRtcVideoDegradationPreferenceMaintainResolution;
  }

  bool HasDesktopDeltas() const {
    return quick_sync_desktop_ && codec_ == VideoCodecType::H265 &&
           recent_delta_sizes_.back() != 0;
  }

  bool RecentDeltasFit(int bitrate, int fps) const {
    if (!HasDesktopDeltas() || bitrate <= 0 || fps <= 0) return false;
    const size_t peak = *std::max_element(recent_delta_sizes_.begin(),
                                          recent_delta_sizes_.end());
    return peak <= static_cast<size_t>(bitrate / (10 * fps));
  }

  bool CanKeepDesktopReference() const {
    const int64_t target = config_.init_bitrate;
    if (!bitrate_read_only_ || !IsFixedSizeDesktop() || !HasDesktopDeltas() ||
        target <= 0 || target >= streaming_bitrate_ || force_idr_ ||
        sequence_ % config_.key_frame_interval == 0)
      return false;
    // Even a small IDR can be followed by a large first delta. For a
    // moderate cut, keep the stream if it still fits at its current fps.
    if (last_keyframe_bytes_ * 40 < target)
      return 2 * target > streaming_bitrate_ &&
             RecentDeltasFit(config_.init_bitrate, streaming_fps_);
    // A rate or cadence change on this MFT costs an IDR. If that costs at
    // least one 5 fps interval, let admission react to the new budget first.
    // Charge a single region refresh once. Normally leave 25% headroom at
    // the admission floor. Never use this to raise fps.
    const int64_t bytes = recent_delta_sizes_[0] + recent_delta_sizes_[1] +
                          recent_delta_sizes_[2];
    if (bytes * 8000 <= 450 * target) return true;
    // One region update can dominate the last three pictures. It must
    // fit the delta assembly window, the other two must fit in half a
    // second and an IDR must cost at least twice as much as all three.
    const int64_t peak =
        *std::max_element(recent_delta_sizes_.begin(), recent_delta_sizes_.end());
    return peak * 8000 <= 1500 * target && (bytes - peak) * 8000 <= 500 * target &&
           bytes * 2 <= last_keyframe_bytes_;
  }

  bool ShouldRestartForBitrate(bool keep_reference) {
    if (!bitrate_read_only_) return false;
    const int64_t target = config_.init_bitrate;
    const int64_t now = clock_->CurrentTimeMs();
    const bool increasing = target > streaming_bitrate_;
    const bool material = increasing ? target * 2 >= 3LL * streaming_bitrate_
                                     : target * 4 <= 3LL * streaming_bitrate_;
    // A large drop during an upshift can still leave the estimate well
    // above the running rate. Reconfirm the new budget before opening
    // another desktop stream. Small feedback fluctuations are expected.
    const bool fixed_desktop = IsFixedSizeDesktop();
    const bool changed_budget = increasing && fixed_desktop &&
        (target * 4 < 3 * rate_change_bps_ || target * 3 > 4 * rate_change_bps_);
    if (!material || changed_budget || increasing != rate_increasing_ ||
        now < rate_change_since_ms_)
      rate_change_since_ms_ = -1;
    if (material && rate_change_since_ms_ < 0) {
      rate_change_bps_ = target;
      rate_increasing_ = increasing;
      rate_change_since_ms_ = now;
    }
    if (target == streaming_bitrate_ || keep_reference) return false;
    const bool collapse = target * 2 <= streaming_bitrate_;
    const bool refresh = force_idr_ || sequence_ % config_.key_frame_interval == 0;
    if (!(refresh && target * 3 <= streaming_bitrate_) &&
        last_rate_restart_ms_ >= 0 &&
        now - last_rate_restart_ms_ < (collapse || refresh ? 500 : 2000))
      return false;
    if (refresh) return true;
    const int64_t cost_ms = last_keyframe_bytes_ * 8000 / target;
    const int64_t age_ms = now - last_keyframe_ms_;
    // Wait for enough deltas to assess the new stream before paying
    // for another full-size refresh. A requested IDR bypasses this hold.
    const bool costly_refresh = fixed_desktop && cost_ms >= 300;
    if (costly_refresh && (!HasDesktopDeltas() || !material))
      return false;
    // Once the IDR has drained, keep a sparse reference only if its
    // deltas still fit the new rate and cost a fraction of the refresh.
    if (!increasing && last_keyframe_ms_ >= 0 && age_ms >= 0 &&
        (age_ms < std::min<int64_t>(3000, 2 * cost_ms) ||
         (costly_refresh && 4 * delta_bytes_since_keyframe_ <= last_keyframe_bytes_)) &&
        delta_bytes_since_keyframe_ * 8000 <= target * age_ms)
      return false;
    if (collapse) return true;
    // Space out discretionary increases when each refresh would block
    // several frame intervals. A large recovery uses the normal hold.
    const bool costly_increase = increasing && fixed_desktop &&
        target < 3LL * streaming_bitrate_ && cost_ms >= 400;
    if (costly_increase && age_ms < 8000) return false;
    if (!material) return now - last_rate_change_ms_ >= 5000;
    // A brief dip can be handled by frame admission while preserving the
    // existing reference. For a moderate reduction, wait up to the cost of
    // an IDR and its first delta before deciding to pay that cost.
    const int64_t hold_ms = increasing
        ? (costly_increase ? std::min<int64_t>(4000, 4 * cost_ms) : 1500)
        : std::clamp<int64_t>(2 * cost_ms, 250, 1500);
    if (now - rate_change_since_ms_ < hold_ms) return false;
    // A read-only MFT must emit another IDR. Space discretionary increases
    // by the measured cost of that refresh at the current media allocation.
    return !increasing || last_keyframe_ms_ < 0 ||
           age_ms >= std::min<int64_t>(4000, 4 * cost_ms);
  }

  int FrameRateForBitrate(int bitrate) const {
    // Keep screen text legible by reserving bits per pixel per picture.
    // Use coarse frame-rate steps and require headroom to step back up.
    const bool balanced = config_.video_degradation_preference ==
                          MiniRtcVideoDegradationPreferenceBalanced;
    // Balanced spatial probes need 30 delivered fps. Leave room for a few
    // captures that miss their deadline or wait behind an IDR.
    const int minimum = std::min(config_.max_frame_rate, balanced ? 36 : 15);
    const double bits_per_picture =
        (balanced ? 0.045 : 0.060) * config_.init_width * config_.init_height;
    const auto fits = [&](int fps) {
      const bool increasing = quality_fps_limit_ > 0 && fps > quality_fps_limit_;
      return bitrate >= bits_per_picture * fps * (increasing ? 1.15 : 1.0);
    };
    if (fits(config_.max_frame_rate)) return config_.max_frame_rate;
    for (int fps : {120, 90, 60, 48, 40, 30, 24, 20}) {
      if (fps < config_.max_frame_rate && fps > minimum && fits(fps)) return fps;
    }
    return minimum;
  }

  int FrameRateCeiling() const {
    return quality_fps_limit_ > 0 ? quality_fps_limit_ : config_.max_frame_rate;
  }

  int NominalFrameRateForInput(int fps) const {
    // Intel budgets bits per picture using the negotiated media type. Use
    // coarse steps so small variations in admission don't restart the MFT.
    int candidate = FrameRateCeiling();
    if (config_.video_degradation_preference == MiniRtcVideoDegradationPreferenceBalanced)
      return candidate;
    while (candidate > 15 && fps * 3 <= candidate * 2)
      candidate = std::max(15, (candidate + 1) / 2);
    return candidate;
  }

  void ObserveInputFrameRate(int fps) {
    if (!quick_sync_desktop_ || !cadence_changes_supported_ ||
        config_.video_degradation_preference !=
            MiniRtcVideoDegradationPreferenceMaintainResolution) return;
    int candidate = NominalFrameRateForInput(fps);
    if (fps < 10 || (candidate > streaming_fps_ && fps * 2 < streaming_fps_ * 3 &&
                     fps * 10 < FrameRateCeiling() * 9))
      candidate = streaming_fps_;
    const int64_t now = clock_->CurrentTimeMs();
    if (candidate != candidate_fps_ || last_fps_hint_ms_ < 0 ||
        now < last_fps_hint_ms_ || now - last_fps_hint_ms_ > 2000)
      candidate_since_ms_ = now;
    candidate_fps_ = candidate;
    last_fps_hint_ms_ = now;
  }

  bool ShouldChangeFrameRate(bool bitrate_restart) {
    if (quality_fps_limit_ > 0) {
      // Coalesce nominal-rate and bitrate changes into the same IDR on MFTs
      // which reject live MeanBitRate updates. Use the applied rate otherwise.
      const int limit = FrameRateForBitrate(
          bitrate_restart ? config_.init_bitrate : streaming_bitrate_);
      // A media-type change forces an IDR. Do not restart twice for a
      // short bitrate dip after the first picture. A user ceiling cut or
      // an already scheduled refresh can take effect immediately.
      if (config_.video_degradation_preference ==
              MiniRtcVideoDegradationPreferenceBalanced &&
          !bitrate_restart && !force_idr_ && sequence_ % config_.key_frame_interval != 0 &&
          streaming_fps_ <= config_.max_frame_rate) {
        const int64_t now = clock_->CurrentTimeMs();
        if (candidate_fps_ != limit || now < candidate_since_ms_) {
          candidate_fps_ = limit;
          candidate_since_ms_ = now;
        }
        if (limit != quality_fps_limit_ && now - candidate_since_ms_ < 500)
          return false;
      }
      if (limit != quality_fps_limit_) {
        quality_fps_limit_ = limit;
        quality_cadence_ = {};
        candidate_fps_ = NominalFrameRateForInput(input_frame_rate_);
        if (candidate_fps_ != streaming_fps_) return true;
      }
    }
    if (quick_sync_desktop_ && cadence_changes_supported_ &&
        (streaming_fps_ > FrameRateCeiling() ||
         (config_.video_degradation_preference !=
              MiniRtcVideoDegradationPreferenceMaintainResolution &&
          streaming_fps_ != FrameRateCeiling()))) {
      candidate_fps_ = FrameRateCeiling();
      return true;
    }
    // At the lower nominal rate each arriving picture has a larger budget.
    // Detect a sustained return to fast input before the next 1 s hint.
    if (quick_sync_desktop_ && cadence_changes_supported_ &&
        streaming_fps_ < FrameRateCeiling()) {
      const int64_t now = clock_->CurrentTimeMs();
      const int64_t span_ms = now - recovery_window_ms_;
      ++recovery_frames_;
      if (recovery_frames_ == 1 || span_ms >= 250 || span_ms < 0) {
        const int frames = recovery_frames_ - 1;
        recovery_window_ms_ = now;
        recovery_frames_ = 1;
        if (span_ms >= 250 && span_ms <= 500) {
          const int fps = static_cast<int>((frames * 1000 + span_ms / 2) / span_ms);
          const int recovery_fps = NominalFrameRateForInput(fps);
          if (recovery_fps > streaming_fps_ &&
              (fps * 2 >= streaming_fps_ * 3 || fps * 10 >= FrameRateCeiling() * 9)) {
            candidate_fps_ = recovery_fps;
            return true;
          }
        }
      }
    }
    if (candidate_fps_ == streaming_fps_ || last_fps_hint_ms_ < 0 ||
        clock_->CurrentTimeMs() - last_fps_hint_ms_ > 2000) return false;
    // A rising input rate can overshoot the network budget on a low-fps
    // media type. On the way down, prefer a restart or IDR already due.
    const bool keyframe = force_idr_ || sequence_ % config_.key_frame_interval == 0;
    // Do not restart solely to step below the admitted input (e.g. 30 ->
    // 15 for a 20 fps input). That stream immediately needs to step up
    // again, paying for another IDR and its first large delta.
    if (bitrate_read_only_ && !bitrate_restart && !keyframe &&
        candidate_fps_ < streaming_fps_ && input_frame_rate_ > candidate_fps_)
      return false;
    const int hold_ms = candidate_fps_ > streaming_fps_ ? 1000
                        : (bitrate_restart || keyframe) ? 2000 : 4000;
    return last_fps_hint_ms_ - candidate_since_ms_ >= hold_ms;
  }

  HRESULT SetStreamFrameRate(int fps) {
    const auto copy_at_rate = [fps](IMFMediaType* current, ComPtr<IMFMediaType>& type) {
      HRESULT hr = MFCreateMediaType(&type);
      if (hr == S_OK) hr = current->CopyAllItems(type.Get());
      if (hr == S_OK) hr = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, fps, 1);
      return hr;
    };
    ComPtr<IMFMediaType> current_input, current_output, input, output;
    HRESULT hr = encoder_->GetOutputCurrentType(output_id_, &current_output);
    if (hr == S_OK) hr = encoder_->GetInputCurrentType(input_id_, &current_input);
    if (hr == S_OK) hr = copy_at_rate(current_output.Get(), output);
    if (hr == S_OK) hr = output->SetUINT32(MF_MT_AVG_BITRATE, config_.init_bitrate);
    if (hr == S_OK) hr = copy_at_rate(current_input.Get(), input);
    if (hr == S_OK) hr = encoder_->SetOutputType(output_id_, output.Get(), 0);
    if (hr == S_OK) hr = encoder_->SetInputType(input_id_, input.Get(), 0);
    return hr;
  }

  HRESULT RestartForRates(bool change_fps) {
    // EncodeHardware consumes one complete output per input. Between frames
    // there is no pending picture to drain. End the stream before flushing:
    // flushing alone leaves MeanBitRate read-only on Intel AVC and HEVC.
    HRESULT hr = encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, input_id_);
    if (SUCCEEDED(hr)) hr = encoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    if (FAILED(hr)) return hr;
    if (change_fps) {
      hr = SetStreamFrameRate(candidate_fps_);
      if (hr != S_OK) return hr;
    }
    hr = SetUint(api_.Get(), CODECAPI_AVEncCommonMeanBitRate, config_.init_bitrate);
    if (hr != S_OK) return hr;
    hr = encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) return hr;
    input_credit_ = 0;
    sequence_ = 0;
    for (auto& header : parameter_sets_) header.clear();
    parser_.Reset();
    force_idr_ = true;
    if (change_fps) {
      LOG_INFO("Quick Sync {} frame rate: {} -> {} fps (last hint={} fps, target={} bps)",
               CodecName(), streaming_fps_, candidate_fps_, input_frame_rate_,
               config_.init_bitrate);
      streaming_fps_ = candidate_fps_;
      recovery_frames_ = 0;
      last_fps_hint_ms_ = -1;
    }
    LOG_DEBUG("Quick Sync {} bitrate restart: {} -> {} bps", CodecName(),
              streaming_bitrate_, config_.init_bitrate);
    streaming_bitrate_ = config_.init_bitrate;
    last_rate_restart_ms_ = clock_->CurrentTimeMs();
    rate_change_since_ms_ = -1;
    return S_OK;
  }

  // Intel HEVC latches its keyframe budget when the MFT opens. Open a new
  // stream on another MTA worker while this stream keeps delivering frames.
  // A true result keeps rate changes on this path for the current picture.
  // A failed concurrent open leaves the normal same-codec recovery available.
  bool PrepareHevcRateChange(bool needs_reopen) {
    if (standby_status_.valid()) {
      if (standby_status_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return needs_reopen;
      const HRESULT hr = standby_status_.get();
      auto& ready = *standby_;
      const bool downshift = streaming_bitrate_ >= 2LL * config_.init_bitrate &&
                             ready.opening_bitrate_ <= streaming_bitrate_ / 2;
      const bool current = standby_generation_ == transform_generation_ &&
          needs_reopen && config_.max_frame_rate == ready.config_.max_frame_rate &&
          4LL * config_.init_bitrate >= (downshift ? 2LL : 3LL) * ready.opening_bitrate_ &&
          2LL * ready.opening_bitrate_ >= config_.init_bitrate;
      const bool usable = SUCCEEDED(hr) && ready.quick_sync_desktop_;
      if (current && usable) {
        std::swap(static_cast<WmfTransform&>(*this), static_cast<WmfTransform&>(ready));
        opening_bitrate_ = ready.opening_bitrate_;
        quality_fps_limit_ = ready.quality_fps_limit_;
        StartCadence(opening_bitrate_, ready.streaming_fps_);
        for (auto& header : parameter_sets_) header.clear();
        parser_.Reset();
        sequence_ = 0;
        force_idr_ = true;
        bitrate_read_only_ = true;
        last_rate_restart_ms_ = clock_->CurrentTimeMs();
        LOG_DEBUG("Quick Sync H.265 adopted prepared stream at {} bps", opening_bitrate_);
      }
      // Release the retired or obsolete MFT off the encode path. The same
      // worker serializes cleanup and any subsequent preparation.
      ready.worker_.Submit([state = &ready] { state->Reset(); });
      if (current && !usable)
        LOG_WARN("Concurrent Quick Sync H.265 initialization unavailable (0x{:08x})",
                 static_cast<uint32_t>(hr));
      // If a falling estimate has already overtaken the prepared MFT,
      // queue its replacement immediately. Do not submit an old-rate IDR
      // in the gap between disposing one candidate and starting the next.
      // Retiring an obsolete candidate is not a rate change. In particular,
      // a pending FIR may still need a restart on the active transform.
      if (current || !needs_reopen) return current && usable;
    }
    if (!needs_reopen) return false;
    standby_started_ms_ = clock_->CurrentTimeMs();
    if (!standby_) standby_ = std::make_unique<Impl>(clock_, codec_, capture_device_.Get());
    auto& ready = *standby_;
    standby_generation_ = transform_generation_;
    standby_status_ = ready.worker_.Submit(
        [state = &ready, config = config_, fps = input_frame_rate_,
         driver_buffer = use_driver_buffer_] {
          state->config_ = config;
          state->input_frame_rate_ = fps;
          state->use_driver_buffer_ = driver_buffer;
          return state->Initialize();
        });
    return true;
  }

  HRESULT EncodeHardware(const RawFrame& raw,
                         std::vector<EncodedFrame>& frames,
                         MediaEventType& event_type,
                         std::chrono::steady_clock::time_point recovery_deadline) {
    bool restarted_stream = false;
    // An optional delta must not reopen the MFT, consume an IDR or count
    // as a fresh capture in ShouldChangeFrameRate's recovery window.
    const bool repeat = raw.IsDetailRepeat();
    if (repeat && (!encoder_ || reconfigure_ || force_idr_ || standby_status_.valid() ||
                   !config_.key_frame_interval || sequence_ % config_.key_frame_interval == 0 ||
                   raw.Width() != static_cast<uint32_t>(config_.init_width) ||
                   raw.Height() != static_cast<uint32_t>(config_.init_height))) return S_FALSE;
    const bool keep_reference = CanKeepDesktopReference();
    const bool bitrate_restart = ShouldRestartForBitrate(keep_reference);
    if (repeat && bitrate_restart) return S_FALSE;
    bool change_fps = !repeat && !keep_reference && ShouldChangeFrameRate(bitrate_restart);
    // A nominal cadence change also restarts a read-only encoder. Do not
    // bypass the restart cooldown while recovering from a transient dip.
    if (change_fps && !bitrate_restart && bitrate_read_only_ && !force_idr_ &&
        last_rate_restart_ms_ >= 0 &&
        clock_->CurrentTimeMs() - last_rate_restart_ms_ < 2000)
      change_fps = false;
    if (change_fps && quality_fps_limit_ > 0) {
      // A cadence restart also commits the latest bitrate, even when a
      // bitrate-only restart is still in cooldown.
      const int limit = FrameRateForBitrate(config_.init_bitrate);
      candidate_fps_ = std::min(candidate_fps_, limit);
      change_fps = candidate_fps_ != streaming_fps_;
      if (change_fps) quality_fps_limit_ = limit;
    }
    // Intel HEVC can keep the original keyframe budget after accepting a
    // MeanBitRate update between streams. Reopen for a large budget change
    // so that the next IDR reflects the link's new capacity.
    // Below the low-rate threshold both streams use the same per-pixel
    // IDR allowance. Restart in place for a further decrease instead of
    // waiting for a concurrent open at a rate we can no longer afford.
    const bool same_idr_allowance = quick_sync_desktop_ &&
        buffer_initialization_write_attempted_ && !buffer_control_requested_ &&
        4LL * opening_bitrate_ < int64_t(config_.init_width) * config_.init_height;
    const bool refresh = force_idr_ || sequence_ % config_.key_frame_interval == 0;
    const bool costly_refresh = refresh && quick_sync_desktop_ &&
        !same_idr_allowance && opening_bitrate_ >= 2LL * config_.init_bitrate &&
        last_keyframe_bytes_ * 8 > config_.init_bitrate;
    const bool reopen_for_bitrate =
        (bitrate_restart || change_fps || costly_refresh) && quality_fps_limit_ > 0 &&
        codec_ == VideoCodecType::H265 &&
        (config_.init_bitrate >= 3LL * opening_bitrate_ ||
         (!same_idr_allowance && opening_bitrate_ >= 2LL * config_.init_bitrate));
    const bool geometry_changed = raw.Width() != static_cast<uint32_t>(config_.init_width) ||
                                  raw.Height() != static_cast<uint32_t>(config_.init_height);
    const bool preparing = !geometry_changed && !reconfigure_ &&
        PrepareHevcRateChange(reopen_for_bitrate);
    if (preparing && standby_status_.valid()) {
      // A concurrent HEVC open can outlast the normal 500 ms grace period.
      // For an expensive refresh, wait up to the last IDR's transmission
      // time at the new rate, bounded even if the driver stops responding.
      const auto elapsed = clock_->CurrentTimeMs() - standby_started_ms_;
      if (costly_refresh && elapsed < std::min<int64_t>(
              1500, last_keyframe_bytes_ * 8000 / std::max(1, config_.init_bitrate)))
        return S_FALSE;
      // On a large desktop downshift, sending the requested IDR on
      // the old MFT and another on adoption can cost more than the
      // remaining open. Keep the shorter grace for ordinary deltas.
      const int grace_ms = refresh && IsFixedSizeDesktop() ? 1000 : 500;
      if (elapsed < grace_ms && streaming_bitrate_ >= 2LL * config_.init_bitrate &&
          (refresh || streaming_bitrate_ >= 4LL * config_.init_bitrate))
        return S_FALSE;
    }
    if (geometry_changed || reconfigure_ || (reopen_for_bitrate && !preparing)) {
      config_.init_width = static_cast<int>(raw.Width());
      config_.init_height = static_cast<int>(raw.Height());
      HRESULT hr = Initialize();
      if (FAILED(hr)) return hr;
      if (reopen_for_bitrate) last_rate_restart_ms_ = clock_->CurrentTimeMs();
    } else if (!preparing && encoder_ && (bitrate_restart || change_fps)) {
      const HRESULT restart_hr = RestartForRates(change_fps);
      if (restart_hr == S_OK) {
        restarted_stream = true;
      } else {
        // A failed type change may already have replaced one of the types.
        // Reopen at the user ceiling and keep using ordinary bitrate updates.
        if (change_fps) cadence_changes_supported_ = false;
        LOG_WARN("Quick Sync {} rate update failed (0x{:08x}); reopening encoder",
                 CodecName(), static_cast<uint32_t>(restart_hr));
        const HRESULT hr = Initialize();
        if (FAILED(hr)) return hr;
        last_rate_restart_ms_ = clock_->CurrentTimeMs();
      }
    }
    if (!encoder_) return MF_E_NOT_INITIALIZED;
    int submission_fps = quality_fps_limit_;
    // Follow admission without reopening Quick Sync HEVC if the last three
    // deltas all fit with 20% headroom. Do not extrapolate across an idle
    // gap. Fixed-resolution sharing retains its conservative 30 fps limit.
    const bool fixed = IsFixedSizeDesktop();
    const int update_fps = std::min(fixed ? 30 : 60, input_frame_rate_);
    if (!fixed && submission_fps > 0 && clock_->CurrentTimeMs() - last_delta_ms_ > 500)
      recent_delta_sizes_ = {};
    if (!preparing && !refresh && submission_fps > 0 && submission_fps < update_fps &&
        RecentDeltasFit(std::min(config_.init_bitrate, streaming_bitrate_),
                        update_fps))
      submission_fps = update_fps;
    const int sample_fps = std::min(
        input_frame_rate_, submission_fps > 0 ? submission_fps : config_.max_frame_rate);
    const auto timing = sample_clock_.Next(raw.CapturedTimestamp(), clock_->CurrentTimeUs(),
                                           repeat ? std::min(sample_fps, 15) : sample_fps);
    if (preparing && standby_status_.valid() && config_.init_bitrate < streaming_bitrate_) {
      // During a downshift the old MFT still spends its old per-picture budget.
      // Space its frames out until the lower-rate stream is ready.
      const auto affordable_fps = static_cast<int>(
          int64_t(streaming_fps_) * config_.init_bitrate / streaming_bitrate_);
      submission_fps = std::min(submission_fps, std::max(1, affordable_fps));
    }
    if (!repeat && submission_fps > 0 && submission_fps < config_.max_frame_rate) {
      // Always deliver the first frame and requested IDRs.
      if (force_idr_) quality_cadence_ = {};
      if (!quality_cadence_.Accept(timing.time_100ns / 10, submission_fps))
        return S_FALSE;
    }
    if (sequence_ % config_.key_frame_interval == 0) force_idr_ = true;
    UpdateBufferSize(config_.init_bitrate, force_idr_);
    if (force_idr_) {
      HRESULT hr = SetUint(api_.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
      if (FAILED(hr)) return hr;
    }
    ComPtr<IMFSample> input;
    size_t input_size = 0;
    GetNv12FrameSize(raw.Width(), raw.Height(), &input_size);
    HRESULT hr = capture_device_
        ? CreateSurfaceSample(raw, timing.time_100ns, timing.duration_100ns, input)
        : wmf::CreateSample(raw.Buffer(), input_size, timing.time_100ns, timing.duration_100ns, input);
    if (hr == S_FALSE) return S_FALSE;
    if (SUCCEEDED(hr) && restarted_stream)
      hr = input->SetUINT32(MFSampleExtension_Discontinuity, TRUE);
    if (FAILED(hr)) return hr;
    const auto start = std::chrono::steady_clock::now();
    // A running desktop stream should already have input credit or get it
    // quickly. Allow more time for the first IDR and format negotiation.
    const bool realtime = event_reader_ && quick_sync_desktop_;
    const bool running = realtime && sequence_ != 0;
    const auto limit = std::min(recovery_deadline, start +
        std::chrono::milliseconds(!realtime ? 2000 : running ? 750 : 1000));
    auto deadline = running ? std::min(limit, start + std::chrono::milliseconds(250)) : limit;
    bool submitted = false;
    // Low-latency, no-B-frame mode must produce this frame before accepting the
    // next one. A bounded wait also handles driver/device loss without hanging
    // the media thread.
    while (std::chrono::steady_clock::now() < deadline) {
      if (abandoned_ && !submitted) return E_ABORT;
      if (!submitted && (!event_reader_ || input_credit_)) {
        hr = encoder_->ProcessInput(input_id_, input.Get(), 0);
        if (SUCCEEDED(hr)) {
          submitted = true;
          if (event_reader_) --input_credit_;
          if (abandoned_) {
            // ProcessInput finished after the caller switched encoders.
            // A queued NVIDIA MFT callback may still use the transform.
            // Drain this one accepted picture on the retiring worker before
            // shutdown, without ever delivering it to the caller.
            deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
          } else if (running) {
            // Further NeedInput/format notifications must not extend this wait.
            deadline = std::min(limit, std::chrono::steady_clock::now() +
                                           std::chrono::milliseconds(500));
          }
        } else if (hr != MF_E_NOTACCEPTING)
          return hr;
      }
      if (event_reader_) {
        ComPtr<IMFMediaEvent> event;
        hr = event_reader_->Next(deadline, event);
        if (hr == HRESULT_FROM_WIN32(WAIT_TIMEOUT)) break;
        if (FAILED(hr)) return hr;
        hr = event->GetType(&event_type);
        if (FAILED(hr)) return hr;
        HRESULT status = S_OK;
        hr = event->GetStatus(&status);
        if (FAILED(hr)) return hr;
        // A failed notification can carry a normal event type. Conversely,
        // Intel can emit MEError with S_OK and never deliver a picture.
        if (FAILED(status) || event_type == MEError) {
          LOG_WARN("WMF {} async error: event={} status=0x{:08x} outputs={}",
                   CodecName(), static_cast<unsigned>(event_type),
                   static_cast<uint32_t>(status), sequence_);
          event_type = MEError;
          return FAILED(status) ? status : E_FAIL;
        }
        if (event_type == METransformNeedInput) ++input_credit_;
        if (event_type != METransformHaveOutput) continue;
      }
      ComPtr<IMFSample> output;
      hr = wmf::ReadOutput(encoder_.Get(), output_id_, output);
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        const GUID& codec = wmf::VideoSubtype(codec_);
        for (DWORD i = 0;; ++i) {
          ComPtr<IMFMediaType> type;
          hr = encoder_->GetOutputAvailableType(output_id_, i, &type);
          if (FAILED(hr)) return hr;
          GUID subtype{};
          if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) &&
              subtype == codec &&
              SUCCEEDED(encoder_->SetOutputType(output_id_, type.Get(), 0)))
            break;
        }
        // An asynchronous MFT consumes the HaveOutput notification even
        // when it reports a format change. Wait for the next notification;
        // another ProcessOutput here fails with E_UNEXPECTED on Intel MFTs.
        if (event_reader_) continue;
        hr = wmf::ReadOutput(encoder_.Get(), output_id_, output);
      }
      if (FAILED(hr) && hr != MF_E_TRANSFORM_NEED_MORE_INPUT) return hr;
      if (SUCCEEDED(hr) && output) {
        if (abandoned_) return E_ABORT;
        hr = ReadFrame(output.Get(), raw, frames);
        if (FAILED(hr)) return hr;
        if (hr == S_FALSE) continue;
        ++sequence_;
        return S_OK;
      }
      if (!event_reader_) WaitForOutputPoll();
    }
    if (event_reader_) {
      // Next may have abandoned an outstanding callback. Never issue a
      // second BeginGetEvent on that reader, even if this encoder is reused.
      reconfigure_ = true;
      const auto elapsed = std::chrono::steady_clock::now() - start;
      LOG_WARN("WMF {} async timeout: phase={} elapsed_ms={} size={}x{} "
               "outputs={} last_event={} input_credit={}",
               CodecName(), submitted ? "output" : "input",
               std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
               raw.Width(), raw.Height(), sequence_, static_cast<unsigned>(event_type),
               input_credit_);
    }
    return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
  }

  void WaitForOutputPoll() {
    // AMD's synchronous MFT can require more than one ProcessOutput call.
    // A 1 ms sleep can consume a full scheduler tick between calls.
    if (output_poll_timer_.IsValid()) {
      LARGE_INTEGER delay{};
      delay.QuadPart = -10'000;  // Relative 1 ms in 100 ns units.
      if (SetWaitableTimerEx(output_poll_timer_.Get(), &delay, 0, nullptr,
                             nullptr, nullptr, 0) &&
          WaitForSingleObject(output_poll_timer_.Get(), 10) == WAIT_OBJECT_0) {
        return;
      }
      output_poll_timer_.Close();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  HRESULT EncodeWithRecovery(const RawFrame& raw, std::vector<EncodedFrame>& frames) {
    using SteadyClock = std::chrono::steady_clock;
    auto deadline = SteadyClock::time_point::max();
    MediaEventType event = MEUnknown;

    // Allow two normal 2 s waits (explicit buffer and driver default) and a
    // further 2 s for alternate pairs. All retries share the original frame.
    const auto startup_deadline = SteadyClock::now() + std::chrono::seconds(6);
    for (;;) {
      event = MEUnknown;
      const HRESULT hr = EncodeHardware(raw, frames, event, deadline);
      if (abandoned_) return E_ABORT;
      // Leave recovery and backend selection to the next real input.
      if (raw.IsDetailRepeat()) {
        if (FAILED(hr)) reconfigure_ = force_idr_ = true;
        return hr;
      }
      if (event == MEError && quick_sync_desktop_ && sequence_) {
        // A running transform can accept a rate update and fail on the
        // next picture. Reopen at the latest target before dropping any
        // optional buffer settings. Initialize resets sequence_ on retry.
        LOG_WARN("Quick Sync {} stream failed after {} frames, reopening at {} bps",
                 CodecName(), sequence_, config_.init_bitrate);
        reconfigure_ = true;
        continue;
      }
      if (codec_ != VideoCodecType::H265) return hr;
      const bool timeout = hr == HRESULT_FROM_WIN32(WAIT_TIMEOUT);
      if (timeout) {
        ++consecutive_hevc_timeouts_;
        LOG_WARN("HEVC encoder timed out: outputs={} last_event={} input_credit={} attempt={}",
                 sequence_, static_cast<unsigned>(event), input_credit_, consecutive_hevc_timeouts_);
      } else {
        consecutive_hevc_timeouts_ = 0;
      }
      if (SUCCEEDED(hr)) return hr;

      const bool amd_startup = sequence_ == 0 && active_amd_pair_;
      if (amd_startup) deadline = startup_deadline;
      if (SteadyClock::now() >= deadline) return hr;

      if ((event == MEError || (timeout && sequence_ == 0)) &&
          buffer_initialization_write_attempted_ && !use_driver_buffer_) {
        LOG_WARN("HEVC MFT failed with explicit buffer sizing; retrying the frame "
                 "with the driver default (0x{:08x})", static_cast<uint32_t>(hr));
        use_driver_buffer_ = true;
        reconfigure_ = true;
        continue;
      }
      if (!amd_startup) return hr;

      // Configure can succeed even when the driver never emits a picture.
      const auto pair = *active_amd_pair_;
      failed_amd_pairs_.push_back(pair);
      LOG_WARN("AMD HEVC first frame failed on LUID {:08x}:{:08x} (0x{:08x}); "
               "trying the next encoder", static_cast<uint32_t>(pair.luid.HighPart),
               pair.luid.LowPart, static_cast<uint32_t>(hr));
      if (FAILED(Initialize())) {
        // No alternative could start. Preserve the existing bounded timeout
        // retry for this last pair if this was its first transient failure.
        failed_amd_pairs_.pop_back();
        return hr;
      }
    }
  }

  HRESULT EncodePicture(const RawFrame& raw, std::vector<EncodedFrame>& frames) {
    const HRESULT hr = EncodeWithRecovery(raw, frames);
    if (hr == HRESULT_FROM_WIN32(WAIT_TIMEOUT) && !abandoned_ && quick_sync_desktop_ &&
        event_reader_ && sequence_ && reconfigure_ &&
        std::chrono::steady_clock::now() >= next_timeout_recovery_) {
      // Abandon the expired picture. Reopen once on the next fresh input
      // with a new reader and IDR. Startup or repeated failures fall through.
      next_timeout_recovery_ =
          std::chrono::steady_clock::now() + std::chrono::seconds(10);
      force_idr_ = true;
      LOG_WARN("Quick Sync {} stalled; reopening on the next frame", CodecName());
      return S_FALSE;
    }
    return hr;
  }

  wmf::CodecThread worker_;
  std::unique_ptr<Impl> standby_;
  std::future<HRESULT> standby_status_;
  uint64_t transform_generation_ = 0, standby_generation_ = 0;
  std::shared_ptr<SystemClock> clock_;
  const VideoCodecType codec_;
  Av1Sequence av1_sequence_;
  Av1Packaging av1_packaging_ = Av1Packaging::Unknown;
  const ComPtr<ID3D11Device> capture_device_;
  const UINT capture_vendor_;
  MediaCodecConfig config_;
  const int buffer_duration_ms_ = WmfEncoderBurstControl::BufferMsFromEnvironment();
  const int initial_buffer_duration_ms_ =
      WmfEncoderBurstControl::InitialBufferMsFromEnvironment(buffer_duration_ms_);
  WmfEncoderBurstControl burst_control_;
  bool quick_sync_desktop_ = false;
  bool bitrate_read_only_ = false;
  int streaming_bitrate_ = 0;
  int streaming_fps_ = 0, candidate_fps_ = 0;
  int quality_fps_limit_ = 0;
  VideoFrameCadence quality_cadence_;
  int64_t candidate_since_ms_ = 0, last_fps_hint_ms_ = -1;
  int64_t recovery_window_ms_ = 0;
  int recovery_frames_ = 0;
  bool cadence_changes_supported_ = true;
  int64_t last_rate_change_ms_ = 0, last_rate_restart_ms_ = -1;
  int64_t rate_change_bps_ = 0;
  int64_t rate_change_since_ms_ = -1, last_keyframe_ms_ = -1;
  int64_t last_delta_ms_ = -1;
  int64_t standby_started_ms_ = -1;
  int64_t last_keyframe_bytes_ = 0, delta_bytes_since_keyframe_ = 0;
  std::array<size_t, 3> recent_delta_sizes_{};
  bool rate_increasing_ = false;
  std::optional<wmf::AmdHevcPair> active_amd_pair_;
  std::vector<wmf::AmdHevcPair> failed_amd_pairs_;
  std::pair<int, int> failed_amd_size_{};
  bool use_driver_buffer_ = false;
  // Counts encode attempts across transform resets, until output or a new Init.
  int consecutive_hevc_timeouts_ = 0;
  std::atomic<bool> hevc_timed_out_{false};
  bool buffer_control_requested_ = false;
  int64_t last_buffer_log_ms_ = -1;
  int last_buffer_observation_bitrate_ = 0;
  int last_buffer_request_bitrate_ = 0;
  int opening_bitrate_ = 0;
  bool force_idr_ = true, reconfigure_ = false;
  bool initialized_ = false;
  uint64_t sequence_ = 0;
  int input_frame_rate_ = 60;
  EncoderSampleClock sample_clock_;
  std::array<std::vector<uint8_t>, 3> parameter_sets_;
  H264BitstreamParser parser_;
  std::unique_ptr<MediaCodec> fallback_;
  // Statistics must not wait for, or hold the last reference to, a blocked worker.
  std::shared_ptr<const std::string> fallback_name_;
  // Publish the active AMF limits to resolution selection outside the codec worker.
  std::atomic<VideoResolutionLimits> cpu_amf_limits_{{0, 0}};
  std::chrono::steady_clock::time_point retry_after_{};
  std::chrono::steady_clock::time_point next_timeout_recovery_{};
  std::atomic<bool> abandoned_{false};
  std::atomic<bool> using_svt_{false};
};

WmfVideoEncoder::WmfVideoEncoder(std::shared_ptr<SystemClock> clock,
                                 VideoCodecType codec, ID3D11Device* capture_device)
    : impl_(std::make_unique<Impl>(std::move(clock), codec, capture_device)) {}
WmfVideoEncoder::~WmfVideoEncoder() {
  // A timed out capture job still owns its input and borrows Impl. Drain
  // it on the retirement thread before starting Impl destruction.
  if (impl_->abandoned_) impl_->worker_.Call([] {});
}

bool WmfVideoEncoder::SupportsNativeFrameInput(MiniRtcNativeVideoFrameType type) const {
  return impl_->capture_device_ && type == MiniRtcNativeVideoFrameD3D11Nv12;
}

bool WmfVideoEncoder::IsSupported(VideoCodecType codec) {
  if (codec == VideoCodecType::H265 || codec == VideoCodecType::AV1) {
    // A registered encoder may reject NV12 / Main or fail to start. Probe
    // with the same initial configuration used by native sessions.
    WmfVideoEncoder probe(std::make_shared<SystemClock>(), codec);
    return probe.Init(MediaCodecConfig{}, false) == 0;
  }
  if (codec != VideoCodecType::H264) return false;
  wmf::CodecThread worker;
  if (FAILED(worker.Status())) return false;
  return worker.Call([] {
    IMFActivate** activations = nullptr;
    UINT32 count = 0;
    const HRESULT hr = EnumerateEncoders(VideoCodecType::H264, &activations, &count);
    for (UINT32 i = 0; i < count; ++i) activations[i]->Release();
    CoTaskMemFree(activations);
    return SUCCEEDED(hr) && count > 0;
  });
}

int WmfVideoEncoder::Init(const MediaCodecConfig& config) {
  return Init(config, true);
}

int WmfVideoEncoder::Init(const MediaCodecConfig& config, bool allow_cpu_amf) {
  if (WorkerStalled()) return -1;
  auto bounded = config;
  const auto limits = impl_->using_svt_ ? SvtAv1Encoder::ResolutionLimits() : kWmfResolutionLimits;
  const auto [width, height] = FitVideoResolution(
      config.init_width, config.init_height, 0, 0, limits);
  bounded.init_width = width;
  bounded.init_height = height;
  if (!ValidConfig(bounded)) return -1;
  resolution_selector_ = {};
  impl_->worker_.Call([&] {
    impl_->Reset();
    impl_->fallback_.reset();
    std::atomic_store(&impl_->fallback_name_, std::shared_ptr<const std::string>{});
    impl_->cpu_amf_limits_.store({0, 0});
    impl_->retry_after_ = {};
    impl_->next_timeout_recovery_ = {};
    impl_->using_svt_ = false;
    impl_->initialized_ = false;
    impl_->failed_amd_pairs_.clear();
    impl_->use_driver_buffer_ = false;
    impl_->consecutive_hevc_timeouts_ = 0;
    impl_->hevc_timed_out_ = false;
    impl_->config_ = bounded;
    impl_->cadence_changes_supported_ = true;
    impl_->input_frame_rate_ = config.max_frame_rate;
    impl_->config_.init_bitrate =
        ClampEncoderTargetBitrate(config.init_bitrate, config.max_bitrate);
  });
  impl_->initialized_ = PrepareEncodeResolution(width, height).first > 0;
  if (!impl_->initialized_ && allow_cpu_amf) {
    impl_->initialized_ = impl_->worker_.Call([&] {
      return impl_->TryCpuAmf(bounded.init_width, bounded.init_height);
    });
  }
  return impl_->initialized_ ? 0 : -1;
}

VideoResolutionLimits WmfVideoEncoder::GetEncoderResolutionLimits() const {
  const auto amf_limits = impl_->cpu_amf_limits_.load();
  if (amf_limits.max_width > 0) return amf_limits;
  return impl_->using_svt_ ? SvtAv1Encoder::ResolutionLimits() : kWmfResolutionLimits;
}

bool WmfVideoEncoder::SupportsInputFrameRateUpdates() const {
  return !impl_->using_svt_;
}

std::pair<int, int> WmfVideoEncoder::PrepareEncodeResolution(int width, int height) {
  if (WorkerStalled() || HasPersistentHevcTimeout()) return {};
  const auto limits = GetEncoderResolutionLimits();
  if (impl_->using_svt_ || impl_->UsingCpuAmf())
    return FitVideoResolution(width, height, 0, 0, limits);
  // Initial construction is bounded by the Windows selector. A live
  // resize may probe several sizes, all sharing a single deadline.
  const bool bounded = impl_->initialized_ && impl_->IsDesktopH26x();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
  auto size = resolution_selector_.Select(width, height, limits, [&](int w, int h) {
    if (WorkerStalled()) return EncoderSizeSupport::Unavailable;
    auto pending = impl_->worker_.Submit([state = impl_.get(), w, h] {
      if (!state->CanRetryEncoder(w, h)) return EncoderSizeSupport::Unavailable;
      if (state->fallback_ || (state->encoder_ && state->config_.init_width == w &&
                                state->config_.init_height == h && !state->reconfigure_))
        return EncoderSizeSupport::Supported;
      state->config_.init_width = w;
      state->config_.init_height = h;
      const HRESULT hr = state->Initialize();
      if (SUCCEEDED(hr)) return EncoderSizeSupport::Supported;
      return hr == MF_E_INVALIDMEDIATYPE || hr == E_INVALIDARG
                 ? EncoderSizeSupport::Unsupported : EncoderSizeSupport::Unavailable;
    });
    if (bounded && pending.wait_until(deadline) != std::future_status::ready) {
      impl_->abandoned_ = true;
      LOG_WARN("WMF resize stalled at {}x{} for 1500 ms", w, h);
      return EncoderSizeSupport::Unavailable;
    }
    return pending.get();
  });
  if (WorkerStalled()) return {};
  // After device loss, let Encode switch to the negotiated software codec.
  if (!size.first && impl_->initialized_ && impl_->codec_ != VideoCodecType::H265 && !impl_->capture_device_)
    return FitVideoResolution(width, height, 0, 0, limits);
  return size;
}

int WmfVideoEncoder::Encode(const RawFrame& raw,
                           std::function<int(const EncodedFrame&)> callback) {
  size_t size = 0;
  if ((!raw.Buffer() && !(raw.NativeFrame() && SupportsNativeFrameInput(raw.NativeFrame()->type))) ||
      raw.Width() > 8192 || raw.Height() > 8192 ||
      !GetNv12FrameSize(raw.Width(), raw.Height(), &size) || raw.Size() < size)
    return -1;
  if (WorkerStalled()) return -1;
  // CPU input can still select a hardware MFT, including a different
  // adapter from the one that produced the desktop texture.
  const bool bounded = !impl_->fallback_ && impl_->IsDesktopH26x();
  auto encode = [state = impl_.get(), bounded](const RawFrame& raw,
                                               std::vector<EncodedFrame>& frames) {
    if (!state->initialized_ || state->hevc_timed_out_) return -1;
    if (!state->fallback_) {
      if (!raw.IsDetailRepeat() && !state->CanRetryEncoder(raw.Width(), raw.Height())) return -1;
      const HRESULT hr = state->EncodePicture(raw, frames);
      // The selector already moved on. A late completion must never
      // initialize a second fallback, encode again or publish output.
      if (state->abandoned_) return -1;
      if (SUCCEEDED(hr)) return 0;
      if (bounded && hr == HRESULT_FROM_WIN32(WAIT_TIMEOUT)) {
        state->abandoned_ = true;
        return -1;
      }
      if (raw.IsDetailRepeat()) return -1;
      if (state->capture_device_) {
        LOG_WARN("Capture-adapter surface encoding failed (0x{:08x})",
                 static_cast<uint32_t>(hr));
        return -1;  // The selector retries this frame on the previous path.
      }
      if (state->codec_ == VideoCodecType::H265) {
        LOG_WARN("Media Foundation HEVC encoding failed (0x{:08x})",
                 static_cast<uint32_t>(hr));
        state->Reset();
        state->reconfigure_ = state->consecutive_hevc_timeouts_ < 2;
        if (!state->reconfigure_) {
          state->hevc_timed_out_ = true;
          LOG_WARN("Media Foundation HEVC encoding stopped after repeated timeouts");
        }
        return -1;
      }
      state->Reset();
      if (state->abandoned_) return -1;
      LOG_WARN("Media Foundation hardware encoding failed (0x{:08x})", static_cast<uint32_t>(hr));
      if (state->TryCpuAmf(raw.Width(), raw.Height())) {
        const auto limits = state->cpu_amf_limits_.load();
        if (int(raw.Width()) > limits.max_width || int(raw.Height()) > limits.max_height) return -1;
      } else if (!state->StartSoftwareFallback(raw.Width(), raw.Height())) {
        return -1;
      }
    }
    const auto collect = [&](const EncodedFrame& frame) {
      frames.push_back(frame);
      return 0;
    };
    const int result = state->fallback_->Encode(raw, collect);
    if (result == 0 || raw.IsDetailRepeat() || !state->UsingCpuAmf()) return result;
    LOG_WARN("AMD AMF encoding failed; retrying the current frame with software {}", state->CodecName());
    frames.clear();
    if (!state->StartSoftwareFallback(raw.Width(), raw.Height())) return -1;
    return state->fallback_->Encode(raw, collect);
  };

  std::vector<EncodedFrame> frames;
  int result;
  if (bounded) {
    // ProcessInput/Output and D3D calls can block outside event waits.
    // A late job owns its input and result, never the caller's callback.
    // Keep the existing AMD HEVC first-frame search across adapter pairs.
    const auto timeout = std::chrono::milliseconds(
        impl_->active_amd_pair_ && !impl_->sequence_ ? 6500 : 1500);
    auto pending = impl_->worker_.Submit([encode, input = raw] {
      std::vector<EncodedFrame> output;
      const int status = encode(input, output);
      return std::make_pair(status, std::move(output));
    });
    if (pending.wait_for(timeout) != std::future_status::ready) {
      impl_->abandoned_ = true;
      LOG_WARN("WMF {} worker stalled for {} ms", impl_->CodecName(), timeout.count());
      return -1;
    }
    std::tie(result, frames) = pending.get();
    if (WorkerStalled()) return -1;
  } else {
    result = impl_->worker_.Call([&] { return encode(raw, frames); });
  }
  for (const auto& frame : frames)
    if (callback) callback(frame);
  return result;
}

int WmfVideoEncoder::ForceIdr() {
  if (WorkerStalled()) return -1;
  return impl_->worker_.Call([&] {
    impl_->force_idr_ = true;
    return impl_->fallback_ ? impl_->fallback_->ForceIdr() : 0;
  });
}

int WmfVideoEncoder::SetTargetBitrate(int bitrate) {
  if (bitrate <= 0 || WorkerStalled()) return -1;
  const bool bounded = !impl_->fallback_ && impl_->IsDesktopH26x();
  auto pending = impl_->worker_.Submit([state = impl_.get(), bitrate]() mutable {
    bitrate = ClampEncoderTargetBitrate(bitrate, state->config_.max_bitrate);
    if (state->fallback_) {
      const int result = state->fallback_->SetTargetBitrate(bitrate);
      if (result == 0) state->config_.init_bitrate = bitrate;
      return result;
    }
    if (!state->initialized_ || state->hevc_timed_out_) return -1;
    if (state->reconfigure_) {
      // A fresh transform will read this rate on the next input. Do not
      // touch a failed transform or a reader with an outstanding callback.
      state->config_.init_bitrate = bitrate;
      return 0;
    }
    if (!state->api_) return -1;
    if (state->quick_sync_desktop_ && bitrate == state->config_.init_bitrate)
      return 0;
    if (!state->bitrate_read_only_) {
      const HRESULT hr = SetUint(state->api_.Get(), CODECAPI_AVEncCommonMeanBitRate,
                                 bitrate);
      if (state->abandoned_) return -1;
      if (state->quick_sync_desktop_ && hr == S_FALSE) {
        // Coalesce read-only changes until the next rate restart.
        state->bitrate_read_only_ = true;
      } else if (hr != S_OK) {
        // Preserve the requested rate for the reopen without reporting
        // that the old transform applied it to the running stream.
        LOG_WARN("WMF {} bitrate change to {} bps failed (0x{:08x}), reopening",
                 state->CodecName(), bitrate, static_cast<uint32_t>(hr));
        state->config_.init_bitrate = bitrate;
        state->reconfigure_ = true;
        return -1;
      } else {
        state->streaming_bitrate_ = bitrate;
      }
    }
    state->last_rate_change_ms_ = state->clock_->CurrentTimeMs();
    state->config_.init_bitrate = bitrate;
    state->UpdateBufferSize(bitrate, state->force_idr_);
    return 0;
  });
  if (bounded && pending.wait_for(std::chrono::milliseconds(1500)) != std::future_status::ready) {
    impl_->abandoned_ = true;
    LOG_WARN("WMF {} bitrate update stalled for 1500 ms", impl_->CodecName());
    return -1;
  }
  return pending.get();
}

int WmfVideoEncoder::SetTargetFrameRate(int frame_rate) {
  if (WorkerStalled()) return -1;
  if (frame_rate <= 0 || frame_rate > 240) return -1;
  return impl_->worker_.Call([&] {
    if (impl_->fallback_) {
      const int result = impl_->fallback_->SetTargetFrameRate(frame_rate);
      if (result == 0) {
        impl_->config_.max_frame_rate = frame_rate;
        impl_->input_frame_rate_ = frame_rate;
      }
      return result;
    }
    if (!impl_->encoder_) return -1;
    if (impl_->config_.max_frame_rate != frame_rate) impl_->reconfigure_ = true;
    impl_->config_.max_frame_rate = frame_rate;
    impl_->input_frame_rate_ = frame_rate;
    return 0;
  });
}

void WmfVideoEncoder::UpdateCaptureFrameRateLimit(int frame_rate) {
  if (WorkerStalled()) return;
  impl_->worker_.Call([&] {
    impl_->config_.max_frame_rate = frame_rate;
    impl_->input_frame_rate_ = std::min(impl_->input_frame_rate_, frame_rate);
    // Keep the running media type when raising a quality-priority ceiling.
    // The admitted frame cadence will raise the nominal rate if necessary.
    impl_->candidate_fps_ = impl_->streaming_fps_;
    impl_->last_fps_hint_ms_ = -1;
    impl_->recovery_frames_ = 0;
    if (!impl_->quick_sync_desktop_ || !impl_->cadence_changes_supported_)
      impl_->reconfigure_ = true;
  });
}

int WmfVideoEncoder::SetInputFrameRate(int frame_rate) {
  if (WorkerStalled()) return -1;
  if (frame_rate <= 0 || frame_rate > 240) return -1;
  return impl_->worker_.Call([&] {
    if (!impl_->initialized_) return -1;
    const int fps = std::min(frame_rate, impl_->config_.max_frame_rate);
    if (!impl_->fallback_) impl_->ObserveInputFrameRate(fps);
    if (fps == impl_->input_frame_rate_) return 0;
    if (impl_->fallback_) {
      const int result = impl_->UsingCpuAmf() ? impl_->fallback_->SetInputFrameRate(fps)
                                              : impl_->fallback_->SetTargetFrameRate(fps);
      if (result != 0) return -1;
    }
    impl_->input_frame_rate_ = fps;
    return 0;
  });
}

int WmfVideoEncoder::GetResolution(int* width, int* height) const {
  if (WorkerStalled()) return -1;
  if (!width || !height) return -1;
  return impl_->worker_.Call([&] {
    if (impl_->fallback_) return impl_->fallback_->GetResolution(width, height);
    if (!impl_->encoder_) return -1;
    *width = impl_->config_.init_width;
    *height = impl_->config_.init_height;
    return 0;
  });
}

std::string WmfVideoEncoder::GetEncoderName() const {
  if (auto name = std::atomic_load(&impl_->fallback_name_)) return *name;
  const char* codec = impl_->CodecName();
  if (impl_->capture_vendor_ == kIntelAdapterVendorId)
    return std::string("Quick Sync (") + codec + ")";
  if (impl_->capture_vendor_ == kAmdAdapterVendorId)
    return std::string("AMD Media Foundation (") + codec + ", D3D11)";
  return std::string("Media Foundation (") + codec + ", HW)";
}

bool WmfVideoEncoder::WorkerStalled() const {
  return impl_->abandoned_.load();
}

bool WmfVideoEncoder::HasPersistentHevcTimeout() const {
  return impl_->hevc_timed_out_;
}
}  // namespace minirtc
