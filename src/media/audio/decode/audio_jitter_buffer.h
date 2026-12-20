/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-21
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AUDIO_JITTER_BUFFER_H_
#define _AUDIO_JITTER_BUFFER_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace minirtc {

// One queue per Opus SSRC. The network thread inserts, one audio worker
// drains. Never hold the queue lock while decoding or calling the application.
class AudioJitterBuffer {
 public:
  struct Packet {
    uint16_t sequence;
    uint32_t timestamp;
    int64_t arrival_us;
    std::vector<uint8_t> payload;
    bool recovery = false;
    bool reset = false;
  };

  // True transfers responsibility for scheduling the next drain to the
  // caller. A positive distance identifies a redundant copy. Its arrival
  // can preempt a pending loss timer, but never the media playout clock.
  bool Insert(const uint8_t* data, size_t size, uint16_t sequence,
              uint32_t timestamp, int64_t now_us, int red_distance = 0) {
    if (!data || size == 0 || size > 1275) return false;
    std::lock_guard lock(mutex_);
    // A restarted sender can choose a new sequence behind the last one.
    // Once idle, leave the old sequence space and decoder history together.
    if (packets_.empty() && last_arrival_us_ &&
        now_us - *last_arrival_us_ >= kJitterMemoryUs) {
      next_sequence_.reset();
      next_timestamp_.reset();
      last_hole_.reset();
      reorder_history_ = {};
      red_until_us_ = 0;
      reset_ = true;
    }
    // Learn even from duplicates of already played originals. Do not infer
    // RED from negotiation alone: the sender may suspend it for lack of rate.
    if (red_distance > 0 && red_distance <= 5) {
      red_wait_us_ = red_distance * kFrameUs + kReorderWaitUs;
      red_until_us_ = now_us + 200000;
    }
    if (!next_sequence_) next_sequence_ = sequence;
    const auto distance = Distance(sequence);
    if (distance >= 0x8000) {
      // A packet that lost the race with concealment is still evidence of
      // reordering. Do not learn from duplicates of decoded packets.
      if (!red_distance && last_hole_ && last_hole_->sequence == sequence &&
          last_hole_->timestamp == timestamp) {
        ObserveReorder(now_us, last_hole_->expected_us);
        last_hole_.reset();
      }
      return false;
    }
    auto pos = std::lower_bound(
        packets_.begin(), packets_.end(), distance,
        [this](const Packet& p, uint16_t d) { return Distance(p.sequence) < d; });
    if (pos != packets_.end() && pos->sequence == sequence) return false;
    if (!red_distance && pos != packets_.end() && next_timestamp_ &&
        timestamp == *next_timestamp_ + distance * kFrameTicks) {
      ObserveReorder(now_us, expected_arrival_us_ + distance * kFrameUs);
    }
    if (last_arrival_us_)
      RememberGap(now_us, now_us - *last_arrival_us_ - kFrameUs);
    last_arrival_us_ = now_us;
    packets_.insert(pos, Packet{sequence, timestamp, now_us, {data, data + size}});
    if (packets_.size() > kMaxPackets) DiscardOldest();
    if (scheduled_ && !(waiting_for_hole_ && distance == 0)) return false;
    waiting_for_hole_ = false;
    scheduled_ = true;
    return true;
  }

  // On an empty result, a positive delay asks the caller to reschedule.
  // Missing packets are concealed by Opus only once the reorder wait expires.
  std::optional<Packet> Pop(int64_t now_us, int64_t* delay_us) {
    std::lock_guard lock(mutex_);
    *delay_us = 0;
    waiting_for_hole_ = false;
    while (!packets_.empty() && now_us - packets_.front().arrival_us > kMaxAgeUs)
      DiscardOldest();
    if (packets_.empty()) {
      scheduled_ = false;
      return std::nullopt;
    }
    const auto& head = packets_.front();
    const auto missing = Distance(head.sequence);
    // MiniRTC sends 10 ms frames at a 48 kHz RTP clock. Discontinuities
    // and other packet durations must not inherit an old playout deadline.
    const bool continuous = next_timestamp_ && missing <= kMaxMissing &&
                            head.timestamp == *next_timestamp_ + missing * kFrameTicks;
    // Track the earliest arrival projected onto the next 10 ms slot.
    // A later successor must not add its own jitter to the reorder target.
    const int64_t expected_us = continuous
        ? std::min(expected_arrival_us_, head.arrival_us - missing * kFrameUs)
        : head.arrival_us;
    int64_t due = head.arrival_us;
    if (continuous) {
      if (missing) {
        int64_t first = head.arrival_us;
        for (const auto& packet : packets_)
          first = std::min(first, packet.arrival_us);
        const int64_t target = ReorderTargetUs(now_us);
        const bool already_late = target > 0 && first - expected_us > 2 * kFrameUs;
        // Grow the playout delay gradually. A single gap must not impose
        // a whole new reorder window on a genuine loss.
        due = std::max(first + (already_late ? 0 : kReorderWaitUs),
                       std::min(expected_us + target, next_due_us_ + 3000));
        // Anchor RED to the missing slot. Waiting a full RED distance after
        // seeing a successor would charge the duration of a burst twice.
        if (now_us < red_until_us_)
          due = std::max(due, expected_us + red_wait_us_);
      }
      // Retain the delay already incurred by a burst while jitter persists.
      // An on-time stream, including its first packet, needs no prebuffer.
      due = std::max(due, std::min(next_due_us_, head.arrival_us + kMaxHoldUs));
    }
    if (due > now_us) {
      waiting_for_hole_ = continuous && missing && now_us < red_until_us_;
      *delay_us = due - now_us;
      return std::nullopt;
    }
    // Recover excess delay at 2% once arrivals settle. Keep deadlines on
    // the media clock so scheduler oversleep does not accumulate.
    const bool retain = now_us < hold_until_us_ &&
                        due - head.arrival_us <=
                            std::min(retained_gap_us_ + kReorderWaitUs, kMaxRetainUs);
    next_due_us_ = due + kFrameUs - (retain ? 0 : kFrameUs / 50);
    // Follow clock skew or a change of path at up to 0.5% per slot.
    expected_arrival_us_ = expected_us + kFrameUs + kFrameUs / 200;
    if (continuous && missing) {
      // Pace confirmed losses one at a time. Keep the real packet queued
      // for normal decoding after the last hole has used its in-band FEC.
      Packet packet{*next_sequence_, *next_timestamp_, head.arrival_us, {}, true};
      if (missing == 1) packet.payload = head.payload;
      last_hole_ = Hole{*next_sequence_, *next_timestamp_, expected_us};
      ++*next_sequence_;
      *next_timestamp_ += kFrameTicks;
      return packet;
    }
    next_sequence_ = uint16_t(head.sequence + 1);
    next_timestamp_ = head.timestamp + kFrameTicks;
    Packet packet = std::move(packets_.front());
    packet.reset = std::exchange(reset_, false);
    packets_.pop_front();
    return packet;
  }

