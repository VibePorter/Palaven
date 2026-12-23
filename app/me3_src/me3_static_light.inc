// ME3 (2026-12-23): what the sunlight's static lists send, link by link and mesh by mesh (me3_static_light.cpp has the notes).
// Included inside a namespace, once for UE3's render thread and once for the helper (me3_static_helper.cpp), after a 'c' with 'kind'.
constexpr uint32_t kElement[4] = {0xC, 0x18, 0x24, 0xC}, kMeshAt[4] = {4, 0x10, 0x1C, 4};
constexpr uint32_t kMaskSampler = 0x83B1C75Cu, kMaskSamplerReady = 0x83B1C758u;  // sub_824F8C60's static
constexpr uint32_t kWhiteTexture = 0x83B16330u;                                    // [it] + 0x14
constexpr uint32_t kFadeWanted[2] = {0x83B11DE0u, 0x83B11D98u};
constexpr uint32_t kFadeOfDirectional = 0x82528978u;  // the light's virtual +0x44: reads the light only
constexpr uint32_t kPsBools = 0x2790;

enum Reason {
  // the link's meshes
  kTwoPass, kNotReady, kDrawPolicy, kSetMesh, kVirtual, kFade, kShader, kLiteral,
  // its setup only
  kShared, kTimeScale, kScene, kLight, kMask, kShadowMap, kStream, kSamplerTable,
  // a mesh
  kUserData, kScissor, kNoIndices, kNoElement,
  kReasons
};
constexpr const char* kReasonName[kReasons] = {
    "two passes", "shader not ready", "DrawMesh", "SetMesh", "virtual parameters", "LOD fade", "no shader", "shader literals",
    "factory parameters", "time scale", "scene textures", "light fade", "shadow mask", "shadow map", "stream", "sampler table",
    "user data", "scissor", "no indices", "no element"};
constexpr const char* kKindName[4] = {"no shadow map", "texture shadow maps", "texture shadow maps 2", "vertex shadow maps"};

struct Link {
  uint32_t link = 0, policy = 0, s = 0, p = 0, vf = 0, factory = 0, set_mesh = 0, shared = 0, proxy = 0, light = 0;
  uint32_t vertex = 0, pixel = 0;  // the material's parameters in S and P
  uint32_t mask = 0;
  float bias = 0.0f;
  bool opacity = false, has_mask = false, fade = false;
  uint32_t mask_sampler = 0, mask_texture = 0, shadow_map = 0, time_scale = 0;
  uint8_t fade_value[16] = {};
  Shaders shaders;
};

void Tell(int reason, const Link& k, uint32_t a, uint32_t b) {
  static uint32_t told[kReasons] = {};
  if (told[reason]++ >= 5) return;
  REXLOG_INFO("[static-light] left to the game, {} ({}): {:08X} {:08X}; link {:08X}, shaders {:08X} {:08X}, factory {:08X}", kReasonName[reason],
              kKindName[c.kind], a, b, k.link, k.s, k.p, k.factory);
}

