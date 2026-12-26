// Mass Effect 3 - the inner loop of the script interpreter in our own code (2026-12-23, me3_script_native, A/B 260).
//
// UnrealScript is ~5.8 ms of the game thread in a fight, 3.9 ms of it the interpreter itself: ~10,300 instructions a
// frame, each an indirect call to a small recompiled function. ~40 kinds of instruction are 93 % of them. Here those are
// cases of one switch (Exec); the statement loop (sub_8249DCB8) and the call of a script function (sub_8249D7B8) are
// native too. Everything else, and every rare path, goes to the game's own function through its table (Guest).
//
// The hooks replace the composite instructions, so the hundreds of native functions that read their parameters through the
// table come here as well. The interpreter's globals always get the values the original leaves behind.
// me3_script_native = 2 is a check: every expression without side effects runs here, is undone, and runs again in the
// original; result, bytecode position and globals must be the same ([me3-script] lines, "different" must stay 0).
//
// FFrame: +0x14 function, +0x18 object, +0x1C bytecode position, +0x20 locals, +0x24 caller, +0x28 out parameters
// (records: property, address, next). Property: +0x34 class, +0x40 next, +0x44 array size, +0x48 element size, +0x50 flags
// (64 bit), +0x5C offset, +0x80 inner property / bit mask / struct. Function: +0x44 first property, +0x48 size of the
// locals, +0x4C bytecode, +0x80 native code, +0x84 flags, +0x88 native number. Notes: work/me3_perf_map/script_1223.md.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>

#include "me3_byte_loops.h"

REX_EXTERN(sub_82465DA0);
REX_EXTERN(sub_82479150);
REX_EXTERN(sub_8249D5B0);
REX_EXTERN(sub_8249D748);
REX_EXTERN(sub_8249FDE0);
REX_EXTERN(sub_8249FEF8);
REX_EXTERN(sub_8249FF68);
REX_EXTERN(sub_824B1AC0);
REX_EXTERN(sub_824C1D28);
REX_EXTERN(sub_824DC440);
REX_EXTERN(sub_824EF4A0);
REX_EXTERN(sub_824EF938);
REX_EXTERN(sub_82853598);
REX_EXTERN(__imp__sub_824873B8);
REX_EXTERN(__imp__sub_82489158);
REX_EXTERN(__imp__sub_8248B6C0);
REX_EXTERN(sub_8248A970);  // with me3_offline_menu.cpp's hooks
REX_EXTERN(sub_8248B668);

REXCVAR_DEFINE_BOOL(me3_script_menu_hooks, true, "ME3",
                    "me3_script_native: the calls and the 'true' of the main menu's own scripts go through the hooks of "
                    "me3_offline_menu.cpp (480p title scene, hidden Multiplayer entry and EA footer, ticker, Reaper map, "
                    "Communicating sign). Without it they were passed over (B88 to B90). false: as in B90")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_script_function_arg, true, "ME3",
                    "me3_script_native: an object asked whether to leave a call out gets all four arguments, as in the original. Without "
                    "them sub_82D94640 read a left-over number: crash on Eden Prime 2026-12-25. false: as in B88 to B94")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_script_function_arg_log, false, "ME3/Diagnostics",
                    "me3_script_native: log what sub_82D94640 gets as its 4th argument (first 20 calls)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

using s32 = int32_t;

constexpr u32 kProperty = 0x83AE1124, kPropAddr = 0x83AE113C, kPropObject = 0x83AE1140, kFlags = 0x83AE1144;
constexpr u32 kNatives = 0x83A1A9B0, kCasts = 0x83A1A5B0;
constexpr u32 kNull = 0;             // out: only the address is wanted (the globals)
constexpr u32 kVal = 0xFFFFFFFFu;    // out: the caller wants a 32-bit word as the return value, no memory

enum Kind : u8 {
  kOther, kNop, kLocal32, kLocalF, kLocal8, kInst32, kInstF, kInst8, kLocalAny, kInstAny, kOutParm, kBool,
  kZero, kOne, kByte, kByteInt, kConst4, kConstF, kObject, kName, kSelf, kEmpty,
  kJump, kJumpIfNot, kContext, kLet, kStruct, kElement, kLength, kDynCast, kCast, kCallFinal, kCallIndex, kCallVirtual,
  kAnd, kOr, kNot, kLessI, kGreaterI, kLessEqI, kGreaterEqI, kEqI, kNeI, kAndI, kXorI, kOrI, kAddI, kSubI, kEqB, kNeB,
  kLessF, kGreaterF, kLessEqF, kGreaterEqF, kEqF, kNeF, kAddF, kSubF, kMulF, kExtended, kKinds
};

u8 g_kind[0x1000];      // by instruction number
u32 g_op_local = ~0u, g_op_int = ~0u;
bool g_ready = false;
bool g_impure = false;  // the check: something ran that must not run twice
bool g_checking = false;
u32 g_dest = 0, g_dest_old[4];
struct {
  u64 ops, guest, checked, impure, different;
  u32 guest_op[0x1000];
  u32 compared[kKinds];  // instructions of each kind in the compared expressions
} g_stats;
u32 g_pending[kKinds];

#define R8(a) REX_LOAD_U8(a)
#define R16(a) REX_LOAD_U16(a)
#define R32(a) REX_LOAD_U32(a)
#define R64(a) REX_LOAD_U64(a)
#define W32(a, v) REX_STORE_U32(a, v)      // the guest stack and the interpreter's globals
#define W32C(a, v) REX_STORE_U32_C(a, v)   // anything else

#define ARGS PPCContext &__restrict ctx, u8 *base
#define PASS ctx, base

u32 Exec(ARGS, u32 kind, u32 op, u32 st, u32 obj, u32 out);

void Call(ARGS, u32 target) { REX_CALL_INDIRECT_FUNC(target); }

// Room on the guest stack for what a guest function writes to; its own frame starts below.
struct Slot {
  PPCContext& ctx;
  u32 size, at;
  Slot(PPCContext& c, u8* base, u32 bytes = 0x10) : ctx(c), size((bytes + 0x60 + 15) & ~15u) {
    ctx.r1.u32 -= size;
    at = ctx.r1.u32 + 0x60;
    if (bytes <= 0x10) {
      REX_STORE_U64(at, 0);
      REX_STORE_U64(at + 8, 0);
    }
  }
  ~Slot() { ctx.r1.u32 += size; }
};

template <typename F>
u32 CallHandler(ARGS, F&& run, u32 st, u32 obj, u32 out) {
  g_impure = true;
  if (out == kVal) {
    Slot s(ctx, base);
    ctx.r3.u64 = obj;
    ctx.r4.u64 = st;
    ctx.r5.u64 = s.at;
    run();
    return R32(s.at);
  }
  ctx.r3.u64 = obj;
  ctx.r4.u64 = st;
  ctx.r5.u64 = out;
  run();
  return 0;
}

