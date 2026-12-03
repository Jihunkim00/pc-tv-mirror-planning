#ifndef RUNNER_NATIVE_CAPTURE_FRAME_ARRIVAL_CALLBACK_H_
#define RUNNER_NATIVE_CAPTURE_FRAME_ARRIVAL_CALLBACK_H_

#include <functional>
#include <mutex>
#include <shared_mutex>
#include <utility>

namespace pctv {

// A WinRT event can already be queued when its token is revoked. The delegate
// owns this registration, and only the active registration can reach capture.
class FrameArrivalCallback {
 public:
  explicit FrameArrivalCallback(std::function<void()> handler)
      : handler_(std::move(handler)) {}

  void Invoke() {
    std::shared_lock lock(mutex_);
    if (handler_) {
      handler_();
    }
  }

  void Disconnect() {
    std::unique_lock lock(mutex_);
    handler_ = nullptr;
  }

 private:
  std::shared_mutex mutex_;
  std::function<void()> handler_;
};

}  // namespace pctv

#endif  // RUNNER_NATIVE_CAPTURE_FRAME_ARRIVAL_CALLBACK_H_
