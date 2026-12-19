#define MINIRTC_TURN_INLINE
#include "minirtc_inner.h"
#include "../common/verification_clock.h"
#include "video_frame_rate.h"

#include <asio/error.hpp>
#include <cstring>
#include <future>
#include <memory>
#include <new>
#include <nlohmann/json.hpp>
#include <optional>
#include <system_error>

#include "ice_agent.h"
#include "log.h"
#include "minirtc.h"
#include "native_video_frame.h"
#include "network_proxy.h"
#include "ws_client.h"

using nlohmann::json;

namespace {

// Creation can fail before a peer exists. Keep the synchronous diagnostic local
// to its caller, independent of callbacks and other peers starting concurrently.
thread_local MiniRtcStartupError startup_error{};

void RecordStartupException(MiniRtcStartupErrorKind fallback) noexcept {
  try {
    throw;
  } catch (const std::bad_alloc&) {
    startup_error = {MiniRtcStartupResourceExhausted, 0};
  } catch (const std::system_error& error) {
    // Asio wraps native error numbers in its own category, which does not
    // consistently map them to std::errc on all supported platforms.
    auto code = error.code();
    if (code.category() == asio::error::get_system_category())
      code.assign(code.value(), std::system_category());
    const bool exhausted = code == std::errc::resource_unavailable_try_again ||
                           code == std::errc::not_enough_memory ||
                           code == std::errc::no_buffer_space ||
                           code == std::errc::too_many_files_open ||
                           code == std::errc::too_many_files_open_in_system;
    startup_error = {exhausted ? MiniRtcStartupResourceExhausted : fallback, code.value()};
  } catch (...) {
    startup_error = {fallback, 0};
  }
}

// Registration may need to start the logger's worker even before MiniRtcInit.
template <typename Operation>
int RunStartupStep(MiniRtcStartupErrorKind failure, Operation operation) noexcept {
  try {
    const int result = operation();
    startup_error = {result == 0 ? MiniRtcStartupOk : failure, 0};
    return result;
  } catch (...) {
    RecordStartupException(failure);
    return -1;
  }
}

bool IsValidDesktopEncodingMode(MiniRtcDesktopEncodingMode mode) {
  return mode == MiniRtcDesktopEncodingModeLowLoad ||
         mode == MiniRtcDesktopEncodingModeEncoderDefault;
}

bool IsValidAudioFrameInput(const MiniRtcAudioFrame* audio_frame) {
  return audio_frame && audio_frame->data && audio_frame->size > 0;
}

}  // namespace

MiniRtcStartupError MiniRtcGetLastStartupError(void) { return startup_error; }

MiniRtcPeerPtr* MiniRtcCreatePeer(const MiniRtcParams* params) {
  return MiniRtcCreatePeerWithLogDirectory(params, nullptr);
}

MiniRtcPeerPtr* MiniRtcCreatePeerWithLogDirectory(const MiniRtcParams* params,
                                                 const char* log_directory) {
  return MiniRtcCreatePeerWithVideoCodec(params, log_directory,
      params && params->av1_encoding ? MiniRtcVideoCodecAV1 : MiniRtcVideoCodecH264);
}

