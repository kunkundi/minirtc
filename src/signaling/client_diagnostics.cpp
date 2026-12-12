#include "client_diagnostics.h"

#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <optional>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "direct_address.h"
#include "log.h"
#include "signaling.h"
#include "signal_server_address.h"

namespace minirtc {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

std::string Hex(const unsigned char *data, size_t size) {
  constexpr char digits[] = "0123456789abcdef";
  std::string text;
  for (size_t i = 0; i < size; ++i) {
    text += digits[data[i] >> 4];
    text += digits[data[i] & 15];
  }
  return text;
}

std::string Uuid() {
  std::array<unsigned char, 16> bytes;
  if (RAND_bytes(bytes.data(), bytes.size()) != 1)
    throw std::runtime_error("random");
  bytes[6] = (bytes[6] & 15) | 0x40;
  bytes[8] = (bytes[8] & 63) | 0x80;
  auto text = Hex(bytes.data(), bytes.size());
  for (size_t index : {20, 16, 12, 8})
    text.insert(index, "-");
  return text;
}

bool ValidId(const std::string &id) {
  if (id.size() != 36 || id[14] != '4' ||
      std::string_view("89ab").find(id[19]) == std::string_view::npos)
    return false;
  for (size_t i = 0; i < id.size(); ++i) {
    bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? id[i] != '-'
             : !((id[i] >= '0' && id[i] <= '9') ||
                 (id[i] >= 'a' && id[i] <= 'f')))
      return false;
  }
  return true;
}

bool PrivateDirectory(const fs::path &path) {
  if (path.empty())
    return false;
#ifdef _WIN32
  fs::create_directories(path);
  const auto attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
#else
  fs::create_directories(path.parent_path());
  if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST)
    return false;
  struct stat info{};
  return ::lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode) &&
         info.st_uid == ::getuid() && (info.st_mode & 0077) == 0;
#endif
}

// nullopt means the file could not be safely read. Empty/oversized regular
// files return an empty string, so an I/O error never looks like a corrupt ID.
std::optional<std::string> Read(const fs::path &path, size_t limit) {
  std::string text(limit, '\0');
  size_t count = 0;
#ifdef _WIN32
  const auto file = CreateFileW(path.c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) return std::nullopt;
  BY_HANDLE_FILE_INFORMATION info{};
  bool ok = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
      !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
  if (ok && !info.nFileSizeHigh && info.nFileSizeLow <= limit) {
    DWORD read = 0;
    ok = ReadFile(file, text.data(), info.nFileSizeLow, &read, nullptr) && read == info.nFileSizeLow;
    count = read;
  }
  CloseHandle(file);
#else
  const int file = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (file < 0) return std::nullopt;
  struct stat info{};
  bool ok = fstat(file, &info) == 0 && S_ISREG(info.st_mode);
  if (ok && static_cast<uintmax_t>(info.st_size) <= limit) {
    const auto size = static_cast<size_t>(info.st_size);
    while (count < size) {
      const auto n = read(file, text.data() + count, size - count);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) { ok = false; break; }
      count += static_cast<size_t>(n);
    }
  }
  close(file);
#endif
  if (!ok) return std::nullopt;
  text.resize(count);
  return text;
}

// Lock a stable object, not the ID file that will be replaced. Only repair
// needs the lock. The kernel releases it if a writer exits mid-repair.
class RepairLock {
public:
  explicit RepairLock(const fs::path &directory) {
#ifdef _WIN32
    const auto path = directory / L".id-repair.lock";
    handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    BY_HANDLE_FILE_INFORMATION info{};
    OVERLAPPED offset{};
    locked_ = handle_ != INVALID_HANDLE_VALUE && GetFileType(handle_) == FILE_TYPE_DISK &&
        GetFileInformationByHandle(handle_, &info) && info.nNumberOfLinks == 1 &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &offset);
#else
    handle_ = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (handle_ >= 0) {
      int result;
      do { result = flock(handle_, LOCK_EX); } while (result < 0 && errno == EINTR);
      locked_ = result == 0;
    }
#endif
  }
  ~RepairLock() {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
    if (handle_ >= 0) close(handle_);
#endif
  }
  RepairLock(const RepairLock &) = delete;
  RepairLock &operator=(const RepairLock &) = delete;
  bool locked() const { return locked_; }

private:
  bool locked_ = false;
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int handle_ = -1;
#endif
};

// Publish only complete files. First-use writers converge on one winner.
bool Publish(const fs::path &target, const std::string &text, bool replace) {
  auto tmp = target.parent_path() / (Uuid() + ".tmp");
  std::error_code ec;
  std::ofstream out(tmp, std::ios::binary);
  out.write(text.data(), text.size());
  out.close();
  bool published = false;
  if (out) {
#ifdef _WIN32
    published = MoveFileExW(tmp.c_str(), target.c_str(),
                MOVEFILE_WRITE_THROUGH |
                    (replace ? MOVEFILE_REPLACE_EXISTING : 0));
#else
    if (replace)
      fs::rename(tmp, target, ec);
    else
      fs::create_hard_link(tmp, target, ec);
    published = !ec;
#endif
  }
  fs::remove(tmp, ec);
  return published;
}

