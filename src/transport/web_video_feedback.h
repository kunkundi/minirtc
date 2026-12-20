/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-17
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WEB_VIDEO_FEEDBACK_H_
#define _WEB_VIDEO_FEEDBACK_H_

#include <cstdint>
#include <string>

#include "rtc/description.hpp"

namespace minirtc {

struct WebVideoFeedback {
  static constexpr uint8_t kAbsSendTimeId = 3;
  bool abs_send_time = true;
  bool nack = true;
  uint32_t rtx_ssrc = 0;
  uint8_t rtx_pt = 0;

  static void Offer(::rtc::Description::Video& video, uint32_t media_ssrc,
                    uint32_t rtx_ssrc, const std::string& cname,
                    const std::string& msid);
  static WebVideoFeedback Negotiate(const ::rtc::Description::Media& offer,
                                    const ::rtc::Description::Media& answer,
                                    int media_pt, uint32_t rtx_ssrc);
};

}  // namespace minirtc

#endif
