#include "native/video/h264_encoder.h"
#include "native/video/gpu_nv12_converter.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string_view>
#include <thread>

namespace {

void Check(bool condition, std::string_view message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

void CheckHr(HRESULT hr, const char* operation) {
  if (FAILED(hr)) {
    std::ostringstream error;
    error << operation << " failed with HRESULT 0x" << std::hex << hr;
    Check(false, error.str());
  }
}

void CheckGpuPipeline() {
  winrt::com_ptr<ID3D11Device> device;
  winrt::com_ptr<ID3D11DeviceContext> context;
  CheckHr(D3D11CreateDevice(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
      D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
      nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()),
      "Create GPU test device");
  const auto multithread = context.as<ID3D11Multithread>();
  multithread->SetMultithreadProtected(TRUE);
  winrt::com_ptr<IDXGIAdapter> adapter;
  CheckHr(device.as<IDXGIDevice>()->GetAdapter(adapter.put()), "Get test adapter");
  DXGI_ADAPTER_DESC identity{};
  CheckHr(adapter->GetDesc(&identity), "Get test adapter identity");

  // Opaque BGRA with independently known PR17 BT.601 limited-range values.
  struct ColorBar { UINT32 bgra; int y; int u; int v; };
  constexpr std::array<ColorBar, 9> bars{{
      {0xff000000, 16, 128, 128}, {0xffffffff, 235, 128, 128},
      {0xff808080, 126, 128, 128}, {0xffff0000, 82, 90, 240},
      {0xff00ff00, 144, 54, 34}, {0xff0000ff, 41, 240, 110},
      {0xff00ffff, 169, 166, 16}, {0xffff00ff, 107, 202, 222},
      {0xffffff00, 210, 16, 146}
  }};
  constexpr UINT width = 288;
  constexpr UINT height = 240;
  constexpr UINT bar_width = width / static_cast<UINT>(bars.size());
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.Usage = D3D11_USAGE_DEFAULT;
  // Matches the bindless layout accepted by video processor input views.
  winrt::com_ptr<ID3D11Texture2D> source;
  CheckHr(device->CreateTexture2D(&desc, nullptr, source.put()), "Create BGRA bars");

  desc.Format = DXGI_FORMAT_NV12;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  winrt::com_ptr<ID3D11Texture2D> staging;
  CheckHr(device->CreateTexture2D(&desc, nullptr, staging.put()), "Create test readback");

  const char* operation = nullptr;
  pctv::GpuNv12Converter converter;
  auto hr = converter.Start(device.get(), width, height, width, height, 30, &operation);
  CheckHr(hr, operation);
  std::vector<UINT32> pixels(width * height);
  for (UINT y = 0; y < height; ++y) {
    for (UINT x = 0; x < width; ++x) {
      pixels[y * width + x] = bars[x / bar_width].bgra;
    }
  }
  const auto submit = [&](pctv::GpuNv12Converter& target,
                          std::shared_ptr<const pctv::GpuNv12Surface>* surface) {
    const HRESULT result = target.Submit(source.get(), surface, &operation);
    CheckHr(result, operation);
    if (result == S_OK) {
      Check(WaitForSingleObject(target.completion_event(), 1000) == WAIT_OBJECT_0 &&
                target.Completion() == S_OK,
            "GPU video processor fence did not complete");
    }
    return result;
  };
  context->UpdateSubresource(source.get(), 0, nullptr, pixels.data(),
                             width * sizeof(UINT32), 0);
  std::array<std::shared_ptr<const pctv::GpuNv12Surface>,
             pctv::GpuNv12Converter::kPoolSize> leases;
  for (auto& lease : leases) {
    Check(submit(converter, &lease) == S_OK, "pool exhausted before its capacity");
  }
  std::shared_ptr<const pctv::GpuNv12Surface> surface;
  Check(converter.occupied() == leases.size() && submit(converter, &surface) == S_FALSE,
        "GPU pool overwrote a leased slot");
  auto* released_texture = leases.back()->texture.get();
  leases.back().reset();
  Check(submit(converter, &surface) == S_OK && surface->texture.get() == released_texture,
        "GPU pool did not reclaim its only free slot");
  for (auto& lease : leases) {
    lease.reset();
  }
  context->CopyResource(staging.get(), surface->texture.get());
  D3D11_MAPPED_SUBRESOURCE mapped{};
  CheckHr(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped), "Test NV12 Map");
  const auto* y_plane = static_cast<const std::uint8_t*>(mapped.pData);
  const auto* uv_plane = y_plane + height * mapped.RowPitch;
  for (UINT i = 0; i < bars.size(); ++i) {
    const auto x = i * bar_width + bar_width / 2;
    const int y = y_plane[(height / 2) * mapped.RowPitch + x];
    const int u = uv_plane[(height / 4) * mapped.RowPitch + x];
    const int v = uv_plane[(height / 4) * mapped.RowPitch + x + 1];
    std::cout << "Color bar " << i << " YUV=" << y << ',' << u << ',' << v << '\n';
    Check(std::abs(y - bars[i].y) <= 2 && std::abs(u - bars[i].u) <= 2 &&
              std::abs(v - bars[i].v) <= 2,
          "NV12 color differs from PR17 BT.601 limited range");
  }
  context->Unmap(staging.get(), 0);
  surface.reset();

  for (const UINT glyph_x : {70, 76}) {
    constexpr UINT glyph_y = 6;
    std::fill_n(pixels.begin() + glyph_y * width + 2 * bar_width, bar_width, bars[2].bgra);
    pixels[glyph_y * width + glyph_x] = bars[0].bgra;
    pixels[glyph_y * width + glyph_x + 1] = bars[1].bgra;
    context->UpdateSubresource(source.get(), 0, nullptr, pixels.data(),
                               width * sizeof(UINT32), 0);
    Check(submit(converter, &surface) == S_OK, "Could not convert moving glyph");
    context->CopyResource(staging.get(), surface->texture.get());
    CheckHr(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped), "Map moving glyph");
    const auto* row = static_cast<const std::uint8_t*>(mapped.pData) + glyph_y * mapped.RowPitch;
    Check(std::abs(row[glyph_x] - 16) <= 2 && std::abs(row[glyph_x + 1] - 235) <= 2 &&
              std::abs(row[glyph_x == 70 ? 76 : 70] - 126) <= 2,
          "GPU luma did not preserve the one-pixel pattern between updates");
    context->Unmap(staging.get(), 0);
    surface.reset();
  }

