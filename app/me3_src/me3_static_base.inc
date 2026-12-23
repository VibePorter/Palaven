// ME3 (2026-12-23): what the main colour pass's static lists send, link by link and mesh by mesh (me3_static_base.cpp has the notes).
// Included inside a namespace, once for UE3's render thread and once for the helper (me3_static_helper.cpp), after a 'c' with 'kind' and
// 'blend'.
constexpr uint32_t kOpaqueState = 0x83B1C874u, kOpaqueReady = 0x83B1C870u;      // sub_82535320's static
constexpr uint32_t kBlend5State = 0x83B1C928u, kBlend5Ready = 0x83B1C924u;      // sub_825C6B08's
constexpr uint32_t kDefaultLight = 0x839BCB14u;

enum Reason {
  // the link's meshes
  kTwoPass, kNotReady, kDrawPolicy, kSetMesh, kVirtual, kFade, kShader, kLiteral, kMeshStream,
  // its setup only
  kShared, kHeight, kTimeScale, kScene, kBlend, kStream, kSamplerTable,
  // a mesh
  kUserData, kScissor, kNoIndices, kNoLightMap,
  kReasons
};
constexpr const char* kReasonName[kReasons] = {
    "two passes", "shader not ready", "DrawMesh", "SetMesh", "virtual parameters", "LOD fade", "no shader", "shader literals",
    "light map stream", "factory parameters", "8252AAE0", "time scale", "scene textures", "blend state", "stream",
    "sampler table", "user data", "scissor", "no indices", "no light map"};
constexpr const char* kKindName[3] = {"vertex light maps", "texture light maps", "texture light maps 2"};

struct Link {
  uint32_t link = 0, policy = 0, s = 0, p = 0, vf = 0, factory = 0, set_mesh = 0, shared = 0, proxy = 0;
  uint32_t mesh_ps = 0, light = 0, sh_ps = 0, flag = 0;
  uint32_t mask = 0, blend = 0;  // blend: the RHI state
  float bias = 0.0f;
  bool sh = false, fog = false, opacity = false, streams = false;
  uint32_t time_scale = 0;  // bytes
  Shaders shaders;
};

void Tell(const uint8_t* base, int reason, const Link& k, uint32_t a, uint32_t b) {
  static uint32_t told[kReasons] = {};
  if (told[reason]++ >= 5) return;
  REXLOG_INFO("[static-base] left to the game, {} ({}): {:08X} {:08X}; link {:08X}, shaders {:08X} {:08X}, factory {:08X}", kReasonName[reason],
              kKindName[c.kind], a, b, k.link, k.s, k.p, k.factory);
}

// ---- a link ----
// What its meshes need; kFine: 'k' says all. Writes nothing.
int ReadLink(PPCContext& ctx, uint8_t* base, uint32_t link, Link& k) {
  const int kind = c.kind;
  const uint32_t policy = link + 0x18;
  k.link = link;
  k.policy = policy;
  k.mask = L32(base, policy + 0xC);
  k.bias = LF(base, policy + 0x10);
  k.vf = L32(base, policy + 4);
  k.proxy = L32(base, policy + 8);
  k.s = L32(base, policy + 0x14);
  k.p = L32(base, policy + 0x18);
  k.sh = L32(base, policy + 0x24) >> 31;
  k.factory = 0;
  const auto refuse = [&](int reason, uint32_t a, uint32_t b) {
    Tell(base, reason, k, a, b);
    return reason;
  };
  if (k.mask & 0x20000000u) return kTwoPass;
  if (!k.s || !k.p || !k.vf || !(L32(base, k.s + 0x10) >> 31) || !(L32(base, k.p + 0x10) >> 31)) return refuse(kNotReady, k.s, k.p);
  if (const uint32_t draw = L32(base, L32(base, policy)); draw != 0x829C5C10u) return refuse(kDrawPolicy, draw, 0);
  k.factory = L32(base, k.s + 0x5C);
  if (!k.factory) return refuse(kSetMesh, 0, 0);
  k.shared = L32(base, L32(base, k.factory) + 0xC);
  k.set_mesh = L32(base, L32(base, k.factory) + 0x10);
  if (!KnownSetMesh(k.set_mesh))
    return refuse(kSetMesh, k.shared, k.set_mesh);
  k.mesh_ps = k.p + (kind == 2 ? 0x64 : kind ? 0x60 : 0x58);
  k.light = kind && !(k.mask & 0x10000000u) ? k.p + 0x58 : 0;
  k.sh_ps = k.p + (kind == 2 ? 0x100 : kind ? 0xFC : 0xF4);
  k.flag = k.p + (kind == 2 ? 0x108 : kind ? 0x104 : 0xFC);
  if (const uint32_t at = VirtualParameters(base, k.s + 0x64, k.mesh_ps)) return refuse(kVirtual, at, 0);
  if (L16(base, k.mesh_ps + 0x8A)) return refuse(kFade, k.mesh_ps, 0);
  if (!kind && (L32(base, k.vf + 0xD4) > 15 || L32(base, k.vf + 0x1C4) > 1))
    return refuse(kMeshStream, L32(base, k.vf + 0xD4), L32(base, k.vf + 0x1C4));
  if (const int bad = ReadShaders(base, link + 0x40, k.shaders)) return refuse(bad == 1 ? kShader : kLiteral, k.shaders.vs, k.shaders.ps);
  k.opacity = L16(base, k.mesh_ps + 0x76) && Virtual(ctx, base, Material(ctx, base, k.proxy), 0x90) != 0;
  return kFine;
}

