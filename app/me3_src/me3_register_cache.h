#pragma once
#include <rex/ppc/context.h>
#include <cstdint>
extern "C" int Me3RegisterCacheMode();
extern "C" void Me3RegisterCacheMismatch(uint32_t function,uint32_t reg,uint64_t cached,uint64_t actual);
extern thread_local uint64_t g_me3_register_cache_checked;
namespace me3::regcache {
template<bool Verify>
inline PPCRegister& Read(PPCRegister& cached,const PPCRegister& actual,uint32_t function,uint32_t reg) {
  if constexpr(Verify) {
    ++g_me3_register_cache_checked;
    if(cached.u64!=actual.u64) {
      const auto wrong=cached.u64;cached=actual;
      Me3RegisterCacheMismatch(function,reg,wrong,actual.u64);
    }
  }
  return cached;
}
}
