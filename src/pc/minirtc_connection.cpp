#include "minirtc_connection.h"

#include <utility>

#include "log.h"
#include "video_encoder_factory.h"
#include "video_decoder_factory.h"
#include "nlohmann/json.hpp"

namespace minirtc {

using nlohmann::json;

MiniRtcConnection::MiniRtcConnection(std::shared_ptr<SystemClock> clock,
                                     std::shared_ptr<SignalSender> ws,
                                     const ConnectionInfo& info,
                                     const MediaStreamIds& media_stream_ids,
                                     const ConnectionCallbacks& callbacks)
    : clock_(clock),
      ws_(ws),
      info_(info),
      media_stream_ids_(media_stream_ids),
      callbacks_(callbacks) {
  if (info_.video_codec == MiniRtcVideoCodecH264Only) {
    video_payload_types_ = {rtp::H264};
    return;
  }
  const bool sends_video = !media_stream_ids_.video.empty();
  const bool receives_video = callbacks_.on_receive_video_frame != nullptr;
  // The encoded-frame callback promises H.264 Annex B to its consumer.
  if (info_.hardware_acceleration && !callbacks_.on_receive_encoded_video &&
      (sends_video || receives_video) &&
      (!receives_video ||
       VideoDecoderFactory::CheckIsHardwareAccelerationSupported(VideoCodecType::H265)) &&
      (!sends_video ||
       VideoEncoderFactory::CheckIsHardwareAccelerationSupported(VideoCodecType::H265))) {
    video_payload_types_.push_back(rtp::H265);
    if (info_.video_codec == MiniRtcVideoCodecH265) preferred_video_pt_ = rtp::H265;
  }
  if (info_.video_codec == MiniRtcVideoCodecAV1) preferred_video_pt_ = rtp::AV1;
}

MiniRtcConnection::~MiniRtcConnection() {}

int MiniRtcConnection::Init() {
  on_ice_status_change_ = [this](std::string ice_status,
                                 const std::string& user_id) {
    if (info_.direct_policy.enabled() && ice_status == "ready") return;
    if ("connecting" == ice_status) {
      callbacks_.on_connection_status(MiniRtcConnectionConnecting,
                                      user_id.data(), user_id.size(),
                                      callbacks_.user_data);
    } else if ("gathering" == ice_status) {
      callbacks_.on_connection_status(MiniRtcConnectionGathering,
                                      user_id.data(), user_id.size(),
                                      callbacks_.user_data);
    } else if ("disconnected" == ice_status) {
      callbacks_.on_connection_status(MiniRtcConnectionDisconnected,
                                      user_id.data(), user_id.size(),
                                      callbacks_.user_data);
    } else if ("connected" == ice_status) {
      // std::string transmission_id = std::string(user_id, user_id_size);
      // is_ice_transport_ready_ = true;
      // callbacks_.on_connection_status(MiniRtcConnectionStatus::Connected,
      // user_id.data(),
      //                       user_id.size(), callbacks_.user_data);
      // b_force_i_frame_ = true;
      LOG_INFO("Ice connected");
    } else if ("ready" == ice_status || "secure_ready" == ice_status) {
      is_ice_transport_ready_ = true;
      b_force_i_frame_ = true;
      LOG_INFO("Ice ready");
      callbacks_.on_connection_status(MiniRtcConnectionConnected,
                                      user_id.data(), user_id.size(),
                                      callbacks_.user_data);
    } else if ("closed" == ice_status) {
      is_ice_transport_ready_ = false;
      LOG_INFO("Ice closed");
      callbacks_.on_connection_status(MiniRtcConnectionClosed, user_id.data(),
                                      user_id.size(), callbacks_.user_data);
    } else if ("proxy_relay_unavailable" == ice_status) {
      is_ice_transport_ready_ = false;
      callbacks_.on_connection_status(MiniRtcConnectionProxyRelayUnavailable, user_id.data(),
                                      user_id.size(), callbacks_.user_data);
    } else if ("failed" == ice_status) {
      is_ice_transport_ready_ = false;
      // if (offer_peer_ && try_rejoin_with_turn_) {
      //   if (reconnect_count_ > 3) {
      //     LOG_INFO("Recreate with turn exceed max count, give up");
      //     callbacks_.on_connection_status(MiniRtcConnectionStatus::Failed,
      //                                     user_id.data(), user_id.size(),
      //                                     callbacks_.user_data);
      //   } else {
      //     LOG_INFO(
      //         "Ice failed, destroy ice agent and rereate it with TURN
      //         enabled");

      //     info_.turn_mode = MiniRtcTurnAutoUdpTcp;
      //     info_.reliable_ice = false;

      //     if (offer_peer_) {
      //       reconnect_count_++;
      //       IceWorkMsg msg;
      //       msg.type = IceWorkMsg::Type::RetryWithTurn;
      //       msg.transmission_id = remote_transmission_id_;
      //       msg.user_id_list = user_id_list_;
      //       PushIceWorkMsg(msg);
      //     }
      //   }
      // } else {
      LOG_INFO("Ice failed");
      callbacks_.on_connection_status(MiniRtcConnectionFailed, user_id.data(),
                                      user_id.size(), callbacks_.user_data);
      // }
    } else {
      is_ice_transport_ready_ = false;
      LOG_INFO("Unknown ice state [{}]", ice_status);
    }
  };

  return 0;
}

int MiniRtcConnection::SendVideoFrame(const MiniRtcVideoFrame* video_frame,
                                      const char* stream_id) {
  if (!ice_transport_) {
    return -1;
  }

  ice_transport_->SendVideoFrame(video_frame, stream_id);

  return 0;
}

int MiniRtcConnection::RequestRemoteVideoKeyFrame(const char* stream_id) {
  return ice_transport_ ? ice_transport_->RequestRemoteVideoKeyFrame(stream_id) : -1;
}

int MiniRtcConnection::RequestVideoKeyFrame(const char* stream_id) {
  if (!ice_transport_) {
    return -1;
  }

  return ice_transport_->RequestVideoKeyFrame(stream_id ? stream_id : "");
}

int MiniRtcConnection::UpdateVideoBitrateLimit(int max_bitrate_bps) {
  return ice_transport_ ? ice_transport_->UpdateVideoBitrateLimit(max_bitrate_bps) : -1;
}

int MiniRtcConnection::SetVideoPlayoutSmoothing(bool enabled) {
  return ice_transport_ ? ice_transport_->SetVideoPlayoutSmoothing(enabled) : -1;
}

int MiniRtcConnection::VideoSourceFrameRateLimit() {
  return ice_transport_ ? ice_transport_->VideoSourceFrameRateLimit() : 0;
}

int MiniRtcConnection::SetVideoLayerLimit(const char* stream_id, int max_spatial_id,
                                          int max_temporal_id) {
  return ice_transport_ ? ice_transport_->SetVideoLayerLimit(
      stream_id, max_spatial_id, max_temporal_id) : -1;
}

int MiniRtcConnection::SetVideoSendPaused(bool paused) {
  return ice_transport_ ? ice_transport_->SetVideoSendPaused(paused) : -1;
}

int MiniRtcConnection::SetAudioSendPaused(bool paused) {
  return ice_transport_ ? ice_transport_->SetAudioSendPaused(paused) : -1;
}

int MiniRtcConnection::UpdateVideoResolution(int width, int height) {
  return ice_transport_ ? ice_transport_->UpdateVideoResolution(width, height) : -1;
}

int MiniRtcConnection::UpdateVideoMinimums(
    int min_short_edge, std::optional<MiniRtcVideoQualityFloor> min_quality) {
  return ice_transport_
             ? ice_transport_->UpdateVideoMinimums(min_short_edge, min_quality)
             : -1;
}

int MiniRtcConnection::UpdateVideoSettings(
    MiniRtcVideoQuality quality, int frame_rate,
    MiniRtcVideoDegradationPreference preference) {
  return ice_transport_ ? ice_transport_->UpdateVideoSettings(
                              quality, frame_rate, preference)
                        : -1;
}

int MiniRtcConnection::RequestAllVideoKeyFrames() {
  if (!ice_transport_) {
    return -1;
  }

  return ice_transport_->RequestAllVideoKeyFrames();
}

int MiniRtcConnection::ReleaseAllIceTransmission() {
  pending_ice_candidates_.clear();
  if (ice_transport_) {
    ice_transport_->DestroyIceTransmission();
  }

  is_ice_transport_ready_ = false;
  return 0;
}

int MiniRtcConnection::SendAudioFrame(const MiniRtcAudioFrame* audio_frame,
                                      const char* stream_id) {
  if (!ice_transport_) {
    return -1;
  }

  if (!is_ice_transport_ready_) {
    return -1;
  }

  ice_transport_->SendAudioFrame(audio_frame, stream_id ? stream_id : "");

  return 0;
}

int MiniRtcConnection::SendDataFrame(const char* data, size_t size,
                                     const char* stream_id) {
  if (!ice_transport_) {
    return -1;
  }

  if (!is_ice_transport_ready_) {
    return -1;
  }

  ice_transport_->SendDataFrame(data, size, stream_id);

  return 0;
}

int MiniRtcConnection::SendReliableDataFrame(const char* data, size_t size,
                                             const char* stream_id) {
  if (!ice_transport_) {
    return -1;
  }

  if (!is_ice_transport_ready_) {
    return -1;
  }

  return ice_transport_->SendReliableDataFrame(data, size, stream_id);
}

void MiniRtcConnection::ProcessIceWorkMsg(const IceWorkMsg& msg) {
  if ((!info_.transmission_id.empty() && !msg.transmission_id.empty() &&
       msg.transmission_id != info_.transmission_id) ||
      (!info_.remote_user_id.empty() &&
       msg.remote_user_id != info_.remote_user_id)) {
    LOG_WARN("Ignoring ICE message for another connection");
    return;
  }
  if ((msg.type == IceWorkMsg::Type::UserJoinTransmission ||
       msg.type == IceWorkMsg::Type::Offer ||
       msg.type == IceWorkMsg::Type::RetryWithTurn) &&
      !ConnectionIceConfigFresh(info_)) {
    LOG_WARN(
        "ICE credentials expired before connection creation; reconnect to "
        "obtain new credentials");
    on_ice_status_change_("failed", info_.remote_user_id);
    return;
  }
  switch (msg.type) {
    case IceWorkMsg::Type::Login: {
      break;
    }
    case IceWorkMsg::Type::RetryWithTurn:
    case IceWorkMsg::Type::UserJoinTransmission: {
      std::string remote_user_id = msg.remote_user_id;
      std::string transmission_id = msg.transmission_id;
      LOG_INFO("Remote user joined transmission");

      if (remote_user_id == info_.user_id) {
        break;
      }

      if (ice_transport_) {
        ice_transport_->DestroyIceTransmission();
      }

      ice_transport_ = std::make_shared<IceTransport>(
          clock_, true, transmission_id, info_.user_id, remote_user_id, ws_,
          on_ice_status_change_, callbacks_.user_data);

      ice_transport_->SetLocalCapabilities(
          info_.hardware_acceleration, info_.native_video_output,
          info_.trickle_ice, info_.reliable_ice, info_.turn_mode,
          info_.enable_srtp,
          info_.video_content_type, info_.video_quality,
          info_.video_frame_rate, info_.video_degradation_preference,
          preferred_video_pt_,
          video_payload_types_, audio_payload_types_, info_.starting_bitrates,
          info_.disable_receiver_padding_probing, info_.desktop_realtime_rate_control,
          info_.experimental_svc);

      ice_transport_->SetOnReceiveFunc(callbacks_.on_receive_video_frame,
                                       callbacks_.on_receive_audio_buffer,
                                       callbacks_.on_receive_data_buffer,
                                       callbacks_.on_receive_encoded_video,
                                       callbacks_.on_first_video_frame);

      ice_transport_->SetOnSelectedRoute(callbacks_.on_selected_route);
      ice_transport_->SetOnReceiveNetStatusReportFunc(
          callbacks_.on_net_status_report);

      ice_transport_->SetDirectPolicy(info_.direct_policy, info_.direct_error);
      if (ice_transport_->InitIceTransmission(
              info_.ice_config.value_or(IceServerConfiguration{})) != 0) {
        is_ice_transport_ready_ = false;
        ice_transport_.reset();
        pending_ice_candidates_.clear();
        on_ice_status_change_("failed", remote_user_id);
        break;
      }

      ice_transport_->SetVideoPlayoutSmoothing(info_.video_playout_smoothing);
      for (auto& stream_id : media_stream_ids_.video) {
        ice_transport_->AddVideoStream(stream_id);
      }
      for (const auto& [stream_id, content_type] : media_stream_ids_.audio) {
        ice_transport_->AddAudioStream(stream_id, content_type);
      }
      for (auto& stream_id_kv : media_stream_ids_.data) {
        ice_transport_->AddDataStream(stream_id_kv.first, stream_id_kv.second);
      }

      if (info_.trickle_ice) {
        ice_transport_->SendOffer();
      } else {
        ice_transport_->GatherCandidates();
      }
      FlushRemoteIceCandidates();

      break;
    }
    case IceWorkMsg::Type::UserLeaveTransmission: {
      std::string remote_user_id = msg.remote_user_id;
      LOG_INFO("Remote user left transmission");
      ReleaseAllIceTransmission();
      LOG_INFO("Terminate remote transmission");
      break;
    }
    case IceWorkMsg::Type::Offer: {
      std::string transmission_id = msg.transmission_id;
      std::string remote_user_id = msg.remote_user_id;
      if (ice_transport_) {
        ice_transport_->DestroyIceTransmission();
        is_ice_transport_ready_ = false;
      }

      // Enable TURN for answer peer by default
      ice_transport_ = std::make_shared<IceTransport>(
          clock_, false, transmission_id, info_.user_id, remote_user_id, ws_,
          on_ice_status_change_, callbacks_.user_data);

      ice_transport_->SetLocalCapabilities(
          info_.hardware_acceleration, info_.native_video_output,
          info_.trickle_ice, info_.reliable_ice, info_.turn_mode,
          info_.enable_srtp,
          info_.video_content_type, info_.video_quality,
          info_.video_frame_rate, info_.video_degradation_preference,
          preferred_video_pt_,
          video_payload_types_, audio_payload_types_, info_.starting_bitrates,
          info_.disable_receiver_padding_probing, info_.desktop_realtime_rate_control,
          info_.experimental_svc);

      ice_transport_->SetOnReceiveFunc(callbacks_.on_receive_video_frame,
                                       callbacks_.on_receive_audio_buffer,
                                       callbacks_.on_receive_data_buffer,
                                       callbacks_.on_receive_encoded_video,
                                       callbacks_.on_first_video_frame);

      ice_transport_->SetOnSelectedRoute(callbacks_.on_selected_route);
      ice_transport_->SetOnReceiveNetStatusReportFunc(
          callbacks_.on_net_status_report);

      ice_transport_->SetDirectPolicy(info_.direct_policy, info_.direct_error);
      if (ice_transport_->InitIceTransmission(
              info_.ice_config.value_or(IceServerConfiguration{})) != 0) {
        is_ice_transport_ready_ = false;
        ice_transport_.reset();
        pending_ice_candidates_.clear();
        on_ice_status_change_("failed", remote_user_id);
        break;
      }
      ice_transport_->SetTransmissionId(transmission_id);

      ice_transport_->SetVideoPlayoutSmoothing(info_.video_playout_smoothing);
      for (auto& stream_id : media_stream_ids_.video) {
        ice_transport_->AddVideoStream(stream_id);
      }
      for (const auto& [stream_id, content_type] : media_stream_ids_.audio) {
        ice_transport_->AddAudioStream(stream_id, content_type);
      }
      for (auto& stream_id_kv : media_stream_ids_.data) {
        ice_transport_->AddDataStream(stream_id_kv.first, stream_id_kv.second);
      }

      std::string remote_sdp = msg.remote_sdp;
      int ret = ice_transport_->SetRemoteSdp(remote_sdp);
      if (0 != ret) {
        LOG_ERROR("Set remote sdp failed");
        on_ice_status_change_("failed", remote_user_id);
        break;
      }
      FlushRemoteIceCandidates();

      if (info_.trickle_ice) {
        ice_transport_->SendAnswer();
      }
      ice_transport_->GatherCandidates();

      break;
    }
    case IceWorkMsg::Type::Answer: {
      std::string remote_user_id = msg.remote_user_id;
      std::string remote_sdp = msg.remote_sdp;

      if (ice_transport_) {
        int ret = ice_transport_->SetRemoteSdp(remote_sdp);
        if (0 != ret) {
          LOG_ERROR("Set remote sdp failed");
          if (info_.direct_policy.enabled())
            on_ice_status_change_("failed", remote_user_id);
          break;
        }

        if (info_.trickle_ice) {
          ice_transport_->GatherCandidates();
        }
      }

      break;
    }
    case IceWorkMsg::Type::NewCandidate: {
      ApplyRemoteIceCandidate(msg);
      break;
    }
    default: {
      break;
    }
  }
}

void MiniRtcConnection::ApplyRemoteIceCandidate(const IceWorkMsg& msg) {
  const auto signal =
      ParseIceCandidateSignal(msg.new_candidate, msg.candidate_ufrag);
  if (!signal) {
    LOG_WARN("Reject malformed ICE candidate");
    return;
  }
  if (ice_transport_) {
    ice_transport_->AddRemoteCandidate(signal->sdp, signal->ufrag);
    return;
  }

  // The signaling thread can replace the connection before the ICE worker
  // processes its offer/join message. Preserve early candidates and EOC in order.
  for (const auto& pending : pending_ice_candidates_) {
    if (pending.new_candidate == signal->sdp &&
        pending.candidate_ufrag == signal->ufrag) return;
  }
  if (pending_ice_candidates_.size() >= 256) {
    LOG_WARN("ICE candidate queue limit reached before transport creation");
    return;
  }
  auto pending = msg;
  pending.new_candidate = signal->sdp;
  pending.candidate_ufrag = signal->ufrag;
  pending_ice_candidates_.push_back(std::move(pending));
}

void MiniRtcConnection::FlushRemoteIceCandidates() {
  auto pending = std::move(pending_ice_candidates_);
  pending_ice_candidates_.clear();
  for (const auto& msg : pending) ProcessIceWorkMsg(msg);
}

}  // namespace minirtc
