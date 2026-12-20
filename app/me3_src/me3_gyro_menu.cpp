// ME3 TU6: reuse the stock Controller page, GFx value APIs and option callbacks.
#include "me3_gyro_settings.h"
#include "me3_extras_settings.h"
#include "me3_postprocess_menu.h"
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <span>
#include <utility>
#include <rex/system/kernel_state.h>

REXCVAR_DEFINE_BOOL(me3_gyro_menu, false, "ME3", "Experimental Switch Controller page gyro settings")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_pause_hide_online, false, "ME3", "Hide Online from pause-menu Settings")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_menu_hide_online_settings, false, "ME3", "Hide the Online category in Extras > Settings for the offline UI profile")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if REX_PLATFORM_WIN32
// Windows test preview uses the same preference schema, without sensor input.
REXCVAR_DEFINE_BOOL(me3_pc_gyro_menu, false, "ME3", "Preview gyro options on Windows (does not enable motion input)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(input_gyro, 1, "Input", "Windows gyro preview mode (no sensor input)").range(0, 2);
REXCVAR_DEFINE_DOUBLE(input_gyro_sensitivity, 3.0, "Input", "Windows gyro preview sensitivity").range(0.5, 10.0);
REXCVAR_DEFINE_BOOL(input_gyro_invert_x, true, "Input", "Windows gyro preview horizontal inversion");
REXCVAR_DEFINE_BOOL(input_gyro_invert_y, true, "Input", "Windows gyro preview vertical inversion");
#endif

REX_EXTERN(__imp__sub_82DD8580); // Build stock settings page list from a read-only array descriptor.
REX_EXTERN(__imp__sub_82DD8160); // Build options page, r3 handler, r4 page GFxValue, r5 definition.
REX_EXTERN(__imp__sub_831B9E90); // GFx ObjectInterface::SetMember.
REX_EXTERN(__imp__sub_831BA020); // GFx ObjectInterface::PushBack.
REX_EXTERN(__imp__sub_8273F298); // GFxValue destructor; releases only managed storage.
REX_EXTERN(__imp__sub_82DD5D00); // Options::SetOption(this, id, int value).
REX_EXTERN(__imp__sub_82DD6538); // Options::GetProfileSettingsForOptions(this, out, ids).

namespace me3::gyro {
namespace {
constexpr uint32_t kControllerLabel=163473, kGraphicsLabel=163249;
constexpr uint32_t kLabel=0x823CBB80, kStory=0x823CBB88, kTextSlider=0x823CBB90;
constexpr uint32_t kOptionId=0x823CBB9C, kType=0x82330488, kDefaultValue=0x823CBBA8;
constexpr uint32_t kChildren=0x823CBBB8, kControl=0x823CBBC4;
constexpr uint32_t kObject=6, kArray=7, kDisplayObject=8, kManaged=0x40;
constexpr uint32_t kNumber=3, kString=4, kStringW=5;

bool Enabled() {
#if REX_PLATFORM_WIN32
  return REXCVAR_GET(me3_pc_gyro_menu);
#else
  return REX_PLATFORM_SWITCH && REXCVAR_GET(me3_gyro_menu);
#endif
}
uint32_t Read(const uint8_t* mem,uint32_t addr) {
  uint32_t v; std::memcpy(&v,mem+addr,4); return __builtin_bswap32(v);
}
void Put(uint8_t* mem,uint32_t addr,uint32_t v) {
  v=__builtin_bswap32(v); std::memcpy(mem+addr,&v,4);
}
uint32_t Type(const uint8_t* mem,uint32_t addr) { return Read(mem,addr+4)&0x0F; }
bool IsManaged(const uint8_t* mem,uint32_t addr) {
  return (Read(mem,addr+4)&kManaged) && Read(mem,addr) && Read(mem,addr+8);
}

std::mutex cfg_mutex;
Choices saved=kUnset;
std::filesystem::path settings_path;
bool save_enabled=false;

bool Apply(int slot,int choice) {
  return Valid(slot,choice) && rex::cvar::SetFlagByName(kKeys[slot],CvarValue(slot,choice));
}
void SaveLocked() {
  if (!save_enabled) return;
  auto tmp=settings_path; tmp+=".tmp";
  const std::string data=Encode(saved);
  std::FILE* file=std::fopen(tmp.string().c_str(),"wb");
  if (!file) { REXLOG_WARN("[me3-gyro-menu] could not write preferences"); return; }
  const bool wrote=std::fwrite(data.data(),1,data.size(),file)==data.size();
  const bool closed=std::fclose(file)==0;
  if (!wrote || !closed || !CommitSnapshot(settings_path,tmp)) {
    REXLOG_WARN("[me3-gyro-menu] could not replace preferences; keeping previous file or backup");
    std::error_code ec;
    std::filesystem::remove(tmp,ec);
  }
}

bool ReadPreferences(const std::filesystem::path& path,Choices& values) {
  std::FILE* file=std::fopen(path.string().c_str(),"rb");
  if (!file) return false;
  char data[257]; const size_t count=std::fread(data,1,sizeof(data),file);
  const bool ok=std::ferror(file)==0;
  std::fclose(file);
  return ok && Decode(std::string_view(data,count),values);
}

struct PageScopeData { uint32_t handler=0, page=0, movie=0, label=0; bool inserted=false; };
thread_local PageScopeData current_page;
thread_local uint32_t live_handler=0, live_graphics_handler=0;
struct PageScope {
  PageScopeData previous;
  explicit PageScope(PageScopeData data) : previous(current_page) { current_page=data; }
  ~PageScope() { current_page=previous; }
};

// Uses the same guest GFx object constructors and ownership rules as TU6's
// 82DD8160/82DD68C8. All temporary values and strings live in an isolated
// guest stack frame; the stock SetMember/PushBack copies values into Scaleform.
class RowBuilder {
 public:
  RowBuilder(PPCContext& parent,uint8_t* mem,uint32_t movie,PPCFunc* make_object,PPCFunc* make_array)
      : call_(parent), mem_(mem), movie_(movie), make_object_(make_object), make_array_(make_array) {
    const uint32_t prev=parent.r1.u32;
    if (prev<kFrame || (prev&15)) return;
    const uint32_t sp=prev-kFrame;
    call_.ctx.r1.u64=sp;
    Put(mem_,sp,prev);
    next_=sp+0x70;
    limit_=prev;
  }
  ~RowBuilder() {
    while (owned_count_) {
      call_.ctx.r3.u64=owned_[--owned_count_];
      __imp__sub_8273F298(call_.ctx,mem_);
    }
  }
  bool Ready() const { return next_!=0; }
  uint32_t Create(bool array) {
    if (owned_count_==owned_.size()) return 0;
    uint32_t addr=Alloc(16);
    if (!addr) return 0;
    owned_[owned_count_++]=addr;
    call_.ctx.r3.u64=movie_; call_.ctx.r4.u64=addr;
    call_.ctx.r5.u64=0; call_.ctx.r6.u64=0; call_.ctx.r7.u64=0;
    (array?make_array_:make_object_)(call_.ctx,mem_);
    return IsManaged(mem_,addr) && Type(mem_,addr)==(array?kArray:kObject) ? addr : 0;
  }
  uint32_t Text(std::u16string_view text) {
    auto addr=Alloc(16), bytes=Alloc((text.size()+1)*2);
    if (!addr || !bytes) return 0;
    for (size_t i=0;i<text.size();++i) {
      mem_[bytes+2*i]=uint8_t(text[i]>>8); mem_[bytes+2*i+1]=uint8_t(text[i]);
    }
    Put(mem_,addr+4,kStringW); Put(mem_,addr+8,bytes);
    return addr;
  }
  uint32_t StockText(uint32_t bytes) {
    auto addr=Alloc(16);
    if (!addr) return 0;
    Put(mem_,addr+4,kString); Put(mem_,addr+8,bytes); return addr;
  }
  uint32_t Number(int value) {
    auto addr=Alloc(16);
    if (!addr) return 0;
    const auto bits=std::bit_cast<uint64_t>(double(value));
    Put(mem_,addr+4,kNumber); Put(mem_,addr+8,uint32_t(bits>>32)); Put(mem_,addr+12,uint32_t(bits));
    return addr;
  }
  bool Set(uint32_t object,uint32_t name,uint32_t value) {
    if (!object || !value || !IsManaged(mem_,object)) return false;
    call_.ctx.r3.u64=Read(mem_,object); call_.ctx.r4.u64=Read(mem_,object+8);
    call_.ctx.r5.u64=name; call_.ctx.r6.u64=value;
    call_.ctx.r7.u64=Type(mem_,object)==kDisplayObject;
    __imp__sub_831B9E90(call_.ctx,mem_);
    return call_.ctx.r3.u32!=0;
  }
  bool Push(uint32_t array,uint32_t value) {
    if (!array || !value || !IsManaged(mem_,array) || Type(mem_,array)!=kArray) return false;
    call_.ctx.r3.u64=Read(mem_,array); call_.ctx.r4.u64=Read(mem_,array+8); call_.ctx.r5.u64=value;
    __imp__sub_831BA020(call_.ctx,mem_);
    return call_.ctx.r3.u32!=0;
  }
 private:
  uint32_t Alloc(size_t size) {
    const uint32_t bytes=(uint32_t(size)+7)&~7u;
    if (!next_ || bytes>limit_-next_) return 0;
    const uint32_t addr=next_; next_+=bytes;
    std::memset(mem_+addr,0,bytes); return addr;
  }
  static constexpr uint32_t kFrame=0x2000;
  rex::CallFrame call_;
  uint8_t* mem_;
  uint32_t movie_, next_=0, limit_=0;
  PPCFunc *make_object_, *make_array_;
  std::array<uint32_t,40> owned_{};
  size_t owned_count_=0;
};

bool InsertRows(PPCContext& ctx,uint8_t* mem,uint32_t array,uint32_t movie,uint32_t page_label) {
  if (!array || !IsManaged(mem,array) || Type(mem,array)!=kArray) return false;
  rex::Runtime* runtime=rex::Runtime::instance();
  auto* dispatcher=runtime?runtime->function_dispatcher():nullptr;
  if (!dispatcher || !movie) return false;
  uint32_t vt=Read(mem,movie);
  if (vt<0x82000000 || vt>=0x82400000) return false;
  auto* make_object=dispatcher->GetFunction(Read(mem,vt+0x34));
  auto* make_array=dispatcher->GetFunction(Read(mem,vt+0x38));
  if (!make_object || !make_array || make_object==make_array) return false;
  RowBuilder builder(ctx,mem,movie,make_object,make_array);
  if (!builder.Ready()) return false;
  const bool ru=rex::cvar::Query<uint32_t>("user_language")==12;
  if (page_label==kGraphicsLabel) {
    constexpr std::array<std::u16string_view,6> en={u"Motion Blur (restart)",u"Depth of Field (restart)",u"Frame Rate Limit (restart)",u"Render Resolution (restart)",u"Handheld Render Resolution (restart)",u"Docked Render Resolution (restart)"};
    constexpr std::array<std::u16string_view,6> rus={u"Размытие в движении (перезапуск)",u"Глубина резкости (перезапуск)",u"Лимит кадров (перезапуск)",u"Разрешение рендера (перезапуск)",u"Разрешение в портативе (перезапуск)",u"Разрешение в доке (перезапуск)"};
    constexpr std::array<std::u16string_view,3> values_en={u"Use TOML",u"Off",u"Game Default"};
    constexpr std::array<std::u16string_view,3> values_ru={u"Как в TOML",u"Выкл.",u"Как в игре"};
    constexpr std::array<std::u16string_view,5> rates_en={u"Use TOML",u"30 FPS",u"40 FPS",u"45 FPS",u"60 FPS"};
    constexpr std::array<std::u16string_view,5> rates_ru={u"Как в TOML",u"30 кадр/с",u"40 кадр/с",u"45 кадр/с",u"60 кадр/с"};
    // One description per row (slots: blur, depth of field, frame cap, PC / handheld / docked resolution). Every row
    // ends with the restart note; "Use TOML" is the value the config file sets.
    constexpr std::array<std::u16string_view,6> stories_en={
        u"Blurs the image while the camera or objects move. Use TOML follows the config file, Off removes the blur, "
        u"Game Default is the original look. Applies after a restart.",
        u"Softens objects that are out of focus, as in the original game. Use TOML follows the config file, Off keeps "
        u"everything sharp, Game Default is the original look. Applies after a restart.",
        u"The most frames per second the game draws. A lower limit gives steadier frame times; Use TOML follows the "
        u"config file. Applies after a restart.",
        u"The height the 3D scene is drawn at before it is scaled to the window. Higher is sharper but slower. "
        u"Use TOML follows the config file. Applies after a restart.",
        u"The height the 3D scene is drawn at in handheld mode. Lower runs faster, higher is sharper. Use TOML follows "
        u"the config file. Applies after a restart.",
        u"The height the 3D scene is drawn at when docked. Lower runs faster, higher is sharper. Use TOML follows "
        u"the config file. Applies after a restart."};
    constexpr std::array<std::u16string_view,6> stories_ru={
        u"Размывает картинку при движении камеры и объектов. «Как в TOML» берёт значение из файла настроек, «Выкл.» "
        u"убирает размытие, «Как в игре» — оригинальный вид. Вступит в силу после перезапуска.",
        u"Смягчает объекты вне фокуса, как в оригинальной игре. «Как в TOML» берёт значение из файла настроек, «Выкл.» "
        u"оставляет всё чётким, «Как в игре» — оригинальный вид. Вступит в силу после перезапуска.",
        u"Максимальное число кадров в секунду. Меньший лимит даёт ровнее время кадра; «Как в TOML» берёт значение из "
        u"файла настроек. Вступит в силу после перезапуска.",
        u"Высота, с которой рисуется 3D-сцена до масштабирования под окно. Выше — чётче, но медленнее. «Как в TOML» "
        u"берёт значение из файла настроек. Вступит в силу после перезапуска.",
        u"Высота, с которой рисуется 3D-сцена в портативном режиме. Ниже — быстрее, выше — чётче. «Как в TOML» берёт "
        u"значение из файла настроек. Вступит в силу после перезапуска.",
        u"Высота, с которой рисуется 3D-сцена в режиме дока. Ниже — быстрее, выше — чётче. «Как в TOML» берёт "
        u"значение из файла настроек. Вступит в силу после перезапуска."};
    constexpr std::array<std::u16string_view,5> resolution_en={u"Use TOML",u"480p",u"720p",u"1080p",u"1440p"};
    constexpr std::array<std::u16string_view,5> resolution_ru={u"Как в TOML",u"480p",u"720p",u"1080p",u"1440p"};
    constexpr std::array<std::u16string_view,6> nx_en={u"Use TOML",u"360p",u"480p",u"540p",u"720p",u"1080p"};
    constexpr std::array<std::u16string_view,6> nx_ru={u"Как в TOML",u"360p",u"480p",u"540p",u"720p",u"1080p"};
    constexpr auto mask=me3::postprocess::GraphicsSlots(REX_PLATFORM_WIN32,REX_PLATFORM_SWITCH);
    const auto now=me3::postprocess::CurrentMenuChoices();
    std::array<uint32_t,me3::postprocess::Choices{}.size()> rows{};
    for (size_t i=0;i<rows.size();++i) {
      if (!(mask&(1u<<i))) continue;
      const uint32_t row=builder.Create(false), control=builder.Create(false), choices=builder.Create(true);
      // The description the options screen shows belongs to the highlighted choice (as in the stock rows and Lazarus'
      // ME2 rows): the same story value goes on the row and on every choice.
      const uint32_t story=builder.Text((ru?stories_ru:stories_en)[i]);
      if (!story || !builder.Set(row,kLabel,builder.Text((ru?rus:en)[i])) ||
          !builder.Set(row,kStory,story) ||
          !builder.Set(row,kType,builder.StockText(kTextSlider)) ||
          !builder.Set(row,kOptionId,builder.Number(int(me3::postprocess::kFirstOptionId+i))) ||
          !builder.Set(control,kDefaultValue,builder.Number(i==me3::postprocess::kFrameCapSlot?me3::postprocess::FrameCapDisplayIndex(now[i]):now[i]))) return false;
      std::span<const std::u16string_view> values=ru?values_ru:values_en;
      if (i==me3::postprocess::kFrameCapSlot) values=ru?rates_ru:rates_en;
      else if (i==me3::postprocess::kResolutionSlot) values=ru?resolution_ru:resolution_en;
      else if (i==me3::postprocess::kHandheldResolutionSlot) values=std::span<const std::u16string_view>(ru?nx_ru:nx_en).first(5);
      else if (i==me3::postprocess::kDockedResolutionSlot) values=ru?nx_ru:nx_en;
      for (const auto text:values) {
        const auto choice=builder.Create(false);
        if (!builder.Set(choice,kLabel,builder.Text(text)) || !builder.Set(choice,kStory,story) ||
            !builder.Push(choices,choice)) return false;
      }
      if (!builder.Set(control,kChildren,choices) || !builder.Set(row,kControl,control)) return false;
      rows[i]=row;
    }
    for (auto row:rows) if (row && !builder.Push(array,row)) return false;
    return true;
  }
  constexpr std::array<std::u16string_view,4> labels_en={u"Gyro Mode", u"Gyro Sensitivity", u"Invert Gyro X", u"Invert Gyro Y"};
  constexpr std::array<std::u16string_view,4> labels_ru={u"Гироскоп", u"Чувствительность гироскопа", u"Инверсия гироскопа по X", u"Инверсия гироскопа по Y"};
  constexpr std::array<std::u16string_view,4> stories_en={
      u"Aim by tilting the console or controller. Off disables it, Hold ZL aims with gyro only while ZL is held, "
      u"Always keeps it on.",
      u"How far the camera turns for a given movement of the console or controller. Higher turns faster.",
      u"Reverses the left and right direction of gyro aiming.",
      u"Reverses the up and down direction of gyro aiming."};
  constexpr std::array<std::u16string_view,4> stories_ru={
      u"Прицеливание наклоном консоли или геймпада. «Выкл.» отключает, «При удержании ZL» — гироскоп работает только "
      u"пока зажат ZL, «Всегда» — включён постоянно.",
      u"На сколько поворачивается камера при движении консоли или геймпада. Выше — быстрее.",
      u"Меняет направление гироскопа по горизонтали на обратное.",
      u"Меняет направление гироскопа по вертикали на обратное."};
  const auto& labels=ru?labels_ru:labels_en;
  const auto& stories=ru?stories_ru:stories_en;
  const Choices now={std::clamp(rex::cvar::Query<int32_t>("input_gyro"),0,2),
      SensChoice(rex::cvar::Query<double>("input_gyro_sensitivity")),
      int(rex::cvar::Query<bool>("input_gyro_invert_x")),int(rex::cvar::Query<bool>("input_gyro_invert_y"))};
  std::array<uint32_t,4> rows{};
  constexpr std::array<std::u16string_view,3> modes_en={u"Off",u"Hold ZL",u"Always"};
  constexpr std::array<std::u16string_view,3> modes_ru={u"Выкл.",u"При удержании ZL",u"Всегда"};
  const auto& modes=ru?modes_ru:modes_en;
  // Prepare all objects before modifying the real Controller children array.
  for (size_t i=0;i<rows.size();++i) {
    const uint32_t row=builder.Create(false), control=builder.Create(false), choices=builder.Create(true);
    const uint32_t story=builder.Text(stories[i]);  // shared by the row and its choices (the choice's story is the one shown)
    if (!story || !builder.Set(row,kLabel,builder.Text(labels[i])) || !builder.Set(row,kStory,story) ||
        !builder.Set(row,kType,builder.StockText(kTextSlider)) || !builder.Set(row,kOptionId,builder.Number(int(kFirstId+i))) ||
        !builder.Set(control,kDefaultValue,builder.Number(now[i]))) return false;
    for (int j=0;j<kSizes[i];++j) {
      const auto child=builder.Create(false);
      uint32_t text=0;
      if (i==1) {
        const std::string ascii=CvarValue(1,j);
        const std::u16string value(ascii.begin(),ascii.end());
        text=builder.Text(value);
      } else {
        text=builder.Text(i==0?modes[j]:ru?(j?u"Вкл.":u"Выкл."):(j?u"On":u"Off"));
      }
      if (!builder.Set(child,kLabel,text) || !builder.Set(child,kStory,story) || !builder.Push(choices,child)) return false;
    }
    if (!builder.Set(control,kChildren,choices) || !builder.Set(row,kControl,control)) return false;
    rows[i]=row;
  }
  for (auto row:rows) if (!builder.Push(array,row)) return false;
  return true;
}
} // namespace

void Load(rex::Runtime* runtime) {
  if (!Enabled() || !runtime) return;
  std::lock_guard lock(cfg_mutex);
#if REX_PLATFORM_WIN32
  settings_path=runtime->user_data_root()/"me3_gyro_pc_preview.cfg";
  REXLOG_INFO("[me3-gyro-menu] Windows preference preview enabled; motion input remains disabled");
#else
  settings_path=runtime->user_data_root()/"me3_gyro.cfg";
#endif
  save_enabled=true;
  Choices values=kUnset;
  if (!ReadPreferences(settings_path,values)) {
    auto backup=settings_path; backup+=".bak";
    if (!ReadPreferences(backup,values)) return;
    REXLOG_WARN("[me3-gyro-menu] recovered previous preference snapshot");
  }
  for (size_t i=0;i<values.size();++i) if (Apply(int(i),values[i])) saved[i]=values[i];
}
} // namespace me3::gyro

// The stock main-menu Settings loader iterates the TArray<OptionPage> passed
// in r5 into a new GFx array. Supply a temporary compact descriptor, preserving
// every untouched order/definition and the original profile/UObject fields.
extern "C" bool Me3LocalCampaignMonitorReadRange(uint32_t,uint32_t);
REX_HOOK_RAW(sub_82DD8580) {
  using namespace me3::gyro;
  using namespace me3::extras_settings;
  const auto original=[&]{__imp__sub_82DD8580(ctx,base);};
  if (!REXCVAR_GET(me3_menu_hide_online_settings) && !REXCVAR_GET(me3_pause_hide_online)) return original();
  constexpr uint32_t mode_offset=0x36C, array_offset=0x2E4, page_bytes=0x14;
  constexpr uint32_t frame_bytes=0x200, local_array=0x50, local_pages=0x60;
  static_assert(local_pages+kMaxPages*page_bytes<=frame_bytes);
  const uint32_t handler=ctx.r3.u32, array=ctx.r5.u32, old_sp=ctx.r1.u32;
  if (handler>UINT32_MAX-mode_offset || array!=handler+array_offset ||
      !Me3LocalCampaignMonitorReadRange(handler,mode_offset+1) ||
      old_sp<frame_bytes || (old_sp&15))
    return original();
  const auto mode=base[handler+mode_offset];
  if (!((mode==kModeMainMenu && REXCVAR_GET(me3_menu_hide_online_settings)) ||
        (mode==kModePause && REXCVAR_GET(me3_pause_hide_online)))) return original();
  const auto vtable=Read(base,handler);
  if (vtable!=0x823CC790 && vtable!=0x823CDE00) return original();
  const auto rows=Read(base,array), num=Read(base,array+4), cap=Read(base,array+8);
  if (num<2 || num>kMaxPages || cap<num || (rows&3) ||
      !Me3LocalCampaignMonitorReadRange(rows,num*page_bytes)) return original();
  const auto hidden=HiddenOnlineIndex(mode,num,[&](size_t i){
    const auto source=rows+static_cast<uint32_t>(i)*page_bytes;
    return std::pair{Read(base,source+0x0C),Read(base,source+0x10)};
  },mode==kModePause);
  if (!hidden) return original();
  const auto sp=old_sp-frame_bytes;
  auto* heap=REX_KERNEL_MEMORY()->LookupHeap(sp);
  const auto writable=static_cast<unsigned>(rex::memory::PageAccess::kReadWrite);
  if (!heap || (static_cast<unsigned>(heap->QueryRangeAccess(sp,old_sp-1))&writable)!=writable)
    return original();
  const auto omit=static_cast<uint32_t>(*hidden);
  auto* const dst=base+sp+local_pages;
  std::memcpy(dst,base+rows,omit*page_bytes);
  std::memcpy(dst+omit*page_bytes,base+rows+(omit+1)*page_bytes,(num-omit-1)*page_bytes);
  Put(base,sp,old_sp);
  Put(base,sp+local_array,sp+local_pages);
  Put(base,sp+local_array+4,num-1);
  Put(base,sp+local_array+8,num-1);
  const uint64_t saved_r1=ctx.r1.u64,saved_r5=ctx.r5.u64;
  ctx.r1.u64=sp;
  ctx.r5.u64=sp+local_array;
  original();
  ctx.r1.u64=saved_r1;
  ctx.r5.u64=saved_r5;
  static std::atomic_flag noted=ATOMIC_FLAG_INIT;
  if (!noted.test_and_set(std::memory_order_relaxed))
    REXLOG_INFO("[me3-settings] excluded Online from Settings page list (mode={})",mode);
}

REX_HOOK_RAW(sub_82DD8160) {
  using namespace me3::gyro;
  const uint32_t handler=ctx.r3.u32, page=ctx.r4.u32, def=ctx.r5.u32;
  if ((!Enabled() && !me3::postprocess::MenuEnabled()) || !handler || !page || !def) {
    __imp__sub_82DD8160(ctx,base); return;
  }
  const uint32_t label=Read(base,def+0x0C);
  if (label==kControllerLabel && Enabled()) live_handler=0;
  else if (label==kGraphicsLabel && me3::postprocess::MenuEnabled()) live_graphics_handler=0;
  else { __imp__sub_82DD8160(ctx,base); return; }
  const uint32_t vt=Read(base,handler);
  if (vt<0x82000000 || vt>=0x82400000 || Read(base,vt+0x23C)!=0x82DD5D00 ||
      Read(base,vt+0x240)!=0x82DD6388 || Read(base,vt+0x244)!=0x82DD6538) {
    __imp__sub_82DD8160(ctx,base); return;
  }
  const uint32_t wrapper=Read(base,handler+0x6C);
  const uint32_t movie=wrapper?Read(base,wrapper+0x34):0;
  PageScope scope({handler,page,movie,label});
  __imp__sub_82DD8160(ctx,base);
}

REX_HOOK_RAW(sub_831B9E90) {
  using namespace me3::gyro;
  const auto page=current_page.page;
  if (page && !current_page.inserted && ctx.r5.u32==kChildren && ctx.r3.u32==Read(base,page) &&
      ctx.r4.u32==Read(base,page+8)) {
    current_page.inserted=true;  // Also prevents re-entry during the native GFx calls.
    const bool ready=InsertRows(ctx,base,ctx.r6.u32,current_page.movie,current_page.label);
    // The guest page receives the complete set using its unmodified SetMember call below.
    __imp__sub_831B9E90(ctx,base);
    if (ready && ctx.r3.u32) {
      if (current_page.label==kGraphicsLabel) {
        live_graphics_handler=current_page.handler;
        static std::atomic_flag noted=ATOMIC_FLAG_INIT;
        if (!noted.test_and_set(std::memory_order_relaxed)) REXLOG_INFO("[me3-postprocess] {} next-launch Graphics rows installed",std::popcount(me3::postprocess::GraphicsSlots(REX_PLATFORM_WIN32,REX_PLATFORM_SWITCH)));
      } else {
        live_handler=current_page.handler;
        static std::atomic_flag noted=ATOMIC_FLAG_INIT;
        if (!noted.test_and_set(std::memory_order_relaxed)) REXLOG_INFO("[me3-gyro-menu] four Controller rows installed");
      }
    }
    return;
  }
  __imp__sub_831B9E90(ctx,base);
}

REX_HOOK_RAW(sub_82DD5D00) {
  using namespace me3::gyro;
  const int post_slot=me3::postprocess::OptionSlot(ctx.r4.u32);
  const bool post_visible=post_slot>=0 && (me3::postprocess::GraphicsSlots(REX_PLATFORM_WIN32,REX_PLATFORM_SWITCH)&(1u<<post_slot));
  if (post_visible && live_graphics_handler && ctx.r3.u32==live_graphics_handler && me3::postprocess::MenuEnabled()) {
    const int value=post_slot==me3::postprocess::kFrameCapSlot
        ? me3::postprocess::FrameCapPersistedValue(ctx.r5.s32) : ctx.r5.s32;
    me3::postprocess::SetMenuChoice(post_slot,value); return;
  }
  const int slot=Slot(ctx.r4.u32);
  if (!Enabled() || !live_handler || ctx.r3.u32!=live_handler || slot<0) {
    __imp__sub_82DD5D00(ctx,base); return;
  }
  const int choice=ctx.r5.s32;
  std::lock_guard lock(cfg_mutex);
  if (Apply(slot,choice)) {
    saved[slot]=choice; SaveLocked();
    REXLOG_INFO("[me3-gyro-menu] option {} selection {}",ctx.r4.u32,choice);
  }
}

REX_HOOK_RAW(sub_82DD6538) {
  using namespace me3::gyro;
  // Called after the stock reset confirmation. Its stock profile mapping returns
  // the ignored 0x80 sentinel for custom IDs, so the base call remains unchanged.
  const uint32_t handler=ctx.r3.u32, ids=ctx.r5.u32;
  const bool reset_gyro=Enabled() && live_handler && handler==live_handler;
  const bool reset_graphics=me3::postprocess::MenuEnabled() && live_graphics_handler && handler==live_graphics_handler;
  if ((reset_gyro || reset_graphics) && ids) {
    const uint32_t vt=Read(base,handler);
    if (vt>=0x82000000 && vt<0x82400000 && Read(base,vt+0x240)==0x82DD6388) {
      const uint32_t data=Read(base,ids), count=Read(base,ids+4), capacity=Read(base,ids+8);
      uint8_t mask=count==0?0x0F:0, graphics_mask=count==0?me3::postprocess::GraphicsSlots(REX_PLATFORM_WIN32,REX_PLATFORM_SWITCH):0;
      if (data && count<=128 && capacity>=count) for (uint32_t i=0;i<count;++i) {
        const uint32_t id=Read(base,data+4*i);
        const int slot=Slot(id), post_slot=me3::postprocess::OptionSlot(id);
        if (slot>=0) mask|=uint8_t(1u<<slot);
        if (post_slot>=0 && (me3::postprocess::GraphicsSlots(REX_PLATFORM_WIN32,REX_PLATFORM_SWITCH)&(1u<<post_slot))) graphics_mask|=uint8_t(1u<<post_slot);
      }
      if (reset_graphics && graphics_mask) me3::postprocess::ResetMenuChoices(graphics_mask);
      if (reset_gyro && mask) {
        std::lock_guard lock(cfg_mutex);
        const auto defaults=Reset(saved,mask);
        bool changed=false;
        for (size_t i=0;i<saved.size();++i) if ((mask&(1u<<i)) && Apply(int(i),defaults[i])) {
          saved[i]=defaults[i]; changed=true;
        }
        if (changed) SaveLocked();
      }
    }
  }
  __imp__sub_82DD6538(ctx,base);
}
