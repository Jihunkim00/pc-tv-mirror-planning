#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "native/video/h264_encoder.h"
#include "native/video/gpu_nv12_converter.h"

#include <codecapi.h>
#include <dxgi1_2.h>
#include <mfidl.h>
#include <mfapi.h>
#include <mferror.h>
#include <windows.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <limits>
#include <chrono>
#include <sstream>

namespace pctv {

class HardwareEncoderEvents
    : public winrt::implements<HardwareEncoderEvents, IMFAsyncCallback> {
 public:
  explicit HardwareEncoderEvents(winrt::com_ptr<IMFMediaEventGenerator> source)
      : source_(std::move(source)) {}

  HRESULT Start() { return source_->BeginGetEvent(this, nullptr); }

  HRESULT STDMETHODCALLTYPE GetParameters(DWORD*, DWORD*) noexcept override {
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* result) noexcept override {
    winrt::com_ptr<IMFMediaEvent> event;
    HRESULT hr = source_->EndGetEvent(result, event.put());
    MediaEventType type = MEUnknown;
    if (SUCCEEDED(hr)) {
      hr = event->GetType(&type);
    }
    if (SUCCEEDED(hr)) {
      HRESULT event_status = S_OK;
      hr = event->GetStatus(&event_status);
      if (SUCCEEDED(hr)) {
        hr = event_status;
      }
    }
    std::lock_guard lock(mutex_);
    if (stopped_) {
      return S_OK;
    }
    if (SUCCEEDED(hr) && count_ == events_.size()) {
      hr = MF_E_NOTACCEPTING;
    }
    if (SUCCEEDED(hr)) {
      events_[(head_ + count_++) % events_.size()] = type;
      hr = source_->BeginGetEvent(this, nullptr);
    }
    failure_ = hr;
    ready_.notify_one();
    return S_OK;
  }

  HRESULT Next(std::chrono::steady_clock::time_point deadline,
               MediaEventType* type) {
    std::unique_lock lock(mutex_);
    ready_.wait_until(lock, deadline, [this]() {
      return stopped_ || FAILED(failure_) || count_ != 0;
    });
    if (FAILED(failure_)) {
      return failure_;
    }
    if (count_ == 0 || stopped_) {
      return S_FALSE;
    }
    *type = events_[head_];
    head_ = (head_ + 1) % events_.size();
    --count_;
    return S_OK;
  }

  void Stop() {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    ready_.notify_all();
  }

 private:
  winrt::com_ptr<IMFMediaEventGenerator> source_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::array<MediaEventType, 32> events_{};
  std::size_t head_ = 0;
  std::size_t count_ = 0;
  HRESULT failure_ = S_OK;
  bool stopped_ = false;
};

namespace {

constexpr std::size_t kMaxHardwarePending = 8;
// Keep producer-side bounds consistent with the existing video wire format.
constexpr std::size_t kMaxAccessUnitBytes = 8 * 1024 * 1024;
constexpr std::size_t kMaxParameterSetBytes = 64 * 1024;
constexpr std::uint64_t kHardwareStallUs = 500'000;

constexpr std::uint64_t kRollingWindowUs = 5'000'000;

std::uint64_t NowUs() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

double UsToMs(std::uint64_t value_us) {
  return static_cast<double>(value_us) / 1000.0;
}

void TrimSamples(std::deque<std::pair<std::uint64_t, double>>* samples,
                 std::uint64_t now_us) {
  const std::uint64_t cutoff =
      now_us > kRollingWindowUs ? now_us - kRollingWindowUs : 0;
  while (!samples->empty() && samples->front().first < cutoff) {
    samples->pop_front();
  }
}

void RecordSample(std::deque<std::pair<std::uint64_t, double>>* samples,
                  std::uint64_t now_us,
                  double value_ms) {
  samples->push_back({now_us, value_ms});
  TrimSamples(samples, now_us);
}

double Average(const std::deque<std::pair<std::uint64_t, double>>& samples) {
  if (samples.empty()) {
    return 0.0;
  }
  double total = 0.0;
  for (const auto& sample : samples) {
    total += sample.second;
  }
  return total / static_cast<double>(samples.size());
}

double Percentile(const std::deque<std::pair<std::uint64_t, double>>& samples,
                  std::size_t percentile) {
  if (samples.empty()) {
    return 0.0;
  }
  std::vector<double> values;
  values.reserve(samples.size());
  for (const auto& sample : samples) {
    values.push_back(sample.second);
  }
  std::sort(values.begin(), values.end());
  return values[((values.size() - 1) * percentile) / 100];
}

double P95(const std::deque<std::pair<std::uint64_t, double>>& samples) {
  return Percentile(samples, 95);
}

std::string HResultText(const char* operation, HRESULT hr) {
  std::ostringstream stream;
  stream << operation << " failed with HRESULT 0x" << std::hex << hr;
  return stream.str();
}

bool Failed(HRESULT hr, const char* operation, std::string* error) {
  if (SUCCEEDED(hr)) {
    return false;
  }
  *error = HResultText(operation, hr);
  return true;
}

std::string AdapterLuidText(LUID luid) {
  std::ostringstream text;
  text << std::hex << luid.HighPart << ':' << luid.LowPart;
  return text.str();
}

// The DXGI buffer owns this lease even if the MFT drops the IMFSample while
// keeping the IMFMediaBuffer. The encoder also leases submitted input through
// timestamp-matched output, covering processing after an early COM release.
class DxgiBufferLease : public winrt::implements<DxgiBufferLease, IUnknown> {
 public:
  explicit DxgiBufferLease(std::shared_ptr<const GpuNv12Surface> surface)
      : surface_(std::move(surface)) {}

