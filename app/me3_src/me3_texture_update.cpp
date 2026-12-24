// Mass Effect 3 - the texture streaming update without the wait (2026-12-23, me3_texture_update, A/B 250).
//
// sub_82AE53D0 (game thread, every second frame) looks at every streamed texture and picks what to load or drop:
//   82AE4BE0  copies each texture's state into its 0x70-byte record ([83B155BC], count at +4)
//   82AEC7E8 / 82AEC530  split the records into four jobs (839BE110, 0x74 bytes each) for the Job Manager's threads
//   82AEC428  waits for them at once, polling the clock
//   82AEC6A0, 82AED3A0, 82AE4D28, 82AE4FB8  add the results up, sort, pick
// On the console (B83) the wait cost the game thread ~1.3 ms a frame on average, the jobs themselves ~0.45 ms over all
// threads: they mostly wait for a free core. Here the game thread does the four jobs itself, with our own code, and the
// walk reads the clock once and fetches the textures ahead.
//
// Job (sub_82450E38: r3 job, r4 records, r5 count, r6 results). Job: +00 / +04 least and most mips, +08 out entries,
//   +0C out order, +10 on, +18 stamp the time, +1C keep all, +20 first record, +28 time, +30 render time, +40 results.
// Record: +00 texture, +04 its resource's time, +08 .. +14 distances, +18 last rendered, +1C requests, +20 mips listed,
//   +24 bytes of each mip, +58 .. +5E sizes, +60 flags (10000000 = streamed now).
// me3_texture_update_check runs both on the same start, compares every byte and logs the time of each.
// The calls from sub_82AE53D0 are direct ones, pointed here by hand in generated/default/sa2_recomp.274.cpp.
// Notes: work/me3_perf_map/texture_update_1223.md.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/xmemory.h>

#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

#include "me3_ab_cpu.h"
#include "me3_actor_updates.h"

REXCVAR_DEFINE_BOOL(me3_texture_update, false, "ME3",
                    "Texture streaming update: do its four small jobs on the game thread with our own code instead of waiting "
                    "for other threads (A/B 250)");
REXCVAR_DEFINE_BOOL(me3_texture_update_check, false, "ME3",
                    "Diagnostic: run our code and the game's on the same start, compare every byte, log the times");
REXCVAR_DEFINE_BOOL(me3_texture_update_times, false, "ME3",
                    "Diagnostic: '[texture-update]' lines with the time of each part of the update, ours or the game's");

REX_EXTERN(__imp__sub_82AE4BE0);
REX_EXTERN(__imp__sub_82AEC530);
REX_EXTERN(__imp__sub_82AEC428);
REX_EXTERN(__imp__sub_82AE53D0);
REX_EXTERN(__imp__sub_82450E38);
REX_EXTERN(__imp__sub_831475E0);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // 250
}

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kRecords = 0x83B155BCu;  // pointer, count
constexpr uint32_t kRecord = 0x70;
constexpr uint32_t kJobs = 0x839BE110u, kJob = 0x74, kJobCount = 4;
constexpr uint32_t kEntries = 0x839BE0F4u, kOrder = 0x839BE100u;
constexpr uint32_t kLastTime = 0x83A19228u;                          // a double the job leaves behind
constexpr uint32_t kTickSeconds = 0x83AE9148u, kTimeStart = 0x83A19238u;  // sub_825EB580's clock to seconds
constexpr float kFar = 3.4028234663852886e+38f;

uint32_t Read32(const uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, base + a, 4);
  return __builtin_bswap32(v);
}
uint64_t Read64(const uint8_t* base, uint32_t a) {
  uint64_t v;
  std::memcpy(&v, base + a, 8);
  return __builtin_bswap64(v);
}
float ReadF(const uint8_t* base, uint32_t a) { return std::bit_cast<float>(Read32(base, a)); }
double ReadD(const uint8_t* base, uint32_t a) { return std::bit_cast<double>(Read64(base, a)); }
void Write32(uint8_t* base, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(base + a, &v, 4);
}
void Write64(uint8_t* base, uint32_t a, uint64_t v) {
  v = __builtin_bswap64(v);
  std::memcpy(base + a, &v, 8);
}
void WriteF(uint8_t* base, uint32_t a, float v) { Write32(base, a, std::bit_cast<uint32_t>(v)); }

