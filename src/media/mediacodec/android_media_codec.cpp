#include "android_media_codec.h"

#include <android/log.h>
#include <android/native_window.h>
#include <dav1d/dav1d.h>
#include <dlfcn.h>
#include <libyuv.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <utility>

#include "android_codec_support.h"

namespace minirtc {
namespace {
constexpr int64_t kOutputTimeoutUs = 2'000'000;
using Format = std::unique_ptr<AMediaFormat, decltype(&AMediaFormat_delete)>;
Format NewFormat() { return {AMediaFormat_new(), AMediaFormat_delete}; }
int Field(AMediaFormat* f, const char* key, int fallback) {
  int32_t value = fallback;
  AMediaFormat_getInt32(f, key, &value);
  return value;
}
// MediaCodec normally emits Annex B. Normalize four-byte length prefixes too;
// never forward avcC/invalid lengths as an RTP H.264 access unit.
std::vector<uint8_t> AnnexB(const uint8_t* p, size_t n) {
  if (!p || n < 4) return {};
  if (p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p[2] == 0 && p[3] == 1)))
    return {p, p + n};
  std::vector<uint8_t> result;
  for (size_t offset = 0; offset < n;) {
    if (n - offset < 4) return {};
    size_t size = (uint32_t(p[offset]) << 24) |
                  (uint32_t(p[offset + 1]) << 16) |
                  (uint32_t(p[offset + 2]) << 8) | p[offset + 3];
    offset += 4;
    if (!size || size > n - offset) return {};
    result.insert(result.end(), {0, 0, 0, 1});
    result.insert(result.end(), p + offset, p + offset + size);
    offset += size;
  }
  return result;
}
std::vector<uint8_t> Av1Config(const uint8_t* p, size_t n) {
  if (!p || !n) return {};
  // Android CSD may be AV1CodecConfigurationRecord, whose four-byte av1C
  // header is not part of the low-overhead OBU stream used by RTP.
  if (p[0] == 0x81) {
    if (n < 4) return {};
    p += 4;
    n -= 4;
  }
  Dav1dSequenceHeader header{};
  if (dav1d_parse_sequence_header(&header, p, n) != 0) return {};
  return {p, p + n};
}
struct Pending {
  int64_t captured = 0, received = 0, submitted = 0;
  std::function<int(const EncodedFrame&)> encoded;
  std::function<void(const DecodedFrame*)> decoded;
};
}  // namespace

struct AndroidCodecState {
  std::mutex mutex;
  AMediaCodec* codec = nullptr;
  bool started = false, failed = false;
  // A keyframe already in flight cannot satisfy a later sync request.
  int64_t keyframe_after_pts = 0;
  bool encoder = false, surface_output = false;
  bool surface_rejected = false;
  VideoCodecType type = VideoCodecType::H264;
  std::string name;
  std::unique_ptr<AndroidSurface> placeholder;
  ANativeWindow* output_window = nullptr;
  int width = 0, height = 0, stride = 0, slice_height = 0, color = 0;
  int crop_left = 0, crop_top = 0, crop_right = 0, crop_bottom = 0;
  std::vector<uint8_t> csd;
  std::map<int64_t, Pending> pending;
  bool MayReorderPictures() const {
    return !encoder && type == VideoCodecType::H265;
  }
  void Stop() {
    AMediaCodec* old_codec;
    bool was_started;
    ANativeWindow* old_window;
    std::unique_ptr<AndroidSurface> old_placeholder;
    decltype(pending) abandoned;
    {
      std::lock_guard<std::mutex> lock(mutex);
      old_codec = std::exchange(codec, nullptr);
      was_started = std::exchange(started, false);
      old_window = std::exchange(output_window, nullptr);
      old_placeholder = std::move(placeholder);
      abandoned.swap(pending);
    }
    // Retained tokens now fail immediately, even if the driver blocks here.
    if (old_codec) {
      if (was_started) AMediaCodec_stop(old_codec);
      AMediaCodec_delete(old_codec);
    }
    if (old_window) ANativeWindow_release(old_window);
    old_placeholder.reset();
  }
  ~AndroidCodecState() { Stop(); }
};

