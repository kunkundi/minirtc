#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <cstddef>

namespace minirtc {

// Called on the existing serial encoder queue. Encoded bytes are Annex B and
// remain valid for the duration of the callback.
class AmdH264Session {
 public:
  using Output = std::function<void(const uint8_t*, size_t, int64_t, bool)>;
  AmdH264Session();
  ~AmdH264Session();
  bool Open(int width, int height, int fps, int bitrate, int key_interval);
  bool SetBitrate(int bitrate);
  bool SetFrameRate(int fps);
  bool SetInputFrameRate(int fps);
  bool Encode(const uint8_t* nv12, size_t size, int64_t capture_us, bool request_idr,
              const Output& output);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace minirtc
