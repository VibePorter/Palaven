//
// plume deko3d back end (banjo-nx, 2026-10-17): device, memory, resources, shaders and pipelines. The command lists,
// the queue and the swapchain are in plume_deko3d_commands.cpp. docs/deko3d-renderer.md is the design; the facts about
// deko3d 0.5.0 used here (and its bugs) are listed there with where they were found.
//
#include "plume_deko3d.h"

#include <switch.h>
#include <pthread.h>

#include <algorithm>
#include <cassert>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <unistd.h>

#include <uam_api.h>

// Ultimate base port 282 (blur-nx, 2026-11-23, the boot crash): switch_perf.cpp's nvMapCreate / GPU-mapping retries
// report through it (set at device creation to this log).
extern "C" bool Me3RingStalls();
extern "C" void (*RexSwitchNvRetryLogHook)(const char *line);

namespace plume {
    // ---- helpers

    static void (*g_logCallback)(const char *message) = nullptr;
    void SetDeko3DLogCallback(void (*callback)(const char *message)) { g_logCallback = callback; }

    void deko3dLog(const char *fmt, ...) {
        char line[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(line, sizeof(line), fmt, ap);
        va_end(ap);
        if (g_logCallback)
            g_logCallback(line);
        else
            fprintf(stderr, "[deko3d] %s\n", line);
    }
#define logf deko3dLog

    // Free memory, for the log lines that may be about running out of it: the heap's free bytes (newlib) and the
    // process's unused memory (the system's figures).
    extern "C" char *fake_heap_end; // libnx: the heap's end (sbrk grows towards it)
    static void memoryFigures(uint64_t &heapFree, uint64_t &processFree);
}
namespace plume { void Deko3DDumpBreadcrumbs(); void Deko3DDumpQueueOps(uint32_t done); }  // plume_deko3d_commands.cpp
// Dunwall (2026-11-09): deko3d aborts on a failed GPU channel kickoff without its result ("gpu channel kickoff
// failed, but no error was reported" in the debug library; diagAbortWithResult in the release one). The SDK's wrapper
// of libnx's nvGpuChannelKickoff (switch_perf.cpp) calls this on a failure: the result and what was submitted.
extern "C" void rex_switch_kickoff_failed(NvGpuChannel *c, u32 entries, Result rc) {
    u32 cmds = 0;
    for (u32 i = 0; c && i < entries && i < GPFIFO_QUEUE_SIZE; i++)
        cmds += (c->entries[i].desc32[1] >> 10) & 0x1FFFFF;
    plume::deko3dLog("gpu channel kickoff failed: result 0x%X (module %u, description %u), %u gpfifo entries "
                     "(%u command words), fence increment %u", rc, R_MODULE(rc), R_DESCRIPTION(rc), entries, cmds,
                     c ? c->fence_incr : 0);
    // Dunwall (2026-11-12): the driver's record of why the channel died (MMU fault, semaphore timeout, ...).
    if (c) {
        NvNotification n{};
        NvError e{};
        const Result rn = nvGpuChannelGetErrorNotification(c, &n);
        const Result re = nvGpuChannelGetErrorInfo(c, &e);
        const char *kind = n.info32 == 8 ? "FIFO idle timeout" : n.info32 == 13 ? "GR software notify"
                         : n.info32 == 24 ? "GR SEMAPHORE TIMEOUT" : n.info32 == 25 ? "GR illegal notify"
                         : n.info32 == 31 ? "MMU FAULT" : n.info32 == 32 ? "PBDMA error"
                         : n.info32 == 43 ? "reset channel verif error" : n.info32 == 80 ? "pushbuffer CRC mismatch" : "?";
        plume::deko3dLog("gpu channel error: notification rc 0x%X type %u (%s) info16 %u status %u; error info rc 0x%X "
                         "type %u info %08X %08X %08X %08X %08X %08X %08X %08X", rn, n.info32, kind, n.info16, n.status,
                         re, e.type, e.info[0], e.info[1], e.info[2], e.info[3], e.info[4], e.info[5], e.info[6],
                         e.info[7]);
    }
    plume::Deko3DDumpBreadcrumbs();  // Dunwall (2026-11-12): the work the GPU stopped in
    plume::Deko3DDumpBlockEvents();  // Dunwall (2026-11-13): the blocks made and destroyed before it
    plume::Deko3DDumpQueueOps(plume::Deko3DCrumbDone());  // Dunwall (2026-11-13): submissions, acquires, presents
}
// Dunwall (2026-11-13): the SDK's kickoff wrapper (switch_perf.cpp) retried a kickoff that found the GPU's 2048-entry
// command ring full (the "timeout" 0xD5C that used to abort the game at level loads); logged at most 64 times.
extern "C" void rex_switch_kickoff_retried(u32 entries, u32 tries, u64 waited_us) {
    static std::atomic<uint32_t> count{0};
    const uint32_t n = count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 64)
        plume::deko3dLog("gpu channel: the GPU's command ring was full: kickoff of %u entries went through after %u tries "
                         "(%.1f ms; GPU at breadcrumb #%u of #%u; %u such waits so far)", entries, tries,
                         double(waited_us) / 1000.0, plume::Deko3DCrumbDone(), plume::Deko3DCrumbRecorded(), n);
}
// The heap census (sdk core/threading_posix.cpp switch_stack_census_s) reads these.
extern "C" std::atomic<uint64_t> g_rex_gpu_arena_bytes, g_rex_gpu_arena_used, g_rex_gpu_heap_block_bytes;
namespace plume {
    static void memoryFigures(uint64_t &heapFree, uint64_t &processFree) {
        // Free chunks inside what malloc has taken, and what sbrk can still give.
        struct mallinfo mi = mallinfo();
        char *brk = static_cast<char *>(sbrk(0));
        heapFree = uint64_t(mi.fordblks) + (fake_heap_end > brk ? uint64_t(fake_heap_end - brk) : 0);
        uint64_t total = 0, used = 0;
        svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        processFree = total > used ? total - used : 0;
    }

    static constexpr uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
    static constexpr uint64_t alignUp64(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

    // FNV-1a 64: the variant cache key (tools/deko3d_shaders.py computes the same over the same text).
    static uint64_t fnv1a64(const void *data, size_t size) {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < size; i++) {
            h ^= p[i];
            h *= 0x100000001b3ull;
        }
        return h;
    }

    static uint64_t mixHash(uint64_t h, const void *data, size_t size) {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        for (size_t i = 0; i < size; i++) {
            h ^= p[i];
            h *= 0x100000001b3ull;
        }
        return h;
    }

    Deko3DStats g_deko3dStats;
    std::atomic<bool> g_deko3dBudgetChunkFree{false};
    std::atomic<uint64_t> g_deko3dBudgetArenaFloor{128ull << 20};
    std::atomic<uint64_t> g_deko3dArenaMax{1024ull << 20};  // ME2 (2026-11-06): me2_deko3d_arena_max_mb
    // Dunwall (2026-11-12): clean + invalidate the CPU cache of storage given to dkMemBlockCreate (makeBlock).
    std::atomic<bool> g_deko3dFlushStorage{true};
    // ME3 (2026-12-13, port 397; fable2-nx 2026-11-17): Deko3DSetImagePoolMb (0: no image pool, ME3's default).
    static std::atomic<uint32_t> g_imagePoolMb{0};
    void Deko3DSetImagePoolMb(uint32_t mb) { g_imagePoolMb.store(mb, std::memory_order_relaxed); }
    std::atomic<uint32_t> g_deko3dArenaQuarantineMs{0};  // Dunwall (2026-11-13): dh_deko3d_arena_quarantine_ms

    // ---- Dunwall (2026-11-13): memory block events for the GPU-timeout dump (Deko3DDumpBlockEvents)
    namespace {
        struct BlockEvent {
            uint64_t tick = 0;          // armGetSystemTick
            uint64_t gpu = 0;
            uint64_t serial = 0, completed = 0;  // the device's submission serial / last completed one
            int64_t arenaOffset = -1;   // -1: not in the arena
            const char *what = "";
            uint32_t size = 0;
            uint32_t crumbRecorded = 0, crumbDone = 0;
            bool destroy = false;
        };
        constexpr uint32_t kBlockEvents = 256;
        BlockEvent g_blockEvents[kBlockEvents];
        uint32_t g_blockEventCount = 0;
        std::mutex g_blockEventMutex;
        struct LiveBlock {
            uint32_t size;
            const char *what;
        };
        std::map<uint64_t, LiveBlock> g_liveBlocks;               // GPU address -> live block
        std::unordered_map<DkMemBlock, const char *> g_blockWhat;  // block -> what it was made for

        void noteBlockEvent(DkMemBlock block, const char *what, bool destroy, int64_t arenaOffset, uint64_t serial,
                            uint64_t completed) {
            BlockEvent e;
            e.tick = armGetSystemTick();
            e.gpu = dkMemBlockGetGpuAddr(block);
            e.size = dkMemBlockGetSize(block);
            e.serial = serial;
            e.completed = completed;
            e.arenaOffset = arenaOffset;
            e.crumbRecorded = Deko3DCrumbRecorded();
            e.crumbDone = Deko3DCrumbDone();
            e.destroy = destroy;
            std::lock_guard<std::mutex> lock(g_blockEventMutex);
            if (destroy) {
                auto it = g_blockWhat.find(block);
                e.what = it != g_blockWhat.end() ? it->second : "?";
                if (it != g_blockWhat.end())
                    g_blockWhat.erase(it);
                g_liveBlocks.erase(e.gpu);
            }
            else {
                e.what = what ? what : "?";
                g_blockWhat[block] = e.what;
                g_liveBlocks[e.gpu] = {e.size, e.what};
            }
            g_blockEvents[g_blockEventCount % kBlockEvents] = e;
            g_blockEventCount++;
        }
    }

    void Deko3DDescribeGpuAddress(const char *label, uint64_t address) {
        if (!address)
            return;
        std::unique_lock<std::mutex> lock(g_blockEventMutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            deko3dLog("blocks: %s 0x%llX: the event lock is held (not checked)", label, (unsigned long long)address);
            return;
        }
        auto it = g_liveBlocks.upper_bound(address);
        if (it != g_liveBlocks.begin()) {
            --it;
            if (address < it->first + it->second.size) {
                deko3dLog("blocks: %s 0x%llX: inside a LIVE block (%s, GPU 0x%llX, %u KiB, offset 0x%llX)", label,
                          (unsigned long long)address, it->second.what, (unsigned long long)it->first,
                          it->second.size >> 10, (unsigned long long)(address - it->first));
                return;
            }
        }
        const uint64_t now = armGetSystemTick();
        bool found = false;
        const uint32_t n = std::min(g_blockEventCount, kBlockEvents);
        for (uint32_t k = 0; k < n; k++) {
            const BlockEvent &e = g_blockEvents[(g_blockEventCount - 1 - k) % kBlockEvents];
            if (e.destroy && address >= e.gpu && address < e.gpu + e.size) {
                deko3dLog("blocks: %s 0x%llX: inside a DESTROYED block (%s, GPU 0x%llX, %u KiB), destroyed %.3f s ago "
                          "at breadcrumb #%u (GPU at #%u), serial %llu (completed %llu)", label,
                          (unsigned long long)address, e.what, (unsigned long long)e.gpu, e.size >> 10,
                          double(armTicksToNs(now - e.tick)) / 1e9, e.crumbRecorded, e.crumbDone,
                          (unsigned long long)e.serial, (unsigned long long)e.completed);
                found = true;
                break;
            }
        }
        if (!found)
            deko3dLog("blocks: %s 0x%llX: NOT IN ANY LIVE BLOCK and not in the last %u destroyed ones", label,
                      (unsigned long long)address, n);
    }

    void Deko3DDumpBlockEvents() {
        std::unique_lock<std::mutex> lock(g_blockEventMutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            deko3dLog("blocks: the event lock is held: no list");
            return;
        }
        const uint64_t now = armGetSystemTick();
        const uint32_t n = std::min(g_blockEventCount, 64u);
        deko3dLog("blocks: the last %u of %u block events (newest last; %zu blocks live)", n, g_blockEventCount,
                  g_liveBlocks.size());
        for (uint32_t k = n; k > 0; k--) {
            const BlockEvent &e = g_blockEvents[(g_blockEventCount - k) % kBlockEvents];
            char where[48];
            if (e.arenaOffset >= 0)
                snprintf(where, sizeof(where), "arena +%llu KiB", (unsigned long long)(e.arenaOffset >> 10));
            else
                snprintf(where, sizeof(where), "heap");
            deko3dLog("blocks: %8.3f s ago %s %s %u KiB GPU 0x%llX (%s) serial %llu completed %llu crumb #%u GPU #%u",
                      double(armTicksToNs(now - e.tick)) / 1e9, e.destroy ? "DESTROY" : "make   ", e.what,
                      e.size >> 10, (unsigned long long)e.gpu, where, (unsigned long long)e.serial,
                      (unsigned long long)e.completed, e.crumbRecorded, e.crumbDone);
        }
    }
    // PLUME_DEKO3D_GUARDS: bytes after each block's storage, and their value.
    static constexpr uint32_t GuardBytes = 64u << 10;
    static constexpr uint8_t GuardByte = 0xA5;


    Deko3DOptions g_deko3dOptions;
    void Deko3DSetOptions(const Deko3DOptions &options) { g_deko3dOptions = options; }

    static Deko3DShaderCacheLookup g_cacheLookup;
    static Deko3DShaderCacheStore g_cacheStore;
    static void (*g_compileTrace)(const Deko3DCompileTrace &) = nullptr;
    void SetDeko3DCompileTrace(void (*callback)(const Deko3DCompileTrace &)) { g_compileTrace = callback; }
    void SetDeko3DShaderCache(Deko3DShaderCacheLookup lookup, Deko3DShaderCacheStore store) {
        g_cacheLookup = std::move(lookup);
        g_cacheStore = std::move(store);
    }

    // ---- formats

    DkImageFormat toDkFormat(RenderFormat format) {
        switch (format) {
        case RenderFormat::R32G32B32A32_TYPELESS:
        case RenderFormat::R32G32B32A32_FLOAT: return DkImageFormat_RGBA32_Float;
        case RenderFormat::R32G32B32A32_UINT: return DkImageFormat_RGBA32_Uint;
        case RenderFormat::R32G32B32A32_SINT: return DkImageFormat_RGBA32_Sint;
        case RenderFormat::R32G32B32_TYPELESS:
        case RenderFormat::R32G32B32_FLOAT: return DkImageFormat_RGB32_Float;
        case RenderFormat::R32G32B32_UINT: return DkImageFormat_RGB32_Uint;
        case RenderFormat::R32G32B32_SINT: return DkImageFormat_RGB32_Sint;
        case RenderFormat::R16G16B16A16_TYPELESS:
        case RenderFormat::R16G16B16A16_FLOAT: return DkImageFormat_RGBA16_Float;
        case RenderFormat::R16G16B16A16_UNORM: return DkImageFormat_RGBA16_Unorm;
        case RenderFormat::R16G16B16A16_UINT: return DkImageFormat_RGBA16_Uint;
        case RenderFormat::R16G16B16A16_SNORM: return DkImageFormat_RGBA16_Snorm;
        case RenderFormat::R16G16B16A16_SINT: return DkImageFormat_RGBA16_Sint;
        case RenderFormat::R32G32_TYPELESS:
        case RenderFormat::R32G32_FLOAT: return DkImageFormat_RG32_Float;
        case RenderFormat::R32G32_UINT: return DkImageFormat_RG32_Uint;
        case RenderFormat::R32G32_SINT: return DkImageFormat_RG32_Sint;
        case RenderFormat::R8G8B8A8_TYPELESS:
        case RenderFormat::R8G8B8A8_UNORM: return DkImageFormat_RGBA8_Unorm;
        case RenderFormat::R8G8B8A8_UINT: return DkImageFormat_RGBA8_Uint;
        case RenderFormat::R8G8B8A8_SNORM: return DkImageFormat_RGBA8_Snorm;
        case RenderFormat::R8G8B8A8_UNORM_SRGB: return DkImageFormat_RGBA8_Unorm_sRGB;  // me2-nx (2026-10-27)
        case RenderFormat::R8G8B8A8_SINT: return DkImageFormat_RGBA8_Sint;
        case RenderFormat::B8G8R8A8_UNORM: return DkImageFormat_BGRA8_Unorm;
        case RenderFormat::R16G16_TYPELESS:
        case RenderFormat::R16G16_FLOAT: return DkImageFormat_RG16_Float;
        case RenderFormat::R16G16_UNORM: return DkImageFormat_RG16_Unorm;
        case RenderFormat::R16G16_UINT: return DkImageFormat_RG16_Uint;
        case RenderFormat::R16G16_SNORM: return DkImageFormat_RG16_Snorm;
        case RenderFormat::R16G16_SINT: return DkImageFormat_RG16_Sint;
        case RenderFormat::R32_TYPELESS:
        case RenderFormat::R32_FLOAT: return DkImageFormat_R32_Float;
        case RenderFormat::D32_FLOAT: return DkImageFormat_ZF32;
        case RenderFormat::D32_FLOAT_S8_UINT: return DkImageFormat_ZF32_X24S8;
        case RenderFormat::D24_UNORM_S8_UINT: return DkImageFormat_Z24S8;  // banjo-nx (2026-10-19)
        case RenderFormat::R32_UINT: return DkImageFormat_R32_Uint;
        case RenderFormat::R32_SINT: return DkImageFormat_R32_Sint;
        case RenderFormat::R8G8_TYPELESS:
        case RenderFormat::R8G8_UNORM: return DkImageFormat_RG8_Unorm;
        case RenderFormat::R8G8_UINT: return DkImageFormat_RG8_Uint;
        case RenderFormat::R8G8_SNORM: return DkImageFormat_RG8_Snorm;
        case RenderFormat::R8G8_SINT: return DkImageFormat_RG8_Sint;
        case RenderFormat::R16_TYPELESS:
        case RenderFormat::R16_FLOAT: return DkImageFormat_R16_Float;
        case RenderFormat::D16_UNORM: return DkImageFormat_Z16;
        case RenderFormat::R16_UNORM: return DkImageFormat_R16_Unorm;
        case RenderFormat::R16_UINT: return DkImageFormat_R16_Uint;
        case RenderFormat::R16_SNORM: return DkImageFormat_R16_Snorm;
        case RenderFormat::R16_SINT: return DkImageFormat_R16_Sint;
        case RenderFormat::R8_TYPELESS:
        case RenderFormat::R8_UNORM: return DkImageFormat_R8_Unorm;
        case RenderFormat::R8_UINT: return DkImageFormat_R8_Uint;
        case RenderFormat::R8_SNORM: return DkImageFormat_R8_Snorm;
        case RenderFormat::R8_SINT: return DkImageFormat_R8_Sint;
        case RenderFormat::BC1_TYPELESS:
        case RenderFormat::BC1_UNORM: return DkImageFormat_RGBA_BC1;
        case RenderFormat::BC1_UNORM_SRGB: return DkImageFormat_RGBA_BC1_sRGB;
        case RenderFormat::BC2_TYPELESS:
        case RenderFormat::BC2_UNORM: return DkImageFormat_RGBA_BC2;
        case RenderFormat::BC2_UNORM_SRGB: return DkImageFormat_RGBA_BC2_sRGB;
        case RenderFormat::BC3_TYPELESS:
        case RenderFormat::BC3_UNORM: return DkImageFormat_RGBA_BC3;
        case RenderFormat::BC3_UNORM_SRGB: return DkImageFormat_RGBA_BC3_sRGB;
        case RenderFormat::BC4_TYPELESS:
        case RenderFormat::BC4_UNORM: return DkImageFormat_R_BC4_Unorm;
        case RenderFormat::BC4_SNORM: return DkImageFormat_R_BC4_Snorm;
        case RenderFormat::BC5_TYPELESS:
        case RenderFormat::BC5_UNORM: return DkImageFormat_RG_BC5_Unorm;
        case RenderFormat::BC5_SNORM: return DkImageFormat_RG_BC5_Snorm;
        case RenderFormat::BC6H_TYPELESS:
        case RenderFormat::BC6H_UF16: return DkImageFormat_RGBA_BC6H_UF16_Float;
        case RenderFormat::BC6H_SF16: return DkImageFormat_RGBA_BC6H_SF16_Float;
        case RenderFormat::BC7_TYPELESS:
        case RenderFormat::BC7_UNORM: return DkImageFormat_RGBA_BC7_Unorm;
        case RenderFormat::BC7_UNORM_SRGB: return DkImageFormat_RGBA_BC7_Unorm_sRGB;
        case RenderFormat::S8_UINT: return DkImageFormat_S8;
        default: return DkImageFormat_None;
        }
    }

