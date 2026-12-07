#include "harmony_video_decoder.h"
#include "dav1d/dav1d_av1_decoder.h"
#include "openh264/openh264_decoder.h"
#include <dav1d/dav1d.h>
#include <hilog/log.h>
#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avformat.h>
#include <native_image/native_image.h>
#include <native_window/external_window.h>
#include <libyuv.h>
#include <algorithm>
#include <cstring>

namespace minirtc {
// A retained output token can outlive a decoder reset. Invalidate the codec
// under this lock before destroying it, so a stale index can never be reused.
struct HarmonyDecoderSurface {
  std::mutex mutex;
  OH_AVCodec* codec = nullptr;
  OH_NativeImage* parking = nullptr;
  OHNativeWindow* parking_window = nullptr;
  OHNativeWindow* target = nullptr;
  std::atomic<bool> failed{false};

  ~HarmonyDecoderSurface() {
    if (target) OH_NativeWindow_NativeObjectUnreference(target);
    if (parking) OH_NativeImage_Destroy(&parking);
  }
};

namespace {
struct SurfaceOutput {
  std::shared_ptr<HarmonyDecoderSurface> state;
  uint32_t index;
  std::atomic<unsigned> refs{1};
  bool consumed = false;

  static void Retain(void* owner) { ++static_cast<SurfaceOutput*>(owner)->refs; }
  static void Release(void* owner) {
    auto* output = static_cast<SurfaceOutput*>(owner);
    if (--output->refs == 0) delete output;
  }
  ~SurfaceOutput() {
    std::lock_guard lock(state->mutex);
    if (!consumed && state->codec && OH_VideoDecoder_FreeOutputBuffer(state->codec, index) != AV_ERR_OK)
      state->failed = true;
  }
  static int Render(void* owner, void* window) {
    auto& output = *static_cast<SurfaceOutput*>(owner);
    auto& state = *output.state;
    auto* target = static_cast<OHNativeWindow*>(window);
    std::lock_guard lock(state.mutex);
    if (!state.codec || (target && (state.failed || output.consumed))) return -1;
    if (state.target != target) {
      if (OH_VideoDecoder_SetSurface(state.codec, target ? target : state.parking_window) != AV_ERR_OK) {
        state.failed = true;
        return -1;
      }
      if (target) OH_NativeWindow_NativeObjectReference(target);
      if (state.target) OH_NativeWindow_NativeObjectUnreference(state.target);
      state.target = target;
      if (target) OH_NativeWindow_NativeWindowSetScalingModeV2(target, OH_SCALING_MODE_SCALE_FIT_V2);
    }
    if (!target) return 0;
    if (OH_VideoDecoder_RenderOutputBuffer(state.codec, output.index) == AV_ERR_OK) {
      output.consumed = true;
      return 0;
    }
    state.failed = true;
    return -1;
  }
};

constexpr const char* kLogTag = "CrossDeskDecoder";
bool HardwareFailure(const char* stage, int error) {
  OH_LOG_Print(LOG_APP, LOG_WARN, 0, kLogTag, "Hardware decoder failure: stage=%{public}s code=%{public}d", stage, error);
  return false;
}
bool Size(int w, int h) { return w > 0 && h > 0 && w <= 8192 && h <= 8192 && !(w & 1) && !(h & 1); }
int Field(OH_AVFormat* format, const char* name, int fallback) {
  int32_t value = fallback; OH_AVFormat_GetIntValue(format, name, &value); return value;
}
bool PushInput(OH_AVCodec* codec, const uint8_t* data, size_t size, int64_t pts, uint32_t flags) {
  uint32_t index = 0;
  if (OH_VideoDecoder_QueryInputBuffer(codec, &index, 10000) != AV_ERR_OK) return false;
  auto* buffer = OH_VideoDecoder_GetInputBuffer(codec, index);
  auto* bytes = buffer ? OH_AVBuffer_GetAddr(buffer) : nullptr;
  if (!bytes || OH_AVBuffer_GetCapacity(buffer) < static_cast<int64_t>(size)) return false;
  std::memcpy(bytes, data, size);
  OH_AVCodecBufferAttr attr{};
  attr.pts = pts;
  attr.size = static_cast<int32_t>(size);
  attr.flags = flags;
  return OH_AVBuffer_SetBufferAttr(buffer, &attr) == AV_ERR_OK &&
         OH_VideoDecoder_PushInputBuffer(codec, index) == AV_ERR_OK;
}
}
HarmonyVideoDecoder::HarmonyVideoDecoder(std::shared_ptr<SystemClock> clock, VideoCodecType type, bool surface_output)
    : clock_(std::move(clock)), type_(type), use_surface_(surface_output) {}
HarmonyVideoDecoder::~HarmonyVideoDecoder() {
  StopHardware();
  OH_LOG_Print(LOG_APP, LOG_INFO, 0, kLogTag,
    "Decode summary: mime=%{public}s hardware_frames=%{public}llu software_frames=%{public}llu",
    VideoCodecMime(type_), static_cast<unsigned long long>(hardware_frames_), static_cast<unsigned long long>(software_frames_));
}
bool HarmonyVideoDecoder::Supported(VideoCodecType type) {
  if (!VideoCodecMime(type)) return false;
  auto* capability = OH_AVCodec_GetCapabilityByCategory(VideoCodecMime(type), false, HARDWARE);
  return capability && OH_AVCapability_IsHardware(capability);
}
int HarmonyVideoDecoder::Init() {
  std::lock_guard lock(mutex_);
  if (initialized_) return -1;
  const bool hardware = Supported(type_);
  OH_LOG_Print(LOG_APP, LOG_INFO, 0, kLogTag, "Decode request: mime=%{public}s hardware_available=%{public}d", VideoCodecMime(type_), int(hardware));
  if (!hardware && Fallback("no hardware capability") != 0) return -1;
  initialized_ = true; return 0;
}
void HarmonyVideoDecoder::StopHardware() {
  { std::lock_guard lock(pending_mutex_); stop_ = true; }
  pending_ready_.notify_one();
  if (output_.joinable()) output_.join();
  {
    std::unique_lock<std::mutex> lock;
    if (surface_) {
      lock = std::unique_lock(surface_->mutex);
      surface_->codec = nullptr;
    }
    if (codec_) { OH_VideoDecoder_Stop(codec_); OH_VideoDecoder_Destroy(codec_); codec_ = nullptr; }
  }
  surface_.reset();
  std::lock_guard lock(pending_mutex_); pending_.clear();
}
int HarmonyVideoDecoder::Fallback(const char* reason) {
  StopHardware();
  if (type_ == VideoCodecType::H265) {
    HardwareFailure(reason, 0);
    return -1;
  }
  if (type_ == VideoCodecType::H264) software_ = std::make_unique<OpenH264Decoder>(clock_, false);
  else software_ = std::make_unique<Dav1dAv1Decoder>(clock_, false);
  if (software_->Init() != 0) {
    OH_LOG_Print(LOG_APP, LOG_ERROR, 0, kLogTag, "Software decoder initialization failed: mime=%{public}s", VideoCodecMime(type_));
    software_.reset(); return -1;
  }
  OH_LOG_Print(LOG_APP, LOG_WARN, 0, kLogTag,
    "Decoder selected: mode=software mime=%{public}s name=%{public}s reason=%{public}s",
    VideoCodecMime(type_), software_->GetDecoderName().c_str(), reason);
  return 0;
}
int HarmonyVideoDecoder::DecodeSoftware(std::unique_ptr<ReceivedFrame> frame, std::function<void(const DecodedFrame*)> callback) {
  return software_->Decode(std::move(frame), [this, callback = std::move(callback)](const DecodedFrame* output) {
    if (output && ++software_frames_ == 1) {
      OH_LOG_Print(LOG_APP, LOG_INFO, 0, kLogTag,
        "First decoded frame: mode=software mime=%{public}s name=%{public}s size=%{public}ux%{public}u",
        VideoCodecMime(type_), software_->GetDecoderName().c_str(), output->DecodedWidth(), output->DecodedHeight());
    }
    if (callback) callback(output);
  });
}
bool HarmonyVideoDecoder::Configure(int w, int h) {
  StopHardware();
  auto* capability = OH_AVCodec_GetCapabilityByCategory(VideoCodecMime(type_), false, HARDWARE);
  if (!capability || !OH_AVCapability_IsHardware(capability)) return HardwareFailure("hardware capability unavailable", 0);
  if (!OH_AVCapability_IsVideoSizeSupported(capability, w, h)) return HardwareFailure("unsupported video size", 0);
  const char* name = OH_AVCapability_GetName(capability);
  if (!name) return HardwareFailure("missing component name", 0);
  name_ = name; codec_ = OH_VideoDecoder_CreateByName(name);
  if (!codec_) return HardwareFailure("create", 0);
  auto* format = OH_AVFormat_Create();
  if (!format) return HardwareFailure("create format", 0);
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_WIDTH, w); OH_AVFormat_SetIntValue(format, OH_MD_KEY_HEIGHT, h);
  if (!use_surface_) OH_AVFormat_SetIntValue(format, OH_MD_KEY_PIXEL_FORMAT, AV_PIXEL_FORMAT_NV12);
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_ENABLE_SYNC_MODE, 1);
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_VIDEO_ENABLE_LOW_LATENCY, 1);
  const auto configured = OH_VideoDecoder_Configure(codec_, format);
  OH_AVFormat_Destroy(format);
  if (configured != AV_ERR_OK) return HardwareFailure("configure", configured);
  if (use_surface_) {
    surface_ = std::make_shared<HarmonyDecoderSurface>();
    surface_->parking = OH_ConsumerSurface_Create();
    if (surface_->parking) surface_->parking_window = OH_NativeImage_AcquireNativeWindow(surface_->parking);
    if (!surface_->parking_window ||
        OH_VideoDecoder_SetSurface(codec_, surface_->parking_window) != AV_ERR_OK)
      return HardwareFailure("configure output Surface", 0);
    surface_->codec = codec_;
  }
  const auto prepared = OH_VideoDecoder_Prepare(codec_);
  if (prepared != AV_ERR_OK) return HardwareFailure("prepare", prepared);
  const auto started = OH_VideoDecoder_Start(codec_);
  if (started != AV_ERR_OK) return HardwareFailure("start", started);
  if (type_ == VideoCodecType::H265) {
    const auto csd = hevc_config_.CodecData();
    if (!PushInput(codec_, csd.data(), csd.size(), 0, AVCODEC_BUFFER_FLAGS_CODEC_DATA))
      return HardwareFailure("submit HEVC parameter sets", 0);
  }
  OH_LOG_Print(LOG_APP, LOG_INFO, 0, kLogTag,
    "Decoder selected: mode=hardware mime=%{public}s name=%{public}s size=%{public}dx%{public}d output=%{public}s",
    VideoCodecMime(type_), name_.c_str(), w, h, use_surface_ ? "Surface" : "NV12");
  configured_width_ = w; configured_height_ = h; width_ = w; height_ = h;
  failed_ = false; stop_ = false; output_ = std::thread([this] { Drain(); }); return true;
}
void HarmonyVideoDecoder::RecoverAtKeyFrame() {
  std::lock_guard lock(mutex_);
  if (use_surface_) { use_surface_ = false; StopHardware(); }
  else if (!software_) Fallback("hardware decoder stopped producing frames");
}

