#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <optional>

#include "device.h"
#include "headers.h"
#include "task_queue.h"
#include "video_encoder_factory.h"
#include "video_frame_rate.h"

namespace minirtc::vaapi {
namespace {

// A driver can block in upload, submission, sync or bitstream mapping and
// still report success after the kernel resets the GPU. Keep every object
// used by the driver separate from the transport and its output callback.
class HardwareEncoder {
 public:
  explicit HardwareEncoder(VideoCodecType codec) : codec_(codec) {}

  std::optional<EncodedFrame> Encode(const RawFrame& input, int bitrate, int fps,
                                     bool force, const std::atomic_bool& failed) {
    const int w = input.Width(), h = input.Height();
    const bool resize = w != device_.width || h != device_.height;
    if (input.IsDetailRepeat() && (resize || !index_ || index_ >= interval_))
      return EncodedFrame{};
    if (resize) {
      device_.stage = "resize";
      if (FitVideoResolution(w, h, 0, 0, device_.limits) != std::make_pair(w, h) ||
          !device_.Configure(w, h, 3))
        return std::nullopt;
      index_ = 0;
    }
    bitrate_ = bitrate;
    fps_ = fps;
    if (force || index_ >= interval_) index_ = 0;
    const bool key = !index_;
    if (failed || !device_.Upload(input)) return std::nullopt;
    device_.stage = "parameters";
    device_.ClearBuffers();
    auto output = device_.Add(VAEncCodedBufferType, nullptr, w * h * 2 + 65536);
    if (codec_ == VideoCodecType::H264)
      H264(output);
    else
      Hevc(output);
    if (failed || !device_.Submit(device_.surfaces[0])) return std::nullopt;
    int qp = 0;
    if (failed || !device_.ReadBitstream(bytes_, qp)) return std::nullopt;
    if (key && codec_ == VideoCodecType::H265 &&
        !Header::FixHevcWindow(bytes_, w, h))
      return std::nullopt;
    ++index_;
    EncodedFrame frame(bytes_.data(), bytes_.size(), w, h);
    frame.SetFrameType(key ? kVideoFrameKey : kVideoFrameDelta);
    frame.SetEncodedWidth(w);
    frame.SetEncodedHeight(h);
    frame.SetCapturedTimestamp(input.CapturedTimestamp());
    if (qp > 0 && qp <= 51)
      frame.SetQp(qp, 0, 51, true, !key && limit_delta_qp_ ? kDesktopMaxQp : -1);
    return frame;
  }

  Device device_;
  int interval_ = 0;
  bool limit_delta_qp_ = false;

 private:
  template <typename T>
  void Misc(VAEncMiscParameterType type, const T& value) {
    struct {
      VAEncMiscParameterType type;
      T data;
    } param{type, value};
    static_assert(offsetof(decltype(param), data) ==
                  sizeof(VAEncMiscParameterBuffer));
    device_.Add(VAEncMiscParameterBufferType, param);
  }
  void Rate() {
    VAEncMiscParameterRateControl rc{};
    rc.bits_per_second = bitrate_;
    rc.target_percentage = device_.rate_control == VA_RC_VBR ? 90 : 100;
    rc.window_size = 500;
    rc.initial_qp = 26;
    if (index_ && limit_delta_qp_) rc.max_qp = kDesktopMaxQp;
    rc.rc_flags.bits.disable_frame_skip = 1;
    Misc(VAEncMiscParameterTypeRateControl, rc);
    VAEncMiscParameterFrameRate fr{};
    fr.framerate = fps_;
    Misc(VAEncMiscParameterTypeFrameRate, fr);
  }