std::string LoadId(const fs::path &file) {
  if (fs::symlink_status(file).type() == fs::file_type::not_found)
    Publish(file, Uuid(), false);
  auto id = Read(file, 36);
  if (!id || ValidId(*id)) return id.value_or("");

  RepairLock lock(file.parent_path());
  if (!lock.locked()) return {};
  id = Read(file, 36);
  if (!id || ValidId(*id)) return id.value_or("");

  const auto replacement = Uuid();
  if (!Publish(file, replacement, true)) return {};
  constexpr auto notice = "Reset corrupt signaling diagnostic ID";
  // A standalone report has no configured output. Keep stdout for its JSON.
  if (auto logger = get_configured_logger())
    SPDLOG_LOGGER_WARN(logger, "{}", notice);
  else
    std::fprintf(stderr, "%s\n", notice);
  return replacement;
}

std::string Field(const Json &message, const char *key, const char *alphabet) {
  auto it = message.find(key);
  if (it == message.end() || !it->is_string())
    return {};
  const auto &text = it->get_ref<const std::string &>();
  return text.size() <= 80 &&
                 text.find_first_not_of(alphabet) == std::string::npos
             ? text
             : "";
}
} // namespace

ClientDiagnostics ClientDiagnostics::Open(const char *path, const char *host,
                                          int port) {
  if (!path || !*path || !host)
    return {};
  auto address = ParseSignalServerAddress(host);
  if (!address)
    return {};
  port = address->port.value_or(port);
  if (port < 1 || port > 65535)
    return {};
  for (auto &c : address->host)
    if (c >= 'A' && c <= 'Z')
      c += 'a' - 'A';
  if (address->host.back() == '.')
    address->host.pop_back();
  if (!address->host.empty() && address->host.front() == '[') {
    asio::error_code ec;
    auto ip = asio::ip::make_address_v6(
        address->host.substr(1, address->host.size() - 2), ec);
    if (ec)
      return {};
    address->host = "[" + ip.to_string() + "]";
  }
  const auto endpoint = address->Url(port);
  unsigned char hash[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char *>(endpoint.data()),
         endpoint.size(), hash);
  ClientDiagnostics result{
      fs::u8path(path), {}, address->host + ":" + std::to_string(port)};
  if (!PrivateDirectory(result.directory))
    return {};
  const auto file = result.directory / (Hex(hash, sizeof(hash)) + ".id");
  result.id = LoadId(file);
  if (result.id.empty())
    return {};
  return result;
}

void ClientDiagnostics::Failure(const char *stage,
                                const Json &message) const noexcept {
  if (id.empty())
    return;
  try {
    constexpr auto digits = "0123456789";
    const auto code =
        Field(message, "error_code", "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
    if (code == "PASSWORD_REQUIRED")
      return; // Normal password prompt.
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char timestamp[32]{};
    std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
    Json report{
        {"diagnostic_id", id},
        {"time_utc", timestamp},
        {"server", server},
        {"stage", stage},
        {"error_code", code.empty() ? "UNKNOWN" : code},
        {"utc_unix_ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                            now.time_since_epoch())
                            .count()}};
    const auto ref = Field(message, "diagnostic_ref", "abcdef0123456789.-");
    if (!ref.empty()) {
      report["diagnostic_ref"] = ref;
      // Keep the server reference in exported transport logs even after a
      // newer failure replaces the single last-failure report.
      LOG_WARN("Signaling {} failed: error_code={} diagnostic_id={} diagnostic_ref={}",
               stage, code.empty() ? "UNKNOWN" : code, id, ref);
    }
    const auto request = Field(message, "request_id", digits);
    if (!request.empty())
      report["request_id"] = request;
    Publish(directory / "last-failure.json", report.dump(), true);
  } catch (...) {
  } // Diagnostics storage is optional.
}
} // namespace minirtc

int MiniRtcReadDiagnosticReport(const char *directory, const char *host,
                                int port, bool last_failure, char *output,
                                size_t capacity) {
  if (!directory || !*directory || !output || !capacity)
    return -1;
  output[0] = 0;
  try {
    std::string text;
    if (last_failure) {
      const auto path = std::filesystem::u8path(directory);
      if (!minirtc::PrivateDirectory(path))
        return -1;
      text = minirtc::Read(path / "last-failure.json", 1024).value_or("");
      if (text.empty())
        return -1;
    } else {
      auto info = minirtc::ClientDiagnostics::Open(directory, host, port);
      if (info.id.empty())
        return -1;
      text = nlohmann::json{{"diagnostic_id", info.id}, {"server", info.server}}
                 .dump();
    }
    if (text.size() >= capacity)
      return -1;
    std::memcpy(output, text.c_str(), text.size() + 1);
    return 0;
  } catch (...) {
    return -1;
  }
}
