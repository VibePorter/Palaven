// ME3 (2026-12-23): me3_static_helper's thread: our static lists' code compiled a second time, with a state of its own
// (me3_static_engine.h). It reads the game's memory, writes none of it but the textures' "in use" time, and runs none of its material code.
#define ME3_STATIC_HELPER 1

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <string>
#include <vector>

#include <fmt/format.h>

#include "me3_small_lights.h"
#include "me3_static_helper_job.h"
#include "me3_static_material.h"

REXCVAR_DECLARE(bool, me3_static_base_game_setups);
REXCVAR_DECLARE(bool, me3_static_light_game_setups);

namespace me3_static_job {

using namespace me3_static_helper;

namespace prepass {
#include "me3_static_prepass.inc"
struct Pass {
  using Link = prepass::Link;
  static constexpr bool kMaterials = false;
  static constexpr uint32_t LinkSize() { return 0x50; }
  static uint32_t ElementSize() { return 12; }
  static uint32_t MeshAt() { return 4; }
  static void Start(int) {}
  static bool Read(PPCContext&, uint8_t* base, uint32_t link, Link& k) { return prepass::Read(base, link, k) == kFine; }
  static bool ReadMesh(const uint8_t* base, const Link& k, uint32_t mesh, uint32_t) { return prepass::ReadMesh(base, k, mesh) == kFine; }
  static void Setup(uint8_t* base, Link& k) { prepass::Setup(base, k); }
  static void PutMesh(uint8_t* base, Link& k, uint32_t mesh, uint32_t) { prepass::PutMesh(base, k, mesh); }
};
}  // namespace prepass

namespace main_colour {
struct {
  int kind = 0;
  uint32_t blend = 0;
} c;
#include "me3_static_base.inc"
struct Pass {
  using Link = main_colour::Link;
  static constexpr bool kMaterials = true;
  static constexpr uint32_t LinkSize() { return 0x60; }
  static uint32_t ElementSize() { return 0x90; }
  static uint32_t MeshAt() { return 0x80; }
  static void Start(int kind) {
    c.kind = kind;
    c.blend = 0;
  }
  static bool Read(PPCContext& ctx, uint8_t* base, uint32_t link, Link& k) {
    k.streams = false;
    return ReadLink(ctx, base, link, k) == kFine && !g_in.unknown && ReadSetup(ctx, base, k) == kFine;
  }
  static bool ReadMesh(const uint8_t* base, const Link& k, uint32_t mesh, uint32_t element) {
    return main_colour::ReadMesh(base, k, mesh, element) == kFine;
  }
  static void Setup(uint8_t* base, Link& k) { main_colour::Setup(base, k); }
  static void PutMesh(uint8_t* base, Link& k, uint32_t mesh, uint32_t element) { main_colour::PutMesh(base, k, mesh, element); }
};
}  // namespace main_colour

namespace sun {
struct {
  int kind = 0;
} c;
#include "me3_static_light.inc"
struct Pass {
  using Link = sun::Link;
  static constexpr bool kMaterials = true;
  static constexpr uint32_t LinkSize() { return 0x60; }
  static uint32_t ElementSize() { return kElement[c.kind]; }
  static uint32_t MeshAt() { return kMeshAt[c.kind]; }
  static void Start(int kind) { c.kind = kind; }
  static bool Read(PPCContext& ctx, uint8_t* base, uint32_t link, Link& k) {
    return ReadLink(ctx, base, link, k) == kFine && !g_in.unknown && ReadSetup(ctx, base, k) == kFine;
  }
  static bool ReadMesh(const uint8_t* base, const Link&, uint32_t mesh, uint32_t) { return sun::ReadMesh(base, mesh) == kFine; }
  static void Setup(uint8_t* base, Link& k) { sun::Setup(base, k); }
  static void PutMesh(uint8_t* base, Link& k, uint32_t mesh, uint32_t element) { sun::PutMesh(base, k, mesh, element); }
};
}  // namespace sun

template <typename Link>
struct Item {
  Link k;
  uint32_t count = 0;
};
struct Kept {
  std::vector<Item<prepass::Link>> prepass;
  std::vector<Item<main_colour::Link>> main_colour;
  std::vector<Item<sun::Link>> sun;
  std::vector<Mesh> meshes;  // the items' in order
};
Kept* NewKept() { return new Kept; }

namespace {

void Start(const Snapshot& s, Job& job) {
  g.device = s.device_at;
  g.view = s.view_at;
  g.samplers = job.which == me3_static::kPrepassList ? 0 : s.samplers_at;
  g.sampler_bytes = g.samplers ? s.sampler_bytes : 0;
  g_in.view = s.view;
  g_in.late = job.late;
  g_in.stamps = &job.stamps;
  g_in.unknown = false;
}

template <typename Pass>
void ReadList(PPCContext& ctx, uint8_t* base, Job& job, std::vector<Item<typename Pass::Link>>& items) {
  Pass::Start(job.kind);
  items.clear();
  const uint32_t order = L32(base, job.list), count = L32(base, job.list + 4), links = L32(base, job.list + 0xC);
  const uint32_t words = L32(base, job.visible + 0x10) ? L32(base, job.visible + 0x10) : job.visible;
  const uint32_t size = Pass::ElementSize(), mesh_at = Pass::MeshAt();
  const float cam[3] = {LF(g_in.view, 0x2F0), LF(g_in.view, 0x2F4), LF(g_in.view, 0x2F8)};
  std::vector<Mesh>& meshes = job.kept->meshes;
  meshes.clear();
  for (uint32_t i = 0; int32_t(i) < int32_t(count); ++i) {
    const uint32_t index = L32(base, order + 4 * i), link = links + index * Pass::LinkSize();
    const uint32_t compact = L32(base, link), n = L32(base, link + 4), elements = L32(base, link + 0xC);
    bool open = false, ours = false, left = false;
    for (uint32_t e = 0; int32_t(e) < int32_t(n); ++e) {
      if (!(L32(base, words + 4 * L32(base, compact + 8 * e)) & L32(base, compact + 8 * e + 4))) continue;
      const uint32_t element = elements + size * e, mesh = L32(base, element + mesh_at);
      if (job.cut) {
        ++job.visible_meshes;
        if (me3::SmallForLight(base, L32(base, mesh + 0xE8), cam, job.factor, job.max_radius)) {
          ++job.small;
          continue;
        }
      }
      if (!open) {
        open = true;
        job.opened.push_back(index);
        items.emplace_back();
        g_in.unknown = false;
        ours = (!Pass::kMaterials || (index < job.evaluated.size() && job.evaluated[index])) && Pass::Read(ctx, base, link, items.back().k) &&
               !g_in.unknown;
      }
      if (ours && Pass::ReadMesh(base, items.back().k, mesh, element)) {
        if (!job.draws++) {
          const Args a = DrawArgs(base, mesh);
          job.first = {a.index_buffer, a.primitive, a.start, a.count, 0};
        }
        ++items.back().count;
        meshes.push_back({mesh, element});
        continue;
      }
      if (!left) {
        left = true;
        // The second pass is a property of the whole link: one that is ours has none.
        job.left.push_back({link, uint32_t(job.left_meshes.size()), 0, (L32(base, link + 0x24) & 0x20000000u) != 0});
      }
      ++job.left.back().count;
      job.left_meshes.push_back({mesh, element});
    }
    if (open && !items.back().count) items.pop_back();
  }
}

template <typename Pass>
void FillList(uint8_t* base, Job& job, std::vector<Item<typename Pass::Link>>& items) {
  Pass::Start(job.kind);
  const Mesh* m = job.kept->meshes.data();
  for (auto& item : items) {
    Pass::Setup(base, item.k);
    for (uint32_t i = 0; i < item.count; ++i, ++m) {
      Pass::PutMesh(base, item.k, m->mesh, m->element);
      QueueArgs(base, DrawArgs(base, m->mesh));
    }
  }
}

}  // namespace

void ReadJob(PPCContext& ctx, uint8_t* base, const Snapshot& snapshot, Job& job) {
  Start(snapshot, job);
  Kept& kept = *job.kept;
  if (job.which == me3_static::kPrepassList) ReadList<prepass::Pass>(ctx, base, job, kept.prepass);
  else if (job.which == me3_static::kMainList) ReadList<main_colour::Pass>(ctx, base, job, kept.main_colour);
  else ReadList<sun::Pass>(ctx, base, job, kept.sun);
}

void FillJob(uint8_t* base, const Snapshot& snapshot, Job& job) {
  Start(snapshot, job);
  std::memcpy(g.model + kFrom, snapshot.device + kFrom, kTo - kFrom);
  job.bits.To(g.model);
  S32(g.model, kIndices, 0);
  if (g.sampler_bytes) std::memcpy(g.sampler_table, snapshot.samplers, g.sampler_bytes);
  g.samplers_changed = false;
  g.vs = g.ps = 0;
  std::memset(g.chunks, 0, sizeof g.chunks);
  g.out = job.out;
  Begin(base);
  Kept& kept = *job.kept;
  if (job.which == me3_static::kPrepassList) FillList<prepass::Pass>(base, job, kept.prepass);
  else if (job.which == me3_static::kMainList) FillList<main_colour::Pass>(base, job, kept.main_colour);
  else FillList<sun::Pass>(base, job, kept.sun);
  g.out = nullptr;
}

}  // namespace me3_static_job
