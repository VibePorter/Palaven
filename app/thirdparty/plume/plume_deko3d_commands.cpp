//
// plume deko3d back end (banjo-nx, 2026-10-17): command lists, the queue and the swapchain (plume_deko3d.cpp has the
// device). docs/deko3d-renderer.md section 4 maps each plume call to deko3d.
//
#include "plume_deko3d.h"

#include <switch.h>

#include <algorithm>
#include <cassert>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>

namespace plume {
    DkImageFormat toDkFormat(RenderFormat format);

    void deko3dLog(const char *fmt, ...); // plume_deko3d.cpp
#define logf deko3dLog

    static constexpr uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

    // The push constants' UBO binding in every stage, and the address window's storage binding (tools/deko3d_glsl.py).
    static constexpr uint32_t PushUboSlot = 5;
    static constexpr uint32_t TexSizeUboSlot = 3;  // banjo-nx (2026-10-19, txq)
    static constexpr uint32_t AddressWindowSlot = 15;
    static constexpr uint32_t CommandBlockSize = 1u << 20;
    static constexpr uint32_t CommandBlockSlack = 256;  // port 774
    static constexpr uint32_t TransientBlockSize = 256u << 10;
    static const DkStage GraphicsStages[3] = {DkStage_Vertex, DkStage_Geometry, DkStage_Fragment};
    // Debug builds: the first operations of each kind, logged (what the frame is made of).
    static std::atomic<uint32_t> g_traceClears{0}, g_traceCopies{0}, g_traceTargets{0};

    // ---- Deko3DCommandList

    static void addMemoryCallback(void *user, DkCmdBuf, size_t minimum) {
        static_cast<Deko3DCommandList *>(user)->addMemory(minimum);
    }

    Deko3DCommandList::Deko3DCommandList(Deko3DCommandQueue *queue) : queue(queue), device(queue->device) {
        DkCmdBufMaker m;
        dkCmdBufMakerDefaults(&m, device->dk);
        m.userData = this;
        m.cbAddMem = addMemoryCallback;
        cmd = dkCmdBufCreate(&m);
    }

    Deko3DCommandList::~Deko3DCommandList() {
        if (device->queue)
            dkQueueWaitIdle(device->queue);
        if (cmd)
            dkCmdBufDestroy(cmd);
        for (auto &m : memory)
            device->destroyBlock(m.first);
        for (auto &t : transient)
            device->destroyBlock(t.first);
    }

    // ---- Dunwall (2026-11-12): GPU breadcrumbs (Deko3DSetBreadcrumbs in plume_deko3d.h)
    namespace {
        struct Crumb {
            uint32_t kind = 0;     // CrumbKind
            uint32_t a = 0, b = 0, c = 0;
            uint64_t vs = 0, ps = 0;
            uint64_t addr = 0;     // indexed draws: the index buffer's GPU address; copies from a buffer: the source
            uint64_t addr2 = 0;    // Dunwall (2026-11-13): copies into a texture: the destination image's GPU address
            // Dunwall (2026-11-13): every GPU address the work reads or writes, as recorded (tag: I index, V vertex,
            // U uniform, S storage, T texture image from its descriptor, t texture descriptor table, C colour target,
            // D depth target, B copy source, X copy destination).
            struct Ref {
                uint64_t addr;
                uint32_t size;
                uint16_t slot;
                char tag;
            };
            static constexpr uint32_t kRefs = 24;
            uint32_t refCount = 0;
            Ref refs[kRefs];
            const uint8_t *descriptorCpu = nullptr;  // the image descriptor table's CPU address (T refs re-read at the dump)
            void add(char tag, uint32_t slot, uint64_t a, uint32_t size) {
                if (refCount < kRefs && a)
                    refs[refCount++] = {a, size, uint16_t(slot), tag};
            }
        };
        enum CrumbKind : uint32_t {
            kCrumbDraw = 1, kCrumbDrawIndexed, kCrumbDispatch, kCrumbClearColor, kCrumbClearDepth, kCrumbCopyBuffer,
            kCrumbBufferToImage, kCrumbImageToBuffer, kCrumbCopyImage, kCrumbResolve, kCrumbBlit
        };
        const char *const kCrumbNames[] = {"?", "draw", "indexed draw", "dispatch", "colour clear", "depth clear",
                                           "buffer copy", "buffer to image", "image to buffer", "image copy",
                                           "resolve", "blit"};
        constexpr uint32_t kCrumbRing = 1u << 15;  // more than the work recorded ahead of the GPU (8,300 at the dumps)
        bool g_crumbsOn = false;
        bool g_crumbsExact = false;  // Dunwall (2026-11-13): Deko3DSetBreadcrumbsExact
        Crumb *g_crumbs = nullptr;
        std::atomic<uint32_t> g_crumbSeq{0};
        DkMemBlock g_crumbBlock = nullptr;
        Deko3DDevice *g_crumbDevice = nullptr;
        volatile uint32_t *g_crumbCpu = nullptr;
        DkGpuAddr g_crumbGpu = 0;
        std::mutex g_crumbMutex;
        thread_local uint64_t t_crumbVs = 0, t_crumbPs = 0;
    }

    void Deko3DSetBreadcrumbs(bool on) { g_crumbsOn = on; }
    void Deko3DSetBreadcrumbsExact(bool on) { g_crumbsExact = on; }

    // ---- Dunwall (2026-11-13): queue operations between the breadcrumbs (submissions, swapchain acquires and
    // presents, fence signals), so the dump can tell "waiting at a queue wait after #n" from "hung in #n+1".
    namespace {
        enum QueueOpKind : uint32_t { kOpSubmit = 1, kOpAcquire, kOpPresent, kOpSignal, kOpAcquireFailed };
        const char *const kQueueOpNames[] = {"?", "submit list", "ACQUIRE swapchain image (GPU waits for it)",
                                             "present swapchain image", "signal fence", "acquire FAILED"};
        struct QueueOp {
            uint64_t tick;
            uint32_t kind;
            uint32_t first, last;  // submit: the list's breadcrumbs; others: last = the last breadcrumb submitted before
            int32_t slot;          // acquire / present: the image; submit: the list's breadcrumb count
            uint32_t cpuWaitUs;    // acquire: how long the CPU blocked in it
        };
        constexpr uint32_t kQueueOps = 1024;
        QueueOp g_queueOps[kQueueOps];
        std::atomic<uint32_t> g_queueOpCount{0};
        uint32_t g_lastSubmittedCrumb = 0;
        void queueOp(uint32_t kind, uint32_t first, uint32_t last, int32_t slot, uint32_t cpuWaitUs = 0) {
            if (!g_crumbsOn)
                return;
            const uint32_t n = g_queueOpCount.fetch_add(1, std::memory_order_relaxed);
            g_queueOps[n % kQueueOps] = {armGetSystemTick(), kind, first, last, slot, cpuWaitUs};
        }
    }

    void Deko3DDumpQueueOps(uint32_t done) {
        const uint32_t count = g_queueOpCount.load();
        const uint32_t n = std::min<uint32_t>(count, 40);
        const uint64_t now = armGetSystemTick();
        deko3dLog("queue: the last %u of %u queue operations (newest last; GPU finished breadcrumb #%u)", n, count, done);
        int32_t acquired[8] = {0};
        for (uint32_t k = n; k > 0; k--) {
            const QueueOp &o = g_queueOps[(count - k) % kQueueOps];
            const double ago = double(armTicksToNs(now - o.tick)) / 1e9;
            const char *mark = "";
            if (o.kind == kOpSubmit && done + 1 >= o.first && done + 1 <= o.last && done >= o.first)
                mark = "   <== THE GPU IS INSIDE THIS LIST";
            else if (o.kind == kOpSubmit && done + 1 == o.first)
                mark = "   <== THE GPU HAS NOT STARTED THIS LIST (stuck before it)";
            else if (o.kind != kOpSubmit && o.last == done)
                mark = "   <== RIGHT AFTER THE LAST FINISHED BREADCRUMB";
            if (o.kind == kOpSubmit)
                deko3dLog("queue: %8.3f s ago submit list #%u..#%u (%d pieces)%s", ago, o.first, o.last, o.slot, mark);
            else if (o.kind == kOpAcquire)
                deko3dLog("queue: %8.3f s ago %s %d after #%u (CPU blocked %u us)%s", ago, kQueueOpNames[o.kind], o.slot,
                          o.last, o.cpuWaitUs, mark);
            else
                deko3dLog("queue: %8.3f s ago %s %d after #%u%s", ago, kQueueOpNames[o.kind < 6 ? o.kind : 0], o.slot,
                          o.last, mark);
        }
        // Images acquired but never presented (a leak starves the swapchain: the GPU then waits forever at an acquire).
        const uint32_t m = std::min<uint32_t>(count, kQueueOps);
        for (uint32_t k = m; k > 0; k--) {
            const QueueOp &o = g_queueOps[(count - k) % kQueueOps];
            if (o.slot >= 0 && o.slot < 8) {
                if (o.kind == kOpAcquire)
                    acquired[o.slot]++;
                else if (o.kind == kOpPresent)
                    acquired[o.slot]--;
            }
        }
        deko3dLog("queue: acquires minus presents per image over the last %u operations: %d %d %d %d", m, acquired[0],
                  acquired[1], acquired[2], acquired[3]);
    }
    uint32_t Deko3DCrumbRecorded() { return g_crumbsOn ? g_crumbSeq.load(std::memory_order_relaxed) : 0; }
    uint32_t Deko3DCrumbDone() { return g_crumbCpu ? g_crumbCpu[0] : 0; }
    void Deko3DBreadcrumbTag(uint64_t vs, uint64_t ps) {
        t_crumbVs = vs;
        t_crumbPs = ps;
    }

    // After a piece of work: its number, written by the GPU once it (and everything before it) has finished.
    static uint32_t crumb(Deko3DCommandList *list, Deko3DDevice *device, DkCmdBuf cmd, uint32_t kind, uint32_t a,
                          uint32_t b, uint32_t c) {
        if (!g_crumbsOn || !device || !cmd)
            return 0;
        if (!g_crumbBlock) {
            std::lock_guard<std::mutex> lock(g_crumbMutex);
            if (!g_crumbBlock) {
                g_crumbs = new Crumb[kCrumbRing];
                // Uncached on both sides: the value reaches memory even when the GPU hangs right after it.
                DkMemBlock block = device->makeBlock(DK_MEMBLOCK_ALIGNMENT, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached,
                                                     "breadcrumbs");
                if (!block)
                    return 0;
                g_crumbDevice = device;
                g_crumbCpu = static_cast<volatile uint32_t *>(dkMemBlockGetCpuAddr(block));
                g_crumbCpu[0] = 0;
                g_crumbGpu = dkMemBlockGetGpuAddr(block);
                g_crumbBlock = block;
                deko3dLog("breadcrumbs: on, %s", g_crumbsExact ? "EXACT (a full GPU barrier after each piece of work)"
                                                               : "pipelined");
            }
        }
        const uint32_t seq = g_crumbSeq.fetch_add(1, std::memory_order_relaxed) + 1;
        if (list) {
            if (!list->crumbFirst)
                list->crumbFirst = seq;
            list->crumbLast = seq;
        }
        Crumb &e = g_crumbs[seq & (kCrumbRing - 1)];
        e.kind = kind;
        e.a = a;
        e.b = b;
        e.c = c;
        e.addr = 0;
        e.addr2 = 0;
        e.refCount = 0;
        e.descriptorCpu = nullptr;
        e.vs = (kind == kCrumbDraw || kind == kCrumbDrawIndexed) ? t_crumbVs : 0;
        e.ps = (kind == kCrumbDraw || kind == kCrumbDrawIndexed) ? t_crumbPs : 0;
        if (kind == kCrumbDraw || kind == kCrumbDrawIndexed)
            t_crumbVs = t_crumbPs = 0;
        // Exact: the work above finishes before the number is written and before anything after it starts.
        if (g_crumbsExact)
            dkCmdBufBarrier(cmd, DkBarrier_Full, 0);
        dkCmdBufReportValue(cmd, seq, g_crumbGpu);
        return seq;
    }

    // Dunwall (2026-11-13): a texture descriptor's image address (Maxwell TIC: word 1 = address bits 0-31, word 2
    // bits 0-15 = bits 32-47).
    static uint64_t ticAddress(const uint8_t *descriptor) {
        uint32_t w[3];
        memcpy(w, descriptor, sizeof(w));
        return uint64_t(w[1]) | (uint64_t(w[2] & 0xFFFFu) << 32);
    }