  // Low delay IP stream. Surface zero receives NV12. The other two
  // alternate between reconstruction and the previous reference picture.
  void H264(VABufferID output) {
    int w = device_.width, h = device_.height;
    int cols = (w + 15) / 16, rows = (h + 15) / 16;
    if (!index_) {
      VAEncSequenceParameterBufferH264 seq{};
      seq.level_idc = 52;
      seq.intra_period = seq.intra_idr_period = interval_;
      seq.ip_period = 1;
      seq.bits_per_second = bitrate_;
      seq.max_num_ref_frames = 1;
      seq.picture_width_in_mbs = cols;
      seq.picture_height_in_mbs = rows;
      auto& flags = seq.seq_fields.bits;
      flags.chroma_format_idc = 1;
      flags.frame_mbs_only_flag = flags.direct_8x8_inference_flag = 1;
      flags.log2_max_frame_num_minus4 =
          flags.log2_max_pic_order_cnt_lsb_minus4 = 12;
      seq.frame_crop_right_offset = (16 * cols - w) / 2;
      seq.frame_crop_bottom_offset = (16 * rows - h) / 2;
      seq.frame_cropping_flag =
          seq.frame_crop_right_offset || seq.frame_crop_bottom_offset;
      seq.vui_parameters_present_flag = 1;
      seq.vui_fields.bits.timing_info_present_flag = 1;
      seq.num_units_in_tick = 1;
      seq.time_scale = fps_ * 2;
      device_.Add(VAEncSequenceParameterBufferType, seq);
      AvcHeaders(device_, seq);
    }
    Rate();
    VAEncPictureParameterBufferH264 pic{};
    VAPictureH264 invalid{};
    invalid.picture_id = VA_INVALID_SURFACE;
    invalid.flags = VA_PICTURE_H264_INVALID;
    std::fill_n(pic.ReferenceFrames, 16, invalid);
    pic.CurrPic.picture_id = device_.surfaces[1 + index_ % 2];
    pic.CurrPic.frame_idx = pic.frame_num = index_;
    pic.CurrPic.TopFieldOrderCnt = pic.CurrPic.BottomFieldOrderCnt = 2 * index_;
    pic.CurrPic.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    if (index_) pic.ReferenceFrames[0] = previous_h264_;
    previous_h264_ = pic.CurrPic;
    pic.coded_buf = output;
    pic.pic_init_qp = 26;
    pic.pic_fields.bits.idr_pic_flag = !index_;
    pic.pic_fields.bits.reference_pic_flag = 1;
    pic.pic_fields.bits.entropy_coding_mode_flag =
        device_.profile != VAProfileH264ConstrainedBaseline;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    device_.Add(VAEncPictureParameterBufferType, pic);

    VAEncSliceParameterBufferH264 slice{};
    slice.num_macroblocks = cols * rows;
    slice.macroblock_info = VA_INVALID_ID;
    slice.slice_type = index_ ? 0 : 2;
    slice.pic_order_cnt_lsb = 2 * index_;
    if (!index_) idr_id_ ^= 1;
    slice.idr_pic_id = idr_id_;
    std::fill_n(slice.RefPicList0, 32, invalid);
    std::fill_n(slice.RefPicList1, 32, invalid);
    slice.RefPicList0[0] = pic.ReferenceFrames[0];
    AvcSlice(device_, index_, idr_id_);
    device_.Add(VAEncSliceParameterBufferType, slice);
  }

  void Hevc(VABufferID output) {
    int w = device_.width, h = device_.height;
    const int ctu = device_.ctu_size;
    if (!index_) {
      VAEncSequenceParameterBufferHEVC seq{};
      seq.general_profile_idc = 1;
      seq.general_level_idc = 153;
      seq.intra_period = seq.intra_idr_period = interval_;
      seq.ip_period = 1;
      seq.bits_per_second = bitrate_;
      seq.pic_width_in_luma_samples = (w + 7) & ~7;
      seq.pic_height_in_luma_samples = (h + 7) & ~7;
      seq.seq_fields.bits.chroma_format_idc = 1;
      seq.seq_fields.bits.low_delay_seq = 1;
      seq.seq_fields.bits.strong_intra_smoothing_enabled_flag =
          device_.hevc_smoothing;
      seq.seq_fields.bits.amp_enabled_flag = device_.hevc_amp;
      seq.log2_diff_max_min_luma_coding_block_size =
          ctu == 64 ? 3 : (ctu == 32 ? 2 : 1);
      seq.log2_diff_max_min_transform_block_size = 3;
      seq.max_transform_hierarchy_depth_inter = 2;
      seq.max_transform_hierarchy_depth_intra = 2;
      seq.vui_parameters_present_flag = 1;
      seq.vui_fields.bits.vui_timing_info_present_flag = 1;
      seq.vui_num_units_in_tick = 1;
      seq.vui_time_scale = fps_;
      device_.Add(VAEncSequenceParameterBufferType, seq);
      HevcHeaders(device_, seq);
    }
    Rate();
    VAEncPictureParameterBufferHEVC pic{};
    VAPictureHEVC invalid{};
    invalid.picture_id = VA_INVALID_SURFACE;
    invalid.flags = VA_PICTURE_HEVC_INVALID;
    std::fill_n(pic.reference_frames, 15, invalid);
    pic.decoded_curr_pic.picture_id = device_.surfaces[1 + index_ % 2];
    pic.decoded_curr_pic.pic_order_cnt = index_;
    if (index_) {
      pic.reference_frames[0] = previous_hevc_;
      pic.reference_frames[0].flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
    }
    previous_hevc_ = pic.decoded_curr_pic;
    pic.coded_buf = output;
    pic.collocated_ref_pic_index = 0xff;
    pic.pic_init_qp = 26;
    pic.nal_unit_type = index_ ? 1 : 19;
    pic.pic_fields.bits.idr_pic_flag = !index_;
    pic.pic_fields.bits.coding_type = index_ ? 2 : 1;
    pic.pic_fields.bits.reference_pic_flag = 1;
    pic.pic_fields.bits.cu_qp_delta_enabled_flag = device_.hevc_cu_qp_delta;
    device_.Add(VAEncPictureParameterBufferType, pic);

    VAEncSliceParameterBufferHEVC slice{};
    slice.num_ctu_in_slice = ((w + ctu - 1) / ctu) * ((h + ctu - 1) / ctu);
    slice.slice_type = index_ ? 1 : 2;
    slice.max_num_merge_cand = 5;
    slice.slice_fields.bits.last_slice_of_pic_flag = 1;
    std::fill_n(slice.ref_pic_list0, 15, invalid);
    std::fill_n(slice.ref_pic_list1, 15, invalid);
    slice.ref_pic_list0[0] = pic.reference_frames[0];
    HevcSlice(device_, index_);
    device_.Add(VAEncSliceParameterBufferType, slice);
  }

