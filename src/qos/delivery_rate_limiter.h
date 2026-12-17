/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DELIVERY_RATE_LIMITER_H_
#define _DELIVERY_RATE_LIMITER_H_

#include <algorithm>
#include <cstddef>
#include <optional>
#include <vector>

#include "api/transport/network_types.h"

namespace minirtc::webrtc {

// Idle screen traffic can leave a high bandwidth estimate untested for
// seconds. Pace a new picture against packet dispersion until the queue
// drains. A temporary pushback alone cannot establish a new AIMD rate.
class DeliveryRateLimiter {
 public:
  void OnRefresh(Timestamp now) {
    refresh_until_ = std::max(refresh_until_, now + TimeDelta::Millis(800));
  }

  void OnKeyframePacket(Timestamp now) {
    last_keyframe_ = now;
    refresh_until_ = std::max(refresh_until_, now + TimeDelta::Millis(350));
  }

  DataRate PushbackLimit(Timestamp now) const {
    return now < pushback_until_ ? pushback_ : DataRate::PlusInfinity();
  }

  DataRate PacingLimit(Timestamp now, DataRate target,
                       DataRate refresh_floor = DataRate::Zero()) const {
    auto limit = PushbackLimit(now);
    if (now < refresh_until_) {
      // A drained, application-limited train measures demand, not capacity.
      // Preserve limits from growing queues and constrained recovery.
      const bool sampled = now < sample_until_;
      auto refresh = sampled ? sample_ : InitialLimit(target);
      if (!sampled || sample_drained_)
        refresh = std::max(refresh, refresh_floor);
      limit = std::min(limit, refresh);
    }
    return limit;
  }

  bool HoldProbes(Timestamp now, DataRate target) const {
    return now < pushback_until_ ||
           (now < sample_until_ && sample_ < InitialLimit(target) &&
            sample_ < target * 0.85);
  }

  bool ReorderingWithoutBacklog(Timestamp now,
                                bool require_low_delay = false) const {
    // The feedback path may reorder as well. A single high RTT report
    // between two low ones should not immediately revoke confirmation.
    if (now - last_correction_ > TimeDelta::Millis(450)) return false;
    return require_low_delay ? now - last_low_queue_ <= TimeDelta::Millis(120)
                             : now - last_drained_ <= TimeDelta::Millis(350);
  }

  std::optional<DataRate> RecentDelivery(Timestamp now) const {
    if (now >= train_until_) return std::nullopt;
    return std::min(train_rate_, PushbackLimit(now));
  }

  static bool StartupTrainDelivered(const std::vector<PacketResult>& packets) {
    if (packets.size() < 4) return false;
    for (const auto& packet : packets) {
      const auto& sent = packet.sent_packet;
      if (!IsOrdinary(packet) || sent.audio || sent.probe_padding ||
          sent.size < DataSize::Bytes(800))
        return false;
    }
    const auto& first = packets.front();
    const auto& last = packets.back();
    const auto sent = last.sent_packet.send_time - first.sent_packet.send_time;
    // Each RTCP arrival offset has about 1 ms resolution.
    return last.receive_time - first.receive_time <= sent + TimeDelta::Millis(2);
  }