 private:
  std::shared_ptr<const GpuNv12Surface> surface_;
};

constexpr GUID kDxgiBufferLeaseKey{
    0x3f07f472, 0x0884, 0x4112, {0xac, 0x9f, 0xf5, 0xec, 0xf6, 0x80, 0xbd, 0x92}};

std::string VideoFormatText(const char* prefix, const VideoStreamConfig& config) {
  std::ostringstream stream;
  stream << prefix << " " << config.width << "x" << config.height << "@"
         << config.fps;
  return stream.str();
}

bool StartsWithStartCode(const std::vector<std::uint8_t>& bytes) {
  return bytes.size() >= 4 && bytes[0] == 0 && bytes[1] == 0 &&
         (bytes[2] == 1 || (bytes[2] == 0 && bytes[3] == 1));
}

void AppendStartCode(std::vector<std::uint8_t>* output) {
  output->push_back(0);
  output->push_back(0);
  output->push_back(0);
  output->push_back(1);
}

std::size_t StartCodeLengthAt(const std::vector<std::uint8_t>& bytes,
                              std::size_t offset) {
  if (offset + 4 <= bytes.size() && bytes[offset] == 0 &&
      bytes[offset + 1] == 0 && bytes[offset + 2] == 0 &&
      bytes[offset + 3] == 1) {
    return 4;
  }
  if (offset + 3 <= bytes.size() && bytes[offset] == 0 &&
      bytes[offset + 1] == 0 && bytes[offset + 2] == 1) {
    return 3;
  }
  return 0;
}

std::size_t FindStartCode(const std::vector<std::uint8_t>& bytes,
                          std::size_t offset) {
  while (offset < bytes.size()) {
    if (StartCodeLengthAt(bytes, offset) != 0) {
      return offset;
    }
    ++offset;
  }
  return std::string::npos;
}

struct NalUnitRange {
  std::size_t payload_offset = 0;
  std::size_t end_offset = 0;
  int type = 0;
};

std::vector<NalUnitRange> FindNalUnits(
    const std::vector<std::uint8_t>& annex_b, bool require_payload = false) {
  std::vector<NalUnitRange> units;
  std::size_t start = FindStartCode(annex_b, 0);
  if (start == std::string::npos) {
    if (!annex_b.empty()) {
      units.push_back({0, annex_b.size(), annex_b[0] & 0x1F});
    }
    return units;
  }

  while (start != std::string::npos) {
    const std::size_t start_code_length = StartCodeLengthAt(annex_b, start);
    const std::size_t payload_offset = start + start_code_length;
    const std::size_t next_start = FindStartCode(annex_b, payload_offset);
    const std::size_t end_offset =
        next_start == std::string::npos ? annex_b.size() : next_start;
    if (payload_offset < end_offset) {
      units.push_back(
          {payload_offset, end_offset, annex_b[payload_offset] & 0x1F});
    } else if (require_payload) {
      return {};
    }
    start = next_start;
  }
  return units;
}

std::vector<std::uint8_t> CopyNalUnitWithStartCode(
    const std::vector<std::uint8_t>& annex_b,
    const NalUnitRange& range) {
  std::vector<std::uint8_t> output;
  output.reserve(4 + range.end_offset - range.payload_offset);
  AppendStartCode(&output);
  output.insert(output.end(), annex_b.begin() + range.payload_offset,
                annex_b.begin() + range.end_offset);
  return output;
}

H264ParameterSets ExtractParameterSets(
    const std::vector<std::uint8_t>& annex_b) {
  H264ParameterSets sets;
  for (const auto& unit : FindNalUnits(annex_b)) {
    if (unit.type == 7 && sets.sps.empty()) {
      sets.sps = CopyNalUnitWithStartCode(annex_b, unit);
    } else if (unit.type == 8 && sets.pps.empty()) {
      sets.pps = CopyNalUnitWithStartCode(annex_b, unit);
    }
  }
  return sets;
}

std::string NalTypesText(const std::vector<std::uint8_t>& annex_b) {
  std::ostringstream stream;
  bool first = true;
  for (const auto& unit : FindNalUnits(annex_b)) {
    if (!first) {
      stream << ",";
    }
    first = false;
    stream << unit.type;
  }
  return first ? std::string("none") : stream.str();
}

void Log(const std::string& message) {
  const std::string line = "[pc-tv-mirror] " + message + "\n";
  OutputDebugStringA(line.c_str());
}

void WarnUnsupported(HRESULT hr, const char* option) {
  std::ostringstream stream;
  stream << option << " unsupported, HRESULT 0x" << std::hex << hr;
  Log(stream.str());
}

void AppendOption(std::string* target, const std::string& option) {
  if (target == nullptr) {
    return;
  }
  if (!target->empty()) {
    *target += ", ";
  }
  *target += option;
}

std::string WideToUtf8(const wchar_t* value) {
  if (value == nullptr || value[0] == L'\0') {
    return {};
  }
  const int size = WideCharToMultiByte(CP_UTF8, 0, value, -1, nullptr, 0,
                                      nullptr, nullptr);
  if (size <= 1) {
    return {};
  }
  std::string output(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value, -1, output.data(), size, nullptr,
                      nullptr);
  output.pop_back();
  return output;
}

void SetCodecApiBool(ICodecAPI* codec_api,
                     const GUID& key,
                     VARIANT_BOOL bool_value,
                     const char* option,
                     H264EncoderDiagnostics* diagnostics) {
  VARIANT value;
  VariantInit(&value);
  value.vt = VT_BOOL;
  value.boolVal = bool_value;
  const HRESULT hr = codec_api->SetValue(&key, &value);
  VariantClear(&value);
  if (FAILED(hr)) {
    WarnUnsupported(hr, option);
    AppendOption(&diagnostics->unsupported_encoder_options, option);
  } else {
    AppendOption(&diagnostics->low_latency_options_applied, option);
  }
}

void SetCodecApiU4(ICodecAPI* codec_api,
                   const GUID& key,
                   ULONG integer_value,
                   const char* option,
                   H264EncoderDiagnostics* diagnostics) {
  VARIANT value;
  VariantInit(&value);
  value.vt = VT_UI4;
  value.ulVal = integer_value;
  const HRESULT hr = codec_api->SetValue(&key, &value);
  VariantClear(&value);
  if (FAILED(hr)) {
    WarnUnsupported(hr, option);
    AppendOption(&diagnostics->unsupported_encoder_options, option);
  } else {
    AppendOption(&diagnostics->low_latency_options_applied, option);
  }
}

void ApplyLowLatencyOptions(IMFTransform* transform,
                            int keyframe_interval_frames,
                            H264EncoderDiagnostics* diagnostics) {
  winrt::com_ptr<IMFAttributes> attributes;
  HRESULT hr = transform->QueryInterface(IID_PPV_ARGS(attributes.put()));
  if (SUCCEEDED(hr)) {
    UINT32 d3d11_aware = FALSE;
    if (SUCCEEDED(attributes->GetUINT32(MF_SA_D3D11_AWARE, &d3d11_aware))) {
      diagnostics->encoder_d3d11_aware = d3d11_aware != FALSE;
    }
    UINT32 async_mft = FALSE;
    if (SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &async_mft))) {
      diagnostics->selected_encoder_async = async_mft != FALSE;
    }
    hr = attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
    if (FAILED(hr)) {
      WarnUnsupported(hr, "MF_LOW_LATENCY");
      AppendOption(&diagnostics->unsupported_encoder_options, "MF_LOW_LATENCY");
    } else {
      AppendOption(&diagnostics->low_latency_options_applied, "MF_LOW_LATENCY");
    }
  } else {
    WarnUnsupported(hr, "IMFAttributes for MF_LOW_LATENCY");
    AppendOption(&diagnostics->unsupported_encoder_options,
                 "IMFAttributes for MF_LOW_LATENCY");
  }

  winrt::com_ptr<ICodecAPI> codec_api;
  hr = transform->QueryInterface(IID_PPV_ARGS(codec_api.put()));
  if (FAILED(hr)) {
    WarnUnsupported(hr, "ICodecAPI low latency options");
    AppendOption(&diagnostics->unsupported_encoder_options,
                 "ICodecAPI low latency options");
    return;
  }

  SetCodecApiBool(codec_api.get(), CODECAPI_AVLowLatencyMode, VARIANT_TRUE,
                  "CODECAPI_AVLowLatencyMode", diagnostics);
  SetCodecApiU4(codec_api.get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0,
                "CODECAPI_AVEncMPVDefaultBPictureCount", diagnostics);
  SetCodecApiU4(codec_api.get(), CODECAPI_AVEncMPVGOPSize,
                static_cast<ULONG>(std::max(1, keyframe_interval_frames)),
                "CODECAPI_AVEncMPVGOPSize", diagnostics);
  SetCodecApiU4(codec_api.get(), CODECAPI_AVEncCommonRateControlMode,
                eAVEncCommonRateControlMode_CBR,
                "CODECAPI_AVEncCommonRateControlMode", diagnostics);
}

std::vector<std::uint8_t> ConvertLengthPrefixedToAnnexB(
    const std::vector<std::uint8_t>& bytes, std::uint32_t length_size) {
  std::vector<std::uint8_t> output;
  std::size_t offset = 0;
  while (offset + length_size <= bytes.size()) {
    std::uint32_t length = 0;
    for (std::uint32_t i = 0; i < length_size; ++i) {
      length = (length << 8) | bytes[offset++];
    }
    if (length == 0 || offset + length > bytes.size()) {
      return {};
    }
    AppendStartCode(&output);
    output.insert(output.end(), bytes.begin() + offset,
                  bytes.begin() + offset + length);
    offset += length;
  }
  if (offset != bytes.size()) {
    return {};
  }
  return output;
}

std::vector<std::uint8_t> ConvertAvccToAnnexB(
    const std::vector<std::uint8_t>& bytes) {
  if (StartsWithStartCode(bytes)) {
    return bytes;
  }
  if (bytes.size() < 7 || bytes[0] != 1) {
    return {};
  }

  std::vector<std::uint8_t> output;
  std::size_t offset = 5;
  const int sps_count = bytes[offset++] & 0x1F;
  for (int index = 0; index < sps_count; ++index) {
    if (offset + 2 > bytes.size()) {
      return {};
    }
    const std::uint16_t length =
        static_cast<std::uint16_t>((bytes[offset] << 8) | bytes[offset + 1]);
    offset += 2;
    if (offset + length > bytes.size()) {
      return {};
    }
    AppendStartCode(&output);
    output.insert(output.end(), bytes.begin() + offset,
                  bytes.begin() + offset + length);
    offset += length;
  }

  if (offset >= bytes.size()) {
    return output;
  }
  const int pps_count = bytes[offset++];
  for (int index = 0; index < pps_count; ++index) {
    if (offset + 2 > bytes.size()) {
      return {};
    }
    const std::uint16_t length =
        static_cast<std::uint16_t>((bytes[offset] << 8) | bytes[offset + 1]);
    offset += 2;
    if (offset + length > bytes.size()) {
      return {};
    }
    AppendStartCode(&output);
    output.insert(output.end(), bytes.begin() + offset,
                  bytes.begin() + offset + length);
    offset += length;
  }

  return output;
}

