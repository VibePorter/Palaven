/**
******************************************************************************
* Xenia : Xbox 360 Emulator Research Project                                 *
******************************************************************************
* Copyright 2021 Ben Vanik. All rights reserved.                             *
* Released under the BSD license - see LICENSE in the root for more details. *
******************************************************************************
*
* @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
*/

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <vector>

#include <rex/audio/xma/context.h>
#include <rex/audio/xma/decoder.h>
#include <rex/audio/xma/frame_guard.h>  // ME3 port 810
#include <rex/audio/xma/helpers.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/memory/ring_buffer.h>
#include <rex/platform.h>
#include <rex/stream.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/hash.h>
#include <rex/sys_counters.h>

#if defined(__aarch64__) && !REX_ARCH_AMD64
#include <arm_neon.h>
#endif

extern "C" {
#if REX_COMPILER_MSVC
#pragma warning(push)
#pragma warning(disable : 4101 4244 5033)
#endif
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
#if REX_COMPILER_MSVC
#pragma warning(pop)
#endif
}  // extern "C"

// Credits for most of this code goes to:
// https://github.com/koolkdev/libertyv/blob/master/libav_wrapper/xma2dec.c

// Port 613 (f3-nx v1.0.2, YottaImoto/F3NX 5c276b60, its xma_context.cpp of 2026-12-07, the title music that kept playing
// over the intro): a decode stores its snapshot's loop count back only when the decode changed it (a pass of a counted
// loop). The guest's own change made during the decode (XMASetLoopData, or a loop's exit: the count set to 0) was undone
// by storing the snapshot's count back, and the loop went on (as 0007 found for output_buffer_read_offset). A decode
// and the guest that both change it in one pass: the decode's count, as before.
// ME3 (2026-12-19, ultimate base port 810, mua-nx 53c8f885): BitStream::Copy's count and source are unsigned; a frame that starts
// inside the packet header or is shorter than its own header wrapped them and the memcpy read far outside its buffers.
// Valid audio is unchanged; a corrupt stream (FFmpeg "broken frame") no longer crashes.
REXCVAR_DEFINE_BOOL(xma_frame_guard, true, "Audio",
                    "A frame BitStream::Copy cannot copy inside its buffers (a read offset inside the packet header, or "
                    "a frame shorter than its own header) is skipped like 'no bits to copy', never copied. false: "
                    "copied as before");
REXCVAR_DEFINE_BOOL(xma_loop_count_guest_kept, true, "Audio",
                    "XMA: a decode stores its loop count back only when it changed it, so the game's own change made "
                    "during the decode (a loop's exit) stays (f3-nx). false: the decode's snapshot always stored back "
                    "(the game's change undone)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(audio_dump_xma_s, 0, "Audio",
                     "Diagnostic: seconds of each XMA context that are saved to "
                     "xma_<context>_frames/output_<hz>.wav next to the executable; 0 = none");
REXCVAR_DEFINE_INT32(audio_dump_xma_from_s, 0, "Audio",
                     "Diagnostic: seconds after the first XMA audio before starting to dump");
REXCVAR_DEFINE_INT32(audio_dump_xma_contexts, 12, "Audio",
                     "Diagnostic: maximum number of XMA contexts that are dumped");
REXCVAR_DEFINE_INT32(audio_dump_xma_mb, 32, "Audio",
                     "Diagnostic: maximum MB of accumulated XMA audio not yet written");
REXCVAR_DEFINE_INT32(audio_dump_xma_min_s, 2, "Audio",
                     "Diagnostic: minimum seconds of an XMA sound that are saved when it ends");
REXCVAR_DECLARE(bool, audio_xma_profile);
// ME2 port (2026-10-28): the console's XMA Decoder thread spent ~30 % of its CPU in avcodec_open2
// (8 MDCT inits up to 16384 points, VLC tables, sine windows, allocations), because every new sound
// on a context reopened the codec only to drop the previous sound's MDCT overlap. The xmaframes
// decoder now has a flush callback that restores the freshly opened state, so a new sound flushes;
// the codec is reopened only when the sample rate or the channel count changes.
REXCVAR_DEFINE_BOOL(audio_xma_flush_reset, true, "Audio",
                    "A new sound on an XMA context flushes the open decoder instead of reopening it "
                    "(false = reopen every time, the old behaviour)");

REXCVAR_DEFINE_BOOL(audio_xma_flush_diff, false, "Audio",
                    "Diagnostic: after the first flushes (audio_xma_flush_reset) compare the decoder's private data "
                    "with a freshly opened one and log the differing byte ranges");

namespace rex::audio {
// Opt-in, per-caller aggregation in xma_decoder.cpp; no packet-level logging.
int64_t XmaProfileCpuNs();
void XmaProfileRecordDecode(int64_t begin_wall_ns, int64_t begin_cpu_ns, bool success);
// Reported every 10 s by ReportXma (xma_decoder.cpp).
std::atomic<uint64_t> g_xma_codec_flushes{0};
std::atomic<uint64_t> g_xma_codec_reopens{0};
std::atomic<uint64_t> g_xma_codec_reopen_ns{0};
std::atomic<uint64_t> g_xma_codec_pool_hits{0};
std::atomic<uint32_t> g_xma_codec_pool_idle{0};
}

// ME2 port (2026-10-28): with the flush in place, the reopens left were format changes: in combat ~1200 / 10 s
// (~0.8 ms each, ~20 % of the XMA Decoder thread) as contexts went from one sound's rate / channel count to
// another's. A context leaving a format now flushes its decoder and parks it here; a context entering a format takes
// a parked one of that format (already open: no MDCT / VLC init). Each open decoder holds its MDCT tables, so the
// pool is small.
REXCVAR_DEFINE_INT32(audio_xma_codec_pool, 4, "Audio",
                     "Idle opened XMA decoders kept per (sample rate, channels) for contexts changing format "
                     "(needs audio_xma_flush_reset); 0 = always reopen");

namespace {

std::mutex g_codec_pool_mutex;
std::vector<std::pair<uint32_t, AVCodecContext*>> g_codec_pool;  // (rate << 2 | channels, flushed open decoder)

uint32_t CodecPoolKey(int sample_rate, int channels) {
  return uint32_t(sample_rate) << 2 | (uint32_t(channels) & 3);
}

// A flushed open decoder back to the pool; freed when its format has enough idle ones.
void CodecPoolPut(AVCodecContext* context) {
  const uint32_t key = CodecPoolKey(context->sample_rate, context->channels);
  const int limit = REXCVAR_GET(audio_xma_codec_pool);
  {
    std::lock_guard<std::mutex> lock(g_codec_pool_mutex);
    int same = 0;
    for (const auto& entry : g_codec_pool)
      same += entry.first == key;
    if (same < limit) {
      g_codec_pool.emplace_back(key, context);
      rex::audio::g_xma_codec_pool_idle.store(uint32_t(g_codec_pool.size()), std::memory_order_relaxed);
      return;
    }
  }
  avcodec_free_context(&context);
}

AVCodecContext* CodecPoolTake(int sample_rate, int channels) {
  const uint32_t key = CodecPoolKey(sample_rate, channels);
  std::lock_guard<std::mutex> lock(g_codec_pool_mutex);
  for (size_t i = g_codec_pool.size(); i-- > 0;) {
    if (g_codec_pool[i].first == key) {
      AVCodecContext* context = g_codec_pool[i].second;
      g_codec_pool[i] = g_codec_pool.back();
      g_codec_pool.pop_back();
      rex::audio::g_xma_codec_pool_idle.store(uint32_t(g_codec_pool.size()), std::memory_order_relaxed);
      return context;
    }
  }
  return nullptr;
}

}  // namespace

// ME2 port (2026-10-31): decoded PCM of repeated sounds. The console logs of 10-30/10-31 (CPU 1785 MHz) showed
// 1100-1800 new sounds per 10 s in combat (gunfire, impacts: the same short waves again and again), and their decoding
// took 1.1-2.0 s per 10 s on the cores Renut's render thread and Wwise share; every whole-mix dropout of the last
// session came in such CPU-saturated windows. A frame's PCM is a pure function of the decoder's state and the frame's
// bytes (the xmaframes / wmapro decoder has no random noise), and every new sound starts from the canonical state of a
// flushed or newly opened decoder. So the state is named by a chained hash (the format at the reset, then each frame
// fed since), and a frame whose (state, bytes) was decoded before takes that PCM from here, bit for bit the same. The
// frames answered here are not fed to the decoder at once: a later miss of the same sound feeds them first (the state
// then equals a plain decode's), and a sound that ends on hits never feeds them at all. Only the first
// audio_xma_pcm_cache_frames frames after a reset are cached: longer sounds (music, dialogue) decode as before.
REXCVAR_DEFINE_INT32(audio_xma_pcm_cache_kb, 0, "Audio",
                     "Decoded XMA frames of repeated sounds kept for reuse, KB (4-way, 2 KB a frame); 0 = off");
REXCVAR_DEFINE_INT32(audio_xma_pcm_cache_frames, 128, "Audio",
                     "audio_xma_pcm_cache_kb: frames from a sound's start that are cached (512 samples each)");

