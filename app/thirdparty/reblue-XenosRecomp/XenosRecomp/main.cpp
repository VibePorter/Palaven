#include "shader.h"
#include "shader_recompiler.h"
#include "dxc_compiler.h"
#ifdef RENUT_RECOMP
#include "banjo_pred_select.h"
#include "banjo_bool_spec.h"
#include <atomic>
// banjo-nx: rewritten shaders (BANJO_HLSL_OVERRIDE) that fell back to their own text.
static std::atomic<size_t> banjoOverrideFallbacks{0};
static std::atomic<size_t> banjoKillShaders{0}, banjoDepthShaders{0};  // banjo-nx (banjo_gpu_depth_only)
#endif

#include <mutex>
#include <thread>
#include <vector>

static std::unique_ptr<uint8_t[]> readAllBytes(const char* filePath, size_t& fileSize)
{
    FILE* file = fopen(filePath, "rb");
    fseek(file, 0, SEEK_END);
    fileSize = ftell(file);
    fseek(file, 0, SEEK_SET);
    auto data = std::make_unique<uint8_t[]>(fileSize);
    fread(data.get(), 1, fileSize, file);
    fclose(file);
    return data;
}

static void writeAllBytes(const char* filePath, const void* data, size_t dataSize)
{
    FILE* file = fopen(filePath, "wb");
    fwrite(data, 1, dataSize, file);
    fclose(file);
}

struct RecompiledShader
{
    uint8_t* data = nullptr;
    IDxcBlob* dxil = nullptr;  // unused since the blob cache (ME3): dxilBytes
    std::vector<uint8_t> dxilBytes;
    std::vector<uint8_t> spirv;
    uint32_t specConstantsMask = 0;
#ifdef RENUT_RECOMP
    uint32_t vertexFetchMemoryMask = 0;
    uint32_t textureFetchMask = 0;
    uint32_t memExportConstants[8] = {};
    uint32_t floatConstants[8] = {};
    uint32_t shaderFlags = 0;  // banjo-nx (banjo_gpu_depth_only): ShaderRecompiler::shaderFlags
    std::vector<std::array<uint32_t, 5>> cbufLiterals;  // banjo-nx (banjo_gpu_literals_cbuf)
    std::vector<ShaderRecompiler::VertexInput> vertexInputs;
    // The file (and container index) the shader came from, naming its HLSL dump.
    std::string sourceName;
    bool instanced = false;  // ME3 (me3_instancing): the copy whose world matrix is per instance
#endif
};