// An instruction this file does not know, by the game's table.
u32 Guest(ARGS, u32 op, u32 st, u32 obj, u32 out) {
  if (g_checking) {
    ++g_stats.guest;
    ++g_stats.guest_op[op & 0xFFF];
  }
  const u32 target = R32(kNatives + 4 * op);
  return CallHandler(PASS, [&] { REX_CALL_INDIRECT_FUNC(target); }, st, obj, out);
}

inline __attribute__((always_inline)) u32 Next(ARGS, u32 st, u32 obj, u32 out) {
  const u32 code = R32(st + 0x1C);
  const u32 op = R8(code);
  W32(st + 0x1C, code + 1);
  return Exec(PASS, g_kind[op], op, st, obj, out);
}
// A statement or a function's parameter: in check mode through the game's table, so that each comes to its hook.
inline void Step(ARGS, u32 st, u32 obj, u32 out) {
  if (me3::g_script_mode.load(std::memory_order_relaxed) == 1) [[likely]] {
    Next(PASS, st, obj, out);
    return;
  }
  const u32 code = R32(st + 0x1C);
  const u32 op = R8(code);
  W32(st + 0x1C, code + 1);
  ctx.r3.u64 = obj;
  ctx.r4.u64 = st;
  ctx.r5.u64 = out;
  Call(PASS, R32(kNatives + 4 * op));
}
// A parameter of an operator: always on the frame's own object.
#define PARAM() Next(PASS, st, R32(st + 0x18), kVal)

