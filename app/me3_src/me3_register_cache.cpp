#include "me3_register_cache.h"
#include <rex/cvar.h>
#include <rex/logging.h>
#include <atomic>
REXCVAR_DEFINE_BOOL(me3_register_cache,false,"ME3","Bounded write-through guest GPR localization")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_register_cache_verify,true,"ME3","Compare every cached GPR read against authoritative context")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
thread_local uint64_t g_me3_register_cache_checked=0;
namespace {
std::atomic<bool> failed{false};
std::atomic<uint64_t> checked{0},mismatches{0},next_report{1000000};
}
extern "C" int Me3RegisterCacheMode() {
  static const int mode=REXCVAR_GET(me3_register_cache)?(REXCVAR_GET(me3_register_cache_verify)?2:1):0;
  if(!mode)return 0;
  static const bool noted=[] {REXLOG_INFO("[me3-reg-cache] write-through GPR cache active; verify {}",mode==2);return true;}();
  (void)noted;
  if(g_me3_register_cache_checked>=65536) {
    const auto count=checked.fetch_add(g_me3_register_cache_checked,std::memory_order_relaxed)+g_me3_register_cache_checked;
    g_me3_register_cache_checked=0;
    auto mark=next_report.load(std::memory_order_relaxed);
    if(count>=mark && next_report.compare_exchange_strong(mark,count+10000000,std::memory_order_relaxed))
      REXLOG_INFO("[me3-reg-cache] {} cached reads checked; {} mismatches; fallback {}",count,mismatches.load(),failed.load());
  }
  return failed.load(std::memory_order_relaxed)?0:mode;
}
extern "C" void Me3RegisterCacheMismatch(uint32_t function,uint32_t reg,uint64_t cached,uint64_t actual) {
  failed.store(true,std::memory_order_relaxed);
  if(mismatches.fetch_add(1,std::memory_order_relaxed)<16)
    REXLOG_ERROR("[me3-reg-cache] mismatch sub_{:08X} r{} cached {:016X} actual {:016X}; recovered actual, future calls use stock",function,reg,cached,actual);
}