MiniRtcPeerPtr* MiniRtcCreatePeerWithVideoCodec(const MiniRtcParams* params,
    const char* log_directory, MiniRtcVideoCodec codec) try {
  startup_error = {MiniRtcStartupPeerCreationFailed, 0};
  if (!params || codec > MiniRtcVideoCodecH264Only) return nullptr;
  const auto terminated = [](const auto& text) { return std::memchr(text, 0, sizeof(text)) != nullptr; };
  if ((!log_directory && !terminated(params->log_path)) ||
      !(params->use_cfg_file ? terminated(params->cfg_path) : terminated(params->signal_server_ip)))
    return nullptr;

  if (!params->use_cfg_file && !IsValidDesktopEncodingMode(params->desktop_encoding_mode))
    return nullptr;

  const char* directory = log_directory ? log_directory : params->log_path;
  InitLogger(*directory ? directory : "logs");

  auto peer_ptr = std::make_unique<MiniRtcPeerPtr>();
  peer_ptr->pc_params.use_cfg_file = params->use_cfg_file;
  if (params->use_cfg_file) {
    peer_ptr->pc_params.cfg_path = params->cfg_path;
  } else {
    peer_ptr->pc_params.signal_server_ip = params->signal_server_ip;
    peer_ptr->pc_params.signal_server_port = params->signal_server_port;
    peer_ptr->pc_params.hardware_acceleration = params->hardware_acceleration;
    peer_ptr->pc_params.native_video_output = params->native_video_output;
    peer_ptr->pc_params.video_codec = codec;
    peer_ptr->pc_params.turn_mode = params->turn_mode;
    peer_ptr->pc_params.enable_srtp = params->enable_srtp;
    peer_ptr->pc_params.video_content_type = params->video_content_type;
    peer_ptr->pc_params.desktop_encoding_mode = params->desktop_encoding_mode;
    peer_ptr->pc_params.video_quality = params->video_quality;
    peer_ptr->pc_params.video_frame_rate = params->video_frame_rate;
    peer_ptr->pc_params.video_degradation_preference =
        params->video_degradation_preference;
    peer_ptr->pc_params.direct_start_bitrate_bps = params->direct_start_bitrate_bps;
    peer_ptr->pc_params.relay_start_bitrate_bps = params->relay_start_bitrate_bps;
    peer_ptr->pc_params.disable_receiver_padding_probing =
        params->disable_receiver_padding_probing;
  }
  peer_ptr->pc_params.on_receive_video_buffer = params->on_receive_video_buffer;
  peer_ptr->pc_params.on_receive_audio_buffer = params->on_receive_audio_buffer;
  peer_ptr->pc_params.on_receive_data_buffer = params->on_receive_data_buffer;

  peer_ptr->pc_params.on_receive_video_frame = params->on_receive_video_frame;
  peer_ptr->pc_params.on_receive_encoded_video =
      params->on_receive_encoded_video;

  peer_ptr->pc_params.on_signal_status = params->on_signal_status;
  peer_ptr->pc_params.on_signal_message = params->on_signal_message;
  peer_ptr->pc_params.on_signal_exchange = params->on_signal_exchange;
  peer_ptr->pc_params.on_connection_status = params->on_connection_status;
  peer_ptr->pc_params.on_net_status_report = params->on_net_status_report;

  if (params->user_id) peer_ptr->pc_params.user_id = params->user_id;
  peer_ptr->pc_params.user_data = params->user_data;

#ifdef USE_LIBDATACHANNEL_CONNECTION
  peer_ptr->peer_connection = new DataChannelConnection();
#else
  peer_ptr->peer_connection = new PeerConnection();
#endif
  startup_error = {};
  return peer_ptr.release();
} catch (...) {
  RecordStartupException(MiniRtcStartupPeerCreationFailed);
  return nullptr;
}

MiniRtcPeerPtr* MiniRtcCreatePeerWithSignalingProxy(const MiniRtcParams* params,
    const char* log_directory, MiniRtcVideoCodec codec, const char* proxy) {
  char normalized[MiniRtcSignalingProxyCapacity];
  if (!proxy || MiniRtcNormalizeSignalingProxy(proxy, std::strlen(proxy),
                                               normalized, sizeof(normalized)) != 0) {
    startup_error = {MiniRtcStartupInvalidProxy, 0};
    return nullptr;
  }
  auto* peer = MiniRtcCreatePeerWithVideoCodec(params, log_directory, codec);
  try {
    if (peer) peer->pc_params.signaling_proxy = normalized;
    return peer;
  } catch (...) {
    RecordStartupException(MiniRtcStartupPeerCreationFailed);
    MiniRtcDestroyPeer(&peer);
    return nullptr;
  }
}

