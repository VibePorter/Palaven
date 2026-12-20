// Windows host differential fixture for two generated TU6 shader setters.
#include "sa2_pch.h"
#include "me3_src/me3_watch.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
static unsigned test;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"case %u failed at %d\n",test,__LINE__); std::exit(1); } } while (0)
constexpr unsigned dev=0x200000, old=dev+0x4000, shader=dev+0x5000, cmd=dev+0x6000;
alignas(64) static u8 memory[dev+0x8000];
struct Snap {
  PPCContext ctx;
  unsigned id;
  u8 guest[0x8000], cards[8];
  uint64_t dirty[4];
};
struct Result { unsigned count; Snap records[4]; };
static Result results[2];
static Result* current;
static unsigned allocs, copies;
static void capture(PPCContext& ctx,u8* base,unsigned id) {
  CHECK(current->count < 4);
  Snap& s=current->records[current->count++];
  std::memcpy(&s.ctx,&ctx,sizeof(ctx));
  s.id=id;
  std::memcpy(s.guest,base+dev,sizeof(s.guest));
  std::memcpy(s.cards,base+(dev>>12),8);
  for(unsigned i=0;i<4;i++) s.dirty[i]=me3_watch::dirty[i].load();
}
__declspec(noinline) void __imp__sub_82E8E188(PPCContext& ctx,u8* base) {
  capture(ctx,base,1);
  ++allocs;
  ctx.r3.u64=cmd+64;
  ctx.r9.u64=~uint64_t(test);
  ctx.r11.u64=test;
}
__declspec(noinline) void sub_8332DD70(PPCContext& ctx,u8* base) {
  capture(ctx,base,2);
  ++copies;
  CHECK(ctx.r3.u32==dev+1152+16 && ctx.r5.u32==8);
  CHECK(ctx.r4.u32>=shader && ctx.r4.u32<cmd-8);
  std::memcpy(base+ctx.r3.u32,base+ctx.r4.u32,ctx.r5.u32);
  ctx.r11.u64=0xfedcba9876543210ULL;
  ctx.r10.u64=test;
}
using Fn=void(*)(PPCContext&,u8*);
#include "shader_variants.inc"
static void run(Fn f,bool vertex,Result& result) {
  u8* base=memory;
  current=&result;
  std::memset(current,0,sizeof(result));
  PPCContext ctx{};
  std::mt19937 rand(test);
  std::memset(base+dev,0xa5,0x8000);
  std::memset(base+(dev>>12),0xff,8);
  for(unsigned i=0;i<128;i+=4) REX_STORE_U32(dev+i,rand());
  me3_watch::Bind(dev,16384);
  for(unsigned i=0;i<4;i++) me3_watch::Take(i);
  ctx.r1.u64=dev+0x7f00;
  ctx.r3.u64=dev;
  ctx.r4.u64=test&1?shader:0;
  ctx.r11.u64=rand();
  ctx.r12.u64=rand();
  ctx.lr=rand();
  REX_STORE_U32(dev+(vertex?13048:13044),test&2?old:0);
  REX_STORE_U32(dev+11036,test&4?rand():0);
  REX_STORE_U32(dev+11040,test&8?1:0);
  REX_STORE_U32(old,1);
  REX_STORE_U32(dev+13912,cmd);
  REX_STORE_U32(dev+13916,test&16?cmd:cmd+32);
  const unsigned descriptor=shader+(vertex?872:40);
  REX_STORE_U32(descriptor+20,test&32?128:0);
  const unsigned data=descriptor+128;
  REX_STORE_U64(data,(uint64_t(rand())<<32)|rand());
  REX_STORE_U64(data+8,test&64?1:0);
  unsigned cursor=data+20;
  auto word=[&](unsigned v){ REX_STORE_U32(cursor,v); cursor+=4; };
  if(test&128){word(1);word(rand());}
  word(0);
  if(test&256){word((16u<<16)|2);word(rand());word(rand());}
  word(0);
  if(test&512){word((32u<<16)|2);word(rand());word(rand());}
  word(0);
  REX_STORE_U32(data+16,test&1024?cursor-data-20:0);
  f(ctx,base);
  capture(ctx,base,0);
}
int main() {
  for(bool vs:{false,true}) {
    unsigned n=vs?sizeof(cases_82E8A470)/sizeof(Fn):sizeof(cases_82E8A1B8)/sizeof(Fn);
    auto cases=vs?cases_82E8A470:cases_82E8A1B8;
    allocs=copies=0;
    for(test=0;test<8192;test++) {
      run(vs?original_82E8A470:original_82E8A1B8,vs,results[0]);
      for(unsigned i=0;i<n;++i) {
        run(cases[i],vs,results[1]);
        CHECK(!std::memcmp(&results[0],&results[1],sizeof(Result)));
      }
    }
    CHECK(allocs==512*(n+1) && copies==512*(n+1));
    std::printf("%s PASS %u inputs x %u variants, 512 allocator and copy calls per version\n",vs?"VS":"PS",test,n);
  }
}
