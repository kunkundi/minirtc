#include "nvcodec_api.h"

#ifdef _WIN32
#else
#include <dlfcn.h>
#endif

#include <mutex>

#include "log.h"

namespace minirtc {

// Successful loads are process-lifetime. Unloading NVIDIA's driver modules
// while codecs or driver callbacks may still exist leaves cached entry points
// dangling and lets one transport invalidate another.
static bool cuda_driver_loaded = false;
static bool nvencode_api_loaded = false;
static bool nvdecode_api_loaded = false;
static std::mutex nvcodec_dll_mutex;

TcuInit cuInit_ld = NULL;
TcuDeviceGet cuDeviceGet_ld = NULL;
TcuDeviceGetCount cuDeviceGetCount_ld = NULL;
TcuCtxCreate cuCtxCreate_ld = NULL;
TcuCtxDestroy cuCtxDestroy_ld = NULL;
TcuDeviceGetName cuDeviceGetName_ld = NULL;
TcuGetErrorName cuGetErrorName_ld = NULL;
TcuCtxPushCurrent cuCtxPushCurrent_ld = NULL;
TcuCtxPopCurrent cuCtxPopCurrent_ld = NULL;
TcuMemAlloc cuMemAlloc_ld = NULL;
TcuMemAllocPitch cuMemAllocPitch_ld = NULL;
TcuMemFree cuMemFree_ld = NULL;
TcuMemcpy2DAsync cuMemcpy2DAsync_ld = NULL;
TcuStreamSynchronize cuStreamSynchronize_ld = NULL;
TcuStreamCreate cuStreamCreate_ld = NULL;
TcuStreamDestroy cuStreamDestroy_ld = NULL;
TcuMemcpy2D cuMemcpy2D_ld = NULL;
TcuMemcpy2DUnaligned cuMemcpy2DUnaligned_ld = NULL;

#ifdef _WIN32
TcuGraphicsGLRegisterBuffer cuGraphicsGLRegisterBuffer_ld = NULL;
TcuGraphicsUnregisterResource cuGraphicsUnregisterResource_ld = NULL;
TcuGraphicsMapResources cuGraphicsMapResources_ld = NULL;
TcuGraphicsUnmapResources cuGraphicsUnmapResources_ld = NULL;
TcuGraphicsResourceGetMappedPointer cuGraphicsResourceGetMappedPointer_ld =
    NULL;
#endif

TcuvidCtxLockCreate cuvidCtxLockCreate_ld = NULL;
TcuvidGetDecoderCaps cuvidGetDecoderCaps_ld = NULL;
TcuvidCreateDecoder cuvidCreateDecoder_ld = NULL;
TcuvidDestroyDecoder cuvidDestroyDecoder_ld = NULL;
TcuvidDecodePicture cuvidDecodePicture_ld = NULL;
TcuvidGetDecodeStatus cuvidGetDecodeStatus_ld = NULL;
TcuvidReconfigureDecoder cuvidReconfigureDecoder_ld = NULL;
TcuvidMapVideoFrame cuvidMapVideoFrame_ld = NULL;
TcuvidUnmapVideoFrame cuvidUnmapVideoFrame_ld = NULL;
TcuvidCtxLockDestroy cuvidCtxLockDestroy_ld = NULL;
TcuvidCreateVideoParser cuvidCreateVideoParser_ld = NULL;
TcuvidParseVideoData cuvidParseVideoData_ld = NULL;
TcuvidDestroyVideoParser cuvidDestroyVideoParser_ld = NULL;

TNvEncodeAPICreateInstance NvEncodeAPICreateInstance_ld = NULL;
TNvEncodeAPIGetMaxSupportedVersion NvEncodeAPIGetMaxSupportedVersion_ld = NULL;

#ifdef _WIN32
static HMODULE nvcuda_dll = NULL;
static HMODULE nvcuvid_dll = NULL;
static HMODULE nvencodeapi_dll = NULL;
#else
static void* nvcuda_dll = NULL;
static void* nvcuvid_dll = NULL;
static void* nvencodeapi_dll = NULL;
#endif

static int LoadLibraryHelper(void** library, const char* winLib,
                             const char* linuxLib) {
#ifdef _WIN32
  *library = LoadLibraryA(winLib);
#else
  *library = dlopen(linuxLib, RTLD_LAZY);
#endif
  if (*library == NULL) {
#ifdef _WIN32
    LOG_ERROR("Unable to load library {}", winLib);
#else
    LOG_ERROR("Unable to load library {}", linuxLib);
#endif
    return -1;
  }
  return 0;
}

static void FreeLibraryHelper(void** library) {
  if (*library != NULL) {
#ifdef _WIN32
    FreeLibrary((HMODULE)*library);
#else
    dlclose(*library);
#endif
    *library = NULL;
  }
}

static void ResetCudaFunctions() {
  cuInit_ld = NULL;
  cuDeviceGet_ld = NULL;
  cuDeviceGetCount_ld = NULL;
  cuCtxCreate_ld = NULL;
  cuCtxDestroy_ld = NULL;
  cuDeviceGetName_ld = NULL;
  cuGetErrorName_ld = NULL;
  cuCtxPushCurrent_ld = NULL;
  cuCtxPopCurrent_ld = NULL;
  cuMemAlloc_ld = NULL;
  cuMemAllocPitch_ld = NULL;
  cuMemFree_ld = NULL;
  cuMemcpy2DAsync_ld = NULL;
  cuStreamSynchronize_ld = NULL;
  cuStreamCreate_ld = NULL;
  cuStreamDestroy_ld = NULL;
  cuMemcpy2D_ld = NULL;
  cuMemcpy2DUnaligned_ld = NULL;

#ifdef _WIN32
  cuGraphicsGLRegisterBuffer_ld = NULL;
  cuGraphicsUnregisterResource_ld = NULL;
  cuGraphicsMapResources_ld = NULL;
  cuGraphicsUnmapResources_ld = NULL;
  cuGraphicsResourceGetMappedPointer_ld = NULL;
#endif
}

static void ResetNvDecodeFunctions() {
  cuvidCtxLockCreate_ld = NULL;
  cuvidGetDecoderCaps_ld = NULL;
  cuvidCreateDecoder_ld = NULL;
  cuvidDestroyDecoder_ld = NULL;
  cuvidDecodePicture_ld = NULL;
  cuvidGetDecodeStatus_ld = NULL;
  cuvidReconfigureDecoder_ld = NULL;
  cuvidMapVideoFrame_ld = NULL;
  cuvidUnmapVideoFrame_ld = NULL;
  cuvidCtxLockDestroy_ld = NULL;
  cuvidCreateVideoParser_ld = NULL;
  cuvidParseVideoData_ld = NULL;
  cuvidDestroyVideoParser_ld = NULL;
}

static void ResetNvEncodeFunctions() {
  NvEncodeAPICreateInstance_ld = NULL;
  NvEncodeAPIGetMaxSupportedVersion_ld = NULL;
}

static int LoadFunctionHelper(void* library, void** func,
                              const char* funcName) {
#ifdef _WIN32
  *func = GetProcAddress((HMODULE)library, funcName);
#else
  *func = dlsym(library, funcName);
#endif
  if (*func == NULL) {
    LOG_ERROR("Unable to find function {}", funcName);
    return -1;
  }
  return 0;
}

int LoadCudaDriver() {
  std::lock_guard<std::mutex> lock(nvcodec_dll_mutex);

  if (cuda_driver_loaded) {
    return 0;
  }

  if (LoadLibraryHelper(reinterpret_cast<void**>(&nvcuda_dll), "nvcuda.dll",
                        "libcuda.so.1") != 0) {
    return -1;
  }

  if (LoadFunctionHelper(nvcuda_dll, (void**)&cuInit_ld, "cuInit") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuDeviceGet_ld, "cuDeviceGet") !=
          0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuDeviceGetCount_ld,
                         "cuDeviceGetCount") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuCtxCreate_ld,
                         "cuCtxCreate_v2") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuCtxDestroy_ld,
                         "cuCtxDestroy_v2") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuDeviceGetName_ld,
                         "cuDeviceGetName") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuGetErrorName_ld,
                         "cuGetErrorName") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuCtxPushCurrent_ld,
                         "cuCtxPushCurrent_v2") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuCtxPopCurrent_ld,
                         "cuCtxPopCurrent_v2") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuMemAlloc_ld, "cuMemAlloc_v2") !=
          0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuMemAllocPitch_ld,
                         "cuMemAllocPitch_v2") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuMemFree_ld, "cuMemFree_v2") !=
          0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuMemcpy2DAsync_ld,
                         "cuMemcpy2DAsync_v2") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuStreamSynchronize_ld,
                         "cuStreamSynchronize") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuStreamCreate_ld,
                         "cuStreamCreate") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuStreamDestroy_ld,
                         "cuStreamDestroy_v2") != 0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuMemcpy2D_ld, "cuMemcpy2D_v2") !=
          0 ||
      LoadFunctionHelper(nvcuda_dll, (void**)&cuMemcpy2DUnaligned_ld,
                         "cuMemcpy2DUnaligned_v2") != 0) {
    FreeLibraryHelper(reinterpret_cast<void**>(&nvcuda_dll));
    ResetCudaFunctions();
    return -1;
  }

  cuda_driver_loaded = true;
  return 0;
}

