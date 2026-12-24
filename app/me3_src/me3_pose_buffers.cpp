// Mass Effect 3 - the memory of a pose job is kept, not allocated and freed for each pose (2026-12-24, me3_pose_buffers, A/B 283).
//
// The game thread hands ~14 poses a frame to the job threads. For each it takes six blocks from the game's allocator (behind
// one lock for all threads), copies the inputs, and frees the six when the pose is picked up. 64 job slots, 0x110 bytes each:
//   +00 state (0 free, 1 waiting, 3 running, 4 done, 5 failed), +04 animation set, +08 mesh, +0C its +360, +10 job handle,
//   +20 commands, +28 wanted bones, +30 rest pose (0x50 a bone), +38 list, +40 animations (0x30), +48 track maps (0x18),
//   +50 matrix of the set's rotation, +90 / +91 bytes of the set, +92 bones, +A0 the pose (0x20 a bone), +B0 / +E0 root motion
// Here a slot has one block of its own from the same allocator, which grows when it must and is never given back (the first
// free slot is taken, so few slots ever get one). The matrix depends on the set's rotation alone (+7C, three words), so it
// is kept as the game made it; the first pose with a new rotation goes through the game's code.
//   sub_82AE7930  hand over (r3 slot, r4 mesh, r5 wanted bones, r6 bones, r7 inputs)
//   sub_82AE7198  free a finished slot; sub_82AE6AF8  find a free slot, freeing a failed one
// me3_pose_buffers_check fills a spare slot with ours beside every hand-over of the game's and compares what the job reads.
// me3_pose_buffers_times takes turns at random and logs the time of both.
// Notes: work/me3_perf_map/job_threads_1224.md.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

REXCVAR_DEFINE_BOOL(me3_pose_buffers, false, "ME3", "Pose jobs keep their memory instead of allocating it for every pose (A/B 283)");
REXCVAR_DEFINE_BOOL(me3_pose_buffers_check, false, "ME3",
                    "Diagnostic: prepare every pose job with both and compare what the job reads; '[pose-buffers]' logs the differences");
REXCVAR_DEFINE_BOOL(me3_pose_buffers_times, false, "ME3",
                    "Diagnostic: kept and allocated memory take turns at random; '[pose-buffers]' logs the game thread's time of both");

REX_EXTERN(__imp__sub_82AE7930);
REX_EXTERN(__imp__sub_82AE7198);
REX_EXTERN(__imp__sub_82AE6AF8);
REX_EXTERN(sub_824698E8);  // allocate (r3 bytes, r4 alignment, r5 0)
REX_EXTERN(sub_82AE6450);  // the animations' records (r3 to, r4 list, r5 count)
REX_EXTERN(sub_82E51AC0);  // start a job (r3 handle, r4 manager, r5 description, r6 / r7 slot, r8 / r9 0)

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

