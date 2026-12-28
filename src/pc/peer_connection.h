/*
 * @Author: DI JUNKUN
 * @Date: 2024-11-26
 * Copyright (c) 2024 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PEER_CONNECTION_H_
#define _PEER_CONNECTION_H_

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "nlohmann/json.hpp"

#include "audio_decoder.h"
#include "audio_encoder.h"
#include "clock/system_clock.h"
#include "connection_interface.h"
#include "datachannel_connection.h"
#include "minirtc_connection.h"
#include "video_decoder_factory.h"
#include "video_encoder_factory.h"
#include "signaling_client.h"
#include "announcement_sync.h"

namespace minirtc {

struct PeerConnectionParams {
  bool use_cfg_file;
  std::string cfg_path;

  std::string signaling_proxy;
  std::shared_ptr<const NetworkProxy> network_proxy;
  std::string signal_server_ip;
  int signal_server_port;
  bool hardware_acceleration;
  bool native_video_output;
  MiniRtcVideoCodec video_codec;
  MiniRtcTurnMode turn_mode;
  bool enable_srtp;
  MiniRtcVideoContentType video_content_type;

  MiniRtcVideoQuality video_quality;
  uint32_t video_frame_rate;
  MiniRtcVideoDegradationPreference video_degradation_preference;

  MiniRtcOnReceiveBuffer on_receive_video_buffer;
  MiniRtcOnReceiveBuffer on_receive_audio_buffer;
  MiniRtcOnReceiveBuffer on_receive_data_buffer;

  MiniRtcOnReceiveVideoFrame on_receive_video_frame;

  MiniRtcOnSignalStatus on_signal_status;
  MiniRtcOnSignalMessage on_signal_message;
  MiniRtcOnConnectionStatus on_connection_status;
  MiniRtcOnNetStatusReport on_net_status_report;

  std::string user_id;
  void* user_data;
  MiniRtcOnSignalExchange on_signal_exchange;
  MiniRtcOnReceiveEncodedVideo on_receive_encoded_video;
  int direct_start_bitrate_bps;
  int relay_start_bitrate_bps;
  bool disable_receiver_padding_probing;
  MiniRtcDesktopEncodingMode desktop_encoding_mode;
  bool enable_renegotiation = false;
  MiniRtcOnRenegotiation on_renegotiation = nullptr;
};

class PeerConnection {
 public:
  PeerConnection();
  ~PeerConnection();
  void SetIceFailureCallback(MiniRtcOnIceFailure callback) { on_ice_failure_ = callback; }

 public:
  int Init(PeerConnectionParams params, std::function<int(const std::string&)> send = {},
           MiniRtcOnSessionSignal route = nullptr);
  int ReportSessionEvent(uint64_t id, MiniRtcSessionEvent event);
  int ReceiveSignaling(const std::string& message);
  int StartIncomingSession(const std::string& remote, const std::string& ice,
                           std::function<void(MiniRtcSessionEvent)> observe);
  int UpdateExternalSignalStatus(MiniRtcSignalStatus status);
  int InitDirect(PeerConnectionParams params,
                 const MiniRtcDirectOptions& options);
  int StartDirect(bool offerer);
  int ReceiveDirect(const char* message, size_t size);
  int CloseDirect();
  void ReportDirectError(MiniRtcDirectError error);
  int UpdateConnectionSettings(bool hardware_acceleration, MiniRtcVideoCodec codec,
                               MiniRtcTurnMode turn_mode,
                               std::optional<bool> desktop_realtime_rate_control = std::nullopt);

  int Join(const std::string& transmission_id, uint64_t attempt_id = 0, uint32_t timeout_ms = 0);
  MiniRtcJoinProgress PollJoin(uint64_t attempt_id);
  void CancelJoin(uint64_t attempt_id);

  int Leave(const std::string& transmission_id);
  int DisconnectPeer(const std::string& transmission_id,
                      const std::string& remote_user_id);

  int AddVideoStream(const char* stream_id);
  int AddAudioStream(const char* stream_id, MiniRtcAudioContentType content_type);
  void SetAudioReceiveChannels(const char* stream_id, int channels) {
    media_stream_ids_.audio_receive_channels[stream_id] = channels;
  }
  int AddDataStream(const char* stream_id, bool reliable);

  int ReleaseAllIceTransmission();

  int Destroy();


  int SendVideoFrame(const MiniRtcVideoFrame* video_frame, const char* stream_id);
  int RequestRemoteVideoKeyFrame(const std::string& remote_id, const char* stream_id);
  int RequestVideoKeyFrame(const char* stream_id);
  int RequestAllVideoKeyFrames();
  std::shared_ptr<VideoNegotiation> VideoUpdates(const std::string& remote_id);
  int UpdateVideoBitrateLimit(const std::string& remote_id, int max_bitrate_bps);
  void SetDataOnlyMode(MiniRtcDataOnlyMode mode) { media_stream_ids_.data_only = mode; }
  bool IsDataOnly(const std::string& remote_id);
  int SetVideoSendPaused(const std::string& remote_id, bool paused);
  int SetAudioSendPaused(const std::string& remote_id, bool paused);
  int UpdateVideoResolution(const std::string& remote_id, int width, int height);
  int UpdateVideoSettings(const std::string& remote_id, MiniRtcVideoQuality quality,
                          int frame_rate,
                          MiniRtcVideoDegradationPreference preference);
  int SendAudioFrame(const MiniRtcAudioFrame* audio_frame, const char* stream_id);
  int SendDataFrame(const char* data, size_t size, const char* stream_id);
  int SendReliableDataFrame(const char* data, size_t size,
                            const char* stream_id);

  int SendVideoFrameToPeer(const MiniRtcVideoFrame* video_frame,
                           const char* stream_id, const char* remote_peer_id,
                           size_t remote_peer_id_size);
  int SendAudioFrameToPeer(const MiniRtcAudioFrame* audio_frame,
                           const char* stream_id,
                           const char* remote_peer_id,
                           size_t remote_peer_id_size);
  int SendDataFrameToPeer(const char* data, size_t size, const char* stream_id,
                          const char* remote_peer_id,
                          size_t remote_peer_id_size);
  int SendReliableDataFrameToPeer(const char* data, size_t size,
                                  const char* stream_id,
                                  const char* remote_peer_id,
                                  size_t remote_peer_id_size);

  int64_t GetSystemTimeMicros();

  void SetDiagnosticDirectory(const char* directory) { diagnostic_directory_ = directory; }
  void SetIcePathCacheDirectory(const char* directory) {
    const auto path = std::filesystem::absolute(std::filesystem::u8path(directory)).u8string();
    ice_path_cache_directory_.assign(path.begin(), path.end());
  }
  void SetAnnouncementCacheDirectory(const char* path) {
    announcements_ = std::make_shared<AnnouncementSync>(std::filesystem::u8path(path));
  }
  int SendSignalMessage(const char* message, size_t size);

  int VerifySignal(bool after_resume = false);
  int ForceSignalReconnect();

 private:
  std::string diagnostic_directory_;
  std::string ice_path_cache_directory_;
  void LoggedIn(const nlohmann::json& message);
  int ExchangeSignal(MiniRtcSignalExchangeStage stage, const std::string& message);
  SessionSignaling* Sessions() const { return signaling_ ? signaling_->Sessions() : external_sessions_.get(); }

  int DispatchSignal(const std::string& signal, nlohmann::json message);
  void ProcessSignal(const nlohmann::json& message);
  SessionSignaling::Callbacks SessionCallbacks();
  void RemoteLeft(const std::string& remote);
  bool Negotiate(const SessionNegotiation& setup, std::function<void(MiniRtcSessionEvent)> observe,
                 const SessionSignaling::Binding& binding = {});
  bool BuildConnectionInfo(const nlohmann::json& ice, const std::string& transmission_id,
                           const std::string& remote_user_id, ConnectionInfo& info);
  bool IsTerminalConnectionStatus(MiniRtcConnectionStatus status) const;
  std::shared_ptr<ConnectionInterface> CreateManagedPeerConnection(
      const std::string& remote_user_id, const ConnectionInfo& info, std::function<void(MiniRtcSessionEvent)> observe);
  void RetirePeerConnection(
      const std::string& remote_user_id,
      const std::shared_ptr<ConnectionInterface>& connection,
      MiniRtcConnectionStatus status, bool notify = true,
      MiniRtcIceFailure failure = MiniRtcIceFailureUnknown);
  bool IsCurrentPeerConnection(
      const std::string& remote_user_id,
      const std::shared_ptr<ConnectionInterface>& connection);
  enum class ConnectionOrigin { Join, Offer, Direct };
  std::shared_ptr<ConnectionInterface> ReplaceOrCreatePeerConnection(
      const std::string& remote_user_id, ConnectionOrigin origin,
      const ConnectionInfo& info, std::function<void(MiniRtcSessionEvent)> observe = {},
      const SessionSignaling::Binding& binding = {});
  void QueueTransportCleanup(const std::string& id,
                             const std::shared_ptr<ConnectionInterface>& connection);
  void QueueConnectionStatus(MiniRtcConnectionStatus status, const std::string& id,
                             MiniRtcIceFailure failure = MiniRtcIceFailureUnknown);
  void DrainConnectionCallbacks(std::unique_lock<std::shared_mutex>& lock);
  void ClearPeerConnections(const char* reason);

 private:
  void StartIceWorker();
  void StopIceWorker();
  struct QueuedIceWork {
    IceWorkMsg msg;
    std::weak_ptr<ConnectionInterface> connection;
  };
  void ProcessIceWorkMsg(const QueuedIceWork& work);
  void PushIceWorkMsg(const IceWorkMsg& msg);

 private:
  std::string cfg_signal_server_ip_;
  std::string cfg_signal_server_port_;
  std::shared_ptr<const NetworkProxy> network_proxy_;
  std::string cfg_hardware_acceleration_;
  std::string cfg_native_video_output_;
  std::string cfg_av1_encoding_;
  std::string cfg_turn_mode_;
  std::string cfg_enable_turn_;
  std::string cfg_enable_srtp_;
  std::string cfg_video_content_type_;
  std::string cfg_video_quality_;
  std::string cfg_video_frame_rate_;
  std::string cfg_video_degradation_preference_;
  int signal_server_port_ = 0;
  bool hardware_acceleration_ = false;
  bool native_video_output_ = false;
  MiniRtcVideoCodec video_codec_ = MiniRtcVideoCodecH264;
  MiniRtcTurnMode turn_mode_ = MiniRtcTurnDisabled;
  bool enable_srtp_ = true;
  MiniRtcVideoContentType video_content_type_ = MiniRtcVideoContentTypeScreenContent;
  MiniRtcVideoQuality video_quality_ = MiniRtcVideoQualityHigh;
  int video_frame_rate_ = 60;
  MiniRtcVideoDegradationPreference video_degradation_preference_ =
      MiniRtcVideoDegradationPreferenceMaintainResolution;
  bool trickle_ice_ = true;
  bool reliable_ice_ = false;
  bool try_rejoin_with_turn_ = false;
  int reconnect_count_ = 0;
  MiniRtcTraversalMode mode_ = MiniRtcTraversalP2P;

  std::vector<int> video_payload_types_ = {rtp::PAYLOAD_TYPE::H264,
                                           rtp::PAYLOAD_TYPE::AV1};
  std::vector<int> audio_payload_types_ = {rtp::PAYLOAD_TYPE::OPUS};

 private:
  std::shared_ptr<SystemClock> clock_ = nullptr;
  std::shared_ptr<SignalingClient> signaling_;
  std::shared_ptr<SessionSignaling> external_sessions_;
  std::shared_ptr<SignalSender> signal_sender_;
  std::string user_id_ = "";
  std::shared_ptr<AnnouncementSync> announcements_;
  std::string remote_user_id_ = "";
  std::string local_transmission_id_ = "";
  std::vector<std::string> user_id_list_;
  std::string sdp_without_cands_ = "";

 private:
  std::function<void(std::string, const std::string&)> on_ice_status_change_ =
      nullptr;
  bool ice_ready_ = false;

  MiniRtcOnReceiveBuffer on_receive_video_buffer_ = nullptr;
  MiniRtcOnReceiveBuffer on_receive_audio_buffer_ = nullptr;
  MiniRtcOnReceiveBuffer on_receive_data_buffer_ = nullptr;

  MiniRtcOnReceiveVideoFrame on_receive_video_frame_ = nullptr;

  MiniRtcOnSignalStatus on_signal_status_ = nullptr;
  MiniRtcOnSignalMessage on_signal_message_ = nullptr;
  MiniRtcOnSignalExchange on_signal_exchange_ = nullptr;
  MiniRtcOnConnectionStatus on_connection_status_ = nullptr;
  MiniRtcOnNetStatusReport on_net_status_report_ = nullptr;
  void* user_data_ = nullptr;

  // Shared with the sender while media/ICE callbacks drain on teardown.
  std::shared_ptr<std::atomic<bool>> external_signal_ready_;
  bool registration_only_ = false;
  bool inited_ = false;
  bool direct_ = false;
  bool direct_offerer_ = false;
  bool direct_started_ = false;
  bool direct_remote_sdp_ = false;
  bool direct_remote_end_ = false;
  size_t direct_received_bytes_ = 0;
  size_t direct_received_messages_ = 0;
  std::string direct_remote_ufrag_;
  std::set<std::string> direct_candidates_;
  std::mutex direct_mutex_;
  std::atomic<bool> direct_closing_{false};
  std::atomic<bool> direct_error_reported_{false};
  std::atomic<bool> direct_terminal_reported_{false};
  void (*direct_error_)(MiniRtcDirectError, void*) = nullptr;
  void* direct_context_ = nullptr;

 private:
  bool b_force_i_frame_ = false;

 private:
  std::thread ice_worker_;
  std::atomic<bool> ice_worker_running_{true};
  std::queue<QueuedIceWork> ice_work_msg_queue_;
  std::queue<std::shared_ptr<ConnectionInterface>>
      terminal_connection_cleanup_queue_;
  std::condition_variable ice_work_cv_;
  std::condition_variable empty_notify_cv_;
  std::mutex ice_work_mutex_;
  std::mutex empty_notify_mutex_;

 private:
  MediaStreamIds media_stream_ids_;
  std::mutex connection_info_mutex_;
  ConnectionInfo connection_info_;
  ConnectionCallbacks connection_callbacks_;
  std::shared_ptr<ConnectionInterface> peer_connection_;

  std::unordered_map<std::string, std::shared_ptr<ConnectionInterface>>
      peer_connection_map_;
  std::shared_mutex peer_connection_map_mutex_;
  std::atomic<std::chrono::steady_clock::time_point> next_missing_video_warning_{};
  std::atomic<std::chrono::steady_clock::time_point> next_missing_audio_warning_{};
  bool enable_renegotiation_ = false;
  MiniRtcOnRenegotiation on_renegotiation_ = nullptr;
  MiniRtcOnIceFailure on_ice_failure_ = nullptr;
  // Keep status and negotiation events ordered, including a replacement with the same ID.
  std::deque<std::function<void()>> pending_callbacks_;
  bool dispatching_callbacks_ = false;
  bool destroying_ = false;
  const std::unordered_set<std::string> internal_signal_types_{
      "transmission_id",
      "answer",
      "new_candidate",
      "new_candidate_mid",
      "video_update"};
};
}  // namespace minirtc

#endif
