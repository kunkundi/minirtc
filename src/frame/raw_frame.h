/*
 * @Author: DI JUNKUN
 * @Date: 2025-03-25
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _RAW_FRAME_H_
#define _RAW_FRAME_H_

#include <utility>

#include "native_video_frame.h"
#include "video_frame.h"

namespace minirtc {

class RawFrame : public VideoFrame {
 public:
  RawFrame(const uint8_t *buffer, size_t size, uint32_t width, uint32_t height)
      : VideoFrame(buffer, size, width, height) {}
  RawFrame(size_t size, uint32_t width, uint32_t height)
      : VideoFrame(size, width, height) {}
  RawFrame(size_t size) : VideoFrame(size) {}
  RawFrame(const uint8_t *buffer, size_t size) : VideoFrame(buffer, size) {}
  explicit RawFrame(const MiniRtcNativeVideoFrame& native_frame)
      : native_frame_(&native_frame) {
    if (const auto* frame = native_frame_.Get()) {
      size_t size = 0;
      GetNv12FrameSize(frame->width, frame->height, &size);
      SetSize(size);
      SetWidth(frame->width);
      SetHeight(frame->height);
    }
  }
  RawFrame() = default;
  RawFrame(const RawFrame&) = default;
  RawFrame(RawFrame&&) noexcept = default;
  RawFrame& operator=(const RawFrame&) = default;
  RawFrame& operator=(RawFrame&&) noexcept = default;
  ~RawFrame() = default;

  void SetDetailRepeat(bool repeat) { detail_repeat_ = repeat; }
  bool IsDetailRepeat() const { return detail_repeat_; }

  // Per-picture hint from desktop admission. Zero selects the codec default.
  void SetDesktopMaxQp(int qp) { desktop_max_qp_ = qp; }
  int DesktopMaxQp() const { return desktop_max_qp_; }

  int64_t CapturedTimestamp() const { return captured_timestamp_us_; }

  void SetCapturedTimestamp(int64_t captured_timestamp_us) {
    captured_timestamp_us_ = captured_timestamp_us;
  }

  const MiniRtcNativeVideoFrame* NativeFrame() const {
    return native_frame_.Get();
  }

  // Both packed and native CPU views borrow the lifetime of this frame.
  bool GetCpuNv12(MiniRtcCpuNv12Frame& planes) const {
    if (const auto* frame = NativeFrame()) {
      if (frame->type != MiniRtcNativeVideoFrameCpuNv12 ||
          frame->width != Width() || frame->height != Height())
        return false;
      planes = frame->payload.cpu_nv12;
      return planes.y_stride <= INT32_MAX && planes.uv_stride <= INT32_MAX;
    }
    size_t size = 0;
    if (!GetNv12FrameSize(Width(), Height(), &size) || !Buffer() ||
        Size() < size || Width() > INT32_MAX)
      return false;
    planes = {Buffer(), Buffer() + size_t(Width()) * Height(), Width(), Width()};
    return true;
  }

  bool TryScaleNativeFrame(uint32_t width, uint32_t height) {
    const auto* source = NativeFrame();
    if (!source || source->type != MiniRtcNativeVideoFrameD3D11Nv12 ||
        !source->payload.d3d11_nv12.scale) return false;
    const auto* scaled = source->payload.d3d11_nv12.scale(source->owner, width, height);
    if (!scaled || scaled->struct_size < sizeof(*scaled) || !scaled->owner ||
        !scaled->release) return false;
    RawFrame result(*scaled);
    scaled->release(scaled->owner);
    if (!result.NativeFrame() || result.Width() != width || result.Height() != height)
      return false;
    result.SetCapturedTimestamp(CapturedTimestamp());
    *this = std::move(result);
    return true;
  }

  bool MaterializeNativeFrame() {
    const auto* native_frame = native_frame_.Get();
    if (!native_frame) {
      return Buffer() != nullptr;
    }

    size_t required_size = 0;
    if (!GetNv12FrameSize(native_frame->width, native_frame->height,
                          &required_size)) {
      return false;
    }
    VideoFrame cpu_frame(required_size, native_frame->width,
                         native_frame->height);
    if (!cpu_frame.MutableBuffer() ||
        native_frame->copy_to_nv12(native_frame->owner,
                                   cpu_frame.MutableBuffer(),
                                   required_size) != 0) {
      return false;
    }
    VideoFrame::operator=(std::move(cpu_frame));
    native_frame_.Reset();
    return true;
  }

 private:
  bool detail_repeat_ = false;
  int desktop_max_qp_ = 0;
  int64_t captured_timestamp_us_ = 0;
  NativeVideoFrameRef native_frame_;
};
}  // namespace minirtc

#endif