// ME2 port (2026-10-31): a catch-up feeds only the LAST frame answered from the cache. In run 4 the catch-ups re-fed
// 1.28 M frames against 1.40 M real misses (48 % of the cached path's decoding). The xmaframes / wmapro decoder carries
// nothing from one frame to the next but each channel's IMDCT overlap tail (out[0, spf/2)) and prev_block_len, and
// both come from the frame just decoded alone: a frame's tile header, its first subframe's scale factors and all its
// coefficients are read fresh, its IMDCTs write the whole tail. So after the last skipped frame the decoder is in the
// same state as after all of them. Checked at run time: the first audio_xma_pcm_catchup_checks catch-ups of two or
// more frames also decode the next frame on a spare decoder both ways (all skipped frames, then only the last one)
// and compare the PCM; one difference logs an error and switches back to feeding every frame.
REXCVAR_DEFINE_BOOL(audio_xma_pcm_catchup_last, true, "Audio",
                    "audio_xma_pcm_cache_kb: a sound leaving the cached path re-feeds only the last cached frame "
                    "(self-checked; false = every frame since the last miss)");
REXCVAR_DEFINE_INT32(audio_xma_pcm_catchup_checks, 32, "Audio",
                     "audio_xma_pcm_catchup_last: catch-ups compared against a full re-feed on a spare decoder");

namespace rex::audio {
std::atomic<uint64_t> g_xma_pcm_lookups{0}, g_xma_pcm_hits{0}, g_xma_pcm_replayed{0}, g_xma_pcm_catchups{0},
    g_xma_pcm_capped{0};
// audio_xma_pcm_catchup_last: frames not re-fed; checks done / that differed (a difference turns the shortcut off)
std::atomic<uint64_t> g_xma_pcm_replay_skipped{0}, g_xma_pcm_catchup_checked{0}, g_xma_pcm_catchup_differed{0};
std::atomic<bool> g_xma_pcm_catchup_full{false};
std::atomic<int32_t> g_xma_pcm_catchup_checks_left{-1};  // -1: not read from the cvar yet
std::atomic<int64_t> g_xma_pcm_kb{-1};  // the table's size once made (0: off or the allocation failed)
}

namespace {

constexpr uint32_t kPcmSlotBytes = rex::audio::XmaContext::kBytesPerFrameChannel * 2;
constexpr uint32_t kPcmWays = 4;

class PcmCache {
 public:
  bool Init(uint64_t bytes) {
    uint64_t sets = 1;
    while ((sets * 2) * kPcmWays * kPcmSlotBytes <= bytes) sets *= 2;
    if (sets * kPcmWays * kPcmSlotBytes > bytes) return false;
    slots_.reset(new (std::nothrow) Slot[sets * kPcmWays]());
    data_.reset(new (std::nothrow) uint8_t[sets * kPcmWays * kPcmSlotBytes]);
    if (!slots_ || !data_) return false;
    sets_ = uint32_t(sets);
    return true;
  }
  uint64_t Bytes() const { return uint64_t(sets_) * kPcmWays * kPcmSlotBytes; }
  bool Lookup(uint64_t key, uint32_t bytes, uint8_t* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t first = Set(key) * kPcmWays;
    for (uint32_t w = 0; w < kPcmWays; ++w) {
      Slot& slot = slots_[first + w];
      if (slot.key == key && slot.bytes == bytes) {
        std::memcpy(out, data_.get() + uint64_t(first + w) * kPcmSlotBytes, bytes);
        slot.stamp = ++clock_;
        return true;
      }
    }
    return false;
  }
  void Insert(uint64_t key, uint32_t bytes, const uint8_t* pcm) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t first = Set(key) * kPcmWays;
    uint32_t victim = first;
    for (uint32_t w = 0; w < kPcmWays; ++w) {
      Slot& slot = slots_[first + w];
      if (slot.key == key) {  // another context decoded the same frame meanwhile
        victim = first + w;
        break;
      }
      if (slot.stamp < slots_[victim].stamp) victim = first + w;
    }
    Slot& slot = slots_[victim];
    slot.key = key;
    slot.bytes = bytes;
    slot.stamp = ++clock_;
    std::memcpy(data_.get() + uint64_t(victim) * kPcmSlotBytes, pcm, bytes);
  }

 private:
  struct Slot {
    uint64_t key;  // 0 = empty (keys are never 0)
    uint32_t stamp;
    uint32_t bytes;
  };
  uint32_t Set(uint64_t key) const { return uint32_t(key >> 32) & (sets_ - 1); }
  std::mutex mutex_;
  std::unique_ptr<Slot[]> slots_;
  std::unique_ptr<uint8_t[]> data_;
  uint32_t sets_ = 0;
  uint32_t clock_ = 0;
};

// The cache, made at its first use; nullptr when off or when its memory could not be had.
PcmCache* PcmCacheGet() {
  static PcmCache* cache = [] () -> PcmCache* {
    const int32_t kb = REXCVAR_GET(audio_xma_pcm_cache_kb);
    if (kb <= 0) {
      rex::audio::g_xma_pcm_kb.store(0, std::memory_order_relaxed);
      return nullptr;
    }
    auto* made = new (std::nothrow) PcmCache();
    if (!made || !made->Init(uint64_t(kb) * 1024)) {
      REXAPU_ERROR("XMA PCM cache: {} KB not available, off", kb);
      delete made;
      rex::audio::g_xma_pcm_kb.store(0, std::memory_order_relaxed);
      return nullptr;
    }
    rex::audio::g_xma_pcm_kb.store(int64_t(made->Bytes() >> 10), std::memory_order_relaxed);
    REXAPU_INFO("XMA PCM cache: {} KB ({} frames), the first {} frames of each sound", made->Bytes() >> 10,
                made->Bytes() / kPcmSlotBytes, REXCVAR_GET(audio_xma_pcm_cache_frames));
    return made;
  }();
  return cache;
}

}  // namespace

namespace {

// Robotic audio diagnostic: 16-bit big-endian PCM of an XMA context, kept in memory until the
// requested seconds are collected, then written as a little-endian WAV in one go.
struct XmaDump {
  uint32_t frequency = 0;
  uint32_t channels = 0;
  std::vector<int16_t> samples;
  bool written = false;
  uint32_t sequence = 0;  // segment number in the file name
};

std::mutex dump_xma_mutex;
std::map<std::pair<uint32_t, int>, XmaDump> dumped_xma;  // (context, 0 frames / 1 output)
uint32_t dumped_files_xma = 0;
uint32_t dumped_sequence_xma = 0;
uint32_t recorded_xma = 0;
size_t accumulated_samples_xma = 0;  // total of the dumps not yet written
// Contexts currently accumulating (at most audio_dump_xma_contexts): with all of them at once
// the memory cap filled up and none got written.
std::set<uint32_t> dumped_contexts_xma;
bool dump_xma_with_clock = false;
std::chrono::steady_clock::time_point dump_xma_start;

// Written on a separate thread: on the Switch SD the file can take a while, and the caller holds
// the context lock on the game's audio thread.
void WriteDumpXmaInThread(uint32_t context, int type, const XmaDump& v) {
  const std::string number = std::to_string(context);
  const auto path = rex::filesystem::GetExecutableFolder() /
                    ("xma_" + std::string(number.size() < 3 ? 3 - number.size() : 0, '0') + number + "_" +
                     std::to_string(v.sequence) + (type ? "_output_" : "_frames_") +
                     std::to_string(v.frequency) + ".wav");
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  if (!file) {
    return;
  }
  const uint32_t bytes = uint32_t(v.samples.size() * 2);
  const auto u32 = [&](uint32_t x) { file.write(reinterpret_cast<const char*>(&x), 4); };
  const auto u16 = [&](uint16_t x) { file.write(reinterpret_cast<const char*>(&x), 2); };
  file.write("RIFF", 4);
  u32(36 + bytes);
  file.write("WAVEfmt ", 8);
  u32(16);
  u16(1);  // PCM
  u16(uint16_t(v.channels));
  u32(v.frequency);
  u32(v.frequency * v.channels * 2);
  u16(uint16_t(v.channels * 2));
  u16(16);
  file.write("data", 4);
  u32(bytes);
  file.write(reinterpret_cast<const char*>(v.samples.data()), bytes);
  REXAPU_INFO("XMA: dump {} of context {}: {} samples at {} Hz, {} channels",
              type ? "of output" : "of frames", context, v.samples.size() / v.channels,
              v.frequency, v.channels);
}

// Dumps are written on a single thread that lives until the process ends: on the Switch SD a file
// can take seconds and the game's audio thread must not wait for that. There is no thread per file:
// on the Switch, std::thread::detach() threw std::system_error (the writer thread had already
// finished) and the game closed. If the thread cannot be created, the file is written immediately.
class DumpedWriter {
 public:
  static void Enqueue(std::function<void()> work) {
    static DumpedWriter* const writer = Create();  // never destroyed
    if (!writer) {
      work();
      return;
    }
    {
      std::lock_guard<std::mutex> latch(writer->mutex_);
      writer->queue_.push_back(std::move(work));
    }
    writer->warning_.notify_one();
  }

 private:
  DumpedWriter() : thread_([this]() { Loop(); }) {}

  static DumpedWriter* Create() {
    try {
      return new DumpedWriter();
    } catch (const std::system_error&) {
      return nullptr;
    }
  }