std::vector<std::uint8_t> BlobAttribute(IMFAttributes* attributes,
                                        const GUID& key) {
  UINT32 size = 0;
  if (FAILED(attributes->GetBlobSize(key, &size)) || size == 0) {
    return {};
  }
  std::vector<std::uint8_t> bytes(size);
  UINT32 actual_size = 0;
  if (FAILED(attributes->GetBlob(key, bytes.data(), size, &actual_size))) {
    return {};
  }
  bytes.resize(actual_size);
  return bytes;
}

}  // namespace

const char* EncoderModeName(EncoderMode mode) {
  switch (mode) {
    case EncoderMode::kAuto:
      return "auto";
    case EncoderMode::kHardwareRequired:
      return "hardware_required";
    default:
      return "software";
  }
}

const char* EncoderInputModeName(EncoderInputMode mode) {
  switch (mode) {
    case EncoderInputMode::kCpu:
      return "cpu";
    case EncoderInputMode::kGpuAuto:
      return "gpu_auto";
    case EncoderInputMode::kGpuRequired:
      return "gpu_required";
    case EncoderInputMode::kInvalid:
      return "invalid";
  }
  return "invalid";
}

EncoderMode ParseEncoderMode(std::wstring_view value) {
  if (value == L"auto") {
    return EncoderMode::kAuto;
  }
  if (value == L"hardware_required") {
    return EncoderMode::kHardwareRequired;
  }
  return EncoderMode::kSoftware;
}

EncoderMode RequestedEncoderMode() {
  wchar_t value[24]{};
  const DWORD length =
      GetEnvironmentVariableW(L"PCTV_MIRROR_ENCODER_MODE", value, ARRAYSIZE(value));
  return length < ARRAYSIZE(value) ? ParseEncoderMode({value, length})
                                   : EncoderMode::kSoftware;
}

EncoderInputMode ParseEncoderInputMode(std::wstring_view value) {
  if (value.empty() || value == L"cpu") {
    return EncoderInputMode::kCpu;
  }
  if (value == L"gpu_auto") {
    return EncoderInputMode::kGpuAuto;
  }
  if (value == L"gpu_required") {
    return EncoderInputMode::kGpuRequired;
  }
  return EncoderInputMode::kInvalid;
}

EncoderInputMode RequestedEncoderInputMode() {
  wchar_t value[24]{};
  const DWORD length = GetEnvironmentVariableW(
      L"PCTV_MIRROR_ENCODER_INPUT_MODE", value, ARRAYSIZE(value));
  return length < ARRAYSIZE(value) ? ParseEncoderInputMode({value, length})
                                   : EncoderInputMode::kInvalid;
}

std::vector<std::uint8_t> NormalizeHardwareH264Sample(
    const std::vector<std::uint8_t>& encoded,
    std::uint32_t advertised_nal_length_size) {
  if (encoded.empty() || encoded.size() > kMaxAccessUnitBytes ||
      advertised_nal_length_size > 4) {
    return {};
  }
  if (advertised_nal_length_size != 0) {
    // A length prefix can itself begin with 00 00 01. Honor avcC metadata.
    return ConvertLengthPrefixedToAnnexB(encoded, advertised_nal_length_size);
  }
  return StartsWithStartCode(encoded) ? encoded
                                     : ConvertLengthPrefixedToAnnexB(encoded, 4);
}

H264Encoder::H264Encoder() = default;

H264Encoder::~H264Encoder() {
  Stop();
}

bool H264Encoder::Start(const VideoStreamConfig& config, std::string* error,
                        std::optional<LUID> capture_adapter,
                        ID3D11Device* gpu_device,
                        const std::string& input_fallback_reason) {
  Stop();
  if (config.width < 16 || config.height < 16 || config.fps <= 0 ||
      config.bitrate_kbps <= 0 || config.keyframe_interval_frames <= 0) {
    *error = "Invalid H.264 encoder video profile";
    return false;
  }
  config_ = config;
  const auto mode = RequestedEncoderMode();
  const auto input_mode = RequestedEncoderInputMode();
  {
    std::scoped_lock lock(diagnostics_mutex_);
    diagnostics_ = H264EncoderDiagnostics{};
    diagnostics_.requested_encoder_mode = EncoderModeName(mode);
    diagnostics_.requested_input_mode = EncoderInputModeName(input_mode);
    diagnostics_.input_fallback_reason = input_fallback_reason;
    if (capture_adapter) {
      diagnostics_.capture_adapter = AdapterLuidText(*capture_adapter);
    }
    diagnostics_.encoder_input_format = VideoFormatText("NV12", config_);
    diagnostics_.encoder_output_format = VideoFormatText("H.264", config_);
    diagnostics_.keyframe_interval_frames = config_.keyframe_interval_frames;
  }
  if (input_mode == EncoderInputMode::kInvalid ||
      (mode == EncoderMode::kSoftware && input_mode != EncoderInputMode::kCpu) ||
      (input_mode == EncoderInputMode::kCpu && gpu_device)) {
    *error = "Incompatible H.264 encoder and input modes";
    return false;
  }
  if (!gpu_device &&
      (input_mode == EncoderInputMode::kGpuRequired ||
       (input_mode == EncoderInputMode::kGpuAuto && input_fallback_reason.empty()))) {
    *error = HResultText("GPU encoder input requires the WGC D3D11 device",
                         E_NOINTERFACE);
    return false;
  }

  if (Failed(MFStartup(MF_VERSION, MFSTARTUP_LITE), "MFStartup", error)) {
    return false;
  }
  mf_started_ = true;

  std::string hardware_error;
  if (mode != EncoderMode::kSoftware &&
      !CreateHardwareEncoder(capture_adapter, gpu_device, &hardware_error)) {
    std::scoped_lock lock(diagnostics_mutex_);
    diagnostics_.encoder_fallback_reason = hardware_error;
  }
  if (!transform_) {
    if (gpu_device || mode == EncoderMode::kHardwareRequired ||
        config_.require_hardware_encoder) {
      *error = hardware_error.empty()
                   ? "This profile requires the opt-in hardware H.264 encoder"
                   : hardware_error;
      Stop();
      return false;
    }

    if (!CreateSoftwareEncoder(error)) {
      Stop();
      return false;
    }
    ApplyLowLatencyOptions(transform_.get(), config_.keyframe_interval_frames,
                           &diagnostics_);
    if (!ConfigureTypes(error) || !BeginStream(error)) {
      Stop();
      return false;
    }
    diagnostics_.effective_encoder_mode = "software";
  }
  diagnostics_.effective_input_mode = gpu_device ? "gpu" : "cpu";

  sequence_header_.clear();
  parameter_sets_ = {};
  first_pts_us_ = 0;
  first_pts_set_ = false;
  next_input_sample_id_ = 1;
  next_input_buffer_id_ = 1;
  output_frame_index_ = 0;
  previous_key_frame_output_index_ = 0;
  previous_key_frame_pts_us_ = 0;
  previous_key_frame_seen_ = false;
  force_next_key_frame_.store(true);
  return true;
}

