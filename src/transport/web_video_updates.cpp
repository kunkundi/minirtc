#include "datachannel_transport.h"

#include <algorithm>
#include <cctype>
#include <vector>
#include <nlohmann/json.hpp>

#include "log.h"

namespace minirtc {
namespace {
using Json = nlohmann::json;
using Description = ::rtc::Description;
using Signaling = ::rtc::PeerConnection::SignalingState;
// Leave room for the session envelope in the signaling server's 64 KiB frame.
constexpr size_t kMaxWebOffer = 60 * 1024;

// Both the initial handshake and subsequent offers tell the browser which
// logical stream uses each media section. A later stream can reuse a MID.
Json StreamBindings(const VideoManifest& streams) {
  auto bindings = Json::array();
  for (const auto& [id, stream] : streams)
    bindings.push_back({{"stream_id", id}, {"mid", stream.mid}});
  return bindings;
}
}  // namespace

VideoManifest DataChannelTransport::WebStreams() {
  VideoManifest result;
  std::shared_lock lock(video_streams_mutex_);
  for (const auto& [id, stream] : video_streams_)
    if (stream && stream->track_)
      result[id] = {stream->ssrc_, 0, stream->track_->mid()};
  return result;
}

Json DataChannelTransport::EnableVideoUpdates(
    const std::shared_ptr<VideoUpdateCallbacks>& callbacks, bool hardware, TrackFactory make_track,
    VideoSignal signal) {
  VideoNegotiation::Backend backend;
  backend.web_offer = [this, factory = std::move(make_track)](uint64_t tx,
                                                              VideoManifest& proposal) {
    return WebOffer(tx, proposal, factory);
  };
  backend.web_answer = [this, hardware](const std::string& answer, VideoManifest& accepted) {
    return ApplyWebAnswer(answer, accepted, hardware);
  };
  backend.send = std::move(signal);
  backend.finish = [this](bool, bool commit) { FinishWebUpdate(commit); };
  std::atomic_store(&updates_, std::make_shared<VideoNegotiation>(callbacks, std::move(backend)));
  return {{"version", 1}, {"streams", StreamBindings(WebStreams())}};
}

void DataChannelTransport::StartVideoUpdates(bool receive) {
  auto updates = std::atomic_load(&updates_);
  if (!updates) return;
  // A declined initial track must vacate its logical ID before the first edit.
  PruneWebStreams();
  updates->Start(WebStreams(), {}, receive, false);
}

void DataChannelTransport::ReceiveVideoUpdate(const std::string& ufrag, const Json& message) {
  auto updates = std::atomic_load(&updates_);
  if (!updates || ufrag.empty()) return;
  const auto remote = peer_connection_->remoteDescription();
  if (remote && remote->iceUfrag() == ufrag) updates->Receive(message);
}

Json DataChannelTransport::WebOffer(uint64_t tx, VideoManifest& target,
                                    const TrackFactory& make_track) {
  if (shutdown_ || peer_connection_->signalingState() != Signaling::Stable) return {};
  std::set<std::string> mids;
  if (auto local = peer_connection_->localDescription()) {
    for (int i = 0; i < local->mediaCount(); ++i)
      std::visit([&](auto* media) { mids.insert(media->mid()); }, local->media(i));
  }
  for (auto& [id, binding] : target) {
    if (binding.mid.empty()) {
      if (!std::all_of(id.begin(), id.end(),
                       [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; }))
        return {};
      // libdatachannel updates the description in place for a live MID. Only
      // recycle a track after the previous answer made that section inactive.
      // A recycled MID may now belong to a different logical stream.
      std::string mid = id;
      if (!inactive_video_.empty()) {
        mid = inactive_video_.begin()->first;
        // Rollback can leave this track out of the current local description.
        mids.insert(mid);
      } else {
        for (size_t i = mids.size(); !mids.insert(mid).second; ++i)
          mid = "v" + std::to_string(i);
      }
      auto stream = make_track(mid, id);
      if (!stream) return {};
      inactive_video_.erase(mid);
      binding = {stream->ssrc_, 0, stream->track_->mid()};
      // The entry has no codec until the browser accepts it. Rollback and
      // partial answers discard all such entries through the same path.
      AddVideoStream(id, std::move(stream));
    }
  }
  {
    std::shared_lock lock(video_streams_mutex_);
    for (const auto& [id, stream] : video_streams_) {
      if (target.count(id)) continue;
      auto description = stream->track_->description();
      web_removals_.emplace(id, description);
      description.setDirection(Description::Direction::Inactive);
      stream->track_->setDescription(description);
    }
  }
  peer_connection_->setLocalDescription(Description::Type::Offer);
  auto offer = peer_connection_->localDescription();
  if (!offer || offer->type() != Description::Type::Offer) return {};
  Json message{{"op", "offer"},
               {"tx", tx},
               {"sdp", offer->generateSdp()},
               {"streams", StreamBindings(target)}};
  if (message.dump().size() > kMaxWebOffer) return {};
  return message;
}

bool DataChannelTransport::ApplyWebAnswer(const std::string& sdp, VideoManifest& accepted,
                                          bool hardware) {
  if (shutdown_ || peer_connection_->signalingState() != Signaling::HaveLocalOffer) return false;
  const Description answer(sdp, "answer");
  const auto offer = peer_connection_->localDescription();
  const auto previous = peer_connection_->remoteDescription();
  if (!offer || !previous || answer.mediaCount() != offer->mediaCount() ||
      answer.iceUfrag() != previous->iceUfrag() || answer.icePwd() != previous->icePwd())
    return false;
  std::map<std::string, std::string> by_mid;
  for (const auto& [id, binding] : accepted)
    if (!by_mid.emplace(binding.mid, id).second) return false;
  std::set<std::string> active;
  for (int i = 0; i < answer.mediaCount(); ++i) {
    auto local = offer->media(i);
    auto remote = answer.media(i);
    const auto same = std::visit(
        [&](auto* entry) {
          return std::visit(
              [&](auto* other) {
                return other->mid() == entry->mid() && other->type() == entry->type();
              },
              remote);
        },
        local);
    if (!same) return false;
    auto item = std::get_if<const Description::Media*>(&remote);
    if (!item || (*item)->type() != "video") continue;
    const auto& media = **item;
    if (media.isRemoved() || media.direction() == Description::Direction::Inactive) continue;
    if (media.direction() != Description::Direction::RecvOnly || !by_mid.count(media.mid()))
      return false;
    active.insert(by_mid.at(media.mid()));
  }
  peer_connection_->setRemoteDescription(answer);
  ConfigureVideoFromAnswer(answer, hardware);
  // An answer can deactivate an existing section as well as reject a new one.
  PruneWebStreams(&active);
  accepted = WebStreams();
  return true;
}

void DataChannelTransport::PruneWebStreams(const std::set<std::string>* active) {
  // Destruction may wait on a callback taking the same lock.
  std::vector<std::shared_ptr<Stream>> retired;
  std::unique_lock lock(video_streams_mutex_);
  for (auto it = video_streams_.begin(); it != video_streams_.end();) {
    auto& [id, stream] = *it;
    if (stream->codec_ && (!active || active->count(id))) {
      ++it;
      continue;
    }
    auto track = stream->track_;
    auto media = track->description();
    media.setDirection(Description::Direction::Inactive);
    track->setDescription(std::move(media));
    track->setMediaHandler(nullptr);
    inactive_video_[track->mid()] = track;
    media_handler_->UnregisterStream(stream->ssrc_);
    {
      std::lock_guard keyframes(force_i_frame_streams_mutex_);
      force_i_frame_streams_.erase(id);
    }
    retired.push_back(std::move(stream));
    it = video_streams_.erase(it);
  }
}

void DataChannelTransport::FinishWebUpdate(bool commit) {
  if (!commit) {
    try {
      if (peer_connection_->signalingState() == Signaling::HaveLocalOffer)
        peer_connection_->setLocalDescription(Description::Type::Rollback);
      std::shared_lock lock(video_streams_mutex_);
      for (const auto& [id, description] : web_removals_) {
        auto it = video_streams_.find(id);
        if (it != video_streams_.end()) it->second->track_->setDescription(description);
      }
    } catch (const std::exception& error) {
      LOG_WARN("Could not roll back Web video update: {}", error.what());
    }
    PruneWebStreams();
  }
  web_removals_.clear();
}

}  // namespace minirtc