namespace {
struct SurfaceBuffer {
  std::atomic<int> refs{1};
  std::shared_ptr<AndroidCodecState> state;
  size_t index;
  bool consumed = false;  // Protected by state->mutex.
  MiniRtcNativeVideoFrame descriptor{};
  SurfaceBuffer(std::shared_ptr<AndroidCodecState> s, size_t i, int w, int h)
      : state(std::move(s)), index(i) {
    descriptor.struct_size = sizeof(descriptor);
    descriptor.type = MiniRtcNativeVideoFrameAndroidMediaCodec;
    descriptor.width = w;
    descriptor.height = h;
    descriptor.owner = this;
    descriptor.retain = [](void* p) { ++static_cast<SurfaceBuffer*>(p)->refs; };
    descriptor.release = [](void* p) {
      auto* b = static_cast<SurfaceBuffer*>(p);
      if (--b->refs == 0) delete b;
    };
    descriptor.payload.android_media_codec.render = [](void* p, void* window) {
      return static_cast<SurfaceBuffer*>(p)->Render(
          static_cast<ANativeWindow*>(window));
    };
  }
  ~SurfaceBuffer() {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!consumed && state->codec && state->started &&
        AMediaCodec_releaseOutputBuffer(state->codec, index, false) !=
            AMEDIA_OK)
      state->failed = true;
  }
  int Render(ANativeWindow* window) {
    std::unique_ptr<ANativeWindow, decltype(&ANativeWindow_release)> previous(
        nullptr, ANativeWindow_release);
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->codec || !state->started || state->failed) return -1;
    if (window != state->output_window) {
      auto* target = window;
      if (!target && state->placeholder) target = state->placeholder->window;
      if (!target ||
          AMediaCodec_setOutputSurface(state->codec, target) != AMEDIA_OK) {
        state->surface_rejected = window != nullptr;
        state->failed = true;
        return -1;
      }
      if (window) ANativeWindow_acquire(window);
      previous.reset(std::exchange(state->output_window, window));
    }
    if (!window) return 0;  // Detach is also allowed after consuming the token.
    if (consumed) return -1;
    consumed = true;
    if (AMediaCodec_releaseOutputBuffer(state->codec, index, true) !=
        AMEDIA_OK) {
      state->surface_rejected = true;
      state->failed = true;
      return -1;
    }
    return 0;
  }
};

void ReadOutputFormat(AndroidCodecState& s) {
  Format f(AMediaCodec_getOutputFormat(s.codec), AMediaFormat_delete);
  if (!f) {
    s.failed = true;
    return;
  }
  if (s.encoder) {
    if (s.type == VideoCodecType::H264) {
      std::vector<uint8_t> csd;
      for (const char* key : {"csd-0", "csd-1"}) {
        void* data = nullptr;
        size_t size = 0;
        if (AMediaFormat_getBuffer(f.get(), key, &data, &size)) {
          auto bytes = AnnexB(static_cast<uint8_t*>(data), size);
          csd.insert(csd.end(), bytes.begin(), bytes.end());
        }
      }
      if (!csd.empty()) s.csd = std::move(csd);
    } else {
      void* data = nullptr;
      size_t size = 0;
      if (AMediaFormat_getBuffer(f.get(), "csd-0", &data, &size))
        s.csd = Av1Config(static_cast<uint8_t*>(data), size);
    }
    return;
  }
  s.width = Field(f.get(), "width", s.width);
  s.height = Field(f.get(), "height", s.height);
  s.stride = Field(f.get(), "stride", s.width);
  s.slice_height = Field(f.get(), "slice-height", s.height);
  if (s.slice_height == 0) s.slice_height = s.height;
  s.color = Field(f.get(), "color-format", s.color);
  s.crop_left = Field(f.get(), "crop-left", 0);
  s.crop_top = Field(f.get(), "crop-top", 0);
  s.crop_right = Field(f.get(), "crop-right", s.crop_right);
  s.crop_bottom = Field(f.get(), "crop-bottom", s.crop_bottom);
  // API 26/27 have no NDK rectangle accessor. Keep the parsed SPS dimensions
  // there; resolve the API 28 accessor without raising the library's min API.
  using GetRect = bool (*)(AMediaFormat*, const char*, int32_t*, int32_t*,
                           int32_t*, int32_t*);
  static const auto get_rect =
      reinterpret_cast<GetRect>(dlsym(RTLD_DEFAULT, "AMediaFormat_getRect"));
  if (get_rect)
    get_rect(f.get(), "crop", &s.crop_left, &s.crop_top, &s.crop_right,
             &s.crop_bottom);
  LOG_INFO("MediaCodec [{}] output: {}", s.name,
           AMediaFormat_toString(f.get()));
}

