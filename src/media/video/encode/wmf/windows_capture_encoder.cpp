/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-28
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "video_encoder_factory.h"

#include <chrono>
#include <future>
#include <thread>
#include <type_traits>

#include "d3d11_capture_feedback.h"
#include "wmf_video_encoder.h"

namespace minirtc {
namespace {
using Microsoft::WRL::ComPtr;

// Tasks own every input. Destroying a session must not join an outstanding
// driver call, including a probe which never completed initialization.
template <typename F>
auto StartCodecTask(F work) {
  std::packaged_task<std::invoke_result_t<F>()> task(std::move(work));
  auto result = task.get_future();
  std::thread(std::move(task)).detach();
  return result;
}

// Negotiation precedes capture. Bind to the actual texture's device on the
// encode queue, including after a display switch. Statistics can read the
// published encoder concurrently without extending a transport lock.
class WindowsCaptureEncoder final : public MediaCodec {
 public:
  WindowsCaptureEncoder(std::shared_ptr<SystemClock> clock, VideoCodecType codec)
      : clock_(std::move(clock)), codec_(codec) {}
  ~WindowsCaptureEncoder() override {
    ReleaseFeedback();
    // Flush/Shutdown can hang even after a successful last picture. The
    // reaper and any unfinished probe own no references to this selector.
    if (dynamic_cast<WmfVideoEncoder*>(active_.get()) || probe_.valid()) {
      auto closed = StartCodecTask(
          [active = std::move(active_), probe = std::move(probe_)]() mutable {
            active.reset();
            probe = {};
          });
      if (closed.wait_for(std::chrono::milliseconds(200)) != std::future_status::ready)
        LOG_WARN("WMF encoder cleanup still in progress at disconnect");
    }
  }

  int Init(const MediaCodecConfig& config) override {
    auto initial = OpenDefault(config);
    if (!initial) return -1;
    ReleaseFeedback();
    observed_device_.Reset();
    observed_vendor_ = 0;
    ++source_generation_;
    using_capture_adapter_ = false;
    using_amf_ = false;
    retry_default_after_ = {};
    retry_capture_after_ = {};
    capture_backoff_ = std::chrono::seconds(10);
    config_ = config;
    input_fps_ = config.max_frame_rate;
    Publish(std::move(initial));
    return 0;
  }

  std::pair<int, int> PrepareEncodeResolutionForFrame(
      const RawFrame& raw, int w, int h) override {
    SelectSource(raw, w, h);
    return PrepareEncodeResolution(w, h);
  }

  std::pair<int, int> PrepareEncodeResolution(int w, int h) override {
    if (!Active() && !RestoreDefault(w, h)) return {};
    for (;;) {
      auto active = Active();
      const auto size = active->PrepareEncodeResolution(w, h);
      if (size.first) {
        config_.init_width = size.first;
        config_.init_height = size.second;
        return size;
      }
      if (RetireIfStalled(std::move(active), w, h)) return {};
      if (!TryFallback(w, h)) return {};
    }
  }

  int Encode(const RawFrame& raw,
             std::function<int(const EncodedFrame&)> callback) override {
    // Reuse the encoder that accepted this capture. A repeat must not
    // select a new adapter, start a probe, or trigger backend fallback.
    if (raw.IsDetailRepeat()) {
      auto active = Active();
      return active && active->SupportsDetailRepeat()
                 ? EncodeWith(*active, raw, callback) : 0;
    }
    // A CPU-scaled copy of a texture is not a switch to CPU capture.
    if (raw.NativeFrame()) SelectSource(raw, raw.Width(), raw.Height());
    const int w = raw.Width(), h = raw.Height();
    if (!Active() && !RestoreDefault(w, h)) return -1;
    for (;;) {
      auto active = Active();
      const int result = EncodeWith(*active, raw, callback);
      if (!result) return 0;
      // A blocked transform may still own this input. Never resubmit it.
      if (RetireIfStalled(std::move(active), w, h) || !TryFallback(w, h)) return result;
      // A replacement may have tighter limits. Let the transport scale
      // its next frame instead of submitting an unsupported size.
      if (PrepareEncodeResolution(w, h) != std::make_pair(w, h)) return -1;
    }
  }

