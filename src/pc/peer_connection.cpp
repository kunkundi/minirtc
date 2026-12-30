#include "peer_connection.h"
#include "video_frame_rate.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <exception>
#include <utility>

#include "INIReader.h"
#include "common.h"
#include "ice_utils.h"
#include "log.h"
#include "nlohmann/json.hpp"

namespace minirtc {

using nlohmann::json;

namespace {

// Capture callbacks may still be in flight when ICE retires a peer.
void WarnMissingPeer(std::atomic<std::chrono::steady_clock::time_point>& next,
                     const char* operation) {
  const auto now = std::chrono::steady_clock::now();
  auto deadline = next.load(std::memory_order_relaxed);
  if (now >= deadline && next.compare_exchange_strong(
          deadline, now + std::chrono::seconds(5), std::memory_order_relaxed))
    LOG_WARN("{} failed, remote peer not found", operation);
}

const char* ConnectionStatusToString(MiniRtcConnectionStatus status) {
  switch (status) {
    case MiniRtcConnectionConnecting:
      return "connecting";
    case MiniRtcConnectionConnected:
      return "connected";
    case MiniRtcConnectionGathering:
      return "gathering";
    case MiniRtcConnectionDisconnected:
      return "disconnected";
    case MiniRtcConnectionProxyRelayUnavailable:
      return "proxy_relay_unavailable";
    case MiniRtcConnectionFailed:
      return "failed";
    case MiniRtcConnectionClosed:
      return "closed";
    case MiniRtcConnectionIncorrectPassword:
      return "incorrect_password";
    case MiniRtcConnectionNoSuchTransmissionId:
      return "no_such_transmission_id";
    case MiniRtcConnectionRemoteUnavailable:
      return "remote_unavailable";
    default:
      return "unknown";
  }
}

MiniRtcVideoContentType ParseVideoContentType(const std::string& value) {
  if (value == "realtime_video") {
    return MiniRtcVideoContentTypeRealtimeVideo;
  }
  if (value != "screen_content") {
    LOG_WARN("Invalid video content type [{}], using screen_content", value);
  }
  return MiniRtcVideoContentTypeScreenContent;
}

MiniRtcVideoContentType NormalizeVideoContentType(MiniRtcVideoContentType value) {
  if (value == MiniRtcVideoContentTypeRealtimeVideo ||
      value == MiniRtcVideoContentTypeScreenContent) {
    return value;
  }
  LOG_WARN("Invalid video content type [{}], using screen_content",
           static_cast<int>(value));
  return MiniRtcVideoContentTypeScreenContent;
}

MiniRtcVideoDegradationPreference ParseVideoDegradationPreference(
    const std::string& value) {
  if (value == "maintain_resolution" || value == "quality_priority") {
    return MiniRtcVideoDegradationPreferenceMaintainResolution;
  }
  if (value == "balanced") {
    return MiniRtcVideoDegradationPreferenceBalanced;
  }
  if (value == "disabled" || value == "fixed") {
    return MiniRtcVideoDegradationPreferenceDisabled;
  }
  if (value != "maintain_frame_rate" && value != "frame_rate_priority") {
    LOG_WARN(
        "Invalid video degradation preference [{}], using "
        "maintain_resolution",
        value);
    return MiniRtcVideoDegradationPreferenceMaintainResolution;
  }
  return MiniRtcVideoDegradationPreferenceMaintainFrameRate;
}

MiniRtcVideoDegradationPreference NormalizeVideoDegradationPreference(
    MiniRtcVideoDegradationPreference value) {
  if (value == MiniRtcVideoDegradationPreferenceMaintainFrameRate ||
      value == MiniRtcVideoDegradationPreferenceMaintainResolution ||
      value == MiniRtcVideoDegradationPreferenceBalanced ||
      value == MiniRtcVideoDegradationPreferenceDisabled) {
    return value;
  }
  LOG_WARN(
      "Invalid video degradation preference [{}], using "
      "maintain_resolution",
      static_cast<int>(value));
  return MiniRtcVideoDegradationPreferenceMaintainResolution;
}

const char* VideoDegradationPreferenceToString(
    MiniRtcVideoDegradationPreference value) {
  switch (value) {
    case MiniRtcVideoDegradationPreferenceMaintainFrameRate:
      return "maintain_frame_rate";
    case MiniRtcVideoDegradationPreferenceBalanced:
      return "balanced";
    case MiniRtcVideoDegradationPreferenceDisabled:
      return "disabled";
    case MiniRtcVideoDegradationPreferenceMaintainResolution:
    default:
      return "maintain_resolution";
  }
}

MiniRtcTurnMode ParseTurnMode(const std::string &mode, bool legacy_enabled)
{
    const std::pair<const char *, MiniRtcTurnMode> modes[] = {
        {"disabled", MiniRtcTurnDisabled}, {"0", MiniRtcTurnDisabled},
        {"auto", MiniRtcTurnAutoUdpTcp},   {"auto_udp_tcp", MiniRtcTurnAutoUdpTcp},
        {"1", MiniRtcTurnAutoUdpTcp},      {"force_udp", MiniRtcTurnForceUdp},
        {"2", MiniRtcTurnForceUdp},        {"force_tcp", MiniRtcTurnForceTcp},
        {"3", MiniRtcTurnForceTcp},        {"force_udp_tcp", MiniRtcTurnForceUdpTcp},
        {"4", MiniRtcTurnForceUdpTcp}};
    for (const auto &entry : modes) {
        if (mode == entry.first) {
            return entry.second;
        }
    }
    if (!mode.empty()) {
        LOG_WARN("Invalid TURN mode [{}], falling back to legacy enable flag", mode);
    }
    return legacy_enabled ? MiniRtcTurnAutoUdpTcp : MiniRtcTurnDisabled;
}

}  // namespace

PeerConnection::PeerConnection() {}

PeerConnection::~PeerConnection() { user_data_ = nullptr; }

int PeerConnection::Init(PeerConnectionParams params, std::function<int(const std::string&)> send,
                         MiniRtcOnSessionSignal route) {
  if (inited_) return send || route || registration_only_ || direct_ || external_sessions_ ? -1 : 0;
  registration_only_ = route != nullptr;
  const auto& identity = params.user_id;
  user_id_ = identity.substr(0, identity.find('@'));

  StartingBitrates starting_bitrates;
  bool disable_receiver_padding_probing = false;
  if (params.use_cfg_file) {
    INIReader reader(params.cfg_path);
    const StartingBitrates defaults;
    disable_receiver_padding_probing = reader.GetBoolean(
        "bandwidth", "disable_receiver_padding_probing", false);
    starting_bitrates.direct_bps = StartingBitrates::Parse(
        reader.Get("bandwidth", "direct_start_bitrate_bps", ""),
        defaults.direct_bps);
    starting_bitrates.relay_bps = StartingBitrates::Parse(
        reader.Get("bandwidth", "relay_start_bitrate_bps", ""),
        defaults.relay_bps);
    connection_info_.desktop_realtime_rate_control = !reader.GetBoolean(
        "video encoding", "disable_desktop_realtime_rate_control", false);
    cfg_signal_server_ip_ = reader.Get("signal server", "ip", "-1");
    cfg_signal_server_port_ = reader.Get("signal server", "port", "-1");
    cfg_hardware_acceleration_ =
        reader.Get("hardware acceleration", "turn_on", "false");
    cfg_native_video_output_ =
        reader.Get("native video output", "turn_on", "false");
    cfg_av1_encoding_ = reader.Get("av1 encoding", "turn_on", "false");
    cfg_turn_mode_ = reader.Get("turn mode", "mode", "");
    cfg_enable_turn_ = reader.Get("enable turn", "turn_on", "false");
    cfg_enable_srtp_ = reader.Get("enable srtp", "turn_on", "true");
    cfg_video_content_type_ =
        reader.Get("video content type", "type", "screen_content");
    cfg_video_quality_ = reader.Get("video quality", "quality", "high");
    cfg_video_frame_rate_ = reader.Get("video frame rate", "fps", "60");
    cfg_video_degradation_preference_ = reader.Get(
        "video degradation preference", "preference", "maintain_resolution");

    signal_server_port_ = stoi(cfg_signal_server_port_);

    hardware_acceleration_ =
        cfg_hardware_acceleration_ == "true" ? true : false;
    native_video_output_ =
        cfg_native_video_output_ == "true" ? true : false;
    video_codec_ = cfg_av1_encoding_ == "true" ? MiniRtcVideoCodecAV1 : MiniRtcVideoCodecH264;
    if (reader.Get("h265 encoding", "turn_on", "false") == "true")
      video_codec_ = MiniRtcVideoCodecH265;
    turn_mode_ = ParseTurnMode(cfg_turn_mode_, cfg_enable_turn_ == "true");
    enable_srtp_ = cfg_enable_srtp_ == "true" ? true : false;
    video_content_type_ = ParseVideoContentType(cfg_video_content_type_);
    video_frame_rate_ =
        NormalizeVideoFrameRate(std::stoi(cfg_video_frame_rate_));
    video_degradation_preference_ = ParseVideoDegradationPreference(
        cfg_video_degradation_preference_);
    if (cfg_video_quality_ == "low") {
      video_quality_ = MiniRtcVideoQualityLow;
    } else if (cfg_video_quality_ == "medium") {
      video_quality_ = MiniRtcVideoQualityMedium;
    } else {
      video_quality_ = MiniRtcVideoQualityHigh;
    }
  } else {
    starting_bitrates = StartingBitrates::Normalize(
        params.direct_start_bitrate_bps, params.relay_start_bitrate_bps);
    disable_receiver_padding_probing = params.disable_receiver_padding_probing;
    connection_info_.desktop_realtime_rate_control =
        params.desktop_encoding_mode == MiniRtcDesktopEncodingModeLowLoad;
    cfg_signal_server_ip_ = params.signal_server_ip;
    signal_server_port_ = params.signal_server_port;
    hardware_acceleration_ = params.hardware_acceleration;
    native_video_output_ = params.native_video_output;
    video_codec_ = params.video_codec;
    if (MiniRtcIsValidTurnMode(params.turn_mode)) {
      turn_mode_ = params.turn_mode;
    } else {
      LOG_WARN("Invalid TURN mode value [{}], disabling TURN",
               static_cast<int>(params.turn_mode));
      turn_mode_ = MiniRtcTurnDisabled;
    }
    enable_srtp_ = params.enable_srtp;
    video_content_type_ = NormalizeVideoContentType(params.video_content_type);
    video_quality_ = params.video_quality;
    video_frame_rate_ = NormalizeVideoFrameRate(params.video_frame_rate);
    video_degradation_preference_ = NormalizeVideoDegradationPreference(
        params.video_degradation_preference);

    cfg_signal_server_port_ = std::to_string(signal_server_port_);
  }

  network_proxy_ = params.network_proxy;
  connection_info_.starting_bitrates = starting_bitrates;
  connection_info_.disable_receiver_padding_probing =
      disable_receiver_padding_probing;
  connection_info_.hardware_acceleration = hardware_acceleration_;
  connection_info_.native_video_output = native_video_output_;
  connection_info_.trickle_ice = trickle_ice_;
  connection_info_.reliable_ice = reliable_ice_;
  connection_info_.turn_mode = network_proxy_ ? MiniRtcTurnForceTcp : turn_mode_;
  connection_info_.enable_srtp = enable_srtp_;
  connection_info_.video_content_type = video_content_type_;
  connection_info_.video_codec = video_codec_;
  connection_info_.video_quality = video_quality_;
  connection_info_.video_frame_rate = video_frame_rate_;
  connection_info_.video_degradation_preference =
      video_degradation_preference_;

  LOG_INFO("Read config success, use configure file [{}]", params.use_cfg_file);

  LOG_DEBUG("Signal server ip [{}] port [{}]", cfg_signal_server_ip_,
            cfg_signal_server_port_);

  LOG_INFO("Hardware accelerated codec [{}]",
           hardware_acceleration_ ? "ON" : "OFF");
  LOG_INFO("Native video output [{}]",
           native_video_output_ ? "ON" : "OFF");
  LOG_INFO("Video format [{}]", video_codec_ == MiniRtcVideoCodecAV1 ? "AV1" :
           video_codec_ == MiniRtcVideoCodecH265 ? "H.265" : "H.264");
  LOG_INFO("Video frame rate [{} fps]", video_frame_rate_);
  LOG_INFO("Video degradation preference [{}]",
           VideoDegradationPreferenceToString(
               video_degradation_preference_));
  LOG_INFO("Video content type [{}]",
           video_content_type_ == MiniRtcVideoContentTypeScreenContent
               ? "screen_content"
               : "realtime_video");
  LOG_INFO("TURN mode [{}]", MiniRtcTurnModeName(connection_info_.turn_mode));

  on_receive_video_buffer_ = params.on_receive_video_buffer;
  on_receive_audio_buffer_ = params.on_receive_audio_buffer;
  on_receive_data_buffer_ = params.on_receive_data_buffer;

  on_receive_video_frame_ = params.on_receive_video_frame;

  on_signal_status_ = params.on_signal_status;
  on_connection_status_ = params.on_connection_status;
  on_net_status_report_ = params.on_net_status_report;
  user_data_ = params.user_data;

  enable_renegotiation_ = params.enable_renegotiation;
  on_renegotiation_ = params.on_renegotiation;
  connection_callbacks_.on_receive_video_frame = params.on_receive_video_frame;
  connection_callbacks_.on_receive_encoded_video = params.on_receive_encoded_video;
  connection_callbacks_.on_receive_audio_buffer =
      params.on_receive_audio_buffer;
  connection_callbacks_.on_receive_data_buffer = params.on_receive_data_buffer;

  connection_callbacks_.on_net_status_report = params.on_net_status_report;
  connection_callbacks_.user_data = user_data_;

  on_signal_message_ = params.on_signal_message;
  on_signal_exchange_ = params.on_signal_exchange;
  clock_ = std::make_shared<SystemClock>();
  if (send) {
    external_signal_ready_ = std::make_shared<std::atomic<bool>>(false);
    signal_sender_ = std::make_shared<CallbackSignalSender>(
        [ready = external_signal_ready_, send = std::move(send)](const std::string& msg) {
          if (!ready->load()) return -1;
          return send(msg);
        });
    external_sessions_ = std::make_shared<SessionSignaling>(signal_sender_, SessionCallbacks());
    external_sessions_->LoggedIn(identity, json::object());
    StartIceWorker();
    inited_ = true;
    return UpdateExternalSignalStatus(MiniRtcSignalConnected);
  }
  SignalingClient::Options options;
  options.server = cfg_signal_server_ip_;
  options.port = signal_server_port_;
  options.identity = identity;
  options.signaling_proxy = std::move(params.signaling_proxy);
  options.network_proxy = network_proxy_;
  options.diagnostic_directory = diagnostic_directory_;
  options.announcements = announcements_;
  SignalingClient::Callbacks callbacks;
  if (route) {
    callbacks.sessions.route = [route, context = user_data_](const MiniRtcSessionSignal& signal) {
      return route(&signal, context);
    };
  } else {
    callbacks.sessions = SessionCallbacks();
  }
  callbacks.context = user_data_;
  callbacks.exchange = on_signal_exchange_;
  callbacks.incoming = [this](const std::string& wire, json message) {
    if (!registration_only_)
      DispatchSignal(wire, std::move(message));
    else if (signaling_->Authenticated() && on_signal_message_)
      on_signal_message_(wire.data(), wire.size(), user_data_);
  };
  callbacks.logged_in = [this](const json& message) { LoggedIn(message); };
  callbacks.notification = [this](const std::string& wire) {
    if (on_signal_message_) on_signal_message_(wire.data(), wire.size(), user_data_);
  };
  callbacks.status = [this](MiniRtcSignalStatus status, bool transport_closed) {
    if (transport_closed) ClearPeerConnections("signaling transport closed");
    if (on_signal_status_) on_signal_status_(status, user_id_.data(), user_id_.size(), user_data_);
  };
  signaling_ = std::make_shared<SignalingClient>();
  signal_sender_ = signaling_;
  if (signaling_->Start(std::move(options), std::move(callbacks)) != 0) {
    signaling_->Close();
    signal_sender_.reset();
    signaling_.reset();
    return -1;
  }
  if (!registration_only_) StartIceWorker();

  LOG_INFO("Peer initialization finished");

  inited_ = true;
  return 0;
}

int PeerConnection::UpdateConnectionSettings(bool hardware_acceleration,
                                            MiniRtcVideoCodec codec,
                                            MiniRtcTurnMode turn_mode,
                                            std::optional<bool> desktop_realtime_rate_control) {
  if (!MiniRtcIsValidTurnMode(turn_mode) || codec > MiniRtcVideoCodecH264Only) return -1;
  std::lock_guard lock(connection_info_mutex_);
  connection_info_.hardware_acceleration = hardware_acceleration;
  connection_info_.video_codec = codec;
  connection_info_.turn_mode = network_proxy_ ? MiniRtcTurnForceTcp : turn_mode;
  if (desktop_realtime_rate_control.has_value())
    connection_info_.desktop_realtime_rate_control = *desktop_realtime_rate_control;
  return 0;
}

int PeerConnection::ExchangeSignal(MiniRtcSignalExchangeStage stage, const std::string& message) {
  const int result = SignalingClient::Exchange(on_signal_exchange_, user_data_, stage, message, *signal_sender_);
  if (result == -1) UpdateExternalSignalStatus(MiniRtcSignalFailed);
  return result;
}

int PeerConnection::Join(const std::string& target, uint64_t attempt_id, uint32_t timeout_ms) {
  auto* sessions = Sessions();
  return !registration_only_ && sessions && (!attempt_id || inited_)
             ? sessions->Join(target, attempt_id, timeout_ms) : -1;
}

MiniRtcJoinProgress PeerConnection::PollJoin(uint64_t id) {
  auto* sessions = Sessions();
  return sessions ? sessions->PollJoin(id) : MiniRtcJoinProgressUnknown;
}

void PeerConnection::CancelJoin(uint64_t id) {
  if (auto* sessions = Sessions()) sessions->CancelJoin(id);
}

int PeerConnection::Leave(const std::string& target) {
  auto* sessions = Sessions();
  if (!sessions || sessions->Leave(target) != 0) return -1;
  ClearPeerConnections("leave transmission");
  return 0;
}

int PeerConnection::DisconnectPeer(const std::string& transmission_id,
                                    const std::string& remote_user_id) {
  if (transmission_id.empty() || remote_user_id.empty() ||
      remote_user_id == user_id_) {
    return -1;
  }

  std::shared_ptr<ConnectionInterface> connection;
  int result = -1;
  {
    std::shared_lock lock(peer_connection_map_mutex_);
    const auto it = peer_connection_map_.find(remote_user_id);
    if (it == peer_connection_map_.end()) return -1;
    connection = it->second;
    if (auto* sessions = Sessions()) result = sessions->Disconnect(transmission_id, remote_user_id);
  }
  RetirePeerConnection(remote_user_id, connection, MiniRtcConnectionClosed);
  return result;
}

int PeerConnection::AddVideoStream(const char* stream_id) {
  LOG_DEBUG("Add video stream [{}]", stream_id);
  media_stream_ids_.video.push_back(stream_id);
  return 0;
}

int PeerConnection::AddAudioStream(const char* stream_id,
                                   MiniRtcAudioContentType content_type) {
  LOG_DEBUG("Add audio stream [{}]", stream_id);
  media_stream_ids_.audio.emplace_back(stream_id, content_type);
  return 0;
}

int PeerConnection::AddDataStream(const char* stream_id, bool reliable) {
  LOG_DEBUG("Add data stream [{}] reliable: {}", stream_id, reliable);
  media_stream_ids_.data.insert(std::make_pair(stream_id, reliable));
  return 0;
}

int PeerConnection::Destroy() {
  if (external_signal_ready_) external_signal_ready_->store(false);
  {
    std::unique_lock lock(peer_connection_map_mutex_);
    destroying_ = true;
  }
  ClearPeerConnections("destroy peer connection");
  StopIceWorker();
  if (signaling_) signaling_->Close();

  return 0;
}

bool PeerConnection::IsTerminalConnectionStatus(MiniRtcConnectionStatus status) const {
  return status == MiniRtcConnectionDisconnected ||
         status == MiniRtcConnectionProxyRelayUnavailable ||
         status == MiniRtcConnectionFailed ||
         status == MiniRtcConnectionClosed;
}

std::shared_ptr<ConnectionInterface>
PeerConnection::CreateManagedPeerConnection(const std::string& remote_user_id,
                                            const ConnectionInfo& info, std::function<void(MiniRtcSessionEvent)> observe) {
  auto weak_connection = std::make_shared<std::weak_ptr<ConnectionInterface>>();
  ConnectionCallbacks callbacks = connection_callbacks_;
  if (enable_renegotiation_) {
    callbacks.video_updates = std::make_shared<VideoUpdateCallbacks>();
    if (signaling_) {
      callbacks.video_updates->signaling_ready = [client = signaling_] {
        return client->Authenticated();
      };
    } else if (external_signal_ready_) {
      callbacks.video_updates->signaling_ready = [ready = external_signal_ready_] {
        return ready->load();
      };
    }
  }
  if (callbacks.video_updates && on_renegotiation_) {
    callbacks.video_updates->notify = [this, remote_user_id, weak_connection](
        VideoNegotiation& source, VideoUpdateEvent update) {
      std::unique_lock lock(peer_connection_map_mutex_);
      // Bind at delivery, so work from a previous callback cannot edit a
      // replacement transport before its Ready notification.
      pending_callbacks_.emplace_back([this, remote_user_id, weak_connection,
                                       session = source.weak_from_this(), update = std::move(update)] {
        {
          std::unique_lock current(peer_connection_map_mutex_);
          const auto it = peer_connection_map_.find(remote_user_id);
          if (it == peer_connection_map_.end() || it->second != weak_connection->lock()) return;
          auto& active = it->second->video_updates;
          if (update.status == MiniRtcRenegotiationReady) {
            if (session.expired()) return;
            active = session;
          } else {
            if (active.owner_before(session) || session.owner_before(active)) return;
            if (update.status == MiniRtcRenegotiationClosed) active.reset();
          }
        }
        update.Deliver(remote_user_id, on_renegotiation_, user_data_);
      });
      DrainConnectionCallbacks(lock);
    };
  }
  if (auto* sessions = Sessions())
    callbacks.on_first_video_frame = sessions->FirstFrame(remote_user_id,info.transmission_id);
  if (observe) {
    callbacks.on_selected_route = [this, remote_user_id, weak_connection](bool relay) {
      std::shared_lock lock(peer_connection_map_mutex_);
      const auto connection = weak_connection->lock();
      const auto it = peer_connection_map_.find(remote_user_id);
      if (connection && it != peer_connection_map_.end() && it->second == connection)
        connection->observe_session(relay ? MiniRtcSessionRelay : MiniRtcSessionDirect);
    };
  }
  callbacks.on_ice_failure = [this, remote_user_id, weak_connection](MiniRtcIceFailure failure) {
    if (auto connection = weak_connection->lock())
      RetirePeerConnection(remote_user_id, connection, MiniRtcConnectionFailed, true, failure);
  };
  callbacks.on_connection_status = [this, remote_user_id, weak_connection](
                                       MiniRtcConnectionStatus status,
                                       const char*, size_t, void*) {
    const auto connection = weak_connection->lock();
    if (!connection) return;
    if (IsTerminalConnectionStatus(status)) {
      RetirePeerConnection(remote_user_id, connection, status);
      return;
    }
    std::unique_lock lock(peer_connection_map_mutex_);
    const auto current = peer_connection_map_.find(remote_user_id);
    if (current == peer_connection_map_.end() || current->second != connection ||
        (direct_ && direct_closing_)) return;
    if (status == MiniRtcConnectionConnected && connection->observe_session)
      connection->observe_session(MiniRtcSessionConnected);
    QueueConnectionStatus(status, remote_user_id);
    DrainConnectionCallbacks(lock);

  };

  std::shared_ptr<ConnectionInterface> connection;
  if (direct_ || remote_user_id.find("web") == std::string::npos) {
    connection = std::make_shared<MiniRtcConnection>(
        clock_, signal_sender_, info, media_stream_ids_, callbacks);
  } else {
    connection = std::make_shared<DataChannelConnection>(
        clock_, signal_sender_, info, media_stream_ids_, callbacks);
  }

  if (observe) {
    connection->observe_session = [notify = std::move(observe)](MiniRtcSessionEvent event) {
      try { notify(event); }
      catch (...) { LOG_WARN("RTC session observer failed"); }
    };
  }
  *weak_connection = connection;
  return connection;
}

void PeerConnection::QueueConnectionStatus(MiniRtcConnectionStatus status, const std::string& id,
                                            MiniRtcIceFailure failure) {
  pending_callbacks_.emplace_back([this, status, id, failure] {
    if (on_ice_failure_ && failure != MiniRtcIceFailureUnknown)
      on_ice_failure_(failure, id.data(), id.size(), user_data_);
    else if (on_connection_status_)
      on_connection_status_(status, id.data(), id.size(), user_data_);
  });
}

// Order callbacks with map updates, but allow reentrant sends and disconnects.
void PeerConnection::DrainConnectionCallbacks(std::unique_lock<std::shared_mutex>& lock) {
  if (dispatching_callbacks_) return;
  dispatching_callbacks_ = true;
  while (!pending_callbacks_.empty()) {
    auto callback = std::move(pending_callbacks_.front());
    pending_callbacks_.pop_front();
    lock.unlock();
    try {
      callback();
    } catch (...) {
      LOG_ERROR("Connection callback failed");
    }
    lock.lock();
  }
  dispatching_callbacks_ = false;
}

void PeerConnection::QueueTransportCleanup(
    const std::string& id, const std::shared_ptr<ConnectionInterface>& connection) {
  // Close the binding before a replacement can publish Ready. The retiring
  // transport's later callbacks will fail the connection identity check.
  if (!connection->video_updates.expired()) {
    connection->video_updates.reset();
    pending_callbacks_.emplace_back([this, id] {
      VideoUpdateEvent{MiniRtcRenegotiationClosed, false, {}}.Deliver(
          id, on_renegotiation_, user_data_);
    });
  }
  // The worker serializes teardown with ICE work already in progress. It
  // drains this queue before it stops, so a transport never joins itself.
  std::lock_guard lock(ice_work_mutex_);
  terminal_connection_cleanup_queue_.push(connection);
  ice_work_cv_.notify_one();
}

void PeerConnection::RetirePeerConnection(
    const std::string& remote_user_id,
    const std::shared_ptr<ConnectionInterface>& connection,
    MiniRtcConnectionStatus status, bool notify, MiniRtcIceFailure failure) {
  std::unique_lock lock(peer_connection_map_mutex_);
  const auto it = peer_connection_map_.find(remote_user_id);
  if (it == peer_connection_map_.end() || it->second != connection) return;
  QueueTransportCleanup(remote_user_id, connection);
  peer_connection_map_.erase(it);
  if (connection->observe_session) connection->observe_session(MiniRtcSessionClosed);
  LOG_INFO("Retire peer connection after status [{}]", ConnectionStatusToString(status));
  if (notify && (!direct_ || !direct_terminal_reported_.exchange(true)))
    QueueConnectionStatus(status, remote_user_id, failure);
  DrainConnectionCallbacks(lock);
}

bool PeerConnection::IsCurrentPeerConnection(
    const std::string& remote_user_id,
    const std::shared_ptr<ConnectionInterface>& connection) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(remote_user_id);
  return it != peer_connection_map_.end() && it->second == connection;
}

