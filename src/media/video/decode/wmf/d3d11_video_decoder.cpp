#include "d3d11_video_decoder.h"
#include "sdr_color.h"

#include <codecapi.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <map>

#include "av1_temporal_unit.h"
#include "dav1d/dav1d_av1_decoder.h"
#include "native_nv12_frame.h"
#include "openh264/openh264_decoder.h"
#include "wmf/wmf_utils.h"

namespace minirtc {
namespace {
using wmf::ComPtr;

HRESULT CreateVideoDevice(const GUID& profile, ComPtr<ID3D11Device>& device,
                          ComPtr<ID3D11DeviceContext>& context) {
  ComPtr<IDXGIFactory1> factory;
  HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  if (FAILED(hr)) return hr;
  for (UINT index = 0;; ++index) {
    ComPtr<IDXGIAdapter1> adapter;
    hr = factory->EnumAdapters1(index, &adapter);
    if (hr == DXGI_ERROR_NOT_FOUND) break;
    if (FAILED(hr)) return hr;
    DXGI_ADAPTER_DESC1 adapter_desc{};
    if (FAILED(adapter->GetDesc1(&adapter_desc)) ||
        (adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
      continue;
    ComPtr<ID3D11Device> candidate;
    ComPtr<ID3D11DeviceContext> candidate_context;
    hr = D3D11CreateDevice(
        adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION, &candidate, nullptr, &candidate_context);
    if (FAILED(hr)) continue;
    ComPtr<ID3D11VideoDevice> video;
    if (FAILED(candidate.As(&video))) continue;
    BOOL supported = FALSE;
    hr = video->CheckVideoDecoderFormat(&profile, DXGI_FORMAT_NV12, &supported);
    if (FAILED(hr) || !supported) continue;
    D3D11_VIDEO_DECODER_DESC desc{};
    desc.Guid = profile;
    desc.SampleWidth = 1920;
    desc.SampleHeight = 1080;
    desc.OutputFormat = DXGI_FORMAT_NV12;
    UINT configs = 0;
    if (FAILED(video->GetVideoDecoderConfigCount(&desc, &configs)) || !configs)
      continue;
    ComPtr<ID3D10Multithread> multithread;
    if (FAILED(candidate.As(&multithread))) continue;
    multithread->SetMultithreadProtected(TRUE);
    device = candidate;
    context = candidate_context;
    return S_OK;
  }
  return MF_E_UNSUPPORTED_D3D_TYPE;
}

void CopyNv12Rows(const uint8_t* source, size_t pitch, UINT coded_height,
                  UINT x, UINT y, UINT width, UINT height, uint8_t* destination) {
  const auto* luma = source + y * pitch + x;
  const auto* chroma = source + (coded_height + y / 2) * pitch + x;
  auto* uv = destination + size_t(width) * height;
  for (UINT row = 0; row < height; ++row)
    std::memcpy(destination + size_t(row) * width, luma + row * pitch, width);
  for (UINT row = 0; row < height / 2; ++row)
    std::memcpy(uv + size_t(row) * width, chroma + row * pitch, width);
}

// Readback is shared by CPU output and snapshots of a retained native frame.
HRESULT ReadNv12(ID3D11Texture2D* texture, UINT subresource, UINT x, UINT y,
                 UINT width, UINT height, SdrColor color,
                 ComPtr<ID3D11Texture2D>& staging, uint8_t* destination) {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  texture->GetDevice(&device);
  device->GetImmediateContext(&context);
  D3D11_TEXTURE2D_DESC desc{}, staged{};
  texture->GetDesc(&desc);
  if (staging) staging->GetDesc(&staged);
  if (!staging || staged.Width != desc.Width || staged.Height != desc.Height) {
    staging.Reset();
    staged = desc;
    staged.MipLevels = staged.ArraySize = 1;
    staged.Usage = D3D11_USAGE_STAGING;
    staged.BindFlags = staged.MiscFlags = 0;
    staged.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    HRESULT hr = device->CreateTexture2D(&staged, nullptr, &staging);
    if (FAILED(hr)) return hr;
  }
  context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture,
                                 subresource, nullptr);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  HRESULT hr = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
  if (FAILED(hr)) return hr;
  const size_t pitch = mapped.RowPitch;
  if (pitch < x + width) {
    context->Unmap(staging.Get(), 0);
    return MF_E_BUFFERTOOSMALL;
  }
  const auto* source = static_cast<const uint8_t*>(mapped.pData);
  CopyNv12Rows(source, pitch, desc.Height, x, y, width, height, destination);
  context->Unmap(staging.Get(), 0);
  // A zero-filled chroma plane renders green, even on an otherwise black
  // desktop. Check the visible bytes before range conversion can mask it.
  const auto* uv = destination + size_t(width) * height;
  if (std::all_of(uv, uv + size_t(width) * height / 2,
                  [](uint8_t value) { return value == 0; }))
    return MF_E_INVALID_STREAM_DATA;
  color.Normalize(destination, width, height);
  return S_OK;
}

// Copy out of the MFT pool so the decoder can recycle reference surfaces
// while a window retains its last decoded frame for repainting.
class DecodedTexture {
 public:
  ULONG AddRef() { return ++refs_; }
  ULONG Release() {
    const auto refs = --refs_;
    if (!refs) delete this;
    return refs;
  }
  bool Available() const { return refs_.load() == 1; }
  bool CorruptReadback() const { return corrupt_readback_.load(); }

  NativeVideoFrameRef Store(ID3D11Device* device, ID3D11DeviceContext* context,
                            ID3D11Texture2D* source, UINT subresource, UINT x,
                            UINT y, UINT width, UINT height, SdrColor color) {
    D3D11_TEXTURE2D_DESC desc{}, previous{};
    source->GetDesc(&desc);
    if (texture_) texture_->GetDesc(&previous);
    if (!texture_ || previous.Width != desc.Width ||
        previous.Height != desc.Height) {
      texture_.Reset();
      desc.MipLevels = desc.ArraySize = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = desc.CPUAccessFlags = desc.MiscFlags = 0;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture_))) return {};
    }
    context->CopySubresourceRegion(texture_.Get(), 0, 0, 0, 0, source,
                                   subresource, nullptr);
    MiniRtcNativeVideoFrame frame{};
    frame.struct_size = sizeof(frame);
    frame.type = MiniRtcNativeVideoFrameD3D11DecodedNv12;
    frame.width = width_ = width;
    frame.height = height_ = height;
    frame.payload.d3d11_decoded_nv12 = {texture_.Get(), x, y, color.full_range,
                                        color.bt709};
    x_ = x;
    y_ = y;
    color_ = color;
    corrupt_readback_ = false;
    frame.owner = this;
    frame.retain = [](void* p) { static_cast<DecodedTexture*>(p)->AddRef(); };
    frame.release = [](void* p) { static_cast<DecodedTexture*>(p)->Release(); };
    frame.copy_to_nv12 = [](void* p, uint8_t* dst, size_t size) {
      auto& self = *static_cast<DecodedTexture*>(p);
      if (!dst || size < size_t(self.width_) * self.height_ * 3 / 2) return -1;
      std::lock_guard lock(self.readback_mutex_);
      const HRESULT hr = ReadNv12(self.texture_.Get(), 0, self.x_, self.y_,
                                  self.width_, self.height_, self.color_,
                                  self.staging_, dst);
      if (hr == MF_E_INVALID_STREAM_DATA) self.corrupt_readback_ = true;
      return SUCCEEDED(hr) ? 0 : -1;
    };
    return NativeVideoFrameRef(&frame);
  }

