#include "web_video_limits.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <sstream>

namespace minirtc {

std::optional<WebVideoLimits> WebVideoLimits::FromHevcAnswer(
    const std::vector<std::string>& fmtps) {
  int level = 93;  // RFC 7798 defaults to Main tier, Main profile, level 3.1.
  int max_recv_level = 0;
  for (const auto& line : fmtps) {
    std::istringstream parameters(line);
    std::string item;
    while (std::getline(parameters, item, ';')) {
      item.erase(std::remove_if(item.begin(), item.end(),
                                [](char c) { return c == ' ' || c == '\t'; }),
                 item.end());
      std::transform(item.begin(), item.end(), item.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      const auto eq = item.find('=');
      if (eq == std::string::npos) continue;
      const auto key = item.substr(0, eq);
      const auto value = item.substr(eq + 1);
      if ((key == "profile-id" && value != "1") ||
          (key == "profile-space" && value != "0") ||
          (key == "tier-flag" && value != "0") ||
          (key == "tx-mode" && value != "srst"))
        return std::nullopt;
      if (key == "level-id" || key == "max-recv-level-id") {
        auto& target = key == "level-id" ? level : max_recv_level;
        const auto end = value.data() + value.size();
        auto parsed = std::from_chars(value.data(), end, target);
        if (parsed.ec != std::errc{} || parsed.ptr != end || target <= 0 ||
            target > 255)
          return std::nullopt;
      }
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
    if (entry.id == receive_level) return entry.limits;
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
  const int max_side = static_cast<int>(std::sqrt(8.0 * max_pixels));
  encoder.max_width = std::min(encoder.max_width, max_side);
  encoder.max_height = std::min(encoder.max_height, max_side);
  return FitVideoResolution(
      width, height, 0, 0, encoder,
      std::min({quality_pixels, max_pixels, pixels_per_second / fps}));
}

void WebVideoLimits::ApplyTo(MediaCodecConfig& config) const {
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
