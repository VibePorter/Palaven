// ME3 (2026-12-23): the check modes of our static world renderer (me3_static_base.cpp, me3_static_light.cpp): at a draw of the
// game's, its arguments, sampler table and device bytes against our model's.
#pragma once

#include <rex/logging.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "me3_static_engine.h"

namespace me3_static {

struct Checked {
  uint64_t checked = 0, wrong = 0, wrong_args = 0, wrong_table = 0;
  std::map<uint32_t, uint64_t> at;  // device offset (constants: the register) -> draws that differ
};

// True: the model was wrong and is the device's again. The model's index buffer is 0 afterwards.
inline bool CompareDraw(const char* tag, uint8_t* base, int kind, uint32_t link, uint32_t mesh, const renut::gpu::BatchDraw& call,
                        const Args& a, Checked& s) {
  S32(g.model, kIndices, a.index_buffer);
  ++s.checked;
  if (!call.plain || call.primitive != a.primitive || call.start_index != a.start || call.count != a.count) ++s.wrong_args;
  const uint8_t* real = base + g.device;
  static uint32_t told = 0;
  if (std::memcmp(base + g.samplers, g.sampler_table, g.sampler_bytes) != 0) {
    ++s.wrong_table;
    uint32_t i = 0;
    while (base[g.samplers + i] == g.sampler_table[i]) ++i;
    if (told < 40) {
      ++told;
      REXLOG_WARN("[{}] check: link {:08X} mesh {:08X} sampler {} word {}: the game {:08X}, ours {:08X}", tag, link, mesh, i / 12, i % 12 / 4,
                  L32(base, g.samplers + (i & ~3u)), L32(g.sampler_table, i & ~3u));
    }
    std::memcpy(g.sampler_table, base + g.samplers, g.sampler_bytes);
  }
  const bool wrong = !SameDevice(real);
  if (wrong) {
    ++s.wrong;
    uint32_t last = 0;
    for (int at = FirstDifference(real); at >= 0; at = FirstDifference(real, uint32_t(at) + 4)) {
      const uint32_t w = uint32_t(at), place = w >= kVs && w < kPsEnd ? w & ~15u : w;
      if (place != last) ++s.at[place];
      last = place;
      if (told < 40) {
        ++told;
        REXLOG_WARN("[{}] check: kind {} link {:08X} mesh {:08X} device +{:X}: the game {:08X}, ours {:08X}", tag, kind, link, mesh, w,
                    L32(real, w), L32(g.model, w));
      }
    }
    Resync(base);
  }
  S32(g.model, kIndices, 0);
  return wrong;
}

inline void ReportChecked(const char* tag, const char* name, const Checked& s) {
  std::vector<std::pair<uint64_t, uint32_t>> top;
  for (const auto& [where, n] : s.at) top.push_back({n, where});
  std::sort(top.rbegin(), top.rend());
  std::string at;
  for (size_t i = 0; i < top.size() && i < 24; ++i) {
    const uint32_t w = top[i].second;
    at += w >= kVs && w < kPsEnd ? fmt::format(" {}{}: {}", w < kPs ? "v" : "p", (w - (w < kPs ? kVs : kPs)) / 16, top[i].first)
                                 : fmt::format(" +{:X}: {}", w, top[i].first);
  }
  REXLOG_INFO("[{}] check, {}: {} draws compared, {} with other bytes, {} with other arguments, {} with another sampler table;{}", tag, name,
              s.checked, s.wrong, s.wrong_args, s.wrong_table, at);
}

}  // namespace me3_static