 private:
  std::atomic<ULONG> refs_{1};
  std::atomic<bool> corrupt_readback_{false};
  ComPtr<ID3D11Texture2D> texture_, staging_;
  std::mutex readback_mutex_;
  UINT x_ = 0, y_ = 0, width_ = 0, height_ = 0;
  SdrColor color_;
};

struct FrameOutput {
  DecodedFrame frame;
  // Retains pooled pixels until the caller has finished its callback.
  NativeVideoFrameRef native;
  DecodedTexture* texture = nullptr;  // Kept alive by native.
};

bool HasKeySlice(const ReceivedFrame& frame, bool hevc) {
  const auto nalus = wmf::AnnexBNalus(frame.Buffer(), frame.Size(), hevc);
  return std::any_of(nalus.begin(), nalus.end(), [hevc](const auto& nalu) {
    return nalu.IsKeySlice(hevc);
  });
}
}  // namespace

class D3D11VideoDecoder::Impl {
 public:
  enum class Mode { Hardware, Probe, SoftwareHevc };

  Impl(std::shared_ptr<SystemClock> clock, bool native_output,
       VideoCodecType codec)
      : clock_(std::move(clock)),
        native_output_(native_output),
        codec_(codec),
        pool_(NativeNv12FramePool::Create()) {}
  ~Impl() {
    worker_.Call([this] {
      Reset();
      fallback_.reset();
    });
  }

