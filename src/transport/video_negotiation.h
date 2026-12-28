/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-28
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_NEGOTIATION_H_
#define _VIDEO_NEGOTIATION_H_

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minirtc_types.h"

namespace minirtc {
class SignalSender;
class TaskQueue;
class VideoNegotiation;

struct VideoStreamBinding {
  uint32_t ssrc = 0;
  uint32_t rtx = 0;
  std::string mid;
  bool operator==(const VideoStreamBinding& other) const {
    return ssrc == other.ssrc && rtx == other.rtx && mid == other.mid;
  }
};
using VideoManifest = std::map<std::string, VideoStreamBinding>;

// Connection notifications may wait behind an earlier callback. Own all
// stream names until the application has received this snapshot.
struct VideoUpdateEvent {
  MiniRtcRenegotiationStatus status;
  bool supported = false;
  std::vector<std::string> stream_ids;
  void Deliver(const std::string& remote, MiniRtcOnRenegotiation callback, void* user) const;
};

struct VideoUpdateCallbacks {
  std::function<bool()> signaling_ready;
  std::function<void(VideoNegotiation&, VideoUpdateEvent)> notify;
};

// Failure reasons are used by signaling and diagnostic logs.
enum class VideoUpdateError {
  Ok,
  Invalid,
  Unsupported,
  Limit,
  ResourceUnavailable,
  SsrcConflict,
  QueueFull,
  Timeout,
  VersionConflict
};

using VideoSignal = std::function<int(const nlohmann::json&)>;
VideoSignal MakeVideoSignal(std::weak_ptr<SignalSender> sender, std::string transmission,
                            std::string local, std::string remote, std::string ufrag);

class VideoNegotiation : public std::enable_shared_from_this<VideoNegotiation> {
 public:
  struct Backend {
    std::function<VideoUpdateError(VideoManifest&, bool sending)> prepare;
    std::function<void(bool sending, bool commit)> finish;
    VideoSignal send;
    std::function<nlohmann::json(uint64_t, VideoManifest&)> web_offer;
    std::function<bool(const std::string&, VideoManifest&)> web_answer;
  };
  VideoNegotiation(std::shared_ptr<VideoUpdateCallbacks>, Backend);
  ~VideoNegotiation();
  int Edit(std::string_view name, bool add);
  int Renegotiate();
  bool Start(VideoManifest local, VideoManifest remote, bool send, bool receive);
  void Close();
  void Receive(const nlohmann::json& message);

 private:
  using Names = std::set<std::string>;
  struct PendingOffer {
    uint64_t tx;
    VideoManifest streams;
    nlohmann::json message;
    bool sent = false;
    bool recovering = false;
  };
  bool IsPending(uint64_t tx);
  bool SignalingReady() const;
  void Begin();
  void Retry(uint64_t tx, unsigned attempt);
  void Process(nlohmann::json& message);
  void Complete(VideoUpdateError error, VideoManifest* accepted = nullptr);
  void Notify(MiniRtcRenegotiationStatus status);

  const std::shared_ptr<VideoUpdateCallbacks> callbacks_;
  const Backend backend_;
  std::unique_ptr<TaskQueue> queue_;
  std::atomic<bool> closed_{false};
  std::atomic<unsigned> queued_{0};
  bool started_ = false;
  bool can_send_ = false;
  bool can_receive_ = false;

  // Application edits only inspect stream keys. Those keys are frozen until
  // Complete commits the offer under mutex_. Only the worker edits bindings.
  std::mutex mutex_;
  Names desired_, retired_;
  // An unanswered offer may have been applied remotely. Keep only the IDs
  // whose old receive channels may have disappeared, never the reservations.
  std::optional<Names> unconfirmed_removals_;
  VideoManifest outgoing_;
  std::optional<PendingOffer> pending_;
  uint64_t next_ = 0;

  // Serialized by queue_. Never wait for a network answer on this queue.
  VideoManifest incoming_;
  uint64_t sent_revision_ = 0;
  uint64_t received_revision_ = 0;
  uint64_t received_base_ = 0;
  uint64_t received_tx_ = 0;
  nlohmann::json last_offer_, last_answer_;
  // Last sender-confirmed revision containing each ID. Unacknowledged
  // additions can be rolled back without retiring their logical names.
  std::map<std::string, uint64_t> remote_confirmed_at_;
};
}  // namespace minirtc

#endif