namespace {

using u8 = uint8_t;
using u32 = uint32_t;
using Clock = std::chrono::steady_clock;

#define R8(a) REX_LOAD_U8(a)
#define R16(a) REX_LOAD_U16(a)
#define R32(a) REX_LOAD_U32(a)
#define W32(a, v) REX_STORE_U32(a, v)     // the guest stack
#define W32C(a, v) REX_STORE_U32_C(a, v)  // anything else

constexpr u32 kPoses = 0x83AFC9E8u;      // the pose manager: +3C the 64 slots
constexpr u32 kManager = 0x83AFB400u;    // the job manager: +20 description of a pose job (8 words), +80 its queue
constexpr u32 kRestAtom = 0x83B152D0u;   // rotation and position of nothing, 32 bytes
constexpr u32 kAllocator = 0x83AE110Cu;  // its function +0C frees (r3 allocator, r4 block, r5 0)
constexpr u32 kSlot = 0x110, kSlots = 64;

struct Block {
  u32 at = 0, size = 0;
  bool used = false;  // the slot's six pointers are into this block
};
Block g_blocks[kSlots + 1];  // the last: the check's spare slot
struct Matrix {
  u32 rotation[3];
  u8 rows[64];
};
Matrix g_matrices[32];
u32 g_known = 0, g_next = 0;

struct Counts {
  uint64_t handed = 0, first = 0, other = 0, compared = 0, different = 0, grown = 0;
  struct {
    uint64_t calls = 0, ns = 0, frees = 0, free_ns = 0;
  } sides[2];  // the game's, ours
};
Counts g_counts;
Clock::time_point g_told;

void Call(PPCContext& __restrict ctx, u8* base, u32 target) { REX_CALL_INDIRECT_FUNC(target); }

u32 Slots(const u8* base) {
  const u32 poses = R32(kPoses);
  return poses ? R32(poses + 0x3C) : 0;
}
int Index(const u8* base, u32 slot) {
  const u32 slots = Slots(base);
  if (!slots || slot < slots || (slot - slots) % kSlot || (slot - slots) / kSlot >= kSlots) return -1;
  return int((slot - slots) / kSlot);
}

const Matrix* Find(const u8* base, u32 set) {
  const u32 a = R32(set + 124), b = R32(set + 128), c = R32(set + 132);
  for (u32 i = 0; i < g_known; ++i)
    if (g_matrices[i].rotation[0] == a && g_matrices[i].rotation[1] == b && g_matrices[i].rotation[2] == c) return &g_matrices[i];
  return nullptr;
}
void Keep(const u8* base, u32 set, u32 slot) {
  Matrix& m = g_matrices[g_next++ % 32];
  g_known = g_next < 32 ? g_next : 32;
  for (u32 i = 0; i < 3; ++i) m.rotation[i] = R32(set + 124 + 4 * i);
  std::memcpy(m.rows, REX_RAW_ADDR(slot + 0x50), 64);
}

void Copy(u8* base, u32 to, u32 from, u32 size) {
  std::memcpy(REX_RAW_ADDR(to), REX_RAW_ADDR(from), size);
  for (u32 page = to & ~4095u; page < to + size; page += 4096) REX_CARD(page);
}

// Everything of the slot but the job's handle. False: nothing was written, the game's code must run.
bool Fill(PPCContext& __restrict ctx, u8* base, u32 slot, Block& block, u32 mesh, u32 wanted, u32 bones, u32 in, u32 stack) {
  const u32 set = R32(mesh + 512);
  const u32 commands = R32(in + 24), rest = R32(set + 140), anims = R32(in + 36), maps = R32(in + 48), n_wanted = R32(wanted + 4);
  for (const u32 n : {commands, rest, anims, maps, n_wanted, bones})
    if (n > 0xFFFFu) return false;
  const Matrix* const matrix = Find(base, set);
  if (!matrix) return false;
  const auto round = [](u32 n) { return (n + 15) & ~15u; };
  // The pose first, on cache lines of its own: a job thread writes it.
  const u32 at_commands = (bones * 32 + 127) & ~127u, at_wanted = at_commands + round(commands), at_maps = at_wanted + round(n_wanted);
  const u32 at_anims = at_maps + round(maps * 0x18), at_rest = at_anims + anims * 0x30, size = at_rest + rest * 0x50;
  const u32 caller = ctx.r1.u32, sp = (caller - stack) & ~0xFu;
  if (size > block.size) {
    const u32 want = (size + size / 4 + 4095) & ~4095u;
    W32(sp, caller);
    ctx.r1.u64 = sp;
    ctx.r3.u64 = want + 128;
    ctx.r4.u64 = 8;
    ctx.r5.u64 = 0;
    sub_824698E8(ctx, base);
    const u32 fresh = ctx.r3.u32;
    if (fresh && block.at) {
      const u32 allocator = R32(kAllocator);
      ctx.r3.u64 = allocator;
      ctx.r4.u64 = R32(block.at - 4);
      ctx.r5.u64 = 0;
      Call(ctx, base, R32(R32(allocator) + 12));
    }
    ctx.r1.u64 = caller;
    if (!fresh) return false;
    block.at = (fresh + 4 + 127) & ~127u;  // the word before it: what the allocator gave
    block.size = want;
    W32C(block.at - 4, fresh);
    ++g_counts.grown;
  }
  const u32 at = block.at;
  W32C(slot + 0x04, set);
  W32C(slot + 0x08, mesh);
  W32C(slot + 0x0C, R32(mesh + 864));
  const auto piece = [&](u32 field, u32 offset, u32 count) {
    W32C(slot + field, count ? at + offset : 0);
    REX_STORE_U16_C(slot + field + 4, count);
  };
  piece(0x20, at_commands, commands);
  Copy(base, at + at_commands, R32(in + 20), commands);
  piece(0x30, at_rest, rest);
  Copy(base, at + at_rest, R32(set + 136), rest * 0x50);
  W32C(slot + 0x38, R32(set + 236));
  REX_STORE_U16_C(slot + 0x3C, R32(set + 240));
  REX_STORE_U8_C(slot + 0x90, R8(set + 248));
  REX_STORE_U8_C(slot + 0x91, R8(set + 249));
  std::memcpy(REX_RAW_ADDR(slot + 0x50), matrix->rows, 64);
  piece(0x40, at_anims, anims);
  if (anims) {
    ctx.r3.u64 = at + at_anims;
    ctx.r4.u64 = R32(in + 32);
    ctx.r5.u64 = anims;
    sub_82AE6450(ctx, base);
  }
  piece(0x48, at_maps, maps);
  for (u32 i = 0, list = R32(in + 44); i < maps; ++i) {
    const u32 from = R32(list + 4 * i), to = at + at_maps + 0x18 * i;
    W32C(to, R32(from + 8));
    W32C(to + 4, R32(from + 12));
    W32C(to + 8, R32(from + 20));
    W32C(to + 12, R32(from + 24));
    W32C(to + 16, R32(from + 32));
    W32C(to + 20, R32(from + 36));
  }
  piece(0x28, at_wanted, n_wanted);
  Copy(base, at + at_wanted, R32(wanted), n_wanted);
  REX_STORE_U16_C(slot + 0x92, bones);
  W32C(slot + 0xA0, bones ? at : 0);
  W32C(slot + 0xA4, 0);
  REX_STORE_U16_C(slot + 0x94, 0);
  REX_STORE_U16_C(slot + 0xA8, 0);
  Copy(base, slot + 0xB0, kRestAtom, 32);
  W32C(slot + 0xD0, 0);
  Copy(base, slot + 0xE0, kRestAtom, 32);
  W32C(slot + 0x100, 0);
  return true;
}

// The rest of sub_82AE7930: hand the slot to the job threads.
void Start(PPCContext& __restrict ctx, u8* base, u32 slot) {
  const u32 caller = ctx.r1.u32, sp = (caller - 0x140u) & ~0xFu, handle = sp + 80, description = sp + 208, manager = R32(kManager);
  W32(sp, caller);
  ctx.r1.u64 = sp;
  W32C(slot, 1);
  for (u32 i = 0; i < 32; i += 4) W32(description + i, R32(manager + 32 + i));
  ctx.r3.u64 = handle;
  ctx.r4.u64 = manager + 128;
  ctx.r5.u64 = description;
  ctx.r6.u64 = slot;
  ctx.r7.u64 = slot;
  ctx.r8.u64 = 0;
  ctx.r9.u64 = 0;
  sub_82E51AC0(ctx, base);
  for (u32 i = 0; i < 12; i += 4) W32C(slot + 16 + i, R32(handle + i));
  ctx.r1.u64 = caller;
}

// sub_82AE7198.
void Free(PPCContext& __restrict ctx, u8* base, u32 slot) {
  const u32 state = R32(slot);
  if (state != 4 && state != 5) return;
  const int i = Index(base, slot);
  const bool ours = i >= 0 && g_blocks[i].used, times = REXCVAR_GET(me3_pose_buffers_times);
  const auto start = times ? Clock::now() : Clock::time_point{};
  if (ours) {
    g_blocks[i].used = false;
    std::memset(REX_RAW_ADDR(slot), 0, kSlot);
    REX_CARD(slot);
    REX_CARD(slot + kSlot - 1);
  } else {
    ctx.r3.u64 = slot;
    __imp__sub_82AE7198(ctx, base);
  }
  if (times) {
    ++g_counts.sides[ours].frees;
    g_counts.sides[ours].free_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
  }
}

void Report() {
  const auto now = Clock::now();
  if (g_told == Clock::time_point{}) g_told = now;
  if (now - g_told < std::chrono::seconds(10)) return;
  g_told = now;
  const auto each = [](uint64_t ns, uint64_t n) { return n ? double(ns) / double(n) : 0.0; };
  const auto &theirs = g_counts.sides[0], &ours = g_counts.sides[1];
  u32 blocks = 0, bytes = 0;
  for (const Block& b : g_blocks) blocks += b.at != 0, bytes += b.size;
  REXLOG_INFO("[pose-buffers] {} poses handed over, {} with a new rotation, {} left to the game; ns each, hand over / free: ours {:.0f} / {:.0f} "
              "({}), the game's {:.0f} / {:.0f} ({}); {} compared, {} different; {} blocks, {} KB, grown {} times, {} rotations",
              g_counts.handed, g_counts.first, g_counts.other, each(ours.ns, ours.calls), each(ours.free_ns, ours.frees), ours.calls,
              each(theirs.ns, theirs.calls), each(theirs.free_ns, theirs.frees), theirs.calls, g_counts.compared, g_counts.different, blocks,
              bytes >> 10, g_counts.grown, g_known);
  g_counts = Counts{};
}

// What a job reads of its slot, ours in the spare one against the game's.
void Compare(PPCContext& __restrict ctx, u8* base, u32 slot, u32 mesh, u32 wanted, u32 bones, u32 in) {
  static u32 spare = 0;
  Block& block = g_blocks[kSlots];
  if (!spare) {
    const u32 caller = ctx.r1.u32, sp = caller - 0x400u;
    W32(sp, caller);
    ctx.r1.u64 = sp;
    ctx.r3.u64 = kSlot + 16;
    ctx.r4.u64 = 8;
    ctx.r5.u64 = 0;
    sub_824698E8(ctx, base);
    ctx.r1.u64 = caller;
    spare = (ctx.r3.u32 + 15) & ~15u;
  }
  std::memset(REX_RAW_ADDR(spare), 0, kSlot);
  if (!Fill(ctx, base, spare, block, mesh, wanted, bones, in, 0x400)) return;
  ++g_counts.compared;
  u32 wrong = 0;
  const auto same = [&](u32 a, u32 b, u32 size, u32 bit) {
    if (std::memcmp(REX_RAW_ADDR(a), REX_RAW_ADDR(b), size)) wrong |= bit;
  };
  same(spare + 4, slot + 4, 12, 1);
  for (const u32 field : {0x24u, 0x2Cu, 0x34u, 0x3Cu, 0x44u, 0x4Cu, 0x92u})
    if (R16(spare + field) != R16(slot + field)) wrong |= 2;
  same(spare + 0x38, slot + 0x38, 4, 4);
  same(spare + 0x50, slot + 0x50, 0x42, 8);
  const auto list = [&](u32 field, u32 item, u32 bit) { same(R32(spare + field), R32(slot + field), R16(slot + field + 4) * item, bit); };
  list(0x20, 1, 16);
  list(0x28, 1, 32);
  list(0x30, 0x50, 64);
  list(0x48, 0x18, 128);
  for (u32 i = 0, a = R32(spare + 0x40), b = R32(slot + 0x40); i < R16(slot + 0x44); ++i, a += 0x30, b += 0x30) {
    same(a, b, 0x2B, 256);  // +2B is never written, and of the flags the top three bits alone
    if ((R32(a + 0x2C) ^ R32(b + 0x2C)) & 0xE0000000u) wrong |= 256;
  }
  if (!wrong) return;
  if (g_counts.different++ < 4) REXLOG_WARN("[pose-buffers] DIFFERENT: parts {:X}; {} bones", wrong, bones);
}

}  // namespace

