/**
 * @file    gpu/backend/render_thread.h
 * @brief   The renderer's own thread: everything that builds host GPU work runs
 *          there, in the order the game issued it.
 *
 * The game's D3D calls (hooks/) queue work instead of doing it: a draw takes a
 * snapshot of the device state it reads and copies of any data the game may
 * change after the call returns, and the render thread records it later. The
 * render thread owns every renderer structure (State(), textures, surfaces,
 * pipelines, the draw path) and takes State().mutex around each piece of work.
 *
 * Guest memory the draws read in place (vertex, index and texture data) stays
 * valid the way it does on the console: the game waits on a fence before
 * reusing it. Fences complete when the render thread has read the data of
 * the work kicked off before them (QueueFenceCompletion), and D3D's fence
 * waits wait for the render thread (hooks/device.cpp, CBlocker::Check).
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#include <rex/types.h>

namespace renut::gpu::render_thread {

// Runs 'work' on the render thread after everything queued before it, with
// State().mutex held.
void Queue(std::function<void()> work);

// The same without taking State().mutex, for work that takes it itself
// (Video::Present, record destruction).
void QueueUnlocked(std::function<void()> work);
// sa2-nx (2026-10-20, sa2_renut_prefetch_next): as Queue, and the two addresses (each may be null) are prefetched while
// the item before it runs.
void QueuePrefetched(const void *prefetch0, const void *prefetch1, std::function<void()> work);

// ME2 (2026-10-28, me2_occlusion_carry): an occlusion query's END / BEGIN without an item of its own. The next item
// the calling thread queues carries them: the render thread runs op(end, begin) (State().mutex held) right before that
// item's work, so they keep their place among this thread's work (END before BEGIN: a BEGIN given first, or a second
// END, makes the waiting ones an item of their own first). 0 = none. Every queued item checks one word; Umbra's tests
// (BEGIN, test box, END) put three items a test through the queue's lock before.
using CarriedOp = void (*)(uint64_t end_seq, uint64_t begin_seq);
void SetCarriedOp(CarriedOp op);
void CarryEnd(uint64_t seq);
void CarryBegin(uint64_t seq);
// What this thread still carries, as an item of its own.
void FlushCarried();
// Drops this thread's carried BEGIN 'seq' when nothing was queued since it (the issue is then never run on the render
// thread: the caller closes it itself). False: it has gone out already, or another one is carried.
bool CancelCarriedBegin(uint64_t seq);

// Writes 'fence' to the guest word at 'completion_va' (the device's fence
// completion, which IsFencePending and BlockOnFence read) once the work queued
// before it has run, and the guest callbacks up to 'after_callback' (see
// QueueCallbackMarker) have run: on the console the GPU calls them on its way
// to the fence, and the game may free what they use once it has passed.
void QueueFenceCompletion(u32 completion_va, u32 fence, uint64_t after_callback);

// Guest callbacks (D3DDevice_InsertCallback) are numbered from 1 by the game
// side (callbacks.h). The render thread reaches callback 'seq' once the work
// queued before this marker has run; a guest thread then runs it and reports
// with CallbacksRun, which writes the fence completions that waited for it.
void QueueCallbackMarker(uint64_t seq);
uint64_t CallbacksReached();
void CallbacksRun(uint64_t seq);

// Waits up to 'timeout' for the render thread to complete another fence or
// reach another callback. Returns false when it is not running (nothing would
// ever complete).
bool WaitForFenceProgress(std::chrono::milliseconds timeout);
// Port 563 (fnv-nx): the progress count now (any thread). Taken BEFORE a waiter checks its fence and runs the ready
// callbacks, and handed to the overload below, which returns at once when anything completed since: a completion
// between the check and the wait no longer costs the whole timeout (renut_fence_wait_snapshot).
uint64_t FenceProgress();
bool WaitForFenceProgress(uint64_t seen, std::chrono::milliseconds timeout);

// A guest frame: 'work' (the Swap) is queued; then the game thread waits while
// more than kMaxFramesAhead frames are queued but not yet done. Returns the
// number of frames the render thread has finished.
// ME3 (2026-12-13, port r1; the base's rr6_frames_ahead): the ceiling of me3_renut_frames_ahead (render_thread.cpp),
// which picks 0 or 1 (1 by default: as before).
constexpr uint64_t kMaxFramesAhead = 1;
uint64_t QueueFrame(std::function<void()> work);
// banjo-nx (2026-10-19, banjo_late_input): the late input delay (rex::latency's frame read delay), and its line for the
// 10 s report.
void InstallLateInput();
std::string LateInputReport();
uint64_t FramesDone();

// Waits until everything queued so far has run.
void Drain();

// The render thread blocked (on a GPU fence, for a back buffer, in a present
// held to the display's refresh) for the scope: not work, so not counted in
// its busy time (frame_stats' Render). Nothing on other threads.
class WaitScope {
public:
  WaitScope();
  ~WaitScope();
  WaitScope(const WaitScope &) = delete;
  WaitScope &operator=(const WaitScope &) = delete;

private:
  std::chrono::steady_clock::time_point start_;
  bool counted_;
};

// Shutdown: the thread finishes what is queued and ends; nothing waits for it
// any more. Does not wait itself (the thread may be waiting on the UI thread
// for the overlay). Work queued afterwards runs on the calling thread.
void Stop();

} // namespace renut::gpu::render_thread