  void Loop() {
    for (;;) {
      std::function<void()> work;
      {
        std::unique_lock<std::mutex> latch(mutex_);
        warning_.wait(latch, [this]() { return !queue_.empty(); });
        work = std::move(queue_.front());
        queue_.pop_front();
      }
      work();
    }
  }

  std::mutex mutex_;
  std::condition_variable warning_;
  std::deque<std::function<void()>> queue_;
  std::thread thread_;  // last: it starts with the other members already constructed
};

void WriteDumpXma(uint32_t context, int type, XmaDump& v) {
  XmaDump copy;
  copy.frequency = v.frequency;
  copy.channels = v.channels;
  copy.sequence = v.sequence;
  copy.samples = std::move(v.samples);
  DumpedWriter::Enqueue([context, type, copy = std::move(copy)]() {
    WriteDumpXmaInThread(context, type, copy);
  });
}

void DumpXma(uint32_t context, int type, uint32_t frequency, uint32_t channels, const uint8_t* be,
               size_t bytes) {
  const int32_t seconds = REXCVAR_GET(audio_dump_xma_s);
  if (seconds <= 0 || !frequency || !channels) {
    return;
  }
  std::lock_guard<std::mutex> latch(dump_xma_mutex);
  if (!dump_xma_with_clock) {
    dump_xma_with_clock = true;
    dump_xma_start = std::chrono::steady_clock::now();
  }
  if (std::chrono::steady_clock::now() - dump_xma_start <
      std::chrono::seconds(std::max(REXCVAR_GET(audio_dump_xma_from_s), 0))) {
    return;
  }
  if (dumped_files_xma >= 2 * uint32_t(std::max(REXCVAR_GET(audio_dump_xma_contexts), 0))) {
    return;
  }
  if (const auto written = dumped_xma.find({context, type});
      written != dumped_xma.end() && written->second.written) {
    return;
  }
  if (!dumped_contexts_xma.count(context)) {
    if (dumped_contexts_xma.size() >=
        size_t(std::max(REXCVAR_GET(audio_dump_xma_contexts), 0))) {
      return;
    }
    dumped_contexts_xma.insert(context);
  }
  XmaDump& v = dumped_xma[{context, type}];
  if (!v.samples.empty() && (v.frequency != frequency || v.channels != channels)) {
    // A different format in the same context: start over.
    accumulated_samples_xma -= v.samples.size();
    v.samples = std::vector<int16_t>();
  }
  if (v.samples.empty() && type == 0 && recorded_xma < 64) {
    ++recorded_xma;
    REXAPU_INFO("XMA: context {} with audio at {} Hz, {} channels", context, frequency, channels);
  }
  if (v.samples.empty()) {
    v.sequence = ++dumped_sequence_xma;
  }
  v.frequency = frequency;
  v.channels = channels;
  const size_t cap = size_t(std::max(REXCVAR_GET(audio_dump_xma_mb), 1)) * (1024 * 1024 / 2);
  if (accumulated_samples_xma + bytes / 2 > cap) {
    // It does not fit: this context starts over so the dump has no gap.
    accumulated_samples_xma -= v.samples.size();
    v.samples = std::vector<int16_t>();
    return;
  }
  accumulated_samples_xma += bytes / 2;
  for (size_t i = 0; i + 1 < bytes; i += 2) {
    v.samples.push_back(int16_t(uint16_t((uint16_t(be[i]) << 8) | be[i + 1])));
  }
  if (v.samples.size() >= size_t(seconds) * frequency * channels) {
    ++dumped_files_xma;
    v.written = true;
    accumulated_samples_xma -= v.samples.size();
    WriteDumpXma(context, type, v);  // takes the samples
    v.samples = std::vector<int16_t>();
    const auto other = dumped_xma.find({context, 1 - type});
    if (other == dumped_xma.end() || other->second.written) {
      dumped_contexts_xma.erase(context);  // it has written its part: frees its slot
    }
  }
}

// Another sound in the context: what was accumulated is no longer continuous with what follows.
void ResetDumpXma(uint32_t context) {
  if (REXCVAR_GET(audio_dump_xma_s) <= 0) {
    return;
  }
  std::lock_guard<std::mutex> latch(dump_xma_mutex);
  for (int type = 0; type < 2; ++type) {
    const auto it = dumped_xma.find({context, type});
    if (it != dumped_xma.end() && !it->second.written) {
      XmaDump& v = it->second;
      accumulated_samples_xma -= v.samples.size();
      // The sound has ended: if it is long enough it is saved as a segment.
      const size_t min = size_t(std::max(REXCVAR_GET(audio_dump_xma_min_s), 1)) *
                            std::max<uint32_t>(v.frequency, 1) * std::max<uint32_t>(v.channels, 1);
      if (v.frequency && v.samples.size() >= min &&
          dumped_files_xma < 2 * uint32_t(std::max(REXCVAR_GET(audio_dump_xma_contexts), 0))) {
        ++dumped_files_xma;
        WriteDumpXma(context, type, v);
      }
      dumped_xma.erase(it);
    }
  }
  dumped_contexts_xma.erase(context);  // the sound has ended: frees its slot
}

}  // namespace