std::shared_ptr<ConnectionInterface> PeerConnection::ReplaceOrCreatePeerConnection(
    const std::string& remote_user_id, ConnectionOrigin origin, const ConnectionInfo& info,
    std::function<void(MiniRtcSessionEvent)> observe, const SessionSignaling::Binding& binding) {
  auto connection = CreateManagedPeerConnection(remote_user_id, info, std::move(observe));
  const int init_result = connection->Init();
  {
    std::unique_lock lock(peer_connection_map_mutex_);
    if (destroying_) return nullptr;
    if (binding) binding->Activate();
    auto it = peer_connection_map_.find(remote_user_id);
    if (it != peer_connection_map_.end()) {
      QueueTransportCleanup(remote_user_id, it->second);
      if (it->second->observe_session) it->second->observe_session(MiniRtcSessionClosed);
      // A fresh incoming join starts a new controller session. A replacement
      // offer on the viewer side continues the existing viewing session.
      if (origin == ConnectionOrigin::Join)
        QueueConnectionStatus(MiniRtcConnectionClosed, remote_user_id);
      LOG_WARN("Replacing existing peer connection");
    }
    peer_connection_map_[remote_user_id] = connection;
    DrainConnectionCallbacks(lock);
  }

  if (init_result != 0) {
    const bool notify = origin != ConnectionOrigin::Offer || Sessions()->FailPendingOffer();
    RetirePeerConnection(remote_user_id, connection, MiniRtcConnectionFailed, notify);
    return nullptr;
  }

  return connection;
}

