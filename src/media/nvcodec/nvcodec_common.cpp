#include "nvcodec_common.h"

#ifdef _WIN32
#include "nv_encoder_d3d11.h"
#endif

namespace minirtc {

void ShowHelpAndExit(const char *szBadOption) {
  std::ostringstream oss;
  bool bThrowError = false;
  if (szBadOption) {
    oss << "Error parsing \"" << szBadOption << "\"" << std::endl;
    bThrowError = true;
  }
  oss << "Options:" << std::endl
      << "-i           Input file path" << std::endl
      << "-o           Output file path" << std::endl
      << "-s           Input resolution in this form: WxH" << std::endl
      << "-if          Input format: iyuv nv12" << std::endl
      << "-gpu         Ordinal of GPU to use" << std::endl
      << "-case        0: Encode frames with dynamic bitrate change"
      << std::endl
      << "             1: Encode frames with dynamic resolution change"
      << std::endl;
  oss << NvEncoderInitParam("", nullptr, true).GetHelpMessage() << std::endl;
  if (bThrowError) {
    throw std::invalid_argument(oss.str());
  } else {
    std::cout << oss.str();
    exit(0);
  }
}

void ParseCommandLine(int argc, char *argv[], char *szInputFileName,
                      int &nWidth, int &nHeight, NV_ENC_BUFFER_FORMAT &eFormat,
                      char *szOutputFileName, NvEncoderInitParam &initParam,
                      int &iGpu, int &iCase, int &nFrame) {
  std::ostringstream oss;
  int i;
  for (i = 1; i < argc; i++) {
    if (!_stricmp(argv[i], "-h")) {
      ShowHelpAndExit();
    }
    if (!_stricmp(argv[i], "-i")) {
      if (++i == argc) {
        ShowHelpAndExit("-i");
      }
      sprintf(szInputFileName, "%s", argv[i]);
      continue;
    }
    if (!_stricmp(argv[i], "-o")) {
      if (++i == argc) {
        ShowHelpAndExit("-o");
      }
      sprintf(szOutputFileName, "%s", argv[i]);
      continue;
    }
    if (!_stricmp(argv[i], "-s")) {
      if (++i == argc || 2 != sscanf(argv[i], "%dx%d", &nWidth, &nHeight)) {
        ShowHelpAndExit("-s");
      }
      continue;
    }

    std::vector<std::string> vszFileFormatName = {"iyuv", "nv12"};

    NV_ENC_BUFFER_FORMAT aFormat[] = {
        NV_ENC_BUFFER_FORMAT_IYUV,
        NV_ENC_BUFFER_FORMAT_NV12,
    };

    if (!_stricmp(argv[i], "-if")) {
      if (++i == argc) {
        ShowHelpAndExit("-if");
      }
      auto it = std::find(vszFileFormatName.begin(), vszFileFormatName.end(),
                          argv[i]);
      if (it == vszFileFormatName.end()) {
        ShowHelpAndExit("-if");
      }
      eFormat = aFormat[it - vszFileFormatName.begin()];
      continue;
    }
    if (!_stricmp(argv[i], "-gpu")) {
      if (++i == argc) {
        ShowHelpAndExit("-gpu");
      }
      iGpu = atoi(argv[i]);
      continue;
    }
    if (!_stricmp(argv[i], "-case")) {
      if (++i == argc) {
        ShowHelpAndExit("-case");
      }
      iCase = atoi(argv[i]);
      continue;
    }
    if (!_stricmp(argv[i], "-frame")) {
      if (++i == argc) {
        ShowHelpAndExit("-frame");
      }
      nFrame = atoi(argv[i]);
      continue;
    }
    // Regard as encoder parameter
    if (argv[i][0] != '-') {
      ShowHelpAndExit(argv[i]);
    }
    oss << argv[i] << " ";
    while (i + 1 < argc && argv[i + 1][0] != '-') {
      oss << argv[++i] << " ";
    }
  }
  initParam = NvEncoderInitParam(oss.str().c_str(), nullptr, true);
}

bool CheckIsCudaEncodeSupported() {
  return CheckIsCudaEncodeSupported(VideoCodecType::H264);
}

GUID NvEncoderGuid(VideoCodecType codec) {
  switch (codec) {
    case VideoCodecType::AV1: return NV_ENC_CODEC_AV1_GUID;
    case VideoCodecType::H265: return NV_ENC_CODEC_HEVC_GUID;
    case VideoCodecType::H264: return NV_ENC_CODEC_H264_GUID;
  }
  return {};
}

cudaVideoCodec CudaDecoderCodec(VideoCodecType codec) {
  switch (codec) {
    case VideoCodecType::AV1: return cudaVideoCodec_AV1;
    case VideoCodecType::H265: return cudaVideoCodec_HEVC;
    case VideoCodecType::H264: return cudaVideoCodec_H264;
  }
  return cudaVideoCodec_NumCodecs;
}

static bool ProbeNvenc(VideoCodecType codec) {
  if (LoadNvEncodeApi() != 0) return false;

  constexpr int width = 1920, height = 1080;
  const GUID guid = NvEncoderGuid(codec);
  const auto supports = [=](NvEncoder& encoder) {
    return encoder.SupportsCodec(guid, NV_ENC_BUFFER_FORMAT_NV12) &&
           encoder.GetCapabilityValue(guid, NV_ENC_CAPS_WIDTH_MAX) >= width &&
           encoder.GetCapabilityValue(guid, NV_ENC_CAPS_HEIGHT_MAX) >= height;
  };

#ifdef _WIN32
  // Match NvidiaVideoEncoder::Init. A working D3D11 session needs no
  // temporary CUDA context during negotiation.
  try {
    auto encoder = NvEncoderD3D11::Create(width, height);
    if (encoder && supports(*encoder)) return true;
  } catch (const std::exception& error) {
    LOG_WARN("D3D11 NVENC capability query failed: {}", error.what());
  }
#endif

  if (!CudaInitializer::Init()) return false;
  // Keep the lightweight H.264 CUDA check without opening a context.
  if (codec == VideoCodecType::H264) {
    NV_ENCODE_API_FUNCTION_LIST api = {NV_ENCODE_API_FUNCTION_LIST_VER};
    return NvEncodeAPICreateInstance_ld(&api) == NV_ENC_SUCCESS;
  }

  CUdevice device;
  CUcontext context;
  if (cuDeviceGet_ld(&device, 0) != CUDA_SUCCESS ||
      cuCtxCreate_ld(&context, 0, device) != CUDA_SUCCESS)
    return false;
  bool available = false;
  try {
    NvEncoderCuda encoder(context, width, height, NV_ENC_BUFFER_FORMAT_NV12, 0);
    available = supports(encoder);
  } catch (const std::exception& error) {
    LOG_WARN("CUDA NVENC capability query failed: {}", error.what());
  }
  cuCtxDestroy_ld(context);
  return available;
}

bool CheckIsCudaEncodeSupported(VideoCodecType codec) {
  if (codec == VideoCodecType::H264) {
    static const bool h264 = ProbeNvenc(VideoCodecType::H264);
    return h264;
  }
  if (codec == VideoCodecType::AV1) {
    static const bool av1 = ProbeNvenc(VideoCodecType::AV1);
    return av1;
  }
  if (codec == VideoCodecType::H265) {
    static const bool hevc = ProbeNvenc(VideoCodecType::H265);
    return hevc;
  }
  return false;
}

bool CheckIsCudaDecodeSupported(cudaVideoCodec codec) {
  if (codec != cudaVideoCodec_H264 && codec != cudaVideoCodec_HEVC &&
      codec != cudaVideoCodec_AV1) return false;
  static std::optional<bool> h264, hevc, av1;
  auto& cached_result = codec == cudaVideoCodec_AV1 ? av1 : codec == cudaVideoCodec_HEVC ? hevc : h264;
  static std::mutex mtx_decoder;

  std::lock_guard<std::mutex> lock(mtx_decoder);
  if (cached_result.has_value()) {
    return cached_result.value();
  }

  CUresult cuResult;

  if (LoadNvDecodeApi() != 0 || !CudaInitializer::Init()) {
    LOG_WARN(
        "NVIDIA decoding unavailable; trying the next decoder backend");
    cached_result = false;
    return false;
  }

  int deviceCount = 0;
  cuResult = cuDeviceGetCount_ld(&deviceCount);
  if (cuResult != CUDA_SUCCESS || deviceCount == 0) {
    LOG_ERROR("No CUDA devices found");
    cached_result = false;
    return false;
  }

  CUdevice cuDevice;
  cuResult = cuDeviceGet_ld(&cuDevice, 0);
  if (cuResult != CUDA_SUCCESS) {
    LOG_ERROR("cuDeviceGet_ld failed");
    cached_result = false;
    return false;
  }

  CUcontext context = nullptr;
  cuResult = cuCtxCreate_ld(&context, 0, cuDevice);
  if (cuResult != CUDA_SUCCESS) {
    LOG_ERROR("cuCtxCreate_ld failed");
    cached_result = false;
    return false;
  }

  CUVIDDECODECAPS caps{};
  caps.eCodecType = codec;
  caps.eChromaFormat = cudaVideoChromaFormat_420;
  caps.nBitDepthMinus8 = 0;
  const CUresult capability_result = cuvidGetDecoderCaps_ld(&caps);
  CUcontext popped = nullptr;
  const CUresult pop_result = cuCtxPopCurrent_ld(&popped);
  const CUresult destroy_result = cuCtxDestroy_ld(context);
  cached_result = capability_result == CUDA_SUCCESS && caps.bIsSupported &&
                  (codec != cudaVideoCodec_AV1 ||
                   (caps.nOutputFormatMask & (1U << cudaVideoSurfaceFormat_NV12))) &&
                  pop_result == CUDA_SUCCESS && destroy_result == CUDA_SUCCESS;
  return cached_result.value();
}
}  // namespace minirtc
