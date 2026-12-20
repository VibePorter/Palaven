/**
 * @file        rex/os/switch/runtime_switch.cpp
 * @brief       libnx startup constants for the Switch executable
 *
 * This file is compiled directly into the final executable, not into a
 * library.
 *
 * Everything here replaces weak libnx symbols, and crt0 only references them
 * weakly. A weak reference does not pull an object out of a static library, so
 * if this ended up in rexcore.a the linker would silently ignore it and the
 * defaults would be used: no error, no warning, and the process starting in a
 * different state than expected. skate3recomp-nx solves it the same way, adding
 * it to the game target.
 *
 * The values are those of MarathonRecomp-NX, a finished Horizon port.
 */

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>

#include <cxxabi.h>
#include <malloc.h>
#include <sys/reent.h>
#include <unistd.h>

#include <cerrno>

#include <cstdint>
#include <cstring>
#include <new>

#include <switch.h>

extern "C" void RexSwitchCrashLog(const char* reason, const ThreadExceptionDump* ctx, u64 stack,
                                  u64 pc);

extern "C" {
extern char *fake_heap_start, *fake_heap_end;  // libnx: the malloc heap's bounds
extern void* __malloc_av_[];                   // newlib: [2] is malloc's top chunk (plume reads it the same way)
}

namespace {

// ME3 (2026-12-12, ultimate base port 273, sasrt-nx 1.0.1): the heap's end as libnx's __libnx_initheap set it. The
// base records it in its own __libnx_initheap; ME3 keeps libnx's, so it is taken at the first constructor below (after
// libnx's heap setup, before anything could lower the end).
char* g_heap_initial_end = nullptr;

/*
 * ME3 (2026-12-12, ultimate base port 273, sasrt-nx 1.0.1's docked bad_alloc): with logging off the crash log said
 * nothing about the heap, so whether the heap was used up or malloc failed with room left (an sbrk race) could not be
 * told. A bad_alloc now adds the heap's figures to the crash reason:
 *   - room: what sbrk can still give (the heap's end minus the break);
 *   - malloc's arena, the bytes in use and the free pieces inside it (mallinfo, under malloc's lock), and its top chunk;
 *   - where the top chunk ends against the break (+0 when they agree; otherwise something moved the break under malloc);
 *   - any part of the heap's top taken off since start (a GPU region; 0 in ME3 today), of the heap's whole size.
 * Large room or a top chunk that does not end at the break: not a shortage. Little room and few free pieces: a shortage.
 */
void AppendHeapFigures(char* reason, size_t cap) {
  const struct mallinfo mi = mallinfo();
  char* const brk = static_cast<char*>(sbrk(0));
  char* const end = fake_heap_end;
  char* const top = static_cast<char*>(__malloc_av_[2]);
  const double mb = 1.0 / (1024.0 * 1024.0);
  const double room = (brk && end > brk) ? double(end - brk) * mb : 0.0;
  const long long top_end_vs_break =
      (top && brk) ? (long long)((top + mi.keepcost) - brk) : 0;
  const double region = (g_heap_initial_end && g_heap_initial_end > end) ? double(g_heap_initial_end - end) * mb : 0.0;
  const double whole = (g_heap_initial_end && fake_heap_start) ? double(g_heap_initial_end - fake_heap_start) * mb : 0.0;
  const size_t used = std::strlen(reason);
  if (used + 1 >= cap) return;
  std::snprintf(reason + used, cap - used,
                "\nheap at the failure: room %.1f MB (the heap's end minus the break); malloc's arena %.1f MB, in use "
                "%.1f MB, free pieces %.1f MB, top chunk %.1f MB ending at the break %+lld bytes; heap top taken off "
                "%.1f MB of the heap's %.1f MB",
                room, double(mi.arena) * mb, double(mi.uordblks) * mb, double(mi.fordblks) * mb,
                double(mi.keepcost) * mb, top_end_vs_break, region, whole);
}

/*
 * An uncaught exception. devkitA64's libstdc++ handler writes nothing
 * (rex_stderr.log came out empty when SetupVfs let a filesystem_error
 * escape), so the type and what() are recorded here; for std::filesystem
 * errors what() includes the path. It ends with error 2345-0104.
 */
[[noreturn]] void RexSwitchTerminate() {
  char reason[768] = "std::terminate without an active exception";
  if (std::exception_ptr current = std::current_exception()) {
    const std::type_info* type = abi::__cxa_current_exception_type();
    int status = -1;
    char* demangled = type ? abi::__cxa_demangle(type->name(), nullptr, nullptr, &status) : nullptr;
    const char* type_name = demangled ? demangled : (type ? type->name() : "?");
    try {
      std::rethrow_exception(current);
    } catch (const std::bad_alloc& e) {
      std::snprintf(reason, sizeof(reason), "std::terminate: %s: %s", type_name, e.what());
      AppendHeapFigures(reason, sizeof(reason));  // port 273
    } catch (const std::exception& e) {
      std::snprintf(reason, sizeof(reason), "std::terminate: %s: %s", type_name, e.what());
    } catch (...) {
      std::snprintf(reason, sizeof(reason), "std::terminate: %s", type_name);
    }
    std::free(demangled);
  }
  RexSwitchCrashLog(reason, nullptr, reinterpret_cast<u64>(__builtin_frame_address(0)),
                    reinterpret_cast<u64>(__builtin_return_address(0)));
  diagAbortWithResult(MAKERESULT(Module_Libnx, 104));
}

__attribute__((constructor(101))) void RexSwitchInstallTerminate() {
  g_heap_initial_end = fake_heap_end;  // port 273: libnx's heap setup has run (before any constructor)
  std::set_terminate(RexSwitchTerminate);
}

// ME3 (2026-12-12, ultimate base port 270, sasrt-nx 1.0.1 from blur-nx ae5e607a): the break (libsysbase's heap_start),
// moved only by _sbrk_r below, under malloc's lock.
char* g_break = nullptr;

}  // namespace

