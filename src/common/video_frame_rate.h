/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-30
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_FRAME_RATE_H_
#define _VIDEO_FRAME_RATE_H_

namespace minirtc {

inline constexpr int kMaxVideoFrameRate = 144;

inline constexpr bool IsVideoFrameRate(int fps) {
  return fps == 30 || fps == 60 || fps == 120 || fps == kMaxVideoFrameRate;
}

// A negotiated DeskHub preview can run the encoder itself at 15 FPS.
inline constexpr bool IsLiveVideoFrameRate(int fps) {
  return fps == 15 || IsVideoFrameRate(fps);
}

inline constexpr int NormalizeVideoFrameRate(int fps) {
  return IsVideoFrameRate(fps) ? fps : 60;
}

}  // namespace minirtc

#endif