namespace rex::audio {

using stream::BitStream;

const uint32_t XmaContext::kBitsPerPacketHeader;
const uint32_t XmaContext::kOutputMaxSizeBytes;

XmaContext::XmaContext()
    : work_completion_event_(rex::thread::Event::CreateAutoResetEvent(false)) {}

XmaContext::~XmaContext() {
  if (av_context_) {
    avcodec_free_context(&av_context_);
  }
  if (av_frame_) {
    av_frame_free(&av_frame_);
  }
}

int XmaContext::Setup(uint32_t id, memory::Memory* memory, uint32_t guest_ptr) {
  id_ = id;
  memory_ = memory;
  guest_ptr_ = guest_ptr;

  // Allocate ffmpeg stuff:
  av_packet_ = av_packet_alloc();
  assert_not_null(av_packet_);
  av_packet_->buf = av_buffer_alloc(128 * 1024);

  // find the XMA2 audio decoder
  av_codec_ = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
  if (!av_codec_) {
    REXAPU_ERROR("XmaContext {}: Codec not found", id);
    return 1;
  }

  av_context_ = avcodec_alloc_context3(av_codec_);
  if (!av_context_) {
    REXAPU_ERROR("XmaContext {}: Couldn't allocate context", id);
    return 1;
  }

  // Initialize these to 0. They'll actually be set later.
  av_context_->channels = 0;
  av_context_->sample_rate = 0;

  av_frame_ = av_frame_alloc();
  if (!av_frame_) {
    REXAPU_ERROR("XmaContext {}: Couldn't allocate frame", id);
    return 1;
  }

  // FYI: We're purposely not opening the codec here. That is done later.
  return 0;
}

/*
 * Fork addition: silence watchdog, measurement only.
 *
 * In one recording, after braking in a corner, the engine acceleration sound takes ~2.5 s to come
 * back, coinciding with a zone load. If the voice that goes quiet is XMA, it shows here: every time
 * the game enables the context with an output buffer pending and the pass produces no PCM, a silence
 * starts (or continues); when it produces again, if the silence lasted 50 ms or more, a log line
 * gives the context, how long it lasted, how many empty passes there were and why (1 only flush
 * without subframes, 2 no input, 3 no progress, 4 error). Contexts that never sound again (end of a
 * sound) write nothing. It does not change anything that is decoded. At most 200 lines per run.
 */
void XmaContext::NoteProduction(bool produced, uint8_t reason, const XMA_CONTEXT_DATA& data) {
  static std::atomic<uint32_t> lines{0};
  const auto now = std::chrono::steady_clock::now();
  if (!produced) {
    if (!in_silence_) {
      in_silence_ = true;
      silence_from_ = now;
      passed_silence_ = 0;
    }
    ++passed_silence_;
    silence_reason_ = reason;
    return;
  }
  if (!in_silence_) {
    return;
  }
  in_silence_ = false;
  const double ms = std::chrono::duration<double, std::milli>(now - silence_from_).count();
#if defined(__SWITCH__)
  // ME2 (2026-10-26, audio cut-outs in action scenes with every output buffer full): short silences of a voice
  // too. 57 = 5-50 ms, 58 = 50 ms or more, 59 = of those, the last reason "no input" (the game gave no data).
  if (ms >= 5.0) {
    RexSwitchPerfAdd(ms >= 50.0 ? 58 : 57, 1);
    if (silence_reason_ == 2) RexSwitchPerfAdd(59, 1);
  }
#endif
  if (ms >= 50.0 && lines.fetch_add(1, std::memory_order_relaxed) < 200) {
    REXLOG_INFO("[xma] silence: context {} spent {:.0f} ms without producing and plays again ({} empty passes, "
                "last reason {}: 1 flush only, 2 no input, 3 no progress, 4 error; inputs {}{}, current buffer {}, "
                "loops {})",
                id_, ms, passed_silence_, silence_reason_, uint32_t(data.input_buffer_0_valid),
                uint32_t(data.input_buffer_1_valid), uint32_t(data.current_buffer), uint32_t(data.loop_count));
  }
}

bool XmaContext::Work() {
  if (!is_allocated() || !is_enabled()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(lock_);
  // The immediate work and the XMA thread may have seen the same notification.
  // Only one must consume it; Disable/Release also use this lock.
  if (!is_allocated() || !is_enabled()) {
    return false;
  }
  set_is_enabled(false);

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;

  if (!data.output_buffer_valid) {
    return true;
  }

  // Avoid modulo by zero and accesses outside the guest buffer.
  if (!data.output_buffer_block_count ||
      data.output_buffer_read_offset >= data.output_buffer_block_count ||
      data.output_buffer_write_offset >= data.output_buffer_block_count) {
    data.error_status = 4;
    data.output_buffer_valid = 0;
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  memory::RingBuffer output_rb = PrepareOutputRingBuffer(&data);
  uint32_t output_bytes_written = 0;

  // Consume-only context: no input, just drain remaining subframes.
  if (data.IsConsumeOnlyContext()) {
    if (current_frame_remaining_subframes_ == 0) {
      return true;
    }
    // Flush all the PCM that fits, even if the packet size was set to zero.
    // Consume returns zero when it has to wait for free space.
    while (current_frame_remaining_subframes_) {
      const uint32_t written = Consume(&output_rb, &data);
      if (!written) {
        break;
      }
      output_bytes_written += written;
    }
    data.output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;
    if (output_bytes_written && output_rb.empty()) {
      data.output_buffer_valid = 0;
    }
    StoreContextMerged(data, initial_data, context_ptr);
    NoteProduction(output_bytes_written != 0, 1, data);  // Measurement only
    return true;
  }

  // Minimum free blocks needed before attempting a decode.
  // Use subframe_decode_count (clamped to 1) instead of full frame size.
  const uint32_t effective_sdc = std::max(static_cast<uint32_t>(1), data.subframe_decode_count);
  const int32_t minimum_subframe_decode_count =
      static_cast<int32_t>(effective_sdc) + data.output_buffer_padding;

  if (minimum_subframe_decode_count > remaining_subframe_blocks_in_output_buffer_) {
    StoreContextMerged(data, initial_data, context_ptr);
    NoteProduction(true, 0, data);  // output full, not silence
    return true;
  }

  uint8_t silence_reason = 0;  // Measurement only
  uint32_t zero_output_iters = 0;
  while (remaining_subframe_blocks_in_output_buffer_ >= minimum_subframe_decode_count) {
    const uint32_t previous_offset = data.input_buffer_read_offset;
    const uint32_t previous_buffer = data.current_buffer;
    const auto previous_valid = data.input_buffer_0_valid | (data.input_buffer_1_valid << 1);
    const uint32_t previous_loop_count = data.loop_count;
    const uint8_t previous_subframes = current_frame_remaining_subframes_;
    Decode(&data);
    const uint32_t written = Consume(&output_rb, &data);
    output_bytes_written += written;
    // ME3 (2026-12-12, ultimate base port 198, deadpool-nx f33b6316): 256 passes in a row that write nothing (a loop
    // count of 255 over frames that do not decode, each pass moving the offset so the stall check below never fires)
    // held lock_ for ever and hung every thread that locks or kicks this context; the context now stops with error 4.
    if (written != 0) {
      zero_output_iters = 0;
    } else if (++zero_output_iters >= 256) {
      data.error_status = 4;
      silence_reason = 4;
      break;
    }

    // The last packet can leave several decoded subframes. If this returns with
    // PCM pending, the consumer may wait for a full block without advancing the
    // read position or re-enabling this context.
    if ((!data.IsAnyInputBufferValid() && !current_frame_remaining_subframes_) ||
        data.error_status == 4) {
      silence_reason = data.error_status == 4 ? 4 : 2;
      break;
    }
    // A frame's continuation may be missing while the producer refills the other
    // buffer. Keep the state and release the lock until the next Enable, without
    // spinning here or turning an input wait into an error.
    if (!written && previous_offset == data.input_buffer_read_offset &&
        previous_buffer == data.current_buffer &&
        previous_valid == (data.input_buffer_0_valid | (data.input_buffer_1_valid << 1)) &&
        previous_loop_count == data.loop_count &&
        previous_subframes == current_frame_remaining_subframes_) {
      silence_reason = 3;
      break;
    }
  }

  data.output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;

  // Equal pointers mean full only if PCM was written this time.
  if (output_bytes_written && output_rb.empty()) {
    data.output_buffer_valid = 0;
  }

  StoreContextMerged(data, initial_data, context_ptr);
  NoteProduction(output_bytes_written != 0, silence_reason, data);  // Measurement only
  return true;
}

void XmaContext::Enable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(true);
}

bool XmaContext::Block(bool poll) {
  if (!lock_.try_lock()) {
    if (poll) {
      return false;
    }
    lock_.lock();
  }
  lock_.unlock();
  return true;
}

void XmaContext::Clear() {
  std::lock_guard<std::mutex> lock(lock_);
  REXAPU_NOISY_DEBUG("XmaContext: reset context {}", id());

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  ClearLocked(&data);
  data.Store(context_ptr);
}

void XmaContext::ClearLocked(XMA_CONTEXT_DATA* data) {
  data->input_buffer_0_valid = 0;
  data->input_buffer_1_valid = 0;
  data->output_buffer_valid = 0;

  data->input_buffer_read_offset = kBitsPerPacketHeader;
  data->output_buffer_read_offset = 0;
  data->output_buffer_write_offset = 0;

  ResetDecoderState();
}

void XmaContext::ResetDecoderState() {
  ResetDumpXma(id());  // diagnostic audio_dump_xma_s
  // A freed or re-initialized context is a new logical stream, so the previous
  // wave's MDCT overlap-add tail must not survive into frame 0 of the next one.
  // avcodec_flush_buffers() cannot drop it: ff_xmaframes_decoder declares no
  // flush callback, so the call never reaches the code clearing channel[].out.
  // Invalidating the cached format makes PrepareDecoder reopen the codec on the
  // next decode, which does discard the history.
  // ME2 port: the xmaframes decoder now has a flush callback that does (audio_xma_flush_reset);
  // PrepareDecoder still reopens when the format of the next sound differs.
  if (av_context_) {
    static const bool flush_reset = REXCVAR_GET(audio_xma_flush_reset);
    if (flush_reset && avcodec_is_open(av_context_) && av_context_->sample_rate != 0) {
      avcodec_flush_buffers(av_context_);
      diag_since_reset_ = 0;
      diag_flushed_ = true;
      static int resets_logged = 0;
      if (REXCVAR_GET(audio_xma_flush_diff) && resets_logged++ < 30)
        REXAPU_INFO("XmaContext {}: flushed (rate {}, channels {})", id(), av_context_->sample_rate,
                    av_context_->channels);
      static int diffs_left = 6;
      if (REXCVAR_GET(audio_xma_flush_diff) && diffs_left > 0) {
        --diffs_left;
        AVCodecContext* fresh = avcodec_alloc_context3(av_codec_);
        fresh->sample_rate = av_context_->sample_rate;
        fresh->channels = av_context_->channels;
        fresh->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
        if (avcodec_open2(fresh, av_codec_, NULL) >= 0) {
          const auto* a = static_cast<const uint8_t*>(av_context_->priv_data);
          const auto* b = static_cast<const uint8_t*>(fresh->priv_data);
          const int size = av_codec_->priv_data_size;
          std::string ranges;
          int count = 0;
          for (int i = 0; i < size;) {
            if (a[i] == b[i]) { ++i; continue; }
            int j = i;
            while (j < size && a[j] != b[j]) ++j;
            if (count++ < 40) ranges += fmt::format(" {}+{}", i, j - i);
            i = j;
          }
          REXAPU_INFO("XmaContext {}: flush diff vs fresh open: {} ranges of {} bytes:{}", id(), count, size, ranges);
        }
        avcodec_free_context(&fresh);
      }
      g_xma_codec_flushes.fetch_add(1, std::memory_order_relaxed);
    } else {
      av_context_->sample_rate = 0;
      av_context_->channels = 0;
    }
  }
  raw_frame_.fill(0);
  in_silence_ = false;  // a new sound does not inherit the previous one's silence
  current_frame_remaining_subframes_ = 0;
  loop_frame_output_limit_ = 0;
  loop_start_skip_pending_ = false;
  PcmChainReset();  // flushed or to be reopened: the canonical state of the format
}

void XmaContext::PcmChainReset() {
  pcm_chain_ = 0;
  pcm_chain_frames_ = 0;
  pcm_chain_seeded_ = false;
  pcm_pending_.clear();  // never fed: the decoder they were for starts over
}

// The frame in av_packet_ (PreparePacket) decoded into raw_frame_, or its PCM from the cache
// (audio_xma_pcm_cache_kb). Returns whether there is a frame, as DecodePacket.
bool XmaContext::DecodeFrameCached(bool is_stereo, int sample_rate_hz) {
  PcmCache* cache = PcmCacheGet();
  const uint32_t out_bytes = kBytesPerFrameChannel << (is_stereo ? 1 : 0);
  static const uint32_t cap = uint32_t(std::clamp(REXCVAR_GET(audio_xma_pcm_cache_frames), 1, 4096));
  const bool cacheable = cache && pcm_chain_frames_ < cap;
  uint64_t key = 0;
  if (cacheable) {
    if (!pcm_chain_seeded_) {
      const uint32_t format = uint32_t(sample_rate_hz) << 2 | (is_stereo ? 2u : 1u);
      pcm_chain_ = XXH3_64bits_withSeed(&format, sizeof(format), 0x584D41504D434843ull);  // "XMAPMCHC"
      pcm_chain_seeded_ = true;
    }
    key = XXH3_64bits_withSeed(av_packet_->data, size_t(av_packet_->size), pcm_chain_);
    key += key == 0;
    g_xma_pcm_lookups.fetch_add(1, std::memory_order_relaxed);
    if (cache->Lookup(key, out_bytes, raw_frame_.data())) {
      const uint16_t size = uint16_t(av_packet_->size);
      const size_t at = pcm_pending_.size();
      pcm_pending_.resize(at + 2 + size);
      std::memcpy(pcm_pending_.data() + at, &size, 2);
      std::memcpy(pcm_pending_.data() + at + 2, av_packet_->data, size);
      pcm_chain_ = key;
      ++pcm_chain_frames_;
      g_xma_pcm_hits.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
  } else if (cache && pcm_chain_frames_ == cap) {
    g_xma_pcm_capped.fetch_add(1, std::memory_order_relaxed);  // once a sound (the count goes past cap below)
  }
  if (!pcm_pending_.empty()) {
    // The decoder catches up with the frames answered from the cache, their output dropped (it is the cached PCM).
    uint8_t* const own = av_packet_->data;
    const int own_size = av_packet_->size;
    uint64_t fed = 0;
    // audio_xma_pcm_catchup_last: where the last pending frame starts, and how many there are.
    size_t last_at = 0, pending_frames = 0;
    for (size_t at = 0; at + 2 <= pcm_pending_.size();) {
      uint16_t size;
      std::memcpy(&size, pcm_pending_.data() + at, 2);
      last_at = at;
      at += 2 + size;
      ++pending_frames;
    }
    static const bool from_last = REXCVAR_GET(audio_xma_pcm_catchup_last);
    size_t feed_from = 0;
    if (from_last && pending_frames >= 2 && !g_xma_pcm_catchup_full.load(std::memory_order_relaxed)) {
      int32_t left = g_xma_pcm_catchup_checks_left.load(std::memory_order_relaxed);
      if (left < 0) {
        int32_t expected = -1;
        g_xma_pcm_catchup_checks_left.compare_exchange_strong(expected,
                                                              std::max(0, REXCVAR_GET(audio_xma_pcm_catchup_checks)));
        left = g_xma_pcm_catchup_checks_left.load(std::memory_order_relaxed);
      }
      bool same = true;
      if (left > 0 && g_xma_pcm_catchup_checks_left.fetch_sub(1, std::memory_order_relaxed) > 0) {
        // The next frame decoded on a spare decoder of the format, after every pending frame and after the last one.
        AVCodecContext* spare = CodecPoolTake(av_context_->sample_rate, av_context_->channels);
        if (!spare) {
          spare = avcodec_alloc_context3(av_codec_);
          if (spare) {
            spare->sample_rate = av_context_->sample_rate;
            spare->channels = av_context_->channels;
            spare->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
            if (avcodec_open2(spare, av_codec_, NULL) < 0) avcodec_free_context(&spare);
          }
        }
        if (spare) {
          thread_local AVPacket* check_packet = av_packet_alloc();
          thread_local AVFrame* check_frame = av_frame_alloc();
          std::array<uint8_t, kBytesPerFrameChannel * 2> pcm_all{}, pcm_last{};
          const auto run = [&](size_t from, std::array<uint8_t, kBytesPerFrameChannel * 2>& out) {
            avcodec_flush_buffers(spare);
            for (size_t at = from; at + 2 <= pcm_pending_.size();) {
              uint16_t size;
              std::memcpy(&size, pcm_pending_.data() + at, 2);
              check_packet->data = pcm_pending_.data() + at + 2;
              check_packet->size = size;
              DecodePacket(spare, check_packet, check_frame);
              av_frame_unref(check_frame);  // port 577: no FFmpeg frame block outlives a decode
              at += 2 + size;
            }
            check_packet->data = own;
            check_packet->size = own_size;
            const bool ok = DecodePacket(spare, check_packet, check_frame);
            if (ok) ConvertFrame(reinterpret_cast<const uint8_t**>(&check_frame->data), is_stereo, out.data());
            av_frame_unref(check_frame);  // port 577
            return ok;
          };
          const bool ok_all = run(0, pcm_all);
          const bool ok_last = run(last_at, pcm_last);
          check_packet->data = nullptr;
          check_packet->size = 0;
          avcodec_flush_buffers(spare);
          CodecPoolPut(spare);
          same = ok_all == ok_last && (!ok_all || pcm_all == pcm_last);
          g_xma_pcm_catchup_checked.fetch_add(1, std::memory_order_relaxed);
          if (!same) {
            g_xma_pcm_catchup_differed.fetch_add(1, std::memory_order_relaxed);
            g_xma_pcm_catchup_full.store(true, std::memory_order_relaxed);
            size_t first_diff = 0;
            while (first_diff < pcm_all.size() && pcm_all[first_diff] == pcm_last[first_diff]) ++first_diff;
            REXAPU_ERROR("[xma] audio_xma_pcm_catchup_last: catching up from the last of {} cached frames decodes "
                         "the next one differently (decoded {} / {}, first different byte {}): every frame is "
                         "re-fed from now on",
                         pending_frames, ok_all, ok_last, first_diff);
          }
        }
      }
      if (same) feed_from = last_at;
    }
    if (feed_from)
      g_xma_pcm_replay_skipped.fetch_add(pending_frames - 1, std::memory_order_relaxed);
    for (size_t at = feed_from; at + 2 <= pcm_pending_.size();) {
      uint16_t size;
      std::memcpy(&size, pcm_pending_.data() + at, 2);
      av_packet_->data = pcm_pending_.data() + at + 2;
      av_packet_->size = size;
      DecodePacket(av_context_, av_packet_, av_frame_);
      av_frame_unref(av_frame_);  // port 577: its output is discarded
      at += 2 + size;
      ++fed;
    }
    av_packet_->data = own;
    av_packet_->size = own_size;
    pcm_pending_.clear();
    g_xma_pcm_replayed.fetch_add(fed, std::memory_order_relaxed);
    g_xma_pcm_catchups.fetch_add(1, std::memory_order_relaxed);
  }
  const bool decoded = DecodePacket(av_context_, av_packet_, av_frame_);
  if (decoded)
    ConvertFrame(reinterpret_cast<const uint8_t**>(&av_frame_->data), is_stereo, raw_frame_.data());
  // Port 577 (pgr3-nx, 2026-12-02, the XMA worker's crash in av_frame_unref inside avcodec_receive_frame): with
  // AV_CODEC_FLAG2_SKIP_MANUAL every decoded frame carries SKIP_SAMPLES side data, and the frame kept it (small heap
  // blocks) until the context's next decode, minutes later for a rare sound; something wrote over them and the next
  // decode freed what it found. Released right after its samples are copied; the samples are the same.
  av_frame_unref(av_frame_);
  if (cacheable) {
    if (decoded) cache->Insert(key, out_bytes, raw_frame_.data());
    pcm_chain_ = key;
  }
  if (cache && pcm_chain_frames_ <= cap) ++pcm_chain_frames_;
  return decoded;
}

void XmaContext::Disable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(false);
}

void XmaContext::Release() {
  std::lock_guard<std::mutex> lock(lock_);
  assert_true(is_allocated());

  set_is_allocated(false);
  ResetDecoderState();
  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  std::memset(context_ptr, 0, sizeof(XMA_CONTEXT_DATA));
}

void XmaContext::SwapInputBuffer(XMA_CONTEXT_DATA* data) {
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->current_buffer ^= 1;
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

void XmaContext::UpdateLoopStatus(XMA_CONTEXT_DATA* data) {
  if (data->loop_count == 0) {
    return;
  }

  const uint32_t loop_start = std::max(kBitsPerPacketHeader, data->loop_start);
  const uint32_t loop_end = std::max(kBitsPerPacketHeader, data->loop_end);

  if (data->input_buffer_read_offset != loop_end) {
    return;
  }

  data->input_buffer_read_offset = loop_start;
  loop_start_skip_pending_ = true;

  if (data->loop_count < 255) {
    data->loop_count--;
  }
}

int XmaContext::GetSampleRate(int id) {
  return kIdToSampleRate[std::min(id, 3)];
}

int16_t XmaContext::GetPacketNumber(size_t size, size_t bit_offset) {
  if (bit_offset < kBitsPerPacketHeader) {
    assert_always();
    return -1;
  }
  if (bit_offset >= (size << 3)) {
    assert_always();
    return -1;
  }
  size_t byte_offset = bit_offset >> 3;
  size_t packet_number = byte_offset / kBytesPerPacket;
  return static_cast<int16_t>(packet_number);
}

uint32_t XmaContext::GetCurrentInputBufferSize(XMA_CONTEXT_DATA* data) {
  return data->GetCurrentInputBufferPacketCount() * kBytesPerPacket;
}

uint8_t* XmaContext::GetCurrentInputBuffer(XMA_CONTEXT_DATA* data) {
  return memory()->TranslatePhysical(data->GetCurrentInputBufferAddress());
}

uint32_t XmaContext::GetAmountOfBitsToRead(uint32_t remaining_stream_bits, uint32_t frame_size) {
  return std::min(remaining_stream_bits, frame_size);
}

const uint8_t* XmaContext::GetNextPacket(XMA_CONTEXT_DATA* data, uint32_t next_packet_index,
                                         uint32_t current_input_packet_count) {
  uint8_t buffer_index = data->current_buffer;
  if (next_packet_index >= current_input_packet_count) {
    buffer_index ^= 1;
    next_packet_index -= current_input_packet_count;
  }

  if (!data->IsInputBufferValid(buffer_index) ||
      next_packet_index >= data->GetInputBufferPacketCount(buffer_index)) {
    return nullptr;
  }

  const uint32_t next_buffer_address = data->GetInputBufferAddress(buffer_index);
  if (!next_buffer_address) {
    REXAPU_ERROR("XmaContext {}: Buffer marked valid but has null pointer!", id());
    return nullptr;
  }

  // The skip between packets may continue inside the second buffer.
  // Always reading its start mixes the continuation with another audio stream.
  return memory()->TranslatePhysical(next_buffer_address) + next_packet_index * kBytesPerPacket;
}

uint32_t XmaContext::GetNextPacketReadOffset(uint8_t* buffer, uint32_t next_packet_index,
                                             uint32_t current_input_packet_count) {
  while (next_packet_index < current_input_packet_count) {
    uint8_t* next_packet = buffer + (next_packet_index * kBytesPerPacket);
    const uint32_t packet_frame_offset = xma::GetPacketFrameOffset(next_packet);

    // The helper already includes the 32-bit header. Compare with the packet size,
    // not with its payload: a frame can start in the last bits and continue in the
    // next packet (Decode handles that split header).
    if (packet_frame_offset < kBitsPerPacket) {
      return (next_packet_index * kBitsPerPacket) + packet_frame_offset;
    }
    next_packet_index++;
  }

  // 32 is a valid offset: the first frame of the first packet.
  return UINT32_MAX;
}

void XmaContext::AdvanceInputPacket(XMA_CONTEXT_DATA* data, uint32_t next_packet_index) {
  // At most the two available buffers are consumed. Keep pending skips when
  // crossing them and search after packets with no new frames.
  for (unsigned buffer = 0; buffer < 2; ++buffer) {
    if (!data->IsCurrentInputBufferValid()) {
      return;
    }
    const uint32_t count = data->GetCurrentInputBufferPacketCount();
    if (!data->GetCurrentInputBufferAddress()) {
      data->error_status = 4;
      return;
    }
    if (next_packet_index < count) {
      const uint32_t offset = GetNextPacketReadOffset(
          GetCurrentInputBuffer(data), next_packet_index, count);
      if (offset != UINT32_MAX) {
        data->input_buffer_read_offset = offset;
        return;
      }
      next_packet_index = 0;
    } else {
      next_packet_index -= count;
    }
    SwapInputBuffer(data);
  }
}

memory::RingBuffer XmaContext::PrepareOutputRingBuffer(XMA_CONTEXT_DATA* data) {
  const uint32_t output_capacity = data->output_buffer_block_count * kOutputBytesPerBlock;
  const uint32_t output_read_offset = data->output_buffer_read_offset * kOutputBytesPerBlock;
  const uint32_t output_write_offset = data->output_buffer_write_offset * kOutputBytesPerBlock;

  if (output_capacity > kOutputMaxSizeBytes) {
    REXAPU_WARN(
        "XmaContext {}: Output buffer exceeds expected size! "
        "(Actual: {} Max: {})",
        id(), output_capacity, kOutputMaxSizeBytes);
  }

  uint8_t* output_buffer = memory()->TranslatePhysical(data->output_buffer_ptr);

  memory::RingBuffer output_rb(output_buffer, output_capacity);
  output_rb.set_read_offset(output_read_offset);
  output_rb.set_write_offset(output_write_offset);
  remaining_subframe_blocks_in_output_buffer_ =
      static_cast<int32_t>(output_rb.write_count()) / kOutputBytesPerBlock;

  return output_rb;
}

kPacketInfo XmaContext::GetPacketInfo(uint8_t* packet, uint32_t frame_offset) {
  kPacketInfo packet_info = {};

  const uint32_t first_frame_offset = xma::GetPacketFrameOffset(packet);
  BitStream stream(packet, kBitsPerPacket);
  stream.SetOffset(first_frame_offset);

  if (frame_offset < first_frame_offset) {
    packet_info.current_frame_ = 0;
    packet_info.current_frame_size_ = first_frame_offset - frame_offset;
  }

  // ME3 (2026-12-12, ultimate base port 198, deadpool-nx f33b6316): an XMA2 packet's frame count bounds the split
  // header counted below (bits left after the packet's last frame are padding, not a header), and the frame count no
  // longer raises the count after the packet's frames ended (a header of 0 or the end marker, or a frame with no
  // next-frame bit): either made the real last frame look like a middle one and its successor was read inside the
  // same packet.
  bool terminated = false;
  while (true) {
    if (stream.BitsRemaining() < kBitsPerFrameHeader) {
      // A header that starts here may continue in the next packet. Counting it
      // avoids marking the previous frame as the last one and skipping this one.
      // Decode will join both fragments to get its full size.
      if (stream.BitsRemaining() &&
          (!xma::IsPacketXma2Type(packet) ||
           packet_info.frame_count_ < xma::GetPacketFrameCount(packet))) {
        if (stream.offset_bits() == frame_offset) {
          packet_info.current_frame_ = packet_info.frame_count_;
        }
        packet_info.frame_count_++;
      }
      break;
    }

    const uint64_t frame_size = stream.Peek(kBitsPerFrameHeader);
    if (frame_size == 0 || frame_size == xma::kMaxFrameLength) {
      terminated = true;
      break;
    }

    if (stream.offset_bits() == frame_offset) {
      packet_info.current_frame_ = packet_info.frame_count_;
      packet_info.current_frame_size_ = static_cast<uint32_t>(frame_size);
    }

    packet_info.frame_count_++;

    if (frame_size > stream.BitsRemaining()) {
      break;
    }

    stream.Advance(frame_size - 1);

    if (stream.Read(1) == 0) {
      terminated = true;
      break;
    }
  }

  if (!terminated && xma::IsPacketXma2Type(packet)) {
    const uint8_t xma2_frame_count = xma::GetPacketFrameCount(packet);
    if (xma2_frame_count > packet_info.frame_count_) {
      if (packet_info.current_frame_size_ == 0) {
        packet_info.current_frame_ = packet_info.frame_count_;
      }
      packet_info.frame_count_ = xma2_frame_count;
    }
  }
  return packet_info;
}

void XmaContext::StoreContextMerged(const XMA_CONTEXT_DATA& data,
                                    const XMA_CONTEXT_DATA& initial_data, uint8_t* context_ptr) {
  XMA_CONTEXT_DATA fresh(context_ptr);

  static const bool loop_count_guest_kept = REXCVAR_GET(xma_loop_count_guest_kept);  // port 613
  if (!loop_count_guest_kept || data.loop_count != initial_data.loop_count)
    fresh.loop_count = data.loop_count;
  fresh.output_buffer_write_offset = data.output_buffer_write_offset;
  if (initial_data.input_buffer_0_valid && !data.input_buffer_0_valid) {
    fresh.input_buffer_0_valid = 0;
  }
  if (initial_data.input_buffer_1_valid && !data.input_buffer_1_valid) {
    fresh.input_buffer_1_valid = 0;
  }

  if (initial_data.output_buffer_valid && !data.output_buffer_valid) {
    fresh.output_buffer_valid = 0;
  }

  fresh.input_buffer_read_offset = data.input_buffer_read_offset;
  fresh.error_status = data.error_status;
  fresh.current_buffer = data.current_buffer;
  // ME3 (2026-12-10, from mp3-nx's sdk-patches 0007): not output_buffer_read_offset. The guest owns it
  // (XMASetOutputBufferReadOffset); storing this snapshot's value back undid the guest's update and replayed output it
  // had already consumed (found by Dante's Inferno's PC port).

  fresh.Store(context_ptr);
}

uint32_t XmaContext::Consume(memory::RingBuffer* output_rb, const XMA_CONTEXT_DATA* data) {
  if (!current_frame_remaining_subframes_) {
    return 0;
  }

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    if (consumed >= loop_frame_output_limit_) {
      remaining_subframe_blocks_in_output_buffer_ -= data->output_buffer_padding;
      current_frame_remaining_subframes_ = 0;
      loop_frame_output_limit_ = 0;
      return 0;
    }
  }

  const uint8_t effective_sdc = std::max(static_cast<uint32_t>(1), data->subframe_decode_count);
  int8_t subframes_to_write = std::min(static_cast<int8_t>(current_frame_remaining_subframes_),
                                       static_cast<int8_t>(effective_sdc));

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    const int8_t remaining_until_limit = static_cast<int8_t>(loop_frame_output_limit_ - consumed);
    if (subframes_to_write > remaining_until_limit) {
      subframes_to_write = remaining_until_limit;
    }
  }

  // The no-input path also goes through here. Do not drop samples that do not
  // fit: keep them until the consumer frees space.
  if (remaining_subframe_blocks_in_output_buffer_ < subframes_to_write ||
      output_rb->write_count() < uint32_t(subframes_to_write) * kOutputBytesPerBlock) {
    return 0;
  }

  const int8_t raw_frame_read_offset =
      ((kBytesPerFrameChannel / kOutputBytesPerBlock) << data->is_stereo) -
      current_frame_remaining_subframes_;

  const uint32_t written = static_cast<uint32_t>(output_rb->Write(
      raw_frame_.data() + (kOutputBytesPerBlock * raw_frame_read_offset),
      subframes_to_write * kOutputBytesPerBlock));
  // Diagnostic (audio_dump_xma_s): the blocks as they reach the game's buffer.
  DumpXma(id(), 1, GetSampleRate(data->sample_rate), data->is_stereo ? 2 : 1,
            raw_frame_.data() + (kOutputBytesPerBlock * raw_frame_read_offset), written);

  const int8_t headroom = (current_frame_remaining_subframes_ - subframes_to_write == 0)
                              ? data->output_buffer_padding
                              : 0;

  remaining_subframe_blocks_in_output_buffer_ -= subframes_to_write + headroom;
  current_frame_remaining_subframes_ -= subframes_to_write;
  return written;
}

int XmaContext::PrepareDecoder(int sample_rate, bool is_two_channel) {
  sample_rate = GetSampleRate(sample_rate);

  uint32_t channels = is_two_channel ? 2 : 1;
  if (av_context_->sample_rate != sample_rate ||
      av_context_->channels != static_cast<int>(channels)) {
    REXAPU_NOISY_DEBUG("XmaContext {}: Codec reinit: rate {} -> {}, channels {} -> {}", id(),
                       av_context_->sample_rate, sample_rate, av_context_->channels, channels);
    // ME2 port (audio_xma_codec_pool): park the decoder of the old format, take an open one of the new.
    static const bool pool = REXCVAR_GET(audio_xma_flush_reset) && REXCVAR_GET(audio_xma_codec_pool) > 0;
    if (pool) {
      if (av_context_ && avcodec_is_open(av_context_) && av_context_->sample_rate != 0) {
        avcodec_flush_buffers(av_context_);
        CodecPoolPut(av_context_);
        av_context_ = nullptr;
      }
      if (AVCodecContext* parked = CodecPoolTake(sample_rate, int(channels))) {
        avcodec_free_context(&av_context_);
        av_context_ = parked;
        diag_since_reset_ = 0;
        diag_flushed_ = true;
        g_xma_codec_pool_hits.fetch_add(1, std::memory_order_relaxed);
        return 1;
      }
    }
    const auto reopen_begin = std::chrono::steady_clock::now();
    struct ReopenCount {
      std::chrono::steady_clock::time_point begin;
      ~ReopenCount() {
        g_xma_codec_reopens.fetch_add(1, std::memory_order_relaxed);
        g_xma_codec_reopen_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - begin).count()),
                                        std::memory_order_relaxed);
      }
    } reopen_count{reopen_begin};
    avcodec_free_context(&av_context_);
    av_context_ = avcodec_alloc_context3(av_codec_);
    diag_since_reset_ = 0;
    diag_flushed_ = false;

    av_context_->sample_rate = sample_rate;
    av_context_->channels = channels;
    av_context_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;

    if (avcodec_open2(av_context_, av_codec_, NULL) < 0) {
      REXAPU_ERROR("XmaContext: Failed to reopen FFmpeg context");
      return -1;
    }
    return 1;
  }
  return 0;
}