// ---- a link ----
// What its meshes need; kFine: 'k' says all. Writes nothing.
int ReadLink(PPCContext& ctx, uint8_t* base, uint32_t link, Link& k) {
  const bool textured = c.kind == 1 || c.kind == 2;
  const uint32_t policy = link + 0x18;
  k.link = link;
  k.policy = policy;
  k.vf = L32(base, policy + 4);
  k.proxy = L32(base, policy + 8);
  k.mask = L32(base, policy + 0xC);
  k.bias = LF(base, policy + 0x10);
  k.light = L32(base, policy + 0x14);
  k.has_mask = L32(base, policy + 0x18) != 0;
  k.s = L32(base, policy + 0x1C);
  k.p = L32(base, policy + 0x20);
  k.factory = 0;
  const auto refuse = [&](int reason, uint32_t a, uint32_t b) {
    Tell(reason, k, a, b);
    return reason;
  };
  if (k.mask & 0x20000000u) return kTwoPass;
  if (!k.s || !k.p || !k.vf || !(L32(base, k.s + 0x10) >> 31) || !(L32(base, k.p + 0x10) >> 31)) return refuse(kNotReady, k.s, k.p);
  if (const uint32_t draw = L32(base, L32(base, policy)); draw != 0x829C5C10u) return refuse(kDrawPolicy, draw, 0);
  k.factory = L32(base, k.s + (textured ? 0x60 : 0x5C));
  if (!k.factory) return refuse(kSetMesh, 0, 0);
  k.shared = L32(base, L32(base, k.factory) + 0xC);
  k.set_mesh = L32(base, L32(base, k.factory) + 0x10);
  if (!KnownSetMesh(k.set_mesh)) return refuse(kSetMesh, k.shared, k.set_mesh);
  k.vertex = k.s + (textured ? 0x68 : 0x64);
  k.pixel = k.p + (c.kind == 2 ? 0x70 : c.kind == 1 ? 0x6C : 0x68);
  if (const uint32_t at = VirtualParameters(base, k.vertex, k.pixel)) return refuse(kVirtual, at, 0);
  if (L16(base, k.pixel + 0x8A)) return refuse(kFade, k.pixel, 0);
  if (const int bad = ReadShaders(base, link + 0x40, k.shaders)) return refuse(bad == 1 ? kShader : kLiteral, k.shaders.vs, k.shaders.ps);
  k.opacity = L16(base, k.pixel + 0x76) && Virtual(ctx, base, Material(ctx, base, k.proxy), 0x90) != 0;
  return kFine;
}

// Whether Setup knows all of the link's setup.
int ReadSetup(PPCContext& ctx, uint8_t* base, Link& k) {
  const auto refuse = [&](int reason, uint32_t a, uint32_t b) {
    Tell(reason, k, a, b);
    return reason;
  };
  static const bool game_setups = REXCVAR_GET(me3_static_light_game_setups);
  if (!g.samplers || game_setups) return refuse(kSamplerTable, 0, 0);
  if (!KnownShared(k.shared)) return refuse(kShared, k.shared, k.set_mesh);
  if (L16(base, k.pixel + 0x5E) || L16(base, k.pixel + 0x62)) return refuse(kScene, L32(base, k.pixel + 0x5C), L32(base, k.pixel + 0x60));
  if (const uint32_t query = ReadTimeScale(ctx, base, k.pixel, k.proxy, k.time_scale)) return refuse(kTimeScale, query, 0);
  if (!k.light) return refuse(kLight, 0, 0);
  k.fade = false;
  if ((L32(base, L32(View(base), 0) + 0x14) & 0x20u) && L32(base, kFadeWanted[0]) && L32(base, kFadeWanted[1])) {
    const uint32_t query = L32(base, L32(base, k.light) + 0x44);
    if (query != kFadeOfDirectional) return refuse(kLight, k.light, query);
    const uint32_t out = ctx.r1.u32 + 0x90;
    k.fade = Call(ctx, base, query, k.light, out) != 0;
    std::memcpy(k.fade_value, base + out, 8);
    std::memcpy(k.fade_value + 8, base + kFloats + 0x68, 4);
    std::memcpy(k.fade_value + 12, base + kFloats + 0x68, 4);
  }
  k.mask_texture = 0;
  if (L16(base, k.pixel + 0x9A)) {
    if (Late(base, 2) && k.has_mask) k.mask_texture = Late(base, 3);  // the scene's shadow mask
    else if (const uint32_t white = L32(base, kWhiteTexture)) k.mask_texture = L32(base, white + 0x14);
    k.mask_sampler = L32(base, kMaskSamplerReady) & 1 ? L32(base, kMaskSampler + 0x14) : 0;
    if (!k.mask_texture || !k.mask_sampler) return refuse(kMask, k.mask_texture, k.mask_sampler);
  }
  k.shadow_map = 0;
  if (c.kind == 3) {
    const uint32_t buffer = L32(base, k.policy + 0x24), rhi = buffer ? L32(base, buffer + 0x14) : 0;
    k.shadow_map = rhi ? L32(base, rhi + 8) : 0;
    if (!k.shadow_map || L32(base, k.vf + 0xD4) > 15) return refuse(kShadowMap, buffer, L32(base, k.vf + 0xD4));
  } else if (c.kind && !(k.mask & 0x10000000u) && L16(base, k.p + 0x6A)) {
    const uint32_t object = L32(base, k.policy + 0x24);
    k.shadow_map = object ? L32(base, object + 0x3C) : 0;
    if (!k.shadow_map || !L32(base, k.shadow_map + 0x14) || !L32(base, k.shadow_map + 0x18)) return refuse(kShadowMap, object, k.shadow_map);
  }
  if (!StreamsFine(base, k.vf)) return refuse(kStream, k.vf, L32(base, k.vf + 0xD4));
  return kFine;
}