int MiniRtcCheckNetworkProxy(const MiniRtcNetworkProxy* config, const char* host, int port) {
  if (!config || config->struct_size < sizeof(*config) || config->version != MiniRtcNetworkProxyVersion || !host || port < 1 || port > 65535)
    return MiniRtcProxyInvalid;
  try {
    auto proxy = minirtc::MakeNetworkProxy(config->url, config->username, config->password);
    auto target = minirtc::ParseSignalServerAddress(host);
    if (!target || !proxy) return MiniRtcProxyInvalid;
    std::promise<int> result;
    auto ready = result.get_future();
    auto client = std::make_shared<minirtc::WsClient>(nullptr, nullptr, "", nullptr, proxy);
    client->SetProbeCallback([&](int status) { result.set_value(status); });
    int status = MiniRtcProxyConnectionFailed;
    if (client->Connect(target->Url(port)) == 0)
      status = ready.wait_for(std::chrono::seconds(15)) == std::future_status::ready
          ? ready.get() : MiniRtcProxyTimeout;
    client->Shutdown();
    return status;
  } catch (...) { return MiniRtcProxyConnectionFailed; }
}

MiniRtcPeerPtr* MiniRtcCreatePeerWithNetworkProxy(const MiniRtcParams* params,
    const char* log_directory, MiniRtcVideoCodec codec, const MiniRtcNetworkProxy* config) {
  if (!params) {
    startup_error = {MiniRtcStartupPeerCreationFailed, 0};
    return nullptr;
  }
  startup_error = {MiniRtcStartupInvalidProxy, 0};
  if (!config || config->struct_size < sizeof(*config) ||
      config->version != MiniRtcNetworkProxyVersion || !config->url)
    return nullptr;
  try {
    auto snapshot = minirtc::MakeNetworkProxy(config->url, config->username, config->password);
    if (!snapshot) return nullptr;
    nice_turn_tls_set_context_factory(&minirtc::WsClient::CreateTurnTlsContext);
    auto* peer = MiniRtcCreatePeerWithVideoCodec(params, log_directory, codec);
    if (peer) peer->pc_params.network_proxy = std::move(snapshot);
    return peer;
  } catch (...) {
    RecordStartupException(MiniRtcStartupPeerCreationFailed);
    return nullptr;
  }
}

void MiniRtcDestroyPeer(MiniRtcPeerPtr** peer_ptr) {
  if (!peer_ptr || !*peer_ptr) return;
  (*peer_ptr)->peer_connection->Destroy();
  delete (*peer_ptr)->peer_connection;
  (*peer_ptr)->peer_connection = nullptr;
  delete *peer_ptr;
  *peer_ptr = nullptr;
}

int MiniRtcInit(MiniRtcPeerPtr* peer_ptr) {
  if (!peer_ptr || !peer_ptr->peer_connection) {
    startup_error = {MiniRtcStartupPeerCreationFailed, 0};
    return -1;
  }

  return RunStartupStep(MiniRtcStartupSignalingFailed, [&] {
    return peer_ptr->peer_connection->Init(peer_ptr->pc_params);
  });
}

int MiniRtcInitDirectPeer(MiniRtcPeerPtr* peer,
                          const MiniRtcDirectOptions* options) {
  if (!peer || !peer->peer_connection || !options) return -1;
  try {
    return peer->peer_connection->InitDirect(peer->pc_params, *options);
  } catch (...) {
    return -1;
  }
}

int MiniRtcStartDirectSession(MiniRtcPeerPtr* peer, bool offerer) {
  if (!peer || !peer->peer_connection) return -1;
  try {
    return peer->peer_connection->StartDirect(offerer);
  } catch (...) {
    return -1;
  }
}

