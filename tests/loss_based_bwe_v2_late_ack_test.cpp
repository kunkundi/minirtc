// Build with C++17 and -DSPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_OFF. Include
// src/common, src/qos, src/log and the spdlog headers. Link loss_based_bwe_v2.cc,
// src/common/api/transport/network_types.cc and src/common/api/units/*.cc.
#include "loss_based_bwe_v2.h"

#include <iostream>

namespace minirtc {
namespace webrtc {
namespace {

PacketResult Packet(int id, int ms, int bytes, bool lost, bool late = false) {
  PacketResult p;
  p.sent_packet.sequence_number = id;
  p.sent_packet.send_time = Timestamp::Millis(ms);
  p.sent_packet.size = DataSize::Bytes(bytes);
  p.previously_reported_lost = late;
  // An ACK without a usable arrival timestamp is still a receipt.
  if (!lost) p.receive_time = late ? Timestamp::MinusInfinity()
                                   : Timestamp::Millis(ms + 20);
  return p;
}

}  // namespace

struct LossBasedBweV2TestPeer {
  static bool CompletedWindow() {
    LossBasedBweV2 bwe;
    if (!bwe.PushBackObservation({Packet(1, 0, 900, true),
                                  Packet(2, 100, 300, true),
                                  Packet(3, 300, 800, false)}))
      return false;
    const auto& first = bwe.observations_[0];
    const auto rate = first.sending_rate;
    const auto bound = bwe.cached_instant_upper_bound_;
    const auto loss = bwe.average_reported_loss_ratio_;
    const auto ack = Packet(1, 0, 900, false, true);
    if (bwe.PushBackObservation({ack, ack})) return false;
    return first.num_packets == 3 && first.num_received_packets == 2 &&
           first.num_lost_packets == 1 && first.lost_size.bytes() == 300 &&
           first.size.bytes() == 2000 && first.sending_rate == rate &&
           bwe.average_reported_loss_ratio_ < loss &&
           bwe.cached_instant_upper_bound_ > bound &&
           bwe.num_observations_ == 1 && bwe.partial_observation_.num_packets == 0;
  }

  static bool PartialAndMixed() {
    LossBasedBweV2 bwe;
    if (bwe.PushBackObservation({Packet(1, 0, 500, true)})) return false;
    if (!bwe.PushBackObservation({Packet(1, 0, 500, false, true),
                                  Packet(2, 300, 700, true)}))
      return false;
    if (bwe.observations_[0].lost_size.bytes() != 700) return false;
    if (!bwe.PushBackObservation({Packet(2, 300, 700, false, true),
                                  Packet(3, 600, 600, true)}))
      return false;
    const auto& first = bwe.observations_[0];
    const auto& second = bwe.observations_[1];
    return first.num_lost_packets == 0 && first.num_received_packets == 2 &&
           first.size.bytes() == 1200 && second.num_packets == 1 &&
           second.num_lost_packets == 1 && second.lost_size.bytes() == 600;
  }

  static bool MultipleWindows() {
    LossBasedBweV2 bwe;
    if (!bwe.PushBackObservation({Packet(1, 0, 700, true),
                                  Packet(2, 300, 600, false)}) ||
        !bwe.PushBackObservation({Packet(3, 600, 500, true)}))
      return false;
    if (bwe.PushBackObservation({Packet(3, 600, 500, false, true),
                                 Packet(1, 0, 700, false, true),
                                 Packet(4, 650, 400, true)}))
      return false;
    return bwe.num_observations_ == 2 && bwe.average_reported_loss_ratio_ == 0 &&
           bwe.observations_[0].num_received_packets == 2 &&
           bwe.observations_[1].num_received_packets == 1 &&
           bwe.partial_observation_.num_packets == 1 &&
           bwe.partial_observation_.lost_packets.count(4) == 1;
  }

  static bool EvictedWindow() {
    LossBasedBweV2 bwe;
    if (!bwe.PushBackObservation({Packet(1, 0, 400, true),
                                  Packet(2, 300, 600, false)}))
      return false;
    for (int i = 1; i <= bwe.config_.observation_window_size; ++i) {
      if (!bwe.PushBackObservation({Packet(i + 2, (i + 1) * 300, 800, true)}))
        return false;
    }
    if (bwe.PushBackObservation({Packet(1, 0, 400, false, true)})) return false;
    return bwe.observations_[0].num_lost_packets == 1 &&
           bwe.observations_[0].lost_size.bytes() == 800 &&
           bwe.partial_observation_.num_packets == 0;
  }
};

}  // namespace webrtc
}  // namespace minirtc

int main() {
  using Test = minirtc::webrtc::LossBasedBweV2TestPeer;
  const bool completed = Test::CompletedWindow();
  const bool mixed = Test::PartialAndMixed();
  const bool multiple = Test::MultipleWindows();
  const bool evicted = Test::EvictedWindow();
  std::cout << "completed=" << completed << " mixed=" << mixed
            << " multiple=" << multiple << " evicted=" << evicted << '\n';
  return completed && mixed && multiple && evicted ? 0 : 1;
}