int LoadNvDecodeApi() {
  if (LoadCudaDriver() != 0) return -1;
  std::lock_guard<std::mutex> lock(nvcodec_dll_mutex);
  if (nvdecode_api_loaded) return 0;

  if (LoadLibraryHelper(reinterpret_cast<void**>(&nvcuvid_dll), "nvcuvid.dll",
                        "libnvcuvid.so.1") != 0) {
    return -1;
  }

  if (LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidCtxLockCreate_ld,
                         "cuvidCtxLockCreate") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidGetDecoderCaps_ld,
                         "cuvidGetDecoderCaps") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidCreateDecoder_ld,
                         "cuvidCreateDecoder") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidDestroyDecoder_ld,
                         "cuvidDestroyDecoder") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidDecodePicture_ld,
                         "cuvidDecodePicture") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidGetDecodeStatus_ld,
                         "cuvidGetDecodeStatus") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidReconfigureDecoder_ld,
                         "cuvidReconfigureDecoder") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidMapVideoFrame_ld,
                         "cuvidMapVideoFrame64") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidUnmapVideoFrame_ld,
                         "cuvidUnmapVideoFrame64") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidCtxLockDestroy_ld,
                         "cuvidCtxLockDestroy") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidCreateVideoParser_ld,
                         "cuvidCreateVideoParser") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidParseVideoData_ld,
                         "cuvidParseVideoData") != 0 ||
      LoadFunctionHelper(nvcuvid_dll, (void**)&cuvidDestroyVideoParser_ld,
                         "cuvidDestroyVideoParser") != 0) {
    FreeLibraryHelper(reinterpret_cast<void**>(&nvcuvid_dll));
    ResetNvDecodeFunctions();
    return -1;
  }

  nvdecode_api_loaded = true;
  LOG_INFO("Load NVDEC API success");
  return 0;
}