// The guest heaps from 0xE0000000 sit 0x1000 further in the host's memory, and a bad pointer must not be followed.
bool Plain(uint32_t a, uint32_t bytes) { return a >= 0x10000u && a < 0xE0000000u && 0xE0000000u - a >= bytes; }

struct Times {
  uint64_t updates = 0, records = 0, streamed = 0, different = 0, declined = 0, stamped = 0;
  int64_t whole = 0, walk = 0, jobs = 0;           // as the game runs them (ours or its own)
  int64_t our_walk = 0, our_jobs = 0, game_walk = 0, game_jobs = 0;  // check
};
Times t_times;  // the game thread alone
Clock::time_point t_since, t_launch;
int t_shown = 0;

int64_t Ns(Clock::time_point from, Clock::time_point to) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count();
}

bool On() { return REXCVAR_GET(me3_texture_update) && banjo::renut_gpu::Me3AbTargetOn(250); }

// sub_82AE4BE0 with sub_825EACF8 and sub_825EB580.
void Walk(uint8_t* base, uint32_t records, uint32_t count, float now) {
  const bool fetch = me3::g_loop_prefetch.load(std::memory_order_relaxed);  // 2026-12-24: the records too
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t record = records + i * kRecord;
    if (fetch) {
      __builtin_prefetch(base + record + 16 * kRecord, 1);
      __builtin_prefetch(base + record + 16 * kRecord + 0x40, 1);
    }
    if (i + 8 < count)
      if (const uint32_t ahead = Read32(base, record + 8 * kRecord)) {
        __builtin_prefetch(base + ahead + 0x3C);
        __builtin_prefetch(base + ahead + 0x90);
        __builtin_prefetch(base + ahead + 0xEC);
        __builtin_prefetch(base + ahead + 0x124);
      }
    const uint32_t texture = Read32(base, record);
    if (!texture) continue;
    const uint32_t mips = Read32(base, texture + 0x9C), requests = Read32(base, texture + 0xFC);
    const uint32_t least = Read32(base, texture + 0x64), state = Read32(base, texture + 0x124);
    if (const uint32_t index = Read32(base, texture + 0x11C); index != 0xFFFFFFFFu) {
      const uint32_t r = records + index * kRecord;
      const uint32_t rendered = Read32(base, texture + 0xF0);
      const int32_t used = int32_t(Read32(base, texture + 0xEC));
      const uint8_t kind = base[texture + 0x96];
      const bool wanted = (state & 0x18000000u) || used > 0 || !(std::bit_cast<float>(rendered) < now);
      base[r + 0x5C] = uint8_t(mips);
      base[r + 0x5A] = base[texture + 0xF7];
      base[r + 0x5B] = base[texture + 0xFB];
      base[r + 0x58] = uint8_t(uint32_t(used) >> 8);
      base[r + 0x59] = uint8_t(used);
      base[r + 0x5D] = uint8_t(least);
      base[r + 0x5E] = base[texture + 0x103];
      Write32(base, r + 0x1C, requests);
      Write32(base, r + 0x18, rendered);
      Write32(base, r + 0x60, (Read32(base, r + 0x60) & 0x11FFFFFFu) | (state & 0xE0000000u) | (wanted ? 0x08000000u : 0) |
                                  (kind ? 0x04000000u : 0) | (kind == 2 || kind == 3 ? 0x02000000u : 0));
      const uint32_t resource = Read32(base, texture + 0x3C);
      Write32(base, r + 4, resource ? resource + 0x1C : 0);
    }
    const uint32_t group = Read32(base, texture + 0x90);
    const uint32_t flags = Read32(base, record + 0x60);
    if (requests == 0xFFFFFFFFu || !(state & 0x80000000u) || (group & 0x04800000u) || int32_t(mips - least) <= 6) {
      Write32(base, record + 0x60, flags & ~0x10000000u);
      continue;
    }
    Write32(base, record + 0x60, flags | 0x10000000u);
    uint32_t listed = 0;
    if (Read32(base, record + 0x20) == 0xFFFFFFFFu && int32_t(mips) > 0) {
      const uint32_t from = Read32(base, texture + 0x98);
      for (; listed < mips; ++listed)
        Write32(base, record + 0x24 + listed * 4, Read32(base, Read32(base, from + listed * 4) + 8));
    }
    Write32(base, record + 0x20, listed);
  }
}