  int ForceIdr() override {
    auto active = Active();
    return active ? active->ForceIdr() : -1;
  }
  int SetTargetBitrate(int bitrate) override {
    auto active = Active();
    if (bitrate <= 0) return -1;
    // Keep the newest allocation for a replacement even if the current
    // transform is offline or rejects the change.
    config_.average_bitrate = config_.init_bitrate =
        ClampEncoderTargetBitrate(bitrate, config_.max_bitrate);
    if (!active) return -1;
    const int result = active->SetTargetBitrate(config_.init_bitrate);
    if (result) RetireIfStalled(std::move(active), config_.init_width, config_.init_height);
    return result;
  }
  int SetTargetFrameRate(int fps) override {
    if (fps > 0 && fps <= 240) {
      config_.max_frame_rate = fps;
      input_fps_ = fps;
    }
    auto active = Active();
    return active ? active->SetTargetFrameRate(fps) : -1;
  }
  std::function<void()> PrepareFrameRateLimitUpdate(int fps) override {
    if (!using_capture_adapter_ || using_amf_ || fps <= 0 || fps > 240 ||
        !IsDesktopH26x(config_) || observed_vendor_ != kIntelAdapterVendorId)
      return {};
    auto intel = std::static_pointer_cast<WmfVideoEncoder>(Active());
    return [this, intel, fps] {
      config_.max_frame_rate = fps;
      input_fps_ = std::min(input_fps_, fps);
      intel->UpdateCaptureFrameRateLimit(fps);
    };
  }
  int SetInputFrameRate(int fps) override {
    if (fps > 0 && fps <= 240) input_fps_ = fps;
    auto active = Active();
    return active ? active->SetInputFrameRate(fps) : -1;
  }
  bool SupportsInputFrameRateUpdates() const override {
    auto active = Active();
    return active && active->SupportsInputFrameRateUpdates();
  }
  bool SupportsDetailRepeat() const override {
    auto active = Active();
    return active && active->SupportsDetailRepeat();
  }
  bool SupportsNativeFrameInput(MiniRtcNativeVideoFrameType type) const override {
    auto active = Active();
    return active && active->SupportsNativeFrameInput(type);
  }
  VideoResolutionLimits GetEncoderResolutionLimits() const override {
    auto active = Active();
    return active ? active->GetEncoderResolutionLimits() : VideoResolutionLimits{};
  }
  int GetResolution(int* w, int* h) const override {
    auto active = Active();
    return active ? active->GetResolution(w, h) : -1;
  }
  std::string GetEncoderName() const override {
    auto active = Active();
    return active ? active->GetEncoderName() : "Windows hardware encoder";
  }
  bool HasPersistentHevcTimeout() const override {
    auto active = Active();
    return active && active->HasPersistentHevcTimeout();
  }
  bool GetLastEncodeStageTimingUs(int64_t* upload, int64_t* submit) const override {
    auto active = Active();
    return active && active->GetLastEncodeStageTimingUs(upload, submit);
  }

 private:
  std::shared_ptr<MediaCodec> Active() const { return std::atomic_load(&active_); }

  bool IsDesktopH26x(const MediaCodecConfig& config) const {
    return config.video_content_type == MiniRtcVideoContentTypeScreenContent &&
           (codec_ == VideoCodecType::H264 || codec_ == VideoCodecType::H265);
  }

  bool RetireIfStalled(std::shared_ptr<MediaCodec> active, int w, int h) {
    if (!active->WorkerStalled()) return false;
    active.reset();
    if (feedback_) feedback_->RequestCpuFrames();
    RestoreDefault(w, h, true);
    return true;
  }

  // Capture AMF, capture WMF, then the default adapter. A failed default
  // HEVC encoder (including WMF behind NVENC) gets one software replacement.
  bool TryFallback(int w, int h) {
    if (!using_capture_adapter_) {
      if (codec_ != VideoCodecType::H265 || using_software_hevc_) return false;
      return RestoreDefault(w, h, true);
    }
    if (using_amf_ && ActivateCaptureAdapter(observed_device_.Get(), w, h, false))
      return true;
    if (feedback_) feedback_->RequestCpuFrames();
    return RestoreDefault(w, h);
  }