    static bool isDepthFormat(DkImageFormat f) {
        return f == DkImageFormat_Z16 || f == DkImageFormat_Z24X8 || f == DkImageFormat_ZF32 ||
               f == DkImageFormat_Z24S8 || f == DkImageFormat_ZF32_X24S8 || f == DkImageFormat_S8;
    }

    static bool isCompressedFormat(DkImageFormat f) {
        return f >= DkImageFormat_RGB_BC1 && f <= DkImageFormat_RGBA_ASTC_12x12_sRGB;
    }

    static bool isSrgbFormat(DkImageFormat f) {
        return f == DkImageFormat_RGBA8_Unorm_sRGB || f == DkImageFormat_RGBX8_Unorm_sRGB ||
               f == DkImageFormat_BGRA8_Unorm_sRGB || f == DkImageFormat_BGRX8_Unorm_sRGB;
    }

    // The 2D engine (blits, MSAA resolves) takes uncompressed colour formats.
    static bool canUse2DEngine(DkImageFormat f) {
        return !isDepthFormat(f) && !isCompressedFormat(f) && f != DkImageFormat_RGB32_Float &&
               f != DkImageFormat_RGB32_Uint && f != DkImageFormat_RGB32_Sint;
    }

    // What a texture of this plume format is made of when it is a depth target (R32_TYPELESS and friends).
    static DkImageFormat depthTargetFormat(RenderFormat format) {
        switch (format) {
        case RenderFormat::R32_TYPELESS:
        case RenderFormat::R32_FLOAT:
        case RenderFormat::D32_FLOAT: return DkImageFormat_ZF32;
        case RenderFormat::R16_TYPELESS:
        case RenderFormat::R16_UNORM:
        case RenderFormat::D16_UNORM: return DkImageFormat_Z16;
        case RenderFormat::D32_FLOAT_S8_UINT: return DkImageFormat_ZF32_X24S8;
        case RenderFormat::D24_UNORM_S8_UINT: return DkImageFormat_Z24S8;
        default: return toDkFormat(format);
        }
    }

    static bool vertexFormat(RenderFormat format, DkVtxAttribSize &size, DkVtxAttribType &type, bool &bgra) {
        bgra = false;
        switch (format) {
        case RenderFormat::R32G32B32A32_FLOAT: size = DkVtxAttribSize_4x32; type = DkVtxAttribType_Float; return true;
        case RenderFormat::R32G32B32A32_UINT: size = DkVtxAttribSize_4x32; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R32G32B32A32_SINT: size = DkVtxAttribSize_4x32; type = DkVtxAttribType_Sint; return true;
        case RenderFormat::R32G32B32_FLOAT: size = DkVtxAttribSize_3x32; type = DkVtxAttribType_Float; return true;
        case RenderFormat::R32G32B32_UINT: size = DkVtxAttribSize_3x32; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R32G32B32_SINT: size = DkVtxAttribSize_3x32; type = DkVtxAttribType_Sint; return true;
        case RenderFormat::R32G32_FLOAT: size = DkVtxAttribSize_2x32; type = DkVtxAttribType_Float; return true;
        case RenderFormat::R32G32_UINT: size = DkVtxAttribSize_2x32; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R32G32_SINT: size = DkVtxAttribSize_2x32; type = DkVtxAttribType_Sint; return true;
        case RenderFormat::R32_FLOAT: size = DkVtxAttribSize_1x32; type = DkVtxAttribType_Float; return true;
        case RenderFormat::R32_UINT: size = DkVtxAttribSize_1x32; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R32_SINT: size = DkVtxAttribSize_1x32; type = DkVtxAttribType_Sint; return true;
        case RenderFormat::R16G16B16A16_FLOAT: size = DkVtxAttribSize_4x16; type = DkVtxAttribType_Float; return true;
        case RenderFormat::R16G16B16A16_UNORM: size = DkVtxAttribSize_4x16; type = DkVtxAttribType_Unorm; return true;
        case RenderFormat::R16G16B16A16_SNORM: size = DkVtxAttribSize_4x16; type = DkVtxAttribType_Snorm; return true;
        case RenderFormat::R16G16B16A16_UINT: size = DkVtxAttribSize_4x16; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R16G16B16A16_SINT: size = DkVtxAttribSize_4x16; type = DkVtxAttribType_Sint; return true;
        case RenderFormat::R16G16_FLOAT: size = DkVtxAttribSize_2x16; type = DkVtxAttribType_Float; return true;
        case RenderFormat::R16G16_UNORM: size = DkVtxAttribSize_2x16; type = DkVtxAttribType_Unorm; return true;
        case RenderFormat::R16G16_SNORM: size = DkVtxAttribSize_2x16; type = DkVtxAttribType_Snorm; return true;
        case RenderFormat::R16G16_UINT: size = DkVtxAttribSize_2x16; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R16G16_SINT: size = DkVtxAttribSize_2x16; type = DkVtxAttribType_Sint; return true;
        case RenderFormat::R16_FLOAT: size = DkVtxAttribSize_1x16; type = DkVtxAttribType_Float; return true;
        case RenderFormat::R16_UNORM: size = DkVtxAttribSize_1x16; type = DkVtxAttribType_Unorm; return true;
        case RenderFormat::R16_SNORM: size = DkVtxAttribSize_1x16; type = DkVtxAttribType_Snorm; return true;
        case RenderFormat::R16_UINT: size = DkVtxAttribSize_1x16; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R16_SINT: size = DkVtxAttribSize_1x16; type = DkVtxAttribType_Sint; return true;
        case RenderFormat::R8G8B8A8_UNORM: size = DkVtxAttribSize_4x8; type = DkVtxAttribType_Unorm; return true;
        case RenderFormat::R8G8B8A8_SNORM: size = DkVtxAttribSize_4x8; type = DkVtxAttribType_Snorm; return true;
        case RenderFormat::R8G8B8A8_UINT: size = DkVtxAttribSize_4x8; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R8G8B8A8_SINT: size = DkVtxAttribSize_4x8; type = DkVtxAttribType_Sint; return true;
        case RenderFormat::B8G8R8A8_UNORM: size = DkVtxAttribSize_4x8; type = DkVtxAttribType_Unorm; bgra = true; return true;
        case RenderFormat::R8G8_UNORM: size = DkVtxAttribSize_2x8; type = DkVtxAttribType_Unorm; return true;
        case RenderFormat::R8G8_SNORM: size = DkVtxAttribSize_2x8; type = DkVtxAttribType_Snorm; return true;
        case RenderFormat::R8G8_UINT: size = DkVtxAttribSize_2x8; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R8G8_SINT: size = DkVtxAttribSize_2x8; type = DkVtxAttribType_Sint; return true;
        case RenderFormat::R8_UNORM: size = DkVtxAttribSize_1x8; type = DkVtxAttribType_Unorm; return true;
        case RenderFormat::R8_SNORM: size = DkVtxAttribSize_1x8; type = DkVtxAttribType_Snorm; return true;
        case RenderFormat::R8_UINT: size = DkVtxAttribSize_1x8; type = DkVtxAttribType_Uint; return true;
        case RenderFormat::R8_SINT: size = DkVtxAttribSize_1x8; type = DkVtxAttribType_Sint; return true;
        default: return false;
        }
    }

    static DkCompareOp toDk(RenderComparisonFunction f) {
        switch (f) {
        case RenderComparisonFunction::NEVER: return DkCompareOp_Never;
        case RenderComparisonFunction::LESS: return DkCompareOp_Less;
        case RenderComparisonFunction::EQUAL: return DkCompareOp_Equal;
        case RenderComparisonFunction::LESS_EQUAL: return DkCompareOp_Lequal;
        case RenderComparisonFunction::GREATER: return DkCompareOp_Greater;
        case RenderComparisonFunction::NOT_EQUAL: return DkCompareOp_NotEqual;
        case RenderComparisonFunction::GREATER_EQUAL: return DkCompareOp_Gequal;
        case RenderComparisonFunction::ALWAYS:
        default: return DkCompareOp_Always;
        }
    }

    static DkStencilOp toDk(RenderStencilOp op) {
        switch (op) {
        case RenderStencilOp::ZERO: return DkStencilOp_Zero;
        case RenderStencilOp::REPLACE: return DkStencilOp_Replace;
        case RenderStencilOp::INCREMENT_AND_CLAMP: return DkStencilOp_Incr;
        case RenderStencilOp::DECREMENT_AND_CLAMP: return DkStencilOp_Decr;
        case RenderStencilOp::INVERT: return DkStencilOp_Invert;
        case RenderStencilOp::INCREMENT_AND_WRAP: return DkStencilOp_IncrWrap;
        case RenderStencilOp::DECREMENT_AND_WRAP: return DkStencilOp_DecrWrap;
        case RenderStencilOp::KEEP:
        default: return DkStencilOp_Keep;
        }
    }

    static DkBlendFactor toDk(RenderBlend b) {
        switch (b) {
        case RenderBlend::ZERO: return DkBlendFactor_Zero;
        case RenderBlend::ONE: return DkBlendFactor_One;
        case RenderBlend::SRC_COLOR: return DkBlendFactor_SrcColor;
        case RenderBlend::INV_SRC_COLOR: return DkBlendFactor_InvSrcColor;
        case RenderBlend::SRC_ALPHA: return DkBlendFactor_SrcAlpha;
        case RenderBlend::INV_SRC_ALPHA: return DkBlendFactor_InvSrcAlpha;
        case RenderBlend::DEST_ALPHA: return DkBlendFactor_DstAlpha;
        case RenderBlend::INV_DEST_ALPHA: return DkBlendFactor_InvDstAlpha;
        case RenderBlend::DEST_COLOR: return DkBlendFactor_DstColor;
        case RenderBlend::INV_DEST_COLOR: return DkBlendFactor_InvDstColor;
        case RenderBlend::SRC_ALPHA_SAT: return DkBlendFactor_SrcAlphaSaturate;
        case RenderBlend::BLEND_FACTOR: return DkBlendFactor_ConstColor;
        case RenderBlend::INV_BLEND_FACTOR: return DkBlendFactor_InvConstColor;
        case RenderBlend::SRC1_COLOR: return DkBlendFactor_Src1Color;
        case RenderBlend::INV_SRC1_COLOR: return DkBlendFactor_InvSrc1Color;
        case RenderBlend::SRC1_ALPHA: return DkBlendFactor_Src1Alpha;
        case RenderBlend::INV_SRC1_ALPHA: return DkBlendFactor_InvSrc1Alpha;
        default: return DkBlendFactor_One;
        }
    }

    // In the alpha factors, the constant's colour factors mean its alpha (D3D's BLEND_FACTOR on alpha).
    static DkBlendFactor toDkAlpha(RenderBlend b) {
        switch (b) {
        case RenderBlend::BLEND_FACTOR: return DkBlendFactor_ConstAlpha;
        case RenderBlend::INV_BLEND_FACTOR: return DkBlendFactor_InvConstAlpha;
        case RenderBlend::SRC_COLOR: return DkBlendFactor_SrcAlpha;
        case RenderBlend::INV_SRC_COLOR: return DkBlendFactor_InvSrcAlpha;
        case RenderBlend::DEST_COLOR: return DkBlendFactor_DstAlpha;
        case RenderBlend::INV_DEST_COLOR: return DkBlendFactor_InvDstAlpha;
        case RenderBlend::SRC1_COLOR: return DkBlendFactor_Src1Alpha;
        case RenderBlend::INV_SRC1_COLOR: return DkBlendFactor_InvSrc1Alpha;
        default: return toDk(b);
        }
    }

    static DkBlendOp toDk(RenderBlendOperation op) {
        switch (op) {
        case RenderBlendOperation::SUBTRACT: return DkBlendOp_Sub;
        case RenderBlendOperation::REV_SUBTRACT: return DkBlendOp_RevSub;
        case RenderBlendOperation::MIN: return DkBlendOp_Min;
        case RenderBlendOperation::MAX: return DkBlendOp_Max;
        case RenderBlendOperation::ADD:
        default: return DkBlendOp_Add;
        }
    }

    static DkLogicOp toDk(RenderLogicOperation op) {
        switch (op) {
        case RenderLogicOperation::CLEAR: return DkLogicOp_Clear;
        case RenderLogicOperation::SET: return DkLogicOp_Set;
        case RenderLogicOperation::COPY: return DkLogicOp_Copy;
        case RenderLogicOperation::COPY_INVERTED: return DkLogicOp_CopyInverted;
        case RenderLogicOperation::NOOP: return DkLogicOp_NoOp;
        case RenderLogicOperation::INVERT: return DkLogicOp_Invert;
        case RenderLogicOperation::AND: return DkLogicOp_And;
        case RenderLogicOperation::NAND: return DkLogicOp_Nand;
        case RenderLogicOperation::OR: return DkLogicOp_Or;
        case RenderLogicOperation::NOR: return DkLogicOp_Nor;
        case RenderLogicOperation::XOR: return DkLogicOp_Xor;
        case RenderLogicOperation::EQUIV: return DkLogicOp_Equivalent;
        case RenderLogicOperation::AND_REVERSE: return DkLogicOp_AndReverse;
        case RenderLogicOperation::AND_INVERTED: return DkLogicOp_AndInverted;
        case RenderLogicOperation::OR_REVERSE: return DkLogicOp_OrReverse;
        case RenderLogicOperation::OR_INVERTED: return DkLogicOp_OrInverted;
        default: return DkLogicOp_Copy;
        }
    }

    static DkWrapMode toDk(RenderTextureAddressMode m) {
        switch (m) {
        case RenderTextureAddressMode::MIRROR: return DkWrapMode_MirroredRepeat;
        case RenderTextureAddressMode::CLAMP: return DkWrapMode_ClampToEdge;
        case RenderTextureAddressMode::BORDER: return DkWrapMode_ClampToBorder;
        case RenderTextureAddressMode::MIRROR_ONCE: return DkWrapMode_MirrorClampToEdge;
        case RenderTextureAddressMode::WRAP:
        default: return DkWrapMode_Repeat;
        }
    }

    static DkImageSwizzle toDk(RenderSwizzle s, DkImageSwizzle identity) {
        switch (s) {
        case RenderSwizzle::ZERO: return DkImageSwizzle_Zero;
        case RenderSwizzle::ONE: return DkImageSwizzle_One;
        case RenderSwizzle::R: return DkImageSwizzle_Red;
        case RenderSwizzle::G: return DkImageSwizzle_Green;
        case RenderSwizzle::B: return DkImageSwizzle_Blue;
        case RenderSwizzle::A: return DkImageSwizzle_Alpha;
        case RenderSwizzle::IDENTITY:
        default: return identity;
        }
    }

    static DkMsMode toDkMsMode(RenderSampleCounts count) {
        switch (count) {
        case RenderSampleCount::COUNT_2: return DkMsMode_2x;
        case RenderSampleCount::COUNT_4: return DkMsMode_4x;
        case RenderSampleCount::COUNT_8: return DkMsMode_8x;
        default: return DkMsMode_1x;
        }
    }

    // deko3d 0.5.0's tile height bug (SwitchWakerHD, memory.cpp image_tile_size_fix): dkImageLayoutInitialize picks the
    // tile from 1.5 x the height and its layout shrinks it for level 0, but the engines and the descriptor use the
    // unshrunk one. When the two differ, the shrunk tile is given as a custom tile size.
    static void tileSizeFix(DkImageLayoutMaker &m, uint32_t rows) {
        if (m.flags & (DkImageFlags_PitchLinear | DkImageFlags_CustomTileSize | DkImageFlags_UsageVideo))
            return;
        if (m.type == DkImageType_1D || m.type == DkImageType_1DArray || m.type == DkImageType_3D || m.type == DkImageType_Buffer)
            return;
        if ((m.type == DkImageType_2DMS || m.type == DkImageType_2DMSArray) && (m.msMode == DkMsMode_4x || m.msMode == DkMsMode_8x))
            rows *= 2;
        const uint32_t gobs = (rows + rows / 2 + 7) / 8;
        uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
        uint32_t shrunk = tile;
        while (shrunk && (8u << (shrunk - 1)) >= rows)
            shrunk--;
        if (shrunk == tile)
            return;
        m.flags |= DkImageFlags_CustomTileSize;
        m.tileSize = DkTileSize(shrunk);
    }

    // ---- Deko3DBuffer

