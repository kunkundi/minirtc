/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-22
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NVCODEC_COMMON_H_
#define _NVCODEC_COMMON_H_

#include <cuda.h>

#include <iostream>
#include <memory>
#include <mutex>
#include <optional>

#include "NvCodecUtils.h"
#include "NvEncoderCLIOptions.h"
#include "NvEncoderCuda.h"
#include "log.h"
#include "nvcodec_api.h"
#include "media_codec.h"

namespace minirtc {

class CudaInitializer {
 public:
  static bool Init() {
    static bool initialized = []() {
      if (LoadCudaDriver() != 0) {
        return false;
      }
      CUresult res = cuInit_ld(0);
      if (res != CUDA_SUCCESS) {
        return false;
      }
      return true;
    }();
    return initialized;
  }
};

void ShowHelpAndExit(const char *szBadOption = NULL);

void ParseCommandLine(int argc, char *argv[], char *szInputFileName,
                      int &nWidth, int &nHeight, NV_ENC_BUFFER_FORMAT &eFormat,
                      char *szOutputFileName, NvEncoderInitParam &initParam,
                      int &iGpu, int &iCase, int &nFrame);

bool CheckIsCudaEncodeSupported();

bool CheckIsCudaEncodeSupported(VideoCodecType codec);
GUID NvEncoderGuid(VideoCodecType codec);
cudaVideoCodec CudaDecoderCodec(VideoCodecType codec);

bool CheckIsCudaDecodeSupported(cudaVideoCodec codec = cudaVideoCodec_H264);

}  // namespace minirtc
#endif
