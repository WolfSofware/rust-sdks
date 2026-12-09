// SPDX-License-Identifier: Apache-2.0
#include "d3d11_video_decoder.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>

#include "api/make_ref_counted.h"
#include "api/video/i420_buffer.h"
#include "modules/video_coding/include/video_error_codes.h"

namespace livekit_ffi {
namespace {
using Microsoft::WRL::ComPtr;

struct SharedTexture {
  ~SharedTexture() { if (handle) CloseHandle(handle); }
  ComPtr<ID3D11VideoProcessorOutputView> view;
  ComPtr<IDXGIKeyedMutex> gate;
  HANDLE handle = nullptr;
};

std::mutex surface_registry_mutex;
std::unordered_map<const webrtc::VideoFrameBuffer*, HANDLE> surface_registry;

class GpuBuffer : public webrtc::VideoFrameBuffer {
 public:
  GpuBuffer(std::shared_ptr<const SharedTexture> output, int width, int height,
            UINT surface_height, ComPtr<IMFSample> sample)
      : output_(std::move(output)), width_(width), height_(height),
        surface_height_(surface_height), sample_(std::move(sample)) {
    std::lock_guard lock(surface_registry_mutex);
    surface_registry.emplace(this, output_->handle);
  }
  ~GpuBuffer() override {
    std::lock_guard lock(surface_registry_mutex);
    surface_registry.erase(this);
  }

  Type type() const override { return Type::kNative; }
  int width() const override { return width_; }
  int height() const override { return height_; }

  webrtc::scoped_refptr<webrtc::I420BufferInterface> ToI420() override {
    // Compatibility for consumers of the native WebRTC track that ask for I420.
    // The desktop renderer consumes the texture handle instead.
    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMF2DBuffer> plane;
    if (FAILED(sample_->GetBufferByIndex(0, &buffer)) || FAILED(buffer.As(&plane)))
      return nullptr;
    BYTE* top = nullptr;
    LONG stride = 0;
    if (FAILED(plane->Lock2D(&top, &stride))) return nullptr;
    auto pixels = webrtc::I420Buffer::Create(width_, height_);
    if (stride > 0) {
      const BYTE* uv = top + stride * surface_height_;
      for (int y = 0; y < height_; ++y)
        std::memcpy(pixels->MutableDataY() + y * pixels->StrideY(), top + y * stride, width_);
      for (int y = 0; y < height_ / 2; ++y) {
        for (int x = 0; x < width_ / 2; ++x) {
          pixels->MutableDataU()[y * pixels->StrideU() + x] = uv[y * stride + 2 * x];
          pixels->MutableDataV()[y * pixels->StrideV() + x] = uv[y * stride + 2 * x + 1];
        }
      }
    }
    plane->Unlock2D();
    return stride > 0 ? pixels : nullptr;
  }

 private:
  std::shared_ptr<const SharedTexture> output_;
  int width_, height_;
  UINT surface_height_;
  ComPtr<IMFSample> sample_;
};

class D3d11Decoder final : public webrtc::VideoDecoder {
 public:
  ~D3d11Decoder() override { Release(); }

  bool Configure(const Settings&) override {
    Release();
    const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) return false;
    owns_apartment_ = SUCCEEDED(apartment);
    if (FAILED(MFStartup(MF_VERSION))) { Release(); return false; }
    mf_started_ = true;
    if (FAILED(Initialize())) { Release(); return false; }
    return true;
  }