// Whether Setup knows all of the link's setup.
int ReadSetup(PPCContext& ctx, uint8_t* base, Link& k) {
  const auto refuse = [&](int reason, uint32_t a, uint32_t b) {
    Tell(base, reason, k, a, b);
    return reason;
  };
  static const bool game_setups = REXCVAR_GET(me3_static_base_game_setups);
  if (!g.samplers || game_setups) return refuse(kSamplerTable, 0, 0);
  if (!KnownShared(k.shared)) return refuse(kShared, k.shared, k.set_mesh);
  if (L16(base, k.s + 0xB0) && L16(base, k.s + 0xB4)) {
    const uint32_t state = L32(View(base), 0x1C);
    if (state && (L32(base, state + 0xC8) & 0x08000000u)) return refuse(kHeight, state, 0);
  }
  k.fog = false;
  for (uint32_t i = 0; i < 6; ++i) k.fog |= L16(base, k.s + 0x96 + 4 * i) != 0;
  if (k.fog) {
    const uint32_t material = Material(ctx, base, k.proxy);
    k.fog = !Virtual(ctx, base, material, 0x54) && Virtual(ctx, base, material, 0x30);
  }
  if (L16(base, k.mesh_ps + 0x5E) || L16(base, k.mesh_ps + 0x62)) return refuse(kScene, L32(base, k.mesh_ps + 0x5C), L32(base, k.mesh_ps + 0x60));
  if (const uint32_t query = ReadTimeScale(ctx, base, k.mesh_ps, k.proxy, k.time_scale)) return refuse(kTimeScale, query, 0);
  uint32_t blend = L32(base, k.policy + 0x20);
  if (blend != 0 && blend != 1 && blend != 5 && Virtual(ctx, base, Material(ctx, base, k.proxy), 0x34)) blend = 0;
  if (blend >= 2 && blend <= 6 && blend != 5) return refuse(kBlend, blend, 0);
  if (!(L32(base, blend == 5 ? kBlend5Ready : kOpaqueReady) & 1)) return refuse(kBlend, blend, 1);
  k.blend = L32(base, (blend == 5 ? kBlend5State : kOpaqueState) + 0x14);
  if (!k.blend) return refuse(kBlend, blend, 2);
  if (!StreamsFine(base, k.vf)) return refuse(kStream, k.vf, L32(base, k.vf + 0xD4));
  return kFine;
}

// sub_82B64AB0 (r3 the state) with sub_82E84AC8, sub_82E85CF0, sub_82E84E58, sub_82E87870.
void PutBlend(const uint8_t* base, uint32_t state) {
  if (c.blend == state) return;
  c.blend = state;
  const uint32_t on = L32(base, state + 4), separate = L32(base, state + 0x14);
  const auto same_alpha = [](uint32_t v) {  // the colour's factors for the alpha
    const uint32_t both = (v & 0x1010u) | (std::rotl(v, 4) & Bits(12, 27));
    return (std::rotl(both, 12) & 0xFFFF0000u & ~(Bits(11, 11) | Bits(3, 3))) | (v & 0xFFFFu);
  };
  uint32_t mode = Insert(L32(g.model, 0x2FE4), on, 31, 0, 0);
  mode = Insert(mode, separate, 30, 1, 1);
  uint32_t factors = L32(g.model, 0x2FE0);
  if (!separate) factors = same_alpha(factors);
  if (!(mode >> 31)) factors = 0x00010001u;
  Put32(0x2FE4, mode);
  for (const uint32_t at : {0x2958u, 0x295Cu, 0x2960u}) Put32(at, factors);
  Put32(0x3060, on);
  if (L32(g.model, 0x31F8)) {  // the render target's format: the high precision form while blending
    const uint32_t info = L32(g.model, 0x2884), format = info >> 16 & 15;
    if ((format == 2 || format == 3 || format == 10 || format == 12) && ((info >> 19 & 1) ^ on)) {
      const uint32_t high = on - 1, v = (((format + 3) << 17) & (~high << 16)) | ((((format >> 1) - 3) & high) << 16);
      Put32(0x2884, (info & ~Bits(12, 15)) | (v & Bits(12, 15)));
    }
  }
  uint32_t control = Insert(L32(g.model, 0x293C), L32(base, state + 0x24), 3, 28, 28);
  control = (control & ~7u) | (L32(base, state + 0x28) & 7u);
  Put32(0x293C, control);
  uint8_t reference[4];
  SF(reference, float(double(L32(base, state + 0x2C))) * LF(base, kFloats + 0xE0));
  Put(0x2904, reference, 4);
  const uint32_t alpha = Insert(L32(base, state + 0x18), L32(base, state + 0x20), 3, 0, 28);
  const uint32_t factor = Insert(L32(base, state + 0x1C), alpha, 5, 0, 26) << 8 | base[state + 0x13];
  Put32(0x2938, Insert(L32(base, state + 0xC), Insert(L32(base, state + 8), factor, 3, 0, 28), 5, 0, 26));
}

