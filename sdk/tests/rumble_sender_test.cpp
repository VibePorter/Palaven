// ME3 (2026-12-24): rex/input/rumble_sender.h. The newest value always arrives, values never arrive out of order, Post
// never waits for a send, a refused value is reported, and nothing is sent after Stop + join.
#include <rex/input/rumble_sender.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

using namespace std::chrono;
using rex::input::RumbleSender;

namespace {
struct Device {
  int id = -1;
};
int g_failures = 0;
void Check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  g_failures += !ok;
}
void SpinFor(microseconds t) {
  for (const auto end = steady_clock::now() + t; steady_clock::now() < end;) std::this_thread::yield();
}
struct Pad {
  std::atomic<uint32_t> last{0}, sends{0};
  std::atomic<bool> backwards{false};
};
}  // namespace

int main(int argc, char** argv) {
  const int races = argc > 1 ? std::atoi(argv[1]) : 3000;

  {  // Two pads, a value a frame, sends slower than Post may ever be.
    Pad pads[2];
    RumbleSender<Device, 2> sender([&](const Device& d, uint16_t left, uint16_t right) {
      std::this_thread::sleep_for(milliseconds(4));
      Pad& pad = pads[d.id];
      const uint32_t value = uint32_t(left) << 16 | right;
      if (value < pad.last.load()) pad.backwards = true;
      pad.last = value;
      ++pad.sends;
      return true;
    });
    std::thread thread([&] { sender.Loop(); });
    std::vector<double> cost;
    for (uint32_t i = 1; i <= 150; ++i) {
      for (int p = 0; p < 2; ++p) {
        const auto start = steady_clock::now();
        sender.Post(size_t(p), Device{p}, 0, uint16_t(i * (p + 1)));
        cost.push_back(duration<double, std::milli>(steady_clock::now() - start).count());
      }
      std::this_thread::sleep_for(milliseconds(8));
    }
    std::this_thread::sleep_for(milliseconds(200));
    std::sort(cost.begin(), cost.end());
    std::printf("      Post: median %.4f ms, 99 %% %.4f ms; sends %u + %u of 150 + 150\n", cost[cost.size() / 2],
                cost[cost.size() * 99 / 100], pads[0].sends.load(), pads[1].sends.load());
    Check(pads[0].last == 150 && pads[1].last == 300, "the newest value of both pads arrived");
    Check(!pads[0].backwards && !pads[1].backwards, "no value arrived after a newer one");
    Check(cost[cost.size() / 2] < 1.0, "Post does not wait for a send");
    sender.Stop();
    thread.join();
  }

  {  // The moment the thread goes to sleep: a value posted right then must not be left lying.
    std::atomic<uint32_t> last{0};
    RumbleSender<Device, 1> sender(
        [&](const Device&, uint16_t left, uint16_t right) {
          last = uint32_t(left) << 16 | right;
          return true;
        },
        microseconds(200), 2);
    std::thread thread([&] { sender.Loop(); });
    std::mt19937 rng(1);
    int lost = 0;
    double worst = 0;
    for (uint32_t i = 1; i <= uint32_t(races); ++i) {
      SpinFor(microseconds(rng() % 1500));
      const auto start = steady_clock::now();
      sender.Post(0, Device{0}, uint16_t(i >> 16), uint16_t(i));
      while (last != i && steady_clock::now() - start < seconds(2)) std::this_thread::yield();
      lost += last != i;
      worst = std::max(worst, duration<double, std::milli>(steady_clock::now() - start).count());
      if (lost) break;
    }
    std::printf("      %d values around the sleep, slowest %.1f ms\n", races, worst);
    Check(!lost, "no value lost as the thread falls asleep");
    sender.Stop();
    thread.join();
  }

  {  // A refused value is reported once, for its own pad only.
    std::atomic<bool> refuse{true};
    std::atomic<int> sends{0};
    RumbleSender<Device, 2> sender([&](const Device&, uint16_t, uint16_t) {
      ++sends;
      return !refuse.load();
    });
    std::thread thread([&] { sender.Loop(); });
    sender.Post(1, Device{1}, 5, 5);
    std::this_thread::sleep_for(milliseconds(100));
    const bool other = sender.TakeFailure(0), first = sender.TakeFailure(1), again = sender.TakeFailure(1);
    refuse = false;
    sender.Post(1, Device{1}, 5, 5);
    std::this_thread::sleep_for(milliseconds(100));
    Check(first && !again && !other && sends == 2 && !sender.TakeFailure(1), "a refused value is reported once");
    sender.Stop();
    thread.join();
  }

  {  // Stop during a send and during the sleep.
    bool late = false;
    for (int i = 0; i < 40; ++i) {
      std::atomic<bool> joined{false};
      std::atomic<bool> after{false};
      RumbleSender<Device, 1> sender([&](const Device&, uint16_t, uint16_t) {
        std::this_thread::sleep_for(milliseconds(2));
        if (joined) after = true;
        return true;
      });
      std::thread thread([&] { sender.Loop(); });
      if (i % 4) sender.Post(0, Device{0}, 1, 1);
      SpinFor(microseconds(i * 100));
      sender.Stop();
      thread.join();
      joined = true;
      sender.Post(0, Device{0}, 2, 2);
      late |= after.load();
    }
    Check(!late, "Stop ends the thread, nothing is sent afterwards");
  }

  std::printf("%d failure(s)\n", g_failures);
  return g_failures != 0;
}
