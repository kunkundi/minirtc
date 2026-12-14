#include "ice_path_cache.h"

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
  for (const auto& r : rows)
    text << r.network << ' ' << r.interface_id << ' ' << r.index << ' '
         << r.type << ' ' << r.port << ' ' << r.last_success << ' ' << r.delay
         << ' ' << r.reliability << '\n';
  const auto data = text.str();
  g_file_set_contents_full(file.c_str(), data.data(), data.size(),
                           G_FILE_SET_CONTENTS_CONSISTENT, 0600, nullptr);
}

}  // namespace

std::optional<NiceDirectPath> IcePathHistory::Lookup(
    const IcePathCache::Peers& peers, uint64_t epoch, int64_t now_ms) {
  const auto file = HistoryFile(peers.cache_directory);
  if (file.empty()) return std::nullopt;
  const auto addresses = IcePathCache::Shared().Network(epoch);
  if (addresses.empty()) return std::nullopt;
  const auto key = NetworkKey(peers, addresses);
  std::vector<Record> rows;
  {
    std::lock_guard<std::mutex> lock(history_mutex);
    rows = Read(file, now_ms);
  }
  std::optional<NiceDirectPath> best;
  double high_score = 0;
  for (const auto& r : rows) {
    if (r.network != key || r.reliability < 500) continue;
    // Give recent, responsive paths a preference without excluding any
    // other candidate from the current ICE checklist.
    const double days = double(now_ms - r.last_success) / kDayMs;
    const double score = r.reliability / ((1 + days / 7) * (100 + r.delay));
    if (score <= high_score) continue;
    for (const auto& address : addresses) {
      if (Digest(key + address) != r.interface_id) continue;
      NiceDirectPath path{};
      if (!nice_address_set_from_string(&path.base, address.c_str()) ||
          nice_interfaces_get_if_index_by_addr(&path.base) != r.index)
        continue;
      nice_address_set_port(&path.base, r.port);
      path.remote_type = static_cast<NiceCandidateType>(r.type);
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
                            bool tried_hint, int64_t now_ms) {
  const auto file = HistoryFile(peers.cache_directory);
  if (file.empty() || (!direct && (!tried_hint || hinted_interface_.empty())))
    return;
  const auto addresses = IcePathCache::Shared().Network(epoch);
  if (addresses.empty()) return;
  const auto key = NetworkKey(peers, addresses);
  std::string successful;
  if (direct) {
    char ip[NICE_ADDRESS_STRING_LEN] = {};
    nice_address_to_string(&direct->path.base, ip);
    successful = Digest(key + ip);
  }
  std::lock_guard<std::mutex> lock(history_mutex);
  auto rows = Read(file, now_ms);
  Record* matched = nullptr;
  for (auto& r : rows) {
    if (r.network != key) continue;
    if (direct && r.interface_id == successful && r.type == direct->path.remote_type)
      matched = &r;
    else if (tried_hint && r.interface_id == hinted_interface_ &&
             r.type == hinted_type_)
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
    const unsigned port = nice_address_get_port(&direct->path.base);
    matched->index = direct->interface_index;
    matched->port = port >= 1024 ? port : 0;
    matched->last_success = direct->last_used_ms;
    matched->delay = (3 * matched->delay + delay) / 4;
    matched->reliability = (3 * matched->reliability + 1000) / 4;
  }
  Write(file, rows);
}

}  // namespace minirtc