  pctv::VideoStreamConfig config;
  config.width = width;
  config.height = height;
  config.bitrate_kbps = 2000;
  SetEnvironmentVariableW(L"PCTV_MIRROR_ENCODER_MODE", L"software");
  SetEnvironmentVariableW(L"PCTV_MIRROR_ENCODER_INPUT_MODE", L"gpu_required");
  pctv::H264Encoder encoder;
  std::string error;
  Check(!encoder.Start(config, &error), "software with gpu_required was accepted");
  SetEnvironmentVariableW(L"PCTV_MIRROR_TEST_FAIL_HARDWARE_ENCODER", nullptr);
  SetEnvironmentVariableW(L"PCTV_MIRROR_ENCODER_MODE", L"hardware_required");
  Check(!encoder.Start(config, &error) && error.find("0x80004002") != std::string::npos,
        "gpu_required silently fell back with no GPU device");
  SetEnvironmentVariableW(L"PCTV_MIRROR_ENCODER_INPUT_MODE", L"gpu_auto");
  const bool fallback = encoder.Start(config, &error, identity.AdapterLuid, nullptr,
                                      "Injected GPU failure");
  Check(fallback, error);
  Check(encoder.diagnostics().effective_input_mode == "cpu" &&
            encoder.diagnostics().selected_encoder_hardware,
        "gpu_auto GPU failure did not preserve CPU-input hardware encoding");
  encoder.Stop();
  SetEnvironmentVariableW(L"PCTV_MIRROR_ENCODER_INPUT_MODE", L"gpu_required");
  config.width = 1920;
  config.height = 1080;
  config.bitrate_kbps = 8000;
  for (const int fps : {24, 30, 60}) {
    config.fps = config.keyframe_interval_frames = fps;
    pctv::GpuNv12Converter encoder_converter;
    hr = encoder_converter.Start(device.get(), width, height, config.width,
                                 config.height, fps, &operation);
    CheckHr(hr, operation);
    error.clear();
    const bool started = encoder.Start(config, &error, identity.AdapterLuid, device.get());
    Check(started, error);
    std::vector<pctv::EncodedAccessUnit> output;
    for (UINT i = 0; i < 24; ++i) {
      // Move a black/white one-pixel glyph across the gray bar.
      std::fill_n(pixels.begin() + 6 * width + 2 * bar_width, bar_width, bars[2].bgra);
      pixels[6 * width + 2 * bar_width + i] = bars[0].bgra;
      pixels[6 * width + 2 * bar_width + i + 1] = bars[1].bgra;
      context->UpdateSubresource(source.get(), 0, nullptr, pixels.data(),
                                 width * sizeof(UINT32), 0);
      pctv::Nv12Frame frame;
      frame.width = config.width;
      frame.height = config.height;
      frame.pts_us = 40'000 + i * 1'000'000 / fps;
      Check(submit(encoder_converter, &frame.gpu_surface) == S_OK,
            "GPU encoder exhausted the pool");
      bool accepted = false;
      const bool ok = encoder.Encode(frame, &output, &accepted, nullptr, &error);
      Check(ok && accepted, error.empty() ? "GPU input was backpressured" : error);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
      while (output.size() <= i && std::chrono::steady_clock::now() < deadline) {
        const bool polled = encoder.Poll(&output, &error);
        Check(polled, error);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      Check(output.size() == i + 1 && output.back().pts_us == frame.pts_us,
            "DXGI sample did not produce timestamp-matched H.264 output");
    }
    const auto diagnostics = encoder.diagnostics();
    Check(diagnostics.dxgi_inputs_accepted == 24 &&
              diagnostics.cpu_nv12_sample_copies == 0 &&
              diagnostics.effective_input_mode == "gpu" &&
              output.front().key_frame && encoder.parameter_sets().complete(),
          "DXGI submission, copy count, or H.264 startup integrity failed");
    std::cout << fps << " FPS DXGI accepted=" << diagnostics.dxgi_inputs_accepted
              << " CPU copies=" << diagnostics.cpu_nv12_sample_copies
              << " capture LUID=" << diagnostics.capture_adapter
              << " encoder=" << diagnostics.encoder_adapter << '\n';
    encoder.Stop();
    Check(encoder_converter.occupied() == 0, "GPU encoder retained leases after shutdown");
  }

  pctv::GpuNv12Converter shutdown_converter;
  hr = shutdown_converter.Start(device.get(), width, height, config.width,
                                config.height, config.fps, &operation);
  CheckHr(hr, operation);
  error.clear();
  const bool started = encoder.Start(config, &error, identity.AdapterLuid, device.get());
  Check(started, error);
  SetEnvironmentVariableW(L"PCTV_MIRROR_TEST_DEFER_GPU_OUTPUT", L"1");
  pctv::Nv12Frame frame;
  frame.width = config.width;
  frame.height = config.height;
  Check(submit(shutdown_converter, &frame.gpu_surface) == S_OK,
        "Could not obtain a surface for pending-input shutdown");
  std::vector<pctv::EncodedAccessUnit> output;
  bool accepted = false;
  const bool encoded = encoder.Encode(frame, &output, &accepted, nullptr, &error);
  Check(encoded, error);
  frame.gpu_surface.reset();
  Check(accepted && output.empty() && encoder.has_pending_hardware_output() &&
            shutdown_converter.occupied() == 1,
        "Shutdown test did not leave a real accepted DXGI input pending");
  encoder.Stop();
  SetEnvironmentVariableW(L"PCTV_MIRROR_TEST_DEFER_GPU_OUTPUT", nullptr);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  while (shutdown_converter.occupied() > 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  Check(shutdown_converter.occupied() == 0 && !encoder.has_pending_hardware_output(),
        "Encoder shutdown retained a pending input or GPU surface lease");
  std::cout << "Pending DXGI input released during encoder shutdown\n";
}

void CheckEncodedStream(pctv::H264Encoder* encoder,
                        const pctv::VideoStreamConfig& config,
                        bool hardware) {
  pctv::Nv12Frame frame;
  frame.width = config.width;
  frame.height = config.height;
  const auto pixels = static_cast<std::size_t>(frame.width) * frame.height;
  frame.data.assign(pixels * 3 / 2, 128);
  std::vector<std::uint64_t> accepted;
  std::vector<pctv::EncodedAccessUnit> output;
  std::string error;
  const auto start = std::chrono::steady_clock::now();
  for (int index = 0; index < 24; ++index) {
    frame.pts_us = 40'000 + static_cast<std::uint64_t>(index) * 1'000'000 / config.fps;
    std::fill_n(frame.data.begin() + index * 64, 64, std::uint8_t{32});
    bool input_accepted = false;
    const bool ok = encoder->Encode(frame, &output, &input_accepted, nullptr, &error);
    Check(ok, error);
    if (input_accepted) {
      accepted.push_back(frame.pts_us);
    }
    std::this_thread::sleep_until(start + std::chrono::microseconds(
        static_cast<std::int64_t>(index + 1) * 1'000'000 / config.fps));
  }

  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  while (hardware && output.size() < accepted.size() &&
         std::chrono::steady_clock::now() < end) {
    const bool ok = encoder->Poll(&output, &error);
    Check(ok, error);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  Check(output.size() >= 20 && output.size() <= accepted.size(),
        "encoder emitted too few pictures or more pictures than accepted inputs");
  Check(output.front().key_frame && encoder->parameter_sets().complete(),
        "first access unit did not supply decoder configuration and IDR");
  for (std::size_t i = 0; i < output.size(); ++i) {
    const auto& picture = output[i];
    Check(picture.pts_us == accepted[i], "access unit PTS did not match its input");
    Check(picture.annex_b.size() >= 4 && picture.annex_b[0] == 0 &&
              picture.annex_b[1] == 0 &&
              (picture.annex_b[2] == 1 ||
               (picture.annex_b[2] == 0 && picture.annex_b[3] == 1)),
          "access unit did not use Annex B framing");
  }
  if (hardware) {
    Check(output.size() == accepted.size(), "hardware did not finish its pending frames");
    bool accepted_duplicate = false;
    const auto output_count = output.size();
    const bool ok = encoder->Encode(frame, &output, &accepted_duplicate, nullptr, &error);
    Check(!ok && !accepted_duplicate && output.size() == output_count &&
              error.find("PTS") != std::string::npos,
          "hardware accepted a duplicate input PTS");
  }
}

void ProbeDxgiManager() {
  if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
    std::cout << "D3D11 capability probe: MFStartup unavailable\n";
    return;
  }
  {
    winrt::com_ptr<ID3D11Device> device;
    const HRESULT device_hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, nullptr);
    winrt::com_ptr<IMFDXGIDeviceManager> manager;
    UINT token = 0;
    HRESULT manager_hr = device_hr;
    if (SUCCEEDED(manager_hr)) {
      manager_hr = MFCreateDXGIDeviceManager(&token, manager.put());
    }
    if (SUCCEEDED(manager_hr)) {
      manager_hr = manager->ResetDevice(device.get(), token);
    }

    MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, MFVideoFormat_H264};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    const HRESULT enumerate_hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE,
        nullptr, &output, &activates, &count);
    std::cout << "D3D11 video device/manager=0x" << std::hex << manager_hr
              << " hardware enum=0x" << enumerate_hr << " count=" << std::dec
              << count << '\n';
    for (UINT32 index = 0; index < count; ++index) {
      winrt::com_ptr<IMFActivate> activation;
      activation.attach(activates[index]);
      if (!activation) {
        continue;
      }
      winrt::com_ptr<IMFTransform> transform;
      HRESULT hr = activation->ActivateObject(IID_PPV_ARGS(transform.put()));
      if (SUCCEEDED(hr)) {
        winrt::com_ptr<IMFAttributes> attrs;
        UINT32 aware = FALSE;
        hr = transform->GetAttributes(attrs.put());
        if (SUCCEEDED(hr)) {
          hr = attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware);
        }
        if (SUCCEEDED(hr) && aware && SUCCEEDED(manager_hr)) {
          hr = attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
          if (SUCCEEDED(hr)) {
            hr = transform->ProcessMessage(
                MFT_MESSAGE_SET_D3D_MANAGER,
                reinterpret_cast<ULONG_PTR>(manager.get()));
          }
          if (SUCCEEDED(hr)) {
            transform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
          }
        }
        std::cout << "Hardware candidate " << std::dec << index
                  << " MF_SA_D3D11_AWARE=" << aware
                  << " SET_D3D_MANAGER=0x" << std::hex
                  << (SUCCEEDED(manager_hr) && aware ? hr : E_NOINTERFACE)
                  << '\n';
        if (const auto shutdown = transform.try_as<IMFShutdown>()) {
          shutdown->Shutdown();
        }
      }
      activation->ShutdownObject();
    }
    CoTaskMemFree(activates);
  }
  MFShutdown();
}

}  // namespace