int MiniRtcReceiveDirectSignal(MiniRtcPeerPtr* peer, const char* message,
                               size_t size) {
  if (!peer || !peer->peer_connection) return -1;
  try {
    return peer->peer_connection->ReceiveDirect(message, size);
  } catch (...) {
    peer->peer_connection->ReportDirectError(MiniRtcDirectInvalidSignal);
    return -1;
  }
}

int MiniRtcCloseDirectSession(MiniRtcPeerPtr* peer) {
  return peer && peer->peer_connection ? peer->peer_connection->CloseDirect()
                                       : -1;
}

int MiniRtcJoinConnection(MiniRtcPeerPtr* peer_ptr,
                          const char* transmission_id) {
  if (!peer_ptr || !peer_ptr->peer_connection || !transmission_id || !*transmission_id) return -1;
  return peer_ptr->peer_connection->Join(transmission_id);
}

int MiniRtcStartTrackedJoin(MiniRtcPeerPtr* peer, const char* target,
                            uint64_t attempt_id, uint32_t timeout_ms) {
  if (!peer || !peer->peer_connection || !target || !*target || !attempt_id || !timeout_ms)
    return -1;
  return peer->peer_connection->Join(target, attempt_id, timeout_ms);
}

MiniRtcJoinProgress MiniRtcPollTrackedJoin(MiniRtcPeerPtr* peer, uint64_t attempt_id) {
  return peer && peer->peer_connection ? peer->peer_connection->PollJoin(attempt_id)
                                       : MiniRtcJoinProgressUnknown;
}

void MiniRtcCancelTrackedJoin(MiniRtcPeerPtr* peer, uint64_t attempt_id) {
  if (peer && peer->peer_connection) peer->peer_connection->CancelJoin(attempt_id);
}

int MiniRtcUpdateConnectionSettings(MiniRtcPeerPtr* peer_ptr,
                                    bool hardware_acceleration,
                                    bool av1_encoding,
                                    MiniRtcTurnMode turn_mode) {
  return MiniRtcUpdateConnectionSettingsWithCodec(peer_ptr, hardware_acceleration,
      av1_encoding ? MiniRtcVideoCodecAV1 : MiniRtcVideoCodecH264, turn_mode);
}

int MiniRtcUpdateConnectionSettingsWithCodec(MiniRtcPeerPtr* peer_ptr,
    bool hardware_acceleration, MiniRtcVideoCodec codec, MiniRtcTurnMode turn_mode) {
  if (!peer_ptr || !peer_ptr->peer_connection) {
    return -1;
  }
  return peer_ptr->peer_connection->UpdateConnectionSettings(
      hardware_acceleration, codec, turn_mode);
}

int MiniRtcUpdateConnectionParams(MiniRtcPeerPtr* peer, const MiniRtcConnectionParams* params) {
  if (!peer || !peer->peer_connection || !params ||
      !IsValidDesktopEncodingMode(params->desktop_encoding_mode)) return -1;
  return peer->peer_connection->UpdateConnectionSettings(
      params->hardware_acceleration, params->video_codec, params->turn_mode,
      params->desktop_encoding_mode == MiniRtcDesktopEncodingModeLowLoad);
}

int MiniRtcLeaveConnection(MiniRtcPeerPtr* peer_ptr,
                           const char* transmission_id) {
  if (!peer_ptr || !peer_ptr->peer_connection || !transmission_id || !*transmission_id) return -1;
  return peer_ptr->peer_connection->Leave(transmission_id);
}

int MiniRtcDisconnectPeerConnection(MiniRtcPeerPtr* peer_ptr,
                                    const char* transmission_id,
                                    const char* remote_user_id) {
  if (!peer_ptr || !peer_ptr->peer_connection || !transmission_id ||
      !*transmission_id || !remote_user_id || !*remote_user_id) {
    return -1;
  }
  return peer_ptr->peer_connection->DisconnectPeer(transmission_id,
                                                   remote_user_id);
}

