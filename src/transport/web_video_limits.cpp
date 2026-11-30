#include "web_video_limits.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <sstream>

namespace minirtc {

namespace {
std::vector<std::pair<std::string, std::string>> FormatParameters(
    const std::vector<std::string>& fmtps) {
  std::vector<std::pair<std::string, std::string>> parameters;
  for (const auto& line : fmtps) {
    std::istringstream input(line);
    std::string item;
    while (std::getline(input, item, ';')) {
      item.erase(std::remove_if(item.begin(), item.end(),
                                [](char c) { return c == ' ' || c == '\t'; }),
                 item.end());
      std::transform(item.begin(), item.end(), item.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      const auto eq = item.find('=');
      if (eq == std::string::npos) continue;
      parameters.emplace_back(item.substr(0, eq), item.substr(eq + 1));
    }
  }
  return parameters;
}

bool ReadInteger(const std::string& value, int max, int& target) {
  const auto end = value.data() + value.size();
  const auto parsed = std::from_chars(value.data(), end, target);
  return parsed.ec == std::errc{} && parsed.ptr == end && target >= 0 &&
         target <= max;
}
}  // namespace

std::optional<WebVideoLimits> WebVideoLimits::FromAv1Answer(
    const std::vector<std::string>& fmtps) {
  int level_idx = 5;  // AV1 RTP defaults to Main profile, level 3.1, Main tier.
  for (const auto& [key, value] : FormatParameters(fmtps)) {
    int capability;
    if ((key == "profile" && !ReadInteger(value, 2, capability)) ||
        (key == "tier" && !ReadInteger(value, 1, capability)) ||
        (key == "level-idx" && !ReadInteger(value, 31, level_idx)))
      return std::nullopt;
  }
  if (level_idx > 23 && level_idx != 31) return std::nullopt;  // Reserved.
  // Annex A Main-tier limits. Use the highest defined level we can send
  // within the receiver's capability, up to level 5.2.
  static constexpr struct {
    int index;
    WebVideoLimits limits;
  } levels[] = {
      {14, {8912896, 1069547520, 60000000, {8192, 4352}, 52}},
      {13, {8912896, 534773760, 40000000, {8192, 4352}, 51}},
      {12, {8912896, 267386880, 30000000, {8192, 4352}, 50}},
      {9, {2359296, 141557760, 20000000, {6144, 3456}, 41}},
      {8, {2359296, 70778880, 12000000, {6144, 3456}, 40}},
      {5, {1065024, 31950720, 10000000, {5504, 3096}, 31}},
      {4, {665856, 19975680, 6000000, {4352, 2448}, 30}},
      {1, {278784, 8363520, 3000000, {2816, 1584}, 21}},
      {0, {147456, 4423680, 1500000, {2048, 1152}, 20}},
  };
  for (const auto& entry : levels)
    if (entry.index <= level_idx) return entry.limits;
  return std::nullopt;
}

std::optional<WebVideoLimits> WebVideoLimits::FromHevcAnswer(
    const std::vector<std::string>& fmtps) {
  int level = 93;  // RFC 7798 defaults to Main tier, Main profile, level 3.1.
  int max_recv_level = 0;
  for (const auto& [key, value] : FormatParameters(fmtps)) {
    if ((key == "profile-id" && value != "1") ||
        (key == "profile-space" && value != "0") ||
        (key == "tier-flag" && value != "0") ||
        (key == "tx-mode" && value != "srst"))
      return std::nullopt;
    if (key == "level-id" || key == "max-recv-level-id") {
      auto& target = key == "level-id" ? level : max_recv_level;
      if (!ReadInteger(value, 255, target) || target == 0) return std::nullopt;
    }
  }
  // H.265 Annex A, Main tier, up to the level 5.1 advertised in our offer.
  static constexpr struct {
    int id;
    WebVideoLimits limits;
  } levels[] = {
      {30, {36864, 552960, 128000}},
      {60, {122880, 3686400, 1500000}},
      {63, {245760, 7372800, 3000000}},
      {90, {552960, 16588800, 6000000}},
      {93, {983040, 33177600, 10000000}},
      {120, {2228224, 66846720, 12000000}},
      {123, {2228224, 133693440, 20000000}},
      {150, {8912896, 267386880, 25000000}},
      {153, {8912896, 534773760, 40000000}},
  };
  const int receive_level = std::min(153, std::max(level, max_recv_level));
  for (const auto& entry : levels)
    if (entry.id == receive_level) {
      auto limits = entry.limits;
      const int max_side = static_cast<int>(std::sqrt(8.0 * limits.max_pixels));
      limits.dimensions = {max_side, max_side};
      return limits;
    }
  return std::nullopt;
}

int WebVideoLimits::FrameRate(int fps, int width, int height,
                              bool maintain_resolution) const {
  if (!maintain_resolution || max_pixels == std::numeric_limits<int>::max())
    return fps;
  const int pixels = static_cast<int>(
      std::clamp<int64_t>(int64_t(width) * height, 1, max_pixels));
  return std::clamp(pixels_per_second / pixels, 1, fps);
}

std::pair<int, int> WebVideoLimits::Resolution(int width, int height, int fps,
                                               VideoResolutionLimits encoder,
                                               int quality_pixels) const {
  encoder.max_width = std::min(encoder.max_width, dimensions.max_width);
  encoder.max_height = std::min(encoder.max_height, dimensions.max_height);
  return FitVideoResolution(
      width, height, 0, 0, encoder,
      std::min({quality_pixels, max_pixels, pixels_per_second / fps}));
}

void WebVideoLimits::ApplyTo(MediaCodecConfig& config) const {
  if (av1_level) config.av1_level = {av1_level, pixels_per_second};
  config.max_frame_rate =
      FrameRate(config.max_frame_rate, config.init_width, config.init_height,
                config.video_degradation_preference ==
                    MiniRtcVideoDegradationPreference::MaintainResolution);
  const auto size = Resolution(config.init_width, config.init_height,
                               config.max_frame_rate, {}, kMaxVideoPixels);
  config.init_width = size.first;
  config.init_height = size.second;
  config.max_bitrate = std::min(config.max_bitrate, max_bitrate);
  config.init_bitrate = std::min(config.init_bitrate, max_bitrate);
  config.average_bitrate = std::min(config.average_bitrate, max_bitrate);
}

}  // namespace minirtc
