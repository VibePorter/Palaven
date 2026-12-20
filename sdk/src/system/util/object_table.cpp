/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>  // ME3 port 139
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/stream.h>
#include <rex/system/util/object_table.h>
#include <rex/system/xobject.h>
#include <rex/system/xthread.h>
#include <rex/sys_counters.h>

#include "../global_lock_spin.h"

// Port 589 (ds2-nx 4a53af4, its object table of 2026-11-27).
REXCVAR_DEFINE_BOOL(kernel_handle_release_unlocked, true, "Kernel",
                    "Port 589 (ds2-nx 4a53af4): a closed handle's object is released (its destructor run: a file's "
                    "close and write-back, an event's teardown) after the kernel's global critical region is left, not "
                    "inside it, where every other thread's kernel call waited for it (ds2-nx: a file's SD write-back "
                    "held the region up to 30 ms). The handle leaves the table under the region as before. false: "
                    "released inside the region, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(global_lock_spin, 48, "Kernel",
                     "Handle-table lookups and guest-object resolution try the global critical region this many "
                     "times (CPU yield between tries, ~1 us in total) before blocking in the kernel. 0 = block at "
                     "once (the original behaviour)");

// ME3 (2026-12-12, ultimate base port 139, blur-nx #56 and the Renut audit's #9): a handle lookup (every kernel call
// that takes a handle) took the global critical region, which every other kernel path holds too; it now takes the
// table's own short lock (table_mutex_ in object_table.h), and writers take both. The same entries are read and the
// same object retained, so lookups give the same answers; they only stop queueing behind unrelated kernel work.
REXCVAR_DEFINE_BOOL(kernel_handle_lookup_own_lock, true, "Kernel",
                    "blur-nx (#56, exact): a handle lookup takes the handle table's own lock, held only while an entry "
                    "is read or written, not the global critical region. false: the global critical region, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(kernel_handle_lookup_spin, true, "Kernel",
                    "blur-nx (the Renut audit's #9, exact): a handle lookup finding the handle table's own lock taken "
                    "(kernel_handle_lookup_own_lock) tries it global_lock_spin times more, a CPU yield between tries, "
                    "before it blocks in the kernel, as the global region's lookups did. false: it blocks at once")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-12, ultimate base port 588, ds2-nx 4a53af4): FindFreeSlot walked every live handle from last_free_entry_
