// ME3 TU6 offline menu presentation, 2026-12-16.
// Match the exact Flash connect-button call; do not spoof authentication or
// entitlement results. See work/me3_network_bypass_notes_1215.md.
#include "me3_reaper_save_observer.h"
#include "me3_gaw_pin_model.h"
#include "me3_gaw_projection.h"
#include "renut_engine/gpu/render/render_scale.h"
#include <rex/platform.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <cstdint>
#include <cstring>

REXCVAR_DEFINE_BOOL(me3_offline_menu, false, "ME3",
                    "With offline UI cancellation, hide the EA connect button and main-menu Online Pass warning")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DECLARE(bool, me3_offline_ui_cancel);

REXCVAR_DEFINE_BOOL(me3_menu_hide_ea_footer, false, "ME3",
                    "Hide the disconnected main-menu Connect to EA Servers footer and deactivate its local prompt")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_menu_hide_multiplayer, false, "ME3",
                    "Hide the Multiplayer entry from the TU6 main menu (offline Switch profile)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_menu_local_ticker, false, "ME3",
                    "Replace only the disconnected main-menu ticker text with the local port greeting")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_menu_campaign_war_assets, false, "ME3",
                    "Append a local loaded-career military score from the War Assets terminal to the disconnected ticker")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_title_hd, false, "ME3",
                    "Render only the main-menu 3D scene at at least 720p (Windows and Switch; the Switch otherwise renders "
                    "at sa2_render_height_*)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_title_hd_height, 720, "ME3",
                     "me3_title_hd: the lowest height the main-menu 3D scene is drawn at (360, 480, 540, 720, 1080); "
                     "a higher configured scale stays")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly)
    .range(360, 1080);
REXCVAR_DEFINE_BOOL(me3_gfx_string_log, false, "ME3",
                    "Diagnostic (2026-12-19): log the UTF-16 code units of every string the game passes to a Flash movie "
                    "(UProperty -> GFxValue, type 5) that holds a non-ASCII character, plus a periodic count. "
                    "Used to find why an imported ME2 career's Cyrillic first name draws as squares")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DECLARE(uint32_t, user_language);
REXCVAR_DECLARE(bool, me3_menu_reaper_preview_continue);
REX_EXTERN(__imp__sub_8248A970);  // UE3 EX_FinalFunction, this / FFrame / result.
REX_EXTERN(__imp__sub_824659D8);  // FString::operator+=(const TCHAR*).
REX_EXTERN(__imp__sub_8248B668);  // UE3 EX_True: this / FFrame / result.

REX_EXTERN(__imp__sub_82B4AA98);  // UGFxMovie::execActionScriptVoid, this / FFrame / result.
REX_EXTERN(__imp__sub_82B3AA38);  // UProperty -> GFxValue, property / input / output / movie / direction.
REX_EXTERN(__imp__sub_82E10AE8);  // SFXGUIMovieLegacyAdapter text set: this / FString* path / FString* text / bHTML.
REX_EXTERN(__imp__sub_82B45DB8);  // GFx String from const wchar_t* (UTF-16 -> UTF-8): out / wchar_t*. The common string boundary.
REX_EXTERN(__imp__sub_82B4BF98);  // GFx SetMember: object / ? / const wchar_t* member / GFxValue* value (type 5 = string).
REX_EXTERN(__imp__sub_82B4C508);  // GFx SetText: GFxValue* / FString* text / html.
REX_EXTERN(__imp__sub_831B9FA8);  // GFx array element set: array / ? / index / GFxValue* value.
REX_EXTERN(__imp__sub_82E10298);  // Legacy adapter invoke: this / const wchar_t* method / TArray<arg 0x1C bytes>* (type at +0x18, 2 = FString at +0).

extern "C" void Me3ReaperMonitorTravel();
extern "C" void Me3GfxScanStart(uint8_t* base);
namespace {
thread_local uint32_t title_hd_handler=0;
thread_local uint32_t title_hd_departing=0;
}
extern "C" void Me3TitleRenderTravel() {
  Me3ReaperMonitorTravel();
  if (!REXCVAR_GET(me3_title_hd)) return;
  if (title_hd_handler) title_hd_departing=title_hd_handler;
  title_hd_handler=0;
  renut::gpu::SetMe3TitleRenderActive(false);
}
extern "C" bool Me3LocalCampaignMonitorReadRange(uint32_t,uint32_t);
extern "C" bool Me3LocalCampaignMonitorIsRtt(const uint8_t*,uint32_t);
extern "C" bool Me3LocalCampaignMonitorPaint(PPCContext&,uint8_t*,uint32_t,bool,bool,bool,
                                               const me3::gaw_candidate::Pin*,size_t,const me3::reaper_map::Regions&,unsigned);
