// Build with C++17, spdlog headers and SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_OFF.
// Include src/{transport,common,log,rtcp,rtcp/rtcp_packet,rtcp/rtp_feedback}.
// Link fir.cpp, rtp_feedback.cpp, rtcp_packet.cpp and rtcp_common_header.cpp.
#include "fir_request_filter.h"

#include <iostream>

#include "fir.h"

namespace {
using minirtc::FirRequestFilter;
using minirtc::webrtc::rtcp::Fir;

bool CappedWindow() {
  FirRequestFilter filter;
  // No capture or timer ticks are required, including at idle frame rates.
  return filter.Accept(1, 2, 0, 0, 100, 150) &&
         !filter.Accept(1, 2, 0, 0, 100, 150) &&
         !filter.Accept(1, 2, 0, 0, 349, 150) &&
         filter.Accept(1, 2, 0, 0, 350, 150) &&
         filter.Accept(1, 2, 0, 0, 1350, 150);
}

bool RttBound() {
  FirRequestFilter filter;
  // The exact two-RTT boundary admits a retry, even on a low-latency LAN.
  if (!filter.Accept(1, 2, 0, 0, 100, 3) ||
      filter.Accept(1, 2, 0, 0, 105, 3) ||
      !filter.Accept(1, 2, 0, 0, 106, 3))
    return false;

  // A sudden RTT drop takes effect immediately. An increase cannot undo it.
  if (!filter.Accept(1, 2, 1, 0, 200, 120) ||
      filter.Accept(1, 2, 1, 0, 219, 10) ||
      !filter.Accept(1, 2, 1, 0, 220, 120) ||
      !filter.Accept(1, 2, 1, 0, 222, 1))
    return false;

  // With no usable estimate, do not suppress even within the same tick.
  return filter.Accept(1, 2, 1, 0, 222, 0) &&
         filter.Accept(1, 2, 1, 0, 222, 0) &&
         filter.Accept(1, 2, 1, 0, 222, 100) &&
         filter.Accept(1, 2, 1, 0, 223, -1) &&
         filter.Accept(1, 2, 1, 0, 224, 100);
}

bool NewCommands() {
  FirRequestFilter filter;
  // New loss reports, sequence wrap and a different requesting peer.
  return filter.Accept(1, 2, 254, 0, 10, 150) &&
         filter.Accept(1, 2, 255, 0, 11, 150) &&
         filter.Accept(1, 2, 0, 0, 12, 150) &&
         filter.Accept(3, 2, 0, 0, 12, 150) &&
         filter.Accept(3, 4, 0, 0, 12, 150) &&
         !filter.Accept(3, 4, 0, 0, 13, 150);
}

bool Recovery() {
  FirRequestFilter filter;
  // Invalidation of an encoder reference or cancellation on pause changes
  // the generation. Reusing an SSRC after stream recreation is also safe.
  return filter.Accept(1, 2, 7, 0, 200, 150) &&
         filter.Accept(1, 2, 7, 1, 201, 150) &&
         !filter.Accept(1, 2, 7, 1, 202, 150) &&
         filter.Accept(1, 2, 7, 1, 100, 150) &&
         FirRequestFilter{}.Accept(1, 2, 7, 1, 100, 150) &&
         filter.Accept(0, 2, 7, 1, 101, 150) &&
         filter.Accept(0, 2, 7, 1, 101, 150) &&
         filter.Accept(1, 0, 7, 1, 101, 150) &&
         filter.Accept(1, 0, 7, 1, 101, 150);
}

bool MultipleEntries() {
  Fir outgoing;
  outgoing.SetSenderSsrc(42);
  outgoing.AddRequestTo(100, 9);
  outgoing.AddRequestTo(200, 9);
  outgoing.AddRequestTo(100, 9);
  outgoing.AddRequestTo(100, 10);
  uint8_t packet[64] = {};
  size_t size = 0;
  if (!outgoing.Create(packet, &size, sizeof(packet), nullptr)) return false;

  minirtc::RtcpCommonHeader header;
  Fir incoming;
  if (!header.Parse(packet, size) || !incoming.Parse(header) ||
      incoming.sender_ssrc() != 42 || incoming.requests().size() != 4)
    return false;

  FirRequestFilter first, second;
  const bool expected[] = {true, true, false, true};
  size_t index = 0;
  for (const auto& request : incoming.requests()) {
    auto& filter = request.ssrc == 100 ? first : second;
    if (filter.Accept(incoming.sender_ssrc(), request.ssrc, request.seq_nr,
                      0, 10, 150) != expected[index++])
      return false;
  }
  return !second.Accept(42, 200, 9, 0, 11, 150);
}
}  // namespace

int main() {
  const bool window = CappedWindow();
  const bool rtt = RttBound();
  const bool commands = NewCommands();
  const bool recovery = Recovery();
  const bool entries = MultipleEntries();
  std::cout << "window=" << window << " rtt=" << rtt << " commands=" << commands
            << " recovery=" << recovery << " entries=" << entries << '\n';
  return window && rtt && commands && recovery && entries ? 0 : 1;
}
