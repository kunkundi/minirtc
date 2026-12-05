#ifndef _TURN_LATENCY_PROBE_H_
#define _TURN_LATENCY_PROBE_H_

#include <vector>

#include "ice_server_config.h"

namespace minirtc {

inline constexpr int kTurnUnreachable = -1;

// Orders relays fastest first. Unreachable relays go last, TCP pays a fixed
// penalty for head-of-line blocking, and ties keep the signaling order.
// latencies_ms[i] belongs to endpoints[i]; kTurnUnreachable means no reply.
std::vector<IceServerEndpoint> OrderTurnServersByLatency(
    const std::vector<IceServerEndpoint>& endpoints,
    const std::vector<int>& latencies_ms);

// Measures every resolved relay in parallel with a STUN Binding round trip
// (over UDP or TCP) within a short deadline, reusing recent results, and
// returns the relays fastest first. Hosts must already be numeric addresses.
std::vector<IceServerEndpoint> RankTurnServerEndpoints(
    const std::vector<IceServerEndpoint>& endpoints);

}  // namespace minirtc

#endif
