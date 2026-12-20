#include "web_video_feedback.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include "rtp_defines.h"

namespace minirtc {
namespace {

constexpr char kAbsSendTimeUri[] =
    "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time";

std::string_view Trim(std::string_view value) {
  const auto start = value.find_first_not_of(" \t");
  if (start == std::string_view::npos) return {};
  return value.substr(start, value.find_last_not_of(" \t") - start + 1);
}

bool MatchesRtx(const ::rtc::Description::Media& media, int pt, int media_pt) {
  if (!media.hasPayloadType(pt)) return false;
  const auto* map = media.rtpMap(pt);
  if (!map || map->clockRate != 90000) return false;
  auto lower = [](unsigned char c) { return std::tolower(c); };
  auto format = map->format;
  std::transform(format.begin(), format.end(), format.begin(), lower);
  if (format != "rtx") return false;
  bool matched = false;
  for (const auto& line : map->fmtps) {
    std::istringstream input(line);
    std::string item;
    while (std::getline(input, item, ';')) {
      const auto separator = item.find('=');
      if (separator == std::string::npos) continue;
      std::transform(item.begin(), item.begin() + separator, item.begin(),
                     lower);
      const std::string_view parameter(item);
      if (Trim(parameter.substr(0, separator)) != "apt") continue;
      if (matched ||
          Trim(parameter.substr(separator + 1)) != std::to_string(media_pt))
        return false;
      matched = true;
    }
  }
  return matched;
}

}  // namespace

void WebVideoFeedback::Offer(::rtc::Description::Video& video,
                             uint32_t media_ssrc, uint32_t rtx_ssrc,
                             const std::string& cname,
                             const std::string& msid) {
  video.addExtMap({kAbsSendTimeId, kAbsSendTimeUri});
  for (int pt : video.payloadTypes()) {
    const int rtx =
        pt == rtp::AV1 ? rtp::SECONDARY_RTX : rtp::VideoRtxPayloadType(pt);
    video.addRtxCodec(rtx, pt, 90000);
  }
  video.addSSRC(media_ssrc, cname, msid, cname);
  video.addSSRC(rtx_ssrc, cname);
  // addSSRC with an msid would emit the media-level msid line a second time.
  video.addAttribute("ssrc:" + std::to_string(rtx_ssrc) + " msid:" + msid +
                     " " + cname);
  video.addAttribute("ssrc-group:FID " + std::to_string(media_ssrc) + " " +
                     std::to_string(rtx_ssrc));
}

WebVideoFeedback WebVideoFeedback::Negotiate(
    const ::rtc::Description::Media& offer,
    const ::rtc::Description::Media& answer, int media_pt, uint32_t rtx_ssrc) {
  using Direction = ::rtc::Description::Direction;
  WebVideoFeedback result{false, false};
  if (!answer.hasPayloadType(media_pt) || !offer.hasPayloadType(media_pt))
    return result;
  // libdatachannel throws when an optional extension is absent.
  try {
    const auto* ext = answer.extMap(kAbsSendTimeId);
    result.abs_send_time = ext && ext->uri == kAbsSendTimeUri &&
                           ext->direction != Direction::Inactive &&
                           ext->direction != Direction::SendOnly;
  } catch (const std::invalid_argument&) {
    result.abs_send_time = false;
  }
  const auto& feedback = answer.rtpMap(media_pt)->rtcpFbs;
  result.nack =
      std::find(feedback.begin(), feedback.end(), "nack") != feedback.end();
  if (!result.nack || !rtx_ssrc || !offer.hasSSRC(rtx_ssrc)) return result;
  for (int pt : offer.payloadTypes()) {
    if (MatchesRtx(offer, pt, media_pt) && MatchesRtx(answer, pt, media_pt)) {
      result.rtx_ssrc = rtx_ssrc;
      result.rtx_pt = static_cast<uint8_t>(pt);
      break;
    }
  }
  return result;
}

}  // namespace minirtc
