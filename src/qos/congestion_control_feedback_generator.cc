/*
 *  Copyright (c) 2024 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */
#include "congestion_control_feedback_generator.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "api/clock/clock.h"
#include "api/ntp/ntp_time_util.h"
#include "api/units/data_rate.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "congestion_control_feedback.h"
#include "rtcp_packet.h"
#include "rtp_packet_received.h"

namespace minirtc {
namespace webrtc {

CongestionControlFeedbackGenerator::CongestionControlFeedbackGenerator(
    std::shared_ptr<Clock> clock, RtcpSender rtcp_sender)
    : clock_(clock),
      rtcp_sender_(std::move(rtcp_sender)),
      min_time_between_feedback_(TimeDelta::Millis(25)),
      max_time_to_wait_for_packet_with_marker_(TimeDelta::Millis(25)),
      max_time_between_feedback_(TimeDelta::Millis(250)) {}

void CongestionControlFeedbackGenerator::OnReceivedPacket(
    const RtpPacketReceived& packet) {
  if (!feedback_trackers_[packet.Ssrc()].ReceivedPacket(packet)) return;
  marker_bit_seen_ |= packet.Marker();
  if (!first_arrival_time_since_feedback_) {
    first_arrival_time_since_feedback_ = packet.arrival_time();
  }
  if (NextFeedbackTime() < packet.arrival_time()) {
    SendFeedback(clock_->CurrentTime());
  }
}

Timestamp CongestionControlFeedbackGenerator::NextFeedbackTime() const {
  if (!first_arrival_time_since_feedback_) {
    return Timestamp::PlusInfinity();
  }

  if (!marker_bit_seen_) {
    return std::max(next_possible_feedback_send_time_,
                    *first_arrival_time_since_feedback_ +
                        max_time_to_wait_for_packet_with_marker_);
  }
  return next_possible_feedback_send_time_;
}

TimeDelta CongestionControlFeedbackGenerator::Process(Timestamp now) {
  if (NextFeedbackTime() <= now) {
    SendFeedback(now);
  }
  return NextFeedbackTime() - now;
}

void CongestionControlFeedbackGenerator::OnSendBandwidthEstimateChanged(
    DataRate estimate) {
  const DataRate rate = estimate * 0.05;
  if (rate == max_feedback_rate_) return;
  const Timestamp now = clock_->CurrentTime();
  // Only the remaining debt benefits from an increase. Never postpone a
  // report already scheduled, or bypass the minimum feedback interval.
  PayDownDebt(now);
  const bool increased = rate > max_feedback_rate_;
  max_feedback_rate_ = rate;
  if (increased && next_possible_feedback_send_time_ > now) {
    next_possible_feedback_send_time_ =
        std::min(next_possible_feedback_send_time_, FeedbackDeadline(now));
  }
}

void CongestionControlFeedbackGenerator::SetTransportOverhead(
    DataSize overhead_per_packet) {
  packet_overhead_ = overhead_per_packet;
}

void CongestionControlFeedbackGenerator::SendFeedback(Timestamp now) {
  uint32_t compact_ntp = CompactNtp(clock_->ConvertTimestampToNtpTime(now));
  std::vector<rtcp::CongestionControlFeedback::PacketInfo> rtcp_packet_info;
  for (auto& [unused, tracker] : feedback_trackers_) {
    tracker.AddPacketsToFeedback(now, rtcp_packet_info);
  }
  marker_bit_seen_ = false;
  first_arrival_time_since_feedback_ = std::nullopt;

  auto feedback = std::make_unique<rtcp::CongestionControlFeedback>(
      std::move(rtcp_packet_info), compact_ntp);
  PayDownDebt(now);
  send_rate_debt_ += DataSize::Bytes(feedback->BlockLength()) + packet_overhead_;
  last_feedback_sent_time_ = now;
  next_possible_feedback_send_time_ = FeedbackDeadline(now);

  std::vector<std::unique_ptr<RtcpPacket>> rtcp_packets;
  rtcp_packets.push_back(std::move(feedback));
  rtcp_sender_(std::move(rtcp_packets));
}

void CongestionControlFeedbackGenerator::PayDownDebt(Timestamp now) {
  // Don't carry debt past the maximum feedback interval, especially across
  // an idle period with only occasional keepalives.
  const DataSize paid =
      now - last_feedback_sent_time_ >= max_time_between_feedback_
          ? send_rate_debt_
          : (now - last_debt_update_) * max_feedback_rate_;
  send_rate_debt_ -= std::min(paid, send_rate_debt_);
  last_debt_update_ = now;
}

Timestamp CongestionControlFeedbackGenerator::FeedbackDeadline(
    Timestamp now) const {
  return std::clamp(max_feedback_rate_.IsZero()
                        ? Timestamp::PlusInfinity()
                        : now + send_rate_debt_ / max_feedback_rate_,
                    last_feedback_sent_time_ + min_time_between_feedback_,
                    last_feedback_sent_time_ + max_time_between_feedback_);
}

}  // namespace webrtc
}  // namespace minirtc
