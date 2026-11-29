#include "native/video/h264_encoder.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string_view>
#include <thread>

namespace {

void Check(bool condition, std::string_view message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(1);
  }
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