namespace {
thread_local int reaper_title_state=-1;
thread_local bool reaper_clip_visible=false;
thread_local unsigned reaper_calibration_copy=0;
struct ReaperOwner {uint32_t handler=0,computer=0;};
thread_local ReaperOwner reaper_owner{};
struct ReaperSync {
  uint32_t handler=0, left=0, left_script=0, right_script=0, state_offset=0;
};
thread_local ReaperSync reaper_sync{};
struct ReaperPaintBinding {
  uint32_t handler=0, right_offset=0, display_offset=0, right=0, movie=0;
  unsigned offline_copy=0;
};
thread_local ReaperPaintBinding reaper_paint_binding{};
thread_local uint32_t reaper_candidate_setter=0;
thread_local uint32_t reaper_departing=0, reaper_left_caller=0;
void SelectReaperTitle(uint32_t self) {
  if (reaper_sync.handler!=self) {
    reaper_sync={};
    reaper_sync.handler=self;
    reaper_owner={};
    reaper_paint_binding={};
  }
}
struct ReaperTitleScope {
  int previous;
  bool previous_paint;
  unsigned previous_calibration;
  uint32_t previous_setter;
  explicit ReaperTitleScope(int observed,uint32_t setter) : previous(reaper_title_state), previous_paint(reaper_clip_visible),
      previous_calibration(reaper_calibration_copy), previous_setter(reaper_candidate_setter) {
    reaper_title_state=observed;reaper_clip_visible=false;reaper_calibration_copy=0;reaper_candidate_setter=setter;
  }
  ~ReaperTitleScope() {
    reaper_title_state=previous;reaper_clip_visible=previous_paint;reaper_calibration_copy=previous_calibration;
    reaper_candidate_setter=previous_setter;
  }
};
thread_local bool hide_connect_boolean = false;
thread_local bool local_ticker_scope = false;
bool Enabled() {
  static const bool enabled = REXCVAR_GET(me3_offline_menu) && REXCVAR_GET(me3_offline_ui_cancel);
  return enabled;
}
uint32_t Load32(const uint8_t* base, uint32_t va) {
  uint32_t value; std::memcpy(&value, base+va, 4); return __builtin_bswap32(value);
}
void Store32(uint8_t* base, uint32_t va, uint32_t value) {
  value = __builtin_bswap32(value); std::memcpy(base+va, &value, 4);
}
bool IsConnectButtonCall(const uint8_t* base, uint32_t frame) {
  if (!frame) return false;
  const uint32_t code = Load32(base, frame+0x1C);
  constexpr char path[] = "_root.mcConnectButton.SetConnectButtonState";
  // The mapped AS wrapper passes one literal method path, including NUL.
  return code && base[code] == 0x1F &&
         std::memcmp(base+code+1, path, sizeof(path)) == 0 && base[code+1+sizeof(path)] == 0x16;
}
struct CallScope {
  bool previous;
  explicit CallScope(bool match) : previous(hide_connect_boolean) { hide_connect_boolean = match; }
  ~CallScope() { hide_connect_boolean = previous; }
};
// Both stock methods read the *same* MessagingComputer instance field in
// their tested branches. Resolve and match the actual live widget, not just
// the last handler pointer; title reload/load/New Game also invalidate it.
uint32_t ReaperComputer(uint8_t* mem,uint32_t self,uint32_t first,uint32_t second) {
  const uint32_t prop=Load32(mem,first);
  if (!prop || prop!=Load32(mem,second) || !Me3LocalCampaignMonitorReadRange(prop,0x60))return 0;
  const uint32_t offset=Load32(mem,prop+0x5C);
  if (!offset || offset>=0x1000 || (offset&3) || self>UINT32_MAX-offset ||
      !Me3LocalCampaignMonitorReadRange(self+offset,4))return 0;
  return Load32(mem,self+offset);
}

// A late scan completion must not address an obsolete GFx pointer. Walk the
// exact verified stock setters to bind (title handler -> right -> live RTT).
bool LiveCheckedProperty(uint8_t* mem,uint32_t object,uint32_t prop,uint32_t& offset,uint32_t& value) {
  if(!Me3LocalCampaignMonitorReadRange(prop,0x60))return false;
  offset=Load32(mem,prop+0x5C);
  if(!offset || offset>=0x1000 || (offset&3) || object>UINT32_MAX-offset ||
      !Me3LocalCampaignMonitorReadRange(object+offset,4))return false;
  value=Load32(mem,object+offset);
  return value!=0;
}
void BindReaperPaint(uint8_t* mem,uint32_t movie) {
  if(!REXCVAR_GET(me3_menu_reaper_preview_continue))return;
  reaper_paint_binding={};
  auto body=[&](uint32_t fn,uint32_t size) -> uint32_t {
    if(!Me3LocalCampaignMonitorReadRange(fn,0x54) || Load32(mem,fn+0x50)!=size)return 0;
    const auto s=Load32(mem,fn+0x4C);
    return Me3LocalCampaignMonitorReadRange(s,size)?s:0;
  };
  const auto handler=reaper_sync.handler, left=body(reaper_candidate_setter,0x5B);
  if(!handler || !left || mem[left+0x26]!=0x19 || mem[left+0x27]!=0x62 ||
     mem[left+0x3B]!=0x1C || mem[left+0x57]!=0x16 ||
     Load32(mem,left+0x0A)!=Load32(mem,left+0x2C))return;
  const auto right_body=body(Load32(mem,left+0x40),0x46);
  uint32_t right_offset=0,right=0,display_offset=0,display=0;
  if(!right_body || mem[right_body+0x11]!=0x19 || mem[right_body+0x12]!=0x62 ||
     mem[right_body+0x26]!=0x1C || mem[right_body+0x42]!=0x16 ||
     Load32(mem,right_body+0x0A)!=Load32(mem,right_body+0x17) ||
     !LiveCheckedProperty(mem,handler,Load32(mem,left+0x2C),right_offset,right) ||
     !LiveCheckedProperty(mem,right,Load32(mem,right_body+0x17),display_offset,display) ||
     display!=movie)return;
  reaper_paint_binding={handler,right_offset,display_offset,right,movie,reaper_calibration_copy};
}
// In the exact stock state-0 path this one no-argument call only closes the
// physical right monitor. Skip it only after the same disconnected movie
// has confirmed our local map and taken ownership. The original state write,
// ticker update, callbacks and remaining bytecode execute unchanged.
bool KeepOwnedReaperMonitor(PPCContext& ctx,uint8_t* mem) {
  if (!reaper_owner.handler || ctx.r3.u32!=reaper_owner.handler || !ctx.r4.u32) return false;
  const uint32_t self=ctx.r3.u32,frame=ctx.r4.u32;
  const uint32_t code=Load32(mem,frame+0x1C),node=Load32(mem,frame+0x14);
  constexpr uint32_t call=0x185;
  if (code<call || !node || self!=Load32(mem,frame+0x18))return false;
  const uint32_t script=Load32(mem,node+0x4C);
  if (script!=code-call || !Me3LocalCampaignMonitorReadRange(script,0x1D8) ||
      Load32(mem,node+0x50)!=0x1D8 || mem[script+0x17C]!=0x0A ||
      mem[script+0x180]!=0 || mem[script+0x184]!=0x1C ||
      mem[script+0x18D]!=0x16 || mem[script+0x18E]!=0x0F)return false;
  const uint32_t state_prop=Load32(mem,script+0x41);
  if (!state_prop || state_prop!=Load32(mem,script+0x4B) ||
      !Me3LocalCampaignMonitorReadRange(state_prop,0x60))return false;
  const uint32_t state_offset=Load32(mem,state_prop+0x5C);
  if(!state_offset || state_offset>=0x1000 || self>UINT32_MAX-state_offset ||
     !Me3LocalCampaignMonitorReadRange(self+state_offset,1) || mem[self+state_offset]!=0)return false;
  const uint32_t fn=Load32(mem,code+4);
  if(!Me3LocalCampaignMonitorReadRange(fn,0x54) || Load32(mem,fn+0x50)!=0x56)return false;
  const uint32_t close=Load32(mem,fn+0x4C);
  if(!Me3LocalCampaignMonitorReadRange(close,0x56) || mem[close]!=0x07 ||
     mem[close+2]!=0x53 || mem[close+0x29]!=0x1C || mem[close+0x34]!=0x19 ||
     mem[close+0x49]!=0x1C || mem[close+0x52]!=0x16 || mem[close+0x55]!=0x53)return false;
  const auto right=ReaperComputer(mem,self,close+0x0B,close+0x3A);
  if(!right || right!=reaper_owner.computer)return false;
  Store32(mem,frame+0x1C,code+9);
  REXLOG_INFO("[me3-gaw] kept local right monitor open across stock state-0 visual close");
  return true;
}

// Lift only the stock local animation call out of the verified title script.
// It emits Kismet OpenRightComputer (SetFloat -> Interp -> Wwise), not the
// connected-case calls that follow it. Reuse the stock no-argument opcode,
// restore only our temporary code pointer and do not touch online state.
void MaybeOpenLocalReaperMonitor(PPCContext& ctx,uint8_t* mem,uint32_t self,uint32_t frame) {
  if (self==reaper_departing || self!=reaper_sync.handler || !reaper_sync.left ||
      !reaper_sync.right_script || !reaper_sync.state_offset ||
      self>UINT32_MAX-reaper_sync.state_offset ||
      !Me3LocalCampaignMonitorReadRange(self+reaper_sync.state_offset,1)) return;
  const auto state=mem[self+reaper_sync.state_offset]; // The real disconnected byte, never written.
  if (state!=0 && state!=4) return;
  const auto left_script=reaper_sync.left_script, script=reaper_sync.right_script;
  if (!Me3LocalCampaignMonitorReadRange(left_script,0x58) ||
      ReaperComputer(mem,self,left_script+0x0B,left_script+0x3C)!=reaper_sync.left ||
      !Me3LocalCampaignMonitorReadRange(script,0x1D8)) return;
  constexpr uint32_t use=0xA2;
  if (mem[script+use]!=0x1C || mem[script+use+9]!=0x16 || mem[script+use+10]!=0x1C) {
    REXLOG_INFO("[me3-gaw] local open deferred: title opener opcode did not match");return;
  }
  // EX_FinalFunction copies eight bytes and uses the low word (ld; slwi r6,r10,0).
  // On the big-endian Xbox the live guest UFunction address is at operand+4.
  const uint32_t fn=Load32(mem,script+use+5);
  if (!Me3LocalCampaignMonitorReadRange(fn,0x54) || Load32(mem,fn+0x50)!=0x58) {
    REXLOG_INFO("[me3-gaw] local open deferred: opener UFunction did not match");return;
  }
  const uint32_t open=Load32(mem,fn+0x4C);
  if (!Me3LocalCampaignMonitorReadRange(open,0x58) || mem[open]!=0x07 ||
      mem[open+1]!=0 || mem[open+2]!=0x55 || mem[open+0x2A]!=0x1C ||
      mem[open+0x36]!=0x19 || mem[open+0x4B]!=0x1C ||
      mem[open+0x54]!=0x16 || mem[open+0x55]!=0x04 || mem[open+0x57]!=0x53) {
    REXLOG_INFO("[me3-gaw] local open deferred: opener script fingerprint did not match");return;
  }
  const uint32_t right=ReaperComputer(mem,self,open+0x0B,open+0x3C);
  if (!right) {REXLOG_INFO("[me3-gaw] local open deferred: missing right monitor instance");return;}
  if (reaper_owner.handler==self && reaper_owner.computer==right) return;
  const uint32_t current=Load32(mem,frame+0x1C);
  Store32(mem,frame+0x1C,script+use+1);
  rex::CallFrame render(ctx);
  render.ctx.r3.u64=self;render.ctx.r4.u64=frame;render.ctx.r5.u64=0;
  __imp__sub_8248A970(render.ctx,mem);
  Store32(mem,frame+0x1C,current);
  reaper_owner={self,right};
  REXLOG_INFO("[me3-gaw] requested stock local right-monitor opening animation after stock left-open event");
}

// Actual stock OpenMenuComputer -> left RTT OpenComputer() branch, not the
// preceding message-box/login work or a timer. The caller's FFrame Object is
// the main-menu handler, while this inner call's context is its left computer.
bool ObserveStockLeftOpen(PPCContext& ctx,uint8_t* mem) {
  if (!reaper_left_caller) return false;
  const uint32_t frame=ctx.r4.u32,left=ctx.r3.u32;
  if (!left || !Me3LocalCampaignMonitorReadRange(frame,0x20)) return false;
  const uint32_t code=Load32(mem,frame+0x1C),node=Load32(mem,frame+0x14);
  const uint32_t self=Load32(mem,frame+0x18);
  if (!self || self==reaper_departing || code<0x4C ||
      !Me3LocalCampaignMonitorReadRange(node,0x54)) return false;
  const uint32_t s=Load32(mem,node+0x4C);
  if (s!=code-0x4C || Load32(mem,node+0x50)!=0x58 ||
      !Me3LocalCampaignMonitorReadRange(s,0x58) ||
      mem[s]!=0x07 || mem[s+2]!=0x55 || mem[s+0x2A]!=0x1C ||
      mem[s+0x36]!=0x19 || mem[s+0x4B]!=0x1C || mem[s+0x54]!=0x16 ||
      mem[s+0x55]!=0x04 || mem[s+0x57]!=0x53) return false;
  // Left and right wrapper layouts match byte-for-byte; distinguish the
  // caller's actual branch using the stock left RTT implementation operand.
  const uint32_t fn=Load32(mem,code+4);
  if (!Me3LocalCampaignMonitorReadRange(fn,0x54) || Load32(mem,fn+0x50)!=0x70) return false;
  const uint32_t body=Load32(mem,fn+0x4C);
  if (!Me3LocalCampaignMonitorReadRange(body,0x70) ||
      mem[body]!=0x19 || mem[body+0x41]!=0 || mem[body+0x4C]!=0x65 ||
      mem[body+0x55]!=1 || mem[body+0x56]!=0xAF ||
      mem[body+0x57]!=0x21 || mem[body+0x61]!=0x14 || mem[body+0x6C]!=0x27 ||
      mem[body+0x6F]!=0x53) return false;
  // The RTT implementation and the right subclass share shape. The exact
  // left-only FFrame predecessor set by CloseEANetworking distinguishes them.
  if (reaper_left_caller!=self || ReaperComputer(mem,self,s+0x0B,s+0x3C)!=left) return false;
  SelectReaperTitle(self);
  __imp__sub_8248A970(ctx,mem);
  reaper_sync.left=left;
  reaper_sync.left_script=s;
  REXLOG_INFO("[me3-gaw] stock left-monitor local opening observed; right ready {}",reaper_sync.right_script!=0);
  MaybeOpenLocalReaperMonitor(ctx,mem,self,frame);
  return true;
}
bool ObserveLeftCaller(PPCContext& ctx,uint8_t* mem) {
  if (!me3::reaper_map::ObserverEnabled()) return false;
  const uint32_t frame=ctx.r4.u32,self=ctx.r3.u32;
  if (!self || self==reaper_departing || !frame) return false;
  const uint32_t code=Load32(mem,frame+0x1C);
  const uint32_t page=code&0xFFF;
  constexpr uint8_t before[]={0x27,0x16,0x1C}, after[]={0x16,0x04,0x0B,0x53};
  if (code<0xE2 || page<3 || page>0x1000-12 ||
      std::memcmp(mem+code-3,before,sizeof(before)) ||
      std::memcmp(mem+code+8,after,sizeof(after)) || Load32(mem,frame+0x18)!=self) return false;
  const uint32_t node=Load32(mem,frame+0x14);
  if (!Me3LocalCampaignMonitorReadRange(node,0x54)) return false;
  const uint32_t s=Load32(mem,node+0x4C);
  if (s!=code-0xE2 || Load32(mem,node+0x50)!=0xEE ||
      !Me3LocalCampaignMonitorReadRange(s,0xEE) || mem[s]!=0x64 ||
      mem[s+0xC0]!=0x14 || mem[s+0xCC]!=0x1C || mem[s+0xD6]!=0x1C ||
      mem[s+0xDF]!=0x27 || mem[s+0xE0]!=0x16 || mem[s+0xE1]!=0x1C ||
      mem[s+0xEA]!=0x16 || mem[s+0xEB]!=0x04 || mem[s+0xED]!=0x53) return false;
  struct LeftCall {
    uint32_t previous;
    explicit LeftCall(uint32_t h):previous(reaper_left_caller){reaper_left_caller=h;}
    ~LeftCall(){reaper_left_caller=previous;}
  } scope(self);
  __imp__sub_8248A970(ctx,mem);
  return true;
}
// Only the common final SetConnectButtonState call in the real TU6
// BioSFHandler_MainMenu.SetOnlineState script. Temporarily alter its local UI
// Boolean, so the stock setter disables both Flash and the gamepad callback.
bool HideDisconnectedFooter(PPCContext& ctx, uint8_t* mem) {
  static const bool enabled=REXCVAR_GET(me3_menu_hide_ea_footer);
  const uint32_t frame=ctx.r4.u32, self=ctx.r3.u32;
  const bool reaper=me3::reaper_map::ObserverEnabled() && self!=reaper_departing;
  bool title_hd=false;
  title_hd=REXCVAR_GET(me3_title_hd);
  if ((!enabled && !reaper && !title_hd) || !frame || !self) return false;
  const uint32_t code=Load32(mem,frame+0x1C);
  constexpr uint32_t call=0x1B9, script_size=0x1D8;
  if (code<call || (code&0xFFF)<4 || (code&0xFFF)>0x1000-31) return false;
  constexpr uint8_t before[]={0x06,0x01,0xB8,0x1C};
  constexpr uint8_t after[]={0x16,0x04,0x0B,0x53};
  if (std::memcmp(mem+code-4,before,sizeof(before)) || mem[code+8]!=0 || mem[code+17]!=0x2D ||
      mem[code+18]!=0 || std::memcmp(mem+code+27,after,sizeof(after))) return false;
  const uint32_t node=Load32(mem,frame+0x14), locals=Load32(mem,frame+0x20);
  if (!node || !locals || self!=Load32(mem,frame+0x18)) return false;
  const uint32_t script=Load32(mem,node+0x4C);
  if (script!=code-call || Load32(mem,node+0x50)!=script_size ||
      mem[script+0x1D]!=0x14 || mem[script+0x1E]!=0x2D || mem[script+0x1F]!=0 ||
      mem[script+0x3C]!=0x05 || mem[script+0x45]!=0 || mem[script+0x46]!=0x61) return false;
  const uint32_t state_prop=Load32(mem,script+0x41), visible_prop=Load32(mem,code+23);
  const uint32_t label_prop=Load32(mem,code+13);
  if (!state_prop || !visible_prop || !label_prop || state_prop!=Load32(mem,script+0x4B) ||
      visible_prop!=Load32(mem,script+0x24)) return false;
  const uint32_t state_offset=Load32(mem,state_prop+0x5C);
  const uint32_t visible_offset=Load32(mem,visible_prop+0x5C), mask=Load32(mem,visible_prop+0x80);
  const uint32_t label_offset=Load32(mem,label_prop+0x5C);
  if (!state_offset || state_offset>=0x1000 || visible_offset>=0x100 || (visible_offset&3) ||
      label_offset>0xF4 || (label_offset&3) || (visible_offset>=label_offset && visible_offset<label_offset+12) ||
      !mask || (mask&(mask-1))) return false;
  // The verifier above confirms the same real stock title call that already
  // drives the working footer and local right monitor. Do not let a callback
  // from a handler that is already leaving re-arm the renderer mid-travel.
  if (title_hd && self!=title_hd_departing && self!=title_hd_handler) {
    title_hd_handler=self;
    renut::gpu::SetMe3TitleRenderActive(true);
    REXLOG_INFO("[me3-title-hd] verified stock title presentation entered");
  }
  const uint8_t state=mem[self+state_offset];  // Stock byte; never changed here.
  // Observe the actual stock disconnected state; own renderer clip only. This
  // is independent of footer visibility and does not change any network state.
  const bool offline=state==0 || state==4;
  if (reaper) {
    SelectReaperTitle(self);
    if (!offline) { reaper_owner={}; reaper_sync.right_script=0; reaper_paint_binding={}; }
  }
  ReaperTitleScope map_scope(reaper?state:-1,
      reaper && REXCVAR_GET(me3_menu_reaper_preview_continue)?Load32(mem,code+4):0);
  if (reaper) REXLOG_INFO("[me3-gaw] stock title presentation scoped: state {} offline {}",unsigned(state),offline);
  const auto refresh_right=[&] {
    if (!reaper || !offline) return;
    reaper_sync.right_script=reaper_clip_visible?script:0;
    reaper_sync.state_offset=state_offset;
    MaybeOpenLocalReaperMonitor(ctx,mem,self,frame);
  };
  const auto stock_only=[&] {
    if (!reaper) return false;
    __imp__sub_8248A970(ctx,mem);
    refresh_right();
    return true;
  };
  if (!offline || !enabled) return stock_only();
  const uint32_t slot=locals+visible_offset;
  const uint32_t value=Load32(mem,slot);
  if (!(value&mask)) return stock_only();
  // Console Flash has a separate status text field. Give the stock setter an
  // empty local FString as well as false; neither argument owns transferred data.
  const uint32_t label=locals+label_offset;
  const uint32_t data=Load32(mem,label), units=Load32(mem,label+4), capacity=Load32(mem,label+8);
  if (!data || !units || units>512 || capacity<units || capacity>0x7FFFFFFF) return stock_only();
  struct RestoreLocals {
    uint8_t* mem;
    uint32_t slot,mask,label;
    uint8_t text[12];
    ~RestoreLocals() {
      std::memcpy(mem+label,text,sizeof(text));
      Store32(mem,slot,Load32(mem,slot)|mask);
    }
  } restore{mem,slot,mask,label,{}};
  std::memcpy(restore.text,mem+label,sizeof(restore.text));
  std::memset(mem+label,0,sizeof(restore.text));
  Store32(mem,slot,value&~mask);
  // Only for the original footer call whose disconnected prompt we actually
  // hid here. No button or EA state is owned by the joke's separate movie clip.
  if (reaper) reaper_calibration_copy=REXCVAR_GET(user_language)==12 ? 2 : 1;
  __imp__sub_8248A970(ctx,mem);
  refresh_right();
  static std::atomic_flag noted=ATOMIC_FLAG_INIT;
  if (!noted.test_and_set(std::memory_order_relaxed))
    REXLOG_INFO("[me3-offline-menu] disconnected EA footer hidden using stock visibility");
  return true;
}

// Scope a read-only observation to the four exact TU6 scripts. The offsets are
// runtime VM offsets (cooked UObject operands expand to 8 bytes).
struct ByteAt { uint16_t offset; uint8_t value; };
template <size_t N>
bool CampaignScriptMatches(const uint8_t* mem, uint32_t frame, uint32_t code,
                           uint32_t size, uint32_t entry, const ByteAt (&bytes)[N]) {
  if (!frame || code < entry || !mem) return false;
  const uint32_t node = Load32(mem, frame+0x14);
  if (!node || Load32(mem, node+0x50) != size) return false;
  const uint32_t script = Load32(mem, node+0x4C);
  if (!script || script != code-entry || script > UINT32_MAX-size) return false;
  for (const auto& b : bytes) if (b.offset >= size || mem[script+b.offset] != b.value) return false;
  return true;
}
void ObserveTitlePanelLifecycle(uint8_t* mem,uint32_t frame) {
  bool observe=me3::reaper_map::ObserverEnabled();
  observe=observe || REXCVAR_GET(me3_title_hd);
  if (!observe || !frame) return;
  const uint32_t code=Load32(mem,frame+0x1C);
  // TU6 19472: stock panel removal reaches GetOnlineSubsystem unconditionally.
  // Read its script address/signature only; neither intercept nor redirect the call.
  constexpr ByteAt removed[]={{0,0x64},{0x0B,0x59},{0x59,0x0F},{0x63,0x12},{0x64,0x20},
      {0x6E,0x0A},{0x78,0x1C},{0x81,0x16},{0x175,0x64},{0x181,0x19},{0x196,0x1C},{0x1C4,0x53}};
  if (CampaignScriptMatches(mem,frame,code,0x1C5,0x79,removed)) {
    Me3TitleRenderTravel();  // also Me3ReaperMonitorTravel
    title_hd_departing=0;
    // A genuinely fresh title handler may now reuse this guest address.
    reaper_departing=0;
  }
}
bool CampaignAssetsEnabled() {
  static const bool enabled = REXCVAR_GET(me3_menu_campaign_war_assets);
  return enabled;
}
struct CampaignSnapshot {
  uint32_t generation = 0;
  bool save_loaded = false;
  int32_t score = -1;
  bool inside_terminal = false;
  void Clear() {
    ++generation;
    save_loaded = false;
    score = -1;
  }
};
// Stock script VM runs these paths on the game thread. No persistence or guest
// writes: absent/mismatched transitions fail closed to the stock title display.
thread_local CampaignSnapshot campaign_snapshot;

bool ObserveCampaignAssets(PPCContext& ctx, uint8_t* mem, uint32_t frame) {
  const bool reaper_enabled=me3::reaper_map::ObserverEnabled();
  bool title_hd=false;
  title_hd=REXCVAR_GET(me3_title_hd);
  if ((!CampaignAssetsEnabled() && !reaper_enabled && !title_hd) || !frame) return false;
  const uint32_t code = Load32(mem, frame+0x1C);
  constexpr ByteAt new_game[] = {
    {0x00,0x0B}, {0x0C,0x07}, {0x0E,0x36}, {0x58,0x04}, {0x59,0x0B},
    {0x64,0x2E}, {0x6D,0x12}, {0x6E,0x20}, {0x82,0x1C}, {0x8B,0x16},
    {0x8C,0x14}, {0x8D,0x19}, {0x8E,0x5E}, {0xA2,0x2D}, {0xAC,0x28}, {0x217,0x53}
  };
  if (CampaignScriptMatches(mem, frame, code, 0x218, 0x83, new_game)) {
    if (title_hd) Me3TitleRenderTravel();
    Me3ReaperMonitorTravel();
    campaign_snapshot.Clear();
    if (reaper_enabled) me3::reaper_map::ObserverInvalidate();
    return false;
  }
  constexpr ByteAt load[] = {
    {0x00,0x07}, {0x02,0xA2}, {0x03,0x2D}, {0x04,0x35}, {0x20,0x1C},
    {0x45,0x16}, {0x46,0x14}, {0x51,0x27}, {0x52,0x1C}, {0x5B,0x35},
    {0x6E,0x10}, {0x6F,0x25}, {0x70,0x35}, {0x83,0x10}, {0x84,0x25},
    {0x85,0x35}, {0xA1,0x16}, {0xA2,0x04}, {0xA3,0x0B}, {0xA4,0x53}
  };
  if (CampaignScriptMatches(mem, frame, code, 0xA5, 0x53, load)) {
    // Inside LoadSaveFromCallback's stock success branch, just as it hands the
    // selected save to LoadSaveGame. No assets are captured until real War Assets
    // executes against a loaded game world and returns a nonnegative result.
    if (title_hd) Me3TitleRenderTravel();
    Me3ReaperMonitorTravel();
    campaign_snapshot.Clear();
    me3::reaper_map::ScopedSelectedLoad reaper_load(reaper_enabled);
    const auto generation = campaign_snapshot.generation;
    __imp__sub_8248A970(ctx, mem);
    if (campaign_snapshot.generation == generation) campaign_snapshot.save_loaded = true;
    return true;
  }
  if (!CampaignAssetsEnabled() || !campaign_snapshot.save_loaded) return false;
  constexpr ByteAt terminal[] = {
    {0x00,0x04}, {0x01,0x19}, {0x02,0x62}, {0x0B,0x00}, {0x0C,0x0A},
    {0x15,0x00}, {0x16,0x1C}, {0x1F,0x16}, {0x20,0x04}, {0x21,0x3A}, {0x2A,0x53}
  };
  if (CampaignScriptMatches(mem, frame, code, 0x2B, 0x17, terminal)) {
    struct TerminalScope {
      bool previous = campaign_snapshot.inside_terminal;
      TerminalScope() { campaign_snapshot.inside_terminal = true; }
      ~TerminalScope() { campaign_snapshot.inside_terminal = previous; }
    } scope;
    __imp__sub_8248A970(ctx, mem);
    return true;
  }
  if (!campaign_snapshot.inside_terminal || !ctx.r5.u32) return false;
  constexpr ByteAt military[] = {
    {0x00,0x0F}, {0x01,0x5C}, {0x0A,0x1C}, {0x13,0x24}, {0x14,0x00},
    {0x15,0x4A}, {0x16,0x16}, {0x17,0x0F}, {0x18,0x5C}, {0x21,0x1C},
    {0x2A,0x24}, {0x2B,0x06}, {0x2C,0x4A}, {0x2D,0x16}, {0x2E,0x04},
    {0x2F,0x92}, {0x30,0x5C}, {0x39,0x5C}, {0x42,0x16}, {0x43,0x04},
    {0x44,0x3A}, {0x4D,0x53}
  };
  if (!CampaignScriptMatches(mem, frame, code, 0x4E, 0x0B, military)) return false;
  const uint32_t target = Load32(mem, code);
  if (!target || target != Load32(mem, code+0x17)) return false;
  const uint32_t result_address = ctx.r5.u32;
  const auto generation = campaign_snapshot.generation;
  __imp__sub_8248A970(ctx, mem);
  if (campaign_snapshot.generation == generation) {
    const uint32_t score = Load32(mem, result_address);
    // INT_MAX bounds the nonnegative guest INT; reject stock -1/no-world.
    const bool first = campaign_snapshot.score < 0;
    campaign_snapshot.score = score <= 0x7FFFFFFFu ? static_cast<int32_t>(score) : -1;
    if (first && campaign_snapshot.score >= 0)
      REXLOG_INFO("[me3-campaign-assets] local military score read from loaded War Assets terminal");
  }
  return true;
}

}  // namespace

