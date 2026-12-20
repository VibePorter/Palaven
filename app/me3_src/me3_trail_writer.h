#pragma once
#include <atomic>
#include <cstdint>

namespace me3_trail {
constexpr uint32_t kSize = 1u << 17, kMask = kSize - 1;

// One producer (TU6 RenderingThreadMain), one helper. Never store a context
// or a guest pointer in the queue. An overrun may spoil a prediction only.
struct Ring {
  alignas(64) std::atomic<const void*> owner{nullptr};
  alignas(64) uint32_t next = 0;
  alignas(64) std::atomic<uint32_t> published{0};
  alignas(64) std::atomic<uint32_t> slots[kSize]{};

  void Write(uint32_t address) {
    slots[next & kMask].store(address >> 6, std::memory_order_relaxed);
    if (!(++next & 31)) published.store(next, std::memory_order_release);
  }
  uint32_t operator[](uint32_t i) const {
    return slots[i & kMask].load(std::memory_order_relaxed);
  }
};

extern Ring ring;
struct RenderScope {
  explicit RenderScope(const void* context, const uint8_t* base);
  ~RenderScope();
  RenderScope(const RenderScope&) = delete;
  RenderScope& operator=(const RenderScope&) = delete;
  bool started = false;
};
void Shutdown();
}  // namespace me3_trail

// Evaluate the effective address only for the selected context, before a
// load can overwrite its index. The original guest operation always runs.
#define ME3_TRAIL_LOAD(context, address) do { \
  if (me3_trail::ring.owner.load(std::memory_order_relaxed) == &(context)) \
    me3_trail::ring.Write(static_cast<uint32_t>(address)); \
} while (false)