void PeerConnection::ClearPeerConnections(const char* reason) {
  std::unique_lock lock(peer_connection_map_mutex_);
  if (!peer_connection_map_.empty())
    LOG_INFO("Clear [{}] peer connection(s), reason=[{}]", peer_connection_map_.size(), reason);
  if (signaling_) signaling_->ClearSessions();
  if (external_sessions_) external_sessions_->ClearSessions();
  for (const auto& [id, connection] : peer_connection_map_) {
    if (connection->observe_session) connection->observe_session(MiniRtcSessionClosed);
    QueueTransportCleanup(id, connection);
    if (!direct_ || !direct_terminal_reported_.exchange(true))
      QueueConnectionStatus(MiniRtcConnectionClosed, id);
  }
  peer_connection_map_.clear();
  DrainConnectionCallbacks(lock);
}

int PeerConnection::SendVideoFrame(const MiniRtcVideoFrame* video_frame,
                                   const char* stream_id) {
  std::shared_lock lock(peer_connection_map_mutex_);
  for (auto& peer_connection : peer_connection_map_) {
    if (peer_connection.second) {
      peer_connection.second->SendVideoFrame(video_frame, stream_id);
    }
  }

  return 0;
}

std::shared_ptr<VideoNegotiation> PeerConnection::VideoUpdates(const std::string& remote_id) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(remote_id);
  return it == peer_connection_map_.end() ? nullptr : it->second->video_updates.lock();
}