int main(int argc, char** argv) {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  if (argc == 2 && std::string_view(argv[1]) == "--gpu") {
    CheckGpuPipeline();
    std::cout << "GPU pipeline tests passed\n";
    return 0;
  }
  Check(pctv::ParseEncoderMode(L"") == pctv::EncoderMode::kSoftware,
        "missing encoder mode did not select software");
  Check(pctv::ParseEncoderMode(L"unsupported") == pctv::EncoderMode::kSoftware,
        "invalid encoder mode did not select software");

  // A 321-byte AVC NAL looks like a three-byte Annex B start code.
  std::vector<std::uint8_t> avc(4 + 321, 0x55);
  avc[0] = avc[1] = 0;
  avc[2] = 1;
  avc[3] = 0x41;
  avc[4] = 0x65;
  auto annex_b = pctv::NormalizeHardwareH264Sample(avc, 4);
  Check(annex_b.size() == avc.size() && annex_b[2] == 0 &&
            annex_b[3] == 1 && annex_b[4] == 0x65,
        "AVC length prefix was mistaken for an Annex B start code");
  Check(pctv::NormalizeHardwareH264Sample(annex_b, 0) == annex_b,
        "Annex B handling changed");
  avc.pop_back();
  Check(pctv::NormalizeHardwareH264Sample(avc, 4).empty(),
        "truncated AVC NAL was accepted");
  Check(pctv::NormalizeHardwareH264Sample(
            std::vector<std::uint8_t>(8 * 1024 * 1024 + 1), 0).empty(),
        "H.264 access unit above the wire limit was accepted");

  const bool test_hardware = argc == 2 && std::string_view(argv[1]) == "--hardware";
  pctv::H264Encoder encoder;
  pctv::VideoStreamConfig config;
  config.width = 320;
  config.height = 240;
  config.bitrate_kbps = 1000;
  std::string error;
  SetEnvironmentVariableW(L"PCTV_MIRROR_ENCODER_MODE", nullptr);
  SetEnvironmentVariableW(L"PCTV_MIRROR_TEST_FAIL_HARDWARE_ENCODER", L"1");
  bool started = encoder.Start(config, &error);
  Check(started, error);
  Check(encoder.diagnostics().effective_encoder_mode == "software" &&
            encoder.diagnostics().encoder_fallback_reason.empty(),
        "software default attempted hardware");
  CheckEncodedStream(&encoder, config, false);
  encoder.Stop();

  SetEnvironmentVariableW(L"PCTV_MIRROR_ENCODER_MODE", L"auto");
  started = encoder.Start(config, &error);
  Check(started, error);
  Check(encoder.diagnostics().effective_encoder_mode == "software" &&
            encoder.diagnostics().encoder_fallback_reason.find("Injected") != std::string::npos,
        "auto did not report forced hardware failure and software fallback");
  CheckEncodedStream(&encoder, config, false);
  encoder.Stop();

  SetEnvironmentVariableW(L"PCTV_MIRROR_ENCODER_MODE", L"hardware_required");
  started = encoder.Start(config, &error);
  Check(!started && error.find("Injected") != std::string::npos &&
            encoder.diagnostics().effective_encoder_mode == "unavailable",
        "hardware_required did not fail explicitly");

  if (test_hardware) {
    SetEnvironmentVariableW(L"PCTV_MIRROR_TEST_FAIL_HARDWARE_ENCODER", nullptr);
    config.width = 1920;
    config.height = 1080;
    config.bitrate_kbps = 8000;
    for (const int fps : {24, 30, 60}) {
      config.fps = config.keyframe_interval_frames = fps;
      started = encoder.Start(config, &error);
      Check(started, error);
      const auto info = encoder.diagnostics();
      Check(info.selected_encoder_hardware && info.selected_encoder_async &&
                !info.encoder_clsid.empty(),
            "hardware run did not activate an asynchronous hardware MFT");
      std::cout << fps << " FPS " << info.selected_encoder_name << " "
                << info.encoder_clsid << " " << info.encoder_adapter << " "
                << info.verified_encoder_options << '\n';
      CheckEncodedStream(&encoder, config, true);
      encoder.Stop();
    }
    ProbeDxgiManager();
  }
  std::cout << "H264 encoder tests passed\n";
}
