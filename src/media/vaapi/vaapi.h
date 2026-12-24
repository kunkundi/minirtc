/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VAAPI_H_
#define _VAAPI_H_

#include "media_codec.h"

namespace minirtc::vaapi {

bool Supported(VideoCodecType codec, bool encode);
std::unique_ptr<MediaCodec> Encoder(std::shared_ptr<SystemClock> clock,
                                    VideoCodecType codec);
std::unique_ptr<MediaCodec> Decoder(std::shared_ptr<SystemClock> clock,
                                    VideoCodecType codec, bool native_output);

}  // namespace minirtc::vaapi

#endif
