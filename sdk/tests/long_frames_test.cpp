// ME3 (2026-12-24): switch_profile_long_frame_ms, the part that decides which frames are kept (src/ui/switch_long_frames.h).
// The whole profiler against a stand-in kernel: work/longframe_1224/sim.
#include "../src/ui/switch_long_frames.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace rex::ui::long_frames;

static int g_bad = 0;
#define CHECK(x) \
  do { \
    if (!(x)) { \
      std::printf("line %d: %s\n", __LINE__, #x); \
      ++g_bad; \
    } \
  } while (0)

constexpr uint64_t kFreq = 19200000, kMs = kFreq / 1000;

struct Played {
  std::vector<double> kept, begun;  // lengths of the kept frames; how far into its frame each sampling began (ms)
  std::vector<double> gaps;
};

// Presents frames of these lengths (ms); the caller polls every 'poll' ms. stop_at: it does not run for 5 s from there.
static Played Play(const std::vector<double>& lengths, uint32_t limit, bool early, uint64_t first, double poll, double stop_at = -1) {
  Watch w(kFreq, limit, early, first);
  Played out;
  std::vector<uint64_t> at{1000 * kMs};
  for (const double ms : lengths) at.push_back(at.back() + uint64_t(ms * double(kMs)));
  size_t shown = 0;
  bool stopped = false;
  for (uint64_t now = at[0]; now < at.back() + 5 * kMs;) {
    while (shown < at.size() && at[shown] <= now) ++shown;
    const auto s = w.Poll(now, shown, at[shown - 1]);
    if (s.begin) out.begun.push_back(double(now - s.from) / double(kMs));
    if (s.record) out.kept.push_back(double(s.to - s.from) / double(kMs));
    if (s.gap_s > 0) out.gaps.push_back(s.gap_s);
    now += uint64_t((w.sampling() ? 1.0 : poll) * double(kMs));
    if (stop_at >= 0 && !stopped && now >= at[0] + uint64_t(stop_at * double(kMs))) {
      stopped = true;
      now += 5000 * kMs;
    }
  }
  return out;
}

int main() {
  std::vector<double> f(700, 33.3);
  f[100] = 500;  // start-up: before first_frame
  f[640] = 79;   // just under
  f[650] = 81;   // just over
  f[660] = 150;
  f[661] = 120;  // two in a row
  f[670] = 5000;
  const Played a = Play(f, 80, true, 600, 10);
  CHECK(a.kept.size() == 4);
  for (size_t i = 0; i < a.kept.size(); ++i) {
    const double want[] = {81, 150, 120, 5000};
    if (i < 4) CHECK(std::abs(a.kept[i] - want[i]) < 0.1);
  }
  std::printf("kept:");
  for (const double k : a.kept) std::printf(" %.1f", k);
  std::printf("\nsampling began after:");
  for (const double b : a.begun) {
    std::printf(" %.0f", b);
    CHECK(b >= 40 && b <= 72);  // never in a usual frame, well before the limit
  }
  std::printf(" ms\n");

  // A game at 20 fps: its usual frames are not sampled, and an 81 ms one still is.
  std::vector<double> slow(700, 50);
  slow[650] = 81;
  const Played b = Play(slow, 80, true, 600, 10);
  CHECK(b.kept.size() == 1 && b.begun.size() == 1);

  // Freezes only (switch_profile_freeze_ms): sampled once the limit is reached.
  std::vector<double> z(700, 33.3);
  z[650] = 1200;
  z[680] = 600;
  const Played c = Play(z, 700, false, 600, 100);
  CHECK(c.kept.size() == 1 && c.begun.size() == 1 && c.begun[0] >= 700 && c.begun[0] <= 801);

  // The process stands still for 5 s: a gap, not a long frame.
  const Played d = Play(std::vector<double>(900, 33.3), 80, true, 600, 10, 22000);
  CHECK(d.gaps.size() == 1 && d.gaps[0] > 4.9 && d.gaps[0] < 5.1);
  CHECK(d.kept.empty());

  // 8 a minute, 20 a session.
  Quota q(kFreq, 8, 20);
  int taken = 0;
  for (int s = 0; s < 240; ++s) taken += q.Take(uint64_t(1000 + s) * kFreq) ? 1 : 0;
  CHECK(taken == 20);
  CHECK(q.TakeSkipped() == 220 && q.TakeSkipped() == 0);

  std::string hex;
  AppendHex(hex, 0);
  hex += ' ';
  AppendHex(hex, 0x82A0F00Dull);
  CHECK(hex == "0 82a0f00d");
  std::printf("%s\n", g_bad ? "FAILED" : "ok");
  return g_bad ? 1 : 0;
}