  void Reset() {
    wmf::ShutdownTransform(decoder_);
    staging_.Reset();
    textures_ = {};
    native_textures_supported_ = true;
    manager_.Reset();
    context_.Reset();
    device_.Reset();
    timestamps_.clear();
    needs_key_frame_ = false;
    width_ = height_ = crop_x_ = crop_y_ = 0;
  }

  HRESULT SetOutputType() {
    for (DWORD i = 0;; ++i) {
      ComPtr<IMFMediaType> type;
      HRESULT hr = decoder_->GetOutputAvailableType(0, i, &type);
      if (FAILED(hr)) return hr;
      GUID subtype{};
      if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
          subtype != MFVideoFormat_NV12)
        continue;
      hr = decoder_->SetOutputType(0, type.Get(), 0);
      if (FAILED(hr)) continue;
      hr = MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width_, &height_);
      if (FAILED(hr)) return hr;
      coded_width_ = width_;
      coded_height_ = height_;
      stride_ = MFGetAttributeUINT32(type.Get(), MF_MT_DEFAULT_STRIDE, coded_width_);
      color_ = {
          MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_NOMINAL_RANGE, 0) == MFNominalRange_0_255,
          MFGetAttributeUINT32(type.Get(), MF_MT_YUV_MATRIX, 0) == MFVideoTransferMatrix_BT709};
      crop_x_ = crop_y_ = 0;
      MFVideoArea area{};
      if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                  reinterpret_cast<UINT8*>(&area), sizeof(area),
                                  nullptr)) ||
          SUCCEEDED(type->GetBlob(MF_MT_GEOMETRIC_APERTURE,
                                  reinterpret_cast<UINT8*>(&area), sizeof(area),
                                  nullptr))) {
        if (area.OffsetX.value < 0 || area.OffsetY.value < 0 ||
            area.OffsetX.fract || area.OffsetY.fract || area.Area.cx <= 0 ||
            area.Area.cy <= 0)
          return MF_E_INVALIDMEDIATYPE;
        crop_x_ = area.OffsetX.value;
        crop_y_ = area.OffsetY.value;
        width_ = area.Area.cx;
        height_ = area.Area.cy;
      }
      size_t size = 0;
      if (width_ > 8192 || height_ > 8192 || (crop_x_ & 1) || (crop_y_ & 1) ||
          !GetNv12FrameSize(width_, height_, &size))
        return MF_E_INVALIDMEDIATYPE;
      staging_.Reset();
      return S_OK;
    }
  }

  HRESULT Initialize(Mode mode = Mode::Hardware) {
    Reset();
    if (FAILED(worker_.Status())) return worker_.Status();
    HRESULT hr;
    if (mode != Mode::SoftwareHevc) {
      const GUID& profile = codec_ == VideoCodecType::AV1 ? D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0
                            : codec_ == VideoCodecType::H265 ? D3D11_DECODER_PROFILE_HEVC_VLD_MAIN
                                  : D3D11_DECODER_PROFILE_H264_VLD_NOFGT;
      hr = CreateVideoDevice(profile, device_, context_);
      if (FAILED(hr)) return hr;
      UINT token = 0;
      hr = MFCreateDXGIDeviceManager(&token, &manager_);
      if (FAILED(hr)) return hr;
      hr = manager_->ResetDevice(device_.Get(), token);
      if (FAILED(hr)) return hr;
    }
    if (codec_ == VideoCodecType::H264) {
      hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr,
                            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder_));
      return FAILED(hr) ? hr : Configure(mode);
    }

    // The HEVC Video Extension registers a synchronous, DXVA-aware MFT.
    // Activate the registered decoder (including Store-packaged codecs).
    MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, wmf::VideoSubtype(codec_)};
    MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, MFVideoFormat_NV12};
    IMFActivate** activations = nullptr;
    UINT32 count = 0;
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                   MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &input,
                   &output, &activations, &count);
    if (FAILED(hr)) return hr;
    hr = MF_E_TOPO_CODEC_NOT_FOUND;
    for (UINT32 i = 0; i < count; ++i) {
      if (FAILED(hr)) {
        hr = activations[i]->ActivateObject(IID_PPV_ARGS(&decoder_));
        if (SUCCEEDED(hr)) hr = Configure(mode);
        if (SUCCEEDED(hr)) {
          activations[i]->DetachObject();
        } else {
          wmf::ShutdownTransform(decoder_);
          activations[i]->ShutdownObject();
        }
      }
      activations[i]->Release();
    }
    CoTaskMemFree(activations);
    return hr;
  }

  HRESULT Configure(Mode mode) {
    ComPtr<IMFAttributes> attributes;
    HRESULT hr = decoder_->GetAttributes(&attributes);
    if (SUCCEEDED(hr)) attributes->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
    if (mode != Mode::SoftwareHevc) {
      if (FAILED(hr)) return hr;
      if (!MFGetAttributeUINT32(attributes.Get(), MF_SA_D3D11_AWARE, FALSE))
        return MF_E_UNSUPPORTED_D3D_TYPE;
      hr = decoder_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                    reinterpret_cast<ULONG_PTR>(manager_.Get()));
      if (FAILED(hr)) return hr;
    }
    // AV1 MFTs may require av1C and the actual stream dimensions up front.
    // Capability probes can validate the adapter and D3D manager before the
    // first sequence header arrives.
    if (codec_ == VideoCodecType::AV1 && av1_sequence_.obu.empty()) return S_OK;
    ComPtr<IMFMediaType> input;
    hr = MFCreateMediaType(&input);
    if (FAILED(hr)) return hr;
    input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    input->SetGUID(MF_MT_SUBTYPE,
                   wmf::VideoSubtype(codec_));
    if (codec_ != VideoCodecType::H264) {
      input->SetUINT32(MF_MT_MPEG2_PROFILE, codec_ == VideoCodecType::AV1
          ? UINT32(eAVEncAV1VProfile_Main_420_8) : UINT32(eAVEncH265VProfile_Main_420_8));
      const bool av1 = codec_ == VideoCodecType::AV1;
      hr = MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE,
                              av1 ? av1_sequence_.width : MINIRTC_INIT_WIDTH,
                              av1 ? av1_sequence_.height : MINIRTC_INIT_HEIGHT);
      if (FAILED(hr)) return hr;
      if (av1) {
        const auto record = av1_sequence_.ConfigurationRecord();
        hr = input->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, record.data(),
                            static_cast<UINT32>(record.size()));
      }
      if (FAILED(hr)) return hr;
    }
    hr = decoder_->SetInputType(0, input.Get(), 0);
    if (FAILED(hr)) return hr;
    hr = SetOutputType();
    if (FAILED(hr)) return hr;
    // The HEVC Video Extension leaks a semaphore when streaming starts.
    // Skip allocation for probes. During decoding, request it here so
    // Initialize can try the next transform if allocation fails.
    if (mode != Mode::Probe || codec_ != VideoCodecType::H265) {
      hr = decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
      if (FAILED(hr)) return hr;
    }
    return decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  }

  uint8_t* AllocateCpuFrame(FrameOutput& output, size_t size) {
    if (!native_output_) {
      output.frame = DecodedFrame(size, width_, height_);
      return output.frame.MutableBuffer();
    }
    auto* cpu = pool_->Acquire(width_, height_);
    if (!cpu) return nullptr;
    output.native = NativeVideoFrameRef(cpu->Descriptor());
    auto* pixels = cpu->YPlane();
    cpu->Release();
    return pixels;
  }

  HRESULT CopySoftwareFrame(IMFSample* sample, FrameOutput& output, size_t size) {
    size_t coded_size = 0;
    if (coded_width_ > 8192 || coded_height_ > 8192 ||
        !GetNv12FrameSize(coded_width_, coded_height_, &coded_size) ||
        width_ > coded_width_ || height_ > coded_height_ ||
        crop_x_ > coded_width_ - width_ || crop_y_ > coded_height_ - height_)
      return MF_E_INVALIDMEDIATYPE;

    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr)) return hr;
    auto* destination = AllocateCpuFrame(output, size);
    if (!destination) return E_OUTOFMEMORY;

    ComPtr<IMF2DBuffer> image;
    if (SUCCEEDED(buffer.As(&image))) {
      // A 2D surface may have driver-specific padding between its planes.
      // Let the MFT pack it before applying the visible aperture.
      DWORD length = 0;
      hr = image->GetContiguousLength(&length);
      if (FAILED(hr)) return hr;
      if (length != coded_size) return MF_E_INVALIDMEDIATYPE;
      if (size != coded_size) packed_nv12_.resize(coded_size);
      auto* packed = size == coded_size ? destination : packed_nv12_.data();
      hr = image->ContiguousCopyTo(packed, length);
      if (FAILED(hr)) return hr;
      if (packed != destination)
        CopyNv12Rows(packed, coded_width_, coded_height_, crop_x_, crop_y_,
                     width_, height_, destination);
    } else {
      BYTE* pixels = nullptr;
      DWORD length = 0;
      hr = buffer->Lock(&pixels, nullptr, &length);
      if (FAILED(hr)) return hr;
      const uint64_t last_row = coded_height_ + (crop_y_ + height_) / 2 - 1;
      if (!pixels || stride_ < coded_width_ ||
          last_row * stride_ + crop_x_ + width_ > length) {
        buffer->Unlock();
        return MF_E_BUFFERTOOSMALL;
      }
      CopyNv12Rows(pixels, stride_, coded_height_, crop_x_, crop_y_,
                   width_, height_, destination);
      buffer->Unlock();
    }
    color_.Normalize(destination, width_, height_);
    return S_OK;
  }

  HRESULT CopyHardwareFrame(IMFSample* sample, FrameOutput& output, size_t size) {
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->GetBufferByIndex(0, &buffer);
    if (FAILED(hr)) return hr;
    ComPtr<IMFDXGIBuffer> dxgi;
    hr = buffer.As(&dxgi);
    // Do not report hardware decoding when the MFT silently returns CPU data.
    if (FAILED(hr)) return MF_E_UNSUPPORTED_D3D_TYPE;
    ComPtr<ID3D11Texture2D> texture;
    hr = dxgi->GetResource(IID_PPV_ARGS(&texture));
    if (FAILED(hr)) return hr;
    UINT subresource = 0;
    hr = dxgi->GetSubresourceIndex(&subresource);
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12 || width_ > desc.Width ||
        height_ > desc.Height || crop_x_ > desc.Width - width_ ||
        crop_y_ > desc.Height - height_)
      return MF_E_INVALIDMEDIATYPE;
    if (native_output_ && native_textures_supported_) {
      for (auto& slot : textures_) {
        if (!slot) slot.Attach(new DecodedTexture);
        if (!slot->Available()) continue;
        output.native =
            slot->Store(device_.Get(), context_.Get(), texture.Get(),
                        subresource, crop_x_, crop_y_, width_, height_, color_);
        native_textures_supported_ = bool(output.native);
        if (output.native) output.texture = slot.Get();
        if (!native_textures_supported_)
          LOG_WARN("D3D11 decoder texture allocation failed; using CPU frames");
        break;
      }
    }
    if (output.native) return S_OK;
    auto* destination = AllocateCpuFrame(output, size);
    if (!destination) return E_OUTOFMEMORY;
    return ReadNv12(texture.Get(), subresource, crop_x_, crop_y_, width_,
                    height_, color_, staging_, destination);
  }

  HRESULT CopyFrame(IMFSample* sample, FrameOutput& output) {
    size_t size = 0;
    if (!GetNv12FrameSize(width_, height_, &size)) return MF_E_INVALIDMEDIATYPE;
    HRESULT hr = hevc_mode_ == Mode::SoftwareHevc
                     ? CopySoftwareFrame(sample, output, size)
                     : CopyHardwareFrame(sample, output, size);
    if (FAILED(hr)) return hr;
    output.frame.SetSize(size);
    LONGLONG time = 0;
    hr = sample->GetSampleTime(&time);
    if (FAILED(hr)) return hr;
    const auto metadata = timestamps_.find(time);
    if (metadata == timestamps_.end()) return MF_E_INVALID_TIMESTAMP;
    output.frame.SetWidth(width_);
    output.frame.SetHeight(height_);
    output.frame.SetDecodedWidth(width_);
    output.frame.SetDecodedHeight(height_);
    output.frame.SetCapturedTimestamp(metadata->second.first);
    output.frame.SetReceivedTimestamp(metadata->second.second);
    output.frame.SetDecodedTimestamp(clock_->CurrentTime());
    timestamps_.erase(metadata);
    return S_OK;
  }

  // S_FALSE asks the transport for a fresh reference chain without treating
  // a damaged picture as a permanent hardware decoder failure.
  HRESULT DiscardCorruptFrame(const char* reason) {
    // A retained texture may report a bad readback after another output
    // already triggered recovery or switched to the software decoder.
    if (!decoder_ || needs_key_frame_) return S_FALSE;
    LOG_WARN("Discarding corrupt Media Foundation {} frame ({}x{}, {}); "
             "waiting for a key frame", VideoCodecMime(codec_), width_,
             height_, reason);
    needs_key_frame_ = true;
    const HRESULT hr = decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    if (FAILED(hr)) return hr;
    timestamps_.clear();
    return S_FALSE;
  }

  HRESULT ReadFrames(std::vector<FrameOutput>& output) {
    // Bound retries for malformed streams and repeated driver stream changes.
    for (unsigned i = 0; i < 64; ++i) {
      ComPtr<IMFSample> sample;
      const HRESULT hr = wmf::ReadOutput(decoder_.Get(), 0, sample);
      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return S_OK;
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        const HRESULT changed = SetOutputType();
        if (FAILED(changed)) return changed;
        continue;
      }
      if (FAILED(hr)) return hr;
      if (!sample) continue;
      if (MFGetAttributeUINT32(sample.Get(), MFSampleExtension_FrameCorruption,
                               FALSE))
        return DiscardCorruptFrame("FrameCorruption");
      FrameOutput frame;
      const HRESULT copied = CopyFrame(sample.Get(), frame);
      if (copied == MF_E_INVALID_STREAM_DATA)
        return DiscardCorruptFrame("invalid NV12 output");
      if (FAILED(copied)) return copied;
      output.push_back(std::move(frame));
    }
    return E_UNEXPECTED;
  }

  HRESULT SubmitFrame(const ReceivedFrame& frame,
                      std::vector<FrameOutput>& output, bool clean_point) {
    if (!decoder_) return MF_E_NOT_INITIALIZED;
    if (needs_key_frame_ && !clean_point) return S_FALSE;
    ComPtr<IMFSample> sample;
    const LONGLONG time = next_time_;
    next_time_ += 166667;
    HRESULT hr =
        wmf::CreateSample(frame.Buffer(), frame.Size(), time, 166667, sample);
    if (FAILED(hr)) return hr;
    if (clean_point) sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    if (needs_key_frame_) sample->SetUINT32(MFSampleExtension_Discontinuity, TRUE);
    hr = decoder_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
      hr = ReadFrames(output);
      if (hr != S_OK) return hr;
      // The rejected input was not consumed. Retry that exact sample.
      hr = decoder_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) return hr;
    needs_key_frame_ = false;
    timestamps_[time] = {frame.CapturedTimestamp(), frame.ReceivedTimestamp()};
    if (timestamps_.size() > 64) return MF_E_NOTACCEPTING;
    return ReadFrames(output);
  }

  bool StartSoftwareHevc(HRESULT hardware_error) {
    const HRESULT hr = Initialize(Mode::SoftwareHevc);
    needs_key_frame_ = true;
    if (FAILED(hr)) {
      LOG_WARN("H.265 D3D11VA failed (0x{:08x}); software decoder unavailable (0x{:08x})",
               static_cast<uint32_t>(hardware_error), static_cast<uint32_t>(hr));
      return false;
    }
    hevc_mode_ = Mode::SoftwareHevc;
    LOG_WARN("H.265 D3D11VA failed (0x{:08x}); using Media Foundation software decoding",
             static_cast<uint32_t>(hardware_error));
    return true;
  }

  int DecodeHevc(const ReceivedFrame& frame, std::vector<FrameOutput>& output) {
    // An established MFT reads picture types from the Annex B stream itself.
    // Only inspect the NAL units when a decoder needs a random-access point.
    const bool recovery_key = needs_key_frame_ && HasKeySlice(frame, true);
    if (needs_key_frame_ && !recovery_key) return -1;
    if (!decoder_ && FAILED(Initialize(hevc_mode_))) return -1;
    HRESULT hr = SubmitFrame(frame, output, recovery_key || frame.IsKeyFrame());
    if (FAILED(hr) && hevc_mode_ == Mode::Hardware) {
      if (!StartSoftwareHevc(hr)) return -1;
      if (!recovery_key && !HasKeySlice(frame, true)) return -1;
      // The failing input can seed the fresh decoder if it is a key frame.
      hr = SubmitFrame(frame, output, true);
    }
    if (FAILED(hr)) {
      LOG_WARN("Media Foundation software H.265 decoding failed (0x{:08x})",
               static_cast<uint32_t>(hr));
      Reset();
      needs_key_frame_ = true;
      return -1;
    }
    return hr == S_FALSE ? -1 : 0;
  }

  int StartFallback() {
    Reset();
    if (codec_ == VideoCodecType::AV1)
      fallback_ = std::make_unique<Dav1dAv1Decoder>(clock_, native_output_);
    else
      fallback_ = std::make_unique<OpenH264Decoder>(clock_, native_output_);
    if (fallback_->Init() == 0) return 0;
    fallback_.reset();
    return -1;
  }

  wmf::CodecThread worker_;
  std::shared_ptr<SystemClock> clock_;
  bool native_output_;
  const VideoCodecType codec_;
  Av1Sequence av1_sequence_;
  bool av1_needs_config_ = true;
  bool initialized_ = false;
  Mode hevc_mode_ = Mode::Hardware;
  bool needs_key_frame_ = false;
  std::shared_ptr<NativeNv12FramePool> pool_;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<IMFDXGIDeviceManager> manager_;
  ComPtr<IMFTransform> decoder_;
  ComPtr<ID3D11Texture2D> staging_;
  std::array<ComPtr<DecodedTexture>, 4> textures_;
  bool native_textures_supported_ = true;
  SdrColor color_;
  UINT width_ = 0, height_ = 0, crop_x_ = 0, crop_y_ = 0;
  UINT coded_width_ = 0, coded_height_ = 0, stride_ = 0;
  std::vector<uint8_t> packed_nv12_;
  LONGLONG next_time_ = 0;
  std::map<LONGLONG, std::pair<int64_t, int64_t>> timestamps_;
  std::unique_ptr<MediaCodec> fallback_;
};

