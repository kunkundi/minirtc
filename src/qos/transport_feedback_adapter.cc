/*
 *  Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "transport_feedback_adapter.h"

#include <stdlib.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "api/ntp/ntp_time_util.h"
#include "api/transport/ecn_marking.h"
#include "api/units/time_delta.h"
#include "congestion_control_feedback.h"
#include "log.h"
#include "rtp_packet_to_send.h"

namespace minirtc {
namespace webrtc {

constexpr TimeDelta kSendTimeHistoryWindow = TimeDelta::Seconds(60);

void InFlightBytesTracker::AddInFlightPacketBytes(
    const PacketFeedback& packet) {
  auto it = in_flight_data_.find(packet.network_route);
  if (it != in_flight_data_.end()) {
    it->second += packet.sent.size;
  } else {
    in_flight_data_.insert({packet.network_route, packet.sent.size});
  }
}

void InFlightBytesTracker::RemoveInFlightPacketBytes(
    const PacketFeedback& packet) {
  if (packet.sent.send_time.IsInfinite()) return;
  auto it = in_flight_data_.find(packet.network_route);
  if (it != in_flight_data_.end()) {
    it->second -= packet.sent.size;
    if (it->second.IsZero()) in_flight_data_.erase(it);
  }
}

DataSize InFlightBytesTracker::GetOutstandingData(
    const rtc::NetworkRoute& network_route) const {
  auto it = in_flight_data_.find(network_route);
  if (it != in_flight_data_.end()) {
    return it->second;
  } else {
    return DataSize::Zero();
  }
}

// Comparator for consistent map with NetworkRoute as key.
bool InFlightBytesTracker::NetworkRouteComparator::operator()(
    const rtc::NetworkRoute& a, const rtc::NetworkRoute& b) const {
  if (a.local.network_id() != b.local.network_id())
    return a.local.network_id() < b.local.network_id();
  if (a.remote.network_id() != b.remote.network_id())
    return a.remote.network_id() < b.remote.network_id();

  if (a.local.adapter_id() != b.local.adapter_id())
    return a.local.adapter_id() < b.local.adapter_id();
  if (a.remote.adapter_id() != b.remote.adapter_id())
    return a.remote.adapter_id() < b.remote.adapter_id();

  if (a.local.uses_turn() != b.local.uses_turn())
    return a.local.uses_turn() < b.local.uses_turn();
  if (a.remote.uses_turn() != b.remote.uses_turn())
    return a.remote.uses_turn() < b.remote.uses_turn();

  return a.connected < b.connected;
}

TransportFeedbackAdapter::TransportFeedbackAdapter() = default;

int64_t TransportFeedbackAdapter::AddPacket(const RtpPacketToSend& packet_to_send,
                                         const PacedPacketInfo& pacing_info,
                                         size_t overhead_bytes,
                                         Timestamp creation_time) {
  if (!packet_to_send.transport_sequence_number().has_value()) {
    // Transport sequence number is required for per-packet feedback tracking.
    // If missing, do not insert into history (using a fake value like 0 would
    // corrupt state and break BWE/in-flight tracking).
    LOG_WARN(
        "AddPacket called without transport_sequence_number (ssrc={}, "
        "rtp_seq={}). "
        "Packet will not be tracked for feedback.",
        packet_to_send.Ssrc(), packet_to_send.SequenceNumber());
    return -1;
  }

  PruneRecentlyAcknowledgedPackets(creation_time);

  PacketFeedback feedback;

  feedback.creation_time = creation_time;
  feedback.sent.route_id = route_id_;
  // Note, if transport sequence number header extension is used, transport
  // sequence numbers are wrapped to 16 bit. See
  // RtpSenderEgress::CompleteSendPacket.
  feedback.sent.sequence_number =
      seq_num_unwrapper_.Unwrap(*packet_to_send.transport_sequence_number());
  feedback.sent.size = DataSize::Bytes(packet_to_send.size() + overhead_bytes);
  feedback.sent.audio =
      packet_to_send.packet_type() == RtpPacketMediaType::kAudio;
  feedback.sent.probe_padding =
      packet_to_send.packet_type() == RtpPacketMediaType::kPadding &&
      pacing_info.probe_cluster_id != PacedPacketInfo::kNotAProbe;
  feedback.network_route = network_route_;
  feedback.sent.pacing_info = pacing_info;
  feedback.ssrc = packet_to_send.Ssrc();
  feedback.rtp_sequence_number = packet_to_send.SequenceNumber();
  if (packet_to_send.packet_type() == RtpPacketMediaType::kVideo)
    feedback.video_transport_sequence = packet_to_send.transport_sequence_number();

  while (!history_.empty() &&
         creation_time - history_.begin()->second.creation_time >
             kSendTimeHistoryWindow) {
    ReleaseInFlight(history_.begin()->second);
    const PacketFeedback& packet = history_.begin()->second;
    rtp_to_transport_sequence_number_.erase(
        {packet.ssrc, packet.rtp_sequence_number});
    history_.erase(history_.begin());
  }
  // Note that it can happen that the same SSRC and sequence number is sent
  // again. e.g, audio retransmission.
  // A new send reusing the same RTP key must not be classified as duplicate
  // feedback for the previous send.
  // A previous cycle of this 16-bit RTP key can still be retained as lost.
  RemovePacket(packet_to_send);
  recently_acknowledged_packets_.erase(
      {feedback.ssrc, feedback.rtp_sequence_number});
  rtp_to_transport_sequence_number_.emplace(
      SsrcAndRtpSequencenumber({feedback.ssrc, feedback.rtp_sequence_number}),
      feedback.sent.sequence_number);
  history_.emplace(feedback.sent.sequence_number, feedback);
  FecPacketKind kind = FecPacketKind::kOther;
  if (packet_to_send.packet_type() == RtpPacketMediaType::kVideo)
    kind = FecPacketKind::kMedia;
  else if (packet_to_send.packet_type() == RtpPacketMediaType::kForwardErrorCorrection)
    kind = FecPacketKind::kRepair;
  else if (packet_to_send.packet_type() == RtpPacketMediaType::kRetransmission)
    kind = FecPacketKind::kRtx;
  // The per-stream feedback windows use SystemClock::CurrentTimeMs(),
  // which truncates. Timestamp::ms() can put a sample 1 ms in the future.
  fec_feedback_.Register(feedback.sent.sequence_number, feedback.ssrc, kind,
                         packet_to_send.size() + overhead_bytes,
                         packet_to_send.payload_size(), creation_time.us() / 1000);
  return feedback.sent.sequence_number;
}

bool TransportFeedbackAdapter::RemovePacket(
    const RtpPacketToSend& packet_to_send) {
  const SsrcAndRtpSequencenumber key = {packet_to_send.Ssrc(),
                                        packet_to_send.SequenceNumber()};
  auto mapping_it = rtp_to_transport_sequence_number_.find(key);
  if (mapping_it == rtp_to_transport_sequence_number_.end()) {
    return false;
  }

  auto history_it = history_.find(mapping_it->second);
  if (history_it != history_.end()) {
    ReleaseInFlight(history_it->second);
    history_.erase(history_it);
  }
  rtp_to_transport_sequence_number_.erase(mapping_it);
  return true;
}

std::optional<SentPacket> TransportFeedbackAdapter::ProcessSentPacket(
    const rtc::SentPacket& sent_packet, Timestamp send_time) {
  // TODO(srte): Only use one way to indicate that packet feedback is used.
  if (sent_packet.info.included_in_feedback || sent_packet.packet_id != -1) {
    int64_t unwrapped_seq_num =
        seq_num_unwrapper_.Unwrap(sent_packet.packet_id);
    auto it = history_.find(unwrapped_seq_num);
    if (it != history_.end()) {
      bool packet_retransmit = it->second.sent.send_time.IsFinite();
      it->second.sent.send_time = send_time;
      last_send_time_ = std::max(last_send_time_, send_time);
      // TODO(srte): Don't do this on retransmit.
      if (!pending_untracked_size_.IsZero()) {
        if (send_time < last_untracked_send_time_)
          LOG_WARN(
              "appending acknowledged data for out of order packet. (Diff: {} "
              "ms.)",
              ToString(last_untracked_send_time_ - send_time));
        it->second.sent.prior_unacked_data += pending_untracked_size_;
        pending_untracked_size_ = DataSize::Zero();
      }
      if (!packet_retransmit) {
        if (it->second.sent.route_id == route_id_) {
          it->second.in_flight = true;
          in_flight_.AddInFlightPacketBytes(it->second);
          outstanding_sends_.push_back({send_time, unwrapped_seq_num});
        }
        it->second.sent.data_in_flight = GetOutstandingData();
        return it->second.sent;
      }
    }
  } else if (sent_packet.info.included_in_allocation) {
    if (send_time < last_send_time_) {
      LOG_WARN("ignoring untracked data for out of order packet.");
    }
    pending_untracked_size_ +=
        DataSize::Bytes(sent_packet.info.packet_size_bytes);
    last_untracked_send_time_ = std::max(last_untracked_send_time_, send_time);
  }
  return std::nullopt;
}

std::optional<TransportPacketsFeedback>
TransportFeedbackAdapter::ProcessCongestionControlFeedback(
    const rtcp::CongestionControlFeedback& feedback,
    Timestamp feedback_receive_time, VideoAcks* video_acks) {
  PruneRecentlyAcknowledgedPackets(feedback_receive_time);
  if (feedback.packets().empty()) {
    LOG_DEBUG("Empty congestion control feedback packet received.");
    return std::nullopt;
  }
  if (current_offset_.IsInfinite()) {
    current_offset_ = feedback_receive_time;
  }
  TimeDelta feedback_delta = last_feedback_compact_ntp_time_
                                 ? CompactNtpIntervalToTimeDelta(
                                       feedback.report_timestamp_compact_ntp() -
                                       *last_feedback_compact_ntp_time_)
                                 : TimeDelta::Zero();
  // Map this report using its own sender timestamp. A reordered RTCP report
  // must not move the shared clock anchor backwards or reset it to local now.
  const Timestamp report_offset = current_offset_ + feedback_delta;
  if (feedback_delta >= TimeDelta::Zero()) {
    current_offset_ = report_offset;
    last_feedback_compact_ntp_time_ = feedback.report_timestamp_compact_ntp();
  }

  int ignored_packets = 0;
  int failed_lookups = 0;
  int duplicate_feedbacks = 0;
  bool has_received_packet = false;
  bool supports_ecn = true;
  std::vector<PacketResult> packet_result_vector;
  for (const rtcp::CongestionControlFeedback::PacketInfo& packet_info :
       feedback.packets()) {
    const SsrcAndRtpSequencenumber key = {packet_info.ssrc,
                                         packet_info.sequence_number};
    const bool received = packet_info.received;
    std::optional<PacketFeedback> packet_feedback =
        RetrievePacketFeedback(key, received);
    if (!packet_feedback) {
      if (received && WasRecentlyAcknowledged(key)) {
        ++duplicate_feedbacks;
      } else {
        ++failed_lookups;
      }
      continue;
    }
    if (received) {
      RememberAcknowledgedPacket(key, feedback_receive_time);
    }
    if (packet_feedback->sent.route_id != route_id_) {
      ++ignored_packets;
      continue;
    }
    if (!received && packet_feedback->reported_lost) continue;
    fec_feedback_.Feedback(packet_feedback->sent.sequence_number, received,
                            feedback_receive_time.us() / 1000);
    PacketResult result;
    result.sent_packet = packet_feedback->sent;
    result.previously_reported_lost = packet_feedback->reported_lost;
    if (received) {
      if (video_acks && packet_feedback->video_transport_sequence) {
        (*video_acks)[key.ssrc].push_back(
            {key.rtp_sequence_number, *packet_feedback->video_transport_sequence});
      }
      // Keep the ACK even when its timestamp is unusable. An invalid ATO
      // must not enter delay, throughput or probe samples. Fragments can
      // share a report timestamp and reordered reports have no interval.
      const auto ato = packet_info.arrival_time_offset;
      const auto elapsed = feedback_receive_time - packet_feedback->sent.send_time;
      const bool valid = ato.IsFinite() && ato >= TimeDelta::Zero() &&
                         elapsed >= TimeDelta::Zero() &&
                         ato <= elapsed + TimeDelta::Millis(2) &&
                         (feedback_delta <= TimeDelta::Zero() ||
                          ato <= feedback_delta + TimeDelta::Millis(10));
      result.receive_time = valid ? report_offset - std::min(ato, elapsed)
                                  : Timestamp::MinusInfinity();
      result.arrival_time_offset = valid ? ato : TimeDelta::MinusInfinity();
      has_received_packet = true;
      supports_ecn &= packet_info.ecn != EcnMarking::kNotEct;
    }
    result.ecn = packet_info.ecn;
    packet_result_vector.push_back(result);
  }

  if (failed_lookups > 0) {
    LOG_WARN(
        "Failed to lookup send time for {} packet{}. Packets reordered or "
        "send time history too small?",
        failed_lookups, (failed_lookups > 1 ? "s" : ""));
  }
  if (duplicate_feedbacks > 0) {
    LOG_DEBUG("Ignoring {} duplicate packet feedback{}.", duplicate_feedbacks,
             (duplicate_feedbacks > 1 ? "s" : ""));
  }
  if (ignored_packets > 0) {
    LOG_DEBUG("Ignoring {} packets because they were sent on a different route.",
             ignored_packets);
  }

  // Feedback is expected to be sorted in send order.
  std::sort(packet_result_vector.begin(), packet_result_vector.end(),
            [](const PacketResult& lhs, const PacketResult& rhs) {
              return lhs.sent_packet.sequence_number <
                     rhs.sent_packet.sequence_number;
            });
  return ToTransportFeedback(std::move(packet_result_vector),
                             feedback_receive_time,
                             has_received_packet && supports_ecn);
}

std::optional<TransportPacketsFeedback>
TransportFeedbackAdapter::ToTransportFeedback(
    std::vector<PacketResult> packet_results, Timestamp feedback_receive_time,
    bool supports_ecn) {
  TransportPacketsFeedback msg;
  msg.route_id = route_id_;
  msg.feedback_time = feedback_receive_time;
  if (packet_results.empty()) {
    return std::nullopt;
  }
  msg.packet_feedbacks = std::move(packet_results);
  msg.data_in_flight = in_flight_.GetOutstandingData(network_route_);
  msg.transport_supports_ecn = supports_ecn;

  return msg;
}

uint64_t TransportFeedbackAdapter::SetNetworkRoute(
    const rtc::NetworkRoute& network_route) {
  network_route_ = network_route;
  ++route_id_;
  fec_feedback_.Reset();
  in_flight_ = InFlightBytesTracker();
  outstanding_sends_.clear();
  pending_untracked_size_ = DataSize::Zero();
  return route_id_;
}

void TransportFeedbackAdapter::ReleaseInFlight(PacketFeedback& packet) {
  if (!packet.in_flight) return;
  packet.in_flight = false;
  if (packet.sent.route_id == route_id_)
    in_flight_.RemoveInFlightPacketBytes(packet);
}

void TransportFeedbackAdapter::ExpireInFlight(Timestamp now, TimeDelta rtt) {
  // Include the maximum CCFB interval. Keep send history for late feedback,
  // without generating synthetic loss samples or acknowledgments.
  const auto timeout = rtt.IsFinite()
      ? std::clamp(rtt * 3 + TimeDelta::Millis(250), TimeDelta::Millis(500),
                   TimeDelta::Seconds(8))
      : TimeDelta::Seconds(2);
  while (!outstanding_sends_.empty()) {
    const auto& oldest = outstanding_sends_.front();
    auto it = history_.find(oldest.sequence);
    if (it != history_.end() && it->second.in_flight) {
      if (now - oldest.sent_at < timeout) break;
      ReleaseInFlight(it->second);
    }
    outstanding_sends_.pop_front();
  }
}

DataSize TransportFeedbackAdapter::GetOutstandingData() const {
  return in_flight_.GetOutstandingData(network_route_);
}

void TransportFeedbackAdapter::PruneRecentlyAcknowledgedPackets(
    Timestamp now) {
  while (!recently_acknowledged_packets_in_order_.empty() &&
         now - recently_acknowledged_packets_in_order_.front()
                   .acknowledgment_time >
             kSendTimeHistoryWindow) {
    const RecentlyAcknowledgedPacket& acknowledged_packet =
        recently_acknowledged_packets_in_order_.front();
    auto it = recently_acknowledged_packets_.find(acknowledged_packet.key);
    if (it != recently_acknowledged_packets_.end() &&
        it->second == acknowledged_packet.generation) {
      recently_acknowledged_packets_.erase(it);
    }
    recently_acknowledged_packets_in_order_.pop_front();
  }
}

void TransportFeedbackAdapter::RememberAcknowledgedPacket(
    const SsrcAndRtpSequencenumber& key, Timestamp acknowledgment_time) {
  const uint64_t generation = ++acknowledgment_generation_;
  recently_acknowledged_packets_[key] = generation;
  recently_acknowledged_packets_in_order_.push_back(
      {key, acknowledgment_time, generation});
}

bool TransportFeedbackAdapter::WasRecentlyAcknowledged(
    const SsrcAndRtpSequencenumber& key) const {
  return recently_acknowledged_packets_.find(key) !=
         recently_acknowledged_packets_.end();
}

std::optional<PacketFeedback> TransportFeedbackAdapter::RetrievePacketFeedback(
    const SsrcAndRtpSequencenumber& key, bool received) {
  auto it = rtp_to_transport_sequence_number_.find(key);
  if (it == rtp_to_transport_sequence_number_.end()) {
    return std::nullopt;
  }
  return RetrievePacketFeedback(it->second, received);
}

std::optional<PacketFeedback> TransportFeedbackAdapter::RetrievePacketFeedback(
    int64_t transport_seq_num, bool received) {
  auto it = history_.find(transport_seq_num);
  if (it == history_.end()) {
    LOG_WARN(
        "Failed to lookup send time for packet with transport_seq_num {}. Send "
        "time history too "
        "small?",
        transport_seq_num);
    return std::nullopt;
  }

  if (it->second.sent.send_time.IsInfinite()) {
    // TODO(srte): Fix the tests that makes this happen and make this a
    // DCHECK.
    LOG_ERROR("Received feedback before packet was indicated as sent");
    return std::nullopt;
  }

  // RFC 8888 reports RTP ranges per SSRC. No other packet, even with a
  // lower transport sequence, is implicitly acknowledged by this report.
  ReleaseInFlight(it->second);
  PacketFeedback packet_feedback = it->second;
  if (!received) it->second.reported_lost = true;
  if (received) {
    // Note: Lost packets are not removed from history because they might
    // be reported as received by a later feedback.
    rtp_to_transport_sequence_number_.erase(
        {packet_feedback.ssrc, packet_feedback.rtp_sequence_number});
    history_.erase(it);
  }
  return packet_feedback;
}

}  // namespace webrtc
}  // namespace minirtc