#ifdef RENUT_RECOMP
// ME3 (2026-12-22, me3_instancing): the depth prepass's position-only vertex shaders get a second table entry whose world
// matrix (c6-c9) comes from c16 + 4 * instance, so the renderer draws copies of one mesh in one call (render/draw.cpp,
// InstancedShader; the hash rule and the registers are shared with it). The same text otherwise, in the same order: the
// depth must be the plain shader's bit for bit. The plain entries do not change.
static constexpr XXH64_hash_t kInstancedShaders[] = {0x1B61ECAE74CF40EBull, 0x462FEFAE0F02A150ull,
    // The main colour pass's static meshes with baked light per vertex (me3_instancing_base): MakeInstancedLightMap.
    0x17BBF501E5ABEC24ull, 0x2D905B7A6CDE4D55ull, 0x2EAE0232C6EF1199ull,
    0x4BBF07313D482C6Dull, 0x5A43B2360A959BC3ull, 0x5F8F7F504B3A39D1ull,
    0x7EDB927E64EC094Cull, 0x910F3D9C00CC1584ull, 0xAEC3AB2AE3E9C510ull,
    0xAFF4F8FBC54821CEull, 0xCA824CC935B71DF9ull, 0xE982A27466BD6BFCull,
    0xEDE3F085837B066Bull, 0xFECFDFC8975AB327ull,
};
static constexpr XXH64_hash_t kInstancedHashXor = 0x4D4533494E535431ull;
// The colour pass's: c6-c14 (world matrix, world to local, light map scales) come from c16 + 9 * instance, and the two
// light map values (TEXCOORD5 and 6, a stream of the mesh's own) are read from memory at the copy's offset, 256 * the w of its
// c10 (a word no shader of the list reads). The host's converted vertices: two BGRA words for the shaders with two colours
// (scales c13 and c14), a BGRA word and four floats for those with a colour and the light's direction (one scale).
// floatConstants[0] bit 15 names the second kind; InstanceLightMaps::Open checks the stream's layout against it.
static bool MakeInstancedLightMap(ShaderRecompiler& recompiler, size_t main)
{
    std::string& out = recompiler.out;
    constexpr uint32_t kShared = 0x1Fu, kOwn = 0x3FC0u, kOwnMaybe = 0x4000u;  // c0-c4; c6-c13; c14
    for (uint32_t w = 0; w < 8; ++w)
        if ((recompiler.floatConstants[w] & ~(w == 0 ? kOwnMaybe : w == 7 ? 0xF0000000u : 0u)) != (w == 0 ? kShared | kOwn : 0u))
            return false;
    if (recompiler.vertexFetchMemoryMask)
        return false;
    for (const auto& literal : recompiler.cbufLiterals)  // past the copies' registers (the renderer writes them last)
        if (literal[0] < 250)
            return false;
    // Two colours are decoded with a log2 a component each, a colour and a direction with the colour's three.
    size_t logs = 0;
    for (size_t at = out.find("log2(abs(", main); at != std::string::npos; at = out.find("log2(abs(", at + 1))
        ++logs;
    if (logs != 3 && logs != 6)
        return false;
    const bool direction = logs == 3;
    for (int reg = 6; reg <= 14; ++reg)
    {
        const std::string from = fmt::format("g_C({})", reg), to = fmt::format("renutInstanceC({}u)", reg - 6);
        for (size_t at = out.find(from, main); at != std::string::npos; at = out.find(from, at + to.size()))
        {
            const size_t dot = at + from.size(), end = out.find_first_not_of("xyzw", dot + 1);
            if (out[dot] != '.' || (reg >= 10 && reg <= 12 && out.substr(dot, end - dot).find('w') != std::string::npos))
                return false;
            out.replace(at, from.size(), to);
        }
    }
    for (int i = 0; i < 2; ++i)
    {
        const std::string from = fmt::format("= iTexCoord{}.xyz;", 5 + i);
        const size_t at = out.find(from, main);
        if (at == std::string::npos || out.find(from, at + 1) != std::string::npos)
            return false;
        out.replace(at, from.size(), fmt::format("= renutInstance{}(iVertexId, renutInstanceC(4u).w);", i == 0 ? "Light" : direction ? "Direction" : "Light2"));
    }
    out.insert(main + 1, "#ifdef __spirv__\n#define renutInstanceC(R) g_UboVertex.v[16u + iInstanceId * 9u + (R)]\n#else\n"
                         "#define renutInstanceC(R) g_C(16u + iInstanceId * 9u + (R))\n#endif\n"
                         "float3 renutInstanceColour(uint w)\n{\n"
                         "\treturn float3((w >> 16) & 0xFFu, (w >> 8) & 0xFFu, w & 0xFFu) / 255.0;\n}\n");
    out.insert(out.rfind("\nvoid main(") + 1, direction
        ? "float3 renutInstanceLight(uint vertex, float at)\n{\n"
          "\treturn renutInstanceColour(loadVertexFetchData(uint(at) * 256u + vertex * 20u));\n}\n"
          "float3 renutInstanceDirection(uint vertex, float at)\n{\n\tconst uint a = uint(at) * 256u + vertex * 20u;\n"
          "\treturn asfloat(uint3(loadVertexFetchData(a + 4u), loadVertexFetchData(a + 8u), loadVertexFetchData(a + 12u)));\n}\n"
        : "float3 renutInstanceLight(uint vertex, float at)\n{\n"
          "\treturn renutInstanceColour(loadVertexFetchData(uint(at) * 256u + vertex * 8u));\n}\n"
          "float3 renutInstanceLight2(uint vertex, float at)\n{\n"
          "\treturn renutInstanceColour(loadVertexFetchData(uint(at) * 256u + vertex * 8u + 4u));\n}\n");
    recompiler.floatConstants[0] = direction ? 0xFFFF801Fu : 0xFFFF001Fu;
    for (uint32_t w = 1; w < 8; ++w)
        recompiler.floatConstants[w] = ~0u;
    return true;
}
static bool MakeInstanced(ShaderRecompiler& recompiler)
{
    std::string& out = recompiler.out;
    const size_t main = out.rfind("\nvoid main(");
    if (main == std::string::npos)
        return false;
    if (recompiler.floatConstants[0] & 0x3C00u)
        return MakeInstancedLightMap(recompiler, main);
    if (!recompiler.cbufLiterals.empty())
        return false;
    for (uint32_t w = 0; w < 8; ++w)  // c0-c3 and c6-c9, nothing else
        if (recompiler.floatConstants[w] != (w == 0 ? 0x3CFu : 0u))
            return false;
    for (int reg = 6; reg <= 9; ++reg)
    {
        const std::string from = fmt::format("g_C({})", reg), to = fmt::format("renutInstanceC({}u)", reg - 6);
        const size_t at = out.find(from, main);
        if (at == std::string::npos || out.find(from, at + 1) != std::string::npos)
            return false;
        out.replace(at, from.size(), to);
    }
    out.insert(main + 1, "#ifdef __spirv__\n#define renutInstanceC(R) g_UboVertex.v[16u + iInstanceId * 4u + (R)]\n#else\n"
                         "#define renutInstanceC(R) g_C(16u + iInstanceId * 4u + (R))\n#endif\n");
    recompiler.floatConstants[0] = 0xFFFF000Fu;
    for (uint32_t w = 1; w < 8; ++w)
        recompiler.floatConstants[w] = ~0u;
    return true;
}
#endif