// sub_825CC958: a pixel shader boolean, parameter {u16 first byte, u16 bytes}, one register for 16 bytes.
void PutBool(const uint8_t* base, uint32_t param, bool value) {
  if (!L16(base, param + 2)) return;
  const uint32_t i = L16(base, param) >> 4, at = kPsBools + 4 * (i >> 5), bit = 1u << (i & 31);
  Put32(at, (L32(g.model, at) & ~bit) | (value ? bit : 0));
}

// What the link's setup leaves in the device.
void Setup(uint8_t* base, const Link& k) {
  uint8_t v[16];
  const bool shadowed = L32(base, k.policy + 0x18) & 1;
  PutPixelMaterial(base, k.pixel, k.proxy, k.time_scale);
  PutBool(base, k.pixel + 0x9C, shadowed);
  if (k.mask_texture) PutTexture(base, L16(base, k.pixel + 0x98), k.mask_sampler, k.mask_texture, 0.0f);
  const uint32_t light = k.p + 0x58;
  PutConstant(base, true, light, base + k.light + 0xD0, 16);
  PutBool(base, light + 4, shadowed);
  PutBool(base, light + 8, k.fade);
  if (k.fade) PutConstant(base, true, light + 0xC, k.fade_value, 16);
  PutStreams(base, k.vf);
  if (c.kind == 3) {
    PutStream(base, L32(base, k.vf + 0xD4), k.shadow_map, 4);
  } else if (k.shadow_map) {
    Stamp(base, k.shadow_map);
    PutTexture(base, L16(base, k.p + 0x68), L32(base, k.shadow_map + 0x18), L32(base, k.shadow_map + 0x14), 0.0f);
  }
  PutShared(base, k.shared, k.factory, k.vf);
  PutVertexMaterial(base, k.vertex, k.proxy);
  for (uint32_t i = 0; i < 3; ++i) SF(v + 4 * i, -LF(base, k.light + 0x48 + 0x10 * i));
  std::memcpy(v + 12, base + kFloats + 0x68, 4);
  PutConstant(base, false, k.s + 0x58, v, 16);
  PutShaders(base, k.shaders);
}

// ---- a mesh ----
int ReadMesh(const uint8_t* base, uint32_t mesh) {
  const uint32_t flags = L32(base, mesh + 0xD0);
  if (flags & 0x80000000u) return kUserData;
  if (flags & 0x00020000u) return kScissor;
  return Drawable(base, mesh) ? kFine : kNoIndices;
}

void PutMesh(const uint8_t* base, const Link& k, uint32_t mesh, uint32_t element) {
  const uint32_t primitive = L32(base, mesh + 0xE8);
  if (c.kind == 1 || c.kind == 2) {  // where the mesh is in the shadow map
    uint8_t v[16];
    std::memcpy(v, base + element, 8);
    std::memcpy(v + 8, base + element + 0xC, 4);
    std::memcpy(v + 12, base + element + 8, 4);
    PutConstant(base, false, k.s + 0x5C, v, 16);
    if (c.kind == 2) PutConstant(base, true, k.p + 0x6C, base + element + 0x10, 12);
  }
  PutPixelMesh(base, k.pixel, primitive, mesh, k.opacity);
  PutFactoryMesh(base, k.set_mesh, k.factory, mesh);
  if (primitive) PutPrimitive(base, false, k.vertex, primitive, mesh);
  PutRaster(base, k.mask, k.bias, mesh);
  PutShaderBlocks(base, k.shaders);
}