    Deko3DBuffer::Deko3DBuffer(Deko3DDevice *device, const RenderBufferDesc &desc) : device(device), desc(desc) {
        const uint64_t size = std::max<uint64_t>(alignUp64(desc.size, DK_MEMBLOCK_ALIGNMENT), DK_MEMBLOCK_ALIGNMENT);
        if (size > 0xFFFFFFFFull) {
            logf("buffer of %" PRIu64 " bytes is too large", desc.size);
            return;
        }
        uint32_t flags = DkMemBlockFlags_GpuCached;
        // Uploads written at cache speed and published by unmap(writtenRange) (HOST_CACHED, as the Vulkan back end);
        // everything else uncached for the CPU, so the GPU sees the CPU's writes and the CPU the GPU's after a fence.
        cpuCached = (desc.heapType == RenderHeapType::UPLOAD) && (desc.flags & RenderBufferFlag::HOST_CACHED);
        flags |= cpuCached ? DkMemBlockFlags_CpuCached : DkMemBlockFlags_CpuUncached;
        block = device->makeBlock(uint32_t(size), flags, "buffer");
        if (!block)
            return;
        gpu = dkMemBlockGetGpuAddr(block);
        cpu = static_cast<uint8_t *>(dkMemBlockGetCpuAddr(block));
        g_deko3dStats.bufferBytes += size;
        {
            std::lock_guard<std::mutex> lock(device->bufferMutex);
            device->bufferRanges[gpu] = {uint32_t(size), cpu};
        }
    }

    Deko3DBuffer::~Deko3DBuffer() {
        Deko3DBeforeDestroy(1);  // ME3 (2026-12-13, ultimate port 251): the command stage drained first
        if (block) {
            {
                std::lock_guard<std::mutex> lock(device->bufferMutex);
                device->bufferRanges.erase(gpu);
            }
            g_deko3dStats.bufferBytes -= dkMemBlockGetSize(block);
            device->retire({}, block);
        }
    }

    void *Deko3DBuffer::map(uint32_t, const RenderRange *) { return cpu; }

    void Deko3DBuffer::unmap(uint32_t, const RenderRange *writtenRange) {
        if (!cpuCached || !block)
            return;
        uint64_t begin = 0, end = desc.size;
        if (writtenRange != nullptr) {
            begin = writtenRange->begin;
            end = writtenRange->end;
        }
        // banjo-nx (2026-10-19, CPU proposal 14): a clean (dc cvac) of the written lines, not deko3d's clean and
        // invalidate (dc civac): only upload buffers are CPU-cached (written by the CPU, read by the GPU, never read
        // back), so the lines may stay valid for the ring's next pass.
        if (end > begin)
            armDCacheClean(static_cast<uint8_t *>(cpu) + begin, size_t(end - begin));
    }

    std::unique_ptr<RenderBufferFormattedView> Deko3DBuffer::createBufferFormattedView(RenderFormat format) {
        auto view = std::make_unique<Deko3DBufferFormattedView>();
        view->format = format;
        view->buffer = this;
        return view;
    }

    void Deko3DBuffer::setName(const std::string &) {}

    uint64_t Deko3DBuffer::getDeviceAddress() const { return gpu; }

    // ---- Deko3DTexture

    Deko3DTexture::Deko3DTexture(Deko3DDevice *device, const RenderTextureDesc &desc) : device(device), desc(desc) {
        const bool depth = (desc.flags & RenderTextureFlag::DEPTH_TARGET) != 0;
        format = depth ? depthTargetFormat(desc.format) : toDkFormat(desc.format);
        if (format == DkImageFormat_None) {
            logf("texture format %d has no deko3d format", int(desc.format));
            return;
        }
        const uint32_t layers = std::max<uint32_t>(desc.arraySize, 1);
        const bool multisampled = desc.multisampling.sampleCount > RenderSampleCount::COUNT_1;
        switch (desc.dimension) {
        case RenderTextureDimension::TEXTURE_1D:
            type = layers > 1 ? DkImageType_1DArray : DkImageType_1D;
            break;
        case RenderTextureDimension::TEXTURE_3D:
            type = DkImageType_3D;
            break;
        case RenderTextureDimension::TEXTURE_2D:
        default:
            if (multisampled)
                type = layers > 1 ? DkImageType_2DMSArray : DkImageType_2DMS;
            else if ((desc.flags & RenderTextureFlag::CUBE) && layers % 6 == 0)
                type = layers > 6 ? DkImageType_CubemapArray : DkImageType_Cubemap;
            else
                type = layers > 1 ? DkImageType_2DArray : DkImageType_2D;
            break;
        }

        DkImageLayoutMaker m;
        dkImageLayoutMakerDefaults(&m, device->dk);
        m.type = type;
        m.format = format;
        m.msMode = toDkMsMode(desc.multisampling.sampleCount);
        m.dimensions[0] = std::max<uint32_t>(desc.width, 1);
        m.dimensions[1] = std::max<uint32_t>(desc.height, 1);
        // deko3d's layer counts (dk_image.cpp): a cube map's six faces are implied, a cube map array gives cubes (it
        // multiplies by six), a 1D array gives its layers as the height.
        m.dimensions[2] = type == DkImageType_3D ? std::max<uint32_t>(desc.depth, 1)
                          : type == DkImageType_Cubemap ? 6
                          : type == DkImageType_CubemapArray ? layers / 6 : layers;
        if (type == DkImageType_1D)
            m.dimensions[1] = m.dimensions[2] = 0;
        else if (type == DkImageType_1DArray) {
            m.dimensions[1] = layers;
            m.dimensions[2] = 0;
        }
        else if (type == DkImageType_2D || type == DkImageType_2DMS)
            m.dimensions[2] = 0;
        m.mipLevels = std::max<uint32_t>(desc.mipLevels, 1);
        uint32_t flags = 0;
        const bool render = (desc.flags & (RenderTextureFlag::RENDER_TARGET | RenderTextureFlag::DEPTH_TARGET)) != 0;
        if (render && type != DkImageType_3D) {
            flags |= DkImageFlags_UsageRender;
            // Colour targets compressed; depth too with Deko3DOptions::depthCompression (SwitchWakerHD's defaults left it
            // off as not verified).
            if (!depth || g_deko3dOptions.depthCompression)
                flags |= DkImageFlags_HwCompression;
        }
        if (desc.flags & (RenderTextureFlag::UNORDERED_ACCESS | RenderTextureFlag::STORAGE))
            flags |= DkImageFlags_UsageLoadStore;
        if (type != DkImageType_3D && canUse2DEngine(format))
            flags |= DkImageFlags_Usage2DEngine;
        m.flags = flags;
        uint32_t rows = m.dimensions[1] ? m.dimensions[1] : 1;
        if (isCompressedFormat(format))
            rows = (rows + 3) / 4;
        tileSizeFix(m, rows);
        dkImageLayoutInitialize(&layout, &m);
        const uint64_t size = dkImageLayoutGetSize(&layout);
        const uint32_t alignment = dkImageLayoutGetAlignment(&layout);
        // ME3 (2026-12-13, port 397; fable2-nx 2026-11-17, Deko3DSetImagePoolMb): the layout's key (what
        // dkImageLayoutInitialize was given, after tileSizeFix; its flags hold the compression) and the chunk class
        // (render targets and textures live in separate chunks, imageAlloc's 'render'); a ready pooled image of the same
        // key is this texture, as made before. Nothing while the pool is off.
        if (g_imagePoolMb.load(std::memory_order_relaxed) && size <= 0xFFFFFFFFull) {
            poolKey[0] = uint64_t(m.type) | uint64_t(m.format) << 8 | uint64_t(m.msMode) << 16 |
                         uint64_t(m.mipLevels) << 24 | uint64_t(m.flags) << 32 | uint64_t(render) << 63;
            poolKey[1] = uint64_t(m.dimensions[0]) | uint64_t(m.dimensions[1]) << 32;
            poolKey[2] = uint64_t(m.dimensions[2]) | uint64_t(m.pitchStride) << 32;  // pitchStride: a union with tileSize
            if (device->takePooledImage(poolKey, alloc, image)) {
                g_deko3dStats.imageBytes += alloc.size;
                valid = true;
                return;
            }
        }
        // Dunwall (2026-11-13): every render target (compressed or not) from the render-target chunks.
        // ME3 (2026-12-13, port 397): a failed allocation frees the image pool's ready images and tries again.
        if (size > 0xFFFFFFFFull || (!device->imageAlloc(uint32_t(size), alignment, alloc, render) &&
                                     !(device->dropImagePool() &&
                                       device->imageAlloc(uint32_t(size), alignment, alloc, render)))) {
            logf("texture %ux%ux%u format %d: no memory for %" PRIu64 " bytes", desc.width, desc.height, desc.depth,
                 int(desc.format), size);
            return;
        }
        dkImageInitialize(&image, &layout, alloc.block, alloc.offset);
        g_deko3dStats.imageBytes += alloc.size;
        valid = true;
    }

    Deko3DTexture::~Deko3DTexture() {
        Deko3DBeforeDestroy(2);  // ME3 (2026-12-13, ultimate port 251): the command stage drained first
        if (valid && ownsMemory) {
            g_deko3dStats.imageBytes -= alloc.size;
            // ME3 (2026-12-13, port 397): to the image pool when it is on and this image was keyed for it.
            if (g_imagePoolMb.load(std::memory_order_relaxed) && alloc.chunk >= 0 && poolKey[0])
                device->retirePooled(poolKey, alloc, image);
            else
                device->retire(alloc, nullptr);
        }
    }

    DkImageView Deko3DTexture::defaultView() const {
        DkImageView v;
        dkImageViewDefaults(&v, &image);
        return v;
    }

    std::unique_ptr<RenderTextureView> Deko3DTexture::createTextureView(const RenderTextureViewDesc &viewDesc) const {
        auto view = std::make_unique<Deko3DTextureView>();
        view->texture = this;
        view->desc = viewDesc;
        dkImageViewDefaults(&view->view, &image);
        // A different format of the same size (sRGB, typeless, integer views). A depth image keeps its own: deko3d
        // samples depth formats as depth (the red channel), which is what Renut's R32 views of depth read.
        if (viewDesc.format != RenderFormat::UNKNOWN && !isDepthFormat(format)) {
            const DkImageFormat f = toDkFormat(viewDesc.format);
            if (f != DkImageFormat_None && f != format)
                view->view.format = f;
        }
        // banjo-nx (2026-10-18): an S8_UINT view of a combined depth/stencil image samples its stencil (an unsigned
        // integer in the red channel), for Renut's depth resolve words.
        if (viewDesc.format == RenderFormat::S8_UINT && (format == DkImageFormat_ZF32_X24S8 || format == DkImageFormat_Z24S8))
            view->view.dsSource = DkDsSource_Stencil;
        switch (viewDesc.dimension) {
        case RenderTextureViewDimension::TEXTURE_1D:
            view->view.type = DkImageType_1D;
            break;
        case RenderTextureViewDimension::TEXTURE_2D:
            if (type == DkImageType_2DArray || type == DkImageType_Cubemap || type == DkImageType_CubemapArray) {
                // ME2 backport from the Dunwall port (2026-11-09): as the Vulkan back end (toImageViewType): a 2D
                // view that covers more than one layer is a 2D array view. Always 2D before, so Renut's view of a
                // stacked texture (an array of StackedLayers layers, textures.cpp Create) showed the shaders one layer
                // (Dunwall: UE3's colour-grading LUT, 16 slices read through sampler2DArray, collapsed into its
                // first slice and tinted the 3D picture).
                const uint32_t layers = std::max<uint32_t>(desc.arraySize, 1u);
                const uint32_t first = std::min<uint32_t>(viewDesc.arrayIndex, layers - 1);
                const uint32_t count = viewDesc.arraySize == 0 ? layers - first
                                                                : std::min<uint32_t>(viewDesc.arraySize, layers - first);
                view->view.type = count > 1 ? DkImageType_2DArray : DkImageType_2D;
            }
            break;
        case RenderTextureViewDimension::TEXTURE_3D:
            view->view.type = DkImageType_3D;
            break;
        case RenderTextureViewDimension::TEXTURE_CUBE:
            view->view.type = DkImageType_Cubemap;
            break;
        default:
            break;
        }
        if (viewDesc.arrayIndex != 0 || (viewDesc.arraySize != UINT32_MAX && viewDesc.arraySize != 0)) {
            view->view.layerOffset = uint16_t(viewDesc.arrayIndex);
            if (viewDesc.arraySize != UINT32_MAX)
                view->view.layerCount = uint16_t(viewDesc.arraySize);
        }
        if (viewDesc.mipSlice != 0 || viewDesc.mipLevels != UINT32_MAX) {
            view->view.mipLevelOffset = uint8_t(viewDesc.mipSlice);
            if (viewDesc.mipLevels != UINT32_MAX)
                view->view.mipLevelCount = uint8_t(viewDesc.mipLevels);
        }
        const RenderComponentMapping &c = viewDesc.componentMapping;
        view->view.swizzle[0] = toDk(c.r, DkImageSwizzle_Red);
        view->view.swizzle[1] = toDk(c.g, DkImageSwizzle_Green);
        view->view.swizzle[2] = toDk(c.b, DkImageSwizzle_Blue);
        view->view.swizzle[3] = toDk(c.a, DkImageSwizzle_Alpha);
        return view;
    }

    void Deko3DTexture::setName(const std::string &) {}

    // ---- Deko3DDescriptorSet

    Deko3DDescriptorSet::Deko3DDescriptorSet(Deko3DDevice *device, const RenderDescriptorSetDesc &desc) : device(device) {
        uint32_t index = 0;
        uint32_t images = 0, samplers = 0, buffers = 0;
        bool imageStarted = false, samplerStarted = false;
        for (uint32_t i = 0; i < desc.descriptorRangesCount; i++) {
            const RenderDescriptorRange &r = desc.descriptorRanges[i];
            uint32_t count = r.count;
            if (desc.lastRangeIsBoundless && i + 1 == desc.descriptorRangesCount)
                count = std::max<uint32_t>(count, desc.boundlessRangeSize);
            Range range;
            range.type = r.type;
            range.binding = r.binding;
            range.first = index;
            range.count = count;
            ranges.push_back(range);
            switch (r.type) {
            case RenderDescriptorRangeType::TEXTURE:
            case RenderDescriptorRangeType::READ_WRITE_TEXTURE:
                if (!imageStarted) {
                    imageFirst = index;
                    imageStarted = true;
                }
                images = index + count - imageFirst;
                break;
            case RenderDescriptorRangeType::SAMPLER:
                if (!samplerStarted) {
                    samplerFirst = index;
                    samplerStarted = true;
                }
                samplers = index + count - samplerFirst;
                break;
            default:
                buffers = index + count;
                break;
            }
            index += count;
        }
        if (images) {
            imageCount = images;
            imageBlock = device->makeBlock(alignUp(images * 32, DK_MEMBLOCK_ALIGNMENT), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "image descriptors");
            if (imageBlock)
                memset(dkMemBlockGetCpuAddr(imageBlock), 0, images * 32);
            // ME3 (2026-12-13, ultimate port 251): the txq table at its full size now (zeros: what a missing entry
            // read as), so no setTexture reallocates it under the command stage's bindTextures.
            imageSizes.resize(images);
        }
        if (samplers) {
            samplerCount = samplers;
            samplerBlock = device->makeBlock(alignUp(samplers * 32, DK_MEMBLOCK_ALIGNMENT), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "sampler descriptors");
            if (samplerBlock)
                memset(dkMemBlockGetCpuAddr(samplerBlock), 0, samplers * 32);
        }
        this->buffers.resize(buffers ? index : 0);
    }

    Deko3DDescriptorSet::~Deko3DDescriptorSet() {
        Deko3DBeforeDestroy(3);  // ME3 (2026-12-13, ultimate port 251): the command stage drained first
        if (imageBlock)
            device->retire({}, imageBlock);
        if (samplerBlock)
            device->retire({}, samplerBlock);
    }

    const Deko3DDescriptorSet::Range *Deko3DDescriptorSet::rangeOf(uint32_t descriptorIndex) const {
        for (const Range &r : ranges) {
            if (descriptorIndex >= r.first && descriptorIndex < r.first + r.count)
                return &r;
        }
        return nullptr;
    }

    void Deko3DDescriptorSet::setBuffer(uint32_t descriptorIndex, const RenderBuffer *buffer, uint64_t bufferSize, const RenderBufferStructuredView *structuredView, const RenderBufferFormattedView *) {
        if (descriptorIndex >= buffers.size())
            return;
        const Deko3DBuffer *b = static_cast<const Deko3DBuffer *>(buffer);
        DkBufExtents &e = buffers[descriptorIndex];
        if (b == nullptr || b->block == nullptr) {
            e = {};
            return;
        }
        uint64_t offset = 0;
        if (structuredView != nullptr)
            offset = uint64_t(structuredView->firstElement) * structuredView->structureByteStride;
        e.addr = b->gpu + offset;
        uint64_t size = bufferSize ? bufferSize : (b->desc.size - offset);
        const Range *r = rangeOf(descriptorIndex);
        if (r && (r->type == RenderDescriptorRangeType::CONSTANT_BUFFER || r->type == RenderDescriptorRangeType::CONSTANT_BUFFER_DYNAMIC))
            size = std::min<uint64_t>(size, DK_UNIFORM_BUF_MAX_SIZE);
        e.size = uint32_t(std::min<uint64_t>(size, 0xFFFFFFFFull));
    }

    // ME3 (2026-12-13, ultimate port 251; banjo-nx 2026-11-21): Deko3DSetImageTrackHook's hook and the destructors' hook
    // (plume_deko3d.h), set by Renut's command stage (banjo_renut_record.cpp) when it starts.
    static Deko3DImageTrackHook g_deko3dImageTrackHook = nullptr;
    void (*g_deko3dBeforeDestroyHook)(int) = nullptr;

