#include "ice_transport.h"
#include "video_frame_rate.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>

#include "common.h"
#include "ice_route.h"
#include "lan_low_latency_policy.h"
#include "log.h"
#include "nice/punch.h"
#include "rtp_extension_negotiation.h"
#include "opus_red.h"
#include "rtp_fec.h"
#include "rtp_header_extension.h"
#include "rtx_ssrc_mapping.h"

using nlohmann::json;

namespace minirtc {
namespace {

constexpr char kSupportsDataOnly[] = "a=x-minirtc-data-only:supported";
constexpr char kRequiresDataOnly[] = "a=x-minirtc-data-only:required";
constexpr char kHevcAggregation[] = "a=x-minirtc-h265-ap:1";

const char* CandidateTypeName(NiceCandidateType type) {
  switch (type) {
    case NICE_CANDIDATE_TYPE_HOST:
      return "host";
    case NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE:
      return "srflx";
    case NICE_CANDIDATE_TYPE_PEER_REFLEXIVE:
      return "prflx";
    case NICE_CANDIDATE_TYPE_RELAYED:
      return "relay";
  }
  return "unknown";
}

const char* CandidateTransportName(NiceCandidateTransport transport) {
  switch (transport) {
    case NICE_CANDIDATE_TRANSPORT_UDP:
      return "udp";
    case NICE_CANDIDATE_TRANSPORT_TCP_ACTIVE:
      return "tcp-active";
    case NICE_CANDIDATE_TRANSPORT_TCP_PASSIVE:
      return "tcp-passive";
    case NICE_CANDIDATE_TRANSPORT_TCP_SO:
      return "tcp-so";
  }
  return "unknown";
}

const char* CandidateRelayProtocol(const NiceCandidate* candidate)
{
    NiceRelayType type;
    if (!nice_candidate_relay_type(candidate, &type)) {
        return "";
    }
    switch (type) {
        case NICE_RELAY_TYPE_TURN_UDP:
            return "UDP";
        case NICE_RELAY_TYPE_TURN_TCP:
            return "TCP";
        case NICE_RELAY_TYPE_TURN_TLS:
            return "TLS";
    }
    return "";
}

// Estimate the local wire cost. Only a local TURN allocation wraps packets
// in ChannelData. Stream transports may coalesce records or add TCP options.
size_t NetworkOverheadBytes(const NiceCandidate& local,
                            std::string_view relay_protocol) {
  const auto& address = nice_address_is_valid(&local.base_addr)
                            ? local.base_addr : local.addr;
  const size_t ip = nice_address_ip_version(&address) == 6 ? 40 : 20;
  const bool turn = local.type == NICE_CANDIDATE_TYPE_RELAYED;
  const bool tcp = turn ? relay_protocol == "TCP" || relay_protocol == "TLS"
                        : local.transport != NICE_CANDIDATE_TRANSPORT_UDP;
  const size_t channel_data = turn ? 4 : 0;
  const size_t tls_record = turn && relay_protocol == "TLS" ? 22 : 0;
  return ip + (tcp ? 20 : 8) + channel_data + tls_record;
}

std::string CandidateAddress(const NiceAddress& address) {
  char ip[NICE_ADDRESS_STRING_LEN] = {};
  nice_address_to_string(&address, ip);
  const std::string host = nice_address_ip_version(&address) == 6
                               ? "[" + std::string(ip) + "]" : ip;
  return host + ":" +
         std::to_string(nice_address_get_port(&address));
}

std::string Trim(std::string value) {
  const auto is_space = [](unsigned char c) { return std::isspace(c); };
  value.erase(value.begin(),
              std::find_if_not(value.begin(), value.end(), is_space));
  value.erase(std::find_if_not(value.rbegin(), value.rend(), is_space).base(),
              value.end());
  return value;
}

std::optional<uint32_t> ParseUint32(std::string_view value) {
  if (value.empty()) {
    return std::nullopt;
  }
  uint32_t parsed = 0;
  const auto result =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (result.ec != std::errc() ||
      result.ptr != value.data() + value.size()) {
    return std::nullopt;
  }
  return parsed;
}

std::string GetMediaSection(const std::string& sdp,
                            const std::string& media_tag) {
  const size_t start = sdp.find("m=" + media_tag);
  if (start == std::string::npos) {
    return {};
  }
  const size_t end = sdp.find("\nm=", start + 1);
  return sdp.substr(start, end == std::string::npos ? std::string::npos
                                                    : end - start);
}

std::string OpusAttributes(bool red) {
  std::string attributes = "a=rtpmap:111 opus/48000/2\r\n"
                           "a=fmtp:111 useinbandfec=1\r\na=ptime:10\r\n";
  if (red) {
    attributes += std::string(opus_red::kRtpMap) + "\r\n" +
                  opus_red::kFormat + "\r\n" + opus_red::kProfile + "\r\n";
  }
  return attributes;
}

std::string GetSessionSection(const std::string& sdp) {
  const size_t media_start = sdp.find("m=");
  return sdp.substr(0, media_start);
}

bool HasExtmap(const std::string& sdp_section) {
  constexpr std::string_view kExtmapPrefix = "a=extmap:";
  std::istringstream lines(sdp_section);
  std::string line;
  while (std::getline(lines, line)) {
    if (Trim(line).rfind(kExtmapPrefix.data(), 0) == 0) {
      return true;
    }
  }
  return false;
}

RtpExtensionDirection GetMediaDirection(const std::string& media_section) {
  std::istringstream lines(media_section);
  std::string line;
  while (std::getline(lines, line)) {
    line = Trim(line);
    if (line == "a=sendonly") {
      return RtpExtensionDirection::kSendOnly;
    }
    if (line == "a=recvonly") {
      return RtpExtensionDirection::kRecvOnly;
    }
    if (line == "a=inactive") {
      return RtpExtensionDirection::kInactive;
    }
  }
  return RtpExtensionDirection::kSendRecv;
}

AbsoluteSendTimeExtensionIds GetAbsoluteSendTimeExtensionIds(
    const std::string& sdp, const std::string& media_tag) {
  const std::string media_section = GetMediaSection(sdp, media_tag);
  const std::string session_section = GetSessionSection(sdp);
  const bool has_media_extmap = HasExtmap(media_section);
  const bool has_session_extmap = HasExtmap(session_section);
  if (has_media_extmap && has_session_extmap) {
    AbsoluteSendTimeExtensionIds invalid_ids;
    invalid_ids.valid = false;
    return invalid_ids;
  }
  if (has_media_extmap) {
    return ParseRemoteAbsoluteSendTimeExtension(
        media_section, GetMediaDirection(media_section));
  }
  return ParseRemoteAbsoluteSendTimeExtension(session_section);
}

struct VideoTransportCapabilities {
  bool hevc_aggregation = false;
  rtp::PAYLOAD_TYPE rtx_pt = rtp::UNDEFINED;
  bool nack = false;
  bool fir = false;
  bool reduced_size_rtcp = false;
};

VideoTransportCapabilities ParseVideoTransportCapabilitiesForRtx(
    const std::string& video_section, int media_payload_type,
    rtp::PAYLOAD_TYPE rtx_pt) {
  VideoTransportCapabilities capabilities;
  if (video_section.empty()) {
    return capabilities;
  }

  const std::string rtx_payload_type = std::to_string(rtx_pt);
  const std::string media_payload = std::to_string(media_payload_type);
  const std::string rtpmap_prefix =
      "a=rtpmap:" + rtx_payload_type + " ";
  const std::string fmtp_prefix = "a=fmtp:" + rtx_payload_type + " ";
  const std::string nack_feedback =
      "a=rtcp-fb:" + media_payload + " nack";
  const std::string fir_feedback =
      "a=rtcp-fb:" + media_payload + " ccm fir";
  bool payload_on_media_line = false;
  bool has_rtx_mapping = false;
  bool has_matching_apt = false;
  bool conflicting_apt = false;
  bool has_nack_feedback = false;

  std::istringstream lines(video_section);
  std::string line;
  while (std::getline(lines, line)) {
    line = Trim(line);
    if (line.rfind("m=video ", 0) == 0) {
      std::istringstream fields(line);
      std::string tag, port, protocol, field;
      fields >> tag >> port >> protocol;
      while (fields >> field) {
        payload_on_media_line |= field == rtx_payload_type;
      }
    }

    if (line.rfind(rtpmap_prefix, 0) == 0) {
      std::string codec = Trim(line.substr(rtpmap_prefix.size()));
      std::transform(codec.begin(), codec.end(), codec.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      has_rtx_mapping = codec == "rtx/90000";
    }

    if (line.rfind(fmtp_prefix, 0) == 0) {
      std::istringstream parameters(line.substr(fmtp_prefix.size()));
      std::string parameter;
      while (std::getline(parameters, parameter, ';')) {
        parameter = Trim(parameter);
        const size_t separator = parameter.find('=');
        if (separator != std::string::npos &&
            Trim(parameter.substr(0, separator)) == "apt") {
          if (Trim(parameter.substr(separator + 1)) == media_payload)
            has_matching_apt = true;
          else
            conflicting_apt = true;
        }
      }
    }

    has_nack_feedback |= line == nack_feedback || line == "a=rtcp-fb:* nack";
    capabilities.fir |=
        line == fir_feedback || line == "a=rtcp-fb:* ccm fir";
    capabilities.reduced_size_rtcp |= line == "a=rtcp-rsize";
  }

  capabilities.hevc_aggregation =
      media_payload_type == rtp::H265 &&
      SupportsUniqueIceAttribute(video_section, "a=x-minirtc-h265-ap:",
                                 kHevcAggregation);
  if (payload_on_media_line && has_rtx_mapping && has_matching_apt &&
      !conflicting_apt)
    capabilities.rtx_pt = rtx_pt;
  capabilities.nack = capabilities.rtx_pt != rtp::UNDEFINED && has_nack_feedback;
  return capabilities;
}

VideoTransportCapabilities ParseVideoTransportCapabilities(
    const std::string& video_section, int media_pt) {
  auto caps = ParseVideoTransportCapabilitiesForRtx(
      video_section, media_pt, rtp::VideoRtxPayloadType(media_pt));
  if (caps.rtx_pt == rtp::UNDEFINED &&
      (media_pt == rtp::H264 || media_pt == rtp::AV1)) {
    caps = ParseVideoTransportCapabilitiesForRtx(
        video_section, media_pt, rtp::SECONDARY_RTX);
  }
  return caps;
}

std::string BuildVideoTransportAttributes(int media_pt,
                                          rtp::PAYLOAD_TYPE rtx_pt,
                                          bool include_nack,
                                          bool include_fir,
                                          bool include_reduced_size_rtcp) {
  const std::string media_payload = std::to_string(media_pt);
  std::string attributes;
  if (media_pt == rtp::H265) attributes += "a=rtpmap:" + media_payload + " H265/90000\n";
  if (rtx_pt != rtp::UNDEFINED) {
    const std::string rtx_payload = std::to_string(rtx_pt);
    attributes += "a=rtpmap:" + rtx_payload + " rtx/90000\n";
    attributes +=
        "a=fmtp:" + rtx_payload + " apt=" + media_payload + "\n";
  }
  if (include_nack) {
    attributes += "a=rtcp-fb:" + media_payload + " nack\n";
  }
  if (include_fir) {
    attributes += "a=rtcp-fb:" + media_payload + " ccm fir\n";
  }
  if (include_reduced_size_rtcp) {
    attributes += "a=rtcp-rsize\n";
  }
  return attributes;
}

void ConfigureMediaSection(std::string& sdp, const std::string& media_tag,
                           const std::string& capability,
                           const std::string& attributes) {
  const size_t section_start = sdp.find("m=" + media_tag);
  if (section_start == std::string::npos) {
    return;
  }

  size_t media_line_end = sdp.find('\n', section_start);
  if (media_line_end == std::string::npos) {
    media_line_end = sdp.size();
  }
  const size_t replace_pos = sdp.find("ICE/SDP", section_start);
  if (replace_pos != std::string::npos && replace_pos < media_line_end) {
    sdp.replace(replace_pos, strlen("ICE/SDP"), capability);
  }

  const size_t next_section = sdp.find("\nm=", section_start + 1);
  const size_t insert_pos =
      next_section == std::string::npos ? sdp.size() : next_section + 1;
  sdp.insert(insert_pos, attributes);
}

}  // namespace

IceTransport::IceTransport(
    std::shared_ptr<SystemClock> clock, bool offer_peer,
    std::string& transmission_id, std::string& user_id,
    std::string& remote_user_id,
    std::shared_ptr<SignalSender> ice_ws_transmission,
    StatusCallback on_ice_status_change,
    void* user_data)
    : clock_(clock),
      offer_peer_(offer_peer),
      transmission_id_(transmission_id),
      user_id_(user_id),
      remote_user_id_(remote_user_id),
      ice_ws_transport_(ice_ws_transmission),
      on_ice_status_change_(on_ice_status_change),
      user_data_(user_data) {
  receiver_rtt_ssrc_ = GenerateUniqueSsrc();
}

IceTransport::~IceTransport() {
  is_closed_ = true;
  if (ice_io_statistics_) ice_io_statistics_->Stop();
  SSRCManager::Instance().DeleteSsrc(receiver_rtt_ssrc_);
}

int IceTransport::SetLocalCapabilities(
    bool hardware_acceleration, bool native_video_output,
    bool use_trickle_ice, bool use_reliable_ice, MiniRtcTurnMode turn_mode,
    bool enable_srtp,
    MiniRtcVideoContentType video_content_type, MiniRtcVideoQuality video_quality,
    int video_frame_rate,
    MiniRtcVideoDegradationPreference video_degradation_preference,
    rtp::PAYLOAD_TYPE prefered_video_payload_type,
    std::vector<int>& video_payload_types,
    std::vector<int>& audio_payload_types,
    StartingBitrates starting_bitrates, bool disable_receiver_padding_probing,
    bool desktop_realtime_rate_control) {
  starting_bitrates_ = starting_bitrates;
  disable_receiver_padding_probing_ = disable_receiver_padding_probing;
  desktop_realtime_rate_control_ = desktop_realtime_rate_control;
  hardware_acceleration_ = hardware_acceleration;
  native_video_output_ = native_video_output;
  use_trickle_ice_ = use_trickle_ice;
  use_reliable_ice_ = use_reliable_ice;
  turn_mode_ = turn_mode;
  enable_srtp_ = enable_srtp;
  video_content_type_ = video_content_type;
  video_quality_ = video_quality;
  video_frame_rate_ = NormalizeVideoFrameRate(video_frame_rate);
  video_degradation_preference_ = video_degradation_preference;
  prefered_video_payload_type_ = prefered_video_payload_type;
  support_video_payload_types_ = video_payload_types;
  support_audio_payload_types_ = audio_payload_types;
  support_data_payload_types_ = {rtp::PAYLOAD_TYPE::DATA};
  return 0;
}

int IceTransport::InitIceTransmission(
    const IceServerConfiguration& ice_config) {
  if (!direct_policy_.enabled() && !ice_config.Fresh()) return -1;
  using_network_proxy_ = static_cast<bool>(ice_config.proxy);
  ice_agent_ = std::make_unique<IceAgent>(
      offer_peer_, use_trickle_ice_, use_reliable_ice_, turn_mode_,
      enable_srtp_, ice_config, direct_policy_,
      IcePathCache::Peers{user_id_, remote_user_id_, ice_config.path_cache_scope,
                          ice_config.path_cache_directory});

  ice_io_statistics_ = std::make_unique<IOStatistics>(
      [this](const IOStatistics::NetTrafficStats& net_traffic_stats) {
        const auto rtt_ms = ice_io_statistics_->TakeRttMs();
        if (rtt_ms) last_rtt_ms_ = *rtt_ms;
        // A receive-only peer cannot derive RTT from its own media SRs.
        // Probe once per reporting interval, independent of audio/video sends.
        if (!is_closed_ && ice_agent_) {
          const int64_t now_us = clock_->CurrentTimeUs();
          const auto probe = receiver_rtt_.Probe(
              receiver_rtt_ssrc_, clock_->MonotonicTimeUsToNtp(now_us), now_us);
          ice_agent_->Send(reinterpret_cast<const char*>(probe.data()),
                           probe.size());
        }
        if (on_receive_net_status_report_) {
          MiniRtcNetTrafficStats minirtc_net_traffic_stats{};
          // IOStatistics contains counters only; transport state is appended
          // to the public report and must not be copied from that buffer.
          static_assert(offsetof(MiniRtcNetTrafficStats, srtp_active) ==
                        sizeof(IOStatistics::NetTrafficStats));
          memcpy(&minirtc_net_traffic_stats, &net_traffic_stats,
                 sizeof(net_traffic_stats));
          minirtc_net_traffic_stats.srtp_active =
              ice_transport_controller_ &&
              ice_transport_controller_->IsSrtpActive();
          minirtc_net_traffic_stats.rtt_ms = rtt_ms.value_or(-1);
          if (ice_transport_controller_)
            ice_transport_controller_->PopulateVideoCodecStats(
                minirtc_net_traffic_stats);
          ReportNetworkStats(minirtc_net_traffic_stats);
        }
      });

  ice_agent_->SetDirectErrorCallback(direct_error_);
  const int init_result = ice_agent_->CreateIceAgent(
      [](NiceAgent* agent, guint stream_id, guint component_id,
         NiceComponentState state, MiniRtcIceFailure failure, gpointer user_ptr) {
        static_cast<IceTransport*>(user_ptr)->OnIceStateChange(
            agent, stream_id, component_id, state, failure);
      },
      [](NiceAgent* agent, NiceCandidate* candidate, gpointer user_ptr) {
        static_cast<IceTransport*>(user_ptr)->OnNewLocalCandidate(
            agent, candidate);
      },
      [](NiceAgent* agent, guint stream_id, gpointer user_ptr) {
        static_cast<IceTransport*>(user_ptr)->OnGatheringDone(agent, stream_id,
                                                              user_ptr);
      },
      [](NiceAgent* agent, guint stream_id, guint component_id,
         const char* lfoundation, const char* rfoundation, gpointer user_ptr) {
        static_cast<IceTransport*>(user_ptr)->OnNewSelectedPair(
            agent, stream_id, component_id, lfoundation, rfoundation, user_ptr);
      },
      [](NiceAgent* agent, guint stream_id, guint component_id, guint size,
         gchar* buffer, gpointer user_ptr) {
        static_cast<IceTransport*>(user_ptr)->OnReceiveBuffer(
            agent, stream_id, component_id, size, buffer, user_ptr);
      },
      [](gpointer user_ptr) {
        return static_cast<IceTransport*>(user_ptr)->OnDtlsHandshakeDone(user_ptr);
      },
      this);

  if (init_result != 0) {
    LOG_ERROR("ICE agent initialization failed; aborting transmission");
    return init_result;
  }

  ice_transport_controller_ = std::make_shared<IceTransportController>(
      clock_, ice_agent_, ice_io_statistics_, enable_srtp_, video_quality_,
      video_frame_rate_, video_content_type_, video_degradation_preference_,
      starting_bitrates_, disable_receiver_padding_probing_, desktop_realtime_rate_control_);

  return 0;
}

void IceTransport::OnIceStateChange(NiceAgent* agent, guint stream_id,
                                    guint component_id,
                                    NiceComponentState state,
                                    MiniRtcIceFailure failure) {
  if (!is_closed_) {
    LOG_INFO("ICE state change: {}", nice_component_state_to_string(state));
    LOG_DEBUG("[{}->{}] ICE state change: {}", user_id_, remote_user_id_,
              nice_component_state_to_string(state));
    state_.store(state);
    const IcePathAvailabilityChange availability_change =
        component_state_tracker_.Update(state);

    if (availability_change ==
        IcePathAvailabilityChange::BecameAvailable) {
      ice_io_statistics_->Start();
      if (ice_transport_controller_) {
        ice_transport_controller_->UpdateNetworkAvaliablity(true);
      }
    } else if (availability_change ==
               IcePathAvailabilityChange::BecameUnavailable) {
      if (ice_transport_controller_) {
        ice_transport_controller_->UpdateNetworkAvaliablity(false);
      }
    } else if (component_state_tracker_.IsUsable() &&
               state != NICE_COMPONENT_STATE_READY) {
      LOG_INFO("ICE recheck entered [{}]; retaining established media path",
               nice_component_state_to_string(state));
    }

    if (state == NICE_COMPONENT_STATE_READY) {
      if (ice_agent_->StartDtls(offer_peer_) != 0) return;
      if (enable_srtp_) {
        MaybeReportSecureReady();
        return;
      }
    } else if (secure_ready_reported_ && component_state_tracker_.IsUsable()) {
      // Background ICE checks must not move an established session back
      // to Gathering/Connecting in the application.
      return;
    }
    if (state == NICE_COMPONENT_STATE_FAILED) {
      const auto last = last_media_us_.load();
      LOG_WARN("ICE terminal reason={} media_age_ms={} last_rtt_ms={}",
               static_cast<int>(failure), last ? (clock_->CurrentTimeUs() - last) / 1000 : -1,
               last_rtt_ms_.load());
    }
    on_ice_status_change_(nice_component_state_to_string(state),
                          remote_user_id_, failure);
  }
}

void IceTransport::OnNewLocalCandidate(NiceAgent* agent, NiceCandidate* cand) {
  if (!use_trickle_ice_ || !cand) return;
  if (direct_policy_.enabled()) {
    NiceAddress pinned{};
    const bool valid = nice_address_set_from_string(
        &pinned, direct_policy_.local_address.c_str());
    if (cand->type != NICE_CANDIDATE_TYPE_HOST ||
        cand->transport != NICE_CANDIDATE_TRANSPORT_UDP ||
        cand->component_id != NICE_COMPONENT_TYPE_RTP || !valid ||
        !nice_address_equal_no_port(&cand->addr, &pinned) ||
        (nice_address_ip_version(&pinned) == 6 &&
         cand->addr.s.ip6.sin6_scope_id != pinned.s.ip6.sin6_scope_id)) {
      if (direct_error_) direct_error_(MiniRtcDirectNetworkPolicyFailed);
      return;
    }
  }
  std::lock_guard<std::mutex> lock(local_candidate_mutex_);
  if (is_closed_ || local_gathering_done_sent_) return;
  gchar* sdp = nice_agent_generate_local_candidate_sdp(agent, cand);
  if (!sdp) {
    LOG_WARN("Failed to serialize local ICE candidate");
    return;
  }
  const std::string candidate_sdp(sdp);
  g_free(sdp);
  if (!seen_local_candidate_sdps_.insert(candidate_sdp).second) return;

  LOG_DEBUG("[{}->{}] local ICE candidate type={} transport={} address={} base={}",
           user_id_, remote_user_id_, CandidateTypeName(cand->type),
           CandidateTransportName(cand->transport), CandidateAddress(cand->addr),
           CandidateAddress(cand->base_addr));
  SendLocalCandidateLocked(candidate_sdp);
}

void IceTransport::SendLocalCandidateLocked(const std::string& sdp) {
  if (is_closed_ || !ice_ws_transport_) return;
  if (hold_local_candidates_) {
    pending_local_candidates_.push_back(sdp);
    return;
  }
  json message = {{"type", "new_candidate"},
                  {"transmission_id", transmission_id_},
                  {"user_id", user_id_},
                  {"remote_user_id", remote_user_id_},
                  {"sdp", sdp},
                  {"ufrag", local_ice_username_}};
  ice_ws_transport_->Send(message.dump());
}

void IceTransport::OnGatheringDone(NiceAgent* agent, guint stream_id,
                                   gpointer user_ptr) {
  size_t host_count = 0;
  size_t srflx_count = 0;
  size_t relay_count = 0;
  GSList* candidates = nice_agent_get_local_candidates(
      agent, stream_id, NICE_COMPONENT_TYPE_RTP);
  for (GSList* item = candidates; item != nullptr; item = item->next) {
    auto* candidate = static_cast<NiceCandidate*>(item->data);
    if (candidate->type == NICE_CANDIDATE_TYPE_HOST) {
      ++host_count;
    } else if (candidate->type == NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE) {
      ++srflx_count;
    } else if (candidate->type == NICE_CANDIDATE_TYPE_RELAYED) {
      ++relay_count;
    }
  }
  g_slist_free_full(candidates,
                    reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  LOG_INFO("ICE gathering done: host={} srflx={} relay={}", host_count,
           srflx_count, relay_count);

  if (use_trickle_ice_) {
    std::lock_guard<std::mutex> lock(local_candidate_mutex_);
    if (local_gathering_done_sent_) return;
    local_gathering_done_sent_ = true;
    // Reuse the established candidate message so signaling servers which
    // whitelist message types can forward the RFC 8838 completion marker.
    SendLocalCandidateLocked("a=end-of-candidates\r\n");
  }

  if (using_network_proxy_ && relay_count == 0) {
    LOG_WARN("Proxy TURN gathering completed without a relay candidate");
    on_ice_status_change_("proxy_relay_unavailable", remote_user_id_, MiniRtcIceFailureUnknown);
    return;
  }

  if (!use_trickle_ice_) {
    if (offer_peer_) {
      SendOffer();
    } else {
      SendAnswer();
    }
  }
}

void IceTransport::OnNewSelectedPair(NiceAgent* agent, guint stream_id,
                                     guint component_id,
                                     const char* lfoundation,
                                     const char* rfoundation,
                                     gpointer user_ptr) {
  LOG_DEBUG("new selected pair: [{}] [{}]", lfoundation, rfoundation);
  NiceCandidate* local = nullptr;
  NiceCandidate* remote = nullptr;
  if (!nice_agent_get_selected_pair(agent, stream_id, component_id, &local,
                                    &remote) ||
      local == nullptr || remote == nullptr) {
    LOG_WARN("Selected ICE pair is not available yet");
    return;
  }
  LOG_INFO("Selected ICE path: local={}/{} remote={}/{}",
           CandidateTypeName(local->type),
           CandidateTransportName(local->transport),
           CandidateTypeName(remote->type),
           CandidateTransportName(remote->transport));
  const auto relay_protocol = CandidateRelayProtocol(local);
  LOG_INFO("Selected local TURN transport: {}", relay_protocol);
  const auto local_address = CandidateAddress(local->addr);
  const auto remote_address = CandidateAddress(remote->addr);
  LOG_DEBUG("Selected ICE addresses: local={} remote={}", local_address, remote_address);
  char local_ip[NICE_ADDRESS_STRING_LEN] = {};
  char remote_ip[NICE_ADDRESS_STRING_LEN] = {};
  nice_address_to_string(&local->addr, local_ip);
  nice_address_to_string(&remote->addr, remote_ip);
  const bool relay = local->type == NICE_CANDIDATE_TYPE_RELAYED ||
                     remote->type == NICE_CANDIDATE_TYPE_RELAYED;
  const bool host_direct =
      !relay && local->type == NICE_CANDIDATE_TYPE_HOST &&
      remote->type == NICE_CANDIDATE_TYPE_HOST &&
      local->transport == NICE_CANDIDATE_TRANSPORT_UDP &&
      remote->transport == NICE_CANDIDATE_TRANSPORT_UDP &&
      LanLowLatencyPolicy::IsLanAddressPair(local_ip, remote_ip) &&
      IsOnLinkIceRoute(local->addr.s.addr, remote->addr.s.addr);
  TraversalType previous;
  {
    std::lock_guard lock(selected_pair_mutex_);
    previous = traversal_type_;
    traversal_type_ = relay ? TraversalType::TRelay : TraversalType::TP2P;
    local_endpoint_ = relay ? "" : local_address;
    relay_protocol_ = CandidateRelayProtocol(local);
    remote_endpoint_ = relay ? "" : remote_address;
  }
  if (on_selected_route_ && previous != (relay ? TraversalType::TRelay : TraversalType::TP2P))
    on_selected_route_(relay);
  if (relay) {
    LOG_INFO("Traversal using relay server");
    if (previous != TraversalType::TRelay &&
        g_object_class_find_property(G_OBJECT_GET_CLASS(agent),
                                     "relay-upgrade-timeout") != nullptr) {
      guint upgrade_window_ms = 0;
      g_object_get(agent, "relay-upgrade-timeout", &upgrade_window_ms, nullptr);
      if (upgrade_window_ms > 0) {
        LOG_INFO(
            "Keep relay active while checking direct paths for up to {} ms",
            upgrade_window_ms);
      }
    }
  } else {
    if (previous == TraversalType::TRelay) {
      LOG_INFO("ICE relay upgraded to P2P without restarting media");
    }
    LOG_INFO("Traversal using p2p");
  }
  if (ice_transport_controller_) {
    // A selected-pair change can alter path asymmetry. Discard calibrations
    // and outstanding exchanges from the previous path, even for P2P -> P2P.
    receiver_rtt_.Reset();
    ice_transport_controller_->ResetTransportClockOffset();
    const auto rtt_us =
        nice_agent_get_selected_rtt_us(agent, stream_id, component_id);
    ice_transport_controller_->SetRelayPath(
        relay, host_direct, rtt_us / 1000,
        NetworkOverheadBytes(*local, relay_protocol));
  }
  auto net_traffic_stats = MiniRtcEmptyNetTrafficStats();
  net_traffic_stats.srtp_active = ice_transport_controller_ &&
                                ice_transport_controller_->IsSrtpActive();

  ReportNetworkStats(net_traffic_stats);
}

void IceTransport::ReportNetworkStats(MiniRtcNetTrafficStats& stats) {
  if (!on_receive_net_status_report_) return;
  MiniRtcTraversalMode mode;
  {
    std::lock_guard lock(selected_pair_mutex_);
    mode = static_cast<MiniRtcTraversalMode>(traversal_type_);
    std::snprintf(stats.relay_protocol, sizeof(stats.relay_protocol), "%s", relay_protocol_.c_str());
    std::snprintf(stats.local_endpoint, sizeof(stats.local_endpoint), "%s",
                  local_endpoint_.c_str());
    std::snprintf(stats.remote_endpoint, sizeof(stats.remote_endpoint), "%s",
                  remote_endpoint_.c_str());
  }
  on_receive_net_status_report_(user_id_.data(), user_id_.size(), mode, &stats,
                                remote_user_id_.data(), remote_user_id_.size(),
                                user_data_);
}

int IceTransport::OnDtlsHandshakeDone(gpointer user_ptr) {
  if (!enable_srtp_) return 0;
  if (!ice_transport_controller_) return MiniRtcDirectSrtpInstallFailed;
  const int error = ice_transport_controller_->OnDtlsHandshakeDone(user_ptr);
  if (error) return error;
  if (!ice_transport_controller_->IsSrtpActive())
    return MiniRtcDirectSrtpInstallFailed;
  MaybeReportSecureReady();
  return 0;
}

void IceTransport::MaybeReportSecureReady() {
  // Managed ICE may finish DTLS while still CONNECTED, or become READY
  // before the peer's final flight. Both orderings share this single gate.
  if (!is_closed_ && component_state_tracker_.IsUsable() &&
      ice_transport_controller_ && ice_transport_controller_->IsSrtpActive() &&
      !secure_ready_reported_.exchange(true)) {
    on_ice_status_change_("secure_ready", remote_user_id_, MiniRtcIceFailureUnknown);
  }
}

uint32_t GetRtpSsrc(const char* buffer, size_t size) {
  uint32_t ssrc = 0;
  if (size >= 12) {
    memcpy(&ssrc, buffer + 8, 4);
    ssrc = ntohl(ssrc);
  }
  return ssrc;
}

void IceTransport::OnReceiveBuffer(NiceAgent* agent, guint stream_id,
                                   guint component_id, guint size,
                                   gchar* buffer, gpointer user_ptr) {
  if (is_closed_ || !buffer) {
    return;
  }

  const int64_t arrival_us = clock_->CurrentTimeUs();
  int len = static_cast<int>(size);
  uint32_t ssrc = 0;
  const uint8_t* data = reinterpret_cast<const uint8_t*>(buffer);

  // check is RTCP packet or not
  if (CheckIsRtcpPacket(buffer, size)) {
    RtcpPacketInfo info;
    ParseRtcpPacket(data, size, &info);
    return;
  }

  // RTCP can be shorter than the fixed RTP header, so check after demux.
  if (size < kFixedHeaderSize) {
    return;
  }

  // The negotiated mode is fixed for this transport. Legacy peers send
  // audio/data in plaintext even when their video uses SRTP.
  const bool is_data = CheckIsDataPacket(buffer, size);
  if (data_only_ && !is_data) return;
  const bool is_audio_or_data = is_data || CheckIsAudioPacket(buffer, size);
  if (enable_srtp_ && (audio_data_srtp_enabled_ || !is_audio_or_data)) {
    // The peer can finish DTLS first. Its early packets have no local
    // SRTP context yet and must never be interpreted as plaintext.
    if (!ice_transport_controller_->IsSrtpActive()) return;
    const int result = ice_transport_controller_->DecryptIncomingPacket(
        reinterpret_cast<uint8_t*>(buffer), &len, &ssrc);
    if (result < 0) {
      uint8_t payload_type = buffer[1] & 0x7F;
      LOG_ERROR("SRTP unprotect failed for SSRC {} [{} {}]: {} ({})", ssrc,
                payload_type, size,
                SrtpEngine::ErrToStr(static_cast<srtp_err_status_t>(-result)),
                -result);
      return;
    }
    size = static_cast<guint>(len);
  } else {
    if (!CheckIsRtpPacket(buffer, size)) {
      uint8_t payload_type = buffer[1] & 0x7F;
      LOG_ERROR("Unknown packet [{} {}]", payload_type, size);
      return;
    }
    ssrc = GetRtpSsrc(buffer, size);
  }

  if (CheckIsVideoPacket(buffer, size)) {
    last_media_us_ = arrival_us;
    ice_transport_controller_->OnReceiveVideoRtpPacket(buffer, size, ssrc, arrival_us);
  } else if (CheckIsAudioPacket(buffer, size)) {
    last_media_us_ = arrival_us;
    ice_transport_controller_->OnReceiveAudioRtpPacket(buffer, size, ssrc);
  } else if (CheckIsDataPacket(buffer, size)) {
    for (const auto& kv : data_senders_ssrc_) {
      if (kv.second == ssrc) {
        ice_transport_controller_->OnReceiveDataAckRtpPacket(buffer, size, ssrc,
                                                             kv.first);
        return;
      }
    }

    ice_transport_controller_->OnReceiveDataRtpPacket(buffer, size, ssrc);
  }
}

bool IceTransport::ParseRtcpPacket(const uint8_t* buffer, size_t size,
                                   RtcpPacketInfo* rtcp_packet_info) {
  if (!buffer || !rtcp_packet_info || size == 0) {
    return false;
  }

  const uint8_t* next_block = buffer;
  size_t remaining = size;
  bool valid = true;
  while (remaining > 0) {
    RtcpCommonHeader rtcp_block;
    if (!rtcp_block.Parse(next_block, remaining)) {
      return false;
    }
    const size_t block_size = rtcp_block.packet_size();
    if (block_size == 0 || block_size > remaining) {
      return false;
    }
    bool block_valid = true;
    switch (rtcp_block.type()) {
      case 207:  // RFC 3611 extended report.
        block_valid = HandleExtendedReport(rtcp_block);
        break;
      case RtcpPacket::RtcpPayloadType::SR:
        block_valid = HandleSenderReport(rtcp_block, rtcp_packet_info);
        break;
      case RtcpPacket::RtcpPayloadType::RR:
        block_valid = HandleReceiverReport(rtcp_block, rtcp_packet_info);
        break;
      case RtpFeedback::kPacketType:
        switch (rtcp_block.fmt()) {
          case webrtc::rtcp::CongestionControlFeedback::kFeedbackMessageType:
            block_valid =
                HandleCongestionControlFeedback(rtcp_block, rtcp_packet_info);
            break;
          case webrtc::rtcp::Nack::kFeedbackMessageType:
            block_valid = HandleNack(rtcp_block, rtcp_packet_info);
            break;
          default:
            break;
        }
        break;
      case webrtc::rtcp::Fir::kPacketType:
        if (rtcp_block.fmt() ==
            webrtc::rtcp::Fir::kFeedbackMessageType) {
          block_valid = HandleFir(rtcp_block, rtcp_packet_info);
        }
        break;
      default:
        break;
    }
    valid = valid && block_valid;
    next_block = rtcp_block.NextPacket();
    remaining -= block_size;
  }

  if (valid && ice_transport_controller_ &&
      !rtcp_packet_info->report_block_datas.empty()) {
    ice_transport_controller_->OnReceiverReport(
        rtcp_packet_info->report_block_datas);
  }
  return valid;
}

void IceTransport::HandleReportBlock(const RtcpReportBlock& rtcp_report_block,
                                     RtcpPacketInfo* packet_information,
                                     uint32_t remote_ssrc) {
  const int64_t now_us = clock_->CurrentTimeUs();
  const uint64_t now_ntp = clock_->MonotonicTimeUsToNtp(now_us);

  RtcpReportBlock report_block_data;

  report_block_data.SetReportBlock(remote_ssrc, rtcp_report_block,
                                   clock_->NtpToUtcTimeUs(now_ntp), now_us);

  uint32_t send_time_ntp = rtcp_report_block.LastSr();
  if (send_time_ntp != 0) {
    uint32_t delay_ntp = rtcp_report_block.DelaySinceLastSr();
    const uint32_t receive_time_ntp = SystemClock::CompactNtp(now_ntp);
    // RTT in 1/(2^16) seconds.
    uint32_t rtt_ntp = receive_time_ntp - delay_ntp - send_time_ntp;
    const int64_t rtt =
        SystemClock::CompactNtpIntervalToMilliseconds(rtt_ntp);
    report_block_data.AddRoundTripTimeSample(rtt);
    packet_information->rtt = rtt;
  }

  packet_information->report_block_datas.push_back(report_block_data);
}

bool IceTransport::HandleSenderReport(const RtcpCommonHeader& rtcp_block,
                                      RtcpPacketInfo* rtcp_packet_info) {
  SenderReport sender_report;
  if (!sender_report.Parse(rtcp_block)) {
    return false;
  }

  if (ice_transport_controller_) {
    ice_transport_controller_->OnSenderReport(sender_report);
  }
  return true;
}

bool IceTransport::HandleReceiverReport(const RtcpCommonHeader& rtcp_block,
                                        RtcpPacketInfo* rtcp_packet_info) {
  ReceiverReport receiver_report;
  if (!receiver_report.Parse(rtcp_block)) {
    return false;
  }

  const uint32_t remote_ssrc = receiver_report.SenderSsrc();
  rtcp_packet_info->remote_ssrc = remote_ssrc;

  for (const RtcpReportBlock& rtcp_report_block :
       receiver_report.GetReportBlocks()) {
    HandleReportBlock(rtcp_report_block, rtcp_packet_info, remote_ssrc);
  }

  return true;
}

bool IceTransport::HandleCongestionControlFeedback(
    const RtcpCommonHeader& rtcp_block, RtcpPacketInfo* rtcp_packet_info) {
  webrtc::rtcp::CongestionControlFeedback feedback;
  if (!feedback.Parse(rtcp_block) || feedback.packets().empty()) {
    return false;
  }
  // uint32_t first_media_source_ssrc = feedback.packets()[0].ssrc;
  // if (first_media_source_ssrc == local_media_ssrc() ||
  //     registered_ssrcs_.contains(first_media_source_ssrc)) {
  //   rtcp_packet_info->congestion_control_feedback.emplace(std::move(feedback));
  // }

  if (ice_transport_controller_) {
    ice_transport_controller_->OnCongestionControlFeedback(feedback);
  }
  return true;
}

bool IceTransport::HandleNack(const RtcpCommonHeader& rtcp_block,
                              RtcpPacketInfo* rtcp_packet_info) {
  webrtc::rtcp::Nack nack;
  if (!nack.Parse(rtcp_block)) {
    return false;
  }

  if (ice_transport_controller_) {
    ice_transport_controller_->OnReceiveNack(nack.media_ssrc(),
                                             nack.packet_ids());
    return true;
  }

  return false;
}

bool IceTransport::HandleFir(const RtcpCommonHeader& rtcp_block,
                             RtcpPacketInfo* rtcp_packet_info) {
  webrtc::rtcp::Fir fir;
  if (!fir.Parse(rtcp_block)) {
    return false;
  }

  if (ice_transport_controller_) {
    for (const auto& request : fir.requests()) {
      ice_transport_controller_->FullIntraRequest(
          request.ssrc, fir.sender_ssrc(), request.seq_nr);
    }
    return true;
  }

  return false;
}

bool IceTransport::HandleExtendedReport(const RtcpCommonHeader& block) {
  const int64_t arrival_us = clock_->CurrentTimeUs();
  ReceiverRtt::Report report;
  if (!ReceiverRtt::Parse(block.payload(), block.payload_size_bytes(), report))
    return false;
  if (report.NeedsReply() && ice_agent_) {
    const int64_t reply_us = clock_->CurrentTimeUs();
    const auto reply = ReceiverRtt::Reply(
        receiver_rtt_ssrc_, report.sender_ssrc, *report.reference_time,
        std::max<int64_t>(0, reply_us - arrival_us),
        clock_->MonotonicTimeUsToNtp(reply_us));
    ice_agent_->Send(reinterpret_cast<const char*>(reply.data()), reply.size());
  }
  for (const auto& reply : report.replies) {
    if (auto rtt =
            receiver_rtt_.Receive(reply, receiver_rtt_ssrc_, arrival_us)) {
      if (ice_transport_controller_) {
        ice_transport_controller_->OnTransportRtt(*rtt / 1000.0);
        // The matched probe supplies t1/t4, DLRR supplies t3-t2, and RRTR in
        // this same reply supplies t3. Never combine an unrelated SR arrival
        // with the latest RTT: SR queueing would be subtracted from video age.
        if (report.reference_time && *report.reference_time != 0) {
          const int64_t offset_us =
              arrival_us - clock_->NtpToUtcTimeUs(*report.reference_time) -
              *rtt / 2;
          ice_transport_controller_->OnTransportClockOffset(offset_us, *rtt);
          LOG_DEBUG("Transport timing: peer={} rtt_ms={} clock_offset_us={} "
                    "calibrated=true", remote_user_id_, *rtt / 1000.0, offset_us);
        } else {
          LOG_DEBUG("Transport timing: peer={} rtt_ms={} calibrated=false",
                    remote_user_id_, *rtt / 1000.0);
        }
      }
    }
  }
  return true;
}

int IceTransport::DestroyIceTransmission() {
  LOG_INFO("Destroy ICE transmission");
  if (ice_transport_controller_) ice_transport_controller_->StopVideoUpdates();
  is_closed_ = true;
  {
    std::lock_guard<std::mutex> lock(local_candidate_mutex_);
    pending_local_candidates_.clear();
  }

  if (on_ice_status_change_) {
    on_ice_status_change_("closed", remote_user_id_, MiniRtcIceFailureUnknown);
  }

  if (ice_io_statistics_) {
    ice_io_statistics_->Stop();
  }

  // Reject new RTP/RTCP writes before joining media workers. IceAgent::Send is
  // explicitly non-blocking, so any in-flight writer leaves promptly and the
  // controller can stop without waiting on libnice backpressure.
  if (ice_agent_) {
    ice_agent_->StopSending();
  }

  if (ice_transport_controller_) {
    ice_transport_controller_->Destroy();
  }

  return ice_agent_ ? ice_agent_->DestroyIceAgent() : 0;
}

int IceTransport::SetTransmissionId(const std::string& transmission_id) {
  transmission_id_ = transmission_id;

  return 0;
}

int IceTransport::JoinTransmission() {
  LOG_INFO("Join transmission");

  if (use_trickle_ice_) {
    SendOffer();
  } else {
    GatherCandidates();
  }
  return 0;
}

int IceTransport::GatherCandidates() {
  int ret = ice_agent_->GatherCandidates();
  if (ret < 0) {
    LOG_ERROR("Gather candidates failed");
  }
  return ret;
}

int IceTransport::SetRemoteSdp(const std::string& remote_sdp, const json& video_update) {
  const std::string remote_ufrag = GetIceUsername(remote_sdp);
  if (remote_ufrag.empty()) {
    LOG_ERROR("Remote SDP has no ICE username fragment");
    return -1;
  }
  if (!remote_ice_username_.empty() && remote_ice_username_ != remote_ufrag) {
    LOG_ERROR("Changed ICE credentials require a new ICE transport");
    return -1;
  }
  const bool requested = HasIceAttribute(remote_sdp, kRequiresDataOnly);
  const bool can_accept = !offer_peer_ && HasIceAttribute(remote_sdp, kSupportsDataOnly);
  const bool required = data_only_mode_ == MiniRtcDataOnlyRequired;
  if ((required && !requested && !can_accept) ||
      (requested && data_only_mode_ == MiniRtcDataOnlyDisabled)) {
    data_only_rejected_ = true;
    LOG_WARN("Peer does not support required data-only session");
    return -1;
  }
  if (remote_capabilities_got_ && data_only_ != (required || requested)) return -1;
  if (!remote_capabilities_got_ && (required || requested)) {
    data_only_ = true;
    video_stream_ids_.clear();
    audio_stream_ids_.clear();
    video_senders_ssrc_.clear();
    audio_senders_ssrc_.clear();
    ice_transport_controller_->UseDataOnly();
    LOG_INFO("Negotiated data-only transport");
  }
  update_remote_ = video_updates_ && video_update.is_object() &&
                   video_update.contains("version") && video_update["version"] == 1;
  std::string media_stream_sdp = GetRemoteCapabilities(remote_sdp);
  if (media_stream_sdp.empty()) {
    LOG_ERROR("Set remote sdp failed due to negotiation failed");
    return -1;
  }
  update_remote_receives_ = update_remote_ &&
      ((video_update.contains("receive") && video_update["receive"] == true) ||
       (!offer_peer_ && negotiated_video_pt_ == rtp::H264 &&
        video_update.contains("receive_h264") && video_update["receive_h264"] == true));

  // Capability extraction keeps only the video section, while the extension
  // can occur in any section of the full offer/answer.
  if (SupportsRelayUpgrade(remote_sdp) &&
      !SupportsRelayUpgrade(media_stream_sdp)) {
    media_stream_sdp += "\r\n" + std::string(kRelayUpgradeAttribute) + "\r\n";
  }
  if (SupportsP2pEnhancement(remote_sdp) &&
      !SupportsP2pEnhancement(media_stream_sdp)) {
    media_stream_sdp += "\r\n" + std::string(kP2pEnhancementAttribute) + "\r\n";
  }
  if (HasIceAttribute(remote_sdp, kSrtpKeyLayoutAttribute) &&
      !HasIceAttribute(media_stream_sdp, kSrtpKeyLayoutAttribute)) {
    media_stream_sdp += "\r\n" + std::string(kSrtpKeyLayoutAttribute) + "\r\n";
  }
  media_stream_sdp = PreserveUdpPunchCapability(remote_sdp, media_stream_sdp);
  if (ice_agent_->SetRemoteSdp(media_stream_sdp.c_str()) != 0) {
    return -1;
  }
  remote_sdp_ = remote_sdp;
  // LOG_INFO("[{}] set remote sdp", user_id_);

  remote_ice_username_ = remote_ufrag;

  if (offer_peer_ && use_trickle_ice_) {
    // No candidate, including end-of-candidates, precedes a valid Answer.
    // Serialize the flush with any concurrent libnice callback.
    std::lock_guard<std::mutex> lock(local_candidate_mutex_);
    hold_local_candidates_ = false;
    for (const auto& sdp : pending_local_candidates_)
      SendLocalCandidateLocked(sdp);
    pending_local_candidates_.clear();
  }

  auto pending_candidates = std::move(pending_remote_candidates_);
  pending_remote_candidates_.clear();
  for (const auto& candidate : pending_candidates) {
    if (AddRemoteCandidate(candidate.sdp, candidate.ufrag) != 0) {
      LOG_WARN("Failed to apply a queued remote ICE candidate");
    }
  }

  return 0;
}

int IceTransport::AddRemoteCandidate(const std::string& candidate_sdp,
                                     const std::string& candidate_ufrag) {
  auto signal = ParseIceCandidateSignal(candidate_sdp, candidate_ufrag);
  if (!signal) {
    LOG_WARN("Reject malformed ICE candidate signal");
    return -1;
  }

  if (!signal->ufrag.empty() && !remote_ice_username_.empty() &&
      signal->ufrag != remote_ice_username_) {
    LOG_WARN("Ignoring ICE candidate from another ICE generation");
    return 0;
  }

  if (remote_sdp_.empty()) {
    for (const auto& pending : pending_remote_candidates_) {
      if (pending.sdp == signal->sdp && pending.ufrag == signal->ufrag) return 0;
    }
    // Completion is queued in order with its generation, so a stale marker
    // cannot overwrite the current generation's completion before SDP arrives.
    if (pending_remote_candidates_.size() >= 256) {
      LOG_WARN("Remote ICE candidate queue limit reached before SDP");
      return -1;
    }
    pending_remote_candidates_.push_back(std::move(*signal));
    return 0;
  }

  if (signal->complete()) return SetRemoteCandidateGatheringDone(signal->ufrag);
  if (remote_gathering_done_) {
    LOG_WARN("Ignore candidate received after end-of-candidates");
    return 0;
  }
  if (!remote_candidate_keys_.insert(signal->sdp).second) {
    return 0;
  }

  if (ice_agent_->AddRemoteCandidate(signal->sdp) != 0) {
    remote_candidate_keys_.erase(signal->sdp);
    return -1;
  }

  LOG_DEBUG("[{}->{}] added remote ICE candidate", user_id_, remote_user_id_);
  return 0;
}

int IceTransport::SetRemoteCandidateGatheringDone(
    const std::string& candidate_ufrag) {
  if (!candidate_ufrag.empty() && !remote_ice_username_.empty() &&
      candidate_ufrag != remote_ice_username_) {
    LOG_WARN("Ignoring stale ICE gathering completion from another generation");
    return 0;
  }

  if (remote_sdp_.empty()) {
    return AddRemoteCandidate("", candidate_ufrag);
  }

  if (remote_gathering_done_) {
    return 0;
  }

  const int result = ice_agent_->SetRemoteCandidateGatheringDone();
  if (result == 0) {
    remote_gathering_done_ = true;
  }
  return result;
}

int IceTransport::SendOffer() {
  local_sdp_ = ice_agent_->GenerateLocalSdp();
  local_ice_username_ = GetIceUsername(local_sdp_);
  AppendLocalCapabilitiesToOffer();
  if (data_only_mode_ != MiniRtcDataOnlyDisabled)
    local_sdp_ += std::string(data_only_mode_ == MiniRtcDataOnlyRequired
        ? kRequiresDataOnly : kSupportsDataOnly) + "\r\n";

  if (enable_srtp_) {
    local_sdp_ = ice_agent_->AppendFingerprintLine(local_sdp_);
  }
  AppendAudioDataSrtpCapability();
  if (direct_policy_.enabled() &&
      !PrepareDirectSdp(local_sdp_, direct_policy_.local_address,
                        DirectCandidateOrigin::Local)) {
    if (direct_error_) direct_error_(MiniRtcDirectNetworkPolicyFailed);
    return -1;
  }

  json message = {{"type", "offer"},
                  {"transmission_id", transmission_id_},
                  {"user_id", user_id_},
                  {"remote_user_id", remote_user_id_},
                  {"sdp", local_sdp_.c_str()}};
  AddVideoUpdateCapability(message);
  LOG_DEBUG("Generated offer SDP: {} bytes", local_sdp_.size());
  if (ice_ws_transport_) {
    if (ice_ws_transport_->Send(message.dump()) != 0) return -1;
    LOG_INFO("Sending offer");
    if (!is_closed_ && offer_peer_ && ice_agent_->CanGatherBeforeAnswer() &&
        remote_sdp_.empty()) {
      {
        std::lock_guard<std::mutex> lock(local_candidate_mutex_);
        hold_local_candidates_ = true;
      }
      // Gathering can synchronously invoke candidate callbacks. The normal
      // Answer path resumes TURN, or retries if early gathering failed.
      if (ice_agent_->GatherCandidates(true) != 0)
        LOG_WARN("Early ICE gathering failed, retrying on Answer");
    }
  }
  return 0;
}

int IceTransport::SendAnswer() {
  local_sdp_ = ice_agent_->GenerateLocalSdp();
  local_ice_username_ = GetIceUsername(local_sdp_);
  AppendLocalCapabilitiesToAnswer();
  if (data_only_) local_sdp_ += std::string(kRequiresDataOnly) + "\r\n";

  if (enable_srtp_) {
    local_sdp_ = ice_agent_->AppendFingerprintLine(local_sdp_);
  }
  AppendAudioDataSrtpCapability();
  if (direct_policy_.enabled() &&
      !PrepareDirectSdp(local_sdp_, direct_policy_.local_address,
                        DirectCandidateOrigin::Local)) {
    if (direct_error_) direct_error_(MiniRtcDirectNetworkPolicyFailed);
    return -1;
  }

  json message = {{"type", "answer"},
                  {"transmission_id", transmission_id_},
                  {"user_id", user_id_},
                  {"remote_user_id", remote_user_id_},
                  {"sdp", local_sdp_.c_str()}};
  AddVideoUpdateCapability(message);
  LOG_DEBUG("Generated answer SDP: {} bytes", local_sdp_.size());
  if (ice_ws_transport_) {
    ice_ws_transport_->Send(message.dump());
    LOG_INFO("Sending answer");
  }

  return 0;
}

int IceTransport::AddVideoStream(const std::string& stream_id) {
  video_stream_ids_.push_back(stream_id);
  return 0;
}

int IceTransport::AddAudioStream(const std::string& stream_id,
                                 MiniRtcAudioContentType content_type) {
  audio_stream_ids_.emplace_back(stream_id, content_type);
  return 0;
}

int IceTransport::AddDataStream(const std::string& stream_id, bool reliable) {
  data_stream_ids_.insert(std::make_pair(stream_id, reliable));
  return 0;
}

void IceTransport::AppendLocalSenderSsrcAttributes(
    bool include_video_rtx, std::string& video_attributes,
    std::string& audio_attributes, std::string& data_attributes) {
  for (const auto& stream_id : video_stream_ids_) {
    const uint32_t ssrc =
        ice_transport_controller_->AddVideoSendChannel(stream_id);
    video_senders_ssrc_[stream_id] = ssrc;
    if (include_video_rtx) {
      const uint32_t rtx_ssrc =
          ice_transport_controller_->GetVideoRtxSsrc(stream_id);
      video_attributes += BuildRtxSsrcAttributes(stream_id, ssrc, rtx_ssrc);
    } else {
      video_attributes +=
          "a=ssrc:" + std::to_string(ssrc) + " name:" + stream_id + "\n";
    }
  }

  for (const auto& [stream_id, content_type] : audio_stream_ids_) {
    const uint32_t ssrc =
        ice_transport_controller_->AddAudioSendChannel(stream_id, content_type);
    audio_senders_ssrc_[stream_id] = ssrc;
    audio_attributes +=
        "a=ssrc:" + std::to_string(ssrc) + " name:" + stream_id + "\n";
  }

  for (const auto& [stream_id, reliable] : data_stream_ids_) {
    const uint32_t ssrc =
        ice_transport_controller_->AddDataSendChannel(stream_id, reliable);
    data_senders_ssrc_[stream_id] = ssrc;
    data_attributes +=
        "a=ssrc:" + std::to_string(ssrc) + " name:" + stream_id + "\n";
    data_attributes += "a=x-reliable-data:" + std::to_string(ssrc) + " " +
                       (reliable ? "1" : "0") + "\n";
  }
}

int IceTransport::AppendLocalCapabilitiesToOffer() {
  // Older peers only inspect the first payload on the m-line. Retain a
  // legacy codec there and signal the HEVC preference to upgraded peers.
  const auto primary =
      prefered_video_payload_type_ == rtp::AV1 ? rtp::AV1 : rtp::H264;
  std::string video_capabilities =
      "UDP/TLS/RTP/SAVPF " + std::to_string(primary);
  for (int pt : support_video_payload_types_)
    if (pt != primary) video_capabilities += " " + std::to_string(pt);
  // Keep the primary codec on legacy RTX PT 127. Each additional codec
  // needs its own RTX PT so that apt always identifies exactly one format.
  const auto secondary = primary == rtp::AV1 ? rtp::H264 : rtp::AV1;
  const bool offer_secondary =
      std::find(support_video_payload_types_.begin(),
                support_video_payload_types_.end(),
                secondary) != support_video_payload_types_.end();
  const bool offer_hevc =
      std::find(support_video_payload_types_.begin(),
                support_video_payload_types_.end(),
                rtp::H265) != support_video_payload_types_.end();
  video_capabilities += " " + std::to_string(rtp::RTX) + " 122";
  if (offer_secondary)
    video_capabilities += " " + std::to_string(rtp::SECONDARY_RTX);
  if (offer_hevc) video_capabilities += " " + std::to_string(rtp::H265_RTX);
  const std::string audio_capabilities = "UDP/TLS/RTP/SAVPF 111 112";
  const std::string data_capabilities = "UDP/TLS/RTP/SAVPF 120 121";

  video_abs_send_time_ext_id_ = rtp::kPreferredAbsoluteSendTimeExtensionId;
  video_abs_recv_time_ext_id_ = rtp::kPreferredAbsoluteSendTimeExtensionId;
  audio_abs_send_time_ext_id_ = rtp::kPreferredAbsoluteSendTimeExtensionId;
  audio_abs_recv_time_ext_id_ = rtp::kPreferredAbsoluteSendTimeExtensionId;

  std::string video_ssrc_lines =
      BuildLocalAbsoluteSendTimeExtmap({video_abs_send_time_ext_id_,
                                        video_abs_recv_time_ext_id_}) +
      BuildVideoTransportAttributes(primary, rtp::RTX, true, true, true);
  if (offer_secondary)
    video_ssrc_lines += BuildVideoTransportAttributes(
        secondary, rtp::SECONDARY_RTX, true, true, false);
  if (offer_hevc) {
    video_ssrc_lines += std::string(kHevcAggregation) + "\r\n";
    video_ssrc_lines += BuildVideoTransportAttributes(
        rtp::H265, rtp::H265_RTX, true, true, false);
    if (prefered_video_payload_type_ == rtp::H265)
      video_ssrc_lines += "a=x-minirtc-prefer-h265\n";
  }
  std::string audio_ssrc_lines =
      BuildLocalAbsoluteSendTimeExtmap({audio_abs_send_time_ext_id_,
                                        audio_abs_recv_time_ext_id_});
  video_ssrc_lines += std::string(kFecSdpAttribute) + "\r\n" +
                      kFecSpanSdpAttribute + "\r\n" +
                      kFecInterleaveSdpAttribute + "\r\n" +
                      kFecFeedbackSdpAttribute + "\r\n" +
                      "a=rtpmap:122 x-minirtc-rs/90000\r\n";
  audio_ssrc_lines += OpusAttributes(true);
  std::string data_ssrc_lines;
  AppendLocalSenderSsrcAttributes(true, video_ssrc_lines, audio_ssrc_lines,
                                  data_ssrc_lines);

  ConfigureMediaSection(local_sdp_, "video", video_capabilities,
                        video_ssrc_lines);
  ConfigureMediaSection(local_sdp_, "audio", audio_capabilities,
                        audio_ssrc_lines);
  ConfigureMediaSection(local_sdp_, "data", data_capabilities,
                        data_ssrc_lines);

  return 0;
}

int IceTransport::AppendLocalCapabilitiesToAnswer() {
  const std::string protocol = "UDP/TLS/RTP/SAVPF ";
  const auto video_section = GetMediaSection(remote_sdp_, "video");
  const VideoTransportCapabilities remote_video_capabilities =
      ParseVideoTransportCapabilities(video_section, negotiated_video_pt_);

  std::string negotiated_video_capability =
      protocol + std::to_string(negotiated_video_pt_);
  const bool use_rtx = remote_video_capabilities.rtx_pt != rtp::UNDEFINED;
  if (use_rtx) {
    negotiated_video_capability +=
        " " + std::to_string(remote_video_capabilities.rtx_pt);
  }
  const auto fec = NegotiateVideoFec(video_section, use_rtx);
  if (fec.enabled) negotiated_video_capability += " 122";
  const std::string negotiated_audio_pt =
      protocol + std::to_string(negotiated_audio_pt_) +
      (audio_red_negotiated_ ? " 112" : "");
  const std::string negotiated_data_pt =
      protocol + std::to_string(negotiated_data_pt_);

  std::string video_ssrc_lines = BuildVideoTransportAttributes(
      negotiated_video_pt_, remote_video_capabilities.rtx_pt,
      remote_video_capabilities.nack, remote_video_capabilities.fir,
      remote_video_capabilities.reduced_size_rtcp);
  video_ssrc_lines =
      BuildLocalAbsoluteSendTimeExtmap({video_abs_send_time_ext_id_,
                                        video_abs_recv_time_ext_id_}) +
      video_ssrc_lines;
  std::string audio_ssrc_lines =
      BuildLocalAbsoluteSendTimeExtmap({audio_abs_send_time_ext_id_,
                                        audio_abs_recv_time_ext_id_});
  if (remote_video_capabilities.hevc_aggregation)
    video_ssrc_lines += std::string(kHevcAggregation) + "\r\n";
  if (fec.enabled) {
    video_ssrc_lines += std::string(kFecSdpAttribute) + "\r\n";
    if (fec.span)
      video_ssrc_lines += std::string(kFecSpanSdpAttribute) + "\r\n";
    if (fec.interleave)
      video_ssrc_lines += std::string(kFecInterleaveSdpAttribute) + "\r\n";
    if (fec.feedback)
      video_ssrc_lines += std::string(kFecFeedbackSdpAttribute) + "\r\n";
    video_ssrc_lines += "a=rtpmap:122 x-minirtc-rs/90000\r\n";
  }
  audio_ssrc_lines += OpusAttributes(audio_red_negotiated_);
  std::string data_ssrc_lines;
  AppendLocalSenderSsrcAttributes(use_rtx,
                                  video_ssrc_lines, audio_ssrc_lines,
                                  data_ssrc_lines);

  if (ice_transport_controller_) {
    ice_transport_controller_->Create(
        offer_peer_, remote_user_id_, negotiated_video_pt_,
        remote_video_capabilities.rtx_pt, hardware_acceleration_,
        native_video_output_, video_abs_send_time_ext_id_,
        video_abs_recv_time_ext_id_, audio_abs_send_time_ext_id_,
        audio_abs_recv_time_ext_id_,
        on_receive_video_, on_receive_audio_, on_receive_data_, user_data_,
        on_receive_encoded_video_, first_video_frame_);
  }

  ConfigureMediaSection(local_sdp_, "video", negotiated_video_capability,
                        video_ssrc_lines);
  ConfigureMediaSection(local_sdp_, "audio", negotiated_audio_pt,
                        audio_ssrc_lines);
  ConfigureMediaSection(local_sdp_, "data", negotiated_data_pt,
                        data_ssrc_lines);

  return 0;
}

void IceTransport::ParseSsrcFromSdpAndRemove(
    std::string& sdp_block, std::map<std::string, uint32_t>& ssrc_map,
    const std::string& media_type,
    std::map<std::string, uint32_t>* rtx_ssrc_map) {
  std::istringstream sdp_stream(sdp_block);
  std::string line;
  std::ostringstream new_sdp_block;

  std::map<uint32_t, std::string> ssrc_to_sender_id;
  std::map<uint32_t, bool> ssrc_to_reliable;
  std::map<uint32_t, uint32_t> media_to_rtx_ssrc;

  while (std::getline(sdp_stream, line)) {
    if (line.find("a=ssrc-group:") == 0 && media_type == "video") {
      std::optional<RtxSsrcPair> pair = ParseRtxSsrcGroup(line);
      if (pair.has_value()) {
        media_to_rtx_ssrc[pair->media_ssrc] = pair->rtx_ssrc;
      }
    } else if (line.find("a=ssrc:") == 0) {
      size_t ssrc_pos = strlen("a=ssrc:");
      size_t space_pos = line.find(" ", ssrc_pos);
      if (space_pos == std::string::npos) continue;

      std::string ssrc_str = line.substr(ssrc_pos, space_pos - ssrc_pos);
      const std::optional<uint32_t> parsed_ssrc = ParseUint32(ssrc_str);
      if (!parsed_ssrc.has_value()) {
        LOG_WARN("Ignoring invalid {} SSRC [{}]", media_type, ssrc_str);
        continue;
      }
      const uint32_t ssrc = *parsed_ssrc;

      std::string attribute = line.substr(space_pos + 1);
      if (attribute.find("name:") == 0) {
        std::string sender_id = attribute.substr(strlen("name:"));
        if (!sender_id.empty() && sender_id.back() == '\r') {
          sender_id.pop_back();
        }
        ssrc_to_sender_id[ssrc] = sender_id;
      }
    } else if (line.find("a=x-reliable-data:") == 0 && media_type == "data") {
      size_t prefix_len = strlen("a=x-reliable-data:");
      size_t space_pos = line.find(" ", prefix_len);
      if (space_pos != std::string::npos) {
        std::string ssrc_str = line.substr(prefix_len, space_pos - prefix_len);
        const std::optional<uint32_t> parsed_ssrc = ParseUint32(ssrc_str);
        if (!parsed_ssrc.has_value()) {
          LOG_WARN("Ignoring invalid data SSRC [{}]", ssrc_str);
          continue;
        }
        const std::string value_str = Trim(line.substr(space_pos + 1));
        ssrc_to_reliable[*parsed_ssrc] = value_str == "1";
      }
    } else {
      new_sdp_block << line << "\n";
    }
  }

  std::set<uint32_t> rtx_ssrcs;
  for (const auto& mapping : media_to_rtx_ssrc) {
    rtx_ssrcs.insert(mapping.second);
  }

  for (const auto& [ssrc, sender_id] : ssrc_to_sender_id) {
    if (media_type == "video" && rtx_ssrcs.find(ssrc) != rtx_ssrcs.end()) {
      continue;
    }
    if (sender_id.empty()) {
      continue;
    }
    ssrc_map[sender_id] = ssrc;
    if (media_type == "video") {
      remote_video_stream_ids_.push_back(sender_id);
    } else if (media_type == "audio") {
      remote_audio_stream_ids_.push_back(sender_id);
    } else if (media_type == "data") {
      remote_data_stream_ids_.push_back(sender_id);
    }
  }

  if (media_type == "video" && rtx_ssrc_map) {
    for (const auto& [media_ssrc, rtx_ssrc] : media_to_rtx_ssrc) {
      auto sender_it = ssrc_to_sender_id.find(media_ssrc);
      if (sender_it != ssrc_to_sender_id.end() &&
          !sender_it->second.empty()) {
        (*rtx_ssrc_map)[sender_it->second] = rtx_ssrc;
      }
    }
  }

  if (media_type == "data") {
    for (const auto& kv : ssrc_to_reliable) {
      uint32_t ssrc = kv.first;
      bool reliable = kv.second;
      auto it = ssrc_to_sender_id.find(ssrc);
      if (it != ssrc_to_sender_id.end()) {
        remote_data_stream_reliable_[it->second] = reliable;
      }
    }
  }

  sdp_block = new_sdp_block.str();
}

bool IceTransport::CanReceiveVideoUpdates() const {
  return on_receive_video_ || (on_receive_encoded_video_ && negotiated_video_pt_ == rtp::H264);
}

void IceTransport::AddVideoUpdateCapability(json& message) {
  if (!video_updates_ || data_only_ || !enable_srtp_ || (!offer_peer_ && !update_remote_)) return;
  message["video_update"] = {{"version", 1}, {"receive", CanReceiveVideoUpdates()}};
  // An offer has no selected codec yet. The encoded callback only accepts H.264.
  if (offer_peer_ && !on_receive_video_ && on_receive_encoded_video_)
    message["video_update"]["receive_h264"] = true;
}

void IceTransport::StartVideoUpdates() {
  if (!video_updates_ || !ice_transport_controller_ || updates_started_.exchange(true)) return;
  auto signal = MakeVideoSignal(ice_ws_transport_, transmission_id_, user_id_, remote_user_id_,
                                local_ice_username_);
  ice_transport_controller_->StartVideoUpdates(video_updates_, std::move(signal),
                                               update_remote_receives_,
                                               update_remote_ && CanReceiveVideoUpdates());
}

void IceTransport::ReceiveVideoUpdate(const std::string& ufrag, const json& message) {
  if (update_remote_ && ice_transport_controller_ && ufrag == remote_ice_username_)
    ice_transport_controller_->ReceiveVideoUpdate(message);
}

void IceTransport::AppendAudioDataSrtpCapability() {
  // Offers advertise support; answers confirm only a mutually supported mode.
  if (enable_srtp_ && (offer_peer_ || audio_data_srtp_enabled_)) {
    local_sdp_ += std::string(kAudioDataSrtpAttribute) + "\r\n";
  }
}

bool IceTransport::NegotiateSrtp(const std::string& remote_sdp,
                                bool remote_has_fingerprint) {
  const auto capability = ParseAudioDataSrtpCapability(remote_sdp);
  if (!capability.has_value()) {
    LOG_ERROR("Invalid audio/data SRTP capability");
    return false;
  }
  const bool enable_srtp = enable_srtp_ && remote_has_fingerprint;
  const bool audio_data_srtp = enable_srtp && *capability;
  if (direct_policy_.enabled() && (!enable_srtp || !audio_data_srtp)) {
    if (direct_error_) direct_error_(MiniRtcDirectRequiredCryptoUnsupported);
    return false;
  }
  if (remote_capabilities_got_) {
    if (enable_srtp != enable_srtp_ ||
        audio_data_srtp != audio_data_srtp_enabled_) {
      LOG_ERROR("Changed SRTP protection mode requires a new ICE transport");
      return false;
    }
    return true;
  }

  enable_srtp_ = enable_srtp;
  audio_data_srtp_enabled_ = audio_data_srtp;
  if (ice_transport_controller_) {
    ice_transport_controller_->SetSrtpEnabled(enable_srtp_);
    ice_transport_controller_->SetAudioDataSrtpEnabled(audio_data_srtp_enabled_);
  }
  if (enable_srtp_ && !audio_data_srtp_enabled_) {
    LOG_INFO("Peer uses legacy SRTP: video encrypted, audio/data plaintext");
  }
  return true;
}

std::string IceTransport::GetRemoteCapabilities(const std::string& remote_sdp) {
  const auto fingerprints = SplitIceFingerprint(remote_sdp);
  if (!fingerprints) return {};
  // Read the complete SDP before audio/data sections are removed for libnice.
  if (!NegotiateSrtp(remote_sdp, !fingerprints->fingerprint.empty())) return {};
  std::string media_stream_sdp;

  std::size_t video_start = remote_sdp.find("m=video");
  std::size_t audio_start = remote_sdp.find("m=audio");
  std::size_t data_start = remote_sdp.find("m=data");
  std::size_t candidate_start = remote_sdp.find("a=candidate");

  std::size_t end_of_sdp = remote_sdp.length();

  std::map<std::string, uint32_t> video_ssrc_map;
  std::map<std::string, uint32_t> video_rtx_ssrc_map;
  std::map<std::string, uint32_t> audio_ssrc_map;
  std::map<std::string, uint32_t> data_ssrc_map;

  if (video_start != std::string::npos) {
    std::size_t video_end = std::min(
        {audio_start != std::string::npos ? audio_start : end_of_sdp,
         data_start != std::string::npos ? data_start : end_of_sdp,
         candidate_start != std::string::npos ? candidate_start : end_of_sdp});
    std::string video_sdp =
        remote_sdp.substr(video_start, video_end - video_start);
    ParseSsrcFromSdpAndRemove(video_sdp, video_ssrc_map, "video",
                              &video_rtx_ssrc_map);
    video_receivers_ssrc_ = video_ssrc_map;
    video_receivers_rtx_ssrc_ = video_rtx_ssrc_map;
    media_stream_sdp += video_sdp;
  }

  if (audio_start != std::string::npos) {
    std::size_t audio_end = std::min(
        {data_start != std::string::npos ? data_start : end_of_sdp,
         candidate_start != std::string::npos ? candidate_start : end_of_sdp});
    std::string audio_sdp =
        remote_sdp.substr(audio_start, audio_end - audio_start);
    ParseSsrcFromSdpAndRemove(audio_sdp, audio_ssrc_map, "audio");
    audio_receivers_ssrc_ = audio_ssrc_map;
    // media_stream_sdp += audio_sdp;
  }

  if (data_start != std::string::npos) {
    std::size_t data_end =
        candidate_start != std::string::npos ? candidate_start : end_of_sdp;
    std::string data_sdp = remote_sdp.substr(data_start, data_end - data_start);
    ParseSsrcFromSdpAndRemove(data_sdp, data_ssrc_map, "data");
    data_receivers_ssrc_ = data_ssrc_map;
    // media_stream_sdp += data_sdp;
  }

  if (candidate_start != std::string::npos) {
    media_stream_sdp += remote_sdp.substr(candidate_start);
  }

  // Preserve both fingerprints from the full SDP even when their media
  // section is discarded, and validate duplicates before normalizing them.
  const auto media_fingerprints = SplitIceFingerprint(media_stream_sdp);
  if (!media_fingerprints) return {};
  media_stream_sdp = media_fingerprints->sdp;
  if (!fingerprints->fingerprint.empty()) {
    media_stream_sdp +=
        "a=fingerprint:sha-256 " + fingerprints->fingerprint + "\r\n";
  }
  if (!fingerprints->punch_fingerprint.empty()) {
    media_stream_sdp += std::string(kUdpPunchFingerprintAttribute) +
                        "sha-256 " + fingerprints->punch_fingerprint + "\r\n";
  }

  if (!remote_capabilities_got_) {
    const AbsoluteSendTimeExtensionIds video_extension_ids =
        GetAbsoluteSendTimeExtensionIds(remote_sdp, "video");
    const AbsoluteSendTimeExtensionIds audio_extension_ids =
        GetAbsoluteSendTimeExtensionIds(remote_sdp, "audio");
    video_abs_send_time_ext_id_ = video_extension_ids.send_id;
    video_abs_recv_time_ext_id_ = video_extension_ids.recv_id;
    audio_abs_send_time_ext_id_ = audio_extension_ids.send_id;
    audio_abs_recv_time_ext_id_ = audio_extension_ids.recv_id;
    if (offer_peer_) {
      const bool video_id_changed =
          (video_abs_send_time_ext_id_.has_value() &&
           *video_abs_send_time_ext_id_ !=
               rtp::kPreferredAbsoluteSendTimeExtensionId) ||
          (video_abs_recv_time_ext_id_.has_value() &&
           *video_abs_recv_time_ext_id_ !=
               rtp::kPreferredAbsoluteSendTimeExtensionId);
      if (video_id_changed) {
        LOG_WARN("Answer remapped offered video Absolute Send Time id");
        video_abs_send_time_ext_id_.reset();
        video_abs_recv_time_ext_id_.reset();
      }
      const bool audio_id_changed =
          (audio_abs_send_time_ext_id_.has_value() &&
           *audio_abs_send_time_ext_id_ !=
               rtp::kPreferredAbsoluteSendTimeExtensionId) ||
          (audio_abs_recv_time_ext_id_.has_value() &&
           *audio_abs_recv_time_ext_id_ !=
               rtp::kPreferredAbsoluteSendTimeExtensionId);
      if (audio_id_changed) {
        LOG_WARN("Answer remapped offered audio Absolute Send Time id");
        audio_abs_send_time_ext_id_.reset();
        audio_abs_recv_time_ext_id_.reset();
      }
    }

    if (data_only_) {
      video_receivers_ssrc_.clear();
      video_receivers_rtx_ssrc_.clear();
      audio_receivers_ssrc_.clear();
    }
    for (const auto& entry : video_receivers_ssrc_) {
      uint32_t rtx_ssrc = 0;
      auto rtx_it = video_receivers_rtx_ssrc_.find(entry.first);
      if (rtx_it != video_receivers_rtx_ssrc_.end()) {
        rtx_ssrc = rtx_it->second;
      }
      ice_transport_controller_->AddVideoReceiveChannel(
          entry.first, entry.second, rtx_ssrc);
    }
    for (const auto& [name, ssrc] : audio_receivers_ssrc_) {
      const auto layout = audio_receive_channels_.find(name);
      ice_transport_controller_->AddAudioReceiveChannel(
          name, ssrc, layout == audio_receive_channels_.end() ? 1 : layout->second);
    }
    for (const auto& entry : data_receivers_ssrc_) {
      bool use_reliable = false;
      auto it = remote_data_stream_reliable_.find(entry.first);
      if (it != remote_data_stream_reliable_.end()) {
        use_reliable = it->second;
      }
      ice_transport_controller_->AddDataReceiveChannel(
          entry.first, entry.second, use_reliable);
    }

    if (!NegotiateVideoPayloadType(remote_sdp)) return std::string();
    if (!NegotiateAudioPayloadType(remote_sdp)) return std::string();
    if (!NegotiateDataPayloadType(remote_sdp)) return std::string();

    if (ice_transport_controller_) {
      const auto video_section = GetMediaSection(remote_sdp, "video");
      const auto video =
          ParseVideoTransportCapabilities(video_section, negotiated_video_pt_);
      ice_transport_controller_->SetHevcAggregation(video.hevc_aggregation);
      ice_transport_controller_->SetFecEnabled(
          NegotiateVideoFec(video_section, video.rtx_pt != rtp::UNDEFINED),
          SupportsOpusFec(GetMediaSection(remote_sdp, "audio")),
          audio_red_negotiated_);
      if (offer_peer_) {
        ice_transport_controller_->Create(
            offer_peer_, remote_user_id_, negotiated_video_pt_, video.rtx_pt,
            hardware_acceleration_, native_video_output_,
            video_abs_send_time_ext_id_, video_abs_recv_time_ext_id_,
            audio_abs_send_time_ext_id_, audio_abs_recv_time_ext_id_,
            on_receive_video_, on_receive_audio_, on_receive_data_, user_data_,
            on_receive_encoded_video_, first_video_frame_);
      }
    }

    remote_capabilities_got_ = true;
  }

  return media_stream_sdp;
}

bool IceTransport::NegotiateVideoPayloadType(const std::string& remote_sdp) {
  std::istringstream section(GetMediaSection(remote_sdp, "video"));
  std::string line;
  std::getline(section, line);
  std::istringstream media(line);
  std::string tag, port, protocol;
  media >> tag >> port >> protocol;
  const std::string hevc_mapping =
      "a=rtpmap:" + std::to_string(rtp::H265) + " H265/90000";
  bool mapped_hevc = false;
  bool remote_prefers_hevc = false;
  while (std::getline(section, line)) {
    line = Trim(line);
    mapped_hevc |= line == hevc_mapping;
    remote_prefers_hevc |= line == "a=x-minirtc-prefer-h265";
  }

  std::vector<int> common;
  std::string value;
  while (media >> value) {
    const auto pt = ParseUint32(value);
    if (!pt || *pt > 127 || (*pt == rtp::H265 && !mapped_hevc)) continue;
    if (std::find(support_video_payload_types_.begin(),
                  support_video_payload_types_.end(),
                  *pt) != support_video_payload_types_.end())
      common.push_back(*pt);
  }
  if (common.empty()) {
    LOG_ERROR("No common video payload type");
    return false;
  }
  const bool prefer_hevc =
      remote_prefers_hevc ||
      (prefered_video_payload_type_ == rtp::H265 && common.front() != rtp::AV1);
  negotiated_video_pt_ = static_cast<rtp::PAYLOAD_TYPE>(common.front());
  if (prefer_hevc &&
      std::find(common.begin(), common.end(), rtp::H265) != common.end())
    negotiated_video_pt_ = rtp::H265;
  LOG_INFO("negotiated video pt [{}]", static_cast<int>(negotiated_video_pt_));
  return true;
}

bool IceTransport::NegotiateAudioPayloadType(const std::string& remote_sdp) {
  const auto audio_section = GetMediaSection(remote_sdp, "audio");
  std::istringstream section(audio_section);
  std::string line;
  std::getline(section, line);
  std::istringstream media(line);
  std::string tag, port, protocol, value;
  media >> tag >> port >> protocol;

  // RED may precede its primary format. It is never a standalone codec.
  bool red = false;
  negotiated_audio_pt_ = rtp::UNDEFINED;
  audio_red_negotiated_ = false;
  while (media >> value) {
    const auto pt = ParseUint32(value);
    if (!pt || *pt > 127) continue;
    if (*pt == opus_red::kPayloadType) {
      red = true;
    } else if (negotiated_audio_pt_ == rtp::UNDEFINED &&
               std::find(support_audio_payload_types_.begin(),
                         support_audio_payload_types_.end(), *pt) !=
                   support_audio_payload_types_.end()) {
      negotiated_audio_pt_ = static_cast<rtp::PAYLOAD_TYPE>(*pt);
    }
  }
  if (negotiated_audio_pt_ == rtp::UNDEFINED) {
    LOG_ERROR("No common audio payload type");
    return false;
  }

  // A generic RED mapping does not guarantee consecutive 10 ms frames
  // or support for the optional RR hint. Require our negotiated profile.
  if (red && negotiated_audio_pt_ == rtp::OPUS) {
    audio_red_negotiated_ =
        SupportsUniqueIceAttribute(audio_section, "a=rtpmap:111 ",
                                   "a=rtpmap:111 opus/48000/2") &&
        SupportsUniqueIceAttribute(audio_section, "a=rtpmap:112 ", opus_red::kRtpMap) &&
        SupportsUniqueIceAttribute(audio_section, "a=fmtp:112 ", opus_red::kFormat) &&
        SupportsUniqueIceAttribute(audio_section, "a=ptime:", "a=ptime:10") &&
        SupportsUniqueIceAttribute(audio_section, "a=x-minirtc-opus-red:",
                                   opus_red::kProfile);
  }
  LOG_INFO("negotiated audio pt [{}] red={}", int(negotiated_audio_pt_),
           audio_red_negotiated_.load());
  return true;
}

bool IceTransport::NegotiateDataPayloadType(const std::string& remote_sdp) {
  std::string remote_data_capabilities;
  std::string remote_prefered_data_pt;

  std::size_t start =
      remote_sdp.find("m=data") + std::string("m=data").length();
  if (start != std::string::npos) {
    std::size_t end = remote_sdp.find("\n", start);
    std::string::size_type pos1 = remote_sdp.find(' ', start);
    std::string::size_type pos2 = remote_sdp.find(' ', pos1 + 1);
    std::string::size_type pos3 = remote_sdp.find(' ', pos2 + 1);
    if (end != std::string::npos && pos1 != std::string::npos &&
        pos2 != std::string::npos && pos3 != std::string::npos) {
      remote_data_capabilities = remote_sdp.substr(pos3 + 1, end - pos3 - 1);
    }
  }
  LOG_DEBUG("remote data capabilities [{}]", remote_data_capabilities.c_str());

  std::size_t prefered_pt_start = 0;

  while (prefered_pt_start <= remote_data_capabilities.length()) {
    std::size_t prefered_pt_end =
        remote_data_capabilities.find(' ', prefered_pt_start);
    if (prefered_pt_end != std::string::npos) {
      remote_prefered_data_pt =
          remote_data_capabilities.substr(0, prefered_pt_end);
    } else {
      remote_prefered_data_pt = remote_data_capabilities;
    }

    remote_prefered_data_pt_ =
        (rtp::PAYLOAD_TYPE)(atoi(remote_prefered_data_pt.c_str()));

    bool is_support_this_data_pt =
        std::find(support_data_payload_types_.begin(),
                  support_data_payload_types_.end(),
                  remote_prefered_data_pt_) !=
        support_data_payload_types_.end();

    if (is_support_this_data_pt) {
      negotiated_data_pt_ = (rtp::PAYLOAD_TYPE)remote_prefered_data_pt_;
      break;
    } else {
      if (prefered_pt_end != std::string::npos) {
        prefered_pt_start = prefered_pt_end + 1;
      } else {
        break;
      }
    }
  }

  if (negotiated_data_pt_ == rtp::PAYLOAD_TYPE::UNDEFINED) {
    LOG_ERROR("Negotiate data pt failed");
    return false;
  } else {
    LOG_INFO("negotiated data pt [{}]", (int)negotiated_data_pt_);
    return true;
  }
}

std::vector<rtp::PAYLOAD_TYPE> IceTransport::GetNegotiatedCapabilities() {
  return {negotiated_video_pt_, negotiated_audio_pt_, negotiated_data_pt_};
}

int IceTransport::SendVideoFrame(const MiniRtcVideoFrame* video_frame,
                                 const std::string& stream_name) {
  if (!component_state_tracker_.IsUsable()) {
    const NiceComponentState state = state_.load();
    LOG_ERROR("Ice is not connected, state = [{}]",
              nice_component_state_to_string(state));
    return -2;
  }

  if (ice_transport_controller_) {
    return ice_transport_controller_->SendVideo(video_frame, stream_name);
  }

  return -1;
}

int IceTransport::RequestRemoteVideoKeyFrame(const std::string& stream_name) {
  return ice_transport_controller_
      ? ice_transport_controller_->RequestRemoteVideoKeyFrame(stream_name) : -1;
}

int IceTransport::RequestVideoKeyFrame(const std::string& stream_name) {
  if (!ice_transport_controller_) {
    return -1;
  }

  ice_transport_controller_->FullIntraRequest(stream_name);
  return 0;
}

int IceTransport::UpdateVideoBitrateLimit(int max_bitrate_bps) {
  return ice_transport_controller_ ? ice_transport_controller_->UpdateVideoBitrateLimit(max_bitrate_bps) : -1;
}

int IceTransport::SetVideoSendPaused(bool paused) {
  return ice_transport_controller_
             ? ice_transport_controller_->SetVideoSendPaused(paused) : -1;
}

int IceTransport::SetAudioSendPaused(bool paused) {
  return ice_transport_controller_
             ? ice_transport_controller_->SetAudioSendPaused(paused) : -1;
}

int IceTransport::UpdateVideoResolution(int width, int height) {
  return ice_transport_controller_ ? ice_transport_controller_->UpdateVideoResolution(width, height) : -1;
}

int IceTransport::UpdateVideoSettings(MiniRtcVideoQuality quality, int frame_rate,
                                      MiniRtcVideoDegradationPreference preference) {
  return ice_transport_controller_
             ? ice_transport_controller_->UpdateVideoSettings(
                   quality, frame_rate, preference)
             : -1;
}

int IceTransport::RequestAllVideoKeyFrames() {
  if (!ice_transport_controller_) {
    return -1;
  }

  ice_transport_controller_->FullIntraRequestAllVideoStreams();
  return 0;
}

int IceTransport::SendAudioFrame(const MiniRtcAudioFrame* audio_frame,
                                 const std::string& stream_name) {
  if (!component_state_tracker_.IsUsable()) {
    const NiceComponentState state = state_.load();
    LOG_ERROR("Ice is not connected, state = [{}]",
              nice_component_state_to_string(state));
    return -2;
  }

  if (ice_transport_controller_) {
    return ice_transport_controller_->SendAudio(audio_frame, stream_name);
  }

  return -1;
}

int IceTransport::SendDataFrame(const char* data, size_t size,
                                const std::string& stream_name) {
  if (!component_state_tracker_.IsUsable()) {
    const NiceComponentState state = state_.load();
    LOG_ERROR("Ice is not connected, state = [{}]",
              nice_component_state_to_string(state));
    return -2;
  }

  if (ice_transport_controller_) {
    return ice_transport_controller_->SendData(data, size, stream_name);
  }

  return -1;
}

int IceTransport::SendReliableDataFrame(const char* data, size_t size,
                                        const std::string& stream_name) {
  if (!component_state_tracker_.IsUsable()) {
    const NiceComponentState state = state_.load();
    LOG_ERROR("Ice is not connected, state = [{}]",
              nice_component_state_to_string(state));
    return -2;
  }

  if (ice_transport_controller_) {
    return ice_transport_controller_->SendReliableData(data, size, stream_name);
  }

  return -1;
}

uint8_t IceTransport::CheckIsRtpPacket(const char* buffer, size_t size) {
  if (size < kFixedHeaderSize) {
    return 0;
  }

  // First check RTP version (must be 2)
  uint8_t version = (buffer[0] >> 6) & 0x03;
  if (version != 2) {
    // Not an RTP packet, might be STUN/TURN or other protocol
    return 0;
  }

  uint8_t payload_type = buffer[1] & 0x7F;

  // Debug: log unexpected PT values that might be KCP packets
  if (payload_type == 69 || (payload_type >= 100 && payload_type <= 127 &&
                             payload_type != rtp::PAYLOAD_TYPE::H264 &&
                             payload_type != rtp::H265 && payload_type != rtp::H265 - 1 &&
                             payload_type != rtp::H265_RTX &&
                             payload_type != rtp::SECONDARY_RTX &&
                             payload_type != rtp::PAYLOAD_TYPE::AV1 &&
                             payload_type != rtp::PAYLOAD_TYPE::OPUS &&
                             payload_type != opus_red::kPayloadType &&
                             payload_type != rtp::PAYLOAD_TYPE::RTX &&
                             payload_type != rtp::PAYLOAD_TYPE::RS_FEC &&
                             payload_type != rtp::PAYLOAD_TYPE::DATA &&
                             payload_type != rtp::PAYLOAD_TYPE::KCP)) {
    LOG_ERROR(
        "CheckIsRtpPacket: PT={}, version={}, buffer[0]=0x{:02X}, "
        "buffer[1]=0x{:02X}, size={}",
        payload_type, version, static_cast<uint8_t>(buffer[0]),
        static_cast<uint8_t>(buffer[1]), size);
  }

  if (payload_type == rtp::PAYLOAD_TYPE::H264 ||
      payload_type == rtp::H265 || payload_type == rtp::H265_RTX ||
      payload_type == rtp::SECONDARY_RTX ||
      payload_type == rtp::PAYLOAD_TYPE::AV1 ||
      payload_type == rtp::PAYLOAD_TYPE::OPUS ||
      (payload_type == opus_red::kPayloadType && audio_red_negotiated_) ||
      payload_type == rtp::PAYLOAD_TYPE::RTX ||
      payload_type == rtp::PAYLOAD_TYPE::RS_FEC ||
      payload_type == rtp::PAYLOAD_TYPE::DATA ||
      payload_type == rtp::PAYLOAD_TYPE::KCP) {
    return payload_type;
  } else if (payload_type == rtp::PAYLOAD_TYPE::H264 - 1 ||
             payload_type == rtp::H265 - 1 ||
             payload_type == rtp::PAYLOAD_TYPE::AV1 - 1 ||
             payload_type == rtp::PAYLOAD_TYPE::OPUS - 1) {
    return payload_type;
  } else {
    return 0;
  }
}

uint8_t IceTransport::CheckIsRtcpPacket(const char* buffer, size_t size) {
  if (size < 4) {
    return 0;
  }

  uint8_t v = (buffer[0] >> 6) & 0x03;
  if (v != 2) {
    return 0;
  }

  uint8_t payload_type = static_cast<uint8_t>(buffer[1]);
  if (payload_type >= 192 && payload_type <= 223) {
    return payload_type;
  }

  return 0;
}

uint8_t IceTransport::CheckIsVideoPacket(const char* buffer, size_t size) {
  if (size < 4) {
    return 0;
  }

  uint8_t v = (buffer[0] >> 6) & 0x03;
  if (2 != v) {
    return 0;
  }

  uint8_t pt = buffer[1] & 0x7F;
  if (rtp::PAYLOAD_TYPE::H264 == pt || (rtp::PAYLOAD_TYPE::H264 - 1) == pt ||
      rtp::PAYLOAD_TYPE::RS_FEC == pt || rtp::PAYLOAD_TYPE::AV1 == pt ||
      pt == rtp::H265 || pt == rtp::H265 - 1 || pt == rtp::H265_RTX ||
      pt == rtp::SECONDARY_RTX ||
      (rtp::PAYLOAD_TYPE::AV1 - 1) == pt || rtp::PAYLOAD_TYPE::RTX == pt) {
    return pt;
  } else {
    return 0;
  }
}

uint8_t IceTransport::CheckIsAudioPacket(const char* buffer, size_t size) {
  if (size < 4) {
    return 0;
  }

  uint8_t v = (buffer[0] >> 6) & 0x03;
  if (2 != v) {
    return 0;
  }

  uint8_t pt = buffer[1] & 0x7F;
  if (pt == rtp::OPUS || (pt == opus_red::kPayloadType && audio_red_negotiated_)) {
    return pt;
  } else {
    return 0;
  }
}

uint8_t IceTransport::CheckIsDataPacket(const char* buffer, size_t size) {
  if (size < 4) {
    return 0;
  }

  uint8_t v = (buffer[0] >> 6) & 0x03;
  if (2 != v) {
    return 0;
  }

  uint8_t pt = buffer[1] & 0x7F;
  if (rtp::PAYLOAD_TYPE::DATA == pt || rtp::PAYLOAD_TYPE::KCP == pt) {
    return pt;
  } else {
    return 0;
  }
}
}  // namespace minirtc