  // 'packets' contains receipts sorted by arrival time, 'reported' includes
  // the missing packets. A short queue increase only warrants a temporary
  // pushback. A lone reordered or delayed packet cannot confirm a rate cut.
  std::optional<DataRate> OnFeedback(Timestamp now,
                                     const std::vector<PacketResult>& packets,
                                     size_t reported, TimeDelta queue_delay,
                                     DataRate target, DataRate minimum,
                                     std::optional<DataRate> acknowledged,
                                     bool excess_in_flight) {
    constexpr auto kLowQueue = TimeDelta::Millis(5);
    // Only a correction to an earlier loss report proves that an apparent
    // gap has closed. A late arrival is not a second transmitted packet.
    const size_t corrections = std::count_if(
        packets.begin(), packets.end(),
        [](const PacketResult& p) { return p.previously_reported_lost; });
    if (corrections) last_correction_ = now;
    // Use a separate, looser bound for reordered feedback. The 10 ms
    // sample below also permits pacing increases and must stay strict.
    if (!packets.empty() && !excess_in_flight &&
        queue_delay <= TimeDelta::Millis(50))
      last_drained_ = now;
    if (queue_delay <= TimeDelta::Millis(10) && !packets.empty()) {
      last_low_queue_ = now;
      low_queue_ = queue_delay;
    }
    if (queue_delay >= TimeDelta::Millis(15) && !packets.empty()) {
      CheckDeliveryWindow(now, packets, reported - std::min(reported, corrections),
                          target, minimum, excess_in_flight);
    } else {
      window_ = {};
    }
    const bool refreshing = now < refresh_until_;
    const bool heavy_loss = reported >= 8 && packets.size() * 5 <= reported * 3;
    const bool rising = queue_delay >= TimeDelta::Millis(10);
    const bool urgent =
        rising || (heavy_loss && queue_delay > TimeDelta::Millis(2));
    if (!refreshing && !urgent) return std::nullopt;
    const auto train = Measure(packets, target);

    // Keep the cap through a run of short reports (one or two packets per
    // feedback on narrow links). It expires without fresh queue evidence.
    const auto initial = InitialLimit(target);
    const bool sending_keyframe = last_keyframe_.IsFinite() &&
        now >= last_keyframe_ && now - last_keyframe_ <= TimeDelta::Millis(120);
    if (refreshing && now < sample_until_ && sample_ < initial &&
        queue_delay > kLowQueue && !packets.empty() &&
        (packets.size() < 3 || (train && train->regular))) {
      // At low rates a full packet can take >5 ms to serialize. If every
      // report contains only one or two packets, Measure cannot update the
      // cap. While a keyframe fills the path, try one small increase per
      // 150 ms. Watch for another 200 ms when reports are sparse. A rise
      // relative to the previous queue can reveal overload well before
      // the absolute delay threshold, especially on a short link.
      // With reordering, one delayed receipt can inflate an entire short
      // report. Use a recent low delay only for this tentative step.
      const bool jitter = sample_ < target * 0.5 &&
          now - last_correction_ <= TimeDelta::Millis(500) &&
          now - last_low_queue_ <= TimeDelta::Millis(250);
      const auto delay = jitter ? std::min(low_queue_, queue_delay) : queue_delay;
      if (sample_ > before_step_ && now < next_step_ + TimeDelta::Millis(200) &&
          (delay > rollback_queue_ || packets.size() < reported)) {
        sample_ = before_step_;
        before_step_ = DataRate::PlusInfinity();
        next_step_ = now + TimeDelta::Millis(500);
      } else if (packets.size() < 3 && packets.size() == reported &&
                 now >= next_step_ && now >= pushback_until_ &&
                 sending_keyframe && delay <= TimeDelta::Millis(16) &&
                 sample_ < target * 0.85 &&
                 acknowledged && *acknowledged >= sample_ * 0.7 &&
                 std::all_of(packets.begin(), packets.end(), IsOrdinary)) {
        before_step_ = sample_;
        rollback_queue_ =
            std::min(TimeDelta::Millis(18), delay + TimeDelta::Millis(3));
        sample_ = std::min(initial, sample_ * 1.15);
        next_step_ = now + TimeDelta::Millis(150);
      }
      constrained_until_ = now + TimeDelta::Millis(500);
      refresh_until_ = std::max(refresh_until_, constrained_until_);
      sample_until_ = constrained_until_;
    }

    if (!train) return std::nullopt;
    const bool spaced = train->spaced && train->received >= TimeDelta::Millis(9);
    // After an idle desktop starts moving, the ACK window still includes
    // idle time. Save the observed serialization rate of a complete train
    // briefly while AIMD confirms overuse. Never infer it from a probe,
    // compressed ACKs, missing packets or a single long gap.
    if (train->spaced && train->regular && train->growing &&
        packets.size() == reported && train->received >= TimeDelta::Millis(12) &&
        train->rate < target * 0.75) {
      train_rate_ = train->rate;
      train_until_ = now + TimeDelta::Millis(550);
    }
    if (urgent && spaced && (heavy_loss || (train->regular && train->growing))) {
      // With >=40% loss a gap may contain several missing packets. Allow
      // temporary pushback only if even the fastest pair is too slow. Such
      // irregular samples must never drive the persistent AIMD estimate.
      DataRate rate = train->rate;
      if (!train->regular) {
        for (size_t i = 1; i < packets.size(); ++i) {
          const auto gap = packets[i].receive_time - packets[i - 1].receive_time;
          rate = std::max(rate, packets[i].sent_packet.size / gap);
        }
      }
      if (rate < target * 0.8) {
        pushback_ = std::max(minimum, rate * 1.05);
        pushback_until_ = now + TimeDelta::Millis(heavy_loss ? 750 : 250);
      }
    }
    if (!refreshing) return std::nullopt;

    const bool constrained = now < constrained_until_;
    std::optional<DataRate> capacity;
    if (constrained && spaced && train->regular && sending_keyframe &&
        now < sample_until_ &&
        queue_delay >= TimeDelta::Millis(9) && sample_ < target * 0.5 &&
        train->rate < target * 0.5) {
      capacity = ConfirmOveruse(now, train->rate, acknowledged, target);
    }

    // Allow one extra packet of serialization time at ~1 Mbps during
    // recovery. ACK compression cannot raise the measured send rate.
    const bool drained =
        packets.size() == reported &&
        queue_delay <= (constrained ? TimeDelta::Millis(13) : kLowQueue);
    DataRate limit;
    if (train->growing && train->regular) {
      limit = train->rate;
    } else if (drained && !train->growing &&
               train->sent >= TimeDelta::Millis(5)) {
      limit = std::max(initial, train->throughput * 2);
    } else if (constrained && train->regular &&
               train->sent >= TimeDelta::Millis(5) &&
               train->received >= TimeDelta::Millis(8)) {
      limit = train->throughput * 1.1;
    } else {
      return capacity;
    }
    if (constrained && now < sample_until_) {
      limit = std::min(limit, drained ? sample_ * 1.2 : sample_);
    } else if (limit < initial) {
      constrained_until_ = now + TimeDelta::Millis(300);
    }
    // Do not silently ramp the sample above the active pushback limit.
    // Releasing the latter would otherwise cause a burst at the stale rate.
    limit = std::min(limit, PushbackLimit(now));
    if (limit < sample_ && train->growing) {
      next_step_ = now + TimeDelta::Millis(120);
      before_step_ = DataRate::PlusInfinity();
    }
    sample_ = std::max(minimum, limit);
    sample_drained_ = drained && !train->growing && !constrained;
    sample_until_ = now + TimeDelta::Millis(400);
    if (sample_ < target * 1.2)
      refresh_until_ = std::max(refresh_until_, sample_until_);
    return capacity;
  }

