#include <iostream>
#include <vector>

#include "bitrate_limits.h"
#include "congestion_control.h"
#include "media/video/encode/wmf/wmf_encoder_burst_control.h"
#include "send_side_bandwidth_estimation.h"

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

minirtc::webrtc::TransportPacketsFeedback MakeFeedback(
    int64_t feedback_ms, int64_t send_ms, int64_t receive_ms,
    int64_t arrival_offset_ms, size_t bytes, bool lost = false) {
  using namespace minirtc::webrtc;
  TransportPacketsFeedback report;
  report.feedback_time = Timestamp::Millis(feedback_ms);
  PacketResult pkt;
  pkt.sent_packet.send_time = Timestamp::Millis(send_ms);
  pkt.sent_packet.size = DataSize::Bytes(bytes);
  pkt.sent_packet.sequence_number = feedback_ms;
  if (!lost) {
    pkt.receive_time = Timestamp::Millis(receive_ms);
    pkt.arrival_time_offset = TimeDelta::Millis(arrival_offset_ms);
  }
  report.packet_feedbacks.push_back(pkt);
  return report;
}

minirtc::webrtc::TransportPacketsFeedback MakeLossyBurst(
    int64_t feedback_ms, int64_t send_ms, int total_packets, int lost_packets,
    int64_t seq_base) {
  using namespace minirtc::webrtc;
  TransportPacketsFeedback report;
  report.feedback_time = Timestamp::Millis(feedback_ms);
  for (int i = 0; i < total_packets; ++i) {
    PacketResult pkt;
    pkt.sent_packet.send_time = Timestamp::Millis(send_ms + i);
    pkt.sent_packet.size = DataSize::Bytes(1200);
    pkt.sent_packet.sequence_number = seq_base + i;
    if (i >= lost_packets) {
      pkt.receive_time = Timestamp::Millis(send_ms + i + 2);
      pkt.arrival_time_offset = TimeDelta::Millis(1);
    }
    report.packet_feedbacks.push_back(pkt);
  }
  return report;
}

}  // namespace

