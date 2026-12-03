#ifndef RUNNER_NATIVE_VIDEO_H264_ENCODER_H_
#define RUNNER_NATIVE_VIDEO_H264_ENCODER_H_

#include "native/video/video_types.h"

#include <d3d11.h>
#include <mfidl.h>
#include <mftransform.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <optional>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include <winrt/base.h>

namespace pctv {

enum class EncoderMode { kSoftware, kAuto, kHardwareRequired };
EncoderMode ParseEncoderMode(std::wstring_view value);
EncoderMode RequestedEncoderMode();
const char* EncoderModeName(EncoderMode mode);
enum class EncoderInputMode { kCpu, kGpuAuto, kGpuRequired, kInvalid };
EncoderInputMode ParseEncoderInputMode(std::wstring_view value);
EncoderInputMode RequestedEncoderInputMode();
const char* EncoderInputModeName(EncoderInputMode mode);
std::vector<std::uint8_t> NormalizeHardwareH264Sample(
    const std::vector<std::uint8_t>& encoded,
    std::uint32_t advertised_nal_length_size);

struct H264EncoderDiagnostics {
  std::string requested_encoder_mode = "software";
  std::string effective_encoder_mode = "unavailable";
  std::string encoder_fallback_reason;
  std::string encoder_adapter;
  std::string capture_adapter;
  std::string requested_input_mode = "cpu";
  std::string effective_input_mode = "unavailable";
  std::string input_fallback_reason;
  std::uint64_t dxgi_inputs_accepted = 0;
  std::uint64_t cpu_nv12_sample_copies = 0;
  std::string encoder_clsid;
  std::string verified_encoder_options;
  double hardware_encode_p50_ms = 0;
  double hardware_encode_p95_ms = 0;
  double hardware_encode_p99_ms = 0;
  int hardware_pending_frames = 0;
  std::string selected_encoder_name = "unknown";
  bool selected_encoder_hardware = false;
  bool selected_encoder_async = false;
  bool encoder_d3d11_aware = false;
  std::string encoder_input_format = "NV12 1280x720@30";
  std::string encoder_output_format = "H.264 1280x720@30";
  std::uint64_t encoder_backpressure_count = 0;
  std::uint64_t encoder_backpressure_dropped_frames = 0;
  std::uint64_t process_input_calls = 0;
  std::uint64_t process_input_accepted = 0;
  std::uint64_t process_input_not_accepting = 0;
  std::uint64_t process_input_retries = 0;
  std::uint64_t process_output_calls = 0;
  std::uint64_t process_output_frames = 0;
  std::uint32_t mft_input_stream_flags = 0;
  bool mft_does_not_addref = false;
  bool mft_holds_buffers = false;
  std::uint32_t mft_input_buffer_size = 0;
  std::uint32_t mft_input_buffer_alignment = 0;
  std::uint64_t encoder_input_sample_id = 0;
  std::uint64_t encoder_input_buffer_id = 0;
  std::uint64_t input_sample_create_count = 0;
  std::uint64_t input_buffer_create_count = 0;
  int input_buffer_pool_size = 0;
  int input_buffers_in_flight = 0;
  std::uint64_t input_buffer_reuse_count = 0;
  std::uint64_t unsafe_input_buffer_reuse_detected = 0;
  std::uint64_t nv12_guard_corruption_count = 0;
  std::uint64_t key_frame_count = 0;
  std::uint64_t frames_since_last_key_frame = 0;
  std::uint64_t last_key_frame_pts_us = 0;
  std::uint64_t last_key_frame_size_bytes = 0;
  std::uint64_t last_key_frame_interval_frames = 0;
  std::uint64_t last_key_frame_interval_ms = 0;
  int keyframe_interval_frames = 0;
  double process_input_duration_average_ms = 0.0;
  double process_input_duration_p95_ms = 0.0;
  double process_output_duration_average_ms = 0.0;
  double process_output_duration_p95_ms = 0.0;
  double nv12_copy_duration_average_ms = 0.0;
  double nv12_copy_duration_p95_ms = 0.0;
  double sample_prepare_duration_average_ms = 0.0;
  double sample_prepare_duration_p95_ms = 0.0;
  double capture_to_encoder_ready_average_ms = 0.0;
  double capture_to_encoder_ready_p95_ms = 0.0;
  std::string low_latency_options_applied;
  std::string unsupported_encoder_options;
};

class HardwareEncoderEvents;

class H264Encoder {
 public:
  H264Encoder();
  ~H264Encoder();

  H264Encoder(const H264Encoder&) = delete;
  H264Encoder& operator=(const H264Encoder&) = delete;