D3D11VideoDecoder::D3D11VideoDecoder(std::shared_ptr<SystemClock> clock,
                                     bool native_video_output,
                                     VideoCodecType codec)
    : impl_(std::make_unique<Impl>(std::move(clock), native_video_output,
                                   codec)) {}
D3D11VideoDecoder::~D3D11VideoDecoder() = default;

bool D3D11VideoDecoder::IsSupported(VideoCodecType codec) {
  if (codec != VideoCodecType::H264 && codec != VideoCodecType::H265 &&
      codec != VideoCodecType::AV1) return false;
  Impl probe(std::make_shared<SystemClock>(), false, codec);
  return probe.worker_.Call(
      [&] { return SUCCEEDED(probe.Initialize(Impl::Mode::Probe)); });
}

int D3D11VideoDecoder::Init() {
  return impl_->worker_.Call([&] {
    impl_->fallback_.reset();
    impl_->av1_sequence_ = {};
    impl_->av1_needs_config_ = true;
    impl_->hevc_mode_ = Impl::Mode::Hardware;
    const HRESULT hr = impl_->Initialize();
    if (SUCCEEDED(hr)) {
      impl_->initialized_ = true;
      return 0;
    }
    if (impl_->codec_ == VideoCodecType::H265) {
      impl_->initialized_ = impl_->StartSoftwareHevc(hr);
      return impl_->initialized_ ? 0 : -1;
    }
    LOG_WARN("D3D11VA initialization failed (0x{:08x}); using software decoding",
             static_cast<uint32_t>(hr));
    impl_->initialized_ = impl_->StartFallback() == 0;
    return impl_->initialized_ ? 0 : -1;
  });
}