extern "C" void Me3ReaperMonitorTravel() {
  if (reaper_sync.handler) reaper_departing=reaper_sync.handler;
  reaper_sync={};
  reaper_owner={};
  reaper_paint_binding={};
}

extern "C" void Me3RepaintStartupReaperMonitor(PPCContext& ctx,uint8_t* mem) {
  const auto binding=reaper_paint_binding;
  const auto state_off=reaper_sync.state_offset;
  const auto handler=binding.handler;
  if(!handler || handler==reaper_departing || handler!=reaper_sync.handler ||
     !state_off || !Me3LocalCampaignMonitorReadRange(handler+state_off,1) ||
     !Me3LocalCampaignMonitorReadRange(handler+binding.right_offset,4) ||
     !Me3LocalCampaignMonitorReadRange(binding.right+binding.display_offset,4) ||
     Load32(mem,handler+binding.right_offset)!=binding.right ||
     Load32(mem,binding.right+binding.display_offset)!=binding.movie)return;
  const auto state=mem[handler+state_off];
  if(state!=0 && state!=4)return;
  me3::reaper_map::ObserverRefreshStartup(mem);
  const auto markers=me3::reaper_map::ProjectMarkers(me3::reaper_map::ObservedClusters());
  if(Me3LocalCampaignMonitorPaint(ctx,mem,binding.movie,true,true,markers.valid,markers.pins.data(),
        markers.size,me3::reaper_map::ObservedRegions(),binding.offline_copy))
    REXLOG_INFO("[me3-gaw-startup] refreshed verified right monitor after local career scan");
}