  bool Start(const VideoStreamConfig& config, std::string* error,
             std::optional<LUID> capture_adapter = std::nullopt,
             ID3D11Device* gpu_device = nullptr,
             const std::string& input_fallback_reason = {});
  bool Start(std::string* error) {
    return Start(VideoStreamConfig{}, error);
  }
  bool Encode(const Nv12Frame& frame,
              std::vector<EncodedAccessUnit>* output,
              bool* input_accepted,
              bool* backpressure_dropped,
              std::string* error);
  bool Poll(std::vector<EncodedAccessUnit>* output, std::string* error);
  bool has_hardware_encoder() const { return hardware_events_ != nullptr; }
  bool has_pending_hardware_output() const { return !submitted_.empty(); }
  void RequestKeyFrame();
  void Stop();
  H264ParameterSets parameter_sets() const { return parameter_sets_; }
  H264EncoderDiagnostics diagnostics() const;

 private:
  bool CreateHardwareEncoder(std::optional<LUID> capture_adapter,
                             ID3D11Device* gpu_device,
                             std::string* error);
  bool SetHardwareDevice(ID3D11Device* device, UINT32 aware, std::string* error);
  bool BeginStream(std::string* error);
  void ReleaseTransform();
  bool PumpHardwareEvents(std::vector<EncodedAccessUnit>* output,
                          std::chrono::steady_clock::time_point deadline,
                          bool wait_for_input, std::string* error);
  bool ReadHardwareSampleTime(IMFSample* sample, LONGLONG* time,
                              std::string* error);
  bool CreateSoftwareEncoder(std::string* error);
  bool ConfigureTypes(std::string* error);
  bool ForceNextKeyFrame(std::string* error);
  bool RefreshSequenceHeaderFromCurrentType(bool require_header,
                                            std::string* error);
  bool ReadAvailableOutput(std::vector<EncodedAccessUnit>* output,
                           std::string* error, bool single_output = false);
  void RecordProcessInputDuration(std::uint64_t now_us, double value_ms);
  void RecordProcessOutputDuration(std::uint64_t now_us, double value_ms);
  std::vector<std::uint8_t> NormalizeAnnexB(
      const std::vector<std::uint8_t>& encoded) const;

  bool first_pts_set_ = false;
  winrt::com_ptr<IMFTransform> transform_;
  winrt::com_ptr<IMFActivate> hardware_activation_;
  winrt::com_ptr<HardwareEncoderEvents> hardware_events_;
  winrt::com_ptr<IMFDXGIDeviceManager> dxgi_manager_;
  winrt::com_ptr<ID3D11Device> gpu_device_;
  DWORD input_stream_id_ = 0;
  DWORD output_stream_id_ = 0;
  std::size_t need_input_ = 0;
  struct SubmittedFrame {
    LONGLONG sample_time;
    std::uint64_t submitted_us;
    std::shared_ptr<const GpuNv12Surface> surface;
  };
  std::deque<SubmittedFrame> submitted_;
  std::deque<std::pair<std::uint64_t, double>> hardware_encode_samples_;
  std::optional<LONGLONG> last_hardware_input_time_;
  std::uint32_t nal_length_size_ = 0;
  bool hardware_stream_started_ = false;
  VideoStreamConfig config_;
  std::vector<std::uint8_t> sequence_header_;
  H264ParameterSets parameter_sets_;
  H264EncoderDiagnostics diagnostics_;
  mutable std::mutex diagnostics_mutex_;
  std::deque<std::pair<std::uint64_t, double>> process_input_samples_;
  std::deque<std::pair<std::uint64_t, double>> process_output_samples_;
  std::deque<std::pair<std::uint64_t, double>> nv12_copy_samples_;
  std::deque<std::pair<std::uint64_t, double>> sample_prepare_samples_;
  std::deque<std::pair<std::uint64_t, double>>
      capture_to_encoder_ready_samples_;
  std::uint64_t first_pts_us_ = 0;
  std::uint64_t next_input_sample_id_ = 1;
  std::uint64_t next_input_buffer_id_ = 1;
  std::uint64_t output_frame_index_ = 0;
  std::uint64_t previous_key_frame_output_index_ = 0;
  std::uint64_t previous_key_frame_pts_us_ = 0;
  bool previous_key_frame_seen_ = false;
  std::uint64_t encoder_backpressure_count_ = 0;
  std::uint64_t encoder_backpressure_dropped_frames_ = 0;
  std::atomic_bool force_next_key_frame_{false};
  bool mf_started_ = false;
};

}  // namespace pctv

#endif  // RUNNER_NATIVE_VIDEO_H264_ENCODER_H_
