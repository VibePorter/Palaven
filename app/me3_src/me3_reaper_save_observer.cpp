#include "me3_reaper_save_observer.h"
#include "me3_reaper_startup.h"
#include "me3_reaper_last_load.h"
#include <atomic>
#include <bit>
#include <mutex>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <optional>
#include <thread>
#include <vector>
#include <rex/runtime.h>
#if defined(_WIN32)
#include <Windows.h>
#endif
#include <rex/platform.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/system/thread_state.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_BOOL(me3_menu_reaper_map, false, "ME3",
                   "Enable local Galaxy at War campaign-view integration; never queries EA data")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_menu_reaper_preview_continue, false, "ME3",
                   "Preview the validated local Continue save on the offline map during title startup")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
extern "C" void Me3TitleRenderTravel();
extern "C" void Me3RepaintStartupReaperMonitor(PPCContext&,uint8_t*);
REX_EXTERN(__imp__sub_82DE9F00);
REX_EXTERN(__imp__sub_82DEA020);
REX_EXTERN(__imp__sub_82D9C408);
REX_EXTERN(__imp__sub_82D9E188);
REX_EXTERN(__imp__sub_82D9C320);
REX_EXTERN(__imp__sub_82D046B0);  // SFXEngine.LoadSaveGame(SFXSaveGame*) body.