void XmaContext::PreparePacket(uint32_t frame_size, uint32_t frame_padding) {
  av_packet_->data = xma_frame_.data();
  av_packet_->size = static_cast<int>(1 + ((frame_padding + frame_size) / 8) +
                                      (((frame_padding + frame_size) % 8) ? 1 : 0));

  auto padding_end = av_packet_->size * 8 - (8 + frame_padding + frame_size);
  assert_true(padding_end < 8);
  xma_frame_[0] = ((frame_padding & 7) << 5) | ((padding_end & 7) << 2);
}

bool XmaContext::DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet,
                              AVFrame* av_frame) {
  const bool profile = REXCVAR_GET(audio_xma_profile);
  const int64_t profile_wall = profile ? std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count() : 0;
  const int64_t profile_cpu = profile ? XmaProfileCpuNs() : -1;
  const auto finish = [&](bool success) {
    if (profile) XmaProfileRecordDecode(profile_wall, profile_cpu, success);
    return success;
  };
  auto ret = avcodec_send_packet(av_context, av_packet);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error sending packet for decoding: {} ({})", id(), errbuf, ret);
    return finish(false);
  }
  ret = avcodec_receive_frame(av_context, av_frame);
  ++diag_since_reset_;

  if (ret == AVERROR(EAGAIN)) {
    static int logged = 0;
    if (REXCVAR_GET(audio_xma_flush_diff) && logged++ < 40)
      REXAPU_INFO("XmaContext {}: no frame from packet {} since the last {} (rate {}, channels {}, pkt {} B)", id(),
                  diag_since_reset_, diag_flushed_ ? "flush" : "reopen", av_context->sample_rate,
                  av_context->channels, av_packet->size);
    return finish(false);
  }
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error during decoding: {} ({})", id(), errbuf, ret);
    return finish(false);
  }
  return finish(true);
}