int LoadNvEncodeApi() {
#ifndef _WIN32
  if (LoadCudaDriver() != 0) return -1;
#endif
  std::lock_guard<std::mutex> lock(nvcodec_dll_mutex);
  if (nvencode_api_loaded) return 0;

  if (LoadLibraryHelper(reinterpret_cast<void**>(&nvencodeapi_dll),
                        "nvEncodeAPI64.dll", "libnvidia-encode.so.1") != 0) {
    return -1;
  }

  if (LoadFunctionHelper(nvencodeapi_dll, (void**)&NvEncodeAPICreateInstance_ld,
                         "NvEncodeAPICreateInstance") != 0 ||
      LoadFunctionHelper(nvencodeapi_dll,
                         (void**)&NvEncodeAPIGetMaxSupportedVersion_ld,
                         "NvEncodeAPIGetMaxSupportedVersion") != 0) {
    FreeLibraryHelper(reinterpret_cast<void**>(&nvencodeapi_dll));
    ResetNvEncodeFunctions();
    return -1;
  }

  // Negotiate before even the lightweight H.264 capability probe. A
  // driver can export both entry points but predate these structure versions.
  constexpr uint32_t required = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
  uint32_t supported = 0;
  if (NvEncodeAPIGetMaxSupportedVersion_ld(&supported) != NV_ENC_SUCCESS ||
      supported < required) {
    LOG_WARN("NVENC API {}.{} required, driver reports {}.{}; skipping NVENC",
             NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION, supported >> 4, supported & 15);
    FreeLibraryHelper(reinterpret_cast<void**>(&nvencodeapi_dll));
    ResetNvEncodeFunctions();
    return -1;
  }
  nvencode_api_loaded = true;
  LOG_INFO("Loaded NVENC API {}.{} (driver supports {}.{})",
           NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION, supported >> 4, supported & 15);
  return 0;
}

int LoadNvCodecDll() {
  const int encode = LoadNvEncodeApi();
  const int decode = LoadNvDecodeApi();
  return encode == 0 && decode == 0 ? 0 : -1;
}

#ifdef _WIN32
int LoadCudaGraphicsInterop() {
  if (LoadCudaDriver() != 0) {
    return -1;
  }

  std::lock_guard<std::mutex> lock(nvcodec_dll_mutex);
  if (cuGraphicsGLRegisterBuffer_ld && cuGraphicsUnregisterResource_ld &&
      cuGraphicsMapResources_ld && cuGraphicsUnmapResources_ld &&
      cuGraphicsResourceGetMappedPointer_ld) {
    return 0;
  }

  if (LoadFunctionHelper(nvcuda_dll,
                         reinterpret_cast<void**>(
                             &cuGraphicsGLRegisterBuffer_ld),
                         "cuGraphicsGLRegisterBuffer") != 0 ||
      LoadFunctionHelper(nvcuda_dll,
                         reinterpret_cast<void**>(
                             &cuGraphicsUnregisterResource_ld),
                         "cuGraphicsUnregisterResource") != 0 ||
      LoadFunctionHelper(
          nvcuda_dll, reinterpret_cast<void**>(&cuGraphicsMapResources_ld),
          "cuGraphicsMapResources") != 0 ||
      LoadFunctionHelper(
          nvcuda_dll, reinterpret_cast<void**>(&cuGraphicsUnmapResources_ld),
          "cuGraphicsUnmapResources") != 0 ||
      LoadFunctionHelper(nvcuda_dll,
                         reinterpret_cast<void**>(
                             &cuGraphicsResourceGetMappedPointer_ld),
                         "cuGraphicsResourceGetMappedPointer_v2") != 0) {
    cuGraphicsGLRegisterBuffer_ld = NULL;
    cuGraphicsUnregisterResource_ld = NULL;
    cuGraphicsMapResources_ld = NULL;
    cuGraphicsUnmapResources_ld = NULL;
    cuGraphicsResourceGetMappedPointer_ld = NULL;
    return -1;
  }

  LOG_INFO("Load CUDA/OpenGL interop API success");
  return 0;
}
#endif
}  // namespace minirtc