bool H264Encoder::Encode(const Nv12Frame& frame,
                         std::vector<EncodedAccessUnit>* output,
                         bool* input_accepted,
                         bool* backpressure_dropped,
                         std::string* error) {
  if (input_accepted != nullptr) {
    *input_accepted = false;
  }
  if (backpressure_dropped != nullptr) {
    *backpressure_dropped = false;
  }
  if (!transform_) {
    *error = "H.264 encoder is not running";
    return false;
  }

  const std::size_t expected_input_bytes =
      static_cast<std::size_t>(config_.width) * config_.height * 3 / 2;
  const std::size_t input_bytes = frame.payload_size();
  const bool gpu_input = frame.gpu_surface != nullptr;
  if (frame.width != config_.width || frame.height != config_.height ||
      gpu_input != static_cast<bool>(gpu_device_) ||
      (gpu_input ? !frame.data.empty()
                 : input_bytes != expected_input_bytes ||
                       frame.data.size() < input_bytes)) {
    *error = "NV12 frame dimensions or payload size do not match encoder input";
    return false;
  }
  if (frame.nv12_guard_corrupted) {
    std::scoped_lock lock(diagnostics_mutex_);
    ++diagnostics_.nv12_guard_corruption_count;
    *error = "NV12 debug guard was corrupted before H.264 input";
    return false;
  }

  if (hardware_events_) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(4);
    if (!PumpHardwareEvents(output, deadline, true, error)) {
      return false;
    }
    if (need_input_ == 0 || submitted_.size() >= kMaxHardwarePending) {
      ++encoder_backpressure_count_;
      ++encoder_backpressure_dropped_frames_;
      {
        std::scoped_lock lock(diagnostics_mutex_);
        diagnostics_.encoder_backpressure_count = encoder_backpressure_count_;
        diagnostics_.encoder_backpressure_dropped_frames =
            encoder_backpressure_dropped_frames_;
      }
      if (backpressure_dropped != nullptr) {
        *backpressure_dropped = true;
      }
      return true;
    }
  }

  const auto sample_prepare_started_us = NowUs();
  winrt::com_ptr<IMFSample> sample;
  winrt::com_ptr<IMFMediaBuffer> buffer;
  HRESULT hr = MFCreateSample(sample.put());
  if (Failed(hr, "MFCreateSample", error)) {
    return false;
  }
  double nv12_copy_ms = 0;
  if (gpu_input) {
    auto* texture = frame.gpu_surface->texture.get();
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    winrt::com_ptr<ID3D11Device> texture_device;
    texture->GetDevice(texture_device.put());
    if (texture_device.get() != gpu_device_.get() ||
        desc.Format != DXGI_FORMAT_NV12 || desc.Usage != D3D11_USAGE_DEFAULT ||
        desc.CPUAccessFlags != 0 || desc.Width != static_cast<UINT>(frame.width) ||
        desc.Height != static_cast<UINT>(frame.height)) {
      *error = HResultText("GPU NV12 texture does not match the encoder device/type",
                           E_INVALIDARG);
      return false;
    }
    hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), texture, 0, FALSE,
                                    buffer.put());
    if (Failed(hr, "MFCreateDXGISurfaceBuffer(NV12)", error)) {
      return false;
    }
    const auto dxgi = buffer.try_as<IMFDXGIBuffer>();
    const auto lease = winrt::make_self<DxgiBufferLease>(frame.gpu_surface);
    if (!dxgi || Failed(dxgi->SetUnknown(kDxgiBufferLeaseKey, lease.get()),
                        "IMFDXGIBuffer::SetUnknown(surface lease)", error)) {
      if (!dxgi) {
        *error = HResultText("QueryInterface(IMFDXGIBuffer)", E_NOINTERFACE);
      }
      return false;
    }
    if (Failed(buffer->SetCurrentLength(static_cast<DWORD>(expected_input_bytes)),
               "SetCurrentLength(DXGI NV12)", error)) {
      return false;
    }
  } else {
    hr = MFCreateMemoryBuffer(static_cast<DWORD>(input_bytes), buffer.put());
    if (Failed(hr, "MFCreateMemoryBuffer", error)) {
      return false;
    }
    BYTE* destination = nullptr;
    DWORD max_length = 0;
    DWORD current_length = 0;
    hr = buffer->Lock(&destination, &max_length, &current_length);
    if (Failed(hr, "IMFMediaBuffer::Lock", error)) {
      return false;
    }
    const auto copy_started_us = NowUs();
    std::copy(frame.data.begin(), frame.data.begin() + input_bytes, destination);
    nv12_copy_ms = UsToMs(NowUs() - copy_started_us);
    buffer->Unlock();
    buffer->SetCurrentLength(static_cast<DWORD>(input_bytes));
  }
  if (Failed(sample->AddBuffer(buffer.get()), "IMFSample::AddBuffer(NV12)", error)) {
    return false;
  }
  const auto sample_id = next_input_sample_id_++;
  const auto buffer_id = next_input_buffer_id_++;
  {
    std::scoped_lock lock(diagnostics_mutex_);
    diagnostics_.encoder_input_sample_id = sample_id;
    diagnostics_.encoder_input_buffer_id = buffer_id;
    ++diagnostics_.input_sample_create_count;
    ++diagnostics_.input_buffer_create_count;
    diagnostics_.cpu_nv12_sample_copies += !gpu_input;
    diagnostics_.input_buffer_pool_size = 0;
    diagnostics_.input_buffers_in_flight = 0;
    diagnostics_.input_buffer_reuse_count = 0;
    diagnostics_.unsafe_input_buffer_reuse_detected = 0;
  }

  if (!first_pts_set_) {
    first_pts_us_ = frame.pts_us;
    first_pts_set_ = true;
  }
  if (hardware_events_ &&
      (frame.pts_us < first_pts_us_ ||
       frame.pts_us - first_pts_us_ > static_cast<std::uint64_t>(std::numeric_limits<LONGLONG>::max()) / 10)) {
    *error = "Hardware H.264 input PTS is out of range";
    return false;
  }
  const LONGLONG sample_time =
      static_cast<LONGLONG>((frame.pts_us - first_pts_us_) * 10);
  if (Failed(sample->SetSampleTime(sample_time), "SetSampleTime", error) ||
      Failed(sample->SetSampleDuration(10'000'000 / config_.fps),
             "SetSampleDuration", error)) {
    return false;
  }
  if (hardware_events_ &&
      (sample_time < 0 || (last_hardware_input_time_ &&
                           sample_time <= *last_hardware_input_time_))) {
    *error = "Hardware H.264 input PTS is not strictly increasing";
    return false;
  }

  if (force_next_key_frame_.load() && !ForceNextKeyFrame(error)) {
    return false;
  }

  const auto sample_prepared_us = NowUs();
  {
    std::scoped_lock lock(diagnostics_mutex_);
    if (!gpu_input) {
      RecordSample(&nv12_copy_samples_, sample_prepared_us, nv12_copy_ms);
    }
    RecordSample(&sample_prepare_samples_, sample_prepared_us,
                 UsToMs(sample_prepared_us - sample_prepare_started_us));
    if (frame.capture_callback_us > 0 &&
        sample_prepared_us >= frame.capture_callback_us) {
      RecordSample(&capture_to_encoder_ready_samples_, sample_prepared_us,
                   UsToMs(sample_prepared_us - frame.capture_callback_us));
    }
    diagnostics_.nv12_copy_duration_average_ms =
        Average(nv12_copy_samples_);
    diagnostics_.nv12_copy_duration_p95_ms = P95(nv12_copy_samples_);
    diagnostics_.sample_prepare_duration_average_ms =
        Average(sample_prepare_samples_);
    diagnostics_.sample_prepare_duration_p95_ms =
        P95(sample_prepare_samples_);
    diagnostics_.capture_to_encoder_ready_average_ms =
        Average(capture_to_encoder_ready_samples_);
    diagnostics_.capture_to_encoder_ready_p95_ms =
        P95(capture_to_encoder_ready_samples_);
  }

  auto input_start_us = NowUs();
  hr = transform_->ProcessInput(input_stream_id_, sample.get(), 0);
  auto input_done_us = NowUs();
  RecordProcessInputDuration(input_done_us, UsToMs(input_done_us - input_start_us));
  {
    std::scoped_lock lock(diagnostics_mutex_);
    ++diagnostics_.process_input_calls;
  }
  if (hardware_events_) {
    if (Failed(hr, gpu_input ? "Hardware H.264 ProcessInput(DXGI NV12)"
                             : "Hardware H.264 ProcessInput after NeedInput",
               error)) {
      return false;
    }
    --need_input_;
    last_hardware_input_time_ = sample_time;
    submitted_.push_back({sample_time, input_done_us, frame.gpu_surface});
    {
      std::scoped_lock lock(diagnostics_mutex_);
      ++diagnostics_.process_input_accepted;
      diagnostics_.dxgi_inputs_accepted += gpu_input;
      diagnostics_.hardware_pending_frames = static_cast<int>(submitted_.size());
    }
    if (input_accepted != nullptr) {
      *input_accepted = true;
    }
#if defined(PCTV_MIRROR_ENCODER_TEST)
    // Exercise shutdown after real GPU ProcessInput with output still queued.
    wchar_t defer_output[2]{};
    if (gpu_input &&
        GetEnvironmentVariableW(L"PCTV_MIRROR_TEST_DEFER_GPU_OUTPUT",
                                defer_output, ARRAYSIZE(defer_output)) == 1 &&
        defer_output[0] == L'1') {
      return true;
    }
#endif
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(8);
    return PumpHardwareEvents(output, deadline, false, error);
  }
  if (hr == MF_E_NOTACCEPTING) {
    ++encoder_backpressure_count_;
    {
      std::scoped_lock lock(diagnostics_mutex_);
      diagnostics_.encoder_backpressure_count = encoder_backpressure_count_;
      ++diagnostics_.process_input_not_accepting;
    }
    if (!ReadAvailableOutput(output, error)) {
      return false;
    }
    {
      std::scoped_lock lock(diagnostics_mutex_);
      ++diagnostics_.process_input_retries;
    }
    input_start_us = NowUs();
    hr = transform_->ProcessInput(input_stream_id_, sample.get(), 0);
    input_done_us = NowUs();
    RecordProcessInputDuration(input_done_us,
                               UsToMs(input_done_us - input_start_us));
    {
      std::scoped_lock lock(diagnostics_mutex_);
      ++diagnostics_.process_input_calls;
    }
    if (hr == MF_E_NOTACCEPTING) {
      ++encoder_backpressure_dropped_frames_;
      {
        std::scoped_lock lock(diagnostics_mutex_);
        diagnostics_.encoder_backpressure_dropped_frames =
            encoder_backpressure_dropped_frames_;
        ++diagnostics_.process_input_not_accepting;
      }
      if (backpressure_dropped != nullptr) {
        *backpressure_dropped = true;
      }
      return true;
    }
  }
  if (Failed(hr, "IMFTransform::ProcessInput", error)) {
    return false;
  }
  {
    std::scoped_lock lock(diagnostics_mutex_);
    ++diagnostics_.process_input_accepted;
  }
  if (input_accepted != nullptr) {
    *input_accepted = true;
  }

  return ReadAvailableOutput(output, error);
}

