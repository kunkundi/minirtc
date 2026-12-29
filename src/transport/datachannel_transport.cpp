#include "datachannel_transport.h"
#include "video_frame_rate.h"

#include <algorithm>
#include <cctype>
#include <future>
#include <sstream>
#include <vector>

#include "log.h"
#include "native_video_frame.h"
#include "nlohmann/json.hpp"
#include "resolution_adapter.h"
#include "video_frame_wrapper.h"

namespace minirtc {

Stream::Stream(std::shared_ptr<::rtc::Track> track, uint32_t ssrc)
    : track_(std::move(track)), ssrc_(ssrc) {}

DataChannelTransport::DataChannelTransport(
    std::shared_ptr<SystemClock> clock,
    std::shared_ptr<::rtc::PeerConnection> peer_connection,
    std::string local_id, std::string remote_id, bool offer_peer,
    std::function<void(bool)> on_selected_route, int max_network_bps)
    : clock_(clock),
      peer_connection_(peer_connection),
      local_id_(local_id),
      remote_id_(remote_id),
      offer_peer_(offer_peer),
      on_selected_route_(std::move(on_selected_route)),
      b_force_i_frame_(true),
      hardware_acceleration_(false) {
  task_queue_encode_ = std::make_shared<TaskQueueLockFree>("encode");
  task_queue_decode_ = std::make_shared<TaskQueueLockFree>("decode");
  media_handler_ = std::make_shared<WebMediaHandler>(max_network_bps);
}

DataChannelTransport::~DataChannelTransport() {
  Shutdown();

  {
    std::unique_lock lock_video(video_streams_mutex_);
    video_streams_.clear();
  }

  {
    std::unique_lock lock_audio(audio_streams_mutex_);
    audio_streams_.clear();
  }

  {
    std::unique_lock lock_data(data_streams_mutex_);
    data_streams_.clear();
  }
}

void DataChannelTransport::SetVideoConfig(
    MiniRtcVideoQuality video_quality, int video_frame_rate,
    MiniRtcVideoContentType video_content_type,
    MiniRtcVideoDegradationPreference video_degradation_preference,
    bool desktop_realtime_rate_control) {
  video_quality_ = video_quality;
  // Use a conservative fallback until the controller negotiates live settings.
  media_config_.max_frame_rate =
      video_frame_rate > 0 ? std::min(video_frame_rate, 30) : 30;
  video_frame_rate_limit_ = media_config_.max_frame_rate;
  media_config_.video_content_type = video_content_type;
  media_config_.desktop_realtime_rate_control = desktop_realtime_rate_control;
  media_config_.video_degradation_preference = video_degradation_preference;
  media_config_.max_bitrate = video_content_type == MiniRtcVideoContentTypeScreenContent
      ? kMaxScreenEncoderBitrateBps : kDefaultMaxEncoderBitrateBps;
  media_config_.init_bitrate = media_config_.average_bitrate =
      media_handler_->Budget().video_bps;
  media_config_.min_bitrate = 16000;
  media_config_.audio_fec_enabled = true;
  // Quality priority lets large desktop updates drain while capture is paused.
  media_handler_->SetFrameDeadline(
      video_degradation_preference ==
              MiniRtcVideoDegradationPreferenceMaintainResolution
          ? 1000
          : 250);
  resolution_adapter_ = std::make_unique<ResolutionAdapter>(
      video_quality, media_config_.max_frame_rate, video_content_type,
      video_degradation_preference);
}

int DataChannelTransport::UpdateVideoSettings(
    MiniRtcVideoQuality quality, int frame_rate,
    MiniRtcVideoDegradationPreference preference) {
  if (quality < MiniRtcVideoQualityLow || quality > MiniRtcVideoQualityHigh ||
      !minirtc::IsLiveVideoFrameRate(frame_rate) ||
      preference > MiniRtcVideoDegradationPreferenceBalanced)
    return -1;
  std::future<int> result;
  {
    std::lock_guard settings_lock(video_settings_mutex_);
    if (shutdown_ || !task_queue_encode_) return -1;
    auto task = std::make_shared<std::packaged_task<int()>>(
        [weak = weak_from_this(), quality, frame_rate, preference] {
          auto self = weak.lock();
          if (!self || self->shutdown_) return -1;
          const bool reconfigure_codec =
              self->media_config_.max_frame_rate != frame_rate ||
              self->media_config_.video_degradation_preference != preference;
          if (self->video_quality_ == quality && !reconfigure_codec) return 0;
          auto config = self->media_config_;
          ResolutionAdapter adapter(quality, frame_rate, config.video_content_type, preference);
          config.max_frame_rate = frame_rate;
          config.video_degradation_preference = preference;
          // Prepare replacements atomically. A quality-only change affects the
          // resolution adapter and does not need to recreate any encoder.
          std::vector<
              std::pair<std::shared_ptr<Stream>, std::shared_ptr<MediaCodec>>>
              encoders;
          std::unique_lock lock(self->video_streams_mutex_);
          for (const auto& [id, stream] : self->video_streams_) {
            if (!stream || !stream->codec_) continue;
            auto codec = stream->codec_;
            if (reconfigure_codec) {
              auto encoder_config = config;
              if (stream->adapted_width_ > 0 && stream->adapted_height_ > 0) {
                encoder_config.init_width = stream->adapted_width_;
                encoder_config.init_height = stream->adapted_height_;
              }
              encoder_config.init_bitrate = encoder_config.average_bitrate =
                  self->media_handler_->Budget(stream->ssrc_).video_bps;
              stream->video_limits_.ApplyTo(encoder_config);
              encoder_config.init_bitrate = encoder_config.average_bitrate = std::min(
                  encoder_config.init_bitrate,
                  adapter.MaxMediaBitrate(encoder_config.init_width, encoder_config.init_height));
              codec = VideoEncoderFactory::CreateInitializedVideoEncoder(
                  self->clock_, encoder_config, self->hardware_acceleration_,
                  stream->video_codec_type_);
              if (!codec) return -1;
            }
            encoders.emplace_back(stream, std::move(codec));
          }
          if (self->shutdown_) return -1;
          self->media_config_ = config;
          self->video_quality_ = quality;
          self->media_handler_->SetFrameDeadline(
              preference == MiniRtcVideoDegradationPreferenceMaintainResolution
                  ? 1000
                  : 250);
          const int admission_fps = adapter.DefaultAdmissionFrameRate();
          for (auto& [stream, codec] : encoders) {
            stream->codec_.swap(codec);
            stream->applied_bitrate_ = stream->requested_frame_rate_ = 0;
            stream->network_frame_rate_ = 0;
            stream->balanced_admission_ = {};
            stream->adapted_frame_rate_ = admission_fps;
            stream->adapted_width_ = stream->adapted_height_ = 0;
            std::lock_guard admission_lock(stream->video_admission_mutex_);
            stream->video_frame_cadence_ = VideoFrameCadence();
          }
          self->video_frame_rate_limit_ = adapter.IsBalancedDesktop()
              ? std::min(frame_rate, BalancedDesktopAdmission::kMaxFps) : frame_rate;
          lock.unlock();
          self->RequestAllVideoKeyFrames();
          // Release replaced encoders outside the stream lock.
          encoders.clear();
          LOG_INFO(
              "Web negotiated video settings: quality={} fps={} preference={}",
              static_cast<int>(quality), frame_rate,
              static_cast<int>(preference));
          return 0;
        });
    result = task->get_future();
    task_queue_encode_->PostTask([task] { (*task)(); });
  }
  // A stopped queue breaks the future; packaged_task also propagates failures
  // immediately instead of leaving the caller waiting on an unset promise.
  try {
    return result.get();
  } catch (const std::exception& error) {
    LOG_WARN("Could not apply web video settings: {}", error.what());
    return -1;
  }
}

void DataChannelTransport::Shutdown() {
  std::lock_guard settings_lock(video_settings_mutex_);
  bool expected = false;
  if (!shutdown_.compare_exchange_strong(expected, true)) {
    return;
  }

  if (task_queue_encode_) {
    task_queue_encode_->Stop();
    task_queue_encode_.reset();
  }
  if (task_queue_decode_) {
    task_queue_decode_->Stop();
    task_queue_decode_.reset();
  }
  if (media_handler_) media_handler_->Stop();
}

int DataChannelTransport::SendVideoFrame(const MiniRtcVideoFrame* video_frame,
                                         const std::string& stream_id) {
  const MiniRtcNativeVideoFrame* native_frame =
      GetNativeVideoFrameInput(video_frame);
  size_t required_cpu_size = 0;
  const bool valid_cpu_frame =
      video_frame &&
      GetNv12FrameSize(video_frame->width, video_frame->height,
                       &required_cpu_size) &&
      video_frame->data && video_frame->size >= required_cpu_size;
  if (!native_frame && !valid_cpu_frame) {
    LOG_ERROR("Invalid video frame for stream [{}]", stream_id);
    return -1;
  }

  std::shared_ptr<Stream> stream;
  std::shared_ptr<MediaCodec> codec;
  std::shared_ptr<::rtc::Track> track;

  {
    std::shared_lock lock(video_streams_mutex_);
    auto it_stream = video_streams_.find(stream_id);
    if (it_stream == video_streams_.end()) {
      LOG_ERROR("Video stream [{}] not found", stream_id);
      return -1;
    }

    stream = it_stream->second;
    if (!stream) {
      LOG_ERROR("[{}] Stream is null", stream_id);
      return -1;
    }

    codec = stream->codec_;
    track = stream->track_;
  }

  if (!codec) return -1;  // The browser may have declined this video track.
  if (!track) {
    LOG_ERROR("[{}] Track not found", stream_id);
    return -1;
  }
  if (!task_queue_encode_) {
    LOG_ERROR("Encoder task queue not init");
    return -1;
  }
  // Leave explicit refresh requests pending until cadence and queue
  // admission succeed. A refresh can supersede this track's queued deltas.
  bool refresh_pending = b_force_i_frame_.load();
  if (!refresh_pending) {
    std::lock_guard lock(force_i_frame_streams_mutex_);
    refresh_pending = force_i_frame_streams_.count(stream_id) != 0;
  }
  if (!media_handler_->CanEncode(stream->ssrc_, refresh_pending)) {
    ++stream->admission_drops_;
    return 0;
  }
  const auto budget = media_handler_->Budget(stream->ssrc_);
  // Each controller negotiates its own cap on the shared capture stream.
  {
    std::lock_guard lock(stream->video_admission_mutex_);
    if (!stream->video_frame_cadence_.Accept(
            clock_->CurrentTimeUs(),
            std::min({video_frame_rate_limit_.load(), budget.max_fps,
                      stream->adapted_frame_rate_.load()}))) {
      return 0;
    }
  }
  // Bound the backlog per screen so simultaneous captures can both progress.
  if (stream->video_encode_pending_.exchange(true)) {
    ++stream->admission_drops_;
    return 0;
  }

  RawFrame raw_frame = native_frame
                           ? RawFrame(*native_frame)
                           : RawFrame(reinterpret_cast<const uint8_t*>(
                                          video_frame->data),
                                      video_frame->size, video_frame->width,
                                      video_frame->height);
  raw_frame.SetCapturedTimestamp(
      video_frame->captured_timestamp != 0
          ? static_cast<int64_t>(video_frame->captured_timestamp)
          : clock_->CurrentTimeUs());
  const bool force_i_frame = b_force_i_frame_.exchange(false);
  bool force_stream_i_frame = false;
  {
    std::lock_guard<std::mutex> lock(force_i_frame_streams_mutex_);
    auto it_force = force_i_frame_streams_.find(stream_id);
    if (it_force != force_i_frame_streams_.end()) {
      force_stream_i_frame = true;
      force_i_frame_streams_.erase(it_force);
    }
  }

  std::weak_ptr<DataChannelTransport> weak_self = shared_from_this();
  std::weak_ptr<::rtc::Track> weak_track = track;
  const bool should_force_i_frame =
      media_handler_->TakeKeyFrameRequest(stream->ssrc_) || force_i_frame ||
      force_stream_i_frame;

  task_queue_encode_->PostTask([weak_self, weak_track, codec,
                                raw_frame = std::move(raw_frame), stream_id,
                                stream, should_force_i_frame]() mutable {
    stream->video_encode_pending_ = false;
    auto self = weak_self.lock();
    if (!self) return -1;
    // Another encode may have published a large keyframe after admission.
    // Skip this stale input before it can create a dependent delta.
    if (!self->media_handler_->CanEncode(stream->ssrc_, should_force_i_frame)) {
      ++stream->admission_drops_;
      if (should_force_i_frame) self->RequestVideoKeyFrame(stream_id);
      return 0;
    }
    // A settings transaction may replace the encoder after frame admission.
    if (codec != stream->codec_) return 0;

    auto track_ptr = weak_track.lock();
    if (!track_ptr || track_ptr->isClosed()) {
      return -1;
    }

    auto budget = self->media_handler_->Budget(stream->ssrc_);
    budget.video_bps = std::min(budget.video_bps, stream->video_limits_.max_bitrate);
    const auto now_ms = self->clock_->CurrentTimeMs();
    const bool keep_resolution =
        self->media_config_.video_degradation_preference ==
        MiniRtcVideoDegradationPreferenceMaintainResolution;
    const int fps_limit = stream->video_limits_.FrameRate(
        std::min(self->media_config_.max_frame_rate, budget.max_fps),
        raw_frame.Width(), raw_frame.Height(), keep_resolution);
    const auto preference = self->media_config_.video_degradation_preference;
    self->resolution_adapter_->SetPreferences(self->video_quality_, fps_limit, preference);
    // Price the largest frame this stream can display at its cadence floor.
    const auto budget_size = stream->video_limits_.Resolution(
        raw_frame.Width(), raw_frame.Height(), 1, codec->GetEncoderResolutionLimits(),
        self->resolution_adapter_->GetMaxPixelsForQuality());
    const bool balanced = self->resolution_adapter_->IsBalancedDesktop();
    int network_fps = self->resolution_adapter_->FrameRateForBudget(
        budget.video_bps, budget_size.first, budget_size.second,
        stream->network_frame_rate_);
    if (balanced) {
      using Health = BalancedDesktopAdmission::Health;
      // Honour decoder pixel throughput without trading spatial detail for FPS.
      const auto baseline = stream->video_limits_.Resolution(
          raw_frame.Width(), raw_frame.Height(),
          self->resolution_adapter_->DefaultAdmissionFrameRate(),
          codec->GetEncoderResolutionLimits(),
          self->resolution_adapter_->GetMaxPixelsForQuality());
      const auto pixels = int64_t(baseline.first) * baseline.second;
      if (pixels <= 0) return -1;
      const int max_fps = std::min<int64_t>(
          fps_limit, stream->video_limits_.pixels_per_second / pixels);
      if (stream->route_changed_.exchange(false) ||
          stream->source_width_ != baseline.first || stream->source_height_ != baseline.second)
        stream->balanced_admission_ = {};
      const auto queue_ms = self->media_handler_->QueueDelayMs();
      Health health = Health::kHold;
      if (budget.feedback_age_ms >= 1500 || budget.decode_scale < 0.95 ||
          budget.keyframe_scale < 1 || queue_ms >= BalancedDesktopAdmission::kBackOffQueueMs ||
          budget.loss_ratio > VideoAdaptationPolicy::kStaticContentMaxLossRate ||
          budget.rtt_ms >= VideoAdaptationPolicy::kStaticContentCriticalRttMs ||
          stream->adapted_width_ < baseline.first || stream->adapted_height_ < baseline.second) {
        health = Health::kBackOff;
      } else if (budget.loss_ratio == 0 &&
                 budget.rtt_ms <= VideoAdaptationPolicy::kStaticContentMaxRttMs &&
                 queue_ms < BalancedDesktopAdmission::kUpgradeQueueMs) {
        health = Health::kClean;
      }
      network_fps = stream->balanced_admission_.Update(
          now_ms, max_fps, network_fps, health, stream->admission_drops_.load());
    }
    stream->network_frame_rate_ = network_fps;
    const int effective_fps = keep_resolution
        ? std::min(network_fps, std::max(1, static_cast<int>(fps_limit * budget.decode_scale)))
        : network_fps;
    stream->adapted_frame_rate_ = effective_fps;
    if (stream->requested_frame_rate_ != effective_fps) {
      // Optional encoder hint: unsupported/failed settings must not be retried
      // on every frame. Admission still enforces FPS, regardless of support.
      stream->requested_frame_rate_ = effective_fps;
      if (balanced && codec->SupportsInputFrameRateUpdates())
        codec->SetInputFrameRate(effective_fps);
      else
        codec->SetTargetFrameRate(effective_fps);
    }
    // Estimate bandwidth for the frames admitted to this stream.
    // Keep the negotiated preference intact. MaintainResolution already maps
    // to the source dimensions, bounded by the selected quality tier.
    self->resolution_adapter_->SetPreferences(
        self->video_quality_, effective_fps, preference);
    const auto [source_width, source_height] = stream->video_limits_.Resolution(
        raw_frame.Width(), raw_frame.Height(), effective_fps,
        codec->GetEncoderResolutionLimits(),
        self->resolution_adapter_->GetMaxPixelsForQuality());
    int target_width = source_width, target_height = source_height;
    self->resolution_adapter_->GetResolution(
        std::max(16000,
                 static_cast<int>(budget.video_bps * budget.decode_scale)),
        source_width, source_height, &target_width, &target_height);
    // Repeated hits on the queue capacity can force a smaller picture.
    // Keep at least a readable 720p desktop in quality-priority mode.
    const bool keyframe_recovery = keep_resolution && budget.keyframe_scale < 1;
    if (keyframe_recovery) {
      int floor_width = 0, floor_height = 0;
      self->resolution_adapter_->GetStartupResolution(
          source_width, source_height, &floor_width, &floor_height);
      const int64_t floor_pixels = int64_t(floor_width) * floor_height;
      const int64_t desired = std::max(floor_pixels, static_cast<int64_t>(
          target_width * int64_t(target_height) * budget.keyframe_scale));
      while (int64_t(target_width) * target_height > desired) {
        const auto next = self->resolution_adapter_->GetNextLowerResolution(
            target_width, target_height, source_width, source_height);
        if (next.first <= 0 || next.second <= 0 ||
            int64_t(next.first) * next.second >= int64_t(target_width) * target_height)
          break;
        if (int64_t(next.first) * next.second < floor_pixels) {
          target_width = floor_width;
          target_height = floor_height;
          break;
        }
        target_width = next.first;
        target_height = next.second;
      }
    }
    const bool new_source = stream->source_width_ != source_width ||
                            stream->source_height_ != source_height;
    if (new_source || !stream->adapted_width_) {
      // A conservative initial bandwidth estimate is not evidence that the
      // desktop needs 180p. Start with readable pixels and use actual
      // queue and decoder pressure to adjust them on weak links.
      if (!keep_resolution)
        self->resolution_adapter_->GetStartupResolution(
            source_width, source_height, &target_width, &target_height);
      stream->source_started_ms_ = now_ms;
      stream->downscale_since_ms_ = -1;
    }
    const int64_t current_pixels =
        int64_t(stream->adapted_width_) * stream->adapted_height_;
    const int64_t desired_pixels = int64_t(target_width) * target_height;
    const bool downscale = desired_pixels < current_pixels * 0.75;
    const bool upscale = desired_pixels > current_pixels * 1.35;
    if (!downscale)
      stream->downscale_since_ms_ = -1;
    else if (stream->downscale_since_ms_ < 0)
      stream->downscale_since_ms_ = now_ms;
    const bool pipeline_pressure = !keep_resolution && budget.decode_scale < 0.95;
    const bool bandwidth_downscale =
        !keep_resolution && now_ms - stream->source_started_ms_ >= 5000 &&
        stream->downscale_since_ms_ >= 0 &&
        now_ms - stream->downscale_since_ms_ >= 2000;
    if (target_width > 0 && target_height > 0 &&
        (new_source || !current_pixels ||
         (downscale &&
          (pipeline_pressure || bandwidth_downscale || keyframe_recovery) &&
          now_ms - stream->last_resize_ms_ >= 1000) ||
         (upscale && now_ms - stream->last_resize_ms_ >= 5000))) {
      LOG_INFO(
          "Web video adaptation: stream={} {}x{} -> {}x{} video_bps={} fps={} "
          "scale={} reason={}",
          stream_id, stream->adapted_width_, stream->adapted_height_,
          target_width, target_height, budget.video_bps, effective_fps,
          budget.decode_scale,
          new_source || !current_pixels ? "startup"
          : upscale                     ? "bandwidth_recovery"
          : keyframe_recovery           ? "queue_capacity"
          : pipeline_pressure           ? "pipeline_pressure"
                                        : "sustained_bandwidth");
      stream->adapted_width_ = target_width;
      stream->adapted_height_ = target_height;
      stream->source_width_ = source_width;
      stream->source_height_ = source_height;
      stream->last_resize_ms_ = now_ms;
    }
    const auto [encode_width, encode_height] = codec->PrepareEncodeResolutionForFrame(
        raw_frame, stream->adapted_width_, stream->adapted_height_);
    if (encode_width <= 0 || encode_height <= 0) {
      if (should_force_i_frame) self->RequestVideoKeyFrame(stream_id);
      return -1;
    }
    budget.video_bps = std::min(budget.video_bps,
        self->resolution_adapter_->MaxMediaBitrate(encode_width, encode_height));
    if (stream->applied_bitrate_ != budget.video_bps &&
        codec->SetTargetBitrate(budget.video_bps) == 0) {
      stream->applied_bitrate_ = budget.video_bps;
    }
    bool scale = encode_width != static_cast<int>(raw_frame.Width()) ||
                 encode_height != static_cast<int>(raw_frame.Height());
    if (scale && raw_frame.NativeFrame() &&
        codec->SupportsNativeFrameInput(raw_frame.NativeFrame()->type) &&
        codec->TryScaleNativeFrame(raw_frame, encode_width, encode_height)) {
      scale = false;
    }
    if (const auto* native_frame = raw_frame.NativeFrame();
        native_frame &&
        (scale || !codec->SupportsNativeFrameInput(native_frame->type))) {
      if (!raw_frame.MaterializeNativeFrame()) {
        if (should_force_i_frame) self->RequestVideoKeyFrame(stream_id);
        LOG_ERROR("[{}] Failed to materialize native video frame", stream_id);
        return -1;
      }
    }
    if (scale) {
      RawFrame scaled;
      if (self->resolution_adapter_->ResolutionDowngrade(
              raw_frame, encode_width, encode_height, scaled) != 0) {
        if (should_force_i_frame) self->RequestVideoKeyFrame(stream_id);
        return -1;
      }
      scaled.SetCapturedTimestamp(raw_frame.CapturedTimestamp());
      raw_frame = std::move(scaled);
    }

    std::shared_ptr<::rtc::Track> track_shared = track_ptr;

    if (should_force_i_frame) {
      if (codec->ForceIdr() != 0) self->RequestVideoKeyFrame(stream_id);
    }

    const int encoded = codec->Encode(
        std::move(raw_frame),
        [weak_self, track_shared,
         stream_id](const EncodedFrame& encoded_frame) -> int {
          auto self_track = weak_self.lock();
          if (!self_track) return -1;

          if (!track_shared || !track_shared->isOpen()) {
            LOG_WARN("[{}] Track closed, drop encoded frame size {}", stream_id,
                     encoded_frame.Size());
            return -1;
          }

          try {
            track_shared->sendFrame(
                reinterpret_cast<const std::byte*>(encoded_frame.Buffer()),
                encoded_frame.Size(),
                std::chrono::duration<double, std::micro>(
                    encoded_frame.CapturedTimestamp()));
          } catch (const std::exception& error) {
            self_track->RequestVideoKeyFrame(stream_id);
            LOG_WARN("Web video send failed: {}", error.what());
            return -1;
          }
          return 0;
        });
    if (encoded < 0 && should_force_i_frame) self->RequestVideoKeyFrame(stream_id);
    return encoded;
  });
  return 0;
}

int DataChannelTransport::SendAudioFrame(const MiniRtcAudioFrame* audio_frame,
                                         const std::string& stream_id) {
  if (!audio_frame || !audio_frame->data || audio_frame->size == 0) {
    LOG_ERROR("Invalid audio frame for stream [{}]", stream_id);
    return -1;
  }

  std::shared_ptr<Stream> stream;
  std::shared_ptr<MediaCodec> codec;
  std::shared_ptr<::rtc::Track> track;
  {
    std::shared_lock lock(audio_streams_mutex_);
    auto it = audio_streams_.find(stream_id);
    if (it == audio_streams_.end()) {
      LOG_ERROR("Audio stream [{}] not found", stream_id);
      return -1;
    }
    stream = it->second;
    if (!stream) {
      LOG_ERROR("[{}] Audio stream is null", stream_id);
      return -1;
    }

    codec = stream->codec_;
    track = stream->track_;
  }

  if (!codec) {
    LOG_ERROR("[{}] Audio codec not found", stream_id);
    return -1;
  }
  if (!track) {
    LOG_ERROR("[{}] Audio track not found", stream_id);
    return -1;
  }
  if (!track->isOpen()) {
    LOG_ERROR("Track is closed, drop audio frame size {}", audio_frame->size);
    return -1;
  }

  std::lock_guard<std::mutex> encode_lock(stream->audio_encode_mutex_);
  const int ret = codec->Encode(
      reinterpret_cast<const uint8_t*>(audio_frame->data), audio_frame->size,
      [track, stream, media = media_handler_](
          char* encoded_audio_buffer, size_t encoded_size,
          uint32_t samples_per_channel) -> int {
        if (!track->isOpen()) {
          return -1;
        }

        const double timestamp_seconds =
            static_cast<double>(stream->audio_sample_count_) /
            ::rtc::OpusRtpPacketizer::DefaultClockRate;
        stream->audio_sample_count_ += samples_per_channel;
        // Preserve the media clock when stale audio cannot fit the link.
        if (!media->AdmitAudio(encoded_size)) return 0;
        track->sendFrame(
            reinterpret_cast<const std::byte*>(encoded_audio_buffer),
            encoded_size, std::chrono::duration<double>(timestamp_seconds));
        return 0;
      });
  return ret;
}

int DataChannelTransport::SendDataFrame(const char* data, size_t size,
                                        const std::string& stream_id) {
  std::shared_ptr<::rtc::DataChannel> data_channel;
  {
    std::shared_lock lock(data_streams_mutex_);
    auto it = data_streams_.find(stream_id);
    if (it == data_streams_.end()) {
      return -1;
    }
    data_channel = it->second;
  }

  if (!data_channel) {
    return -1;
  }

  if (!data_channel->isOpen()) {
    LOG_ERROR("DataChannel is closed, drop data frame size {}", size);
    return -1;
  }

  try {
    data_channel->send(reinterpret_cast<const std::byte*>(data), size);
  } catch (const std::exception& error) {
    LOG_WARN("DataChannel send failed on {}: {}", stream_id, error.what());
    return -1;
  }
  // LOG_ERROR("[{}] Send data frame size {}", local_id_, size);
  return 0;
}

void DataChannelTransport::AddVideoStream(std::string stream_id,
                                          std::shared_ptr<Stream> stream) {
  std::unique_lock lock(video_streams_mutex_);
  video_streams_.emplace(stream_id, stream);
}

void DataChannelTransport::ReportSelectedRoute() {
  if (shutdown_.load()) return;
  ::rtc::Candidate local, remote;
  if (peer_connection_->getSelectedCandidatePair(&local, &remote))
    ReportSelectedRoute(local, remote);
}

void DataChannelTransport::ReportSelectedRoute(const ::rtc::Candidate& local,
                                               const ::rtc::Candidate& remote) {
  using Type = ::rtc::Candidate::Type;
  const bool relay = local.type() == Type::Relayed || remote.type() == Type::Relayed;
  if (!relay && (local.type() == Type::Unknown || remote.type() == Type::Unknown)) return;
  const auto pair = local.candidate() + "\n" + remote.candidate();
  {
    std::unique_lock lock(video_streams_mutex_);
    if (selected_candidate_pair_ != pair) {
      selected_candidate_pair_ = pair;
      for (const auto& [_, stream] : video_streams_)
        if (stream) stream->route_changed_ = true;
    }
  }
  if (on_selected_route_) on_selected_route_(relay);
}

void DataChannelTransport::ProcessBrowserFeedback(const std::string& message) {
  if (message.size() > 4096 || shutdown_.load()) return;
  const auto report = nlohmann::json::parse(message, nullptr, false);
  if (!report.is_object()) return;
  try {
    if (report.value("type", std::string()) != "web_qos" ||
        report.value("version", 0) != 1)
      return;
    const auto sequence = report.at("sequence").get<uint64_t>();
    if (!sequence || sequence > 9007199254740991ULL) return;
    std::lock_guard lock(feedback_mutex_);
    const auto now = clock_->CurrentTimeMs();
    if (sequence <= feedback_sequence_ ||
        (last_feedback_ms_ >= 0 && now - last_feedback_ms_ < 200))
      return;
    const int64_t expected = report.value("packets", int64_t{0});
    const int64_t lost = report.value("lost", int64_t{0});
    const int rtt_ms = report.value("rtt_ms", 0);
    const double jitter_ms = report.value("jitter_ms", 0.0);
    const double decode_ms = report.value("decode_ms", 0.0);
    const double fps = report.value("fps", 0.0);
    const bool frozen = report.value("frozen", false);
    const auto refresh = report.value("refresh_stream", std::string{});
    if (!media_handler_->OnTelemetry(lost, expected, rtt_ms, jitter_ms,
                                     decode_ms, fps, frozen && refresh.empty(),
                                     report.value("received_bps", 0)))
      return;
    if (!refresh.empty() && frozen &&
        (last_frame_refresh_ms_ < 0 || now - last_frame_refresh_ms_ >= 1000)) {
      std::shared_lock streams_lock(video_streams_mutex_);
      auto stream = video_streams_.find(refresh);
      if (stream != video_streams_.end() && stream->second) {
        media_handler_->RequestRefresh(stream->second->ssrc_);
        last_frame_refresh_ms_ = now;
      }
    }
    feedback_sequence_ = sequence;
    last_feedback_ms_ = now;
    if (last_receiver_log_ms_ < 0 || now - last_receiver_log_ms_ >= 5000) {
      ::rtc::Candidate local, remote;
      std::ostringstream local_route, remote_route;
      if (peer_connection_->getSelectedCandidatePair(&local, &remote)) {
        ReportSelectedRoute(local, remote);
        local_route << local.type() << '/' << local.transportType();
        remote_route << remote.type() << '/' << remote.transportType();
      }
      auto relay_protocol = report.value("relay_protocol", std::string());
      if (relay_protocol != "udp" && relay_protocol != "tcp" &&
          relay_protocol != "tls")
        relay_protocol = "unknown";
      LOG_DEBUG(
          "Web receiver: peer={} fps={} size={}x{} jitter_ms={} decode_ms={} "
          "frozen={} packets={} lost={} ice_local={} ice_remote={} "
          "browser_relay_protocol={}",
          remote_id_, fps, report.value("width", 0), report.value("height", 0),
          jitter_ms, decode_ms, frozen, expected, lost, local_route.str(),
          remote_route.str(), relay_protocol);
      last_receiver_log_ms_ = now;
    }
    std::shared_ptr<::rtc::DataChannel> channel;
    {
      std::shared_lock data_lock(data_streams_mutex_);
      const auto it = data_streams_.find("crossdesk-qos-v1");
      if (it != data_streams_.end()) channel = it->second;
    }
    if (channel && channel->isOpen() && channel->bufferedAmount() < 4096) {
      const auto budget = media_handler_->Budget();
      const int frame_rate_limit = video_frame_rate_limit_.load();
      const nlohmann::json status = {
          {"type", "web_qos_status"},
          {"version", 1},
          {"network_bps", budget.network_bps},
          {"video_bps", budget.video_bps},
          {"max_fps", std::min(frame_rate_limit, budget.max_fps)},
          {"frame_rate_limit", frame_rate_limit},
          {"queue_ms", media_handler_->QueueDelayMs()},
          {"decode_scale", budget.decode_scale},
          {"loss_ratio", budget.loss_ratio},
          {"rtt_ms", budget.rtt_ms}};
      try {
        channel->send(status.dump());
      } catch (const std::exception&) {
      }
    }
  } catch (const nlohmann::json::exception&) {
    // The receiver is remote input; malformed telemetry must not stop media.
  }
}

void DataChannelTransport::RequestAllVideoKeyFrames() {
  std::vector<std::string> stream_ids;
  {
    std::shared_lock lock(video_streams_mutex_);
    for (const auto& video_stream : video_streams_) {
      if (video_stream.second) {
        stream_ids.push_back(video_stream.first);
      }
    }
  }

  if (stream_ids.empty()) {
    b_force_i_frame_ = true;
    return;
  }

  std::lock_guard<std::mutex> lock(force_i_frame_streams_mutex_);
  for (const auto& stream_id : stream_ids) {
    force_i_frame_streams_.insert(stream_id);
  }
}

void DataChannelTransport::AddAudioStream(
    std::string stream_id, std::shared_ptr<Stream> stream,
    MiniRtcAudioContentType content_type) {
  auto encoder = std::make_shared<AudioEncoder>(content_type);
  if (encoder->Init(media_config_) == 0) {
    stream->codec_ = std::move(encoder);
  } else {
    LOG_ERROR("Audio encoder [{}] init failed", stream_id);
  }
  std::unique_lock lock(audio_streams_mutex_);
  audio_streams_.emplace(stream_id, stream);
}

void DataChannelTransport::AddDataStream(
    std::string stream_id, std::shared_ptr<::rtc::DataChannel> stream) {
  std::unique_lock lock(data_streams_mutex_);
  data_streams_.emplace(stream_id, stream);
}

bool DataChannelTransport::IsControlChannelOpen() {
  std::shared_lock lock(data_streams_mutex_);
  const auto it = data_streams_.find("data-stream");
  return it != data_streams_.end() && it->second && it->second->isOpen();
}

void DataChannelTransport::ConfigureVideoFromAnswer(
    const ::rtc::Description& answer, bool hardware_acceleration) {
  using Direction = ::rtc::Description::Direction;
  std::unique_lock lock(video_streams_mutex_);
#if defined(_WIN32) || defined(__APPLE__) || defined(MINIRTC_USE_VAAPI) || \
    (USE_CUDA && !defined(__aarch64__) && !defined(__arm__))
  hardware_acceleration_ = hardware_acceleration;
#endif
  for (int i = 0; i < answer.mediaCount(); ++i) {
    const auto entry = answer.media(i);
    const auto media = std::get_if<const ::rtc::Description::Media*>(&entry);
    if (!media || (*media)->type() != "video") continue;
    const auto& remote = **media;
    if (remote.isRemoved() || remote.direction() == Direction::Inactive ||
        remote.direction() == Direction::SendOnly)
      continue;
    const auto it = video_streams_.find(remote.mid());
    if (it == video_streams_.end()) continue;
    auto& stream = *it->second;
    const auto offer = stream.track_->description();
    // Each screen has its own MID. Try our preferred format first, and only
    // fall back to H.264 if the browser accepted it on this track too.
    for (int pt : offer.payloadTypes()) {
      if (!remote.hasPayloadType(pt)) continue;
      const auto* accepted = remote.rtpMap(pt);
      const auto* offered = offer.rtpMap(pt);
      if (accepted->clockRate != offered->clockRate ||
          !std::equal(offered->format.begin(), offered->format.end(),
                      accepted->format.begin(), accepted->format.end(),
                      [](unsigned char a, unsigned char b) {
                        return std::tolower(a) == std::tolower(b);
                      }))
        continue;
      VideoCodecType type;
      std::optional<WebVideoLimits> limits;
      switch (pt) {
        case rtp::AV1:
          type = VideoCodecType::AV1;
          limits = WebVideoLimits::FromAv1Answer(accepted->fmtps);
          break;
        case rtp::H265:
          type = VideoCodecType::H265;
          limits = WebVideoLimits::FromHevcAnswer(accepted->fmtps);
          break;
        case rtp::H264:
          type = VideoCodecType::H264;
          limits.emplace();
          break;
        default:
          continue;
      }
      if (!limits) continue;
      auto encoder_config = media_config_;
      limits->ApplyTo(encoder_config);
      auto encoder = VideoEncoderFactory::CreateInitializedVideoEncoder(
          clock_, encoder_config, hardware_acceleration_, type);
      if (!encoder) continue;

      auto config = std::make_shared<::rtc::RtpPacketizationConfig>(
          stream.ssrc_, remote.mid(), pt, ::rtc::RtpPacketizer::VideoClockRate);
      constexpr auto separator = ::rtc::NalUnit::Separator::StartSequence;
      std::shared_ptr<::rtc::RtpPacketizer> packetizer;
      if (type == VideoCodecType::AV1)
        packetizer = std::make_shared<::rtc::AV1RtpPacketizer>(
            ::rtc::AV1RtpPacketizer::Packetization::TemporalUnit, config, 1150);
      else if (type == VideoCodecType::H265)
        packetizer =
            std::make_shared<::rtc::H265RtpPacketizer>(separator, config, 1150);
      else
        packetizer =
            std::make_shared<::rtc::H264RtpPacketizer>(separator, config, 1150);
      media_handler_->RegisterStream(
          stream.ssrc_, std::make_shared<::rtc::RtcpSrReporter>(config));
      packetizer->addToChain(media_handler_);
      stream.track_->setMediaHandler(packetizer);
      stream.video_codec_type_ = type;
      stream.video_limits_ = *limits;
      stream.codec_ = std::move(encoder);
      LOG_INFO("Web video [{}] negotiated {} (PT {}) using {}", remote.mid(),
               accepted->format, pt, stream.codec_->GetEncoderName());
      break;
    }
    if (!stream.codec_)
      LOG_WARN("No usable negotiated video encoder for Web track [{}]",
               remote.mid());
  }
}

}  // namespace minirtc
