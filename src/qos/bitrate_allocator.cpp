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
