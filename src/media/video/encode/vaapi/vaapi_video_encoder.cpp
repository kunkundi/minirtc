#include "vaapi_video_encoder.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
}

#include "avt/svt_av1_encoder.h"

namespace minirtc {
namespace {

std::string AvError(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return buffer;
}

std::vector<std::string> RenderNodes() {
  const char* device = std::getenv("MINIRTC_VAAPI_DEVICE");
  if (device && *device) return {device};

  std::vector<std::string> nodes;
  std::error_code error;
  std::filesystem::directory_iterator it("/dev/dri", error);
  for (; !error && it != std::filesystem::directory_iterator();
       it.increment(error)) {
    const auto name = it->path().filename().string();
    if (name.rfind("renderD", 0) != 0) continue;

    nodes.push_back(it->path().string());
  }
  std::sort(nodes.begin(), nodes.end());
  return nodes;
}

void FreeFrame(AVFrame* frame) { av_frame_free(&frame); }

}  // namespace

struct VaapiVideoEncoder::Context {
  ~Context() {
    av_frame_free(&cpu);
    av_packet_free(&packet);
    avcodec_free_context(&codec);
    av_buffer_unref(&device);
  }

  int Open(int width, int height, const MediaCodecConfig& config,
           const char* encoder_name) {
    avcodec_free_context(&codec);
    const AVCodec* encoder = avcodec_find_encoder_by_name(encoder_name);
    if (!encoder || !device) return AVERROR(ENOSYS);
    codec = avcodec_alloc_context3(encoder);
    if (!codec) return AVERROR(ENOMEM);

    codec->width = width;
    codec->height = height;
    codec->pix_fmt = AV_PIX_FMT_VAAPI;
    codec->sw_pix_fmt = AV_PIX_FMT_NV12;
    codec->time_base = {1, 1000000};
    codec->framerate = {std::max(1, config.max_frame_rate), 1};
    codec->gop_size = std::max(1, config.key_frame_interval);
    codec->max_b_frames = 0;
    codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    codec->bit_rate = config.average_bitrate;
    codec->rc_min_rate = codec->rc_max_rate = codec->bit_rate;
    codec->rc_buffer_size = config.average_bitrate;

    int status = av_opt_set(codec->priv_data, "rc_mode", "CBR", 0);
    if (status < 0) return status;
    status = av_opt_set_int(codec->priv_data, "async_depth", 1, 0);
    if (status < 0) return status;

    codec->hw_frames_ctx = av_hwframe_ctx_alloc(device);
    if (!codec->hw_frames_ctx) return AVERROR(ENOMEM);
    auto* frames =
        reinterpret_cast<AVHWFramesContext*>(codec->hw_frames_ctx->data);
    frames->format = AV_PIX_FMT_VAAPI;
    frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = width;
    frames->height = height;
    status = av_hwframe_ctx_init(codec->hw_frames_ctx);
    if (status < 0) return status;

    return avcodec_open2(codec, encoder, nullptr);
  }

