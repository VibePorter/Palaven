// ME3 (2026-12-24): filesystem_pack_window_kb and filesystem_name_index. Replays a recorded read trace of the game
// (sa2_io_trace_record), then random reads from several threads, through a real asset pack, and compares every byte with
// what the file holds; checks that every name is found as the plain search finds it, with an overlay too.
// name=value anywhere sets a cvar. RANDOM=0 skips the random part. CARD=<ms a call>,<ms a MB>[,<think>] times the trace
// instead: a card of that speed serving one call at a time, the game's threads with their recorded pauses (20 ms at most).
//   pack_reads_test <trace.bin> <names.txt> <work folder> <window KB> <index 0|1> [control]
// control: one byte in every 64 KB of the pack is changed after it is built; the test must notice (exit 0 when it does).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <rex/cvar.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/devices/overlay_device.h>
#define private public  // storage_: the timed run puts a slow card in front of the pack
#include <rex/filesystem/devices/pack_device.h>
#undef private
#include <rex/filesystem/vfs.h>
#include <rex/string/utf8.h>

namespace fs = std::filesystem;
using namespace rex::filesystem;

static uint8_t ByteAt(uint32_t file, uint64_t o) {
  uint64_t x = (o >> 3) * 0x9E3779B97F4A7C15ull + (file + 1) * 0xC2B2AE3D27D4EB4Full;
  x ^= x >> 29;
  x *= 0xBF58476D1CE4E5B9ull;
  x ^= x >> 32;
  return uint8_t(x >> ((o & 7) * 8));
}
static std::vector<uint8_t> Content(uint32_t file, uint64_t size) {
  std::vector<uint8_t> v(size);
  for (uint64_t i = 0; i < size; ++i) v[i] = ByteAt(file, i);
  return v;
}

struct TraceFile { std::string name; uint64_t size; std::vector<uint8_t> data; };
struct Event { uint8_t kind; uint32_t thread, file; uint64_t offset; uint32_t length, us; };

struct SlowStorage : PackStorage {
  std::shared_ptr<PackStorage> real;
  double call, mb;
  std::mutex m;
  std::atomic<uint64_t> calls{0}, bytes{0};
  bool ReadAt(uint64_t o, void* b, size_t n) override {
    std::lock_guard<std::mutex> lock(m);
    const auto end = std::chrono::steady_clock::now() +
                     std::chrono::microseconds(int64_t((call + mb * double(n) / 1048576) * 1000));
    const bool ok = real->ReadAt(o, b, n);
    calls++, bytes += n;
    while (std::chrono::steady_clock::now() < end) std::this_thread::yield();
    return ok;
  }
};

static std::atomic<uint64_t> g_reads{0}, g_bytes{0}, g_wrong{0};

static void Check(File* f, const TraceFile& t, uint64_t o, size_t n) {
  std::vector<uint8_t> buffer(n + 16, 0xA5);
  size_t got = 0;
  const uint32_t status = uint32_t(f->ReadSync(std::span<uint8_t>(buffer.data(), n), o, &got));
  const size_t want = o >= t.data.size() ? 0 : std::min<uint64_t>(n, t.data.size() - o);
  bool ok = got == want && (want ? status == 0 : status != 0 || n == 0);
  ok = ok && (!want || !std::memcmp(buffer.data(), t.data.data() + o, want));
  for (size_t i = got; ok && i < buffer.size(); ++i) ok = buffer[i] == 0xA5;  // nothing past the end is written
  g_reads.fetch_add(1);
  g_bytes.fetch_add(got);
  if (!ok) g_wrong.fetch_add(1);
}

static File* OpenFile(VirtualFileSystem& v, const std::string& name) {
  File* f = nullptr;
  FileAction action;
  const auto st = v.OpenFile(nullptr, "game:\\" + name, FileDisposition::kOpen, FileAccess::kGenericRead, false, true,
                             &f, &action);
  return st == 0 ? f : nullptr;
}

