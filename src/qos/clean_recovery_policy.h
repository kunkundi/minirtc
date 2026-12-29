#pragma once
#include <algorithm>
#include <cstdint>

namespace minirtc {
struct CleanRecoveryInput {
  bool clean_feedback;
  bool relay_path;
  bool video_started;
  bool in_alr;
  bool delay_normal;
  bool recovering_probe_risk;
  int64_t current_bps;
  int64_t starting_bps;
  int64_t recent_pre_drop_bps;
  int64_t millis_since_drop;
  int64_t allocation_cap_bps;
  int64_t millis_since_probe;
};

// Only propose one bounded measurement after fresh, loss-free, low-delay
// feedback. Never overwrite the estimator or bypass existing probe-risk gates.
inline constexpr int64_t CleanRecoveryProbeBps(const CleanRecoveryInput& s) {
  if (!s.clean_feedback || !s.video_started || !s.delay_normal ||
      s.recovering_probe_risk || s.current_bps <= 0 ||
      s.millis_since_probe < (s.relay_path ? 3000 : 2000)) return 0;
  // Recent pre-drop capacity is a probe ceiling, NOT a guaranteed media rate.
  int64_t ceiling = s.starting_bps;
  if (s.millis_since_drop >= 0 && s.millis_since_drop <= 60000)
    ceiling = std::max(ceiling, s.recent_pre_drop_bps);
  if (s.allocation_cap_bps > 0) ceiling = std::min(ceiling, s.allocation_cap_bps);
  if (ceiling <= s.current_bps) return 0;
  return s.current_bps + std::min(s.current_bps / 2, ceiling - s.current_bps);
}
}  // namespace minirtc