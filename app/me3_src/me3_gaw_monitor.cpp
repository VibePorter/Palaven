#include "me3_gaw_pin_model.h"
#include "me3_game_version_footer.h"
#include "me3_reaper_save_observer.h"
#include <cstdint>
#include <string_view>
#include <string>
#include <cstring>
#include <iterator>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/kernel_state.h>

REXCVAR_DECLARE(uint32_t, user_language);
REXCVAR_DEFINE_STRING(me3_game_version, "0.0.1", "ME3", "Version shown in the local offline title footer, as MAJOR.MINOR.PATCH")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {
// The overlay's own text is English; with the game in Russian (user_language 12) the texts this file writes are Russian.
bool Russian() { return REXCVAR_GET(user_language)==12; }
std::u16string NoData() { return Russian()?u"\u041d\u0435\u0442 \u0434\u0430\u043d\u043d\u044b\u0445":u"No data"; }
constexpr char kTrigger[]="_root.mcConnectButton.SetConnectButtonState";
constexpr char16_t kVisible[]=u"_root.mcPalavenOfflineCampaignMap._visible";
constexpr uint32_t kFFrameCode=0x1C;
constexpr char16_t kSentinel[]=u"_root.mcPalavenOfflineCampaignMap.palavenFixture";
constexpr uint32_t kBoolGetter=0x184;
constexpr uint32_t kBoolSetter=0x194;
constexpr uint32_t kNumberSetter=0x198;
constexpr uint32_t kStringSetter=0x19C;
constexpr uint32_t kStack=0x200;
constexpr uint32_t kString=0x70;
constexpr uint32_t kText=0x80;

bool Access(uint32_t addr, uint32_t size, bool write=false) {
  if (addr<0x10000 || !size || uint64_t(addr)+size>0xFFFF0000ull) return false;
  auto* heap=REX_KERNEL_MEMORY()->LookupHeap(addr);
  const auto access=heap?static_cast<unsigned>(heap->QueryRangeAccess(addr,addr+size-1)):0u;
  const auto need=static_cast<unsigned>(write?rex::memory::PageAccess::kReadWrite:rex::memory::PageAccess::kReadOnly);
  return (access&need)==need;
}
uint32_t Read(const uint8_t* mem,uint32_t addr) {
  uint32_t v;std::memcpy(&v,mem+addr,sizeof(v));return __builtin_bswap32(v);
}
void Put(uint8_t* mem,uint32_t addr,uint32_t v) {
  v=__builtin_bswap32(v);std::memcpy(mem+addr,&v,sizeof(v));
}
bool GuestCode(uint32_t addr) {
  return addr>=0x82400000 && addr<0x83700000 && !(addr&3);
}
}

extern "C" bool Me3LocalCampaignMonitorReadRange(uint32_t address,uint32_t size) {
  return Access(address,size);
}
// Caller must snapshot movie (r3) / frame (r4) and evaluate this BEFORE original
// consumes the literal. Keep the movie pointer only within this stack call.
extern "C" bool Me3LocalCampaignMonitorIsRtt(const uint8_t* mem,uint32_t frame) {
  if (!me3::reaper_map::ObserverEnabled() || !Access(frame,kFFrameCode+4)) return false;
  const uint32_t code=Read(mem,frame+kFFrameCode);
  return Access(code,2+sizeof(kTrigger)) && mem[code]==0x1F &&
         std::memcmp(mem+code+1,kTrigger,sizeof(kTrigger))==0 &&
         mem[code+1+sizeof(kTrigger)]==0x16;
}

