// 2026-12-16: ME3 TU6 post effects, before the stock renderer consumes the settings.
#include "me3_postprocess_menu.h"
#include "me3_gyro_settings.h"
#include "renut_engine/gpu/sa2_renut_pacing.h"
#include "renut_engine/gpu/render/render_scale.h"
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/runtime.h>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <bit>
#include <algorithm>
#include <rex/system/kernel_state.h>

REXCVAR_DEFINE_BOOL(me3_motion_blur, true, "ME3", "Retain stock Motion Blur; false disables the UE3 effect at startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_motion_blur_shader_disable, true, "ME3",
    "When Motion Blur is Off, zero camera and object blur scales in the TU6 combined shader uploader")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_depth_of_field, true, "ME3", "Retain stock depth blur; false zeros lens blur without skipping the combined post-process pass")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_postprocess_menu, false, "ME3", "Experimental Graphics rows for next-launch frame cap and post effects")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace me3::postprocess {
namespace {
std::mutex cfg_mutex;
Choices chosen{};
std::filesystem::path cfg_path;

bool ReadChoices(const std::filesystem::path& path,Choices& values) {
  std::FILE* file=std::fopen(path.string().c_str(),"rb");
  if (!file) return false;
  char raw[Choices{}.size()+2]; const size_t count=std::fread(raw,1,sizeof(raw),file);
  const bool ok=std::ferror(file)==0;
  std::fclose(file);
  return ok && DecodeChoices(std::string_view(raw,count),values);
}
bool SaveChoicesLocked(Choices next) {
  if (cfg_path.empty()) return false;
  if (next==chosen) return true;
  auto tmp=cfg_path; tmp+=".tmp";
  std::FILE* file=std::fopen(tmp.string().c_str(),"wb");
  if (!file) return false;
  const auto raw=EncodeChoices(next);
  const bool wrote=std::fwrite(raw.data(),1,raw.size(),file)==raw.size();
  const bool closed=std::fclose(file)==0;
  if (!wrote || !closed || !me3::gyro::CommitSnapshot(cfg_path,tmp)) {
    std::error_code ec;
    std::filesystem::remove(tmp,ec); return false;
  }
  chosen=next;
  return true;
}
}

bool MenuEnabled() { return (REX_PLATFORM_SWITCH || REX_PLATFORM_WIN32) && REXCVAR_GET(me3_postprocess_menu); }
void LoadMenuChoices(rex::Runtime* runtime) {
  if (!MenuEnabled() || !runtime) return;
  std::lock_guard lock(cfg_mutex);
  cfg_path=runtime->user_data_root()/"me3_postprocess.cfg";
  if (!ReadChoices(cfg_path,chosen)) {
    auto backup=cfg_path; backup+=".bak";
    if (ReadChoices(backup,chosen)) REXLOG_WARN("[me3-postprocess] recovered previous menu preferences");
  }
  sa2::renut::SetStartupFrameCap(FrameCapOverride(chosen));
#if REX_PLATFORM_SWITCH
  renut::gpu::SetStartupSwitchRenderHeights(SwitchRenderHeightOverride(chosen,false),SwitchRenderHeightOverride(chosen,true));
#elif REX_PLATFORM_WIN32
  renut::gpu::SetStartupRenderHeight(RenderHeightOverride(chosen));
#endif
}
Choices CurrentMenuChoices() {
  if (!MenuEnabled()) return {};
  std::lock_guard lock(cfg_mutex);
  return chosen;
}
void SetMenuChoice(int slot,int choice) {
  if (!MenuEnabled() || !ValidChoice(slot,choice) || !(GraphicsSlots(REX_PLATFORM_WIN32,REX_PLATFORM_SWITCH)&(1u<<slot))) return;
  std::lock_guard lock(cfg_mutex);
  auto next=chosen; next[slot]=uint8_t(choice);
  if (!SaveChoicesLocked(next)) REXLOG_WARN("[me3-postprocess] menu preference could not be saved");
  else REXLOG_INFO("[me3-postprocess] saved Graphics effect {} choice {} for next launch", slot,choice);
}
void ResetMenuChoices(uint8_t mask) {
  if (!MenuEnabled() || !mask) return;
  std::lock_guard lock(cfg_mutex);
  if (!SaveChoicesLocked(postprocess::ResetChoices(chosen,mask)))
    REXLOG_WARN("[me3-postprocess] menu preferences could not be reset");
}
} // namespace me3::postprocess

namespace {
std::atomic<bool> retain_depth_blur{true};
std::atomic<bool> retain_motion_blur{true};
}
extern "C" void Me3Tu6ApplyDepthBlurClamp(double* near_limit,double* far_limit) {
  const bool retain=retain_depth_blur.load(std::memory_order_relaxed);
  if (retain) return;
  me3::postprocess::ApplyDepthOnlyClamp(false,*near_limit,*far_limit);
  static const bool noted=[] {
    REXLOG_INFO("[me3-postprocess] zeroed shader lens-blur clamps; stock combined pass remains enabled");
    return true;
  }();
  (void)noted;
}

REX_EXTERN(__imp__sub_825E1E28); // Load FSystemSettingsData from UE3 config (this in r3).