int MiniRtcAddVideoStream(MiniRtcPeerPtr* peer_ptr, const char* stream_id) {
  return RunStartupStep(MiniRtcStartupPeerCreationFailed, [&] {
    if (!peer_ptr || !peer_ptr->peer_connection || !stream_id || !*stream_id) return -1;
    return peer_ptr->peer_connection->AddVideoStream(stream_id);
  });
}

int MiniRtcAddAudioStream(MiniRtcPeerPtr* peer_ptr, const char* stream_id) {
  return MiniRtcAddAudioStreamWithContentType(peer_ptr, stream_id,
                                              MiniRtcAudioContentTypeSpeech);
}

int MiniRtcAddAudioStreamWithContentType(MiniRtcPeerPtr* peer_ptr,
                                         const char* stream_id,
                                         MiniRtcAudioContentType content_type) {
  return RunStartupStep(MiniRtcStartupPeerCreationFailed, [&] {
    if (!peer_ptr || !peer_ptr->peer_connection || !stream_id || !*stream_id ||
        (content_type != MiniRtcAudioContentTypeSpeech &&
         content_type != MiniRtcAudioContentTypeSystemAudio))
      return -1;
    return peer_ptr->peer_connection->AddAudioStream(stream_id, content_type);
  });
}

int MiniRtcAddDataStream(MiniRtcPeerPtr* peer_ptr, const char* stream_id,
                         bool reliable) {
  return RunStartupStep(MiniRtcStartupPeerCreationFailed, [&] {
    if (!peer_ptr || !peer_ptr->peer_connection || !stream_id || !*stream_id) return -1;
    return peer_ptr->peer_connection->AddDataStream(stream_id, reliable);
  });
}

int MiniRtcSendVideoFrame(MiniRtcPeerPtr* peer_ptr,
                          const MiniRtcVideoFrame* video_frame,
                          const char* stream_id) {
  if (!peer_ptr || !peer_ptr->peer_connection || !stream_id || !*stream_id) return -1;

  if (!minirtc::IsValidVideoFrameInput(video_frame)) {
    LOG_ERROR("Invalid video frame");
    return -1;
  }

  return peer_ptr->peer_connection->SendVideoFrame(video_frame, stream_id);
}

int MiniRtcRequestVideoKeyFrame(MiniRtcPeerPtr* peer_ptr,
                                const char* stream_id) {
  if (!peer_ptr || !peer_ptr->peer_connection) return -1;
  if (!stream_id || !*stream_id) return peer_ptr->peer_connection->RequestAllVideoKeyFrames();
  return peer_ptr->peer_connection->RequestVideoKeyFrame(stream_id);
}

int MiniRtcRequestRemoteVideoKeyFrame(MiniRtcPeerPtr* peer_ptr,
                                      const char* remote_id, size_t remote_id_size,
                                      const char* stream_id) {
  if (!peer_ptr || !peer_ptr->peer_connection || !remote_id || !remote_id_size ||
      !stream_id || !*stream_id) return -1;
  return peer_ptr->peer_connection->RequestRemoteVideoKeyFrame(
      std::string(remote_id, remote_id_size), stream_id);
}

int MiniRtcUpdateVideoSettings(MiniRtcPeerPtr* peer_ptr, const char* remote_id,
                               size_t remote_id_size,
                               MiniRtcVideoQuality quality, int frame_rate,
                               MiniRtcVideoDegradationPreference preference) {
  if (!peer_ptr || !peer_ptr->peer_connection || !remote_id ||
      !remote_id_size || quality < MiniRtcVideoQualityLow ||
      quality > MiniRtcVideoQualityHigh ||
      !minirtc::IsLiveVideoFrameRate(frame_rate) ||
      preference > MiniRtcVideoDegradationPreferenceBalanced)
    return -1;
  return peer_ptr->peer_connection->UpdateVideoSettings(
      std::string(remote_id, remote_id_size), quality, frame_rate, preference);
}