bool Me3HideCommunicating(PPCContext&, uint8_t*);

REX_HOOK_RAW(sub_8248A970) {
  if (Me3HideCommunicating(ctx,base)) return;
  ObserveTitlePanelLifecycle(base,ctx.r4.u32);
  if (KeepOwnedReaperMonitor(ctx,base)) return;
  if (ObserveLeftCaller(ctx,base) || ObserveStockLeftOpen(ctx,base)) return;
  if (HideDisconnectedFooter(ctx,base)) return;
  static const bool enabled = REXCVAR_GET(me3_menu_local_ticker);
  const uint32_t frame = ctx.r4.u32;
  if (ObserveCampaignAssets(ctx, base, frame)) return;
  const bool campaign_line = CampaignAssetsEnabled() && campaign_snapshot.score >= 0;
  if ((!enabled && !campaign_line) || !frame || local_ticker_scope) {
    __imp__sub_8248A970(ctx, base);
    return;
  }
  const uint32_t code = Load32(base, frame+0x1C);  // After EX_FinalFunction, at its 8-byte UFunction operand.
  // TU6 RightComputer.AddDisconnectedTickerMessages: AddTickerMessage(type=7,
  // GetUIString(array element), -1, -1). Skip relocated 8-byte object pointers.
  constexpr uint8_t call[] = {0x24, 0x07, 0x12, 0x20};
  constexpr uint8_t tail[] = {0x4A, 0x16, 0x1D, 0xFF, 0xFF, 0xFF, 0xFF,
                              0x1D, 0xFF, 0xFF, 0xFF, 0xFF, 0x16};
  if (!code || (code & 0xFFF) == 0 || (code & 0xFFF) > 0x1000 - 62 || base[code-1] != 0x1C ||
      std::memcmp(base+code+8, call, sizeof(call)) != 0 || base[code+20] != 0 || base[code+21] != 0x14 ||
      base[code+30] != 0 || base[code+31] != 0x1C || base[code+40] != 0 ||
      std::memcmp(base+code+49, tail, sizeof(tail)) != 0) {
    __imp__sub_8248A970(ctx, base);
    return;
  }
  struct Scope {
    Scope() { local_ticker_scope = true; }
    ~Scope() { local_ticker_scope = false; }
  } scope;
  __imp__sub_8248A970(ctx, base);
}