int D3D11VideoDecoder::Decode(
    std::unique_ptr<ReceivedFrame> frame,
    std::function<void(const DecodedFrame*)> callback) {
  if (!frame || !frame->Buffer() || !frame->Size() ||
      frame->Size() > static_cast<size_t>(std::numeric_limits<int>::max()))
    return -1;
  std::vector<FrameOutput> output;
  const int result = impl_->worker_.Call([&] {
    if (!impl_->initialized_) return -1;
    if (impl_->codec_ == VideoCodecType::H265) return impl_->DecodeHevc(*frame, output);
    if (!impl_->fallback_) {
      Av1TemporalUnit av1;
      HRESULT hr = S_OK;
      if (impl_->codec_ == VideoCodecType::AV1) {
        if (!ReadAv1TemporalUnit(frame->Buffer(), frame->Size(), impl_->av1_sequence_, av1))
          return -1;
        if (av1.sequence_changed) impl_->av1_needs_config_ = true;
        if (!av1.has_picture) return 0;
        if (impl_->av1_needs_config_) {
          if (!av1.key_frame || impl_->av1_sequence_.obu.empty()) return -1;
          hr = impl_->Initialize();
          impl_->av1_needs_config_ = FAILED(hr);
        }
      }
      const bool key_frame = impl_->codec_ == VideoCodecType::AV1
                                 ? av1.key_frame
                                 : frame->IsKeyFrame();
      if (SUCCEEDED(hr)) hr = impl_->SubmitFrame(*frame, output, key_frame);
      if (SUCCEEDED(hr)) return hr == S_FALSE ? -1 : 0;
      LOG_WARN("D3D11VA decoding failed (0x{:08x}); using software decoding",
               static_cast<uint32_t>(hr));
      if (impl_->StartFallback() != 0) return -1;
      // A fresh decoder cannot recover reference frames. Request a key frame
      // through the existing negative Decode() result when switching on a P
      // frame.
      if (impl_->codec_ == VideoCodecType::AV1) {
        if (!av1.has_sequence || !av1.key_frame) return -1;
      } else if (!HasKeySlice(*frame, false)) return -1;
    }
    return impl_->fallback_->Decode(
        std::move(frame), [&](const DecodedFrame* decoded) {
          FrameOutput copy;
          copy.frame = *decoded;
          copy.native = NativeVideoFrameRef(decoded->NativeFrame());
          output.push_back(std::move(copy));
        });
  });
  for (auto& decoded : output) {
    decoded.frame.SetNativeFrame(decoded.native.Get());
    if (callback) callback(&decoded.frame);
    // The AMD OpenGL path reads the retained texture inside the callback.
    // Do not force a GPU readback on renderers that consume it directly.
    if (decoded.texture && decoded.texture->CorruptReadback()) {
      impl_->worker_.Call([&] { impl_->DiscardCorruptFrame("zero NV12 chroma"); });
      return -1;
    }
  }
  return result;
}

std::string D3D11VideoDecoder::GetDecoderName() const {
  return impl_->worker_.Call([&]() -> std::string {
    if (impl_->fallback_) return impl_->fallback_->GetDecoderName();
    if (impl_->hevc_mode_ == Impl::Mode::SoftwareHevc) return "Media Foundation (H.265, SW)";
    if (impl_->codec_ == VideoCodecType::AV1) return "D3D11VA (AV1)";
    return impl_->codec_ == VideoCodecType::H265 ? "D3D11VA (H.265)" : "D3D11VA (H.264)";
  });
}
}  // namespace minirtc
