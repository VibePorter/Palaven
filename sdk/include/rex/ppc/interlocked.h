// ME3 (2026-12-14, ultimate base game-code idea 207 / 253): the 360 compiler's interlocked loops (lwarx; addi; stwcx.;
// bne-) as one pair of exclusives. tools/interlocked.py writes REX_INTERLOCKED_ADD / _SET in their place; the old
// statements stay twice: behind the run-time switch (g_rex_interlocked_off, cvar me3_interlocked, in-run A/B 193) and
// behind #else for the PC.
//
// The generator's form reads the word (a plain load that brings the line in shared), swaps, adds, and gives both values to
// a compare-and-swap: a second, exclusive load, a compare, a store that needs the line again, now to be written, with
// release order (ME3's REX_GUEST_CAS is seq_cst: ldaxr / stlxr). Here the line is asked for once, to be written
// (prfm pstl1keep), and the sum is made between the exclusive load and the exclusive store. On B41's profile the
// D3D resource AddRef / Release (sub_82E80680 / sub_82E806F8, 1.4 % of the UE3 render thread) spent about 60 % of their
// samples on that pre-load and the ldaxr / stlxr pair.
//
// Order: the guest's lwarx / stwcx. order nothing; its lwsync / sync / eieio are translated to std::atomic_thread_fence
// (all 281 of them in ME3's tree, 2026-12-14), and ME3 has no isync. So no release on the store is the guest's semantics.
// ME3 keeps acquire on the load (REX_GUEST_CAS_ORDER below) as a margin.
//
// The result is that of a turn of the old loop that got through: the word, the register with the sum, `reserved` with the
// word as it was. The PC keeps the old form (its lock prefix does all this), and so do builds with
// REX_INTERLOCKED_OFF / REX_GUEST_CAS_LEGACY.
#pragma once

#include <cstdint>

// g_rex_interlocked_off (app/src/cpu/sa2_codegen_checks.cpp): 1 = every rewritten site runs its old statements.
extern "C" unsigned char g_rex_interlocked_off;

#if defined(__aarch64__) && !defined(REX_GUEST_CAS_LEGACY) && !defined(REX_GUEST_CAS_SEQ_CST) && !defined(REX_NX_CENSUS_ON) && \
    !defined(REX_INTERLOCKED_OFF)
#define REX_INTERLOCKED 1

#ifndef REX_GUEST_CAS_ORDER
#define REX_GUEST_CAS_ORDER __ATOMIC_ACQUIRE  // ME3: ldaxr on the load, a plain stxr
#endif

namespace rex::ppc {

// Both values out of the loop that makes them: the word before (its 32 bits in host order, the rest zero) and the sum (all
// 64 bits, as addi / add give it). Sub: a constant below zero as a subtraction, so that it fits into the instruction.
struct InterlockedPair {
  uint64_t before, sum;
};
#define REX_IL_ASM_(LOAD, OP)                                                                                           \
  __asm__ __volatile__("prfm pstl1keep, %4\n1:\t" LOAD " %w0, %4\n\trev %w0, %w0\n\t" OP " %x1, %x0, %x5\n\trev %w2, %w1\n\t" \
                       "stxr %w3, %w2, %4\n\tcbnz %w3, 1b"                                                               \
                       : "=&r"(out.before), "=&r"(out.sum), "=&r"(stored), "=&r"(failed), "+Q"(*p)                       \
                       : "rI"(k))
template <bool kAcquire, bool kSub>
[[gnu::always_inline]] inline InterlockedPair InterlockedAddBoth(uint32_t* p, uint64_t k) {
  InterlockedPair out;
  uint32_t stored, failed;
  if constexpr (kAcquire && kSub) REX_IL_ASM_("ldaxr", "sub");
  else if constexpr (kAcquire) REX_IL_ASM_("ldaxr", "add");
  else if constexpr (kSub) REX_IL_ASM_("ldxr", "sub");
  else REX_IL_ASM_("ldxr", "add");
  return out;
}
#undef REX_IL_ASM_
// The word before, as it lies in memory; `to` (as it shall lie in memory) is stored.
template <bool kAcquire>
[[gnu::always_inline]] inline uint32_t InterlockedSet(uint32_t* p, uint32_t to) {
  uint32_t old, failed;
  if constexpr (kAcquire)
    __asm__ __volatile__("prfm pstl1keep, %2\n1:\tldaxr %w0, %2\n\tstxr %w1, %w3, %2\n\tcbnz %w1, 1b" : "=&r"(old), "=&r"(failed), "+Q"(*p) : "r"(to));
  else
    __asm__ __volatile__("prfm pstl1keep, %2\n1:\tldxr %w0, %2\n\tstxr %w1, %w3, %2\n\tcbnz %w1, 1b" : "=&r"(old), "=&r"(failed), "+Q"(*p) : "r"(to));
  return old;
}

}  // namespace rex::ppc

