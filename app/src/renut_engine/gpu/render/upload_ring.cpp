/**
 * @file    gpu/render/upload_ring.cpp
 */
#include "renut_engine/gpu/render/upload_ring.h"
#include "renut_engine/gpu/render/upload_ring_sizes.h"  // port 506

#include <algorithm>
#include <cstring>
#include <string>

#include "renut_engine/gpu/banjo_renut_tuning.h"  // banjo-nx: banjo_renut_memory_policy
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/log.h"

namespace renut::gpu {

namespace {
// ME3 (2026-12-13, port 397; fable2-nx 2026-11-19, the GPU's MMU fault at the page below a chunk): each chunk's first
// 64 KB stay unused. A vertex shader reads its fetch data through a window that starts at the fetch copy's address
// rounded down (deko3d: draw.cpp Deko3DBindFetchData; a shared chunk binds it from its start), and a fetch at a small
// negative offset from it read the bytes before: inside a chunk those of an earlier allocation, but for a fresh chunk's
// first allocation the page below the chunk, which nothing maps (Fable 2: MMU fault, the queue lost). The fetch reads
// the guard's mapped (never written) bytes instead. Exact: nothing else changes; 64 KB of each 32 MB chunk unused.
constexpr uint64_t kChunkGuard = 64ull << 10;
}  // namespace

bool UploadRing::Init(plume::RenderDevice *device, const char *name, bool constant_sets, bool host_cached) {
  device_ = device;
  name_ = name;
  constant_sets_ = constant_sets;
  host_cached_ = host_cached;
  chunks_.clear();
  current_ = 0;
  offset_ = kChunkGuard;  // ME3 (2026-12-13, port 397): see kChunkGuard
  return AddChunk(kChunkSize);
}

bool UploadRing::AddChunk(uint64_t min_size) {
  uint64_t size = std::max(kChunkSize, min_size);
  // Guest shaders on Vulkan read their constants with vk::RawBufferLoad from
  // these allocations: CONSTANT is what gives plume's Vulkan buffer a device
  // address (see AddressableBufferFlags).
  const auto flags = plume::RenderBufferFlag::CONSTANT | plume::RenderBufferFlag::VERTEX |
                     plume::RenderBufferFlag::INDEX | plume::RenderBufferFlag::DEVICE_ADDRESSABLE |
                     (host_cached_ ? plume::RenderBufferFlag::HOST_CACHED : plume::RenderBufferFlag::NONE);
  auto try_create = [&](uint64_t bytes) {
    return device_->createBuffer(plume::RenderBufferDesc::UploadBuffer(bytes, flags));
  };
  auto buffer = try_create(size);
  // ME3 (2026-12-12, ultimate base port 506, dmc_devil-nx v1.0.1 546fed5; me3_renut_upload_ring_reclaim, the callback
  // set only when on): a chunk that could not be made (DmC's repeated GPU out-of-memory errors; ME3's big level loads on
  // the 4 GB Switch) reclaims GPU memory and is tried again, then smaller chunks (8 MB, 4 MB, the request rounded up to
  // 1 MB, the request: never less than it). Without the callback: one try, as before.
  if (!buffer && reclaim_fn_) {
    reclaim_fn_();
    buffer = try_create(size);
    if (!buffer && size > min_size) {
      uint64_t smaller[4];
      const size_t count = UploadChunkFallbacks(size, min_size, smaller);
      for (size_t i = 0; i < count && !buffer; ++i) {
        if (auto next = try_create(smaller[i])) {
          size = smaller[i];
          buffer = std::move(next);
        }
      }
    }
    static uint32_t said = 0;
    if (said++ < 8)
      RGPU_WARN("Upload ring '{}': a {}-byte chunk could not be made; after the reclaim {} bytes made", name_,
                std::max(kChunkSize, min_size), buffer ? size : 0);
  }
  if (!buffer) {
    static uint32_t logged = 0;
    if (logged++ < 16)
      RGPU_ERROR("Upload ring '{}': createBuffer({} bytes, at least {}) failed", name_, size, min_size);
    return false;
  }
  void *mapped = buffer->map();
  if (!mapped) {
    RGPU_ERROR("Upload ring '{}': map failed", name_);
    return false;
  }
  buffer->setName(std::string(name_) + " #" + std::to_string(chunks_.size()));
  Chunk chunk;
  chunk.address = buffer->getDeviceAddress();
  chunk.mapped = static_cast<uint8_t *>(mapped);
  chunk.size = size;
  if (constant_sets_) {
    // One dynamic uniform buffer each, the layout of sets 5-7 of the draw layout (render/pipeline.cpp).
    auto make_set = [&](uint32_t range) {
      plume::RenderDescriptorSetBuilder builder;
      builder.begin();
      builder.addConstantBufferDynamic(0);
      builder.end();
      std::unique_ptr<plume::RenderDescriptorSet> set = builder.create(device_);
      if (set)
        set->setBuffer(0, buffer.get(), range);
      return set;
    };
    chunk.float_constants_set = make_set(kFloatConstantsUboBytes);
    chunk.shared_constants_set = make_set(kSharedConstantsUboBytes);
    if (!chunk.float_constants_set || !chunk.shared_constants_set) {
      RGPU_ERROR("Upload ring '{}': constant descriptor sets failed", name_);
      return false;
    }
  }
  chunk.buffer = std::move(buffer);
  chunks_.push_back(std::move(chunk));
  return true;
}

void UploadRing::Reset() {
  window_chunks_ = std::max(window_chunks_, current_ + 1);
  // banjo-nx: banjo_renut_memory_policy's trim interval (kTrimResets without it).
  if (++window_resets_ >= banjo::renut_gpu::UploadTrimResets(kTrimResets, kFramesInFlight)) {
    // A large chunk made for one big allocation goes too; the first one stays.
    if (chunks_.size() > window_chunks_)
      chunks_.resize(std::max<size_t>(window_chunks_, 1));
    window_chunks_ = 1;
    window_resets_ = 0;
  }
  current_ = 0;
  offset_ = kChunkGuard;  // ME3 (2026-12-13, port 397): see kChunkGuard
  // ME3 (2026-12-13, port 453): the extents from the guard on. Nothing is ever written below kChunkGuard (every chunk's
  // allocations start there), so once a chunk's first publish has cleaned [0, kChunkGuard) (a new chunk's written /
  // published start at 0) its lines stay clean: publishing them again each frame cleaned 64 KB (1,024 lines) a chunk
  // for nothing and counted it as published data. The GPU reads the same bytes.
  for (Chunk &chunk : chunks_)
    chunk.written = chunk.published = kChunkGuard;
}

void UploadRing::Publish() {
  if (!host_cached_)
    return;
  for (size_t i = 0; i <= current_ && i < chunks_.size(); ++i) {
    Chunk &chunk = chunks_[i];
    if (chunk.written > chunk.published) {
      // banjo-nx (2026-10-19, render-thread proposal 23): what the submit cleans, for the report (whether moving the
      // clean to another core is worth it once the constants are pushed).
      banjo::renut_gpu::CountRingPublished(chunk.written - chunk.published);
      const plume::RenderRange range(chunk.published, chunk.written);
      chunk.buffer->unmap(0, &range);  // plume: flushes the range of a persistently mapped buffer
      chunk.published = chunk.written;
    }
  }
}

void UploadRing::HandOff(std::vector<Range> &out) {
  if (!host_cached_)
    return;
  for (size_t i = 0; i <= current_ && i < chunks_.size(); ++i) {
    Chunk &chunk = chunks_[i];
    if (chunk.written > chunk.published) {
      banjo::renut_gpu::CountRingPublished(chunk.written - chunk.published);
      out.push_back({chunk.buffer.get(), chunk.published, chunk.written});
      chunk.published = chunk.written;
    }
  }
}

void UploadRing::CleanNow(const UploadAllocation &alloc) {
  if (!host_cached_ || !alloc || !alloc.size)
    return;
  for (Chunk &chunk : chunks_) {
    if (chunk.buffer.get() != alloc.ref.ref)
      continue;
    const plume::RenderRange range(alloc.ref.offset, alloc.ref.offset + alloc.size);
    chunk.buffer->unmap(0, &range);  // plume: cleans the range of a persistently mapped buffer
    return;
  }
}

uint64_t UploadRing::Bytes() const {
  uint64_t bytes = 0;
  for (const Chunk &chunk : chunks_)
    bytes += chunk.size;
  return bytes;
}

UploadAllocation UploadRing::Allocate(uint64_t size, uint64_t alignment) {
  UploadAllocation out;
  if (size == 0 || chunks_.empty())
    return out;
  alignment = std::max<uint64_t>(alignment, 16);
  for (;;) {
    Chunk &chunk = chunks_[current_];
    const uint64_t aligned = (offset_ + alignment - 1) & ~(alignment - 1);
    if (aligned + size <= chunk.size) {
      out.ref = plume::RenderBufferReference(chunk.buffer.get(), aligned);
      out.cpu = chunk.mapped + aligned;
      out.gpu_address = chunk.address ? chunk.address + aligned : 0;
      out.size = static_cast<uint32_t>(size);
      out.chunk_size = chunk.size;  // banjo-nx
      out.float_constants_set = chunk.float_constants_set.get();
      out.shared_constants_set = chunk.shared_constants_set.get();
      offset_ = aligned + size;
      chunk.written = offset_;
      return out;
    }
    // Next chunk, growing the ring if this frame outgrew every existing one.
    if (current_ + 1 >= chunks_.size() && !AddChunk(size + kChunkGuard))  // ME3 (2026-12-13, port 397): + the guard
      return out;
    ++current_;
    offset_ = kChunkGuard;  // ME3 (2026-12-13, port 397)
  }
}

UploadAllocation UploadRing::AllocateWithRoom(uint64_t size, uint64_t room, uint64_t alignment) {
  UploadAllocation out;
  if (size == 0 || chunks_.empty())
    return out;
  room = std::max(room, size);
  alignment = std::max<uint64_t>(alignment, 16);
  for (;;) {
    Chunk &chunk = chunks_[current_];
    const uint64_t aligned = (offset_ + alignment - 1) & ~(alignment - 1);
    if (aligned + room <= chunk.size) {
      out.ref = plume::RenderBufferReference(chunk.buffer.get(), aligned);
      out.cpu = chunk.mapped + aligned;
      out.gpu_address = chunk.address ? chunk.address + aligned : 0;
      out.size = static_cast<uint32_t>(size);
      out.chunk_size = chunk.size;
      out.float_constants_set = chunk.float_constants_set.get();
      out.shared_constants_set = chunk.shared_constants_set.get();
      offset_ = aligned + size;
      chunk.written = offset_;
      return out;
    }
    if (current_ + 1 >= chunks_.size() && !AddChunk(room + kChunkGuard))  // ME3 (2026-12-13, port 397): + the guard
      return out;
    ++current_;
    offset_ = kChunkGuard;  // ME3 (2026-12-13, port 397)
  }
}

UploadAllocation UploadRing::Upload(const void *data, uint64_t size, uint64_t alignment) {
  UploadAllocation out = Allocate(size, alignment);
  if (out && data)
    std::memcpy(out.cpu, data, size);
  return out;
}

} // namespace renut::gpu
