#include "amd_h264_session.h"
#include "amf_frame_io.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>
#include <vector>

#include <components/VideoEncoderVCE.h>
#include <core/Factory.h>
#include <core/Version.h>

#include "log.h"

namespace minirtc {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using amf_detail::IoResult;

bool Check(AMF_RESULT status, const char* operation) {
  if (status == AMF_OK) return true;
  LOG_WARN("AMF H.264: {} failed (AMF_RESULT={})", operation, static_cast<int>(status));
  return false;
}

struct Adapter {
  ComPtr<IDXGIAdapter1> handle;
  DXGI_ADAPTER_DESC1 desc{};
};

// Constrained Baseline, progressive pictures, ITU-T H.264 Annex A, table A-1.
// A driver can choose its default level from frame size alone even at 120 Hz.
int RequiredLevel(int w, int h, int fps, int bitrate) {
  struct Limit {
    int level, frame_mbs, mbs_per_second, bitrate_kbps;
  };
  constexpr Limit limits[] = {
      {31, 3600, 108000, 14000},     {32, 5120, 216000, 20000},     {40, 8192, 245760, 20000},
      {41, 8192, 245760, 50000},     {42, 8704, 522240, 50000},     {50, 22080, 589824, 135000},
      {51, 36864, 983040, 240000},   {52, 36864, 2073600, 240000},  {60, 139264, 4177920, 240000},
      {61, 139264, 8355840, 480000}, {62, 139264, 16711680, 800000}};
  const int cols = (w + 15) / 16, rows = (h + 15) / 16;
  const int mbs = cols * rows, longest = std::max(cols, rows);
  for (const auto& limit : limits) {
    if (mbs <= limit.frame_mbs && longest * longest <= 8 * limit.frame_mbs &&
        mbs * fps <= limit.mbs_per_second && bitrate <= limit.bitrate_kbps * 1000)
      return limit.level;
  }
  return 0;
}

std::vector<Adapter> AmdAdapters() {
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return {};
  std::vector<Adapter> adapters;
  for (UINT index = 0;; ++index) {
    Adapter adapter;
    if (factory->EnumAdapters1(index, &adapter.handle) != S_OK) break;
    if (FAILED(adapter.handle->GetDesc1(&adapter.desc)) || adapter.desc.VendorId != 0x1002 ||
        (adapter.desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
      continue;
    adapters.push_back(std::move(adapter));
  }
  std::stable_sort(adapters.begin(), adapters.end(), [](const Adapter& lhs, const Adapter& rhs) {
    return lhs.desc.DedicatedVideoMemory > rhs.desc.DedicatedVideoMemory;
  });
  return adapters;
}

struct Runtime {
  HMODULE module = nullptr;
  amf::AMFFactory* factory = nullptr;

  ~Runtime() {
    if (module) FreeLibrary(module);
  }

  bool Open() {
    module = LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return false;
    const auto init = reinterpret_cast<AMFInit_Fn>(GetProcAddress(module, AMF_INIT_FUNCTION_NAME));
    const auto query = reinterpret_cast<AMFQueryVersion_Fn>(
        GetProcAddress(module, AMF_QUERY_VERSION_FUNCTION_NAME));
    amf_uint64 version = 0;
    amf_uint64 requested = AMF_FULL_VERSION;
    if (query && query(&version) == AMF_OK) {
      LOG_INFO("AMF runtime {}.{}.{}.{}", version >> 48, (version >> 32) & 0xffff,
               (version >> 16) & 0xffff, version & 0xffff);
      if (version < AMF_MAKE_FULL_VERSION(1, 4, 35, 0)) {
        LOG_WARN("AMF H.264 requires runtime 1.4.35 or later");
        return false;
      }
      requested = std::min<amf_uint64>(version, AMF_FULL_VERSION);
    }
    return init && Check(init(requested, &factory), "initialize runtime") && factory;
  }
};
}  // namespace

struct AmdH264Session::Impl {
  Runtime runtime;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> immediate;
  amf::AMFContextPtr context;
  amf::AMFComponentPtr encoder;
  int width = 0;
  int height = 0;
  int key_interval = 1;
  int frame_rate = 0;
  int input_fps = 0;
  int target_bitrate = 0;
  int active_level = 0;
  uint64_t sequence = 0;
  bool timed_query = false;
  // A normal Windows Sleep(1) can consume most of a 60 Hz frame interval.
  HANDLE retry_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_MODIFY_STATE | SYNCHRONIZE);
  amf_int64 access_unit_limit = 0;

  ~Impl() {
    CloseDevice();
    if (retry_timer) CloseHandle(retry_timer);
  }

  void WaitForRetry() {
    LARGE_INTEGER due;
    due.QuadPart = -5000;  // 0.5 ms in relative 100 ns units.
    if (retry_timer && SetWaitableTimer(retry_timer, &due, 0, nullptr, nullptr, FALSE) &&
        WaitForSingleObject(retry_timer, 2) != WAIT_FAILED) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Keep bursts short on screen content. Older drivers can reject this
  // optional hint and still implement the negotiated CBR target.
  void UpdateAccessUnitLimit(bool key) {
    // Budget against frames actually submitted, within AMF's MaxAUSize range.
    const amf_int64 limit = std::min(100'000'000LL, (key ? 4LL : 1LL) * target_bitrate / input_fps);
    if (limit != access_unit_limit) {
      encoder->SetProperty(AMF_VIDEO_ENCODER_MAX_AU_SIZE, limit);
      access_unit_limit = limit;
    }
  }

  void CloseEncoder() {
    if (encoder) encoder->Terminate();
    encoder.Release();
  }

  void CloseDevice() {
    CloseEncoder();
    if (context) context->Terminate();
    context.Release();
    immediate.Reset();
    device.Reset();
  }

  bool OpenDevice(IDXGIAdapter1* adapter) {
    const HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                         D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                         D3D11_SDK_VERSION, &device, nullptr, &immediate);
    if (FAILED(hr)) {
      LOG_WARN("AMF H.264: D3D11CreateDevice failed (HRESULT=0x{:08x})", static_cast<uint32_t>(hr));
      return false;
    }
    return Check(runtime.factory->CreateContext(&context), "create context") &&
           Check(context->InitDX11(device.Get()), "initialize DX11");
  }

  bool Configure(int w, int h, int fps, int bitrate, int interval) {
    const int level = RequiredLevel(w, h, fps, bitrate);
    if (!level) return false;
    CloseEncoder();
    if (!Check(runtime.factory->CreateComponent(context, AMFVideoEncoderVCE_AVC, &encoder),
               "create AVC encoder"))
      return false;
    auto set = [&](const wchar_t* name, auto value, const char* label) {
      return Check(encoder->SetProperty(name, value), label);
    };
    if (!set(AMF_VIDEO_ENCODER_USAGE, amf_int64(AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY),
             "usage") ||
        !set(AMF_VIDEO_ENCODER_PROFILE, amf_int64(AMF_VIDEO_ENCODER_PROFILE_CONSTRAINED_BASELINE),
             "profile") ||
        !set(AMF_VIDEO_ENCODER_PROFILE_LEVEL, amf_int64(level), "H.264 level") ||
        !set(AMF_VIDEO_ENCODER_FRAMESIZE, AMFConstructSize(w, h), "frame size") ||
        !set(AMF_VIDEO_ENCODER_INPUT_COLOR_PROFILE, amf_int64(AMF_VIDEO_CONVERTER_COLOR_PROFILE_601),
             "BT.601 limited-range input") ||
        !set(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE, amf_int64(AMF_VIDEO_CONVERTER_COLOR_PROFILE_601),
             "BT.601 limited-range output") ||
        !set(AMF_VIDEO_ENCODER_FRAMERATE, AMFConstructRate(fps, 1), "frame rate") ||
        !set(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
             amf_int64(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR), "CBR") ||
        !set(AMF_VIDEO_ENCODER_TARGET_BITRATE, amf_int64(bitrate), "target bitrate") ||
        !set(AMF_VIDEO_ENCODER_RATE_CONTROL_SKIP_FRAME_ENABLE, false, "disable frame skipping") ||
        !set(AMF_VIDEO_ENCODER_IDR_PERIOD, amf_int64(0), "use application-requested IDRs"))
      return false;
    encoder->SetProperty(AMF_VIDEO_ENCODER_QUALITY_PRESET,
                         amf_int64(AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED));
    encoder->SetProperty(AMF_VIDEO_ENCODER_B_PIC_PATTERN, amf_int64(0));
    encoder->SetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
    amf::AMFCapsPtr caps;
    bool supported = false;
    timed_query =
        encoder->GetCaps(&caps) == AMF_OK && caps &&
        caps->GetProperty(AMF_VIDEO_ENCODER_CAP_QUERY_TIMEOUT_SUPPORT, &supported) == AMF_OK &&
        supported && encoder->SetProperty(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, amf_int64(2)) == AMF_OK;
    if (!Check(encoder->Init(amf::AMF_SURFACE_NV12, w, h), "initialize AVC")) return false;
    width = w;
    height = h;
    key_interval = interval;
    target_bitrate = bitrate;
    active_level = level;
    access_unit_limit = 0;
    frame_rate = fps;
    input_fps = fps;
    sequence = 0;
    return true;
  }

  bool RaiseLevel(int fps, int bitrate) {
    const int old_fps = frame_rate, old_bitrate = target_bitrate, old_input = input_fps;
    if (Configure(width, height, fps, bitrate, key_interval)) return true;
    // A rejected level change should leave the previous stream usable.
    if (!Configure(width, height, old_fps, old_bitrate, key_interval)) CloseEncoder();
    input_fps = old_input;
    return false;
  }
};

AmdH264Session::AmdH264Session() = default;
AmdH264Session::~AmdH264Session() = default;

bool AmdH264Session::Open(int w, int h, int fps, int bitrate, int interval) {
  if (w < 2 || h < 2 || w > 8192 || h > 8192 || ((w | h) & 1) || fps < 1 || fps > 240 ||
      bitrate <= 0 || interval <= 0)
    return false;
  if (impl_ && impl_->Configure(w, h, fps, bitrate, interval)) return true;
  impl_.reset();
  auto adapters = AmdAdapters();
  if (adapters.empty()) return false;
  auto next = std::make_unique<Impl>();
  if (!next->runtime.Open()) return false;
  for (const auto& adapter : adapters) {
    if (next->OpenDevice(adapter.handle.Get()) && next->Configure(w, h, fps, bitrate, interval)) {
      LOG_INFO("AMF H.264: using AMD device {:04x}, {}x{} at {} fps", adapter.desc.DeviceId, w, h,
               fps);
      impl_ = std::move(next);
      return true;
    }
    LOG_INFO("AMF H.264: AMD device {:04x} did not accept {}x{} at {} fps",
             adapter.desc.DeviceId, w, h, fps);
    next->CloseDevice();
  }
  return false;
}

bool AmdH264Session::SetBitrate(int bitrate) {
  if (!impl_ || !impl_->encoder || bitrate <= 0) return false;
  const int level = RequiredLevel(impl_->width, impl_->height, impl_->frame_rate, bitrate);
  if (!level) return false;
  if (level > impl_->active_level) {
    const int input_fps = impl_->input_fps;
    if (!impl_->RaiseLevel(impl_->frame_rate, bitrate)) return false;
    impl_->input_fps = input_fps;
    return true;
  }
  if (!Check(impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, amf_int64(bitrate)),
             "change bitrate"))
    return false;
  impl_->target_bitrate = bitrate;
  return true;
}

