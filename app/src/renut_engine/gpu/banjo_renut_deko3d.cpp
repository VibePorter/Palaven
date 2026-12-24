// banjo-nx (2026-10-17): Renut's renderer on plume's deko3d back end (banjo_renut_deko3d.h, docs/deko3d-renderer.md).
#include "renut_engine/gpu/banjo_renut_deko3d.h"

#include <atomic>
#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <climits>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <chrono>
#include <thread>  // ultimate base port 525: DkshCacheSyncMain
#include <unordered_map>
#include <unordered_set>  // port 525
#include <vector>

#include <unistd.h>  // ftruncate (LoadCache)

#include <fmt/format.h>
#include <rex/logging.h>
#include <zstd.h>

#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/shaders/shader_cache.h"  // peggle2-nx: MissingGameShaders

#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif

// The GLSL package (tools/deko3d_shader_package.py: deko3d_glsl_switch.cpp embeds it); absent from builds made without
// one, hence weak.
extern const uint8_t g_deko3dGlslPackage[] __attribute__((weak));
extern const size_t g_deko3dGlslPackageSize __attribute__((weak));

// ME2 (2026-11-14, from the Dunwall port 2026-11-12, the GPU timeout 0xD5C at a level load): every piece of GPU work numbered, the GPU writing the
// number when done; a failed channel kickoff logs the work the GPU stopped in ("breadcrumbs:" in deko3d.log). Costs a
// GPU report per piece of work: diagnostic runs only.
// ME3 (2026-12-12, ultimate base port 351, dmc_devil-nx's dmc_deko3d_srgb_register_kept): plume's Deko3DOptions.
// ME3 (2026-12-19, ultimate base port 774, from edge_of_time_nx / nfsmw-nx): deko3d 0.5.0's dkCmdBufBindVtxBuffers reserves 5
// words a stream and writes 6, so a bind at the very end of a command block wrote up to 60 bytes past it (a rare GPU
// fault). 256 bytes at the end of each block are not given to deko3d. Init-only: the blocks are made as they are asked for.
REXCVAR_DEFINE_BOOL(me3_deko3d_command_slack, true, "ME3/Renderer",
                    "deko3d is told 256 bytes less than each command block holds, for the words its vertex buffer bind "
                    "writes past what it reserved (a rare GPU fault). Off: whole blocks (as before)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_deko3d_srgb_register_kept, true, "ME3/Renderer",
                    "deko3d: the framebuffer sRGB register written at a target bind only when it changes within the "
                    "command list (port 351). The same register. false: at every bind, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me2_gpu_breadcrumbs, false, "ME2",
                    "Diagnostic: GPU breadcrumbs (deko3d), dumped to deko3d.log when the GPU channel dies")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Dunwall (2026-11-13): exact breadcrumbs (plume_deko3d.h Deko3DSetBreadcrumbsExact): a full GPU barrier before each
// number, so the dump names the work that hung, not just the oldest unfinished one. Slow: diagnostic runs only.
REXCVAR_DEFINE_BOOL(me2_gpu_breadcrumbs_exact, false, "ME2",
                    "Diagnostic: with me2_gpu_breadcrumbs, the GPU finishes each piece of work before the next starts "
                    "(the dump then names the piece that hung). Slow")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Dunwall (2026-11-13): the level-load GPU timeout happened with the block arena and not without it; the arena's best
// fit gives a just-destroyed block's range straight to the next block of the same size (the upload ring's 32 MB chunks).
REXCVAR_DEFINE_INT32(me2_deko3d_arena_quarantine_ms, 0, "ME2",
                     "deko3d: a destroyed memory block's arena range is given to a new block only this many ms after "
                     "the destroy (0 = at once, as before)")
    .range(0, 60000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13, port 397; fable2-nx 2026-11-17, the ultimate base's renut_deko3d_image_pool_mb, 64 there): see
// plume_deko3d.h Deko3DSetImagePoolMb. An optimisation (Fable 2: ~10% of its render thread making textures again every
// frame), so off by default here.
REXCVAR_DEFINE_INT32(me3_deko3d_image_pool_mb, 0, "ME3/Renderer",
                     "deko3d: retired textures' images (memory and GPU image) reused by new textures of the same "
                     "layout instead of made again, up to this many MB kept ready (none while the heap's room is under "
                     "256 MB; dropped when an image cannot be made). 0: off, as before. The ultimate base uses 64")
    .range(0, 512)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Ultimate base port 525 (lp3-nx, 2026-11-26): see DkshCache.
REXCVAR_DEFINE_BOOL(lp3_dksh_store_unlocked, true, "Banjo/Enhancements",
                    "deko3d (lp3-nx, its test 20's 4-6 s stalls): a new DKSH cache record is written with the cache's "
                    "index lock free (the write and flush under a lock of the file's own) and synced to the SD card "
                    "once a second by a thread, instead of every record written and synced under the one lock that "
                    "every cache lookup takes (the render thread waited for the card). The same records. false: as "
                    "before. Read at start")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-23): see DkshPack.
