#ifndef RUNNER_NATIVE_VIDEO_GPU_NV12_CONVERTER_H_
#define RUNNER_NATIVE_VIDEO_GPU_NV12_CONVERTER_H_

#include <d3d11_4.h>
#include <winrt/base.h>

#include <array>
#include <cstddef>
#include <memory>

namespace pctv {

struct GpuNv12Surface {
  winrt::com_ptr<ID3D11Texture2D> texture;
};

// Used by the capture worker. The pool owns each texture and external owners
// lease it until their work is complete. The ready queue and encoder are bounded
// independently, including when the driver holds submitted buffers.
class GpuNv12Converter {
 public:
  static constexpr std::size_t kPoolSize = 12;

  HRESULT Start(ID3D11Device* device, UINT source_width, UINT source_height,
                UINT width, UINT height, UINT fps, const char** operation);
  HRESULT Submit(ID3D11Texture2D* source,
                 std::shared_ptr<const GpuNv12Surface>* surface,
                 const char** operation);
  HRESULT Completion() const;
  HANDLE completion_event() const { return completion_event_.get(); }
  std::size_t occupied() const;

 private:
  struct Slot {
    std::shared_ptr<GpuNv12Surface> surface;
    winrt::com_ptr<ID3D11VideoProcessorOutputView> view;
  };
  winrt::com_ptr<ID3D11Device> device_;
  winrt::com_ptr<ID3D11DeviceContext4> context_;
  winrt::com_ptr<ID3D11VideoDevice> video_device_;
  winrt::com_ptr<ID3D11VideoContext1> video_context_;
  winrt::com_ptr<ID3D11VideoProcessorEnumerator> enumerator_;
  winrt::com_ptr<ID3D11VideoProcessor> processor_;
  winrt::handle completion_event_;
  winrt::com_ptr<ID3D11Fence> fence_;
  std::array<Slot, kPoolSize> slots_;
  UINT source_width_ = 0;
  UINT source_height_ = 0;
  UINT64 fence_value_ = 0;
  bool conversion_pending_ = false;
  bool signal_queued_ = false;
};

}  // namespace pctv

#endif  // RUNNER_NATIVE_VIDEO_GPU_NV12_CONVERTER_H_
