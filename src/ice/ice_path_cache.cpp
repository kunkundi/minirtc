#include "ice_path_cache.h"

#include <gio/gio.h>
#include <glib/gstdio.h>

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string_view>

#include "nice/interfaces.h"

namespace minirtc {
namespace {

constexpr int64_t kDayMs = 24 * 60 * 60 * 1000;
constexpr size_t kMaxPaths = 128;
constexpr int64_t kMaxDelayMs = 30000;

// A fixed-size, best-effort cache. Never persist IPs, device IDs, remote
// ports, mapped ports, credentials, or a serialized NiceCandidate.
struct Record {
  std::string network, interface_id;
  std::string rank_key;
  unsigned index = 0;
  int type = 0;
  unsigned port = 0;
  int64_t last_success = 0;
  int64_t delay = 0;
  int reliability = 1000;
};

std::mutex history_mutex;

std::string HistoryFile(const std::string& directory) {
  const char* enabled = std::getenv("MINIRTC_ICE_PATH_HISTORY");
  if (enabled && std::string_view(enabled) != "1") return {};
  const char* root = directory.empty() ? g_get_user_cache_dir() : directory.c_str();
  if (!root || !g_path_is_absolute(root)) return {};
  gchar* path = directory.empty()
                    ? g_build_filename(root, "minirtc", "ice-paths-v1", nullptr)
                    : g_build_filename(root, "ice-paths-v1", nullptr);
  std::string file(path);
  g_free(path);
  return file;
}

std::string Digest(const std::string& bytes) {
  gchar* hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, bytes.data(),
                                              bytes.size());
  std::string result(hash);
  g_free(hash);
  return result;
}

std::string NetworkKey(const IcePathCache::Peers& peers,
                       const std::vector<std::string>& addresses) {
  std::string bytes = peers.scope + '\0' + peers.local + '\0' + peers.remote;
  for (const auto& address : addresses) bytes += '\0' + address;
  return Digest(bytes);
}

// Keep the complete IPv4 set and all non-link-local IPv6 /64 prefixes.
// Rotating temporary host bits must never authorize a local port bind.
std::string RankKey(const IcePathCache::Peers& peers,
                    const std::vector<std::string>& addresses,
                    const std::string& source) {
  if (source.empty() || peers.scope.empty() ||
      !std::binary_search(addresses.begin(), addresses.end(), source))
    return {};
  std::vector<std::string> network;
  std::string source_prefix;
  for (const auto& ip : addresses) {
    NiceAddress address{};
    if (!nice_address_set_from_string(&address, ip.c_str())) return {};
    if (nice_address_ip_version(&address) == 4) {
      network.push_back(ip);
    } else if (!nice_address_is_linklocal(&address)) {
      const auto* bytes = address.s.ip6.sin6_addr.s6_addr;
      network.emplace_back(reinterpret_cast<const char*>(bytes), 8);
      if (source == ip) source_prefix = network.back();
    }
  }
  std::sort(network.begin(), network.end());
  network.erase(std::unique(network.begin(), network.end()), network.end());
  // Preserve the IPv4 digest format. A mobile IPv6 route can change its
  // temporary address, but only within the same outgoing /64 and interface.
  if (!source_prefix.empty())
    return Digest("rank-v6/" + NetworkKey(peers, network) + source_prefix);
  return Digest("rank-v1/" + NetworkKey(peers, network) + source);
}

bool IsDigest(const std::string& text) {
  return text.size() == 64 &&
         text.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::vector<Record> Read(const std::string& file, int64_t now) {
  std::vector<Record> rows;
  if (!g_file_test(file.c_str(), G_FILE_TEST_IS_REGULAR)) return rows;
  FILE* input = g_fopen(file.c_str(), "rb");
  if (!input) return rows;
  char data[32 * 1024];
  const auto size = std::fread(data, 1, sizeof(data), input);
  const bool complete = std::feof(input) && !std::ferror(input);
  std::fclose(input);
  if (!complete) return rows;
  std::istringstream lines(std::string(data, size));
  std::string line;
  while (rows.size() < kMaxPaths && std::getline(lines, line)) {
    Record r;
    std::istringstream fields(line);
    if (!(fields >> r.network >> r.interface_id >> r.index >> r.type >> r.port >>
          r.last_success >> r.delay >> r.reliability) ||
        !IsDigest(r.network) || !IsDigest(r.interface_id) || !r.index ||
        r.type < NICE_CANDIDATE_TYPE_HOST ||
        r.type > NICE_CANDIDATE_TYPE_PEER_REFLEXIVE ||
        (r.port != 0 && r.port < 1024) || r.port > 65535 ||
        r.reliability < 0 || r.reliability > 1000 || r.delay < 0 ||
        r.delay > kMaxDelayMs || r.last_success <= 0 || r.last_success > now ||
        now - r.last_success > 30 * kDayMs)
      continue;
    if (now - r.last_success > 7 * kDayMs) r.port = 0;
    // Older rows are exact-only. Older readers ignore the optional field.
    if (!(fields >> r.rank_key) || !IsDigest(r.rank_key)) r.rank_key.clear();
    rows.push_back(std::move(r));
  }
  return rows;
}

void Write(const std::string& file, std::vector<Record>& rows) {
  gchar* dir = g_path_get_dirname(file.c_str());
  const int result = g_mkdir_with_parents(dir, 0700);
  g_free(dir);
  if (result != 0) return;
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
    return a.last_success > b.last_success;
  });
  if (rows.size() > kMaxPaths) rows.resize(kMaxPaths);
  std::ostringstream text;
  for (const auto& r : rows) {
    text << r.network << ' ' << r.interface_id << ' ' << r.index << ' '
         << r.type << ' ' << r.port << ' ' << r.last_success << ' ' << r.delay
         << ' ' << r.reliability;
    if (!r.rank_key.empty()) text << ' ' << r.rank_key;
    text << '\n';
  }
  const auto data = text.str();
  g_file_set_contents_full(file.c_str(), data.data(), data.size(),
                           G_FILE_SET_CONTENTS_CONSISTENT, 0600, nullptr);
}

}  // namespace