int PeerConnection::RequestRemoteVideoKeyFrame(const std::string& remote_id,
                                              const char* stream_id) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(remote_id);
  if (it == peer_connection_map_.end() || !it->second) return -1;
  return it->second->RequestRemoteVideoKeyFrame(stream_id);
}

int PeerConnection::RequestVideoKeyFrame(const char* stream_id) {
  std::shared_lock lock(peer_connection_map_mutex_);
  int ret = -1;
  for (auto& peer_connection : peer_connection_map_) {
    if (peer_connection.second &&
        peer_connection.second->RequestVideoKeyFrame(stream_id) == 0) {
      ret = 0;
    }
  }

  return ret;
}

int PeerConnection::UpdateVideoBitrateLimit(const std::string& remote_id,
                                           int max_bitrate_bps) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(remote_id);
  if (it == peer_connection_map_.end() || !it->second) return -1;
  return it->second->UpdateVideoBitrateLimit(max_bitrate_bps);
}

bool PeerConnection::IsDataOnly(const std::string& remote_id) {
  std::shared_lock lock(peer_connection_map_mutex_);
  const auto it = peer_connection_map_.find(remote_id);
  return it != peer_connection_map_.end() && it->second->IsDataOnly();
}

int PeerConnection::SetVideoSendPaused(const std::string& remote_id, bool paused) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(remote_id);
  if (it == peer_connection_map_.end() || !it->second) return -1;
  return it->second->SetVideoSendPaused(paused);
}