  bool CleanupPending() {
    if (!retiring_.valid()) return false;
    if (retiring_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return true;
    retiring_ = {};
    return false;
  }

  template <typename Open>
  std::invoke_result_t<Open> OpenHardware(Open open) {
    // An AMF failure can follow an adapter switch on the very first frame.
    // Give the previous encoder a short opportunity to finish normal cleanup
    // before skipping the capture WMF fallback. Do not wait on every retry.
    if (CleanupPending() &&
        (!using_capture_adapter_ ||
         retiring_.wait_for(std::chrono::milliseconds(200)) != std::future_status::ready))
      return {};
    auto pending = StartCodecTask(std::move(open));
    if (pending.wait_for(std::chrono::milliseconds(1500)) == std::future_status::ready)
      return pending.get();
    // Do not accumulate opens on a hung adapter or destroy a late result
    // on the encode queue. Continue with the negotiated software codec.
    LOG_WARN("Windows {} encoder open stalled for 1500 ms", VideoCodecMime(codec_));
    retiring_ = StartCodecTask([late = std::move(pending)]() mutable { (void)late.get(); });
    return {};
  }

  std::shared_ptr<MediaCodec> OpenDefault(const MediaCodecConfig& config,
                                          bool software_only = false) {
    auto open = [clock = clock_, config, codec = codec_]() -> std::shared_ptr<MediaCodec> {
      return VideoEncoderFactory::CreateWindowsDefaultEncoder(clock, config, codec);
    };
    if (!IsDesktopH26x(config) && codec_ != VideoCodecType::H265) return open();
    using_software_hevc_ = false;
    if (!software_only) {
      if (auto encoder = IsDesktopH26x(config) ? OpenHardware(open) : open())
        return encoder;
    }
    if (codec_ != VideoCodecType::H264 && codec_ != VideoCodecType::H265) return {};
    using_software_hevc_ = codec_ == VideoCodecType::H265;
    return VideoEncoderFactory::CreateInitializedVideoEncoder(clock_, config, false, codec_);
  }

  void ReleaseFeedback() {
    if (feedback_) feedback_->EncoderStopped();
    feedback_.Reset();
  }

  int EncodeWith(MediaCodec& encoder, const RawFrame& raw,
                 const std::function<int(const EncodedFrame&)>& callback) const {
    const auto* native = raw.NativeFrame();
    if (native && !encoder.SupportsNativeFrameInput(native->type)) {
      RawFrame cpu(raw);
      // A stale capture texture says nothing about the active encoder.
      if (!cpu.MaterializeNativeFrame()) return codec_ == VideoCodecType::H265 ? 0 : -1;
      return encoder.Encode(cpu, callback);
    }
    return encoder.Encode(raw, callback);
  }

  void ScheduleCaptureRetry() {
    if (!observed_device_ || observed_vendor_ != kIntelAdapterVendorId ||
        !IsDesktopH26x(config_)) return;
    retry_capture_after_ = Clock::now() + capture_backoff_;
    capture_backoff_ = std::min(capture_backoff_ * 2, std::chrono::seconds(60));
  }

  void RetryCaptureAdapter(const RawFrame& raw, int w, int h) {
    if (retry_capture_after_ == Clock::time_point{} || Clock::now() < retry_capture_after_)
      return;
    if (!probe_.valid()) {
      auto config = config_;
      config.init_width = w;
      config.init_height = h;
      probe_generation_ = source_generation_;
      probe_size_ = {w, h};
      probe_fps_ = config.max_frame_rate;
      // Opening an MFT does not prove it can produce output. Keep the
      // fallback live while validating one retained capture off the queue.
      probe_ = StartCodecTask(
          [clock = clock_, codec = codec_, device = observed_device_, config,
           input = raw]() mutable -> std::shared_ptr<MediaCodec> {
            auto candidate = VideoEncoderFactory::CreateWindowsCaptureAdapterEncoder(
                clock, config, codec, device.Get(), false).first;
            const int width = config.init_width, height = config.init_height;
            if (!candidate || candidate->PrepareEncodeResolution(width, height) !=
                                  std::make_pair(width, height)) return {};
            if ((int(input.Width()) != width || int(input.Height()) != height) &&
                !input.TryScaleNativeFrame(width, height)) return {};
            if (candidate->ForceIdr() != 0) return {};
            bool key = false;
            const int result = candidate->Encode(input, [&](const EncodedFrame& frame) {
              key = frame.Size() && frame.FrameType() == VideoFrameType::kVideoFrameKey &&
                    frame.CapturedTimestamp() == input.CapturedTimestamp() &&
                    int(frame.EncodedWidth()) == width && int(frame.EncodedHeight()) == height;
              return 0;
            });
            if (result || !key) {
              LOG_WARN("Quick Sync probe produced no usable keyframe");
              return {};
            }
            return candidate;
          });
      return;
    }
    if (probe_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    auto candidate = probe_.get();
    if (probe_generation_ != source_generation_) {
      Retire(std::move(candidate));
      return;
    }
    // The probe picture was never sent. Start a new prediction chain on
    // the current capture after applying the latest network allocation.
    if (probe_size_ != std::make_pair(w, h) || probe_fps_ != config_.max_frame_rate ||
        !candidate || candidate->SetTargetBitrate(config_.init_bitrate) != 0 ||
        candidate->ForceIdr() != 0) {
      Retire(std::move(candidate));
      ScheduleCaptureRetry();
      return;
    }
    AdoptCaptureAdapter(observed_device_.Get(), std::move(candidate), false);
  }

  void Retire(std::shared_ptr<MediaCodec> old) {
    if (!old) return;
    retiring_ = StartCodecTask(
        [old = std::move(old), prior = std::move(retiring_)]() mutable {
          old.reset();
          if (prior.valid()) prior.wait();
        });
  }

  void Publish(std::shared_ptr<MediaCodec> next) {
    auto old = std::atomic_exchange(&active_, std::move(next));
    // Even a failed async notification can leave Flush blocked.
    if (dynamic_cast<WmfVideoEncoder*>(old.get())) Retire(std::move(old));
  }

  void SelectSource(const RawFrame& raw, int w, int h) {
    // A display change during an asynchronous open invalidates that MFT.
    // Release it even if the new adapter never needs a retry.
    if (probe_.valid() && probe_generation_ != source_generation_ && !CleanupPending() &&
        probe_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
      Retire(probe_.get());
    const auto* frame = raw.NativeFrame();
    if (w < 2 || h < 2) return;
    if (!frame || frame->type != MiniRtcNativeVideoFrameD3D11Nv12) {
      // Both AMD HEVC backends can upload CPU NV12. Cursor composition can
      // follow a long idle interval, and reopening HEVC here forces a fresh
      // IDR on every transition. Still fall back on a real encode failure or
      // switch adapters when a texture from a different device arrives.
      if ((!frame || frame->type == MiniRtcNativeVideoFrameCpuNv12) &&
          using_capture_adapter_ && observed_vendor_ == kAmdAdapterVendorId &&
          codec_ == VideoCodecType::H265 &&
          config_.video_content_type == MiniRtcVideoContentTypeScreenContent) return;
      // Keep the hardware encoder for short cursor-composition gaps. A sustained switch to
      // WGC/GDI or a CPU-only output should return to normal backend selection.
      if (using_capture_adapter_ &&
          Clock::now() - last_texture_ >= std::chrono::seconds(1)) {
        LOG_INFO("No D3D11 NV12 capture texture for one second; restoring the default {} encoder",
                 VideoCodecMime(codec_));
        observed_device_.Reset();
        RestoreDefault(w, h);
      }
      return;
    }
    auto* texture = static_cast<ID3D11Texture2D*>(frame->payload.d3d11_nv12.texture);
    if (!texture) return;
    last_texture_ = Clock::now();
    ComPtr<ID3D11Device> device;
    texture->GetDevice(&device);
    if (CleanupPending()) return;
    if (device.Get() == observed_device_.Get()) {
      if (!using_capture_adapter_) RetryCaptureAdapter(raw, w, h);
      return;
    }
    observed_device_ = device;
    ++source_generation_;
    retry_capture_after_ = {};
    capture_backoff_ = std::chrono::seconds(10);
    observed_vendor_ = D3D11AdapterVendorId(device.Get());
    if (!UsesCaptureAdapterMft(observed_vendor_)) {
      if (using_capture_adapter_) RestoreDefault(w, h);
      return;
    }
    if (ActivateCaptureAdapter(device.Get(), w, h, true)) return;
    auto feedback = D3D11CaptureFeedback::Find(device.Get());
    if (feedback) feedback->RequestCpuFrames();
    LOG_WARN("Capture-adapter MFT unavailable; using the default Windows encoder");
    if (using_capture_adapter_) RestoreDefault(w, h);
    else ScheduleCaptureRetry();
  }

  bool ActivateCaptureAdapter(ID3D11Device* device, int w, int h, bool try_amf) {
    auto config = config_;
    config.init_width = w;
    config.init_height = h;
    auto open = [clock = clock_, config, codec = codec_,
                 adapter = ComPtr<ID3D11Device>(device), try_amf] {
      return VideoEncoderFactory::CreateWindowsCaptureAdapterEncoder(
          clock, config, codec, adapter.Get(), try_amf);
    };
    auto [candidate, is_amf] = IsDesktopH26x(config) ? OpenHardware(open) : open();
    if (!candidate) return false;
    AdoptCaptureAdapter(device, std::move(candidate), is_amf);
    return true;
  }

  void AdoptCaptureAdapter(ID3D11Device* device, std::shared_ptr<MediaCodec> candidate,
                           bool is_amf) {
    candidate->SetInputFrameRate(input_fps_);
    ReleaseFeedback();
    feedback_ = D3D11CaptureFeedback::Find(device);
    if (feedback_) feedback_->EncoderStarted();
    LOG_INFO("Using capture-adapter encoder [{}]", candidate->GetEncoderName());
    Publish(std::move(candidate));
    using_capture_adapter_ = true;
    using_software_hevc_ = false;
    using_amf_ = is_amf;
    retry_capture_after_ = {};
  }

  bool RestoreDefault(int w, int h, bool software_only = false) {
    if (using_capture_adapter_) ScheduleCaptureRetry();
    ReleaseFeedback();
    using_capture_adapter_ = false;
    using_amf_ = false;
    if (!Active() && Clock::now() < retry_default_after_) return false;
    auto config = config_;
    config.init_width = w;
    config.init_height = h;
    if (software_only) {
      Retire(std::atomic_exchange(&active_, std::shared_ptr<MediaCodec>{}));
    }
    auto next = OpenDefault(config, software_only);
    if (next) {
      next->SetInputFrameRate(input_fps_);
      next->ForceIdr();
      LOG_INFO("Restoring Windows encoder [{}]", next->GetEncoderName());
    } else {
      retry_default_after_ = Clock::now() + std::chrono::seconds(1);
    }
    Publish(std::move(next));
    return Active() != nullptr;
  }

  const std::shared_ptr<SystemClock> clock_;
  MediaCodecConfig config_;
  const VideoCodecType codec_;
  std::shared_ptr<MediaCodec> active_;
  ComPtr<ID3D11Device> observed_device_;
  UINT observed_vendor_ = 0;
  ComPtr<D3D11CaptureFeedback> feedback_;
  int input_fps_ = 0;
  bool using_capture_adapter_ = false;
  bool using_software_hevc_ = false;
  bool using_amf_ = false;
  using Clock = std::chrono::steady_clock;
  Clock::time_point last_texture_{}, retry_default_after_{};
  Clock::time_point retry_capture_after_{};
  std::chrono::seconds capture_backoff_{10};
  std::future<void> retiring_;
  std::future<std::shared_ptr<MediaCodec>> probe_;
  uint64_t source_generation_ = 0, probe_generation_ = 0;
  std::pair<int, int> probe_size_{};
  int probe_fps_ = 0;
};
}  // namespace

std::unique_ptr<MediaCodec> VideoEncoderFactory::CreateWindowsCaptureEncoder(
    std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config, VideoCodecType codec) {
  return TryInitEncoder(std::make_unique<WindowsCaptureEncoder>(std::move(clock), codec), config);
}
}  // namespace minirtc