// Called AFTER the stock method. Caller supplies a trusted result from the
// staged asset open, the offline-mode decision, current snapshot generation,
// and a verified transform into the sprite's 512x512 local pixel space.
extern "C" bool Me3LocalCampaignMonitorPaint(PPCContext& ctx,uint8_t* mem,uint32_t movie,bool verified_rtt,
  bool permit,bool calibrated,const me3::gaw_candidate::Pin* pins,size_t count,const me3::reaper_map::Regions& regions,
  unsigned calibration_copy) {
  using namespace me3::gaw_candidate;
  if (!verified_rtt || !me3::reaper_map::ObserverEnabled() ||
      !Access(movie,4) || (movie&3)) {REXLOG_INFO("[me3-gaw] paint skipped: movie object not readable");return false;}
  auto* rt=rex::Runtime::instance();
  auto* dispatcher=rt?rt->function_dispatcher():nullptr;
  const auto vtable=Read(mem,movie);
  if (!dispatcher || vtable<0x82000000 || vtable>=0x823FFC00 ||
      (vtable&3) || !Access(vtable+kBoolGetter,kStringSetter-kBoolGetter+4)) {REXLOG_INFO("[me3-gaw] paint skipped: unexpected stock movie dispatch layout");return false;}
  const auto getter=Read(mem,vtable+kBoolGetter);
  const auto setter=Read(mem,vtable+kBoolSetter), number_setter=Read(mem,vtable+kNumberSetter),
             string_setter=Read(mem,vtable+kStringSetter);
  if (!GuestCode(getter) || getter==setter || getter==number_setter || getter==string_setter || !GuestCode(setter) || !GuestCode(number_setter) || !GuestCode(string_setter) || setter==string_setter ||
      setter==number_setter || number_setter==string_setter) {REXLOG_INFO("[me3-gaw] paint skipped: unknown GFx methods");return false;}
  auto* get_fn=dispatcher->GetFunction(getter);
  auto* bool_fn=dispatcher->GetFunction(setter);
  auto* number_fn=dispatcher->GetFunction(number_setter);
  auto* string_fn=dispatcher->GetFunction(string_setter);
  if (!get_fn || !bool_fn || !number_fn) {REXLOG_INFO("[me3-gaw] paint skipped: GFx method not registered");return false;}
  const auto prev=ctx.r1.u32;
  if (prev<kStack || prev&15 || !Access(prev-kStack,kStack,true)) {REXLOG_INFO("[me3-gaw] paint skipped: guest call frames inaccessible");return false;}
  const auto sp=prev-kStack;
  static_assert(kText+128<=kStack);
  Put(mem,sp,prev);
  auto store_string=[&](std::u16string_view text,uint32_t descriptor,uint32_t chars) {
    const auto len=static_cast<uint32_t>(text.size())+1;
    Put(mem,descriptor,chars);Put(mem,descriptor+4,len);Put(mem,descriptor+8,len);
    for (size_t i=0;i<text.size();++i) {
      mem[chars+i*2]=uint8_t(text[i]>>8);
      mem[chars+i*2+1]=uint8_t(text[i]);
    }
    mem[chars+text.size()*2]=mem[chars+text.size()*2+1]=0;
  };
  auto string=[&](std::u16string_view text) {store_string(text,sp+kString,sp+kText);};
  auto read_bool=[&](std::u16string_view key) {
    string(key);
    rex::CallFrame call(ctx);
    call.ctx.r1.u64=sp;call.ctx.r3.u64=movie;call.ctx.r4.u64=sp+kString;
    get_fn(call.ctx,mem);
    return call.ctx.r3.u32==1;
  };
  auto set_bool=[&](std::u16string_view key,bool value) {
    string(key);
    rex::CallFrame call(ctx);
    call.ctx.r1.u64=sp;call.ctx.r3.u64=movie;call.ctx.r4.u64=sp+kString;call.ctx.r5.u64=value;
    bool_fn(call.ctx,mem);
  };
  auto set_text=[&](std::u16string_view key,std::u16string_view label) {
    string(key);store_string(label,sp+0x100,sp+0x120);
    rex::CallFrame call(ctx);
    call.ctx.r1.u64=sp;call.ctx.r3.u64=movie;call.ctx.r4.u64=sp+kString;call.ctx.r5.u64=sp+0x100;
    string_fn(call.ctx,mem);
  };
  if (!read_bool(kSentinel)) {
    REXLOG_INFO("[me3-gaw] candidate clip sentinel absent from loaded GFx movie");return false;
  }
  constexpr auto stock=u"_root.mcDataList._visible";
  constexpr auto owned=u"_root.mcPalavenOfflineCampaignMap.palavenOwnsStockData";
  constexpr auto prior=u"_root.mcPalavenOfflineCampaignMap.palavenStockWasVisible";
  const auto restore=[&] {
    if (read_bool(owned)) {
      const bool previous=read_bool(prior);
      set_bool(stock,previous);
      set_bool(owned,false);
      REXLOG_INFO("[me3-gaw] restored stock right-monitor data list visibility {}",previous);
    }
  };
  REXLOG_INFO("[me3-gaw] candidate clip sentinel confirmed in loaded GFx movie");
  auto dispatch=[&](Property prop,unsigned slot,float value) {
    const bool number=prop==Property::PinX || prop==Property::PinY;
    constexpr char16_t kPin[]=u"_root.mcPalavenOfflineCampaignMap.pin00.";
    char16_t text[64]{};
    auto* out=text;
    const auto copy=[&out](std::u16string_view chunk){for(auto ch:chunk)*out++=ch;};
    if (prop==Property::RootVisible) copy(kVisible);
    else {
      if (slot>=kMaxPins) return false;
      copy(kPin);
      out[-3]=char16_t(u'0'+slot/10);
      out[-2]=char16_t(u'0'+slot%10);
      switch(prop) {
        case Property::PinVisible:copy(u"_visible");break;
        case Property::PinX:copy(u"_x");break;
        case Property::PinY:copy(u"_y");break;
        default:return false;
      }
    }
    string(std::u16string_view(text,out));
    rex::CallFrame call(ctx);
    call.ctx.r1.u64=sp;
    call.ctx.r3.u64=movie;
    call.ctx.r4.u64=sp+kString;
    if (number) {
      call.ctx.f1.f64=static_cast<double>(value);
      number_fn(call.ctx,mem);
    } else {
      call.ctx.r5.u64=value!=0?1:0;
      bool_fn(call.ctx,mem);
    }
    return true; // dispatched; stock native setter returns no success signal
  };
  const bool regional=read_bool(u"_root.mcPalavenOfflineCampaignMap.palavenRegions");
  bool done=false;
  if(regional) {
    set_bool(kVisible,false);
    if(permit && string_fn) {
      const bool minimal=read_bool(u"_root.mcPalavenOfflineCampaignMap.palavenMinimal");
      const bool columns=read_bool(u"_root.mcPalavenOfflineCampaignMap.palavenColumns");
      auto number=[](unsigned v) {
        std::u16string label;
        if(v>=100)label+=char16_t(u'0'+v/100);
        if(v>=10)label+=char16_t(u'0'+(v/10)%10);
        label+=char16_t(u'0'+v%10);
        return label;
      };
      unsigned color_readback=0;
      for(size_t i=0;i<regions.size();++i) {
        const auto row=regions[i];
        const char16_t chosen=row.detected?u'r':(row.observed?u'b':u'g');
        bool exact_colors=true;
        for(const auto color:{u'r',u'b',u'g'}) {
          std::u16string key=u"_root.mcPalavenOfflineCampaignMap.regionR0._visible";
          key[key.find(u"regionR0")+6]=color;
          key[key.find(u"._visible")-1]=char16_t(u'0'+i);
          const bool show=chosen==color;
          set_bool(key,show);
          exact_colors=exact_colors && read_bool(key)==show;
        }
        if(exact_colors)++color_readback;
        if(minimal) {
          std::u16string key=u"_root.mcPalavenOfflineCampaignMap.valuep0.text";
          key[key.find(u".text")-1]=char16_t(u'0'+i);
          set_text(key,row.observed?number(row.Percent())+u"%":NoData());
        } else if(columns) {
          for(const auto col:{u'd',u'r',u'p'}) {
            std::u16string key=u"_root.mcPalavenOfflineCampaignMap.valueX0.text";
            key[key.find(u"valueX0")+5]=col;
            key[key.find(u".text")-1]=char16_t(u'0'+i);
            std::u16string label;
            if(row.observed) {
              label=number(col==u'd'?row.observed:col==u'r'?row.detected:row.Percent());
              if(col==u'p')label+=u'%';
            } else label=u"--";
            set_text(key,label);
          }
        } else {
          std::u16string key=u"_root.mcPalavenOfflineCampaignMap.display0.text";
          key[key.find(u".text")-1]=char16_t(u'0'+i);
          std::u16string label;
          if(row.observed) {
            label=number(row.detected);label+=u" / ";label+=number(row.observed);
            label+=u"  (";label+=number(row.Percent());label+=u"%)";
          } else label=NoData();
          set_text(key,label);
        }
      }
      if(minimal) {
        const auto total=me3::reaper_map::PooledRegions(regions);
        const auto yes=total.Percent();
        set_text(u"_root.mcPalavenOfflineCampaignMap.totalDetected.text",total.observed?number(yes)+u"%":NoData());
        if (!read_bool(u"_root.mcPalavenOfflineCampaignMap.palavenSingleTotal"))
          set_text(u"_root.mcPalavenOfflineCampaignMap.totalNotDetected.text",total.observed?number(100u-yes)+u"%":NoData());
        REXLOG_INFO("[me3-gaw-regions] pooled saved-record evidence: {} detected / {} known",total.detected,total.observed);
      }
      REXLOG_INFO("[me3-gaw-regions] local sector color visibility verified {}/5",color_readback);
      set_bool(kVisible,true);
      REXLOG_INFO("[me3-gaw-regions] painted five local sectors: recorded and detected systems only");
      done=true;
    } else done=!permit;
  } else {
    if ((!pins && count) || count>kMaxPins) {
      restore();
      return dispatch(Property::RootVisible,0,0) && false;
    }
    done=Paint(dispatch,permit,calibrated,{pins,count});
  }
  const bool visible=read_bool(kVisible);
  if (read_bool(u"_root.mcPalavenOfflineCampaignMap.palavenVersionFooter")) {
    constexpr auto footer=u"_root.mcPalavenOfflineCampaignMap.versionLine._visible";
    constexpr auto version_text=u"_root.mcPalavenOfflineCampaignMap.versionLine.versionText.text";
    const bool show=done && visible && permit && calibration_copy && string_fn;
    if (show) set_text(version_text,me3::version_footer::Caption(REXCVAR_GET(me3_game_version),Russian()));
    set_bool(footer,show);
    if (show) REXLOG_INFO("[me3-gaw] local version footer visible {}",read_bool(footer));
  } else if (read_bool(u"_root.mcPalavenOfflineCampaignMap.palavenCalibration")) {
    // These are static, noninteractive graphic containers on physical Strip2.
    constexpr auto english=u"_root.mcPalavenOfflineCampaignMap.calibEnglish._visible";
    constexpr auto russian=u"_root.mcPalavenOfflineCampaignMap.calibRussian._visible";
    const bool show=done && visible && permit;
    set_bool(english,show && calibration_copy==1);
    set_bool(russian,show && calibration_copy==2);
    if (show && calibration_copy)
      REXLOG_INFO("[me3-gaw] local calibration footer visible {}",read_bool(calibration_copy==2?russian:english));
  }
  if (done && visible && permit) {
    if (!read_bool(owned)) {
      set_bool(prior,read_bool(stock));
      set_bool(owned,true);
    }
    // Hide only the right monitor's original GAW data presentation. A
    // spinner elsewhere in the title or any online/request state is untouched.
    set_bool(stock,false);
    REXLOG_INFO("[me3-gaw] local clip visible; stock right data list hidden {}",!read_bool(stock));
  } else {
    restore();
  }
  REXLOG_INFO("[me3-gaw] paint dispatched {} visible {} verified pins {}",done,visible,count);
  return done && (visible==permit);
}