int PeerConnection::SetAudioSendPaused(const std::string& remote_id, bool paused) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(remote_id);
  if (it == peer_connection_map_.end() || !it->second) return -1;
  return it->second->SetAudioSendPaused(paused);
}

int PeerConnection::UpdateVideoResolution(const std::string& remote_id,
                                           int width, int height) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(remote_id);
  if (it == peer_connection_map_.end() || !it->second) return -1;
  return it->second->UpdateVideoResolution(width, height);
}

int PeerConnection::UpdateVideoSettings(const std::string& remote_id,
                                        MiniRtcVideoQuality quality, int frame_rate,
                                        MiniRtcVideoDegradationPreference preference) {
  std::shared_lock lock(peer_connection_map_mutex_);
  const auto it = peer_connection_map_.find(remote_id);
  if (it == peer_connection_map_.end() || !it->second) return -1;
  return it->second->UpdateVideoSettings(quality, frame_rate, preference);
}

int PeerConnection::RequestAllVideoKeyFrames() {
  std::shared_lock lock(peer_connection_map_mutex_);
  int ret = -1;
  for (auto& peer_connection : peer_connection_map_) {
    if (peer_connection.second &&
        peer_connection.second->RequestAllVideoKeyFrames() == 0) {
      ret = 0;
    }
  }

  return ret;
}

int PeerConnection::SendAudioFrame(const MiniRtcAudioFrame* audio_frame,
                                   const char* stream_id) {
  std::shared_lock lock(peer_connection_map_mutex_);
  for (auto& peer_connection : peer_connection_map_) {
    if (peer_connection.second) {
      peer_connection.second->SendAudioFrame(audio_frame, stream_id);
    }
  }

  return 0;
}

int PeerConnection::SendDataFrame(const char* data, size_t size,
                                  const char* stream_id) {
  std::shared_lock lock(peer_connection_map_mutex_);
  if (peer_connection_map_.empty()) return -1;
  int result = 0;
  for (const auto& [id, connection] : peer_connection_map_) {
    const int sent = connection->SendDataFrame(data, size, stream_id);
    if (!result) result = sent;
  }
  return result;
}