 private:
  static constexpr int64_t kFrameUs = 10000;
  static constexpr uint32_t kFrameTicks = 480;
  static constexpr int64_t kReorderWaitUs = 5000;
  static constexpr int64_t kJitterMemoryUs = 1500000;
  // Accommodate a single compressed network queue plus scheduler jitter.
  // Only retain up to 110 ms when the interruptions recur.
  static constexpr int64_t kMaxRetainUs = 110000;
  static constexpr int64_t kMaxHoldUs = 150000;
  static constexpr uint16_t kMaxMissing = 10;
  static constexpr int64_t kMaxAgeUs = 180000;
  static constexpr size_t kMaxPackets = kMaxAgeUs / kFrameUs;

  struct Hole {
    uint16_t sequence;
    uint32_t timestamp;
    int64_t expected_us;
  };
  struct ReorderWindow {
    int64_t start_us = 0;
    int64_t peak_us = 0;
    int events = 0;
  };
  static constexpr int64_t kReorderWindowUs = 250000;
  std::array<ReorderWindow, 10> reorder_history_{};
  std::optional<Hole> last_hole_;

  void RememberGap(int64_t now_us, int64_t gap_us) {
    if (gap_us > kReorderWaitUs && gap_us < kMaxAgeUs &&
        (now_us >= hold_until_us_ || gap_us >= retained_gap_us_)) {
      retained_gap_us_ = gap_us;
      hold_until_us_ = now_us + kJitterMemoryUs;
    }
  }

  void ObserveReorder(int64_t now_us, int64_t expected_us) {
    const int64_t gap = now_us - expected_us;
    if (gap <= kFrameUs + kReorderWaitUs || gap >= kMaxAgeUs) return;
    const int64_t bucket = now_us / kReorderWindowUs;
    auto& window = reorder_history_[bucket % reorder_history_.size()];
    const int64_t start = bucket * kReorderWindowUs;
    if (start != window.start_us) window = {start, 0, 0};
    window.peak_us = std::max(window.peak_us, gap);
    ++window.events;
    const int64_t target = ReorderTargetUs(now_us);
    if (target > 0) RememberGap(now_us, target - kReorderWaitUs);
  }

  // Use the second largest recent peak. Isolated outliers cannot raise
  // the target, and only frequent reordering justifies a longer wait.
  int64_t ReorderTargetUs(int64_t now_us) const {
    int64_t peak = 0, second = 0;
    int events = 0;
    for (const auto& window : reorder_history_) {
      const int64_t age = now_us - window.start_us;
      if (age < 0 || age >= int64_t(reorder_history_.size()) * kReorderWindowUs)
        continue;
      events += window.events;
      second = std::max(second, std::min(peak, window.peak_us));
      peak = std::max(peak, window.peak_us);
    }
    if (!second) return 0;
    const int64_t limit = events >= 16 ? 90000 : 22500;
    return std::min(second + 1000, limit);
  }

  uint16_t Distance(uint16_t sequence) const {
    return static_cast<uint16_t>(sequence - *next_sequence_);
  }

  void DiscardOldest() {
    // An intentional latency cut must not be filled back in with PLC.
    next_sequence_ = uint16_t(packets_.front().sequence + 1);
    next_timestamp_.reset();
    packets_.pop_front();
    reset_ = true;
  }

  std::mutex mutex_;
  std::deque<Packet> packets_;
  std::optional<uint16_t> next_sequence_;
  std::optional<uint32_t> next_timestamp_;
  std::optional<int64_t> last_arrival_us_;
  int64_t retained_gap_us_ = 0;
  int64_t hold_until_us_ = 0;
  int64_t next_due_us_ = 0;
  int64_t expected_arrival_us_ = 0;
  bool reset_ = false;
  int64_t red_wait_us_ = 0;
  int64_t red_until_us_ = 0;
  bool waiting_for_hole_ = false;
  bool scheduled_ = false;
};

}  // namespace minirtc

#endif