// Called after a successful original TLK lookup; ID 727444 also serves other UI.
// This helper changes it only while the stock disconnected ticker creates its own item.
bool Me3LocalTickerTlk(PPCContext& ctx, uint8_t* base, uint32_t id, uint32_t out) {
  if (!local_ticker_scope || id != 727444 || !out) return false;
  static const bool ticker = REXCVAR_GET(me3_menu_local_ticker);
  const int32_t military = CampaignAssetsEnabled() ? campaign_snapshot.score : -1;
  if (!ticker && military < 0) return false;
  const uint32_t data = Load32(base, out);
  const uint32_t units = Load32(base, out+4);
  const uint32_t capacity = Load32(base, out+8);
  if (!data || units < 1 || units > 4096 || capacity < units || capacity > 0x7FFFFFFF) return false;

  char16_t message[180]{};
  size_t used = 0;
  const auto append = [&](const char16_t* text) {
    while (*text) message[used++] = *text++;
  };
  constexpr char16_t greeting_en[] = u"Welcome to Palaven! The Unofficial Mass Effect 3 Recompilation Project";
  // Добро пожаловать в Palaven! Неофициальный проект рекомпиляции Mass Effect 3
  constexpr char16_t greeting_ru[] =
      u"\u0414\u043e\u0431\u0440\u043e \u043f\u043e\u0436\u0430\u043b\u043e\u0432\u0430\u0442\u044c \u0432 Palaven! "
      u"\u041d\u0435\u043e\u0444\u0438\u0446\u0438\u0430\u043b\u044c\u043d\u044b\u0439 \u043f\u0440\u043e\u0435\u043a\u0442 \u0440\u0435\u043a\u043e\u043c\u043f\u0438\u043b\u044f\u0446\u0438\u0438 Mass Effect 3";
  const bool russian = REXCVAR_GET(user_language) == 12;
  const char16_t* greeting = russian ? greeting_ru : greeting_en;
  constexpr char16_t war_assets_en[] = u"  |  Campaign War Assets (local save): ";
  constexpr char16_t war_assets_ru[] = u"  |  \u0412\u043e\u0435\u043d\u043d\u044b\u0435 \u0440\u0435\u0441\u0443\u0440\u0441\u044b \u043a\u0430\u043c\u043f\u0430\u043d\u0438\u0438 (\u043b\u043e\u043a\u0430\u043b\u044c\u043d\u044b\u0439 \u0441\u0435\u0439\u0432): ";
  static_assert(sizeof(greeting_ru)/2 + sizeof(war_assets_ru)/2 + 11 <= sizeof(message)/2);
  static_assert(sizeof(greeting_en)/2 + sizeof(war_assets_en)/2 + 11 <= sizeof(message)/2);
  if (ticker) append(greeting);
  if (military >= 0) {
    // Xbox locale API consumes user_language; XLanguage::kRussian is 12.
    append(REXCVAR_GET(user_language) == 12 ? war_assets_ru : war_assets_en);
    char16_t digits[10];
    uint32_t n = static_cast<uint32_t>(military);
    size_t count = 0;
    do { digits[count++] = char16_t('0' + n % 10); n /= 10; } while (n);
    while (count) message[used++] = digits[--count];
  }
  constexpr uint32_t reserve = 0x200, text_offset = 0x70;
  static_assert(text_offset + sizeof(message) <= reserve);
  const uint32_t sp = ctx.r1.u32;
  if (sp < reserve || (sp & 0xF)) return false;
  rex::CallFrame call(ctx);
  call.ctx.r1.u64 = sp - reserve;
  const uint32_t text = call.ctx.r1.u32 + text_offset;
  Store32(base, call.ctx.r1.u32, sp);
  for (size_t i = 0; i <= used; ++i) {
    base[text+2*i] = uint8_t(message[i] >> 8);
    base[text+2*i+1] = uint8_t(message[i]);
  }
  if (ticker) Store32(base, out+4, 0);  // Preserve the allocation; stock append owns any resize.
  // If the welcome option is off, append to the stock offline notice rather
  // than replacing its content. This never touches the GAW data list.
  call.ctx.r3.u64 = out;
  call.ctx.r4.u64 = text;
  __imp__sub_824659D8(call.ctx, base);
  if (ticker) {
    static std::atomic_flag noted=ATOMIC_FLAG_INIT;
    if (!noted.test_and_set(std::memory_order_relaxed))
      REXLOG_INFO("[me3-offline-menu] local disconnected ticker greeting substituted (TLK 727444)");
  }
  if (military >= 0) {
    static std::atomic_flag noted=ATOMIC_FLAG_INIT;
    if (!noted.test_and_set(std::memory_order_relaxed))
      REXLOG_INFO("[me3-campaign-assets] separate local save summary appended to offline ticker");
  }
  return true;
}