    void Deko3DDescriptorSet::setTexture(uint32_t descriptorIndex, const RenderTexture *texture, RenderTextureLayout, const RenderTextureView *textureView) {
        if (!imageBlock || descriptorIndex < imageFirst || descriptorIndex - imageFirst >= imageCount)
            return;
        DkImageDescriptor *d = static_cast<DkImageDescriptor *>(dkMemBlockGetCpuAddr(imageBlock)) + (descriptorIndex - imageFirst);
        const Deko3DTexture *t = static_cast<const Deko3DTexture *>(texture);
        if (t == nullptr || !t->valid) {
            memset(d, 0, sizeof(*d));
        }
        else {
            const Range *r = rangeOf(descriptorIndex);
            const bool loadStore = r && r->type == RenderDescriptorRangeType::READ_WRITE_TEXTURE;
            DkImageView view = textureView ? static_cast<const Deko3DTextureView *>(textureView)->view : t->defaultView();
            // Written into a local copy first: the GPU may read the descriptor block (other slots) while the CPU
            // writes it, so a slot is written whole, with one copy.
            DkImageDescriptor local;
            dkImageDescriptorInitialize(&local, &view, loadStore, false);
            memcpy(d, &local, sizeof(local));
            // banjo-nx (2026-10-19, GPU, txq): the size a texture query of this view returns at level 0: the image's
            // size at the view's first level; the depth of a 3D image there, else the view's layers (all from its first
            // when it names no count). tools/deko3d_glsl_opt.py's txq verify (constant 908 = 2) checks it on the GPU.
            const uint32_t id = descriptorIndex - imageFirst;
            const uint32_t m = view.mipLevelOffset;
            const uint32_t w = std::max(1u, t->desc.width >> m), h = std::max(1u, t->desc.height >> m);
            const DkImageType type = view.type != DkImageType_None ? view.type : t->type;
            uint32_t z;
            if (type == DkImageType_3D)
                z = std::max(1u, t->desc.depth >> m);
            else
                z = view.layerCount ? view.layerCount
                                    : (t->desc.arraySize > view.layerOffset ? t->desc.arraySize - view.layerOffset : 1u);
            // ME3 (2026-12-13, ultimate port 251; banjo-nx 2026-11-21, the core-3 command stage): the table's update
            // through the hook when it takes it (in stream order with the draws recorded so far), else now.
            const Deko3DImageTrack track{this, id, {w, h, z}, true};
            if (!g_deko3dImageTrackHook || !g_deko3dImageTrackHook(track))
                Deko3DApplyImageTrack(track);
        }
        g_deko3dStats.descriptorWrites++;
        device->descriptorEpoch.fetch_add(1, std::memory_order_release);
    }

    // ME3 (2026-12-13, ultimate port 251): plume_deko3d.h.
    void Deko3DSetImageTrackHook(Deko3DImageTrackHook hook) { g_deko3dImageTrackHook = hook; }
    void Deko3DApplyImageTrack(const Deko3DImageTrack &track) {
        Deko3DDescriptorSet *set = track.set;
        if (!set || !track.sized)
            return;
        if (set->imageSizes.size() <= track.id)  // (not for a set made with its images: sized then)
            set->imageSizes.resize(track.id + 1);
        set->imageSizes[track.id] = {track.size[0], track.size[1], track.size[2]};
    }

    void Deko3DDescriptorSet::setSampler(uint32_t descriptorIndex, const RenderSampler *sampler) {
        if (!samplerBlock || descriptorIndex < samplerFirst || descriptorIndex - samplerFirst >= samplerCount)
            return;
        DkSamplerDescriptor *d = static_cast<DkSamplerDescriptor *>(dkMemBlockGetCpuAddr(samplerBlock)) + (descriptorIndex - samplerFirst);
        if (sampler == nullptr)
            memset(d, 0, sizeof(*d));
        else
            memcpy(d, &static_cast<const Deko3DSampler *>(sampler)->descriptor, sizeof(*d));
        g_deko3dStats.descriptorWrites++;
        device->descriptorEpoch.fetch_add(1, std::memory_order_release);
    }

    void Deko3DDescriptorSet::setAccelerationStructure(uint32_t, const RenderAccelerationStructure *) {}

    // ---- Deko3DQueryPool

    Deko3DQueryPool::Deko3DQueryPool(Deko3DDevice *device, uint32_t count) : device(device) {
        results.resize(count);
        // A counter report is 16 bytes: the counter, then the GPU timestamp.
        block = device->makeBlock(alignUp(std::max<uint32_t>(count, 1) * 16, DK_MEMBLOCK_ALIGNMENT), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "query pool");
        if (block)
            memset(dkMemBlockGetCpuAddr(block), 0, count * 16);
    }

    Deko3DQueryPool::~Deko3DQueryPool() {
        Deko3DBeforeDestroy(4);  // ME3 (2026-12-13, ultimate port 251): the command stage drained first
        if (block)
            device->retire({}, block);
    }

    void Deko3DQueryPool::queryResults() { queryResults(uint32_t(results.size())); }

    bool Deko3DQueryPool::queryResults(uint32_t count) {
        count = std::min<uint32_t>(count, uint32_t(results.size()));
        if (!block)
            return true;
        const volatile uint64_t *reports = static_cast<const volatile uint64_t *>(dkMemBlockGetCpuAddr(block));
        for (uint32_t i = 0; i < count; i++)
            results[i] = dkTimestampToNs(reports[i * 2 + 1]);
        return true;
    }

    // ---- Deko3DOcclusionQueryPool (ME2, 2026-10-27)

    Deko3DOcclusionQueryPool::Deko3DOcclusionQueryPool(Deko3DDevice *device, uint32_t queryCount) : device(device) {
        block = device->makeBlock(alignUp(std::max<uint32_t>(queryCount, 1) * 32, DK_MEMBLOCK_ALIGNMENT), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "occlusion queries");
        if (block) {
            memset(dkMemBlockGetCpuAddr(block), 0, size_t(queryCount) * 32);
            count = queryCount;
        }
    }

    Deko3DOcclusionQueryPool::~Deko3DOcclusionQueryPool() {
        Deko3DBeforeDestroy(4);  // ME3 (2026-12-13, ultimate port 251): the command stage drained first
        if (block)
            device->retire({}, block);
    }

    bool Deko3DOcclusionQueryPool::occlusionResults(uint32_t first, uint32_t queryCount, uint64_t *samples) {
        if (!block || queryCount == 0 || first + queryCount > count)
            return false;
        const volatile uint64_t *reports = static_cast<const volatile uint64_t *>(dkMemBlockGetCpuAddr(block)) + size_t(first) * 4;
        for (uint32_t i = 0; i < queryCount; i++) {
            const volatile uint64_t *q = reports + size_t(i) * 4;
            if (q[1] == 0 || q[3] == 0)
                return false;
            const uint64_t begin = q[0], end = q[2];
            samples[i] = end >= begin ? end - begin : 0;
        }
        return true;
    }

    // Bounded ME2 wall diagnostic: copy the original reports without submitting,
    // waiting, clearing or changing query acceptance. Called only for a deko pool.
    bool Deko3DOcclusionSnapshot(const RenderQueryPool *queryPool, uint32_t index, uint64_t (&words)[4]) {
        const auto *pool = static_cast<const Deko3DOcclusionQueryPool *>(queryPool);
        if (!pool || !pool->block || index >= pool->count)
            return false;
        const volatile uint64_t *q = static_cast<const volatile uint64_t *>(dkMemBlockGetCpuAddr(pool->block)) + size_t(index) * 4;
        for (unsigned i = 0; i < 4; ++i)
            words[i] = q[i];
        return true;
    }

    void Deko3DOcclusionQueryPool::resetOcclusion(uint32_t first, uint32_t queryCount) {
        if (block && queryCount > 0 && first + queryCount <= count)
            memset(static_cast<uint8_t *>(dkMemBlockGetCpuAddr(block)) + size_t(first) * 32, 0, size_t(queryCount) * 32);
    }

    // ---- Deko3DDevice

    static void debugCallback(void *, const char *context, DkResult result, const char *message) {
        logf("deko3d says (%s, result %d): %s", context ? context : "", int(result), message ? message : "");
    }

    Deko3DDevice::Deko3DDevice() {}

    static void *compileThreadEntry(void *arg) {
        static_cast<Deko3DDevice *>(arg)->compileWorker();
        return nullptr;
    }

    bool Deko3DDevice::initialize() {
        {
            uint64_t heapFree = 0, processFree = 0;
            memoryFigures(heapFree, processFree);
            logf("device: creating (heap %" PRIu64 " MB free, process %" PRIu64 " MB unused)", heapFree >> 20, processFree >> 20);
        }
        RexSwitchNvRetryLogHook = [](const char *line) { logf("%s", line); };  // port 282 (blur-nx, 2026-11-23)
        DkDeviceMaker dm;
        dkDeviceMakerDefaults(&dm);
        dm.cbDebug = debugCallback;
        // Upper-left origin and depth from 0 to 1 (Vulkan's, D3D's); with the upper-left origin deko3d 0.5.0 maps clip
        // space y = +1 to the top row, D3D's convention: the deko3d shaders are compiled without -fvk-invert-y.
        dm.flags = DkDeviceFlags_OriginUpperLeft | DkDeviceFlags_DepthZeroToOne;
        dk = dkDeviceCreate(&dm);
        if (!dk) {
            logf("dkDeviceCreate failed");
            return false;
        }
        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, dk);
        // Zcull off unless Deko3DOptions::zcull (SwitchWakerHD: with it deko3d dropped depth-biased decals in whole 4x8
        // tiles).
        qm.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_MediumPrio |
                   (g_deko3dOptions.zcull ? 0u : uint32_t(DkQueueFlags_DisableZcull));
        qm.commandMemorySize = 1u << 20;
        qm.flushThreshold = qm.commandMemorySize / 8;
        // Scratch (local) memory per warp: Renut's biggest vertex shaders need 32 KB (uam's DKSH headers; 81 of the 4,881
        // need some), variants maybe more. ME2 (2026-11-12, backported from the Dunwall port): 128 KB a warp (about
        // 16 MB for the GPU's warps): with COLOR0-5 the host geometry shader rectangle_list_gs needs 70656 bytes and was
        // not loaded at 64 KB (its draws then failed to get a pipeline).
        // Ultimate base port 558: Deko3DOptions::warpScratchKB (banjo_deko3d_warp_scratch_kb; 128 as before).
        qm.perWarpScratchMemorySize = std::min<uint32_t>(std::max<uint32_t>(g_deko3dOptions.warpScratchKB, 32u), 1024u) << 10;
        perWarpScratch = qm.perWarpScratchMemorySize;
        queue = dkQueueCreate(&qm);
        if (!queue) {
            logf("dkQueueCreate failed");
            return false;
        }
        pushBlock = makeBlock(DK_MEMBLOCK_ALIGNMENT, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "push constants");
        if (!pushBlock)
            return false;
        memset(dkMemBlockGetCpuAddr(pushBlock), 0, DK_MEMBLOCK_ALIGNMENT);
        pushAddr = dkMemBlockGetGpuAddr(pushBlock);
        texSizeBlock = makeBlock(DK_MEMBLOCK_ALIGNMENT, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "texture sizes");
        if (!texSizeBlock)
            return false;
        memset(dkMemBlockGetCpuAddr(texSizeBlock), 0, DK_MEMBLOCK_ALIGNMENT);
        texSizeAddr = dkMemBlockGetGpuAddr(texSizeBlock);
        zeroBlock = makeBlock(ZeroSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "zero vertex buffer");
        if (!zeroBlock)
            return false;
        memset(dkMemBlockGetCpuAddr(zeroBlock), 0, ZeroSize);
        zeroAddr = dkMemBlockGetGpuAddr(zeroBlock);

        capabilities.geometryShader = true;
        capabilities.descriptorIndexing = true;
        capabilities.scalarBlockLayout = false;
        capabilities.bufferDeviceAddress = true;
        capabilities.samplerMirrorClampToEdge = true;
        capabilities.maxTextureSize = 16384;
        capabilities.triangleFan = true;
        capabilities.dynamicDepthBias = true;
        capabilities.uma = true;
        capabilities.queryPools = true;
        capabilities.resolveRegion = false;
        description.name = "deko3d (Tegra X1, Maxwell GM20B)";
        description.type = RenderDeviceType::INTEGRATED;
        description.vendor = RenderDeviceVendor::NVIDIA;
        description.driverVersion = 0x000500;

