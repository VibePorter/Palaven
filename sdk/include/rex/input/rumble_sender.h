/**
 * @file        rex/input/rumble_sender.h
 * @brief       Hands controller vibration to a thread of its own
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace rex::input {

// ME3 (2026-12-24, input_rumble_async): sending a vibration value is a blocking request to the system, and the game
// sends one each frame while a vibration swells or fades. Post only leaves the newest value of a pad here; the thread
// that runs Loop sends it. A value replaced before its turn is never sent: the pad only needs the newest one.
//
// Waking a thread is a system call too, so the thread stays up by itself while values keep coming: it looks every
// `period`, and goes to sleep only after `quiet_rounds` looks without a new value. Post wakes it only from that sleep.
//
// Plain C++ without system headers, so the test (sdk/tests/rumble_sender_test.cpp) runs on the PC. The owner makes the
// thread, calls Stop and joins it.
template <typename Device, size_t kSlots>
class RumbleSender {
 public:
  // Called on the sender thread, without any lock held. False: the pad did not take the value (see TakeFailure).
  using Send = std::function<bool(const Device& device, uint16_t left, uint16_t right)>;

  explicit RumbleSender(Send send, std::chrono::microseconds period = std::chrono::milliseconds(8),
                        int quiet_rounds = 25)
      : send_(std::move(send)), period_(period), quiet_rounds_(quiet_rounds) {}

  void Post(size_t slot, const Device& device, uint16_t left, uint16_t right) {
    bool wake;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      entries_[slot] = Entry{device, left, right, true};
      dirty_ = true;
      wake = asleep_;
      asleep_ = false;
    }
    if (wake) wake_.notify_one();
  }

  // True once after a value for this slot was not taken: the caller posts it again.
  bool TakeFailure(size_t slot) {
    return failed_[slot].load(std::memory_order_relaxed) && failed_[slot].exchange(false);
  }

  void Loop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
      asleep_ = true;
      wake_.wait(lock, [this] { return dirty_ || stop_; });
      asleep_ = false;
      for (int quiet = 0; !stop_ && quiet < quiet_rounds_;) {
        if (dirty_) {
          quiet = 0;
          SendAll(lock);
          continue;  // stop_ may have been set meanwhile; an empty look follows
        }
        ++quiet;
        lock.unlock();
        std::this_thread::sleep_for(period_);
        lock.lock();
      }
    }
  }

  // Loop returns soon after; values not sent by then are dropped.
  void Stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
    }
    wake_.notify_one();
  }

 private:
  struct Entry {
    Device device{};
    uint16_t left = 0, right = 0;
    bool dirty = false;
  };

  void SendAll(std::unique_lock<std::mutex>& lock) {
    const std::array<Entry, kSlots> work = entries_;
    for (auto& entry : entries_) entry.dirty = false;
    dirty_ = false;
    lock.unlock();
    for (size_t i = 0; i < kSlots; ++i) {
      if (work[i].dirty && !send_(work[i].device, work[i].left, work[i].right)) failed_[i].store(true);
    }
    lock.lock();
  }

  const Send send_;
  const std::chrono::microseconds period_;
  const int quiet_rounds_;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::array<Entry, kSlots> entries_{};
  std::array<std::atomic<bool>, kSlots> failed_{};
  bool dirty_ = false, asleep_ = false, stop_ = false;
};

}  // namespace rex::input
