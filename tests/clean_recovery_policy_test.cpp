#include "qos/clean_recovery_policy.h"
#include <iostream>

int main() {
  using namespace minirtc;
  CleanRecoveryInput s{true,false,true,false,true,false,300000,2500000,4500000,10000,0,2000};
  bool ok = true;
  auto check = [&](bool pass, const char* message) {
    if (!pass) std::cerr << "FAIL: " << message << "\n";
    ok &= pass;
  };
  check(CleanRecoveryProbeBps(s) == 450000, "clean direct recovery gets measured 1.5x step after 2 seconds");
  auto relay=s; relay.relay_path=true; relay.millis_since_probe=3000;
  check(CleanRecoveryProbeBps(relay)==450000, "clean relay gets bounded recovery after 3 seconds");
  auto alr=s; alr.in_alr=true; check(CleanRecoveryProbeBps(alr)==450000, "clean sparse ALR can recover, not only saturated screen");
  auto bad=s; bad.clean_feedback=false; check(CleanRecoveryProbeBps(bad)==0, "missing clean feedback stops rapid recovery");
  bad=s; bad.delay_normal=false; check(CleanRecoveryProbeBps(bad)==0, "underuse/overuse never bypasses congestion");
  bad=relay; bad.recovering_probe_risk=true; check(CleanRecoveryProbeBps(bad)==0, "preserve relay backoff after real failed probe");
  bad=s; bad.video_started=false; check(CleanRecoveryProbeBps(bad)==0, "paused or no video not probed");
  bad=s; bad.millis_since_probe=1999; check(CleanRecoveryProbeBps(bad)==0, "direct minimum interval enforced");
  bad=relay; bad.millis_since_probe=2999; check(CleanRecoveryProbeBps(bad)==0, "relay minimum interval enforced");
  auto capped=s; capped.allocation_cap_bps=400000; check(CleanRecoveryProbeBps(capped)==400000, "never exceed app allocation cap");
  auto prior=s; prior.current_bps=3000000; check(CleanRecoveryProbeBps(prior)==4500000, "recover toward recent previously measured rate above start");
  prior.millis_since_drop=65000; check(CleanRecoveryProbeBps(prior)==0, "ignore stale pre-drop estimate");
  auto zero=s; zero.current_bps=0; check(CleanRecoveryProbeBps(zero)==0, "never probe from absent estimate");
  if(ok) std::cout << "13 clean recovery checks passed\n";
  return ok ? 0 : 1;
}