// Own each dequeued index until it is discarded or handed to a Surface token.
// This guard runs under the state mutex even if frame construction throws.
struct OutputBuffer {
  AndroidCodecState& state;
  size_t index;
  bool owned = true;
  void Discard() {
    if (AMediaCodec_releaseOutputBuffer(state.codec, index, false) != AMEDIA_OK)
      state.failed = true;
    owned = false;
  }
  ~OutputBuffer() {
    if (owned) Discard();
  }
};

// Returns a callback to run without any codec locks. A retained Surface token
// pins the codec state, but Stop() invalidates it before reusing the Surface.
std::function<void()> DrainOne(const std::shared_ptr<AndroidCodecState>& state,
                               const std::shared_ptr<SystemClock>& clock) {
  Pending metadata;
  std::unique_lock<std::mutex> lock(state->mutex);
  auto& s = *state;
  if (!s.codec || !s.started || s.failed) return {};
  AMediaCodecBufferInfo info{};
  const ssize_t index = AMediaCodec_dequeueOutputBuffer(s.codec, &info, 0);
  if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
    ReadOutputFormat(s);
    return [] {};
  }
  if (index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) return [] {};
  if (index < 0) {
    if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER) s.failed = true;
    // An HEVC decoder may need more input before releasing the oldest PTS.
    // The transport still resets a full, stalled decoder at a fresh keyframe.
    if (!s.pending.empty() &&
        (s.pending.size() > 120 ||
         (!s.MayReorderPictures() &&
          clock->CurrentTimeUs() - s.pending.begin()->second.submitted >
              kOutputTimeoutUs)))
      s.failed = true;
    return {};
  }
  OutputBuffer output{s, static_cast<size_t>(index)};
  size_t capacity = 0;
  uint8_t* buffer =
      s.surface_output ? nullptr
                       : AMediaCodec_getOutputBuffer(s.codec, index, &capacity);
  if (!s.surface_output &&
      (!buffer || info.offset < 0 || info.size < 0 ||
       size_t(info.offset) > capacity ||
       size_t(info.size) > capacity - size_t(info.offset))) {
    s.failed = true;
    return {};
  }
  if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
    if (s.encoder && info.size) {
      auto* p = buffer + info.offset;
      s.csd = s.type == VideoCodecType::H264 ? AnnexB(p, info.size)
                                             : Av1Config(p, info.size);
    }
    return [] {};
  }
  auto found = s.pending.find(info.presentationTimeUs);
  if (found == s.pending.end()) return [] {};
  metadata = std::move(found->second);
  s.pending.erase(found);
  if (s.encoder) {
    auto* p = buffer + info.offset;
    auto bytes = s.type == VideoCodecType::H264
                     ? AnnexB(p, info.size)
                     : std::vector<uint8_t>(p, p + info.size);
    const bool key = (info.flags & 1 /* BUFFER_FLAG_KEY_FRAME, API 21 */) != 0;
    if (key && !s.csd.empty())
      bytes.insert(bytes.begin(), s.csd.begin(), s.csd.end());
    output.Discard();
    if (bytes.empty()) {
      s.failed = true;
      return {};
    }
    if (key && s.type == VideoCodecType::H264) {
      H264BitstreamParser parser;
      parser.ParseBitstream(bytes.data(), bytes.size());
      int width = 0, height = 0;
      if (!parser.GetResolution(&width, &height) || width != s.width ||
          height != s.height) {
        s.failed = true;
        return {};
      }
    }
    if (key && s.type == VideoCodecType::AV1) {
      Dav1dSequenceHeader header{};
      if (dav1d_parse_sequence_header(&header, bytes.data(), bytes.size()) !=
          0) {
        s.failed = true;
        return {};
      }
    }
    if (key && info.presentationTimeUs > s.keyframe_after_pts) s.keyframe_after_pts = -1;
    EncodedFrame frame(bytes.data(), bytes.size(), s.width, s.height);
    frame.SetCapturedTimestamp(metadata.captured);
    frame.SetEncodedTimestamp(clock->CurrentTimeUs());
    frame.SetEncodedWidth(s.width);
    frame.SetEncodedHeight(s.height);
    frame.SetFrameType(key ? kVideoFrameKey : kVideoFrameDelta);
    lock.unlock();
    return [metadata = std::move(metadata), frame = std::move(frame)] {
      if (metadata.encoded) metadata.encoded(frame);
    };
  }
  const int w = s.crop_right - s.crop_left + 1,
            h = s.crop_bottom - s.crop_top + 1;
  if (!AndroidMediaCodec::IsValidSize(w, h) || s.crop_left < 0 ||
      s.crop_top < 0 || (s.crop_left & 1) || (s.crop_top & 1) ||
      s.crop_right >= s.width || s.crop_bottom >= s.height) {
    s.failed = true;
    return {};
  }
  DecodedFrame frame;
  frame.SetWidth(w);
  frame.SetHeight(h);
  frame.SetDecodedWidth(w);
  frame.SetDecodedHeight(h);
  frame.SetCapturedTimestamp(metadata.captured);
  frame.SetReceivedTimestamp(metadata.received);
  frame.SetDecodedTimestamp(clock->CurrentTimeUs());
  frame.SetSize(size_t(w) * h * 3 / 2);
  if (s.surface_output) {
    auto* token = new SurfaceBuffer(state, index, w, h);
    output.owned = false;
    // Both the shared_ptr control block and the callback can allocate.
    // Their failure paths destroy the token and reacquire the state mutex.
    lock.unlock();
    std::shared_ptr<SurfaceBuffer> owner(
        token, [](SurfaceBuffer* b) { b->descriptor.release(b); });
    return [metadata = std::move(metadata), frame,
            owner = std::move(owner)]() mutable {
      frame.SetNativeFrame(&owner->descriptor);
      if (metadata.decoded) metadata.decoded(&frame);
    };
  }
  if ((s.color != 19 && s.color != 21) || s.stride < s.width ||
      s.stride > 16384 || s.slice_height < s.height || s.slice_height > 16384 ||
      (s.stride & 1) || (s.slice_height & 1) ||
      size_t(s.stride) * s.slice_height * 3 / 2 > size_t(info.size)) {
    s.failed = true;
    return {};
  }
  std::vector<uint8_t> nv12(frame.Size());
  auto* base = buffer + info.offset;
  auto* y = base + size_t(s.crop_top) * s.stride + s.crop_left;
  auto* chroma = base + size_t(s.stride) * s.slice_height;
  int status = 0;
  if (s.color == 21) {
    status = libyuv::NV12Copy(
        y, s.stride, chroma + size_t(s.crop_top / 2) * s.stride + s.crop_left,
        s.stride, nv12.data(), w, nv12.data() + size_t(w) * h, w, w, h);
  } else {
    auto* u =
        chroma + size_t(s.crop_top / 2) * (s.stride / 2) + s.crop_left / 2;
    auto* v = u + size_t(s.stride / 2) * (s.slice_height / 2);
    status = libyuv::I420ToNV12(y, s.stride, u, s.stride / 2, v, s.stride / 2,
                                nv12.data(), w, nv12.data() + size_t(w) * h, w,
                                w, h);
  }
  output.Discard();
  if (status) {
    s.failed = true;
    return {};
  }
  lock.unlock();
  frame.UpdateBuffer(nv12.data(), nv12.size());
  return [metadata = std::move(metadata), frame = std::move(frame)] {
    if (metadata.decoded) metadata.decoded(&frame);
  };
}
}  // namespace

