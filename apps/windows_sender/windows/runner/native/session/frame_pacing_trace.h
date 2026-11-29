#ifndef RUNNER_NATIVE_SESSION_FRAME_PACING_TRACE_H_
#define RUNNER_NATIVE_SESSION_FRAME_PACING_TRACE_H_

#include <atomic>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

namespace pctv {

// The harness opts in per process. Configure before starting the workers and
// write once after they stop, so recording never performs file I/O.
class FramePacingTrace {
 public:
  void Start(std::uint64_t time_us) noexcept {
    wchar_t path[1024];
    std::size_t length = 0;
    if (_wgetenv_s(&length, path, sizeof(path) / sizeof(path[0]),
                   L"PCTV_MIRROR_PACING_TRACE") != 0 ||
        length <= 1) {
      return;
    }
    try {
      std::scoped_lock lock(mutex_);
      events_.clear();
      events_.reserve(kCapacity);
      path_ = path;
      started_us_ = time_us;
      overflow_ = 0;
      enabled_ = true;
    } catch (...) {
      enabled_ = false;
    }
  }

  bool enabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }

  void Record(const char* stage, std::uint64_t time_us,
              std::int64_t pts_us = -1, int queue_depth = -1,
              std::int64_t value = -1) noexcept {
    if (!enabled()) {
      return;
    }
    try {
      std::scoped_lock lock(mutex_);
      if (!enabled()) {
        return;
      }
      if (events_.size() == kCapacity) {
        ++overflow_;
        return;
      }
      events_.push_back({stage, time_us, pts_us, queue_depth, value});
    } catch (...) {
      enabled_ = false;
    }
  }

  void Finish(std::uint64_t time_us) noexcept {
    if (!enabled_.exchange(false)) {
      return;
    }
    try {
      std::scoped_lock lock(mutex_);
      std::ofstream file(path_, std::ios::out | std::ios::trunc);
      file << "stage,atUs,ptsUs,queueDepth,value\n"
           << "traceStart," << started_us_ << ",-1,-1,-1\n";
      for (const auto& event : events_) {
        file << event.stage << ',' << event.time_us << ',' << event.pts_us
             << ',' << event.queue_depth << ',' << event.value << '\n';
      }
      file << "traceEnd," << time_us << ",-1,-1," << overflow_ << '\n';
      path_.clear();
      events_.clear();
    } catch (...) {
      // Missing or incomplete diagnostics are handled by the harness.
    }
  }

 private:
  struct Event {
    const char* stage;
    std::uint64_t time_us;
    std::int64_t pts_us;
    int queue_depth;
    std::int64_t value;
  };

  // Include warm-up and teardown around a 60-second 1080p60 trial.
  static constexpr std::size_t kCapacity = 98'304;
  std::filesystem::path path_;
  std::atomic_bool enabled_{false};
  std::vector<Event> events_;
  std::mutex mutex_;
  std::uint64_t started_us_ = 0;
  std::uint64_t overflow_ = 0;
};

}  // namespace pctv

#endif  // RUNNER_NATIVE_SESSION_FRAME_PACING_TRACE_H_
