#include "bitrate_allocator.h"

#include <algorithm>

namespace minirtc {

int64_t BitrateAllocator::VideoBudget(int64_t target_bps,
                                      int64_t audio_reserve_bps,
                                      int64_t other_bps, int video_limit_bps) {
  if (target_bps <= 0) return 0;
  // Keep short control bursts from consuming the entire next video budget.
  const int64_t reserved = std::max(
      {int64_t{0}, audio_reserve_bps, std::min(other_bps, target_bps / 2)});
  const int64_t video = std::max<int64_t>(0, target_bps - reserved);
  return video_limit_bps > 0 ? std::min<int64_t>(video, video_limit_bps)
                             : video;
}

int64_t BitrateAllocator::PacerBudget::Apply(int64_t now_ms, int64_t video_bps,
                                             int64_t paced_bps, bool backlogged,
                                             bool queue_pressure) {
  if (video_bps <= 0 || paced_bps <= 0 || now_ms < last_change_ms_) {
    *this = {};
    return video_bps;
  }
  // Leave room to drain the queue. Once it clears, keep respecting the
  // pacer ceiling until the limiter releases it. Ramp up on elapsed time,
  // independently of the frequency of transport feedback.
  if (!queue_pressure) pressure_since_ms_ = -1;
  else if (pressure_since_ms_ < 0 || now_ms < pressure_since_ms_)
    pressure_since_ms_ = now_ms;
  const bool sustained = queue_pressure && now_ms - pressure_since_ms_ >= 75;
  if (!backlogged && !sustained && !limit_bps_) return video_bps;
  int64_t ceiling = backlogged ? std::max<int64_t>(1, paced_bps * 9 / 10)
                               : paced_bps;
  // Give a persistent delta backlog room to drain before admission stops.
  // Take the tighter ceiling once, even if CWND is also pushing back.
  if (sustained)
    ceiling = std::min(ceiling, std::max<int64_t>(1, video_bps * 4 / 5));
  if (!limit_bps_ || ceiling < limit_bps_) {
    limit_bps_ = ceiling;
    last_change_ms_ = now_ms;
  } else if (now_ms - last_change_ms_ >= 100 && ceiling > limit_bps_) {
    limit_bps_ = std::min(ceiling, limit_bps_ + std::max<int64_t>(1, limit_bps_ / 4));
    last_change_ms_ = now_ms;
  }
  if (limit_bps_ >= video_bps) {
    *this = {};
    return video_bps;
  }
  allocated_fraction_ = double(limit_bps_) / video_bps;
  return limit_bps_;
}

double BitrateAllocator::PacerBudget::RemainingPushback(double reduction) const {
  // A delivery-rate cut can feed both the pacer and CWND pushback. Only
  // apply the part that has not already been removed from the wire budget.
  if (allocated_fraction_ >= 1) return reduction;
  return std::max(0.0, 1.0 - (1.0 - reduction) / allocated_fraction_);
}

void BitrateAllocator::Allocate(int64_t budget_bps,
                                std::vector<Stream*>& streams) {
  int64_t remaining =
      std::clamp<int64_t>(budget_bps, 0, std::numeric_limits<int>::max());
  const auto weight = [](const Stream* s) { return std::max(1, s->weight); };
  const auto minimum = [](const Stream* s) {
    return std::clamp(s->min_bps, 0, std::max(0, s->max_bps));
  };
  const auto admission = [&](const Stream* s) -> int64_t {
    const int64_t rate = minimum(s);
    if (!s->paused || !rate) return rate;
    // As in WebRTC, require extra headroom only when restarting. The
    // transport has already included protection in the wire minimum.
    return std::min<int64_t>(s->max_bps, rate + std::max<int64_t>(20000, rate / 10));
  };

  int64_t required = 0;
  for (const auto* s : streams) required += admission(s);
  if (remaining < required) {
    // Keep running displays first. The caller supplies a stable channel
    // order for equal priorities, including simultaneous cold starts.
    std::stable_sort(streams.begin(), streams.end(), [&](const Stream* a, const Stream* b) {
      if ((a->allocated_bps > 0) != (b->allocated_bps > 0))
        return a->allocated_bps > 0;
      return weight(a) > weight(b);
    });
  }

  int64_t total_weight = 0;
  for (auto* s : streams) {
    const int64_t cost = admission(s);
    s->allocated_bps = 0;
    s->paused = s->max_bps <= 0 || cost > remaining;
    if (s->paused) continue;
    s->allocated_bps = static_cast<int>(cost);
    remaining -= cost;
    total_weight += weight(s);
  }
  // A constrained connection must still be able to send a refresh. Never
  // exceed the transport estimate, even if no minimum is affordable.
  if (!total_weight && remaining) {
    for (auto* s : streams) {
      if (s->max_bps <= 0) continue;
      s->paused = false;
      s->allocated_bps = static_cast<int>(std::min<int64_t>(s->max_bps, remaining));
      return;
    }
  }
  // Fill the streams with the least headroom per unit of weight first.
  // After a cap is reached, its unused share goes to the remaining streams.
  if (!remaining) return;
  const auto capacity = [](const Stream* s) -> int64_t {
    return std::max(0, s->max_bps) - s->allocated_bps;
  };
  std::sort(streams.begin(), streams.end(),
            [&](const Stream* a, const Stream* b) {
              return capacity(a) * weight(b) < capacity(b) * weight(a);
            });
  for (auto* stream : streams) {
    if (stream->paused) continue;
    const int64_t extra =
        std::min(capacity(stream), remaining * weight(stream) / total_weight);
    stream->allocated_bps += static_cast<int>(extra);
    remaining -= extra;
    total_weight -= weight(stream);
  }
}

}  // namespace minirtc
