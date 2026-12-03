#include "native/video/gpu_nv12_converter.h"

#include <algorithm>

namespace pctv {

HRESULT GpuNv12Converter::Start(ID3D11Device* device, UINT source_width,
                                UINT source_height, UINT width, UINT height,
                                UINT fps, const char** operation) {
  device_.copy_from(device);
  source_width_ = source_width;
  source_height_ = source_height;
  winrt::com_ptr<ID3D11DeviceContext> context;
  device_->GetImmediateContext(context.put());
  auto fence_device = device_.try_as<ID3D11Device5>();
  context_ = context.try_as<ID3D11DeviceContext4>();
  video_device_ = device_.try_as<ID3D11VideoDevice>();
  video_context_ = context.try_as<ID3D11VideoContext1>();
  *operation = "D3D11 video processor and fence interfaces";
  if (!fence_device || !context_ || !video_device_ || !video_context_) {
    return E_NOINTERFACE;
  }
  *operation = "ID3D11Device5::CreateFence";
  HRESULT hr = fence_device->CreateFence(0, D3D11_FENCE_FLAG_NONE,
                                          IID_PPV_ARGS(fence_.put()));
  if (FAILED(hr)) {
    return hr;
  }
  *operation = "Create GPU completion event";
  completion_event_.attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  if (!completion_event_) {
    return HRESULT_FROM_WIN32(GetLastError());
  }

  D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
  content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  content.InputFrameRate = {fps, 1};
  content.InputWidth = source_width;
  content.InputHeight = source_height;
  content.OutputFrameRate = {fps, 1};
  content.OutputWidth = width;
  content.OutputHeight = height;
  content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
  *operation = "CreateVideoProcessorEnumerator";
  hr = video_device_->CreateVideoProcessorEnumerator(&content, enumerator_.put());
  if (FAILED(hr)) {
    return hr;
  }
  *operation = "Check BGRA video input format";
  UINT format_support = 0;
  hr = enumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                               &format_support);
  if (FAILED(hr) || !(format_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) {
    return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
  }
  *operation = "Check NV12 video output format";
  hr = enumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &format_support);
  if (FAILED(hr) || !(format_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
    return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
  }

  constexpr auto input_color = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  // PR17 CPU coefficients are BT.601 with studio-range Y'CbCr.
  constexpr auto output_color = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
  *operation = "Check BGRA to BT.601 limited-range NV12 conversion";
  const auto formats = enumerator_.try_as<ID3D11VideoProcessorEnumerator1>();
  if (!formats) {
    return E_NOINTERFACE;
  }
  BOOL supported = FALSE;
  hr = formats->CheckVideoProcessorFormatConversion(
      DXGI_FORMAT_B8G8R8A8_UNORM, input_color, DXGI_FORMAT_NV12, output_color,
      &supported);
  if (FAILED(hr) || !supported) {
    return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
  }
  *operation = "CreateVideoProcessor";
  hr = video_device_->CreateVideoProcessor(enumerator_.get(), 0, processor_.put());
  if (FAILED(hr)) {
    return hr;
  }
  const RECT source_rect{0, 0, static_cast<LONG>(source_width),
                         static_cast<LONG>(source_height)};
  const RECT output_rect{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
  video_context_->VideoProcessorSetStreamFrameFormat(
      processor_.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  video_context_->VideoProcessorSetStreamAutoProcessingMode(processor_.get(), 0, FALSE);
  video_context_->VideoProcessorSetStreamSourceRect(processor_.get(), 0, TRUE, &source_rect);
  video_context_->VideoProcessorSetStreamDestRect(processor_.get(), 0, TRUE, &output_rect);
  video_context_->VideoProcessorSetOutputTargetRect(processor_.get(), TRUE, &output_rect);
  video_context_->VideoProcessorSetStreamColorSpace1(processor_.get(), 0, input_color);
  video_context_->VideoProcessorSetOutputColorSpace1(processor_.get(), output_color);

  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_NV12;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
  view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  for (auto& slot : slots_) {
    slot.surface = std::make_shared<GpuNv12Surface>();
    *operation = "Allocate GPU NV12 render target";
    hr = device_->CreateTexture2D(&desc, nullptr, slot.surface->texture.put());
    if (FAILED(hr)) {
      return hr;
    }
    *operation = "Create NV12 video processor output view";
    hr = video_device_->CreateVideoProcessorOutputView(
        slot.surface->texture.get(), enumerator_.get(), &view, slot.view.put());
    if (FAILED(hr)) {
      return hr;
    }
  }
  return S_OK;
}

HRESULT GpuNv12Converter::Submit(
    ID3D11Texture2D* source, std::shared_ptr<const GpuNv12Surface>* surface,
    const char** operation) {
  *operation = "Wait for the previous D3D11 video conversion";
  if (conversion_pending_) {
    const HRESULT completed = Completion();
    if (completed != S_OK) {
      return completed;
    }
    conversion_pending_ = false;
  }
  const auto target = std::find_if(slots_.begin(), slots_.end(),
      [](const auto& slot) { return slot.surface.use_count() == 1; });
  if (target == slots_.end()) {
    return S_FALSE;
  }
  D3D11_TEXTURE2D_DESC desc{};
  source->GetDesc(&desc);
  *operation = "Check WGC BGRA texture dimensions and format";
  if (desc.Width != source_width_ || desc.Height != source_height_ ||
      desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.SampleDesc.Count != 1) {
    return E_INVALIDARG;
  }
  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
  view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  winrt::com_ptr<ID3D11VideoProcessorInputView> input;
  *operation = "Create BGRA video processor input view";
  HRESULT hr = video_device_->CreateVideoProcessorInputView(
      source, enumerator_.get(), &view, input.put());
  if (FAILED(hr)) {
    return hr;
  }
  D3D11_VIDEO_PROCESSOR_STREAM stream{};
  stream.Enable = TRUE;
  stream.pInputSurface = input.get();
  *operation = "VideoProcessorBlt(BGRA to BT.601 limited-range NV12)";
  hr = video_context_->VideoProcessorBlt(processor_.get(), target->view.get(),
                                         0, 1, &stream);
  if (FAILED(hr)) {
    return hr;
  }
  conversion_pending_ = true;
  *surface = target->surface;
  signal_queued_ = false;
  *operation = "Signal D3D11 video conversion fence";
  hr = context_->Signal(fence_.get(), ++fence_value_);
  if (FAILED(hr)) {
    return hr;
  }
  signal_queued_ = true;
  *operation = "Register D3D11 video conversion completion";
  hr = fence_->SetEventOnCompletion(fence_value_, completion_event_.get());
  context_->Flush();
  return FAILED(hr) ? hr : S_OK;
}

HRESULT GpuNv12Converter::Completion() const {
  const HRESULT removed = device_->GetDeviceRemovedReason();
  if (FAILED(removed)) {
    return removed;
  }
  const auto completed = fence_->GetCompletedValue();
  if (completed == UINT64_MAX) {
    return DXGI_ERROR_DEVICE_REMOVED;
  }
  return signal_queued_ && completed >= fence_value_ ? S_OK : S_FALSE;
}

std::size_t GpuNv12Converter::occupied() const {
  return static_cast<std::size_t>(std::count_if(
      slots_.begin(), slots_.end(),
      [](const auto& slot) { return slot.surface.use_count() > 1; }));
}

}  // namespace pctv