  VideoCodecType codec_;
  int bitrate_ = 0, fps_ = 0, index_ = 0, idr_id_ = 0;
  VAPictureH264 previous_h264_{};
  VAPictureHEVC previous_hevc_{};
  std::vector<uint8_t> bytes_;
};

class VaEncoder final : public MediaCodec {
 public:
  VaEncoder(std::shared_ptr<SystemClock> clock, VideoCodecType codec)
      : clock_(std::move(clock)), codec_(codec),
        hardware_(std::make_shared<HardwareEncoder>(codec)) {}

  bool Open() { return hardware_->device_.Open(codec_, true); }
  int Init(const MediaCodecConfig& config) override {
    if (!hardware_ || worker_ || config.vaapi_encode_failed->load()) return -1;
    config_ = config;
    auto& device = hardware_->device_;
    limits_ = device.limits;
    hardware_->interval_ = std::clamp(config.key_frame_interval, 1, 32767);
    hardware_->limit_delta_qp_ = config.UseDesktopQualityPriority();
    const auto [w, h] =
        PrepareEncodeResolution(config.init_width, config.init_height);
    if (SetTargetBitrate(config.init_bitrate) ||
        SetTargetFrameRate(config.max_frame_rate) ||
        !device.Configure(w, h, 3))
      return -1;
    worker_ = std::make_unique<TaskQueue>("VA-API encode");
    LOG_INFO("Using {} encoder on {}: {}x{} at {} fps, {} bps, {} {}, CTU={}",
             GetEncoderName(), device.path, w, h, config.max_frame_rate,
             bitrate_.load(), device.entrypoint == VAEntrypointEncSliceLP
                 ? "EncSliceLP" : "EncSlice",
             device.rate_control == VA_RC_VBR ? "VBR" : "CBR",
             codec_ == VideoCodecType::H265 ? device.ctu_size : 16);
    return 0;
  }

  std::string GetEncoderName() const override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->GetEncoderName();
    return codec_ == VideoCodecType::H264 ? "VA-API (H.264)" : "VA-API (H.265)";
  }