/*
 * ME3 (2026-12-12, ultimate base port 270, sasrt-nx 1.0.1 from blur-nx ae5e607a): newlib's break under malloc's lock.
 * libsysbase's _sbrk_r (devkitA64, a weak symbol) moves the break with a plain load and store of a static and no lock,
 * sbrk(0) included (it stores the break it read). newlib's own calls hold malloc's lock; ME3's other callers do not:
 * threading_posix.cpp's memory figures, plume's memoryFigures and this file's crash figures read the heap's room with
 * sbrk(0) from their own threads. One of them that loads the break just before malloc moves it and stores it just after
 * undoes malloc's move: newlib's next extend gets a break below its top's end ("a foreign sbrk call killed our space")
 * and malloc returns null with room left (Blur's and SASRT's bad_alloc); a lost trim leaks what it trimmed.
 * This _sbrk_r replaces libsysbase's (this file is linked into the executable as an object, so the strong symbol wins
 * and sbrk.o is never pulled): the same moves, under malloc's recursive lock. The break starts at libnx's
 * fake_heap_start, the end is fake_heap_end (or, with none set, the caller's stack); past the end it fails with ENOMEM.
 * The base's second half (plume_region_give_back_for_sbrk, the GPU region's free bottom handed back before a move
 * fails) is not taken: ME3's plume has no GPU region carved from the heap's top. No cvar, as in the base: a link-time
 * replacement.
 */
extern "C" __attribute__((used)) void* _sbrk_r(struct _reent* r, ptrdiff_t incr) {
  __malloc_lock(r);
  if (!g_break) g_break = fake_heap_start;
  char* const prev = g_break;
  char* const end = fake_heap_end ? fake_heap_end : static_cast<char*>(__builtin_frame_address(0));
  void* result;
  if (!prev || prev + incr > end) {
    r->_errno = ENOMEM;
    result = reinterpret_cast<void*>(-1);
  } else {
    g_break = prev + incr;
    result = prev;
  }
  __malloc_unlock(r);
  return result;
}

extern "C" {

/*
 * Declared as an application instead of an applet. It goes with title takeover,
 * which was measured to be mandatory: in applet mode the process gets 400 MB, and
 * guest physical memory alone is 512.
 */
u32 __nx_applet_type = AppletType_Application;

/*
 * With 0, libnx gives the newlib heap all available memory, and in this
 * project that is a mistake: the guest memory model remaps chunks of this heap
 * into the guest window and the 360 mirrors, and each of those mappings needs
 * the kernel to reserve memory of its own for the page tables. If the heap takes
 * everything, that memory does not exist.
 *
 * Measured on the console: with an uncapped heap, the game died with "could not
 * commit 0x1000 bytes" (kernel 2001-0103, out of memory) at ~1.8 GB mapped,
 * and even a 4 KB request and thread creation failed.
 *
 * It was lowered from 1,536 to 1,024 MB in case the NVIDIA driver was short of
 * room. That was not it: the 3,185 of 3,189 MB in the profiler is
 * InfoType_UsedMemorySize, which does not move on Horizon (it is the same with
 * 1,536 as with 1,024, and already before anything is loaded), so it does not
 * measure what it seemed to. It stays at 1,024 because that is enough, not
 * because it fixed anything.
 *
 * 1,024 MB leave plenty of room for what lives in the heap (the guest backing,
 * measured at 506 MB, the host thread stacks at 16 MB each, and whatever Mesa
 * asks for) and leave the rest free for the mappings. What the GPU uses
 * (textures, buffers and compiled shaders) does not come from here.
 */
/*
 * me2-nx-deko (2026-10-25): 2,048 MB. Only without a loader (an emulator starting the NRO directly; hbloader passes
 * its own heap): Renut's deko3d back end takes its memory blocks (buffers, image heap, shader code) and the shader
 * packages (deko3d_glsl.bin, deko3d_shaders.bin) from the heap too, and with 1,024 MB a 16 MB thread stack no longer
 * fit at the first level load (Ryujinx).
 * Raised to 2,688 MB: with 2,048 the first level load ran the heap dry in Ryujinx (memalign of the guest backing
 * failed, REX_GM_ERR_NOMEM, with 1,136 MB of the process still unused outside the heap).
 * Raised to 3,072 MB (2026-10-27): Ryujinx crashed in Omega (deko3d could not get a 64 MB block from a heap with
 * 400 MB free in 134,000 pieces) while 528 MB of the process stayed unused outside the heap. plume's deko3d back end
 * now also reserves its block arena at the first block (plume_deko3d.cpp, arenaTake).
 */
size_t __nx_heap_size = 3072ull * 1024 * 1024;  /* see below */

/*
 * The exception handler stack is no longer declared here.
 *
 * libnx has a single one for the whole process, and with twenty-odd threads
 * faulting at the same time they overwrote each other. There are now eight
 * stack and dump sets in exception_handler_switch.cpp, which hands them out.
 */

}  // extern "C"