        // The uam worker: one thread (uam is not reentrant), 8 MB of stack (Mesa's parser and nv50_ir recurse deeply).
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u << 20);
        pthread_t thread;
        if (pthread_create(&thread, &attr, compileThreadEntry, this) != 0) {
            logf("the shader compile thread did not start");
            pthread_attr_destroy(&attr);
            return false;
        }
        pthread_attr_destroy(&attr);
        pthread_detach(thread);
        logf("device ready: queue with zcull %s, depth targets %scompressed, vertex shader outputs %s, 1 MB of queue "
             "command memory; uam compile thread started", g_deko3dOptions.zcull ? "on" : "off",
             g_deko3dOptions.depthCompression ? "" : "not ", g_deko3dOptions.vsOutputs ? "pruned per pipeline" : "all written");
        return true;
    }

    Deko3DDevice::~Deko3DDevice() {
        if (queue)
            dkQueueWaitIdle(queue);
        {
            std::lock_guard<std::mutex> lock(compileMutex);
            compileStop = true;
        }
        compileWake.notify_all();
        {
            std::unique_lock<std::mutex> lock(compileMutex);
            compileDone.wait_for(lock, std::chrono::seconds(2), [this] { return !compilerReady; });
        }
        collectRetired();
        for (Retired &r : retired) {
            if (r.block)
                destroyBlock(r.block);
        }
        retired.clear();
        for (auto &c : chunks)
            destroyBlock(c.block);
        for (auto &c : codeBlocks)
            destroyBlock(c.first);
        if (pushBlock)
            destroyBlock(pushBlock);
        if (zeroBlock)
            destroyBlock(zeroBlock);
        if (queue)
            dkQueueDestroy(queue);
        if (dk)
            dkDeviceDestroy(dk);
    }

    DkMemBlock Deko3DDevice::makeBlock(uint32_t size, uint32_t flags, const char *what, bool allowFailure) {
        DkMemBlockMaker m;
        dkMemBlockMakerDefaults(&m, dk, alignUp(size, DK_MEMBLOCK_ALIGNMENT));
        m.flags = flags;
        // deko3d takes the block's memory from the heap (aligned_alloc) and aborts the process when a creation fails:
        // big ones, and every 64 MB of them, are logged with the heap's free bytes.
        static std::atomic<uint64_t> total{0};
        static std::atomic<uint32_t> logged{0};
        const uint64_t before = total.fetch_add(m.size);
        // banjo-nx (2026-10-19, render-thread proposal 18): 24 lines, not 96 (each walks the heap and writes the SD card,
        // on the thread making the block: the render thread for the upload ring's chunks).
        if ((size >= (8u << 20) || (before >> 26) != ((before + m.size) >> 26)) && logged.fetch_add(1) < 24) {
            uint64_t heapFree = 0, processFree = 0;
            memoryFigures(heapFree, processFree);
            logf("memory block: %s, %u KiB (deko3d blocks %" PRIu64 " MB in all; heap %" PRIu64 " MB free, process %" PRIu64 " MB unused)",
                 what, size >> 10, (before + m.size) >> 20, heapFree >> 20, processFree >> 20);
        }
#if defined(PLUME_DEKO3D_GUARDS)
        // The block's storage with guard bytes after it (deko3d takes storage given to it as it is).
        uint8_t *storage = static_cast<uint8_t *>(memalign(DK_MEMBLOCK_ALIGNMENT, m.size + GuardBytes));
        if (!storage && allowFailure) {
            logf("memory block: %s, %u KiB: no contiguous heap storage", what, size >> 10);
            return nullptr;
        }
        if (storage) {
            memset(storage + m.size, GuardByte, GuardBytes);
            m.storage = storage;
        }
        DkMemBlock block = dkMemBlockCreate(&m);
        if (storage && block) {
            std::lock_guard<std::mutex> lock(guardMutex);
            guarded.push_back({block, storage, m.size, what});
        }
        else if (storage)
            free(storage);
        return block;
#else
        void *storage = arenaTake(m.size);
        const bool fromArena = storage != nullptr;
        // dkMemBlockCreate aborts on a failed internal allocation. Images can fail through plume's existing
        // null-resource path instead. Own fallback storage so a fragmented heap is never passed to that allocator.
        if (!storage && allowFailure) {
            storage = memalign(DK_MEMBLOCK_ALIGNMENT, m.size);
            if (!storage) {
                logf("memory block: %s, %u KiB: no contiguous heap storage", what, size >> 10);
                return nullptr;
            }
        }
        if (storage) {
            m.storage = storage;
            // Dunwall (2026-11-12, the GPU timeout 0xD5C at level loads): storage the caller gives deko3d is
            // recycled memory (an arena range or a heap block another block or the game used). Its CPU cache lines
            // may still be dirty: written back later, they land over what the GPU keeps in the new block (command
            // memory, descriptors, index data, images). Cleaned and invalidated now, before deko3d maps it. With the
            // arena off (deko3d's own storage) the crash did not happen. Off: g_deko3dFlushStorage = false.
            if (g_deko3dFlushStorage.load(std::memory_order_relaxed))
                armDCacheFlush(storage, m.size);
        }
        DkMemBlock block = dkMemBlockCreate(&m);
        if (block)
            noteBlockEvent(block, what, false,
                           fromArena ? int64_t(static_cast<uint8_t *>(storage) - arena.base) : -1,
                           submitSerial.load(std::memory_order_relaxed), completedSerial.load(std::memory_order_relaxed));
        if (fromArena)
            arenaGive(block, storage, m.size);
        else if (storage) {
            if (block) {
                std::lock_guard<std::mutex> lock(arena.mutex);
                arena.heapBlocks[block] = storage;
                g_rex_gpu_heap_block_bytes.fetch_add(m.size, std::memory_order_relaxed);
            }
            else
                free(storage);
        }
        return block;
#endif
    }

    uint64_t Deko3DDevice::arenaLargestFree() {
        std::lock_guard<std::mutex> lock(arena.mutex);
        if (!arena.base)
            return UINT64_MAX; // no arena: the heap is the only limit
        uint64_t largest = 0;
        for (const auto &range : arena.free)
            largest = std::max(largest, range.second);
        return largest;
    }

    uint64_t Deko3DDevice::imageChunkFree(uint32_t minimumRange) {
        std::lock_guard<std::mutex> lock(heapMutex);
        uint64_t free = 0;
        for (const Chunk &c : chunks)
            for (const auto &range : c.freeList)
                if (range.second >= minimumRange)
                    free += range.second;
        return free;
    }

    void Deko3DDevice::memoryBudget(uint64_t &used, uint64_t &budget) {
        const Deko3DStats &st = GetDeko3DStats();
        used = st.imageBytes + st.bufferBytes + st.codeBytes + st.commandBytes;
        // The reserved arena is already part of malloc's used bytes, but only deko3d can use its free ranges.
        // Bound growth by its largest range, so cold textures go before a large allocation spills into the heap.
        // Do not walk newlib's fragmented heap on this periodic renderer path (100,000+ chunks in the crash logs).
        uint64_t headroom = arenaLargestFree();
        if (headroom == UINT64_MAX) {
            uint64_t processFree = 0;
            memoryFigures(headroom, processFree); // only when the initial arena could not be reserved
        }
        if (g_deko3dBudgetChunkFree.load(std::memory_order_relaxed)) {
            // ME2 (2026-10-31, plume_deko3d.h): the chunks' free ranges are where most new textures go; the arena
            // only above the floor the other blocks need.
            const uint64_t floor = g_deko3dBudgetArenaFloor.load(std::memory_order_relaxed);
            headroom = (headroom > floor ? headroom - floor : 0) + imageChunkFree(256u << 10);
        }
        budget = used + headroom;
        if (!budget)
            budget = 1; // zero means "unknown" to the eviction rules, not "exhausted"
    }

    // ME2 (2026-10-27): the block arena (plume_deko3d.h, BlockArena). Its size: what the heap has free when the first
    // block is made, less what the rest of the game takes from it at its peak (console: ~1,700 MB besides deko3d's
    // blocks at 2,600 MB in use), at most 1 GB; none below 256 MB. Blocks then come from a region that never
    // fragments with the game's small allocations.
    static constexpr uint64_t ArenaMax = 1024ull << 20;
    static constexpr uint64_t ArenaMin = 256ull << 20;
    static constexpr uint64_t ArenaLeave = 1700ull << 20;

    void *Deko3DDevice::arenaTake(uint32_t size) {
        std::lock_guard<std::mutex> lock(arena.mutex);
        if (!arena.tried) {
            arena.tried = true;
            uint64_t heapFree = 0, processFree = 0;
            memoryFigures(heapFree, processFree);
            // ME2 (2026-11-06, me2_deko3d_arena_max_mb): at most g_deko3dArenaMax (ArenaMax by default). The busiest
            // sessions of 2026-11-06 used 589-749 MB of it while the guest side of the same heap ran dry at a level load.
            const uint64_t arenaMax = std::min(ArenaMax, g_deko3dArenaMax.load(std::memory_order_relaxed));
            uint64_t want = heapFree > ArenaLeave ? std::min(heapFree - ArenaLeave, arenaMax) : 0;
            want &= ~((64ull << 20) - 1);
            if (want >= ArenaMin)
                arena.base = static_cast<uint8_t *>(memalign(DK_MEMBLOCK_ALIGNMENT, size_t(want)));
            if (arena.base) {
                arena.size = want;
                arena.free[0] = want;
                g_rex_gpu_arena_bytes.store(want, std::memory_order_relaxed);
            }
            logf("block arena: %" PRIu64 " MB %s (heap %" PRIu64 " MB free before it, process %" PRIu64 " MB unused)",
                 want >> 20, arena.base ? "reserved" : "NOT reserved: blocks from the heap", heapFree >> 20,
                 processFree >> 20);
        }
        if (!arena.base)
            return nullptr;
        arenaReleaseQuarantineLocked(false);  // Dunwall (2026-11-13): ranges whose quarantine is over
        // Best fit: the smallest free range that holds it, so the big ranges stay whole for the 64 MB chunks.
        auto best = arena.free.end();
        for (auto it = arena.free.begin(); it != arena.free.end(); ++it) {
            if (it->second >= size && (best == arena.free.end() || it->second < best->second)) {
                best = it;
                if (it->second == size)
                    break;
            }
        }
        if (best == arena.free.end()) {
            if (arena.fallbacks++ < 8)
                logf("block arena: %u KiB do not fit (%" PRIu64 " of %" PRIu64 " MB used, %zu free ranges): from the heap",
                     size >> 10, arena.used >> 20, arena.size >> 20, arena.free.size());
            return nullptr;
        }
        const uint64_t offset = best->first, left = best->second - size;
        arena.free.erase(best);
        if (left)
            arena.free[offset + size] = left;
        arena.used += size;
        g_rex_gpu_arena_used.store(arena.used, std::memory_order_relaxed);
        if (arena.used > arena.peak) {
            const bool report = (arena.used >> 26) != (arena.peak >> 26);
            arena.peak = arena.used;
            if (report)
                logf("block arena: %" PRIu64 " of %" PRIu64 " MB used (new peak)", arena.used >> 20, arena.size >> 20);
        }
        return arena.base + offset;
    }

    // Dunwall (2026-11-13, g_deko3dArenaQuarantineMs): destroyed blocks' ranges back into `free` once they have waited
    // long enough (all: every one). arena.mutex held.
    void Deko3DDevice::arenaReleaseQuarantineLocked(bool all) {
        if (arena.quarantine.empty())
            return;
        const uint64_t now = armGetSystemTick();
        const uint64_t wait = armNsToTicks(uint64_t(g_deko3dArenaQuarantineMs.load(std::memory_order_relaxed)) * 1000000ull);
        size_t kept = 0;
        for (size_t i = 0; i < arena.quarantine.size(); i++) {
            const auto q = arena.quarantine[i];
            if (all || now - std::get<2>(q) >= wait) {
                arena.quarantineBytes -= std::get<1>(q);
                arenaFreeRangeLocked(std::get<0>(q), std::get<1>(q));
            }
            else
                arena.quarantine[kept++] = q;
        }
        arena.quarantine.resize(kept);
    }

    void Deko3DDevice::arenaGive(DkMemBlock block, void *storage, uint32_t size) {
        std::lock_guard<std::mutex> lock(arena.mutex);
        const uint64_t offset = uint64_t(static_cast<uint8_t *>(storage) - arena.base);
        if (block) {
            arena.blocks[block] = {offset, size};
            return;
        }
        // The block was not made: its range goes back.
        arenaFreeRangeLocked(offset, size);
    }

    bool Deko3DDevice::arenaDetach(DkMemBlock block, uint64_t &start, uint64_t &length) {
        std::lock_guard<std::mutex> lock(arena.mutex);
        auto it = arena.blocks.find(block);
        if (it == arena.blocks.end())
            return false;
        start = it->second.first;
        length = it->second.second;
        arena.blocks.erase(it);
        return true;
    }

    void Deko3DDevice::arenaFreeRange(uint64_t start, uint64_t length) {
        std::lock_guard<std::mutex> lock(arena.mutex);
        arenaFreeRangeLocked(start, length);
    }

    // The range back into `free`, merged with its neighbours (arena.mutex held).
    void Deko3DDevice::arenaFreeRangeLocked(uint64_t start, uint64_t length) {
        arena.used -= length;
        g_rex_gpu_arena_used.store(arena.used, std::memory_order_relaxed);
        auto next = arena.free.lower_bound(start);
        if (next != arena.free.end() && next->first == start + length) {
            length += next->second;
            next = arena.free.erase(next);
        }
        if (next != arena.free.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == start) {
                start = prev->first;
                length += prev->second;
                arena.free.erase(prev);
            }
        }
        arena.free[start] = length;
    }

    // 2026-10-27: the block's storage record is taken BEFORE dkMemBlockDestroy and the storage freed after it. Looking
    // the block up after the destroy (as before) raced with another thread's dkMemBlockCreate, which may get the same
    // DkMemBlock address: the lookup then found the NEW block's record and freed its storage while the GPU used it
    // (suspected cause of the Ryujinx crash in Omega: dk::detail::Queue::flush -> RaiseError on the render thread).
    void Deko3DDevice::destroyBlock(DkMemBlock block) {
        if (!block)
            return;
#if !defined(PLUME_DEKO3D_GUARDS)
        uint64_t start = 0, length = 0;
        const bool inArena = arenaDetach(block, start, length);
        void *heapStorage = nullptr;
        {
            std::lock_guard<std::mutex> lock(arena.mutex);
            auto it = arena.heapBlocks.find(block);
            if (it != arena.heapBlocks.end()) {
                heapStorage = it->second;
                arena.heapBlocks.erase(it);
                g_rex_gpu_heap_block_bytes.fetch_sub(dkMemBlockGetSize(block), std::memory_order_relaxed);
            }
        }
        noteBlockEvent(block, nullptr, true, inArena ? int64_t(start) : -1, submitSerial.load(std::memory_order_relaxed),
                       completedSerial.load(std::memory_order_relaxed));
        dkMemBlockDestroy(block);
        if (inArena) {
            // After the destroy: deko3d has unmapped the storage. Dunwall (2026-11-13): with
            // g_deko3dArenaQuarantineMs, the range waits that long before a new block can get it.
            const uint32_t ms = g_deko3dArenaQuarantineMs.load(std::memory_order_relaxed);
            if (ms) {
                std::lock_guard<std::mutex> lock(arena.mutex);
                if (arena.quarantined == 0)
                    logf("block arena: destroyed blocks' ranges wait %u ms before reuse (dh_deko3d_arena_quarantine_ms)", ms);
                arena.quarantine.emplace_back(start, length, armGetSystemTick());
                arena.quarantineBytes += length;
                arena.quarantined++;
            }
            else
                arenaFreeRange(start, length);
        }
        free(heapStorage);
#else
        uint8_t *storage = nullptr;
        {
            std::lock_guard<std::mutex> lock(guardMutex);
            for (size_t i = 0; i < guarded.size(); i++) {
                if (guarded[i].block == block) {
                    storage = guarded[i].storage;
                    guarded[i] = guarded.back();
                    guarded.pop_back();
                    break;
                }
            }
        }
        dkMemBlockDestroy(block);
        free(storage);
#endif
    }

    void Deko3DDevice::checkGuards() {
#if defined(PLUME_DEKO3D_GUARDS)
        std::lock_guard<std::mutex> lock(guardMutex);
        for (GuardedBlock &g : guarded) {
            const uint8_t *guard = g.storage + g.size;
            for (uint32_t i = 0; i < GuardBytes; i++) {
                if (guard[i] != GuardByte) {
                    uint32_t last = i;
                    for (uint32_t j = i; j < GuardBytes; j++)
                        if (guard[j] != GuardByte)
                            last = j;
                    uint32_t word = 0;
                    memcpy(&word, guard + (i & ~3u), 4);
                    logf("GUARD: written past the end of %s (%u bytes at GPU 0x%" PRIx64 "): guard bytes %u..%u changed "
                         "(first word 0x%08X)", g.what, g.size, dkMemBlockGetGpuAddr(g.block), i, last, word);
                    memset(const_cast<uint8_t *>(guard), GuardByte, GuardBytes);
                    break;
                }
            }
        }
#endif
    }

    bool Deko3DDevice::findBuffer(DkGpuAddr address, DkGpuAddr &base, uint32_t &size, const uint8_t *&cpu) {
        std::lock_guard<std::mutex> lock(bufferMutex);
        auto it = bufferRanges.upper_bound(address);
        if (it == bufferRanges.begin())
            return false;
        --it;
        if (address >= it->first + it->second.first)
            return false;
        base = it->first;
        size = it->second.first;
        cpu = it->second.second;
        return true;
    }

    // Image heap: up to 64 MB chunks (bigger for a bigger image), first fit.
    static constexpr uint32_t ImageChunkSize = 64u << 20;
    static constexpr uint32_t RenderChunkSize = 32u << 20;  // Dunwall (2026-11-13): render-target chunks

    static void chunkFree(Deko3DDevice::Chunk &c, uint32_t offset, uint32_t size) {
        auto it = std::lower_bound(c.freeList.begin(), c.freeList.end(), std::make_pair(offset, 0u));
        it = c.freeList.insert(it, {offset, size});
        if (it + 1 != c.freeList.end() && it->first + it->second == (it + 1)->first) {
            it->second += (it + 1)->second;
            c.freeList.erase(it + 1);
        }
        if (it != c.freeList.begin() && (it - 1)->first + (it - 1)->second == it->first) {
            (it - 1)->second += it->second;
            c.freeList.erase(it);
        }
    }

    void Deko3DDevice::describeImageHeapAddress(const char *label, uint64_t address) {
        std::unique_lock<std::mutex> heap(heapMutex, std::try_to_lock);
        if (!heap.owns_lock()) {
            logf("breadcrumbs: %s: the image heap lock is held (not checked)", label);
            return;
        }
        for (size_t k = 0; k < chunks.size(); k++) {
            const Chunk &c = chunks[k];
            if (!c.block)
                continue;
            const uint64_t base = dkMemBlockGetGpuAddr(c.block);
            if (address < base || address >= base + c.size)
                continue;
            const uint32_t offset = uint32_t(address - base);
            for (const auto &f : c.freeList) {
                if (offset >= f.first && offset < f.first + f.second) {
                    logf("breadcrumbs: %s: FREE memory of image heap chunk %zu (offset 0x%X, in a free range at 0x%X of "
                         "%u KiB)", label, k, offset, f.first, f.second >> 10);
                    return;
                }
            }
            std::unique_lock<std::mutex> ret(retireMutex, std::try_to_lock);
            if (ret.owns_lock()) {
                for (const Retired &r : retired) {
                    if (r.image.chunk == int32_t(k) && offset >= r.image.offset && offset < r.image.offset + r.image.size) {
                        logf("breadcrumbs: %s: RETIRED image memory of chunk %zu (offset 0x%X; freed once serial %llu "
                             "completes, completed %llu)", label, k, offset, (unsigned long long)r.serial,
                             (unsigned long long)completedSerial.load());
                        return;
                    }
                }
            }
            logf("breadcrumbs: %s: allocated memory of image heap chunk %zu (offset 0x%X)", label, k, offset);
            return;
        }
    }

    bool Deko3DDevice::imageAlloc(uint32_t size, uint32_t alignment, Deko3DImageAlloc &out, bool render) {
        if (size > UINT32_MAX - 255u)
            return false;
        size = alignUp(size, 256);
        alignment = std::max<uint32_t>(alignment, 256);
        collectRetired();
        std::lock_guard<std::mutex> lock(heapMutex);
        for (int pass = 0; pass < 2; pass++) {
            for (size_t ci = 0; ci < chunks.size(); ci++) {
                Chunk &c = chunks[ci];
                if (c.render != render)
                    continue;  // Dunwall (2026-11-13): render targets and textures in separate chunks
                for (size_t i = 0; i < c.freeList.size(); i++) {
                    const auto [off, len] = c.freeList[i];
                    const uint32_t at = alignUp(off, alignment);
                    if (at - off + uint64_t(size) > len)
                        continue;
                    c.freeList.erase(c.freeList.begin() + long(i));
                    if (at > off)
                        chunkFree(c, off, at - off);
                    if (at + size < off + len)
                        chunkFree(c, at + size, off + len - at - size);
                    out.block = c.block;
                    out.offset = at;
                    out.size = size;
                    out.chunk = int32_t(ci);
                    return true;
                }
            }
            if (pass == 0) {
                const uint64_t minimum = alignUp64(uint64_t(size) + alignment, DK_MEMBLOCK_ALIGNMENT);
                if (minimum > UINT32_MAX)
                    return false;
                // Keep the usual 64 MB chunk while it fits. Near exhaustion, use a smaller arena range rather than
                // fall back to 64 MB from a heap whose free bytes may be scattered across 100,000 small pieces.
                const uint64_t available = arenaLargestFree();
                // Render-target chunks are 32 MB (the targets are ~40 MB in all at the usual scales).
                const uint32_t preferred = uint32_t(std::min<uint64_t>(render ? RenderChunkSize : ImageChunkSize,
                    available >= minimum ? available : 16u << 20));
                const uint32_t chunkSize = std::max(preferred, uint32_t(minimum));
                Chunk c;
                c.block = makeBlock(chunkSize, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image,
                                    render ? "render target heap chunk" : "image heap chunk", true);
                if (!c.block)
                    return false;
                c.size = chunkSize;
                c.render = render;
                c.freeList.push_back({0, chunkSize});
                chunks.push_back(std::move(c));
                logf("image heap: chunk %zu of %u MiB (%s)", chunks.size(), chunkSize >> 20,
                     render ? "render targets" : "textures");
            }
        }
        return false;
    }

    void Deko3DDevice::retire(const Deko3DImageAlloc &image, DkMemBlock block) {
        std::lock_guard<std::mutex> lock(retireMutex);
        retired.push_back({submitSerial.load(std::memory_order_acquire), image, block});
    }

    // ME3 (2026-12-13, port 397; fable2-nx 2026-11-17, Deko3DSetImagePoolMb).
    bool Deko3DDevice::takePooledImage(const uint64_t key[3], Deko3DImageAlloc &alloc, DkImage &image) {
        // ME3 (2026-12-13, port 451): no lock, no scan while no pooled image is ready (poolReadyCount mirrors
        // poolReady.size(), written under retireMutex); a miss counted as before.
        if (poolReadyCount.load(std::memory_order_acquire) == 0) {
            poolMissesUnlocked.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::lock_guard<std::mutex> lock(retireMutex);
        for (size_t i = poolReady.size(); i-- > 0;) {
            PooledImage &p = poolReady[i];
            if (p.key[0] == key[0] && p.key[1] == key[1] && p.key[2] == key[2]) {
                alloc = p.alloc;
                image = p.image;
                poolReadyBytes -= p.alloc.size;
                poolReady.erase(poolReady.begin() + long(i));
                poolReadyCount.store(poolReady.size(), std::memory_order_release);  // port 451
                ++poolHits;
                return true;
            }
        }
        ++poolMisses;
        poolMisses += poolMissesUnlocked.exchange(0, std::memory_order_relaxed);  // port 451: the unlocked ones
        if (((poolHits + poolMisses) & 1023) == 0)
            logf("image pool (Deko3DSetImagePoolMb): %llu textures from the pool, %llu made; %zu ready (%llu KB), %zu "
                 "waiting for the GPU", (unsigned long long)poolHits, (unsigned long long)poolMisses, poolReady.size(),
                 (unsigned long long)(poolReadyBytes >> 10), poolPending.size());
        return false;
    }

    void Deko3DDevice::retirePooled(const uint64_t key[3], const Deko3DImageAlloc &alloc, const DkImage &image) {
        std::lock_guard<std::mutex> lock(retireMutex);
        PooledImage p;
        std::memcpy(p.key, key, sizeof(p.key));
        p.serial = submitSerial.load(std::memory_order_acquire);
        p.alloc = alloc;
        p.image = image;
        poolPending.push_back(p);
    }

    void Deko3DDevice::trimPoolLocked(uint64_t max_bytes) {
        size_t drop = 0;  // the oldest first
        while (drop < poolReady.size() && poolReadyBytes > max_bytes) {
            poolReadyBytes -= poolReady[drop].alloc.size;
            retired.push_back({0, poolReady[drop].alloc, nullptr});  // serial 0: freed by the next collectRetired
            ++drop;
        }
        poolReady.erase(poolReady.begin(), poolReady.begin() + long(drop));
        poolReadyCount.store(poolReady.size(), std::memory_order_release);  // port 451
    }

    bool Deko3DDevice::dropImagePool() {
        {
            std::lock_guard<std::mutex> lock(retireMutex);
            if (poolReady.empty())
                return false;
            trimPoolLocked(0);
        }
        collectRetired();
        return true;
    }

    // ME3 (2026-12-13, port 397; the base's banjo-nx rule): the heap's room (what sbrk has not handed out) below 256 MB:
    // the image pool keeps nothing then.
    static bool heapRoomShort() {
        char *brk = static_cast<char *>(sbrk(0));
        const uint64_t room = (brk && fake_heap_end > brk) ? uint64_t(fake_heap_end - brk) : 0;
        return room < (uint64_t(256) << 20);
    }

    void Deko3DDevice::noteSubmission() {
        // A fence per submission serial (16 in a ring): what was retired before a submission is freed once its fence
        // signalled.
        std::lock_guard<std::mutex> lock(retireMutex);
        const uint64_t serial = submitSerial.load(std::memory_order_relaxed);
        DkFence &fence = serialFences[serial % SerialFences];
        if (serialFenceValue[serial % SerialFences] != 0) {
            // The ring wrapped: that older submission must be finished before its fence is reused.
            if (!Me3RingStalls()) {
                dkFenceWait(&fence, -1);
            } else {
                // Port 685 (prototype-nx, 2026-11-28, the GPU-0% freeze): waited 2 s at a time, each timeout logged with the
                // queue's error state, so a GPU that stops leaves a line in the log. It still waits until done.
                for (uint32_t waits = 0; dkFenceWait(&fence, 2'000'000'000ll) != DkResult_Success; ++waits) {
                    if (waits < 8 || (waits % 30) == 0)
                        logf("GPU stall: submission %llu not finished after %u s (queue %s), waiting at the ring of "
                             "submission %llu", (unsigned long long)serialFenceValue[serial % SerialFences],
                             2 * (waits + 1), dkQueueIsInErrorState(queue) ? "IN ERROR" : "not in error",
                             (unsigned long long)serial);
                }
            }
            completedSerial.store(std::max(completedSerial.load(), serialFenceValue[serial % SerialFences]));
        }
        dkQueueSignalFence(queue, &fence, false);
        serialFenceValue[serial % SerialFences] = serial;
        submitSerial.store(serial + 1, std::memory_order_release);
    }

    void Deko3DDevice::collectRetired() {
        std::lock_guard<std::mutex> lock(retireMutex);
        // ME3 (2026-12-13, port 451): the image pool's own lists too. Pooled images go to poolPending, not retired, so
        // with nothing else retired they never became ready (never reused) and were never trimmed to the pool's size.
        if (retired.empty() && poolPending.empty() && poolReady.empty())
            return;
        uint64_t done = completedSerial.load();
        for (uint32_t i = 0; i < SerialFences; i++) {
            if (serialFenceValue[i] > done && dkFenceWait(&serialFences[i], 0) == DkResult_Success)
                done = std::max(done, serialFenceValue[i]);
        }
        completedSerial.store(done);
        // ME3 (2026-12-13, port 397; fable2-nx 2026-11-17, Deko3DSetImagePoolMb): pooled images the GPU has passed
        // become ready; the pool keeps at most its size (and nothing while the heap's room is short), the rest freed
        // below as retired memory.
        if (!poolPending.empty()) {
            size_t still = 0;
            for (size_t i = 0; i < poolPending.size(); i++) {
                if (poolPending[i].serial <= done) {
                    poolReadyBytes += poolPending[i].alloc.size;
                    poolReady.push_back(poolPending[i]);
                } else {
                    poolPending[still++] = poolPending[i];
                }
            }
            poolPending.resize(still);
            poolReadyCount.store(poolReady.size(), std::memory_order_release);  // port 451
        }
        if (!poolReady.empty()) {
            const uint64_t cap = heapRoomShort() ? 0 : uint64_t(g_imagePoolMb.load(std::memory_order_relaxed)) << 20;
            trimPoolLocked(cap);
        }
        size_t kept = 0;
        for (size_t i = 0; i < retired.size(); i++) {
            Retired &r = retired[i];
            // Retired while submission r.serial was being recorded: free once that one has completed.
            if (r.serial <= done) {
                if (r.block)
                    destroyBlock(r.block);
                if (r.image.chunk >= 0) {
                    std::lock_guard<std::mutex> heap(heapMutex);
                    chunkFree(chunks[size_t(r.image.chunk)], r.image.offset, r.image.size);
                }
            }
            else {
                retired[kept++] = r;
            }
        }
        retired.resize(kept);
    }

    // ---- shaders

    static Deko3DShaderUsage parseUsage(const std::string &glsl) {
        Deko3DShaderUsage usage;
        const size_t at = glsl.find("// banjo-dk ");
        if (at == std::string::npos)
            return usage;
        const size_t end = glsl.find('\n', at);
        const std::string line = glsl.substr(at, end == std::string::npos ? std::string::npos : end - at);
        auto field = [&](const char *key) -> std::string {
            const size_t k = line.find(key);
            if (k == std::string::npos)
                return {};
            const size_t v = k + strlen(key);
            const size_t e = line.find(' ', v);
            return line.substr(v, e == std::string::npos ? std::string::npos : e - v);
        };
        usage.uboMask = uint32_t(strtoul(field("ubo=").c_str(), nullptr, 16));
        usage.ssboMask = uint32_t(strtoul(field("ssbo=").c_str(), nullptr, 16));
        usage.textures = field("tex=") == "1";
        usage.txqMask = uint32_t(strtoul(field("txq=").c_str(), nullptr, 16));  // banjo-nx (2026-10-19)
        // texb=k:textureWord:samplerWord,... in binding order
        const std::string texb = field("texb=");
        size_t q = 0;
        while (q < texb.size()) {
            const size_t comma = texb.find(',', q);
            const std::string item = texb.substr(q, comma == std::string::npos ? std::string::npos : comma - q);
            unsigned k = 0, t = 0, s = 0;
            if (sscanf(item.c_str(), "%u:%u:%u", &k, &t, &s) == 3 && k == usage.texBindings.size())
                usage.texBindings.push_back({uint16_t(t), uint16_t(s)});
            if (comma == std::string::npos)
                break;
            q = comma + 1;
        }
        const std::string vin = field("vin=");
        size_t p = 0;
        while (p < vin.size()) {
            const size_t comma = vin.find(',', p);
            usage.vertexInputs.push_back(uint32_t(strtoul(vin.substr(p, comma - p).c_str(), nullptr, 10)));
            if (comma == std::string::npos)
                break;
            p = comma + 1;
        }
        return usage;
    }

    struct SpecDefault {
        uint32_t id;
        uint32_t value;
    };

    // The specialization constants the GLSL defines: "#define SPIRV_CROSS_CONSTANT_ID_<id> <value>u".
    static std::vector<SpecDefault> parseSpecDefaults(const std::string &glsl) {
        std::vector<SpecDefault> out;
        const char *key = "#define SPIRV_CROSS_CONSTANT_ID_";
        size_t p = 0;
        while ((p = glsl.find(key, p)) != std::string::npos) {
            p += strlen(key);
            char *end = nullptr;
            const uint32_t id = uint32_t(strtoul(glsl.c_str() + p, &end, 10));
            const uint32_t value = uint32_t(strtoul(end, nullptr, 0));
            out.push_back({id, value});
        }
        std::sort(out.begin(), out.end(), [](const SpecDefault &a, const SpecDefault &b) { return a.id < b.id; });
        return out;
    }

    // Ultimate base port 228 (banjo-nx, 2026-11-01): the GLSL bytes alive (kept or unpacked) and the shader objects.
    static std::atomic<uint64_t> g_glslBytes{0}, g_shaderObjects{0};

    static std::shared_ptr<const std::string> countedText(std::string &&text) {
        const uint64_t bytes = text.size();
        g_glslBytes.fetch_add(bytes, std::memory_order_relaxed);
        return std::shared_ptr<const std::string>(new std::string(std::move(text)), [bytes](const std::string *t) {
            g_glslBytes.fetch_sub(bytes, std::memory_order_relaxed);
            delete t;
        });
    }

    // Port 228: the last texts unpacked, held a little longer (a shader's pipelines are often made one after another:
    // one unpack for them, not one each).
    static constexpr uint32_t kRecentGlsl = 32;
    static std::mutex g_recentGlslMutex;
    static std::shared_ptr<const std::string> g_recentGlsl[kRecentGlsl];
    static uint32_t g_recentGlslNext = 0;

    std::shared_ptr<const std::string> Deko3DGlslSource::text() {
        std::shared_ptr<const std::string> t;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (kept)
                return kept;
            t = unpacked.lock();
            if (!t && loader) {
                std::string unpackedText = loader();  // under the source's lock: one unpack of a shader at a time
                if (!unpackedText.empty()) {
                    t = countedText(std::move(unpackedText));
                    unpacked = t;
                }
            }
        }
        if (t) {
            std::lock_guard<std::mutex> lock(g_recentGlslMutex);
            g_recentGlsl[g_recentGlslNext++ % kRecentGlsl] = t;
        }
        return t;
    }

    void Deko3DShaderSetGlslLoader(RenderShader *shader, std::function<std::string()> loader) {
        auto *s = static_cast<Deko3DShader *>(shader);
        if (s == nullptr || !s->glsl || !loader)
            return;
        std::lock_guard<std::mutex> lock(s->glsl->mutex);
        s->glsl->unpacked = s->glsl->kept;  // alive while something still holds it
        s->glsl->kept.reset();
        s->glsl->loader = std::move(loader);
    }

    void Deko3DShaderMemory(uint64_t &shaders, uint64_t &glslBytes) {
        shaders = g_shaderObjects.load(std::memory_order_relaxed);
        glslBytes = g_glslBytes.load(std::memory_order_relaxed);
    }

    struct Deko3DShaderImpl : Deko3DShader {
        Deko3DShaderImpl() { g_shaderObjects.fetch_add(1, std::memory_order_relaxed); }  // port 228
        ~Deko3DShaderImpl() { g_shaderObjects.fetch_sub(1, std::memory_order_relaxed); }
        std::vector<SpecDefault> specDefaults;
        // Variants already looked up (spec values -> variant), so a pipeline does not hash the text again.
        std::mutex mutex;
        std::unordered_map<uint64_t, const DkShader *> known;
    };

    std::unique_ptr<RenderShader> Deko3DDevice::createShader(const void *data, uint64_t size, const char *, RenderShaderFormat format) {
        if (format != RenderShaderFormat::DEKO3D || data == nullptr || size < sizeof(Deko3DShaderBlob)) {
            logf("createShader: not a deko3d shader (format %d, %" PRIu64 " bytes)", int(format), size);
            return nullptr;
        }
        Deko3DShaderBlob header;
        memcpy(&header, data, sizeof(header));
        if (header.magic != Deko3DShaderBlob::Magic || sizeof(header) + uint64_t(header.glslSize) + header.dkshSize > size) {
            logf("createShader: bad deko3d shader blob");
            return nullptr;
        }
        auto shader = std::make_unique<Deko3DShaderImpl>();
        shader->device = this;
        shader->stage = DkStage(header.stage);
        const char *glsl = static_cast<const char *>(data) + sizeof(header);
        shader->glsl = std::make_shared<Deko3DGlslSource>();  // port 228: kept until a loader is set
        shader->glsl->kept = countedText(std::string(glsl, header.glslSize));
        const std::string &text = *shader->glsl->kept;
        if (header.dkshSize)
            shader->defaultDksh.assign(reinterpret_cast<const uint8_t *>(glsl) + header.glslSize,
                                       reinterpret_cast<const uint8_t *>(glsl) + header.glslSize + header.dkshSize);
        shader->usage = parseUsage(text);
        // banjo-nx (2026-10-18): the varying locations it declares ("layout(location = N) in / out" lines).
        {
            const char *key = "\nlayout(location = ";
            size_t p = 0;
            while ((p = text.find(key, p)) != std::string::npos) {
                p += strlen(key);
                char *end = nullptr;
                const unsigned long loc = strtoul(text.c_str() + p, &end, 10);
                if (loc < 32 && end && strncmp(end, ") in ", 5) == 0)
                    shader->usage.inputMask |= 1u << loc;
                else if (loc < 32 && end && strncmp(end, ") out ", 6) == 0)
                    shader->usage.outputMask |= 1u << loc;
            }
        }
        {
            const size_t z = text.find("\n// banjo-vszero=0x");
            if (z != std::string::npos)
                shader->usage.zeroOutputMask = uint32_t(strtoul(text.c_str() + z + 19, nullptr, 16));  // after "0x"
        }
        shader->specDefaults = parseSpecDefaults(text);
        for (const SpecDefault &d : shader->specDefaults)
            shader->specIds.push_back(d.id);
        return shader;
    }

    void Deko3DDevice::compileWorker() {
        uint64_t heapFree = 0, processFree = 0;
        memoryFigures(heapFree, processFree);
        logf("uam thread: starting (heap %" PRIu64 " MB free, process %" PRIu64 " MB unused)", heapFree >> 20, processFree >> 20);
        const uint64_t i0 = armTicksToNs(armGetSystemTick());
        uam::setBanjoFlags(g_deko3dOptions.uamFlags);  // banjo-nx (2026-10-18)
        // banjo-nx (2026-10-18): off the render thread's core and below the game's threads (package 33's first run
        // compiled 231 variants during play: a core busy for minutes, every thread slower).
        {
            std::lock_guard<std::mutex> lock(compileMutex);  // compile() reads it under the lock
            compileThreadHandle = threadGetCurHandle();
        }
        if (g_deko3dOptions.compileCore >= 0)
            svcSetThreadCoreMask(CUR_THREAD_HANDLE, g_deko3dOptions.compileCore, 1u << g_deko3dOptions.compileCore);
        if (g_deko3dOptions.compilePriority > 0)
            svcSetThreadPriority(CUR_THREAD_HANDLE, u32(g_deko3dOptions.compilePriority));
        if (g_deko3dOptions.nameThread)  // ME3 (2026-12-13, port 431)
            g_deko3dOptions.nameThread("uam compile");
        logf("uam thread: core %d, priority 0x%X (a waiting thread lends its own)", g_deko3dOptions.compileCore,
             g_deko3dOptions.compilePriority);
        uam::init(true);
        // Self-test (SwitchWakerHD's): a small shader now, which also builds the resident frontend's tables before the
        // game's first variant.
        static const char test[] = "#version 460\nlayout(location = 0) in vec4 pos;\nlayout(std140, binding = 0) uniform B { vec4 s; };\n"
                                   "void main() { gl_Position = pos * s; }\n";
        const uint64_t i1 = armTicksToNs(armGetSystemTick());
        uam::Result selfTest = uam::compile(uam::Stage::Vertex, test);
        const uint64_t i2 = armTicksToNs(armGetSystemTick());
        memoryFigures(heapFree, processFree);
        logf("uam thread: %s (init %.0f ms, self-test %zu bytes of DKSH in %.0f ms; heap %" PRIu64 " MB free, process %" PRIu64 " MB unused)%s%s",
             selfTest.ok ? "ready" : "SELF-TEST FAILED", double(i1 - i0) / 1e6, selfTest.dksh.size(), double(i2 - i1) / 1e6,
             heapFree >> 20, processFree >> 20, selfTest.ok ? "" : ": ", selfTest.ok ? "" : selfTest.log.c_str());
        {
            std::lock_guard<std::mutex> lock(compileMutex);
            compilerReady = true;
        }
        for (;;) {
            CompileJob *job = nullptr;
            {
                std::unique_lock<std::mutex> lock(compileMutex);
                compileWake.wait(lock, [this] { return compileStop || !compileQueue.empty(); });
                if (compileStop)
                    break;
                job = compileQueue.front();
                compileQueue.erase(compileQueue.begin());
            }
            static const uam::Stage stages[] = {uam::Stage::Vertex, uam::Stage::TessCtrl, uam::Stage::TessEval,
                                                uam::Stage::Geometry, uam::Stage::Fragment, uam::Stage::Compute};
            const uint64_t t0 = armTicksToNs(armGetSystemTick());
            {
                static uint32_t logged = 0;
                if (logged < 4) {
                    logged++;
                    uint64_t hf = 0, pf = 0;
                    memoryFigures(hf, pf);
                    logf("uam: compile %u (stage %u, %zu bytes of GLSL; heap %" PRIu64 " MB free, process %" PRIu64 " MB unused)",
                         logged, uint32_t(job->stage), job->source->size(), hf >> 20, pf >> 20);
                }
                // banjo-nx (2026-10-20): every run-time compile's specialization (its constants), so the variants
                // a cache lacks can be found (tools/deko3d_variant_cache.py rebuilds their keys from these).
                static uint32_t named = 0;
                if (named < 64) {
                    named++;
                    std::string defines;
                    const std::string &src = *job->source;
                    const char *key = "#define SPIRV_CROSS_CONSTANT_ID_";
                    for (size_t p = src.find(key); p != std::string::npos; p = src.find(key, p + 1)) {
                        const size_t end = src.find('\n', p);
                        defines += src.substr(p + strlen(key), end == std::string::npos ? std::string::npos : end - p - strlen(key));
                        defines += ';';
                        if (defines.size() > 900)
                            break;
                    }
                    logf("uam: run-time variant (stage %u, %zu bytes): %s", uint32_t(job->stage), src.size(),
                         defines.c_str());
                }
            }
            // Ultimate base port 564 (fnv-nx, compileRecheck): a variant another job stored meanwhile (the same cache
            // miss queued by a draw and by the prebuild before either result existed) is read, not compiled again.
            const bool recheck = job->key != 0 && g_deko3dOptions.compileRecheck;
            {
                std::vector<uint8_t> cached;
                if (recheck && g_cacheLookup && g_cacheLookup(job->key, cached) && !cached.empty()) {
                    static std::atomic<uint32_t> hitsLogged{0};
                    if (hitsLogged.fetch_add(1, std::memory_order_relaxed) < 8)
                        logf("uam: variant %016" PRIx64 " already compiled by another job: read from the cache",
                             job->key);
                    g_deko3dStats.compileRecheckHits++;
                    std::lock_guard<std::mutex> lock(compileMutex);
                    job->ok = true;
                    *job->dksh = std::move(cached);
                    job->done = true;
                    compileDone.notify_all();
                    continue;
                }
            }
            uam::Result r = uam::compile(stages[std::min<uint32_t>(job->stage, 5)], job->source->c_str());
            g_deko3dStats.shaderCompileNs += armTicksToNs(armGetSystemTick()) - t0;
            g_deko3dStats.shaderCompiles++;
            // Port 564: stored before the waiting thread wakes, so the same miss queued behind it reads it.
            if (recheck && r.ok && !r.dksh.empty() && g_cacheStore)
                g_cacheStore(job->key, r.dksh);
            Deko3DCompileTrace trace;  // copied now: the job is the waiting thread's, gone once it is done
            if (g_compileTrace) {
                trace.key = job->traceKey;
                trace.stage = uint32_t(job->stage);
                if (job->name)
                    trace.name = *job->name;
                trace.source = *job->source;
                trace.ms = double(armTicksToNs(armGetSystemTick()) - t0) / 1e6;
                trace.drawWaited = job->drawWaits;
                trace.ok = r.ok;
            }
            {
                std::lock_guard<std::mutex> lock(compileMutex);
                job->ok = r.ok;
                *job->dksh = std::move(r.dksh);
                *job->log = std::move(r.log);
                job->done = true;
            }
            compileDone.notify_all();
            if (g_compileTrace)
                g_compileTrace(trace);
        }
        uam::shutdown();
        std::lock_guard<std::mutex> lock(compileMutex);
        compilerReady = false;
        compileDone.notify_all();
    }

    // Ultimate base port 591: set on threads that draw nothing (Deko3DSetBackgroundThread: the pipeline prebuild).
    static thread_local bool t_backgroundThread = false;

    void Deko3DSetBackgroundThread(bool background) { t_backgroundThread = background; }

    bool Deko3DDevice::compile(DkStage stage, const std::string &source, std::vector<uint8_t> &dksh, std::string &log,
                               uint64_t key, const std::string *name, uint64_t traceKey) {
        CompileJob job;
        job.name = name;
        job.traceKey = traceKey;
        job.stage = stage;
        job.source = &source;
        job.dksh = &dksh;
        job.log = &log;
        job.key = key;
        job.drawWaits = !t_backgroundThread;
        // banjo-nx (2026-10-18): the waiting thread's priority, lent to the uam thread while it waits (the render
        // thread must not wait behind the game's threads for a low-priority compile). Port 591: a background waiter
        // (the prebuild worker) lends nothing with compileLendDrawOnly.
        s32 waiterPriority = 0;
        bool lend = (job.drawWaits || !g_deko3dOptions.compileLendDrawOnly) && g_deko3dOptions.compilePriority > 0 &&
                    R_SUCCEEDED(svcGetThreadPriority(&waiterPriority, CUR_THREAD_HANDLE)) &&
                    waiterPriority < g_deko3dOptions.compilePriority;
        {
            std::lock_guard<std::mutex> lock(compileMutex);
            compileQueue.push_back(&job);
            lend = lend && compileThreadHandle != 0;
            if (lend) {
                compileWaiters.push_back(waiterPriority);
                applyCompilePriority();
            }
        }
        compileWake.notify_one();
        std::unique_lock<std::mutex> lock(compileMutex);
        compileDone.wait(lock, [&] { return job.done; });
        if (lend) {
            compileWaiters.erase(std::find(compileWaiters.begin(), compileWaiters.end(), waiterPriority));
            applyCompilePriority();
        }
        return job.ok;
    }

    // compileMutex held: the uam thread at its own priority, or the highest a waiting thread has.
    void Deko3DDevice::applyCompilePriority() {
        s32 priority = g_deko3dOptions.compilePriority;
        for (s32 p : compileWaiters)
            priority = std::min(priority, p);
        if (priority != compileAppliedPriority && compileThreadHandle != 0 &&
            R_SUCCEEDED(svcSetThreadPriority(compileThreadHandle, u32(priority))))
            compileAppliedPriority = priority;
    }

    // Shader code: 16 MB blocks, bump allocated (deko3d maps every code block into its one code segment).
    static constexpr uint32_t CodeBlockSize = 16u << 20;

    bool Deko3DDevice::loadCode(const std::vector<uint8_t> &dksh, DkShader &shader, const char *what) {
        if (dksh.size() < 64)
            return false;
        {
            // The DKSH header (uam's dksh.h): programs_off at byte 16; the program's per_warp_scratch_sz at byte 20.
            uint32_t programsOff = 0, scratch = 0;
            memcpy(&programsOff, dksh.data() + 16, 4);
            if (uint64_t(programsOff) + 24 <= dksh.size())
                memcpy(&scratch, dksh.data() + programsOff + 20, 4);
            if (scratch > perWarpScratch) {
                logf("shader %s needs %u bytes of scratch a warp, the queue has %u: not loaded (banjo_deko3d_warp_scratch_kb)",
                     what, scratch, perWarpScratch);
                return false;
            }
        }
        std::lock_guard<std::mutex> lock(codeMutex);
        const uint32_t size = uint32_t(dksh.size());
        if (codeBlocks.empty() || alignUp(codeBlocks.back().second, DK_SHADER_CODE_ALIGNMENT) + size > CodeBlockSize - DK_SHADER_CODE_UNUSABLE_SIZE) {
            if (size > CodeBlockSize - DK_SHADER_CODE_UNUSABLE_SIZE) {
                logf("shader %s: %u bytes of DKSH do not fit a code block", what, size);
                return false;
            }
            DkMemBlock block = makeBlock(CodeBlockSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code, "shader code");
            if (!block)
                return false;
            codeBlocks.push_back({block, 0});
            logf("shader code: block %zu (16 MiB)", codeBlocks.size());
        }
        auto &cb = codeBlocks.back();
        const uint32_t at = alignUp(cb.second, DK_SHADER_CODE_ALIGNMENT);
        memcpy(static_cast<uint8_t *>(dkMemBlockGetCpuAddr(cb.first)) + at, dksh.data(), size);
        DkShaderMaker m;
        dkShaderMakerDefaults(&m, cb.first, at);
        dkShaderInitialize(&shader, &m);
        if (!dkShaderIsValid(&shader)) {
            logf("shader %s: %u bytes of DKSH are not valid", what, size);
            return false;
        }
        cb.second = at + size;
        g_deko3dStats.codeBytes += size;
        // Command lists invalidate the GPU's shader cache before their next draw (deko3d does it only at a queue
        // flush).
        codeEpoch.fetch_add(1, std::memory_order_release);
        return true;
    }

    const DkShader *Deko3DDevice::loadVariant(const Deko3DShader *base, const RenderSpecConstant *specConstants, uint32_t specConstantsCount) {
        Deko3DShaderImpl *shader = const_cast<Deko3DShaderImpl *>(static_cast<const Deko3DShaderImpl *>(base));
        // The constants this shader has whose value differs from its default, by id.
        std::string defines;
        uint64_t specKey = 0xcbf29ce484222325ull;
        for (const SpecDefault &d : shader->specDefaults) {
            for (uint32_t i = 0; i < specConstantsCount; i++) {
                if (specConstants[i].index == d.id && specConstants[i].value != d.value) {
                    char line[64];
                    snprintf(line, sizeof(line), "#define SPIRV_CROSS_CONSTANT_ID_%u %uu\n", d.id, specConstants[i].value);
                    defines += line;
                    specKey = mixHash(specKey, &d.id, sizeof(d.id));
                    specKey = mixHash(specKey, &specConstants[i].value, sizeof(uint32_t));
                    break;
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(shader->mutex);
            auto it = shader->known.find(specKey);
            if (it != shader->known.end())
                return it->second;
        }
        // The variant's text: the GLSL with the constants defined after its first line (#version). Port 228: unpacked
        // if need be (Deko3DGlslSource), held until the key and any compile are made.
        const std::shared_ptr<const std::string> text = shader->glsl ? shader->glsl->text() : nullptr;
        if (!text) {
            static std::atomic<uint32_t> logged{0};
            if (logged.fetch_add(1) < 16)
                logf("%s: no GLSL (the package's text did not unpack): no variant", shader->name.empty() ? "a shader" : shader->name.c_str());
            return nullptr;
        }
        const std::string &glsl = *text;
        std::string source;
        const size_t nl = glsl.find('\n');
        if (defines.empty() || nl == std::string::npos) {
            source = glsl;
        }
        else {
            source.reserve(glsl.size() + defines.size());
            source.append(glsl, 0, nl + 1);
            source += defines;
            source.append(glsl, nl + 1, std::string::npos);
        }
        const uint64_t key = fnv1a64(source.data(), source.size());
        Deko3DShaderVariant *variant = nullptr;
        {
            std::lock_guard<std::mutex> lock(variantMutex);
            auto it = variants.find(key);
            if (it != variants.end())
                variant = it->second.get();
        }
        if (variant == nullptr) {
            std::vector<uint8_t> dksh;
            bool have = false;
            if (defines.empty() && !shader->defaultDksh.empty()) {
                dksh = shader->defaultDksh;
                have = true;
            }
            if (!have && g_cacheLookup && g_cacheLookup(key, dksh)) {
                g_deko3dStats.shaderCacheHits++;
                have = true;
            }
            if (!have) {
                std::string log;
                // Port 564: with its key under compileRecheck; the uam thread then stores it (or reads it from the cache).
                const bool recheck = g_deko3dOptions.compileRecheck;
                if (!compile(shader->stage, source, dksh, log, recheck ? key : 0, &shader->name, key)) {
                    g_deko3dStats.shaderCompileFailures++;
                    static std::atomic<uint32_t> logged{0};
                    if (logged.fetch_add(1) < 32)
                        logf("uam failed for %s (variant %016" PRIx64 "): %s", shader->name.empty() ? "a shader" : shader->name.c_str(), key, log.c_str());
                }
                else {
                    have = true;
                    if (g_cacheStore && !recheck)
                        g_cacheStore(key, dksh);
                }
            }
            auto fresh = std::make_unique<Deko3DShaderVariant>();
            if (have)
                fresh->valid = loadCode(dksh, fresh->shader, shader->name.c_str());
            std::lock_guard<std::mutex> lock(variantMutex);
            auto &slot = variants[key];
            if (!slot)
                slot = std::move(fresh);
            variant = slot.get();
        }
        const DkShader *out = variant->valid ? &variant->shader : nullptr;
        std::lock_guard<std::mutex> lock(shader->mutex);
        shader->known[specKey] = out;
        return out;
    }

    bool Deko3DDevice::preloadVariant(uint64_t key, std::vector<uint8_t> &dksh) {
        {
            std::lock_guard<std::mutex> lock(variantMutex);
            if (variants.find(key) != variants.end())
                return true;
        }
        if (!g_cacheLookup || !g_cacheLookup(key, dksh))
            return false;
        auto fresh = std::make_unique<Deko3DShaderVariant>();
        fresh->valid = loadCode(dksh, fresh->shader, "prepared");
        if (!fresh->valid)
            return false;
        g_deko3dStats.shaderCacheHits++;
        std::lock_guard<std::mutex> lock(variantMutex);
        auto &slot = variants[key];
        if (!slot)
            slot = std::move(fresh);
        return true;
    }

    // ---- samplers

    std::unique_ptr<RenderSampler> Deko3DDevice::createSampler(const RenderSamplerDesc &desc) {
        auto sampler = std::make_unique<Deko3DSampler>();
        sampler->desc = desc;
        DkSampler s;
        dkSamplerDefaults(&s);
        s.minFilter = desc.minFilter == RenderFilter::NEAREST ? DkFilter_Nearest : DkFilter_Linear;
        s.magFilter = desc.magFilter == RenderFilter::NEAREST ? DkFilter_Nearest : DkFilter_Linear;
        s.mipFilter = desc.mipmapMode == RenderMipmapMode::NEAREST ? DkMipFilter_Nearest : DkMipFilter_Linear;
        s.wrapMode[0] = toDk(desc.addressU);
        s.wrapMode[1] = toDk(desc.addressV);
        s.wrapMode[2] = toDk(desc.addressW);
        s.lodClampMin = desc.minLOD;
        s.lodClampMax = std::min(desc.maxLOD, 1000.0f);
        s.lodBias = desc.mipLODBias;
        s.compareEnable = desc.comparisonEnabled;
        s.compareOp = toDk(desc.comparisonFunc);
        const float border = desc.borderColor == RenderBorderColor::OPAQUE_WHITE ? 1.0f : 0.0f;
        const float borderAlpha = desc.borderColor == RenderBorderColor::TRANSPARENT_BLACK ? 0.0f : 1.0f;
        s.borderColor[0].value_f = border;
        s.borderColor[1].value_f = border;
        s.borderColor[2].value_f = border;
        s.borderColor[3].value_f = borderAlpha;
        s.maxAnisotropy = desc.anisotropyEnabled ? float(std::max<uint32_t>(desc.maxAnisotropy, 1)) : 1.0f;
        dkSamplerDescriptorInitialize(&sampler->descriptor, &s);
        return sampler;
    }

    // ---- pipeline layouts

    std::unique_ptr<RenderPipelineLayout> Deko3DDevice::createPipelineLayout(const RenderPipelineLayoutDesc &desc) {
        auto layout = std::make_unique<Deko3DPipelineLayout>();
        // Constant buffers: the k-th one of the layout (set order, binding order) is UBO binding k; storage buffers
        // likewise (an array takes one binding per element). tools/deko3d_glsl.py numbers the shaders' the same way.
        uint32_t ubo = 0, ssbo = 0;
        for (uint32_t s = 0; s < desc.descriptorSetDescsCount; s++) {
            const RenderDescriptorSetDesc &sd = desc.descriptorSetDescs[s];
            Deko3DPipelineLayout::Set set;
            uint32_t index = 0;
            for (uint32_t r = 0; r < sd.descriptorRangesCount; r++) {
                const RenderDescriptorRange &dr = sd.descriptorRanges[r];
                Deko3DPipelineLayout::Range range;
                range.type = dr.type;
                range.binding = dr.binding;
                range.count = dr.count;
                if (sd.lastRangeIsBoundless && r + 1 == sd.descriptorRangesCount)
                    range.count = std::max<uint32_t>(range.count, sd.boundlessRangeSize);
                range.descriptorIndex = index;
                switch (dr.type) {
                case RenderDescriptorRangeType::CONSTANT_BUFFER:
                case RenderDescriptorRangeType::CONSTANT_BUFFER_DYNAMIC:
                    range.slot = ubo;
                    ubo += range.count;
                    break;
                case RenderDescriptorRangeType::STRUCTURED_BUFFER:
                case RenderDescriptorRangeType::READ_WRITE_STRUCTURED_BUFFER:
                case RenderDescriptorRangeType::BYTE_ADDRESS_BUFFER:
                case RenderDescriptorRangeType::READ_WRITE_BYTE_ADDRESS_BUFFER:
                case RenderDescriptorRangeType::FORMATTED_BUFFER:
                case RenderDescriptorRangeType::READ_WRITE_FORMATTED_BUFFER:
                    range.slot = ssbo;
                    ssbo += range.count;
                    break;
                default:
                    break;
                }
                index += range.count;
                set.ranges.push_back(range);
            }
            layout->sets.push_back(std::move(set));
        }
        if (ubo > 5)
            logf("pipeline layout with %u constant buffers: the push constants' UBO binding 5 overlaps them", ubo);
        for (uint32_t i = 0; i < desc.pushConstantRangesCount; i++) {
            layout->pushRanges.push_back(desc.pushConstantRanges[i]);
            layout->pushSize = std::max(layout->pushSize, desc.pushConstantRanges[i].offset + desc.pushConstantRanges[i].size);
        }
        if (layout->pushSize > PushSize)
            logf("push constants of %u bytes (more than %u)", layout->pushSize, PushSize);
        return layout;
    }

    // ---- pipelines

    static DkPrimitive toDk(RenderPrimitiveTopology t) {
        switch (t) {
        case RenderPrimitiveTopology::POINT_LIST: return DkPrimitive_Points;
        case RenderPrimitiveTopology::LINE_LIST: return DkPrimitive_Lines;
        case RenderPrimitiveTopology::LINE_STRIP: return DkPrimitive_LineStrip;
        case RenderPrimitiveTopology::TRIANGLE_STRIP: return DkPrimitive_TriangleStrip;
        case RenderPrimitiveTopology::TRIANGLE_FAN: return DkPrimitive_TriangleFan;
        case RenderPrimitiveTopology::TRIANGLE_LIST:
        default: return DkPrimitive_Triangles;
        }
    }

    // deko3d 0.5.0 writes the colour destination factor into FuncAlphaDst (SwitchWakerHD's deko3d patch 1, Tenkaichi-3-NX's
    // deko_blend_state.h): the target's IndependentBlend registers (method 0x781 + 8 * target, six of them) are
    // written again with the right alpha factor after dkCmdBufBindBlendStates.
    static uint32_t blendFactorWord(DkBlendFactor f) { return (uint32_t(f) & 0x1Fu) | ((uint32_t(f) & 0x20u) ? 0xC000u : 0u); }

    static void blendWords(uint32_t words[7], uint32_t target, const DkBlendState &s) {
        words[0] = (1u << 29) | (6u << 16) | (0u << 13) | (0x781u + 8u * target); // increasing, 6 words, 3D subchannel
        words[1] = s.colorBlendOp;
        words[2] = blendFactorWord(s.srcColorBlendFactor);
        words[3] = blendFactorWord(s.dstColorBlendFactor);
        words[4] = s.alphaBlendOp;
        words[5] = blendFactorWord(s.srcAlphaBlendFactor);
        words[6] = blendFactorWord(s.dstAlphaBlendFactor);
    }

    std::unique_ptr<RenderPipeline> Deko3DDevice::createGraphicsPipeline(const RenderGraphicsPipelineDesc &desc) {
        auto p = std::make_unique<Deko3DGraphicsPipeline>();
        p->type = Deko3DPipeline::Type::Graphics;
        p->device = this;
        p->layout = static_cast<const Deko3DPipelineLayout *>(desc.pipelineLayout);
        const Deko3DShader *stages[3] = {static_cast<const Deko3DShader *>(desc.vertexShader),
                                         static_cast<const Deko3DShader *>(desc.geometryShader),
                                         static_cast<const Deko3DShader *>(desc.pixelShader)};
        static const DkStage dkStages[3] = {DkStage_Vertex, DkStage_Geometry, DkStage_Fragment};
        bool ok = stages[0] != nullptr;
        // banjo-nx (2026-10-18, Deko3DOptions::vsOutputs): the vertex shader's constant 905, the locations the pixel
        // shader reads of the ones it writes, when that is not all of them (tools/deko3d_variant_cache.py's stage_spec
        // gives the DKSH cache the same).
        std::vector<RenderSpecConstant> vsSpec;
        if (g_deko3dOptions.vsOutputs && stages[0] && !stages[1] &&
            std::find(stages[0]->specIds.begin(), stages[0]->specIds.end(), 905u) != stages[0]->specIds.end()) {
            const uint32_t outs = stages[0]->usage.outputMask;
            const uint32_t mask = (stages[2] ? stages[2]->usage.inputMask : 0u) & outs;
            if (mask != outs) {
                vsSpec.assign(desc.specConstants, desc.specConstants + desc.specConstantsCount);
                vsSpec.push_back(RenderSpecConstant(905, mask));
            }
        }
        // banjo-nx (2026-10-18): the pixel shader's constant 906, its inputs the vertex shader writes as zero (not with a
        // geometry shader, which writes them).
        std::vector<RenderSpecConstant> psSpec;
        if (g_deko3dOptions.vsOutputs && stages[0] && stages[2] && !stages[1] &&
            std::find(stages[2]->specIds.begin(), stages[2]->specIds.end(), 906u) != stages[2]->specIds.end()) {
            const uint32_t zero = stages[0]->usage.zeroOutputMask & stages[2]->usage.inputMask;
            if (zero) {
                psSpec.assign(desc.specConstants, desc.specConstants + desc.specConstantsCount);
                psSpec.push_back(RenderSpecConstant(906, zero));
            }
        }
        for (int i = 0; i < 3; i++) {
            if (!stages[i])
                continue;
            const bool own = i == 0 && !vsSpec.empty();
            const bool ownPs = i == 2 && !psSpec.empty();
            const DkShader *s = loadVariant(stages[i], own ? vsSpec.data() : ownPs ? psSpec.data() : desc.specConstants,
                                            own ? uint32_t(vsSpec.size()) : ownPs ? uint32_t(psSpec.size())
                                                                                  : desc.specConstantsCount);
            if (!s) {
                ok = false;
                continue;
            }
            p->shaders[p->shaderCount++] = s;
            p->stageShaders[i] = s;  // banjo-nx (2026-10-19)
            p->stageMask |= 1u << dkStages[i];
            p->uboMask[i] = stages[i]->usage.uboMask;
            p->ssboMask[i] = stages[i]->usage.ssboMask;
            p->texBindings[i] = stages[i]->usage.texBindings;
            p->txqMask[i] = stages[i]->usage.txqMask;
            p->boundTextures = p->boundTextures || !p->texBindings[i].empty();
            p->textures = p->textures || stages[i]->usage.textures;
        }
        p->valid = ok;
        p->primitive = toDk(desc.primitiveTopology);

        dkRasterizerStateDefaults(&p->rasterizer);
        p->rasterizer.cullMode = desc.cullMode == RenderCullMode::FRONT ? DkFace_Front : desc.cullMode == RenderCullMode::BACK ? DkFace_Back : DkFace_None;
        p->rasterizer.frontFace = desc.frontFace == RenderFrontFace::COUNTER_CLOCKWISE ? DkFrontFace_CCW : DkFrontFace_CW;
        // D3D's (and Vulkan's) provoking vertex is the first one.
        p->rasterizer.provokingVertex = DkProvokingVertex_First;
        p->rasterizer.depthClampEnable = desc.depthClipEnabled ? 0 : 1;
        p->depthBias = float(desc.depthBias);
        p->depthBiasClamp = desc.depthBiasClamp;
        p->slopeScaledDepthBias = desc.slopeScaledDepthBias;
        p->dynamicDepthBias = desc.dynamicDepthBiasEnabled;
        if (desc.dynamicDepthBiasEnabled || desc.depthBias != 0 || desc.slopeScaledDepthBias != 0.0f)
            p->rasterizer.depthBiasEnableMask = DkPolygonFlag_All;

        dkMultisampleStateDefaults(&p->multisample);
        p->multisample.mode = toDkMsMode(desc.multisampling.sampleCount);
        p->multisample.rasterizerMode = p->multisample.mode;
        p->multisample.alphaToCoverageEnable = desc.alphaToCoverageEnabled;

        dkColorStateDefaults(&p->color);
        if (desc.logicOpEnabled)
            p->color.logicOp = toDk(desc.logicOp);
        dkColorWriteStateDefaults(&p->colorWrite);
        p->blendCount = std::min<uint32_t>(desc.renderTargetCount, 8);
        for (uint32_t i = 0; i < p->blendCount; i++) {
            const RenderBlendDesc &b = desc.renderTargetBlend[i];
            dkColorStateSetBlendEnable(&p->color, i, b.blendEnabled);
            dkColorWriteStateSetMask(&p->colorWrite, i, b.renderTargetWriteMask & 0xF);
            DkBlendState &s = p->blend[i];
            dkBlendStateDefaults(&s);
            if (b.blendEnabled) {
                s.colorBlendOp = toDk(b.blendOp);
                s.srcColorBlendFactor = toDk(b.srcBlend);
                s.dstColorBlendFactor = toDk(b.dstBlend);
                s.alphaBlendOp = toDk(b.blendOpAlpha);
                s.srcAlphaBlendFactor = toDkAlpha(b.srcBlendAlpha);
                s.dstAlphaBlendFactor = toDkAlpha(b.dstBlendAlpha);
                for (RenderBlend f : {b.srcBlend, b.dstBlend, b.srcBlendAlpha, b.dstBlendAlpha})
                    p->usesBlendConstant = p->usesBlendConstant || f == RenderBlend::BLEND_FACTOR || f == RenderBlend::INV_BLEND_FACTOR;
            }
            blendWords(p->blendWords[i], i, s);
        }
        for (uint32_t i = p->blendCount; i < 8; i++)
            dkColorWriteStateSetMask(&p->colorWrite, i, 0);

        dkDepthStencilStateDefaults(&p->depthStencil);
        p->depthStencil.depthTestEnable = desc.depthEnabled;
        p->depthStencil.depthWriteEnable = desc.depthWriteEnabled;
        p->depthStencil.depthCompareOp = toDk(desc.depthFunction);
        p->depthStencil.stencilTestEnable = desc.stencilEnabled;
        p->depthStencil.stencilFrontFailOp = toDk(desc.stencilFrontFace.failOp);
        p->depthStencil.stencilFrontPassOp = toDk(desc.stencilFrontFace.passOp);
        p->depthStencil.stencilFrontDepthFailOp = toDk(desc.stencilFrontFace.depthFailOp);
        p->depthStencil.stencilFrontCompareOp = toDk(desc.stencilFrontFace.compareFunction);
        p->depthStencil.stencilBackFailOp = toDk(desc.stencilBackFace.failOp);
        p->depthStencil.stencilBackPassOp = toDk(desc.stencilBackFace.passOp);
        p->depthStencil.stencilBackDepthFailOp = toDk(desc.stencilBackFace.depthFailOp);
        p->depthStencil.stencilBackCompareOp = toDk(desc.stencilBackFace.compareFunction);
        p->stencilEnabled = desc.stencilEnabled;
        p->stencilReadMask = uint8_t(desc.stencilReadMask);
        p->stencilWriteMask = uint8_t(desc.stencilWriteMask);
        p->stencilReference = uint8_t(desc.stencilReference);
        p->dynamicStencilReference = desc.dynamicStencilReferenceEnabled;

        // Vertex input: the vertex shader's attribute i reads the element at its original location vin[i]
        // (tools/deko3d_glsl.py renumbered them to fit uam's 16).
        const std::vector<uint32_t> &vin = stages[0] ? stages[0]->usage.vertexInputs : std::vector<uint32_t>();
        p->attribCount = uint32_t(vin.size());
        for (uint32_t a = 0; a < p->attribCount; a++) {
            DkVtxAttribState &st = p->attribs[a];
            memset(&st, 0, sizeof(st));
            st.isFixed = 1; // a constant zero unless an element feeds it
            st.size = DkVtxAttribSize_1x32;
            st.type = DkVtxAttribType_Float;
            for (uint32_t e = 0; e < desc.inputElementsCount; e++) {
                const RenderInputElement &el = desc.inputElements[e];
                if (el.location != vin[a])
                    continue;
                DkVtxAttribSize size;
                DkVtxAttribType type;
                bool bgra;
                if (!vertexFormat(el.format, size, type, bgra)) {
                    logf("vertex element format %d has no deko3d form", int(el.format));
                    break;
                }
                st.isFixed = 0;
                st.bufferId = el.slotIndex;
                st.offset = el.alignedByteOffset;
                st.size = size;
                st.type = type;
                st.isBgra = bgra ? 1 : 0;
                break;
            }
        }
        for (uint32_t s = 0; s < desc.inputSlotsCount; s++) {
            const RenderInputSlot &slot = desc.inputSlots[s];
            if (slot.index >= 16)
                continue;
            p->vtxBuffers[slot.index].stride = slot.stride;
            p->vtxBuffers[slot.index].divisor = slot.classification == RenderInputSlotClassification::PER_INSTANCE_DATA ? 1 : 0;
            p->vtxBufferCount = std::max(p->vtxBufferCount, slot.index + 1);
        }

        uint64_t h = 0xcbf29ce484222325ull;
        h = mixHash(h, &p->primitive, sizeof(p->primitive));
        h = mixHash(h, &p->rasterizer, sizeof(p->rasterizer));
        h = mixHash(h, &p->multisample, sizeof(p->multisample));
        h = mixHash(h, &p->color, sizeof(p->color));
        h = mixHash(h, &p->colorWrite, sizeof(p->colorWrite));
        h = mixHash(h, p->blendWords, sizeof(p->blendWords));
        h = mixHash(h, &p->depthStencil, sizeof(p->depthStencil));
        h = mixHash(h, &p->stencilReadMask, 3);
        h = mixHash(h, &p->depthBias, sizeof(float) * 3);
        h = mixHash(h, p->attribs, sizeof(DkVtxAttribState) * p->attribCount);
        h = mixHash(h, &p->attribCount, sizeof(p->attribCount));
        h = mixHash(h, p->vtxBuffers, sizeof(DkVtxBufferState) * p->vtxBufferCount);
        h = mixHash(h, &p->vtxBufferCount, sizeof(p->vtxBufferCount));
        p->stateHash = h | 1;
        // banjo-nx (2026-10-19, CPU proposal 13): each group of setPipeline's state binds, hashed apart (never 0).
        auto group = [](std::initializer_list<std::pair<const void *, size_t>> parts) {
            uint64_t g = 0xcbf29ce484222325ull;
            for (const auto &[data, size] : parts)
                g = mixHash(g, data, size);
            return g | 1;
        };
        p->groupHash[0] = group({{&p->rasterizer, sizeof(p->rasterizer)}});
        p->groupHash[1] = group({{&p->multisample, sizeof(p->multisample)}});
        p->groupHash[2] = group({{&p->color, sizeof(p->color)}});
        p->groupHash[3] = group({{&p->colorWrite, sizeof(p->colorWrite)}});
        p->groupHash[4] = group({{&p->blendCount, sizeof(p->blendCount)},
                                 {p->blend, sizeof(DkBlendState) * p->blendCount},
                                 {p->blendWords, sizeof(p->blendWords[0]) * p->blendCount}});
        p->groupHash[5] = group({{&p->depthStencil, sizeof(p->depthStencil)}});
        p->groupHash[6] = group({{&p->stencilReadMask, 1}, {&p->stencilWriteMask, 1}, {&p->stencilReference, 1}});
        p->groupHash[7] = group({{&p->depthBias, sizeof(float)}, {&p->depthBiasClamp, sizeof(float)},
                                 {&p->slopeScaledDepthBias, sizeof(float)}});
        p->groupHash[8] = group({{&p->attribCount, sizeof(p->attribCount)},
                                 {p->attribs, sizeof(DkVtxAttribState) * p->attribCount},
                                 {&p->vtxBufferCount, sizeof(p->vtxBufferCount)},
                                 {p->vtxBuffers, sizeof(DkVtxBufferState) * p->vtxBufferCount}});
        return p;
    }

    std::unique_ptr<RenderPipeline> Deko3DDevice::createComputePipeline(const RenderComputePipelineDesc &desc) {
        auto p = std::make_unique<Deko3DComputePipeline>();
        p->type = Deko3DPipeline::Type::Compute;
        p->device = this;
        p->layout = static_cast<const Deko3DPipelineLayout *>(desc.pipelineLayout);
        const Deko3DShader *shader = static_cast<const Deko3DShader *>(desc.computeShader);
        if (shader) {
            p->shader = loadVariant(shader, desc.specConstants, desc.specConstantsCount);
            p->uboMask = shader->usage.uboMask;
            p->ssboMask = shader->usage.ssboMask;
        }
        p->valid = p->shader != nullptr;
        return p;
    }

    std::unique_ptr<RenderPipeline> Deko3DDevice::createRaytracingPipeline(const RenderRaytracingPipelineDesc &, const RenderPipeline *) { return nullptr; }

    // ---- the rest of the device

    std::unique_ptr<RenderDescriptorSet> Deko3DDevice::createDescriptorSet(const RenderDescriptorSetDesc &desc) {
        return std::make_unique<Deko3DDescriptorSet>(this, desc);
    }

    std::unique_ptr<RenderCommandQueue> Deko3DDevice::createCommandQueue(RenderCommandListType type) {
        return std::make_unique<Deko3DCommandQueue>(this, type);
    }

    std::unique_ptr<RenderBuffer> Deko3DDevice::createBuffer(const RenderBufferDesc &desc) {
        auto buffer = std::make_unique<Deko3DBuffer>(this, desc);
        if (!buffer->block)
            return nullptr;
        return buffer;
    }

    std::unique_ptr<RenderTexture> Deko3DDevice::createTexture(const RenderTextureDesc &desc) {
        auto texture = std::make_unique<Deko3DTexture>(this, desc);
        return texture->valid ? std::move(texture) : nullptr;
    }

    std::unique_ptr<RenderAccelerationStructure> Deko3DDevice::createAccelerationStructure(const RenderAccelerationStructureDesc &) { return nullptr; }

    std::unique_ptr<RenderPool> Deko3DDevice::createPool(const RenderPoolDesc &) { return nullptr; }

    std::unique_ptr<RenderCommandFence> Deko3DDevice::createCommandFence() { return std::make_unique<Deko3DCommandFence>(); }

    std::unique_ptr<RenderCommandSemaphore> Deko3DDevice::createCommandSemaphore() { return std::make_unique<Deko3DCommandSemaphore>(); }

    std::unique_ptr<RenderFramebuffer> Deko3DDevice::createFramebuffer(const RenderFramebufferDesc &desc) {
        auto fb = std::make_unique<Deko3DFramebuffer>();
        fb->colorCount = std::min<uint32_t>(desc.colorAttachmentsCount, 8);
        for (uint32_t i = 0; i < fb->colorCount; i++) {
            const Deko3DTexture *t = static_cast<const Deko3DTexture *>(desc.colorAttachments[i]);
            const Deko3DTextureView *v = desc.colorAttachmentViews ? static_cast<const Deko3DTextureView *>(desc.colorAttachmentViews[i]) : nullptr;
            fb->colors[i] = v ? v->view : t->defaultView();
            fb->srgb[i] = isSrgbFormat(fb->colors[i].format != DkImageFormat_None ? fb->colors[i].format : t->format);
            if (i == 0) {
                // The view's level (mip chains rendered level by level).
                fb->width = std::max<uint32_t>(t->desc.width >> fb->colors[i].mipLevelOffset, 1);
                fb->height = std::max<uint32_t>(t->desc.height >> fb->colors[i].mipLevelOffset, 1);
            }
        }
        if (desc.depthAttachment) {
            const Deko3DTexture *t = static_cast<const Deko3DTexture *>(desc.depthAttachment);
            const Deko3DTextureView *v = static_cast<const Deko3DTextureView *>(desc.depthAttachmentView);
            fb->depth = v ? v->view : t->defaultView();
            fb->hasDepth = true;
            if (fb->colorCount == 0) {
                fb->width = t->desc.width;
                fb->height = t->desc.height;
            }
        }
        return fb;
    }

    std::unique_ptr<RenderQueryPool> Deko3DDevice::createOcclusionQueryPool(uint32_t queryCount) {
        auto pool = std::make_unique<Deko3DOcclusionQueryPool>(this, queryCount);
        if (!pool->block)
            return nullptr;
        return pool;
    }

    std::unique_ptr<RenderQueryPool> Deko3DDevice::createQueryPool(uint32_t queryCount) {
        return std::make_unique<Deko3DQueryPool>(this, queryCount);
    }

    void Deko3DDevice::setBottomLevelASBuildInfo(RenderBottomLevelASBuildInfo &, const RenderBottomLevelASMesh *, uint32_t, bool, bool) {}
    void Deko3DDevice::setTopLevelASBuildInfo(RenderTopLevelASBuildInfo &, const RenderTopLevelASInstance *, uint32_t, bool, bool) {}
    void Deko3DDevice::setShaderBindingTableInfo(RenderShaderBindingTableInfo &, const RenderShaderBindingGroups &, const RenderPipeline *, RenderDescriptorSet **, uint32_t) {}

    RenderSampleCounts Deko3DDevice::getSampleCountsSupported(RenderFormat) const {
        return RenderSampleCount::COUNT_1 | RenderSampleCount::COUNT_2 | RenderSampleCount::COUNT_4 | RenderSampleCount::COUNT_8;
    }

    // ---- Deko3DInterface

    Deko3DInterface::Deko3DInterface() {
        capabilities.shaderFormat = RenderShaderFormat::DEKO3D;
        deviceNames.push_back("deko3d");
    }

    std::unique_ptr<RenderDevice> Deko3DInterface::createDevice(const std::string &) {
        auto device = std::make_unique<Deko3DDevice>();
        if (!device->initialize())
            return nullptr;
        return device;
    }

    std::unique_ptr<RenderInterface> CreateDeko3DInterface() {
        return std::make_unique<Deko3DInterface>();
    }

    Deko3DFenceCopy Deko3DCopyFence(const RenderCommandFence *fence) {
        Deko3DFenceCopy copy;
        if (const auto *f = static_cast<const Deko3DCommandFence *>(fence)) {
            if (f->pending) {
                copy.fence = f->fence;
                copy.valid = true;
            } else {
                copy.done = true;
            }
        }
        return copy;
    }

    bool Deko3DFenceCopyDone(Deko3DFenceCopy &copy) {
        if (!copy.done && copy.valid && dkFenceWait(&copy.fence, 0) == DkResult_Success)
            copy.done = true;  // signalled once is signalled for good: no second wait
        return copy.done;
    }

    bool Deko3DFenceCopyWait(Deko3DFenceCopy &copy, RenderDevice *device) {
        if (copy.done || !copy.valid)
            return copy.done;
        Deko3DDevice *d = static_cast<Deko3DDevice *>(device);
        for (;;) {
            if (dkFenceWait(&copy.fence, 2'000'000'000ll) == DkResult_Success) {
                copy.done = true;
                return true;
            }
            if (!d || !d->queue || dkQueueIsInErrorState(d->queue))
                return false;
        }
    }

    bool Deko3DDeviceLost(RenderDevice *device) {
        Deko3DDevice *d = static_cast<Deko3DDevice *>(device);
        return d && d->queue && dkQueueIsInErrorState(d->queue);
    }
};