// sub_82450E38 with sub_82450BA8. Returns the streamed records.
uint32_t Job(uint8_t* base, uint32_t job, uint32_t records, uint32_t count, uint32_t results) {
  std::memset(base + results, 0, 0x20);
  if (!Read32(base, job + 0x10) || !count) return 0;
  const int32_t least = int32_t(Read32(base, job)), most = int32_t(Read32(base, job + 4));
  const uint32_t entries = Read32(base, job + 8), order = Read32(base, job + 0xC), first = Read32(base, job + 0x20);
  const bool stamp = Read32(base, job + 0x18) != 0, keep = Read32(base, job + 0x1C) != 0;
  const uint64_t time_bits = Read64(base, job + 0x28);
  const double time = std::bit_cast<double>(time_bits);
  const float render_time = ReadF(base, job + 0x30);
  uint32_t sum[7] = {}, n = 0;
  uint64_t last = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t r = records + i * kRecord;
    if (i + 8 < count)
      if (const uint32_t ahead = Read32(base, r + 8 * kRecord + 4)) __builtin_prefetch(base + ahead);
    const uint32_t flags = Read32(base, r + 0x60), texture = Read32(base, r);
    if (!(flags & 0x10000000u) || !texture) continue;
    const int32_t mips = base[r + 0x5C], now = base[r + 0x5A], other = base[r + 0x5B];
    int32_t low = mips - base[r + 0x5E];
    if (low < 0) low = 0;
    if (least >= low) low = least;
    const int32_t top = mips - base[r + 0x5D];
    const int32_t high = top < low ? low : top < most ? top : most;
    const bool unseen = (flags & 0x08000000u) || !(ReadF(base, r + 0x18) < render_time);

    const float a = ReadF(base, r + 8), b = ReadF(base, r + 0x10), c = ReadF(base, r + 0xC), d = ReadF(base, r + 0x14);
    const float size = a - b >= 0.0f ? a : b, distance = c - d >= 0.0f ? d : c;
    const float near_part = 10000.0f - distance, size_part = size * 5000.0f;
    const uint32_t shown = Read32(base, r + 4);
    last = shown ? Read64(base, shown) : 0;
    const double shown_time = std::bit_cast<double>(last), since = time - shown_time;
    const float recent = 10000.0f - float(since * since);
    float score = (recent >= 0.0f ? recent : 0.0f) + (high == now ? 1.0f : 0.0f);
    score += flags & 0x02000000u ? 20000.0f : 0.0f;
    score += flags & 0x04000000u ? 1.0f : 0.0f;
    score += unseen ? 10000.0f : 0.0f;
    score += size_part >= 0.0f ? size_part : 0.0f;
    score += near_part >= 0.0f ? near_part : 0.0f;
    if (stamp && score > 1.0f && shown_time > -double(kFar)) {
      last = time_bits;
      if (shown) {
        Write64(base, shown, time_bits);
        rex::memory::MarkStoreCardsAt(base, shown, 8);
      }
    }
    const uint8_t low8 = uint8_t(low), high8 = uint8_t(high);
    const uint8_t want = !keep && !(score > 1.0f) ? uint8_t(other) : high8;

    // Bytes of the mips from the smallest up to each of five sizes.
    uint32_t for_low = 0, for_other = 0, for_all = 0, for_want = 0, for_now = 0;
    for (int32_t m = mips - high8; m < mips; ++m) {
      const uint32_t bytes = Read32(base, r + 0x24 + uint32_t(m) * 4);
      for_all += bytes;
      if (m >= mips - low8) for_low += bytes;
      if (m >= mips - other) for_other += bytes;
      if (m >= mips - want) for_want += bytes;
      if (m >= mips - now) for_now += bytes;
    }
    const uint32_t out = entries + n * 32;
    Write32(base, out, texture);
    WriteF(base, out + 4, score);
    base[out + 8] = low8;
    base[out + 9] = uint8_t(other);
    base[out + 0xA] = high8;
    base[out + 0xB] = want;
    Write32(base, out + 0xC, for_low);
    Write32(base, out + 0x10, for_other);
    Write32(base, out + 0x14, for_all);
    Write32(base, out + 0x18, for_want);
    Write32(base, order + n * 4, first + n);
    sum[0] += for_low;
    sum[1] += for_other;
    sum[2] += for_all;
    sum[3] += for_want;
    sum[4] += uint32_t(rex::ppc::fctiwz(double(1.0f - score >= 0.0f ? float(for_low) : float(for_want))));
    if (int32_t(Read32(base, r + 0x1C)) > 0) {
      ++sum[5];
      sum[6] += for_now;
    }
    WriteF(base, r + 0x10, 0.0f);
    WriteF(base, r + 0x14, kFar);
    ++n;
  }
  for (uint32_t i = 0; i < 7; ++i) Write32(base, results + i * 4, sum[i]);
  Write32(base, results + 0x1C, n);
  if (n) Write64(base, kLastTime, last);
  rex::memory::MarkStoreCardsAt(base, records, count * kRecord);
  rex::memory::MarkStoreCardsAt(base, entries, n * 32);
  rex::memory::MarkStoreCardsAt(base, order, n * 4);
  return n;
}