int main() {
  using minirtc::ClampEncoderTargetBitrate;
  using minirtc::CongestionControl;
  using minirtc::WmfEncoderBurstControl;
  using minirtc::kDefaultMaxEncoderBitrateBps;
  using minirtc::kDefaultMaxNetworkBitrateBps;
  using minirtc::webrtc::DataRate;
  using minirtc::webrtc::NetworkAvailability;
  using minirtc::webrtc::ProcessInterval;
  using minirtc::webrtc::Timestamp;

  bool ok = true;

  // 1. Encoder max ceiling allows 60-100 Mbps without clamping.
  {
    ok &= Expect(
        ClampEncoderTargetBitrate(60'000'000, kDefaultMaxEncoderBitrateBps) ==
            60'000'000,
        "default max encoder bitrate should allow 60 Mbps");
    ok &= Expect(
        ClampEncoderTargetBitrate(100'000'000, kDefaultMaxEncoderBitrateBps) ==
            100'000'000,
        "default max encoder bitrate should allow 100 Mbps");
  }

  // 2. WMF burst control preserves 128 KB Auto cap <= 20 Mbps and scales > 20 Mbps.
  {
    WmfEncoderBurstControl burst;
    burst.Reset(WmfEncoderBurstControl::kDefaultBufferMs);
    burst.Configure(true, std::nullopt);
    const auto req_20m = burst.Next(20'000'000, false);
    ok &= Expect(
        req_20m.has_value() &&
            req_20m->bytes == WmfEncoderBurstControl::kDefaultMaxBufferBytes,
        "20 Mbps Auto mode should preserve 128 KB WMF buffer cap");
    const auto req_60m = burst.Next(60'000'000, false);
    ok &= Expect(req_60m.has_value() && req_60m->bytes == 2'250'000,
                 "60 Mbps at 300 ms should compute 2,250,000 bytes");
    const auto req_100m = burst.Next(100'000'000, false);
    ok &= Expect(req_100m.has_value() && req_100m->bytes == 3'750'000,
                 "100 Mbps at 300 ms should compute 3,750,000 bytes");

    WmfEncoderBurstControl ranged;
    ranged.Reset(WmfEncoderBurstControl::kDefaultBufferMs);
    ranged.Configure(true, WmfEncoderBurstControl::Range{4096, 1'048'576, 4096});
    const auto req_ranged = ranged.Next(100'000'000, false);
    ok &= Expect(req_ranged.has_value() && req_ranged->bytes == 1'048'576,
                 "WMF burst control must still respect driver Range::maximum");
  }

  // 3. CongestionControl: Auto <= 20 Mbps, manual 60 Mbps boosts on healthy LAN,
  //    respects DeskHub cap, backs off on loss/non-LAN, and clamps back on Auto.
  {
    CongestionControl cc;
    NetworkAvailability avail;
    avail.at_time = Timestamp::Millis(1000);
    avail.network_available = true;
    cc.OnNetworkAvailability(avail);

    ProcessInterval tick;
    tick.at_time = Timestamp::Millis(1000);
    auto init_update = cc.OnProcessInterval(tick);
    ok &= Expect(
        !init_update.target_rate ||
            init_update.target_rate->target_rate.bps() <=
                kDefaultMaxNetworkBitrateBps,
        "Auto mode must stay within 20 Mbps default ceiling");

    // Mark path as host-direct LAN, feed video packet + healthy low-RTT feedback.
    cc.SetRelayPath(false, Timestamp::Millis(1010), true, true);
    cc.OnSentPacket(1200, Timestamp::Millis(1015),
                    minirtc::webrtc::PacedPacketInfo::kNotAProbe, true,
                    minirtc::webrtc::DataSize::Bytes(1200));
    tick.at_time = Timestamp::Millis(1020);
    cc.OnProcessInterval(tick);
    auto fb1 = cc.OnTransportPacketsFeedback(
        MakeFeedback(1100, 1096, 1098, 2, 1200));
    ok &= Expect(cc.IsLanDirectLowLatencyActive(),
                 "healthy host-direct feedback should activate LAN policy");
    ok &= Expect(
        fb1.target_rate &&
            fb1.target_rate->target_rate.bps() <= kDefaultMaxNetworkBitrateBps,
        "Auto mode on LAN should still stay <= 20 Mbps without target override");

    // Advance past startup probing timeout so ProbeController reaches
    // kProbingComplete with fresh LAN feedback.
    cc.OnTransportPacketsFeedback(
        MakeFeedback(2050, 2046, 2048, 2, 1200));
    tick.at_time = Timestamp::Millis(2100);
    cc.OnProcessInterval(tick);

    // Raise target bitrate to 60 Mbps on healthy LAN: boosts immediately without
    // emitting a redundant padding probe burst.
    auto manual_update = cc.SetVideoTargetBitrate(
        DataRate::BitsPerSec(60'000'000), Timestamp::Millis(2120));
    ok &= Expect(
        manual_update.target_rate &&
            manual_update.target_rate->target_rate.bps() == 60'000'000,
        "healthy direct LAN with 60 Mbps target should boost immediately to 60 Mbps");
    ok &= Expect(manual_update.probe_cluster_configs.empty(),
                 "healthy direct LAN boost should avoid redundant probe bursts");

    // DeskHub cap (15 Mbps) bounds effective LAN boost and blocks probing above 15 Mbps.
    cc.SetMaxTotalAllocatedBitrate(DataRate::BitsPerSec(15'000'000));
    cc.SetVideoTargetBitrate(DataRate::BitsPerSec(10'000'000),
                             Timestamp::Millis(2145));
    auto recapped = cc.SetVideoTargetBitrate(DataRate::BitsPerSec(60'000'000),
                                             Timestamp::Millis(2150));
    ok &= Expect(
        recapped.target_rate &&
            recapped.target_rate->target_rate.bps() == 15'000'000,
        "DeskHub SetMaxTotalAllocatedBitrate(15 Mbps) must bound LAN target boost");
    auto no_over_cap_probe = cc.SetVideoTargetBitrate(
        DataRate::BitsPerSec(80'000'000), Timestamp::Millis(2155));
    ok &= Expect(no_over_cap_probe.probe_cluster_configs.empty(),
                 "must not probe above DeskHub allocation cap when already at cap");

    // Removing DeskHub cap restores 80 Mbps (latest target bitrate) on healthy LAN.
    cc.SetMaxTotalAllocatedBitrate(DataRate::Zero());
    auto uncapped = cc.OnTransportPacketsFeedback(
        MakeFeedback(2180, 2176, 2178, 2, 1200));
    ok &= Expect(
        uncapped.target_rate &&
            uncapped.target_rate->target_rate.bps() == 80'000'000,
        "removing DeskHub cap should restore 80 Mbps on healthy LAN");

    // Packet loss must disengage LAN policy and stop forcing the manual floor.
    cc.OnTransportPacketsFeedback(
        MakeFeedback(2220, 2216, 2218, 2, 1200, /*lost=*/true));
    ok &= Expect(!cc.IsLanDirectLowLatencyActive(),
                 "packet loss must disable LAN policy");

    // Returning to Auto (0) must clamp back <= 20 Mbps.
    auto auto_reset = cc.SetVideoTargetBitrate(DataRate::Zero(),
                                               Timestamp::Millis(2240));
    ok &= Expect(
        auto_reset.target_rate &&
            auto_reset.target_rate->target_rate.bps() <=
                kDefaultMaxNetworkBitrateBps,
        "returning to Auto (0) must clamp target back <= 20 Mbps");

    // Non-LAN (relay / srflx) must NOT force manual target floor.
    cc.SetRelayPath(true, Timestamp::Millis(2300), true, false);
    auto non_lan = cc.SetVideoTargetBitrate(DataRate::BitsPerSec(60'000'000),
                                            Timestamp::Millis(2320));
    ok &= Expect(!cc.IsLanDirectLowLatencyActive(),
                 "relay path must disable LAN policy");
    ok &= Expect(
        !non_lan.target_rate ||
            non_lan.target_rate->target_rate.bps() < 60'000'000,
        "non-LAN path must not force 60 Mbps target floor without BWE headroom");
  }

  // 4. LossBasedBweV2 ready at <= 20 Mbps must stay boosted at 100 Mbps across
  //    OnProcessInterval ticks and new loss-BWE observation windows on LAN.
  {
    CongestionControl cc;
    NetworkAvailability avail;
    avail.at_time = Timestamp::Millis(1000);
    avail.network_available = true;
    cc.OnNetworkAvailability(avail);

    ProcessInterval tick;
    tick.at_time = Timestamp::Millis(1000);
    cc.OnProcessInterval(tick);
    cc.SetRelayPath(false, Timestamp::Millis(1010), true, true);
    cc.OnSentPacket(1200, Timestamp::Millis(1015),
                    minirtc::webrtc::PacedPacketInfo::kNotAProbe, true,
                    minirtc::webrtc::DataSize::Bytes(1200));

    // Feed 5 healthy feedbacks spaced >= 300 ms apart so LossBasedBweV2
    // pushes >= 3 observations and becomes IsReady() in Auto (<= 20 Mbps) mode.
    for (int i = 0; i < 5; ++i) {
      const int64_t fb_ms = 1200 + i * 300;
      cc.OnSentPacket(12000, Timestamp::Millis(fb_ms - 4),
                      minirtc::webrtc::PacedPacketInfo::kNotAProbe, true,
                      minirtc::webrtc::DataSize::Bytes(1200));
      cc.OnTransportPacketsFeedback(
          MakeFeedback(fb_ms, fb_ms - 4, fb_ms - 2, 2, 12000));
    }
    ok &= Expect(cc.IsLanDirectLowLatencyActive(),
                 "LAN policy should be active before 100 Mbps boost");

    auto boost_update = cc.SetVideoTargetBitrate(
        DataRate::BitsPerSec(100'000'000), Timestamp::Millis(2500));
    ok &= Expect(
        boost_update.target_rate &&
            boost_update.target_rate->target_rate.bps() == 100'000'000,
        "LAN boost should reach 100 Mbps immediately even with LossBasedBweV2 ready");

    // Next 25 ms OnProcessInterval must not revert target_rate to <= 20 Mbps.
    tick.at_time = Timestamp::Millis(2525);
    auto interval_update = cc.OnProcessInterval(tick);
    ok &= Expect(
        !interval_update.target_rate ||
            interval_update.target_rate->target_rate.bps() == 100'000'000,
        "OnProcessInterval after LAN boost must not revert to <= 20 Mbps");

    // Subsequent healthy feedbacks (100 ms and 350 ms later) trigger new
    // LossBasedBweV2 observations and must remain at 100 Mbps and keep LAN active.
    cc.OnSentPacket(24000, Timestamp::Millis(2621),
                    minirtc::webrtc::PacedPacketInfo::kNotAProbe, true,
                    minirtc::webrtc::DataSize::Bytes(1200));
    auto fb_100ms = cc.OnTransportPacketsFeedback(
        MakeFeedback(2625, 2621, 2623, 2, 24000));
    ok &= Expect(cc.IsLanDirectLowLatencyActive(),
                 "LAN policy must remain active 100 ms after 100 Mbps boost");
    ok &= Expect(
        !fb_100ms.target_rate ||
            fb_100ms.target_rate->target_rate.bps() == 100'000'000,
        "target rate must stay at 100 Mbps 100 ms after boost");

    cc.OnSentPacket(24000, Timestamp::Millis(2971),
                    minirtc::webrtc::PacedPacketInfo::kNotAProbe, true,
                    minirtc::webrtc::DataSize::Bytes(1200));
    auto fb_350ms = cc.OnTransportPacketsFeedback(
        MakeFeedback(2975, 2971, 2973, 2, 24000));
    ok &= Expect(cc.IsLanDirectLowLatencyActive(),
                 "LAN policy must stay active when LossBasedBweV2 pushes a new observation");
    ok &= Expect(
        !fb_350ms.target_rate ||
            fb_350ms.target_rate->target_rate.bps() == 100'000'000,
        "target rate must stay at 100 Mbps after new LossBasedBweV2 observation");
  }

  // 5. Non-LAN direct P2P uses stepped probing instead of a single 100 Mbps burst.
  {
    CongestionControl cc;
    NetworkAvailability avail;
    avail.at_time = Timestamp::Millis(1000);
    avail.network_available = true;
    cc.OnNetworkAvailability(avail);

    ProcessInterval tick;
    tick.at_time = Timestamp::Millis(1000);
    cc.OnProcessInterval(tick);
    cc.SetRelayPath(false, Timestamp::Millis(1010), true,
                    /*host_direct_path=*/false);
    cc.OnSentPacket(1200, Timestamp::Millis(1015),
                    minirtc::webrtc::PacedPacketInfo::kNotAProbe, true,
                    minirtc::webrtc::DataSize::Bytes(1200));
    tick.at_time = Timestamp::Millis(1020);
    cc.OnProcessInterval(tick);
    cc.OnTransportPacketsFeedback(
        MakeFeedback(1100, 1080, 1090, 2, 1200));
    cc.OnTransportPacketsFeedback(
        MakeFeedback(2150, 2130, 2140, 2, 1200));
    tick.at_time = Timestamp::Millis(2200);
    cc.OnProcessInterval(tick);

    auto probe_update = cc.SetVideoTargetBitrate(
        DataRate::BitsPerSec(100'000'000), Timestamp::Millis(2220));
    ok &= Expect(!cc.IsLanDirectLowLatencyActive(),
                 "non-host-direct P2P must not activate LAN policy");
    ok &= Expect(!probe_update.probe_cluster_configs.empty(),
                 "non-LAN max target increase should trigger stepped probing");
    ok &= Expect(
        !probe_update.probe_cluster_configs.empty() &&
            probe_update.probe_cluster_configs.front().target_data_rate.bps() <
                100'000'000,
        "non-LAN probe must step up rather than blasting 100 Mbps immediately");
  }

  // 6. SendSideBandwidthEstimation::SetSendBitrate keeps loss recovery state,
  //    while OverrideTargetBitrate resets LossBasedBweV2 explicitly.
  {
    using minirtc::webrtc::LossBasedState;
    using minirtc::webrtc::SendSideBandwidthEstimation;
    SendSideBandwidthEstimation bwe;
    bwe.OnRouteChange(1.3);
    bwe.SetBitrates(DataRate::BitsPerSec(20'000'000),
                    DataRate::BitsPerSec(300'000),
                    DataRate::BitsPerSec(100'000'000), Timestamp::Millis(1000));
    bwe.UpdateDelayBasedEstimate(Timestamp::Millis(1000),
                                 DataRate::BitsPerSec(100'000'000));
    bwe.SetAcknowledgedRate(DataRate::BitsPerSec(5'000'000),
                            Timestamp::Millis(1200));

    for (int i = 0; i < 6; ++i) {
      const int64_t t = 1200 + i * 300;
      bwe.UpdateLossBasedEstimator(
          MakeLossyBurst(t, t - 20, 10, 2, int64_t{i + 1} * 100),
          minirtc::BandwidthUsage::kBwNormal, std::nullopt, false);
    }
    ok &= Expect(
        bwe.loss_based_state() != LossBasedState::kDelayBasedEstimate &&
            bwe.target_rate().bps() < 20'000'000,
        "lossy bursts should move SendSideBandwidthEstimation into loss-limited state");

    bwe.SetSendBitrate(DataRate::BitsPerSec(100'000'000),
                       Timestamp::Millis(3000));
    bwe.UpdateEstimate(Timestamp::Millis(3025));
    ok &= Expect(
        bwe.target_rate().bps() < 100'000'000 &&
            bwe.loss_based_state() != LossBasedState::kDelayBasedEstimate,
        "SetSendBitrate must preserve loss-based recovery for probe adoption");

    bwe.OverrideTargetBitrate(DataRate::BitsPerSec(100'000'000),
                              Timestamp::Millis(3050));
    bwe.UpdateEstimate(Timestamp::Millis(3075));
    ok &= Expect(
        bwe.target_rate().bps() == 100'000'000 &&
            bwe.loss_based_state() == LossBasedState::kDelayBasedEstimate,
        "OverrideTargetBitrate should apply explicit target override across LossBasedBweV2");
  }

  // 7. LAN congestion exit caps subsequent post-cooldown LAN boosts (prevents
  //    Wi-Fi 2 s sawtooth) until GCC proves higher rate or user changes target.
  {
    CongestionControl cc;
    NetworkAvailability avail;
    avail.at_time = Timestamp::Millis(1000);
    avail.network_available = true;
    cc.OnNetworkAvailability(avail);

    ProcessInterval tick;
    tick.at_time = Timestamp::Millis(1000);
    cc.OnProcessInterval(tick);
    cc.SetRelayPath(false, Timestamp::Millis(1010), true, true);
    cc.OnSentPacket(1200, Timestamp::Millis(1015),
                    minirtc::webrtc::PacedPacketInfo::kNotAProbe, true,
                    minirtc::webrtc::DataSize::Bytes(1200));
    cc.OnTransportPacketsFeedback(
        MakeFeedback(1100, 1096, 1098, 2, 1200));

    auto boost = cc.SetVideoTargetBitrate(DataRate::BitsPerSec(100'000'000),
                                          Timestamp::Millis(1200));
    ok &= Expect(boost.target_rate && boost.target_rate->target_rate.bps() == 100'000'000,
                 "initial healthy LAN boost should reach 100 Mbps");

    // Simulate packet-loss congestion bursts during cooldown so GCC reduces BWE
    // below 100 Mbps and LAN policy exits with packet_loss.
    for (int i = 0; i < 4; ++i) {
      const int64_t fb_ms = 1250 + i * 300;
      cc.OnSentPacket(12000, Timestamp::Millis(fb_ms - 20),
                      minirtc::webrtc::PacedPacketInfo::kNotAProbe, true,
                      minirtc::webrtc::DataSize::Bytes(1200));
      cc.OnTransportPacketsFeedback(
          MakeLossyBurst(fb_ms, fb_ms - 20, 20, 4, int64_t{i + 1} * 100));
    }
    tick.at_time = Timestamp::Millis(2250);
    cc.OnProcessInterval(tick);
    ok &= Expect(!cc.IsLanDirectLowLatencyActive(),
                 "packet-loss congestion must disengage LAN policy");

    // After 2 s cooldown, healthy zero-loss feedback bursts (>= 20 packets so
    // fraction_loss returns to 0) re-enable LAN policy without slamming BWE
    // back to 100 Mbps.
    cc.OnTransportPacketsFeedback(
        MakeLossyBurst(4400, 4370, 25, 0, 1000));
    tick.at_time = Timestamp::Millis(4500);
    cc.OnProcessInterval(tick);
    cc.OnTransportPacketsFeedback(
        MakeLossyBurst(5500, 5470, 25, 0, 2000));
    tick.at_time = Timestamp::Millis(5600);
    cc.OnProcessInterval(tick);
    cc.OnSentPacket(1200, Timestamp::Millis(5620),
                    minirtc::webrtc::PacedPacketInfo::kNotAProbe, true,
                    minirtc::webrtc::DataSize::Bytes(1200));
    auto post_cooldown = cc.OnTransportPacketsFeedback(
        MakeFeedback(5624, 5620, 5622, 2, 1200));
    ok &= Expect(cc.IsLanDirectLowLatencyActive(),
                 "LAN policy should re-enable after cooldown on healthy feedback");
    ok &= Expect(
        !post_cooldown.target_rate ||
            post_cooldown.target_rate->target_rate.bps() < 100'000'000,
        "post-congestion LAN lift must stay bounded by observed ceiling");

    // Explicit target change clears congestion ceiling.
    auto user_change = cc.SetVideoTargetBitrate(
        DataRate::BitsPerSec(80'000'000), Timestamp::Millis(5650));
    ok &= Expect(
        user_change.target_rate &&
            user_change.target_rate->target_rate.bps() == 80'000'000,
        "explicit target bitrate change should clear LAN congestion ceiling");
  }

  return ok ? 0 : 1;
}