int MiniRtcUpdateVideoBitrateLimit(MiniRtcPeerPtr* peer_ptr,
                                   const char* remote_id, size_t remote_id_size,
                                   int max_bitrate_bps) {
  if (!peer_ptr || !peer_ptr->peer_connection || !remote_id ||
      !remote_id_size || max_bitrate_bps < 0 || max_bitrate_bps > 100'000'000)
    return -1;
  return peer_ptr->peer_connection->UpdateVideoBitrateLimit(
      std::string(remote_id, remote_id_size), max_bitrate_bps);
}

int MiniRtcGetVideoSourceFrameRateLimit(MiniRtcPeerPtr* peer_ptr,
                                       const char* remote_id, size_t remote_id_size) {
  if (!peer_ptr || !peer_ptr->peer_connection || !remote_id || !remote_id_size)
    return 0;
  return peer_ptr->peer_connection->VideoSourceFrameRateLimit(
      std::string(remote_id, remote_id_size));
}

int MiniRtcSetVideoPlayoutSmoothing(MiniRtcPeerPtr* peer, const char* remote_id,
                                    size_t remote_id_size, bool enabled) {
  if (!peer || !peer->peer_connection || !remote_id || !remote_id_size) return -1;
  return peer->peer_connection->SetVideoPlayoutSmoothing(
      std::string(remote_id, remote_id_size), enabled);
}

int MiniRtcSetExperimentalSvc(MiniRtcPeerPtr* peer, bool enabled) {
  if (!peer || !peer->peer_connection) return -1;
  peer->peer_connection->SetExperimentalSvc(enabled);
  return 0;
}

int MiniRtcSetVideoLayerLimit(MiniRtcPeerPtr* peer_ptr, const char* remote_id,
                             size_t remote_id_size, const char* stream_id,
                             int max_spatial_id, int max_temporal_id) {
  if (!peer_ptr || !peer_ptr->peer_connection || !remote_id || !remote_id_size ||
      !stream_id || !*stream_id || max_spatial_id < 0 || max_spatial_id > 1 ||
      max_temporal_id < 0 || max_temporal_id > 1) return -1;
  return peer_ptr->peer_connection->SetVideoLayerLimit(
      std::string(remote_id, remote_id_size), stream_id, max_spatial_id,
      max_temporal_id);
}

int MiniRtcSetVideoSendPaused(MiniRtcPeerPtr* peer_ptr, const char* remote_id,
                              size_t remote_id_size, bool paused) {
  if (!peer_ptr || !peer_ptr->peer_connection || !remote_id || !remote_id_size)
    return -1;
  return peer_ptr->peer_connection->SetVideoSendPaused(
      std::string(remote_id, remote_id_size), paused);
}

int MiniRtcSetAudioSendPaused(MiniRtcPeerPtr* peer_ptr, const char* remote_id,
                              size_t remote_id_size, bool paused) {
  if (!peer_ptr || !peer_ptr->peer_connection || !remote_id || !remote_id_size)
    return -1;
  return peer_ptr->peer_connection->SetAudioSendPaused(
      std::string(remote_id, remote_id_size), paused);
}

int MiniRtcUpdateVideoResolution(MiniRtcPeerPtr* peer_ptr,
                                 const char* remote_id, size_t remote_id_size,
                                 int width, int height) {
  if (!peer_ptr || !peer_ptr->peer_connection || !remote_id ||
      !remote_id_size ||
      !((width == 0 && height == 0) ||
        (width >= 2 && height >= 2 && width <= 16384 && height <= 16384)))
    return -1;
  return peer_ptr->peer_connection->UpdateVideoResolution(
      std::string(remote_id, remote_id_size), width, height);
}

