/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-14
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ICE_PATH_CACHE_H_
#define _ICE_PATH_CACHE_H_

#include <algorithm>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "nice/punch.h"

namespace minirtc {

#if defined(MINIRTC_IOS) || defined(__ANDROID__) || defined(__OHOS__)
inline constexpr bool kMobileIce = true;
#else
inline constexpr bool kMobileIce = false;
#endif

// One authenticated UDP path per local/remote identity. No sockets, ICE
// credentials or SDP survive the session. A hint can never select a pair.
class IcePathCache {
 public:
  struct Peers {
    std::string local, remote, scope, cache_directory;
    bool operator<(const Peers& other) const {
      return std::tie(local, remote, scope, cache_directory) <
             std::tie(other.local, other.remote, other.scope, other.cache_directory);
    }
  };
  struct Entry {
    NiceDirectPath path;
    unsigned interface_index;
    int64_t connected_ms;
    int64_t last_used_ms;
  };

  static IcePathCache& Shared() {
    static IcePathCache cache;
    return cache;
  }

  // Reuse the address list already collected by ICE. A connection closing
  // on a previous network must not repopulate the new network's cache.
  uint64_t ObserveNetwork(std::vector<std::string> addresses) {
    std::sort(addresses.begin(), addresses.end());
    std::lock_guard<std::mutex> lock(mutex_);
    if (addresses != addresses_) {
      addresses_ = std::move(addresses);
      entries_.clear();
      ++epoch_;
    }
    return addresses_.empty() ? 0 : epoch_;
  }

  static NicePathPreference Preference(int64_t age_ms) {
    if (age_ms < 0 || age_ms > kLifetimeMs) return NICE_PATH_NONE;
    if (age_ms <= 30000) return NICE_PATH_RECENT;
    if (age_ms <= 5 * 60 * 1000) return NICE_PATH_REUSE;
    return NICE_PATH_RANK;
  }

  std::vector<std::string> Network(uint64_t epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!epoch || epoch != epoch_) return {};
    return addresses_;
  }

  std::optional<Entry> Lookup(const Peers& peers, uint64_t epoch, int64_t now) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!epoch || epoch != epoch_) return std::nullopt;
    Prune(now);
    auto it = entries_.find(peers);
    if (it == entries_.end() || now < it->second.last_used_ms)
      return std::nullopt;
    return it->second;
  }

  void Store(const Peers& peers, uint64_t epoch, const Entry& entry) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!epoch || epoch != epoch_ || !entry.interface_index ||
        peers.local.empty() || peers.remote.empty())
      return;
    Prune(entry.last_used_ms);
    entries_[peers] = entry;
    if (entries_.size() > kCapacity) {
      entries_.erase(std::min_element(
          entries_.begin(), entries_.end(), [](const auto& a, const auto& b) {
            return a.second.last_used_ms < b.second.last_used_ms;
          }));
    }
  }

  void Forget(const Peers& peers, uint64_t epoch, int64_t started_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!epoch || epoch != epoch_) return;
    auto it = entries_.find(peers);
    if (it != entries_.end() && it->second.last_used_ms <= started_ms)
      entries_.erase(it);
  }

 private:
  static constexpr int64_t kLifetimeMs = 30 * 60 * 1000;
  static constexpr size_t kCapacity = 128;

  void Prune(int64_t now) {
    for (auto it = entries_.begin(); it != entries_.end();) {
      // Concurrent sessions can acquire the lock in a different order
      // from their timestamps. Never evict a newer session on that basis.
      if (now - it->second.last_used_ms > kLifetimeMs)
        it = entries_.erase(it);
      else
        ++it;
    }
  }

  std::mutex mutex_;
  uint64_t epoch_ = 0;
  std::vector<std::string> addresses_;
  std::map<Peers, Entry> entries_;
};

// Long-lived hints contain no remote endpoint. Match a hashed interface
// against the current network before considering a local bind or check.
class IcePathHistory {
 public:
  // A route lookup on an already resolved service address, without sending.
  void ObserveRoute(const std::string& host, uint16_t port);
  std::optional<NiceDirectPath> Lookup(const IcePathCache::Peers& peers,
                                       uint64_t epoch, int64_t now_ms);
  void Finish(const IcePathCache::Peers& peers, uint64_t epoch,
              const std::optional<IcePathCache::Entry>& direct,
              bool tried_hint, int64_t now_ms,
              bool checkpoint = false) const;

 private:
  std::string route_v4_;
  std::string route_v6_;
  std::string hinted_network_;
  std::string hinted_interface_;
  NiceCandidateType hinted_type_ = NICE_CANDIDATE_TYPE_HOST;
};

}  // namespace minirtc

#endif
