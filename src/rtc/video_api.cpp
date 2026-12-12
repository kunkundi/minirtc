#include "minirtc.h"

#include "resolution_adapter/video_bitrate.h"

MiniRtcVideoBitrateEstimate MiniRtcEstimateVideoBitrate(
    MiniRtcVideoContentType content_type, MiniRtcVideoQuality quality,
    int width, int height, int frame_rate) {
  if (static_cast<unsigned>(quality) > MiniRtcVideoQualityHigh ||
      width < 0 || height < 0 || (width == 0) != (height == 0) || frame_rate <= 0)
    return {};

  const int pixels = minirtc::video_bitrate::EffectivePixels(quality, width, height);
  switch (content_type) {
    case MiniRtcVideoContentTypeScreenContent:
      return minirtc::video_bitrate::ScreenRates(pixels, frame_rate);
    case MiniRtcVideoContentTypeRealtimeVideo:
      return {minirtc::video_bitrate::RealtimeRate(pixels), 0};
    default:
      return {};
  }
}