  AVBufferRef* device = nullptr;
  AVCodecContext* codec = nullptr;
  AVPacket* packet = av_packet_alloc();
  AVFrame* cpu = av_frame_alloc();
};

VaapiVideoEncoder::VaapiVideoEncoder(std::shared_ptr<SystemClock> clock,
                                     VideoCodecType codec)
    : clock_(std::move(clock)), codec_(codec) {}

VaapiVideoEncoder::~VaapiVideoEncoder() = default;

bool VaapiVideoEncoder::IsSupported(VideoCodecType codec) {
  auto probe = [](const char* name) {
    const MediaCodecConfig config;
    for (const auto& path : RenderNodes()) {
      Context context;
      if (av_hwdevice_ctx_create(&context.device, AV_HWDEVICE_TYPE_VAAPI,
                                 path.c_str(), nullptr, 0) >= 0 &&
          context.Open(config.init_width, config.init_height, config,
                       name) >= 0) {
        return true;
      }
    }
    return false;
  };
  if (codec == VideoCodecType::H265) {
    static const bool hevc = probe("hevc_vaapi");
    return hevc;
  }
  if (codec == VideoCodecType::AV1) {
    static const bool av1 = probe("av1_vaapi");
    return av1;
  }
  return false;
}

int VaapiVideoEncoder::Init(const MediaCodecConfig& config) {
  const char* encoder_name =
      codec_ == VideoCodecType::H265 ? "hevc_vaapi" : "av1_vaapi";
  config_ = config;
  software_.reset();
  hardware_.reset();
  using_software_.store(false, std::memory_order_relaxed);
  config_.average_bitrate =
      ClampEncoderTargetBitrate(config.average_bitrate, config.max_bitrate);

  // Keep negotiated AV1 level limits on the backend that enforces them.
  if (codec_ == VideoCodecType::AV1 && config.av1_level.number)
    return FallBackToSoftware(config.init_width, config.init_height);

  if (!avcodec_find_encoder_by_name(encoder_name)) {
    LOG_WARN("FFmpeg {} encoder is unavailable", encoder_name);
    return FallBackToSoftware(config.init_width, config.init_height);
  }

  const auto paths = RenderNodes();
  if (paths.empty()) LOG_WARN("No VA-API DRM render nodes found");
  for (const auto& path : paths) {
    auto context = std::make_unique<Context>();
    if (!context->packet || !context->cpu) break;
    int status = av_hwdevice_ctx_create(&context->device, AV_HWDEVICE_TYPE_VAAPI,
                                        path.c_str(), nullptr, 0);
    if (status >= 0) {
      status = context->Open(config.init_width, config.init_height, config_,
                             encoder_name);
    }
    if (status < 0) {
      LOG_WARN("FFmpeg {} probe failed on {}: {}", encoder_name, path,
               AvError(status));
      continue;
    }

    hardware_ = std::move(context);
    width_ = config.init_width;
    height_ = config.init_height;
    active_bitrate_ = config_.average_bitrate;
    last_reconfigure_ = std::chrono::steady_clock::now();
    force_keyframe_ = true;
    LOG_INFO("Initialized {} on {}", GetEncoderName(), path);
    return 0;
  }
  return FallBackToSoftware(config.init_width, config.init_height);
}

int VaapiVideoEncoder::FallBackToSoftware(int width, int height) {
  hardware_.reset();
  if (codec_ != VideoCodecType::AV1) return -1;
  LOG_WARN("Using SVT-AV1 software fallback for AV1");
  auto encoder = std::make_unique<SvtAv1Encoder>(clock_);
  config_.init_width = width;
  config_.init_height = height;
  if (encoder->Init(config_) != 0) return -1;
  software_ = std::move(encoder);
  // Codec stats can query the backend name off the encode queue.
  using_software_.store(true, std::memory_order_relaxed);
  return 0;
}

int VaapiVideoEncoder::Encode(
    const RawFrame& frame, std::function<int(const EncodedFrame&)> callback) {
  if (software_) return software_->Encode(frame, std::move(callback));
  size_t nv12_size = 0;
  if (!hardware_ || !frame.Buffer() ||
      frame.Width() > std::numeric_limits<int>::max() ||
      frame.Height() > std::numeric_limits<int>::max() ||
      !GetNv12FrameSize(frame.Width(), frame.Height(), &nv12_size) ||
      frame.Size() < nv12_size) {
    return -1;
  }

  const int width = frame.Width();
  const int height = frame.Height();
  const auto now = std::chrono::steady_clock::now();
  // FFmpeg VA-API fixes rate control at open. Coalesce transport updates so
  // frequent feedback does not repeatedly restart the coded sequence.
  const bool bitrate_changed = config_.average_bitrate != active_bitrate_ &&
      now - last_reconfigure_ >= std::chrono::seconds(1);
  const char* encoder_name =
      codec_ == VideoCodecType::H265 ? "hevc_vaapi" : "av1_vaapi";
  int status = 0;
  if (width != width_ || height != height_ || bitrate_changed) {
    status = hardware_->Open(width, height, config_, encoder_name);
    if (status >= 0) {
      width_ = width;
      height_ = height;
      active_bitrate_ = config_.average_bitrate;
      last_reconfigure_ = now;
      force_keyframe_ = true;
    }
  }
  if (status >= 0) status = EncodeHardware(frame, callback);
  if (status >= 0) return 0;

  LOG_WARN("FFmpeg {} encoding failed: {}", encoder_name, AvError(status));
  if (FallBackToSoftware(width, height) != 0) return -1;
  return software_->Encode(frame, std::move(callback));
}

int VaapiVideoEncoder::EncodeHardware(
    const RawFrame& frame,
    const std::function<int(const EncodedFrame&)>& callback) {
  auto* codec = hardware_->codec;
  std::unique_ptr<AVFrame, decltype(&FreeFrame)> gpu(av_frame_alloc(),
                                                   FreeFrame);
  if (!gpu) return AVERROR(ENOMEM);
  int status = av_hwframe_get_buffer(codec->hw_frames_ctx, gpu.get(), 0);
  if (status < 0) return status;

  auto* cpu = hardware_->cpu;
  cpu->format = AV_PIX_FMT_NV12;
  cpu->width = width_;
  cpu->height = height_;
  cpu->linesize[0] = cpu->linesize[1] = width_;
  cpu->data[0] = const_cast<uint8_t*>(frame.Buffer());
  cpu->data[1] = cpu->data[0] + static_cast<size_t>(width_) * height_;
  status = av_hwframe_transfer_data(gpu.get(), cpu, 0);
  if (status < 0) return status;

  gpu->pts = frame.CapturedTimestamp();
  gpu->pict_type = force_keyframe_ ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
  status = avcodec_send_frame(codec, gpu.get());
  if (status < 0) return status;
  force_keyframe_ = false;

  // FFmpeg emits low-overhead AV1 OBUs or HEVC Annex B access units.
  // Retain the packet timestamp even when output is delayed.
  auto* packet = hardware_->packet;
  while ((status = avcodec_receive_packet(codec, packet)) == 0) {
    const bool keyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
    if (packet->size <= 0 || !callback) {
      av_packet_unref(packet);
      continue;
    }
    EncodedFrame encoded(packet->data, packet->size, width_, height_);
    encoded.SetCapturedTimestamp(packet->pts);
    encoded.SetEncodedTimestamp(clock_->CurrentTime());
    encoded.SetFrameType(keyframe ? kVideoFrameKey : kVideoFrameDelta);
    encoded.SetEncodedWidth(width_);
    encoded.SetEncodedHeight(height_);
    av_packet_unref(packet);
    callback(encoded);
  }
  return status == AVERROR(EAGAIN) ? 0 : status;
}

int VaapiVideoEncoder::ForceIdr() {
  if (software_) return software_->ForceIdr();
  force_keyframe_ = true;
  return 0;
}

int VaapiVideoEncoder::SetTargetBitrate(int bitrate) {
  if (bitrate <= 0) return -1;
  if (software_) return software_->SetTargetBitrate(bitrate);
  if (!hardware_) return -1;
  config_.average_bitrate = ClampEncoderTargetBitrate(bitrate, config_.max_bitrate);
  return 0;
}

int VaapiVideoEncoder::GetResolution(int* width, int* height) const {
  if (software_) return software_->GetResolution(width, height);
  if (width) *width = width_;
  if (height) *height = height_;
  return 0;
}

std::string VaapiVideoEncoder::GetEncoderName() const {
  if (codec_ == VideoCodecType::H265) return "FFmpeg hevc_vaapi (HEVC VA-API)";
  return using_software_.load(std::memory_order_relaxed)
             ? "SVT-AV1 (AV1)" : "FFmpeg av1_vaapi (AV1 VA-API)";
}

}  // namespace minirtc