int PeerConnection::SendReliableDataFrame(const char* data, size_t size,
                                          const char* stream_id) {
  std::shared_lock lock(peer_connection_map_mutex_);
  if (peer_connection_map_.empty()) return -1;
  size_t blocked = 0;
  int result = 0;
  for (const auto& [id, connection] : peer_connection_map_) {
    const int sent = connection->SendReliableDataFrame(data, size, stream_id);
    if (sent == MiniRtcSendWouldBlock) ++blocked;
    else if (!result) result = sent;
  }
  if (blocked == peer_connection_map_.size()) return MiniRtcSendWouldBlock;
  return blocked && !result ? -1 : result;
}

int PeerConnection::SendVideoFrameToPeer(const MiniRtcVideoFrame* video_frame,
                                         const char* stream_id,
                                         const char* remote_peer_id,
                                         size_t remote_peer_id_size) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(
      std::string(remote_peer_id, remote_peer_id_size));
  if (it != peer_connection_map_.end() && it->second) {
    it->second->SendVideoFrame(video_frame, stream_id);
  } else {
    lock.unlock();
    WarnMissingPeer(next_missing_video_warning_, "SendVideoFrame");
    return -1;
  }

  return 0;
}

int PeerConnection::SendAudioFrameToPeer(const MiniRtcAudioFrame* audio_frame,
                                         const char* stream_id,
                                         const char* remote_peer_id,
                                         size_t remote_peer_id_size) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(
      std::string(remote_peer_id, remote_peer_id_size));
  if (it != peer_connection_map_.end() && it->second) {
    const int result = it->second->SendAudioFrame(audio_frame, stream_id);
    if (external_signal_ready_) return result;
  } else {
    lock.unlock();
    WarnMissingPeer(next_missing_audio_warning_, "SendAudioFrame");
    return -1;
  }

  return 0;
}

int PeerConnection::SendDataFrameToPeer(const char* data, size_t size,
                                        const char* stream_id,
                                        const char* remote_peer_id,
                                        size_t remote_peer_id_size) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(
      std::string(remote_peer_id, remote_peer_id_size));
  if (it == peer_connection_map_.end() || !it->second) return -1;
  return it->second->SendDataFrame(data, size, stream_id);
}

int PeerConnection::SendReliableDataFrameToPeer(const char* data, size_t size,
                                                const char* stream_id,
                                                const char* remote_peer_id,
                                                size_t remote_peer_id_size) {
  std::shared_lock lock(peer_connection_map_mutex_);
  auto it = peer_connection_map_.find(
      std::string(remote_peer_id, remote_peer_id_size));
  if (it == peer_connection_map_.end() || !it->second) return -1;
  return it->second->SendReliableDataFrame(data, size, stream_id);
}

int PeerConnection::SendSignalMessage(const char* message, size_t size) {
  if (!message || size == 0) {
    LOG_ERROR("Invalid signal message");
    return -1;
  }
  if (signaling_) {
    if (registration_only_ && !signaling_->Authenticated()) return -1;
    return signaling_->SendApplication(message, size);
  }
  if (direct_ || !signal_sender_ || !external_signal_ready_ || !external_signal_ready_->load()) return -1;
  if (announcements_ && size <= 8192) {
    const auto request = json::parse(message, message + size, nullptr, false);
    json reply, wire;
    if (announcements_->Request(request, reply, wire)) {
      if (!wire.is_null() && signal_sender_->Send(wire.dump()) != 0) return -1;
      if (!reply.is_null() && on_signal_message_) {
        const auto text = reply.dump();
        on_signal_message_(text.data(), text.size(), user_data_);
      }
      return 0;
    }
  }
  return signal_sender_->Send(std::string(message, size));
}

int PeerConnection::VerifySignal(bool after_resume) {
  if (!signaling_) return -1;
  signaling_->Verify(after_resume);
  return 0;
}

int PeerConnection::ForceSignalReconnect() {
  if (!signaling_) return -1;
  signaling_->Reconnect();
  return 0;
}

int64_t PeerConnection::GetSystemTimeMicros() {
  if (clock_) {
    return clock_->CurrentTimeUs();
  }
  return 0;
}

bool PeerConnection::BuildConnectionInfo(const json& ice,
                                         const std::string& transmission_id,
                                         const std::string& remote_user_id,
                                         ConnectionInfo& info) {
  {
    std::lock_guard lock(connection_info_mutex_);
    info = connection_info_;
  }
  info.transmission_id = transmission_id;
  info.user_id = user_id_;
  info.remote_user_id = remote_user_id;
  IceServerConfiguration config;
  if (!ParseIceServerConfiguration(ice, config)) {
    LOG_WARN("Reject invalid or expired ICE configuration");
    return false;
  }
  // Keep TLS hostnames intact for SNI and certificate verification. Only
  // proxied peers advertise this capability to the signaling service.
  if (!network_proxy_)
    config.servers.erase(std::remove_if(config.servers.begin(), config.servers.end(),
        [](const auto& server) { return server.tls; }), config.servers.end());
  if (MiniRtcIsRelayOnly(info.turn_mode) &&
      std::none_of(config.servers.begin(), config.servers.end(),
                   [&](const auto& server) {
                     return IceTurnTransportAllowed(server, info.turn_mode);
                   })) {
    LOG_WARN(
        "Per-connection ICE configuration has no relay matching forced TURN "
        "mode");
    return false;
  }
  LOG_INFO(
      "Using per-connection ICE configuration, endpoints [{}], expires [{}]",
      config.servers.size(), config.expires_at);
  config.proxy = network_proxy_;
  config.path_cache_scope =
      cfg_signal_server_ip_ + ":" + std::to_string(signal_server_port_);
  config.path_cache_directory = ice_path_cache_directory_;
  info.ice_config = std::move(config);
  return true;
}

int PeerConnection::ReceiveSignaling(const std::string& msg) {
  if (!external_signal_ready_ || !external_signal_ready_->load() || msg.empty() || msg.size() > 1024 * 1024)
    return -1;
  auto j = json::parse(msg, nullptr, false);
  if (!j.is_object() || !j.contains("type") || !j["type"].is_string()) return -1;
  // The transport binds the identity during initialization.
  if (j["type"] == "login" || j["type"] == "transmission_id") return -1;
  return DispatchSignal(msg, std::move(j));
}

int PeerConnection::ReportSessionEvent(uint64_t id, MiniRtcSessionEvent event) {
  auto* sessions = Sessions();
  return registration_only_ && sessions ? sessions->ReportSessionEvent(id, event) : -1;
}

int PeerConnection::UpdateExternalSignalStatus(MiniRtcSignalStatus status) {
  if (!external_signal_ready_ || status < MiniRtcSignalConnecting ||
      status > MiniRtcSignalServerRestarting) return -1;
  external_signal_ready_->store(status == MiniRtcSignalConnected);
  const auto previous = external_sessions_->SetStatus(status);
  if (previous == status) return 0;
  if (status == MiniRtcSignalClosed || status == MiniRtcSignalFailed ||
      status == MiniRtcSignalTlsCertError || status == MiniRtcSignalServerClosed)
    ClearPeerConnections("signaling transport closed");
  if (on_signal_status_)
    on_signal_status_(status, user_id_.data(), user_id_.size(), user_data_);
  return 0;
}

