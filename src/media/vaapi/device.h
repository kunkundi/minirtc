/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DEVICE_H_
#define _DEVICE_H_

#include <va/va.h>
#include <va/va_drm.h>

#include <atomic>

#include "vaapi.h"

namespace minirtc::vaapi {

// One display and config per session. Picture buffers are kept alive until
// EndPicture, including on drivers that defer reading slice data.
class Device {
 public:
  Device() = default;
  ~Device();
  Device(const Device&) = delete;
  Device& operator=(const Device&) = delete;

  void Close();
  bool Open(VideoCodecType codec, bool encode);
  bool Configure(int w, int h, int count);
  bool Upload(const RawFrame& frame);
  bool Download(VASurfaceID surface, uint8_t* pixels, int w, int h);
  bool Submit(VASurfaceID surface);
  VABufferID Add(VABufferType type, const void* data, unsigned bytes);
  template <class T>
  void Add(VABufferType type, const T& data) {
    Add(type, &data, sizeof(data));
  }
  bool ReadBitstream(std::vector<uint8_t>& bytes, int& qp);
  void ClearBuffers();

  std::vector<VASurfaceID> surfaces;
  int width = 0, height = 0;
  VideoResolutionLimits limits{4096, 4096};
  VAProfile profile = VAProfileNone;
  VAEntrypoint entrypoint = VAEntrypointVLD;
  // Read by the encoder while its worker may be blocked inside libva.
  std::atomic<const char*> stage{"idle"};
  std::string path;
  unsigned rate_control = 0;
  unsigned ctu_size = 64;
  bool hevc_smoothing = true;
  bool hevc_amp = true;
  bool hevc_cu_qp_delta = true;

 private:
  bool Select(VideoCodecType codec, bool encode);
  void ResetContext();
  int fd_ = -1;
  VADisplay display_ = nullptr;
  VAConfigID config_ = VA_INVALID_ID;
  VAContextID context_ = VA_INVALID_ID;
  VAImage image_{};
  VABufferID coded_ = VA_INVALID_ID;
  std::vector<VABufferID> buffers_;
  bool failed_ = false;
};

}  // namespace minirtc::vaapi

#endif