AndroidMediaCodec::AndroidMediaCodec(std::shared_ptr<SystemClock> clock,
                                     VideoCodecType type, Mode mode,
                                     bool native_output)
    : clock_(std::move(clock)),
      type_(type),
      encoder_(mode == Mode::Encoder),
      native_output_(native_output) {}
AndroidMediaCodec::~AndroidMediaCodec() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  wake_.notify_all();
  if (drain_thread_.joinable()) drain_thread_.join();
  Stop();
}

std::unique_lock<std::mutex> AndroidMediaCodec::LockInput() {
  std::unique_lock<std::mutex> lock(mutex_);
  wake_.wait(lock, [&] { return !changing_codec_; });
  return lock;
}

void AndroidMediaCodec::ReplaceCodec(std::unique_lock<std::mutex>& lock,
                                     bool start) {
  // Serialize input changes, but let the drain thread and retained frames
  // observe shutdown without waiting on a vendor codec or Java Surface.
  changing_codec_ = true;
  auto old = std::move(state_);
  lock.unlock();
  std::shared_ptr<AndroidCodecState> next;
  try {
    if (old) {
      old->Stop();
      // Stop invalidates retained tokens before the rejection flag is read.
      if (type_ == VideoCodecType::H265 && old->surface_rejected) {
        prefer_buffer_output_ = true;
        LOG_WARN("MediaCodec [{}] rejected display Surface, trying HEVC buffer output",
                 old->name);
      }
      old.reset();
    }
    if (start) next = CreateCodec(width_, height_);
  } catch (...) {
    __android_log_write(ANDROID_LOG_ERROR, "MiniRTC", "MediaCodec setup failed");
  }
  lock.lock();
  if (stopping_ && next) {
    // The drain thread exited during setup. Retire the unpublished codec
    // under the same lock-free teardown rules as a failed candidate.
    lock.unlock();
    next.reset();
    lock.lock();
  }
  state_ = std::move(next);
  changing_codec_ = false;
  wake_.notify_all();
}