REX_HOOK_RAW(sub_82B4AA98) {
  const uint32_t movie=ctx.r3.u32, frame=ctx.r4.u32;
  const bool reaper_rtt=reaper_title_state>=0 && Me3LocalCampaignMonitorIsRtt(base,frame);
  CallScope scope(Enabled() && IsConnectButtonCall(base,frame));
  __imp__sub_82B4AA98(ctx,base);
  if (!reaper_rtt) return;
  me3::reaper_map::ObserverRefreshStartup(base);
  const bool offline=reaper_title_state==0 || reaper_title_state==4;
  const bool permit=offline;
  REXLOG_INFO("[me3-gaw] right-monitor Flash method matched: offline {} snapshot {}",offline,me3::reaper_map::ObserverHasSnapshot());
  const auto markers=me3::reaper_map::ProjectMarkers(me3::reaper_map::ObservedClusters());
  const bool painted=Me3LocalCampaignMonitorPaint(ctx,base,movie,true,permit,markers.valid,
                                                   markers.pins.data(),markers.size,me3::reaper_map::ObservedRegions(),reaper_calibration_copy);
  reaper_clip_visible=permit && painted;
  if (!reaper_clip_visible) {reaper_owner={};reaper_paint_binding={};}
  else BindReaperPaint(base,movie);
}