void XmaContext::Decode(XMA_CONTEXT_DATA* data) {
  SCOPE_profile_cpu_f("apu");

  if (!data->IsAnyInputBufferValid()) {
    return;
  }

  if (current_frame_remaining_subframes_ > 0) {
    return;
  }

  if (!data->IsCurrentInputBufferValid()) {
    SwapInputBuffer(data);
    if (!data->IsCurrentInputBufferValid()) {
      return;
    }
  }

  uint8_t* current_input_buffer = GetCurrentInputBuffer(data);

  input_buffer_.fill(0);

  // Loop-end frame: decode it here (output limited to loop_subframe_end),
  // jump to loop_start afterwards in the next-offset step.
  bool is_loop_end_frame = false;
  if (data->loop_count > 0) {
    const uint32_t loop_end = std::max(kBitsPerPacketHeader, data->loop_end);
    is_loop_end_frame = (data->input_buffer_read_offset == loop_end);
  }

  if (!data->output_buffer_block_count) {
    REXAPU_ERROR("XmaContext {}: Error - Received 0 for output_buffer_block_count!", id());
    return;
  }

  if (data->input_buffer_read_offset < kBitsPerPacketHeader) {
    data->input_buffer_read_offset = kBitsPerPacketHeader;
  }

  const uint32_t current_input_size = GetCurrentInputBufferSize(data);
  const uint32_t current_input_packet_count = current_input_size / kBytesPerPacket;

  const int16_t packet_index = GetPacketNumber(current_input_size, data->input_buffer_read_offset);

  if (packet_index == -1) {
    REXAPU_ERROR("XmaContext {}: Invalid packet index. Input read offset: {}", id(),
                 static_cast<uint32_t>(data->input_buffer_read_offset));
    // Work must publish the error and release the lock. Without this state, it
    // repeated Decode forever with the same offset outside the input.
    data->error_status = 4;
    return;
  }

  uint8_t* packet = current_input_buffer + (packet_index * kBytesPerPacket);
  const uint32_t packet_first_frame_offset = xma::GetPacketFrameOffset(packet);
  uint32_t relative_offset = data->input_buffer_read_offset % kBitsPerPacket;

  if (relative_offset < packet_first_frame_offset) {
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + packet_first_frame_offset;
    relative_offset = packet_first_frame_offset;
  }

  const uint8_t skip_count = xma::GetPacketSkipCount(packet);

  // Full packet skip (0xFF) -- no new frames begin in this packet.
  if (skip_count == 0xFF) {
    AdvanceInputPacket(data, packet_index + 1);
    return;
  }

  kPacketInfo packet_info = GetPacketInfo(packet, relative_offset);
  const uint32_t packet_to_skip = skip_count + 1;
  const uint32_t next_packet_index = packet_index + packet_to_skip;

  // Frame header split across packet boundary.
  if (packet_info.current_frame_size_ == 0) {
    const uint8_t* next_packet = GetNextPacket(data, next_packet_index, current_input_packet_count);
    if (!next_packet) {
      // A split header still belongs to the current buffer. Do not release it
      // before the producer publishes its continuation in the other buffer.
      if (kBitsPerPacket - relative_offset < kBitsPerFrameHeader &&
          next_packet_index >= current_input_packet_count &&
          !data->IsInputBufferValid(data->current_buffer ^ 1)) {
        return;
      }
      SwapInputBuffer(data);
      return;
    }
    std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
    std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                kBytesPerPacketData);

    BitStream combined(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
    combined.SetOffset(relative_offset - kBitsPerPacketHeader);

    uint64_t frame_size = combined.Peek(kBitsPerFrameHeader);
    // ME3 (2026-12-12, ultimate base port 198, deadpool-nx f33b6316): a joined header of 0, or the end marker in
    // bits with no room for a header after them, ends this packet's frames: go on at the next packet. Only an end
    // marker read whole inside this packet still stops the context (frame_size 0 went on as a 0-bit frame before).
    if (frame_size == 0 || frame_size == xma::kMaxFrameLength) {
      if (frame_size == xma::kMaxFrameLength &&
          kBitsPerPacket - relative_offset >= kBitsPerFrameHeader) {
        data->error_status = 4;
        return;
      }
      AdvanceInputPacket(data, next_packet_index);
      return;
    }
    packet_info.current_frame_size_ = static_cast<uint32_t>(frame_size);
  }

  BitStream stream(current_input_buffer, (packet_index + 1) * kBitsPerPacket);
  stream.SetOffset(data->input_buffer_read_offset);

  const uint64_t bits_to_copy = GetAmountOfBitsToRead(static_cast<uint32_t>(stream.BitsRemaining()),
                                                      packet_info.current_frame_size_);

  if (bits_to_copy == 0) {
    REXAPU_ERROR("XmaContext {}: There are no bits to copy!", id());
    // ME3 (2026-12-12, ultimate base port 198, deadpool-nx f33b6316): go on at the next packet; swapping the buffer
    // dropped the rest of this one and left the read offset where it was, so the same packet came back.
    AdvanceInputPacket(data, next_packet_index);
    return;
  }

  if (packet_info.isLastFrameInPacket()) {
    if (stream.BitsRemaining() < packet_info.current_frame_size_) {
      const uint8_t* next_packet =
          GetNextPacket(data, next_packet_index, current_input_packet_count);
      if (!next_packet) {
        if (next_packet_index >= current_input_packet_count &&
            !data->IsInputBufferValid(data->current_buffer ^ 1)) {
          return;
        }
        data->error_status = 4;
        return;
      }
      std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                  kBytesPerPacketData);
    }
  }

  // ME3 port 810 (mua-nx, xma_frame_guard): see rex/audio/xma/frame_guard.h.
  if (REXCVAR_GET(xma_frame_guard) &&
      !xma::FrameFitsCopy(relative_offset, packet_info.current_frame_size_, kBitsPerPacketHeader, kBitsPerFrameHeader,
                          uint64_t(kBytesPerPacketData) * 2 * 8, xma_frame_.size())) {
    static std::atomic<uint32_t> reported{0};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 16)
      REXAPU_WARN("XmaContext {}: frame skipped, it does not fit the copy buffers (read offset {}, packet {}, "
                  "relative offset {}, frame size {} bits) [xma_frame_guard]",
                  id(), uint32_t(data->input_buffer_read_offset), int(packet_index), relative_offset,
                  packet_info.current_frame_size_);
    AdvanceInputPacket(data, next_packet_index);
    return;
  }

  std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);

  stream = BitStream(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
  stream.SetOffset(relative_offset - kBitsPerPacketHeader);

  xma_frame_.fill(0);

  const uint32_t padding_start =
      static_cast<uint8_t>(stream.Copy(xma_frame_.data() + 1, packet_info.current_frame_size_));

  raw_frame_.fill(0);

  const int prepared = PrepareDecoder(data->sample_rate, bool(data->is_stereo));
  if (prepared < 0) {
    data->error_status = 4;
    return;
  }
  if (prepared > 0) PcmChainReset();  // another decoder (reopened or from the pool): its canonical state
  PreparePacket(packet_info.current_frame_size_, padding_start);
  // ME2 port (audio_xma_pcm_cache_kb): DecodePacket + ConvertFrame, or the same PCM from the cache.
  const bool decoded = DecodeFrameCached(bool(data->is_stereo), GetSampleRate(data->sample_rate));
  if (decoded) {
    // Diagnostic (audio_dump_xma_s): the whole frame as it comes out of FFmpeg.
    DumpXma(id(), 0, GetSampleRate(data->sample_rate), data->is_stereo ? 2 : 1, raw_frame_.data(),
              size_t(kBytesPerFrameChannel) << data->is_stereo);

    // The game discards 384 samples at the start of each sound.
    // Deliver the decoder's whole block: shifting it by 192 samples and holding
    // its tail until the next frame also dropped a final block of 512. The
    // consumer ran out of input and waited forever.
    current_frame_remaining_subframes_ = 4 << data->is_stereo;
    loop_frame_output_limit_ =
        is_loop_end_frame ? static_cast<uint8_t>((data->loop_subframe_end + 1) << data->is_stereo)
                          : 0;
    const uint8_t decoded_start_skip =
        loop_start_skip_pending_ ? static_cast<uint8_t>(data->loop_subframe_skip << data->is_stereo)
                                 : 0;
    loop_start_skip_pending_ = false;
    current_frame_remaining_subframes_ -=
        std::min(decoded_start_skip, current_frame_remaining_subframes_);
  }

  // Compute where to go next.
  if (is_loop_end_frame) {
    UpdateLoopStatus(data);
    return;
  }

  // ME3 (2026-12-12, ultimate base port 198, deadpool-nx f33b6316): a frame that ends past its packet takes the next
  // packet's way even when it was not counted as the last one; the old modulo wrapped the offset back inside the same
  // packet and the same bits were decoded again.
  const uint32_t next_bit = data->input_buffer_read_offset + static_cast<uint32_t>(bits_to_copy);
  const uint32_t packet_end_bit = (static_cast<uint32_t>(packet_index) + 1) * kBitsPerPacket;
  if (!packet_info.isLastFrameInPacket() && next_bit < packet_end_bit) {
    data->input_buffer_read_offset = next_bit;
    return;
  }

  AdvanceInputPacket(data, next_packet_index);
}