int HarmonyVideoDecoder::Decode(std::unique_ptr<ReceivedFrame> frame, std::function<void(const DecodedFrame*)> callback) {
  std::lock_guard lock(mutex_);
  if (!initialized_ || !frame || !frame->Buffer() || !frame->Size() || frame->Size() > 8*1024*1024) return -1;
  if (software_) return DecodeSoftware(std::move(frame), std::move(callback));
  if (surface_ && (surface_->failed || failed_)) {
    use_surface_ = false;
    StopHardware();
    return -1; // Resume on a key frame using the hardware buffer path.
  }
  int w = configured_width_, h = configured_height_;
  bool reconfigure = false;
  size_t picture_offset = 0;
  uint32_t flags = AVCODEC_BUFFER_FLAGS_NONE;
  if (type_ == VideoCodecType::H264) { parser_.ParseBitstream(frame->Buffer(), frame->Size()); parser_.GetResolution(&w, &h); }
  else if (type_ == VideoCodecType::H265) {
    const auto action = hevc_config_.ReadAccessUnit(frame->Buffer(), frame->Size(), codec_ != nullptr);
    if (action == H265DecoderConfig::Action::NoPicture) return 0;
    if (action == H265DecoderConfig::Action::RequestKeyFrame) return -1;
    reconfigure = action == H265DecoderConfig::Action::Configure;
    picture_offset = hevc_config_.picture_offset;
    if (hevc_config_.random_access) flags = AVCODEC_BUFFER_FLAGS_SYNC_FRAME;
    w = hevc_config_.width;
    h = hevc_config_.height;
  } else { Dav1dSequenceHeader header{}; if (dav1d_parse_sequence_header(&header, frame->Buffer(), frame->Size()) == 0) { w = header.max_width; h = header.max_height; } }
  if (!Size(w, h)) return -1; // Request an initial key frame rather than guessing dimensions.
  const bool configure = reconfigure || !codec_ || w != configured_width_ || h != configured_height_;
  if (configure && !Configure(w, h)) {
    const bool retry_buffer = use_surface_;
    use_surface_ = false;
    if (!retry_buffer || !Configure(w, h)) {
      if (Fallback("hardware configuration failed") != 0) return -1;
      return DecodeSoftware(std::move(frame), std::move(callback));
    }
  }
  {
    std::lock_guard lock(pending_mutex_);
    if (pending_.size() >= 64 || (!pending_.empty() && clock_->CurrentTimeUs() - pending_.begin()->second.submitted > 2'000'000)) {
      HardwareFailure("output backlog or timeout", 0); failed_ = true;
    }
  }
  if (!failed_) {
    const auto pts = next_pts_ = std::max(next_pts_ + 1, clock_->CurrentTimeUs());
    // The output thread can receive the picture as soon as PushInput submits it.
    {
      std::lock_guard lock(pending_mutex_);
      pending_.emplace(pts, Pending{frame->CapturedTimestamp(), frame->ReceivedTimestamp(),
                                    clock_->CurrentTimeUs(), callback});
    }
    if (PushInput(codec_, frame->Buffer() + picture_offset, frame->Size() - picture_offset, pts, flags)) {
      pending_ready_.notify_one();
      return 0;
    }
  }
  if (use_surface_) {
    use_surface_ = false;
    StopHardware();
    return -1;
  }
  if (Fallback(failed_ ? "hardware output failed or timed out" : "hardware input submission failed") != 0) return -1;
  DecodeSoftware(std::move(frame), std::move(callback));
  return -1; // Abandoned reference frames require a fresh key frame in the same codec.
}
void HarmonyVideoDecoder::Drain() {
  bool format_changed = true;
  while (!stop_ && !failed_) {
    {
      std::unique_lock lock(pending_mutex_);
      pending_ready_.wait(lock, [this] { return stop_ || !pending_.empty(); });
      if (stop_) break;
    }
    uint32_t index = 0;
    const auto status = OH_VideoDecoder_QueryOutputBuffer(codec_, &index, 10000);
    if (status == AV_ERR_TRY_AGAIN_LATER) continue;
    if (status == AV_ERR_STREAM_CHANGED) { format_changed = true; continue; }
    if (status != AV_ERR_OK) { HardwareFailure("query output", status); failed_ = true; break; }
    bool transferred = false;
    const bool ok = Output(index, transferred, format_changed);
    const auto released = transferred ? AV_ERR_OK : OH_VideoDecoder_FreeOutputBuffer(codec_, index);
    if (released != AV_ERR_OK || !ok) {
      HardwareFailure(ok ? "release output" : "invalid output buffer or format", released); failed_ = true;
    }
  }
}
bool HarmonyVideoDecoder::Output(uint32_t index, bool& transferred, bool& format_changed) {
  auto* buffer = OH_VideoDecoder_GetOutputBuffer(codec_, index);
  OH_AVCodecBufferAttr attr{};
  if (!buffer || OH_AVBuffer_GetBufferAttr(buffer, &attr) != AV_ERR_OK) return false;
  if ((!surface_ && !attr.size) || (attr.flags & AVCODEC_BUFFER_FLAGS_EOS)) return true;
  Pending pending;
  { std::lock_guard lock(pending_mutex_);
    auto it = pending_.find(attr.pts); if (it == pending_.end()) return true;
    pending = std::move(it->second); pending_.erase(it);
  }
  // Surface frames only need the visible dimensions, which change with the output format.
  std::unique_ptr<OH_AVFormat, decltype(&OH_AVFormat_Destroy)> format_owner(nullptr, OH_AVFormat_Destroy);
  int w = width_, h = height_;
  if (!surface_ || format_changed) {
    format_owner.reset(OH_VideoDecoder_GetOutputDescription(codec_));
    if (!format_owner) return false;
    w = Field(format_owner.get(), OH_MD_KEY_VIDEO_PIC_WIDTH, configured_width_);
    h = Field(format_owner.get(), OH_MD_KEY_VIDEO_PIC_HEIGHT, configured_height_);
    format_changed = false;
  }
  if (!Size(w, h)) return false;
  DecodedFrame output;
  MiniRtcNativeVideoFrame descriptor{};
  std::unique_ptr<SurfaceOutput, decltype(&SurfaceOutput::Release)> token(nullptr, SurfaceOutput::Release);
  if (surface_) {
    token.reset(new SurfaceOutput{surface_, index});
    transferred = true;
    descriptor.struct_size = sizeof(descriptor);
    descriptor.type = MiniRtcNativeVideoFrameHarmonyCodec;
    descriptor.width = w; descriptor.height = h;
    descriptor.owner = token.get();
    descriptor.retain = SurfaceOutput::Retain; descriptor.release = SurfaceOutput::Release;
    descriptor.payload.harmony_codec.render = SurfaceOutput::Render;
    descriptor.payload.harmony_codec.decoder = surface_.get();
    output.SetNativeFrame(&descriptor);
    output.SetSize(size_t(w) * h * 3 / 2);
  } else {
    auto* format = format_owner.get();
    const int stride = Field(format, OH_MD_KEY_VIDEO_STRIDE, 0), slice = Field(format, OH_MD_KEY_VIDEO_SLICE_HEIGHT, 0);
    const int color = Field(format, OH_MD_KEY_PIXEL_FORMAT, -1);
    const int left = Field(format, OH_MD_KEY_VIDEO_CROP_LEFT, 0), top = Field(format, OH_MD_KEY_VIDEO_CROP_TOP, 0);
    const int capacity = OH_AVBuffer_GetCapacity(buffer); const uint8_t* base = OH_AVBuffer_GetAddr(buffer);
    if (stride < w || slice < h || stride > 16384 || slice > 16384 || (stride & 1) || (slice & 1) ||
        left < 0 || top < 0 || (left & 1) || (top & 1) || int64_t(left)+w > stride || int64_t(top)+h > slice ||
        !base || attr.offset < 0 || attr.size < 0 || int64_t(attr.offset)+attr.size > capacity ||
        int64_t(stride)*slice*3/2 > attr.size) return false;
    base += attr.offset;
    output = DecodedFrame(size_t(w)*h*3/2, w, h);
    auto* y = output.MutableBuffer(); auto* uv = y+size_t(w)*h;
    const auto* input_y = base + size_t(top)*stride + left;
    const auto* input_uv = base + size_t(stride)*slice + size_t(top/2)*stride + left;
    int result = -1;
    if (color == AV_PIXEL_FORMAT_NV12) result = libyuv::NV12Copy(input_y, stride, input_uv, stride, y, w, uv, w, w, h);
    else if (color == AV_PIXEL_FORMAT_NV21) result = libyuv::NV21ToNV12(input_y, stride, input_uv, stride, y, w, uv, w, w, h);
    else if (color == AV_PIXEL_FORMAT_YUVI420) {
      const auto* u = base + size_t(stride)*slice + size_t(top/2)*(stride/2) + left/2;
      const auto* v = u + size_t(stride/2)*(slice/2);
      result = libyuv::I420ToNV12(input_y, stride, u, stride/2, v, stride/2, y, w, uv, w, w, h);
    }
    if (result != 0) return false;
  }
  output.SetDecodedWidth(w); output.SetDecodedHeight(h); output.SetCapturedTimestamp(pending.captured);
  output.SetReceivedTimestamp(pending.received); output.SetDecodedTimestamp(clock_->CurrentTimeUs());
  width_ = w; height_ = h;
  if (++hardware_frames_ == 1) {
    OH_LOG_Print(LOG_APP, LOG_INFO, 0, kLogTag,
      "First decoded frame: mode=hardware mime=%{public}s name=%{public}s size=%{public}dx%{public}d",
      VideoCodecMime(type_), name_.c_str(), w, h);
  }
  if (!stop_ && pending.callback) pending.callback(&output);
  return true;
}
int HarmonyVideoDecoder::GetResolution(int* w, int* h) const {
  std::lock_guard lock(mutex_); if (!w || !h) return -1;
  if (software_) return software_->GetResolution(w,h);
  *w = width_; *h = height_; return *w && *h ? 0 : -1;
}
std::string HarmonyVideoDecoder::GetDecoderName() const {
  std::lock_guard lock(mutex_);
  if (software_) return software_->GetDecoderName();
  if (name_.empty()) return {};
  // The full vendor component name remains in the hardware decoder logs.
  if (type_ == VideoCodecType::H265) return "OHCodec (H.265)";
  return type_ == VideoCodecType::AV1 ? "OHCodec (AV1)" : "OHCodec (H.264)";
}
}
