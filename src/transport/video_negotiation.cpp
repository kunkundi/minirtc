#include "video_negotiation.h"

#include <algorithm>
#include <limits>
#include <vector>
#include <nlohmann/json.hpp>
#include "log.h"
#include "signal_sender.h"
#include "task_queue.h"

namespace minirtc {
namespace {
using Json = nlohmann::json;
constexpr size_t kMaxMessage = 8192;
constexpr size_t kMaxName = 64;
constexpr size_t kMaxHistory = 65536;

bool ValidName(std::string_view s) {
  return !s.empty() && s.size() <= kMaxName &&
         s.find_first_of(std::string_view("\0\r\n", 3)) == s.npos;
}
VideoUpdateError Reason(std::string_view why) {
  if (why == "limit") return VideoUpdateError::Limit;
  if (why == "unsupported") return VideoUpdateError::Unsupported;
  if (why == "resource_unavailable") return VideoUpdateError::ResourceUnavailable;
  if (why == "ssrc_conflict") return VideoUpdateError::SsrcConflict;
  if (why == "queue_full") return VideoUpdateError::QueueFull;
  if (why == "version") return VideoUpdateError::VersionConflict;
  return VideoUpdateError::Invalid;
}
const char* ErrorName(VideoUpdateError error) {
  switch (error) {
    case VideoUpdateError::ResourceUnavailable:
      return "resource_unavailable";
    case VideoUpdateError::SsrcConflict:
      return "ssrc_conflict";
    case VideoUpdateError::Limit:
      return "limit";
    case VideoUpdateError::Unsupported:
      return "unsupported";
    case VideoUpdateError::QueueFull:
      return "queue_full";
    case VideoUpdateError::Timeout:
      return "answer_timeout";
    case VideoUpdateError::VersionConflict:
      return "version";
    default:
      return "invalid";
  }
}
bool ReadSsrc(const Json& value, uint32_t& out) {
  if (!value.is_number_unsigned()) return false;
  auto n = value.get<uint64_t>();
  if (!n || n > UINT32_MAX) return false;
  out = static_cast<uint32_t>(n);
  return true;
}
}  // namespace

VideoSignal MakeVideoSignal(std::weak_ptr<SignalSender> sender, std::string transmission,
                            std::string local, std::string remote, std::string ufrag) {
  // Bind every message, including retransmissions, to the original ICE generation.
  Json route{{"type", "video_update"},
             {"transmission_id", transmission},
             {"user_id", local},
             {"remote_user_id", remote},
             {"ufrag", ufrag}};
  return [sender, route = std::move(route)](const Json& update) {
    auto transport = sender.lock();
    if (!transport) return -1;
    auto message = route;
    message["update"] = update;
    const auto wire = message.dump();
    return wire.size() <= 64 * 1024 ? transport->Send(wire) : -1;
  };
}

VideoNegotiation::VideoNegotiation(std::shared_ptr<VideoUpdateCallbacks> callbacks, Backend backend)
    : callbacks_(std::move(callbacks)), backend_(std::move(backend)) {}

VideoNegotiation::~VideoNegotiation() { Close(); }

bool VideoNegotiation::Start(VideoManifest local, VideoManifest remote, bool send, bool receive) {
  std::unique_lock lock(mutex_);
  if (closed_ || started_) return false;
  outgoing_ = std::move(local);
  incoming_ = std::move(remote);
  for (const auto& entry : outgoing_) desired_.insert(entry.first);
  can_send_ = send && callbacks_->notify;
  can_receive_ = receive;
  started_ = true;
  // Start already runs on the transport thread. Release the edit lock before
  // notifying the application, which can immediately call Renegotiate.
  lock.unlock();
  Notify(MiniRtcRenegotiationReady);
  return true;
}

void VideoNegotiation::Close() {
  {
    std::lock_guard lock(mutex_);
    if (closed_.exchange(true)) return;
  }
  if (queue_) queue_->Stop();
  if (started_) {
    if (pending_ && backend_.finish) backend_.finish(true, false);
    Notify(MiniRtcRenegotiationClosed);
  }
}

int VideoNegotiation::Edit(std::string_view name, bool add) {
  std::lock_guard lock(mutex_);
  if (closed_ || !can_send_) return -1;
  if (!ValidName(name)) return -1;
  const std::string id(name);
  if (!add) {
    desired_.erase(id);
    return 0;
  }
  if (desired_.count(id)) return 0;
  if (pending_ && outgoing_.count(id) && !pending_->streams.count(id))
    return MiniRtcRenegotiationRetry;
  if (retired_.count(id)) return -1;
  // Bound even unsubmitted edits by the size of the smallest wire entry.
  if (desired_.size() >= kMaxMessage / 19 || retired_.size() >= kMaxHistory) return -1;
  desired_.insert(id);
  return 0;
}

bool VideoNegotiation::IsPending(uint64_t tx) {
  std::lock_guard lock(mutex_);
  return !closed_ && pending_ && pending_->tx == tx;
}

int VideoNegotiation::Renegotiate() {
  std::lock_guard lock(mutex_);
  if (closed_ || !can_send_) return -1;
  if (pending_) return MiniRtcRenegotiationRetry;
  if (!unconfirmed_removals_ && desired_.size() == outgoing_.size() &&
      std::equal(desired_.begin(), desired_.end(), outgoing_.begin(),
                 [](const auto& id, const auto& item) { return id == item.first; }))
    return MiniRtcRenegotiationNoChanges;
  if (next_ == UINT64_MAX) return -1;
  // Check the complete manifest before accepting a transaction or allocating
  // channels. Reserve the largest possible decimal SSRC and RTX identifiers.
  if (!backend_.web_offer) {
    try {
      auto entries = Json::array();
      for (const auto& id : desired_)
        entries.push_back({{"id", id}, {"ssrc", UINT32_MAX}, {"rtx", UINT32_MAX}});
      if (Json({{"op", "offer"},
                {"tx", UINT64_MAX},
                {"base", UINT64_MAX},
                {"resync", true},
                {"streams", std::move(entries)}})
              .dump()
              .size() > kMaxMessage)
        return -1;
    } catch (const Json::exception&) {
      return -1;
    }
  }
  PendingOffer offer{next_ + 1, {}, {}};
  for (const auto& id : desired_) {
    const auto it = outgoing_.find(id);
    const bool refresh = unconfirmed_removals_ && unconfirmed_removals_->count(id);
    offer.streams.emplace(id, it == outgoing_.end() || refresh ? VideoStreamBinding{} : it->second);
  }
  pending_.emplace(std::move(offer));
  ++next_;
  try {
    if (!queue_) queue_ = std::make_unique<TaskQueue>("video updates");
    if (queue_->PostTask([this] { Begin(); })) return 0;
  } catch (...) {
  }
  pending_.reset();
  return MiniRtcRenegotiationRetry;
}

bool VideoNegotiation::SignalingReady() const {
  return !callbacks_->signaling_ready || callbacks_->signaling_ready();
}

void VideoNegotiation::Begin() {
  if (closed_) return;
  // Keep the current media running without allocating channels or mutating SDP
  // while WSS is reconnecting. Direct sessions do not depend on WSS login.
  if (!SignalingReady()) {
    queue_->PostDelayedTask([this] { Begin(); }, 500);
    return;
  }
  auto& offer = *pending_;
  try {
    if (backend_.web_offer) {
      offer.message = backend_.web_offer(offer.tx, offer.streams);
      if (offer.message.empty()) return Complete(VideoUpdateError::Unsupported);
      return Retry(offer.tx, 0);
    }
    const auto error = backend_.prepare(offer.streams, true);
    if (error != VideoUpdateError::Ok) return Complete(error);
    Json streams = Json::array();
    for (const auto& [name, binding] : offer.streams) {
      Json entry = {{"id", name}, {"ssrc", binding.ssrc}};
      if (binding.rtx) entry["rtx"] = binding.rtx;
      streams.push_back(std::move(entry));
    }
    offer.message = {{"op", "offer"},
                     {"tx", offer.tx},
                     {"base", sent_revision_},
                     {"streams", std::move(streams)}};
    if (unconfirmed_removals_) offer.message["resync"] = true;
    if (offer.message.dump().size() > kMaxMessage) return Complete(VideoUpdateError::Limit);
    Retry(offer.tx, 0);
  } catch (...) {
    if (pending_ && !pending_->sent) Complete(VideoUpdateError::ResourceUnavailable);
  }
}

void VideoNegotiation::Retry(uint64_t tx, unsigned attempt) {
  if (!IsPending(tx)) return;
  auto& offer = *pending_;
  // Retransmit the same offer so a peer that already applied it can replay
  // its cached answer. A successful write alone does not confirm delivery.
  constexpr unsigned kAttempts = 4;
  if (!SignalingReady()) {
    attempt = std::min(attempt, kAttempts - 1);
    queue_->PostDelayedTask([this, tx, attempt] { Retry(tx, attempt); }, 500);
    return;
  }
  if (attempt == kAttempts) {
    if (offer.recovering || tx == UINT64_MAX) return Complete(VideoUpdateError::Timeout);
    // All replies may have been lost after the remote commit. Give the frozen
    // offer one fresh transaction without touching later edits or reallocating
    // media. Web offers already carry a complete SDP.
    offer.recovering = true;
    {
      std::lock_guard lock(mutex_);
      tx = offer.tx = ++next_;
    }
    offer.message["tx"] = tx;
    if (!backend_.web_offer) offer.message["resync"] = true;
    attempt = kAttempts - 1;
  }
  try {
    if (backend_.send(offer.message) == 0) offer.sent = true;
  } catch (...) {
    LOG_WARN("Video update signaling failed for tx={}", tx);
  }
  if (attempt + 1 == kAttempts && !offer.sent && SignalingReady())
    return Complete(VideoUpdateError::QueueFull);
  // Split the last four seconds between the final replay and recovery.
  queue_->PostDelayedTask([this, tx, attempt] { Retry(tx, attempt + 1); },
                          attempt == 2 ? 4000 : 2000);
}

void VideoNegotiation::Receive(const Json& message) {
  if (!message.is_object()) return;
  std::lock_guard lock(mutex_);
  if (closed_ || !started_ || queued_ >= 16) return;
  const auto op = message.find("op");
  if (op == message.end() || !((*op == "offer" && can_receive_) ||
                               (*op == "answer" && pending_))) return;
  ++queued_;
  try {
    if (!queue_) queue_ = std::make_unique<TaskQueue>("video updates");
    if (queue_->PostTask([this, msg = message]() mutable {
          --queued_;
          if (closed_) return;
          try {
            if (!backend_.web_answer && msg.dump().size() > kMaxMessage) return;
            Process(msg);
          } catch (...) { /* Ignore malformed updates without disturbing the session. */
          }
        })) return;
  } catch (...) {
    LOG_WARN("Could not queue video update");
  }
  --queued_;
}

void VideoNegotiation::Process(Json& msg) {
  if (!msg["tx"].is_number_unsigned()) return;
  const auto tx = msg.at("tx").get<uint64_t>();
  if (!tx) return;
  if (msg["op"] == "answer") {
    if (!IsPending(tx) || !pending_->sent) return;
    if (backend_.web_answer) {
      if (msg.value("status", "") == "rejected") return Complete(VideoUpdateError::Unsupported);
      auto accepted = pending_->streams;
      bool valid = false;
      try {
        valid = msg["sdp"].is_string() &&
                backend_.web_answer(msg["sdp"].get_ref<const std::string&>(), accepted);
      } catch (const std::exception& error) {
        LOG_WARN("Invalid Web video answer for tx={}: {}", tx, error.what());
      }
      if (!valid) return Complete(VideoUpdateError::Invalid);
      return Complete(VideoUpdateError::Ok, &accepted);
    }
    if (!msg["current"].is_number_unsigned()) return;
    if (msg["status"] == "applied" && msg["current"] == tx)
      Complete(VideoUpdateError::Ok);
    else if (msg["status"] == "rejected")
      Complete(msg["current"] == sent_revision_ ? Reason(msg.value("reason", "invalid"))
                                                : VideoUpdateError::VersionConflict);
    return;
  }
  if (tx < received_tx_) return;
  if (tx == received_tx_) {
    if (msg == last_offer_) backend_.send(last_answer_);
    return;
  }
  VideoManifest target;
  auto validate = [&]() -> const char* {
    // Only an explicit recovery snapshot can supersede an unacknowledged
    // revision. The transaction and ICE generation checks still apply.
    const bool resync = msg.contains("resync") && msg["resync"] == true;
    if (!msg["base"].is_number_unsigned()) return "version";
    const auto base = msg["base"].get<uint64_t>();
    if (base != received_revision_ && (!resync || base != received_base_)) return "version";
    if (!msg["streams"].is_array()) return "invalid";
    // The next base is the sender's acknowledgement. A resync from the old
    // base replaces a provisional manifest, including any provisional removals.
    if (base == received_revision_) {
      for (const auto& [id, stream] : incoming_) remote_confirmed_at_[id] = base;
      received_base_ = base;
    }
    size_t history = remote_confirmed_at_.size();
    for (const auto& entry : msg["streams"]) {
      if (!entry.is_object() || !entry.contains("id") || !entry.at("id").is_string() ||
          !entry.contains("ssrc"))
        return "invalid";
      auto name = entry.at("id").get<std::string>();
      VideoStreamBinding binding;
      if (!ValidName(name) || !ReadSsrc(entry.at("ssrc"), binding.ssrc) ||
          (entry.contains("rtx") && !ReadSsrc(entry.at("rtx"), binding.rtx)) ||
          !target.emplace(name, binding).second)
        return "invalid";
      const auto confirmed = remote_confirmed_at_.find(name);
      if (confirmed != remote_confirmed_at_.end()) {
        if (confirmed->second != base) return "invalid";
      } else if (++history > kMaxHistory) {
        return "limit";
      }
      auto existing = incoming_.find(name);
      if (!resync && existing != incoming_.end() && !(existing->second == binding)) return "invalid";
    }
    const auto result = backend_.prepare(target, false);
    return result == VideoUpdateError::Ok ? nullptr : ErrorName(result);
  };
  const char* failure = validate();
  Json answer = {{"op", "answer"},
                 {"tx", tx},
                 {"status", failure ? "rejected" : "applied"},
                 {"current", failure ? received_revision_ : tx}};
  if (failure) answer["reason"] = failure;
  backend_.finish(false, !failure);
  if (!failure) {
    incoming_.swap(target);
    received_revision_ = tx;
  }
  received_tx_ = tx;
  last_offer_.swap(msg);
  last_answer_.swap(answer);
  backend_.send(last_answer_);
}

void VideoNegotiation::Complete(VideoUpdateError error, VideoManifest* accepted) {
  const bool applied = error == VideoUpdateError::Ok;
  if (backend_.finish) backend_.finish(true, applied);
  const auto tx = pending_->tx;
  {
    std::lock_guard lock(mutex_);
    if (applied) {
      auto& result = accepted ? *accepted : pending_->streams;
      for (const auto& item : outgoing_)
        if (!pending_->streams.count(item.first)) retired_.insert(item.first);
      outgoing_.swap(result);
      sent_revision_ = tx;
      unconfirmed_removals_.reset();
    } else if (error == VideoUpdateError::Timeout || pending_->recovering) {
      if (!unconfirmed_removals_) unconfirmed_removals_.emplace();
      // Browser updates carry full SDP and reuse the previous MID on rollback.
      // Native streams restored after a possible removal need a fresh SSRC.
      if (!backend_.web_offer) {
        for (const auto& [id, stream] : outgoing_)
          if (!pending_->streams.count(id)) unconfirmed_removals_->insert(id);
      }
    }
    pending_.reset();
  }
  if (applied) return Notify(MiniRtcRenegotiationApplied);
  LOG_WARN("Video renegotiation failed: tx={}, reason={}", tx, ErrorName(error));
  Notify(MiniRtcRenegotiationFailed);
}

void VideoNegotiation::Notify(MiniRtcRenegotiationStatus status) {
  if (!callbacks_->notify || (closed_ && status != MiniRtcRenegotiationClosed)) return;
  try {
    const bool active = status != MiniRtcRenegotiationClosed;
    VideoUpdateEvent update{status, active && can_send_, {}};
    if (active) {
      update.stream_ids.reserve(outgoing_.size());
      for (const auto& stream : outgoing_) update.stream_ids.push_back(stream.first);
    }
    callbacks_->notify(*this, std::move(update));
  } catch (...) { /* Never propagate an application exception across a worker. */
  }
}

void VideoUpdateEvent::Deliver(const std::string& remote, MiniRtcOnRenegotiation callback,
                               void* user) const {
  std::vector<const char*> ids;
  ids.reserve(stream_ids.size());
  for (const auto& id : stream_ids) ids.push_back(id.c_str());
  const MiniRtcRenegotiationEvent event{status,    remote.data(), remote.size(),
                                        supported, ids.data(),    ids.size()};
  callback(&event, user);
}
}  // namespace minirtc