void AndroidMediaCodec::Stop() {
  auto lock = LockInput();
  if (state_) ReplaceCodec(lock, false);
}
bool AndroidMediaCodec::IsValidSize(int w, int h) {
  return w > 0 && h > 0 && w <= 8192 && h <= 8192 && !(w & 1) && !(h & 1) &&
         int64_t(w) * h <= 33554432;
}
int AndroidMediaCodec::InitDecoder() {
  auto lock = LockInput();
  if (stopping_ || encoder_ || drain_thread_.joinable()) return -1;
  if (FindAndroidCodecs(type_, false).empty()) return -1;
  drain_thread_ = std::thread(&AndroidMediaCodec::DrainLoop, this);
  return 0;
}
int AndroidMediaCodec::InitEncoder(const MediaCodecConfig& config) {
  auto lock = LockInput();
  if (stopping_ || !encoder_) return -1;
  config_ = config;
  config_.init_bitrate =
      ClampEncoderTargetBitrate(config.init_bitrate, config.max_bitrate);
  if ((!state_ || width_ != config.init_width || height_ != config.init_height) &&
      !Configure(lock, config.init_width, config.init_height)) return -1;
  if (!drain_thread_.joinable())
    drain_thread_ = std::thread(&AndroidMediaCodec::DrainLoop, this);
  return 0;
}
bool AndroidMediaCodec::Configure(std::unique_lock<std::mutex>& lock, int w,
                                  int h) {
  width_ = w;
  height_ = h;
  ReplaceCodec(lock, true);
  return state_ != nullptr;
}

std::shared_ptr<AndroidCodecState> AndroidMediaCodec::CreateCodec(int w, int h) {
  if (!IsValidSize(w, h)) return {};
  const auto codecs = FindAndroidCodecs(type_, encoder_, w, h);
  auto try_output = [&](bool surface) -> std::shared_ptr<AndroidCodecState> {
    for (const auto& info : codecs) {
      if (!encoder_ && !surface && !info.color) continue;
      if (encoder_ && config_.UseDesktopRealtimeRateControl()) {
        if (config_.UseDesktopQualityPriority() && type_ == VideoCodecType::H264) {
          if (auto s = ConfigureCandidate(info, w, h, true, false, true)) return s;
        }
        if (auto s = ConfigureCandidate(info, w, h, true, false)) return s;
      }
      // A vendor codec can reject CBR for a particular profile or size.
      if (auto s = ConfigureCandidate(info, w, h, false, surface)) return s;
    }
    return {};
  };
  const bool native = !encoder_ && native_output_;
  const bool surface_first = native && !prefer_buffer_output_;
  if (auto s = try_output(surface_first)) return s;
  // HEVC has no software decoder. The same hardware component may still
  // expose usable I420/NV12 buffers when its Surface path is unavailable.
  if (native && type_ == VideoCodecType::H265) return try_output(!surface_first);
  return {};
}

