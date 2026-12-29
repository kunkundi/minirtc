#include "media/resolution_adapter/video_adaptation_policy.h"
#include "transport/encoder_bitrate_adjuster.h"
#include <iostream>

int main() {
  using namespace minirtc;
  using P = VideoAdaptationPolicy;
  bool ok = true;
  int checks = 0;
  auto check = [&](bool pass, const char* message) {
    ++checks;
    if (!pass) std::cerr << "FAIL: " << message << "\n";
    ok &= pass;
  };
  check(P::AllowMeasuredDeltaCadence(true, false, true, true),
        "balanced screen on healthy transport may use measured delta budget");
  check(P::AllowMeasuredDeltaCadence(true, true, false, true),
        "existing detail priority keeps measured delta budget");
  check(!P::AllowMeasuredDeltaCadence(true, false, true, false),
        "real queue or loss withdraws balanced delta allowance");
  check(!P::AllowMeasuredDeltaCadence(false, false, true, true),
        "camera is not treated as desktop");
  check(!P::AllowMeasuredDeltaCadence(true, false, false, true),
        "frame priority is unchanged");
  check(!P::IsBandwidthMappingStable(3999, 1000, true),
        "quiet no-loss screen cut waits for additional confirmation");
  check(P::IsBandwidthMappingStable(5000, 1000, true),
        "persistent low budget can still lower resolution");
  check(P::IsBandwidthMappingStable(3000, 1000, false),
        "real pressure and existing upgrade timing keep two-second confirmation");
  check(!P::IsBandwidthMappingStable(2999, 1000, false),
        "ordinary confirmation still rejects one observation");
  check(!P::IsBandwidthMappingStable(999, 1000, true),
        "invalid sample time cannot confirm a reduction");
  EncoderBitrateAdjuster encoder;
  encoder.SetTargetRate(2000000, 60, 1000);
  for (int i = 0; i < 16; ++i) encoder.OnEncodedFrame(1900, false, 1000+i*33);
  check(encoder.DeltaFrameRateForBudget(1500, 2000000) >= 60,
        "small measured desktop deltas really fit 60 fps");
  encoder.OnEncodedFrame(40000, false, 1530);
  check(encoder.DeltaFrameRateForBudget(1530, 2000000) < 30,
        "large mutation immediately withdraws bonus cadence");
  check(encoder.DeltaFrameRateForBudget(2100, 2000000) == 0,
        "stale data cannot authorize high cadence");
  if (ok) std::cout << checks << " balanced QoS checks passed\n";
  return ok ? 0 : 1;
}