// Per-shader recompile failures, collected from the parallel loop and reported before exit.
struct ShaderFailure
{
    XXH64_hash_t hash;
    std::string reason;
};

static std::mutex g_failureMutex;
static std::vector<ShaderFailure> g_failures;
// ME3 (2026-12-10): shaders whose DXIL (D3D12) did not compile or validate but whose SPIR-V did: kept for Vulkan and
// the deko3d build instead of being left out whole (DXC's validator refused 7 of ME3's shaders: an SV_Position not
// written in every component, a read of an uninitialised register). Listed, not counted as failures.
static std::vector<ShaderFailure> g_dxilOnly;

// ME3 (2026-12-10): the compiled-blob cache. A pass used to send all ~52,000 shaders through DXC twice (DXIL and
// SPIR-V, 10-17 minutes), also when a few new captured shaders were the only change. With XENOS_RECOMP_BLOB_CACHE set
// (a folder kept between builds), each DXC result is stored under the XXH3 of the exact HLSL text with the stage /
// library / SPIR-V flags and kBlobCacheVersion; the next pass reads unchanged shaders back. DXC runs with no include
// handler, so the text is the whole input. Bump kBlobCacheVersion when dxc_compiler.cpp's arguments change. Failures
// are not stored (a fixed shader compiles again).
constexpr uint64_t kBlobCacheVersion = 1;
static std::filesystem::path g_blobCacheDir;
static std::atomic<size_t> g_blobHits{0}, g_blobMisses{0};

static uint64_t BlobKey(const std::string& text, uint32_t flags)
{
    return XXH3_64bits_withSeed(text.data(), text.size(), (kBlobCacheVersion << 32) | flags);
}

static bool ReadBlob(const std::filesystem::path& path, std::vector<uint8_t>& out)
{
    FILE* f = fopen(path.string().c_str(), "rb");
    if (!f)
        return false;
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    bool ok = size > 0;
    if (ok)
    {
        out.resize(size_t(size));
        ok = fread(out.data(), 1, out.size(), f) == out.size();
    }
    fclose(f);
    return ok;
}

static void WriteBlob(const std::filesystem::path& path, const std::vector<uint8_t>& data)
{
    // Written beside, then renamed: a pass stopped midway never leaves a short blob under the real name.
    std::filesystem::path tmp = path;
    tmp += fmt::format(".{}.tmp", std::hash<std::thread::id>{}(std::this_thread::get_id()));
    FILE* f = fopen(tmp.string().c_str(), "wb");
    if (!f)
        return;
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    std::error_code ec;
    if (ok)
        std::filesystem::rename(tmp, path, ec);
    if (!ok || ec)
        std::filesystem::remove(tmp, ec);
}

