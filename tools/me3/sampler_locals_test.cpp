// Native Windows-only offline differential test, compiled against the generated PCH.
#include "sa2_pch.h"
#include "me3_src/me3_watch.h"
#include <windows.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr,"failed at line %d case %u\n",__LINE__,trial); std::exit(1); } } while (0)
static unsigned trial;
namespace rex::syscount { void CensusSite(unsigned) {} }
extern "C" volatile unsigned long long g_rex_flush_flow_checked = 0;
extern "C" void RexFlushFlowMismatch(int) noexcept { std::abort(); }
extern "C" volatile unsigned long long g_rex_ro_checked = 0;
extern "C" void RexRoMismatch(unsigned) noexcept { std::abort(); }
static constexpr unsigned obj=0x200000, dev=0x201000, data=0x202000, stack=0x203800;
static constexpr unsigned global=0x83a5f1a8, constant=0x8220d088;
struct Observation {
  PPCContext at[5];
  uint32_t ids[5], calls;
  uint64_t marks[5][4];
  uint8_t bytes[5][16384], cards[5][4];
};
static Observation refs[2];
static Observation* current;
static void capture(PPCContext& ctx, u8* base, unsigned id) {
  unsigned n = current->calls++;
  REQUIRE(n < 5);
  std::memcpy(&current->at[n], &ctx, sizeof(ctx));
  current->ids[n]=id;
  for (int i=0;i<4;i++) current->marks[n][i]=me3_watch::dirty[i].load();
  std::memcpy(current->bytes[n],base+obj,16384);
  std::memcpy(current->cards[n],base+(obj>>12),4);
}
// Deliberately change volatile registers across the real call boundaries.
// A different device pointer forces the following block to reload the global.
static __declspec(noinline) void callback(PPCContext& ctx, u8* base, unsigned id) {
  capture(ctx,base,id);
  ctx.r3.u64=0xfedcba9876543210ULL;
  ctx.r4.u64=trial*31u;
  ctx.r7.u64=trial&1;
  ctx.r11.u64=~uint64_t(trial);
  ctx.r12.u64=trial;
  ctx.f0.f64=3.25;
  REX_STORE_U32(global,dev+((trial&16)?2048:0));
}
#define STUB(name,n) void name(PPCContext& ctx,u8* base) {callback(ctx,base,n);}
STUB(__imp__sub_82E899C0,1)
STUB(sub_82E899C0,1)
STUB(sub_82E864B8,2)
STUB(sub_82E86310,3)
STUB(sub_82E86878,4)
#include "sampler_variants.inc"

using Fn = void (*)(PPCContext&,u8*);
static void run(Fn fn, u8* base, Observation& out) {
  std::mt19937 rand(trial);
  PPCContext ctx{};
  std::memset(&out,0,sizeof(out));
  current=&out;
  for (unsigned i=0;i<16384;i+=4) REX_STORE_U32(obj+i,rand());
  std::memset(base+(obj>>12),0xff,4);
  me3_watch::Bind(dev,4096);
  for(unsigned i=0;i<4;++i) me3_watch::Take(i);
  unsigned slot=(trial>>5)%24;
  unsigned table=obj+256+12*slot;
  REX_STORE_U32(global,dev);
  REX_STORE_U32(constant,0x322bcc77);
  REX_STORE_U32(obj,obj+256);
  REX_STORE_U32(table,(trial&1)?data:0);
  REX_STORE_U32(table+4,(trial&2)?data+128:0);
  constexpr float choices[]={0.f,-0.f,1.f,-2.5f,0.125f,64.f,1.e-10f,1.e-6f,
      0x1p-149f,-0x1p-149f,0x1p65f,-0x1p65f,__builtin_inff(),-__builtin_inff(),
      __builtin_nanf(""),std::bit_cast<float>(0x322bcc77u)};
  float bias=choices[(trial>>10)%16];
  REX_STORE_U32(table+8,std::bit_cast<u32>((trial&4)?bias:bias+1.f));
  ctx.r1.u64=stack;
  ctx.r3.u64=obj;
  ctx.r4.u64=slot;
  ctx.r5.u64=data;
  ctx.r6.u64=data+128;
  ctx.r7.u64=rand();
  ctx.r11.u64=rand();
  ctx.r12.u64=rand();
  ctx.lr=rand();
  ctx.f1.f64=bias;
  ctx.f0.u64=rand();
  fn(ctx,base);
  capture(ctx,base,0);
}
static unsigned differences;
static void check(Fn a, Fn b, u8* base, bool project) {
  run(a,base,refs[0]);
  run(b,base,refs[1]);
  if (project) {
    if (std::memcmp(&refs[0],&refs[1],sizeof(Observation))) ++differences;
    for(auto& o:refs) for(auto& c:o.at) {
      c.r11.u64=0;
      c.r12.u64=0;
      c.f0.u64=0;
    }
  }
  REQUIRE(!std::memcmp(&refs[0],&refs[1],sizeof(Observation)));
}
int main() {
  u8* base=(u8*)VirtualAlloc(nullptr,0x100000000ull,MEM_RESERVE,PAGE_NOACCESS);
  REQUIRE(base);
  for(unsigned p:{0u,obj,global&~4095u,constant&~4095u})
    REQUIRE(VirtualAlloc(base+p,16384,MEM_COMMIT,PAGE_READWRITE));
  for (trial=0;trial<16384;++trial) {
    check(original,localized,base,false);
    check(original,early,base,false);
    check(original,flag_only,base,false);
#ifdef HAVE_STAGE2B
    check(raw,stage2b,base,true);
#endif
  }
  std::printf("PASS %u cases per pair, Stage 2b unprojected differences %u\n",trial,differences);
  VirtualFree(base,0,MEM_RELEASE);
}