void PeerConnection::LoggedIn(const json& message) {
  const auto identity = message.at("user_id").get<std::string>();
  user_id_ = identity.substr(0, identity.find('@'));
  if (!on_net_status_report_) return;
  const auto stats = MiniRtcEmptyNetTrafficStats();
  on_net_status_report_(identity.data(), identity.size(), MiniRtcTraversalUnknown, &stats,
                        user_id_.data(), user_id_.size(), user_data_);
}

int PeerConnection::DispatchSignal(const std::string& msg, json j) {
  if (external_signal_ready_) {
    const int exchange = ExchangeSignal(MiniRtcSignalExchangeStageIncomingMessage, msg);
    if (exchange != 0) return exchange == -1 ? -1 : 0;
    if (external_sessions_->Receive(j)) return 0;
  }
  if (j.is_object() && j.contains("type") && j["type"].is_string()) {
    const auto t = j["type"].get<std::string>();
    if (!signaling_ && announcements_ && (t == "announcement_catalog" || t == "announcement_body")) {
      json reply;
      if (announcements_->Receive(j, reply)) {
        if (!reply.is_null() && on_signal_message_) {
          const auto text = reply.dump();
          on_signal_message_(text.data(), text.size(), user_data_);
        }
        return 0;
      }
    }
    if (internal_signal_types_.find(t) != internal_signal_types_.end()) {
      ProcessSignal(j);
      return 0;
    }
  }
  if (on_signal_message_) {
    on_signal_message_(msg.data(), msg.size(), user_data_);
  }
  return 0;
}

SessionSignaling::Callbacks PeerConnection::SessionCallbacks() {
  SessionSignaling::Callbacks callbacks;
  callbacks.negotiate = [this](const SessionNegotiation& setup,
                               const SessionSignaling::Binding& binding) {
    Negotiate(
        setup, [binding](MiniRtcSessionEvent event) { binding->Observe(event); }, binding);
  };
  callbacks.leave = [this](const std::string& remote, const std::string&) { RemoteLeft(remote); };
  callbacks.rejected = [this](const std::string& target, MiniRtcConnectionStatus status,
                              const json& message) {
    if (on_signal_message_) {
      const auto wire = message.dump();
      on_signal_message_(wire.data(), wire.size(), user_data_);
    }
    if (on_connection_status_) on_connection_status_(status, target.data(), target.size(), user_data_);
  };
  return callbacks;
}

void PeerConnection::RemoteLeft(const std::string& remote) {
  std::shared_ptr<ConnectionInterface> connection;
  {
    std::shared_lock lock(peer_connection_map_mutex_);
    const auto it = peer_connection_map_.find(remote);
    if (it == peer_connection_map_.end()) return;
    connection = it->second;
  }
  RetirePeerConnection(remote, connection, MiniRtcConnectionClosed);
}

int PeerConnection::StartIncomingSession(const std::string& remote, const std::string& ice,
                                         std::function<void(MiniRtcSessionEvent)> observe) {
  if (!external_signal_ready_ || !external_signal_ready_->load() || remote.empty() ||
      remote.size() > 128 || remote == user_id_ || remote.find('\0') != std::string::npos ||
      ice.empty() || ice.size() > 1024 * 1024)
    return -1;
  SessionNegotiation setup{remote, user_id_, json::parse(ice, nullptr, false), {}, {}};
  return Negotiate(setup, std::move(observe)) ? 0 : -1;
}

bool PeerConnection::Negotiate(const SessionNegotiation& setup,
                               std::function<void(MiniRtcSessionEvent)> observe,
                               const SessionSignaling::Binding& binding) {
  const bool offerer = !setup.offer;
  if (!offerer) remote_user_id_ = setup.remote;
  ConnectionInfo info;
  if (!BuildConnectionInfo(setup.ice, setup.transmission, setup.remote, info)) {
    if ((offerer || Sessions()->FailPendingOffer()) && on_connection_status_)
      on_connection_status_(MiniRtcConnectionFailed, setup.remote.data(), setup.remote.size(),
                            user_data_);
    return false;
  }
  if (!ReplaceOrCreatePeerConnection(setup.remote,
                                     offerer ? ConnectionOrigin::Join : ConnectionOrigin::Offer, info,
                                     std::move(observe), binding))
    return false;
  IceWorkMsg work{};
  work.type = offerer ? IceWorkMsg::UserJoinTransmission : IceWorkMsg::Offer;
  work.transmission_id = setup.transmission;
  work.remote_user_id = setup.remote;
  if (setup.offer) {
    work.remote_sdp = *setup.offer;
    work.video_update = setup.video_update;
  }
  PushIceWorkMsg(work);
  return true;
}