bool Table(const uint8_t* base, uint32_t& records, uint32_t& count) {
  records = Read32(base, kRecords);
  count = Read32(base, kRecords + 4);
  if (count && count < 0x10000 && Plain(records, count * kRecord)) return true;
  static bool told = false;
  if (count && !told) {
    told = true;
    REXLOG_WARN("[texture-update] left to the game: {} records at {:08X}", count, records);
  }
  return false;
}

float Seconds(PPCContext& ctx, uint8_t* base) {
  const PPCContext saved = ctx;
  ctx.r1.u32 -= 0x100;
  const uint32_t at = ctx.r1.u32 + 0x50;
  ctx.r3.u64 = at;
  __imp__sub_831475E0(ctx, base);
  const double ticks = double(int64_t(Read64(base, at)));
  ctx = saved;
  return float(__builtin_fma(ticks, ReadD(base, kTickSeconds), -ReadD(base, kTimeStart)));
}

struct Saved {
  uint32_t at;
  std::vector<uint8_t> bytes;
  Saved(const uint8_t* base, uint32_t a, uint32_t n) : at(a), bytes(base + a, base + a + n) {}
  void Back(uint8_t* base) const { std::memcpy(base + at, bytes.data(), bytes.size()); }
};

void Compare(const uint8_t* base, const Saved& ours, const char* what, uint32_t step) {
  const uint8_t* game = base + ours.at;
  for (size_t i = 0; i < ours.bytes.size(); i += step) {
    const size_t n = ours.bytes.size() - i < step ? ours.bytes.size() - i : step;
    if (!std::memcmp(ours.bytes.data() + i, game + i, n)) continue;
    ++t_times.different;
    if (t_shown++ >= 40) continue;
    size_t k = i;
    while (ours.bytes[k] == game[k]) ++k;
    k = i + ((k - i) & ~size_t(3));
    REXLOG_WARN("[texture-update] DIFFERENT {} {} +{:X}: ours {:08X}, game {:08X}", what, i / step, k - i,
                Read32(ours.bytes.data(), uint32_t(k)), Read32(game, uint32_t(k)));
  }
}