void XmaContext::ConvertFrame(const uint8_t** samples, bool is_two_channel,
                              uint8_t* output_buffer) {
  // Loop through every sample, convert and drop it into the output array.
  // If more than one channel, we need to interleave the samples from each
  // channel next to each other. Always saturate because FFmpeg output is
  // not limited to [-1, 1] (for example 1.095 as seen in 5454082B).
  constexpr float scale = (1 << 15) - 1;
  auto out = reinterpret_cast<int16_t*>(output_buffer);

  // For testing of vectorized versions, stereo audio is common in 4D5307E6,
  // since the first menu frame; the intro cutscene also has more than 2
  // channels.
#if REX_ARCH_AMD64
  static_assert(kSamplesPerFrame % 8 == 0);
  const auto in_channel_0 = reinterpret_cast<const float*>(samples[0]);
  const __m128 scale_mm = _mm_set1_ps(scale);
  if (is_two_channel) {
    const auto in_channel_1 = reinterpret_cast<const float*>(samples[1]);
    const __m128i shufmask = _mm_set_epi8(14, 15, 6, 7, 12, 13, 4, 5, 10, 11, 2, 3, 8, 9, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 4) {
      // Load 8 samples, 4 for each channel.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_1[i]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Interleave channels and byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 4] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i * 2]), out_mm);
    }
  } else {
    const __m128i shufmask = _mm_set_epi8(14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 8) {
      // Load 8 samples, as [in_channel_0 + i * 4] and
      // [in_channel_0 + i * 4 + 16] movups.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_0[i + 4]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 2] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i]), out_mm);
    }
  }
#elif defined(__aarch64__)
  // NEON, bit-identical to the scalar loop below: clamp_float (isgreater/isless selects, so NaN becomes the
  // lower bound), multiply by 32767, truncate toward zero, big-endian int16, channels interleaved.
  static_assert(kSamplesPerFrame % 4 == 0);
  const float32x4_t lo = vdupq_n_f32(-1.0f);
  const float32x4_t hi = vdupq_n_f32(1.0f);
  const float32x4_t scale_v = vdupq_n_f32(scale);
  const auto convert4 = [&](const float* in) {
    float32x4_t x = vld1q_f32(in);
    x = vbslq_f32(vcgtq_f32(x, lo), x, lo);  // std::isgreater(x, lo) ? x : lo
    x = vbslq_f32(vcltq_f32(x, hi), x, hi);  // std::isless(x, hi) ? x : hi
    return vmovn_s32(vcvtq_s32_f32(vmulq_f32(x, scale_v)));
  };
  const auto in_channel_0 = reinterpret_cast<const float*>(samples[0]);
  if (is_two_channel) {
    const auto in_channel_1 = reinterpret_cast<const float*>(samples[1]);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 4) {
      const int16x4x2_t z = vzip_s16(convert4(&in_channel_0[i]), convert4(&in_channel_1[i]));
      const int16x8_t both = vcombine_s16(z.val[0], z.val[1]);
      vst1q_u8(reinterpret_cast<uint8_t*>(&out[i * 2]), vrev16q_u8(vreinterpretq_u8_s16(both)));
    }
  } else {
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 4) {
      vst1_u8(reinterpret_cast<uint8_t*>(&out[i]),
              vrev16_u8(vreinterpret_u8_s16(convert4(&in_channel_0[i]))));
    }
  }
#else
  uint32_t o = 0;
  for (uint32_t i = 0; i < kSamplesPerFrame; i++) {
    for (uint32_t j = 0; j <= uint32_t(is_two_channel); j++) {
      // Select the appropriate array based on the current channel.
      auto in = reinterpret_cast<const float*>(samples[j]);

      // Raw samples sometimes aren't within [-1, 1]
      float scaled_sample = rex::clamp_float(in[i], -1.0f, 1.0f) * scale;

      // Convert the sample and output it in big endian.
      auto sample = static_cast<int16_t>(scaled_sample);
      out[o++] = rex::byte_swap(sample);
    }
  }
#endif
}

}  // namespace rex::audio