void PeerConnection::ProcessSignal(const json& j) {
  const auto& type = j.at("type").get_ref<const std::string&>();
  switch (HASH_STRING_PIECE(type.c_str())) {
    case "transmission_id"_H: {
      if (j.at("status").get<std::string>() == "success") {
        local_transmission_id_ = j.at("transmission_id").get<std::string>();
        user_id_ = local_transmission_id_;
        Sessions()->AssignDevice(user_id_);
        LOG_INFO("Create transmission successful");
      } else if (j.at("status").get<std::string>() == "fail") {
        LOG_WARN("Create transmission failed");
      }
      break;
    }
    case "video_update"_H: {
      if (!enable_renegotiation_ || !j.contains("transmission_id") ||
          !j["transmission_id"].is_string() || j["transmission_id"].get_ref<const std::string&>().empty() ||
          !j.contains("remote_user_id") || !j["remote_user_id"].is_string()) break;
      IceWorkMsg msg{};
      if (!msg.ReadVideoUpdate(j)) break;
      msg.transmission_id = j["transmission_id"].get<std::string>();
      msg.remote_user_id = j["remote_user_id"].get<std::string>();
      PushIceWorkMsg(msg);
      break;
    }
    case "answer"_H: {
      if (!j.contains("transmission_id") || !j["transmission_id"].is_string() ||
          !j.contains("remote_user_id") || !j["remote_user_id"].is_string() ||
          !j.contains("sdp") || !j["sdp"].is_string() || j["sdp"].get_ref<const std::string&>().empty()) {
        LOG_WARN("Reject answer with missing or invalid required fields");
        break;
      }
      IceWorkMsg msg;
      msg.type = IceWorkMsg::Type::Answer;
      msg.transmission_id = j["transmission_id"].get<std::string>();
      msg.remote_user_id = j["remote_user_id"].get<std::string>();
      msg.remote_sdp = j["sdp"].get<std::string>();
      if (j.contains("video_update")) msg.video_update = j["video_update"];
      remote_user_id_ = msg.remote_user_id;
      PushIceWorkMsg(msg);
      break;
    }
    case "new_candidate"_H: {
      if (!j.contains("transmission_id") || !j["transmission_id"].is_string() ||
          !j.contains("remote_user_id") || !j["remote_user_id"].is_string() ||
          !j.contains("sdp") || !j["sdp"].is_string()) {
        LOG_WARN("Reject candidate with missing or invalid required fields");
        break;
      }
      if (j.contains("ufrag") && !j["ufrag"].is_string()) {
        LOG_WARN("Reject candidate with invalid ICE username fragment");
        break;
      }
      std::string transmission_id = j.at("transmission_id").get<std::string>();
      std::string new_candidate = j["sdp"].get<std::string>();
      std::string remote_user_id = j.at("remote_user_id").get<std::string>();
      const auto candidate =
          ParseIceCandidateSignal(new_candidate, j.value("ufrag", ""));
      if (!candidate) {
        LOG_WARN("Reject malformed ICE candidate before queueing");
        break;
      }

      IceWorkMsg msg;
      msg.type = IceWorkMsg::Type::NewCandidate;
      msg.transmission_id = transmission_id;
      msg.remote_user_id = remote_user_id;
      msg.new_candidate = candidate->sdp;
      msg.ice_ufrag = candidate->ufrag;
      PushIceWorkMsg(msg);

      break;
    }
    case "new_candidate_mid"_H: {
      if (!j.contains("transmission_id") || !j["transmission_id"].is_string() ||
          !j.contains("remote_user_id") || !j["remote_user_id"].is_string() ||
          !j.contains("candidate") || !j["candidate"].is_string() ||
          !j.contains("mid") || !j["mid"].is_string()) {
        LOG_WARN("Reject candidate with missing or invalid required fields");
        break;
      }
      if (j.contains("ufrag") && !j["ufrag"].is_string()) {
        LOG_WARN("Reject candidate with invalid ICE username fragment");
        break;
      }
      std::string transmission_id = j.at("transmission_id").get<std::string>();
      std::string remote_user_id = j.at("remote_user_id").get<std::string>();
      std::string candidate = j["candidate"].get<std::string>();
      std::string mid = j["mid"].get<std::string>();
      const auto parsed_candidate =
          ParseIceCandidateSignal(candidate, j.value("ufrag", ""));
      if (!parsed_candidate || mid.size() > 256 ||
          mid.find('\0') != std::string::npos ||
          mid.find_first_of(" \t\r\n") != std::string::npos) {
        LOG_WARN("Reject malformed ICE candidate before queueing");
        break;
      }

      IceWorkMsg msg;
      msg.type = IceWorkMsg::Type::NewCandidateMid;
      msg.transmission_id = transmission_id;
      msg.remote_user_id = remote_user_id;
      msg.candidate = parsed_candidate->sdp;
      msg.ice_ufrag = parsed_candidate->ufrag;
      msg.mid = mid;
      PushIceWorkMsg(msg);

      break;
    }
    default: {
      break;
    }
  }
}

void PeerConnection::StartIceWorker() {
  ice_worker_running_ = true;
  ice_worker_ = std::thread([this]() {
    while (true) {
      std::shared_ptr<ConnectionInterface> connection_to_cleanup;
      QueuedIceWork work{};

      std::unique_lock<std::mutex> lck(ice_work_mutex_);
      ice_work_cv_.wait(lck, [this] {
        return !terminal_connection_cleanup_queue_.empty() ||
               !ice_work_msg_queue_.empty() || !ice_worker_running_;
      });

      // Terminal cleanup has priority, including while the worker is being
      // stopped. ReleaseAllIceTransmission() joins the transport thread
      // before this worker drops the final shared_ptr.
      if (!terminal_connection_cleanup_queue_.empty()) {
        connection_to_cleanup =
            std::move(terminal_connection_cleanup_queue_.front());
        terminal_connection_cleanup_queue_.pop();
      } else if (!ice_worker_running_) {
        break;
      } else {
        work = std::move(ice_work_msg_queue_.front());
        ice_work_msg_queue_.pop();
      }

      lck.unlock();

      try {
        if (connection_to_cleanup) {
          connection_to_cleanup->ReleaseAllIceTransmission();
        } else {
          ProcessIceWorkMsg(work);
        }
      } catch (const std::exception& error) {
        // Connection task failures are retired below. Also contain exceptions
        // from cleanup and application status callbacks at the thread boundary.
        LOG_ERROR("ICE worker task failed");
        LOG_DEBUG("ICE worker exception: {}", error.what());
      } catch (...) {
        LOG_ERROR("ICE worker task failed with an unknown exception");
      }
    }

    std::lock_guard<std::mutex> lck(ice_work_mutex_);
    decltype(ice_work_msg_queue_) empty_queue;
    std::swap(ice_work_msg_queue_, empty_queue);
  });
}

void PeerConnection::StopIceWorker() {
  {
    std::lock_guard<std::mutex> lck(ice_work_mutex_);
    ice_worker_running_ = false;
  }
  ice_work_cv_.notify_one();
  if (ice_worker_.joinable()) {
    ice_worker_.join();
  }
}

void PeerConnection::PushIceWorkMsg(const IceWorkMsg& msg) {
  std::unique_lock lock(peer_connection_map_mutex_);
  const auto it = peer_connection_map_.find(msg.remote_user_id);
  if (it == peer_connection_map_.end()) return;
  {
    if (msg.type == IceWorkMsg::Offer && !direct_ && !Sessions()->CommitOffer(msg.remote_user_id)) {
      const auto connection = it->second;
      lock.unlock();
      RetirePeerConnection(msg.remote_user_id, connection, MiniRtcConnectionClosed, false);
      return;
    }
    std::lock_guard work_lock(ice_work_mutex_);
    if (msg.type == IceWorkMsg::VideoUpdate && ice_work_msg_queue_.size() >= 64) return;
    ice_work_msg_queue_.push({msg, it->second});
  }
  ice_work_cv_.notify_one();
  if (!direct_ && (msg.type == IceWorkMsg::Offer || msg.type == IceWorkMsg::Answer)) {
    QueueConnectionStatus(MiniRtcConnectionConnecting, msg.remote_user_id);
    DrainConnectionCallbacks(lock);
  }
}

void PeerConnection::ProcessIceWorkMsg(const QueuedIceWork& work) {
  const auto& msg = work.msg;
  auto connection = work.connection.lock();
  if (!connection || !IsCurrentPeerConnection(msg.remote_user_id, connection)) return;
  try {
    connection->ProcessIceWorkMsg(msg);
    return;
  } catch (const std::exception& error) {
    LOG_ERROR("ICE connection task failed");
    LOG_DEBUG("ICE task {} for [{}]: {}", static_cast<int>(msg.type),
              msg.remote_user_id, error.what());
  } catch (...) {
    LOG_ERROR("ICE connection task failed with an unknown exception");
  }
  RetirePeerConnection(msg.remote_user_id, connection, MiniRtcConnectionFailed);
}
}  // namespace minirtc