static int UpdateVideoMinimums(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size,
    int min_short_edge, std::optional<MiniRtcVideoQualityFloor> min_quality) {
  if (!peer_ptr || !peer_ptr->peer_connection || !remote_id || !remote_id_size ||
      (min_short_edge != 0 && (min_short_edge < 2 || min_short_edge > 16384)))
    return -1;
  return peer_ptr->peer_connection->UpdateVideoMinimums(
      std::string(remote_id, remote_id_size), (min_short_edge + 1) & ~1, min_quality);
}

int MiniRtcUpdateVideoMinimums(
    MiniRtcPeerPtr* peer_ptr, const char* remote_id, size_t remote_id_size,
    int min_short_edge, MiniRtcVideoQualityFloor min_quality) {
  if (static_cast<unsigned>(min_quality) > MiniRtcVideoQualityFloorHigh) return -1;
  return UpdateVideoMinimums(peer_ptr, remote_id, remote_id_size, min_short_edge, min_quality);
}

int MiniRtcUpdateVideoMinShortEdge(MiniRtcPeerPtr* peer_ptr,
                                    const char* remote_id, size_t remote_id_size,
                                    int min_short_edge) {
  return UpdateVideoMinimums(peer_ptr, remote_id, remote_id_size, min_short_edge, std::nullopt);
}

int MiniRtcRequestAllVideoKeyFrames(MiniRtcPeerPtr* peer_ptr) {
  if (!peer_ptr || !peer_ptr->peer_connection) {
    LOG_ERROR("Peer connection not created");
    return -1;
  }

  return peer_ptr->peer_connection->RequestAllVideoKeyFrames();
}

int MiniRtcSendAudioFrame(MiniRtcPeerPtr* peer_ptr,
                          const MiniRtcAudioFrame* audio_frame,
                          const char* stream_id) {
  if (!peer_ptr || !peer_ptr->peer_connection || !stream_id || !*stream_id) return -1;

  if (!IsValidAudioFrameInput(audio_frame)) {
    LOG_ERROR("Invalid audio frame");
    return -1;
  }

  return peer_ptr->peer_connection->SendAudioFrame(audio_frame, stream_id);
}

int MiniRtcSendDataFrame(MiniRtcPeerPtr* peer_ptr, const char* data,
                         size_t size, const char* stream_id) {
  if (!peer_ptr || !peer_ptr->peer_connection || !data || !size || !stream_id || !*stream_id) return -1;
  return peer_ptr->peer_connection->SendDataFrame(
      data, size, stream_id);
}

int MiniRtcSendReliableDataFrame(MiniRtcPeerPtr* peer_ptr, const char* data,
                                 size_t size, const char* stream_id) {
  if (!peer_ptr || !peer_ptr->peer_connection || !data || !size || !stream_id || !*stream_id) return -1;
  return peer_ptr->peer_connection->SendReliableDataFrame(
      data, size, stream_id);
}

int MiniRtcSendVideoFrameToPeer(MiniRtcPeerPtr* peer_ptr,
                                const MiniRtcVideoFrame* video_frame,
                                const char* stream_id,
                                const char* remote_peer_id,
                                size_t remote_peer_id_size) {
  if (!peer_ptr || !peer_ptr->peer_connection || !stream_id || !*stream_id ||
      !remote_peer_id || !remote_peer_id_size) return -1;

  if (!minirtc::IsValidVideoFrameInput(video_frame)) {
    LOG_ERROR("Invalid video frame");
    return -1;
  }

  return peer_ptr->peer_connection->SendVideoFrameToPeer(
      video_frame, stream_id, remote_peer_id, remote_peer_id_size);
}

int MiniRtcSendAudioFrameToPeer(MiniRtcPeerPtr* peer_ptr,
                                const MiniRtcAudioFrame* audio_frame,
                                const char* stream_id,
                                const char* remote_peer_id,
                                size_t remote_peer_id_size) {
  if (!peer_ptr || !peer_ptr->peer_connection || !stream_id || !*stream_id ||
      !remote_peer_id || !remote_peer_id_size) return -1;

  if (!IsValidAudioFrameInput(audio_frame)) {
    LOG_ERROR("Invalid audio frame");
    return -1;
  }

  return peer_ptr->peer_connection->SendAudioFrameToPeer(
      audio_frame, stream_id, remote_peer_id, remote_peer_id_size);
}