  int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* callback) override {
    callback_ = callback;
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Release() override {
    if (decoder_) {
      decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
      decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    decoder_.Reset();
    ResetProcessor();
    video_context_.Reset();
    video_device_.Reset();
    manager_.Reset();
    device_.Reset();
    if (mf_started_) { MFShutdown(); mf_started_ = false; }
    if (owns_apartment_) { CoUninitialize(); owns_apartment_ = false; }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  DecoderInfo GetDecoderInfo() const override {
    DecoderInfo info;
    info.implementation_name = "Windows Media Foundation D3D11";
    info.is_hardware_accelerated = true;
    return info;
  }

  int32_t Decode(const webrtc::EncodedImage& frame, int64_t) override {
    if (!decoder_ || !callback_ || !frame.data() || !frame.size() ||
        frame.size() > UINT32_MAX) return WEBRTC_VIDEO_CODEC_ERROR;
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> bytes;
    BYTE* data = nullptr;
    if (FAILED(MFCreateSample(&sample)) ||
        FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(frame.size()), &bytes)) ||
        FAILED(bytes->Lock(&data, nullptr, nullptr))) return WEBRTC_VIDEO_CODEC_ERROR;
    std::memcpy(data, frame.data(), frame.size());
    bytes->Unlock();
    if (FAILED(bytes->SetCurrentLength(static_cast<DWORD>(frame.size()))) ||
        FAILED(sample->AddBuffer(bytes.Get())) ||
        FAILED(sample->SetSampleTime(frame.RtpTimestamp()))) return WEBRTC_VIDEO_CODEC_ERROR;
    if (frame.frame_type() == webrtc::VideoFrameType::kVideoFrameKey)
      sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    auto status = decoder_->ProcessInput(0, sample.Get(), 0);
    if (status == MF_E_NOTACCEPTING && SUCCEEDED(Pump()))
      status = decoder_->ProcessInput(0, sample.Get(), 0);
    return SUCCEEDED(status) && SUCCEEDED(Pump()) ? WEBRTC_VIDEO_CODEC_OK : WEBRTC_VIDEO_CODEC_ERROR;
  }

 private:
  HRESULT Initialize() {
    ComPtr<ID3D11DeviceContext> context;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &context);
    if (FAILED(hr)) return hr;
    ComPtr<ID3D11Multithread> multithread;
    if (FAILED(hr = context.As(&multithread))) return hr;
    multithread->SetMultithreadProtected(TRUE);
    if (FAILED(hr = context.As(&video_context_)) || FAILED(hr = device_.As(&video_device_))) return hr;
    UINT token = 0;
    if (FAILED(hr = MFCreateDXGIDeviceManager(&token, &manager_)) ||
        FAILED(hr = manager_->ResetDevice(device_.Get(), token)) ||
        FAILED(hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&decoder_)))) return hr;
    ComPtr<IMFAttributes> attributes;
    if (FAILED(hr = decoder_->GetAttributes(&attributes))) return hr;
    if (!MFGetAttributeUINT32(attributes.Get(), MF_SA_D3D11_AWARE, 0)) return E_NOTIMPL;
    attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
    if (FAILED(hr = decoder_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                           reinterpret_cast<ULONG_PTR>(manager_.Get())))) return hr;
    ComPtr<IMFMediaType> input;
    if (FAILED(hr = MFCreateMediaType(&input)) ||
        FAILED(hr = input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(hr = input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264)) ||
        FAILED(hr = input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) ||
        FAILED(hr = decoder_->SetInputType(0, input.Get(), 0)) ||
        FAILED(hr = SetOutputType()) ||
        FAILED(hr = decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0))) return hr;
    return decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  }

  HRESULT SetOutputType() {
    for (DWORD i = 0; ; ++i) {
      ComPtr<IMFMediaType> type;
      HRESULT hr = decoder_->GetOutputAvailableType(0, i, &type);
      if (FAILED(hr)) return hr;
      GUID subtype{};
      if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12) {
        ResetProcessor();
        return decoder_->SetOutputType(0, type.Get(), 0);
      }
    }
  }

  HRESULT Pump() {
    for (;;) {
      MFT_OUTPUT_DATA_BUFFER output{};
      DWORD status = 0;
      HRESULT hr = decoder_->ProcessOutput(0, 1, &output, &status);
      ComPtr<IMFSample> sample;
      sample.Attach(output.pSample);
      if (output.pEvents) output.pEvents->Release();
      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return S_OK;
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        if (FAILED(hr = SetOutputType())) return hr;
        continue;
      }
      if (FAILED(hr)) return hr;
      if (sample && FAILED(hr = Render(sample))) return hr;
    }
  }

  void ResetProcessor() {
    pool_.clear();
    processor_.Reset();
    enumerator_.Reset();
  }

  HRESULT Render(const ComPtr<IMFSample>& sample) {
    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMFDXGIBuffer> dxgi;
    ComPtr<ID3D11Texture2D> texture;
    UINT index = 0;
    HRESULT hr;
    if (FAILED(hr = sample->GetBufferByIndex(0, &buffer)) ||
        FAILED(hr = buffer.As(&dxgi)) ||
        FAILED(hr = dxgi->GetResource(IID_PPV_ARGS(&texture))) ||
        FAILED(hr = dxgi->GetSubresourceIndex(&index))) return hr;

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (!processor_) {
      ComPtr<IMFMediaType> type;
      if (FAILED(hr = decoder_->GetOutputCurrentType(0, &type)) ||
          FAILED(hr = MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width_, &height_))) return hr;
      MFVideoArea aperture{};
      if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                  reinterpret_cast<BYTE*>(&aperture), sizeof(aperture), nullptr)) &&
          aperture.Area.cx > 0 && aperture.Area.cy > 0) {
        width_ = aperture.Area.cx;
        height_ = aperture.Area.cy;
      }
      D3D11_VIDEO_PROCESSOR_CONTENT_DESC description{};
      description.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
      description.InputWidth = desc.Width;
      description.InputHeight = desc.Height;
      description.OutputWidth = width_;
      description.OutputHeight = height_;
      description.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
      if (FAILED(hr = video_device_->CreateVideoProcessorEnumerator(&description, &enumerator_)) ||
          FAILED(hr = video_device_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_))) return hr;
      RECT rect{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
      video_context_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, &rect);
      video_context_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &rect);
      video_context_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE, &rect);
      video_context_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);
      ComPtr<ID3D11VideoContext1> colors;
      if (SUCCEEDED(video_context_.As(&colors))) {
        colors->VideoProcessorSetStreamColorSpace1(processor_.Get(), 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        colors->VideoProcessorSetOutputColorSpace1(processor_.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
      }
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC description{};
    description.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    description.Texture2D.ArraySlice = index;
    ComPtr<ID3D11VideoProcessorInputView> input;
    if (FAILED(hr = video_device_->CreateVideoProcessorInputView(texture.Get(),
                                 enumerator_.Get(), &description, &input))) return hr;
    auto available = std::find_if(pool_.begin(), pool_.end(), [](const auto& frame) {
      return frame.use_count() == 1 && frame->gate->AcquireSync(0, 0) == S_OK;
    });
    std::shared_ptr<SharedTexture> target;
    if (available != pool_.end()) {
      target = *available;
    } else {
      if (pool_.size() == 8) return S_OK;
      target = std::make_shared<SharedTexture>();
      if (FAILED(hr = CreateTexture(*target))) return hr;
      if (target->gate->AcquireSync(0, 0) != S_OK) return S_OK;
      pool_.push_back(target);
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input.Get();
    hr = video_context_->VideoProcessorBlt(processor_.Get(), target->view.Get(), 0, 1, &stream);
    target->gate->ReleaseSync(0);
    if (FAILED(hr)) return hr;
    LONGLONG timestamp = 0;
    sample->GetSampleTime(&timestamp);
    auto frame = webrtc::VideoFrame::Builder()
        .set_video_frame_buffer(webrtc::make_ref_counted<GpuBuffer>(target, width_, height_, desc.Height, sample))
        .set_rtp_timestamp(static_cast<uint32_t>(timestamp))
        .build();
    callback_->Decoded(frame);
    return S_OK;
  }

  HRESULT CreateTexture(SharedTexture& target) {
    D3D11_TEXTURE2D_DESC description{};
    description.Width = width_;
    description.Height = height_;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    description.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IDXGIResource1> resource;
    HRESULT hr;
    if (FAILED(hr = device_->CreateTexture2D(&description, nullptr, &texture)) ||
        FAILED(hr = texture.As(&resource)) || FAILED(hr = texture.As(&target.gate))) return hr;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (FAILED(hr = video_device_->CreateVideoProcessorOutputView(texture.Get(), enumerator_.Get(),
                                 &view, &target.view))) return hr;
    return resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &target.handle);
  }

  bool owns_apartment_ = false, mf_started_ = false;
  UINT width_ = 0, height_ = 0;
  webrtc::DecodedImageCallback* callback_ = nullptr;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11VideoDevice> video_device_;
  ComPtr<ID3D11VideoContext> video_context_;
  ComPtr<IMFDXGIDeviceManager> manager_;
  ComPtr<IMFTransform> decoder_;
  ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
  ComPtr<ID3D11VideoProcessor> processor_;
  std::vector<std::shared_ptr<SharedTexture>> pool_;
};
}

std::unique_ptr<webrtc::VideoDecoder> CreateD3d11H264Decoder() {
  return std::make_unique<D3d11Decoder>();
}

std::intptr_t D3d11TextureHandle(const webrtc::VideoFrameBuffer* buffer) {
  std::lock_guard lock(surface_registry_mutex);
  const auto entry = surface_registry.find(buffer);
  return entry == surface_registry.end() ? 0 : reinterpret_cast<std::intptr_t>(entry->second);
}
}