void H264Encoder::RequestKeyFrame() {
  force_next_key_frame_.store(true);
}

void H264Encoder::Stop() {
  ReleaseTransform();
  sequence_header_.clear();
  parameter_sets_ = {};
  first_pts_us_ = 0;
  first_pts_set_ = false;
  next_input_sample_id_ = 1;
  next_input_buffer_id_ = 1;
  output_frame_index_ = 0;
  previous_key_frame_output_index_ = 0;
  previous_key_frame_pts_us_ = 0;
  previous_key_frame_seen_ = false;
  force_next_key_frame_.store(false);
  encoder_backpressure_count_ = 0;
  encoder_backpressure_dropped_frames_ = 0;
  {
    std::scoped_lock lock(diagnostics_mutex_);
    process_input_samples_.clear();
    process_output_samples_.clear();
    nv12_copy_samples_.clear();
    sample_prepare_samples_.clear();
    capture_to_encoder_ready_samples_.clear();
    hardware_encode_samples_.clear();
    diagnostics_.hardware_pending_frames = 0;
  }
  if (mf_started_) {
    MFShutdown();
    mf_started_ = false;
  }
}

bool H264Encoder::BeginStream(std::string* error) {
  const auto flush = transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
  const auto begin = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  const auto start = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  if (!hardware_events_) {
    return true;
  }
  hardware_stream_started_ = SUCCEEDED(start);
  if (Failed(flush, "Hardware H.264 flush", error) ||
      Failed(begin, "Hardware H.264 begin streaming", error) ||
      Failed(start, "Hardware H.264 start of stream", error) ||
      Failed(hardware_events_->Start(), "Hardware H.264 BeginGetEvent", error)) {
    return false;
  }
  std::vector<EncodedAccessUnit> unused;
  if (!PumpHardwareEvents(&unused, std::chrono::steady_clock::now() +
                                    std::chrono::milliseconds(750),
                          true, error)) {
    return false;
  }
  if (need_input_ == 0) {
    *error = "Hardware H.264 MFT did not request input after startup";
    return false;
  }
  return true;
}

void H264Encoder::ReleaseTransform() {
  if (hardware_events_) {
    hardware_events_->Stop();
  }
  if (transform_) {
    if (!hardware_events_ || hardware_stream_started_) {
      transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, input_stream_id_);
      if (hardware_events_) {
        // A live TCP session discards delayed frames on stop; a drain would
        // require keeping the old stream and decoder configuration alive.
        transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
      }
      transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    if (dxgi_manager_) {
      transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
    }
    if (const auto shutdown = transform_.try_as<IMFShutdown>(); hardware_activation_ && shutdown) {
      shutdown->Shutdown();
    }
  }
  hardware_events_ = nullptr;
  transform_ = nullptr;
  if (hardware_activation_) {
    hardware_activation_->ShutdownObject();
    hardware_activation_ = nullptr;
  }
  input_stream_id_ = 0;
  output_stream_id_ = 0;
  need_input_ = 0;
  hardware_stream_started_ = false;
  submitted_.clear();
  dxgi_manager_ = nullptr;
  gpu_device_ = nullptr;
  last_hardware_input_time_.reset();
  nal_length_size_ = 0;
}

bool H264Encoder::CreateHardwareEncoder(std::optional<LUID> capture_adapter,
                                        ID3D11Device* gpu_device,
                                        std::string* error) {
  wchar_t force_failure[2]{};
  if (GetEnvironmentVariableW(L"PCTV_MIRROR_TEST_FAIL_HARDWARE_ENCODER",
                              force_failure, ARRAYSIZE(force_failure)) == 1 &&
      force_failure[0] == L'1') {
    *error = "Injected hardware H.264 initialization failure";
    return false;
  }

  const auto initial_diagnostics = diagnostics();
  MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, MFVideoFormat_NV12};
  MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, MFVideoFormat_H264};
  constexpr UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
  const auto enumerate_adapter = reinterpret_cast<decltype(&MFTEnum2)>(
      GetProcAddress(GetModuleHandleW(L"mfplat.dll"), "MFTEnum2"));
  if (gpu_device && (!capture_adapter || !enumerate_adapter)) {
    *error = HResultText("Adapter-bound GPU H.264 enumeration", E_NOINTERFACE);
    return false;
  }

  auto try_candidates = [&](const DXGI_ADAPTER_DESC1* adapter) {
    IMFActivate** raw = nullptr;
    UINT32 count = 0;
    HRESULT hr;
    if (adapter != nullptr) {
      winrt::com_ptr<IMFAttributes> filter;
      hr = MFCreateAttributes(filter.put(), 1);
      if (SUCCEEDED(hr)) {
        hr = filter->SetBlob(MFT_ENUM_ADAPTER_LUID,
                             reinterpret_cast<const UINT8*>(&adapter->AdapterLuid),
                             sizeof(LUID));
      }
      if (SUCCEEDED(hr)) {
        hr = enumerate_adapter(MFT_CATEGORY_VIDEO_ENCODER, flags, &input,
                               &output, filter.get(), &raw, &count);
      }
    } else {
      hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &input, &output,
                     &raw, &count);
    }
    bool selected = false;
    if (FAILED(hr)) {
      AppendOption(error, HResultText(adapter ? "MFTEnum2" : "MFTEnumEx", hr));
    }
    for (UINT32 i = 0; i < count; ++i) {
      winrt::com_ptr<IMFActivate> candidate;
      candidate.attach(raw[i]);
      if (selected || !candidate) {
        continue;
      }
      LPWSTR friendly = nullptr;
      candidate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly, nullptr);
      const auto name = WideToUtf8(friendly);
      CoTaskMemFree(friendly);
      GUID clsid{};
      wchar_t clsid_text[39]{};
      if (SUCCEEDED(candidate->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid))) {
        StringFromGUID2(clsid, clsid_text, ARRAYSIZE(clsid_text));
      }
      std::string candidate_error;
      hr = candidate->ActivateObject(IID_PPV_ARGS(transform_.put()));
      hardware_activation_ = candidate;
      if (!Failed(hr, "ActivateObject(H.264 hardware)", &candidate_error)) {
        winrt::com_ptr<IMFAttributes> attributes;
        UINT32 asynchronous = FALSE;
        UINT32 aware = FALSE;
        auto events = transform_.try_as<IMFMediaEventGenerator>();
        DWORD inputs = 0;
        DWORD outputs = 0;
        if (SUCCEEDED(transform_->GetAttributes(attributes.put())) &&
            SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &asynchronous)) &&
            asynchronous && events && transform_.try_as<IMFShutdown>() &&
            !Failed(attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE),
                    "MF_TRANSFORM_ASYNC_UNLOCK", &candidate_error) &&
            SUCCEEDED(transform_->GetStreamCount(&inputs, &outputs)) &&
            inputs == 1 && outputs == 1) {
          hr = transform_->GetStreamIDs(1, &input_stream_id_, 1, &output_stream_id_);
          if (hr == E_NOTIMPL) {
            input_stream_id_ = output_stream_id_ = 0;
            hr = S_OK;
          }
          if (!Failed(hr, "Hardware H.264 GetStreamIDs", &candidate_error)) {
            attributes->GetUINT32(MF_SA_D3D11_AWARE, &aware);
            diagnostics_.selected_encoder_name = name;
            diagnostics_.encoder_clsid = WideToUtf8(clsid_text);
            if (adapter) {
              std::ostringstream text;
              text << WideToUtf8(adapter->Description) << " vendor=0x" << std::hex
                   << adapter->VendorId << " luid=" << adapter->AdapterLuid.HighPart
                   << ':' << adapter->AdapterLuid.LowPart;
              diagnostics_.encoder_adapter = text.str();
            }
            hardware_events_ = winrt::make_self<HardwareEncoderEvents>(std::move(events));
            ApplyLowLatencyOptions(transform_.get(), config_.keyframe_interval_frames,
                                   &diagnostics_);
            diagnostics_.selected_encoder_async = true;
            diagnostics_.encoder_d3d11_aware = aware != FALSE;
            if ((!gpu_device || SetHardwareDevice(gpu_device, aware, &candidate_error)) &&
                ConfigureTypes(&candidate_error) && BeginStream(&candidate_error)) {
              diagnostics_.selected_encoder_hardware = true;
              diagnostics_.effective_encoder_mode = "hardware";
              selected = true;
            }
          }
        } else if (candidate_error.empty()) {
          candidate_error = "MFT lacks the required asynchronous single-stream interfaces";
        }
      }
      if (!selected) {
        AppendOption(error, name + ": " + candidate_error);
        ReleaseTransform();
        diagnostics_ = initial_diagnostics;
      }
    }
    CoTaskMemFree(raw);
    return selected;
  };

  winrt::com_ptr<IDXGIFactory1> factory;
  bool adapter_query_available = false;
  if (enumerate_adapter &&
      SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) {
    std::vector<DXGI_ADAPTER_DESC1> adapters;
    for (UINT i = 0; ; ++i) {
      winrt::com_ptr<IDXGIAdapter1> adapter;
      if (FAILED(factory->EnumAdapters1(i, adapter.put()))) {
        break;
      }
      DXGI_ADAPTER_DESC1 description{};
      if (SUCCEEDED(adapter->GetDesc1(&description)) &&
          !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
        adapters.push_back(description);
      }
    }
    if (capture_adapter) {
      std::stable_partition(adapters.begin(), adapters.end(), [&](const auto& desc) {
        return desc.AdapterLuid.LowPart == capture_adapter->LowPart &&
               desc.AdapterLuid.HighPart == capture_adapter->HighPart;
      });
    }
    adapter_query_available = !adapters.empty();
    for (const auto& adapter : adapters) {
      if (gpu_device &&
          (adapter.AdapterLuid.LowPart != capture_adapter->LowPart ||
           adapter.AdapterLuid.HighPart != capture_adapter->HighPart)) {
        continue;
      }
      if (try_candidates(&adapter)) {
        return true;
      }
    }
  }
  if (gpu_device) {
    if (error->empty()) {
      *error = HResultText("No hardware H.264 MFT registered on WGC adapter",
                           DXGI_ERROR_NOT_FOUND);
    }
    return false;
  }
  // Unbound enumeration supports older Windows 10 runtimes and MFTs which
  // register no adapter. No adapter identity is claimed for that path.
  if ((!adapter_query_available || error->empty()) && try_candidates(nullptr)) {
    return true;
  }
  if (error->empty()) {
    *error = "No registered hardware H.264 MFT accepts NV12";
  }
  return false;
}