// for each new one (ds2-nx: 6-10 ms of a 107 ms frame while an area streams in; UE3 streaming opens many handles). It
// now starts where the last free slot was found, a slot freed before that point moving the start back. Every slot
// before the hint, in the walk's order, is taken, so the slot found is the one the full walk finds: the same handle
// numbers.
REXCVAR_DEFINE_BOOL(kernel_handle_scan_hint, true, "Kernel",
                    "Port 588 (ds2-nx 4a53af4, exact): a new handle's free slot is searched from where the last one was "
                    "found (a slot freed before it moves the start back), not from the table's start every time. The "
                    "slot found is the same. false: the full walk, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::system::util {

namespace {
// Port 139: kernel_handle_lookup_own_lock latched in a byte (-1: not read yet), not a function-local static (a guard's
// load-acquire at every lookup). A late latch is harmless: writers always take table_mutex_.
std::atomic<int8_t> g_lookup_own_lock{-1};
inline bool LookupOwnLock() {
  int8_t v = g_lookup_own_lock.load(std::memory_order_relaxed);
  if (v < 0) [[unlikely]] {
    v = REXCVAR_GET(kernel_handle_lookup_own_lock) ? 1 : 0;
    g_lookup_own_lock.store(v, std::memory_order_relaxed);
  }
  return v != 0;
}

// Port 588 (the base's rex/system/util/object_slot_scan.h): FindFreeSlot's order is last_free .. capacity-1, then
// 0 .. last_free-1 (slot 0 is never given). A slot's place in it; UINT32_MAX for none.
inline uint32_t ObjectSlotScanRank(uint32_t slot, uint32_t last_free, uint32_t capacity) {
  if (capacity == 0 || slot >= capacity || last_free >= capacity) return UINT32_MAX;
  return slot >= last_free ? slot - last_free : capacity - last_free + slot;
}
// Where the walk starts: the hint when it is usable (inside the table, not slot 0), else last_free.
inline uint32_t ObjectSlotScanStart(uint32_t hint, uint32_t last_free, uint32_t capacity) {
  return (hint != 0 && hint < capacity) ? hint : last_free;
}
// The hint after `freed` was emptied: the slot itself if it comes before the hint in the order; 0 (not known) for a
// hint or slot that makes no sense, so the next walk starts from last_free as it always did.
inline uint32_t ObjectSlotScanHintAfterFree(uint32_t hint, uint32_t freed, uint32_t last_free, uint32_t capacity) {
  if (hint == 0) return 0;
  const uint32_t hr = ObjectSlotScanRank(hint, last_free, capacity);
  const uint32_t fr = ObjectSlotScanRank(freed, last_free, capacity);
  if (hr == UINT32_MAX || fr == UINT32_MAX || freed == 0) return 0;
  return fr < hr ? freed : hint;
}
}  // namespace

// Port 139: a writer's hold of table_mutex_ (the base's striped readers, its port 401, are off there and not taken).
struct ObjectTable::ScopedTableWriteLock {
  std::lock_guard<std::mutex> lock;
  explicit ScopedTableWriteLock(ObjectTable& o) : lock(o.table_mutex_) {}
};

ObjectTable::ObjectTable() {}

ObjectTable::~ObjectTable() {
  Reset();
}

void ObjectTable::Reset() {
  auto global_lock = global_critical_region_.Acquire();

  // ME3 port 139: the table taken out under table_mutex_, its objects released after (a release may destroy an object,
  // whose teardown may look a handle up; a lookup no longer waits for the global region).
  ObjectTableEntry* old_table;
  uint32_t old_capacity;
  {
    ScopedTableWriteLock table_lock(*this);
    old_table = table_;
    old_capacity = table_capacity_;
    table_capacity_ = 0;
    last_free_entry_ = 0;
    scan_from_ = 0;  // port 588
    table_ = nullptr;
  }

  // Release all objects.
  for (uint32_t n = 0; n < old_capacity; n++) {
    ObjectTableEntry& entry = old_table[n];
    if (entry.object) {
      entry.object->Release();
    }
  }
  free(old_table);
}

X_STATUS ObjectTable::FindFreeSlot(uint32_t* out_slot) {
  // Find a free slot.
  uint32_t slot = last_free_entry_;
  uint32_t scan_count = 0;
  // ME3 port 588 (kernel_handle_scan_hint): start at the hint (every slot before it, in this order, is taken), with the
  // walk's count set to its place in the order; a hint that is not usable starts from last_free_entry_ as before.
  static const bool use_hint = REXCVAR_GET(kernel_handle_scan_hint);
  if (use_hint) {
    const uint32_t start = ObjectSlotScanStart(scan_from_, last_free_entry_, table_capacity_);
    const uint32_t rank = ObjectSlotScanRank(start, last_free_entry_, table_capacity_);
    if (rank != UINT32_MAX) {
      slot = start;
      scan_count = rank;
    }
  }
  while (scan_count < table_capacity_) {
    ObjectTableEntry& entry = table_[slot];
    if (!entry.object) {
      if (use_hint) scan_from_ = slot;  // port 588
      *out_slot = slot;
      return X_STATUS_SUCCESS;
    }
    scan_count++;
    slot = (slot + 1) % table_capacity_;
    if (slot == 0) {
      // Never allow 0 handles.
      scan_count++;
      slot++;
    }
  }

  // Table out of slots, expand.
  uint32_t new_table_capacity = std::max(16 * 1024u, table_capacity_ * 2);
  if (!Resize(new_table_capacity)) {
    return X_STATUS_NO_MEMORY;
  }

  // Never allow 0 handles.
  slot = ++last_free_entry_;
  *out_slot = slot;

  return X_STATUS_SUCCESS;
}

bool ObjectTable::Resize(uint32_t new_capacity) {
  uint32_t new_size = new_capacity * sizeof(ObjectTableEntry);
  uint32_t old_size = table_capacity_ * sizeof(ObjectTableEntry);
  ScopedTableWriteLock table_lock(*this);  // ME3 port 139: realloc may move the table
  auto new_table = reinterpret_cast<ObjectTableEntry*>(realloc(table_, new_size));
  if (!new_table) {
    return false;
  }

  // Zero out new entries.
  if (new_size > old_size) {
    std::memset(reinterpret_cast<uint8_t*>(new_table) + old_size, 0, new_size - old_size);
  }

  last_free_entry_ = table_capacity_;
  scan_from_ = 0;  // ME3 port 588: the order changed
  table_capacity_ = new_capacity;
  table_ = new_table;

  return true;
}

X_STATUS ObjectTable::AddHandle(XObject* object, X_HANDLE* out_handle) {
  X_STATUS result = X_STATUS_SUCCESS;

  uint32_t handle = 0;
  {
    auto global_lock = global_critical_region_.Acquire();

    // Find a free slot.
    uint32_t slot = 0;
    result = FindFreeSlot(&slot);

    // Stash.
    if (XSUCCEEDED(result)) {
      {
        ScopedTableWriteLock table_lock(*this);  // ME3 port 139
        ObjectTableEntry& entry = table_[slot];
        entry.object = object;
        entry.handle_ref_count = 1;
      }
      handle = XObject::kHandleBase + (slot << 2);
      object->handles().push_back(handle);

      // Retain so long as the object is in the table.
      object->Retain();

      REXSYS_NOISY_DEBUG("Added handle:{:08X} for {}", handle, typeid(*object).name());
    }
  }

  if (XSUCCEEDED(result)) {
    if (out_handle) {
      *out_handle = handle;
    }
  }

  return result;
}

X_STATUS ObjectTable::DuplicateHandle(X_HANDLE handle, X_HANDLE* out_handle) {
  X_STATUS result = X_STATUS_SUCCESS;
  handle = TranslateHandle(handle);

  XObject* object = LookupObject(handle, false);
  if (object) {
    result = AddHandle(object, out_handle);
    object->Release();  // Release the ref that LookupObject took
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}

X_STATUS ObjectTable::RetainHandle(X_HANDLE handle) {
  auto global_lock = global_critical_region_.Acquire();

  ObjectTableEntry* entry = LookupTable(handle);
  if (!entry) {
    return X_STATUS_INVALID_HANDLE;
  }

  entry->handle_ref_count++;
  return X_STATUS_SUCCESS;
}

X_STATUS ObjectTable::ReleaseHandle(X_HANDLE handle) {
  auto global_lock = global_critical_region_.Acquire();

  ObjectTableEntry* entry = LookupTable(handle);
  if (!entry) {
    return X_STATUS_INVALID_HANDLE;
  }

  if (--entry->handle_ref_count == 0) {
    // No more references. Remove it from the table.
    // Port 589 (kernel_handle_release_unlocked): removed under the region (the count can't be raised again between),
    // the object released after it is left. A caller that holds the region itself still releases inside it.
    static const bool release_unlocked = REXCVAR_GET(kernel_handle_release_unlocked);
    XObject* released = nullptr;
    const X_STATUS result = RemoveHandleLocked(handle, &released);
    if (release_unlocked)
      global_lock.unlock();
    if (released)
      released->Release();
    return result;
  }

  // FIXME: Return a status code telling the caller it wasn't released
  // (but not a failure code)
  return X_STATUS_SUCCESS;
}

X_STATUS ObjectTable::RemoveHandle(X_HANDLE handle) {
  // Port 589 (ds2-nx 4a53af4, kernel_handle_release_unlocked): the removal under the global region, the object released
  // once it is left. false: released inside it, as before.
  static const bool release_unlocked = REXCVAR_GET(kernel_handle_release_unlocked);
  XObject* released = nullptr;
  X_STATUS result;
  {
    auto global_lock = global_critical_region_.Acquire();
    result = RemoveHandleLocked(handle, &released);
    if (released && !release_unlocked) {
      released->Release();
      released = nullptr;
    }
  }
  if (released)
    released->Release();
  return result;
}

X_STATUS ObjectTable::RemoveHandleLocked(X_HANDLE handle, XObject** out_release) {
  *out_release = nullptr;

  handle = TranslateHandle(handle);
  if (!handle) {
    return X_STATUS_INVALID_HANDLE;
  }

  // Port 589 (with blur-nx's #56): the entry found under the global region the caller holds (a resize between the
  // lookup and the lock moved it before).
  ObjectTableEntry* entry = LookupTable(handle);
  if (!entry) {
    return X_STATUS_INVALID_HANDLE;
  }

  if (entry->object) {
    auto object = entry->object;
    {
      ScopedTableWriteLock table_lock(*this);  // ME3 port 139
      entry->object = nullptr;
    }
    // ME3 port 588: a slot freed before the hint moves it back (under the global region the caller holds).
    scan_from_ = ObjectSlotScanHintAfterFree(scan_from_, GetHandleSlot(handle), last_free_entry_, table_capacity_);
    assert_zero(entry->handle_ref_count);
    entry->handle_ref_count = 0;

    // Walk the object's handles and remove this one.
    auto handle_entry = std::find(object->handles().begin(), object->handles().end(), handle);
    if (handle_entry != object->handles().end()) {
      object->handles().erase(handle_entry);
    }

    REXSYS_NOISY_DEBUG("Removed handle:{:08X} for {}", handle, typeid(*object).name());

    // Remove object name from mapping to prevent naming collision.
    if (!object->name().empty()) {
      RemoveNameMapping(object->name());
    }
    // Release now that the object has been removed from the table: by the caller (port 589), inside the global
    // region or after it.
    *out_release = object;
  }

  return X_STATUS_SUCCESS;
}

std::vector<object_ref<XObject>> ObjectTable::GetAllObjects() {
  auto lock = global_critical_region_.Acquire();
  std::vector<object_ref<XObject>> results;

  for (uint32_t slot = 0; slot < table_capacity_; slot++) {
    auto& entry = table_[slot];
    if (entry.object && std::find(results.begin(), results.end(), entry.object) == results.end()) {
      entry.object->Retain();
      results.push_back(object_ref<XObject>(entry.object));
    }
  }

  return results;
}

void ObjectTable::PurgeAllObjects() {
  auto lock = global_critical_region_.Acquire();
  for (uint32_t slot = 0; slot < table_capacity_; slot++) {
    auto& entry = table_[slot];
    if (entry.object && !entry.object->is_host_object()) {
      entry.handle_ref_count = 0;
      // ME3 port 139: the entry cleared under table_mutex_, its object released after (in the same order as before),
      // so a lookup never retains an object this release is destroying.
      XObject* object;
      {
        ScopedTableWriteLock table_lock(*this);
        object = entry.object;
        entry.object = nullptr;
      }
      object->Release();
    }
  }
  scan_from_ = 0;  // ME3 port 588: slots anywhere were freed
}

ObjectTable::ObjectTableEntry* ObjectTable::LookupTable(X_HANDLE handle) {
  handle = TranslateHandle(handle);
  if (!handle) {
    return nullptr;
  }

  auto global_lock = global_critical_region_.Acquire();

  // Lower 2 bits are ignored.
  uint32_t slot = GetHandleSlot(handle);
  if (slot < table_capacity_) {
    return &table_[slot];
  }

  return nullptr;
}

// Generic lookup
template <>
object_ref<XObject> ObjectTable::LookupObject<XObject>(X_HANDLE handle) {
  auto object = ObjectTable::LookupObject(handle, false);
  auto result = object_ref<XObject>(reinterpret_cast<XObject*>(object));
  return result;
}

XObject* ObjectTable::LookupObject(X_HANDLE handle, bool already_locked) {
  handle = TranslateHandle(handle);
  if (!handle) {
    return nullptr;
  }

  XObject* object = nullptr;
  std::unique_lock<std::recursive_mutex> region;
  // ME3 port 139 (kernel_handle_lookup_own_lock): the table's own lock (see table_mutex_); a lookup finding it taken
  // counts as kObjBlocked, as one finding the global region taken did, and (kernel_handle_lookup_spin) tries it
  // global_lock_spin times more, a CPU yield between tries, before it blocks in the kernel.
  std::unique_lock<std::mutex> table_lock;
  if (LookupOwnLock()) {
    table_lock = std::unique_lock<std::mutex>(table_mutex_, std::try_to_lock);
    if (!table_lock.owns_lock()) {
      REX_SYS_COUNT(rex::syscount::kObjBlocked, 1);
      static const bool spin = REXCVAR_GET(kernel_handle_lookup_spin);
      bool got = false;
      if (spin) {
        for (int32_t i = REXCVAR_GET(global_lock_spin); i > 0 && !got; --i) {
          CpuRelax();
          got = table_lock.try_lock();
        }
      }
      if (!got) table_lock.lock();
    }
  } else if (!already_locked) {
    region = AcquireGlobalSpin(global_critical_region_.mutex(), rex::syscount::kObjBlocked);
  }
  REX_SYS_COUNT(rex::syscount::kObjLookup, 1);

  // Lower 2 bits are ignored.
  uint32_t slot = GetHandleSlot(handle);

  // Verify slot.
  if (slot < table_capacity_) {
    ObjectTableEntry& entry = table_[slot];
    if (entry.object) {
      object = entry.object;
    }
  }

  // Retain the object pointer.
  if (object) {
    object->Retain();
  }

  return object;
}

void ObjectTable::GetObjectsByType(XObject::Type type, std::vector<object_ref<XObject>>* results) {
  auto global_lock = global_critical_region_.Acquire();
  for (uint32_t slot = 0; slot < table_capacity_; ++slot) {
    auto& entry = table_[slot];
    if (entry.object) {
      if (entry.object->type() == type) {
        entry.object->Retain();
        results->push_back(object_ref<XObject>(entry.object));
      }
    }
  }
}

X_HANDLE ObjectTable::TranslateHandle(X_HANDLE handle) {
  if (handle == 0xFFFFFFFF) {
    // CurrentProcess
    // assert_always();
    return 0;
  } else if (handle == 0xFFFFFFFE) {
    // CurrentThread
    return XThread::GetCurrentThreadHandle();
  } else {
    return handle;
  }
}

X_STATUS ObjectTable::AddNameMapping(const std::string_view name, X_HANDLE handle) {
  std::lock_guard<std::mutex> name_lock(name_mutex_);
  if (name_table_.count(string::string_key_case(name))) {
    return X_STATUS_OBJECT_NAME_COLLISION;
  }
  name_table_.insert({string::string_key_case::create(name), handle});
  return X_STATUS_SUCCESS;
}

void ObjectTable::RemoveNameMapping(const std::string_view name) {
  // Names are case-insensitive.
  std::lock_guard<std::mutex> name_lock(name_mutex_);
  auto it = name_table_.find(string::string_key_case(name));
  if (it != name_table_.end()) {
    name_table_.erase(it);
  }
}

X_STATUS ObjectTable::GetObjectByName(const std::string_view name, X_HANDLE* out_handle) {
  // Names are case-insensitive.
  // Look up handle under name lock only -- do NOT hold name_mutex_ while
  // acquiring global lock (RemoveHandle takes global -> name ordering).
  X_HANDLE handle;
  {
    std::lock_guard<std::mutex> name_lock(name_mutex_);
    auto it = name_table_.find(string::string_key_case(name));
    if (it == name_table_.end()) {
      *out_handle = X_INVALID_HANDLE_VALUE;
      return X_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    handle = it->second;
  }
  *out_handle = handle;

  // Retain under global lock via normal LookupObject path.
  // The handle may have been removed between releasing name_mutex_ and
  // acquiring global lock -- LookupObject returns nullptr in that case.
  auto obj = LookupObject(handle, false);
  if (obj) {
    obj->RetainHandle();
    obj->Release();
  }

  return X_STATUS_SUCCESS;
}

bool ObjectTable::Save(stream::ByteStream* stream) {
  stream->Write<uint32_t>(table_capacity_);
  for (uint32_t i = 0; i < table_capacity_; i++) {
    auto& entry = table_[i];
    stream->Write<int32_t>(entry.handle_ref_count);
  }

  return true;
}

bool ObjectTable::Restore(stream::ByteStream* stream) {
  Resize(stream->Read<uint32_t>());
  for (uint32_t i = 0; i < table_capacity_; i++) {
    auto& entry = table_[i];
    // entry.object = nullptr;
    entry.handle_ref_count = stream->Read<int32_t>();
  }

  return true;
}

X_STATUS ObjectTable::RestoreHandle(X_HANDLE handle, XObject* object) {
  uint32_t slot = GetHandleSlot(handle);
  assert_true(table_capacity_ > slot);

  if (table_capacity_ > slot) {
    {
      ScopedTableWriteLock table_lock(*this);  // ME3 port 139
      table_[slot].object = object;
    }
    object->Retain();
  }

  return X_STATUS_SUCCESS;
}

}  // namespace rex::system::util