namespace me3::reaper_map {
namespace {
// Stock callback, renderer bridge and these snapshots are restricted to the UI
// game thread. No guest pointers survive the synchronous selected-save call.
thread_local Snapshot snapshot{};
thread_local uint64_t active=0, generation=0;
thread_local bool published=false, read_this_load=false;
thread_local bool native_fallback=false;
thread_local Snapshot startup_display{};
thread_local uint64_t loaded_profile=0;
struct CareerChoice {
  ContinueIdentity descriptor{};
  StockSaveTime timestamp{};
  Snapshot evidence{};
  bool present=false,conflict=false;
};
struct StartupScan {
  uint32_t menu=0;
  bool career_files_listed=false;
  uint32_t highest_manual_slot=0,parsed_saves_seen=0;
  std::array<CareerChoice,4> career_choices{};
  uint64_t profile=0;
  ContinueIdentity target{},candidate{};
  Snapshot evidence{};
  bool conflict=false,completed=false;
};
std::mutex startup_mutex;
StartupScan startup;
std::atomic<uint64_t> scan_generation{0};

uint32_t Read32(const uint8_t* b) {
  return uint32_t(b[0])<<24 | uint32_t(b[1])<<16 | uint32_t(b[2])<<8 | b[3];
}
const uint8_t* Checked(uint8_t* base,uint32_t address,size_t length) {
  if(!length || !address || length-1>UINT32_MAX-address) return nullptr;
  const auto* kernel=rex::runtime::current_kernel_state();
  if(!kernel || !kernel->memory())return nullptr;
  auto* memory=kernel->memory();
  auto* heap=memory->LookupHeap(address);
  if(!heap)return nullptr;
  rex::memory::HeapAllocationInfo region{};
  if(!heap->QueryRegionInfo(address,&region) || address<region.base_address ||
     uint64_t(address)+length>uint64_t(region.base_address)+region.region_size ||
     !(region.state&rex::memory::kMemoryAllocationCommit) ||
     !(region.protect&rex::memory::kMemoryProtectRead))return nullptr;
  if(heap->QueryRangeAccess(address,address+static_cast<uint32_t>(length-1))==
     rex::memory::PageAccess::kNoAccess)return nullptr;
  const uint8_t* p=memory->TranslateVirtual<const uint8_t*>(address);
  return p==base+address?p:nullptr;
}
uint64_t LocalProfile() {
  const auto* kernel=rex::runtime::current_kernel_state();
  const auto* profile=kernel?kernel->user_profile():nullptr;
  return profile && profile->signin_state()?profile->xuid():0;
}
#if REX_PLATFORM_WIN32
namespace fs=std::filesystem;
using namespace last_load;
struct CacheScope {
  fs::path data_root, save_root;
  uint64_t profile=0;
  bool operator==(const CacheScope&) const=default;
  bool Valid()const{return profile && !data_root.empty() && !save_root.empty();}
};
CacheScope ScopeForProfile() {
  const auto* kernel=rex::runtime::current_kernel_state();
  const auto* content=kernel?kernel->content_manager():nullptr;
  const auto* runtime=rex::Runtime::instance();
  if(!content || !runtime || kernel->title_id()!=0x4541095D)return {};
  const auto save_root=content->saved_game_root().empty()?content->root_path():content->saved_game_root();
  return {runtime->user_data_root(),save_root,LocalProfile()};
}
fs::path PackageRoot(const CacheScope& where) {
  return where.save_root/fmt::format("{:016X}",where.profile)/"4541095D"/"00000001";
}
fs::path CachePath(const CacheScope& where) {
  return where.data_root/fmt::format("me3_gaw_last_loaded_{:016X}.bin",where.profile);
}
bool CheckedRawFile(const CacheScope& where,const last_load::Entry& entry) {
  if(!where.Valid() || !Valid(entry) || entry.key.profile!=where.profile)return false;
  std::error_code ec;
  const auto package=PackageRoot(where);
  const auto relative=fs::path(Part(entry.key.career))/fs::path(Part(entry.key.filename));
  const auto save_root=fs::canonical(where.save_root,ec);
  if(ec)return false;
  const auto canonical=fs::canonical(package,ec);
  if(ec || canonical.lexically_relative(save_root)!=package.lexically_relative(where.save_root))return false;
  const auto file=fs::canonical(package/relative,ec);
  if(ec || file.lexically_relative(canonical)!=relative || !fs::is_regular_file(file,ec) || ec)return false;
  const auto size=fs::file_size(file,ec);
  if(ec || size!=entry.file.size)return false;
  const auto modified=fs::last_write_time(file,ec);
  if(ec)return false;
  std::vector<uint8_t> bytes(static_cast<size_t>(size));
  std::ifstream in(file,std::ios::binary);
  if(!in.read(reinterpret_cast<char*>(bytes.data()),static_cast<std::streamsize>(bytes.size())) ||
      in.peek()!=std::char_traits<char>::eof())return false;
  if(fs::last_write_time(file,ec)!=modified || ec)return false;
  return Hash(bytes)==entry.file.digest;
}
std::optional<last_load::Entry> ReadLastLoaded(const CacheScope& where) {
  const auto path=CachePath(where);
  std::error_code ec;
  if(!fs::is_regular_file(fs::symlink_status(path,ec)) || ec || fs::file_size(path,ec)!=kBytes || ec)return {};
  std::ifstream in(path,std::ios::binary);
  Bytes bytes{};
  last_load::Entry result;
  if(!in.read(reinterpret_cast<char*>(bytes.data()),static_cast<std::streamsize>(bytes.size())) ||
      in.peek()!=std::char_traits<char>::eof() || !Decode(bytes,result) || !CheckedRawFile(where,result))return {};
  return result;
}
bool SaveLastLoaded(const CacheScope& where,const last_load::Entry& entry) {
  if(!CheckedRawFile(where,entry))return false;
  const auto final=CachePath(where);
  auto temporary=final;
  temporary+=fmt::format(".{}.tmp",::GetCurrentProcessId());
  // Only a port-owned temporary sibling. No touching saves or game profile.
  const HANDLE out=::CreateFileW(temporary.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
  if(out==INVALID_HANDLE_VALUE)return false;
  const auto bytes=Encode(entry);
  DWORD written=0;
  const bool complete=::WriteFile(out,bytes.data(),static_cast<DWORD>(bytes.size()),&written,nullptr) &&
                      written==bytes.size() && ::FlushFileBuffers(out);
  const bool closed=::CloseHandle(out)!=0;
  if(complete && closed && ::MoveFileExW(temporary.c_str(),final.c_str(),
                                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))return true;
  ::DeleteFileW(temporary.c_str());
  return false;
}
struct CacheJob { CacheScope where; std::optional<last_load::Entry> entry; };
class CacheIo {
 public:
  std::optional<last_load::Entry> Poll(const CacheScope& scope) {
    if(!scope.Valid())return {};
    std::scoped_lock lock(mutex_);
    if(scope!=current_) {
      current_=scope;output_.reset();read_=scope;cv_.notify_one();
    }
    return output_;
  }
  void Store(CacheScope scope,last_load::Entry entry) {
    if(!scope.Valid() || !Valid(entry))return;
    std::scoped_lock lock(mutex_);
    write_=CacheJob{std::move(scope),entry};
    cv_.notify_one();
  }
 private:
  void Work(std::stop_token stop) {
    for(;;) {
      std::optional<CacheJob> job;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock,stop,[&]{return read_.has_value()||write_.has_value();});
        if(write_) { job=std::move(write_);write_.reset(); }
        else if(read_) {job=CacheJob{std::move(*read_),{}};read_.reset();}
        else return;
      }
      try {
      if(job->entry) {
        const bool ok=SaveLastLoaded(job->where,*job->entry);
        if(ok) {
          std::scoped_lock lock(mutex_);
          if(current_==job->where)output_=job->entry;
        }
        REXLOG_INFO("[me3-gaw-last-load] stored verified loaded save cache {}",ok);
      } else {
        const auto result=ReadLastLoaded(job->where);
        {
          std::scoped_lock lock(mutex_);
          if(current_==job->where)output_=result;
        }
        REXLOG_INFO("[me3-gaw-last-load] verified previous loaded save unchanged {}",result.has_value());
      }
      } catch(...) {
        REXLOG_INFO("[me3-gaw-last-load] local cache unavailable; no preview published");
      }
    }
  }
  std::mutex mutex_;
  std::condition_variable_any cv_;
  CacheScope current_;
  std::optional<CacheScope> read_;
  std::optional<CacheJob> write_;
  std::optional<last_load::Entry> output_;
  std::jthread worker_{[this](std::stop_token stop){Work(stop);}};
};
CacheIo& LastLoadIo() {static CacheIo io;return io;}
struct ParsedSource {
  uint32_t object=0;
  CacheScope scope;
  last_load::Entry entry;
  std::chrono::steady_clock::time_point when{};
};
std::mutex parsed_source_mutex;
ParsedSource last_parsed_source;
bool PreviewEnabled();
void CaptureActualLoadFile(uint8_t* base,uint32_t selected,uint32_t file_string,uint32_t data_array) {
  if(!PreviewEnabled() || !selected)return;
  const auto scope=ScopeForProfile();
  if(!scope.Valid())return;
  const auto* kernel=rex::runtime::current_kernel_state();
  // Native load-result worker, while the actual successfully decoded package
  // is still mounted. Never use another career or search the content tree.
  const auto mounted=kernel->content_manager()->GetOpenPackagePath("me3careers").lexically_normal();
  if(mounted.empty() || mounted.parent_path()!=PackageRoot(scope).lexically_normal())return;
  const auto career=mounted.filename().u16string();
  const auto* str=Checked(base,file_string,12);
  const auto* data=Checked(base,data_array,12);
  if(!str || !data || !SafeCareer(career) || career.size()>=kCareer)return;
  const auto units=Read32(str+4),size=Read32(data+4);
  if(units<2 || units>kFilename-6 || size<8 || size>kMaxSave ||
     Read32(str+8)<units || Read32(data+8)<size)return;
  const auto* label=Checked(base,Read32(str),size_t(units)*2);
  const auto* bytes=Checked(base,Read32(data),size);
  if(!bytes || !label || label[2*(units-1)] || label[2*(units-1)+1])return;
  std::string filename;
  for(uint32_t i=0;i<units-1;++i) {
    if(label[2*i] || label[2*i+1]<0x20 || label[2*i+1]>0x7E)return;
    filename.push_back(char(label[2*i+1]));
  }
  if(!filename.ends_with(".xbsav"))filename+=".xbsav";
  if(!SafeFilename(filename))return;
  last_load::Entry entry;
  entry.key.profile=scope.profile;
  std::copy(career.begin(),career.end(),entry.key.career.begin());
  std::copy(filename.begin(),filename.end(),entry.key.filename.begin());
  entry.file={size,Hash({bytes,size})};
  {
    std::scoped_lock lock(parsed_source_mutex);
    last_parsed_source={selected,scope,entry,std::chrono::steady_clock::now()};
  }
  REXLOG_INFO("[me3-gaw-last-load] bound the validated stock load to its actual local file");
}
void StoreAcceptedLoad(uint8_t* base,uint32_t engine,uint32_t selected) {
  if(!PreviewEnabled() || !snapshot.has_snapshot() || engine>UINT32_MAX-0x9f0)return;
  // Stock LoadSaveGame writes the accepted SFXSaveGame to engine+0x9F0.
  const auto* accepted=Checked(base,engine+0x9f0,4);
  if(!accepted || Read32(accepted)!=selected)return;
  ParsedSource parsed;
  {
    std::scoped_lock lock(parsed_source_mutex);
    if(last_parsed_source.object!=selected || last_parsed_source.scope.profile!=loaded_profile ||
       std::chrono::steady_clock::now()-last_parsed_source.when>std::chrono::seconds(30)) {
      REXLOG_INFO("[me3-gaw-last-load] real load accepted but no exact file binding");
      return;
    }
    parsed=std::move(last_parsed_source);last_parsed_source={};
  }
  parsed.entry.evidence=snapshot.ExportEvidence();
  LastLoadIo().Store(std::move(parsed.scope),parsed.entry);
}
#else
void CaptureActualLoadFile(uint8_t*,uint32_t,uint32_t,uint32_t) {}
void StoreAcceptedLoad(uint8_t*,uint32_t,uint32_t) {}
#endif
ContinueIdentity Descriptor(uint8_t* base,uint32_t address,uint64_t profile) {
  const auto* hdr=Checked(base,address,0x14);
  if(!hdr || !profile)return {};
  ContinueIdentity key{};
  key.profile=profile;key.slot=Read32(hdr+0x0C);key.type=hdr[0x10];
  const uint32_t n=Read32(hdr+4), cap=Read32(hdr+8);
  if(n<2 || n>key.career.size() || cap<n)return {};
  const auto* data=Checked(base,Read32(hdr),static_cast<size_t>(n)*2);
  if(!data || data[(n-1)*2] || data[(n-1)*2+1])return {};
  for(uint32_t i=0;i<n-1;++i) {
    const auto c=char16_t(uint16_t(data[2*i])<<8|data[2*i+1]);
    if(c<0x20 || c==u'/' || c==u'\\' || c==u':')return {};
    key.career[i]=c;
  }
  key.Normalize();
  return key.CareerKnown()?key:ContinueIdentity{};
}
ContinueIdentity CurrentContinue(uint8_t* base,uint64_t profile) {
  // 82D67C60 (GetCurrentSaveDescriptor) copies from this exact native
  // save manager's descriptor at +4, independent of syntax/file dates.
  const auto* slot=Checked(base,0x83ADF7DC,4);
  const uint32_t manager=slot?Read32(slot):0;
  return manager && manager<=UINT32_MAX-4?Descriptor(base,manager+4,profile):ContinueIdentity{};
}
bool ReadEvidence(uint8_t* base,uint32_t id,Snapshot& dst,uint64_t epoch,uint32_t& n) {
  const auto* save=Checked(base,id,0x3bc);
  if(!save || Read32(save)!=0x823B5368)return false;
  const uint32_t version=Read32(save+0x3a0);
  // Parser 82D9D100 checks CRC and successful decode before setting bit 31.
  if(version<58 || version>59 || !(Read32(save+0x3b8)&0x80000000u))return false;
  const auto ptr=Read32(save+0x29c), max=Read32(save+0x2a4);
  n=Read32(save+0x2a0);
  if(n>4096 || n>max || (ptr&3) || (n && !Checked(base,ptr,size_t(n)*12)))return false;
  return dst.AcceptRuntimeV59(epoch,version,n?base+ptr:nullptr,size_t(n)*12,n);
}
bool PreviewEnabled() {
  return ObserverEnabled() && REXCVAR_GET(me3_menu_reaper_preview_continue);
}
void BeginStartup(uint8_t* base,uint32_t menu) {
  if(!PreviewEnabled() || !menu)return;
  const auto profile=LocalProfile();
  const auto key=CurrentContinue(base,profile);
  {
    std::scoped_lock lock(startup_mutex);
    startup={};
    startup.menu=menu;
    startup.profile=profile;
    startup.target=key;
    ++scan_generation;
  }
  startup_display={};
  REXLOG_INFO("[me3-gaw-startup] stock career scan started; local profile {} career {} explicit slot {} stock career-default {}",
              profile!=0,key.CareerKnown(),key.Known(),key.CareerDefault());
}
// The exact native file list produced for the career also includes malformed
// saves: stock chooses the highest numbered manual slot before trying CRC.
void ObserveCareerFiles(uint8_t* base,uint32_t output) {
  if(!PreviewEnabled())return;
  const auto profile=LocalProfile();
  const auto seq=scan_generation.load();
  if(!seq || !profile)return;
  std::scoped_lock lock(startup_mutex);
  if(seq!=scan_generation || !startup.menu || startup.completed || startup.profile!=profile)return;
  if(!startup.target.CareerKnown())startup.target=CurrentContinue(base,profile);
  if(!startup.target.CareerDefault())return;
  const auto* arr=Checked(base,output,12);
  if(!arr)return;
  const uint32_t rows=Read32(arr), n=Read32(arr+4), cap=Read32(arr+8);
  if(!n || n>512 || cap<n || !Checked(base,rows,size_t(n)*0x20))return;
  bool matching=false;
  uint32_t high=0;
  for(uint32_t i=0;i<n;++i) {
    const auto item=Descriptor(base,rows+i*0x20,profile);
    if(!item.SameCareer(startup.target))return;
    if(item.type==0 && item.slot<10000 && item.slot>high)high=item.slot;
    matching=true;
  }
  if(matching) {
    if(startup.career_files_listed && startup.highest_manual_slot!=high)startup.conflict=true;
    startup.highest_manual_slot=high;
    startup.career_files_listed=true;
  }
}
bool ParsedStockSaveTime(uint8_t* base,uint32_t save,StockSaveTime& out) {
  const auto* s=Checked(base,save,0x3bc);
  if(!s || Read32(s)!=0x823B5368 || !(Read32(s+0x3b8)&0x80000000u))return false;
  out={std::bit_cast<int32_t>(Read32(s+0x368)),std::bit_cast<int32_t>(Read32(s+0x364)),
       std::bit_cast<int32_t>(Read32(s+0x360)),std::bit_cast<int32_t>(Read32(s+0x35c))};
  return true;
}
void AcceptStartupCandidate(uint8_t* base,uint32_t descriptor,uint32_t parsed) {
  if(!PreviewEnabled() || !parsed || !descriptor)return;
  const auto seq=scan_generation.load();
  if(!seq)return;
  // Decode only the identifying metadata for other items; never copy their
  // game records. The stock background worker already decoded these saves.
  const auto candidate=Descriptor(base,descriptor,LocalProfile());
  if(!candidate.Known())return;
  std::scoped_lock lock(startup_mutex);
  if(seq!=scan_generation || !startup.menu || startup.completed ||
     startup.profile!=candidate.profile || startup.conflict)return;
  if(startup.parsed_saves_seen<65535)++startup.parsed_saves_seen;
  // Some title paths establish the local stock descriptor after the scan
  // begins. Only accept that actual descriptor, then require it again when
  // the stock callback finishes and before displaying anything.
  if(!startup.target.CareerKnown()) {
    const auto now=CurrentContinue(base,candidate.profile);
    if(!now.SameCareer(candidate))return;
    startup.target=now;
  }
  if(startup.target.CareerDefault()) {
    if(!startup.career_files_listed || !startup.target.SameCareer(candidate) ||
       candidate.type>3 || (candidate.type==0 && candidate.slot!=startup.highest_manual_slot))return;
    StockSaveTime saved_time;
    if(!ParsedStockSaveTime(base,parsed,saved_time))return;
    Snapshot found;
    uint32_t n=0;
    ReadEvidence(base,parsed,found,found.BeginSelection(),n);
    auto& choice=startup.career_choices[candidate.type];
    if(choice.present && (choice.descriptor!=candidate || choice.timestamp!=saved_time ||
                          !choice.evidence.SameEvidence(found)))choice.conflict=true;
    else if(!choice.present)choice={candidate,saved_time,found,true,false};
    return;
  }
  if(startup.target!=candidate)return;
  Snapshot found;
  const auto epoch=found.BeginSelection();
  uint32_t count=0;
  if(!ReadEvidence(base,parsed,found,epoch,count))return;
  if(startup.evidence.has_snapshot() && !startup.evidence.SameEvidence(found)) {
    startup.conflict=true;
    startup.evidence={};
    return;
  }
  startup.evidence=found;startup.candidate=candidate;
}
bool EndStartup(uint8_t* base,uint32_t menu) {
  if(!PreviewEnabled())return false;
  const auto now=CurrentContinue(base,LocalProfile());
  std::scoped_lock lock(startup_mutex);
  if(!menu || startup.menu!=menu || startup.completed)return false;
  if(!now.CareerKnown() || now!=startup.target || startup.conflict)startup.evidence={};
  else if(now.CareerDefault()) {
    const CareerChoice* winner=nullptr;
    StockSaveTime best{};
    bool ambiguous=false;
    for(const auto i:kStockCareerTypeOrder) {
      const auto& choice=startup.career_choices[i];
      ambiguous|=choice.conflict;
      if(choice.present && BeatsStockCareerBest(choice.timestamp,best)) {
        best=choice.timestamp;winner=&choice;
      }
    }
    if(!ambiguous && winner && startup.career_files_listed) {
      startup.candidate=winner->descriptor;
      startup.evidence=winner->evidence;
    }
  } else if(!now.Known() || startup.candidate!=now)startup.evidence={};
  startup.completed=true;
  REXLOG_INFO("[me3-gaw-startup] stock scan finished; career {} exact slot {} stock career-default {} file list {} parsed save results {} validated Continue snapshot {}",
              now.CareerKnown(),now.Known(),now.CareerDefault(),startup.career_files_listed,
              startup.parsed_saves_seen,startup.evidence.has_snapshot());
  return true;
}
void Observe(uint8_t* base,uint32_t selected) {
  if(!active || active!=generation || read_this_load)return;
  read_this_load=true;
  uint32_t n=0;
  if(!ReadEvidence(base,selected,snapshot,active,n)) {
    REXLOG_INFO("[me3-gaw] snapshot rejected: unvalidated or unreadable local save");return;
  }
  loaded_profile=LocalProfile();
  REXLOG_INFO("[me3-gaw] snapshot accepted: {} system records, {} mapped marked clusters, source {}",n,
              snapshot.Clusters().size,native_fallback?"native selected object":"menu load callback");
}
}
bool ObserverEnabled() {static const bool enabled=REXCVAR_GET(me3_menu_reaper_map);return enabled;}
void ObserverInvalidate() {
  generation=snapshot.BeginSelection();active=0;published=false;read_this_load=false;loaded_profile=0;
  if(PreviewEnabled()) {
    std::scoped_lock lock(startup_mutex);
    startup={};++scan_generation;
    startup_display={};
  }
}
void ObserverRefreshStartup(uint8_t* base) {
  if(!PreviewEnabled())return;
  const auto profile=LocalProfile();
  if(published && loaded_profile && loaded_profile!=profile)ObserverInvalidate();
  if(published)return;  // A manually selected save snapshot is authoritative.
  const auto current=CurrentContinue(base,profile);
  {
    std::scoped_lock lock(startup_mutex);
    startup_display=(startup.completed && startup.candidate.Known() &&
                     current.CareerKnown() && current==startup.target)
        ?startup.evidence:Snapshot{};
  }
#if REX_PLATFORM_WIN32
  if(!current.CareerKnown() && !startup_display.has_snapshot()) {
    const auto previous=LastLoadIo().Poll(ScopeForProfile());
    if(previous)startup_display=last_load::DecodeEvidence(*previous);
  }
#endif
}
ScopedSelectedLoad::ScopedSelectedLoad(bool enabled) {
  if(!enabled)return;
  ObserverInvalidate();generation_=generation;active=generation_;
}
ScopedSelectedLoad::~ScopedSelectedLoad() {
  if(generation_ && active==generation_) {active=0;published=snapshot.has_snapshot();}
}
Markers ObservedClusters() {return published?snapshot.Clusters():startup_display.Clusters();}
Regions ObservedRegions() {return published?snapshot.RegionCounts():startup_display.RegionCounts();}
bool ObserverHasSnapshot() {return published || startup_display.has_snapshot();}
}

