/*
 *  Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_CONGESTION_CONTROLLER_RTP_TRANSPORT_FEEDBACK_ADAPTER_H_
#define MODULES_CONGESTION_CONTROLLER_RTP_TRANSPORT_FEEDBACK_ADAPTER_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

#include "api/transport/network_types.h"
#include "api/units/data_size.h"
#include "api/units/timestamp.h"
#include "congestion_control_feedback.h"
#include "rtc_base/network/sent_packet.h"
#include "rtc_base/network_route.h"
#include "rtc_base/numerics/sequence_number_unwrapper.h"
#include "rtp_packet_to_send.h"
#include "fec_adaptation_controller.h"

namespace minirtc {
namespace webrtc {

struct PacketFeedback {
  PacketFeedback() = default;
  // Time corresponding to when this object was created.
  Timestamp creation_time = Timestamp::MinusInfinity();
  SentPacket sent;
  // Time corresponding to when the packet was received. Timestamped with the
  // receiver's clock. For unreceived packet, Timestamp::PlusInfinity() is
  // used.
  Timestamp receive_time = Timestamp::PlusInfinity();

  // The network route that this packet is associated with.
  rtc::NetworkRoute network_route;

  bool in_flight = false;
  bool reported_lost = false;
  std::optional<int64_t> video_transport_sequence;
  uint32_t ssrc = 0;
  uint16_t rtp_sequence_number = 0;
};

class InFlightBytesTracker {
 public:
  void AddInFlightPacketBytes(const PacketFeedback& packet);
  void RemoveInFlightPacketBytes(const PacketFeedback& packet);
  DataSize GetOutstandingData(const rtc::NetworkRoute& network_route) const;

 private:
  struct NetworkRouteComparator {
    bool operator()(const rtc::NetworkRoute& a,
                    const rtc::NetworkRoute& b) const;
  };
  std::map<rtc::NetworkRoute, DataSize, NetworkRouteComparator> in_flight_data_;
};

// TransportFeedbackAdapter converts RTCP feedback packets to RTCP agnostic per
// packet send/receive information.
// It supports rtcp::CongestionControlFeedback according to RFC 8888 and
// rtcp::TransportFeedback according to
// https://datatracker.ietf.org/doc/html/draft-holmer-rmcat-transport-wide-cc-extensions-01
class TransportFeedbackAdapter {
 public:
  TransportFeedbackAdapter();

  int64_t AddPacket(const RtpPacketToSend& packet,
                 const PacedPacketInfo& pacing_info, size_t overhead_bytes,
                 Timestamp creation_time);

  // Removes a packet registered before the transport reported a send failure.
  // Returns true when a matching history entry was removed.
  bool RemovePacket(const RtpPacketToSend& packet);

  std::optional<SentPacket> ProcessSentPacket(
      const rtc::SentPacket& sent_packet, Timestamp send_time);
  std::optional<SentPacket> ProcessSentPacket(const rtc::SentPacket& packet) {
    return ProcessSentPacket(packet, Timestamp::Millis(packet.send_time_ms));
  }

  using VideoAcks = std::map<uint32_t, std::vector<VideoPacketAck>>;
  std::optional<TransportPacketsFeedback> ProcessCongestionControlFeedback(
      const rtcp::CongestionControlFeedback& feedback,
      Timestamp feedback_receive_time, VideoAcks* video_acks = nullptr);

  // Each call denotes a newly selected ICE pair, including direct -> direct.
  uint64_t SetNetworkRoute(const rtc::NetworkRoute& network_route);

  DataSize GetOutstandingData() const;
  // A lost RTCP report must not hold the send window closed indefinitely.
  void ExpireInFlight(Timestamp now, TimeDelta rtt);

  void CommitFecSend(int64_t id) { fec_feedback_.Commit(id); }
  void RemoveFecSend(int64_t id) { fec_feedback_.Remove(id); }
  std::map<uint32_t, FecFeedbackSnapshot> FecFeedback(int64_t now_ms, int64_t rtt_ms) {
    return fec_feedback_.Snapshot(now_ms, rtt_ms);
  }
  void ResetFecFeedback() { fec_feedback_.Reset(); }

 private:
  struct SsrcAndRtpSequencenumber {
    uint32_t ssrc;
    uint16_t rtp_sequence_number;

    bool operator<(const SsrcAndRtpSequencenumber& other) const {
      return std::tie(ssrc, rtp_sequence_number) <
             std::tie(other.ssrc, other.rtp_sequence_number);
    }
  };

  struct RecentlyAcknowledgedPacket {
    SsrcAndRtpSequencenumber key;
    Timestamp acknowledgment_time = Timestamp::MinusInfinity();
    uint64_t generation = 0;
  };

  std::optional<PacketFeedback> RetrievePacketFeedback(
      int64_t transport_seq_num, bool received);
  std::optional<PacketFeedback> RetrievePacketFeedback(
      const SsrcAndRtpSequencenumber& key, bool received);
  std::optional<TransportPacketsFeedback> ToTransportFeedback(
      std::vector<PacketResult> packet_results, Timestamp feedback_receive_time,
      bool supports_ecn);
  void PruneRecentlyAcknowledgedPackets(Timestamp now);
  void RememberAcknowledgedPacket(const SsrcAndRtpSequencenumber& key,
                                  Timestamp acknowledgment_time);
  bool WasRecentlyAcknowledged(
      const SsrcAndRtpSequencenumber& key) const;

  DataSize pending_untracked_size_ = DataSize::Zero();
  Timestamp last_send_time_ = Timestamp::MinusInfinity();
  Timestamp last_untracked_send_time_ = Timestamp::MinusInfinity();
  RtpSequenceNumberUnwrapper seq_num_unwrapper_;

  void ReleaseInFlight(PacketFeedback& packet);
  struct OutstandingSend {
    Timestamp sent_at;
    int64_t sequence;
  };
  std::deque<OutstandingSend> outstanding_sends_;
  InFlightBytesTracker in_flight_;
  rtc::NetworkRoute network_route_;
  uint64_t route_id_ = 0;

  Timestamp current_offset_ = Timestamp::MinusInfinity();

  // `last_transport_feedback_base_time` is only used for transport feedback to
  // track base time.
  Timestamp last_transport_feedback_base_time_ = Timestamp::MinusInfinity();
  // Used by RFC 8888 congestion control feedback to track base time.
  std::optional<uint32_t> last_feedback_compact_ntp_time_;

  // Map SSRC and RTP sequence number to transport sequence number.
  std::map<SsrcAndRtpSequencenumber, int64_t /*transport_sequence_number*/>
      rtp_to_transport_sequence_number_;
  std::map<int64_t, PacketFeedback> history_;

  // RFC 8888 feedback can overlap when packets are reordered. Keep a bounded
  // record of packets already acknowledged so repeated feedback is not
  // mistaken for an expired or missing send-time history entry.
  std::map<SsrcAndRtpSequencenumber, uint64_t /*generation*/>
      recently_acknowledged_packets_;
  std::deque<RecentlyAcknowledgedPacket>
      recently_acknowledged_packets_in_order_;
  uint64_t acknowledgment_generation_ = 0;
  FecFeedbackTracker fec_feedback_;
};

}  // namespace webrtc
}  // namespace minirtc

#endif  // MODULES_CONGESTION_CONTROLLER_RTP_TRANSPORT_FEEDBACK_ADAPTER_H_