    // Dunwall (2026-11-13): a draw's or dispatch's addresses into its breadcrumb.
    static void crumbRefs(const Deko3DCommandList &cl, uint32_t seq, bool compute) {
        if (!seq)
            return;
        Crumb &e = g_crumbs[seq & (kCrumbRing - 1)];
        if (compute) {
            const Deko3DComputePipeline *p = cl.computePipeline;
            for (uint32_t s = 0; p && s < 16; s++) {
                if (((p->uboMask & cl.computeUboValid) >> s) & 1u)
                    e.add('U', s, cl.computeUbo[s].addr, cl.computeUbo[s].size);
                if (((p->ssboMask & cl.computeSsboValid) >> s) & 1u)
                    e.add('S', s, cl.computeSsbo[s].addr, cl.computeSsbo[s].size);
            }
            return;
        }
        const Deko3DGraphicsPipeline *p = cl.graphicsPipeline;
        if (!p)
            return;
        if (cl.framebuffer) {
            for (uint32_t i = 0; i < cl.framebuffer->colorCount; i++)
                if (cl.framebuffer->colors[i].pImage)
                    e.add('C', i, dkImageGetGpuAddr(cl.framebuffer->colors[i].pImage), 0);
            if (cl.framebuffer->hasDepth && cl.framebuffer->depth.pImage)
                e.add('D', 0, dkImageGetGpuAddr(cl.framebuffer->depth.pImage), 0);
        }
        for (uint32_t i = 0; i < p->vtxBufferCount && i < 16; i++)
            e.add('V', i, cl.crumbVtx[i].addr, cl.crumbVtx[i].size);
        uint32_t ubo = (p->uboMask[0] | p->uboMask[1] | p->uboMask[2]) & cl.graphicsUboValid;
        while (ubo) {
            const uint32_t s = uint32_t(__builtin_ctz(ubo));
            ubo &= ubo - 1;
            e.add('U', s, cl.graphicsUbo[s].addr, cl.graphicsUbo[s].size);
        }
        uint32_t ssbo = (p->ssboMask[0] | p->ssboMask[1] | p->ssboMask[2]) & cl.graphicsSsboValid;
        while (ssbo) {
            const uint32_t s = uint32_t(__builtin_ctz(ssbo));
            ssbo &= ssbo - 1;
            e.add('S', s, cl.graphicsSsbo[s].addr, cl.graphicsSsbo[s].size);
        }
        const Deko3DDescriptorSet *set = cl.boundImageSetObj;
        if (set && set->imageBlock) {
            e.add('t', 0, dkMemBlockGetGpuAddr(set->imageBlock), set->imageCount * 32);
            const uint8_t *table = static_cast<const uint8_t *>(dkMemBlockGetCpuAddr(set->imageBlock));
            e.descriptorCpu = table;
            for (int st = 0; st < 3; st++) {
                for (uint32_t k = 0; k < cl.boundTexCount[st] && k < 32; k++) {
                    const uint32_t id = cl.boundTex[st][k] & 0xFFFFFu;
                    if (id >= set->imageCount)
                        e.add('T', id, 0xDEAD00000000ull | id, 0);  // an id past the table
                    else
                        e.add('T', id, ticAddress(table + size_t(id) * 32), 0);
                }
            }
        }
    }

    // The failed kickoff's log (rex_switch_kickoff_failed in plume_deko3d.cpp): where the GPU stopped.
    void Deko3DDumpBreadcrumbs() {
        if (!g_crumbsOn || !g_crumbCpu) {
            deko3dLog("breadcrumbs: off (dh_gpu_breadcrumbs = true in the toml names the work the GPU stopped in)");
            return;
        }
        const uint32_t done = g_crumbCpu[0];
        const uint32_t recorded = g_crumbSeq.load();
        deko3dLog("breadcrumbs: the GPU finished work #%u of #%u recorded (%u not finished)", done, recorded,
                  recorded - done);
        const auto line = [](const char *what, uint32_t seq) {
            const Crumb &e = g_crumbs[seq & (kCrumbRing - 1)];
            deko3dLog("breadcrumbs: %s #%u %s (%u, %u, %u) VS %016llX PS %016llX", what, seq,
                      kCrumbNames[e.kind < 12 ? e.kind : 0], e.a, e.b, e.c, (unsigned long long)e.vs,
                      (unsigned long long)e.ps);
        };
        for (uint32_t s = done > 3 ? done - 3 : 1; s <= done; ++s)
            line("finished", s);
        for (uint32_t s = done + 1; s <= recorded && s <= done + 12; ++s)
            line(s == done + 1 ? "STOPPED IN" : "after it", s);
        deko3dLog("breadcrumbs: %s mode (%s)", g_crumbsExact ? "EXACT" : "pipelined",
                  g_crumbsExact ? "one piece of work in flight: the stopped one is the one that hung"
                                : "the GPU may have hung in any of the pieces after the stopped one");
        // Dunwall (2026-11-13): every address the stopped work (and the next one) uses: live block, destroyed one,
        // or none; textures also with their descriptor read again now (rewritten while the work waited?).
        for (uint32_t s = done + 1; s <= recorded && s <= done + 2; ++s) {
            const Crumb &e = g_crumbs[s & (kCrumbRing - 1)];
            deko3dLog("breadcrumbs: #%u %s uses %u addresses:", s, kCrumbNames[e.kind < 12 ? e.kind : 0], e.refCount);
            for (uint32_t r = 0; r < e.refCount; r++) {
                const Crumb::Ref &ref = e.refs[r];
                char label[96];
                if (ref.tag == 'T' && e.descriptorCpu && (ref.addr >> 32) != 0xDEADull) {
                    const uint64_t now = ticAddress(e.descriptorCpu + size_t(ref.slot) * 32);
                    snprintf(label, sizeof(label), "#%u T%u (texture id %u; descriptor now 0x%llX%s)", s, r, ref.slot,
                             (unsigned long long)now, now == ref.addr ? "" : " REWRITTEN");
                }
                else
                    snprintf(label, sizeof(label), "#%u %c%u (slot %u, %u bytes)", s, ref.tag, r, ref.slot, ref.size);
                Deko3DDescribeGpuAddress(label, ref.addr);
                if (g_crumbDevice && (ref.tag == 'T' || ref.tag == 'X' || ref.tag == 'C' || ref.tag == 'D'))
                    g_crumbDevice->describeImageHeapAddress(label, ref.addr);
            }
        }
        for (uint32_t s = done + 1; s <= recorded && s <= done + 3; ++s) {
            const Crumb &e = g_crumbs[s & (kCrumbRing - 1)];
            char label[64];
            snprintf(label, sizeof(label), "#%u %s %s", s, kCrumbNames[e.kind < 12 ? e.kind : 0],
                     e.kind == kCrumbDrawIndexed ? "index buffer" : "source");
            Deko3DDescribeGpuAddress(label, e.addr);
            snprintf(label, sizeof(label), "#%u %s destination image", s, kCrumbNames[e.kind < 12 ? e.kind : 0]);
            Deko3DDescribeGpuAddress(label, e.addr2);
        }
        // The stopped draw's index buffer: still inside a live buffer of the device?
        const Crumb &stopped = g_crumbs[(done + 1) & (kCrumbRing - 1)];
        if (stopped.addr && g_crumbDevice) {
            DkGpuAddr base = 0;
            uint32_t size = 0;
            const uint8_t *cpu = nullptr;
            const bool live = g_crumbDevice->findBuffer(stopped.addr, base, size, cpu);
            deko3dLog("breadcrumbs: the stopped draw's index buffer at GPU 0x%llX: %s (buffer 0x%llX, %u bytes)",
                      (unsigned long long)stopped.addr, live ? "inside a live buffer" : "NOT INSIDE ANY LIVE BUFFER",
                      (unsigned long long)base, size);
        }
    }


    void Deko3DCommandList::addMemory(size_t minimum) {
        // Port 774: deko3d is told 256 bytes less than a block holds, for the words its vertex buffer bind writes past
        // what it reserved.
        const uint32_t slack = Deko3DGetOptions().commandSlack ? CommandBlockSlack : 0;
        const uint32_t want = alignUp(uint32_t(std::max<size_t>(minimum + slack, CommandBlockSize)), DK_MEMBLOCK_ALIGNMENT);
        while (memoryUsed < memory.size() && memory[memoryUsed].second < want)
            memoryUsed++;
        if (memoryUsed == memory.size()) {
            DkMemBlock block = device->makeBlock(want, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "command memory");
            memory.push_back({block, want});
            GetDeko3DStats().commandBytes += want;
        }
        dkCmdBufAddMemory(cmd, memory[memoryUsed].first, 0, memory[memoryUsed].second - slack);
        memoryUsed++;
    }

    bool Deko3DCommandList::transientAlloc(uint32_t size, uint32_t alignment, void **cpu, DkGpuAddr *gpu) {
        if (size > TransientBlockSize)
            return false;
        for (;;) {
            if (transientBlock < transient.size()) {
                const uint32_t at = alignUp(transientUsed, alignment);
                if (at + size <= transient[transientBlock].second) {
                    *cpu = static_cast<uint8_t *>(dkMemBlockGetCpuAddr(transient[transientBlock].first)) + at;
                    *gpu = dkMemBlockGetGpuAddr(transient[transientBlock].first) + at;
                    transientUsed = at + size;
                    return true;
                }
                transientBlock++;
                transientUsed = 0;
                continue;
            }
            DkMemBlock block = device->makeBlock(TransientBlockSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "transient data");
            transient.push_back({block, TransientBlockSize});
        }
    }

