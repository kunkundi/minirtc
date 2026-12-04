#include "../src/media/video/encode/amf/amf_frame_io.h"
#include "../src/media/video/encode/amf/h264_fallback.h"

#include <cstdio>
#include <stdexcept>
#include <vector>

namespace {
using minirtc::EncodeH264Fallback;
using minirtc::H264FallbackState;
using minirtc::amf_detail::IoResult;
using minirtc::amf_detail::SubmitAndReceive;

void Expect(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

void TestFrameIo() {
  int submissions = 0, queries = 0, waits = 0;
  auto submit = [&] { return ++submissions < 3 ? IoResult::retry : IoResult::ready; };
  auto receive = [&] { return ++queries < 4 ? IoResult::retry : IoResult::ready; };
  auto wait = [&] { ++waits; };
  Expect(SubmitAndReceive(submit, receive, wait, [] { return false; }), "transient backpressure");
  Expect(submissions == 3 && queries == 4 && waits == 5, "accepted input was resubmitted");
  submissions = queries = waits = 0;
  Expect(
      !SubmitAndReceive([] { return IoResult::retry; }, receive, wait, [&] { return waits == 3; }),
      "permanent backpressure did not time out");
  Expect(queries == 0, "queried output for unaccepted input");
  Expect(!SubmitAndReceive([] { return IoResult::ready; }, [] { return IoResult::retry; }, wait,
                           [&] { return waits == 5; }),
         "missing tail did not time out");
  Expect(!SubmitAndReceive([] { return IoResult::ready; }, [] { return IoResult::failed; }, wait,
                           [] { return false; }),
         "device failure was ignored");
}

void TestSoftwareTransition() {
  H264FallbackState state = H264FallbackState::amf;
  std::vector<int> frames{1};
  int opens = 0, encode_calls = 0;
  auto encode = [&] {
    ++encode_calls;
    frames.push_back(2);
    return state == H264FallbackState::amf ? -1 : 0;
  };
  auto open = [&] {
    ++opens;
    return true;
  };
  Expect(EncodeH264Fallback(state, frames, encode, open) == 0, "software retry failed");
  Expect(frames == std::vector<int>({1, 2}) && opens == 1 && encode_calls == 2, "duplicate output");
  frames.clear();
  Expect(EncodeH264Fallback(state, frames, encode, open) == 0 && opens == 1,
         "AMF retried after switch");
  state = H264FallbackState::amf;
  frames.clear();
  opens = encode_calls = 0;
  auto unavailable = [&] {
    ++opens;
    return false;
  };
  for (int i = 0; i < 3; ++i)
    Expect(EncodeH264Fallback(state, frames, encode, unavailable) < 0, "double failure accepted");
  Expect(frames.empty() && opens == 1 && encode_calls == 1, "reopened a failed backend");
  state = H264FallbackState::amf;
  auto bad = [&] {
    frames.push_back(3);
    return -1;
  };
  Expect(EncodeH264Fallback(state, frames, bad, open) < 0 && frames.empty(),
         "failed software output");
}
}  // namespace

int main() {
  try {
    TestFrameIo();
    TestSoftwareTransition();
    std::puts("AMF I/O and software fallback checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