void IcePathHistory::ObserveRoute(const std::string& host, uint16_t port) {
  if (!port || (!route_v4_.empty() && (!kMobileIce || !route_v6_.empty())))
    return;
  GInetAddress* ip = g_inet_address_new_from_string(host.c_str());
  if (!ip) return;
  const auto family = g_inet_address_get_family(ip);
  const bool ipv6 = family == G_SOCKET_FAMILY_IPV6;
  auto& source = ipv6 ? route_v6_ : route_v4_;
  const bool allowed = !ipv6 || (kMobileIce && !g_inet_address_get_is_link_local(ip));
  if (allowed && source.empty() &&
      !g_inet_address_get_is_any(ip) && !g_inet_address_get_is_multicast(ip)) {
    GSocket* socket = g_socket_new(family, G_SOCKET_TYPE_DATAGRAM,
                                  G_SOCKET_PROTOCOL_UDP, nullptr);
    if (socket) {
      GSocketAddress* endpoint = g_inet_socket_address_new(ip, port);
      // UDP connect selects the source locally. No DNS or STUN transaction.
      if (g_socket_connect(socket, endpoint, nullptr, nullptr)) {
        GSocketAddress* local = g_socket_get_local_address(socket, nullptr);
        if (local) {
          auto* address =
              g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(local));
          gchar* text = g_inet_address_to_string(address);
          if (text) source = text;
          g_free(text);
          g_object_unref(local);
        }
      }
      g_object_unref(endpoint);
      g_object_unref(socket);
    }
  }
  g_object_unref(ip);
}

