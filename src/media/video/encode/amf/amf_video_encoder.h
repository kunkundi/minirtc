/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AMF_VIDEO_ENCODER_H_
#define _AMF_VIDEO_ENCODER_H_

#include "video_encoder_factory.h"

struct ID3D11Device;

namespace minirtc {

// A null device selects an AMD adapter for CPU input.
std::unique_ptr<MediaCodec> CreateAmfVideoEncoder(
    const std::shared_ptr<SystemClock>& clock, VideoCodecType codec,
    ID3D11Device* device, const MediaCodecConfig& config);

}  // namespace minirtc

#endif