REXCVAR_DEFINE_BOOL(me3_dksh_ram, false, "ME3/Renderer",
                    "deko3d: the compiled shaders are kept packed in RAM (deko3d_shaders.pack beside the NRO, ~145 MB, "
                    "read at the start) instead of read from the SD card when a pipeline first needs them. The same "
                    "shaders. Without the file, or for a shader it lacks: the card, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-24, B87 and B89 console logs): the first 9-10 s of the preparation only sorted the shaders by their place
// in the DKSH cache file, which is of no use with me3_dksh_ram, and then unpacked and hashed every GLSL text again.
REXCVAR_DEFINE_BOOL(me3_shader_prep_direct, false, "ME3/Renderer",
                    "deko3d: with the compiled shaders in RAM (me3_dksh_ram) the startup preparation skips the sorting "
                    "pass and loads each shader's code by its key, without making a shader object. The same shaders. "
                    "false: as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// The preparation ran at the game threads' own priority (0x3B) on core 2, which the game's loading threads prefer: every
// wait of theirs (a lock, a read) could cost a whole 10 ms turn (75 opens took 4.5-5.4 s; two of them at a time, each
// 150-370 ms, all of them waits). A thread waiting for one of its locks lends it its priority (Horizon's mutexes).
REXCVAR_DEFINE_INT32(me3_shader_prep_priority, 0, "ME3/Renderer",
                     "Horizon priority of the background shader preparation (62 = below the game's threads, which are "
                     "59; the uam thread uses it too). 0: 59, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Ultimate base port 228 (banjo-nx, 2026-11-01; plume's Deko3DGlslSource says why).
REXCVAR_DEFINE_BOOL(banjo_deko3d_glsl_on_demand, true, "Banjo/Renut",
                    "deko3d: a shader's GLSL is unpacked from the package again when a new variant needs it instead "
                    "of being kept with the shader (35 KB a shader on average). false: kept, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Ultimate base port 282 (blur-nx, 2026-11-23, the boot crash): sdk/src/ui/switch_perf.cpp reads both by name. A
// refused nvMapCreate or GPU mapping aborts the process inside deko3d (dkMemBlockCreate has no failure path); it is
// made again, with waits of 1 to 250 ms, and each failure is logged ("nv failure" in deko3d.log). 0: no second call.
REXCVAR_DEFINE_INT32(switch_nv_map_retry_ms, 10000, "Banjo/Renut",
                     "Switch: how long a refused nvMapCreate or GPU mapping is tried again before deko3d's abort (ms)")
    .range(0, 60000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(blur_nv_fail_inject, 0, "Banjo/Debug",
                     "Switch test: every this many pins and GPU mappings, the first call is failed before it reaches "
                     "nvservices, so switch_nv_map_retry_ms's second tries are seen to work (0: off; a test boot only)")
    .range(0, 100000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Ultimate base port 558 (watchdogs-nx 8b9573a9; plume's Deko3DOptions::discardClears / warpScratchKB say why).
REXCVAR_DEFINE_BOOL(banjo_deko3d_discard_clears, true, "Banjo/Renut",
                    "deko3d: a render target renut has just made is cleared (colour 0, depth 1) instead of keeping what "
                    "its memory held: a reused target's old tiles showed through Watch Dogs' and Far Cry 4's menus as "
                    "stripes on the console. false: as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(banjo_deko3d_warp_scratch_kb, 128, "Banjo/Renut",
                     "deko3d: each GPU warp's scratch memory in KiB, fixed at start; a shader needing more is not "
                     "loaded (deko3d.log names it). Watch Dogs' 3D vertex shaders needed ~151 KiB")
    .range(32, 1024)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Ultimate base port 591 (Theft4-NX U45, ffaa3ac; plume's Deko3DOptions::compileLendDrawOnly says why).
REXCVAR_DEFINE_BOOL(banjo_deko3d_compile_lend_draw_only, true, "Banjo/Renut",
                    "deko3d: a blocking shader compile raises the uam thread to the waiting thread's priority only when "
                    "that thread draws (the game stops for it); a background waiter (the pipeline prebuild worker) "
                    "lends nothing (Theft4-NX: its priority lent to 13 s compiles starved a game thread on the same "
                    "core, freezes of 1-8 s). false: every blocking compile lends, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Ultimate base port 564 (fnv-nx; plume's Deko3DOptions::compileRecheck).
REXCVAR_DEFINE_BOOL(banjo_deko3d_compile_recheck, true, "Banjo/Renut",
                    "deko3d: a shader compile a thread waits for is stored in the DKSH cache as the compiler finishes "
                    "it, and the compiler looks there before each such compile, so the same cache miss asked twice at "
                    "once (a draw and the prebuild) compiles once. The same code. false: as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-24): what the PC's cache lacks, from the console (docs: work/shader_trace_1224.md).
REXCVAR_DEFINE_STRING(me3_shader_trace, "", "ME3",
                      "deko3d: folder next to the program that records every shader compiled while the game runs: a line "
                      "in compiles.tsv ([shader-trace] in the log) and the exact text as <key>.vert/.frag.glsl, which "
                      "tools/deko3d_variant_cache.py --texts compiles ahead. Empty: off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace banjo::renut_gpu::deko3d {

namespace {

#pragma pack(push, 1)
struct PackageHeader {
  char magic[4];
  uint32_t version, count, dictSize, tableOffset, dataOffset, reserved[2];
};
struct PackageEntry {
  uint64_t hash;
  uint32_t offset, compressedSize, size, stage;
  uint32_t boolMask[8];
};
#pragma pack(pop)
static_assert(sizeof(PackageEntry) == 56, "tools/deko3d_shader_package.py's entry");

// One GLSL package: the one built into the NRO, or (peggle2-nx, 2026-10-20; sa2-nx 1.0.3) deko3d_glsl.bin beside it,
// which the web installer makes from the player's own game files (a build for distribution carries no translated
// game shader: SA2_RENUT_RELEASE_SHADERS).
struct Package {
  bool ok = false;
  std::vector<uint8_t> file;  // the file's bytes (the built-in package is used in place)
  const uint8_t *base = nullptr;
  size_t size = 0;
  const PackageHeader *header = nullptr;
  const PackageEntry *entries = nullptr;
  const uint8_t *data = nullptr;
  ZSTD_DDict *dict = nullptr;  // none when the package has no dictionary (the installer's: raw zstd frames)
  std::mutex mutex;            // the decompression context
  ZSTD_DCtx *dctx = nullptr;
};

// Index 0: beside the NRO (looked up first), 1: built in.
struct Packages {
  std::once_flag once;
  Package source[2];
};
Packages g_packages;

bool Attach(Package &p, const uint8_t *base, size_t size, const char *what) {
  if (size < sizeof(PackageHeader))
    return false;
  const auto *h = reinterpret_cast<const PackageHeader *>(base);
  const uint64_t table_end = uint64_t(h->tableOffset) + uint64_t(h->count) * sizeof(PackageEntry);
  if (std::memcmp(h->magic, "BDKG", 4) != 0 || h->version != 1 || sizeof(PackageHeader) + uint64_t(h->dictSize) > size ||
      table_end > size || h->dataOffset > size) {
    REXLOG_ERROR("[deko3d] {}: not a GLSL package this build reads", what);
    return false;
  }
  const auto *entries = reinterpret_cast<const PackageEntry *>(base + h->tableOffset);
  for (uint32_t i = 0; i < h->count; ++i) {
    if (uint64_t(h->dataOffset) + entries[i].offset + entries[i].compressedSize > size ||
        (i && entries[i - 1].hash >= entries[i].hash)) {
      REXLOG_ERROR("[deko3d] {}: entry {} out of bounds or out of order", what, i);
      return false;
    }
  }
  p.base = base;
  p.size = size;
  p.header = h;
  p.entries = entries;
  p.data = base + h->dataOffset;
  p.dict = h->dictSize ? ZSTD_createDDict(base + sizeof(PackageHeader), h->dictSize) : nullptr;
  p.dctx = ZSTD_createDCtx();
  p.ok = p.dctx && (p.dict || !h->dictSize);
  return p.ok;
}

Packages &Open() {
  std::call_once(g_packages.once, [] {
    Packages &all = g_packages;
    // peggle2-nx: deko3d_glsl.bin beside the NRO first.
    const std::string path = NextToExecutable("deko3d_glsl.bin").string();
    if (FILE *f = std::fopen(path.c_str(), "rb")) {
      Package &p = all.source[0];
      std::fseek(f, 0, SEEK_END);
      const long n = std::ftell(f);
      std::fseek(f, 0, SEEK_SET);
      if (n > 0) {
        p.file.resize(size_t(n));
        if (std::fread(p.file.data(), 1, p.file.size(), f) != p.file.size())
          p.file.clear();
      }
      std::fclose(f);
      if (Attach(p, p.file.data(), p.file.size(), path.c_str()))
        REXLOG_INFO("[deko3d] GLSL package {}: {} shaders, {} KB", path, p.header->count, p.size >> 10);
    }
    if (&g_deko3dGlslPackageSize != nullptr && g_deko3dGlslPackageSize >= sizeof(PackageHeader) &&
        Attach(all.source[1], g_deko3dGlslPackage, g_deko3dGlslPackageSize, "the NRO's GLSL package"))
      REXLOG_INFO("[deko3d] GLSL package: {} shaders, {} KB in the NRO", all.source[1].header->count,
                  g_deko3dGlslPackageSize >> 10);
    if (!all.source[0].ok && !all.source[1].ok)
      REXLOG_ERROR("[deko3d] no GLSL package (deko3d_glsl.bin beside the NRO, or built in): no game shaders");
  });
  return g_packages;
}

struct Found {
  Package *package = nullptr;
  const PackageEntry *entry = nullptr;
};

Found Find(Packages &all, uint64_t hash) {
  for (Package &p : all.source) {
    if (!p.ok)
      continue;
    const PackageEntry *begin = p.entries, *end = p.entries + p.header->count;
    const PackageEntry *it =
        std::lower_bound(begin, end, hash, [](const PackageEntry &e, uint64_t h) { return e.hash < h; });
    if (it != end && it->hash == hash)
      return {&p, it};
  }
  return {};
}

// ---- the DKSH cache next to the NRO: "BDKC", version, the compiler's tag, then records (u64 key, u32 size, DKSH)
// uam 1.1.0 with SwitchWakerHD's 8 patches and banjo-nx's passes (bnx3, 2026-10-18: with the value numbering).
// banjo-nx (2026-10-20): bnx4 with uam banjo flag 1024 (the 128-bit bone rows) in the default flags: a cache
// compiled before is another compiler's.
// me3-nx (2026-12-11): bnx5 = uam patch 9 (base port 521), bnx6 = uam patch 10 (base port 535): a cache another uam
// compiled is compiled again. tools/deko3d_variant_cache.py TAG goes with it. bnx7 = uam patch 14 (base port 612: every
// float multiply in the Xenos' rule, FMZ): the deko3d GLSL is the same text, so a bnx6 cache would still be loaded with
// IEEE products.
constexpr char kCacheTag[16] = "uam110-sw8-bnx7";

constexpr uint32_t kDkshMagic = 0x48534B44u;  // "DKSH", the first word of every record's data

// Ultimate base port 525 (lp3-nx, 2026-11-26, its test 20's 4-6 s stalls; lp3_dksh_store_unlocked): a store held 'mutex'
// through fwrite, fflush and fsync, and while a record was synced to the card every lookup (the render thread's pipeline
// builds, the prebuild workers, since port 564 the uam thread) waited for the SD card. Now 'mutex' (the index,
// 'storing', 'read_only', the counts) is never held across I/O by a store: the record's key is claimed under it,
// written and flushed under 'file_mutex' (every operation on 'file' and 'end'), and published under it again. Whoever
// reads through 'file' takes 'file_mutex' inside 'mutex' (that order only: a store never holds 'file_mutex' while it
// takes 'mutex'). The fsync per record is one a second at most, by DkshCacheSyncMain, with no lock.
struct DkshCache {
  std::mutex mutex;
  std::mutex file_mutex;                 // port 525
  std::unordered_set<uint64_t> storing;  // port 525: keys a store is writing now (under 'mutex'): written once
  std::atomic<bool> dirty{false};        // port 525: records flushed to the file system, not yet synced to the card
  std::atomic<bool> sync_started{false};
  std::atomic<uint64_t> syncs{0}, sync_max_ns{0};  // port 525: the sync thread's, for the report
  FILE *file = nullptr;
  std::unordered_map<uint64_t, std::pair<long, uint32_t>> index;  // key -> offset of the DKSH, size
  long end = 0;  // the end of the last whole record: where the next one is written
  bool read_only = false;  // a write failed: no more records
  uint64_t added = 0, hits = 0, misses = 0;
  std::string path;
};
DkshCache g_cache;

// Ultimate base port 525: the records flushed since the last sync, to the card in one fsync, with no lock held: the
// descriptor is read under file_mutex ('file' is opened only by LoadCache, before any store, and never closed while
// the game runs), and every record was flushed to the file system service by its store before it marked the cache dirty.
void SyncDkshCacheFile(DkshCache &c) {
  int fd = -1;
  {
    std::lock_guard<std::mutex> lock(c.file_mutex);
    if (!c.file)
      return;
    fd = fileno(c.file);
  }
  if (fd < 0)
    return;
  const auto t0 = std::chrono::steady_clock::now();
  fsync(fd);  // peggle2-nx (2026-10-20): to the card, not only to the file system service
  const uint64_t took =
      uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
  c.syncs.fetch_add(1, std::memory_order_relaxed);
  uint64_t cur = c.sync_max_ns.load(std::memory_order_relaxed);
  while (took > cur && !c.sync_max_ns.compare_exchange_weak(cur, took, std::memory_order_relaxed)) {
  }
}

// The store's fsync, coalesced: peggle2-nx synced each record as it was written (a process closed with HOME lost the
// records only flushed); now at most a second after the write, so only the last second's records can still be lost
// that way. Started by the first store (port 537: never detached).
void DkshCacheSyncMain(DkshCache *c) {
  ::banjo::renut_gpu::OnBackgroundThreadStart("DKSH cache sync");
  for (;;) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    if (c->dirty.exchange(false, std::memory_order_acq_rel))
      SyncDkshCacheFile(*c);
  }
}
// Dunwall (2026-11-12, the stalls after Press Start): what the cache's reads cost (DkshReadReport).
std::atomic<uint64_t> g_dksh_reads{0}, g_dksh_read_ns{0}, g_dksh_lock_ns{0}, g_dksh_max_ns{0}, g_dksh_block_hits{0};
// me2-nx-deko (2026-11-12): a second handle of the cache file could not be opened (the console's file system, the file
// open for writing): reads go through DkshCache::file under its mutex.
std::atomic<bool> g_dksh_shared_handle{false};

// Dunwall (2026-11-12): the startup preparation (PrewarmGameShaders) loaded the default variant of all ~45,000 game
// shaders in hash order, each with its own fseek + fread of the cache under the cache's lock: 234 s of random SD reads
// (2-8 ms each, beside the game's streaming) from the start through Press Start and the first level, and the render
// thread and the pipeline workers waited for the lock (5 s in the 10 s after Press Start). It now goes through the
// shaders in the order of their records in the file and reads the file ahead in blocks of kPrefetchBytes on a handle of
// its own; the lookup answers from that thread's block when it holds the record.
constexpr size_t kPrefetchBytes = 4u << 20;
struct PrefetchBlock {
  long begin = 0;
  std::vector<uint8_t> data;
};
thread_local PrefetchBlock t_prefetch;

uint64_t Fnv1a64(const void *data, size_t size) {  // plume_deko3d.cpp's fnv1a64: a variant's key
  const uint8_t *p = static_cast<const uint8_t *>(data);
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < size; i++) {
    h ^= p[i];
    h *= 0x100000001b3ull;
  }
  return h;
}

// ---- ME3 (2026-12-23, me3_dksh_ram): the DKSH cache packed in RAM (tools/deko3d_cache_pack.py has the format)
// Console B83, one hour of play: 1,541 pipelines built on the render thread at ~3 ms each (118 in one 10 s window),
// with 2,398 card reads of ~4.8 ms for shaders of ~4 KB, behind one lock (the console opens the cache once only). The
// records pack 4.5:1 against a shared dictionary, so all of them fit in RAM. The pack is read once by a thread of its
// own and never changes after 'ready': lookups take no lock. Whatever it lacks comes from the card as before.
struct PackHeader {
  char magic[4];
  uint32_t version;
  char tag[16];
  uint32_t count, dictSize;
  uint64_t fileSize;
};
struct PackEntry {
  uint64_t key, offset;
  uint32_t compressedSize, size;
};
static_assert(sizeof(PackHeader) == 40 && sizeof(PackEntry) == 24);
struct DkshPack {
  uint8_t *bytes = nullptr;  // the whole file, for the process's life
  const PackEntry *entries = nullptr;
  uint32_t count = 0;
  ZSTD_DDict *dict = nullptr;
  std::atomic<bool> ready{false};
  std::atomic<bool> loading{false};
  std::atomic<uint64_t> hits{0}, hit_ns{0}, hit_max_ns{0}, misses{0}, failed{0};
};
DkshPack g_pack;

bool ReadDkshPack(DkshPack &p, const std::string &path) {
  const auto t0 = std::chrono::steady_clock::now();
  FILE *f = std::fopen(path.c_str(), "rb");
  if (!f) {
    REXLOG_INFO("[deko3d] shader pack {}: not there; compiled shaders are read from the card", path);
    return false;
  }
  PackHeader h{};
  std::fseek(f, 0, SEEK_END);
  const long length = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  bool ok = std::fread(&h, sizeof(h), 1, f) == 1 && std::memcmp(h.magic, "BDKP", 4) == 0 && h.version == 1 &&
            std::memcmp(h.tag, kCacheTag, sizeof(kCacheTag)) == 0 && length > 0 && h.fileSize == uint64_t(length) &&
            h.count && sizeof(h) + uint64_t(h.count) * sizeof(PackEntry) + h.dictSize <= h.fileSize;
  const char *why = ok ? "" : "not a pack of this build's shaders, or cut short";
  uint8_t *bytes = ok ? static_cast<uint8_t *>(std::malloc(size_t(h.fileSize))) : nullptr;
  if (ok && !bytes) {
    ok = false;
    why = "no memory for it";
  }
  if (ok) {
    std::memcpy(bytes, &h, sizeof(h));
    for (size_t at = sizeof(h); ok && at < size_t(h.fileSize);) {
      const size_t n = std::min<size_t>(size_t(h.fileSize) - at, 4u << 20);
      ok = std::fread(bytes + at, 1, n, f) == n;
      at += n;
    }
    if (!ok)
      why = "could not be read whole";
  }
  std::fclose(f);
  if (ok) {
    p.entries = reinterpret_cast<const PackEntry *>(bytes + sizeof(h));
    p.count = h.count;
    const uint64_t data = sizeof(h) + uint64_t(h.count) * sizeof(PackEntry) + h.dictSize;
    for (uint32_t i = 0; ok && i < h.count; ++i) {
      const PackEntry &e = p.entries[i];
      ok = e.offset >= data && e.offset <= h.fileSize && e.compressedSize <= h.fileSize - e.offset && e.size >= 64 &&
           e.size <= (16u << 20) && (!i || p.entries[i - 1].key < e.key);
    }
    if (!ok)
      why = "an entry out of bounds or out of order";
  }
  if (ok) {
    p.dict = ZSTD_createDDict(bytes + sizeof(h) + size_t(h.count) * sizeof(PackEntry), h.dictSize);
    ok = p.dict != nullptr;
    if (!ok)
      why = "its dictionary was refused";
  }
  if (!ok) {
    std::free(bytes);
    p.entries = nullptr;
    p.count = 0;
    REXLOG_WARN("[deko3d] shader pack {}: {}; compiled shaders are read from the card", path, why);
    return false;
  }
  p.bytes = bytes;
  REXLOG_INFO("[deko3d] shader pack {}: {} compiled shaders in RAM, {:.1f} MB read in {:.0f} ms (me3_dksh_ram)", path,
              h.count, double(h.fileSize) / 1e6,
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
  return true;
}

void DkshPackMain() {
  ::banjo::renut_gpu::OnBackgroundThreadStart("shader pack");
  DkshPack &p = g_pack;
  if (ReadDkshPack(p, NextToExecutable("deko3d_shaders.pack").string()))
    p.ready.store(true, std::memory_order_release);
  p.loading.store(false, std::memory_order_release);
  // Not returned from: a thread that ends must be joined on libnx, and this one costs only its stack.
  for (;;)
    std::this_thread::sleep_for(std::chrono::hours(1));
}

bool PackLookup(uint64_t key, std::vector<uint8_t> &dksh) {
  DkshPack &p = g_pack;
  if (!p.ready.load(std::memory_order_acquire))
    return false;
  const auto t0 = std::chrono::steady_clock::now();
  const PackEntry *end = p.entries + p.count;
  const PackEntry *e =
      std::lower_bound(p.entries, end, key, [](const PackEntry &a, uint64_t k) { return a.key < k; });
  if (e == end || e->key != key) {
    p.misses.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  thread_local ZSTD_DCtx *ctx = nullptr;  // kept: the callers are a few threads that live as long as the game
  if (!ctx && !(ctx = ZSTD_createDCtx()))
    return false;
  dksh.resize(e->size);
  const size_t n = ZSTD_decompress_usingDDict(ctx, dksh.data(), dksh.size(), p.bytes + e->offset, e->compressedSize, p.dict);
  uint32_t magic = 0;
  if (!ZSTD_isError(n) && n == e->size)
    std::memcpy(&magic, dksh.data(), sizeof(magic));
  if (magic != kDkshMagic) {
    if (p.failed.fetch_add(1, std::memory_order_relaxed) < 8)
      REXLOG_WARN("[deko3d] shader pack: {:016X} does not unpack ({}); read from the card", key,
                  ZSTD_isError(n) ? ZSTD_getErrorName(n) : "wrong data");
    return false;
  }
  const uint64_t ns = uint64_t(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
  p.hits.fetch_add(1, std::memory_order_relaxed);
  p.hit_ns.fetch_add(ns, std::memory_order_relaxed);
  uint64_t cur = p.hit_max_ns.load(std::memory_order_relaxed);
  while (ns > cur && !p.hit_max_ns.compare_exchange_weak(cur, ns, std::memory_order_relaxed)) {
  }
  return true;
}

// me2-nx-deko (2026-10-28): the DKSH cache's record index beside it (<cache>.idx): "BDKI", version 1, the cache's
// length it describes, the record count, then per record (u64 key, u32 offset of the DKSH, u32 size). Used only when
// the length matches (a cache appended to or cut since is walked again, and the index written anew). The build
// (tools/nx/deko_build.sh, step shaders) writes one for the shipped cache too.
struct CacheIndexHeader {
  char magic[4];
  uint32_t version;
  uint64_t length;
  uint32_t count;
  uint32_t reserved;
};
struct CacheIndexEntry {
  uint64_t key;
  uint32_t offset, size;
};
static_assert(sizeof(CacheIndexHeader) == 24 && sizeof(CacheIndexEntry) == 16);

bool LoadCacheIndex(DkshCache &c, long length) {
  FILE *f = std::fopen((c.path + ".idx").c_str(), "rb");
  if (!f)
    return false;
  CacheIndexHeader h{};
  std::vector<CacheIndexEntry> entries;
  bool ok = std::fread(&h, sizeof(h), 1, f) == 1 && std::memcmp(h.magic, "BDKI", 4) == 0 && h.version == 1 &&
            h.length == uint64_t(length) && h.count < (1u << 22);
  if (ok) {
    entries.resize(h.count);
    ok = entries.empty() || std::fread(entries.data(), sizeof(CacheIndexEntry), entries.size(), f) == entries.size();
  }
  std::fclose(f);
  if (!ok)
    return false;
  for (const CacheIndexEntry &e : entries)
    if (e.size < 64 || uint64_t(e.offset) + e.size > uint64_t(length))
      return false;
  // The first and the last record's data must be a DKSH (a cache replaced by another of the same length).
  for (const CacheIndexEntry *e : {entries.empty() ? nullptr : &entries.front(), entries.empty() ? nullptr : &entries.back()}) {
    uint32_t magic = 0;
    if (e && (std::fseek(c.file, long(e->offset), SEEK_SET) != 0 || std::fread(&magic, sizeof(magic), 1, c.file) != 1 ||
              magic != kDkshMagic))
      return false;
  }
  c.index.reserve(entries.size());
  for (const CacheIndexEntry &e : entries)
    c.index[e.key] = {long(e.offset), e.size};
  REXLOG_INFO("[deko3d] DKSH cache index {}.idx: {} records", c.path, entries.size());
  return true;
}

void SaveCacheIndex(const DkshCache &c, long length) {
  std::vector<CacheIndexEntry> entries;
  entries.reserve(c.index.size());
  for (const auto &[key, at] : c.index)
    entries.push_back({key, uint32_t(at.first), at.second});
  std::sort(entries.begin(), entries.end(), [](const CacheIndexEntry &a, const CacheIndexEntry &b) { return a.offset < b.offset; });
  CacheIndexHeader h{{'B', 'D', 'K', 'I'}, 1, uint64_t(length), uint32_t(entries.size()), 0};
  const std::string path = c.path + ".idx";
  FILE *f = std::fopen(path.c_str(), "wb");
  if (!f)
    return;
  const bool ok = std::fwrite(&h, sizeof(h), 1, f) == 1 &&
                  (entries.empty() || std::fwrite(entries.data(), sizeof(CacheIndexEntry), entries.size(), f) == entries.size());
  std::fflush(f);
  fsync(fileno(f));
  std::fclose(f);
  if (!ok)
    std::remove(path.c_str());
  else
    REXLOG_INFO("[deko3d] DKSH cache index {} written: {} records", path, entries.size());
}

void LoadCache() {
  DkshCache &c = g_cache;
  // banjo-nx (2026-10-18): the code uam makes with other flags (banjo_deko3d_uam_prmt, banjo_deko3d_uam_gvn off) has a
  // cache of its own.
  const unsigned flags = Deko3DUamFlags();
  c.path = NextToExecutable(flags == 1471u ? std::string("deko3d_shaders.bin")
                                          : "deko3d_shaders_f" + std::to_string(flags) + ".bin").string();
  c.file = std::fopen(c.path.c_str(), "r+b");
  bool fresh = c.file == nullptr;
  if (c.file) {
    char head[24] = {};
    if (std::fread(head, 1, sizeof(head), c.file) != sizeof(head) || std::memcmp(head, "BDKC", 4) != 0 ||
        std::memcmp(head + 8, kCacheTag, sizeof(kCacheTag)) != 0) {
      REXLOG_INFO("[deko3d] DKSH cache {}: another compiler's or unreadable; starting it over", c.path);
      std::fclose(c.file);
      c.file = nullptr;
      fresh = true;
    }
    else {
      std::fseek(c.file, 0, SEEK_END);
      const long length = std::ftell(c.file);
      // me2-nx-deko (2026-10-28): the record index from the sidecar file (LoadCacheIndex) when it describes this file;
      // the walk below took 11 s on the console for 33,370 records (an fseek + three small freads each: every fseek
      // drops stdio's buffer, so each record was a random SD read through the FS service).
      long at = LoadCacheIndex(c, length) ? length : long(sizeof(head));
      // Records up to the first that is not whole: its size runs past the end, or its data is not a DKSH (an append
      // the process did not finish). The file is cut there and new records follow the good ones. Before, appends
      // went after such a record, where the next start's walk never found them: Ryujinx runs 20-22 compiled the same
      // ~30 shaders on every start.
      // me2-nx-deko: walked in 4 MB blocks read in order (record headers parsed from memory).
      const bool walked = at != length;
      std::vector<uint8_t> block;
      long block_at = 0;
      auto bytes_at = [&](long pos, size_t n) -> const uint8_t * {
        if (pos < block_at || pos + long(n) > block_at + long(block.size())) {
          block_at = pos;
          block.resize(size_t(std::min<long>(4l << 20, length - pos)));
          if (block.size() < n || std::fseek(c.file, pos, SEEK_SET) != 0 ||
              std::fread(block.data(), 1, block.size(), c.file) != block.size()) {
            block.clear();
            return nullptr;
          }
        }
        return block.data() + (pos - block_at);
      };
      for (;;) {
        uint64_t key;
        uint32_t size, magic;
        const uint8_t *h = at + 16 <= length ? bytes_at(at, 16) : nullptr;
        if (!h)
          break;
        std::memcpy(&key, h, sizeof(key));
        std::memcpy(&size, h + 8, sizeof(size));
        std::memcpy(&magic, h + 12, sizeof(magic));
        if (size < 64 || size > (16u << 20) || at + 12 + long(size) > length || magic != kDkshMagic)
          break;
        c.index[key] = {at + 12, size};
        at += 12 + long(size);
      }
      c.end = at;
      if (walked && at == length)
        SaveCacheIndex(c, length);
      if (at != length) {
        REXLOG_WARN("[deko3d] DKSH cache {}: {} bytes after the last whole record ({} of them) dropped", c.path,
                    length - at, c.index.size());
        std::fflush(c.file);
        if (ftruncate(fileno(c.file), at) != 0)
          REXLOG_WARN("[deko3d] DKSH cache {}: could not be cut; new records overwrite the rest", c.path);
      }
    }
  }
  if (fresh) {
    c.file = std::fopen(c.path.c_str(), "w+b");
    if (c.file) {
      char head[24] = {'B', 'D', 'K', 'C', 1, 0, 0, 0};
      std::memcpy(head + 8, kCacheTag, sizeof(kCacheTag));
      std::fwrite(head, 1, sizeof(head), c.file);
      std::fflush(c.file);
      c.end = sizeof(head);
    }
  }
  REXLOG_INFO("[deko3d] DKSH cache {}: {} variants{}", c.path, c.index.size(), c.file ? "" : " (cannot write it)");
}

}  // namespace

bool PackageAvailable() {
  Packages &all = Open();
  return all.source[0].ok || all.source[1].ok;
}

bool PackageScales() {
  // sa2-nx (2026-10-20, 1.0.3.1): a package made with tools/deko3d_glsl_opt.py's pass scale1 (1.0.3's, from an older
  // installer page) has every texture's scale code folded to 0: drawn above 1x, its shaders would take host texel
  // sizes for guest ones. The passes leave the code's read, "(... >> 26u) & 7u", in every shader that has one (SA2:
  // 5 pixel shaders without scale1, none with it), so a package scales when each package in use has it somewhere.
  static const bool scales = [] {
    Packages &all = Open();
    static constexpr char kScaleCode[] = ">> 26u) & 7u";
    bool any = false;
    for (Package &p : all.source) {
      if (!p.ok)
        continue;
      any = true;
      bool found = false;
      std::vector<char> text;
      std::lock_guard<std::mutex> lock(p.mutex);
      for (uint32_t i = 0; i < p.header->count && !found; ++i) {
        const PackageEntry &e = p.entries[i];
        text.resize(e.size);
        const size_t n = p.dict ? ZSTD_decompress_usingDDict(p.dctx, text.data(), e.size, p.data + e.offset,
                                                             e.compressedSize, p.dict)
                                : ZSTD_decompressDCtx(p.dctx, text.data(), e.size, p.data + e.offset, e.compressedSize);
        if (ZSTD_isError(n) || n != e.size)
          continue;
        found = std::search(text.begin(), text.end(), kScaleCode, kScaleCode + sizeof(kScaleCode) - 1) != text.end();
      }
      if (!found) {
        REXLOG_WARN("[deko3d] the {} GLSL package was made for 1280x720 only (pass scale1): the game draws at "
                    "1280x720; make deko3d_glsl.bin again with the installer page for 1920x1080 when docked",
                    &p == &all.source[0] ? "deko3d_glsl.bin" : "built-in");
        return false;
      }
    }
    return any;
  }();
  return scales;
}

#if defined(PLUME_DEKO3D)

// Ultimate base port 228 (banjo-nx, 2026-11-01): a shader's GLSL from the package that has it (empty: in neither, or it
// did not unpack). Both of me3-nx's packages are wholly in memory (the file beside the NRO is read whole, the built-in
// one is used in place), so unpacking it again later reads no card.
static std::string UnpackGlsl(uint64_t hash, uint32_t &stage) {
  Packages &all = Open();
  const Found found = Find(all, hash);
  if (!found.entry) {
    static int logged = 0;
    if ((all.source[0].ok || all.source[1].ok) && logged++ < 16)
      REXLOG_ERROR("[deko3d] shader {:016X} is not in the GLSL package (deko3d_glsl.bin beside the NRO: made by the "
                   "installer from your game files?)", hash);
    return {};
  }
  Package &p = *found.package;
  const PackageEntry *e = found.entry;
  stage = e->stage;
  std::string text(e->size, '\0');
  std::lock_guard<std::mutex> lock(p.mutex);
  const size_t n = p.dict ? ZSTD_decompress_usingDDict(p.dctx, text.data(), e->size, p.data + e->offset,
                                                       e->compressedSize, p.dict)
                          : ZSTD_decompressDCtx(p.dctx, text.data(), e->size, p.data + e->offset, e->compressedSize);
  if (ZSTD_isError(n) || n != e->size) {
    REXLOG_ERROR("[deko3d] shader {:016X}: the GLSL did not unpack ({})", hash,
                 ZSTD_isError(n) ? ZSTD_getErrorName(n) : "short");
    return {};
  }
  return text;
}

std::unique_ptr<plume::RenderShader> CreateGameShader(plume::RenderDevice *device, uint64_t hash) {
  if (!device)
    return nullptr;
  uint32_t stage = 0;
  const std::string glsl = UnpackGlsl(hash, stage);
  if (glsl.empty())
    return nullptr;
  std::vector<uint8_t> blob(sizeof(plume::Deko3DShaderBlob) + glsl.size());
  plume::Deko3DShaderBlob header;
  header.stage = stage;
  header.glslSize = uint32_t(glsl.size());
  header.dkshSize = 0;
  std::memcpy(blob.data(), &header, sizeof(header));
  std::memcpy(blob.data() + sizeof(header), glsl.data(), glsl.size());
  auto shader = device->createShader(blob.data(), blob.size(), "main", plume::RenderShaderFormat::DEKO3D);
  if (shader) {
    shader->setName(fmt::format("{}_{:016X}", stage == 4 ? "ps" : "vs", hash));
    // Port 228 (the console's out-of-memory crash in N&B): the text is not kept with the shader; plume unpacks it again
    // when a new variant needs it (plume::Deko3DGlslSource). banjo_deko3d_glsl_on_demand false: kept, as before.
    if (REXCVAR_GET(banjo_deko3d_glsl_on_demand)) {
      plume::Deko3DShaderSetGlslLoader(shader.get(), [hash] {
        uint32_t st = 0;
        return UnpackGlsl(hash, st);
      });
    }
  }
  return shader;
}

// me3_shader_trace. On the uam thread, after the waiting thread went on; at most 4,000 texts a session.
static void TraceCompile(const plume::Deko3DCompileTrace &t) {
  static const std::filesystem::path dir = NextToExecutable(REXCVAR_GET(me3_shader_trace));
  static const auto start = std::chrono::steady_clock::now();
  static uint32_t count = 0;
  static FILE *table = [] {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    FILE *f = std::fopen((dir / "compiles.tsv").string().c_str(), "a");
    if (f)
      std::fprintf(f, "# session (%s %s)\n# seconds\tms\twaited\tresult\tshader\tkey\tbytes\tconstants\n", __DATE__, __TIME__);
    else
      REXLOG_WARN("[shader-trace] {} cannot be written; the log lines only", dir.string());
    return f;
  }();
  // The constants the variant sets, right after the #version line (loadVariant).
  std::string constants;
  static constexpr std::string_view kDefine = "#define SPIRV_CROSS_CONSTANT_ID_";
  for (size_t p = t.source.find('\n'); p != std::string::npos && t.source.compare(p + 1, kDefine.size(), kDefine) == 0;) {
    const size_t end = t.source.find('\n', p + 1);
    std::string one = t.source.substr(p + 1 + kDefine.size(), end == std::string::npos ? end : end - p - 1 - kDefine.size());
    std::replace(one.begin(), one.end(), ' ', '=');
    constants += (constants.empty() ? "" : " ") + one;
    p = end;
  }
  const char *shader = t.name.empty() ? "?" : t.name.c_str();
  const char *waited = t.drawWaited ? "draw" : "background";
  const char *result = t.ok ? "ok" : "failed";
  ++count;
  if (table) {
    std::fprintf(table, "%.1f\t%.0f\t%s\t%s\t%s\t%016llX\t%zu\t%s\n",
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), t.ms, waited, result,
                 shader, static_cast<unsigned long long>(t.key), t.source.size(), constants.c_str());
    std::fflush(table);
    fsync(fileno(table));
  }
  if (count <= 4000) {
    const auto path = dir / fmt::format("{:016X}.{}.glsl", t.key, t.stage == 4 ? "frag" : "vert");
    if (FILE *f = std::fopen(path.string().c_str(), "wb")) {
      std::fwrite(t.source.data(), 1, t.source.size(), f);
      std::fclose(f);
    }
  }
  REXLOG_INFO("[shader-trace] {}: {} variant {:016X} compiled in {:.0f} ms ({}, {}), constants: {}", count, shader, t.key,
              t.ms, waited, result, constants.empty() ? "none" : constants);
}

void InstallShaderCache() {
  if (!REXCVAR_GET(me3_shader_trace).empty()) {
    plume::SetDeko3DCompileTrace(&TraceCompile);
    REXLOG_INFO("[shader-trace] on: shaders compiled in the game are recorded in {}", REXCVAR_GET(me3_shader_trace));
  }
  // The back end's messages into this log (plume writes them to stderr otherwise), and into deko3d.log next to the NRO,
  // flushed at each line: the log's buffer is lost when the process dies.
  static FILE *diag = std::fopen(NextToExecutable("deko3d.log").string().c_str(), "w");
  static std::mutex diag_mutex;
  plume::SetDeko3DLogCallback([](const char *message) {
    REXLOG_INFO("[deko3d] {}", message);
    std::lock_guard<std::mutex> lock(diag_mutex);
    if (diag) {
      std::fprintf(diag, "%s\n", message);
      std::fflush(diag);
    }
  });
  // banjo-nx (2026-10-18, GPU bandwidth): depth compression and Zcull, which the device and its textures take.
  plume::Deko3DOptions options;
  options.depthCompression = Deko3DDepthCompressionOn();
  options.zcull = Deko3DZcullOn();
  options.vsOutputs = Deko3DVsOutputsOn();
  options.uamFlags = Deko3DUamFlags();
  options.mergeBarriers = Deko3DBarrierMergeOn();  // banjo-nx (2026-10-19, GPU)
  options.leanBarriers = Deko3DBarrierLeanOn();
  options.srgbRegisterKept = REXCVAR_GET(me3_deko3d_srgb_register_kept);  // ME3 port 351
  options.commandSlack = REXCVAR_GET(me3_deko3d_command_slack);  // ME3 port 774
  // The uam thread on the background compile core, below the game's threads (2026-10-18).
  options.compileCore = Deko3DCompileCore();
  options.compilePriority = Deko3DCompilePriority();
  options.nameThread = &::banjo::renut_gpu::NameHostThread;  // ME3 (2026-12-13, port 431): "uam compile"
  options.compileLendDrawOnly = REXCVAR_GET(banjo_deko3d_compile_lend_draw_only);  // port 591 (Theft4-NX U45)
  options.compileRecheck = REXCVAR_GET(banjo_deko3d_compile_recheck);  // port 564 (fnv-nx)
  options.discardClears = REXCVAR_GET(banjo_deko3d_discard_clears);  // port 558 (watchdogs-nx)
  options.warpScratchKB = uint32_t(REXCVAR_GET(banjo_deko3d_warp_scratch_kb));  // port 558
  plume::Deko3DSetOptions(options);
  // ME3 (2026-12-13, port 397): the image pool's size, before the first texture (0: off).
  plume::Deko3DSetImagePoolMb(uint32_t(std::max(0, int(REXCVAR_GET(me3_deko3d_image_pool_mb)))));
  // ME2 (2026-11-14, from the Dunwall port): GPU breadcrumbs (plume_deko3d.h Deko3DSetBreadcrumbs), dumped at a
  // failed kickoff, and the block arena's quarantine of destroyed ranges.
  plume::Deko3DSetBreadcrumbs(REXCVAR_GET(me2_gpu_breadcrumbs));
  plume::Deko3DSetBreadcrumbsExact(REXCVAR_GET(me2_gpu_breadcrumbs_exact));
  plume::g_deko3dArenaQuarantineMs.store(uint32_t(REXCVAR_GET(me2_deko3d_arena_quarantine_ms)), std::memory_order_relaxed);
  LoadCache();
  // ME3 (2026-12-23): the pack is of the default compiler flags' cache (as LoadCache's file name).
  if (REXCVAR_GET(me3_dksh_ram) && Deko3DUamFlags() == 1471u) {
    g_pack.loading.store(true, std::memory_order_release);
    ::banjo::renut_gpu::StartLongLivedThread(&DkshPackMain, 128 * 1024);
  }
  plume::SetDeko3DShaderCache(
      [](uint64_t key, std::vector<uint8_t> &dksh) {
        if (PackLookup(key, dksh))  // ME3 (2026-12-23, me3_dksh_ram): from RAM, no lock
          return true;
        DkshCache &c = g_cache;
        const auto t_lock = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> lock(c.mutex);
        const auto t_read = std::chrono::steady_clock::now();
        auto it = c.index.find(key);
        if (it == c.index.end() || !c.file) {
          c.misses++;
          return false;
        }
        // Dunwall (2026-11-12): from this thread's read-ahead block (the startup preparation's), when it has it.
        {
          const PrefetchBlock &b = t_prefetch;
          const long at = it->second.first;
          const uint32_t size = it->second.second;
          if (!b.data.empty() && at >= b.begin && at + long(size) <= b.begin + long(b.data.size())) {
            const uint8_t *src = b.data.data() + (at - b.begin);
            uint32_t magic = 0;
            std::memcpy(&magic, src, sizeof(magic));
            if (magic == kDkshMagic) {
              c.hits++;
              lock.unlock();
              g_dksh_block_hits.fetch_add(1, std::memory_order_relaxed);
              dksh.assign(src, src + size);
              return true;
            }
          }
        }
        // Dunwall (2026-11-12): read through this thread's own handle of the file, without the lock (held for the
        // whole SD read before, so the startup preparation, the pipeline workers and the render thread queued behind
        // each other's reads: seconds of waiting in the 10 s after Press Start). A record is in the index only once
        // it is whole in the file (the store writes, flushes and syncs before it adds it).
        const long record_at = it->second.first;
        const uint32_t record_size = it->second.second;
        // me2-nx-deko (2026-11-12, black screen after a save load): on the console the file cannot be opened a second
        // time while c.file has it open for writing ("r+b"), so every thread's fopen failed, every lookup was a miss
        // and every cached shader was compiled again by uam (~0.5 s a pipeline on the render thread, the startup
        // preparation never finished). Without an own handle the read goes through c.file under the lock (as before).
        thread_local FILE *t_file = nullptr;
        if (!t_file && !g_dksh_shared_handle.load(std::memory_order_relaxed)) {
          t_file = std::fopen(c.path.c_str(), "rb");
          if (!t_file && !g_dksh_shared_handle.exchange(true))
            REXLOG_WARN("[deko3d] DKSH cache {}: a second handle could not be opened (errno {}); reads go through the "
                        "cache's own handle under its lock",
                        c.path, errno);
        }
        if (t_file)
          lock.unlock();
        dksh.resize(record_size);
        uint32_t magic = 0;
        const auto read_record = [&](FILE *from) {
          return from && std::fseek(from, record_at, SEEK_SET) == 0 &&
                 std::fread(dksh.data(), 1, dksh.size(), from) == dksh.size() &&
                 (std::memcpy(&magic, dksh.data(), sizeof(magic)), magic == kDkshMagic);
        };
        bool ok;
        if (t_file) {
          ok = read_record(t_file);
        } else {
          std::lock_guard<std::mutex> file_lock(c.file_mutex);  // port 525: the stores' handle (inside 'mutex')
          ok = read_record(c.file);
        }
        // Dunwall (2026-11-12): counted (DkshReadReport).
        const auto t_end = std::chrono::steady_clock::now();
        const uint64_t read_ns =
            uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t_end - t_read).count());
        g_dksh_reads.fetch_add(1, std::memory_order_relaxed);
        g_dksh_read_ns.fetch_add(read_ns, std::memory_order_relaxed);
        g_dksh_lock_ns.fetch_add(
            uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t_read - t_lock).count()),
            std::memory_order_relaxed);
        if (read_ns > g_dksh_max_ns.load(std::memory_order_relaxed))
          g_dksh_max_ns.store(read_ns, std::memory_order_relaxed);
        if (!lock.owns_lock())
          lock.lock();
        // Port 525: a record is published once flushed to the file system service, synced to the card up to a second
        // later; one this thread's own handle does not read whole yet is read through the stores' handle (as port
        // 473's reader in the base) before it counts as bad.
        if (!ok && t_file && c.file && c.index.count(key)) {
          std::lock_guard<std::mutex> file_lock(c.file_mutex);
          ok = read_record(c.file);
        }
        if (!ok) {
          static std::atomic<uint32_t> failed_logged{0};
          if (failed_logged.fetch_add(1, std::memory_order_relaxed) < 8)
            REXLOG_WARN("[deko3d] DKSH cache {}: the record of {:016X} ({} bytes at {}) could not be read; compiled "
                        "again",
                        c.path, key, record_size, record_at);
          c.misses++;
          if (auto again = c.index.find(key); again != c.index.end() && again->second.first == record_at)
            c.index.erase(again);
          return false;
        }
        c.hits++;
        return true;
      },
      [](uint64_t key, const std::vector<uint8_t> &dksh) {
        DkshCache &c = g_cache;
        static const bool unlocked = REXCVAR_GET(lp3_dksh_store_unlocked);
        if (unlocked) {  // ultimate base port 525 (lp3-nx): the index lock free while the record is written
          {
            std::lock_guard<std::mutex> lock(c.mutex);
            if (!c.file || c.read_only || c.index.count(key) || dksh.size() < 64 || !c.storing.insert(key).second)
              return;
          }
          const uint32_t size = uint32_t(dksh.size());
          std::vector<uint8_t> record(12 + dksh.size());
          std::memcpy(record.data(), &key, sizeof(key));
          std::memcpy(record.data() + 8, &size, sizeof(size));
          std::memcpy(record.data() + 12, dksh.data(), dksh.size());
          long at = 0;
          bool written = false;
          {
            std::lock_guard<std::mutex> file_lock(c.file_mutex);
            at = c.end;
            written = std::fseek(c.file, at, SEEK_SET) == 0 &&
                      std::fwrite(record.data(), 1, record.size(), c.file) == record.size() && std::fflush(c.file) == 0;
            if (written)
              c.end += long(record.size());
          }
          {
            std::lock_guard<std::mutex> lock(c.mutex);
            c.storing.erase(key);
            if (written) {
              c.index[key] = {at + 12, size};  // published once whole and flushed
              c.added++;
            } else if (!c.read_only) {
              REXLOG_WARN("[deko3d] DKSH cache {}: a record could not be written; no more are", c.path);
              c.read_only = true;
            }
          }
          if (written) {
            c.dirty.store(true, std::memory_order_release);
            if (!c.sync_started.exchange(true, std::memory_order_acq_rel))
              // Ultimate base port 537 (pgr3-nx, 2026-12-03: the game closed at its first stored compile): not
              // detached. libnx has no pthread_detach, so std::thread::detach throws std::system_error and
              // std::terminate ends the game. The thread runs for the process's life, never joined nor destroyed.
              new std::thread(DkshCacheSyncMain, &c);
          }
          return;
        }
        std::lock_guard<std::mutex> lock(c.mutex);
        if (!c.file || c.read_only || c.index.count(key) || dksh.size() < 64)
          return;
        std::lock_guard<std::mutex> file_lock(c.file_mutex);  // port 525: the lookups' reads of 'file' take it too
        // One write of the whole record at the end of the last whole one, then flushed: a record cut short (the game
        // closed while writing) is the last one, and the next start drops it (LoadCache).
        const uint32_t size = uint32_t(dksh.size());
        std::vector<uint8_t> record(12 + dksh.size());
        std::memcpy(record.data(), &key, sizeof(key));
        std::memcpy(record.data() + 8, &size, sizeof(size));
        std::memcpy(record.data() + 12, dksh.data(), dksh.size());
        if (std::fseek(c.file, c.end, SEEK_SET) == 0 &&
            std::fwrite(record.data(), 1, record.size(), c.file) == record.size() && std::fflush(c.file) == 0) {
          // peggle2-nx (2026-10-20): fflush only hands the record to the FS service; fsync (libnx: fsFileFlush) has it
          // written out. Without it the last records stayed in Ryujinx's file buffer and were lost when the process was
          // closed (every run compiled the same variant again: 8 of 9 records in the file). Once per new record.
          fsync(fileno(c.file));
          c.index[key] = {c.end + 12, size};
          c.end += long(record.size());
          c.added++;
        }
        else {
          // The SD card full or failing: the records so far keep being read; no more are written (a part of this
          // one may be in the file, after c.end, and the next start drops it).
          REXLOG_WARN("[deko3d] DKSH cache {}: a record could not be written; no more are", c.path);
          c.read_only = true;
        }
      });
}

namespace {
std::atomic<bool> g_prewarm_cancel{false};
}  // namespace

void CancelPrewarm() { g_prewarm_cancel.store(true, std::memory_order_release); }

std::string DkshReadReport() {
  const auto take = [](std::atomic<uint64_t> &a) { return a.exchange(0, std::memory_order_relaxed); };
  const uint64_t reads = take(g_dksh_reads), read_ns = take(g_dksh_read_ns), lock_ns = take(g_dksh_lock_ns),
                 max_ns = take(g_dksh_max_ns);
  const uint64_t block_hits = take(g_dksh_block_hits);
  const uint64_t pack_hits = take(g_pack.hits), pack_ns = take(g_pack.hit_ns), pack_max = take(g_pack.hit_max_ns),
                 pack_misses = take(g_pack.misses);
  return fmt::format("DKSH pack in RAM ({}): {} unpacked ({:.1f} ms, slowest {:.2f} ms), {} not in it; "
                     "DKSH cache: {} reads from the card ({:.1f} ms, slowest {:.1f} ms), {:.1f} ms waiting for its "
                     "lock, {} from the startup preparation's read-ahead; {} syncs of new records (slowest {:.1f} ms)",
                     g_pack.ready.load(std::memory_order_acquire) ? "ready" : "no", pack_hits, double(pack_ns) / 1e6,
                     double(pack_max) / 1e6, pack_misses,
                     reads, double(read_ns) / 1e6, double(max_ns) / 1e6, double(lock_ns) / 1e6, block_hits,
                     g_cache.syncs.load(), double(g_cache.sync_max_ns.load()) / 1e6);
}

bool PrewarmGameShaders(plume::RenderDevice *device, const std::function<void(const PrewarmProgress &)> &progress) {
  if (!device || !renut::gpu::IsDeko3D())
    return false;
  auto *dev = static_cast<plume::Deko3DDevice *>(device);
  Packages &all = Open();
  std::vector<uint64_t> hashes;
  for (Package &p : all.source) {
    if (!p.ok)
      continue;
    for (uint32_t i = 0; i < p.header->count; ++i)
      hashes.push_back(p.entries[i].hash);
  }
  std::sort(hashes.begin(), hashes.end());
  hashes.erase(std::unique(hashes.begin(), hashes.end()), hashes.end());
  PrewarmProgress state;
  state.total = uint32_t(hashes.size());
  progress(state);
  if (const int priority = REXCVAR_GET(me3_shader_prep_priority); priority > 0) {
    const bool ok = R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, u32(priority)));
    REXLOG_INFO("[deko3d] startup preparation at priority 0x{:X}{} (me3_shader_prep_priority)", priority,
                ok ? "" : " (NOT accepted: as before)");
  }
  if (REXCVAR_GET(me3_shader_prep_direct)) {
    while (g_pack.loading.load(std::memory_order_acquire) && !g_prewarm_cancel.load(std::memory_order_acquire))
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (g_pack.ready.load(std::memory_order_acquire)) {
      const auto t0 = std::chrono::steady_clock::now();
      const plume::Deko3DStats &stats = plume::GetDeko3DStats();
      std::vector<uint8_t> glsl, dksh;
      uint32_t direct = 0;
      for (const uint64_t hash : hashes) {
        if (g_prewarm_cancel.load(std::memory_order_acquire))
          break;
        bool loaded = false;
        if (const Found found = Find(all, hash); found.entry) {
          Package &p = *found.package;
          const PackageEntry *e = found.entry;
          glsl.resize(e->size);
          size_t n;
          {
            std::lock_guard<std::mutex> lock(p.mutex);
            n = p.dict ? ZSTD_decompress_usingDDict(p.dctx, glsl.data(), e->size, p.data + e->offset,
                                                    e->compressedSize, p.dict)
                       : ZSTD_decompressDCtx(p.dctx, glsl.data(), e->size, p.data + e->offset, e->compressedSize);
          }
          if (!ZSTD_isError(n) && n == e->size)
            loaded = dev->preloadVariant(Fnv1a64(glsl.data(), glsl.size()), dksh);
        }
        const uint64_t compiles = stats.shaderCompiles;
        if (loaded) {
          ++direct;
        } else {  // not in the pack or the cache: compiled, as before
          auto shader = CreateGameShader(device, hash);
          if (!shader || !dev->loadVariant(static_cast<const plume::Deko3DShader *>(shader.get()), nullptr, 0))
            ++state.failed;
        }
        state.compiled += stats.shaderCompiles != compiles ? 1 : 0;
        ++state.done;
        progress(state);
      }
      REXLOG_INFO("[deko3d] startup preparation, direct: {} of {} shaders in {:.1f} s, {} by their key, {} compiled now "
                  "(not in the DKSH cache), {} failed",
                  state.done, state.total,
                  std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), direct, state.compiled,
                  state.failed);
      SaveShaderCache();
      return true;
    }
  }
  // Dunwall (2026-11-12): the shaders in the order of their default variant's record in the cache (see
  // kPrefetchBytes); those without one last.
  const auto t_order = std::chrono::steady_clock::now();
  // The keys first, without the cache's lock (a reader holds it for a whole SD read, and the pipeline workers read
  // a lot at the start: one lookup under the lock per shader made this pass take minutes on the console), then every
  // key's record under the lock at once.
  std::vector<std::pair<uint64_t, uint64_t>> keys;  // (variant key or 0, shader hash)
  keys.reserve(hashes.size());
  {
    std::vector<uint8_t> glsl;
    for (const uint64_t hash : hashes) {
      uint64_t key = 0;
      const Found found = Find(all, hash);
      if (found.entry) {
        Package &p = *found.package;
        const PackageEntry *e = found.entry;
        glsl.resize(e->size);
        size_t n;
        {
          std::lock_guard<std::mutex> lock(p.mutex);
          n = p.dict ? ZSTD_decompress_usingDDict(p.dctx, glsl.data(), e->size, p.data + e->offset, e->compressedSize,
                                                  p.dict)
                     : ZSTD_decompressDCtx(p.dctx, glsl.data(), e->size, p.data + e->offset, e->compressedSize);
        }
        if (!ZSTD_isError(n) && n == e->size)
          key = Fnv1a64(glsl.data(), glsl.size());
      }
      keys.emplace_back(key, hash);
    }
  }
  std::vector<std::pair<long, uint64_t>> order;
  order.reserve(keys.size());
  size_t with_record = 0;
  {
    std::lock_guard<std::mutex> lock(g_cache.mutex);
    for (const auto &[key, hash] : keys) {
      long at = LONG_MAX;
      if (key)
        if (auto it = g_cache.index.find(key); it != g_cache.index.end())
          at = it->second.first;
      with_record += at != LONG_MAX;
      order.emplace_back(at, hash);
    }
  }
  std::sort(order.begin(), order.end());
  const double order_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_order).count();
  REXLOG_INFO("[deko3d] startup preparation: {} shaders ordered by their record in the cache in {:.0f} ms ({} have one)",
              order.size(), order_ms, with_record);
  // ME3 (2026-12-23, me3_dksh_ram): the pack, still being read while the keys were worked out, answers the lookups; no
  // read-ahead of the cache then.
  while (g_pack.loading.load(std::memory_order_acquire) && !g_prewarm_cancel.load(std::memory_order_acquire))
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  const bool packed = g_pack.ready.load(std::memory_order_acquire);
  FILE *ahead = packed || g_dksh_shared_handle.load(std::memory_order_relaxed) ? nullptr
                                                                              : std::fopen(g_cache.path.c_str(), "rb");
  // me2-nx-deko (2026-11-12): no second handle on the console (the file is open for writing): the blocks are read
  // through the cache's own handle, under its lock in 512 KB pieces (a lookup waits for one piece at most).
  if (!packed && !ahead && !g_dksh_shared_handle.exchange(true))
    REXLOG_WARN("[deko3d] DKSH cache {}: a second handle could not be opened (errno {}); the read-ahead goes through "
                "the cache's own handle",
                g_cache.path, errno);
  const auto read_block = [&](long at, uint8_t *dst, size_t len) -> bool {
    if (ahead)
      return std::fseek(ahead, at, SEEK_SET) == 0 && std::fread(dst, 1, len, ahead) == len;
    for (size_t done = 0; done < len;) {
      const size_t piece = std::min<size_t>(len - done, 512u << 10);
      std::lock_guard<std::mutex> lock(g_cache.mutex);
      std::lock_guard<std::mutex> file_lock(g_cache.file_mutex);  // port 525 (the order of the lookups')
      if (!g_cache.file || std::fseek(g_cache.file, at + long(done), SEEK_SET) != 0 ||
          std::fread(dst + done, 1, piece, g_cache.file) != piece)
        return false;
      done += piece;
    }
    return true;
  };
  long cache_end = 0;
  {
    std::lock_guard<std::mutex> lock(g_cache.mutex);
    cache_end = g_cache.end;
  }
  uint64_t blocks = 0, block_bytes = 0;
  double block_ms = 0.0;
  const auto t_start = std::chrono::steady_clock::now();
  const plume::Deko3DStats &st = plume::GetDeko3DStats();
  for (const auto &[at, hash] : order) {
    if (g_prewarm_cancel.load(std::memory_order_acquire))
      break;
    PrefetchBlock &b = t_prefetch;
    if (!packed && at != LONG_MAX && at < cache_end &&
        (b.data.empty() || at < b.begin || at + (64l << 10) > b.begin + long(b.data.size()))) {
      // A record of up to 64 KB from 'at' fits the block; a larger one is read alone by the lookup.
      const auto t0 = std::chrono::steady_clock::now();
      const size_t len = size_t(std::min<long>(long(kPrefetchBytes), cache_end - at));
      b.data.resize(len);
      if (read_block(at, b.data.data(), len)) {
        b.begin = at;
        ++blocks;
        block_bytes += len;
      } else {
        b.data.clear();
      }
      block_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
    const uint64_t compiles = st.shaderCompiles;
    if (auto shader = CreateGameShader(device, hash)) {
      if (!dev->loadVariant(static_cast<const plume::Deko3DShader *>(shader.get()), nullptr, 0))
        ++state.failed;
    } else {
      ++state.failed;
    }
    state.compiled += st.shaderCompiles != compiles ? 1 : 0;
    ++state.done;
    progress(state);
  }
  t_prefetch = PrefetchBlock{};  // its memory back
  if (ahead)
    std::fclose(ahead);
  REXLOG_INFO("[deko3d] startup preparation in file order: ordered in {:.0f} ms, then {:.1f} s with {} read-ahead "
              "blocks ({:.1f} MB read in {:.0f} ms)",
              order_ms, std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count(), blocks,
              block_bytes / 1e6, block_ms);
  SaveShaderCache();
  REXLOG_INFO("[deko3d] startup preparation: {} shaders, {} compiled now (not in the DKSH cache), {} failed",
              state.total, state.compiled, state.failed);
  return true;
}

std::string Report() {
  const plume::Deko3DStats &st = plume::GetDeko3DStats();
  const uint64_t compiles = st.shaderCompiles;
  uint64_t shader_objects = 0, glsl_bytes = 0;
  plume::Deko3DShaderMemory(shader_objects, glsl_bytes);  // port 228
  return fmt::format("deko3d: {} draws ({} through the address window), {} pipeline binds ({} state binds); uam {} compiles (avg {:.0f} ms, {} failed), "
                     "DKSH cache {} hits, {} added, {} read by the uam thread (compile_recheck); {} new targets "
                     "cleared (discard_clears); {} shader objects holding {:.1f} MB of GLSL; memory: images {} MB, buffers {} MB, code {} KB, commands {} KB; "
                     "barriers: {} primitives, {} fragments, {} full ({} invalidating textures); copy and 2D engines: {} "
                     "buffer copies, {} texture uploads, {} readbacks, {} image copies, {} resolves, {} blits",
                     st.draws.load(), st.windowDraws.load(), st.pipelineBinds.load(), st.stateBinds.load(), compiles,
                     compiles ? double(st.shaderCompileNs.load()) / 1e6 / double(compiles) : 0.0,
                     st.shaderCompileFailures.load(), g_cache.hits, g_cache.added, st.compileRecheckHits.load(),
                     st.discardClears.load(), shader_objects, double(glsl_bytes) / 1048576.0,
                     st.imageBytes.load() >> 20,
                     st.bufferBytes.load() >> 20, st.codeBytes.load() >> 10, st.commandBytes.load() >> 10,
                     st.barriersPrimitives.load(), st.barriersFragments.load(), st.barriersFull.load(),
                     st.barriersImageInvalidate.load(), st.copyBuffer.load(), st.copyUpload.load(), st.copyReadback.load(),
                     st.copyImage.load(), st.copyResolve.load(), st.copyBlit.load());
}

#else

std::unique_ptr<plume::RenderShader> CreateGameShader(plume::RenderDevice *, uint64_t) { return nullptr; }
void InstallShaderCache() {}
bool PrewarmGameShaders(plume::RenderDevice *, const std::function<void(const PrewarmProgress &)> &) { return false; }
void CancelPrewarm() {}
std::string Report() { return {}; }

#endif

size_t MissingGameShaders() {
  Packages &all = Open();
  size_t missing = 0;
  for (size_t i = 0; i < g_shaderCacheEntryCount; ++i)
    missing += Find(all, g_shaderCacheEntries[i].hash).entry ? 0 : 1;
  return missing;
}

bool BoolSpecMask(uint64_t hash, uint32_t mask[8]) {
  const Found found = Find(Open(), hash);
  if (!found.entry)
    return false;
  std::memcpy(mask, found.entry->boolMask, sizeof(found.entry->boolMask));
  return true;
}

void SaveShaderCache() {
  std::lock_guard<std::mutex> lock(g_cache.mutex);
  std::lock_guard<std::mutex> file_lock(g_cache.file_mutex);  // port 525 (the order of the lookups')
  if (g_cache.file) {
    std::fflush(g_cache.file);
    fsync(fileno(g_cache.file));  // banjo-nx (2026-10-20): to the card, not only to the file system service
  }
}

}  // namespace banjo::renut_gpu::deko3d
