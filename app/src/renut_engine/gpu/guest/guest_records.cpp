/**
 * @file    gpu/guest/guest_records.cpp
 */
#include "renut_engine/gpu/guest/guest_records.h"

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

#include <o1heap.h>
#include <rex/cvar.h>
#include <rex/system/xmemory.h>

#include "renut_engine/gpu/log.h"

REXCVAR_DEFINE_BOOL(rr6_records_lockfree, true, "Renut",
                    "From rr6-nx (renut_nx_ultimate_base port 47): records::Lookup and OwnsHeader answered from a "
                    "table over the record heap, without locks (a byte per 16-byte granule, marked under the existing "
                    "locks). The same answers. Off: the locked set and map")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace renut::gpu::records {

namespace {

// Records are small (headers + a few host pointers); 64 MiB is ample.
#if defined(MGR_RENUT_RENDERER)
// MGR retains its original guest resource objects. Reserve only a small arena
// for reNut records so renderer metadata does not consume 64 MiB of its 512 MiB
// guest physical memory before a stage can allocate its own resources.
constexpr u32 kHeapSize = 8u << 20;
#else
constexpr u32 kHeapSize = 64u << 20;
#endif

std::mutex g_heap_mutex;  // o1heap is not internally synchronised
O1HeapInstance *g_heap = nullptr;
bool g_oom_logged = false;

std::shared_mutex g_registry_mutex;
std::unordered_map<u32, RecordKind> g_registry;
std::atomic<uint64_t> g_generation{0};

// ME2 (2026-11-15, from rr6-nx through renut_nx_ultimate_base port 47, rr6_records_lockfree): the same answers as the
// registry and resource.cpp's owned headers, read without a lock (Lookup's shared_mutex is taken at every shader bind
// and vertex declaration lookup, on the UE3 render thread and on Renut's). Every record and owned header is an o1heap
// allocation, so it starts on an O1HEAP_ALIGNMENT boundary of the heap block: one byte per such granule says what is
// there (the low nibble the record kind + 1, 0 for none; the top bit an owned header). Pages of 4,096 entries (64 KiB
// of heap) are made at their first mark and never freed, so a reader holds a page without a lock. Marks are made under
// the registry's (or the owned set's) lock, after the containers, which are still kept: the locked path (the switch
// off) reads them. An address the table cannot hold (outside the block or between granules) is counted, and while any
// is, such addresses go to the locked path.
constexpr u32 kGranuleShift = 4;
static_assert(O1HEAP_ALIGNMENT == (1u << kGranuleShift), "an allocation starts on a granule");
constexpr u32 kPageShift = 16;
constexpr u32 kPages = kHeapSize >> kPageShift;
constexpr u32 kPageEntries = 1u << (kPageShift - kGranuleShift);
constexpr u8 kOwnedBit = 0x80;
constexpr u8 kKindMask = 0x0F;
static_assert(u32(RecordKind::IndexBuffer) + 1 <= kKindMask, "record kinds fit the low nibble");

std::atomic<u32> g_base_va{0};  // the heap block, set by Init before any allocation
std::atomic<std::atomic<u8> *> g_pages[kPages] = {};
std::mutex g_pages_mutex;  // making a page
std::atomic<u32> g_outside{0};  // marks the table could not hold

bool LockFreeOn() {
  static const bool on = REXCVAR_GET(rr6_records_lockfree);
  return on;
}

// The entry of guest_va, making its page if 'make'. nullptr: not a table address (*outside true), or its page was
// never made (nothing marked there).
std::atomic<u8> *Entry(u32 guest_va, bool make, bool *outside) {
  const u32 base = g_base_va.load(std::memory_order_acquire);
  const u32 off = guest_va - base;
  *outside = !base || off >= kHeapSize || (off & ((1u << kGranuleShift) - 1));
  if (*outside)
    return nullptr;
  std::atomic<std::atomic<u8> *> &slot = g_pages[off >> kPageShift];
  std::atomic<u8> *page = slot.load(std::memory_order_acquire);
  if (!page) {
    if (!make)
      return nullptr;
    std::lock_guard lock(g_pages_mutex);
    page = slot.load(std::memory_order_relaxed);
    if (!page) {
      page = new std::atomic<u8>[kPageEntries]();
      slot.store(page, std::memory_order_release);
    }
  }
  return &page[(off & ((1u << kPageShift) - 1)) >> kGranuleShift];
}

// Sets the bits of 'mask' in guest_va's entry to 'value'. False: the table cannot hold it.
bool Mark(u32 guest_va, u8 mask, u8 value) {
  bool outside = false;
  std::atomic<u8> *e = Entry(guest_va, true, &outside);
  if (!e)
    return false;
  u8 old = e->load(std::memory_order_relaxed);
  while (!e->compare_exchange_weak(old, u8((old & ~mask) | value), std::memory_order_release,
                                   std::memory_order_relaxed)) {
  }
  return true;
}

// The table's entry for guest_va: its byte (0 for an unmade page), or -1 when the locked path must answer (the
// switch off, or an address outside the table while marks are outside).
int Fast(u32 guest_va) {
  if (!LockFreeOn())
    return -1;
  bool outside = false;
  const std::atomic<u8> *e = Entry(guest_va, false, &outside);
  if (e)
    return e->load(std::memory_order_acquire);
  if (outside && g_outside.load(std::memory_order_acquire))
    return -1;
  return 0;
}

} // namespace

u32 AllocPhysicalBlock(u32 size) {
  // The physical window (64 KiB pages) maps host and guest addresses 1:1 in
  // offset, so a host pointer into it round-trips to a guest VA.
  rex::memory::BaseHeap *heap = REX_KERNEL_MEMORY()->LookupHeapByType(true, 64u * 1024u);
  if (!heap) {
    RGPU_ERROR("No guest physical heap");
    return 0;
  }
  u32 guest_va = 0;
  if (!heap->Alloc(size, 64u * 1024u,
                   rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
                   rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, true,
                   &guest_va)) {
    RGPU_ERROR("Reserving {} bytes of guest physical memory failed", size);
    return 0;
  }
  return guest_va;
}

bool Init() {
  std::lock_guard lock(g_heap_mutex);
  if (g_heap)
    return true;

  auto *memory = REX_KERNEL_MEMORY();
  const u32 guest_va = AllocPhysicalBlock(kHeapSize);
  if (!guest_va) {
    RGPU_ERROR("Record heap: reserving {} bytes failed", kHeapSize);
    return false;
  }
  g_heap = o1heapInit(memory->TranslateVirtual<void *>(guest_va), kHeapSize);
  if (!g_heap) {
    RGPU_ERROR("Record heap: o1heapInit failed");
    return false;
  }
  g_base_va.store(guest_va, std::memory_order_release);  // rr6_records_lockfree
  RGPU_INFO("Renderer record arena: {} MiB of guest physical memory", kHeapSize >> 20);
  return true;
}

void *AllocRaw(size_t size) {
  std::lock_guard lock(g_heap_mutex);
  if (!g_heap) {
    RGPU_ERROR("Record heap used before Init");
    return nullptr;
  }
  void *p = o1heapAllocate(g_heap, size ? size : 1);
  if (!p && !g_oom_logged) {
    RGPU_ERROR("Record heap exhausted ({} bytes requested)", size);
    g_oom_logged = true;
  }
  return p;
}

void FreeRaw(void *host) {
  if (!host)
    return;
  std::lock_guard lock(g_heap_mutex);
  if (g_heap)
    o1heapFree(g_heap, host);
}

// ME3 (2026-12-12, ultimate base port 452, with fable2-nx's map-node skip of 2026-11-19): Register and Unregister of a
// record the lock-free table holds take neither the map's lock nor its hash (Fable 2's 3D Engine thread: Register was
// 42 % of its operator new). The table's addresses are the record heap's, which exist only once Init has set its base;
// after that a table address is answered by Lookup's Fast path alone, so the map's node for it was never read. A record
// registered before Init (none expected) keeps the locked path for good (g_registered_before_init). Exact: Lookup gives
// the same answers. rr6_records_lockfree off: as before.
std::atomic<bool> g_registered_before_init{false};

void Register(u32 guest_va, RecordKind kind) {
  if (LockFreeOn() && !g_registered_before_init.load(std::memory_order_acquire) &&
      Mark(guest_va, kKindMask, u8(u32(kind) + 1)))  // port 452
    return;
  std::unique_lock lock(g_registry_mutex);
  if (!g_base_va.load(std::memory_order_acquire))
    g_registered_before_init.store(true, std::memory_order_release);  // port 452
  const bool added = g_registry.insert_or_assign(guest_va, kind).second;
  if (!Mark(guest_va, kKindMask, u8(u32(kind) + 1)) && added)  // rr6_records_lockfree
    g_outside.fetch_add(1, std::memory_order_release);
}

void Unregister(u32 guest_va) {
  if (LockFreeOn() && !g_registered_before_init.load(std::memory_order_acquire) &&
      Mark(guest_va, kKindMask, 0)) {  // port 452: a table address, never in the map
    g_generation.fetch_add(1, std::memory_order_release);
    return;
  }
  std::unique_lock lock(g_registry_mutex);
  const bool erased = g_registry.erase(guest_va) != 0;
  if (!Mark(guest_va, kKindMask, 0) && erased)  // rr6_records_lockfree
    g_outside.fetch_sub(1, std::memory_order_release);
  g_generation.fetch_add(1, std::memory_order_release);
}

uint64_t Generation() {
  return g_generation.load(std::memory_order_acquire);
}

bool Lookup(u32 guest_va, RecordKind *out_kind) {
  if (const int fast = Fast(guest_va); fast >= 0) {  // rr6_records_lockfree
    if (!(fast & kKindMask))
      return false;
    *out_kind = RecordKind((fast & kKindMask) - 1);
    return true;
  }
  std::shared_lock lock(g_registry_mutex);
  auto it = g_registry.find(guest_va);
  if (it == g_registry.end())
    return false;
  *out_kind = it->second;
  return true;
}

void MarkOwned(u32 guest_va, bool owned) {
  // resource.cpp's owned set changes under its own lock: the count of marks outside the table is kept here.
  if (!Mark(guest_va, kOwnedBit, owned ? kOwnedBit : 0))
    owned ? g_outside.fetch_add(1, std::memory_order_release) : g_outside.fetch_sub(1, std::memory_order_release);
}

int OwnedFast(u32 guest_va) {
  const int fast = Fast(guest_va);
  return fast < 0 ? -1 : (fast & kOwnedBit) != 0;
}

} // namespace renut::gpu::records
