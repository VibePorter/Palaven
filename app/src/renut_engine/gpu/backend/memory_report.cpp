/**
 * @file    gpu/backend/memory_report.cpp
 */
#include "renut_engine/gpu/backend/memory_report.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#endif
#if defined(__SWITCH__)
#include "renut_engine/gpu/backend/heap_report.h"
#include <malloc.h>
#include <switch.h>
#include <unistd.h>
extern "C" char *fake_heap_start, *fake_heap_end;
extern "C" size_t __nx_heap_size;  // libnx; the SDK's runtime_switch.cpp sets it
#endif

#include <rex/cvar.h>

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/render/pipeline.h"
#include "renut_engine/gpu/render/shader_library.h"
#include "renut_engine/gpu/render/surfaces.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/backend/video.h"

REXCVAR_DEFINE_DOUBLE(renut_memory_report, 30.0, "Nuts&Bolts/Debug",
                      "Seconds between memory reports in the log (process, GPU and the "
                      "renderer's pools); 0 turns them off.");

#if defined(__SWITCH__)
REXCVAR_DEFINE_INT32(banjo_renut_heap_walk_every, 1, "Nuts&Bolts/Debug",
                     "Walk malloc free lists on the first memory report and every N reports thereafter. "
                     "0 reports only the heap break and remaining headroom.")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif

namespace renut::gpu {

namespace {

// Private: memory only this process has (what Task Manager's "Memory" column
// shows on Windows); resident: what of it, and of shared mappings, is in RAM.
struct ProcessMemory {
  bool valid = false;
  uint64_t private_bytes = 0;
  uint64_t resident_bytes = 0;
};

ProcessMemory QueryProcessMemory() {
  ProcessMemory memory;
#if defined(_WIN32)
  PROCESS_MEMORY_COUNTERS_EX counters{};
  counters.cb = sizeof(counters);
  if (GetProcessMemoryInfo(GetCurrentProcess(),
                           reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
                           sizeof(counters))) {
    memory.valid = true;
    memory.private_bytes = counters.PrivateUsage;
    memory.resident_bytes = counters.WorkingSetSize;
  }
#elif defined(__linux__)
  // RssAnon: resident anonymous memory, the closest to Windows' private bytes.
  if (FILE *status = std::fopen("/proc/self/status", "r")) {
    char line[256];
    while (std::fgets(line, sizeof(line), status)) {
      unsigned long long kb = 0;
      if (std::sscanf(line, "RssAnon: %llu kB", &kb) == 1)
        memory.private_bytes = kb << 10;
      else if (std::sscanf(line, "VmRSS: %llu kB", &kb) == 1)
        memory.resident_bytes = kb << 10;
    }
    std::fclose(status);
    memory.valid = memory.resident_bytes != 0;
  }
#endif
  return memory;
}

double Mb(uint64_t bytes) {
  return double(bytes) / double(1u << 20);
}

} // namespace

void MaybeReportMemory() {
  using Clock = std::chrono::steady_clock;
  static Clock::time_point last = Clock::now();
  const double interval = REXCVAR_GET(renut_memory_report);
  const Clock::time_point now = Clock::now();
  if (interval <= 0.0 || std::chrono::duration<double>(now - last).count() < interval)
    return;
  last = now;

  // Outside State().mutex: the recording lock is never taken inside it.
  const CommandBufferMemory commands = CommandBufferMemoryUsage();

  auto &s = State();
  std::lock_guard lock(s.mutex);
  if (!s.host_ready)
    return;
  const ProcessMemory process = QueryProcessMemory();
  const GpuMemoryUsage gpu = QueryGpuMemory(s.device.get());
  size_t targets = 0;
  uint64_t target_bytes = 0;
  SurfaceMemoryLocked(targets, target_bytes);
  const TextureMemory textures = TextureMemoryLocked();
  const StreamCacheMemory streams = StreamCacheMemoryLocked();
  const PipelineCounts pipelines = PipelineCountsLocked();
  uint64_t uploads = 0, memexport = 0, readback = 0;
  for (uint32_t i = 0; i < kFramesInFlight; ++i) {
    uploads += s.uploads[i].Bytes();
    memexport += s.memexport_capacity[i] + s.memexport_scratch_capacity[i] +
                 s.exported_streams_capacity[i] + s.gpu_fetch_data_capacity[i];
    readback += s.memexport_readback_capacity[i];
  }

  RGPU_INFO("Memory: process {:.0f} MB private, {:.0f} MB resident; GPU {} (local {:.0f}/{:.0f} "
            "MB, shared {:.0f}/{:.0f} MB)",
            Mb(process.private_bytes), Mb(process.resident_bytes), gpu.valid ? "used/budget" : "n/a",
            Mb(gpu.local_used), Mb(gpu.local_budget), Mb(gpu.shared_used), Mb(gpu.shared_budget));
#if defined(__SWITCH__)
  // banjo-nx (2026-10-17): the Switch's malloc heap is fixed (__nx_heap_size, or the loader's), the guest's memory in
  // it: what the process line above cannot show there. GPU memory is not in it.
  {
    const size_t heap = envHasHeapOverride() ? size_t(envGetHeapOverrideSize()) : __nx_heap_size;
    // #744. This callback runs before present. The full walk holds malloc's lock
    // for tens of milliseconds. The SDK serializes sbrk(0) without scanning bins.
    static uint64_t reports = 0;
    const uint64_t index = reports++;
    const int32_t every = REXCVAR_GET(banjo_renut_heap_walk_every);
    const auto start = Clock::now();
    if (heap_report::ShouldWalk(index, every)) {
      const struct mallinfo mi = mallinfo();
      const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
      RGPU_INFO("Memory: heap {:.0f} MB in use of {:.0f} MB ({:.0f} MB taken from it so far, {:.0f} MB of that free in "
                "{} pieces) [heap744] report={} every={} walk_ms={:.3f}",
                Mb(mi.uordblks), Mb(heap), Mb(mi.arena), Mb(mi.fordblks), size_t(mi.ordblks), index + 1, every, ms);
    } else {
      const auto top = reinterpret_cast<uintptr_t>(sbrk(0));
      const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
      const auto first = reinterpret_cast<uintptr_t>(fake_heap_start);
      const auto end = reinterpret_cast<uintptr_t>(fake_heap_end);
      if (heap_report::ValidBreak(first, top, end)) {
        RGPU_INFO("Memory: heap {:.0f} MB extended of {:.0f} MB, {:.0f} MB above break "
                  "[heap744] report={} every={} break_ms={:.3f}",
                  Mb(top - first), Mb(heap), Mb(end - top), index + 1, every, ms);
      } else {
        RGPU_INFO("Memory: heap break unavailable [heap744] report={} every={} break_ms={:.3f}",
                  index + 1, every, ms);
      }
    }
  }
#endif
  RGPU_INFO("Memory: GPU: {} render targets {:.0f} MB (x{:.3g} scale), {} textures {:.0f} MB (of "
            "which {} resolve targets {:.0f} MB), memexport {:.0f} MB",
            targets, Mb(target_bytes), ResolutionScale().Factor(), textures.textures, Mb(textures.bytes),
            textures.resolve_targets, Mb(textures.resolve_bytes), Mb(memexport));
  RGPU_INFO("Memory: host: upload rings {:.0f} MB, stream cache {:.0f} MB in a {:.0f} MB pool "
            "({} streams, {} index ranges), memexport readback {:.0f} MB, command buffers "
            "{:.0f} MB in {} ({} live) + {:.0f} MB in {} spare, shader cache {:.0f} MB, "
            "pipelines {} built + {} prebuilt unused (of {} listed, {} waiting for their shaders)",
            Mb(uploads), Mb(streams.cached_bytes), Mb(streams.pool_bytes), streams.streams,
            streams.index_ranges, Mb(readback), Mb(commands.recorded_bytes), commands.recorded,
            commands.live, Mb(commands.spare_bytes), commands.spare, Mb(ShaderCacheHostBytes()),
            pipelines.built, pipelines.prebuilt_unused, pipelines.listed, pipelines.waiting);
}

} // namespace renut::gpu