bool H264Encoder::SetHardwareDevice(ID3D11Device* device, UINT32 aware,
                                     std::string* error) {
  if (!aware) {
    *error = HResultText("Hardware H.264 MFT lacks MF_SA_D3D11_AWARE", E_NOINTERFACE);
    return false;
  }
  UINT reset_token = 0;
  winrt::com_ptr<IMFDXGIDeviceManager> manager;
  if (Failed(MFCreateDXGIDeviceManager(&reset_token, manager.put()),
             "MFCreateDXGIDeviceManager", error) ||
      Failed(manager->ResetDevice(device, reset_token),
             "IMFDXGIDeviceManager::ResetDevice(WGC device)", error) ||
      Failed(transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                        reinterpret_cast<ULONG_PTR>(manager.get())),
             "MFT_MESSAGE_SET_D3D_MANAGER", error)) {
    return false;
  }
  dxgi_manager_ = std::move(manager);
  gpu_device_.copy_from(device);
  return true;
}

bool H264Encoder::Poll(std::vector<EncodedAccessUnit>* output, std::string* error) {
  return !hardware_events_ ||
         PumpHardwareEvents(output, std::chrono::steady_clock::now(), false, error);
}

bool H264Encoder::PumpHardwareEvents(
    std::vector<EncodedAccessUnit>* output,
    std::chrono::steady_clock::time_point deadline,
    bool wait_for_input, std::string* error) {
  for (std::size_t i = 0; i < 32; ++i) {
    if (wait_for_input ? need_input_ != 0 && submitted_.size() < kMaxHardwarePending
                       : submitted_.empty()) {
      deadline = std::chrono::steady_clock::now();
    }
    MediaEventType type = MEUnknown;
    const auto hr = hardware_events_->Next(deadline, &type);
    if (Failed(hr, "Hardware H.264 asynchronous event", error)) {
      return false;
    }
    if (hr == S_FALSE) {
      break;
    }
    if (type == METransformNeedInput) {
      if (++need_input_ > 32) {
        *error = "Hardware H.264 MFT sent too many pending input requests";
        return false;
      }
    } else if (type == METransformHaveOutput) {
      if (!ReadAvailableOutput(output, error, true)) {
        return false;
      }
    } else if (type == MEError || type == METransformDrainComplete) {
      *error = "Unexpected hardware H.264 stream termination";
      return false;
    }
  }
  if (!submitted_.empty() &&
      NowUs() - submitted_.front().submitted_us > kHardwareStallUs) {
    *error = "Hardware H.264 encoder stalled with an outstanding input";
    return false;
  }
  return true;
}

bool H264Encoder::ReadHardwareSampleTime(IMFSample* sample, LONGLONG* time,
                                         std::string* error) {
  if (FAILED(sample->GetSampleTime(time)) || submitted_.empty() ||
      *time < 0 || *time != submitted_.front().sample_time) {
    *error = "Hardware H.264 output PTS does not match the oldest submitted frame";
    return false;
  }
  const auto now = NowUs();
  const auto submitted_us = submitted_.front().submitted_us;
  submitted_.pop_front();
  std::scoped_lock lock(diagnostics_mutex_);
  RecordSample(&hardware_encode_samples_, now, UsToMs(now - submitted_us));
  diagnostics_.hardware_pending_frames = static_cast<int>(submitted_.size());
  diagnostics_.hardware_encode_p50_ms = Percentile(hardware_encode_samples_, 50);
  diagnostics_.hardware_encode_p95_ms = Percentile(hardware_encode_samples_, 95);
  diagnostics_.hardware_encode_p99_ms = Percentile(hardware_encode_samples_, 99);
  return true;
}

bool H264Encoder::CreateSoftwareEncoder(std::string* error) {
  const HRESULT hr =
      CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                       IID_PPV_ARGS(transform_.put()));
  if (Failed(hr, "CoCreateInstance(CMSH264EncoderMFT)", error)) {
    return false;
  }
  diagnostics_.selected_encoder_name = "Microsoft H.264 Encoder MFT";
  diagnostics_.selected_encoder_hardware = false;
  diagnostics_.encoder_clsid = "{6CA50344-051A-4DED-9779-A43305165E35}";
  Log("Selected software H.264 encoder: Microsoft H.264 Encoder MFT");
  return true;
}