bool AmdH264Session::SetFrameRate(int fps) {
  if (!impl_ || !impl_->encoder || fps <= 0 || fps > 240) return false;
  const int level = RequiredLevel(impl_->width, impl_->height, fps, impl_->target_bitrate);
  if (!level) return false;
  if (level > impl_->active_level) return impl_->RaiseLevel(fps, impl_->target_bitrate);
  if (!Check(impl_->encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, AMFConstructRate(fps, 1)),
             "change frame rate"))
    return false;
  impl_->frame_rate = fps;
  impl_->input_fps = fps;
  return true;
}

bool AmdH264Session::SetInputFrameRate(int fps) {
  if (!impl_ || !impl_->encoder || fps <= 0 || fps > impl_->frame_rate) return false;
  // Updating the driver's negotiated rate can force an IDR on routine
  // capture measurements. Express actual cadence in input sample timing.
  impl_->input_fps = fps;
  return true;
}

bool AmdH264Session::Encode(const uint8_t* nv12, size_t size, int64_t capture_us, bool request_idr,
                            const Output& emit) {
  if (!impl_ || !impl_->encoder || !nv12 || !emit || capture_us < 0 ||
      capture_us > std::numeric_limits<int64_t>::max() / 10)
    return false;
  auto& s = *impl_;
  const size_t luma = size_t(s.width) * s.height;
  if (size < luma + luma / 2) return false;
  amf::AMFSurfacePtr frame;
  if (!Check(s.context->AllocSurface(amf::AMF_MEMORY_DX11, amf::AMF_SURFACE_NV12, s.width, s.height,
                                     &frame),
             "allocate DX11 surface"))
    return false;
  auto* plane = frame->GetPlaneAt(0);
  if (!plane || !plane->GetNative() || plane->GetOffsetX() || plane->GetOffsetY()) return false;
  auto* texture = static_cast<ID3D11Texture2D*>(plane->GetNative());
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  if (desc.Format != DXGI_FORMAT_NV12 || desc.ArraySize != 1 || desc.Usage != D3D11_USAGE_DEFAULT ||
      desc.Width < UINT(s.width) || desc.Height < UINT(s.height))
    return false;
  const D3D11_BOX box{0, 0, 0, UINT(s.width), UINT(s.height), 1};
  {
    amf::AMFContext::AMFDX11Locker lock(s.context);
    const bool full = desc.Width == UINT(s.width) && desc.Height == UINT(s.height);
    s.immediate->UpdateSubresource(texture, 0, full ? nullptr : &box, nv12, s.width, 0);
  }
  const amf_pts pts = capture_us * 10;  // AMF timestamps use 100 ns units.
  frame->SetPts(pts);
  frame->SetDuration(10000000LL / s.input_fps);
  const bool key = request_idr || s.sequence % s.key_interval == 0;
  s.UpdateAccessUnitLimit(key);
  if (key) {
    if (!Check(frame->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE,
                                  amf_int64(AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR)),
               "request IDR") ||
        !Check(frame->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, true), "insert SPS") ||
        !Check(frame->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true), "insert PPS"))
      return false;
  }
  const auto deadline = Clock::now() + std::chrono::milliseconds(250);
  amf::AMFDataPtr data;
  bool blocking_receive = false;
  auto submit = [&] {
    const auto status = s.encoder->SubmitInput(frame);
    if (status == AMF_INPUT_FULL || status == AMF_DECODER_NO_FREE_SURFACES) return IoResult::retry;
    // A driver that requires another input cannot deliver the final static
    // frame under the synchronous MediaCodec contract.
    return Check(status, "submit input") ? IoResult::ready : IoResult::failed;
  };
  auto receive = [&] {
    const auto started = Clock::now();
    const auto status = s.encoder->QueryOutput(&data);
    blocking_receive = s.timed_query && Clock::now() - started >= std::chrono::milliseconds(1);
    if (status == AMF_REPEAT || (status == AMF_OK && !data)) return IoResult::retry;
    return Check(status, "query output") && data ? IoResult::ready : IoResult::failed;
  };
  auto wait = [&] {
    if (!blocking_receive) s.WaitForRetry();
  };
  if (!amf_detail::SubmitAndReceive(submit, receive, wait,
                                    [&] { return Clock::now() >= deadline; })) {
    LOG_WARN("AMF H.264: frame failed or timed out; device HRESULT=0x{:08x}",
             static_cast<uint32_t>(s.device->GetDeviceRemovedReason()));
    return false;
  }
  amf::AMFBufferPtr packet(data);
  amf_int64 kind = -1;
  if (!packet || !packet->GetSize() || !packet->GetNative() || data->GetPts() != pts ||
      !Check(data->GetProperty(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE, &kind), "read frame type"))
    return false;
  ++s.sequence;
  emit(static_cast<const uint8_t*>(packet->GetNative()), packet->GetSize(), capture_us,
       kind == AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR);
  return true;
}

}  // namespace minirtc