// What the link's setup leaves in the device.
void Setup(uint8_t* base, const Link& k) {
  const uint8_t* const view = View(base);
  const uint32_t s = k.s, m = k.mesh_ps;
  PutShared(base, k.shared, k.factory, k.vf);
  PutVertexMaterial(base, s + 0x64, k.proxy);
  if (k.fog) {
    PutConstant(base, false, s + 0x9C, view + 0xE20, 16);
    PutConstant(base, false, s + 0xA0, view + 0xE30, 16);
    PutConstant(base, false, s + 0xA4, view + 0xE60, 64);
    PutConstant(base, false, s + 0x94, view + 0xE40, 16);
    PutConstant(base, false, s + 0x98, view + 0xE50, 16);
    PutConstant(base, false, s + 0xA8, view + 0xEA0, 16);
  }
  PutPixelMaterial(base, m, k.proxy, k.time_scale);
  if (const uint32_t unlit = m + 0x98; L16(base, unlit + 2)) {
    uint8_t v[16];
    const bool lit = !(L32(base, L32(view, 0) + 0x14) & 0x1000u);
    for (uint32_t i = 0; i < 4; ++i) SF(v + 4 * i, lit == (i < 3) ? 1.0f : 0.0f);
    PutConstant(base, true, unlit, v, 16);
  }
  PutBlend(base, k.blend);
  if (c.kind) PutStreams(base, k.vf);
  PutShaders(base, k.shaders);
}

// ---- a mesh ----
inline uint32_t LightMapBuffer(const uint8_t* base, uint32_t element) {  // the D3D vertex buffer, 0: none
  const uint32_t buffer = L32(base, element + 0x58), rhi = buffer ? L32(base, buffer + 0x14) : 0;
  return rhi ? L32(base, rhi + 8) : 0;
}
int ReadMesh(const uint8_t* base, const Link& k, uint32_t mesh, uint32_t element) {
  const uint32_t flags = L32(base, mesh + 0xD0);
  if (flags & 0x80000000u) return kUserData;
  if (flags & 0x00020000u) return kScissor;
  if (!Drawable(base, mesh)) return kNoIndices;
  if (!c.kind ? !LightMapBuffer(base, element) || !StreamsFine(base, k.vf) : c.kind == 2 && k.light && !L32(base, element + 0x4C)) return kNoLightMap;
  return kFine;
}

void PutMesh(uint8_t* base, Link& k, uint32_t mesh, uint32_t element) {
  const uint32_t primitive = L32(base, mesh + 0xE8), m = k.mesh_ps;
  uint8_t v[16];
  PutFactoryMesh(base, k.set_mesh, k.factory, mesh);
  if (primitive) PutPrimitive(base, false, k.s + 0x64, primitive, mesh);
  const uint32_t vectors = (L32(base, element + 0x4C) ? L32(base, element + 0x48) : 2) * 16;
  if (!c.kind) {
    if (!k.streams) {
      k.streams = true;
      PutStreams(base, k.vf);
    }
    PutStream(base, L32(base, k.vf + 0xD4), LightMapBuffer(base, element), base[k.vf + 0x1B9]);
    PutConstant(base, false, k.s + 0x58, base + element, vectors);
  } else {
    if (k.light) {
      if (L16(base, k.light + 2))
        for (uint32_t i = 0; i < 2; ++i) {
          const uint32_t texture = L32(base, L32(base, element + 0x40 + 4 * i) + 0x3C);
          Stamp(base, texture);
          PutTexture(base, L16(base, k.light) + i, L32(base, texture + 0x18), L32(base, texture + 0x14), 0.0f);
        }
      if (c.kind == 2) PutConstant(base, true, k.light + 8, base + element + 0x20, vectors);
      PutConstant(base, true, k.light + 4, base + element, vectors);
    }
    std::memcpy(v, base + element + 0x5C, 8);
    std::memcpy(v + 8, base + element + 0x68, 4);
    std::memcpy(v + 12, base + element + 0x64, 4);
    PutConstant(base, false, k.s + 0x58, v, 16);
  }
  PutPixelMesh(base, m, primitive, mesh, k.opacity);
  if (k.sh) {
    PutConstant(base, true, k.sh_ps, base + (primitive ? primitive + 0x84 : kDefaultLight), 16);
    PutConstant(base, true, k.sh_ps + 4, base + (primitive ? primitive + 0x94 : kDefaultLight), 16);
  }
  if (L16(base, k.flag + 2)) {
    SF(v, primitive && (L32(base, primitive + 0x30) & 0x800u) ? 1.0f : 0.0f);
    PutConstant(base, true, k.flag, v, 4);
  }
  PutRaster(base, k.mask, k.bias, mesh);
  PutShaderBlocks(base, k.shaders);
}