std::optional<NiceDirectPath> IcePathHistory::Lookup(
    const IcePathCache::Peers& peers, uint64_t epoch, int64_t now_ms) {
  const auto file = HistoryFile(peers.cache_directory);
  if (file.empty()) return std::nullopt;
  const auto addresses = IcePathCache::Shared().Network(epoch);
  if (addresses.empty()) return std::nullopt;
  const auto key = NetworkKey(peers, addresses);
  const auto rank_v4 = RankKey(peers, addresses, route_v4_);
  const auto rank_v6 = RankKey(peers, addresses, route_v6_);
  std::vector<Record> rows;
  {
    std::lock_guard<std::mutex> lock(history_mutex);
    rows = Read(file, now_ms);
  }
  std::optional<NiceDirectPath> best;
  bool exact_match = false;
  double high_score = 0;
  for (const auto& r : rows) {
    const bool exact = r.network == key;
    if (r.reliability < 500 || (!exact && exact_match)) continue;
    const bool rotated_v6 = !exact && !rank_v6.empty() && rank_v6 == r.rank_key;
    if (!exact && !rotated_v6 && (rank_v4.empty() || rank_v4 != r.rank_key))
      continue;
    // Give recent, responsive paths a preference without excluding any
    // other candidate from the current ICE checklist.
    const double days = double(now_ms - r.last_success) / kDayMs;
    const double score = r.reliability / ((1 + days / 7) * (100 + r.delay));
    if (exact == exact_match && score <= high_score) continue;
    for (const auto& address : addresses) {
      // For a rotated IPv6 address the old interface digest cannot match.
      // Only consider today's route-selected source, never the old endpoint.
      if (!exact && address != (rotated_v6 ? route_v6_ : route_v4_)) continue;
      if (!rotated_v6 && Digest(r.network + address) != r.interface_id) continue;
      NiceDirectPath path{};
      if (!nice_address_set_from_string(&path.base, address.c_str()) ||
          nice_interfaces_get_if_index_by_addr(&path.base) != r.index)
        continue;
      nice_address_set_port(&path.base, exact ? r.port : 0);
      path.remote_type = static_cast<NiceCandidateType>(r.type);
      exact_match = exact;
      hinted_network_ = r.network;
      hinted_interface_ = r.interface_id;
      hinted_type_ = path.remote_type;
      high_score = score;
      best = path;
      break;
    }
  }
  return best;
}

void IcePathHistory::Finish(const IcePathCache::Peers& peers, uint64_t epoch,
                            const std::optional<IcePathCache::Entry>& direct,
                            bool tried_hint, int64_t now_ms,
                            bool checkpoint) const {
  const auto file = HistoryFile(peers.cache_directory);
  if (file.empty() || (!direct && (!tried_hint || hinted_interface_.empty())))
    return;
  const auto addresses = IcePathCache::Shared().Network(epoch);
  if (addresses.empty()) return;
  const auto key = NetworkKey(peers, addresses);
  std::string successful;
  std::string rank_key;
  if (direct) {
    char ip[NICE_ADDRESS_STRING_LEN] = {};
    nice_address_to_string(&direct->path.base, ip);
    successful = Digest(key + ip);
    if (route_v4_ == ip || route_v6_ == ip)
      rank_key = RankKey(peers, addresses, ip);
  }
  std::lock_guard<std::mutex> lock(history_mutex);
  auto rows = Read(file, now_ms);
  Record* matched = nullptr;
  for (auto& r : rows) {
    if (direct && r.network == key && r.interface_id == successful &&
        r.type == direct->path.remote_type)
      matched = &r;
    else if (tried_hint && r.network == hinted_network_ &&
             r.interface_id == hinted_interface_ && r.type == hinted_type_ &&
             !(direct && !rank_key.empty() && rank_key == r.rank_key &&
               r.type == direct->path.remote_type))
      r.reliability = 3 * r.reliability / 4;
  }
  if (direct) {
    const auto delay = std::clamp<int64_t>(direct->connected_ms, 0, kMaxDelayMs);
    if (!matched) {
      rows.emplace_back();
      matched = &rows.back();
      matched->network = key;
      matched->interface_id = successful;
      matched->type = direct->path.remote_type;
      matched->delay = delay;
    }
    if (matched->last_success > direct->last_used_ms) return;
    const unsigned port = nice_address_get_port(&direct->path.base);
    matched->index = direct->interface_index;
    matched->rank_key = rank_key;
    matched->port = port >= 1024 ? port : 0;
    matched->last_success = direct->last_used_ms;
    // Only the final update counts towards the session's performance.
    if (!checkpoint) {
      matched->delay = (3 * matched->delay + delay) / 4;
      matched->reliability = (3 * matched->reliability + 1000) / 4;
    }
  }
  Write(file, rows);
}

}  // namespace minirtc
