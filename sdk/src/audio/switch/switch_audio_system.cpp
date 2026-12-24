/**
 * @file        audio/switch/switch_audio_system.cpp
 * @brief       Audio output for Nintendo Switch through libnx audout
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/audio/switch/switch_audio_system.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <rex/assert.h>
#include <rex/audio/conversion.h>
#include <rex/audio/downmix.h>
#include <rex/audio/output_limit.h>
#include <rex/audio/flags.h>
#include <rex/cvar.h>
#include <rex/logging.h>

#include <switch.h>

#include "../../core/threading_switch.h"

// Passive counters: the audio thread neither writes reports nor pauses the game.
extern "C" void RexSwitchPerfAdd(unsigned id, u64 value);
extern "C" void RexSwitchPerfMax(unsigned id, u64 value);

REXCVAR_DECLARE(uint32_t, switch_audio_core_mask);  // system/xthread.cpp

REXCVAR_DEFINE_BOOL(audio_mute, false, "Audio", "Mute audio output");
REXCVAR_DEFINE_BOOL(audio_switch_pump, true, "Audio",
                    "Ask the game for one frame every 5.333 ms (187.5 Hz pump, like "
                    "MarathonRecomp-NX) instead of 4 in a row when each audout buffer is consumed, which "
                    "left the game's audio server voice without a packet (robotic audio); "
                    "read when the audio is opened");
// ME2 (2026-10-26): 16 (85 ms) instead of 10 (53 ms): ME2's audio server falls behind in the heavy scenes (XMA lock
// waits of 10-20 ms, CPU-bound frames); a longer cushion keeps the output going, at 32 ms more latency.
REXCVAR_DEFINE_BOOL(audio_switch_pump_inflight, true, "Audio",
                    "Switch, with audio_switch_pump: requests the game has not answered yet count toward "
                    "audio_switch_frames_in_queue, so a late game is not sent a burst of requests (ME2 cut-outs). "
                    "false = only the delivered frames count, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-11-07): with a guest voice probe (rex::audio::SetGuestVoiceProbe, ME2: me2_audio_gate.cpp = buffers
// queued in Wwise's XAudio2 voice) the pump keeps a real cushion and spends it when the game's mixer would play
// an empty voice. Without a probe nothing changes.
REXCVAR_DEFINE_INT32(audio_switch_refill_frames, 24, "Audio",
                     "With a guest voice probe: frames the pump keeps queued (24 = 128 ms; console-tested 2026-11-07: 0 dropouts). While below "
                     "it and the game's voice has 2+ buffers queued, 2 frames are requested a tick; 0 = never refill "
                     "(the queue then stays at ~2-5 frames as before). Capped by audio_switch_frames_in_queue")
    .range(0, 32);
REXCVAR_DEFINE_BOOL(audio_switch_voice_hold, true, "Audio",
                    "With a guest voice probe: no new frame request while the game's voice has nothing queued (the "
                    "game's mixer would mix silence), as long as more than audio_switch_hold_floor frames are queued");
REXCVAR_DEFINE_INT32(audio_switch_hold_floor, 2, "Audio",
                     "audio_switch_voice_hold stops holding when the queue is down to this many frames")
    .range(1, 16);
REXCVAR_DEFINE_INT32(audio_switch_report_s, 10, "Audio",
                     "With a guest voice probe: seconds between '[audio-pump]' lines (0 = none)")
    .range(0, 3600);
REXCVAR_DEFINE_INT32(audio_switch_frames_in_queue, 32, "Audio",
                     "With audio_switch_pump: game frames kept queued before audout "
                     "(cushion; 10 = 53 ms, 6 up to build 105). A longer queue lets the game wait without cutting the "
                     "output, at the cost of latency: sa2_audio_wait_server_ms waits up to 30 ms; read "
                     "when the audio is opened");
// ME3 (2026-12-12, ultimate base port 283, blur-nx 1bf84c4e): a test of the refused appends' second tries (Blur's boot
// crash of 17:32:19 had three in a row). Off.
REXCVAR_DEFINE_INT32(blur_audout_fail_inject, 0, "Blur/Debug",
                     "Switch: every this many audout appends, one is refused here as audout did (0x1099) before it is "
                     "sent, so the buffer goes the way of a refused one (0: off; a test boot only)")
    .range(0, 100000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::audio::nx {

namespace {

// Guest frames per audout buffer, and buffers kept queued in the device.
// 4 frames are 1024 samples (21.3 ms), the block size MarathonRecomp-NX found
// to be safe on the shared cores; three buffers cap the latency at ~64 ms.
constexpr uint32_t kFramesPerBuffer = 4;
constexpr uint32_t kBufferCount = 3;
constexpr uint32_t kBufferSamples = kFramesPerBuffer * SwitchAudioDriver::kChannelSamples;
constexpr uint32_t kBufferBytes = kBufferSamples * 2 * sizeof(s16);
// audout wants page-aligned sample memory.
constexpr uint32_t kBufferAllocBytes = (kBufferBytes + 0xFFF) & ~0xFFFu;

// Above guest threads (0x3B) so the device is never starved, like the audio
// pump of MarathonRecomp-NX (0x2B).
constexpr int kOutputThreadPriority = 0x2B;
constexpr size_t kOutputThreadStack = 0x10000;
// Bounded so the thread notices shutdown even if the device stops releasing.
constexpr u64 kWaitTimeoutNs = 100'000'000;
// audio_switch_pump: one frame (256 samples) every 5.333 ms with absolute deadlines. With this many
// frames queued or fewer, another one is requested on each tick, and below the minimum one more is
// requested to catch up (the system clock and the audio clock do not match exactly).
constexpr u64 kPumpIntervalNs = 1'000'000'000ull * SwitchAudioDriver::kChannelSamples / 48000;
constexpr size_t kTargetQueuedFrames = 6;
constexpr size_t kMinQueuedFrames = 2;

}  // namespace

/* --- driver ------------------------------------------------------------------ */

