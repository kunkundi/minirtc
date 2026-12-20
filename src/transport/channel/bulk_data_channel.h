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
inline constexpr unsigned kInitialBulkBytesPerSecond = 256 * 1024;

// Each KCP sender still estimates its own delivery rate. A single bucket
// bounds the sum of new segments and repairs leaving this connection.
class BulkPacer {
 public:
  using Clock = std::chrono::steady_clock;
  struct Share {
    unsigned bytes_per_second;
    size_t overhead;
    bool pause_new;
  };

  void SetBudget(unsigned bytes_per_second, bool pause_new, size_t overhead,
                 Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    Refill(now);
    overhead_ = overhead;
    pause_new_ = pause_new;
    // Cut immediately. Start cold after idle and ramp once per time interval,
    // independently of the number of channels and the CCFB reporting rate.
    if (now - last_demand_ >= std::chrono::seconds(1)) {
      rate_ = kInitialBulkBytesPerSecond;
      last_growth_ = now;
    } else if (now - last_growth_ >= std::chrono::milliseconds(25)) {
      rate_ += rate_ / 2;
      last_growth_ = now;
    }
    rate_ = std::clamp(rate_, kMinRate, std::max(kMinRate, bytes_per_second));
    tokens_ = std::min(tokens_, Capacity());
  }

  Share GetShare(uint32_t ssrc, unsigned delivery_rate, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    last_demand_ = now;
    active_[ssrc] = now;
    for (auto it = active_.begin(); it != active_.end();) {
      if (now - it->second >= std::chrono::milliseconds(100))
        it = active_.erase(it);
      else
        ++it;
    }
    const unsigned share = rate_ / static_cast<unsigned>(active_.size());
    return {std::min(delivery_rate, share), overhead_, pause_new_};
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
  double tokens_ = 1500;
  Clock::time_point last_refill_ = Clock::now();
  Clock::time_point last_growth_ = last_refill_;
  Clock::time_point last_demand_{};
  std::map<uint32_t, Clock::time_point> active_;
};

}  // namespace minirtc

#endif