void CheckWalk(PPCContext& ctx, uint8_t* base, uint32_t records, uint32_t count) {
  const float now = Seconds(ctx, base);
  const Saved start(base, records, count * kRecord);
  const auto t0 = Clock::now();
  Walk(base, records, count, now);
  const auto t1 = Clock::now();
  const Saved ours(base, records, count * kRecord);
  start.Back(base);
  const auto t2 = Clock::now();
  __imp__sub_82AE4BE0(ctx, base);
  t_times.game_walk += Ns(t2, Clock::now());
  t_times.our_walk += Ns(t0, t1);
  Compare(base, ours, "record", kRecord);
}

// The four jobs, here: ours, or the game's code for one job (check).
void Jobs(PPCContext& ctx, uint8_t* base, uint32_t records, bool ours) {
  for (uint32_t j = 0; j < kJobCount; ++j) {
    const uint32_t job = kJobs + j * kJob, count = Read32(base, job + 0x24);
    if (!count) continue;
    const uint32_t from = records + Read32(base, job + 0x20) * kRecord;
    if (ours) {
      t_times.streamed += Job(base, job, from, count, job + 0x40);
    } else {
      ctx.r3.u64 = job;
      ctx.r4.u64 = from;
      ctx.r5.u64 = count;
      ctx.r6.u64 = job + 0x40;
      __imp__sub_82450E38(ctx, base);
    }
  }
}

// The render thread stamps the resources' times all the while (sub_82921FC8), so both runs get a copy of them: on the
// guest stack below this frame, one double a record.
void CheckJobs(PPCContext& ctx, uint8_t* base, uint32_t records, uint32_t count) {
  if (count > 4000) {
    ++t_times.declined;
    return Jobs(ctx, base, records, false);
  }
  const PPCContext saved = ctx;
  const uint32_t copies = (ctx.r1.u32 - count * 8 - 0x400) & ~0xFu;
  ctx.r1.u64 = copies - 0x200;
  std::vector<uint32_t> real(count);
  for (uint32_t i = 0; i < count; ++i) {
    real[i] = Read32(base, records + i * kRecord + 4);
    if (!real[i]) continue;
    std::memcpy(base + copies + i * 8, base + real[i], 8);
    Write32(base, records + i * kRecord + 4, copies + i * 8);
  }
  const Saved copied(base, copies, count * 8);
  std::vector<Saved> start;
  start.emplace_back(base, records, count * kRecord);
  start.emplace_back(base, Read32(base, kEntries), count * 32);
  start.emplace_back(base, Read32(base, kOrder), count * 4);
  start.emplace_back(base, kJobs, kJobCount * kJob);
  start.emplace_back(base, kLastTime, 8);
  start.emplace_back(base, copies, count * 8);
  const auto t0 = Clock::now();
  Jobs(ctx, base, records, true);
  const auto t1 = Clock::now();
  std::vector<Saved> ours;
  for (const Saved& s : start) ours.emplace_back(base, s.at, uint32_t(s.bytes.size()));
  for (const Saved& s : start) s.Back(base);
  const auto t2 = Clock::now();
  Jobs(ctx, base, records, false);
  t_times.game_jobs += Ns(t2, Clock::now());
  t_times.our_jobs += Ns(t0, t1);
  static const char* const kNames[] = {"record after the job", "entry", "order", "job", "last time", "resource time"};
  static const uint32_t kSteps[] = {kRecord, 32, 4, kJob, 8, 8};
  for (size_t i = 0; i < ours.size(); ++i)
    Compare(base, ours[i], kNames[i], kSteps[i]);
  // The stamps the game's code made go to the real resources.
  for (uint32_t i = 0; i < count; ++i) {
    if (!real[i]) continue;
    Write32(base, records + i * kRecord + 4, real[i]);
    if (std::memcmp(base + copies + i * 8, copied.bytes.data() + i * 8, 8)) {
      std::memcpy(base + real[i], base + copies + i * 8, 8);
      ++t_times.stamped;
    }
  }
  ctx = saved;
}