REX_HOOK_RAW(sub_82AE7930) {
  const u32 slot = ctx.r3.u32, mesh = ctx.r4.u32, wanted = ctx.r5.u32, bones = ctx.r6.u32, in = ctx.r7.u32, set = R32(mesh + 512);
  const bool check = REXCVAR_GET(me3_pose_buffers_check), times = REXCVAR_GET(me3_pose_buffers_times);
  static u32 turn = 1;
  if (times) turn ^= turn << 13, turn ^= turn >> 17, turn ^= turn << 5;
  const bool on = times ? turn >> 31 : !check && REXCVAR_GET(me3_pose_buffers) && banjo::renut_gpu::Me3AbTargetOn(283);
  const auto start = times ? Clock::now() : Clock::time_point{};
  bool ours = false;
  if (on)
    if (const int i = Index(base, slot); i >= 0 && Fill(ctx, base, slot, g_blocks[i], mesh, wanted, bones, in, 0x140)) {
      g_blocks[i].used = ours = true;
      Start(ctx, base, slot);
    }
  if (!ours) {
    ctx.r3.u64 = slot;
    ctx.r4.u64 = mesh;
    ctx.r5.u64 = wanted;
    ctx.r6.u64 = bones;
    ctx.r7.u64 = in;
    __imp__sub_82AE7930(ctx, base);
  }
  if (times) {
    ++g_counts.sides[ours].calls;
    g_counts.sides[ours].ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
  }
  ++g_counts.handed;
  if (!ours && (on || check)) {
    if (!Find(base, set)) {
      Keep(base, set, slot);
      ++g_counts.first;
    } else if (on) {
      ++g_counts.other;
    }
  }
  if (check) Compare(ctx, base, slot, mesh, wanted, bones, in);
  if (check || times) Report();
}

REX_HOOK_RAW(sub_82AE7198) { Free(ctx, base, ctx.r3.u32); }

// The first slot that is free, or failed and then freed.
REX_HOOK_RAW(sub_82AE6AF8) {
  const u32 slots = R32(ctx.r3.u32 + 0x3C);
  for (u32 i = 0; i < kSlots; ++i) {
    const u32 slot = slots + i * kSlot, state = R32(slot);
    if (state && state != 5) continue;
    if (state) Free(ctx, base, slot);
    ctx.r3.u64 = slot;
    return;
  }
  ctx.r3.u64 = 0;
}
