#pragma once

#include <vector>

namespace minirtc {

// AMF delivers at most the current input synchronously. Commit its packet only
// when the complete encode operation succeeds. This also makes retrying that
// input with the software encoder safe after a partial driver error.
enum class H264FallbackState { software, amf, exhausted };

template <class Frame, class Encode, class OpenSoftware>
int EncodeH264Fallback(H264FallbackState& state, std::vector<Frame>& frames, Encode encode,
                       OpenSoftware open_software) {
  if (state == H264FallbackState::exhausted) return -1;
  const auto checkpoint = frames.size();
  int result = encode();
  if (result == 0) return 0;
  frames.erase(frames.begin() + checkpoint, frames.end());
  if (state != H264FallbackState::amf) return result;
  state = H264FallbackState::exhausted;
  if (!open_software()) return -1;
  state = H264FallbackState::software;
  result = encode();
  if (result != 0) frames.erase(frames.begin() + checkpoint, frames.end());
  return result;
}

}  // namespace minirtc