 private:
  struct DeliveryWindow {
    Timestamp start = Timestamp::MinusInfinity();
    Timestamp last = Timestamp::MinusInfinity();
    size_t reported = 0;
    size_t received = 0;
    DataSize bytes = DataSize::Zero();
  };

  // A sudden capacity drop can leave only one or two receipts per report,
  // too few to measure packet spacing. While the queue stays elevated,
  // limit the next burst using bytes delivered across reports. Before loss
  // is visible, require both excess in-flight data and a larger shortfall.
  // Never feed this estimate directly to AIMD.
  void CheckDeliveryWindow(Timestamp now, const std::vector<PacketResult>& packets,
                           size_t reported, DataRate target, DataRate minimum,
                           bool excess_in_flight) {
    if (std::any_of(packets.begin(), packets.end(), [](const PacketResult& p) {
          return p.sent_packet.pacing_info.probe_cluster_id !=
                 PacedPacketInfo::kNotAProbe;
        })) {
      window_ = {};
      return;
    }
    if (now < window_.last || now - window_.last > TimeDelta::Millis(150) ||
        now - window_.start > TimeDelta::Millis(275)) {
      window_ = {};
      if (!excess_in_flight && (reported < 6 || packets.size() * 5 > reported * 3))
        return;
      window_.start = now;
    } else {
      // The first feedback marks the start of the measurement interval.
      for (const auto& p : packets) window_.bytes += p.sent_packet.size;
    }
    window_.last = now;
    window_.reported += reported;
    window_.received += packets.size();
    const auto elapsed = now - window_.start;
    const bool heavy_loss = window_.reported >= 20 &&
                            window_.received * 5 <= window_.reported * 3;
    if (elapsed < TimeDelta::Millis(50) || (!heavy_loss && !excess_in_flight) ||
        window_.bytes < DataSize::Bytes(1700))
      return;
    const auto rate = window_.bytes / elapsed;
    if (rate >= target * (heavy_loss ? 0.7 : 0.45)) return;
    pushback_ = std::min(PushbackLimit(now),
                         std::max({minimum, target * 0.05, rate * 1.2}));
    pushback_until_ = now + TimeDelta::Millis(heavy_loss ? 400 : 250);
  }

  struct Train {
    DataRate rate;
    DataRate throughput;
    TimeDelta sent;
    TimeDelta received;
    bool regular;
    bool spaced;
    bool growing;
  };

  static DataRate InitialLimit(DataRate target) {
    // Keep the refresh/keyframe pacing headroom relative to the current
    // target instead of capping it at an absolute 6 Mbps. A fixed ceiling
    // falls below a 4K desktop's own bitrate and re-creates the pacer queue
    // spikes this limiter exists to prevent.
    return target * 1.5;
  }

