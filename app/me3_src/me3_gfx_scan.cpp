// ME3 diagnostic (2026-12-19), PC only: me3_gfx_scan. A background thread scans the committed guest memory every few
// seconds for the Cyrillic name of an imported ME2 career (Jane / Shepard in Russian) in four encodings and logs each NEW
// location with its neighbouring bytes, to see how the game and Scaleform hold the first name when the Import ME2
// Character list draws it as squares. Read-only. Off by default; started from the first me3_gfx_string_log hook.
#include <rex/cvar.h>
#include <rex/logging.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

REXCVAR_DEFINE_BOOL(me3_gfx_scan, false, "ME3",
                    "Diagnostic (PC): scan guest memory every 3 s for the imported Cyrillic career name in UTF-16BE, "
                    "UTF-16LE and UTF-8 and log each new location (needs me3_gfx_string_log's hooks to start it)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_STRING(me3_gfx_scan_words, "", "ME3",
                      "me3_gfx_scan: comma-separated words (UTF-8) to search for in addition to the built-in "
                      "Cyrillic ones; each is searched as UTF-16BE, UTF-16LE and UTF-8")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {
std::u16string FromUtf8(const std::string& s) {
  std::u16string o;
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = s[i];
    if (c < 0x80) { o.push_back(c); i += 1; }
    else if ((c >> 5) == 6 && i + 1 < s.size()) { o.push_back(char16_t(((c & 0x1F) << 6) | (s[i+1] & 0x3F))); i += 2; }
    else if ((c >> 4) == 14 && i + 2 < s.size()) { o.push_back(char16_t(((c & 0x0F) << 12) | ((s[i+1] & 0x3F) << 6) | (s[i+2] & 0x3F))); i += 3; }
    else { i += 1; }
  }
  return o;
}
struct Pattern {
  const char* name;
  std::vector<uint8_t> bytes;
};
std::vector<uint8_t> Utf16(const char16_t* s, bool big) {
  std::vector<uint8_t> v;
  for (; *s; ++s) {
    const uint8_t hi = uint8_t(*s >> 8), lo = uint8_t(*s);
    if (big) { v.push_back(hi); v.push_back(lo); } else { v.push_back(lo); v.push_back(hi); }
  }
  return v;
}
std::vector<uint8_t> Utf8(const char16_t* s) {
  std::vector<uint8_t> v;
  for (; *s; ++s) {
    const unsigned c = *s;
    if (c < 0x80) v.push_back(uint8_t(c));
    else if (c < 0x800) { v.push_back(uint8_t(0xC0 | (c >> 6))); v.push_back(uint8_t(0x80 | (c & 0x3F))); }
    else { v.push_back(uint8_t(0xE0 | (c >> 12))); v.push_back(uint8_t(0x80 | ((c >> 6) & 0x3F))); v.push_back(uint8_t(0x80 | (c & 0x3F))); }
  }
  return v;
}
void Run(uint8_t* base) {
#if defined(_WIN32)
  static const char16_t kJane[] = u"\u0414\u0436\u0435\u0439\u043d", kJohn[] = u"\u0414\u0436\u043e\u043d",
                        kShepard[] = u"\u0428\u0435\u043f\u0430\u0440\u0434";
  std::vector<Pattern> pats = {
      {"Jane UTF-16BE", Utf16(kJane, true)},   {"Jane UTF-16LE", Utf16(kJane, false)}, {"Jane UTF-8", Utf8(kJane)},
      {"John UTF-16BE", Utf16(kJohn, true)},   {"John UTF-8", Utf8(kJohn)},
      {"Shepard UTF-16BE", Utf16(kShepard, true)}, {"Shepard UTF-8", Utf8(kShepard)}};
  {
    const std::string extra = REXCVAR_GET(me3_gfx_scan_words);
    size_t at = 0;
    while (at <= extra.size()) {
      size_t comma = extra.find(',', at);
      if (comma == std::string::npos) comma = extra.size();
      const std::u16string w = FromUtf8(extra.substr(at, comma - at));
      if (!w.empty()) {
        std::string label(extra.substr(at, comma - at));
        static std::vector<std::string> keep;  // pattern names must outlive the loop
        keep.push_back(label + " UTF-16BE");  const char* a = keep.back().c_str();
        keep.push_back(label + " UTF-16LE");  const char* b = keep.back().c_str();
        keep.push_back(label + " UTF-8");     const char* c = keep.back().c_str();
        pats.push_back({a, Utf16(w.c_str(), true)});
        pats.push_back({b, Utf16(w.c_str(), false)});
        pats.push_back({c, Utf8(w.c_str())});
      }
      at = comma + 1;
    }
  }
  std::set<std::pair<size_t, size_t>> seen;
  unsigned logged = 0;
  REXLOG_INFO("[me3-gfx-scan] started, guest base {}", static_cast<const void*>(base));
  for (int pass = 0; pass < 200 && logged < 300; ++pass) {
    std::this_thread::sleep_for(std::chrono::seconds(3));
    size_t counts[64] = {};
    uint8_t* p = base;
    uint8_t* const end = base + 0x100000000ull;
    MEMORY_BASIC_INFORMATION mbi;
    while (p < end && VirtualQuery(p, &mbi, sizeof(mbi))) {
      uint8_t* region = static_cast<uint8_t*>(mbi.BaseAddress);
      const size_t size = mbi.RegionSize;
      const bool readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
                            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
      if (readable && region >= base) {
        for (size_t k = 0; k < pats.size(); ++k) {
          const auto& pat = pats[k];
          const uint8_t* q = region;
          const uint8_t* const qe = region + size;
          while (q + pat.bytes.size() <= qe) {
            const void* hit = memchr(q, pat.bytes[0], size_t(qe - q) - pat.bytes.size() + 1);
            if (!hit) break;
            const uint8_t* h = static_cast<const uint8_t*>(hit);
            if (!memcmp(h, pat.bytes.data(), pat.bytes.size())) {
              ++counts[k];
              const size_t guest = size_t(h - base);
              if (logged < 300 && seen.insert({k, guest}).second) {
                ++logged;
                const uint8_t* c0 = h - 16 < region ? region : h - 16;
                const uint8_t* c1 = h + pat.bytes.size() + 16 > qe ? qe : h + pat.bytes.size() + 16;
                std::string hex;
                char b[4];
                for (const uint8_t* c = c0; c < c1; ++c) {
                  std::snprintf(b, sizeof(b), "%02X", *c);
                  hex += b;
                  if (c + 1 < c1) hex += (c + 1 == h || c + 1 == h + pat.bytes.size()) ? '|' : ' ';
                }
                REXLOG_INFO("[me3-gfx-scan] pass {} {} at guest {:08X}: {}", pass, pat.name, unsigned(guest), hex);
              }
              q = h + 1;
            } else {
              q = h + 1;
            }
          }
        }
      }
      p = region + size;
    }
    if (pass % 10 == 0) {
      std::string s;
      for (size_t k = 0; k < pats.size(); ++k) s += std::string(pats[k].name) + "=" + std::to_string(counts[k]) + " ";
      REXLOG_INFO("[me3-gfx-scan] pass {} copies now: {}", pass, s);
    }
  }
#else
  (void)base;
#endif
}
}  // namespace

extern "C" void Me3GfxScanStart(uint8_t* base) {
  static std::atomic_flag started = ATOMIC_FLAG_INIT;
  if (!REXCVAR_GET(me3_gfx_scan) || started.test_and_set()) return;
  std::thread(Run, base).detach();
}