  VideoResolutionLimits GetEncoderResolutionLimits() const override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->GetEncoderResolutionLimits();
    return limits_;
  }
  int GetResolution(int* width, int* height) const override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->GetResolution(width, height);
    if (!width_) return -1;
    *width = width_;
    *height = height_;
    return 0;
  }
  bool SupportsNativeFrameInput(
      MiniRtcNativeVideoFrameType type) const override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->SupportsNativeFrameInput(type);
    return type == MiniRtcNativeVideoFrameCpuNv12;
  }
  int ForceIdr() override {
    if (auto codec = std::atomic_load(&fallback_)) return codec->ForceIdr();
    force_ = true;
    return 0;
  }
  int SetTargetBitrate(int bitrate) override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->SetTargetBitrate(bitrate);
    if (bitrate <= 0 || config_.max_bitrate <= 0) return -1;
    bitrate_ = ClampEncoderTargetBitrate(bitrate, config_.max_bitrate);
    return 0;
  }
  int SetTargetFrameRate(int fps) override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->SetTargetFrameRate(fps);
    if (fps < 1 || fps > kMaxVideoFrameRate) return -1;
    fps_ = fps;
    return 0;
  }
  bool SupportsDetailRepeat() const override {
    if (auto codec = std::atomic_load(&fallback_))
      return codec->SupportsDetailRepeat();
    return true;
  }

  int Encode(const RawFrame& input,
             std::function<int(const EncodedFrame&)> callback) override {
    auto codec = std::atomic_load(&fallback_);
    if (!codec) {
      MiniRtcCpuNv12Frame planes;
      if (!input.GetCpuNv12(planes) ||
          uint64_t(input.Width()) * input.Height() > kMaxVideoPixels)
        return -1;
      if (input.IsDetailRepeat() && force_) return 0;
      if (!config_.vaapi_encode_failed->load()) {
        if (!worker_) return -1;
        if (auto frame = EncodeHardware(input)) {
          if (frame->Size()) {
            width_ = frame->EncodedWidth();
            height_ = frame->EncodedHeight();
            frame->SetEncodedTimestamp(clock_->CurrentTime());
            if (callback) callback(*frame);
          }
          return 0;
        }
        // Even if no replacement can be opened, never resubmit to this
        // device after a reset or re-enable it on a live settings change.
        config_.vaapi_encode_failed->store(true);
      }
      if (worker_) {
        // Both joining the worker and closing its VA display can block
        // until the kernel resets the GPU. Keep disconnect independent.
        std::thread([queue = std::move(worker_),
                     hw = std::move(hardware_)]() mutable {
          queue.reset();
          hw.reset();
        }).detach();
      }
      if (clock_->CurrentTimeMs() < retry_fallback_ms_) return -1;
      config_.init_width = input.Width();
      config_.init_height = input.Height();
      config_.init_bitrate = config_.average_bitrate = bitrate_;
      config_.max_frame_rate = fps_;
      codec = VideoEncoderFactory::CreateLinuxFallbackEncoder(clock_, config_,
                                                              codec_);
      if (!codec) {
        retry_fallback_ms_ = clock_->CurrentTimeMs() + 1000;
        LOG_ERROR("No Linux fallback for {}", GetEncoderName());
        return -1;
      }
      LOG_WARN("VA-API encode failed, switching to {}", codec->GetEncoderName());
      std::atomic_store(&fallback_, codec);
      if (input.IsDetailRepeat()) return 0;
    }
    if (auto* native = input.NativeFrame();
        native && !codec->SupportsNativeFrameInput(native->type)) {
      RawFrame cpu = input;
      if (!cpu.MaterializeNativeFrame()) return -1;
      return codec->Encode(cpu, std::move(callback));
    }
    return codec->Encode(input, std::move(callback));
  }

 private:
  std::optional<EncodedFrame> EncodeHardware(const RawFrame& input) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto deadline = start + std::chrono::seconds(1);
    hardware_->device_.stage = "queued";
    std::packaged_task<std::optional<EncodedFrame>()> task(
        [hw = hardware_, input, bitrate = bitrate_.load(), fps = fps_.load(),
         force = force_.exchange(false), failed = config_.vaapi_encode_failed] {
          return hw->Encode(input, bitrate, fps, force, *failed);
        });
    auto result = task.get_future();
    if (!worker_->PostTask(std::move(task))) return std::nullopt;
    const bool ready = result.wait_until(deadline) == std::future_status::ready;
    const auto now = Clock::now();
    const bool timeout = !ready || now >= deadline;
    if (!timeout) {
      try {
        auto frame = result.get();
        if (frame) return frame;
      } catch (const std::exception& error) {
        LOG_WARN("VA-API encode task failed: {}", error.what());
      }
    }
    LOG_WARN("{} {} on {} at {} ({}x{}, {} ms), disabling VA-API encoding "
             "for this connection",
             GetEncoderName(), timeout ? "timed out" : "failed",
             hardware_->device_.path, hardware_->device_.stage.load(), input.Width(),
             input.Height(), std::chrono::duration_cast<std::chrono::milliseconds>(
                 now - start).count());
    return std::nullopt;
  }

  std::shared_ptr<SystemClock> clock_;
  VideoCodecType codec_;
  std::shared_ptr<HardwareEncoder> hardware_;
  std::unique_ptr<TaskQueue> worker_;
  MediaCodecConfig config_;
  std::shared_ptr<MediaCodec> fallback_;
  VideoResolutionLimits limits_;
  int64_t retry_fallback_ms_ = 0;
  int width_ = 0, height_ = 0;
  std::atomic<int> bitrate_{0}, fps_{0};
  std::atomic<bool> force_{false};
};
}  // namespace

std::unique_ptr<MediaCodec> Encoder(std::shared_ptr<SystemClock> clock,
                                    VideoCodecType codec) {
  auto encoder = std::make_unique<VaEncoder>(std::move(clock), codec);
  if (!encoder->Open()) return nullptr;
  return encoder;
}

}  // namespace minirtc::vaapi
