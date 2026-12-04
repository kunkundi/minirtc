#pragma once

namespace minirtc::amf_detail {

enum class IoResult { ready, retry, failed };

// One accepted input has exactly one output. Never expose a partially completed
// call to the transport: it can safely re-encode this input on software on error.
template <class Submit, class Receive, class Wait, class Expired>
bool SubmitAndReceive(Submit submit, Receive receive, Wait wait, Expired expired) {
  for (;;) {
    const auto result = submit();
    if (result == IoResult::ready) break;
    if (result == IoResult::failed || expired()) return false;
    wait();
  }
  for (;;) {
    const auto result = receive();
    if (result == IoResult::ready) return true;
    if (result == IoResult::failed || expired()) return false;
    wait();
  }
}

}  // namespace minirtc::amf_detail