    void Deko3DCommandList::begin() {
        // The application waited for this list's last submission (as Vulkan requires before a reset): its command and
        // transient memory is free again. dkCmdBufClear rewinds into the memory fed last, so the first block is fed
        // explicitly (SwitchWakerHD: deko3d 0.5.0's clear keeps the old position).
        dkCmdBufClear(cmd);
        crumbFirst = crumbLast = 0;  // Dunwall (2026-11-13)
        srgbSet = 0xFFu;  // ME3 port 351 (Deko3DOptions::srgbRegisterKept): unknown in a new list
        pendingBarrier = false;  // banjo-nx (2026-10-19): nothing held over from the list before
        pendingBarrierMode = DkBarrier_None;
        pendingBarrierInvalidate = 0;
        memoryUsed = 0;
        addMemory(0);
        transientBlock = 0;
        transientUsed = 0;
        open = true;
        list = 0;

        graphicsPipeline = nullptr;
        computePipeline = nullptr;
        boundStateHash = 0;
        boundShaders[0] = boundShaders[1] = boundShaders[2] = nullptr;
        std::fill(std::begin(boundGroups), std::end(boundGroups), 0);
        graphicsLayout = computeLayout = nullptr;
        boundImageSet = boundSamplerSet = 0;
        boundImageCount = boundSamplerCount = 0;
        graphicsUboValid = graphicsSsboValid = 0;
        computeUboValid = computeSsboValid = 0;
        computeUboDirty = computeSsboDirty = true;
        computePushSize = 0;
        memset(uboBoundStages, 0, sizeof(uboBoundStages));
        memset(ssboBoundStages, 0, sizeof(ssboBoundStages));
        framebuffer = nullptr;
        viewportCount = scissorCount = 0;
        indexAddress = 0;
        boundIndexFormat = DkIdxFormat_Uint16;
        restartIndexFormat = -1;
        boundTexCount[0] = boundTexCount[1] = boundTexCount[2] = 0;
        sharedBase = 0;
        sharedSize = 0;
        sharedCpu = nullptr;
        sharedWords = nullptr;  // banjo-nx (2026-10-19)
        sharedWordsSize = 0;
        descriptorEpoch = 0;
        texturesDirty = buffersDirty = true;  // ME2 (2026-11-02)
        lastBufferPipeline = nullptr;
        lastBufferWindow = false;
        texReadEnd = 0;
        // NaN: the first setBlendConstant of the list always writes it.
        blendConstant[0] = blendConstant[1] = blendConstant[2] = blendConstant[3] = __builtin_nanf("");

        // The push constants' UBO, bound once for every graphics stage. The vertex fetch data's binding (15) is each
        // draw's own range (Deko3DBindFetchData).
        graphicsUbo[PushUboSlot] = {device->pushAddr, Deko3DDevice::PushSize};
        graphicsUboValid |= 1u << PushUboSlot;
        // banjo-nx (2026-10-19, GPU, txq): the texture size buffer, for the shaders whose usage has UBO bit 3.
        graphicsUbo[TexSizeUboSlot] = {device->texSizeAddr, Deko3DDevice::TexSizeSize};
        graphicsUboValid |= 1u << TexSizeUboSlot;
        boundImageSetObj = nullptr;
        texSizeValid = 0;
        // Whatever the GPU holds of descriptors and shader code from before is dropped.
        dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Descriptors | DkInvalidateFlags_Shader);
        descriptorEpoch = currentEpoch();
    }

    // Descriptors written and shader code loaded so far, as one number (flushDescriptorInvalidate): inline in
    // plume_deko3d.h (ME2, 2026-11-02).

    void Deko3DCommandList::end() {
        flushBarriers();
        list = dkCmdBufFinishList(cmd);
        open = false;
        // banjo-nx (2026-10-19, render-thread proposal 13): this list's draws into the totals.
        Deko3DStats &st = GetDeko3DStats();
        st.draws.store(st.draws.load(std::memory_order_relaxed) + statDraws, std::memory_order_relaxed);
        st.windowDraws.store(st.windowDraws.load(std::memory_order_relaxed) + statWindowDraws, std::memory_order_relaxed);
        auto add = [](std::atomic<uint64_t> &c, uint64_t n) {
            if (n)
                c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
        };
        add(st.pipelineBinds, statPipelineBinds);
        add(st.stateBinds, statStateBinds);
        add(st.barriersPrimitives, statBarriersPrimitives);
        add(st.barriersFragments, statBarriersFragments);
        add(st.barriersFull, statBarriersFull);
        add(st.barriersImageInvalidate, statBarriersImageInvalidate);
        statDraws = statWindowDraws = 0;
        statPipelineBinds = statStateBinds = 0;
        statBarriersPrimitives = statBarriersFragments = statBarriersFull = statBarriersImageInvalidate = 0;
    }

    void Deko3DCommandList::flushDescriptorInvalidateSlow(uint64_t epoch) {
        // Descriptors the CPU wrote since this list last invalidated, or shader code loaded since: the GPU's caches of
        // them are dropped before the next draw or dispatch. (The check is inline, flushDescriptorInvalidate.)
        std::atomic_thread_fence(std::memory_order_acquire);
        flushBarriers();
        dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Descriptors | DkInvalidateFlags_Shader);
        descriptorEpoch = epoch;
        texturesDirty = true;  // ME2 (2026-11-02): a descriptor slot may hold another texture (its txq size)
    }

    void Deko3DCommandList::barriers(RenderBarrierStages stages, const RenderBufferBarrier *bufferBarriers, uint32_t bufferBarriersCount, const RenderTextureBarrier *textureBarriers, uint32_t textureBarriersCount) {
        // Image layouts do not exist in deko3d: a barrier is an ordering of the GPU's work and an invalidation of its
        // caches. Rendering and compute before sampling: Fragments / Primitives with the texture cache dropped
        // (SwitchWakerHD's choices); the copy engine involved: Full (it waits for the copy engine too).
        uint32_t invalidate = 0;
        DkBarrier mode = DkBarrier_None;
        bool copy = (stages & RenderBarrierStage::COPY) != 0;
        for (uint32_t i = 0; i < textureBarriersCount; i++) {
            switch (textureBarriers[i].layout) {
            case RenderTextureLayout::SHADER_READ:
            case RenderTextureLayout::DEPTH_READ:
            case RenderTextureLayout::GENERAL:
                invalidate |= DkInvalidateFlags_Image;
                mode = std::max(mode, DkBarrier_Fragments);
                break;
            case RenderTextureLayout::COPY_SOURCE:
            case RenderTextureLayout::COPY_DEST:
            case RenderTextureLayout::RESOLVE_SOURCE:
            case RenderTextureLayout::RESOLVE_DEST:
                copy = true;
                break;
            case RenderTextureLayout::PRESENT:
            case RenderTextureLayout::COLOR_WRITE:
            case RenderTextureLayout::DEPTH_WRITE:
                mode = std::max(mode, DkBarrier_Fragments);
                // banjo-nx (2026-10-19, Deko3DOptions::leanBarriers): written next, not read: no invalidation.
                if (!Deko3DGetOptions().leanBarriers)
                    invalidate |= DkInvalidateFlags_Image;
                break;
            default:
                mode = std::max(mode, DkBarrier_Fragments);
                invalidate |= DkInvalidateFlags_Image;
                break;
            }
        }
        if (bufferBarriersCount) {
            invalidate |= DkInvalidateFlags_Shader | DkInvalidateFlags_Image;
            mode = std::max(mode, DkBarrier_Primitives);
        }
        if (stages & RenderBarrierStage::COMPUTE)
            mode = std::max(mode, DkBarrier_Primitives);
        if (copy)
            mode = DkBarrier_Full;
        if (mode == DkBarrier_None && textureBarriersCount == 0 && bufferBarriersCount == 0)
            mode = DkBarrier_Primitives;
        if (Deko3DGetOptions().mergeBarriers) {
            // banjo-nx (2026-10-19): held until the next command that does work (flushBarriers), merged with any
            // barrier recorded before then.
            pendingBarrierMode = pendingBarrier ? std::max(pendingBarrierMode, mode) : mode;
            pendingBarrierInvalidate |= invalidate;
            pendingBarrier = true;
            return;
        }
        emitBarrier(mode, invalidate);
    }

    void Deko3DCommandList::emitBarrier(DkBarrier mode, uint32_t invalidate) {
        // banjo-nx (2026-10-19): counted for the renderer's report; ME2 (2026-11-02): per list, added at end().
        if (mode == DkBarrier_Full)
            ++statBarriersFull;
        else if (mode == DkBarrier_Fragments)
            ++statBarriersFragments;
        else
            ++statBarriersPrimitives;
        if (invalidate & DkInvalidateFlags_Image)
            ++statBarriersImageInvalidate;
        dkCmdBufBarrier(cmd, mode, invalidate);
        pendingBarrier = false;
        pendingBarrierMode = DkBarrier_None;
        pendingBarrierInvalidate = 0;
    }

    void Deko3DCommandList::dispatch(uint32_t x, uint32_t y, uint32_t z) {
        if (!computePipeline || !computePipeline->valid)
            return;
        flushDescriptorInvalidate();
        // Compute jobs read their uniform data when they run, so the push constants go into fresh transient memory
        // per dispatch (not the graphics stages' pipelined UBO).
        if (computePushSize) {
            void *cpu;
            DkGpuAddr gpu;
            if (transientAlloc(DK_UNIFORM_BUF_ALIGNMENT, DK_UNIFORM_BUF_ALIGNMENT, &cpu, &gpu)) {
                memset(cpu, 0, DK_UNIFORM_BUF_ALIGNMENT);
                memcpy(cpu, computePush, computePushSize);
                computeUbo[PushUboSlot] = {gpu, DK_UNIFORM_BUF_ALIGNMENT};
                computeUboValid |= 1u << PushUboSlot;
                computeUboDirty = true;
            }
        }
        if (computeUboDirty) {
            for (uint32_t s = 0; s < 16; s++) {
                if (((computePipeline->uboMask & computeUboValid) >> s) & 1u)
                    dkCmdBufBindUniformBuffer(cmd, DkStage_Compute, s, computeUbo[s].addr, computeUbo[s].size);
            }
            computeUboDirty = false;
        }
        if (computeSsboDirty) {
            for (uint32_t s = 0; s < 16; s++) {
                if (((computePipeline->ssboMask & computeSsboValid) >> s) & 1u)
                    dkCmdBufBindStorageBuffer(cmd, DkStage_Compute, s, computeSsbo[s].addr, computeSsbo[s].size);
            }
            computeSsboDirty = false;
        }
        flushBarriers();
        dkCmdBufDispatchCompute(cmd, x, y, z);
        crumbRefs(*this, crumb(this, device, cmd, kCrumbDispatch, x, y, z), true);
    }

    void Deko3DCommandList::traceRays(uint32_t, uint32_t, uint32_t, RenderBufferReference, const RenderShaderBindingGroupsInfo &) {}

    // The graphics stages' constant and storage buffers each shader reads, bound for the stages that read them when
    // they changed.
    void Deko3DCommandList::bindGraphicsBuffersSlow() {
        const Deko3DGraphicsPipeline *p = graphicsPipeline;
        lastBufferPipeline = p;  // ME2 (2026-11-02): clean until a binding or the pipeline changes
        buffersDirty = false;
        lastBufferWindow = ((p->ssboMask[0] | p->ssboMask[1] | p->ssboMask[2]) & (1u << AddressWindowSlot)) != 0;
        if (lastBufferWindow)
            ++statWindowDraws;
        for (int st = 0; st < 3; st++) {
            const uint32_t stageBit = 1u << GraphicsStages[st];
            uint32_t ubo = p->uboMask[st] & graphicsUboValid;
            while (ubo) {
                const uint32_t s = uint32_t(__builtin_ctz(ubo));
                ubo &= ubo - 1;
                if (!(uboBoundStages[s] & stageBit)) {
                    dkCmdBufBindUniformBuffer(cmd, GraphicsStages[st], s, graphicsUbo[s].addr, graphicsUbo[s].size);
                    uboBoundStages[s] |= stageBit;
                }
            }
            uint32_t ssbo = p->ssboMask[st] & graphicsSsboValid;
            while (ssbo) {
                const uint32_t s = uint32_t(__builtin_ctz(ssbo));
                ssbo &= ssbo - 1;
                if (!(ssboBoundStages[s] & stageBit)) {
                    dkCmdBufBindStorageBuffer(cmd, GraphicsStages[st], s, graphicsSsbo[s].addr, graphicsSsbo[s].size);
                    ssboBoundStages[s] |= stageBit;
                }
            }
        }
    }

    // Bound textures: each graphics stage's handles from the shared constants the draw has bound (UBO binding 2), read
    // where the CPU wrote them, bound when they differ from the last ones.
    static constexpr uint32_t SharedUboSlot = 2;

    void Deko3DCommandList::bindTexturesSlow() {
        const Deko3DGraphicsPipeline *p = graphicsPipeline;
        if (!(graphicsUboValid & (1u << SharedUboSlot)))
            return;  // stays dirty
        const DkGpuAddr addr = graphicsUbo[SharedUboSlot].addr;
        // banjo-nx (2026-10-19, render-thread proposal 5): pushed shared constants: the renderer's copy.
        if (sharedWords) {
            sharedCpu = sharedWords;
            sharedBase = addr;
            sharedSize = sharedWordsSize;
        } else if (!sharedCpu || addr < sharedBase || addr >= sharedBase + sharedSize) {
            if (!device->findBuffer(addr, sharedBase, sharedSize, sharedCpu)) {
                sharedCpu = nullptr;
                static std::atomic<uint32_t> logged{0};
                if (logged.fetch_add(1) < 8)
                    logf("bound textures: no buffer holds the shared constants at 0x%" PRIx64, addr);
                return;
            }
        }
        const uint8_t *words = sharedCpu + (addr - sharedBase);
        const uint32_t limit = uint32_t(sharedBase + sharedSize - addr);
        // ME2 (2026-11-02): clean until an input changes (texturesDirty); texReadEnd = the end of the words read.
        texturesDirty = false;
        uint32_t readEnd = 0;
        for (int st = 0; st < 3; st++) {
            const auto &bindings = p->texBindings[st];
            if (bindings.empty())
                continue;
            DkResHandle handles[32];
            const uint32_t n = std::min<uint32_t>(uint32_t(bindings.size()), 32);
            bool same = n == boundTexCount[st];
            for (uint32_t k = 0; k < n; k++) {
                const Deko3DShaderUsage::TexBinding &b = bindings[k];
                uint32_t texture = 0, sampler = 0;
                if (b.textureWord + 4u <= limit) {
                    memcpy(&texture, words + b.textureWord, 4);
                    readEnd = std::max<uint32_t>(readEnd, b.textureWord + 4u);
                }
                if (b.samplerWord != Deko3DShaderUsage::SamplerNone && b.samplerWord + 4u <= limit) {
                    memcpy(&sampler, words + b.samplerWord, 4);
                    readEnd = std::max<uint32_t>(readEnd, b.samplerWord + 4u);
                }
                handles[k] = (texture & 0xFFFFFu) | (sampler & 0xFFF00000u);
                same = same && handles[k] == boundTex[st][k];
            }
            // banjo-nx (2026-10-19, GPU, txq): the sizes of the bindings the shader reads from the texture size
            // buffer (entry k for the pixel stage, 32 + k for the vertex stage), updated where they changed. Also when
            // the handles are the same: a descriptor slot may hold another texture now.
            if (p->txqMask[st]) {
                const uint32_t base = st == 2 ? 0u : 32u;
                for (uint32_t mask = p->txqMask[st]; mask;) {
                    const uint32_t k = uint32_t(__builtin_ctz(mask));
                    mask &= mask - 1;
                    if (k >= n || k >= 32)
                        continue;
                    const uint32_t id = handles[k] & 0xFFFFFu;
                    uint32_t size[4] = {0, 0, 0, 0};
                    if (boundImageSetObj && id < boundImageSetObj->imageSizes.size()) {
                        const auto &dims = boundImageSetObj->imageSizes[id];
                        size[0] = dims[0];
                        size[1] = dims[1];
                        size[2] = dims[2];
                    }
                    const uint32_t e = base + k;
                    if (((texSizeValid >> e) & 1) && !memcmp(texSizeShadow[e], size, sizeof(size)))
                        continue;
                    dkCmdBufPushConstants(cmd, device->texSizeAddr, Deko3DDevice::TexSizeSize, e * 16, 16, size);
                    memcpy(texSizeShadow[e], size, sizeof(size));
                    texSizeValid |= uint64_t(1) << e;
                }
            }
            if (same)
                continue;
            dkCmdBufBindTextures(cmd, GraphicsStages[st], 0, handles, n);
            memcpy(boundTex[st], handles, n * sizeof(DkResHandle));
            boundTexCount[st] = n;
        }
        texReadEnd = readEnd;
    }


    void Deko3DCommandList::drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t startVertex, uint32_t startInstance) {
        if (!graphicsPipeline || !graphicsPipeline->valid)
            return;
        flushDescriptorInvalidate();
        bindGraphicsBuffers();
        if (graphicsPipeline->boundTextures)
            bindTextures();
        flushBarriers();
        dkCmdBufDraw(cmd, graphicsPipeline->primitive, vertexCount, instanceCount, startVertex, startInstance);
        crumbRefs(*this, crumb(this, device, cmd, kCrumbDraw, vertexCount, instanceCount, startVertex), false);
        ++statDraws;
    }

    void Deko3DCommandList::drawIndexedInstanced(uint32_t indexCount, uint32_t instanceCount, uint32_t startIndex, int32_t baseVertex, uint32_t startInstance) {
        if (!graphicsPipeline || !graphicsPipeline->valid || !indexAddress)
            return;
        flushDescriptorInvalidate();
        bindGraphicsBuffers();
        if (graphicsPipeline->boundTextures)
            bindTextures();
        flushBarriers();
        dkCmdBufDrawIndexed(cmd, graphicsPipeline->primitive, indexCount, instanceCount, startIndex, baseVertex, startInstance);
        if (const uint32_t seq = crumb(this, device, cmd, kCrumbDrawIndexed, indexCount, instanceCount, startIndex)) {
            g_crumbs[seq & (kCrumbRing - 1)].addr = indexAddress;
            g_crumbs[seq & (kCrumbRing - 1)].add('I', 0, indexAddress, 0);
            crumbRefs(*this, seq, false);
        }
        ++statDraws;
    }

    void Deko3DCommandList::setPipeline(const RenderPipeline *pipeline) {
        const Deko3DPipeline *base = static_cast<const Deko3DPipeline *>(pipeline);
        if (base == nullptr)
            return;
        if (base->type == Deko3DPipeline::Type::Compute) {
            const Deko3DComputePipeline *p = static_cast<const Deko3DComputePipeline *>(base);
            if (p != computePipeline && p->valid) {
                dkCmdBufBindShaders(cmd, DkStageFlag_Compute, &p->shader, 1);
                computeUboDirty = computeSsboDirty = true;
            }
            computePipeline = p;
            return;
        }
        const Deko3DGraphicsPipeline *p = static_cast<const Deko3DGraphicsPipeline *>(base);
        if (p == graphicsPipeline)
            return;
        graphicsPipeline = p;
        if (!p->valid)
            return;
        ++statPipelineBinds;  // ME2 (2026-11-02): per list, added at end()
        // Shaders: rebound when any stage differs (absent stages are disabled by the bind).
        const DkShader *const *want = p->stageShaders;  // banjo-nx: kept at creation
        if (want[0] != boundShaders[0] || want[1] != boundShaders[1] || want[2] != boundShaders[2]) {
            dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, p->shaders, p->shaderCount);
            boundShaders[0] = want[0];
            boundShaders[1] = want[1];
            boundShaders[2] = want[2];
            texturesDirty = true;  // ME2 (2026-11-02): other texture bindings
            // A new program in a stage reads its constant buffers from the stage's bindings, which stay; nothing to
            // rebind.
        }
        if (p->stateHash != boundStateHash) {
            ++statStateBinds;
            // banjo-nx (2026-10-19, CPU proposal 13): only the groups whose state differs from what is bound (a group
            // the GPU already holds is a redundant command). The stencil values and the depth bias are left as they
            // are by a pipeline that does not set them (no stencil, a dynamic bias), as before; the dynamic setters
            // make their groups unknown, so the next pipeline that sets them does.
            auto changed = [&](uint32_t g) {
                if (boundGroups[g] == p->groupHash[g])
                    return false;
                boundGroups[g] = p->groupHash[g];
                return true;
            };
            if (changed(0))
                dkCmdBufBindRasterizerState(cmd, &p->rasterizer);
            if (changed(1))
                dkCmdBufBindMultisampleState(cmd, &p->multisample);
            if (changed(2))
                dkCmdBufBindColorState(cmd, &p->color);
            if (changed(3))
                dkCmdBufBindColorWriteState(cmd, &p->colorWrite);
            if (p->blendCount && changed(4)) {
                dkCmdBufBindBlendStates(cmd, 0, p->blend, p->blendCount);
                // deko3d 0.5.0's FuncAlphaDst (see blendWords): the six registers of each target again.
                for (uint32_t i = 0; i < p->blendCount; i++)
                    dkCmdBufReplayCmds(cmd, p->blendWords[i], 7);
            }
            if (changed(5))
                dkCmdBufBindDepthStencilState(cmd, &p->depthStencil);
            if (p->stencilEnabled && changed(6))
                dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, p->stencilWriteMask, p->stencilReference, p->stencilReadMask);
            if (!p->dynamicDepthBias && changed(7))
                dkCmdBufSetDepthBias(cmd, p->depthBias, p->depthBiasClamp, p->slopeScaledDepthBias);
            // Always, also with none: deko3d makes the attributes after the last one given constants and disables the
            // buffers after the last one, so a pipeline without vertex input leaves no earlier attribute fetching from
            // a buffer that may be gone. (banjo-nx: with the same attributes and buffers as bound, nothing to do.)
            if (changed(8)) {
                dkCmdBufBindVtxAttribState(cmd, p->attribs, p->attribCount);
                dkCmdBufBindVtxBufferState(cmd, p->vtxBuffers, p->vtxBufferCount);
            }
            boundStateHash = p->stateHash;
        }
    }

    void Deko3DCommandList::setComputePipelineLayout(const RenderPipelineLayout *pipelineLayout) {
        computeLayout = static_cast<const Deko3DPipelineLayout *>(pipelineLayout);
    }

    void Deko3DCommandList::setComputePushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) {
        if (!computeLayout || rangeIndex >= computeLayout->pushRanges.size())
            return;
        const RenderPushConstantRange &r = computeLayout->pushRanges[rangeIndex];
        if (size == 0)
            size = r.size;
        const uint32_t at = r.offset + offset;
        if (at + size > sizeof(computePush))
            return;
        memcpy(computePush + at, data, size);
        computePushSize = std::max(computePushSize, at + size);
    }

    // A descriptor set's tables and buffers into the bindings: the image and sampler tables are deko3d's descriptor
    // sets (one of each is bound at a time, for every stage), the buffers go to UBO / SSBO slots by the layout.
    static void bindSetTables(Deko3DCommandList &cl, const Deko3DDescriptorSet *set) {
        if (set->imageBlock) {
            const DkGpuAddr addr = dkMemBlockGetGpuAddr(set->imageBlock);
            if (addr != cl.boundImageSet || set->imageCount != cl.boundImageCount) {
                dkCmdBufBindImageDescriptorSet(cl.cmd, addr, set->imageCount);
                cl.boundImageSet = addr;
                cl.boundImageCount = set->imageCount;
                cl.texturesDirty = true;
            }
            if (cl.boundImageSetObj != set)
                cl.texturesDirty = true;  // ME2 (2026-11-02): its txq sizes
            cl.boundImageSetObj = set;  // banjo-nx (2026-10-19, txq): its sizes
        }
        if (set->samplerBlock) {
            const DkGpuAddr addr = dkMemBlockGetGpuAddr(set->samplerBlock);
            if (addr != cl.boundSamplerSet || set->samplerCount != cl.boundSamplerCount) {
                dkCmdBufBindSamplerDescriptorSet(cl.cmd, addr, set->samplerCount);
                cl.boundSamplerSet = addr;
                cl.boundSamplerCount = set->samplerCount;
                cl.texturesDirty = true;
            }
        }
    }

    static bool isConstantRange(RenderDescriptorRangeType t) {
        return t == RenderDescriptorRangeType::CONSTANT_BUFFER || t == RenderDescriptorRangeType::CONSTANT_BUFFER_DYNAMIC;
    }

    static bool isStorageRange(RenderDescriptorRangeType t) {
        switch (t) {
        case RenderDescriptorRangeType::STRUCTURED_BUFFER:
        case RenderDescriptorRangeType::READ_WRITE_STRUCTURED_BUFFER:
        case RenderDescriptorRangeType::BYTE_ADDRESS_BUFFER:
        case RenderDescriptorRangeType::READ_WRITE_BYTE_ADDRESS_BUFFER:
        case RenderDescriptorRangeType::FORMATTED_BUFFER:
        case RenderDescriptorRangeType::READ_WRITE_FORMATTED_BUFFER:
            return true;
        default:
            return false;
        }
    }

    static void bindSetBuffers(const Deko3DPipelineLayout *layout, uint32_t setIndex, const Deko3DDescriptorSet *set,
                               const uint32_t *dynamicOffsets, uint32_t dynamicOffsetsCount,
                               DkBufExtents *ubo, uint32_t &uboValid, uint32_t *uboBound,
                               DkBufExtents *ssbo, uint32_t &ssboValid, uint32_t *ssboBound) {
        if (!layout || setIndex >= layout->sets.size() || set->buffers.empty())
            return;
        uint32_t dynamicIndex = 0;
        for (const Deko3DPipelineLayout::Range &r : layout->sets[setIndex].ranges) {
            const bool constant = isConstantRange(r.type);
            const bool storage = isStorageRange(r.type);
            if (!constant && !storage)
                continue;
            for (uint32_t i = 0; i < r.count; i++) {
                const uint32_t d = r.descriptorIndex + i;
                const uint32_t slot = r.slot + i;
                if (d >= set->buffers.size() || slot >= 16)
                    break;
                DkBufExtents e = set->buffers[d];
                if (r.type == RenderDescriptorRangeType::CONSTANT_BUFFER_DYNAMIC && dynamicIndex < dynamicOffsetsCount)
                    e.addr += dynamicOffsets[dynamicIndex++];
                DkBufExtents *dst = constant ? ubo : ssbo;
                uint32_t &valid = constant ? uboValid : ssboValid;
                uint32_t *bound = constant ? uboBound : ssboBound;
                if (!(valid & (1u << slot)) || dst[slot].addr != e.addr || dst[slot].size != e.size) {
                    dst[slot] = e;
                    valid |= 1u << slot;
                    if (bound)
                        bound[slot] = 0;
                }
            }
        }
    }

    void Deko3DCommandList::setComputeDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        const Deko3DDescriptorSet *set = static_cast<const Deko3DDescriptorSet *>(descriptorSet);
        if (!set)
            return;
        bindSetTables(*this, set);
        const uint32_t uboBefore = computeUboValid, ssboBefore = computeSsboValid;
        DkBufExtents uboOld[16], ssboOld[16];
        memcpy(uboOld, computeUbo, sizeof(uboOld));
        memcpy(ssboOld, computeSsbo, sizeof(ssboOld));
        bindSetBuffers(computeLayout, setIndex, set, nullptr, 0, computeUbo, computeUboValid, nullptr, computeSsbo, computeSsboValid, nullptr);
        if (computeUboValid != uboBefore || memcmp(uboOld, computeUbo, sizeof(uboOld)) != 0)
            computeUboDirty = true;
        if (computeSsboValid != ssboBefore || memcmp(ssboOld, computeSsbo, sizeof(ssboOld)) != 0)
            computeSsboDirty = true;
    }

    void Deko3DCommandList::setGraphicsPipelineLayout(const RenderPipelineLayout *pipelineLayout) {
        graphicsLayout = static_cast<const Deko3DPipelineLayout *>(pipelineLayout);
    }

    void Deko3DCommandList::setGraphicsPushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) {
        if (!graphicsLayout || rangeIndex >= graphicsLayout->pushRanges.size())
            return;
        const RenderPushConstantRange &r = graphicsLayout->pushRanges[rangeIndex];
        if (size == 0)
            size = r.size;
        const uint32_t at = r.offset + offset;
        if (at + size > Deko3DDevice::PushSize)
            return;
        // Pipelined: draws before this one keep the old values (deko3d's push constants).
        dkCmdBufPushConstants(cmd, device->pushAddr, Deko3DDevice::PushSize, at, alignUp(size, 4), data);
    }

    void Deko3DCommandList::setGraphicsDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        const Deko3DDescriptorSet *set = static_cast<const Deko3DDescriptorSet *>(descriptorSet);
        if (!set)
            return;
        bindSetTables(*this, set);
        bindSetBuffers(graphicsLayout, setIndex, set, nullptr, 0, graphicsUbo, graphicsUboValid, uboBoundStages, graphicsSsbo, graphicsSsboValid, ssboBoundStages);
        buffersDirty = texturesDirty = true;  // ME2 (2026-11-02)
    }

    void Deko3DCommandList::setGraphicsDescriptorSetDynamic(RenderDescriptorSet *descriptorSet, uint32_t setIndex, const uint32_t *dynamicOffsets, uint32_t dynamicOffsetsCount) {
        const Deko3DDescriptorSet *set = static_cast<const Deko3DDescriptorSet *>(descriptorSet);
        if (!set)
            return;
        bindSetTables(*this, set);
        bindSetBuffers(graphicsLayout, setIndex, set, dynamicOffsets, dynamicOffsetsCount, graphicsUbo, graphicsUboValid, uboBoundStages, graphicsSsbo, graphicsSsboValid, ssboBoundStages);
        buffersDirty = texturesDirty = true;  // ME2 (2026-11-02)
    }

    void Deko3DCommandList::setGraphicsRootDescriptor(RenderBufferReference, uint32_t) {}
    void Deko3DCommandList::setRaytracingPipelineLayout(const RenderPipelineLayout *) {}
    void Deko3DCommandList::setRaytracingPushConstants(uint32_t, const void *, uint32_t, uint32_t) {}
    void Deko3DCommandList::setRaytracingDescriptorSet(RenderDescriptorSet *, uint32_t) {}

    void Deko3DCommandList::setIndexBuffer(const RenderIndexBufferView *view) {
        if (!view || !view->buffer.ref) {
            indexAddress = 0;
            return;
        }
        const Deko3DBuffer *b = static_cast<const Deko3DBuffer *>(view->buffer.ref);
        indexFormat = view->format == RenderFormat::R32_UINT ? DkIdxFormat_Uint32 : view->format == RenderFormat::R8_UINT ? DkIdxFormat_Uint8 : DkIdxFormat_Uint16;
        const DkGpuAddr addr = b->gpu + view->buffer.offset;
        if (addr != indexAddress || indexFormat != boundIndexFormat) {
            dkCmdBufBindIdxBuffer(cmd, indexFormat, addr);
            indexAddress = addr;
            boundIndexFormat = indexFormat;
        }
        // mgr-nx-deko (2026-10-22): strips restart at the format's largest index, as plume's Vulkan back end enables
        // for strips (the renderer writes that value only for a strip's reset index; no list index reaches it). Without
        // it MGR's title sword joined its strips into triangles covering the screen.
        if (restartIndexFormat != int(indexFormat)) {
            dkCmdBufSetPrimitiveRestart(cmd, true, indexFormat == DkIdxFormat_Uint32 ? 0xFFFFFFFFu
                                                   : indexFormat == DkIdxFormat_Uint8 ? 0xFFu : 0xFFFFu);
            restartIndexFormat = int(indexFormat);
        }
    }

    void Deko3DCommandList::setVertexBuffers(uint32_t startSlot, const RenderVertexBufferView *views, uint32_t viewCount, const RenderInputSlot *inputSlots) {
        // The strides are the pipeline's (as the Vulkan back end, which ignores inputSlots); a missing buffer reads the
        // device's zero buffer, as Vulkan's null buffer.
        (void)inputSlots;
        DkBufExtents extents[16];
        const uint32_t count = std::min<uint32_t>(viewCount, 16 - std::min<uint32_t>(startSlot, 16));
        for (uint32_t i = 0; i < count; i++) {
            const Deko3DBuffer *b = static_cast<const Deko3DBuffer *>(views[i].buffer.ref);
            extents[i] = (b && b->block) ? DkBufExtents{b->gpu + views[i].buffer.offset, std::max<uint32_t>(views[i].size, 4)}
                                         : DkBufExtents{device->zeroAddr, Deko3DDevice::ZeroSize};
            crumbVtx[startSlot + i] = extents[i];  // Dunwall (2026-11-13): breadcrumbs
        }
        if (count)
            dkCmdBufBindVtxBuffers(cmd, startSlot, extents, count);
    }

    // ViewportTransform registers (method 0x280 + 8 * viewport): ScaleY at +1, TranslateY at +4.
    static uint32_t floatBits(float f) {
        uint32_t u;
        memcpy(&u, &f, sizeof(u));
        return u;
    }

    void Deko3DCommandList::setViewports(const RenderViewport *vps, uint32_t count) {
        count = std::min<uint32_t>(count, 16);
        bool flipped = false;
        for (uint32_t i = 0; i < count; i++) {
            const RenderViewport &v = vps[i];
            DkViewport &d = viewports[i];
            // A negative height is a flipped viewport (D3D's and Vulkan's); deko3d derives its clip rectangle from the
            // height, so it gets the positive one and the transform's y is written after (below).
            d.x = v.x;
            d.width = v.width;
            d.y = v.height < 0.0f ? v.y + v.height : v.y;
            d.height = std::fabs(v.height);
            d.near = v.minDepth;
            d.far = v.maxDepth;
            flipped = flipped || v.height < 0.0f;
        }
        viewportCount = count;
        dkCmdBufSetViewports(cmd, 0, viewports, count);
        if (flipped) {
            for (uint32_t i = 0; i < count; i++) {
                if (vps[i].height >= 0.0f)
                    continue;
                // deko3d's transform with the upper-left origin: scaleY = -h/2, translateY = y + h/2 (y and h of the
                // positive viewport). The flipped one mirrors it: +h/2 around the same centre.
                const float half = 0.5f * viewports[i].height;
                const uint32_t words[2] = {(1u << 29) | (1u << 16) | (0x281u + 8u * i), floatBits(half)};
                dkCmdBufReplayCmds(cmd, words, 2);
            }
        }
    }

    void Deko3DCommandList::setScissors(const RenderRect *rects, uint32_t count) {
        count = std::min<uint32_t>(count, 16);
        for (uint32_t i = 0; i < count; i++) {
            const RenderRect &r = rects[i];
            DkScissor &s = scissors[i];
            s.x = uint32_t(std::max(r.left, 0));
            s.y = uint32_t(std::max(r.top, 0));
            s.width = uint32_t(std::max(r.right - std::max(r.left, 0), 0));
            s.height = uint32_t(std::max(r.bottom - std::max(r.top, 0), 0));
        }
        scissorCount = count;
        dkCmdBufSetScissors(cmd, 0, scissors, count);
    }

    void Deko3DCommandList::restoreScissors() {
        if (scissorCount)
            dkCmdBufSetScissors(cmd, 0, scissors, scissorCount);
        else {
            const DkScissor all = {0, 0, 16384, 16384};
            dkCmdBufSetScissors(cmd, 0, &all, 1);
        }
    }

    // The framebuffer sRGB register (Maxwell 0x56E) deko3d 0.5.0 never writes (SwitchWakerHD).
    static void writeFramebufferSrgb(DkCmdBuf cmd, bool srgb) {
        const uint32_t words[2] = {(1u << 29) | (1u << 16) | 0x56Eu, srgb ? 1u : 0u};
        dkCmdBufReplayCmds(cmd, words, 2);
    }

    // ME3 port 351 (Deko3DOptions::srgbRegisterKept): written when it changes in this list, or always when off.
    void Deko3DCommandList::setFramebufferSrgb(bool srgb) {
        if (!Deko3DGetOptions().srgbRegisterKept) {
            writeFramebufferSrgb(cmd, srgb);
            return;
        }
        const uint8_t value = srgb ? 1u : 0u;
        if (srgbSet != value) {
            writeFramebufferSrgb(cmd, srgb);
            srgbSet = value;
        }
    }

    void Deko3DCommandList::setFramebuffer(const RenderFramebuffer *fb) {
        // Bound every time: an application can free a framebuffer and make another at the same address.
        const Deko3DFramebuffer *f = static_cast<const Deko3DFramebuffer *>(fb);
        framebuffer = f;
        if (!f)
            return;
#if defined(PLUME_DEKO3D_GUARDS)
        if (g_traceTargets.fetch_add(1) < 40)
            logf("trace targets: %u colour (%ux%u, format %d%s), depth %s", f->colorCount, f->width, f->height,
                 f->colorCount ? int(f->colors[0].format ? f->colors[0].format : f->colors[0].pImage ? 0 : -1) : -1,
                 f->colorCount && f->srgb[0] ? ", sRGB" : "", f->hasDepth ? "yes" : "no");
#endif
        const DkImageView *colors[8];
        for (uint32_t i = 0; i < f->colorCount; i++)
            colors[i] = &f->colors[i];
        flushBarriers();
        dkCmdBufBindRenderTargets(cmd, colors, f->colorCount, f->hasDepth ? &f->depth : nullptr);
        setFramebufferSrgb(f->colorCount && f->srgb[0]);  // port 351
    }

    void Deko3DCommandList::setDepthBias(float depthBias, float depthBiasClamp, float slopeScaledDepthBias) {
        dkCmdBufSetDepthBias(cmd, depthBias, depthBiasClamp, slopeScaledDepthBias);
        boundGroups[7] = 0;  // banjo-nx (2026-10-19): unknown for the next pipeline that sets a bias
    }

    void Deko3DCommandList::setStencilReference(uint32_t reference) {
        const Deko3DGraphicsPipeline *p = graphicsPipeline;
        dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, p ? p->stencilWriteMask : 0xFF, uint8_t(reference), p ? p->stencilReadMask : 0xFF);
        boundGroups[6] = 0;  // banjo-nx (2026-10-19): unknown for the next pipeline that sets the stencil values
    }

    void Deko3DCommandList::clearColor(uint32_t attachmentIndex, RenderColor color, const RenderRect *rects, uint32_t rectsCount) {
#if defined(PLUME_DEKO3D_GUARDS)
        if (g_traceClears.fetch_add(1) < 40) {
            const Deko3DFramebuffer *f = framebuffer;
            logf("trace clear: target %u of %u (%ux%u, image format %d) to (%.3f %.3f %.3f %.3f), %u rects%s", attachmentIndex,
                 f ? f->colorCount : 0, f ? f->width : 0, f ? f->height : 0,
                 f && attachmentIndex < f->colorCount ? int(f->colors[attachmentIndex].pImage ? 0 : -1) : -2, color.r, color.g,
                 color.b, color.a, rectsCount, rectsCount ? "" : " (whole target)");
        }
#endif
        // deko3d's clears go through scissor 0 (it enables the clear's scissor flag): a rectangle is a scissor.
        if (rectsCount == 0) {
            const DkScissor all = {0, 0, 16384, 16384};
            dkCmdBufSetScissors(cmd, 0, &all, 1);
            flushBarriers();
            dkCmdBufClearColorFloat(cmd, attachmentIndex, DkColorMask_RGBA, color.r, color.g, color.b, color.a);
            crumb(this, device, cmd, kCrumbClearColor, attachmentIndex, 0, 0);
        }
        else {
            for (uint32_t i = 0; i < rectsCount; i++) {
                const RenderRect &r = rects[i];
                const DkScissor s = {uint32_t(std::max(r.left, 0)), uint32_t(std::max(r.top, 0)),
                                     uint32_t(std::max(r.right - r.left, 0)), uint32_t(std::max(r.bottom - r.top, 0))};
                dkCmdBufSetScissors(cmd, 0, &s, 1);
                flushBarriers();
                dkCmdBufClearColorFloat(cmd, attachmentIndex, DkColorMask_RGBA, color.r, color.g, color.b, color.a);
                crumb(this, device, cmd, kCrumbClearColor, attachmentIndex, 0, 0);
            }
        }
        restoreScissors();
    }

    void Deko3DCommandList::clearDepthStencil(bool clearDepth, bool clearStencil, float depthValue, uint32_t stencilValue, const RenderRect *rects, uint32_t rectsCount) {
        if (rectsCount == 0) {
            const DkScissor all = {0, 0, 16384, 16384};
            dkCmdBufSetScissors(cmd, 0, &all, 1);
            flushBarriers();
            dkCmdBufClearDepthStencil(cmd, clearDepth, depthValue, clearStencil ? 0xFF : 0, uint8_t(stencilValue));
            crumb(this, device, cmd, kCrumbClearDepth, 0, 0, 0);
        }
        else {
            for (uint32_t i = 0; i < rectsCount; i++) {
                const RenderRect &r = rects[i];
                const DkScissor s = {uint32_t(std::max(r.left, 0)), uint32_t(std::max(r.top, 0)),
                                     uint32_t(std::max(r.right - r.left, 0)), uint32_t(std::max(r.bottom - r.top, 0))};
                dkCmdBufSetScissors(cmd, 0, &s, 1);
                flushBarriers();
                dkCmdBufClearDepthStencil(cmd, clearDepth, depthValue, clearStencil ? 0xFF : 0, uint8_t(stencilValue));
                crumb(this, device, cmd, kCrumbClearDepth, 0, 0, 0);
            }
        }
        restoreScissors();
    }

    void Deko3DCommandList::copyBufferRegion(RenderBufferReference dst, RenderBufferReference src, uint64_t size) {
        const Deko3DBuffer *d = static_cast<const Deko3DBuffer *>(dst.ref);
        const Deko3DBuffer *s = static_cast<const Deko3DBuffer *>(src.ref);
        if (!d || !s || size == 0)
            return;
        flushBarriers();
        GetDeko3DStats().copyBuffer.store(GetDeko3DStats().copyBuffer.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // banjo-nx (2026-10-19)
        dkCmdBufCopyBuffer(cmd, s->gpu + src.offset, d->gpu + dst.offset, uint32_t(size));
        crumb(this, device, cmd, kCrumbCopyBuffer, uint32_t(size), 0, 0);
    }

    static DkImageView subresourceView(const Deko3DTexture *t, uint32_t mip, uint32_t layer) {
        DkImageView v = t->defaultView();
        v.mipLevelOffset = uint8_t(mip);
        v.mipLevelCount = 1;
        if (t->type == DkImageType_2DArray || t->type == DkImageType_Cubemap || t->type == DkImageType_CubemapArray ||
            t->type == DkImageType_1DArray || t->type == DkImageType_2DMSArray) {
            v.layerOffset = uint16_t(layer);
            v.layerCount = 1;
        }
        return v;
    }

    static uint32_t mipDim(uint32_t d, uint32_t mip) { return std::max<uint32_t>(d >> mip, 1); }

    // Bytes per block of a plume format, and its block width (1 for uncompressed).
    static uint32_t blockBytes(RenderFormat f) {
        switch (f) {
        case RenderFormat::BC1_TYPELESS: case RenderFormat::BC1_UNORM: case RenderFormat::BC1_UNORM_SRGB:
        case RenderFormat::BC4_TYPELESS: case RenderFormat::BC4_UNORM: case RenderFormat::BC4_SNORM:
            return 8;
        case RenderFormat::BC2_TYPELESS: case RenderFormat::BC2_UNORM: case RenderFormat::BC2_UNORM_SRGB:
        case RenderFormat::BC3_TYPELESS: case RenderFormat::BC3_UNORM: case RenderFormat::BC3_UNORM_SRGB:
        case RenderFormat::BC5_TYPELESS: case RenderFormat::BC5_UNORM: case RenderFormat::BC5_SNORM:
        case RenderFormat::BC6H_TYPELESS: case RenderFormat::BC6H_UF16: case RenderFormat::BC6H_SF16:
        case RenderFormat::BC7_TYPELESS: case RenderFormat::BC7_UNORM: case RenderFormat::BC7_UNORM_SRGB:
            return 16;
        default:
            return RenderFormatSize(f);
        }
    }

    void Deko3DCommandList::copyTextureRegion(const RenderTextureCopyLocation &dstLoc, const RenderTextureCopyLocation &srcLoc, uint32_t dstX, uint32_t dstY, uint32_t dstZ, const RenderBox *srcBox) {
#if defined(PLUME_DEKO3D_GUARDS)
        if (g_traceCopies.fetch_add(1) < 60) {
            auto describe = [](const RenderTextureCopyLocation &l, char *out, size_t n) {
                if (l.type == RenderTextureCopyType::PLACED_FOOTPRINT)
                    snprintf(out, n, "buffer (%ux%u, format %d, row %u texels)", l.placedFootprint.width, l.placedFootprint.height,
                             int(l.placedFootprint.format), l.placedFootprint.rowWidth);
                else {
                    const Deko3DTexture *t = static_cast<const Deko3DTexture *>(l.texture);
                    snprintf(out, n, "texture %p (%ux%u, format %d, mip %u layer %u)", (const void *)t, t ? t->desc.width : 0,
                             t ? t->desc.height : 0, t ? int(t->desc.format) : -1, l.subresource.mipLevel, l.subresource.arrayIndex);
                }
            };
            char a[160], b[160];
            describe(srcLoc, a, sizeof(a));
            describe(dstLoc, b, sizeof(b));
            logf("trace copy: %s -> %s at (%u, %u, %u)%s", a, b, dstX, dstY, dstZ, srcBox ? " (box)" : "");
        }
#endif
        if (dstLoc.type == RenderTextureCopyType::SUBRESOURCE && srcLoc.type == RenderTextureCopyType::PLACED_FOOTPRINT) {
            const Deko3DTexture *t = static_cast<const Deko3DTexture *>(dstLoc.texture);
            const Deko3DBuffer *b = static_cast<const Deko3DBuffer *>(srcLoc.buffer);
            if (!t || !t->valid || !b)
                return;
            const auto &fp = srcLoc.placedFootprint;
            const uint32_t bw = RenderFormatBlockWidth(t->desc.format);
            const uint32_t rowBytes = (fp.rowWidth + bw - 1) / bw * blockBytes(t->desc.format);
            const uint32_t rows = (fp.height + bw - 1) / bw;
            const DkCopyBuf src = {b->gpu + fp.offset, rowBytes, rowBytes * rows};
            DkImageView v = subresourceView(t, dstLoc.subresource.mipLevel, dstLoc.subresource.arrayIndex);
            const bool layered = t->type == DkImageType_3D;
            const DkImageRect rect = {dstX, dstY, layered ? dstZ : 0, fp.width, fp.height, std::max<uint32_t>(fp.depth, 1)};
            flushBarriers();
            GetDeko3DStats().copyUpload.store(GetDeko3DStats().copyUpload.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // banjo-nx (2026-10-19)
            dkCmdBufCopyBufferToImage(cmd, &src, &v, &rect, 0);
            if (const uint32_t seq = crumb(this, device, cmd, kCrumbBufferToImage, rect.width, rect.height, uint32_t(t->desc.format))) {
                Crumb &e = g_crumbs[seq & (kCrumbRing - 1)];
                e.addr = src.addr;
                e.addr2 = t->alloc.block ? dkMemBlockGetGpuAddr(t->alloc.block) + t->alloc.offset : 0;
                e.add('B', 0, e.addr, src.imageHeight);
                e.add('X', dstLoc.subresource.mipLevel, e.addr2, t->alloc.size);
            }
            invalidateZcullAfterCopy(t);  // banjo-nx (2026-10-18): an upload into a depth target, the same as a copy
        }
        else if (dstLoc.type == RenderTextureCopyType::PLACED_FOOTPRINT && srcLoc.type == RenderTextureCopyType::SUBRESOURCE) {
            const Deko3DTexture *t = static_cast<const Deko3DTexture *>(srcLoc.texture);
            const Deko3DBuffer *b = static_cast<const Deko3DBuffer *>(dstLoc.buffer);
            if (!t || !t->valid || !b)
                return;
            const auto &fp = dstLoc.placedFootprint;
            const uint32_t bw = RenderFormatBlockWidth(t->desc.format);
            const uint32_t rowBytes = (fp.rowWidth + bw - 1) / bw * blockBytes(t->desc.format);
            const uint32_t rows = (fp.height + bw - 1) / bw;
            const DkCopyBuf dst = {b->gpu + fp.offset, rowBytes, rowBytes * rows};
            DkImageView v = subresourceView(t, srcLoc.subresource.mipLevel, srcLoc.subresource.arrayIndex);
            DkImageRect rect;
            if (srcBox)
                rect = {uint32_t(srcBox->left), uint32_t(srcBox->top), uint32_t(srcBox->front), uint32_t(srcBox->right - srcBox->left),
                        uint32_t(srcBox->bottom - srcBox->top), uint32_t(std::max(srcBox->back - srcBox->front, 1))};
            else
                rect = {0, 0, 0, fp.width, fp.height, std::max<uint32_t>(fp.depth, 1)};
            // The copy engine finishes, and its writes leave the GPU's L2, before the CPU reads them (after a fence).
            flushBarriers();
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            flushBarriers();
            GetDeko3DStats().copyReadback.store(GetDeko3DStats().copyReadback.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // banjo-nx (2026-10-19)
            dkCmdBufCopyImageToBuffer(cmd, &v, &rect, &dst, 0);
            crumb(this, device, cmd, kCrumbImageToBuffer, rect.width, rect.height, 0);
            flushBarriers();
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
        }
        else {
            const Deko3DTexture *dt = static_cast<const Deko3DTexture *>(dstLoc.texture);
            const Deko3DTexture *st = static_cast<const Deko3DTexture *>(srcLoc.texture);
            if (!dt || !st || !dt->valid || !st->valid)
                return;
            DkImageView dv = subresourceView(dt, dstLoc.subresource.mipLevel, dstLoc.subresource.arrayIndex);
            DkImageView sv = subresourceView(st, srcLoc.subresource.mipLevel, srcLoc.subresource.arrayIndex);
            DkImageRect srect;
            if (srcBox)
                srect = {uint32_t(srcBox->left), uint32_t(srcBox->top), uint32_t(srcBox->front), uint32_t(srcBox->right - srcBox->left),
                         uint32_t(srcBox->bottom - srcBox->top), uint32_t(std::max(srcBox->back - srcBox->front, 1))};
            else
                srect = {0, 0, 0, mipDim(st->desc.width, srcLoc.subresource.mipLevel), mipDim(st->desc.height, srcLoc.subresource.mipLevel),
                         st->type == DkImageType_3D ? mipDim(st->desc.depth, srcLoc.subresource.mipLevel) : 1};
            const DkImageRect drect = {dstX, dstY, dt->type == DkImageType_3D ? dstZ : 0, srect.width, srect.height, srect.depth};
            flushBarriers();
            GetDeko3DStats().copyImage.store(GetDeko3DStats().copyImage.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // banjo-nx (2026-10-19)
            dkCmdBufCopyImage(cmd, &sv, &srect, &dv, &drect, 0);
            crumb(this, device, cmd, kCrumbCopyImage, drect.width, drect.height, 0);
            invalidateZcullAfterCopy(dt);
        }
    }

    void Deko3DCommandList::invalidateZcullAfterCopy(const Deko3DTexture *dst) {
        // banjo-nx (2026-10-18): deko3d drops the Zcull data only when another depth target is bound; a copy into the
        // bound one (the copy engine does not update Zcull) leaves it describing the old depth, which would cull draws
        // the new depth passes.
        // Dunwall (2026-11-13): the braces were missing, so every texture upload dropped the Zcull data.
        if (Deko3DGetOptions().zcull && (dst->desc.flags & RenderTextureFlag::DEPTH_TARGET)) {
            flushBarriers();
            dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Zcull);
        }
    }

    void Deko3DCommandList::invalidateZcull() {
        flushBarriers();
        dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Zcull);
    }

    void Deko3DCommandList::copyBuffer(const RenderBuffer *dst, const RenderBuffer *src) {
        const Deko3DBuffer *d = static_cast<const Deko3DBuffer *>(dst);
        const Deko3DBuffer *s = static_cast<const Deko3DBuffer *>(src);
        if (!d || !s)
            return;
        flushBarriers();
        GetDeko3DStats().copyBuffer.store(GetDeko3DStats().copyBuffer.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // banjo-nx (2026-10-19)
        dkCmdBufCopyBuffer(cmd, s->gpu, d->gpu, uint32_t(std::min(d->desc.size, s->desc.size)));
        crumb(this, device, cmd, kCrumbCopyBuffer, uint32_t(std::min(d->desc.size, s->desc.size)), 1, 0);
    }

    void Deko3DCommandList::copyTexture(const RenderTexture *dst, const RenderTexture *src) {
        const Deko3DTexture *dt = static_cast<const Deko3DTexture *>(dst);
        const Deko3DTexture *st = static_cast<const Deko3DTexture *>(src);
        if (!dt || !st || !dt->valid || !st->valid)
            return;
        const uint32_t levels = std::min(std::max<uint32_t>(dt->desc.mipLevels, 1), std::max<uint32_t>(st->desc.mipLevels, 1));
        const uint32_t layers = std::max<uint32_t>(std::min(dt->desc.arraySize, st->desc.arraySize), 1);
        for (uint32_t m = 0; m < levels; m++) {
            for (uint32_t l = 0; l < layers; l++) {
                DkImageView dv = subresourceView(dt, m, l);
                DkImageView sv = subresourceView(st, m, l);
                const DkImageRect r = {0, 0, 0, mipDim(st->desc.width, m), mipDim(st->desc.height, m),
                                       st->type == DkImageType_3D ? mipDim(st->desc.depth, m) : 1};
                flushBarriers();
                GetDeko3DStats().copyImage.store(GetDeko3DStats().copyImage.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // banjo-nx (2026-10-19)
                dkCmdBufCopyImage(cmd, &sv, &r, &dv, &r, 0);
                crumb(this, device, cmd, kCrumbCopyImage, r.width, r.height, 1);
            }
        }
        invalidateZcullAfterCopy(dt);
    }

    void Deko3DCommandList::resolveTexture(const RenderTexture *dst, const RenderTexture *src) {
        const Deko3DTexture *dt = static_cast<const Deko3DTexture *>(dst);
        const Deko3DTexture *st = static_cast<const Deko3DTexture *>(src);
        if (!dt || !st || !dt->valid || !st->valid)
            return;
        DkImageView dv = dt->defaultView();
        DkImageView sv = st->defaultView();
        flushBarriers();
        GetDeko3DStats().copyResolve.store(GetDeko3DStats().copyResolve.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // banjo-nx (2026-10-19)
        dkCmdBufResolveImage(cmd, &sv, &dv);
        crumb(this, device, cmd, kCrumbResolve, 0, 0, 0);
        invalidateZcullAfterCopy(dt);
    }

    void Deko3DCommandList::resolveTextureRegion(const RenderTexture *dst, uint32_t dstX, uint32_t dstY, const RenderTexture *src, const RenderRect *srcRect, RenderResolveMode) {
        const Deko3DTexture *dt = static_cast<const Deko3DTexture *>(dst);
        const Deko3DTexture *st = static_cast<const Deko3DTexture *>(src);
        if (!dt || !st || !dt->valid || !st->valid)
            return;
        const bool whole = dstX == 0 && dstY == 0 && dt->desc.width == st->desc.width && dt->desc.height == st->desc.height &&
                           (!srcRect || (srcRect->left == 0 && srcRect->top == 0 && uint32_t(srcRect->right) == st->desc.width &&
                                         uint32_t(srcRect->bottom) == st->desc.height));
        if (whole) {
            resolveTexture(dst, src);
            return;
        }
        // A region: the 2D engine's blit of the multisampled source (it averages the samples it covers).
        DkImageView dv = dt->defaultView();
        DkImageView sv = st->defaultView();
        const RenderRect r = srcRect ? *srcRect : RenderRect(0, 0, int32_t(st->desc.width), int32_t(st->desc.height));
        const DkImageRect srect = {uint32_t(r.left), uint32_t(r.top), 0, uint32_t(r.right - r.left), uint32_t(r.bottom - r.top), 1};
        const DkImageRect drect = {dstX, dstY, 0, srect.width, srect.height, 1};
        flushBarriers();
        GetDeko3DStats().copyBlit.store(GetDeko3DStats().copyBlit.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // banjo-nx (2026-10-19)
        dkCmdBufBlitImage(cmd, &sv, &srect, &dv, &drect, DkBlitFlag_FilterLinear, 0);
        crumb(this, device, cmd, kCrumbBlit, drect.width, drect.height, 0);
        invalidateZcullAfterCopy(dt);
    }

    void Deko3DCommandList::buildBottomLevelAS(const RenderAccelerationStructure *, RenderBufferReference, const RenderBottomLevelASBuildInfo &) {}
    void Deko3DCommandList::buildTopLevelAS(const RenderAccelerationStructure *, RenderBufferReference, RenderBufferReference, const RenderTopLevelASBuildInfo &) {}
    // Ultimate base port 558 (watchdogs-nx 8b9573a9, Deko3DOptions::discardClears): renut discards a target it has just
    // made (no defined content); a deko3d image is not cleared when made, so it held another image's leftovers (Watch
    // Dogs' and Far Cry 4's menus: old tiles as stripes on the console). Cleared here (colour 0; depth 1, stencil 0xFF)
    // through its own binding, then the bound framebuffer again. me3-nx: no depth decompression after it (this plume
    // has no dkCmdBufResolveDepthValues anywhere; item 09), as for every other depth clear here.
    void Deko3DCommandList::discardTexture(const RenderTexture *texture) {
        if (!Deko3DGetOptions().discardClears)
            return;
        const Deko3DTexture *t = static_cast<const Deko3DTexture *>(texture);
        if (!t || !t->valid || (t->type != DkImageType_2D && t->type != DkImageType_2DMS))
            return;
        const bool depth = (t->desc.flags & RenderTextureFlag::DEPTH_TARGET) != 0;
        if (!depth && !(t->desc.flags & RenderTextureFlag::RENDER_TARGET))
            return;
        flushBarriers();
        const DkImageView view = t->defaultView();
        if (depth) {
            dkCmdBufBindRenderTargets(cmd, nullptr, 0, &view);
        } else {
            const DkImageView *colors[1] = {&view};
            dkCmdBufBindRenderTargets(cmd, colors, 1, nullptr);
        }
        const DkScissor all = {0, 0, 16384, 16384};
        dkCmdBufSetScissors(cmd, 0, &all, 1);
        if (depth) {
            dkCmdBufClearDepthStencil(cmd, true, 1.0f, 0xFF, 0);
            crumb(this, device, cmd, kCrumbClearDepth, 0, 0, 0);
        } else {
            dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 0.0f);
            crumb(this, device, cmd, kCrumbClearColor, 0, 0, 0);
        }
        restoreScissors();
        if (const Deko3DFramebuffer *f = framebuffer) {
            const DkImageView *colors[8];
            for (uint32_t i = 0; i < f->colorCount; i++)
                colors[i] = &f->colors[i];
            dkCmdBufBindRenderTargets(cmd, colors, f->colorCount, f->hasDepth ? &f->depth : nullptr);
            setFramebufferSrgb(f->colorCount && f->srgb[0]);  // port 351
        } else {
            dkCmdBufBindRenderTargets(cmd, nullptr, 0, nullptr);
        }
        Deko3DStats &st = GetDeko3DStats();
        st.discardClears.store(st.discardClears.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    void Deko3DCommandList::resetQueryPool(const RenderQueryPool *, uint32_t, uint32_t) {}

    void Deko3DCommandList::writeTimestamp(const RenderQueryPool *queryPool, uint32_t queryIndex) {
        const Deko3DQueryPool *pool = static_cast<const Deko3DQueryPool *>(queryPool);
        if (!pool || !pool->block || queryIndex >= pool->results.size())
            return;
        // The timestamp when the work before it has finished (bottom of the pipe), as Vulkan's.
        flushBarriers();
        dkCmdBufReportCounter(cmd, DkCounter_Timestamp, dkMemBlockGetGpuAddr(pool->block) + uint64_t(queryIndex) * 16);
    }

    // ME2 (2026-10-27, me2_occlusion_queries): the SamplesPassed counter before and after the commands in between.
    void Deko3DCommandList::beginOcclusionQuery(const RenderQueryPool *queryPool, uint32_t queryIndex) {
        const Deko3DOcclusionQueryPool *pool = static_cast<const Deko3DOcclusionQueryPool *>(queryPool);
        if (!pool || !pool->block || queryIndex >= pool->count)
            return;
        flushBarriers();
        dkCmdBufReportCounter(cmd, DkCounter_SamplesPassed, dkMemBlockGetGpuAddr(pool->block) + uint64_t(queryIndex) * 32);
    }

    void Deko3DCommandList::endOcclusionQuery(const RenderQueryPool *queryPool, uint32_t queryIndex) {
        const Deko3DOcclusionQueryPool *pool = static_cast<const Deko3DOcclusionQueryPool *>(queryPool);
        if (!pool || !pool->block || queryIndex >= pool->count)
            return;
        dkCmdBufReportCounter(cmd, DkCounter_SamplesPassed, dkMemBlockGetGpuAddr(pool->block) + uint64_t(queryIndex) * 32 + 16);
    }

    void Deko3DCommandList::setBlendConstant(const float rgba[4]) {
        if (memcmp(blendConstant, rgba, sizeof(blendConstant)) == 0)
            return;
        memcpy(blendConstant, rgba, sizeof(blendConstant));
        dkCmdBufSetBlendConst(cmd, rgba[0], rgba[1], rgba[2], rgba[3]);
    }

    bool Deko3DBindMemExport(RenderCommandList *commandList, const RenderBuffer *buffer) {
        Deko3DCommandList *cl = static_cast<Deko3DCommandList *>(commandList);
        const Deko3DBuffer *b = static_cast<const Deko3DBuffer *>(buffer);
        if (!cl || !b || !b->block)
            return false;
        constexpr uint32_t slot = 14;
        const DkBufExtents e = {b->gpu, uint32_t(std::min<uint64_t>(b->desc.size, 0xFFFFF000u))};
        if (!(cl->graphicsSsboValid & (1u << slot)) || cl->graphicsSsbo[slot].addr != e.addr || cl->graphicsSsbo[slot].size != e.size) {
            cl->graphicsSsbo[slot] = e;
            cl->graphicsSsboValid |= 1u << slot;
            cl->ssboBoundStages[slot] = 0;
            cl->buffersDirty = true;
        }
        return true;
    }

    bool Deko3DBindFetchData(RenderCommandList *commandList, uint64_t address, uint32_t size) {
        Deko3DCommandList *cl = static_cast<Deko3DCommandList *>(commandList);
        if (!cl || !address)
            return false;
        const DkBufExtents e = {address, std::max<uint32_t>(alignUp(std::min(size, 0xFFFFF000u), 16), 16)};
        if (!(cl->graphicsSsboValid & (1u << AddressWindowSlot)) || cl->graphicsSsbo[AddressWindowSlot].addr != e.addr ||
            cl->graphicsSsbo[AddressWindowSlot].size != e.size) {
            cl->graphicsSsbo[AddressWindowSlot] = e;
            cl->graphicsSsboValid |= 1u << AddressWindowSlot;
            cl->ssboBoundStages[AddressWindowSlot] = 0;
            cl->buffersDirty = true;
        }
        return true;
    }

    bool Deko3DBindUniform(RenderCommandList *commandList, uint32_t slot, uint64_t address, uint32_t size) {
        Deko3DCommandList *cl = static_cast<Deko3DCommandList *>(commandList);
        if (!cl || !address || slot >= 16)
            return false;
        const DkBufExtents e = {address, size};
        if (!(cl->graphicsUboValid & (1u << slot)) || cl->graphicsUbo[slot].addr != e.addr || cl->graphicsUbo[slot].size != e.size) {
            cl->graphicsUbo[slot] = e;
            cl->graphicsUboValid |= 1u << slot;
            cl->uboBoundStages[slot] = 0;
            cl->buffersDirty = true;
            if (slot == SharedUboSlot)
                cl->texturesDirty = true;
        }
        return true;
    }

    bool Deko3DPushUniform(RenderCommandList *commandList, uint64_t address, uint32_t uboSize, uint32_t offset,
                           const void *data, uint32_t size) {
        Deko3DCommandList *cl = static_cast<Deko3DCommandList *>(commandList);
        if (!cl || !address || !size || offset + size > uboSize)
            return false;
        // Pipelined: the draws recorded before it read the old values (as setGraphicsPushConstants' updates). In pieces
        // of at most 1 KB: Ryujinx stages one update packet in a 512-word buffer and throws on a longer one (emulator
        // run 60: "Destination is too short" in ConstantBufferUpdater.Update, the GPU thread gone); the console takes
        // either, and consecutive pieces cost a few command words each.
        // ME2 (2026-11-02): a push into the bound shared constants below the end of the words the last texture bind
        // read: the textures are bound again.
        if (offset < cl->texReadEnd && (cl->graphicsUboValid & (1u << SharedUboSlot)) &&
            cl->graphicsUbo[SharedUboSlot].addr == address)
            cl->texturesDirty = true;
        // ME2 backport from the Dunwall port (2026-11-09): the UBO size rounded up to DK_UNIFORM_BUF_ALIGNMENT. The
        // release deko3d rounds it the same way (the same command words); the debug library stops at the first
        // unaligned size ("misaligned size: uboSize").
        const uint32_t selectSize = alignUp(uboSize, DK_UNIFORM_BUF_ALIGNMENT);
        constexpr uint32_t kPiece = 1024;
        const uint8_t *bytes = static_cast<const uint8_t *>(data);
        for (uint32_t done = 0; done < size;) {
            const uint32_t n = std::min(kPiece, size - done);
            dkCmdBufPushConstants(cl->cmd, address, selectSize, offset + done, alignUp(n, 4), bytes + done);
            done += n;
        }
        return true;
    }

    bool Deko3DSetSharedWords(RenderCommandList *commandList, const void *cpu, uint32_t size) {
        Deko3DCommandList *cl = static_cast<Deko3DCommandList *>(commandList);
        if (!cl)
            return false;
        if (cl->sharedWords != cpu || cl->sharedWordsSize != size)
            cl->texturesDirty = true;  // ME2 (2026-11-02)
        cl->sharedWords = static_cast<const uint8_t *>(cpu);
        cl->sharedWordsSize = size;
        if (!cpu)
            cl->sharedCpu = nullptr;  // looked up again where the bound buffer is
        return true;
    }

    bool Deko3DInvalidateZcull(RenderCommandList *commandList) {
        if (!commandList)
            return false;
        static_cast<Deko3DCommandList *>(commandList)->invalidateZcull();
        return true;
    }

    bool Deko3DSetBlendConstant(RenderCommandList *commandList, const float rgba[4]) {
        if (!commandList)
            return false;
        static_cast<Deko3DCommandList *>(commandList)->setBlendConstant(rgba);
        return true;
    }

    // ---- Deko3DCommandQueue

    // A GPU self-test of the frame capture's path (debug builds): a render target cleared to a known colour, copied to a
    // buffer by the copy engine, read back by the CPU; with and without hardware compression. Logs the first pixel.
    static void readbackSelfTest(Deko3DDevice *device) {
        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, device->dk);
        DkCmdBuf cmd = dkCmdBufCreate(&cm);
        DkMemBlock cmdMem = device->makeBlock(64u << 10, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "self-test commands");
        DkMemBlock out = device->makeBlock(64u << 10, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "self-test readback");
        for (int compressed = 0; compressed < 2; compressed++) {
            DkImageLayoutMaker m;
            dkImageLayoutMakerDefaults(&m, device->dk);
            m.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine | (compressed ? DkImageFlags_HwCompression : 0);
            m.format = DkImageFormat_RGBA8_Unorm;
            m.dimensions[0] = 64;
            m.dimensions[1] = 64;
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &m);
            const uint32_t size = uint32_t(dkImageLayoutGetSize(&layout));
            DkMemBlock imgMem = device->makeBlock(alignUp(size, 1u << 16), DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, "self-test image");
            DkImage image;
            dkImageInitialize(&image, &layout, imgMem, 0);
            memset(dkMemBlockGetCpuAddr(out), 0x11, 64 * 64 * 4);
            dkCmdBufClear(cmd);
            dkCmdBufAddMemory(cmd, cmdMem, 0, 64u << 10);
            DkImageView view;
            dkImageViewDefaults(&view, &image);
            dkCmdBufBindRenderTarget(cmd, &view, nullptr);
            const DkScissor all = {0, 0, 64, 64};
            dkCmdBufSetScissors(cmd, 0, &all, 1);
            dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.25f, 0.5f, 0.75f, 1.0f);
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            const DkImageRect rect = {0, 0, 0, 64, 64, 1};
            const DkCopyBuf dst = {dkMemBlockGetGpuAddr(out), 64 * 4, 64 * 64 * 4};
            GetDeko3DStats().copyReadback.store(GetDeko3DStats().copyReadback.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // banjo-nx (2026-10-19)
            dkCmdBufCopyImageToBuffer(cmd, &view, &rect, &dst, 0);
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
            DkFence fence{};
            dkCmdBufSignalFence(cmd, &fence, true);
            dkQueueSubmitCommands(device->queue, dkCmdBufFinishList(cmd));
            dkQueueFlush(device->queue);
            const DkResult r = dkFenceWait(&fence, 2'000'000'000ll);
            const uint8_t *px = static_cast<const uint8_t *>(dkMemBlockGetCpuAddr(out));
            logf("self-test (%s render target): clear (0.25, 0.5, 0.75, 1) read back as %u %u %u %u (expected 64 128 191 255; "
                 "fence %d)", compressed ? "compressed" : "plain", px[0], px[1], px[2], px[3], int(r));
            dkQueueWaitIdle(device->queue);
            device->destroyBlock(imgMem);
        }
        dkCmdBufDestroy(cmd);
        device->destroyBlock(cmdMem);
        device->destroyBlock(out);
    }

    Deko3DCommandQueue::Deko3DCommandQueue(Deko3DDevice *device, RenderCommandListType type) : device(device), type(type) {
#if defined(PLUME_DEKO3D_GUARDS)
        readbackSelfTest(device);
#endif
    }

    std::unique_ptr<RenderCommandList> Deko3DCommandQueue::createCommandList() {
        return std::make_unique<Deko3DCommandList>(this);
    }

    std::unique_ptr<RenderSwapChain> Deko3DCommandQueue::createSwapChain(const RenderSwapChainDesc &desc) {
        auto swapchain = std::make_unique<Deko3DSwapChain>(this, desc);
        return swapchain;
    }

    void Deko3DCommandQueue::executeCommandLists(const RenderCommandList **commandLists, uint32_t count, RenderCommandSemaphore **, uint32_t, RenderCommandSemaphore **, uint32_t, RenderCommandFence *signalFence) {
        // One queue: its order already serialises what semaphores order in Vulkan (acquires and presents are queue
        // operations in deko3d).
        for (uint32_t i = 0; i < count; i++) {
            const Deko3DCommandList *cl = static_cast<const Deko3DCommandList *>(commandLists[i]);
            if (cl && cl->list) {
                dkQueueSubmitCommands(device->queue, cl->list);
                if (cl->crumbLast) {
                    queueOp(kOpSubmit, cl->crumbFirst, cl->crumbLast, int32_t(cl->crumbLast - cl->crumbFirst + 1));
                    g_lastSubmittedCrumb = cl->crumbLast;
                }
            }
        }
        if (signalFence) {
            Deko3DCommandFence *f = static_cast<Deko3DCommandFence *>(signalFence);
            // flush: the GPU's caches are written out before the fence signals, so the CPU reads what the GPU wrote
            // (readbacks, timestamps) once it has waited for it.
            dkQueueSignalFence(device->queue, &f->fence, true);
            queueOp(kOpSignal, 0, g_lastSubmittedCrumb, -1);
            f->pending = true;
        }
        device->noteSubmission();
        dkQueueFlush(device->queue);
        device->checkGuards();
        device->collectRetired();
    }

    void Deko3DCommandQueue::waitForCommandFence(RenderCommandFence *fence) {
        Deko3DCommandFence *f = static_cast<Deko3DCommandFence *>(fence);
        if (!f || !f->pending)
            return;
        // Until it signals, or the queue has failed: memory the submission uses (command memory with its compute
        // launch descriptors, uploads) is reused once this returns, so giving up on a late fence made the GPU run
        // garbage (Ryujinx run 16: shaders decoded from data, then a lost device). Logged at 2, 4, 8, 16 ... s.
        for (int waited = 1;; waited++) {
            const DkResult r = dkFenceWait(&f->fence, 2'000'000'000ll);
            if (r == DkResult_Success)
                break;
            const bool failed = dkQueueIsInErrorState(device->queue);
            if (failed || (waited & (waited - 1)) == 0)
                logf("a fence has not signalled after %d s (result %d)%s", waited * 2, int(r),
                     failed ? "; the queue is in an error state: not waited for" : "");
            if (failed)
                break;
        }
        f->pending = false;
    }

    // ---- Deko3DSwapChain

    // sa2-nx (2026-10-20, 1.0.3.1): Deko3DSetSwapChainSize's size (width << 32 | height; 0 = the window's).
    static std::atomic<uint64_t> g_wantedSwapChainSize{0};

    void Deko3DSetSwapChainSize(uint32_t width, uint32_t height) {
        g_wantedSwapChainSize.store(width && height ? (uint64_t(width) << 32 | height) : 0, std::memory_order_relaxed);
    }

    Deko3DSwapChain::Deko3DSwapChain(Deko3DCommandQueue *queue, const RenderSwapChainDesc &desc) : queue(queue), device(queue->device), desc(desc) {
        resize();
    }

    Deko3DSwapChain::~Deko3DSwapChain() { destroy(); }

    void Deko3DSwapChain::destroy() {
        if (!swapchain)
            return;
        dkQueueWaitIdle(device->queue);
        dkSwapchainDestroy(swapchain);
        swapchain = nullptr;
        releaseImages();
    }

    // The images' textures and memory blocks (no swapchain holds them: destroyed, or never made).
    void Deko3DSwapChain::releaseImages() {
        textures.clear();
        for (DkMemBlock b : blocks)
            device->destroyBlock(b);
        blocks.clear();
    }

    bool Deko3DSwapChain::resize() {
        // The window's size, read before the old swapchain lets go of the window (afterwards it reads 1x1: the first
        // emulator runs). An implausible size keeps the current one (1280x720 at first); the same size keeps the
        // swapchain.
        uint32_t w = 0, h = 0;
        NWindow *window = desc.renderWindow ? desc.renderWindow : nwindowGetDefault();
        // sa2-nx (2026-10-20, 1.0.3.1): a size set by Deko3DSetSwapChainSize (the console's display: 1080p docked)
        // comes first; the window takes it below, once the old swapchain has let go of its buffers.
        const uint64_t wanted = g_wantedSwapChainSize.load(std::memory_order_relaxed);
        if (wanted) {
            w = uint32_t(wanted >> 32);
            h = uint32_t(wanted);
        } else if (nwindowGetDimensions(window, &w, &h) != 0 || w < 64 || h < 64) {
            w = width ? width : 1280;
            h = height ? height : 720;
        }
        if (swapchain && w == width && h == height)
            return true;
        destroy();
        if (wanted) {
            uint32_t cw = 0, ch = 0;
            if (nwindowGetDimensions(window, &cw, &ch) != 0 || cw != w || ch != h) {
                const Result rc = nwindowSetDimensions(window, w, h);
                logf("window: %ux%u -> %ux%u (%s)", cw, ch, w, h, R_SUCCEEDED(rc) ? "set" : "failed");
            }
        }
        width = w;
        height = h;
        DkImageFormat format = toDkFormat(desc.format);
        if (format == DkImageFormat_None)
            format = DkImageFormat_RGBA8_Unorm;
        const uint32_t count = std::max<uint32_t>(desc.textureCount, 2);
        std::vector<const DkImage *> images;
        for (uint32_t i = 0; i < count; i++) {
            auto t = std::make_unique<Deko3DTexture>(device);
            t->desc = RenderTextureDesc::ColorTarget(w, h, desc.format);
            t->format = format;
            t->type = DkImageType_2D;
            t->ownsMemory = false;
            DkImageLayoutMaker m;
            dkImageLayoutMakerDefaults(&m, device->dk);
            m.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression | DkImageFlags_Usage2DEngine;
            m.format = format;
            m.dimensions[0] = w;
            m.dimensions[1] = h;
            dkImageLayoutInitialize(&t->layout, &m);
            const uint32_t size = uint32_t(dkImageLayoutGetSize(&t->layout));
            const uint32_t align = dkImageLayoutGetAlignment(&t->layout);
            // Ultimate base port 516 (sasrt-nx, 2026-12-02: dkImageInitialize on a null block, the heap out): a block
            // that cannot be made is no longer an abort inside dkMemBlockCreate (allowFailure: makeBlock's own storage,
            // null when the heap has none). No swapchain this time: the present is skipped (acquireTexture / present
            // see none) and needsResize makes the next frame try again.
            DkMemBlock block = device->makeBlock(alignUp(size, std::max<uint32_t>(align, DK_MEMBLOCK_ALIGNMENT)), DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, "swapchain image", true);
            if (!block) {
                logf("swapchain image %u of %ux%u: no memory block for %u KiB; tried again at the next present", i, w, h,
                     size >> 10);
                releaseImages();
                return false;
            }
            blocks.push_back(block);
            dkImageInitialize(&t->image, &t->layout, block, 0);
            t->valid = true;
            images.push_back(&t->image);
            textures.push_back(std::move(t));
        }
        DkSwapchainMaker sm;
        dkSwapchainMakerDefaults(&sm, device->dk, window, images.data(), count);
        swapchain = dkSwapchainCreate(&sm);
        if (!swapchain) {
            logf("dkSwapchainCreate failed");
            releaseImages();  // me3-nx: destroy() frees nothing without a swapchain
            return false;
        }
        dkSwapchainSetSwapInterval(swapchain, vsync ? 1 : 0);
        logf("swapchain: %u images of %ux%u (format %d), swap interval %u", count, w, h, int(format), vsync ? 1u : 0u);
        return true;
    }

    bool Deko3DSwapChain::needsResize() const {
        if (swapchain == nullptr)
            return true;
        // sa2-nx (2026-10-20, 1.0.3.1): another size wanted (docking or undocking).
        const uint64_t wanted = g_wantedSwapChainSize.load(std::memory_order_relaxed);
        return wanted && (uint32_t(wanted >> 32) != width || uint32_t(wanted) != height);
    }

    void Deko3DSwapChain::setVsyncEnabled(bool vsyncEnabled) {
        vsync = vsyncEnabled;
        if (swapchain)
            dkSwapchainSetSwapInterval(swapchain, vsync ? 1 : 0);
    }

    RenderTexture *Deko3DSwapChain::getTexture(uint32_t textureIndex) {
        return textureIndex < textures.size() ? textures[textureIndex].get() : nullptr;
    }

    bool Deko3DSwapChain::acquireTexture(RenderCommandSemaphore *, uint32_t *textureIndex) {
        if (!swapchain)
            return false;
        // A queue operation: the queue waits for the image before the commands submitted after this.
        const uint64_t t0 = armGetSystemTick();
        const int slot = dkQueueAcquireImage(device->queue, swapchain);
        queueOp(slot < 0 ? kOpAcquireFailed : kOpAcquire, 0, g_lastSubmittedCrumb, slot,
                uint32_t(armTicksToNs(armGetSystemTick() - t0) / 1000));
        if (slot < 0)
            return false;
        *textureIndex = uint32_t(slot);
        return true;
    }

    bool Deko3DSwapChain::present(uint32_t textureIndex, RenderCommandSemaphore **, uint32_t) {
        if (!swapchain)
            return false;
        dkQueuePresentImage(device->queue, swapchain, int(textureIndex));
        queueOp(kOpPresent, 0, g_lastSubmittedCrumb, int32_t(textureIndex));
        return true;
    }

    void Deko3DSwapChain::wait() {}
};