#define REX_INTERLOCKED_ACQUIRE_ (REX_GUEST_CAS_ORDER != __ATOMIC_RELAXED)
// T: the register that gets the word as it was, S: the one that gets the sum (T itself, mostly), RES: `reserved`,
// K: a constant, or another register's 64 bits; CARD: the store's mark (REX_CARD or (void)).
#define REX_INTERLOCKED_ADD(T, S, RES, EA, K, CARD)                                                                     \
  do {                                                                                                                  \
    const uint32_t rex_il_ea_ = (EA);                                                                                   \
    const int64_t rex_il_k_ = (int64_t)(K);                                                                             \
    uint32_t* const rex_il_p_ = reinterpret_cast<uint32_t*>(REX_RAW_ADDR(rex_il_ea_));                                  \
    CARD(rex_il_ea_);                                                                                                   \
    const rex::ppc::InterlockedPair rex_il_o_ =                                                                         \
        __builtin_constant_p(rex_il_k_) && rex_il_k_ < 0                                                                \
            ? rex::ppc::InterlockedAddBoth<REX_INTERLOCKED_ACQUIRE_, true>(rex_il_p_, (uint64_t)-rex_il_k_)             \
            : rex::ppc::InterlockedAddBoth<REX_INTERLOCKED_ACQUIRE_, false>(rex_il_p_, (uint64_t)rex_il_k_);            \
    (RES).u32 = __builtin_bswap32((uint32_t)rex_il_o_.before);                                                          \
    (T).u64 = rex_il_o_.before;                                                                                         \
    (S).u64 = rex_il_o_.sum;                                                                                            \
  } while (0)
// T: the register that gets the word as it was, V: what is stored (the register's low 32 bits).
#define REX_INTERLOCKED_SET(T, RES, EA, V, CARD)                                                                        \
  do {                                                                                                                  \
    const uint32_t rex_il_ea_ = (EA);                                                                                   \
    uint32_t* const rex_il_p_ = reinterpret_cast<uint32_t*>(REX_RAW_ADDR(rex_il_ea_));                                  \
    CARD(rex_il_ea_);                                                                                                   \
    (RES).u32 = rex::ppc::InterlockedSet<REX_INTERLOCKED_ACQUIRE_>(rex_il_p_, __builtin_bswap32((uint32_t)(V)));        \
    (T).u64 = __builtin_bswap32((RES).u32);                                                                             \
  } while (0)
// In front of any other lwarx loop: its line, to be written (only while the rewrite is on, so the A/B's off half is clean).
#define REX_INTERLOCKED_SOON(EA)                                                                                        \
  do {                                                                                                                  \
    if (!g_rex_interlocked_off)                                                                                         \
      __asm__ __volatile__("prfm pstl1keep, %0" : : "Q"(*reinterpret_cast<const uint32_t*>(REX_RAW_ADDR(EA))));       \
  } while (0)
#endif
#if !defined(REX_INTERLOCKED_SOON)
#define REX_INTERLOCKED_SOON(EA) ((void)0)
#endif