SwitchAudioDriver::SwitchAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
    : AudioDriver(memory), semaphore_(semaphore) {}

SwitchAudioDriver::~SwitchAudioDriver() {
  std::lock_guard<std::mutex> guard(frames_mutex_);
  while (!frames_unused_.empty()) {
    delete[] frames_unused_.top();
    frames_unused_.pop();
  }
  while (!frames_queued_.empty()) {
    delete[] frames_queued_.front();
    frames_queued_.pop();
  }
}

void SwitchAudioDriver::SubmitFrame(uint32_t frame_ptr) {
  // Runs inside the guest callback while it holds the global critical region:
  // copy and return, never block on the device.
  const auto input_frame = memory_->TranslateVirtual<float*>(frame_ptr);
  float* output_frame;
  {
    std::lock_guard<std::mutex> guard(frames_mutex_);
    if (frames_unused_.empty()) {
      output_frame = new float[kFrameSamples];
    } else {
      output_frame = frames_unused_.top();
      frames_unused_.pop();
    }
  }
  std::memcpy(output_frame, input_frame, kFrameSamples * sizeof(float));
  std::lock_guard<std::mutex> guard(frames_mutex_);
  frames_queued_.push(output_frame);
  // One request answered (never below 0: frames released by MixFrameInto without the pump are not counted).
  answered_.fetch_add(1, std::memory_order_relaxed);
  int32_t n = outstanding_.load(std::memory_order_relaxed);
  while (n > 0 && !outstanding_.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {
  }
}

bool SwitchAudioDriver::MixFrameInto(float* stereo_out, const StereoFold& fold, float gain,
                                     bool release) {
  float* frame;
  {
    std::lock_guard<std::mutex> guard(frames_mutex_);
    if (frames_queued_.empty()) {
      return false;
    }
    frame = frames_queued_.front();
    frames_queued_.pop();
  }
  std::array<float, kChannelSamples * 2> folded;
  conversion::sequential_6_BE_to_interleaved_2_LE(folded.data(), frame, kChannelSamples, fold,
                                                  gain);
  for (size_t i = 0; i < folded.size(); ++i) {
    stereo_out[i] += folded[i];
  }
  {
    std::lock_guard<std::mutex> guard(frames_mutex_);
    frames_unused_.push(frame);
  }
  // Exactly one release per frame really consumed: that is what lets the guest
  // render the next one. With audio_switch_pump, PumpTick requests them at a fixed rate.
  if (release) {
    auto released = semaphore_->Release(1, nullptr);
    assert_true(released);
  }
  return true;
}

size_t SwitchAudioDriver::QueuedFrames() {
  std::lock_guard<std::mutex> guard(frames_mutex_);
  return frames_queued_.size();
}

bool SwitchAudioDriver::RequestFrame() {
  // The semaphore has a maximum: if the game does not serve the requests, the excess ones are lost.
  if (!semaphore_->Release(1, nullptr)) return false;
  outstanding_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

/* --- system ------------------------------------------------------------------ */

struct SwitchAudioSystem::Output {
  Thread thread{};
  bool thread_created = false;
  std::atomic<bool> running{false};
  bool pump = false;  // audio_switch_pump, read when audio is opened
  size_t frames_in_queue = kTargetQueuedFrames;  // audio_switch_frames_in_queue, read when audio is opened
  bool audout_initialized = false;
  bool audout_started = false;
  std::array<AudioOutBuffer, kBufferCount> buffers{};
  std::array<s16*, kBufferCount> samples{};
  std::array<float, kBufferSamples * 2> mix{};
  // ME3 (2026-12-12, ultimate base port 283, blur-nx 28d95cb1): audout refused three appends (0x1099) in a row at
  // Blur's crash. A buffer that failed to append was out of the rotation for good (only released buffers are appended),
  // so after kBufferCount of them the output was silent for the rest of the session. The refused ones (bits by index)
  // are appended again, as filled, every 5 ms until audout takes them; the first 8 refusals and every 256th logged.
  uint32_t unappended = 0;
  uint64_t append_failures = 0, append_retried = 0;
  uint32_t fail_inject = 0;  // blur_audout_fail_inject, read when audio is opened
  uint64_t appends = 0;
  uint64_t unappended_since = 0;  // the tick of the first refusal still outstanding
};

std::unique_ptr<AudioSystem> SwitchAudioSystem::Create(
    runtime::FunctionDispatcher* function_dispatcher) {
  return std::make_unique<SwitchAudioSystem>(function_dispatcher);
}

SwitchAudioSystem::SwitchAudioSystem(runtime::FunctionDispatcher* function_dispatcher)
    : AudioSystem(function_dispatcher) {}

SwitchAudioSystem::~SwitchAudioSystem() {
  StopOutput();
}

X_STATUS SwitchAudioSystem::CreateDriver([[maybe_unused]] size_t index,
                                         rex::thread::Semaphore* semaphore,
                                         AudioDriver** out_driver) {
  assert_not_null(out_driver);
  // The device opens with the first client and then stays open, playing
  // silence while nobody renders.
  if (!output_ && !StartOutput()) {
    return X_STATUS_UNSUCCESSFUL;
  }
  auto driver = new SwitchAudioDriver(memory_, semaphore);
  {
    std::lock_guard<std::mutex> guard(drivers_mutex_);
    drivers_.push_back(driver);
  }
  *out_driver = driver;
  return X_STATUS_SUCCESS;
}

void SwitchAudioSystem::DestroyDriver(AudioDriver* driver) {
  assert_not_null(driver);
  auto switch_driver = static_cast<SwitchAudioDriver*>(driver);
  {
    std::lock_guard<std::mutex> guard(drivers_mutex_);
    drivers_.erase(std::remove(drivers_.begin(), drivers_.end(), switch_driver), drivers_.end());
  }
  delete switch_driver;
}

bool SwitchAudioSystem::StartOutput() {
  auto output = std::make_unique<Output>();
  output->pump = REXCVAR_GET(audio_switch_pump);
  output->fail_inject = static_cast<uint32_t>(std::max(REXCVAR_GET(blur_audout_fail_inject), 0));  // port 283
  output->frames_in_queue = static_cast<size_t>(std::clamp(REXCVAR_GET(audio_switch_frames_in_queue), 2, 32));
  REXLOG_INFO("SwitchAudioSystem: 187.5 Hz pump {}, {} frames queued", output->pump ? "active" : "off",
              output->frames_in_queue);

  Result rc = audoutInitialize();
  if (R_FAILED(rc)) {
    REXLOG_ERROR("SwitchAudioSystem: audoutInitialize failed: 0x{:08X}", rc);
    return false;
  }
  output->audout_initialized = true;
  REXLOG_INFO("SwitchAudioSystem: audout {} Hz, {} channels, PCM format {}",
              audoutGetSampleRate(), audoutGetChannelCount(), int(audoutGetPcmFormat()));
  if (audoutGetSampleRate() != 48000 || audoutGetChannelCount() != 2 ||
      audoutGetPcmFormat() != PcmFormat_Int16) {
    REXLOG_ERROR("SwitchAudioSystem: unexpected audout format");
    audoutExit();
    return false;
  }

  for (size_t i = 0; i < kBufferCount; ++i) {
    output->samples[i] = static_cast<s16*>(std::aligned_alloc(0x1000, kBufferAllocBytes));
    if (!output->samples[i]) {
      REXLOG_ERROR("SwitchAudioSystem: out of memory for audio buffers");
      output_ = std::move(output);
      StopOutput();
      return false;
    }
    std::memset(output->samples[i], 0, kBufferAllocBytes);
    AudioOutBuffer& buffer = output->buffers[i];
    buffer.next = nullptr;
    buffer.buffer = output->samples[i];
    buffer.buffer_size = kBufferAllocBytes;
    buffer.data_size = kBufferBytes;
    buffer.data_offset = 0;
  }

  rc = audoutStartAudioOut();
  if (R_FAILED(rc)) {
    REXLOG_ERROR("SwitchAudioSystem: audoutStartAudioOut failed: 0x{:08X}", rc);
    output_ = std::move(output);
    StopOutput();
    return false;
  }
  output->audout_started = true;

  output_ = std::move(output);
  output_->running = true;
  rc = threadCreate(
      &output_->thread,
      [](void* arg) { static_cast<SwitchAudioSystem*>(arg)->OutputThreadMain(); }, this, nullptr,
      kOutputThreadStack, kOutputThreadPriority, -2);
  if (R_FAILED(rc)) {
    REXLOG_ERROR("SwitchAudioSystem: threadCreate failed: 0x{:08X}", rc);
    output_->running = false;
    StopOutput();
    return false;
  }
  output_->thread_created = true;
  rc = threadStart(&output_->thread);
  if (R_FAILED(rc)) {
    REXLOG_ERROR("SwitchAudioSystem: threadStart failed: 0x{:08X}", rc);
    output_->running = false;
    StopOutput();
    return false;
  }
  return true;
}

void SwitchAudioSystem::StopOutput() {
  if (!output_) {
    return;
  }
  output_->running = false;
  if (output_->thread_created) {
    threadWaitForExit(&output_->thread);
    threadClose(&output_->thread);
  }
  if (output_->audout_started) {
    audoutStopAudioOut();
  }
  if (output_->audout_initialized) {
    audoutExit();
  }
  for (s16* samples : output_->samples) {
    std::free(samples);
  }
  output_.reset();
}

void SwitchAudioSystem::FillAndAppend(size_t buffer_index) {
  Output& output = *output_;
  output.mix.fill(0.0f);
  // Snapshot once, so a change mid-buffer cannot split it across two mixes.
  const StereoFold fold = GetStereoFold();
  const float gain = GetOutputGain();
  uint32_t frames_mixed = 0;
  uint32_t frames_missing = 0;
  {
    std::lock_guard<std::mutex> guard(drivers_mutex_);
    for (uint32_t frame = 0; frame < kFramesPerBuffer; ++frame) {
      float* out = output.mix.data() + frame * SwitchAudioDriver::kChannelSamples * 2;
      for (SwitchAudioDriver* driver : drivers_) {
        // A client with nothing queued contributes silence and gets no
        // release, exactly as the SDL driver does on underrun.
        if (driver->MixFrameInto(out, fold, gain, !output.pump)) {
          ++frames_mixed;
        } else {
          ++frames_missing;
        }
      }
    }
  }
  s16* samples = output.samples[buffer_index];
  bool pcm_nonzero = false;
  // How much the mix saturates before it is clipped (the crackling in handheld mode). Counting only.
  float pico = 0.0f;
  uint32_t saturated = 0;
  // Port 933: here, not in output.mix, which the dropout check below reads as the game mixed it.
  const StereoGain output_gain = GetStereoGain();
  if (REXCVAR_GET(audio_mute)) {
    std::memset(samples, 0, kBufferBytes);
  } else {
    for (size_t i = 0; i < output.mix.size(); ++i) {
      float value = std::isfinite(output.mix[i]) ? output.mix[i] : 0.0f;
      if (output_gain.gain != 1.0f) value *= output_gain.gain;
      const float magnitude = std::fabs(value);
      pico = std::max(pico, magnitude);
      saturated += magnitude > 1.0f ? 1 : 0;
      value = SoftLimit(value, output_gain.gain, output_gain.knee);  // a gain of 1 or less: unchanged
      samples[i] = static_cast<s16>(std::lrint(std::clamp(value, -1.0f, 1.0f) * 32767.0f));
      pcm_nonzero |= samples[i] != 0;
    }
  }
  // ME2 (2026-10-26): dropouts of the whole mix. Per 5.33 ms frame: audible (peak >= 0.002), or digital silence
  // (peak < 0.00005); a run of 1-24 silent frames (up to 128 ms) between audible frames is a dropout
  // (60 = dropouts, 61 = their frames). Longer runs are pauses. Only this thread runs it.
  {
    static bool was_audible = false;
    static uint32_t silent_run = 0;
    const size_t per_frame = SwitchAudioDriver::kChannelSamples * 2;
    for (uint32_t frame = 0; frame < kFramesPerBuffer; ++frame) {
      float frame_peak = 0.0f;
      const float* m = output.mix.data() + frame * per_frame;
      for (size_t i = 0; i < per_frame; ++i)
        frame_peak = std::max(frame_peak, std::isfinite(m[i]) ? std::fabs(m[i]) : 0.0f);
      if (frame_peak >= 0.002f) {
        if (was_audible && silent_run > 0 && silent_run <= 24) {
          RexSwitchPerfAdd(60, 1);
          RexSwitchPerfAdd(61, silent_run);
        }
        // ME2 (2026-10-26): every silence of up to ~2 s between audible frames, with its time (the log line's), to
        // line them up with IO and loads; the title-screen cut may be longer than the 128 ms counted above.
        if (was_audible && silent_run > 0 && silent_run <= 400) {
          static uint32_t logged = 0;
          if (logged < 600) {
            ++logged;
            REXLOG_INFO("[audio] {}: the whole mix silent for {:.1f} ms (ended now)",
                        silent_run <= 24 ? "dropout" : "silence", silent_run * 5.333f);
          }
        }
        was_audible = true;
        silent_run = 0;
      } else if (frame_peak < 0.00005f) {
        if (was_audible) ++silent_run;
        if (silent_run > 400) was_audible = false;  // a pause, not a cut
      } else {
        was_audible = false;  // a quiet tail, not a cut
        silent_run = 0;
      }
    }
  }
  RexSwitchPerfAdd(21, saturated);
  RexSwitchPerfAdd(22, pico >= 0.98f ? 1 : 0);
  RexSwitchPerfMax(23, static_cast<u64>(std::min(pico, 100.0f) * 10000.0f));
  output.buffers[buffer_index].data_size = kBufferBytes;
  output.buffers[buffer_index].data_offset = 0;
  ++output.appends;
  Result rc = (output.fail_inject && output.appends % output.fail_inject == 0)
                  ? MAKERESULT(153, 8)  // blur_audout_fail_inject: as audout's refusal (0x1099)
                  : audoutAppendAudioOutBuffer(&output.buffers[buffer_index]);
  RexSwitchPerfAdd(24, frames_mixed);
  RexSwitchPerfAdd(25, frames_missing);
  if (R_SUCCEEDED(rc)) {
    RexSwitchPerfAdd(26, pcm_nonzero ? 1 : 0);
    RexSwitchPerfAdd(27, 1);
  }
  if (R_FAILED(rc)) {
    // port 283: kept for another try (OutputThreadMain); the first 8 and every 256th logged.
    if (!output.unappended) output.unappended_since = armGetSystemTick();
    output.unappended |= 1u << buffer_index;
    const uint64_t n = ++output.append_failures;
    if (n <= 8 || (n & 255) == 0) {
      REXLOG_ERROR("SwitchAudioSystem: audoutAppendAudioOutBuffer failed: 0x{:08X} (failure {}; buffers waiting to be "
                   "appended again: 0x{:X})",
                   rc, n, output.unappended);
    }
  }
}

// port 283: the buffers audout refused, appended again as they were filled.
void SwitchAudioSystem::RetryUnappended() {
  Output& output = *output_;
  for (size_t i = 0; i < kBufferCount && output.unappended; ++i) {
    if (!(output.unappended & (1u << i))) continue;
    if (R_FAILED(audoutAppendAudioOutBuffer(&output.buffers[i]))) {
      ++output.append_failures;
      return;  // still refused: the next wake tries again
    }
    output.unappended &= ~(1u << i);
    ++output.append_retried;
    if (!output.unappended) {
      REXLOG_WARN("SwitchAudioSystem: audout takes buffers again, {:.0f} ms after the first refusal ({} refusals, {} "
                  "buffers appended on a later try so far)",
                  double(armTicksToNs(armGetSystemTick() - output.unappended_since)) / 1e6, output.append_failures,
                  output.append_retried);
    }
  }
}

void SwitchAudioSystem::PumpTick() {
  static const bool inflight = REXCVAR_GET(audio_switch_pump_inflight);
  // ME2 (2026-11-07): the game's voice state (see audio_switch_refill_frames). Read once a tick for all clients.
  const GuestVoiceProbe probe = GetGuestVoiceProbe();
  const int raw_voice = probe ? probe() : -1;
  // Safety net: a game voice that reads empty on more than a quarter of the ticks of a 10 s window cannot be true
  // (the mix would be in pieces anyway): the count is wrong, so the pump stops using it until a 2 s window under 5 %.
  // (v2 of 2026-11-07 counted the wrong callback, read 0 almost always and held every other tick: tearing.) v4 reads
  // XAudio2's own BuffersQueued, so it starts trusted: the start-up logos play in the first seconds.
  static uint64_t window_ticks = 0, window_empty = 0, voice_sum = 0, voice_ticks = 0;
  static bool distrust = false;
  if (raw_voice >= 0) {
    ++window_ticks;
    window_empty += raw_voice == 0;
    voice_sum += uint64_t(raw_voice);
    ++voice_ticks;
    if (window_ticks >= (distrust ? 375u : 1875u)) {
      const bool was = distrust;
      if (window_empty * 4 > window_ticks) distrust = true;
      else if (window_empty * 20 < window_ticks) distrust = false;
      if (distrust != was) {
        REXLOG_WARN("[audio-pump] the game's voice read empty on {} of {} ticks: {}", window_empty, window_ticks,
                    distrust ? "count ignored (pump as before)" : "count used again");
      }
      window_ticks = window_empty = 0;
    }
  }
  const int voice = distrust ? -1 : raw_voice;
  const size_t refill = std::min<size_t>(size_t(std::max(REXCVAR_GET(audio_switch_refill_frames), 0)),
                                         output_->frames_in_queue);
  const size_t hold_floor = size_t(REXCVAR_GET(audio_switch_hold_floor));
  const bool hold_on = REXCVAR_GET(audio_switch_voice_hold);
  // Report state (this thread only).
  static uint64_t ticks = 0, held = 0, hold_episodes = 0, hold_spent = 0, refills = 0, queued_sum = 0;
  static size_t queued_min = ~size_t(0), queued_max = 0;
  static bool holding = false;
  static u64 report_at = 0;
  bool held_now = false;
  size_t tick_queued = 0;
  std::lock_guard<std::mutex> guard(drivers_mutex_);
  for (SwitchAudioDriver* driver : drivers_) {
    const size_t queued = driver->QueuedFrames();
    // ME2 (2026-10-26): requests the game has not answered yet count as frames on their way. Without that, a game
    // late by N ticks got N more requests, then served them back to back: its mixer (XAudio2) ran N passes in a
    // row, faster than Wwise renders in real time, its voice starved and the whole mix went silent (digital zero)
    // while every output buffer was full - the cut-outs, worst during loads and fights.
    const int32_t outstanding = inflight ? std::max(driver->Outstanding(), 0) : 0;
    const size_t on_the_way = queued + size_t(outstanding);
    tick_queued = std::max(tick_queued, queued);  // the busiest client (an idle one keeps ~0)
    // ME2 (2026-11-07): the game's voice is empty (Wwise late): another mixer pass now would mix silence. While the
    // queue still has frames, ask for none and let the output play what it has; Wwise's next buffer ends the hold.
    if (hold_on && voice == 0 && queued > hold_floor) {
      held_now = true;
      continue;
    }
    if (voice == 0 && hold_on && queued <= hold_floor && holding) ++hold_spent;  // the cushion ran out while waiting
    if (on_the_way <= output_->frames_in_queue) {
      driver->RequestFrame();
      // Refill toward audio_switch_refill_frames at twice the real-time rate, only while the game's voice is two
      // buffers ahead (Wwise keeps up), so the extra passes cannot run it dry.
      if (voice >= 2 && outstanding <= 1 && on_the_way + 1 < refill) {
        driver->RequestFrame();
        ++refills;
      }
    }
    if (queued < kMinQueuedFrames) {
      // The queue has (almost) emptied: one more to catch up, whatever is on its way, so a request the game never
      // answers cannot stop the audio.
      driver->RequestFrame();
    }
    // Safety: a count stuck for 64 ticks (~340 ms) without an answer is dropped.
    if (inflight) driver->AgeOutstanding(64);
    if (inflight && outstanding >= 4) {
      static uint32_t logged = 0;
      if (logged < 200) {
        ++logged;
        REXLOG_INFO("[audio] the game is {} frame requests behind ({} frames queued): no new request this tick",
                    outstanding, queued);
      }
    }
  }
  if (!probe) return;
  ++ticks;
  queued_sum += tick_queued;
  queued_min = std::min(queued_min, tick_queued);
  queued_max = std::max(queued_max, tick_queued);
  if (held_now) {
    ++held;
    if (!holding) ++hold_episodes;
  }
  holding = held_now;
  const int32_t report_s = REXCVAR_GET(audio_switch_report_s);
  const u64 now = armGetSystemTick();
  if (report_s <= 0) return;
  if (report_at == 0) {
    report_at = now + armNsToTicks(u64(report_s) * 1'000'000'000ull);
    return;
  }
  if (now < report_at) return;
  report_at = now + armNsToTicks(u64(report_s) * 1'000'000'000ull);
  REXLOG_INFO(
      "[audio-pump] {} s: queue {}..{} frames (mean {:.1f}, refill target {}), {} requests to refill; game's voice "
      "{:.2f} buffers on average (now {}{}); empty -> {} ticks held in {} holds ({:.1f} ms), {} ticks with the queue "
      "down to the floor",
      report_s, queued_min == ~size_t(0) ? 0 : queued_min, queued_max,
      ticks ? double(queued_sum) / double(ticks) : 0.0, refill, refills,
      voice_ticks ? double(voice_sum) / double(voice_ticks) : -1.0, raw_voice, distrust ? ", IGNORED" : "", held,
      hold_episodes, held * 5.333, hold_spent);
  ticks = held = hold_episodes = hold_spent = refills = queued_sum = voice_sum = voice_ticks = 0;
  queued_min = ~size_t(0);
  queued_max = 0;
}

void SwitchAudioSystem::OutputThreadMain() {
  // ME2 (2026-10-26): with the NSP forwarder (core 3 allowed) the output thread joins the other audio threads there.
  if (const unsigned long long use = (REXCVAR_GET(switch_audio_core_mask) & 0xFu) & RexSwitchProcessCoreMask();
      use && (use & 0x8))
    RexSwitchSetCurrentThreadMask(__builtin_ctzll(use), use);
  Output& output = *output_;
  for (size_t i = 0; i < kBufferCount; ++i) {
    FillAndAppend(i);
  }
  const u64 interval = armNsToTicks(kPumpIntervalNs);
  u64 deadline = armGetSystemTick() + interval;
  while (output.running.load(std::memory_order_relaxed)) {
    if (output.unappended) RetryUnappended();  // port 283
    u64 timeout_ns = output.unappended ? 5'000'000ull : kWaitTimeoutNs;
    if (output.pump) {
      const u64 now = armGetSystemTick();
      if (now >= deadline) {
        PumpTick();
        deadline += interval;
        if (now >= deadline) {
          deadline = now + interval;  // more than one tick late: no catch-up burst
        }
        continue;
      }
      const u64 to_deadline = armTicksToNs(deadline - now);  // at most until the next deadline
      if (to_deadline < timeout_ns) timeout_ns = to_deadline;  // port 283: or the retry's 5 ms
    }
    AudioOutBuffer* released = nullptr;
    u32 released_count = 0;
    Result rc = audoutWaitPlayFinish(&released, &released_count, timeout_ns);
    // libnx hands back one released buffer per call; drain the rest so none is
    // left out of the rotation.
    while (R_SUCCEEDED(rc) && released && released_count) {
      const ptrdiff_t index = released - output.buffers.data();
      if (index >= 0 && index < ptrdiff_t(kBufferCount)) {
        FillAndAppend(size_t(index));
      }
      released = nullptr;
      released_count = 0;
      rc = audoutGetReleasedAudioOutBuffer(&released, &released_count);
    }
  }
}

}  // namespace rex::audio::nx