int main(int argc, char** argv)
{
#ifndef XENOS_RECOMP_INPUT
    if (argc < 4)
    {
#ifdef RENUT_RECOMP
        printf("Usage: XenosRecomp [input path] [output path] [shader common header file path] [optional: HLSL dump dir]");
#else
        printf("Usage: XenosRecomp [input path] [output path] [shader common header file path]");
#endif
        return 0;
    }
#endif

    const char* input =
#ifdef XENOS_RECOMP_INPUT 
        XENOS_RECOMP_INPUT
#else
        argv[1]
#endif
    ;

    const char* output =
#ifdef XENOS_RECOMP_OUTPUT 
        XENOS_RECOMP_OUTPUT
#else
        argv[2]
#endif
        ;
    
    const char* includeInput =
#ifdef XENOS_RECOMP_INCLUDE_INPUT
        XENOS_RECOMP_INCLUDE_INPUT
#else
        argv[3]
#endif
        ;

#ifdef RENUT_RECOMP
    std::string hlslDumpDir;
    if (argc > 4)
        hlslDumpDir = argv[4];
    else if (const char* env = std::getenv("XENOS_RECOMP_HLSL_DUMP"))
        hlslDumpDir = env;
#endif

    size_t includeSize = 0;
    auto includeData = readAllBytes(includeInput, includeSize);
    std::string_view include(reinterpret_cast<const char*>(includeData.get()), includeSize);

    if (std::filesystem::is_directory(input))
    {
        std::vector<std::unique_ptr<uint8_t[]>> files;
        std::map<XXH64_hash_t, RecompiledShader> shaders;
        if (const char* blobDir = std::getenv("XENOS_RECOMP_BLOB_CACHE"); blobDir && *blobDir)
        {
            std::error_code ec;
            g_blobCacheDir = blobDir;
            std::filesystem::create_directories(g_blobCacheDir, ec);
            if (ec)
                g_blobCacheDir.clear();
        }

        for (auto& file : std::filesystem::recursive_directory_iterator(input))
        {
            if (std::filesystem::is_directory(file))
            {
                continue;
            }
            
            size_t fileSize = 0;
            auto fileData = readAllBytes(file.path().string().c_str(), fileSize);
            bool foundAny = false;
#ifdef RENUT_RECOMP
            int containerIndex = 0;
#endif

            for (size_t i = 0; fileSize > sizeof(ShaderContainer) && i < fileSize - sizeof(ShaderContainer) - 1;)
            {
                auto shaderContainer = reinterpret_cast<const ShaderContainer*>(fileData.get() + i);
                size_t dataSize = shaderContainer->virtualSize + shaderContainer->physicalSize;

                if ((shaderContainer->flags & 0xFFFFFF00) == 0x102A1100 &&
                    dataSize <= (fileSize - i) &&
                    // ME3 (2026-12-12, ultimate base port 68, blur-nx's): a two-binding vertex shader (flags bit 0x20)
                    // keeps its second binding's tables at 0x1C / 0x20; one microcode serves both and Renut takes the
                    // input layout from the declaration, so it is taken too (it was skipped without a word).
                    ((shaderContainer->flags & 0x20) != 0 ||
                     (shaderContainer->field1C == 0 && shaderContainer->field20 == 0)))
                {
                    XXH64_hash_t hash = XXH3_64bits(shaderContainer, dataSize);
                    auto shader = shaders.try_emplace(hash);
                    if (shader.second)
                    {
                        shader.first->second.data = fileData.get() + i;
#ifdef RENUT_RECOMP
                        std::string stem = file.path().stem().string();
                        if (containerIndex > 0)
                            stem += fmt::format(".{}", containerIndex);
                        shader.first->second.sourceName = std::move(stem);
#endif
                        foundAny = true;
                    }

#ifdef RENUT_RECOMP
                    ++containerIndex;
#endif
                    i += dataSize;
                }
                else
                {
                    i += sizeof(uint32_t);
                }
            }

            if (foundAny)
                files.emplace_back(std::move(fileData));
        }

#ifdef RENUT_RECOMP
        if (!hlslDumpDir.empty())
            std::filesystem::create_directories(hlslDumpDir);
        for (const XXH64_hash_t hash : kInstancedShaders)
        {
            const auto it = shaders.find(hash);
            if (it == shaders.end())
                continue;
            RecompiledShader copy;
            copy.data = it->second.data;
            copy.sourceName = it->second.sourceName + ".inst";
            copy.instanced = true;
            shaders.emplace(hash ^ kInstancedHashXor, std::move(copy));
        }
#endif

        std::atomic<uint32_t> progress = 0;

        std::for_each(std::execution::par_unseq, shaders.begin(), shaders.end(), [&](auto& hashShaderPair)
            {
                auto& shader = hashShaderPair.second;
                const XXH64_hash_t hash = hashShaderPair.first;

                auto recordFailure = [hash](const char* reason)
                {
                    std::lock_guard<std::mutex> lock(g_failureMutex);
                    g_failures.push_back({hash, reason});
                };

                thread_local ShaderRecompiler recompiler;
                recompiler = {};
                try
                {
                    recompiler.recompile(shader.data, include);
                }
                catch (const std::exception& error)
                {
                    recordFailure(error.what());
                    return;
                }

#ifdef RENUT_RECOMP
                if (shader.instanced && !MakeInstanced(recompiler))
                {
                    recordFailure("me3_instancing: not the shader the copy was written for");
                    return;
                }
#endif
                shader.specConstantsMask = recompiler.specConstantsMask;
#ifdef RENUT_RECOMP
                shader.vertexFetchMemoryMask = recompiler.vertexFetchMemoryMask;
                shader.textureFetchMask = recompiler.textureFetchMask;
                std::copy(std::begin(recompiler.memExportConstants), std::end(recompiler.memExportConstants),
                    std::begin(shader.memExportConstants));
                std::copy(std::begin(recompiler.floatConstants), std::end(recompiler.floatConstants),
                    std::begin(shader.floatConstants));
                shader.cbufLiterals = recompiler.cbufLiterals;  // banjo-nx
                shader.shaderFlags = recompiler.shaderFlags;    // banjo-nx (banjo_gpu_depth_only)
                if (recompiler.isPixelShader)
                {
                    // banjo-nx (banjo_gpu_depth_only): the flags against the shader's own text (a kill is its only
                    // clip(); the alpha test, the blend skip and the early alpha discard in shader_common.h). A draw
                    // without its pixel shader must not lose a kill or a depth export the flags missed.
                    const bool kills = recompiler.out.find("clip(") != std::string::npos;
                    const bool depth = recompiler.out.find("SV_Depth") != std::string::npos;
                    if (kills != ((shader.shaderFlags & ShaderRecompiler::SHADER_FLAG_PIXEL_KILL) != 0))
                        recordFailure("banjo_gpu_depth_only: the kill flag does not match the shader's clip()");
                    if (depth != ((shader.shaderFlags & ShaderRecompiler::SHADER_FLAG_PIXEL_DEPTH) != 0))
                        recordFailure("banjo_gpu_depth_only: the depth flag does not match the shader's SV_Depth");
                    if (kills)
                        ++banjoKillShaders;
                    if (depth)
                        ++banjoDepthShaders;
                }
                shader.vertexInputs = recompiler.vertexInputs;

                // banjo-nx (package 27): the first of the two runs around tools/renut_early_alpha.py only dumps the
                // pixel shaders (BANJO_HLSL_DUMP_ONLY): no compile, and its cache file is thrown away.
                const bool dumpOnly = std::getenv("BANJO_HLSL_DUMP_ONLY") != nullptr;
                if (!hlslDumpDir.empty() && (recompiler.isPixelShader || !dumpOnly))
                {
                    auto path = std::filesystem::path(hlslDumpDir) /
                        (shader.sourceName.empty()
                            ? fmt::format("{}_{:016X}", recompiler.isPixelShader ? "ps" : "vs", hash)
                            : shader.sourceName);
                    path += ".hlsl";

                    std::string contents = fmt::format(
                        "// {} shader  hash=0x{:016X}  specConstants=0x{:X}\n",
                        recompiler.isPixelShader ? "pixel" : "vertex",
                        hash, recompiler.specConstantsMask);
                    contents.append(recompiler.out);
                    writeAllBytes(path.string().c_str(), contents.data(), contents.size());
                }
                if (dumpOnly)
                    return;

                // banjo-nx (package 27): a pass over the HLSL between two runs of this tool (tools/renut_early_alpha.py,
                // banjo_gpu_early_alpha): the first run dumps (XENOS_RECOMP_HLSL_DUMP), the pass rewrites the dumps,
                // and the second run compiles the file of BANJO_HLSL_OVERRIDE with this shader's dump name instead of
                // its own text where there is one. If the rewritten text does not compile, the shader's own text is
                // compiled instead (a shader is never lost to the pass).
                std::string originalHlsl;
                if (const char* overrideDir = std::getenv("BANJO_HLSL_OVERRIDE"); overrideDir && *overrideDir)
                {
                    auto path = std::filesystem::path(overrideDir) /
                        (shader.sourceName.empty()
                            ? fmt::format("{}_{:016X}", recompiler.isPixelShader ? "ps" : "vs", hash)
                            : shader.sourceName);
                    path += ".hlsl";
                    std::error_code ec;
                    if (std::filesystem::is_regular_file(path, ec))
                    {
                        size_t size = 0;
                        auto bytes = readAllBytes(path.string().c_str(), size);
                        if (bytes && size)
                        {
                            originalHlsl = std::move(recompiler.out);
                            recompiler.out.assign(reinterpret_cast<const char*>(bytes.get()), size);
                        }
                    }
                }
#endif

                thread_local DxcCompiler dxcCompiler;
                // ME3 (2026-12-10): DXC through the blob cache (XENOS_RECOMP_BLOB_CACHE): the same HLSL text and flags
                // give the same bytes, so an unchanged shader is read back instead of compiled twice again.
                auto compileCached = [&](bool library, bool toSpirv, std::vector<uint8_t>& out) -> bool
                {
                    const uint32_t flags = (recompiler.isPixelShader ? 1u : 0u) | (library ? 2u : 0u) | (toSpirv ? 4u : 0u);
                    std::filesystem::path path;
                    if (!g_blobCacheDir.empty())
                    {
                        path = g_blobCacheDir / fmt::format("{:016X}_{:X}.{}", BlobKey(recompiler.out, flags), flags,
                                                            toSpirv ? "spv" : "dxil");
                        if (ReadBlob(path, out))
                        {
                            g_blobHits.fetch_add(1, std::memory_order_relaxed);
                            return true;
                        }
                    }
                    IDxcBlob* blob = dxcCompiler.compile(recompiler.out, recompiler.isPixelShader, library, toSpirv);
                    if (blob == nullptr)
                        return false;
                    const auto* p = reinterpret_cast<const uint8_t*>(blob->GetBufferPointer());
                    out.assign(p, p + blob->GetBufferSize());
                    blob->Release();
                    g_blobMisses.fetch_add(1, std::memory_order_relaxed);
                    if (!path.empty())
                        WriteBlob(path, out);
                    return true;
                };

#ifdef XENOS_RECOMP_DXIL
                bool dxilOk = compileCached(recompiler.specConstantsMask != 0, false, shader.dxilBytes);
#ifdef RENUT_RECOMP
                if (!dxilOk && !originalHlsl.empty())
                {
                    // banjo-nx: the override did not compile; the shader's own text (above).
                    recompiler.out = std::move(originalHlsl);
                    originalHlsl.clear();
                    banjoOverrideFallbacks.fetch_add(1, std::memory_order_relaxed);
                    dxilOk = compileCached(recompiler.specConstantsMask != 0, false, shader.dxilBytes);
                }
#endif
                if (!dxilOk)
                {
                    // ME3 (2026-12-10): the SPIR-V below is still made; only a D3D12 run lacks this shader.
                    shader.dxilBytes.clear();
                    std::lock_guard<std::mutex> lock(g_failureMutex);
                    g_dxilOnly.push_back({hash, "dxc-dxil-compile-failed (SPIR-V kept)"});
                }
                else if (shader.dxilBytes.size() < 8 || *(reinterpret_cast<const uint32_t*>(shader.dxilBytes.data()) + 1) == 0)
                {
                    recordFailure("dxil-not-signed");
                    return;
                }
#endif

                std::vector<uint8_t> spirvBytes;
                bool spirvOk = compileCached(false, true, spirvBytes);
#ifdef RENUT_RECOMP
                if (!spirvOk && !originalHlsl.empty())
                {
                    // banjo-nx: as above, for SPIR-V (and the DXIL is the override's: compile both from the original).
                    recompiler.out = std::move(originalHlsl);
                    originalHlsl.clear();
                    banjoOverrideFallbacks.fetch_add(1, std::memory_order_relaxed);
#ifdef XENOS_RECOMP_DXIL
                    if (!compileCached(recompiler.specConstantsMask != 0, false, shader.dxilBytes))
                        shader.dxilBytes.clear();
#endif
                    spirvOk = compileCached(false, true, spirvBytes);
                }
#endif
                if (!spirvOk)
                {
                    recordFailure("dxc-spirv-compile-failed");
                    return;
                }

                if (!smolv::Encode(spirvBytes.data(), spirvBytes.size(), shader.spirv, smolv::kEncodeFlagStripDebugInfo))
                {
                    recordFailure("smolv-encode-failed");
                    return;
                }

#ifdef RENUT_RECOMP
                // banjo-nx (deko3d renderer, docs/deko3d-renderer.md): with BANJO_DEKO3D_SPIRV_DIR, also the SPIR-V the
                // deko3d build converts (tools/deko3d_shaders.py): -DBANJO_DEKO3D, D3D clip space. <dir>/<vs|ps>_<hash>.spv,
                // and <hash>.fail with DXC's reason when it does not compile. Game data: the build tree only.
                if (const char* dekoDir = std::getenv("BANJO_DEKO3D_SPIRV_DIR"); dekoDir && *dekoDir)
                {
                    const std::string stem = fmt::format("{}_{:016X}", recompiler.isPixelShader ? "ps" : "vs", hash);
                    std::error_code ec;
                    std::filesystem::create_directories(dekoDir, ec);
                    IDxcBlob* deko = dxcCompiler.compile(recompiler.out, recompiler.isPixelShader, false, true, true);
                    if (deko != nullptr)
                    {
                        const std::string path = (std::filesystem::path(dekoDir) / (stem + ".spv")).string();
                        writeAllBytes(path.c_str(), deko->GetBufferPointer(), deko->GetBufferSize());
                        deko->Release();
                    }
                    else
                    {
                        const std::string path = (std::filesystem::path(dekoDir) / (stem + ".fail")).string();
                        writeAllBytes(path.c_str(), "dxc", 3);
                        recordFailure("dxc-deko3d-compile-failed");
                    }
                }
#endif

                size_t currentProgress = ++progress;
                if ((currentProgress % 10) == 0 || (currentProgress == shaders.size() - 1))
                    fmt::println("Recompiling shaders... {}%", currentProgress / float(shaders.size()) * 100.0f);
            });

        if (!g_blobCacheDir.empty())
            fmt::println("Blob cache {}: {} DXC results read back, {} compiled", g_blobCacheDir.string(),
                         g_blobHits.load(), g_blobMisses.load());
        if (!g_dxilOnly.empty())
        {
            fmt::println(stderr, "DXIL-only failures ({}; their SPIR-V is in the cache, D3D12 lacks them):", g_dxilOnly.size());
            for (const auto& failure : g_dxilOnly)
                fmt::println(stderr, "  hash=0x{:016X} reason={}", failure.hash, failure.reason);
        }
        if (!g_failures.empty())
        {
            fmt::println(stderr, "Recompile failures ({}):", g_failures.size());
            for (const auto& failure : g_failures)
                fmt::println(stderr, "  hash=0x{:016X} reason={}", failure.hash, failure.reason);
            // Dunwall (2026-11-08): XENOS_RECOMP_MAX_FAILURES=<n> accepts up to n failed shaders (left out of the
            // cache; the renderer logs a shader missing from its table when the game uses it). Default 0: any
            // failure stops the build, as before.
            const char* maxEnv = std::getenv("XENOS_RECOMP_MAX_FAILURES");
            const size_t maxFailures = maxEnv ? size_t(std::strtoull(maxEnv, nullptr, 10)) : 0;
            if (g_failures.size() > maxFailures)
                return 2;
            fmt::println(stderr, "{} failure(s) accepted (XENOS_RECOMP_MAX_FAILURES={}): those shaders are left out",
                         g_failures.size(), maxFailures);
        }

#ifdef RENUT_RECOMP
        fmt::println("banjo-nx: {} predicated blocks without a branch, {} memory fetches in them (banjo_pred_select.h)",
                     banjo_pred_select::g_blocks.load(), banjo_pred_select::g_fetches.load());
        fmt::println("banjo-nx: {} bool specialization constants in {} shaders (banjo_bool_spec.h)",
                     banjo_bool_spec::g_constants.load(), banjo_bool_spec::g_shaders.load());
        fmt::println("banjo-nx: {} rewritten shaders (BANJO_HLSL_OVERRIDE) did not compile and kept their own text",
                     banjoOverrideFallbacks.load());
        fmt::println("banjo-nx: {} pixel shaders kill pixels, {} write depth (banjo_gpu_depth_only keeps them)",
                     banjoKillShaders.load(), banjoDepthShaders.load());
#endif
        fmt::println("Creating shader cache...");

        StringBuffer f;
#ifdef REBLUE_RECOMP
        f.println("#include \"gpu/shaders/shader_cache.h\"");
#else
        f.println("#include \"shader_cache.h\"");
#endif
        f.println("ShaderCacheEntry g_shaderCacheEntries[] = {{");

        std::vector<uint8_t> dxil;
        std::vector<uint8_t> spirv;
#ifdef RENUT_RECOMP
        StringBuffer vertexInputs;
        size_t vertexInputCount = 0;
        StringBuffer literals;     // banjo-nx (banjo_gpu_literals_cbuf): g_shaderLiterals
        size_t literalCount = 0;
#endif

        for (auto& [hash, shader] : shaders)
        {
#ifdef RENUT_RECOMP
            const uint32_t* me = shader.memExportConstants;
            const uint32_t* fc = shader.floatConstants;
            f.println("\t{{ 0x{:X}, {}, {}, {}, {}, {}, 0x{:X}, 0x{:X}, {{ 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X} }}, "
                "{{ 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X} }}, {}, {}, {}, {}, 0x{:X} }},",
                hash, dxil.size(), shader.dxilBytes.size(), spirv.size(), shader.spirv.size(), shader.specConstantsMask,
                shader.vertexFetchMemoryMask, shader.textureFetchMask,
                me[0], me[1], me[2], me[3], me[4], me[5], me[6], me[7],
                fc[0], fc[1], fc[2], fc[3], fc[4], fc[5], fc[6], fc[7],
                vertexInputCount, shader.vertexInputs.size(), literalCount, shader.cbufLiterals.size(),
                shader.shaderFlags);
            for (const auto& l : shader.cbufLiterals)
                literals.println("\t{{ {}, {{ 0x{:X}, 0x{:X}, 0x{:X}, 0x{:X} }} }},", l[0], l[1], l[2], l[3], l[4]);
            literalCount += shader.cbufLiterals.size();
            for (const auto& input : shader.vertexInputs)
            {
                vertexInputs.println("\t{{ {}, {}, {}, {}, {}, {}, {} }},", input.usage, input.usageIndex, input.fetchIndex,
                    input.format, input.flags, input.strideDwords, input.offsetDwords);
            }
            vertexInputCount += shader.vertexInputs.size();
#else
            f.println("\t{{ 0x{:X}, {}, {}, {}, {}, {} }},",
                hash, dxil.size(), shader.dxilBytes.size(), spirv.size(), shader.spirv.size(), shader.specConstantsMask);
#endif

            dxil.insert(dxil.end(), shader.dxilBytes.begin(), shader.dxilBytes.end());
            
            spirv.insert(spirv.end(), shader.spirv.begin(), shader.spirv.end());
        }

        f.println("}};");

#ifdef RENUT_RECOMP
        // An empty array is not valid C++; the extra entry is never indexed.
        f.println("ShaderVertexInput g_shaderVertexInputs[] = {{");
        f.out += vertexInputs.out;
        f.println("\t{{ 0, 0, 0, 0, 0, 0, 0 }},");
        f.println("}};");
        // banjo-nx (banjo_gpu_literals_cbuf): the literal registers the shaders read from their constant buffers.
        f.println("ShaderLiteral g_shaderLiterals[] = {{");
        f.out += literals.out;
        f.println("\t{{ 0, {{ 0, 0, 0, 0 }} }},");
        f.println("}};");
#endif

        fmt::println("Compressing DXIL cache...");

        // ME3 (2026-12-10): XENOS_RECOMP_ZSTD_LEVEL (1-22) for the two caches' compression; default the maximum. Level
        // 22 over ME3's 741 MB took ~2 minutes of every shader pass; the PC build passes 9 (seconds, ~30 % larger).
        int level = ZSTD_maxCLevel();
        if (const char* lv = std::getenv("XENOS_RECOMP_ZSTD_LEVEL"); lv && std::atoi(lv) >= 1)
            level = (std::min)(std::atoi(lv), ZSTD_maxCLevel());  // (std::min): windows.h defines min

#ifdef XENOS_RECOMP_DXIL
        std::vector<uint8_t> dxilCompressed(ZSTD_compressBound(dxil.size()));
        dxilCompressed.resize(ZSTD_compress(dxilCompressed.data(), dxilCompressed.size(), dxil.data(), dxil.size(), level));

        f.print("const uint8_t g_compressedDxilCache[] = {{");

        for (auto data : dxilCompressed)
            f.print("{},", data);

        f.println("}};");
        f.println("const size_t g_dxilCacheCompressedSize = {};", dxilCompressed.size());
        f.println("const size_t g_dxilCacheDecompressedSize = {};", dxil.size());
#else
        // mgr-nx-deko: retain the renderer's cache symbols when only Switch SPIR-V is built.
        f.println("const uint8_t g_compressedDxilCache[] = {{ 0 }};");
        f.println("const size_t g_dxilCacheCompressedSize = 0;");
        f.println("const size_t g_dxilCacheDecompressedSize = 0;");
#endif

        fmt::println("Compressing SPIRV cache...");

        std::vector<uint8_t> spirvCompressed(ZSTD_compressBound(spirv.size()));
        spirvCompressed.resize(ZSTD_compress(spirvCompressed.data(), spirvCompressed.size(), spirv.data(), spirv.size(), level));

        f.print("const uint8_t g_compressedSpirvCache[] = {{");

        for (auto data : spirvCompressed)
            f.print("{},", data);

        f.println("}};");

        f.println("const size_t g_spirvCacheCompressedSize = {};", spirvCompressed.size());
        f.println("const size_t g_spirvCacheDecompressedSize = {};", spirv.size());
        f.println("const size_t g_shaderCacheEntryCount = {};", shaders.size());
#ifdef RENUT_RECOMP
        // Entries carry vertexFetchMemoryMask, textureFetchMask, memExportConstants,
        // floatConstants and their range of g_shaderVertexInputs; 6: shaders with the
        // screen-space viewport epilogue and the rewritten memExport; 7 (banjo-nx, package 28):
        // shaderFlags.
        f.println("extern const uint32_t g_shaderCacheLayout = 7;");
#endif

        writeAllBytes(output, f.out.data(), f.out.size());
    }
    else
    {
        ShaderRecompiler recompiler;
        size_t fileSize;
        recompiler.recompile(readAllBytes(input, fileSize).get(), include);
        writeAllBytes(output, recompiler.out.data(), recompiler.out.size());
    }

    return 0;
}
