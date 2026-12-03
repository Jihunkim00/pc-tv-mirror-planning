#include "native/capture/frame_arrival_callback.h"
#include "native/capture/latest_frame_handoff.h"

#include <cassert>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <string>

namespace {

void TestLatestFrameHandoff() {
  pctv::LatestFrameHandoff<std::string> handoff(2);
  assert(handoff.Push("old") == 0);
  assert(handoff.Push("middle") == 0);
  assert(handoff.Push("latest") == 1);
  std::string value;
  assert(handoff.Pop(&value));
  assert(value == "middle");
  assert(handoff.Pop(&value));
  assert(value == "latest");
  assert(!handoff.Pop(&value));
  assert(handoff.dropped_count() == 1);
}

void TestCaptureFrameSlotPool() {
  pctv::CaptureFrameSlotPool pool(3);
  const auto first = pool.ReserveLatest();
  assert(first.has_value());
  pool.Publish(*first);

  const auto replacement = pool.ReserveLatest();
  assert(replacement == first);
  assert(pool.replacement_count() == 1);
  pool.Publish(*replacement);

  const auto processing = pool.TakePending();
  assert(processing == first);
  const auto second = pool.ReserveLatest();
  assert(second.has_value());
  assert(second != processing);
  pool.Publish(*second);

  const auto processing_second = pool.TakePending();
  assert(processing_second == second);
  const auto third = pool.ReserveLatest();
  assert(third.has_value());
  assert(third != processing);
  assert(third != processing_second);
  pool.Publish(*third);
  const auto processing_third = pool.TakePending();
  assert(processing_third == third);

  assert(!pool.ReserveLatest().has_value());
  assert(pool.drop_count() == 1);
  pool.Release(*processing);
  pool.Release(*processing_second);
  pool.Release(*processing_third);
  assert(pool.in_use() == 0);

  pool.Reset();
  assert(pool.replacement_count() == 0);
  assert(pool.drop_count() == 0);
  assert(pool.queue_depth() == 0);
}

bool TestLateFrameArrival() {
  using namespace std::chrono_literals;
  std::promise<void> entered;
  std::promise<void> release;
  std::promise<void> disconnect_started;
  auto release_signal = release.get_future();
  int calls = 0;
  auto registration = std::make_shared<pctv::FrameArrivalCallback>([&]() {
    ++calls;
    if (calls == 1) {
      entered.set_value();
      release_signal.wait();
    }
  });

  // Simulate a queued delegate that keeps the registration alive after Stop.
  auto late_delegate = [registration]() { registration->Invoke(); };
  auto active_call = std::async(std::launch::async, late_delegate);
  entered.get_future().wait();
  auto disconnect = std::async(std::launch::async, [&]() {
    disconnect_started.set_value();
    registration->Disconnect();
  });
  disconnect_started.get_future().wait();
  const bool waited_for_callback = disconnect.wait_for(20ms) == std::future_status::timeout;
  release.set_value();
  active_call.get();
  disconnect.get();
  registration.reset();
  late_delegate();
  return waited_for_callback && calls == 1;
}

}  // namespace

int main() {
  TestLatestFrameHandoff();
  TestCaptureFrameSlotPool();
  if (!TestLateFrameArrival()) {
    std::cerr << "A late WGC callback reached capture after disconnect\n";
    return 1;
  }
  return 0;
}