namespace {
// me3_gfx_string_log: TU6 82B3B0C4 converts an FString property to a GFxValue of type 5 whose +8 is the guest pointer
// to the NUL-terminated UTF-16BE text (or a static empty string). Read-only; no guest state is changed.
void LogGfxString(uint8_t* base, uint32_t output) {
  static std::atomic<unsigned> total{0}, ascii{0}, logged{0};
  if ((Load32(base, output+4) & 0xFF) != 5) return;
  const uint32_t text = Load32(base, output+8);
  if (text < 0x10000 || text >= 0xE0000000u || (text & 1)) return;
  char16_t units[160];
  size_t n = 0;
  bool wide = false;
  while (n < 159) {
    const char16_t c = char16_t((uint16_t(base[text+2*n]) << 8) | base[text+2*n+1]);
    if (!c) break;
    if (c > 0x7F) wide = true;
    units[n++] = c;
  }
  const unsigned t = total.fetch_add(1, std::memory_order_relaxed) + 1;
  if (!wide) {
    const unsigned a = ascii.fetch_add(1, std::memory_order_relaxed) + 1;
    if (a % 2000 == 0) REXLOG_INFO("[me3-gfx-string] {} strings so far, {} ASCII-only", t, a);
    return;
  }
  if (logged.fetch_add(1, std::memory_order_relaxed) >= 300) return;
  std::string hex, shown;
  char buf[8];
  for (size_t i = 0; i < n; ++i) {
    std::snprintf(buf, sizeof(buf), "%04X ", unsigned(units[i]));
    hex += buf;
    shown += units[i] < 0x80 ? char(units[i]) : '?';
  }
  REXLOG_INFO("[me3-gfx-string] {} units{}: {}| ascii view '{}'", n, n >= 159 ? " (cut)" : "", hex, shown);
}
}  // namespace

namespace {
// me3_gfx_string_log (2026-12-19): the career list of the Load/Import movie is a legacy movie, driven through native
// text-set / invoke calls, not through the UProperty converter above. Read-only probes.
bool GfxLogPlausible(uint32_t p) { return p >= 0x10000 && p < 0xE0000000u && !(p & 1); }
void LogGfxText(const char* tag, const char* what, uint8_t* base, uint32_t data, uint32_t num) {
  static std::atomic<unsigned> lines{0};
  if (!GfxLogPlausible(data) || num > 4096) return;
  char16_t units[160];
  size_t n = 0;
  bool wide = false;
  while (n < 159 && (!num || n + 1 < num + 1)) {
    const char16_t c = char16_t((uint16_t(base[data+2*n]) << 8) | base[data+2*n+1]);
    if (!c) break;
    if (c > 0x7F) wide = true;
    units[n++] = c;
  }
  if (!n) return;
  static std::atomic<unsigned> wide_lines{0};
  if (wide ? wide_lines.fetch_add(1, std::memory_order_relaxed) >= 800
           : lines.fetch_add(1, std::memory_order_relaxed) >= 1500) return;
  std::string hex, shown;
  char buf[8];
  for (size_t i = 0; i < n; ++i) {
    std::snprintf(buf, sizeof(buf), "%04X ", unsigned(units[i]));
    if (wide) hex += buf;
    shown += units[i] < 0x80 ? char(units[i]) : '?';
  }
  REXLOG_INFO("[me3-gfx-string] {} {} ({} units{}){}{}| view '{}'", tag, what, n, n >= 159 ? ", cut" : "",
              wide ? " " : "", hex, shown);
}
bool GfxLogOn() {
  static const bool on = REXCVAR_GET(me3_gfx_string_log);
  return on;
}
}  // namespace

