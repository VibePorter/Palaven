//
// plume deko3d back end (banjo-nx, 2026-10-17): plume's render interface on deko3d, the Switch's own GPU API, for
// Renut's renderer (docs/deko3d-renderer.md). MIT, as plume. deko3d is zlib (fincs, devkitPro); the shaders are compiled
// by uam (thirdparty/uam: zlib, Mesa's files MIT, SwitchWakerHD's patches MPL-2.0).
//
// Shaders come as RenderShaderFormat::DEKO3D: a Deko3DShaderBlob header, then GLSL that uam takes (tools/deko3d_glsl.py
// wrote it, with its "// banjo-dk" line of bindings), then optionally the DKSH of the default variant. A pipeline's
// specialization constants select the variant: the same GLSL with the constants defined first, compiled once by uam
// (the device's compile thread) unless a DKSH cache has it.
//
#pragma once

#include "plume_render_interface.h"

#include <deko3d.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace plume {
    // RenderShaderFormat::DEKO3D's container.
    struct Deko3DShaderBlob {
        static constexpr uint32_t Magic = 0x334B4442; // "BDK3"
        uint32_t magic = Magic;
        uint32_t stage = 0;     // DkStage
        uint32_t glslSize = 0;  // bytes of GLSL after this header
        uint32_t dkshSize = 0;  // bytes of DKSH after the GLSL (the default variant), or 0
    };

    // What a DKSH cache gives the device: the DKSH for a variant's full GLSL text (its hash), or null.
    using Deko3DShaderCacheLookup = std::function<bool(uint64_t sourceHash, std::vector<uint8_t> &dksh)>;
    // Called with every DKSH the device compiled (to keep in a cache).
    using Deko3DShaderCacheStore = std::function<void(uint64_t sourceHash, const std::vector<uint8_t> &dksh)>;
    void SetDeko3DShaderCache(Deko3DShaderCacheLookup lookup, Deko3DShaderCacheStore store);

    // ME3 (2026-12-24, me3_shader_trace): told of every shader compiled at run time, on the uam thread, after the thread
    // that waited for it has been woken. Set before the device is created; null: no copy of the text is made.
    struct Deko3DCompileTrace {
        uint64_t key = 0;         // the variant's key in the DKSH cache (FNV-1a of source)
        uint32_t stage = 0;       // DkStage
        std::string name;         // "ps_<hash>" / "vs_<hash>", or empty
        std::string source;       // the text that was compiled
        double ms = 0;
        bool drawWaited = false;  // a drawing thread stood still for it (not the pipeline prebuild)
        bool ok = false;
    };
    void SetDeko3DCompileTrace(void (*callback)(const Deko3DCompileTrace &trace));

    // Counters for the renderer's reports.
    struct Deko3DStats {
        std::atomic<uint64_t> shaderCompiles{0}, shaderCompileNs{0}, shaderCacheHits{0}, shaderCompileFailures{0};
        std::atomic<uint64_t> compileRecheckHits{0};  // port 564 (compileRecheck): compiles read from the cache instead
        std::atomic<uint64_t> discardClears{0};  // port 558: targets cleared by discardTexture (discardClears)
        std::atomic<uint64_t> imageBytes{0}, bufferBytes{0}, codeBytes{0}, commandBytes{0};
        std::atomic<uint64_t> descriptorWrites{0}, pipelineBinds{0}, stateBinds{0}, draws{0};
        std::atomic<uint64_t> windowDraws{0}; // draws whose shaders read fetch data from memory (storage binding 15)
        // banjo-nx (2026-10-19): the barriers recorded, by what they wait for (DkBarrier_Primitives, _Fragments, _Full:
        // the 3D pipe drained, the copy engine as well), and those that invalidate the texture cache.
        std::atomic<uint64_t> barriersPrimitives{0}, barriersFragments{0}, barriersFull{0}, barriersImageInvalidate{0};
        // banjo-nx (2026-10-19): copy-engine and 2D-engine work, by kind (each fenced by Full barriers in Renut):
        // buffer copies, buffer-to-image (texture uploads), image-to-buffer (readbacks), image copies, resolves, blits.
        std::atomic<uint64_t> copyBuffer{0}, copyUpload{0}, copyReadback{0}, copyImage{0}, copyResolve{0}, copyBlit{0};
    };
    // banjo-nx (2026-10-19, render-thread proposal 13): read inline (no call per draw).
    extern Deko3DStats g_deko3dStats;
    inline Deko3DStats &GetDeko3DStats() { return g_deko3dStats; }

    // ME2 (2026-10-31, me2_renut_budget_chunk_free): Deko3DDevice::memoryBudget's headroom. Off: the block arena's
    // largest free range only. On: the free ranges inside the image heap's chunks (of at least 256 KB) count as well,
    // and the arena counts only above a floor kept for the other blocks (buffers, rings, code, commands). The chunks are
    // never given back to the arena, so without this the headroom stopped growing once they filled it, and the texture
    // reserve rule then released cold textures every 32 frames for the rest of the session (console 10-31: 1729 at once
    // after the 9th chunk, then on and on, with the chunks mostly empty).
    extern std::atomic<bool> g_deko3dBudgetChunkFree;
    extern std::atomic<uint64_t> g_deko3dBudgetArenaFloor;
    // ME2 (2026-11-06, me2_deko3d_arena_max_mb): the block arena's largest size (set before the device is created).
    extern std::atomic<uint64_t> g_deko3dArenaMax;
    extern std::atomic<bool> g_deko3dFlushStorage;  // Dunwall (2026-11-12): makeBlock cleans given storage
    // Dunwall (2026-11-13, dh_deko3d_arena_quarantine_ms): a destroyed block's arena range goes back into the free
    // list only this long after the destroy (0 = at once, as before). The GPU timeout at the DLC save's level load
    // happened with the arena (whose best fit hands a just-freed range straight to the next block of the same size)
    // and not without it.
    extern std::atomic<uint32_t> g_deko3dArenaQuarantineMs;

    // Where the back end's messages go (stderr until set: the application's log, so they reach it on the console and in
    // an emulator alike).
    void SetDeko3DLogCallback(void (*callback)(const char *message));

    struct Deko3DDevice;
    struct Deko3DCommandQueue;

    // ME3 (2026-12-13, ultimate port 251; banjo-nx 2026-11-21, the core-3 command stage): called first by the
    // destructors of the objects a command list's calls name (buffers, textures, views, framebuffers, descriptor sets,
    // query pools, pipelines): with Renut's deko3d command stage on, the stage plays what it holds first when such an
    // object goes on the thread that records (a recorded command naming it may not be played yet). The object's kind
    // (1 buffer, 2 texture, 3 descriptor set, 4 query pool, 5 pipeline, 6 texture view, 7 compute pipeline,
    // 8 framebuffer) is for the stage's count of the drains each kind cost. Null: none (the stage off: nothing to do).
    extern void (*g_deko3dBeforeDestroyHook)(int kind);
    inline void Deko3DBeforeDestroy(int kind) {
        if (g_deko3dBeforeDestroyHook)
            g_deko3dBeforeDestroyHook(kind);
    }

    struct Deko3DBuffer : RenderBuffer {
        Deko3DDevice *device = nullptr;
        RenderBufferDesc desc;
        DkMemBlock block = nullptr;
        DkGpuAddr gpu = 0;
        uint8_t *cpu = nullptr;
        bool cpuCached = false;

        Deko3DBuffer(Deko3DDevice *device, const RenderBufferDesc &desc);
        ~Deko3DBuffer() override;
        void *map(uint32_t subresource, const RenderRange *readRange) override;
        void unmap(uint32_t subresource, const RenderRange *writtenRange) override;
        std::unique_ptr<RenderBufferFormattedView> createBufferFormattedView(RenderFormat format) override;
        void setName(const std::string &name) override;
        uint64_t getDeviceAddress() const override;
    };

    struct Deko3DBufferFormattedView : RenderBufferFormattedView {
        RenderFormat format = RenderFormat::UNKNOWN;
        Deko3DBuffer *buffer = nullptr;
    };

    // A piece of the device's image heap.
    struct Deko3DImageAlloc {
        DkMemBlock block = nullptr;
        uint32_t offset = 0;
        uint32_t size = 0;
        int32_t chunk = -1;     // -1: its own block (swapchain images)
    };

    struct Deko3DTexture : RenderTexture {
        Deko3DDevice *device = nullptr;
        RenderTextureDesc desc;
        DkImageLayout layout{};
        DkImage image{};
        DkImageFormat format = DkImageFormat_None;
        DkImageType type = DkImageType_2D;
        Deko3DImageAlloc alloc;
        bool ownsMemory = true;
        bool valid = false;
        // ME3 (2026-12-13, port 397; fable2-nx 2026-11-17, Deko3DSetImagePoolMb): the layout's key; a retired image of the
        // same key is reused (its memory and its initialised DkImage) instead of a new one. 0: not made for the pool.
        uint64_t poolKey[3] = {};

        Deko3DTexture(Deko3DDevice *device, const RenderTextureDesc &desc);
        Deko3DTexture(Deko3DDevice *device) : device(device) {} // swapchain images
        ~Deko3DTexture() override;
        std::unique_ptr<RenderTextureView> createTextureView(const RenderTextureViewDesc &desc) const override;
        void setName(const std::string &name) override;
        // The view of the whole texture as plume's default (no view given).
        DkImageView defaultView() const;
    };

    struct Deko3DTextureView : RenderTextureView {
        const Deko3DTexture *texture = nullptr;
        DkImageView view{};
        RenderTextureViewDesc desc;
        ~Deko3DTextureView() override { Deko3DBeforeDestroy(6); }  // ME3 (2026-12-13, ultimate port 251)
    };

    struct Deko3DSampler : RenderSampler {
        DkSamplerDescriptor descriptor{};
        RenderSamplerDesc desc;
    };

    // The bindings a shader uses (its banjo-dk line).
    struct Deko3DShaderUsage {
        uint32_t uboMask = 0;
        uint32_t ssboMask = 0;
        bool textures = false;
        // Bound textures (the game shaders' texb): binding k's handle is made from two words of the shared constants
        // (UBO binding 2): the texture word's low 20 bits and the sampler word's high 12 (SamplerNone: sampler 0).
        struct TexBinding {
            uint16_t textureWord = 0, samplerWord = 0;
        };
        static constexpr uint16_t SamplerNone = 0xFFFF;
        std::vector<TexBinding> texBindings;
        // Vertex shaders: the original location of each attribute the shader reads, in its attribute order.
        std::vector<uint32_t> vertexInputs;
        // banjo-nx (2026-10-18): the user varying locations (below 32) the shader declares: a pixel shader's inputs, a
        // vertex shader's outputs (specialization constant 905, createGraphicsPipeline).
        uint32_t inputMask = 0;
        uint32_t outputMask = 0;
        // A vertex shader's outputs it writes as zero (its "// banjo-vszero=0x..." line): constant 906 of the pixel shader.
        uint32_t zeroOutputMask = 0;
        // banjo-nx (2026-10-19, GPU): the texture bindings whose level-0 size the shader reads from the texture size
        // buffer (UBO binding 3, entry k of the pixel stage, 32 + k of the vertex stage) instead of a texture query
        // (the banjo-dk line's txq=; tools/deko3d_glsl_opt.py, pass txq).
        uint32_t txqMask = 0;
    };

    // Ultimate base port 228 (banjo-nx, 2026-11-01, the console's out-of-memory crash): a shader's GLSL, unpacked when
    // it is needed. Every shader object kept its whole text (35 KB on average; N&B's package 161 MB) for as long as it
    // lived, and the game loads more shaders in every area. With a loader (Deko3DShaderSetGlslLoader: the text unpacked
    // again from the package in memory) the text lives only while a lookup uses it, plus the last 32 used
    // (Deko3DGlslSource::text). Without one it is kept, as before.
    struct Deko3DGlslSource {
        std::mutex mutex;
        std::shared_ptr<const std::string> kept;     // no loader: the text, for good
        std::weak_ptr<const std::string> unpacked;   // with a loader: the text while something holds it
        std::function<std::string()> loader;         // the text again; empty when it cannot
        // The text (nullptr if the loader fails).
        std::shared_ptr<const std::string> text();
    };

    struct Deko3DShader : RenderShader {
        Deko3DDevice *device = nullptr;
        DkStage stage = DkStage_Vertex;
        std::shared_ptr<Deko3DGlslSource> glsl;  // port 228: the source, not the text itself
        std::vector<uint8_t> defaultDksh;
        Deko3DShaderUsage usage;
        // Specialization constant ids the GLSL defines (SPIRV_CROSS_CONSTANT_ID_n), so a variant key holds only those.
        std::vector<uint32_t> specIds;
        std::string name;

        void setName(const std::string &name) override { this->name = name; }
    };

    // A loaded variant: DKSH in the device's code memory.
    struct Deko3DShaderVariant {
        DkShader shader{};
        bool valid = false;
    };

    struct Deko3DPipelineLayout : RenderPipelineLayout {
        struct Range {
            RenderDescriptorRangeType type = RenderDescriptorRangeType::UNKNOWN;
            uint32_t binding = 0;
            uint32_t count = 0;
            uint32_t descriptorIndex = 0; // first descriptor of the range in the set's contiguous numbering
            uint32_t slot = 0;           // deko3d UBO / SSBO binding of the first descriptor
        };
        struct Set {
            std::vector<Range> ranges;
        };
        std::vector<Set> sets;
        std::vector<RenderPushConstantRange> pushRanges;
        uint32_t pushSize = 0;
    };

    struct Deko3DDescriptorSet : RenderDescriptorSet {
        struct Range {
            RenderDescriptorRangeType type = RenderDescriptorRangeType::UNKNOWN;
            uint32_t binding = 0;
            uint32_t first = 0;  // first descriptor index
            uint32_t count = 0;
        };
        Deko3DDevice *device = nullptr;
        std::vector<Range> ranges;
        // Image and sampler descriptors: a block each (32 bytes a descriptor), the deko3d descriptor sets that bind
        // when this set is bound. Index i of the image table is image id i (and sampler id i).
        DkMemBlock imageBlock = nullptr, samplerBlock = nullptr;
        uint32_t imageCount = 0, samplerCount = 0;
        uint32_t imageFirst = 0, samplerFirst = 0; // descriptor index of the first image / sampler descriptor
        // Buffers (constant and storage): address and size per descriptor index.
        std::vector<DkBufExtents> buffers;
        // banjo-nx (2026-10-19, GPU): per image id, the level-0 size of the view written there as a texture query
        // reads it (width, height, depth or layers), for the texture size buffer (txq).
        // ME3 (2026-12-13, ultimate port 251; banjo-nx 2026-11-21, the core-3 command stage): sized to imageCount when
        // the set is made, so no later write reallocates it under a reader on another thread (the command lists read
        // it in bindTextures, on the command stage's thread when it is on). With Deko3DSetImageTrackHook set,
        // setTexture hands this table's update to the hook (queued in order with the draws recorded so far, for the
        // thread that plays them) instead of writing it.
        std::vector<std::array<uint32_t, 3>> imageSizes;

        Deko3DDescriptorSet(Deko3DDevice *device, const RenderDescriptorSetDesc &desc);
        ~Deko3DDescriptorSet() override;
        void setBuffer(uint32_t descriptorIndex, const RenderBuffer *buffer, uint64_t bufferSize, const RenderBufferStructuredView *bufferStructuredView, const RenderBufferFormattedView *bufferFormattedView) override;
        void setTexture(uint32_t descriptorIndex, const RenderTexture *texture, RenderTextureLayout textureLayout, const RenderTextureView *textureView) override;
        void setSampler(uint32_t descriptorIndex, const RenderSampler *sampler) override;
        void setAccelerationStructure(uint32_t descriptorIndex, const RenderAccelerationStructure *accelerationStructure) override;
        const Range *rangeOf(uint32_t descriptorIndex) const;
    };

    struct Deko3DPipeline : RenderPipeline {
        enum class Type { Graphics, Compute };
        Type type = Type::Graphics;
        Deko3DDevice *device = nullptr;
        const Deko3DPipelineLayout *layout = nullptr;
        std::string name;
        void setName(const std::string &name) override { this->name = name; }
        RenderPipelineProgram getProgram(const std::string &) const override { return {}; }
    };

    struct Deko3DGraphicsPipeline : Deko3DPipeline {
        const DkShader *shaders[3] = {};  // vertex, geometry, fragment (null when absent)
        uint32_t stageMask = 0;
        uint32_t shaderCount = 0;
        bool valid = false;
        DkPrimitive primitive = DkPrimitive_Triangles;
        DkRasterizerState rasterizer{};
        DkMultisampleState multisample{};
        DkColorState color{};
        DkColorWriteState colorWrite{};
        DkBlendState blend[8]{};
        uint32_t blendWords[8][7]{}; // the IndependentBlend registers written again (deko3d 0.5.0's FuncAlphaDst)
        uint32_t blendCount = 0;
        DkDepthStencilState depthStencil{};
        uint8_t stencilReadMask = 0xFF, stencilWriteMask = 0xFF, stencilReference = 0;
        bool stencilEnabled = false;
        bool dynamicStencilReference = false;
        float depthBias = 0.0f, depthBiasClamp = 0.0f, slopeScaledDepthBias = 0.0f;
        bool dynamicDepthBias = false;
        DkVtxAttribState attribs[32]{};
        uint32_t attribCount = 0;
        DkVtxBufferState vtxBuffers[16]{};
        uint32_t vtxBufferCount = 0;
        bool usesBlendConstant = false;
        // UBO / SSBO slots each stage reads (vertex, geometry, fragment).
        uint32_t uboMask[3] = {}, ssboMask[3] = {};
        std::vector<Deko3DShaderUsage::TexBinding> texBindings[3];
        uint32_t txqMask[3] = {};  // banjo-nx (2026-10-19): Deko3DShaderUsage::txqMask of each stage
        bool boundTextures = false;
        bool textures = false;
        uint64_t stateHash = 0; // equal hashes: the same fixed-function state (binds skipped)
        // banjo-nx (2026-10-19, CPU proposal 13): the shader of each stage (vertex, geometry, fragment; null when
        // absent), so a bind does not ask deko3d, and a hash of each group of the fixed-function state, so a bind
        // after a pipeline of other state sends only the groups that differ (kStateGroups, Deko3DCommandList).
        const DkShader *stageShaders[3] = {};
        uint64_t groupHash[9] = {};
        // ME3 (2026-12-13, ultimate port 251): the stage drained before the members (texBindings) go.
        ~Deko3DGraphicsPipeline() override { Deko3DBeforeDestroy(5); }
    };

    struct Deko3DComputePipeline : Deko3DPipeline {
        const DkShader *shader = nullptr;
        bool valid = false;
        uint32_t uboMask = 0, ssboMask = 0;
        ~Deko3DComputePipeline() override { Deko3DBeforeDestroy(7); }  // ME3 (2026-12-13, ultimate port 251)
    };

    struct Deko3DCommandFence : RenderCommandFence {
        DkFence fence{};
        bool pending = false;
    };

    struct Deko3DCommandSemaphore : RenderCommandSemaphore {
    };

    struct Deko3DFramebuffer : RenderFramebuffer {
        DkImageView colors[8]{};
        uint32_t colorCount = 0;
        DkImageView depth{};
        bool hasDepth = false;
        uint32_t width = 0, height = 0;
        bool srgb[8] = {};
        ~Deko3DFramebuffer() override { Deko3DBeforeDestroy(8); }  // ME3 (2026-12-13, ultimate port 251)
        uint32_t getWidth() const override { return width; }
        uint32_t getHeight() const override { return height; }
    };

    struct Deko3DQueryPool : RenderQueryPool {
        Deko3DDevice *device = nullptr;
        DkMemBlock block = nullptr;
        std::vector<uint64_t> results;
        Deko3DQueryPool(Deko3DDevice *device, uint32_t count);
        ~Deko3DQueryPool() override;
        void queryResults() override;
        bool queryResults(uint32_t count) override;
        bool partialResults() const override { return true; }
        const uint64_t *getResults() const override { return results.data(); }
        uint32_t getCount() const override { return uint32_t(results.size()); }
    };

    // ME2 (2026-10-27, me2_occlusion_queries): an occlusion query = two SamplesPassed counter reports (begin, end) of
    // 16 bytes each (counter, then GPU timestamp); the samples are end - begin. The CPU zeroes a query's 32 bytes when
    // it is reset; a non-zero end timestamp means the GPU has written it.
    struct Deko3DOcclusionQueryPool : RenderQueryPool {
        Deko3DDevice *device = nullptr;
        DkMemBlock block = nullptr;
        uint32_t count = 0;
        Deko3DOcclusionQueryPool(Deko3DDevice *device, uint32_t count);
        ~Deko3DOcclusionQueryPool() override;
        void queryResults() override {}
        const uint64_t *getResults() const override { return nullptr; }
        uint32_t getCount() const override { return count; }
        bool occlusionResults(uint32_t first, uint32_t count, uint64_t *samples) override;
        void resetOcclusion(uint32_t first, uint32_t count) override;
    };

    struct Deko3DSwapChain;

    struct Deko3DCommandList : RenderCommandList {
        uint32_t crumbFirst = 0, crumbLast = 0;  // Dunwall (2026-11-13): the breadcrumbs this list recorded
        Deko3DCommandQueue *queue = nullptr;
        Deko3DDevice *device = nullptr;
        DkCmdBuf cmd = nullptr;
        DkCmdList list = 0;
        bool open = false;
        // Command memory: blocks reused from the start at each begin() (the application waits for the list's last
        // submission before it begins it again, as Vulkan requires).
        std::vector<std::pair<DkMemBlock, uint32_t>> memory;
        size_t memoryUsed = 0;
        // Transient data (compute push constants): a linear area per list, reset at begin().
        std::vector<std::pair<DkMemBlock, uint32_t>> transient;
        size_t transientBlock = 0;
        uint32_t transientUsed = 0;
        uint8_t srgbSet = 0xFFu;  // ME3 port 351 (Deko3DOptions::srgbRegisterKept): 0x56E as last written; 0xFF unknown

        // What is bound (to skip binds that change nothing).
        const Deko3DGraphicsPipeline *graphicsPipeline = nullptr;
        const Deko3DComputePipeline *computePipeline = nullptr;
        uint64_t boundStateHash = 0;
        const DkShader *boundShaders[3] = {};
        // banjo-nx (2026-10-19): the groups of fixed-function state as last bound (Deko3DGraphicsPipeline::groupHash;
        // 0: unknown). The dynamic depth bias and stencil reference make theirs unknown.
        uint64_t boundGroups[9] = {};
        const Deko3DPipelineLayout *graphicsLayout = nullptr, *computeLayout = nullptr;
        DkGpuAddr boundImageSet = 0, boundSamplerSet = 0;
        uint32_t boundImageCount = 0, boundSamplerCount = 0;
        // banjo-nx (2026-10-19, GPU): the descriptor set whose image table is bound (its sizes, Deko3DDescriptorSet::
        // imageSizes), and what the texture size buffer holds after this list's updates so far (valid bit per entry).
        const struct Deko3DDescriptorSet *boundImageSetObj = nullptr;
        uint32_t texSizeShadow[64][4] = {};
        uint64_t texSizeValid = 0;
        DkBufExtents graphicsUbo[16]{}, graphicsSsbo[16]{};
        uint32_t graphicsUboValid = 0, graphicsSsboValid = 0;
        uint32_t uboBoundStages[16] = {}, ssboBoundStages[16] = {}; // DkStage bits a slot was bound for
        DkBufExtents computeUbo[16]{}, computeSsbo[16]{};
        uint32_t computeUboValid = 0, computeSsboValid = 0;
        bool computeUboDirty = true, computeSsboDirty = true;
        uint8_t computePush[256]{};
        uint32_t computePushSize = 0;
        DkIdxFormat indexFormat = DkIdxFormat_Uint16, boundIndexFormat = DkIdxFormat_Uint16;
        int restartIndexFormat = -1;  // mgr-nx-deko: the index format primitive restart was last set for
        uint32_t indexSize = 2;
        DkGpuAddr indexAddress = 0;
        DkBufExtents crumbVtx[16]{};  // Dunwall (2026-11-13): the vertex buffers bound, for the breadcrumbs
        bool descriptorsInvalidated = false;
        uint64_t descriptorEpoch = 0;
        // ME2 (2026-11-02, from naruto-nx's plume patch): the per-draw binding scans skipped while nothing they read
        // changed. texturesDirty: the bound textures' inputs (shaders, descriptor sets, descriptor epoch, the shared
        // words' pointer or the bytes below texReadEnd the last bind read); only with sharedWords (the renderer's own
        // copy: every change of it goes through Deko3DPushUniform). buffersDirty / lastBufferPipeline: the graphics
        // UBO / SSBO bindings and the pipeline whose masks bindGraphicsBuffers last walked.
        bool texturesDirty = true;
        bool buffersDirty = true;
        bool lastBufferWindow = false;
        uint32_t texReadEnd = 0;
        const Deko3DGraphicsPipeline *lastBufferPipeline = nullptr;
        const Deko3DFramebuffer *framebuffer = nullptr;
        // Bound textures: the handles last bound per graphics stage, and the buffer the shared constants were last
        // found in (GPU range and CPU address).
        DkResHandle boundTex[3][32]{};
        uint32_t boundTexCount[3] = {};
        DkGpuAddr sharedBase = 0;
        uint32_t sharedSize = 0;
        const uint8_t *sharedCpu = nullptr;
        // banjo-nx (2026-10-19, render-thread proposal 5, Deko3DSetSharedWords): the CPU's copy of the shared constants
        // the next draws read, when the renderer pushes them (its uniform buffer holds them only on the GPU's side).
        const uint8_t *sharedWords = nullptr;
        uint32_t sharedWordsSize = 0;
        DkViewport viewports[16]{};
        uint32_t viewportCount = 0;
        DkScissor scissors[16]{};
        uint32_t scissorCount = 0;
        float blendConstant[4] = {};

        Deko3DCommandList(Deko3DCommandQueue *queue);
        ~Deko3DCommandList() override;
        void begin() override;
        void end() override;
        void barriers(RenderBarrierStages stages, const RenderBufferBarrier *bufferBarriers, uint32_t bufferBarriersCount, const RenderTextureBarrier *textureBarriers, uint32_t textureBarriersCount) override;
        void dispatch(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ) override;
        void traceRays(uint32_t width, uint32_t height, uint32_t depth, RenderBufferReference shaderBindingTable, const RenderShaderBindingGroupsInfo &shaderBindingGroupsInfo) override;
        void drawInstanced(uint32_t vertexCountPerInstance, uint32_t instanceCount, uint32_t startVertexLocation, uint32_t startInstanceLocation) override;
        void drawIndexedInstanced(uint32_t indexCountPerInstance, uint32_t instanceCount, uint32_t startIndexLocation, int32_t baseVertexLocation, uint32_t startInstanceLocation) override;
        void setPipeline(const RenderPipeline *pipeline) override;
        void setComputePipelineLayout(const RenderPipelineLayout *pipelineLayout) override;
        void setComputePushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) override;
        void setComputeDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) override;
        void setGraphicsPipelineLayout(const RenderPipelineLayout *pipelineLayout) override;
        void setGraphicsPushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) override;
        void setGraphicsDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) override;
        void setGraphicsDescriptorSetDynamic(RenderDescriptorSet *descriptorSet, uint32_t setIndex, const uint32_t *dynamicOffsets, uint32_t dynamicOffsetsCount) override;
        void setGraphicsRootDescriptor(RenderBufferReference bufferReference, uint32_t rootDescriptorIndex) override;
        void setRaytracingPipelineLayout(const RenderPipelineLayout *pipelineLayout) override;
        void setRaytracingPushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) override;
        void setRaytracingDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) override;
        void setIndexBuffer(const RenderIndexBufferView *view) override;
        void setVertexBuffers(uint32_t startSlot, const RenderVertexBufferView *views, uint32_t viewCount, const RenderInputSlot *inputSlots) override;
        void setViewports(const RenderViewport *viewports, uint32_t count) override;
        void setScissors(const RenderRect *scissorRects, uint32_t count) override;
        void setFramebuffer(const RenderFramebuffer *framebuffer) override;
        void setFramebufferSrgb(bool srgb);  // ME3 port 351
        void setDepthBias(float depthBias, float depthBiasClamp, float slopeScaledDepthBias) override;
        void setStencilReference(uint32_t reference) override;
        void clearColor(uint32_t attachmentIndex, RenderColor colorValue, const RenderRect *clearRects, uint32_t clearRectsCount) override;
        void clearDepthStencil(bool clearDepth, bool clearStencil, float depthValue, uint32_t stencilValue, const RenderRect *clearRects, uint32_t clearRectsCount) override;
        void copyBufferRegion(RenderBufferReference dstBuffer, RenderBufferReference srcBuffer, uint64_t size) override;
        void copyTextureRegion(const RenderTextureCopyLocation &dstLocation, const RenderTextureCopyLocation &srcLocation, uint32_t dstX, uint32_t dstY, uint32_t dstZ, const RenderBox *srcBox) override;
        void copyBuffer(const RenderBuffer *dstBuffer, const RenderBuffer *srcBuffer) override;
        void copyTexture(const RenderTexture *dstTexture, const RenderTexture *srcTexture) override;
        void resolveTexture(const RenderTexture *dstTexture, const RenderTexture *srcTexture) override;
        void resolveTextureRegion(const RenderTexture *dstTexture, uint32_t dstX, uint32_t dstY, const RenderTexture *srcTexture, const RenderRect *srcRect, RenderResolveMode resolveMode) override;
        void buildBottomLevelAS(const RenderAccelerationStructure *dstAccelerationStructure, RenderBufferReference scratchBuffer, const RenderBottomLevelASBuildInfo &buildInfo) override;
        void buildTopLevelAS(const RenderAccelerationStructure *dstAccelerationStructure, RenderBufferReference scratchBuffer, RenderBufferReference instancesBuffer, const RenderTopLevelASBuildInfo &buildInfo) override;
        void discardTexture(const RenderTexture *texture) override;
        void resetQueryPool(const RenderQueryPool *queryPool, uint32_t queryFirstIndex, uint32_t queryCount) override;
        void writeTimestamp(const RenderQueryPool *queryPool, uint32_t queryIndex) override;
        void beginOcclusionQuery(const RenderQueryPool *queryPool, uint32_t queryIndex) override;
        void endOcclusionQuery(const RenderQueryPool *queryPool, uint32_t queryIndex) override;

        // banjo-nx: the blend constant (BLEND_FACTOR), which plume has no call for.
        void setBlendConstant(const float rgba[4]);

        // internal
        void addMemory(size_t minimum);
        bool transientAlloc(uint32_t size, uint32_t alignment, void **cpu, DkGpuAddr *gpu);
        void flushDescriptorInvalidate();
        void flushDescriptorInvalidateSlow(uint64_t epoch);
        // banjo-nx (2026-10-19, Deko3DOptions::mergeBarriers): the barrier recorded but not yet emitted.
        DkBarrier pendingBarrierMode = DkBarrier_None;
        uint32_t pendingBarrierInvalidate = 0;
        bool pendingBarrier = false;
        // banjo-nx (2026-10-19, render-thread proposal 13): per-draw counters of this list, added to the totals at end()
        // (no atomic read-modify-write per draw: the A57 has no LSE).
        uint64_t statDraws = 0, statWindowDraws = 0;
        // ME2 (2026-11-02, naruto-nx): the bind and barrier counters too, per list (they were a load and a store of a
        // shared atomic per call).
        uint64_t statPipelineBinds = 0, statStateBinds = 0;
        uint64_t statBarriersPrimitives = 0, statBarriersFragments = 0, statBarriersFull = 0, statBarriersImageInvalidate = 0;
        void emitBarrier(DkBarrier mode, uint32_t invalidate);
        void flushBarriers() {
            if (pendingBarrier)
                emitBarrier(pendingBarrierMode, pendingBarrierInvalidate);
        }
        void invalidateZcullAfterCopy(const Deko3DTexture *dst);
        // me2-nx-deko (2026-11-07): the Zcull data dropped (dkCmdBufBarrier DkInvalidateFlags_Zcull, no wait for idle).
        // deko3d itself drops it only when a depth target of another GPU address is bound (MME ConditionalZcullInvalidate):
        // a depth image of another size at a reused address keeps culling with the old data.
        void invalidateZcull();
        uint64_t currentEpoch() const;
        void bindGraphicsBuffers();
        void bindGraphicsBuffersSlow();
        void bindTextures();
        void bindTexturesSlow();
        void restoreScissors();
    };

    struct Deko3DCommandQueue : RenderCommandQueue {
        Deko3DDevice *device = nullptr;
        RenderCommandListType type = RenderCommandListType::UNKNOWN;

        Deko3DCommandQueue(Deko3DDevice *device, RenderCommandListType type);
        std::unique_ptr<RenderCommandList> createCommandList() override;
        std::unique_ptr<RenderSwapChain> createSwapChain(const RenderSwapChainDesc &desc) override;
        void executeCommandLists(const RenderCommandList **commandLists, uint32_t commandListCount, RenderCommandSemaphore **waitSemaphores, uint32_t waitSemaphoreCount, RenderCommandSemaphore **signalSemaphores, uint32_t signalSemaphoreCount, RenderCommandFence *signalFence) override;
        void waitForCommandFence(RenderCommandFence *fence) override;
    };

    struct Deko3DSwapChain : RenderSwapChain {
        Deko3DCommandQueue *queue = nullptr;
        Deko3DDevice *device = nullptr;
        RenderSwapChainDesc desc;
        DkSwapchain swapchain = nullptr;
        std::vector<std::unique_ptr<Deko3DTexture>> textures;
        std::vector<DkMemBlock> blocks;
        uint32_t width = 0, height = 0;
        bool vsync = true;

        Deko3DSwapChain(Deko3DCommandQueue *queue, const RenderSwapChainDesc &desc);
        ~Deko3DSwapChain() override;
        bool present(uint32_t textureIndex, RenderCommandSemaphore **waitSemaphores, uint32_t waitSemaphoreCount) override;
        void wait() override;
        bool resize() override;
        bool needsResize() const override;
        void setVsyncEnabled(bool vsyncEnabled) override;
        bool isVsyncEnabled() const override { return vsync; }
        uint32_t getWidth() const override { return width; }
        uint32_t getHeight() const override { return height; }
        RenderTexture *getTexture(uint32_t textureIndex) override;
        uint32_t getTextureCount() const override { return uint32_t(textures.size()); }
        bool acquireTexture(RenderCommandSemaphore *signalSemaphore, uint32_t *textureIndex) override;
        RenderWindow getWindow() const override { return desc.renderWindow; }
        bool isEmpty() const override { return swapchain == nullptr; }
        uint32_t getRefreshRate() const override { return 60; }
        void destroy();
        void releaseImages();  // me3-nx (port 516): textures and blocks without a swapchain
    };

    struct Deko3DDevice : RenderDevice {
        DkDevice dk = nullptr;
        DkQueue queue = nullptr;
        RenderDeviceCapabilities capabilities;
        RenderDeviceDescription description;

        // Image heap: chunks with first-fit free lists; frees wait for the GPU (see retire()).
        struct Chunk {
            DkMemBlock block = nullptr;
            uint32_t size = 0;
            std::vector<std::pair<uint32_t, uint32_t>> freeList; // offset, size, sorted by offset
            // Dunwall (2026-11-13, the rainbow textures): render targets (hardware-compressed images) and sampled
            // textures never share a chunk, so memory a compressed target used is never handed to a texture.
            bool render = false;
        };
        std::mutex heapMutex;
        std::vector<Chunk> chunks;

        // Shader code: blocks, bump allocated.
        std::mutex codeMutex;
        std::vector<std::pair<DkMemBlock, uint32_t>> codeBlocks; // block, used
        std::atomic<uint64_t> codeEpoch{1}; // advances with each code load (command lists invalidate the shader cache)
        std::unordered_map<uint64_t, std::unique_ptr<Deko3DShaderVariant>> variants; // by variant source hash
        std::mutex variantMutex;

        // The uam worker: one thread (uam is not reentrant), 8 MB of stack.
        std::thread compileThread;
        std::mutex compileMutex;
        std::condition_variable compileWake, compileDone;
        struct CompileJob {
            DkStage stage;
            const std::string *source;
            std::vector<uint8_t> *dksh;
            std::string *log;
            uint64_t key = 0;        // port 564: the variant's cache key (0: none; compileRecheck)
            bool drawWaits = true;   // port 591: the waiting thread draws (not Deko3DSetBackgroundThread's)
            const std::string *name = nullptr;  // me3_shader_trace
            uint64_t traceKey = 0;              // me3_shader_trace: the key, whatever compileRecheck says
            bool done = false;
            bool ok = false;
        };
        std::vector<CompileJob *> compileQueue;
        // banjo-nx (2026-10-18): the uam thread's handle, the priorities of the threads waiting for a compile, and the
        // priority last set (applyCompilePriority).
        uint32_t compileThreadHandle = 0;
        std::vector<int32_t> compileWaiters;
        int32_t compileAppliedPriority = -1;
        bool compileStop = false;
        bool compilerReady = false;

        // Retired memory: freed once the queue has passed the submission that was current when it was retired.
        std::mutex retireMutex;
        struct Retired {
            uint64_t serial;
            Deko3DImageAlloc image;
            DkMemBlock block;
        };
        std::vector<Retired> retired;
        // ME3 (2026-12-13, port 397; fable2-nx 2026-11-17, Deko3DSetImagePoolMb; Fable 2's town: ~10% of its render
        // thread making textures again every frame, resolve destinations and render targets): a retired image, kept with
        // its memory, its layout's key and its initialised DkImage. Pending until the GPU has passed it, then ready for
        // a new texture of the same key. Under retireMutex. Nothing is pooled while the pool's size is 0 (ME3's default).
        struct PooledImage {
            uint64_t key[3];
            uint64_t serial;
            Deko3DImageAlloc alloc;
            DkImage image;
        };
        std::vector<PooledImage> poolPending, poolReady;
        // ME3 (2026-12-13, port 451): poolReady.size() for takePooledImage's test without the lock, and its misses
        // counted there (folded into poolMisses under the lock).
        std::atomic<size_t> poolReadyCount{0};
        std::atomic<uint64_t> poolMissesUnlocked{0};
        uint64_t poolReadyBytes = 0;
        uint64_t poolHits = 0, poolMisses = 0;
        bool takePooledImage(const uint64_t key[3], Deko3DImageAlloc &alloc, DkImage &image);
        void retirePooled(const uint64_t key[3], const Deko3DImageAlloc &alloc, const DkImage &image);
        void trimPoolLocked(uint64_t max_bytes);  // retireMutex held
        bool dropImagePool();  // every ready pooled image freed (an allocation failed); whether there was one
        std::atomic<uint64_t> submitSerial{1};
        std::atomic<uint64_t> completedSerial{0};
        static constexpr uint32_t SerialFences = 16;
        DkFence serialFences[SerialFences]{};
        uint64_t serialFenceValue[SerialFences] = {};

        // Descriptors written by the CPU since the GPU's descriptor cache was last invalidated (by a command list).
        std::atomic<uint64_t> descriptorEpoch{1};

        // The push constant UBO (graphics stages; dkCmdBufPushConstants updates it in command order).
        DkMemBlock pushBlock = nullptr;
        DkGpuAddr pushAddr = 0;
        static constexpr uint32_t PushSize = 256;
        // banjo-nx (2026-10-19, GPU): the texture size buffer (UBO binding 3: 64 uvec4, pixel bindings then vertex),
        // updated in command order like the push constants.
        DkMemBlock texSizeBlock = nullptr;
        DkGpuAddr texSizeAddr = 0;
        static constexpr uint32_t TexSizeSize = 64 * 16;
        // Zeros for missing vertex buffers (Vulkan's null buffer).
        DkMemBlock zeroBlock = nullptr;
        DkGpuAddr zeroAddr = 0;
        static constexpr uint32_t ZeroSize = 4096;
        // Scratch (local) memory per warp the queue was made with; a shader that needs more is refused (logged).
        uint32_t perWarpScratch = 0;

        // Every buffer by its GPU address (bound textures read the shared constants' words through it).
        std::mutex bufferMutex;
        std::map<DkGpuAddr, std::pair<uint32_t, const uint8_t *>> bufferRanges; // GPU address -> size, CPU address
        bool findBuffer(DkGpuAddr address, DkGpuAddr &base, uint32_t &size, const uint8_t *&cpu);

        Deko3DDevice();
        ~Deko3DDevice() override;
        bool initialize();

        std::unique_ptr<RenderDescriptorSet> createDescriptorSet(const RenderDescriptorSetDesc &desc) override;
        std::unique_ptr<RenderShader> createShader(const void *data, uint64_t size, const char *entryPointName, RenderShaderFormat format) override;
        std::unique_ptr<RenderSampler> createSampler(const RenderSamplerDesc &desc) override;
        std::unique_ptr<RenderPipeline> createComputePipeline(const RenderComputePipelineDesc &desc) override;
        std::unique_ptr<RenderPipeline> createGraphicsPipeline(const RenderGraphicsPipelineDesc &desc) override;
        std::unique_ptr<RenderPipeline> createRaytracingPipeline(const RenderRaytracingPipelineDesc &desc, const RenderPipeline *previousPipeline) override;
        std::unique_ptr<RenderCommandQueue> createCommandQueue(RenderCommandListType type) override;
        std::unique_ptr<RenderBuffer> createBuffer(const RenderBufferDesc &desc) override;
        std::unique_ptr<RenderTexture> createTexture(const RenderTextureDesc &desc) override;
        std::unique_ptr<RenderAccelerationStructure> createAccelerationStructure(const RenderAccelerationStructureDesc &desc) override;
        std::unique_ptr<RenderPool> createPool(const RenderPoolDesc &desc) override;
        std::unique_ptr<RenderPipelineLayout> createPipelineLayout(const RenderPipelineLayoutDesc &desc) override;
        std::unique_ptr<RenderCommandFence> createCommandFence() override;
        std::unique_ptr<RenderCommandSemaphore> createCommandSemaphore() override;
        std::unique_ptr<RenderFramebuffer> createFramebuffer(const RenderFramebufferDesc &desc) override;
        std::unique_ptr<RenderQueryPool> createQueryPool(uint32_t queryCount) override;
        std::unique_ptr<RenderQueryPool> createOcclusionQueryPool(uint32_t queryCount) override;
        void setBottomLevelASBuildInfo(RenderBottomLevelASBuildInfo &buildInfo, const RenderBottomLevelASMesh *meshes, uint32_t meshCount, bool preferFastBuild, bool preferFastTrace) override;
        void setTopLevelASBuildInfo(RenderTopLevelASBuildInfo &buildInfo, const RenderTopLevelASInstance *instances, uint32_t instanceCount, bool preferFastBuild, bool preferFastTrace) override;
        void setShaderBindingTableInfo(RenderShaderBindingTableInfo &tableInfo, const RenderShaderBindingGroups &groups, const RenderPipeline *pipeline, RenderDescriptorSet **descriptorSets, uint32_t descriptorSetCount) override;
        const RenderDeviceCapabilities &getCapabilities() const override { return capabilities; }
        const RenderDeviceDescription &getDescription() const override { return description; }
        RenderSampleCounts getSampleCountsSupported(RenderFormat format) const override;
        bool beginCapture() override { return false; }
        bool endCapture() override { return false; }

        // internal
        DkMemBlock makeBlock(uint32_t size, uint32_t flags, const char *what, bool allowFailure = false);
        void destroyBlock(DkMemBlock block);
        // Conservative growth budget: cold textures must go before a large allocation leaves the arena.
        void memoryBudget(uint64_t &used, uint64_t &budget);
        uint64_t arenaLargestFree();
        uint64_t imageChunkFree(uint32_t minimumRange); // free bytes inside the image heap's chunks (ranges >= minimum)
        // PLUME_DEKO3D_GUARDS (debug builds): every block's storage has guard bytes after it, checked here.
        void checkGuards();
        struct GuardedBlock {
            DkMemBlock block;
            uint8_t *storage;
            uint32_t size;
            const char *what;
        };
        std::mutex guardMutex;
        std::vector<GuardedBlock> guarded;
        // ME2 (2026-10-27): the block arena. deko3d takes a block's storage from the heap (aligned_alloc) and aborts
        // the process when that fails; late in a session the heap's free bytes are in 100,000+ small pieces and a
        // 64 MB image heap chunk no longer fits (Ryujinx: 400 MB free, dkMemBlockCreate aborted). The first block
        // reserves one region while the heap is still whole, and blocks take their storage from it (best fit,
        // neighbours merged when freed); a block that does not fit there is made as before.
        struct BlockArena {
            std::mutex mutex;
            bool tried = false;
            uint8_t *base = nullptr;
            uint64_t size = 0;
            uint64_t used = 0, peak = 0, fallbacks = 0;
            std::map<uint64_t, uint64_t> free;                       // offset -> size
            std::unordered_map<DkMemBlock, std::pair<uint64_t, uint64_t>> blocks;  // block -> offset, size
            std::unordered_map<DkMemBlock, void *> heapBlocks;  // caller-owned storage outside the arena
            // Dunwall (2026-11-13, g_deko3dArenaQuarantineMs): destroyed blocks' ranges (offset, size, tick of the
            // destroy), still counted as used until they go back into `free` (arenaTake).
            std::vector<std::tuple<uint64_t, uint64_t, uint64_t>> quarantine;
            uint64_t quarantineBytes = 0, quarantined = 0;
        } arena;
        void *arenaTake(uint32_t size);
        void arenaGive(DkMemBlock block, void *storage, uint32_t size);
        // A block's range: taken out of `blocks` BEFORE dkMemBlockDestroy (afterwards deko3d may hand the same
        // DkMemBlock address to a block made on another thread, whose entry would be found instead), put back into
        // `free` after it (the storage is unmapped by then).
        bool arenaDetach(DkMemBlock block, uint64_t &start, uint64_t &length);
        void arenaFreeRange(uint64_t start, uint64_t length);
        void arenaReleaseQuarantineLocked(bool all);
        void arenaFreeRangeLocked(uint64_t start, uint64_t length);
        bool imageAlloc(uint32_t size, uint32_t alignment, Deko3DImageAlloc &out, bool render = false);
        // Dunwall (2026-11-13, breadcrumbs): an image address inside the image heap: allocated, FREE, or retired
        // (free once the GPU passes its submission). Logged with the label.
        void describeImageHeapAddress(const char *label, uint64_t address);
        void retire(const Deko3DImageAlloc &image, DkMemBlock block);
        void collectRetired();
        void noteSubmission(); // after a submission: a fence for its serial
        const DkShader *loadVariant(const Deko3DShader *shader, const RenderSpecConstant *specConstants, uint32_t specConstantsCount);
        // ME3 (2026-12-24, me3_shader_prep_direct): the variant of this key (loadVariant's: the FNV-1a of its GLSL) into
        // the code memory straight from the DKSH cache, without a shader object. false: not in the cache, or its code is
        // not usable; nothing is kept then, and loadVariant treats it as before. 'dksh' is only a buffer to reuse.
        bool preloadVariant(uint64_t key, std::vector<uint8_t> &dksh);
        // Port 564: key, the variant's cache key (compileRecheck: the uam thread looks in the cache first and stores).
        bool compile(DkStage stage, const std::string &source, std::vector<uint8_t> &dksh, std::string &log,
                     uint64_t key = 0, const std::string *name = nullptr, uint64_t traceKey = 0);
        bool loadCode(const std::vector<uint8_t> &dksh, DkShader &shader, const char *what);
        void compileWorker();
        void applyCompilePriority();
    };

    struct Deko3DInterface : RenderInterface {
        RenderInterfaceCapabilities capabilities;
        std::vector<std::string> deviceNames;

        Deko3DInterface();
        std::unique_ptr<RenderDevice> createDevice(const std::string &preferredDeviceName) override;
        const std::vector<std::string> &getDeviceNames() const override { return deviceNames; }
        const RenderInterfaceCapabilities &getCapabilities() const override { return capabilities; }
    };

    std::unique_ptr<RenderInterface> CreateDeko3DInterface();

    // banjo-nx: the blend constant on a deko3d command list (false when the list is not one).
    bool Deko3DSetBlendConstant(RenderCommandList *commandList, const float rgba[4]);
    // banjo-nx: the memexport buffer of the next draws (storage binding 14 of the graphics stages).
    bool Deko3DBindMemExport(RenderCommandList *commandList, const RenderBuffer *buffer);
    // banjo-nx: the vertex fetch data of the next draws (storage binding 15 of the graphics stages): size bytes from
    // address, which the shaders index from 0 (shader_common.h, g_DkAddressWindow).
    bool Deko3DBindFetchData(RenderCommandList *commandList, uint64_t address, uint32_t size);
    // banjo-nx (2026-10-19, render-thread proposals 2 and 5): a uniform buffer the renderer keeps up to date with
    // pipelined updates (Deko3DPushUniform: dkCmdBufPushConstants; the draws before an update keep the old values), bound
    // at 'slot' for the graphics stages that read it; the update of 'size' bytes at 'offset' of the 'uboSize'-byte
    // buffer at 'address'; and the CPU's copy of the shared constants bound textures are read from (bindTextures), for
    // a shared uniform buffer the renderer pushes (nullptr: read where the bound buffer's memory is, as before).
    bool Deko3DBindUniform(RenderCommandList *commandList, uint32_t slot, uint64_t address, uint32_t size);
    bool Deko3DPushUniform(RenderCommandList *commandList, uint64_t address, uint32_t uboSize, uint32_t offset,
                           const void *data, uint32_t size);
    bool Deko3DSetSharedWords(RenderCommandList *commandList, const void *cpu, uint32_t size);
    // ME3 (2026-12-13, ultimate port 251; banjo-nx 2026-11-21, the core-3 command stage): a descriptor set's CPU table
    // update for image id 'id' (Deko3DDescriptorSet::imageSizes: the txq size of the view written there), as setTexture
    // makes it ('sized' false: an emptied slot, the size left as it was). The hook returns true when it took the update
    // (queued for the thread that plays the command lists, which applies it with Deko3DApplyImageTrack), false to have
    // setTexture write it now. One hook; null: none. (The descriptor itself is still written at once: the GPU reads it
    // only after the submit, which follows the stage's drain.)
    struct Deko3DImageTrack {
        struct Deko3DDescriptorSet *set;
        uint32_t id;
        uint32_t size[3];
        bool sized;
    };
    using Deko3DImageTrackHook = bool (*)(const Deko3DImageTrack &track);
    void Deko3DSetImageTrackHook(Deko3DImageTrackHook hook);
    void Deko3DApplyImageTrack(const Deko3DImageTrack &track);
    // me2-nx-deko (2026-11-07): drops the queue's Zcull data at this point of the list (Deko3DCommandList::invalidateZcull).
    bool Deko3DInvalidateZcull(RenderCommandList *commandList);
    // banjo-nx: the queue lost (dkQueueIsInErrorState).
    bool Deko3DDeviceLost(RenderDevice *device);
    // sa2-nx (2026-10-20, 1.0.3.1): the size the swapchain should have, the console display's (1920x1080 docked,
    // 1280x720 handheld); 0 x 0 = the window's, as before. A swapchain of another size asks for a resize
    // (needsResize), which gives the window that size while no buffer is registered (nwindowSetDimensions) and makes
    // the images again. Any thread.
    void Deko3DSetSwapChainSize(uint32_t width, uint32_t height);
    // banjo-nx (2026-10-19, latency batch 3): a copy of what a command fence's last submit signals, taken on the thread
    // that submits (the fence itself is re-armed by the next submit of its slot), and whether the GPU has signalled it
    // (dkFenceWait with no wait): any thread may test its own copy.
    struct Deko3DFenceCopy {
        DkFence fence{};
        bool valid = false;  // a submit's signal to test
        bool done = false;   // already waited for (nothing pending)
    };
    Deko3DFenceCopy Deko3DCopyFence(const RenderCommandFence *fence);
    bool Deko3DFenceCopyDone(Deko3DFenceCopy &copy);
    // banjo-nx (2026-10-20, input latency): waits until the copy's signal arrives (or the queue fails); true when it did.
    bool Deko3DFenceCopyWait(Deko3DFenceCopy &copy, RenderDevice *device);

    // banjo-nx (2026-10-18, GPU bandwidth): options read when the device and its textures are made; set them before
    // CreateDeko3DInterface. depthCompression: depth/stencil targets get hardware compression (as colour targets do).
    // zcull: the queue keeps its Zcull context (hierarchical depth culling; SwitchWakerHD saw depth-biased decals dropped in
    // 4x8 tiles with it).
    struct Deko3DOptions {
        // ME3 (2026-12-19, port 774): 256 bytes at the end of each block of command memory that deko3d is not told about
        // (dkCmdBufBindVtxBuffers reserves 5 words a stream and writes 6).
        bool commandSlack = true;
        bool depthCompression = false;
        bool zcull = false;
        // A pipeline's vertex shader gets specialization constant 905 (when it declares it), the locations its pixel
        // shader reads of the ones it writes (none without a pixel shader; not with a geometry shader): banjo-nx's
        // tools/deko3d_glsl_opt.py, pass vsout, drops the other outputs and what computes them.
        bool vsOutputs = false;
        // uam's banjo-nx codegen passes (uam_api.h setBanjoFlags): 1 PRMT byte moves, 2 storage buffer offsets in the
        // load, 4 shift distribution, 8 + 16 the input interpolation cache where it pays.
        unsigned uamFlags = 447;
        // The uam thread's core (-1: any) and priority (Horizon: a higher number is a lower priority; 0: unchanged).
        // A thread that waits for a compile lends its priority to the uam thread while it waits.
        int compileCore = -1;
        int compilePriority = 0;
        // ME3 (2026-12-13, port 431): names the calling thread ("uam compile") for the Switch's CPU profiler, after its
        // priority and core; null: unnamed. The app's (renut_name_host_threads).
        void (*nameThread)(const char *name) = nullptr;
        // Ultimate base port 591 (Theft4-NX U45, ffaa3ac): only a compile a drawing thread waits for (CompileJob::
        // drawWaits) lends the waiter's priority to the uam thread. Theft4's console run: the pipeline prebuild worker (a
        // thread that draws nothing) lent its priority to 13 s compiles on core 3, where a game thread of the same
        // priority (Horizon does not time-slice equal priorities) never ran while holding a critical section others
        // waited for: freezes of 1-8 s. false: every blocking compile lends, as before.
        bool compileLendDrawOnly = true;
        // Ultimate base port 564 (fnv-nx): a compile with a cache key (loadVariant's) is looked up in the DKSH cache by
        // the uam thread first and stored there by it before the waiting thread wakes: a draw and the prebuild that miss
        // the same variant at once compile it once. false: the caller looks up and stores, as before.
        bool compileRecheck = false;
        // Ultimate base port 558 (watchdogs-nx 8b9573a9, banjo_deko3d_warp_scratch_kb): each warp's scratch (local)
        // memory in KiB, fixed when the queue is made; a shader that needs more is not loaded (said). 128 (Fable 2's
        // biggest needed 94 KiB); Watch Dogs' 3D vertex shaders needed up to ~151 KiB. Clamped to 32-1024.
        uint32_t warpScratchKB = 128;
        // Port 558 (banjo_deko3d_discard_clears): discardTexture (a new render target, no defined content) clears it,
        // colour to 0 and depth to 1 with stencil 0xFF, instead of leaving the memory it was given as it was: Watch
        // Dogs' and Far Cry 4's menus showed a reused target's old tiles as stripes on the console.
        bool discardClears = false;
        // banjo-nx (2026-10-19, GPU): barriers recorded one after another with no work between them are one barrier
        // (the strongest wait and every invalidation of them), emitted right before the next command that does GPU
        // work: the same ordering, one drain instead of several.
        bool mergeBarriers = false;
        // banjo-nx (2026-10-19, GPU): a transition into a layout that is only written next (colour, depth, present)
        // waits for the work before it but keeps the texture cache: only a read after a write needs it invalidated,
        // and that read's own transition does it.
        bool leanBarriers = false;
        // ME3 (2026-12-12, ultimate base port 351, dmc_devil-nx's dmc_deko3d_srgb_register_kept): the framebuffer sRGB
        // register (0x56E, which deko3d never writes) written at a framebuffer bind only when the list's last value
        // differs (unknown at the list's begin). The same register. Off: at every bind, as before.
        bool srgbRegisterKept = false;
    };
    void Deko3DSetOptions(const Deko3DOptions &options);
    // Ultimate base port 591: the calling thread draws nothing (the pipeline prebuild worker): its blocking compiles
    // lend it no priority (Deko3DOptions::compileLendDrawOnly).
    void Deko3DSetBackgroundThread(bool background);
    // Ultimate base port 228: the shader's GLSL is not kept; the loader gives it again when a new variant needs it
    // (Deko3DGlslSource). The loader must give the same text every time.
    void Deko3DShaderSetGlslLoader(RenderShader *shader, std::function<std::string()> loader);
    // Port 228: the deko3d shader objects alive and the GLSL bytes they hold (kept or unpacked), for the report.
    void Deko3DShaderMemory(uint64_t &shaders, uint64_t &glslBytes);
    // Dunwall (2026-11-12, the GPU timeout 0xD5C at a level load): GPU breadcrumbs. With them on, every piece of GPU
    // work a command list records (draws, dispatches, clears, copies, resolves, blits) gets a sequence number and a
    // description in a ring, and the GPU writes the number into uncached memory once the work before it has finished.
    // A failed channel kickoff then logs the last finished piece and the ones after it (the one the GPU stopped in).
    void Deko3DSetBreadcrumbs(bool on);
    // ME3 (2026-12-13, port 397; fable2-nx 2026-11-17): retired images reused by new textures of the same layout, up to
    // this many MB kept ready (none while the heap's room is short); 0: off, every texture made and freed as before.
    void Deko3DSetImagePoolMb(uint32_t mb);
    // Dunwall (2026-11-13): exact breadcrumbs: a full GPU barrier before each number, so only one piece of work is
    // ever in flight and "STOPPED IN" is the piece that hung (not just the oldest of several running at once). Slow.
    void Deko3DSetBreadcrumbsExact(bool on);
    // The next draw's description (the renderer's shader hashes); cleared by the draw that takes it.
    void Deko3DBreadcrumbTag(uint64_t vs, uint64_t ps);
    // Dunwall (2026-11-13): the breadcrumb numbers (recorded so far / last one the GPU finished; 0 without them),
    // stamped on the block events below.
    uint32_t Deko3DCrumbRecorded();
    uint32_t Deko3DCrumbDone();
    // Dunwall (2026-11-13): the last memory block creations and destructions (GPU range, what, serials, breadcrumb
    // numbers), logged at a failed kickoff; and what a GPU address belongs to (a live block or a destroyed one).
    void Deko3DDumpBlockEvents();
    void Deko3DDescribeGpuAddress(const char *label, uint64_t address);
    // banjo-nx (2026-10-19, render-thread proposal 13): read inline (barriers() reads it per call).
    extern Deko3DOptions g_deko3dOptions;
    inline const Deko3DOptions &Deko3DGetOptions() { return g_deko3dOptions; }

    // ME2 (2026-11-02, from naruto-nx): the per-draw checks inline, their work out of line. The epochs are read relaxed
    // (an acquire load per draw was a ldar each); the slow path's fence orders the descriptor reads after a change.
    inline uint64_t Deko3DCommandList::currentEpoch() const {
        return device->descriptorEpoch.load(std::memory_order_relaxed) ^ (device->codeEpoch.load(std::memory_order_relaxed) << 40);
    }

    inline void Deko3DCommandList::flushDescriptorInvalidate() {
        const uint64_t epoch = currentEpoch();
        if (__builtin_expect(epoch != descriptorEpoch, 0))
            flushDescriptorInvalidateSlow(epoch);
    }

    inline void Deko3DCommandList::bindGraphicsBuffers() {
        if (__builtin_expect(!buffersDirty && graphicsPipeline == lastBufferPipeline, 1)) {
            if (lastBufferWindow)
                ++statWindowDraws;
            return;
        }
        bindGraphicsBuffersSlow();
    }

    inline void Deko3DCommandList::bindTextures() {
        if (!texturesDirty && sharedWords)
            return;
        bindTexturesSlow();
    }
};
