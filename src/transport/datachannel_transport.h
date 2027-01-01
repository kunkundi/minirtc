/*
 * @Author: DI JUNKUN
 * @Date: 2025-10-29
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DATACHANNEL_TRANSPORT_H_
#define _DATACHANNEL_TRANSPORT_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

#include "audio_decoder.h"
#include "audio_encoder.h"
#include "clock/system_clock.h"
#include "desktop_frame_budget.h"
#include "media_channel.h"
#include "media_codec.h"
#include "minirtc_types.h"
#include "rtc/rtc.hpp"
#include "rtc/websocket.hpp"
#include "task_queue.h"
#include "task_queue_lock_free.h"
#include "video_decoder_factory.h"
#include "video_encoder_factory.h"
#include "video_frame_cadence.h"
#include "web/web_media_handler.h"
#include "web_video_limits.h"
#include "video_negotiation.h"

namespace minirtc {

class ResolutionAdapter;

class Stream {
 public:
  Stream(std::shared_ptr<::rtc::Track> track, uint32_t ssrc);

  std::shared_ptr<::rtc::Track> track_;
  std::shared_ptr<MediaCodec> codec_;
  VideoCodecType video_codec_type_ = VideoCodecType::H264;
  WebVideoLimits video_limits_;
  std::atomic_bool video_encode_pending_{false};
  std::mutex audio_encode_mutex_;
  std::mutex video_admission_mutex_;
  VideoFrameCadence video_frame_cadence_;
  DesktopFrameBudget desktop_frame_budget_;
  int network_frame_rate_ = 0;  // Encode queue, before decoder pressure.
  std::atomic<int> adapted_frame_rate_{60};
  uint64_t audio_sample_count_ = 0;
  uint32_t ssrc_ = 0;
  // Accessed only on this connection's encode queue.
  int applied_bitrate_ = 0;
  int requested_frame_rate_ = 0;
  int adapted_width_ = 0;
  int adapted_height_ = 0;
  int source_width_ = 0;
  int source_height_ = 0;
  int64_t last_resize_ms_ = -1;
  int64_t source_started_ms_ = -1;
  int64_t downscale_since_ms_ = -1;
};

class DataChannelTransport
    : public std::enable_shared_from_this<DataChannelTransport> {
 public:
  enum class State { Waiting, WaitingForVideo, WaitingForAudio, Ready };

 public:
  DataChannelTransport(std::shared_ptr<SystemClock> clock,
                       std::shared_ptr<::rtc::PeerConnection> peer_connection,
                       std::string local_id, std::string remote_id,
                       bool offer_peer,
                       std::function<void(bool)> on_selected_route = {},
                       int max_network_bps = kDefaultMaxNetworkBitrateBps);
  ~DataChannelTransport();

  void Shutdown();

  void SetVideoConfig(
      MiniRtcVideoQuality video_quality, int video_frame_rate,
      MiniRtcVideoContentType video_content_type,
      MiniRtcVideoDegradationPreference video_degradation_preference,
      bool desktop_realtime_rate_control);
  int UpdateVideoSettings(MiniRtcVideoQuality quality, int frame_rate,
                          MiniRtcVideoDegradationPreference preference);
  void ReportSelectedRoute();
  void ProcessBrowserFeedback(const std::string& message);
  bool IsControlChannelOpen();

 public:
  int SendVideoFrame(const MiniRtcVideoFrame* video_frame,
                     const std::string& stream_id);

  void RequestVideoKeyFrame(const std::string& stream_id) {
    if (stream_id.empty()) {
      b_force_i_frame_ = true;
      return;
    }
    std::lock_guard<std::mutex> lock(force_i_frame_streams_mutex_);
    force_i_frame_streams_.insert(stream_id);
  }
  void RequestAllVideoKeyFrames();

  int SendAudioFrame(const MiniRtcAudioFrame* audio_frame,
                     const std::string& stream_id);

  int SendDataFrame(const char* data, size_t size,
                    const std::string& stream_id);

  void AddVideoStream(std::string stream_id, std::shared_ptr<Stream> stream);

  void AddAudioStream(std::string stream_id, std::shared_ptr<Stream> stream,
                      MiniRtcAudioContentType content_type);

  void AddDataStream(std::string stream_id,
                     std::shared_ptr<::rtc::DataChannel> stream);

  using TrackFactory = std::function<std::shared_ptr<Stream>(
      const std::string& mid, const std::string& stream_id)>;
  nlohmann::json EnableVideoUpdates(const std::shared_ptr<VideoUpdateCallbacks>& callbacks,
                                    bool hardware, TrackFactory make_track, VideoSignal signal);
  void StartVideoUpdates(bool receive);
  void ReceiveVideoUpdate(const std::string& ufrag, const nlohmann::json& message);
  void ConfigureVideoFromAnswer(const ::rtc::Description& answer,
                                bool hardware_acceleration);

 public:
  void setState(State state) { state_ = state; }

  State getState() { return state_; }

  const std::shared_ptr<::rtc::PeerConnection>& GetPeerConnection() const {
    return peer_connection_;
  }

 private:
  void ReportSelectedRoute(const ::rtc::Candidate& local,
                           const ::rtc::Candidate& remote);

 private:
  VideoManifest WebStreams();
  void PruneWebStreams(const std::set<std::string>* active = nullptr);
  nlohmann::json WebOffer(uint64_t tx, VideoManifest& target, const TrackFactory& make_track);
  bool ApplyWebAnswer(const std::string& sdp, VideoManifest& accepted, bool hardware);
  void FinishWebUpdate(bool commit);
  std::shared_ptr<VideoNegotiation> updates_;
  // Keep inactive media sections reusable without retaining codecs or QoS state.
  std::map<std::string, std::shared_ptr<::rtc::Track>> inactive_video_;
  std::map<std::string, ::rtc::Description::Media> web_removals_;
  std::unordered_map<std::string, std::shared_ptr<Stream>> video_streams_;
  std::unordered_map<std::string, std::shared_ptr<Stream>> audio_streams_;
  std::unordered_map<std::string, std::shared_ptr<::rtc::DataChannel>>
      data_streams_;

  std::shared_mutex video_streams_mutex_;
  std::shared_mutex audio_streams_mutex_;
  std::shared_mutex data_streams_mutex_;

  MediaCodecConfig media_config_;
  MiniRtcVideoQuality video_quality_ = MiniRtcVideoQualityHigh;
  std::atomic<int> video_frame_rate_limit_{30};
  std::mutex video_settings_mutex_;

 private:
  std::unique_ptr<ResolutionAdapter> resolution_adapter_;
  std::shared_ptr<WebMediaHandler> media_handler_;
  std::mutex feedback_mutex_;
  uint64_t feedback_sequence_ = 0;
  int64_t last_feedback_ms_ = -1;
  int64_t last_frame_refresh_ms_ = -1;
  int64_t last_receiver_log_ms_ = -1;
  std::atomic<bool> b_force_i_frame_;
  std::mutex force_i_frame_streams_mutex_;
  std::unordered_set<std::string> force_i_frame_streams_;
  bool hardware_acceleration_;

  uint32_t rtpStartTimestamp = 0;

  std::shared_mutex mutex_;
  State state_ = State::Waiting;
  std::string id_;
  std::shared_ptr<::rtc::PeerConnection> peer_connection_;

 private:
  std::string local_id_;
  std::string remote_id_;
  bool offer_peer_;
  std::function<void(bool)> on_selected_route_;

 private:
  std::shared_ptr<SystemClock> clock_;
  std::shared_ptr<TaskQueueLockFree> task_queue_encode_;
  std::shared_ptr<TaskQueueLockFree> task_queue_decode_;
  std::atomic<bool> shutdown_{false};
};
}  // namespace minirtc
#endif