void Report() {
  const auto now = Clock::now();
  if (t_since == Clock::time_point{}) t_since = now;
  if (now - t_since < std::chrono::seconds(10)) return;
  t_since = now;
  const Times& t = t_times;
  const double n = t.updates ? double(t.updates) * 1e3 : 1e3;
  REXLOG_INFO(
      "[texture-update] {}: {} updates, {} textures, {} streamed; us an update: whole {:.0f}, walk {:.0f}, jobs {:.0f}; check: "
      "{} different, {} declined, {} stamped, walk ours {:.0f} game {:.0f}, jobs ours {:.0f} game {:.0f}",
      On() ? "ours" : "game", t.updates, t.updates ? t.records / t.updates : 0, t.updates ? t.streamed / t.updates : 0, t.whole / n,
      t.walk / n, t.jobs / n, t.different, t.declined, t.stamped, t.our_walk / n, t.game_walk / n, t.our_jobs / n, t.game_jobs / n);
  t_times = Times{};
}

}  // namespace

REX_HOOK_RAW(sub_82AE53D0) {
  Me3AbNoteThread(Me3AbThread::kGame);
  if (!REXCVAR_GET(me3_texture_update_times) && !REXCVAR_GET(me3_texture_update_check)) return __imp__sub_82AE53D0(ctx, base);
  const uint64_t before = t_times.updates;
  const auto start = Clock::now();
  __imp__sub_82AE53D0(ctx, base);
  if (t_times.updates != before) t_times.whole += Ns(start, Clock::now());
  Report();
}

REX_HOOK_RAW(sub_82AE4BE0) {
  const bool check = REXCVAR_GET(me3_texture_update_check), times = REXCVAR_GET(me3_texture_update_times);
  const auto start = check || times ? Clock::now() : Clock::time_point{};
  uint32_t records, count;
  const bool good = Table(base, records, count);
  if (check || times) {
    ++t_times.updates;
    t_times.records += count;
    t_times.declined += !good;
  }
  ctx.fpscr.disableFlushMode();
  if (good && check) {
    CheckWalk(ctx, base, records, count);
  } else if (good && On()) {
    Walk(base, records, count, Seconds(ctx, base));
    rex::memory::MarkStoreCardsAt(base, records, count * kRecord);
  } else {
    __imp__sub_82AE4BE0(ctx, base);
  }
  if (check || times) t_times.walk += Ns(start, Clock::now());
}

REX_HOOK_RAW(sub_82AEC530) {
  const bool check = REXCVAR_GET(me3_texture_update_check);
  if (check || REXCVAR_GET(me3_texture_update_times)) t_launch = Clock::now();
  uint32_t records, count;
  if (!Table(base, records, count) || !(check || On())) return __imp__sub_82AEC530(ctx, base);
  // The game's function makes room for the results; with empty jobs it starts none.
  uint32_t counts[kJobCount];
  for (uint32_t j = 0; j < kJobCount; ++j) {
    counts[j] = Read32(base, kJobs + j * kJob + 0x24);
    Write32(base, kJobs + j * kJob + 0x24, 0);
  }
  __imp__sub_82AEC530(ctx, base);
  const uint32_t entries = Read32(base, kEntries), order = Read32(base, kOrder);
  for (uint32_t j = 0; j < kJobCount; ++j) {
    const uint32_t job = kJobs + j * kJob;
    Write32(base, job + 0x24, counts[j]);
    Write32(base, job + 0x6C, 0);  // no job to wait for
    if (!counts[j]) continue;
    const uint32_t first = Read32(base, job + 0x20);
    Write32(base, job + 8, entries + first * 32);
    Write32(base, job + 0xC, order + first * 4);
    Write32(base, job + 0x60, entries + first * 32);
    Write32(base, job + 0x64, order + first * 4);
  }
  ctx.fpscr.disableFlushMode();
  if (check) return CheckJobs(ctx, base, records, count);
  Jobs(ctx, base, records, true);
}

// The second wait of an update ends the jobs' time.
REX_HOOK_RAW(sub_82AEC428) {
  __imp__sub_82AEC428(ctx, base);
  if (t_launch == Clock::time_point{}) return;
  t_times.jobs += Ns(t_launch, Clock::now());
  t_launch = {};
}