bool H264Encoder::ConfigureTypes(std::string* error) {
  winrt::com_ptr<IMFMediaType> output_type;
  HRESULT hr = MFCreateMediaType(output_type.put());
  if (Failed(hr, "MFCreateMediaType(output)", error)) {
    return false;
  }
  output_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  output_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
  output_type->SetUINT32(MF_MT_AVG_BITRATE, config_.bitrate_kbps * 1000);
  output_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  output_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
  MFSetAttributeSize(output_type.get(), MF_MT_FRAME_SIZE, config_.width,
                     config_.height);
  MFSetAttributeRatio(output_type.get(), MF_MT_FRAME_RATE, config_.fps, 1);
  MFSetAttributeRatio(output_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  hr = transform_->SetOutputType(output_stream_id_, output_type.get(), 0);
  if (Failed(hr, "SetOutputType(H264)", error)) {
    return false;
  }

  winrt::com_ptr<IMFMediaType> input_type;
  hr = MFCreateMediaType(input_type.put());
  if (Failed(hr, "MFCreateMediaType(input)", error)) {
    return false;
  }
  input_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  input_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
  input_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  MFSetAttributeSize(input_type.get(), MF_MT_FRAME_SIZE, config_.width,
                     config_.height);
  MFSetAttributeRatio(input_type.get(), MF_MT_FRAME_RATE, config_.fps, 1);
  MFSetAttributeRatio(input_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  hr = transform_->SetInputType(input_stream_id_, input_type.get(), 0);
  if (Failed(hr, "SetInputType(NV12)", error)) {
    return false;
  }

  if (hardware_events_) {
    winrt::com_ptr<IMFMediaType> actual;
    UINT32 width = 0, height = 0, fps = 0, denominator = 0, bitrate = 0, profile = 0;
    GUID subtype{};
    if (FAILED(transform_->GetOutputCurrentType(output_stream_id_, actual.put())) ||
        FAILED(actual->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != MFVideoFormat_H264 ||
        FAILED(MFGetAttributeSize(actual.get(), MF_MT_FRAME_SIZE, &width, &height)) ||
        FAILED(MFGetAttributeRatio(actual.get(), MF_MT_FRAME_RATE, &fps, &denominator)) ||
        FAILED(actual->GetUINT32(MF_MT_AVG_BITRATE, &bitrate)) ||
        FAILED(actual->GetUINT32(MF_MT_MPEG2_PROFILE, &profile)) ||
        width != static_cast<UINT32>(config_.width) ||
        height != static_cast<UINT32>(config_.height) || denominator == 0 ||
        fps != static_cast<UINT64>(config_.fps) * denominator ||
        bitrate != static_cast<UINT32>(config_.bitrate_kbps * 1000) ||
        profile != eAVEncH264VProfile_Main) {
      *error = "Hardware H.264 negotiated output differs from the requested video profile";
      return false;
    }
    diagnostics_.verified_encoder_options = "H.264 Main, requested dimensions/FPS/bitrate";
    const auto codec = transform_.try_as<ICodecAPI>();
    if (codec) {
      const auto verify_u4 = [&](const GUID& key, ULONG expected, const char* name) {
        VARIANT value{};
        if (SUCCEEDED(codec->GetValue(&key, &value)) &&
            value.vt == VT_UI4 && value.ulVal == expected) {
          AppendOption(&diagnostics_.verified_encoder_options, name);
        }
        VariantClear(&value);
      };
      verify_u4(CODECAPI_AVEncMPVDefaultBPictureCount, 0, "B-frames=0");
      verify_u4(CODECAPI_AVEncMPVGOPSize, config_.keyframe_interval_frames, "requested GOP");
      verify_u4(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR, "CBR");
      VARIANT latency{};
      if (SUCCEEDED(codec->GetValue(&CODECAPI_AVLowLatencyMode, &latency)) &&
          latency.vt == VT_BOOL && latency.boolVal == VARIANT_TRUE) {
        AppendOption(&diagnostics_.verified_encoder_options, "low latency");
      }
      VariantClear(&latency);
    }
  }

  MFT_INPUT_STREAM_INFO input_info{};
  hr = transform_->GetInputStreamInfo(input_stream_id_, &input_info);
  if (SUCCEEDED(hr)) {
    std::scoped_lock lock(diagnostics_mutex_);
    diagnostics_.mft_input_stream_flags = input_info.dwFlags;
    diagnostics_.mft_does_not_addref =
        (input_info.dwFlags & MFT_INPUT_STREAM_DOES_NOT_ADDREF) != 0;
    diagnostics_.mft_holds_buffers =
        (input_info.dwFlags & MFT_INPUT_STREAM_HOLDS_BUFFERS) != 0;
    diagnostics_.mft_input_buffer_size = input_info.cbSize;
    diagnostics_.mft_input_buffer_alignment = input_info.cbAlignment;
  } else {
    Log("GetInputStreamInfo(NV12) failed; ownership diagnostics unavailable: " +
        HResultText("GetInputStreamInfo", hr));
  }

  return true;
}

bool H264Encoder::ForceNextKeyFrame(std::string* error) {
  winrt::com_ptr<ICodecAPI> codec_api;
  HRESULT hr = transform_->QueryInterface(IID_PPV_ARGS(codec_api.put()));
  if (FAILED(hr)) {
    WarnUnsupported(hr, "ICodecAPI force key frame");
    {
      std::scoped_lock lock(diagnostics_mutex_);
      AppendOption(&diagnostics_.unsupported_encoder_options,
                   "ICodecAPI force key frame");
    }
    force_next_key_frame_.store(false);
    return true;
  }

  VARIANT value;
  VariantInit(&value);
  value.vt = VT_UI4;
  value.ulVal = 1;
  hr = codec_api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &value);
  VariantClear(&value);
  if (FAILED(hr)) {
    VariantInit(&value);
    value.vt = VT_BOOL;
    value.boolVal = VARIANT_TRUE;
    hr = codec_api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &value);
    VariantClear(&value);
  }
  if (FAILED(hr)) {
    WarnUnsupported(hr, "CODECAPI_AVEncVideoForceKeyFrame");
    {
      std::scoped_lock lock(diagnostics_mutex_);
      AppendOption(&diagnostics_.unsupported_encoder_options,
                   "CODECAPI_AVEncVideoForceKeyFrame");
    }
    force_next_key_frame_.store(false);
    return true;
  }

  force_next_key_frame_.store(false);
  Log("H.264 encoder requested IDR for the next output frame");
  return true;
}

bool H264Encoder::RefreshSequenceHeaderFromCurrentType(bool require_header,
                                                       std::string* error) {
  if (parameter_sets_.complete()) {
    return true;
  }

  winrt::com_ptr<IMFMediaType> current_type;
  HRESULT hr = transform_->GetOutputCurrentType(output_stream_id_, current_type.put());
  if (FAILED(hr)) {
    if (require_header) {
      *error = HResultText("IMFTransform::GetOutputCurrentType", hr);
      return false;
    }
    return true;
  }

  auto blob = BlobAttribute(current_type.get(), MF_MT_MPEG_SEQUENCE_HEADER);
  auto sequence_header = ConvertAvccToAnnexB(blob);
  if (sequence_header.empty()) {
    if (require_header) {
      *error = "H.264 sequence header is unavailable before an IDR frame";
      return false;
    }
    return true;
  }

  auto sets = ExtractParameterSets(sequence_header);
  if (!sets.complete()) {
    if (require_header) {
      *error = "H.264 sequence header did not contain both SPS and PPS";
      return false;
    }
    return true;
  }

  if (hardware_events_) {
    if (sets.sps.size() > kMaxParameterSetBytes ||
        sets.pps.size() > kMaxParameterSetBytes) {
      *error = "Hardware H.264 sequence header exceeds the receiver limit";
      return false;
    }
    if (blob.size() >= 7 && blob[0] == 1) {
      nal_length_size_ = (blob[4] & 3) + 1;
    }
  }
  sequence_header_ = std::move(sequence_header);
  parameter_sets_ = std::move(sets);

  std::ostringstream stream;
  stream << "H.264 SPS/PPS ready: spsBytes=" << parameter_sets_.sps.size()
         << " ppsBytes=" << parameter_sets_.pps.size()
         << " sequenceNalTypes=" << NalTypesText(sequence_header_);
  Log(stream.str());
  return true;
}

bool H264Encoder::ReadAvailableOutput(
    std::vector<EncodedAccessUnit>* output,
    std::string* error, bool single_output) {
  MFT_OUTPUT_STREAM_INFO stream_info{};
  HRESULT hr = transform_->GetOutputStreamInfo(output_stream_id_, &stream_info);
  if (Failed(hr, "GetOutputStreamInfo", error)) {
    return false;
  }

  do {
    winrt::com_ptr<IMFSample> sample;
    winrt::com_ptr<IMFMediaBuffer> buffer;
    const DWORD provides = MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
        (single_output ? MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES : 0);
    if ((stream_info.dwFlags & provides) == 0) {
      hr = MFCreateSample(sample.put());
      if (Failed(hr, "MFCreateSample(output)", error)) {
        return false;
      }
      const DWORD buffer_size =
          stream_info.cbSize == 0
              ? static_cast<DWORD>(config_.width * config_.height)
              : stream_info.cbSize;
      hr = stream_info.cbAlignment == 0 || !single_output
               ? MFCreateMemoryBuffer(buffer_size, buffer.put())
               : MFCreateAlignedMemoryBuffer(buffer_size, stream_info.cbAlignment - 1,
                                             buffer.put());
      if (Failed(hr, "MFCreateMemoryBuffer(output)", error)) {
        return false;
      }
      sample->AddBuffer(buffer.get());
    }

    MFT_OUTPUT_DATA_BUFFER output_buffer{};
    output_buffer.dwStreamID = output_stream_id_;
    output_buffer.pSample = sample.get();
    DWORD status = 0;
    const auto output_start_us = NowUs();
    hr = transform_->ProcessOutput(0, 1, &output_buffer, &status);
    const auto output_done_us = NowUs();
    RecordProcessOutputDuration(output_done_us,
                                UsToMs(output_done_us - output_start_us));
    {
      std::scoped_lock lock(diagnostics_mutex_);
      ++diagnostics_.process_output_calls;
    }

    if (output_buffer.pEvents != nullptr) {
      output_buffer.pEvents->Release();
      output_buffer.pEvents = nullptr;
    }

    winrt::com_ptr<IMFSample> transform_sample;
    if (output_buffer.pSample != sample.get()) {
      transform_sample.attach(output_buffer.pSample);
    }
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
      break;
    }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      if (single_output) {
        *error = "Hardware H.264 MFT changed output type; a new session is required";
        return false;
      }
      continue;
    }
    if (FAILED(hr)) {
      *error = HResultText("IMFTransform::ProcessOutput", hr);
      return false;
    }
    if (!RefreshSequenceHeaderFromCurrentType(false, error)) {
      return false;
    }

    IMFSample* raw_sample = output_buffer.pSample;
    if (raw_sample == nullptr) {
      continue;
    }

    LONGLONG sample_time = 0;
    raw_sample->GetSampleTime(&sample_time);
    UINT32 clean_point = 0;
    raw_sample->GetUINT32(MFSampleExtension_CleanPoint, &clean_point);

    winrt::com_ptr<IMFMediaBuffer> contiguous;
    hr = raw_sample->ConvertToContiguousBuffer(contiguous.put());
    if (Failed(hr, "ConvertToContiguousBuffer", error)) {
      return false;
    }

    BYTE* data = nullptr;
    DWORD max_length = 0;
    DWORD current_length = 0;
    hr = contiguous->Lock(&data, &max_length, &current_length);
    if (Failed(hr, "EncodedBuffer::Lock", error)) {
      return false;
    }
    if (single_output && (current_length == 0 || current_length > max_length ||
                          current_length > kMaxAccessUnitBytes)) {
      contiguous->Unlock();
      *error = "Hardware H.264 encoder returned an invalid access unit size";
      return false;
    }
    std::vector<std::uint8_t> encoded(data, data + current_length);
    contiguous->Unlock();

    auto annex_b = NormalizeAnnexB(encoded);
    bool key_frame = clean_point != 0;
    if (single_output) {
      const auto units = FindNalUnits(annex_b, true);
      if (units.empty()) {
        *error = "Hardware H.264 encoder returned invalid NAL framing";
        return false;
      }
      bool has_picture = false;
      bool has_idr = false;
      for (const auto& unit : units) {
        if ((annex_b[unit.payload_offset] & 0x80) || unit.type == 0) {
          *error = "Hardware H.264 encoder returned an invalid NAL header";
          return false;
        }
        has_picture |= unit.type >= 1 && unit.type <= 5;
        has_idr |= unit.type == 5;
      }
      key_frame = has_idr;
      auto sets = ExtractParameterSets(annex_b);
      if (sets.sps.size() > kMaxParameterSetBytes ||
          sets.pps.size() > kMaxParameterSetBytes) {
        *error = "Hardware H.264 parameter set exceeds the receiver limit";
        return false;
      }
      if (parameter_sets_.complete() &&
          ((!sets.sps.empty() && sets.sps != parameter_sets_.sps) ||
           (!sets.pps.empty() && sets.pps != parameter_sets_.pps))) {
        *error = "Hardware H.264 parameter sets changed during an active stream";
        return false;
      }
      if (sets.complete()) {
        sequence_header_ = sets.sps;
        sequence_header_.insert(sequence_header_.end(), sets.pps.begin(), sets.pps.end());
        parameter_sets_ = std::move(sets);
      }
      if (!has_picture) {
        continue;
      }
      if (!ReadHardwareSampleTime(raw_sample, &sample_time, error)) {
        return false;
      }
      if (output_frame_index_ == 0 && !key_frame) {
        *error = "Hardware H.264 did not begin with an IDR frame";
        return false;
      }
    }
    if (key_frame) {
      if (!RefreshSequenceHeaderFromCurrentType(true, error)) {
        return false;
      }
      if (!parameter_sets_.complete()) {
        *error = "H.264 key frame was produced before SPS/PPS were available";
        return false;
      }
      std::vector<std::uint8_t> with_headers = sequence_header_;
      with_headers.insert(with_headers.end(), annex_b.begin(), annex_b.end());
      annex_b = std::move(with_headers);

      std::ostringstream stream;
      stream << "H.264 key frame NAL types=" << NalTypesText(annex_b);
      Log(stream.str());
    }

    const auto output_pts_us =
        first_pts_us_ + static_cast<std::uint64_t>(sample_time / 10);
    const auto output_size_bytes = annex_b.size();
    if (single_output && output_size_bytes > kMaxAccessUnitBytes) {
      *error = "Hardware H.264 access unit exceeds the receiver limit";
      return false;
    }
    output->push_back({output_pts_us, key_frame, std::move(annex_b)});
    {
      std::scoped_lock lock(diagnostics_mutex_);
      ++diagnostics_.process_output_frames;
      if (key_frame) {
        ++diagnostics_.key_frame_count;
        diagnostics_.frames_since_last_key_frame = 0;
        diagnostics_.last_key_frame_pts_us = output_pts_us;
        diagnostics_.last_key_frame_size_bytes = output_size_bytes;
        if (previous_key_frame_seen_) {
          diagnostics_.last_key_frame_interval_frames =
              output_frame_index_ - previous_key_frame_output_index_;
          diagnostics_.last_key_frame_interval_ms =
              output_pts_us >= previous_key_frame_pts_us_
                  ? (output_pts_us - previous_key_frame_pts_us_) / 1000
                  : 0;
        }
        previous_key_frame_seen_ = true;
        previous_key_frame_output_index_ = output_frame_index_;
        previous_key_frame_pts_us_ = output_pts_us;
      } else {
        ++diagnostics_.frames_since_last_key_frame;
      }
      ++output_frame_index_;
    }

  } while (!single_output);
  return true;
}

