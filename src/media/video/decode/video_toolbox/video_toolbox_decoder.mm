#include "video_toolbox_decoder.h"
#include <CoreMedia/CoreMedia.h>
#include <TargetConditionals.h>
#include <VideoToolbox/VideoToolbox.h>
#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "av1_temporal_unit.h"
#include "dav1d/dav1d_av1_decoder.h"
#include "h26x_bitstream.h"
#include "minirtc_types.h"
#include "native_video_frame.h"
#include "cv_pixel_buffer_frame.h"

// #define SAVE_DECODED_NV12_STREAM
// #define SAVE_RECEIVED_H264_STREAM

namespace minirtc {
namespace {

struct NaluUnit {
  const uint8_t* data;
  size_t size;
};

enum ParameterKind { kVps, kSps, kPps };

struct ParameterSet {
  uint32_t parent_id;
  std::vector<uint8_t> bytes;
};
using ParameterSetRef = std::shared_ptr<const ParameterSet>;
using PictureParameterSets = std::array<ParameterSetRef, 3>;

bool ReadParameterIds(h26x::BitReader& bits, bool hevc, ParameterKind kind,
                      uint32_t& id, uint32_t& parent) {
  if (kind == kVps) return bits.ReadBits(4, &id);
  if (kind == kPps) {
    return bits.ReadUnsignedGolomb(&id) && id <= (hevc ? 63u : 255u) &&
           bits.ReadUnsignedGolomb(&parent) && parent <= (hevc ? 15u : 31u);
  }
  if (hevc) {
    uint32_t sub_layers;
    if (!bits.ReadBits(4, &parent) || !bits.ReadBits(3, &sub_layers) ||
        !bits.SkipBits(1) || !h26x::SkipHevcProfileTierLevel(bits, sub_layers)) return false;
  } else if (!bits.SkipBits(24)) {
    return false;
  }
  return bits.ReadUnsignedGolomb(&id) && id <= (hevc ? 15u : 31u);
}

bool ReadSlicePpsId(NaluUnit nalu, bool hevc, unsigned type, uint32_t& pps_id) {
  const size_t header = hevc ? 2 : 1;
  // Only the first few header fields precede the PPS ID. Avoid unescaping
  // the whole slice, which can be several megabytes for a desktop keyframe.
  const size_t prefix_size = std::min<size_t>(nalu.size - header, 32);
  const auto rbsp = h26x::ParseRbsp(nalu.data + header, prefix_size);
  h26x::BitReader bits(rbsp.data(), rbsp.size());
  if (hevc) {
    if (!bits.SkipBits(type >= 16 && type <= 23 ? 2 : 1)) return false;
  } else {
    uint32_t first_mb, slice_type;
    if (!bits.ReadUnsignedGolomb(&first_mb) || !bits.ReadUnsignedGolomb(&slice_type)) return false;
  }
  return bits.ReadUnsignedGolomb(&pps_id);
}

enum class Recovery { None, Backlog, DecodeError, FormatChanged };

const char* RecoveryName(Recovery reason) {
  switch (reason) {
    case Recovery::None: return "initial";
    case Recovery::Backlog: return "backlog_recovery";
    case Recovery::DecodeError: return "decode_error";
    case Recovery::FormatChanged: return "format_changed";
  }
}

std::vector<NaluUnit> ExtractNalUnits(const uint8_t* buffer, size_t size) {
  std::vector<NaluUnit> nalus;

  size_t payload = size;
  for (size_t i = 0; i + 2 < size;) {
    if (buffer[i] || buffer[i + 1]) {
      ++i;
      continue;
    }
    size_t prefix = 0;
    if (buffer[i + 2] == 1) {
      prefix = 3;
    } else if (buffer[i + 2] == 0 && i + 3 < size && buffer[i + 3] == 1) {
      prefix = 4;
    } else {
      ++i;
      continue;
    }
    if (i > payload) nalus.push_back({buffer + payload, i - payload});
    i += prefix;
    payload = i;
  }
  if (payload < size) nalus.push_back({buffer + payload, size - payload});
  return nalus;
}

OSStatus CreateAv1Description(const Av1Sequence& sequence,
                              CMVideoFormatDescriptionRef* description) {
  const auto record = sequence.ConfigurationRecord();
  CFDataRef data = CFDataCreate(nullptr, record.data(), record.size());
  if (!data) return kVTAllocationFailedErr;
  const void* atom_key = CFSTR("av1C");
  const void* atom_value = data;
  CFDictionaryRef atoms = CFDictionaryCreate(nullptr, &atom_key, &atom_value, 1,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFRelease(data);
  if (!atoms) return kVTAllocationFailedErr;
  const void* key = kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms;
  const void* value = atoms;
  CFDictionaryRef extensions = CFDictionaryCreate(nullptr, &key, &value, 1,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFRelease(atoms);
  if (!extensions) return kVTAllocationFailedErr;
  OSStatus status = CMVideoFormatDescriptionCreate(nullptr, kCMVideoCodecType_AV1,
      sequence.width, sequence.height, extensions, description);
  CFRelease(extensions);
  return status;
}

}  // namespace

class VideoToolboxDecoder::Impl {
 public:
  Impl(std::shared_ptr<SystemClock> clock, bool native_video_output, VideoCodecType codec);
  ~Impl();

  void RecoverAtKeyFrame() { RequestRecovery(Recovery::Backlog); }
  int Init();
  int Decode(std::unique_ptr<ReceivedFrame> frame,
             std::function<void(const DecodedFrame*)> on_decoded_cb);
  std::string GetDecoderName() const;

 private:
  void CloseSession();
  bool CreateSession();
  void RequestRecovery(Recovery reason) {
    Recovery expected = Recovery::None;
    recovery_.compare_exchange_strong(expected, reason);
  }
  bool StoreParameterSet(ParameterKind kind, NaluUnit nalu);
  bool UpdateH26xFormat(const PictureParameterSets& sets);
  bool PrepareNalus(const uint8_t* data, size_t size,
                    std::vector<uint8_t>& sample_data, bool& is_keyframe,
                    PictureParameterSets& picture_sets);
  int UseSoftware(std::unique_ptr<ReceivedFrame> frame,
                  std::function<void(const DecodedFrame*)> callback, bool key);
  static void DecodeCallback(void* decompression_output_ref_con, void* source_frame_ref_con,
                             OSStatus status, VTDecodeInfoFlags info_flags,
                             CVImageBufferRef image_buffer, CMTime pts, CMTime duration);

 private:
  std::shared_ptr<SystemClock> clock_;
  const bool native_video_output_;
  const bool hevc_;
  const bool av1_;
  Av1Sequence av1_sequence_;
  std::shared_ptr<Dav1dAv1Decoder> fallback_;
  std::atomic<bool> decode_failed_{false};
  std::atomic<uint64_t> submitted_frame_count_{0};
  std::atomic<uint64_t> decoded_frame_count_{0};
  std::atomic<Recovery> recovery_{Recovery::None};
  struct FrameTimestamps {
    int64_t captured_us;
    int64_t received_us;
    std::function<void(const DecodedFrame*)> on_decoded;
  };
  std::mutex timestamps_mutex_;
  std::unordered_map<uintptr_t, FrameTimestamps> pending_timestamps_;
  uintptr_t next_frame_id_ = 0;

  VTDecompressionSessionRef decompression_session_;
  CMVideoFormatDescriptionRef format_desc_;
  std::array<std::unordered_map<uint32_t, ParameterSetRef>, 3> parameter_sets_;
  PictureParameterSets format_sets_{};

  FILE* file_nv12_ = nullptr;
  FILE* file_h264_ = nullptr;
  std::string h264_file_name_;
  std::string nv12_file_name_;
};

VideoToolboxDecoder::Impl::Impl(std::shared_ptr<SystemClock> clock,
                               bool native_video_output, VideoCodecType codec)
    : clock_(std::move(clock)),
      native_video_output_(native_video_output),
      hevc_(codec == VideoCodecType::H265),
      av1_(codec == VideoCodecType::AV1),
      decompression_session_(nullptr),
      format_desc_(nullptr) {}

VideoToolboxDecoder::Impl::~Impl() {
  CloseSession();
  if (format_desc_) CFRelease(format_desc_);

#ifdef SAVE_DECODED_NV12_STREAM
  if (file_nv12_) {
    fflush(file_nv12_);
    file_nv12_ = nullptr;
  }
#endif

#ifdef SAVE_RECEIVED_H264_STREAM
  if (file_h264_) {
    fflush(file_h264_);
    file_h264_ = nullptr;
  }
#endif
}

int VideoToolboxDecoder::Impl::Init() {
#if defined(SAVE_DECODED_NV12_STREAM) || defined(SAVE_RECEIVED_H264_STREAM)
#if defined(MINIRTC_IOS)
  std::string log_dir = std::string(getenv("TMPDIR")) + "/CrossDesk/";
#else
  std::string log_dir = std::string(getenv("HOME")) + "/Library/Logs/CrossDesk/";
  // Create directory if not exists
  std::string mkdir_cmd = "mkdir -p " + log_dir;
  system(mkdir_cmd.c_str());
#endif
#endif

#ifdef SAVE_DECODED_NV12_STREAM
  nv12_file_name_ =
      log_dir + "decoded_nv12_stream_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  file_nv12_ = fopen(nv12_file_name_.c_str(), "w+b");
  if (!file_nv12_) {
    LOG_WARN("Fail to open {}", nv12_file_name_.c_str());
  }
#endif

#ifdef SAVE_RECEIVED_H264_STREAM
  if (!hevc_ && !av1_) {
    h264_file_name_ =
        log_dir + "received_h264_stream_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".h264";
    file_h264_ = fopen(h264_file_name_.c_str(), "w+b");
    if (!file_h264_) {
      LOG_WARN("Fail to open {}", h264_file_name_.c_str());
    }
  }
#endif
  return 0;
}

int VideoToolboxDecoder::Impl::Decode(
    std::unique_ptr<ReceivedFrame> received_frame,
    std::function<void(const DecodedFrame*)> on_receive_decoded_frame) {
  if (!received_frame) {
    LOG_ERROR("Received frame is null");
    return -1;
  }

  const uint8_t* data = received_frame->Buffer();
  size_t size = received_frame->Size();

#ifdef SAVE_RECEIVED_H264_STREAM
  if (file_h264_) {
    fwrite((unsigned char*)data, 1, size, file_h264_);
  }
#endif

  if (!data || !size) return -1;
  bool is_keyframe = false;
  std::vector<uint8_t> nal_sample;
  if (av1_) {
    if (auto fallback = std::atomic_load(&fallback_))
      return fallback->Decode(std::move(received_frame), std::move(on_receive_decoded_frame));
    Av1TemporalUnit unit;
    if (!ReadAv1TemporalUnit(data, size, av1_sequence_, unit)) return -1;
    if (unit.sequence_changed && decompression_session_) RequestRecovery(Recovery::FormatChanged);
    if (!unit.has_picture) return 0;
    is_keyframe = unit.key_frame;
    if (decode_failed_.load())
      return UseSoftware(std::move(received_frame), std::move(on_receive_decoded_frame), is_keyframe);
  } else {
    PictureParameterSets sets{};
    if (!PrepareNalus(data, size, nal_sample, is_keyframe, sets)) return -1;
    if (!sets[kPps]) return 0;  // Parameter sets can arrive before the picture.
    if (sets != format_sets_ && !UpdateH26xFormat(sets)) return -1;
    data = nal_sample.data();
    size = nal_sample.size();
  }

  const Recovery reason = recovery_.load();
  if (!decompression_session_ || reason != Recovery::None) {
    // A replacement session cannot use pictures referenced by the old one.
    if (!is_keyframe || (av1_ && av1_sequence_.obu.empty())) return -1;
    LOG_INFO("Creating {} decompression session at keyframe, reason={}",
             GetDecoderName(), RecoveryName(reason));
    if (!CreateSession()) {
      if (av1_) return UseSoftware(std::move(received_frame), std::move(on_receive_decoded_frame), true);
      return -1;
    }
  }

  CMBlockBufferRef block_buffer = nullptr;
  OSStatus status = CMBlockBufferCreateWithMemoryBlock(
      kCFAllocatorDefault, nullptr, size, kCFAllocatorDefault,
      nullptr, 0, size, 0, &block_buffer);
  if (status != kCMBlockBufferNoErr) {
    LOG_ERROR("Failed to create block buffer, status: {}", status);
    return -1;
  }
  status = CMBlockBufferReplaceDataBytes(data, block_buffer, 0, size);
  if (status != kCMBlockBufferNoErr) {
    LOG_ERROR("Failed to copy sample data into block buffer, status: {}", status);
    CFRelease(block_buffer);
    return -1;
  }

  CMSampleBufferRef sample_buffer = nullptr;
  CMSampleTimingInfo timing = {};
  timing.duration = kCMTimeInvalid;
  timing.presentationTimeStamp = CMTimeMake(received_frame->ReceivedTimestamp(), 1'000'000);
  timing.decodeTimeStamp = kCMTimeInvalid;
  // A compressed video access unit is one sample. Supplying zero sample-size
  // entries creates a formally valid CMSampleBuffer whose sample size can be
  // reported as zero, which VideoToolbox accepts without producing output.
  const size_t sample_size = size;
  status = CMSampleBufferCreateReady(nullptr, block_buffer, format_desc_, 1, 1,
                                     &timing, 1, &sample_size, &sample_buffer);
  CFRelease(block_buffer);
  if (status != noErr) {
    LOG_ERROR("Failed to create sample buffer, status: {}", status);
    return -1;
  }

  CFArrayRef attachments =
      CMSampleBufferGetSampleAttachmentsArray(sample_buffer, true);
  if (attachments && CFArrayGetCount(attachments) > 0) {
    auto attachment = static_cast<CFMutableDictionaryRef>(
        const_cast<void*>(CFArrayGetValueAtIndex(attachments, 0)));
    CFDictionarySetValue(attachment, kCMSampleAttachmentKey_DisplayImmediately,
                         kCFBooleanTrue);
    CFDictionarySetValue(attachment, kCMSampleAttachmentKey_NotSync,
                         is_keyframe ? kCFBooleanFalse : kCFBooleanTrue);
  }

  uintptr_t frame_id;
  {
    std::lock_guard lock(timestamps_mutex_);
    frame_id = ++next_frame_id_;
    pending_timestamps_[frame_id] = {received_frame->CapturedTimestamp(),
                                     received_frame->ReceivedTimestamp(),
                                     std::move(on_receive_decoded_frame)};
  }
  VTDecodeInfoFlags decode_flags = 0;
  status = VTDecompressionSessionDecodeFrame(decompression_session_, sample_buffer,
                                             kVTDecodeFrame_EnableAsynchronousDecompression,
                                             reinterpret_cast<void*>(frame_id), &decode_flags);
  if (status != noErr || (decode_flags & kVTDecodeInfo_FrameDropped)) {
    std::lock_guard lock(timestamps_mutex_);
    pending_timestamps_.erase(frame_id);
  }
  CFRelease(sample_buffer);
  if (status != noErr) {
    RequestRecovery(Recovery::DecodeError);
    if (av1_) decode_failed_.store(true);
    LOG_ERROR("VTDecompressionSessionDecodeFrame failed, status: {}", status);
  } else {
    const uint64_t frame_count = ++submitted_frame_count_;
    if (frame_count == 1 || frame_count % 300 == 0) {
      LOG_DEBUG("VideoToolbox submitted frame {}, sample_size={}, keyframe={}",
               frame_count, sample_size, is_keyframe);
    }
  }
  return (status == noErr) ? 0 : -1;
}

bool VideoToolboxDecoder::Impl::StoreParameterSet(ParameterKind kind, NaluUnit nalu) {
  // Parameter-set RBSP ends in a stop bit. Annex B trailing_zero_8bits
  // belong to the byte stream and are not part of the configuration record.
  const size_t header = hevc_ ? 2 : 1;
  while (nalu.size > header && nalu.data[nalu.size - 1] == 0) --nalu.size;
  if (nalu.size <= header || nalu.size > UINT16_MAX) return false;
  const auto rbsp = h26x::ParseRbsp(nalu.data + header, nalu.size - header);
  h26x::BitReader bits(rbsp.data(), rbsp.size());
  uint32_t id, parent = 0;
  if (!ReadParameterIds(bits, hevc_, kind, id, parent)) return false;
  auto& cached = parameter_sets_[kind][id];
  if (!cached || !std::equal(nalu.data, nalu.data + nalu.size,
                             cached->bytes.begin(), cached->bytes.end())) {
    cached = std::make_shared<ParameterSet>(
        ParameterSet{parent, {nalu.data, nalu.data + nalu.size}});
  }
  return true;
}

bool VideoToolboxDecoder::Impl::PrepareNalus(const uint8_t* data, size_t size,
    std::vector<uint8_t>& sample_data, bool& is_keyframe, PictureParameterSets& picture_sets) {
  bool has_parameters = false;
  sample_data.reserve(size);
  for (const auto& nalu : ExtractNalUnits(data, size)) {
    if (nalu.size > UINT32_MAX ||
        (hevc_ && (nalu.size < 2 || (nalu.data[0] & 0x80) || !(nalu.data[1] & 7)))) {
      return false;
    }
    const unsigned type = hevc_ ? (nalu.data[0] >> 1) & 0x3f : nalu.data[0] & 0x1f;
    if (hevc_ ? (type >= 32 && type <= 34) : (type == 7 || type == 8)) {
      const auto kind = static_cast<ParameterKind>(hevc_ ? type - 32 : type - 7 + kSps);
      if (!StoreParameterSet(kind, nalu)) return false;
      has_parameters = true;
      continue;
    }

    // HEVC random access pictures include BLA, IDR and CRA.
    is_keyframe |= hevc_ ? (type >= 16 && type <= 21) : type == 5;
    // Resolve the first slice's PPS -> SPS -> VPS at its position in the
    // access unit. H.264 data partitions B and C follow partition A.
    const bool slice_header = hevc_ ? type <= 31 : (type == 1 || type == 2 || type == 5);
    if (slice_header && !picture_sets[kPps]) {
      uint32_t id;
      if (!ReadSlicePpsId(nalu, hevc_, type, id)) return false;
      for (int kind = kPps; kind >= (hevc_ ? kVps : kSps); --kind) {
        const auto it = parameter_sets_[kind].find(id);
        if (it == parameter_sets_[kind].end()) return false;
        picture_sets[kind] = it->second;
        id = it->second->parent_id;
      }
    }
    const uint32_t length = htonl(static_cast<uint32_t>(nalu.size));
    const auto* field = reinterpret_cast<const uint8_t*>(&length);
    sample_data.insert(sample_data.end(), field, field + sizeof(length));
    sample_data.insert(sample_data.end(), nalu.data, nalu.data + nalu.size);
  }
  return picture_sets[kPps] || has_parameters;
}

int VideoToolboxDecoder::Impl::UseSoftware(std::unique_ptr<ReceivedFrame> frame,
    std::function<void(const DecodedFrame*)> callback, bool key) {
  CloseSession();
  auto decoder = std::make_shared<Dav1dAv1Decoder>(clock_, native_video_output_);
  if (decoder->Init() != 0) return -1;
  std::atomic_store(&fallback_, decoder);
  LOG_WARN("VideoToolbox AV1 decode failed; switching to dav1d");
  return key ? decoder->Decode(std::move(frame), std::move(callback)) : -1;
}

std::string VideoToolboxDecoder::Impl::GetDecoderName() const {
  if (auto decoder = std::atomic_load(&fallback_)) return decoder->GetDecoderName();
  if (av1_) return "VideoToolbox (AV1)";
  return hevc_ ? "VideoToolbox (H.265)" : "VideoToolbox (H.264)";
}

void VideoToolboxDecoder::Impl::CloseSession() {
  if (decompression_session_) {
    VTDecompressionSessionWaitForAsynchronousFrames(decompression_session_);
    VTDecompressionSessionInvalidate(decompression_session_);
    CFRelease(decompression_session_);
    decompression_session_ = nullptr;
  }
  {
    std::lock_guard lock(timestamps_mutex_);
    pending_timestamps_.clear();
  }
}

bool VideoToolboxDecoder::Impl::UpdateH26xFormat(const PictureParameterSets& sets) {
  const uint8_t* data[3]{};
  size_t sizes[3]{};
  for (int kind = hevc_ ? kVps : kSps; kind <= kPps; ++kind) {
    data[kind] = sets[kind]->bytes.data();
    sizes[kind] = sets[kind]->bytes.size();
  }
  CMVideoFormatDescriptionRef candidate = nullptr;
  const OSStatus status = hevc_
      ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(
            nullptr, 3, data, sizes, 4, nullptr, &candidate)
      : CMVideoFormatDescriptionCreateFromH264ParameterSets(
            nullptr, 2, data + 1, sizes + 1, 4, &candidate);
  if (status != noErr) {
    LOG_ERROR("Failed to create {} format description: {}", GetDecoderName(), status);
    return false;
  }
  if (decompression_session_ && !CMFormatDescriptionEqual(format_desc_, candidate) &&
      !VTDecompressionSessionCanAcceptFormatDescription(decompression_session_, candidate)) {
    RequestRecovery(Recovery::FormatChanged);
  }
  if (format_desc_) CFRelease(format_desc_);
  format_desc_ = candidate;
  format_sets_ = sets;
  return true;
}

bool VideoToolboxDecoder::Impl::CreateSession() {
  CloseSession();
  // WaitForAsynchronousFrames above can deliver errors from the old session.
  // Clear them only after it has drained; callbacks never recreate a session.
  recovery_.store(Recovery::None);
  if (av1_) {
    if (format_desc_) CFRelease(format_desc_);
    format_desc_ = nullptr;
    const OSStatus status = CreateAv1Description(av1_sequence_, &format_desc_);
    if (status != noErr) {
      LOG_ERROR("Failed to create {} format description: {}", GetDecoderName(), status);
      return false;
    }
  }

  VTDecompressionOutputCallbackRecord callback = {};
  callback.decompressionOutputCallback = &DecodeCallback;
  callback.decompressionOutputRefCon = this;

  CFMutableDictionaryRef decoder_spec = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  // Leave the simulator free to select its available software decoder.
#if TARGET_OS_IOS && !TARGET_OS_SIMULATOR
  if (@available(iOS 17.0, *)) {
    CFDictionarySetValue(
        decoder_spec,
        (hevc_ || av1_) ? kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder
              : kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder,
        kCFBooleanTrue);
  }
#elif !TARGET_OS_IOS
  CFDictionarySetValue(
      decoder_spec, (hevc_ || av1_) ? kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder
                          : kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder,
      kCFBooleanTrue);
#endif

  CFMutableDictionaryRef output_attributes = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 3, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  int32_t pixel_format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  CFNumberRef pixel_format_number = CFNumberCreate(
      kCFAllocatorDefault, kCFNumberSInt32Type, &pixel_format);
  CFDictionarySetValue(output_attributes, kCVPixelBufferPixelFormatTypeKey,
                       pixel_format_number);
  CFDictionarySetValue(output_attributes, kCVPixelBufferMetalCompatibilityKey,
                       kCFBooleanTrue);
  CFDictionaryRef io_surface_properties = CFDictionaryCreate(
      kCFAllocatorDefault, nullptr, nullptr, 0,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(output_attributes, kCVPixelBufferIOSurfacePropertiesKey,
                       io_surface_properties);

  const OSStatus status = VTDecompressionSessionCreate(nullptr, format_desc_, decoder_spec,
                                                       output_attributes, &callback,
                                                       &decompression_session_);
  CFRelease(io_surface_properties);
  CFRelease(pixel_format_number);
  CFRelease(output_attributes);
  CFRelease(decoder_spec);
  if (status != noErr) {
    LOG_ERROR("Failed to create VideoToolbox decompression session, status: {}",
              status);
  }
  return status == noErr;
}

void VideoToolboxDecoder::Impl::DecodeCallback(void* decompression_output_ref_con,
                                               void* source_frame_ref_con, OSStatus status,
                                               VTDecodeInfoFlags info_flags,
                                               CVImageBufferRef image_buffer, CMTime pts,
                                               CMTime duration) {
  VideoToolboxDecoder::Impl* impl =
      static_cast<VideoToolboxDecoder::Impl*>(decompression_output_ref_con);
  if (!impl) {
    LOG_ERROR("Decode callback received null decompression output ref con");
    return;
  }

  FrameTimestamps timestamps{};
  {
    std::lock_guard lock(impl->timestamps_mutex_);
    const auto it =
        impl->pending_timestamps_.find(reinterpret_cast<uintptr_t>(source_frame_ref_con));
    if (it == impl->pending_timestamps_.end()) return;
    timestamps = std::move(it->second);
    impl->pending_timestamps_.erase(it);
  }

  if (status != noErr) {
    if (impl->av1_) impl->decode_failed_.store(true);
    impl->RequestRecovery(Recovery::DecodeError);
    LOG_ERROR("Decode callback received error status: {}", status);
    // The last frame before an idle interval may be the failed one.
    // Report asynchronous failure without waiting for another Decode.
    if (timestamps.on_decoded) timestamps.on_decoded(nullptr);
    return;
  }

  if (impl->recovery_.load() != Recovery::None) return;

  if (!image_buffer) {
    LOG_ERROR("Decode callback received null image buffer");
    return;
  }

  CVPixelBufferRef pixel_buffer = static_cast<CVPixelBufferRef>(image_buffer);
  const OSType pixel_format = CVPixelBufferGetPixelFormatType(pixel_buffer);
  if (!CVPixelBufferIsPlanar(pixel_buffer) ||
      CVPixelBufferGetPlaneCount(pixel_buffer) < 2 ||
      (pixel_format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
       pixel_format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)) {
    LOG_ERROR("Unexpected VideoToolbox output pixel format: {}, planes: {}",
              pixel_format, CVPixelBufferGetPlaneCount(pixel_buffer));
    return;
  }

  const uint32_t width = static_cast<uint32_t>(CVPixelBufferGetWidth(pixel_buffer));
  const uint32_t height = static_cast<uint32_t>(CVPixelBufferGetHeight(pixel_buffer));

  size_t frame_size;
  if (!GetNv12FrameSize(width, height, &frame_size)) return;
  DecodedFrame decoded_frame;
  MiniRtcNativeVideoFrame native_frame{};
  if (impl->native_video_output_) {
    // The IOSurface carries its range and color attachments to the display
    // layer. Only consumers requesting untagged NV12 need CPU normalization.
    native_frame = DescribePixelBuffer(pixel_buffer);
    decoded_frame.SetNativeFrame(&native_frame);
    decoded_frame.SetSize(frame_size);
  } else {
    decoded_frame = DecodedFrame(frame_size, width, height);
    if (CopyPixelBufferToNv12(pixel_buffer, decoded_frame.MutableBuffer(), frame_size) != 0) {
      return;
    }
  }
  decoded_frame.SetDecodedWidth(width);
  decoded_frame.SetDecodedHeight(height);
  decoded_frame.SetCapturedTimestamp(timestamps.captured_us);
  decoded_frame.SetReceivedTimestamp(timestamps.received_us);
  decoded_frame.SetDecodedTimestamp(impl->clock_->CurrentTimeUs());

  const uint64_t frame_count = ++impl->decoded_frame_count_;
  if (frame_count == 1 || frame_count % 300 == 0) {
    LOG_DEBUG("VideoToolbox decoded frame {}, size={}x{}, pixel_format={}",
             frame_count, width, height, pixel_format);
  }

  if (timestamps.on_decoded) {
#ifdef SAVE_DECODED_NV12_STREAM
    fwrite((unsigned char*)decoded_frame.Buffer(), 1, decoded_frame.Size(),
           impl->file_nv12_);
#endif
    timestamps.on_decoded(&decoded_frame);
  }
}

//

VideoToolboxDecoder::VideoToolboxDecoder(std::shared_ptr<SystemClock> clock,
                                         bool native_video_output, VideoCodecType codec)
    : impl_(std::make_shared<Impl>(std::move(clock), native_video_output, codec)) {}

VideoToolboxDecoder::~VideoToolboxDecoder() = default;

void VideoToolboxDecoder::RecoverAtKeyFrame() { impl_->RecoverAtKeyFrame(); }

int VideoToolboxDecoder::Init() { return impl_->Init(); }

int VideoToolboxDecoder::Decode(std::unique_ptr<ReceivedFrame> received_frame,
                                std::function<void(const DecodedFrame*)> on_receive_decoded_frame) {
  return impl_->Decode(std::move(received_frame), std::move(on_receive_decoded_frame));
}

std::string VideoToolboxDecoder::GetDecoderName() const { return impl_->GetDecoderName(); }

}  // namespace minirtc