std::shared_ptr<AndroidCodecState> AndroidMediaCodec::ConfigureCandidate(
    const AndroidCodecInfo& info, int w, int h, bool request_cbr,
    bool surface_output, bool limit_delta_qp) {
  auto s = std::make_shared<AndroidCodecState>();
  s->encoder = encoder_;
  s->surface_output = surface_output;
  s->type = type_;
  s->name = info.name;
  s->width = w;
  s->height = h;
  s->stride = w;
  s->slice_height = h;
  s->crop_right = w - 1;
  s->crop_bottom = h - 1;
  s->color = info.color;
  s->codec = AMediaCodec_createCodecByName(info.name.c_str());
  if (!s->codec) return {};
  auto f = NewFormat();
  if (!f) return {};
  AMediaFormat_setString(f.get(), "mime", VideoCodecMime(type_));
  AMediaFormat_setInt32(f.get(), "width", w);
  AMediaFormat_setInt32(f.get(), "height", h);
  AMediaFormat_setInt32(f.get(), "priority", 0);  // Real-time.
  if (encoder_) {
    AMediaFormat_setInt32(f.get(), "color-format", info.color);
    AMediaFormat_setInt32(f.get(), "bitrate", config_.init_bitrate);
    if (request_cbr) {
      // MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR (API 21).
      AMediaFormat_setInt32(f.get(), "bitrate-mode", 2);
    }
    AMediaFormat_setInt32(f.get(), "frame-rate",
                          std::max(1, config_.max_frame_rate));
    AMediaFormat_setInt32(
        f.get(), "i-frame-interval",
        std::max(1, config_.key_frame_interval /
                        std::max(1, config_.max_frame_rate)));
    AMediaFormat_setInt32(f.get(), "max-bframes", 0);
    if (type_ == VideoCodecType::H264) {
      // KEY_VIDEO_QP_P_MAX (API 31). Older components can ignore it or
      // reject the format, in which case retry the original CBR request.
      if (limit_delta_qp) AMediaFormat_setInt32(f.get(), "video-qp-p-max", kDesktopMaxQp);
      AMediaFormat_setInt32(f.get(), "profile", 1);  // Baseline, no B frames.
      AMediaFormat_setInt32(f.get(), "level", info.avc_level);
    }
    AMediaFormat_setInt32(f.get(), "stride", w);
    AMediaFormat_setInt32(f.get(), "slice-height", h);
  } else {
    if (type_ == VideoCodecType::H265) {
      const auto csd = hevc_config_.CodecData();
      AMediaFormat_setBuffer(f.get(), "csd-0", csd.data(), csd.size());
    }
    AMediaFormat_setInt32(f.get(), "max-input-size", 8 * 1024 * 1024);
    if (info.low_latency) AMediaFormat_setInt32(f.get(), "low-latency", 1);
    if (s->surface_output) {
      s->placeholder = std::make_unique<AndroidSurface>();
      if (!s->placeholder->window) return {};
    } else
      AMediaFormat_setInt32(f.get(), "color-format", info.color);
  }
  auto* window = s->placeholder ? s->placeholder->window : nullptr;
  if (AMediaCodec_configure(
          s->codec, f.get(), window, nullptr,
          encoder_ ? AMEDIACODEC_CONFIGURE_FLAG_ENCODE : 0) != AMEDIA_OK ||
      AMediaCodec_start(s->codec) != AMEDIA_OK)
    return {};
  s->started = true;
  if (encoder_) {
    using GetInputFormat = AMediaFormat* (*)(AMediaCodec*);
    static const auto get_input_format = reinterpret_cast<GetInputFormat>(
        dlsym(RTLD_DEFAULT, "AMediaCodec_getInputFormat"));
    if (get_input_format) {
      Format input(get_input_format(s->codec), AMediaFormat_delete);
      if (input) {
        s->stride = Field(input.get(), "stride", w);
        s->slice_height = Field(input.get(), "slice-height", h);
        if (!s->slice_height) s->slice_height = h;
        s->color = Field(input.get(), "color-format", info.color);
      }
    }
    if ((s->color != 19 && s->color != 21) || s->stride < w ||
        s->slice_height < h || s->stride > 16384 || s->slice_height > 16384 ||
        (s->stride & 1) || (s->slice_height & 1))
      return {};
  }
  LOG_INFO(
      "Using MediaCodec [{}] {}x{}{}", info.name, w, h,
      surface_output ? " Surface output" : " ByteBuffer output");
  return s;
}

void AndroidMediaCodec::DrainLoop() try {
  for (;;) {
    std::shared_ptr<AndroidCodecState> state;
    uint64_t sequence;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (stopping_) return;
      state = state_;
      sequence = input_sequence_;
    }
    bool output = false;
    if (state) {
      for (int i = 0; i < 32; ++i) {
        try {
          auto callback = DrainOne(state, clock_);
          if (!callback) break;
          output = true;
          callback();
        } catch (...) {
          // A callback can overlap a reconfiguration. Fail only its own codec.
          decltype(state->pending) abandoned;
          {
            std::lock_guard<std::mutex> codec_lock(state->mutex);
            state->failed = true;
            abandoned.swap(state->pending);
          }
          __android_log_write(ANDROID_LOG_ERROR, "MiniRTC",
                              "MediaCodec output or callback failed");
          break;
        }
      }
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_) return;
    // Input arrival wakes this immediately. Drain even without another input
    // so the last frame is delivered when a remote desktop becomes idle.
    bool pending = false;
    if (state_) {
      std::lock_guard<std::mutex> codec_lock(state_->mutex);
      pending = !state_->failed && !state_->pending.empty();
      // Stop polling an idle reorder queue without losing its references.
      // The next successful input wakes this thread immediately.
      if (pending && state_->MayReorderPictures() &&
          clock_->CurrentTimeUs() - state_->pending.rbegin()->second.submitted >
              kOutputTimeoutUs)
        pending = false;
    }
    auto changed = [&] { return stopping_ || sequence != input_sequence_; };
    if (pending)
      wake_.wait_for(lock, std::chrono::milliseconds(output ? 1 : 3), changed);
    else
      wake_.wait(lock, changed);
  }
} catch (...) {
  // Never accept more input if the worker itself can no longer run.
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  __android_log_write(ANDROID_LOG_ERROR, "MiniRTC", "MediaCodec drain stopped");
}