// Every child by each spelling, against the plain search.
static uint64_t CheckNames(Entry* dir, uint64_t& looked) {
  uint64_t wrong = 0;
  const auto plain = [&](const std::string& n) -> Entry* {
    for (const auto& c : dir->children())
      if (rex::string::utf8_equal_case(c->name(), n)) return c.get();
    return nullptr;
  };
  for (const auto& c : dir->children()) {
    std::string up = c->name(), low = up;
    for (char& x : up) x = char(toupper(uint8_t(x)));
    for (char& x : low) x = char(tolower(uint8_t(x)));
    for (const std::string& n : {c->name(), up, low, low + "x", low.substr(1), std::string("_") + low}) {
      ++looked;
      if (dir->GetChild(n) != plain(n)) ++wrong;
    }
    if (c->attributes() & kFileAttributeDirectory) wrong += CheckNames(c.get(), looked);
  }
  return wrong;
}

int main(int argc, char** argv) {
  std::string card;
  bool random = true;
  int kept = 1;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const size_t eq = a.find('=');
    if (eq == std::string::npos) argv[kept++] = argv[i];
    else if (a.starts_with("CARD=")) card = a.substr(5);
    else if (a.starts_with("RANDOM=")) random = a[7] != '0';
    else if (!rex::cvar::SetFlagByName(a.substr(0, eq), a.substr(eq + 1))) return printf("no such cvar: %s\n", a.c_str()), 2;
  }
  argc = kept;
  if (argc < 6) return 2;
  const bool control = argc > 6;
  rex::cvar::SetFlagByName("filesystem_pack_window_kb", argv[4]);
  const bool index = atoi(argv[5]) != 0;
  rex::cvar::SetFlagByName("filesystem_name_index", index ? "true" : "false");
  rex::cvar::SetFlagByName("sa2_io_ranges_min_kb", "128");

  std::ifstream in(argv[1], std::ios::binary);
  std::vector<char> raw((std::istreambuf_iterator<char>(in)), {});
  uint32_t nf, ne;
  std::memcpy(&nf, &raw[12], 4);
  std::memcpy(&ne, &raw[16], 4);
  size_t p = 24;
  constexpr uint64_t kCap = 16 << 20;
  std::vector<TraceFile> files(nf);
  for (uint32_t i = 0; i < nf; ++i) {
    uint16_t n;
    std::memcpy(&n, &raw[p], 2);
    files[i].name.assign(&raw[p + 2], n);
    p += 2 + n;
    std::memcpy(&files[i].size, &raw[p], 8);
    p += 16;
    files[i].data = Content(i, std::min(files[i].size, kCap));
  }
  std::vector<Event> events(ne);
  for (auto& e : events) {
    e.kind = uint8_t(raw[p]);
    std::memcpy(&e.thread, &raw[p + 2], 2);
    e.thread &= 0xFFFF;
    std::memcpy(&e.file, &raw[p + 4], 4);
    std::memcpy(&e.offset, &raw[p + 8], 8);
    std::memcpy(&e.length, &raw[p + 16], 4);
    std::memcpy(&e.us, &raw[p + 20], 4);
    p += 24;
  }

  const fs::path work = argv[3], game = work / "game", over = work / "over";
  std::string error;
  if (!fs::exists(work / "done")) {
    std::set<std::string> have;
    const auto lower = [](std::string s) { for (char& c : s) c = char(tolower(uint8_t(c))); return s; };
    const auto put = [&](const fs::path& root, std::string name, const void* d, size_t n) {
      std::replace(name.begin(), name.end(), '\\', '/');
      fs::create_directories((root / name).parent_path());
      std::ofstream(root / name, std::ios::binary).write(static_cast<const char*>(d), std::streamsize(n));
    };
    for (auto& f : files) put(game, f.name, f.data.data(), f.data.size()), have.insert(lower(f.name));
    std::ifstream names(argv[2]);
    for (std::string n; std::getline(names, n);) {
      if (!n.empty() && n.back() == '\r') n.pop_back();
      if (!n.empty() && have.insert(lower(n)).second) put(game, n, n.data(), n.size());
    }
    put(over, "Biogame\\CookedXenon\\SKU.BIN", "overlay sku", 11);
    put(over, "Biogame\\CookedXenon\\brand_new_file.xxx", "new", 3);
    if (!PackDevice::Build(game, &error)) return printf("build: %s\n", error.c_str()), 2;
    std::ofstream(work / "done") << "1";
  }
  const fs::path data = control ? work / "control" : game;
  if (control) {
    fs::copy_file(PackDevice::PackPath(game), PackDevice::PackPath(data), fs::copy_options::overwrite_existing);
    fs::copy_file(PackDevice::IndexPath(game), PackDevice::IndexPath(data), fs::copy_options::overwrite_existing);
    std::fstream f(PackDevice::PackPath(data), std::ios::binary | std::ios::in | std::ios::out);
    const uint64_t size = fs::file_size(PackDevice::PackPath(data));
    for (uint64_t o = 65536; o < size; o += 65536) {
      f.seekg(std::streamoff(o));
      const char c = char(f.get() ^ 1);
      f.seekp(std::streamoff(o));
      f.put(c);
    }
  }

  // ---- the names, without and with an overlay
  uint64_t looked = 0, names_wrong = 0;
  auto make = [&](bool overlay) {
    auto v = std::make_unique<VirtualFileSystem>();
    std::unique_ptr<Device> d = std::make_unique<PackDevice>("\\Device\\Cdrom0", data);
    if (!d->Initialize()) return printf("pack does not open\n"), std::unique_ptr<VirtualFileSystem>();
    if (overlay) {
      auto o = std::make_unique<HostPathDevice>("\\Device\\Cdrom0", over, true);
      if (!o->Initialize()) return std::unique_ptr<VirtualFileSystem>();
      auto both = std::make_unique<OverlayDevice>(std::move(d), std::move(o));
      if (!both->Initialize()) return std::unique_ptr<VirtualFileSystem>();
      d = std::move(both);
    }
    v->RegisterDevice(std::move(d));
    v->RegisterSymbolicLink("game:", "\\Device\\Cdrom0");
    return v;
  };
  for (const bool overlay : {false, true}) {
    auto v = make(overlay);
    if (!v) return 2;
    Entry* root = v->ResolvePath("game:\\");
    if (!root || root->frozen() != index) ++names_wrong;
    names_wrong += CheckNames(root, looked);
    Entry* sku = v->ResolvePath("game:\\BIOGAME\\cookedxenon\\sku.bin");
    Entry* fresh = v->ResolvePath("game:\\Biogame\\CookedXenon")->GetChild("Brand_New_File.XXX");
    if (!sku || (sku->size() == 11) != overlay || (fresh != nullptr) != overlay) ++names_wrong;
    // The remembered folder must not outlive a link or a device.
    v->ResolvePath("game:\\Biogame\\CookedXenon");
    v->UnregisterSymbolicLink("game:");
    if (v->ResolvePath("game:\\Biogame\\CookedXenon")) ++names_wrong;
    v->RegisterSymbolicLink("game:", "\\Device\\Cdrom0");
    if (!v->ResolvePath("game:\\Biogame\\CookedXenon")) ++names_wrong;
    v->UnregisterDevice("\\Device\\Cdrom0");
    if (v->ResolvePath("game:\\Biogame\\CookedXenon")) ++names_wrong;
  }
  printf("names: %llu lookups, %llu wrong\n", (unsigned long long)looked, (unsigned long long)names_wrong);

  if (!card.empty()) {
    double call = 1, mb = 18, think = 1;
    sscanf(card.c_str(), "%lf,%lf,%lf", &call, &mb, &think);
    auto v = std::make_unique<VirtualFileSystem>();
    auto d = std::make_unique<PackDevice>("\\Device\\Cdrom0", data);
    if (!d->Initialize()) return 2;
    auto slow = std::make_shared<SlowStorage>();
    slow->real = d->storage_, slow->call = call, slow->mb = mb;
    d->storage_ = slow;
    v->RegisterDevice(std::move(d));
    v->RegisterSymbolicLink("game:", "\\Device\\Cdrom0");
    std::set<uint32_t> ids;
    for (auto& e : events) ids.insert(e.thread);
    std::atomic<uint64_t> waited{0}, worst{0}, over{0};
    std::vector<std::thread> ts;
    const auto t0 = std::chrono::steady_clock::now();
    for (const uint32_t id : ids)
      ts.emplace_back([&, id] {
        std::vector<File*> open(nf, nullptr);
        uint32_t last = 0;
        for (const Event& e : events) {
          if (e.thread != id) continue;
          const auto until = std::chrono::steady_clock::now() +
                             std::chrono::microseconds(int64_t(std::min<uint32_t>(e.us - last, 20000) * think));
          last = e.us;
          while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
          if (e.kind == 1 || !open[e.file]) {
            if (open[e.file]) open[e.file]->Destroy();
            open[e.file] = OpenFile(*v, files[e.file].name);
          }
          if (e.kind == 1 || !open[e.file]) continue;
          const uint64_t size = files[e.file].data.size();
          const uint64_t o = files[e.file].size > kCap ? e.offset % size : e.offset;
          std::vector<uint8_t> b(e.length);
          size_t got = 0;
          const auto r0 = std::chrono::steady_clock::now();
          open[e.file]->ReadSync(b, o, &got);
          const uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - r0).count();
          if (got != std::min<uint64_t>(e.length, o < size ? size - o : 0) ||
              std::memcmp(b.data(), files[e.file].data.data() + o, got)) g_wrong++;
          waited += us;
          if (us > 20000) over++;
          if (us > worst) worst = us;
        }
      });
    for (auto& t : ts) t.join();
    printf("card %s: game waited %.0f ms, worst %.1f ms, %llu over 20 ms; %llu calls, %.1f MB; whole run %.1f s; %llu wrong\n",
           card.c_str(), waited / 1000.0, worst / 1000.0, (unsigned long long)over.load(),
           (unsigned long long)slow->calls.load(), slow->bytes / 1048576.0,
           std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), (unsigned long long)g_wrong.load());
    fflush(stdout);
    std::_Exit(g_wrong ? 1 : 0);  // the read-ahead thread never ends
  }

  // ---- opens: time only
  auto v = make(false);
  {
    const auto t0 = std::chrono::steady_clock::now();
    uint32_t n = 0;
    for (int r = 0; r < 200; ++r)
      for (auto& f : files)
        if (File* h = OpenFile(*v, f.name)) h->Destroy(), ++n;
    printf("opens: %u, %.2f us each\n", n,
           std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / n);
  }

  // ---- the trace, as recorded (one thread, the recorded order), offsets folded into the capped files
  TakePackReadStats();
  std::vector<File*> open(nf, nullptr);
  for (const Event& e : events) {
    if (e.kind == 1 || !open[e.file]) {
      if (open[e.file]) open[e.file]->Destroy();
      open[e.file] = OpenFile(*v, files[e.file].name);
      if (!open[e.file]) return printf("cannot open %s\n", files[e.file].name.c_str()), 1;
    }
    if (e.kind == 1) continue;
    const uint64_t size = files[e.file].data.size();
    Check(open[e.file], files[e.file], files[e.file].size > kCap ? e.offset % size : e.offset, e.length);
  }
  auto st = TakePackReadStats();
  printf("trace: %llu reads, %.1f MB, %llu wrong | %llu from the window, %llu from the pack file, %.1f MB\n",
         (unsigned long long)g_reads.load(), double(g_bytes.load()) / 1048576, (unsigned long long)g_wrong.load(),
         (unsigned long long)st.from_window, (unsigned long long)st.card_calls, double(st.card_bytes) / 1048576);
  const uint64_t trace_wrong = g_wrong.load();

  // ---- random, six threads on the same open files: runs, jumps back, file ends, past the end
  std::vector<std::thread> threads;
  for (int t = 0; random && t < 6; ++t)
    threads.emplace_back([&, t] {
      std::mt19937_64 r(t + 1);
      for (int i = 0; i < 6000; ++i) {
        const uint32_t f = uint32_t(r() % 12) * 5 % nf;
        if (!open[f]) continue;
        const uint64_t size = files[f].data.size();
        uint64_t o = r() % 4 ? r() % (size + 1) : size - std::min<uint64_t>(size, r() % 300000);
        for (int k = int(r() % 6) + 1; k--;) {
          const size_t n = size_t(r() % 3 == 0 ? r() % 64 : r() % 3 ? r() % 140000 : 131072 - 8 + r() % 16);
          Check(open[f], files[f], o, n ? n : 1);
          o += r() % 5 ? n : r() % 70000;
        }
      }
    });
  for (auto& t : threads) t.join();
  for (File* f : open)
    if (f) f->Destroy();
  printf("random: %llu reads in all, %.1f MB, %llu wrong\n", (unsigned long long)g_reads.load(),
         double(g_bytes.load()) / 1048576, (unsigned long long)g_wrong.load());
  const bool bad = g_wrong || names_wrong;
  if (control) return trace_wrong ? printf("control: noticed\n"), 0 : (printf("control: NOT noticed\n"), 1);
  return bad ? 1 : 0;
}
