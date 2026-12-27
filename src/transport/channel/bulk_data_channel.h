/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _BULK_DATA_CHANNEL_H_
#define _BULK_DATA_CHANNEL_H_

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string_view>

namespace minirtc {

inline bool IsBulkDataChannel(std::string_view name) {
  return name == "file" || name == "clipboard_files";
}

inline constexpr unsigned kBulkWindowSegments = 4096;
inline constexpr unsigned kBulkAckBatch = 4;
inline constexpr unsigned kInitialBulkBytesPerSecond = 256 * 1024;

// Each KCP sender still estimates its own delivery rate. A single bucket
// bounds the sum of new segments and repairs leaving this connection.
class BulkPacer {
 public:
  using Clock = std::chrono::steady_clock;
  enum class ProbeMode { kNone, kIdle, kGuarded, kDataOnly };
  struct Share {
    unsigned bytes_per_second;
    size_t overhead;
    bool pause_new;
    bool data_only = false;
  };

  // Inputs are wire bitrates. Lend unused video capacity to files without
  // subtracting borrowed bandwidth from the next encoder allocation.
  int64_t Allocate(int64_t target_bps, int64_t audio_bps, int64_t control_bps,
                   int64_t video_bps, ProbeMode probe, int64_t queue_ms,
                   bool pressure, size_t overhead,
                   Clock::time_point now = Clock::now()) {
    const bool pause = queue_ms >= 50 || pressure;
    const int64_t priority_bps = audio_bps + control_bps;
    const int64_t available = std::max<int64_t>(0, target_bps - priority_bps);
    // Steady Opus/RED traffic is independent of video GCC. Let KCP probe
    // on delivery and RTT only when control traffic is quiet and at least
    // half the estimated path remains available after priority traffic.
    if (pause || queue_ms != 0 || control_bps >= 32000 ||
        priority_bps > target_bps / 2) {
      probe = ProbeMode::kNone;
    }
    // Reserve a small progress rate only while a file is backlogged. When
    // screen updates stop, GCC may be application-limited for many seconds.
    const int64_t floor = std::min<int64_t>(available, kMinRate * 8);
    const int64_t spare = std::max(floor, available - video_bps);
    const unsigned rate = pause ? kMinRate
        : probe != ProbeMode::kNone ? kMaxRate
        : static_cast<unsigned>(std::min<int64_t>(kMaxRate,
                                      spare / (queue_ms >= 20 ? 16 : 8)));
    SetBudget(rate, pause, overhead, now, probe);
    std::lock_guard lock(mutex_);
    return !pause && now - last_demand_ < std::chrono::milliseconds(250)
               ? floor : 0;
  }

  ProbeMode OnDelivery(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    last_delivery_ = now;
    return probe_mode_;
  }

  void SetBudget(unsigned bytes_per_second, bool pause_new, size_t overhead,
                 Clock::time_point now = Clock::now(),
                 ProbeMode probe = ProbeMode::kNone) {
    std::lock_guard lock(mutex_);
    Refill(now);
    overhead_ = overhead;
    pause_new_ = pause_new;
    probe_mode_ = probe;
    UpdateRate(bytes_per_second, now);
  }

  // Data-only sessions have no video congestion controller to tick the bucket.
  // Keep KCP delivery/RTT feedback and a single shared cold-start ramp.
  void UseDataOnly(size_t overhead) {
    std::lock_guard lock(mutex_);
    overhead_ = overhead;
    probe_mode_ = ProbeMode::kDataOnly;
  }

  Share GetShare(uint32_t ssrc, unsigned delivery_rate, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    const bool data_only = probe_mode_ == ProbeMode::kDataOnly;
    if (data_only) {
      Refill(now);
      UpdateRate(kMaxRate, now);
    }
    last_demand_ = now;
    active_[ssrc] = now;
    for (auto it = active_.begin(); it != active_.end();) {
      if (now - it->second >= std::chrono::milliseconds(100))
        it = active_.erase(it);
      else
        ++it;
    }
    const unsigned share = rate_ / static_cast<unsigned>(active_.size());
    return {std::min(delivery_rate, share), overhead_, pause_new_, data_only};
  }

  // Return the wait until sufficient credit is available. Do not reserve
  // future credit: a sudden cut must also apply to already queued repairs.
  std::chrono::microseconds Spend(size_t bytes, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    Refill(now);
    if (tokens_ >= bytes) {
      tokens_ -= bytes;
      return std::chrono::microseconds::zero();
    }
    return std::chrono::microseconds(
        1 + static_cast<int64_t>((bytes - tokens_) * 1000000 / rate_));
  }

 private:
  static constexpr unsigned kMaxRate = 512u * 1024 * 1024;

  void UpdateRate(unsigned bytes_per_second, Clock::time_point now) {
    // Cut immediately. Start cold after idle and ramp once per time interval,
    // independently of the number of channels and the CCFB reporting rate.
    if (now - last_demand_ >= std::chrono::seconds(1)) {
      rate_ = kInitialBulkBytesPerSecond;
      last_growth_ = now;
    } else if (now - last_growth_ >= std::chrono::milliseconds(25)) {
      rate_ += rate_ / 2;
      last_growth_ = now;
    }
    // Multiple newly opened channels cannot multiply the cold-start rate
    // before we have evidence of delivery on this path.
    if (now - last_delivery_ >= std::chrono::seconds(1))
      rate_ = std::min(rate_, kInitialBulkBytesPerSecond);
    rate_ = std::clamp(rate_, kMinRate, std::max(kMinRate, bytes_per_second));
    tokens_ = std::min(tokens_, Capacity());
  }

  static constexpr unsigned kMinRate = 8192;  // Drain repairs even during a pause.
  double Capacity() const { return std::max(1500u, rate_ / 500); }
  void Refill(Clock::time_point now) {
    if (now <= last_refill_) return;
    tokens_ = std::min(Capacity(), tokens_ +
        std::chrono::duration<double>(now - last_refill_).count() * rate_);
    last_refill_ = now;
  }

  std::mutex mutex_;
  unsigned rate_ = kInitialBulkBytesPerSecond;
  size_t overhead_ = 28;
  bool pause_new_ = false;
  ProbeMode probe_mode_ = ProbeMode::kNone;
  double tokens_ = 1500;
  Clock::time_point last_refill_ = Clock::now();
  Clock::time_point last_growth_ = last_refill_;
  Clock::time_point last_demand_{}, last_delivery_{};
  std::map<uint32_t, Clock::time_point> active_;
};

}  // namespace minirtc

#endif
