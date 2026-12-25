#include "device.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <glob.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>

#include "libyuv.h"

namespace minirtc::vaapi {
namespace {

// Resolve the whole API once. Missing libraries must not prevent startup on
// CPU-only systems. libva-drm depends on libva and exports its symbols via
// dlsym.
struct Api {
  void* lib = dlopen("libva-drm.so.2", RTLD_NOW | RTLD_LOCAL);
  bool ready = lib != nullptr;
  template <class T>
  T Load(const char* name) {
    auto symbol = lib ? reinterpret_cast<T>(dlsym(lib, name)) : nullptr;
    if (!symbol) ready = false;
    return symbol;
  }
#define VA_FUNCTION(name) \
  decltype(&::va##name) name = Load<decltype(&::va##name)>("va" #name)
  VA_FUNCTION(GetDisplayDRM);
  // libva versions predating message callbacks can still be used.
  decltype(&vaSetInfoCallback) quiet =
      lib ? reinterpret_cast<decltype(&vaSetInfoCallback)>(
                dlsym(lib, "vaSetInfoCallback"))
          : nullptr;
  VA_FUNCTION(Initialize);
  VA_FUNCTION(Terminate);
  VA_FUNCTION(GetConfigAttributes);
  VA_FUNCTION(CreateConfig);
  VA_FUNCTION(DestroyConfig);
  VA_FUNCTION(CreateSurfaces);
  VA_FUNCTION(DestroySurfaces);
  VA_FUNCTION(CreateContext);
  VA_FUNCTION(DestroyContext);
  VA_FUNCTION(CreateImage);
  VA_FUNCTION(DestroyImage);
  VA_FUNCTION(PutImage);
  VA_FUNCTION(GetImage);
  VA_FUNCTION(CreateBuffer);
  VA_FUNCTION(DestroyBuffer);
  VA_FUNCTION(MapBuffer);
  VA_FUNCTION(UnmapBuffer);
  VA_FUNCTION(BeginPicture);
  VA_FUNCTION(RenderPicture);
  VA_FUNCTION(EndPicture);
  VA_FUNCTION(SyncSurface);
  VA_FUNCTION(ErrorStr);
#undef VA_FUNCTION
};
const Api& Va() {
  static const Api api;
  return api;
}

std::vector<std::string> RenderNodes() {
  if (auto* node = std::getenv("MINIRTC_VAAPI_DEVICE"); node && *node)
    return {node};
  std::vector<std::string> paths;
  glob_t nodes{};
  if (glob("/dev/dri/renderD[0-9]*", 0, nullptr, &nodes) == 0) {
    for (size_t i = 0; i < nodes.gl_pathc; ++i)
      paths.emplace_back(nodes.gl_pathv[i]);
  }
  globfree(&nodes);
  return paths;
}
}  // namespace

Device::~Device() { Close(); }

void Device::ClearBuffers() {
  if (coded_ != VA_INVALID_ID) {
    Va().DestroyBuffer(display_, coded_);
    coded_ = VA_INVALID_ID;
  }
  for (auto id : buffers_) Va().DestroyBuffer(display_, id);
  buffers_.clear();
  failed_ = false;
}

void Device::ResetContext() {
  ClearBuffers();
  if (context_ != VA_INVALID_ID) {
    Va().DestroyContext(display_, context_);
    context_ = VA_INVALID_ID;
  }
  if (image_.num_planes) {
    Va().DestroyImage(display_, image_.image_id);
    image_ = {};
  }
  if (!surfaces.empty()) {
    Va().DestroySurfaces(display_, surfaces.data(), surfaces.size());
    surfaces.clear();
  }
  width = height = 0;
}

void Device::Close() {
  ResetContext();
  if (config_ != VA_INVALID_ID) {
    Va().DestroyConfig(display_, config_);
    config_ = VA_INVALID_ID;
  }
  if (display_) Va().Terminate(display_);
  display_ = nullptr;
  if (fd_ >= 0) close(fd_);
  fd_ = -1;
}

bool Device::Open(VideoCodecType codec, bool encode) {
  if ((codec != VideoCodecType::H264 && codec != VideoCodecType::H265) ||
      !Va().ready)
    return false;
  for (const auto& node : RenderNodes()) {
    Close();
    fd_ = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0) continue;
    display_ = Va().GetDisplayDRM(fd_);
    if (display_ && Va().quiet) Va().quiet(display_, nullptr, nullptr);
    int major = 0, minor = 0;
    bool initialized = false;
    if (display_ &&
        Va().Initialize(display_, &major, &minor) == VA_STATUS_SUCCESS) {
      initialized = true;
      if (Select(codec, encode)) {
        path = node;
        return true;
      }
    }
    if (!initialized) display_ = nullptr;
  }
  Close();
  return false;
}

bool Device::Select(VideoCodecType codec, bool encode) {
  // Encode Constrained Baseline when available for browser peers and
  // OpenH264's no-reordering path. Decode with the most capable profile.
  const VAProfile profiles[] = {
      encode ? VAProfileH264ConstrainedBaseline : VAProfileH264High,
      VAProfileH264Main,
      encode ? VAProfileH264High : VAProfileH264ConstrainedBaseline,
      VAProfileHEVCMain};
  for (auto p : profiles) {
    if ((p == VAProfileHEVCMain) != (codec == VideoCodecType::H265)) continue;
    for (auto entry :
         {VAEntrypointVLD, VAEntrypointEncSlice, VAEntrypointEncSliceLP}) {
      if ((entry != VAEntrypointVLD) != encode) continue;
      VAConfigAttrib attrs[] = {{VAConfigAttribRTFormat},
                                {VAConfigAttribRateControl},
                                {VAConfigAttribEncPackedHeaders},
                                {VAConfigAttribMaxPictureWidth},
                                {VAConfigAttribMaxPictureHeight}};
      if (Va().GetConfigAttributes(display_, p, entry, attrs, 5) !=
              VA_STATUS_SUCCESS ||
          attrs[0].value == VA_ATTRIB_NOT_SUPPORTED ||
          !(attrs[0].value & VA_RT_FORMAT_YUV420))
        continue;
      attrs[0].value = VA_RT_FORMAT_YUV420;
      if (encode) {
        if (attrs[1].value == VA_ATTRIB_NOT_SUPPORTED) continue;
        rate_control =
            attrs[1].value & VA_RC_VBR ? VA_RC_VBR : attrs[1].value & VA_RC_CBR;
        if (!rate_control) continue;
        attrs[1].value = rate_control;
        constexpr unsigned packed = VA_ENC_PACKED_HEADER_SEQUENCE |
                                    VA_ENC_PACKED_HEADER_PICTURE |
                                    VA_ENC_PACKED_HEADER_SLICE;
        if (attrs[2].value == VA_ATTRIB_NOT_SUPPORTED ||
            (attrs[2].value & packed) != packed)
          continue;
        attrs[2].value = packed;
      }
      VAConfigID config = VA_INVALID_ID;
      if (Va().CreateConfig(display_, p, entry, attrs, encode ? 3 : 1,
                            &config) != VA_STATUS_SUCCESS)
        continue;
      config_ = config;
      profile = p;
      entrypoint = entry;
      auto limit = [](unsigned v) { return v && v <= 16384 ? int(v) : 4096; };
      limits = {limit(attrs[3].value), limit(attrs[4].value)};
      if (encode && codec == VideoCodecType::H265) {
        // Intel Gen12 LP requires AMP and CU QP deltas but does not
        // support strong intra smoothing. Mirror the same flags in the
        // packed SPS/PPS. Keep the old defaults on pre-1.12 drivers.
        VAConfigAttrib features{VAConfigAttribEncHEVCFeatures};
        if (Va().GetConfigAttributes(display_, p, entry, &features, 1) ==
                VA_STATUS_SUCCESS && features.value != VA_ATTRIB_NOT_SUPPORTED) {
          VAConfigAttribValEncHEVCFeatures caps{};
          caps.value = features.value;
          hevc_smoothing =
              caps.bits.strong_intra_smoothing != VA_FEATURE_NOT_SUPPORTED;
          hevc_amp = caps.bits.amp != VA_FEATURE_NOT_SUPPORTED;
          hevc_cu_qp_delta = caps.bits.cu_qp_delta != VA_FEATURE_NOT_SUPPORTED;
        }
        VAConfigAttrib attr{VAConfigAttribEncHEVCBlockSizes};
        if (Va().GetConfigAttributes(display_, p, entry, &attr, 1) ==
                VA_STATUS_SUCCESS &&
            attr.value != VA_ATTRIB_NOT_SUPPORTED) {
          VAConfigAttribValEncHEVCBlockSizes blocks{};
          blocks.value = attr.value;
          if (blocks.bits.log2_max_coding_tree_block_size_minus3)
            ctu_size = 8u << blocks.bits.log2_max_coding_tree_block_size_minus3;
        }
      }
      return true;
    }
  }
  return false;
}

bool Supported(VideoCodecType codec, bool encode) {
  return Device().Open(codec, encode);
}

bool Device::Configure(int w, int h, int count) {
  if (config_ == VA_INVALID_ID || w < 2 || h < 2 || ((w | h) & 1) ||
      w > limits.max_width || h > limits.max_height || count < 1 || count > 18)
    return false;
  if (width == w && height == h && surfaces.size() == size_t(count))
    return true;
  ResetContext();
  VASurfaceAttrib format{};
  format.type = VASurfaceAttribPixelFormat;
  format.flags = VA_SURFACE_ATTRIB_SETTABLE;
  format.value.type = VAGenericValueTypeInteger;
  format.value.value.i = VA_FOURCC_NV12;
  surfaces.resize(count);
  if (Va().CreateSurfaces(display_, VA_RT_FORMAT_YUV420, w, h, surfaces.data(),
                          count, &format, 1) != VA_STATUS_SUCCESS) {
    surfaces.clear();
    return false;
  }
  if (Va().CreateContext(display_, config_, w, h, VA_PROGRESSIVE,
                         surfaces.data(), count,
                         &context_) != VA_STATUS_SUCCESS)
    return false;
  VAImageFormat nv12{};
  nv12.fourcc = VA_FOURCC_NV12;
  nv12.byte_order = VA_LSB_FIRST;
  nv12.bits_per_pixel = 12;
  if (Va().CreateImage(display_, &nv12, w, h, &image_) != VA_STATUS_SUCCESS ||
      image_.format.fourcc != VA_FOURCC_NV12 || image_.num_planes < 2)
    return false;
  for (int i = 0; i < 2; ++i) {
    const uint64_t pitch = image_.pitches[i], rows = i ? h / 2 : h;
    if (pitch < unsigned(w) ||
        image_.offsets[i] + pitch * (rows - 1) + w > image_.data_size)
      return false;
  }
  width = w;
  height = h;
  return true;
}

bool Device::Upload(const RawFrame& frame) {
  MiniRtcCpuNv12Frame planes;
  if (!frame.GetCpuNv12(planes)) return false;
  stage = "vaMapBuffer (upload)";
  void* addr = nullptr;
  if (Va().MapBuffer(display_, image_.buf, &addr) != VA_STATUS_SUCCESS)
    return false;
  auto* data = static_cast<uint8_t*>(addr);
  int result = libyuv::NV12Copy(
      planes.y_plane, planes.y_stride, planes.uv_plane, planes.uv_stride,
      data + image_.offsets[0], image_.pitches[0], data + image_.offsets[1],
      image_.pitches[1], width, height);
  stage = "vaUnmapBuffer (upload)";
  if (Va().UnmapBuffer(display_, image_.buf) != VA_STATUS_SUCCESS || result)
    return false;
  stage = "vaPutImage";
  return Va().PutImage(display_, surfaces.front(), image_.image_id, 0, 0, width,
                       height, 0, 0, width, height) == VA_STATUS_SUCCESS;
}

bool Device::Download(VASurfaceID surface, uint8_t* pixels, int w, int h) {
  if (!pixels || w > width || h > height ||
      Va().GetImage(display_, surface, 0, 0, width, height, image_.image_id) !=
          VA_STATUS_SUCCESS)
    return false;
  void* addr = nullptr;
  if (Va().MapBuffer(display_, image_.buf, &addr) != VA_STATUS_SUCCESS)
    return false;
  auto* data = static_cast<uint8_t*>(addr);
  int result = libyuv::NV12Copy(data + image_.offsets[0], image_.pitches[0],
                                data + image_.offsets[1], image_.pitches[1],
                                pixels, w, pixels + size_t(w) * h, w, w, h);
  return Va().UnmapBuffer(display_, image_.buf) == VA_STATUS_SUCCESS &&
         result == 0;
}

VABufferID Device::Add(VABufferType type, const void* data, unsigned bytes) {
  VABufferID id = VA_INVALID_ID;
  if (failed_ ||
      Va().CreateBuffer(display_, context_, type, bytes, 1,
                        const_cast<void*>(data), &id) != VA_STATUS_SUCCESS) {
    failed_ = true;
    return VA_INVALID_ID;
  }
  // The output buffer is referenced via the picture parameters, never
  // submitted to vaRenderPicture alongside input buffers.
  if (type == VAEncCodedBufferType)
    coded_ = id;
  else
    buffers_.push_back(id);
  return id;
}

bool Device::Submit(VASurfaceID surface) {
  if (failed_ || buffers_.empty()) return false;
  stage = "vaBeginPicture";
  auto status = Va().BeginPicture(display_, context_, surface);
  if (status == VA_STATUS_SUCCESS) {
    stage = "vaRenderPicture";
    status = Va().RenderPicture(display_, context_, buffers_.data(),
                                buffers_.size());
    if (status == VA_STATUS_SUCCESS) stage = "vaEndPicture";
    auto end = Va().EndPicture(display_, context_);
    if (status == VA_STATUS_SUCCESS) status = end;
  }
  if (status == VA_STATUS_SUCCESS) {
    stage = "vaSyncSurface";
    status = Va().SyncSurface(display_, surface);
  }
  if (status != VA_STATUS_SUCCESS)
    LOG_WARN("VA-API picture failed on {} at {}: {}", path, stage.load(),
             Va().ErrorStr(status));
  return status == VA_STATUS_SUCCESS;
}

bool Device::ReadBitstream(std::vector<uint8_t>& bytes, int& qp) {
  stage = "vaMapBuffer (bitstream)";
  void* addr = nullptr;
  if (Va().MapBuffer(display_, coded_, &addr) != VA_STATUS_SUCCESS)
    return false;
  bytes.clear();
  for (auto* s = static_cast<VACodedBufferSegment*>(addr); s;
       s = static_cast<VACodedBufferSegment*>(s->next)) {
    if (!s->buf || (s->status & (VA_CODED_BUF_STATUS_FRAME_SIZE_OVERFLOW |
                                 VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK |
                                 VA_CODED_BUF_STATUS_BAD_BITSTREAM))) {
      bytes.clear();
      break;
    }
    qp = s->status & VA_CODED_BUF_STATUS_PICTURE_AVE_QP_MASK;
    auto* p = static_cast<uint8_t*>(s->buf);
    bytes.insert(bytes.end(), p, p + s->size);
  }
  stage = "vaUnmapBuffer (bitstream)";
  return Va().UnmapBuffer(display_, coded_) == VA_STATUS_SUCCESS &&
         !bytes.empty();
}

}  // namespace minirtc::vaapi
