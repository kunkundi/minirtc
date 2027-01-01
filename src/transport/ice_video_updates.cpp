#include "ice_transport_controller.h"

#include <cstring>
#include <future>

namespace minirtc {
namespace {
// A prepared video channel owns queues and a replay window even before
// it produces a frame. Bound outstanding reservations across all peers.
std::atomic<unsigned> dynamic_channels{0};
struct ChannelReservation {
  ChannelReservation() { ++dynamic_channels; }
  ~ChannelReservation() { --dynamic_channels; }
};
}  // namespace

void IceTransportController::StartVideoUpdates(
    const std::shared_ptr<VideoUpdateCallbacks>& callbacks, VideoSignal signal, bool send,
    bool receive) {
  if (!callbacks || !is_running_ || std::atomic_load(&updates_)) return;
  VideoManifest local, remote;
  auto collect = [&](const ChannelTable& channels, VideoManifest& streams) {
    for (const auto& [name, channel] : channels) {
      if (!channel) continue;
      const auto ssrc = channel->ssrc.value_or(0);
      const auto rtx = video_rtx_enabled_ ? channel->rtx_ssrc.value_or(0) : 0;
      if (ssrc) used_ssrcs_.insert(ssrc);
      if (rtx) used_ssrcs_.insert(rtx);
      if (channel->type == StreamType::kVideo)
        streams.emplace(name, VideoStreamBinding{ssrc, rtx, {}});
    }
  };
  {
    std::shared_lock lock(stream_senders_mutex_);
    collect(stream_senders_, local);
  }
  {
    std::shared_lock lock(stream_receivers_mutex_);
    collect(stream_receivers_, remote);
  }
  const bool ready = !data_only_ && enable_srtp_ && IsSrtpActive() && video_pt_ != rtp::UNDEFINED;
  VideoNegotiation::Backend backend;
  // The controller stops and drains this worker before destroying media.
  backend.prepare = [this](VideoManifest& target, bool sending) {
    return PrepareVideoUpdate(target, sending);
  };
  backend.finish = [this](bool sending, bool commit) { FinishVideoUpdate(sending, commit); };
  backend.send = std::move(signal);
  auto updates = std::make_shared<VideoNegotiation>(callbacks, std::move(backend));
  std::atomic_store(&updates_, updates);
  updates->Start(std::move(local), std::move(remote), ready && send, ready && receive);
}

void IceTransportController::ReceiveVideoUpdate(const nlohmann::json& message) {
  if (auto updates = std::atomic_load(&updates_)) updates->Receive(message);
}

void IceTransportController::StopVideoUpdates() {
  auto updates = std::atomic_exchange(&updates_, std::shared_ptr<VideoNegotiation>{});
  if (updates) updates->Close();
}

VideoUpdateError IceTransportController::PrepareVideoUpdate(VideoManifest& target, bool sending) {
  auto& change = sending ? pending_send_ : pending_receive_;
  auto& channels = sending ? stream_senders_ : stream_receivers_;
  const auto& other = sending ? pending_receive_ : pending_send_;
  auto& mutex = sending ? stream_senders_mutex_ : stream_receivers_mutex_;
  if (!is_running_ || !IsSrtpActive()) return VideoUpdateError::Unsupported;
  try {
    std::set<std::string> keep;
    {
      std::shared_lock lock(mutex);
      for (const auto& [name, context] : channels) {
        if (!context || context->type != StreamType::kVideo) {
          if (target.count(name)) return VideoUpdateError::Invalid;
          continue;
        }
        // A recovery offer can replace a channel under the same logical name.
        // Replacements go through the normal SSRC and replay checks below.
        const auto next = target.find(name);
        if (next != target.end() && next->second.ssrc == context->ssrc &&
            (!video_rtx_enabled_ || next->second.rtx == context->rtx_ssrc))
          keep.insert(name);
        else
          change.removals.insert(name);
      }
    }
    for (auto& [name, binding] : target) {
      if (keep.count(name)) continue;
      auto reservation = std::make_shared<ChannelReservation>();
      if (dynamic_channels.load() > 256 || used_ssrcs_.size() >= 131072)
        return VideoUpdateError::ResourceUnavailable;
      std::shared_ptr<StreamContext> channel;
      if (sending) {
        channel = MakeVideoSender(name);
        if (!channel) return VideoUpdateError::ResourceUnavailable;
        binding.ssrc = channel->ssrc.value_or(0);
        binding.rtx = video_rtx_enabled_ ? channel->rtx_ssrc.value_or(0) : 0;
      }
      if (!binding.ssrc || bool(binding.rtx) != video_rtx_enabled_)
        return VideoUpdateError::Invalid;
      for (uint32_t ssrc : {binding.ssrc, binding.rtx}) {
        if (!ssrc) continue;
        if (used_ssrcs_.count(ssrc) || other.protection.count(ssrc) ||
            change.protection.count(ssrc))
          return VideoUpdateError::SsrcConflict;
        SrtpEngine::Params params;
        std::memcpy(params.key, sending ? local_key_.data() : remote_key_.data(), 16);
        std::memcpy(params.salt, sending ? local_salt_.data() : remote_salt_.data(), 12);
        params.ssrc = ssrc;
        auto session =
            sending ? SrtpEngine::CreateSenderPtr(params) : SrtpEngine::CreateReceiverPtr(params);
        if (!session || !session->valid()) return VideoUpdateError::ResourceUnavailable;
        change.protection.emplace(ssrc, std::move(session));
        if (!sending) change.routes.emplace(ssrc, name);
      }
      if (!sending) channel = MakeVideoReceiver(name, binding.ssrc, binding.rtx);
      if (!channel) return VideoUpdateError::ResourceUnavailable;
      channel->video_reservation = std::move(reservation);
      change.additions.emplace(name, channel);
      ConfigureVideo(channel);
    }
    return VideoUpdateError::Ok;
  } catch (...) {
    return VideoUpdateError::ResourceUnavailable;
  }
}

void IceTransportController::FinishVideoUpdate(bool sending, bool commit) {
  VideoChange change;
  std::swap(change, sending ? pending_send_ : pending_receive_);
  auto& channels = sending ? stream_senders_ : stream_receivers_;
  auto& protection = sending ? ssrc_to_srtp_sender_ : ssrc_to_srtp_receiver_;
  ChannelTable retired;
  if (commit) {
    // Merge just this direction. A simultaneous reverse update may have
    // committed while this request was waiting for its answer.
    std::unique_lock lock(sending ? stream_senders_mutex_ : stream_receivers_mutex_);
    std::unique_lock security(protection_mutex_);
    for (const auto& name : change.removals) {
      auto node = channels.extract(name);
      if (!node) continue;
      auto& context = node.mapped();
      context->retired = true;
      for (auto ssrc : {context->ssrc, context->rtx_ssrc}) {
        if (!ssrc) continue;
        protection.erase(*ssrc);
        if (!sending) ssrc_to_name_.erase(*ssrc);
      }
      if (sending) {
        std::lock_guard keyframe(force_i_frame_streams_mutex_);
        force_i_frame_streams_.erase(name);
      }
      retired.insert(std::move(node));
    }
    for (const auto& entry : change.protection) used_ssrcs_.insert(entry.first);
    protection.merge(change.protection);
    if (!sending)
      ssrc_to_name_.merge(change.routes);
    else
      for (const auto& item : change.additions)
        RequestRefresh(item.first, VideoSendDiagnostics::Trigger::kStartup);
    channels.merge(change.additions);
  } else {
    retired.swap(change.additions);
  }
  if (commit && sending && task_queue_cc_) {
    task_queue_cc_->PostTask([weak = weak_from_this()] {
      if (auto self = weak.lock(); self && self->is_running_) {
        self->UpdateFecProtection();
        self->UpdateVideoBitrateAllocation();
      }
    });
  }
  if (retired.empty()) return;
  // Cross the codec queue before releasing the last channel/codec reference.
  // No stream lock is held while waiting or joining a history/RTCP worker.
  auto queue = sending ? task_queue_encode_ : task_queue_decode_;
  if (commit && queue) {
    auto barrier = std::make_shared<std::promise<void>>();
    auto done = barrier->get_future();
    queue->PostTask([barrier] { barrier->set_value(); });
    done.wait();
  }
  for (auto& [_, channel] : retired) {
    channel->transceiver->Destroy();
    channel->codec.reset();
  }
}
}  // namespace minirtc