  static bool IsOrdinary(const PacketResult& packet) {
    const auto& sent = packet.sent_packet;
    return sent.pacing_info.probe_cluster_id == PacedPacketInfo::kNotAProbe &&
           !packet.previously_reported_lost && sent.send_time.IsFinite() &&
           packet.receive_time.IsFinite();
  }

  static std::optional<Train> Measure(const std::vector<PacketResult>& packets,
                                      DataRate target) {
    if (packets.size() < 3) return std::nullopt;
    DataSize bytes = DataSize::Zero();
    bool spaced = true;
    const PacketResult* previous = nullptr;
    for (const auto& p : packets) {
      const auto& sent = p.sent_packet;
      if (!IsOrdinary(p)) return std::nullopt;
      if (previous) {
        if (sent.send_time < previous->sent_packet.send_time ||
            p.receive_time < previous->receive_time)
          return std::nullopt;
        const auto gap = p.receive_time - previous->receive_time;
        if (gap.IsZero() || gap * target < sent.size * 0.8) spaced = false;
        // The measured interval starts at the end of the first packet.
        bytes += sent.size;
      }
      previous = &p;
    }
    const auto& first = packets.front();
    const auto& last = packets.back();
    const auto received = last.receive_time - first.receive_time;
    const auto sent = last.sent_packet.send_time - first.sent_packet.send_time;
    if (bytes < DataSize::Bytes(1760) || received < TimeDelta::Millis(6))
      return std::nullopt;
    const auto rate = bytes / received;
    // A single long gap can make a fast but jittery path look saturated.
    // Only lower a limit if the gaps resemble serialization at this rate.
    // Allow for the ~1 ms resolution of each RTCP arrival offset.
    bool regular = !rate.IsZero();
    for (size_t i = 1; regular && i < packets.size(); ++i) {
      const auto gap = packets[i].receive_time - packets[i - 1].receive_time;
      const auto expected = packets[i].sent_packet.size / rate;
      regular = (gap - expected).Abs() <= TimeDelta::Millis(2);
    }
    const bool growing =
        received > sent + TimeDelta::Millis(3) && received > sent * 1.1;
    return Train{rate,    bytes / std::max(sent, received),
                 sent,    received,
                 regular, spaced,
                 growing};
  }

  std::optional<DataRate> ConfirmOveruse(Timestamp now, DataRate rate,
                                         std::optional<DataRate> acknowledged,
                                         DataRate target) {
    if (now < last_limited_ || now - last_limited_ > TimeDelta::Millis(110) ||
        rate < peak_rate_ * 0.7 || peak_rate_ < rate * 0.7) {
      limited_since_ = now;
      peak_rate_ = DataRate::Zero();
      samples_ = 0;
    }
    last_limited_ = now;
    peak_rate_ = std::max(peak_rate_, rate);
    ++samples_;
    if (samples_ < 3 || now - limited_since_ < TimeDelta::Millis(100) ||
        !acknowledged || std::max(peak_rate_, *acknowledged) >= target * 0.5)
      return std::nullopt;
    last_limited_ = Timestamp::MinusInfinity();
    return std::max(peak_rate_, *acknowledged);
  }

  DeliveryWindow window_;
  DataRate train_rate_ = DataRate::Zero();
  Timestamp train_until_ = Timestamp::MinusInfinity();
  Timestamp last_correction_ = Timestamp::MinusInfinity();
  Timestamp last_drained_ = Timestamp::MinusInfinity();
  Timestamp last_low_queue_ = Timestamp::MinusInfinity();
  TimeDelta low_queue_ = TimeDelta::PlusInfinity();
  Timestamp refresh_until_ = Timestamp::MinusInfinity();
  Timestamp last_keyframe_ = Timestamp::MinusInfinity();
  Timestamp constrained_until_ = Timestamp::MinusInfinity();
  Timestamp sample_until_ = Timestamp::MinusInfinity();
  Timestamp pushback_until_ = Timestamp::MinusInfinity();
  DataRate sample_ = DataRate::PlusInfinity();
  bool sample_drained_ = false;
  DataRate pushback_ = DataRate::PlusInfinity();
  Timestamp next_step_ = Timestamp::MinusInfinity();
  TimeDelta rollback_queue_ = TimeDelta::PlusInfinity();
  DataRate before_step_ = DataRate::PlusInfinity();
  Timestamp limited_since_ = Timestamp::MinusInfinity();
  Timestamp last_limited_ = Timestamp::MinusInfinity();
  DataRate peak_rate_ = DataRate::Zero();
  int samples_ = 0;
};

}  // namespace minirtc::webrtc

#endif
