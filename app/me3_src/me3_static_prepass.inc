// ME3 (2026-12-23): what the depth prepass's static list sends, link by link and mesh by mesh (me3_static_prepass.cpp has the notes).
// Included inside a namespace, once for UE3's render thread and once for the helper (me3_static_helper.cpp).
enum Reason {
  kTwoPass, kNotReady, kShared, kMaterial, kSetMesh, kDrawMesh, kStream, kShader, kLiteral, kUserData, kScissor, kPrimitive, kNoIndices,
  kReasons
};
constexpr const char* kReasonName[kReasons] = {"two passes", "shader not ready", "factory parameters", "material parameters", "SetMesh",
                                               "DrawMesh", "stream", "no shader", "shader literals", "user data", "scissor",
                                               "primitive parameters", "no indices"};
// ---- a link: sub_829C5088 ----
struct Link {
  uint32_t link = 0, policy = 0, world = 0;  // world: the matrix's device offset
  uint32_t mask = 0;                               // policy + 0xC
  float bias = 0.0f;
  bool primitive = false;  // the shader takes values of the primitive
  Shaders shaders;
};

void Tell(const uint8_t* base, int reason, uint32_t shader, uint32_t factory, uint32_t a, uint32_t b) {
  static uint32_t told[kReasons] = {};
  if (told[reason]++ >= 6) return;
  std::string f, s;
  for (uint32_t i = 0; factory && i < 0x20; i += 4) f += fmt::format(" {:08X}", L32(base, factory + i));
  for (uint32_t i = 0; shader && i < 0x40; i += 4) s += fmt::format(" {:08X}", L32(base, shader + 0x60 + i));
  REXLOG_INFO("[static-prepass] left to the game, {}: {:08X} {:08X}; factory{}; shader parameters{}", kReasonName[reason], a, b, f, s);
}

// Reads the link; kFine: 'k' says all it needs. Writes nothing.
int Read(const uint8_t* base, uint32_t link, Link& k) {
  const uint32_t policy = link + 0x18, shader = L32(base, policy + 0x14), bound = link + 0x30;
  k.link = link;
  k.policy = policy;
  k.mask = L32(base, policy + 0xC);
  k.bias = LF(base, policy + 0x10);
  if (L32(base, link + 0x24) & 0x20000000u) return kTwoPass;
  if (!shader || !(L32(base, shader + 0x10) & 0x80000000u)) return kNotReady;
  const uint32_t factory = L32(base, shader + 0x58);
  if (!factory) return kShared;
  const uint32_t table = L32(base, factory), shared = L32(base, table + 0xC), set_mesh = L32(base, table + 0x10);
  const uint32_t draw = L32(base, L32(base, policy));
  const auto refuse = [&](int reason, uint32_t a, uint32_t b) {
    Tell(base, reason, shader, factory, a, b);
    return reason;
  };
  if (draw != 0x829C5C10u) return refuse(kDrawMesh, draw, 0);
  if (shared != 0x82BC9D08u) return refuse(kShared, shared, set_mesh);  // an empty function
  if (set_mesh != 0x82B004A8u || L16(base, factory + 0xA)) return refuse(kSetMesh, shared, set_mesh);
  if (L16(base, factory + 6) != 0x40 || (L16(base, factory + 4) & 15) || L16(base, factory + 4) > 0xFC0) return refuse(kSetMesh, shared, set_mesh);
  k.world = kVs + L16(base, factory + 4);
  const uint32_t view_bytes = L16(base, shader + 0x62);
  if ((view_bytes && (view_bytes != 0x10 || (L16(base, shader + 0x60) & 15) || L16(base, shader + 0x60) > 0xFF0)) || L32(base, shader + 0x7C) ||
      L32(base, shader + 0x88))
    return refuse(kMaterial, view_bytes, 0);
  k.primitive = L16(base, shader + 0x66) || L16(base, shader + 0x6A) || L16(base, shader + 0x6E) || L16(base, shader + 0x72) ||
                L16(base, shader + 0x76);
  const uint32_t streams = L32(base, policy + 4), count = L32(base, streams + 0x198);
  if (count > 16 || L32(base, streams + 0x1C4) > 1) return refuse(kStream, count, L32(base, streams + 0x1C4));
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t buffer = L32(base, streams + 0xD8 + 12 * i), rhi = buffer ? L32(base, buffer + 0x14) : 0;
    if (!rhi || !L32(base, rhi + 8)) return refuse(kStream, buffer, rhi);
  }
  if (const int bad = ReadShaders(base, bound, k.shaders)) return refuse(bad == 1 ? kShader : kLiteral, k.shaders.vs, k.shaders.ps);
  return kFine;
}

// What sub_829C5088 leaves in the device.
void Setup(uint8_t* base, const Link& k) {
  const uint32_t shader = L32(base, k.policy + 0x14);
  if (L16(base, shader + 0x62)) Put(kVs + L16(base, shader + 0x60), View(base) + 0x2F0, 16);
  const uint32_t streams = L32(base, k.policy + 4), count = L32(base, streams + 0x198);
  for (uint32_t i = 0; i < count; ++i)
    PutStream(base, i, L32(base, L32(base, L32(base, streams + 0xD8 + 12 * i) + 0x14) + 8), L32(base, streams + 0xDC + 12 * i));
  PutShaders(base, k.shaders);
}

// ---- a mesh ----
int ReadMesh(const uint8_t* base, const Link& k, uint32_t mesh) {
  const uint32_t flags = L32(base, mesh + 0xD0);
  if (flags & 0x80000000u) return kUserData;
  if (flags & 0x00020000u) return kScissor;
  if (k.primitive && L32(base, mesh + 0xE8)) return kPrimitive;
  return Drawable(base, mesh) ? kFine : kNoIndices;
}
void PutMesh(const uint8_t* base, const Link& k, uint32_t mesh) {
  uint8_t world[64];
  WorldMatrix(base, mesh, world);
  Put(k.world, world, 64);
  PutRaster(base, k.mask, k.bias, mesh);  // sub_829C5A40 and sub_82B6CB50
  PutShaderBlocks(base, k.shaders);
}