int MiniRtcSendDataFrameToPeer(MiniRtcPeerPtr* peer_ptr, const char* data,
                               size_t size, const char* stream_id,
                               const char* remote_peer_id,
                               size_t remote_peer_id_size) {
  if (!peer_ptr || !peer_ptr->peer_connection || !data || !size || !stream_id || !*stream_id ||
      !remote_peer_id || !remote_peer_id_size) return -1;
  return peer_ptr->peer_connection->SendDataFrameToPeer(
      data, size, stream_id, remote_peer_id, remote_peer_id_size);
}

int MiniRtcSendReliableDataFrameToPeer(MiniRtcPeerPtr* peer_ptr,
                                       const char* data, size_t size,
                                       const char* stream_id,
                                       const char* remote_peer_id,
                                       size_t remote_peer_id_size) {
  if (!peer_ptr || !peer_ptr->peer_connection || !data || !size || !stream_id || !*stream_id ||
      !remote_peer_id || !remote_peer_id_size) return -1;
  return peer_ptr->peer_connection->SendReliableDataFrameToPeer(
      data, size, stream_id, remote_peer_id, remote_peer_id_size);
}

int64_t MiniRtcGetSystemTimeMicros(MiniRtcPeerPtr* peer_ptr) {
  if (!peer_ptr || !peer_ptr->peer_connection) {
    LOG_ERROR("Peer connection not created");
    return -1;
  }
  return peer_ptr->peer_connection->GetSystemTimeMicros();
}

int MiniRtcSendSignalMessage(MiniRtcPeerPtr* peer_ptr, const char* message,
                             size_t size) {
  if (!peer_ptr || !peer_ptr->peer_connection) {
    LOG_ERROR("Peer connection not created");
    return -1;
  }
  return peer_ptr->peer_connection->SendSignalMessage(message, size);
}

void MiniRtcSetVerificationClock(MiniRtcVerificationClock clock) {
  minirtc::verification_clock.store(clock);
}

int MiniRtcSetIcePathCacheDirectory(MiniRtcPeerPtr* peer, const char* directory) {
  if (!peer || !peer->peer_connection || !directory || !*directory) return -1;
  try {
    peer->peer_connection->SetIcePathCacheDirectory(directory);
    return 0;
  } catch (...) { return -1; }
}

int MiniRtcSetDiagnosticDirectory(MiniRtcPeerPtr* peer, const char* directory) {
  if (!peer || !peer->peer_connection || !directory || !*directory) return -1;
  try {
    peer->peer_connection->SetDiagnosticDirectory(directory);
    return 0;
  } catch (...) { return -1; }
}

int MiniRtcSetAnnouncementCacheDirectory(MiniRtcPeerPtr* peer, const char* directory) {
  if (!peer || !peer->peer_connection || !directory || !*directory) return -1;
  try {
    peer->peer_connection->SetAnnouncementCacheDirectory(directory);
    return 0;
  } catch (...) { return -1; }
}

int MiniRtcVerifySignal(MiniRtcPeerPtr* peer) {
  if (!peer || !peer->peer_connection) return -1;
  return peer->peer_connection->VerifySignal();
}

int MiniRtcResumeSignal(MiniRtcPeerPtr* peer) {
  if (!peer || !peer->peer_connection) return -1;
  return peer->peer_connection->VerifySignal(true);
}

int MiniRtcReconnectSignal(MiniRtcPeerPtr* peer_ptr) {
  if (!peer_ptr || !peer_ptr->peer_connection) {
    LOG_ERROR("Peer connection not created");
    return -1;
  }
  return peer_ptr->peer_connection->ForceSignalReconnect();
}