extern "C" void Me3CaptureActualLoadFile(uint8_t* base,uint32_t selected,uint32_t file_string,uint32_t data_array) {
  me3::reaper_map::CaptureActualLoadFile(base,selected,file_string,data_array);
}
REX_HOOK_RAW(sub_82DE9F00) {
  me3::reaper_map::BeginStartup(base,ctx.r3.u32);
  __imp__sub_82DE9F00(ctx,base);
}
REX_HOOK_RAW(sub_82DEA020) {
  const auto menu=ctx.r3.u32;
  __imp__sub_82DEA020(ctx,base);
  if(me3::reaper_map::EndStartup(base,menu)) Me3RepaintStartupReaperMonitor(ctx,base);
}
REX_HOOK_RAW(sub_82D9E188) {
  const auto output=ctx.r5.u32;
  __imp__sub_82D9E188(ctx,base);
  me3::reaper_map::ObserveCareerFiles(base,output);
}
REX_HOOK_RAW(sub_82D9C408) {
  me3::reaper_map::AcceptStartupCandidate(base,ctx.r4.u32,ctx.r5.u32);
  __imp__sub_82D9C408(ctx,base);
}
REX_HOOK_RAW(sub_82D9C320) {
  me3::reaper_map::AcceptStartupCandidate(base,ctx.r4.u32,ctx.r5.u32);
  __imp__sub_82D9C320(ctx,base);
}
REX_HOOK_RAW(sub_82D046B0) {
  Me3TitleRenderTravel();
  using namespace me3::reaper_map;
  if (!ObserverEnabled()) {__imp__sub_82D046B0(ctx,base);return;}
  const uint32_t engine=ctx.r3.u32, object=ctx.r4.u32;
  // Two verified stock callsites: script wrapper and native direct resume.
  // Do not clear the published snapshot on a nested/repeated stock call.
  if(active) {
    Observe(base,object);
    __imp__sub_82D046B0(ctx,base);
    StoreAcceptedLoad(base,engine,object);
    return;
  }
  if(!ctx.r4.u32) {__imp__sub_82D046B0(ctx,base);return;}
  ScopedSelectedLoad selected(true);
  native_fallback=true;
  Observe(base,object);
  native_fallback=false;
  __imp__sub_82D046B0(ctx,base);
  StoreAcceptedLoad(base,engine,object);
}