namespace {
void LogGfxValue(const char* tag, const char* what, uint8_t* base, uint32_t value) {
  if (value < 0x10000 || value >= 0xA0000000u || (value & 3)) return;
  if ((Load32(base, value+4) & 0xFF) != 5) return;
  const uint32_t text = Load32(base, value+8);
  if (text < 0x10000 || text >= 0xA0000000u) return;
  LogGfxText(tag, what, base, text, 0);
}
}  // namespace

REX_HOOK_RAW(sub_82B45DB8) {
  if (GfxLogOn()) LogGfxText("to-gfx", "wstr", base, ctx.r4.u32, 0);
  __imp__sub_82B45DB8(ctx, base);
}

REX_HOOK_RAW(sub_82B4BF98) {
  if (GfxLogOn()) {
    const uint32_t member = ctx.r5.u32;
    if (member >= 0x10000 && member < 0xA0000000u && !(member & 1)) {
      const uint32_t value = ctx.r6.u32;
      if (value >= 0x10000 && value < 0xA0000000u && !(value & 3) && (Load32(base, value+4) & 0xFF) == 5) {
        LogGfxText("set-member", "name", base, member, 0);
        LogGfxValue("set-member", "string value", base, value);
      }
    }
  }
  __imp__sub_82B4BF98(ctx, base);
}

REX_HOOK_RAW(sub_82B4C508) {
  if (GfxLogOn()) {
    const uint32_t text = ctx.r4.u32;
    if (text >= 0x10000 && text < 0xA0000000u && !(text & 3))
      LogGfxText("gfx-set-text", "text", base, Load32(base, text), Load32(base, text+4));
  }
  __imp__sub_82B4C508(ctx, base);
}

REX_HOOK_RAW(sub_831B9FA8) {
  if (GfxLogOn()) LogGfxValue("set-element", "string value", base, ctx.r6.u32);
  __imp__sub_831B9FA8(ctx, base);
}

REX_HOOK_RAW(sub_82E10AE8) {
  if (GfxLogOn()) {
    const uint32_t path = ctx.r4.u32, text = ctx.r5.u32;
    if (GfxLogPlausible(path & ~1u) && path && text) {
      LogGfxText("set-text", "path", base, Load32(base, path), Load32(base, path+4));
      LogGfxText("set-text", "text", base, Load32(base, text), Load32(base, text+4));
    }
  }
  __imp__sub_82E10AE8(ctx, base);
}

REX_HOOK_RAW(sub_82E10298) {
  if (GfxLogOn()) {
    const uint32_t method = ctx.r4.u32, args = ctx.r5.u32;
    LogGfxText("invoke", "method", base, method, 0);
    if (args >= 0x10000 && args < 0xE0000000u) {
      const uint32_t data = Load32(base, args), count = Load32(base, args+4);
      if (data >= 0x10000 && data < 0xE0000000u && count <= 32)
        for (uint32_t i = 0; i < count; ++i) {
          const uint32_t elem = data + 0x1C*i;
          if (base[elem+0x18] == 2) LogGfxText("invoke", "string arg", base, Load32(base, elem), Load32(base, elem+4));
        }
    }
  }
  __imp__sub_82E10298(ctx, base);
}

REX_HOOK_RAW(sub_82B3AA38) {
  const bool hide = hide_connect_boolean;
  const uint32_t output = ctx.r5.u32;
  const bool to_flash = ctx.r7.u32 == 0;
  __imp__sub_82B3AA38(ctx, base);
  if (to_flash && output) {
    static const bool log_strings = REXCVAR_GET(me3_gfx_string_log);
    static std::atomic_flag noted = ATOMIC_FLAG_INIT;
    if (log_strings) {
      if (!noted.test_and_set(std::memory_order_relaxed)) {
        REXLOG_INFO("[me3-gfx-string] logging strings passed to Flash (me3_gfx_string_log)");
        Me3GfxScanStart(base);
      }
      LogGfxString(base, output);
    }
  }
  if (!hide || !to_flash || !output) return;
  // TU6 conversion emits type 2 for a boolean (+4), value byte at +8.
  // Managed values are excluded; their union can hold an owned pointer.
  const uint32_t type = Load32(base, output+4);
  if ((type & 0xFF) != 2) return;
  base[output+8] = 0;
  static std::atomic<unsigned> notes{0};
  if (notes.fetch_add(1, std::memory_order_relaxed) < 8)
    REXLOG_INFO("[me3-offline-menu] EA connect button hidden (Flash visibility=false)");
}

// TU6 RootList has two mutually exclusive Multiplayer rows with the same select
// action. Only override their visibility predicates; never change that action.
REX_HOOK_RAW(sub_8248B668) {
  static const bool enabled = REXCVAR_GET(me3_menu_hide_multiplayer);
  bool hide = false;
  const uint32_t frame = ctx.r4.u32;
  const uint32_t out = ctx.r5.u32;
  if (enabled && frame && out) {
    const uint32_t code = Load32(base, frame+0x1C);  // VM already consumed EX_True.
    constexpr uint8_t standard[] = {0x16, 0x04, 0x28, 0x06, 0x00, 0x2B, 0x04, 0x27, 0x04, 0x3A};
    constexpr uint8_t xbox[]     = {0x16, 0x04, 0x27, 0x06, 0x00, 0x2B, 0x04, 0x28, 0x04, 0x3A};
    constexpr uint32_t standard_before = 8, xbox_before = 3;
    const uint32_t page_offset = code & 0xFFF;
    const auto match = [&](const auto& pattern, uint32_t before) {
      return code && page_offset >= before && page_offset <= 0x1000 - (sizeof(pattern) - before) &&
             std::memcmp(base+code-before, pattern, sizeof(pattern)) == 0;
    };
    hide = match(standard, standard_before) || match(xbox, xbox_before);
  }
  __imp__sub_8248B668(ctx, base);
  if (!hide) return;
  Store32(base, out, 0);
  static std::atomic_flag noted = ATOMIC_FLAG_INIT;
  if (!noted.test_and_set(std::memory_order_relaxed))
    REXLOG_INFO("[me3-offline-menu] Multiplayer entry hidden (TU6 RootList visibility)");
}

// Called only after a successful original TLK lookup. No entitlement or DLC
// check is changed: suppress the exact disconnected-main-menu warning string.
extern "C" bool Me3OfflineMenuTlk(uint8_t* base, uint32_t id, uint32_t out) {
  if (id != 727444 || !out || !Enabled()) return false;
  const uint32_t data = Load32(base, out);
  const uint32_t units = Load32(base, out+4);
  const uint32_t capacity = Load32(base, out+8);
  if (!data || units < 1 || units > 4096 || capacity < units || capacity > 0x7FFFFFFF) return false;
  base[data] = base[data+1] = 0;
  Store32(base, out+4, 1);
  static std::atomic<unsigned> notes{0};
  if (notes.fetch_add(1, std::memory_order_relaxed) < 8)
    REXLOG_INFO("[me3-offline-menu] main-menu Online Pass warning suppressed (TLK 727444)");
  return true;
}
