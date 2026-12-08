#include "client_diagnostics.h"

#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "direct_address.h"
#include "minirtc.h"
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

std::string Read(const fs::path &path, size_t limit) {
  if (!fs::is_regular_file(fs::symlink_status(path)))
    return {};
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return {};
  std::string text(limit + 1, '\0');
  in.read(text.data(), text.size());
  if (size_t(in.gcount()) > limit)
    return {};
  text.resize(in.gcount());
  return text;
}

// Publish only complete files. First-use writers converge on one winner.
void Publish(const fs::path &target, const std::string &text, bool replace) {
  auto tmp = target.parent_path() / (Uuid() + ".tmp");
  std::error_code ec;
  std::ofstream out(tmp, std::ios::binary);
  out.write(text.data(), text.size());
  out.close();
  if (out) {
#ifdef _WIN32
    MoveFileExW(tmp.c_str(), target.c_str(),
                MOVEFILE_WRITE_THROUGH |
                    (replace ? MOVEFILE_REPLACE_EXISTING : 0));
#else
    if (replace)
      fs::rename(tmp, target, ec);
    else
      fs::create_hard_link(tmp, target, ec);
#endif
  }
  fs::remove(tmp, ec);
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
  if (!fs::exists(file))
    Publish(file, Uuid(), false);
  result.id = Read(file, 36);
  if (!ValidId(result.id))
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
    if (!ref.empty())
      report["diagnostic_ref"] = ref;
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
      text = minirtc::Read(path / "last-failure.json", 1024);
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