// Keep the runtime selection immutable during a game session. Stock settings
// initialization and subsequent preset reloads all pass through this reader.
REX_HOOK_RAW(sub_825E1E28) {
  const uint32_t data=ctx.r3.u32;
  __imp__sub_825E1E28(ctx,base);
  if (!(REX_PLATFORM_SWITCH || REX_PLATFORM_WIN32) || !data) return;
  static const me3::postprocess::Settings settings=me3::postprocess::Effective(
      {REXCVAR_GET(me3_motion_blur),REXCVAR_GET(me3_depth_of_field)},me3::postprocess::CurrentMenuChoices());
  retain_depth_blur.store(settings.depth_of_field,std::memory_order_relaxed);
  retain_motion_blur.store(settings.motion_blur,std::memory_order_relaxed);
  const auto result=me3::postprocess::Apply(base+data,me3::postprocess::kRequired,settings);
  static std::atomic_flag motion_logged=ATOMIC_FLAG_INIT;
  if (result.motion_blur && !motion_logged.test_and_set(std::memory_order_relaxed))
    REXLOG_INFO("[me3-postprocess] MotionBlur disabled in TU6 SystemSettings");
}


// TU6 FMotionBlurShaderParameters::Set, used by all eight combined shader
// permutations. The stock SystemSettings flag alone does not silence this path.
REX_EXTERN(__imp__sub_825F5A68);
REX_EXTERN(__imp__sub_82B644D0); // Pixel float constants: byte offset, byte count, guest data.
extern "C" bool Me3LocalCampaignMonitorReadRange(uint32_t,uint32_t);
namespace {
uint32_t MotionRead32(const uint8_t* mem,uint32_t at) {
  uint32_t v;std::memcpy(&v,mem+at,4);return __builtin_bswap32(v);
}
void MotionPut32(uint8_t* mem,uint32_t at,uint32_t v) {
  v=__builtin_bswap32(v);std::memcpy(mem+at,&v,4);
}
uint16_t MotionRead16(const uint8_t* mem,uint32_t at) {
  return uint16_t(uint16_t(mem[at])<<8|mem[at+1]);
}
}
REX_HOOK_RAW(sub_825F5A68) {
  const uint32_t parameters=ctx.r3.u32,view=ctx.r5.u32,sp=ctx.r1.u32;
  const bool disable=REXCVAR_GET(me3_motion_blur_shader_disable) &&
      !retain_motion_blur.load(std::memory_order_relaxed);
  uint32_t camera_register=0,camera_bytes=0,object_register=0,object_bytes=0;
  float aspect_inverse=0;
  bool valid=false;
  if(disable && sp>=0x100 && !(sp&15) &&
     Me3LocalCampaignMonitorReadRange(parameters,0x1C) &&
     Me3LocalCampaignMonitorReadRange(view,0x54)) {
    const auto width=MotionRead32(base,view+0x4C),height=MotionRead32(base,view+0x50);
    if(width && width<=16384 && height && height<=16384) {
      camera_register=MotionRead16(base,parameters+0x10);
      camera_bytes=std::min<uint32_t>(16,MotionRead16(base,parameters+0x12));
      object_register=MotionRead16(base,parameters+0x14);
      object_bytes=std::min<uint32_t>(16,MotionRead16(base,parameters+0x16));
      const float aspect=float(width)/float(height);
      aspect_inverse=1.0f/aspect; // Same two single-rounded divisions as the guest.
      auto* heap=REX_KERNEL_MEMORY()->LookupHeap(sp-0x100);
      const auto write=static_cast<unsigned>(rex::memory::PageAccess::kReadWrite);
      valid=heap && (static_cast<unsigned>(heap->QueryRangeAccess(sp-0x100,sp-1))&write)==write;
    }
  }
  __imp__sub_825F5A68(ctx,base);
  if(!valid || (!camera_bytes && !object_bytes))return;
  // Reissue only the two named motion vectors after the stock shader binding.
  // Static/camera z/w (zero) and dynamic/object z/w (stock 0.1 thresholds/aspect) remain
  // exact. Keep max-velocity divisions, matrices, clamp and mask uploads stock.
  rex::CallFrame call(ctx);
  call.ctx.r1.u64=sp-0x100;
  MotionPut32(base,sp-0x100,sp);
  const uint32_t data=sp-0x100+0x70;
  const auto upload=[&](uint32_t offset,uint32_t bytes,float z,float w) {
    if(!bytes)return;
    MotionPut32(base,data,0);MotionPut32(base,data+4,0);
    MotionPut32(base,data+8,std::bit_cast<uint32_t>(z));
    MotionPut32(base,data+12,std::bit_cast<uint32_t>(w));
    call.ctx.r3.u64=offset;call.ctx.r4.u64=bytes;call.ctx.r5.u64=data;
    __imp__sub_82B644D0(call.ctx,base);
  };
  upload(camera_register,camera_bytes,0.0f,0.0f);
  upload(object_register,object_bytes,0.1f,aspect_inverse*0.1f);
  static std::atomic_flag noted=ATOMIC_FLAG_INIT;
  if(!noted.test_and_set(std::memory_order_relaxed))
    REXLOG_INFO("[me3-postprocess] Motion Blur Off: camera and object shader velocity scales zeroed");
}
