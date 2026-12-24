/**
 * @file        switch_long_frames.h
 * @brief       When a frame is long, and what is written about it (ME3, 2026-12-24)
 *
 * The part of the long-frame recorder (switch_perf.cpp, switch_profile_long_frame_ms) that needs nothing of the console,
 * so work/longframe_1224 can run it on the PC. Watch decides when stacks are sampled: nothing in a normal frame, from about
 * half the limit on in one that is late. Quota keeps a session's file small. Format writes one frame as text;
 * tools/me3/long_frames_report.py reads it.
 */
#pragma once

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace rex::ui::long_frames {

// me2-nx-deko (2026-11-01): 24 (was 10): UE3's render thread draws ~20 frames below its loop; with 10 the subsystem a
// draw belongs to (Umbra, the light passes, the base pass) was cut off.
inline constexpr size_t kFrames = 24;

struct Sample {
  uint64_t pc;
  uint64_t lr;
  uint64_t frames[kFrames];  // return addresses along the x29 chain
  uint16_t slot;
  uint16_t extra;  // taken for a long frame only: not one of the constant 1 ms samples, so the 10 s report leaves it out
  uint64_t tick;   // when it was taken (armGetSystemTick), to separate those from long frames
};

/* Follows the presented frames. All times in ticks. */
class Watch {
 public:
  struct Step {
    bool begin = false;      // this frame is late: sample from now on
    bool new_frame = false;  // a picture came since the last call
    bool record = false;     // ... and the frame before it was long: [from, to]
    double gap_s = 0.0;      // nobody called for this long (HOME, sleep, or the whole process stood still)
    uint64_t from = 0, to = 0, frame = 0;
  };

  // limit_ms: the shortest frame to keep. early: sample from about half of it on (false: only once it is reached).
  Watch(uint64_t freq, uint32_t limit_ms, bool early, uint64_t first_frame)
      : freq_(freq), limit_(uint64_t(limit_ms) * freq / 1000), early_(early), first_frame_(first_frame) {}

  // 'frames' must be read before 'last_present' (the presenter stores the time first, then counts).
  Step Poll(uint64_t now, uint64_t frames, uint64_t last_present) {
    Step s;
    if (last_present > now || last_present == 0) last_present = now;
    const bool gap = last_poll_ && now - last_poll_ > freq_;
    if (gap) s.gap_s = double(now - last_poll_) / double(freq_);
    last_poll_ = now;
    if (!started_ || gap) {
      s.new_frame = true;
      s.frame = frame_;
      Restart(frames, gap ? now : last_present);
      return s;
    }
    if (frames != frame_) {
      const uint64_t n = frames - frame_, took = last_present > since_ ? last_present - since_ : 0;
      s.new_frame = true;
      s.frame = frame_;
      s.from = since_;
      s.to = last_present;
      s.record = sampling_ && took >= limit_;
      // The usual frame, long ones counted as the limit at most.
      const double one = std::min(double(took) / double(n), double(limit_));
      usual_ = usual_ > 0.0 ? usual_ + (one - usual_) / 16.0 : one;
      Restart(frames, last_present);
      return s;
    }
    if (!sampling_ && frames >= first_frame_ && now - since_ >= StartAfter()) {
      sampling_ = true;
      s.begin = true;
      s.from = since_;
      s.frame = frame_;
    }
    return s;
  }

  // The caller was busy itself: no gap at the next Poll.
  void Awake(uint64_t now) { last_poll_ = now; }
  bool sampling() const { return sampling_; }
  uint64_t since() const { return since_; }
  double usual_ticks() const { return usual_; }
  uint64_t StartAfter() const {
    if (!early_) return limit_;
    return uint64_t(std::min(std::max(double(limit_) * 0.5, usual_ * 1.4), double(limit_) * 0.75));
  }

 private:
  void Restart(uint64_t frames, uint64_t since) {
    started_ = true;
    sampling_ = false;
    frame_ = frames;
    since_ = since;
  }
  uint64_t freq_, limit_;
  bool early_, started_ = false, sampling_ = false;
  uint64_t first_frame_, frame_ = 0, since_ = 0, last_poll_ = 0;
  double usual_ = 0.0;
};

/* At most 'per_minute' records a minute (a loading screen has dozens of long frames) and 'per_session' in all. */
class Quota {
 public:
  Quota(uint64_t freq, uint32_t per_minute, uint32_t per_session)
      : minute_(freq * 60), per_minute_(per_minute), left_(per_session) {}
  bool Take(uint64_t now) {
    if (now - start_ >= minute_) {
      start_ = now;
      taken_ = 0;
    }
    if (left_ == 0 || taken_ >= per_minute_) {
      ++skipped_;
      return false;
    }
    ++taken_;
    --left_;
    return true;
  }
  uint32_t TakeSkipped() {
    const uint32_t n = skipped_;
    skipped_ = 0;
    return n;
  }

 private:
  uint64_t minute_, start_ = 0;
  uint32_t per_minute_, left_, taken_ = 0, skipped_ = 0;
};

struct ThreadInfo {
  uint16_t slot = 0;
  std::string name;
  double ran_ms = -1.0;  // CPU time inside the frame; -1 = not followed
  int priority = -1, core = -1;
  uint64_t mask = 0;
};

struct Record {
  uint32_t number = 0, skipped = 0;  // skipped: long frames since the record before that were not kept
  uint64_t frame = 0, from = 0, to = 0;
  double usual_ms = 0.0;
  std::string when;    // the clock when the frame was over
  std::string notes;   // what the counters saw in it
  std::vector<ThreadInfo> threads;
  std::vector<Sample> samples;
};

inline void AppendHex(std::string& out, uint64_t v) {
  char b[16];
  int n = 0;
  do {
    b[n++] = "0123456789abcdef"[v & 15];
    v >>= 4;
  } while (v);
  while (n) out.push_back(b[--n]);
}

/*
 * One frame as text. 'offset' turns an address into the image offset, 'waiting' says whether a pc sits in a system call,
 * 'breathe' is called often (the writer lets the game in). Stack lines: how many samples, the first and last ms in the
 * frame, then pc and return addresses (image offsets, innermost first).
 */
template <typename Offset, typename Waiting, typename Breathe>
std::string Format(const Record& r, uint64_t freq, Offset&& offset, Waiting&& waiting, Breathe&& breathe) {
  const auto ms = [&](uint64_t ticks) { return double(ticks) * 1000.0 / double(freq); };
  const double length = ms(r.to - r.from);
  std::string out;
  char line[512];
  uint64_t first = r.to;
  for (const Sample& s : r.samples) first = std::min(first, std::max(s.tick, r.from));
  std::snprintf(line, sizeof(line),
                "\n== long frame %u | %.1f ms | over at %s | after frame %" PRIu64
                " | usual %.1f ms | sampled from %.1f ms | %zu samples | %u not kept before it ==\n",
                r.number, length, r.when.c_str(), r.frame, r.usual_ms, ms(first - r.from), r.samples.size(), r.skipped);
  out += line;
  if (!r.notes.empty()) out += "   " + r.notes + "\n";
  std::vector<std::vector<const Sample*>> by_thread;
  for (const Sample& s : r.samples) {
    if (s.slot >= by_thread.size()) by_thread.resize(s.slot + 1u);
    by_thread[s.slot].push_back(&s);
    if (by_thread[s.slot].size() % 64 == 0) breathe();
  }
  for (const ThreadInfo& t : r.threads) {
    if (t.slot >= by_thread.size() || by_thread[t.slot].empty()) continue;
    std::vector<const Sample*>& all = by_thread[t.slot];
    size_t in_kernel = 0;
    for (const Sample* s : all) in_kernel += waiting(s->pc) ? 1 : 0;
    breathe();
    char ran[32] = "-";
    if (t.ran_ms >= 0.0) std::snprintf(ran, sizeof(ran), "%.1f", t.ran_ms);
    std::snprintf(line, sizeof(line),
                  "-- thread \"%s\" | ran %s ms | %zu samples | %.0f%% in the kernel | priority 0x%X core %d mask 0x%" PRIX64
                  "\n",
                  t.name.empty() ? "?" : t.name.c_str(), ran, all.size(),
                  double(in_kernel) * 100.0 / double(all.size()), unsigned(t.priority), t.core, t.mask);
    out += line;
    // Same callers = one line (the pc of the first sample; it differs from sample to sample inside a loop).
    const auto same = [](const Sample* a, const Sample* b) { return std::memcmp(a->frames, b->frames, sizeof(a->frames)); };
    std::sort(all.begin(), all.end(), [&](const Sample* a, const Sample* b) {
      const int c = same(a, b);
      return c != 0 ? c < 0 : a->tick < b->tick;
    });
    struct Group {
      const Sample *first, *last;
      uint32_t n;
    };
    std::vector<Group> groups;
    for (const Sample* s : all) {
      if (groups.empty() || same(groups.back().first, s) != 0) groups.push_back({s, s, 1});
      else {
        groups.back().last = s;
        ++groups.back().n;
      }
    }
    std::sort(groups.begin(), groups.end(),
              [](const Group& a, const Group& b) { return a.n != b.n ? a.n > b.n : a.first->tick < b.first->tick; });
    const size_t most = t.ran_ms >= 0.0 ? 60 : 8;  // the followed threads in detail
    uint32_t rest = 0;
    for (size_t k = 0; k < groups.size(); ++k) {
      const Group& g = groups[k];
      if (k >= most) {
        rest += g.n;
        continue;
      }
      const auto at = [&](const Sample* s) { return s->tick > r.from ? ms(s->tick - r.from) : 0.0; };
      std::snprintf(line, sizeof(line), "   %u %.0f-%.0f", g.n, at(g.first), at(g.last));
      out += line;
      out.push_back(' ');
      AppendHex(out, offset(g.first->pc));
      for (size_t j = 0; j < kFrames && g.first->frames[j]; ++j) {
        out.push_back(' ');
        AppendHex(out, offset(g.first->frames[j]));
      }
      out.push_back('\n');
      breathe();
    }
    if (rest) {
      std::snprintf(line, sizeof(line), "   +%u samples in %zu more stacks\n", rest, groups.size() - most);
      out += line;
    }
    breathe();
  }
  return out;
}

}  // namespace rex::ui::long_frames
