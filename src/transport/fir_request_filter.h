/*
 * @Author: DI JUNKUN
 * @Date: 2027-01-01
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _FIR_REQUEST_FILTER_H_
#define _FIR_REQUEST_FILTER_H_

#include <algorithm>
#include <cstdint>

namespace minirtc {

// One per video sender, protected by stream_senders_mutex_. Only call after
// the startup and pacer guards have allowed the request through.
class FirRequestFilter {
 public:
  bool Accept(uint32_t sender_ssrc, uint32_t media_ssrc, uint8_t sequence,
              uint64_t generation, int64_t now_ms, int64_t rtt_ms) {
    if (!sender_ssrc || !media_ssrc) return true;
    if (now_ms < 0 || rtt_ms <= 0) {
      window_ms_ = 0;
      return true;
    }

    // RFC 5104 FIR retransmissions reuse the command sequence number.
    // Start the two-RTT bound at acceptance, before the refresh is sent.
    // A lower RTT can shorten the window, but repeats never extend it.
    const int64_t window_ms = 2 * std::min(rtt_ms, kMaxWindowMs / 2);
    if (sender_ssrc == sender_ssrc_ && media_ssrc == media_ssrc_ &&
        sequence == sequence_ && generation == generation_ &&
        now_ms >= accepted_ms_) {
      window_ms_ = std::min(window_ms_, window_ms);
      if (now_ms - accepted_ms_ < window_ms_) return false;
    }

    sender_ssrc_ = sender_ssrc;
    media_ssrc_ = media_ssrc;
    sequence_ = sequence;
    generation_ = generation;
    accepted_ms_ = now_ms;
    window_ms_ = window_ms;
    return true;
  }

 private:
  // Bound suppression even for peers that reuse a sequence after a restart.
  static constexpr int64_t kMaxWindowMs = 250;
  int64_t window_ms_ = 0;
  int64_t accepted_ms_ = 0;
  uint64_t generation_ = 0;
  uint32_t sender_ssrc_ = 0;
  uint32_t media_ssrc_ = 0;
  uint8_t sequence_ = 0;
};

}  // namespace minirtc

#endif
