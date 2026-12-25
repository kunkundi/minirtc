#include "h264_bitstream_parser.h"
#include "native_nv12_frame.h"
#include "syntax.h"
#include "video_decoder_factory.h"

namespace minirtc::vaapi {
namespace {

class VaDecoder final : public MediaCodec {
 public:
  VaDecoder(std::shared_ptr<SystemClock> clock, VideoCodecType codec,
            bool native)
      : clock_(std::move(clock)), codec_(codec) {
    if (native) pool_ = NativeNv12FramePool::Create();
  }
  std::string GetDecoderName() const override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->GetDecoderName();
    return codec_ == VideoCodecType::H264 ? "VA-API (H.264)" : "VA-API (H.265)";
  }
  bool Open() { return device_.Open(codec_, false); }
  int Init() override {
    LOG_INFO("Using {} decoder on {}", GetDecoderName(), device_.path);
    return 0;
  }
  void RecoverAtKeyFrame() override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->RecoverAtKeyFrame();
    ResetParser();
    failed_delta_ = false;
  }

  int Decode(std::unique_ptr<ReceivedFrame> frame,
             std::function<void(const DecodedFrame*)> callback) override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->Decode(std::move(frame), callback);
    if (!frame || !frame->Buffer() || !frame->Size() ||
        frame->Size() > 32 * 1024 * 1024)
      return -1;
    device_.ClearBuffers();
    try {
      const auto* data = frame->Buffer();
      size_t size = frame->Size(), start = 0, prefix = 0;
      bool avc = codec_ == VideoCodecType::H264;
      Require(h26x::FindStartCode(data, size, 0, &start, &prefix));
      std::vector<Nal> nals;
      while (start < size) {
        size_t nal = start + prefix;
        size_t next = size;
        h26x::FindStartCode(data, size, nal, &next, &prefix);
        Require(next - nal > (avc ? 1 : 2) && !(data[nal] & 0x80) &&
                nals.size() < 512);
        if (!avc)
          Require(!(data[nal] & 1) && !(data[nal + 1] >> 3) &&
                  (data[nal + 1] & 7));
        nals.push_back({data + nal, unsigned(next - nal),
                        avc ? data[nal] & 31u : unsigned(data[nal] >> 1)});
        start = next;
      }
      Picture picture =
          avc ? avc_.Decode(device_, nals) : hevc_.Decode(device_, nals);
      if (avc) {
        color_.ParseColorInfo(data, size);
        picture.color = color_.Color();
      }
      if (!callback || picture.surface == VA_INVALID_SURFACE) return 0;
      int w = picture.width, h = picture.height;
      using Native =
          std::unique_ptr<NativeNv12Frame, void (*)(NativeNv12Frame*)>;
      Native native(pool_ ? pool_->Acquire(w, h) : nullptr,
                    [](NativeNv12Frame* f) { f->Release(); });
      Require(!pool_ || native);
      DecodedFrame out;
      if (native) {
        out.SetNativeFrame(native->Descriptor());
        out.SetSize(native->Size());
        out.SetWidth(w);
        out.SetHeight(h);
      } else
        out = DecodedFrame(size_t(w) * h * 3 / 2, w, h);
      auto* pixels = native ? native->YPlane() : out.MutableBuffer();
      Require(device_.Download(picture.surface, pixels, w, h));
      picture.color.Normalize(pixels, w, h);
      out.SetDecodedWidth(w);
      out.SetDecodedHeight(h);
      out.SetCapturedTimestamp(frame->CapturedTimestamp());
      out.SetReceivedTimestamp(frame->ReceivedTimestamp());
      out.SetDecodedTimestamp(clock_->CurrentTime());
      if (frame->IsKeyFrame()) failed_delta_ = false;
      callback(&out);
      return 0;
    } catch (const InvalidStream&) {
      ResetParser();
      // A damaged delta is recoverable on the next IDR. Unsupported keyframe
      // syntax or repeated failures must not loop requesting identical IDRs.
      if (!frame->IsKeyFrame() && !failed_delta_) {
        failed_delta_ = true;
        return -1;
      }
      std::shared_ptr<MediaCodec> codec =
          VideoDecoderFactory::CreateLinuxFallbackDecoder(clock_, codec_,
                                                          bool(pool_));
      if (!codec) return -1;
      LOG_WARN("VA-API decode failed, switching to {}",
               codec->GetDecoderName());
      std::atomic_store(&fallback_, codec);
      device_.Close();
      if (!frame->IsKeyFrame()) return -1;
      return codec->Decode(std::move(frame), callback);
    }
  }

 private:
  void ResetParser() {
    avc_ = {};
    hevc_ = {};
    color_.Reset();
    device_.ClearBuffers();
  }

  std::shared_ptr<SystemClock> clock_;
  VideoCodecType codec_;
  Device device_;
  bool failed_delta_ = false;
  std::shared_ptr<MediaCodec> fallback_;
  AvcParser avc_;
  HevcParser hevc_;
  H264BitstreamParser color_;
  std::shared_ptr<NativeNv12FramePool> pool_;
};
}  // namespace

std::unique_ptr<MediaCodec> Decoder(std::shared_ptr<SystemClock> clock,
                                    VideoCodecType codec, bool native) {
  auto decoder = std::make_unique<VaDecoder>(std::move(clock), codec, native);
  if (!decoder->Open()) return nullptr;
  return decoder;
}

}  // namespace minirtc::vaapi