AndroidMediaCodec::Result AndroidMediaCodec::Encode(
    const RawFrame& frame, std::function<int(const EncodedFrame&)> callback) {
  auto lock = LockInput();
  if (stopping_) return Result::CodecError;
  if (!encoder_ || !IsValidSize(frame.Width(), frame.Height()))
    return Result::InvalidInput;
  // A detail repeat must not reconfigure the codec or wait behind
  // normal captures for an input buffer.
  if (frame.IsDetailRepeat() &&
      (!state_ || width_ != int(frame.Width()) || height_ != int(frame.Height())))
    return Result::Ok;
  if ((!state_ || width_ != int(frame.Width()) ||
       height_ != int(frame.Height())) &&
      !Configure(lock, frame.Width(), frame.Height())) {
    return Result::ConfigureFailed;
  }
  bool success = false;
  {
    std::unique_lock<std::mutex> codec_lock(state_->mutex, std::defer_lock);
    if (frame.IsDetailRepeat()) {
      if (!codec_lock.try_lock() || state_->failed || state_->keyframe_after_pts >= 0 ||
          !state_->pending.empty()) return Result::Ok;
    } else {
      codec_lock.lock();
    }
    auto& s = *state_;
    const size_t size = size_t(width_) * height_ * 3 / 2;
    if (!frame.Buffer() || frame.Size() < size) return Result::InvalidInput;
    if (!s.failed) {
      const ssize_t index =
          AMediaCodec_dequeueInputBuffer(s.codec, frame.IsDetailRepeat() ? 0 : 10000);
      if (frame.IsDetailRepeat() && index == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
        return Result::Ok;
      if (index >= 0) {
        size_t capacity = 0;
        auto* input = AMediaCodec_getInputBuffer(s.codec, index, &capacity);
        const size_t padded = size_t(s.stride) * s.slice_height * 3 / 2;
        if (input && capacity >= padded) {
          const size_t luma = size_t(s.stride) * s.slice_height;
          std::memset(input, 16, luma);
          std::memset(input + luma, 128, padded - luma);
          if (s.color == 21)
            libyuv::NV12Copy(frame.Buffer(), width_,
                             frame.Buffer() + size_t(width_) * height_, width_,
                             input, s.stride, input + luma, s.stride, width_,
                             height_);
          else
            libyuv::NV12ToI420(frame.Buffer(), width_,
                               frame.Buffer() + size_t(width_) * height_,
                               width_, input, s.stride, input + luma,
                               s.stride / 2, input + luma * 5 / 4, s.stride / 2,
                               width_, height_);
          const int64_t pts = next_pts_ =
              std::max(next_pts_ + 1, clock_->CurrentTimeUs());
          success = AMediaCodec_queueInputBuffer(s.codec, index, 0, padded, pts,
                                                 0) == AMEDIA_OK;
          if (success)
            s.pending.emplace(pts, Pending{frame.CapturedTimestamp(),
                                           0,
                                           clock_->CurrentTimeUs(),
                                           callback,
                                           {}});
        }
      }
    }
    // A failed queue operation can leave an acquired buffer unusable.
    // Let the next live capture handle fallback, never retry the repeat.
    if (!success && frame.IsDetailRepeat()) s.failed = true;
  }
  if (success) {
    ++input_sequence_;
    wake_.notify_one();
    return Result::Ok;
  }
  return Result::CodecError;
}
AndroidMediaCodec::Result AndroidMediaCodec::Decode(
    const ReceivedFrame& frame,
    std::function<void(const DecodedFrame*)> callback) {
  auto lock = LockInput();
  if (stopping_) return Result::CodecError;
  if (encoder_ || !frame.Buffer() || !frame.Size() ||
      frame.Size() > 8 * 1024 * 1024)
    return Result::InvalidInput;
  int w = width_, h = height_;
  bool reconfigure = false;
  size_t picture_offset = 0;
  if (type_ == VideoCodecType::H264) {
    parser_.ParseBitstream(frame.Buffer(), frame.Size());
    parser_.GetResolution(&w, &h);
  } else if (type_ == VideoCodecType::H265) {
    const auto action = hevc_config_.ReadAccessUnit(frame.Buffer(), frame.Size(), state_ != nullptr);
    if (action == H265DecoderConfig::Action::NoPicture) return Result::Ok;
    if (action == H265DecoderConfig::Action::RequestKeyFrame) return Result::NeedKeyFrame;
    reconfigure = action == H265DecoderConfig::Action::Configure;
    // A Surface error can arrive asynchronously just before the recovery IDR.
    // Reuse that IDR instead of dropping it to request yet another one.
    if (state_ && hevc_config_.random_access) {
      std::lock_guard<std::mutex> codec_lock(state_->mutex);
      reconfigure = reconfigure || state_->failed;
    }
    // MediaCodec receives VPS/SPS/PPS through csd-0 at configure time.
    picture_offset = hevc_config_.picture_offset;
    w = hevc_config_.width;
    h = hevc_config_.height;
  } else {
    Dav1dSequenceHeader header{};
    if (dav1d_parse_sequence_header(&header, frame.Buffer(), frame.Size()) ==
        0) {
      w = header.max_width;
      h = header.max_height;
    }
  }
  if (!IsValidSize(w, h)) return Result::NeedKeyFrame;
  if ((reconfigure || !state_ || width_ != w || height_ != h) &&
      !Configure(lock, w, h)) {
    return Result::ConfigureFailed;
  }
  bool success = false;
  {
    std::lock_guard<std::mutex> codec_lock(state_->mutex);
    auto& s = *state_;
    if (!s.failed) {
      const ssize_t index = AMediaCodec_dequeueInputBuffer(s.codec, 10000);
      if (index >= 0) {
        size_t capacity = 0;
        auto* input = AMediaCodec_getInputBuffer(s.codec, index, &capacity);
        const size_t picture_size = frame.Size() - picture_offset;
        if (input && capacity >= picture_size) {
          std::memcpy(input, frame.Buffer() + picture_offset, picture_size);
          const int64_t pts = next_pts_ =
              std::max(next_pts_ + 1, clock_->CurrentTimeUs());
          success = AMediaCodec_queueInputBuffer(
                        s.codec, index, 0, picture_size, pts, 0) == AMEDIA_OK;
          if (success)
            s.pending.emplace(pts, Pending{frame.CapturedTimestamp(),
                                           frame.ReceivedTimestamp(),
                                           clock_->CurrentTimeUs(),
                                           {},
                                           callback});
        }
      }
    }
  }
  if (success) {
    ++input_sequence_;
    wake_.notify_one();
    return Result::Ok;
  }
  return Result::CodecError;
}
int AndroidMediaCodec::ForceIdr() {
  auto lock = LockInput();
  if (stopping_ || !encoder_ || !state_) return -1;
  std::lock_guard<std::mutex> codec_lock(state_->mutex);
  auto f = NewFormat();
  AMediaFormat_setInt32(f.get(), "request-sync", 0);
  if (AMediaCodec_setParameters(state_->codec, f.get()) != AMEDIA_OK) return -1;
  state_->keyframe_after_pts = next_pts_;
  return 0;
}
int AndroidMediaCodec::SetTargetBitrate(int bitrate) {
  auto lock = LockInput();
  config_.init_bitrate =
      ClampEncoderTargetBitrate(bitrate, config_.max_bitrate);
  if (stopping_ || !encoder_ || !state_) return -1;
  std::lock_guard<std::mutex> codec_lock(state_->mutex);
  auto f = NewFormat();
  AMediaFormat_setInt32(f.get(), "video-bitrate", config_.init_bitrate);
  return AMediaCodec_setParameters(state_->codec, f.get()) == AMEDIA_OK ? 0
                                                                        : -1;
}
int AndroidMediaCodec::GetResolution(int* w, int* h) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!w || !h) return -1;
  *w = width_;
  *h = height_;
  return 0;
}
std::string AndroidMediaCodec::GetName() const {
  std::lock_guard<std::mutex> lock(mutex_);
  // Vendor component names remain in the configuration/output logs.
  if (type_ == VideoCodecType::H265) return "MediaCodec (H.265)";
  return type_ == VideoCodecType::AV1 ? "MediaCodec (AV1)"
                                    : "MediaCodec (H.264)";
}
}  // namespace minirtc