inline u32 Put(ARGS, u32 out, u32 v) {
  if (out == kVal) return v;
  W32C(out, v);
  return 0;
}
inline u32 PutByte(ARGS, u32 out, u32 v) {
  if (out == kVal) return v << 24;  // where a byte lies in a word of zeros
  REX_STORE_U8_C(out, u8(v));
  return 0;
}
inline float AsF(u32 v) {
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
inline u32 AsU(float f) {
  u32 v;
  std::memcpy(&v, &f, 4);
  return v;
}
inline void Globals(ARGS, u32 property, u32 object, u32 address) {
  W32(kProperty, property);
  W32(kPropObject, object);
  W32(kPropAddr, address);
  REX_CARD(kProperty);
}

void CopyBytes(ARGS, u32 to, u32 from, u32 n) {
  std::memmove(base + to + REX_PHYS_HOST_OFFSET(to), base + from + REX_PHYS_HOST_OFFSET(from), n);
  for (u32 a = to & ~0xFFFu; n && a <= to + n - 1; a += 0x1000) REX_CARD(a);
}
void ZeroBytes(ARGS, u32 to, u32 n) {
  std::memset(base + to + REX_PHYS_HOST_OFFSET(to), 0, n);
  for (u32 a = to & ~0xFFFu; n && a <= to + n - 1; a += 0x1000) REX_CARD(a);
}

// UProperty::CopyCompleteValue (vtable +0x190) to 'out' (an address, or kVal).
u32 CopyValue(ARGS, u32 property, u32 out, u32 from) {
  const u32 target = R32(R32(property) + 0x190);
  switch (target) {
    case 0x824D3F80:  // int
    case 0x824D5D28:  // object
      if (R32(property + 0x44) != 1) break;
      return Put(PASS, out, R32(from));
    case 0x824D53B8:  // float
      if (R32(property + 0x44) != 1) break;
      return Put(PASS, out, rex::ppc::QuietSingleBits(R32(from)));
    case 0x824D35F8:  // byte
      if (R32(property + 0x44) != 1) break;
      return PutByte(PASS, out, R8(from));
    case 0x824D8090: {  // name
      if (R32(property + 0x44) != 1 || out == kVal) break;
      const u32 a = R32(from);
      W32C(out, a);
      W32C(out + 4, R32(from + 4));
      return 0;
    }
    case 0x824DC410: {  // struct
      if ((R32(property + 0x54) & 0x400000u) || out == kVal) break;
      const u32 n = R32(property + 0x48) * R32(property + 0x44);
      if (n > 16) g_impure = true;
      CopyBytes(PASS, out, from, n);
      return 0;
    }
    default: break;
  }
  g_impure = true;
  const auto run = [&](u32 to) {
    ctx.r3.u64 = property;
    ctx.r4.u64 = to;
    ctx.r5.u64 = from;
    ctx.r6.u64 = ctx.r7.u64 = ctx.r8.u64 = 0;
    Call(PASS, target);
  };
  if (out == kVal) {
    Slot s(ctx, base);
    run(s.at);
    return R32(s.at);
  }
  run(out);
  return 0;
}

// UObject vtable +0xD4 for a property that is replicated (flag 0x20).
inline void NoteChange(ARGS) {
  const u32 object = R32(kPropObject), property = R32(kProperty);
  if (!object || !property || !(R32(property + 0x54) & 0x20u)) return;
  g_impure = true;
  ctx.r3.u64 = object;
  ctx.r4.u64 = property;
  Call(PASS, R32(R32(object) + 0xD4));
}

void ScriptWarning(ARGS, u32 st, u32 text, u32 arg) {
  ctx.r3.u64 = st;
  ctx.r4.u64 = 0x821D8EE9;
  ctx.r5.u64 = text;
  ctx.r6.u64 = arg;
  sub_824B1AC0(ctx, base);
}

// "Accessed None": the rest of sub_8248A688 (from 8248A720) for an object that is null.
void ContextNone(ARGS, u32 st, u32 out) {
  g_impure = true;
  {
    Slot s(ctx, base);
    const u32 p = R32(kProperty);
    if (p) {
      if (R32(p + 4) == 0xFFFFFFFFu) {
        ctx.r3.u64 = s.at;
        ctx.r4.u64 = 0x8220E8B0;
        sub_82465DA0(ctx, base);
      } else {
        ctx.r3.u64 = p + 0x2C;
        ctx.r4.u64 = s.at;
        sub_824EF938(ctx, base);
      }
      ScriptWarning(PASS, st, 0x82217018, R32(s.at + 4) ? R32(s.at) : 0x82218620);
      W32(s.at + 8, 0);
      W32(s.at + 4, 0);
      ctx.r3.u64 = s.at;
      sub_82853598(ctx, base);
    } else {
      ScriptWarning(PASS, st, 0x82217040, 0);
    }
  }
  const u32 debugger = R32(0x83AE9194);
  if (debugger) {
    ctx.r3.u64 = debugger;
    Call(PASS, R32(R32(debugger) + 0x10));
  }
  const u32 code = R32(st + 0x1C);
  const u32 skip = R16(code);
  W32(st + 0x1C, code + 2);
  ctx.r3.u64 = st;
  ctx.r4.u64 = 0;
  sub_8249FF68(ctx, base);
  const u32 size = ctx.r3.u32 & 0xFFFF;
  W32(st + 0x1C, R32(st + 0x1C) + skip);
  Globals(PASS, 0, 0, 0);
  if (out != kVal && out) ZeroBytes(PASS, out, size);
}

// a = b, from the point where the address is known (sub_8248A2C0).
void LetInto(ARGS, u32 st) {
  u32 address = R32(kPropAddr);
  if (!address) {
    g_impure = true;
    ScriptWarning(PASS, st, 0x82216FC8, 0);
    address = 0x83B1F760;
    W32(kPropAddr, address);
    ZeroBytes(PASS, address, 12);
  } else {
    NoteChange(PASS);
    address = R32(kPropAddr);
  }
  const u32 property = R32(kProperty), flags = R32(kFlags);
  if (!(flags & 1)) {
    if (g_checking && !g_impure) {
      g_dest = address;
      for (u32 i = 0; i < 4; ++i) g_dest_old[i] = R32(address + 4 * i);
    }
    Next(PASS, st, R32(st + 0x18), address);
    return;
  }
  // array.length = n
  g_impure = true;
  W32(kFlags, flags & ~1u);
  const u32 n = PARAM();
  const u32 old = R32(address + 4), inner = R32(property + 0x80);
  if (s32(n) > s32(old)) {
    ctx.r3.u64 = address;
    ctx.r4.u64 = n - old;
    ctx.r5.u64 = R32(inner + 0x48);
    sub_8249FEF8(ctx, base);
    if (!inner || !(R32(R32(inner + 0x34) + 0xA8) & 0x100000u) || !R32(R32(inner + 0x80) + 0x88)) return;
    for (u32 i = old; s32(i) < s32(n); ++i) {
      ctx.r3.u64 = inner;
      ctx.r4.u64 = R32(inner + 0x48) * i + R32(address);
      sub_824DC440(ctx, base);
    }
  } else if (s32(n) < s32(old)) {
    for (u32 i = old - 1; s32(i) >= s32(n); --i) {
      ctx.r3.u64 = inner;
      ctx.r4.u64 = R32(inner + 0x48) * i + R32(address);
      Call(PASS, R32(R32(inner) + 0x19C));
    }
    ctx.r3.u64 = address;
    ctx.r4.u64 = n;
    ctx.r5.u64 = R32(address + 4) - n;
    ctx.r6.u64 = R32(inner + 0x48);
    sub_8249FDE0(ctx, base);
  }
}

// Runs one of the game's own handlers whose parameters have been read already: a copy of the frame that points to a few
// bytes of bytecode with the values in them. The real frame is past the instruction by then.
struct Replay {
  PPCContext& ctx;
  Slot s;
  u32 n = 0;
  Replay(PPCContext& c, u8* base, u32 st) : ctx(c), s(c, base, 0x80) {
    std::memcpy(base + s.at, base + st, 0x40);
    W32(s.at + 0x1C, s.at + 0x40);
  }
  void Byte(u8* base, u32 v) {
    REX_STORE_U8(s.at + 0x40 + n, u8(v));
    ++n;
  }
  void Word(u8* base, u32 v) {
    W32(s.at + 0x40 + n, v);
    n += 4;
  }
};

u32 CallScript(ARGS, u32 st, u32 obj, u32 out, u32 function);

// 2026-12-24: the scripts me3_offline_menu.cpp and me3_network_indicator.cpp look for, by the size of their bytecode (the
// hook does the exact match), and the ticker's AddTickerMessage call, by its first parameters. code: after the opcode.
bool MenuCall(u8* base, u32 st, u32 code) {
  static const bool on = REXCVAR_GET(me3_script_menu_hooks);
  if (!on) return false;
  const u32 function = R32(st + 0x14);
  if (!function) return false;
  switch (R32(function + 0x50)) {
    case 0x2B:   // War Assets terminal
    case 0x4E:   // its military score
    case 0x58:   // left monitor opens
    case 0xA5:   // LoadSaveFromCallback
    case 0xAC:   // Communicating
    case 0xEE:   // CloseEANetworking
    case 0x1C5:  // title panel removed
    case 0x1D8:  // MainMenu.SetOnlineState
    case 0x218:  // new game
      return true;
    default:
      return R32(code + 8) == 0x24071220u;
  }
}
// 'true' in RootList's visibility test (Multiplayer entry); the two places' next bytes.
bool MenuTrue(u8* base, u32 code) {
  static const bool on = REXCVAR_GET(me3_script_menu_hooks);
  return on && ((R8(code) == 0x04 && R8(code + 1) == 0x3A) || (R8(code) == 0x06 && R8(code + 1) == 0x00));
}

// A dynamic array's element, index and array known (sub_824873B8).
u32 Element(ARGS, u32 st, u32 obj, u32 out, u32 index) {
  const u32 property = R32(kProperty), array = R32(kPropAddr);
  W32(kPropObject, obj);
  if (!property || !array) return 0;
  if (index >= 0x80000000u || s32(index) >= s32(R32(array + 4))) {
    // Outside the array: grown when it is written to, reported when it is read. The game does it.
    g_impure = true;
    Replay r(ctx, base, st);
    r.Byte(base, g_op_int);
    r.Word(base, index);
    r.Byte(base, g_op_local);
    r.Word(base, 0);
    r.Word(base, property);
    W32(r.s.at + 0x20, array - R32(property + 0x5C));
    return CallHandler(PASS, [&] { __imp__sub_824873B8(ctx, base); }, r.s.at, obj, out);
  }
  const u32 inner = R32(property + 0x80);
  const u32 at = R32(inner + 0x48) * index + R32(array);
  W32(kPropAddr, at);
  if (!out) return 0;
  const auto run = [&](u32 to) {
    g_impure = true;
    ctx.r3.u64 = inner;
    ctx.r4.u64 = to;
    ctx.r5.u64 = at;
    ctx.r6.u64 = ctx.r7.u64 = ctx.r8.u64 = 0;
    Call(PASS, R32(R32(inner) + 0x18C));
  };
  if (out != kVal) {
    run(out);
    return 0;
  }
  Slot s(ctx, base);
  run(s.at);
  return R32(s.at);
}

// structure.member (sub_82489158) without the copy of the whole structure.
u32 Member(ARGS, u32 st, u32 obj, u32 out, u32 code) {
  const u32 property = R32(code + 4), modifies = R8(code + 17), op = R8(code + 18), flags = R32(kFlags);
  if (op == 0x10) W32(kFlags, flags | 4);
  W32(st + 0x1C, code + 19);
  W32(kPropAddr, 0);
  Exec(PASS, g_kind[op], op, st, obj, kNull);
  W32(kFlags, flags);
  if (modifies) NoteChange(PASS);
  u32 at = R32(kPropAddr);
  if (at) at += R32(property + 0x5C);
  Globals(PASS, property, obj, at);
  if (!out) return 0;
  if (at) return CopyValue(PASS, property, out, at);
  if (out == kVal) return 0;
  if (R32(property + 0x54) & 0x400000u) {
    g_impure = true;
    ctx.r3.u64 = property;
    ctx.r4.u64 = out;
    Call(PASS, R32(R32(property) + 0x19C));
  }
  const u32 n = R32(property + 0x48) * R32(property + 0x44);
  if (n > 16) g_impure = true;
  ZeroBytes(PASS, out, n);
  return 0;
}

#define BINARY_INT(expression)         \
  {                                    \
    const u32 a = PARAM();             \
    const u32 b = PARAM();             \
    W32(st + 0x1C, R32(st + 0x1C) + 1); \
    return Put(PASS, out, (expression)); \
  }
#define BINARY_FLOAT(expression)       \
  {                                    \
    const u32 ua = PARAM();            \
    const u32 ub = PARAM();            \
    W32(st + 0x1C, R32(st + 0x1C) + 1); \
    ctx.fpscr.disableFlushMode();      \
    const double a = double(AsF(ua)), b = double(AsF(ub)); \
    return Put(PASS, out, (expression)); \
  }

// One instruction whose number has been read. obj is the object it works on; out: an address, kNull or kVal.
u32 Exec(ARGS, u32 kind, u32 op, u32 st, u32 obj, u32 out) {
  if (g_checking) [[unlikely]] {
    ++g_stats.ops;
    ++g_pending[kind];
  }
  const u32 code = R32(st + 0x1C);
  switch (kind) {
    case kNop: return 0;
    case kLocal32:
    case kLocalF:
    case kLocal8:
    case kLocalAny: {
      const u32 property = R32(code + 4);
      W32(st + 0x1C, code + 8);
      const u32 at = R32(property + 0x5C) + R32(st + 0x20);
      Globals(PASS, property, 0, at);
      if (!out) return 0;
      if (kind == kLocal32) return Put(PASS, out, R32(at));
      if (kind == kLocalF) return Put(PASS, out, rex::ppc::QuietSingleBits(R32(at)));
      if (kind == kLocal8) return PutByte(PASS, out, R8(at));
      return CopyValue(PASS, property, out, at);
    }
    case kInst32:
    case kInstF:
    case kInst8:
    case kInstAny: {
      const u32 property = R32(code + 4);
      W32(st + 0x1C, code + 8);
      const u32 at = R32(property + 0x5C) + obj;
      Globals(PASS, property, obj, at);
      if (!out) return 0;
      if (kind == kInst32) return Put(PASS, out, R32(at));
      if (kind == kInstF) return Put(PASS, out, rex::ppc::QuietSingleBits(R32(at)));
      if (kind == kInst8) return PutByte(PASS, out, R8(at));
      return CopyValue(PASS, property, out, at);
    }
    case kOutParm: {
      const u32 property = R32(code + 4);
      W32(st + 0x1C, code + 8);
      u32 record = R32(st + 0x28);
      while (R32(record) != property) record = R32(record + 8);
      const u32 at = R32(record + 4);
      Globals(PASS, property, 0, at);
      return out ? CopyValue(PASS, property, out, at) : 0;
    }
    case kBool: {
      const u32 property = R32(code + 5);  // of the variable instruction that follows
      Next(PASS, st, obj, kNull);
      W32(kProperty, property);
      W32(kPropObject, obj);
      if (!out) return 0;
      const u32 at = R32(kPropAddr);
      return Put(PASS, out, at && (R32(property + 0x80) & R32(at)) ? 1 : 0);
    }
    case kZero: return Put(PASS, out, 0);
    case kOne:
      if (out && MenuTrue(base, code)) [[unlikely]]
        return CallHandler(PASS, [&] { sub_8248B668(ctx, base); }, st, obj, out);
      return Put(PASS, out, 1);
    case kByte:
      W32(st + 0x1C, code + 1);
      return PutByte(PASS, out, R8(code));
    case kByteInt:
      W32(st + 0x1C, code + 1);
      return Put(PASS, out, R8(code));
    case kConst4:
      W32(st + 0x1C, code + 4);
      return Put(PASS, out, R32(code));
    case kConstF:
      W32(st + 0x1C, code + 4);
      return Put(PASS, out, rex::ppc::QuietSingleBits(R32(code)));
    case kObject:
      W32(st + 0x1C, code + 8);
      return Put(PASS, out, R32(code + 4));
    case kName:
      W32(st + 0x1C, code + 8);
      if (out == kVal) return R32(code);
      REX_STORE_U64_C(out, R64(code));
      return 0;
    case kSelf: return Put(PASS, out, obj);
    case kEmpty:
      W32(kFlags, R32(kFlags) | 2);
      Globals(PASS, 0, 0, 0);
      return 0;
    case kJump:
      W32(st + 0x1C, R32(R32(st + 0x14) + 0x4C) + R16(code));
      return 0;
    case kJumpIfNot: {
      const u32 to = R16(code);
      W32(st + 0x1C, code + 2);
      const u32 v = PARAM();
      if (!v) W32(st + 0x1C, R32(R32(st + 0x14) + 0x4C) + to);
      return 0;
    }
    case kContext: {
      W32(kProperty, 0);
      const u32 object = Next(PASS, st, obj, kVal);
      if (!object) [[unlikely]] {
        ContextNone(PASS, st, out);
        return 0;
      }
      W32(st + 0x1C, R32(st + 0x1C) + 11);
      return Next(PASS, st, object, out);
    }
    case kLet:
      W32(kPropAddr, 0);
      Next(PASS, st, R32(st + 0x18), kNull);
      LetInto(PASS, st);
      return 0;
    case kStruct:
      if (R8(code + 16)) return CallHandler(PASS, [&] { __imp__sub_82489158(ctx, base); }, st, obj, out);
      return Member(PASS, st, obj, out, code);
    case kElement: {
      const u32 index = PARAM();
      W32(kProperty, 0);
      Next(PASS, st, obj, kNull);
      return Element(PASS, st, obj, out, index);
    }
    case kLength: {
      W32(kProperty, 0);
      Next(PASS, st, obj, kNull);
      const u32 at = R32(kPropAddr);
      W32(kPropObject, obj);
      if (!at) return 0;
      if (out) return Put(PASS, out, R32(at + 4));
      W32(kFlags, R32(kFlags) | 1);
      return 0;
    }
    case kDynCast: {
      const u32 cls = R32(code + 4);
      W32(st + 0x1C, code + 8);
      const u32 object = PARAM();
      if (R32(cls + 0xA4) & 0x4000u) {  // an interface: two words
        g_impure = true;
        Replay r(ctx, base, st);
        r.Word(base, 0);
        r.Word(base, cls);
        r.Byte(base, g_op_int);
        r.Word(base, object);
        return CallHandler(PASS, [&] { __imp__sub_8248B6C0(ctx, base); }, r.s.at, obj, out);
      }
      u32 found = 0;
      if (object) {
        for (u32 c = R32(object + 0x34);; c = R32(c + 0x3C)) {
          if (c == cls) {
            found = object;
            break;
          }
          if (!c || !R32(c + 0x3C)) break;
        }
      }
      return Put(PASS, out, found);
    }
    case kCast: {
      const u32 cast = R8(code);
      W32(st + 0x1C, code + 1);
      const u32 target = R32(kCasts + 4 * cast);
      if (target == 0x8248B928) return Put(PASS, out, PARAM() >> 24);  // byte to int
      if (g_checking) ++g_stats.guest;
      return CallHandler(PASS, [&] { REX_CALL_INDIRECT_FUNC(target); }, st, R32(st + 0x18), out);
    }
    case kCallFinal:
      if (MenuCall(base, st, code)) [[unlikely]]
        return CallHandler(PASS, [&] { sub_8248A970(ctx, base); }, st, obj, out);
      W32(st + 0x1C, code + 8);
      return CallScript(PASS, st, obj, out, R32(code + 4));
    case kCallIndex:
    case kCallVirtual: {
      const u32 index = kind == kCallIndex ? R16(code + 8) : 0xFFFFFFFFu;
      const u64 name = R64(code);
      W32(st + 0x1C, code + (kind == kCallIndex ? 10 : 8));
      g_impure = true;
      ctx.r3.u64 = obj;
      ctx.r4.u64 = name;
      ctx.r5.u64 = 0;
      ctx.r6.s64 = s32(index);
      sub_824C1D28(ctx, base);
      return CallScript(PASS, st, obj, out, ctx.r3.u32);
    }
    case kAnd:
    case kOr: {
      const bool a = PARAM() != 0;
      const u32 at = R32(st + 0x1C) + 1, skip = R16(at);
      W32(st + 0x1C, at + 2);
      if (a == (kind == kOr)) {
        W32(st + 0x1C, at + 2 + skip);
        return Put(PASS, out, a);
      }
      const bool b = PARAM() != 0;
      W32(st + 0x1C, R32(st + 0x1C) + 1);
      return Put(PASS, out, b);
    }
    case kNot: {
      const u32 a = PARAM();
      W32(st + 0x1C, R32(st + 0x1C) + 1);
      return Put(PASS, out, a == 0);
    }
    case kLessI: BINARY_INT(s32(a) < s32(b))
    case kGreaterI: BINARY_INT(s32(a) > s32(b))
    case kLessEqI: BINARY_INT(s32(a) <= s32(b))
    case kGreaterEqI: BINARY_INT(s32(a) >= s32(b))
    case kEqI: BINARY_INT(a == b)
    case kNeI: BINARY_INT(a != b)
    case kAndI: BINARY_INT(a & b)
    case kXorI: BINARY_INT(a ^ b)
    case kOrI: BINARY_INT(a | b)
    case kAddI: BINARY_INT(a + b)
    case kSubI: BINARY_INT(a - b)
    case kEqB: BINARY_INT((a != 0) == (b != 0))
    case kNeB: BINARY_INT((a != 0) != (b != 0))
    case kLessF: BINARY_FLOAT(a < b)
    case kGreaterF: BINARY_FLOAT(a > b)
    case kLessEqF: BINARY_FLOAT(!(a > b))     // true for NaN, as the original's branch
    case kGreaterEqF: BINARY_FLOAT(!(a < b))
    case kEqF: BINARY_FLOAT(a == b)
    case kNeF: BINARY_FLOAT(a != b)
    case kAddF: BINARY_FLOAT(AsU(float(REX_FADDS(b, a))))
    case kSubF: BINARY_FLOAT(AsU(float(REX_FSUBS(a, b))))
    case kMulF: BINARY_FLOAT(AsU(float(REX_FMULS(b, a))))
    case kExtended: {  // 0x70-0x7F: the number has a second byte
      const u32 wide = ((op - 0x70) << 8) + R8(code);
      W32(st + 0x1C, code + 1);
      return g_kind[wide] == kExtended ? Guest(PASS, wide, st, obj, out) : Exec(PASS, g_kind[wide], wide, st, obj, out);
    }
    default: return Guest(PASS, op, st, obj, out);
  }
}

// The body of a script function (sub_8249DCB8): r3 object, r4 frame, r5 result.
void Process(ARGS, u32 obj, u32 st, u32 result) {
  g_impure = true;
  const u32 saved = ctx.r1.u32;
  ctx.r1.u32 -= 0xD0;
  const u32 temp = ctx.r1.u32 + 0x60;
  const u32 function = R32(st + 0x14);
  const bool singular = (R32(function + 0x84) & 0x20u) != 0;
  ctx.r3.u64 = obj;
  ctx.r4.u64 = function;
  ctx.r5.u64 = R32(st + 0x20);
  ctx.r6.u64 = 0;
  Call(PASS, R32(R32(obj) + 0x120));
  bool run = ctx.r3.u32 == 0;
  if (run) {
    if (R32(R32(st + 0x14) + 4) == 0xFFFFFFFFu) {
      ctx.r3.u64 = ctx.r1.u32 + 0x50;
      ctx.r4.u64 = 0x8220E8B0;
      ctx.r5.u64 = 0;
      ctx.r6.u64 = ctx.r7.u64 = 1;
      sub_824EF4A0(ctx, base);
    }
    const u64 flags = R64(obj + 8);
    if (singular) {
      if (flags & 2) {
        run = false;  // already in one
      } else {
        REX_STORE_U64_C(obj + 8, flags | 2);
      }
    }
  }
  if (run) {
    while (R8(R32(st + 0x1C)) != 4) Step(PASS, st, R32(st + 0x18), temp);
    W32(st + 0x1C, R32(st + 0x1C) + 1);
    Step(PASS, st, R32(st + 0x18), result);
    if (singular) REX_STORE_U64_C(obj + 8, R64(obj + 8) & ~u64(2));
  } else {
    ctx.r3.u64 = R32(st + 0x14);
    sub_82479150(ctx, base);
    const u32 value = ctx.r3.u32;
    if (value) {
      if (R32(value + 0x54) & 0x400000u) {
        ctx.r3.u64 = value;
        ctx.r4.u64 = result;
        Call(PASS, R32(R32(value) + 0x19C));
      }
      ZeroBytes(PASS, result, R32(value + 0x48) * R32(value + 0x44));
    }
  }
  ctx.r1.u32 = saved;
}

// A true bool parameter is stored as 0x80000000 (sub_8249D748).
inline void BoolParm(ARGS, u32 property, u32 at) {
  if (!(R32(0x83B22764) & 1)) {
    ctx.r3.u64 = property;
    ctx.r4.u64 = at;
    sub_8249D748(ctx, base);
  } else if (R32(property + 0x34) == R32(0x83B22760) && R32(at)) {
    W32(at, 0x80000000u);
  }
}

// UObject::CallFunction (sub_8249D7B8): the parameters from the caller's bytecode, then the function.
void CallFunction(ARGS, u32 st, u32 obj, u32 result, u32 function) {
  g_impure = true;
  const u32 saved = ctx.r1.u32;
  ctx.r1.u32 -= 0xA0;
  const auto skip = [&] {
    ctx.r3.u64 = st;
    ctx.r4.u64 = result;
    ctx.r5.u64 = function;
    sub_8249D5B0(ctx, base);
  };
  const auto native = [&] {
    ctx.r3.u64 = obj;
    ctx.r4.u64 = st;
    ctx.r5.u64 = result;
    Call(PASS, R32(function + 0x80));
  };
  const auto probe = [&] {
    Slot room(ctx, base, 0x480);  // it may write all parameters there; as much as in the original
    ctx.r3.u64 = obj;
    ctx.r4.u64 = function;
    ctx.r5.u64 = room.at;
    ctx.r6.u64 = st;
    Call(PASS, R32(R32(obj) + 0x120));
    return ctx.r3.u32 != 0;
  };
  // "Leave this call out?": all four arguments, as in the original. sub_82D94640 compares the function's name (r6).
  static const bool function_arg = REXCVAR_GET(me3_script_function_arg);
  static const bool function_arg_log = REXCVAR_GET(me3_script_function_arg_log);
  if (function_arg) {
    ctx.r4.u64 = st;
    ctx.r5.u64 = result;
    ctx.r6.u64 = function;
  }
  if (function_arg_log && R32(R32(obj) + 0x134) == 0x82D94640u) [[unlikely]] {
    static int n = 0;
    if (n++ < 20)
      REXLOG_INFO("[me3-script] sub_82D94640: 4th argument {:08X}, function {:08X}, class table {:08X}", ctx.r6.u32, function, R32(obj));
  }
  ctx.r3.u64 = obj;
  Call(PASS, R32(R32(obj) + 0x134));
  const u32 flags = R32(function + 0x84);
  if (ctx.r3.u32) {
    skip();
  } else if (R16(function + 0x88)) {
    native();
  } else if (flags & 0x400u) {
    probe() ? skip() : native();
  } else if (!(flags & 2u)) {
    probe();
    skip();
  } else {
    // A script function: its locals and its frame on the guest stack.
    const u32 size = R32(function + 0x48);
    u32 locals = 0;
    if (size) {
      ctx.r1.u32 -= (size + 0x50 + 15) & ~15u;
      locals = ctx.r1.u32 + 0x50;
      std::memset(base + locals, 0, size);
    }
    ctx.r1.u32 -= 0x90;
    const u32 frame = ctx.r1.u32 + 0x60;
    W32(frame + 0x00, 0x822177E8);
    W32(frame + 0x04, 1);
    W32(frame + 0x08, 1);
    W32(frame + 0x0C, 0);
    W32(frame + 0x10, 1);
    W32(frame + 0x14, function);
    W32(frame + 0x18, obj);
    W32(frame + 0x1C, R32(function + 0x4C));
    W32(frame + 0x20, locals);
    W32(frame + 0x24, st);
    W32(frame + 0x28, 0);
    u32 tail = frame + 0x28;
    const auto out_record = [&](u32 property, u32 at) {
      ctx.r1.u32 -= 0x60;
      const u32 record = ctx.r1.u32 + 0x50;
      W32(record, property);
      W32(record + 4, at);
      const u32 last = R32(tail);
      if (last) {
        W32(last + 8, record);
        tail = last + 8;
      } else {
        W32(tail, record);
      }
    };
    u32 p = R32(function + 0x44);
    while (R8(R32(st + 0x1C)) != 0x16) {
      const u32 pf = R32(p + 0x54);
      W32(kFlags, R32(kFlags) & ~2u);
      W32(kPropAddr, 0);
      W32(kPropObject, 0);
      u32 at;
      if (pf & 0x100u) {  // out: its address
        Step(PASS, st, R32(st + 0x18), kNull);
        at = R32(kPropAddr);
        if (!at) at = R32(p + 0x5C) + locals;
        out_record(p, at);
        if (!(R32(p + 0x54) & 2u)) NoteChange(PASS);
      } else {
        at = R32(p + 0x5C) + locals;
        Step(PASS, st, R32(st + 0x18), at);
        BoolParm(PASS, p, at);
      }
      if (R32(p + 0x54) & 0x10u) {  // optional: its default value, or the skip over it
        if ((R32(kFlags) & 2u) && (R32(R32(p + 0x34) + 0xA8) & 0x100000u)) {
          ctx.r3.u64 = p;
          ctx.r4.u64 = at;
          sub_824DC440(ctx, base);
        }
        Step(PASS, frame, obj, at);
        BoolParm(PASS, p, at);
      }
      p = R32(p + 0x40);
    }
    W32(st + 0x1C, R32(st + 0x1C) + 1);
    for (; p && (R32(p + 0x54) & 0x10u); p = R32(p + 0x40)) {  // optional ones that were left out at the end
      W32(kPropAddr, 0);
      W32(kPropObject, 0);
      const u32 at = R32(p + 0x5C) + locals;
      if (R32(p + 0x54) & 0x100u) out_record(p, at);
      Step(PASS, frame, obj, at);
    }
    for (p = R32(function + 0x90); p; p = R32(p + 0x40)) {
      if (!(R32(R32(p + 0x34) + 0xA8) & 0x100000u)) continue;
      ctx.r3.u64 = p;
      ctx.r4.u64 = R32(p + 0x5C) + locals;
      sub_824DC440(ctx, base);
    }
    Process(PASS, obj, frame, result);
    for (p = R32(function + 0x68); p; p = R32(p + 0x68)) {
      const u32 pf = R32(p + 0x54);
      if ((pf & 0x100u) && !(pf & 0x10u)) continue;
      ctx.r3.u64 = p;
      ctx.r4.u64 = R32(p + 0x5C) + locals;
      Call(PASS, R32(R32(p) + 0x19C));
    }
  }
  W32(kFlags, R32(kFlags) & ~2u);
  ctx.r1.u32 = saved;
}

u32 CallScript(ARGS, u32 st, u32 obj, u32 out, u32 function) {
  if (out != kVal) {
    CallFunction(PASS, st, obj, out, function);
    return 0;
  }
  Slot s(ctx, base);
  CallFunction(PASS, st, obj, s.at, function);
  return R32(s.at);
}

struct Known {
  u32 address;
  Kind kind;
};
constexpr Known kKnown[] = {
    {0x82BC9D08, kNop},       {0x824869E0, kLocal32},   {0x82486970, kLocalF},     {0x82486A50, kLocal8},
    {0x82486BC8, kInst32},    {0x82486B60, kInstF},     {0x82486C30, kInst8},      {0x824868D0, kLocalAny},
    {0x82486AC0, kInstAny},   {0x82486D88, kOutParm},   {0x82489080, kBool},       {0x8248B658, kZero},
    {0x8248B668, kOne},       {0x8248B638, kByte},      {0x8248B6A0, kByteInt},    {0x8248B3E0, kConst4},
    {0x8248B420, kConstF},    {0x8248B590, kObject},    {0x8248B600, kName},       {0x8248A680, kSelf},
    {0x82489838, kEmpty},     {0x82489C50, kJump},      {0x82489C88, kJumpIfNot},  {0x8248A688, kContext},
    {0x8248A2C0, kLet},       {0x82489158, kStruct},    {0x824873B8, kElement},    {0x82487758, kLength},
    {0x8248B6C0, kDynCast},   {0x8248B8E0, kCast},      {0x8248A970, kCallFinal},  {0x8248A8E0, kCallIndex},
    {0x8248A870, kCallVirtual}, {0x8248CFC0, kAnd},     {0x8248D198, kOr},         {0x8248CD90, kNot},
    {0x8248E108, kLessI},     {0x8248E1B8, kGreaterI},  {0x8248E268, kLessEqI},    {0x8248E318, kGreaterEqI},
    {0x8249E5B8, kEqI},       {0x8248E3C8, kNeI},       {0x8248E470, kAndI},       {0x8248E510, kXorI},
    {0x8248E5B0, kOrI},       {0x8248DE88, kAddI},      {0x8248DF28, kSubI},       {0x8248CE20, kEqB},
    {0x8248CEF0, kNeB},       {0x8248F5F8, kLessF},     {0x8248F6B8, kGreaterF},   {0x8248F778, kLessEqF},
    {0x8248F838, kGreaterEqF}, {0x8248F8F8, kEqF},      {0x8248F9B8, kNeF},        {0x8248F498, kAddF},
    {0x8248F548, kSubF},      {0x8248F1F8, kMulF},
};

// The game fills its table before main, so it is complete when the first script runs.
void Prepare(ARGS) {
  u32 known = 0;
  for (u32 op = 0; op < 0x1000; ++op) {
    const u32 target = R32(kNatives + 4 * op);
    for (const Known& k : kKnown) {
      if (k.address == target) {
        g_kind[op] = k.kind;
        ++known;
      }
    }
    if (op == 0x70 ? target == 0x8249A178 : op > 0x70 && op < 0x80 && target == 0x8249A1A0 + (op - 0x71) * 0x30)
      g_kind[op] = kExtended;
    if (op < 0x100 && target == 0x824868D0) g_op_local = op;
    if (op < 0x100 && target == 0x8248B3E0) g_op_int = op;
  }
  if (g_op_local > 0xFF || g_op_int > 0xFF) {
    REXLOG_ERROR("[me3-script] instruction table not as expected (local {:X}, int {:X}): the original runs", g_op_local,
                 g_op_int);
    me3::g_script_mode.store(0, std::memory_order_relaxed);
    return;
  }
  g_ready = true;
  REXLOG_INFO("[me3-script] interpreter in own code (me3_script_native = {}): {} instruction numbers known",
              me3::g_script_mode.load(std::memory_order_relaxed), known);
}

void Report() {
  static auto since = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  if (now - since < std::chrono::seconds(10)) return;
  since = now;
  u32 top = 0;
  for (u32 i = 1; i < 0x1000; ++i)
    if (g_stats.guest_op[i] > g_stats.guest_op[top]) top = i;
  REXLOG_INFO("[me3-script] check: {} instructions here, {} by the game (most: number {:X}, {}); {} expressions compared, "
              "{} different, {} with side effects not compared",
              g_stats.ops, g_stats.guest, top, g_stats.guest_op[top], g_stats.checked, g_stats.different, g_stats.impure);
  std::string kinds;
  for (u32 i = 0; i < kKinds; ++i) kinds += fmt::format(" {}:{}", i, g_stats.compared[i]);
  REXLOG_INFO("[me3-script] check, compared by kind:{}", kinds);
}

struct State {
  u32 code, property, address, object, flags, out[4], dest[4];
};
State Take(u8* base, u32 st, u32 out) {
  State s{R32(st + 0x1C), R32(kProperty), R32(kPropAddr), R32(kPropObject), R32(kFlags), {}, {}};
  for (u32 i = 0; out && i < 4; ++i) s.out[i] = R32(out + 4 * i);
  for (u32 i = 0; g_dest && i < 4; ++i) s.dest[i] = R32(g_dest + 4 * i);
  return s;
}

// me3_script_native = 2: here, undo, in the original, compare.
void Check(ARGS, u32 kind, PPCFunc* original) {
  const u32 st = ctx.r4.u32, obj = ctx.r3.u32, out = ctx.r5.u32;
  const bool outer_checking = g_checking;
  const u32 outer_dest = g_dest;
  g_checking = true;
  g_impure = false;
  g_dest = 0;
  std::memset(g_pending, 0, sizeof g_pending);
  const State before = Take(base, st, out);
  Exec(PASS, kind, 0, st, obj, out);
  if (g_impure) {
    ++g_stats.impure;
  } else {
    const State mine = Take(base, st, out);
    W32(st + 0x1C, before.code);
    W32(kProperty, before.property);
    W32(kPropAddr, before.address);
    W32(kPropObject, before.object);
    W32(kFlags, before.flags);
    for (u32 i = 0; out && i < 4; ++i) W32(out + 4 * i, before.out[i]);
    for (u32 i = 0; g_dest && i < 4; ++i) W32(g_dest + 4 * i, g_dest_old[i]);
    const int mode = me3::g_script_mode.exchange(0, std::memory_order_relaxed);
    ctx.r3.u64 = obj;
    ctx.r4.u64 = st;
    ctx.r5.u64 = out;
    original(ctx, base);
    me3::g_script_mode.store(mode, std::memory_order_relaxed);
    const State theirs = Take(base, st, out);
    ++g_stats.checked;
    for (u32 i = 0; i < kKinds; ++i) g_stats.compared[i] += g_pending[i];
    if (std::memcmp(&mine, &theirs, sizeof mine) != 0 && ++g_stats.different <= 40) {
      REXLOG_ERROR("[me3-script] DIFFERENT kind {} code {:08X}: position {:X} / {:X}, property {:08X} / {:08X}, address "
                   "{:08X} / {:08X}, object {:08X} / {:08X}, flags {:X} / {:X}, out {:08X} / {:08X}, target {:08X} / {:08X}",
                   kind, before.code, mine.code - before.code, theirs.code - before.code, mine.property, theirs.property,
                   mine.address, theirs.address, mine.object, theirs.object, mine.flags, theirs.flags, mine.out[0],
                   theirs.out[0], mine.dest[0], theirs.dest[0]);
    }
  }
  g_checking = outer_checking;
  g_dest = outer_dest;
  g_impure = true;  // for an expression around this one
  Report();
}

inline bool Off(ARGS) {
  if (me3::g_script_mode.load(std::memory_order_relaxed) == 0) return true;
  if (g_ready) [[likely]] return false;
  Prepare(PASS);
  return !g_ready;
}

inline void Top(ARGS, u32 kind, PPCFunc* original) {
  if (Off(PASS)) {
    original(ctx, base);
  } else if (me3::g_script_mode.load(std::memory_order_relaxed) == 2) {
    Check(PASS, kind, original);
  } else {
    Exec(PASS, kind, 0, ctx.r4.u32, ctx.r3.u32, ctx.r5.u32);
  }
}

// me3_script_native = 3 (a test): ours or the original at random for each outermost script function, both timed. The
// comparison is per function (the same mix on both sides), without calls over 0.5 ms (loading, a lost time slice).
struct Timing {
  u32 function;
  u32 calls[2];
  u64 ns[2];
};
Timing g_times[4096];
void Timed(ARGS, PPCFunc* original) {
  static u32 random = 0x2545F491u;
  static u32 total = 0, dropped = 0;
  random ^= random << 13;
  random ^= random >> 17;
  random ^= random << 5;
  const int ours = (random >> 8) & 1;
  const u32 function = R32(ctx.r4.u32 + 0x14);
  me3::g_script_timing.store(false, std::memory_order_relaxed);  // what it calls goes the same way
  me3::g_script_mode.store(ours, std::memory_order_relaxed);
  const bool off = Off(PASS);
  const auto start = std::chrono::steady_clock::now();
  if (off) {
    original(ctx, base);
  } else {
    Process(PASS, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
  }
  const u64 ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
  me3::g_script_timing.store(true, std::memory_order_relaxed);
  if (ns > 500000) {
    ++dropped;
  } else {
    u32 at = (function >> 3) * 2654435761u >> 20;
    while (g_times[at].function && g_times[at].function != function) at = (at + 1) & 4095;
    g_times[at].function = function;
    ++g_times[at].calls[ours];
    g_times[at].ns[ours] += ns;
  }
  if (++total % 30000) return;
  double sum[2] = {}, used = 0;
  u32 functions = 0;
  for (const Timing& t : g_times) {
    if (t.calls[0] < 20 || t.calls[1] < 20) continue;
    const double n = t.calls[0] + t.calls[1];
    for (int k = 0; k < 2; ++k) sum[k] += n * t.ns[k] / t.calls[k];
    used += n;
    ++functions;
  }
  if (used) {
    REXLOG_INFO("[me3-script] timing: original {:.0f} ns a call, ours {:.0f} ns ({:+.1f} %), {} functions, {} calls, {} "
                "dropped",
                sum[0] / used, sum[1] / used, 100 * (sum[1] / sum[0] - 1), functions, u64(used), dropped);
  }
  std::memset(g_times, 0, sizeof g_times);
  dropped = 0;
}

}  // namespace

#define SCRIPT_HOOK(address, kind)      \
  REX_EXTERN(__imp__sub_##address);     \
  REX_HOOK_RAW(sub_##address) { Top(ctx, base, kind, __imp__sub_##address); }

SCRIPT_HOOK(82489C88, kJumpIfNot)
SCRIPT_HOOK(8248A688, kContext)
SCRIPT_HOOK(8248A2C0, kLet)
SCRIPT_HOOK(82489158, kStruct)
SCRIPT_HOOK(824873B8, kElement)
SCRIPT_HOOK(82487758, kLength)
SCRIPT_HOOK(82489080, kBool)
SCRIPT_HOOK(8248B6C0, kDynCast)
SCRIPT_HOOK(8248B8E0, kCast)
SCRIPT_HOOK(8248CFC0, kAnd)
SCRIPT_HOOK(8248D198, kOr)
SCRIPT_HOOK(8248CD90, kNot)
SCRIPT_HOOK(8248E108, kLessI)
SCRIPT_HOOK(8248E1B8, kGreaterI)
SCRIPT_HOOK(8248E268, kLessEqI)
SCRIPT_HOOK(8248E318, kGreaterEqI)
SCRIPT_HOOK(8249E5B8, kEqI)
SCRIPT_HOOK(8248E3C8, kNeI)
SCRIPT_HOOK(8248CE20, kEqB)
SCRIPT_HOOK(8248F5F8, kLessF)
SCRIPT_HOOK(8248F6B8, kGreaterF)
SCRIPT_HOOK(8248F548, kSubF)
SCRIPT_HOOK(8248F498, kAddF)
SCRIPT_HOOK(8248F1F8, kMulF)

REX_EXTERN(__imp__sub_8249DCB8);
REX_HOOK_RAW(sub_8249DCB8) {
  if (me3::g_script_timing.load(std::memory_order_relaxed)) [[unlikely]] {
    Timed(ctx, base, __imp__sub_8249DCB8);
  } else if (Off(ctx, base)) {
    __imp__sub_8249DCB8(ctx, base);
  } else {
    Process(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
  }
}
REX_EXTERN(__imp__sub_8249D7B8);
REX_HOOK_RAW(sub_8249D7B8) {
  if (Off(ctx, base)) {
    __imp__sub_8249D7B8(ctx, base);
  } else {
    CallFunction(ctx, base, ctx.r4.u32, ctx.r3.u32, ctx.r5.u32, ctx.r6.u32);
  }
}