H264EncoderDiagnostics H264Encoder::diagnostics() const {
  std::scoped_lock lock(diagnostics_mutex_);
  return diagnostics_;
}

void H264Encoder::RecordProcessInputDuration(std::uint64_t now_us,
                                             double value_ms) {
  std::scoped_lock lock(diagnostics_mutex_);
  process_input_samples_.push_back({now_us, value_ms});
  TrimSamples(&process_input_samples_, now_us);
  diagnostics_.process_input_duration_average_ms =
      Average(process_input_samples_);
  diagnostics_.process_input_duration_p95_ms = P95(process_input_samples_);
}

void H264Encoder::RecordProcessOutputDuration(std::uint64_t now_us,
                                              double value_ms) {
  std::scoped_lock lock(diagnostics_mutex_);
  process_output_samples_.push_back({now_us, value_ms});
  TrimSamples(&process_output_samples_, now_us);
  diagnostics_.process_output_duration_average_ms =
      Average(process_output_samples_);
  diagnostics_.process_output_duration_p95_ms = P95(process_output_samples_);
}

std::vector<std::uint8_t> H264Encoder::NormalizeAnnexB(
    const std::vector<std::uint8_t>& encoded) const {
  if (hardware_events_) {
    return NormalizeHardwareH264Sample(encoded, nal_length_size_);
  }
  if (StartsWithStartCode(encoded)) {
    return encoded;
  }
  auto converted = ConvertLengthPrefixedToAnnexB(encoded, 4);
  if (!converted.empty()) {
    return converted;
  }
  converted.reserve(encoded.size() + 4);
  AppendStartCode(&converted);
  converted.insert(converted.end(), encoded.begin(), encoded.end());
  return converted;
}

}  // namespace pctv
