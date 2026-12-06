#include "minirtc.h"
#include "direct_address.h"
#include "signal_server_address.h"

#include <cstring>

int MiniRtcParseSignalServerAddress(const char* input, size_t input_size,
                                   MiniRtcSignalServerAddress* output) {
  if (!input || !output) return -1;
  try {
    const auto parsed = minirtc::ParseSignalServerAddress({input, input_size});
    if (!parsed) return -1;
    MiniRtcSignalServerAddress result{};
    if (parsed->host.size() >= sizeof(result.host) || parsed->target.size() >= sizeof(result.target)) return -1;
    std::memcpy(result.host, parsed->host.data(), parsed->host.size());
    std::memcpy(result.target, parsed->target.data(), parsed->target.size());
    result.port = parsed->port.value_or(0);
    *output = result;
    return 0;
  } catch (...) { return -1; }
}

int MiniRtcNormalizeSignalingProxy(const char* input, size_t input_size,
                                   char* output, size_t output_capacity) {
  if (!input || !output || !output_capacity) return -1;
  try {
    std::string_view authority(input, input_size);
    const auto start = authority.find_first_not_of(" \t");
    if (start == std::string_view::npos) {
      output[0] = '\0';
      return 0;
    }
    std::string text(authority.substr(start, authority.find_last_not_of(" \t") - start + 1));
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    authority = text;
    constexpr std::string_view scheme = "http://";
    const bool has_scheme = authority.substr(0, scheme.size()) == scheme;
    if (has_scheme) {
      authority.remove_prefix(scheme.size());
      if (!authority.empty() && authority.back() == '/') authority.remove_suffix(1);
    }
    if (authority.find_first_of("/?@#\\ \t\r\n") != std::string_view::npos) return -1;
    const auto parsed = minirtc::ParseSignalServerAddress(authority);
    if (!parsed || (!has_scheme && !parsed->port)) return -1;
    std::string host = parsed->host;
    if (host.front() == '[') {
      asio::error_code error;
      const auto ip = asio::ip::make_address_v6(host.substr(1, host.size() - 2), error);
      if (error) return -1;
      host = "[" + ip.to_string() + "]";
    }
    const auto url = "http://" + host + ":" + std::to_string(parsed->port.value_or(80));
    if (url.size() >= output_capacity) return -1;
    std::memcpy(output, url.c_str(), url.size() + 1);
    return 0;
  } catch (...) { return -1; }
}

int MiniRtcNormalizeDirectAddress(const char* input, size_t input_size,
                                 char* output, size_t output_capacity) {
  if (!input || !output) return -1;
  try {
    const auto parsed = minirtc::ParseDirectAddress({input, input_size});
    if (!parsed) return -1;
    const auto text = minirtc::DirectAddressString(*parsed);
    if (text.size() >= output_capacity) return -1;
    std::memcpy(output, text.c_str(), text.size() + 1);
    return 0;
  } catch (...) { return -1; }
}
int MiniRtcIsDirectAddressPair(const char* local, size_t local_size,
                              const char* remote, size_t remote_size) {
  if (!local || !remote) return 0;
  try { return minirtc::IsDirectAddressPair({local, local_size}, {remote, remote_size}) ? 1 : 0; }
  catch (...) { return 0; }
}
