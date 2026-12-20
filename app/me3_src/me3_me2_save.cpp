#include "me3_me2_save.h"

#include <climits>
#include <cstring>
#include <string>

namespace me3::me2save {
namespace {
struct SaveType { uint8_t kind; int32_t arg; };
struct SaveStmt { uint8_t op; int32_t type, slot, ver, then_start, then_count, else_start, else_count; };
struct SaveClass { int32_t start, count, slots; };
enum Kind : uint8_t { kP4, kP1, kStr, kGuid, kBits, kList, kEnum1, kEnum4, kObj };
enum Op : uint8_t { kField, kIfVersion, kIfFlag, kThrow, kFirstName };
#include "me3_me2_save_schema.inc"

uint32_t Crc32(const uint8_t* d, size_t n) {
  static uint32_t table[256];
  static bool ready = false;
  if (!ready) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i << 24;
      for (int k = 0; k < 8; ++k) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : (c << 1);
      table[i] = c;
    }
    ready = true;
  }
  uint32_t h = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) h = table[((h >> 24) ^ d[i]) & 0xFF] ^ (h << 8);
  return h ^ 0xFFFFFFFFu;
}

std::u16string Transliterate(const std::u16string& t) {
  static const char* const kLower[] = {"a", "b", "v", "g", "d", "e", "zh", "z", "i", "y", "k", "l", "m", "n", "o", "p",
                                       "r", "s", "t", "u", "f", "kh", "ts", "ch", "sh", "shch", "", "y", "", "e", "yu",
                                       "ya"};  // U+0430..U+044F
  std::u16string out;
  for (char16_t c : t) {
    const bool upper = c >= 0x0410 && c <= 0x042F;
    const char* m = nullptr;
    if (upper || (c >= 0x0430 && c <= 0x044F)) m = kLower[upper ? c - 0x0410 : c - 0x0430];
    else if (c == 0x0401 || c == 0x0451) m = "yo";
    else if (c == 0x0404 || c == 0x0454) m = "ye";
    else if (c == 0x0406 || c == 0x0456 || c == 0x0407 || c == 0x0457) m = "i";
    else if (c == 0x040E || c == 0x045E) m = "u";
    else if (c == 0x0490 || c == 0x0491) m = "g";
    if (!m) {
      out += c == 0x2013 || c == 0x2014 ? u'-' : c;
      continue;
    }
    const bool cap = upper || c == 0x0401 || c == 0x0404 || c == 0x0406 || c == 0x0407 || c == 0x040E || c == 0x0490;
    for (size_t k = 0; m[k]; ++k) out += char16_t(cap && k == 0 ? m[k] - 'a' + 'A' : m[k]);
  }
  return out;
}
std::u16string LatinFirstName(const std::u16string& name, bool female) {
  bool latin = true;
  for (char16_t c : name) latin = latin && c < 0x100;
  if (latin) return name;
  if (name == u"\u0414\u0436\u043e\u043d" || name == u"\u0414\u0436\u0435\u0439\u043d") return female ? u"Jane" : u"John";
  return Transliterate(name);
}

struct Coder {
  const uint8_t* d;
  size_t size, p = 0;
  bool src_le;
  uint32_t version;
  std::vector<uint8_t> out;
  std::string err;

  bool latin = false;  // Player.FirstName in Latin letters
  size_t name_at = 0, name_units = 0;  // Player.FirstName's characters in the OUTPUT (units incl. the terminator)

  // Player.FirstName (op kFirstName): a string, written in Latin letters when latin is set and it has other letters.
  bool FirstName(int type, uint32_t* slots, int female_slot) {
    uint32_t dummy;
    const size_t start = out.size();
    auto plain = [&]() {
      if (!Value(type, &dummy, 0)) return false;
      note(start);
      return true;
    };
    if (!latin || !Need(4)) return plain();
    const int32_t n = int32_t(Rd32(p));
    if (n >= 0 || n == INT32_MIN || !Need(4 + size_t(-int64_t(n)) * 2)) return plain();
    std::u16string text;
    for (int64_t i = 0; i + 1 < -int64_t(n); ++i) text += char16_t(Rd16(p + 4 + size_t(i) * 2));
    const std::u16string fixed = LatinFirstName(text, slots[female_slot] != 0);
    if (fixed == text) return plain();
    p += 4 + size_t(-int64_t(n)) * 2;
    Wr32(uint32_t(-int32_t(fixed.size() + 1)));
    for (char16_t c : fixed) Wr16(c);
    Wr16(0);
    note(start);
    return true;
  }
  // Remembers where the name's UTF-16 units sit in the output (the string just written from `start`).
  void note(size_t start) {
    if (out.size() < start + 4) return;
    const uint8_t* q = out.data() + start;
    const uint32_t raw = src_le ? uint32_t(q[0]) << 24 | uint32_t(q[1]) << 16 | uint32_t(q[2]) << 8 | q[3]
                                : uint32_t(q[0]) | uint32_t(q[1]) << 8 | uint32_t(q[2]) << 16 | uint32_t(q[3]) << 24;
    const int32_t n = int32_t(raw);
    if (n < 0 && n != INT32_MIN && out.size() >= start + 4 + size_t(-int64_t(n)) * 2) {
      name_at = start + 4;
      name_units = size_t(-int64_t(n));
    }
  }

  bool Fail(const char* m) { if (err.empty()) err = m; return false; }
  bool Need(size_t n) { return p + n <= size || Fail("save ends early"); }
  uint32_t Rd32(size_t at) const {
    return src_le ? uint32_t(d[at]) | uint32_t(d[at + 1]) << 8 | uint32_t(d[at + 2]) << 16 | uint32_t(d[at + 3]) << 24
                  : uint32_t(d[at]) << 24 | uint32_t(d[at + 1]) << 16 | uint32_t(d[at + 2]) << 8 | d[at + 3];
  }
  uint32_t Rd16(size_t at) const { return src_le ? d[at] | d[at + 1] << 8 : d[at] << 8 | d[at + 1]; }
  void Wr32(uint32_t v) {  // the output's order is the opposite one
    if (src_le) { out.push_back(uint8_t(v >> 24)); out.push_back(uint8_t(v >> 16)); out.push_back(uint8_t(v >> 8)); out.push_back(uint8_t(v)); }
    else { out.push_back(uint8_t(v)); out.push_back(uint8_t(v >> 8)); out.push_back(uint8_t(v >> 16)); out.push_back(uint8_t(v >> 24)); }
  }
  void Wr16(uint32_t v) {
    if (src_le) { out.push_back(uint8_t(v >> 8)); out.push_back(uint8_t(v)); }
    else { out.push_back(uint8_t(v)); out.push_back(uint8_t(v >> 8)); }
  }
  bool U32(uint32_t* v) {
    if (!Need(4)) return false;
    *v = Rd32(p);
    Wr32(*v);
    p += 4;
    return true;
  }
  bool Raw(size_t n) {
    if (!Need(n)) return false;
    out.insert(out.end(), d + p, d + p + n);
    p += n;
    return true;
  }

  bool Value(int type, uint32_t* result, int depth) {
    if (depth > 64) return Fail("schema recursion");
    *result = 0;
    const SaveType& t = kSaveTypes[type];
    switch (t.kind) {
      case kP4:
      case kEnum4: return U32(result);
      case kP1:
      case kEnum1:
        if (!Need(1)) return false;
        *result = d[p];
        return Raw(1);
      case kStr: {
        uint32_t u;
        if (!U32(&u)) return false;
        const int32_t n = int32_t(u);
        if (n < 0) {
          const uint64_t units = uint64_t(-int64_t(n));
          if (!Need(size_t(units * 2))) return false;
          for (uint64_t i = 0; i < units; ++i) { Wr16(Rd16(p)); p += 2; }
        } else if (!Raw(size_t(n))) return false;
        return true;
      }
      case kGuid: {
        if (!Need(16)) return false;
        Wr32(Rd32(p));
        Wr16(Rd16(p + 4));
        Wr16(Rd16(p + 6));
        p += 8;
        return Raw(8);
      }
      case kBits: {
        uint32_t n, w;
        if (!U32(&n)) return false;
        for (uint32_t i = 0; i < n; ++i)
          if (!U32(&w)) return false;
        return true;
      }
      case kList: {
        uint32_t count;
        if (!U32(&count)) return false;
        if (count >= 0x7FFFFF) return Fail("list count out of range");
        uint32_t v;
        for (uint32_t i = 0; i < count; ++i)
          if (!Value(t.arg, &v, depth + 1)) return false;
        *result = count;
        return true;
      }
      case kObj: return Obj(t.arg, depth + 1);
    }
    return Fail("unknown type kind");
  }

  bool Run(int start, int count, uint32_t* slots, int depth) {
    for (int i = 0; i < count; ++i) {
      const SaveStmt& s = kSaveStmts[start + i];
      switch (s.op) {
        case kField: {
          uint32_t v;
          if (!Value(s.type, &v, depth)) return false;
          slots[s.slot] = v;
          break;
        }
        case kFirstName:
          if (!FirstName(s.type, slots, s.ver)) return false;
          break;
        case kIfVersion:
        case kIfFlag: {
          const bool ok = s.op == kIfVersion ? version >= uint32_t(s.ver) : slots[s.slot] != 0;
          if (!(ok ? Run(s.then_start, s.then_count, slots, depth) : Run(s.else_start, s.else_count, slots, depth)))
            return false;
          break;
        }
        default: return Fail("the schema rejects this save version");
      }
    }
    return true;
  }
  bool Obj(int cls, int depth) {
    if (depth > 64) return Fail("schema recursion");
    const SaveClass& c = kSaveClasses[cls];
    std::vector<uint32_t> slots(size_t(c.slots) + 1, 0);
    return Run(c.start, c.count, slots.data(), depth);
  }
};

bool OneWay(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string& error, bool src_le,
            uint32_t* version, bool latin = false, size_t* name_at = nullptr, size_t* name_units = nullptr) {
  if (in.size() < 8) { error = "too small"; return false; }
  Coder c{in.data(), in.size() - 4, 0, src_le, 0, {}, {}};
  const uint32_t stored = c.Rd32(in.size() - 4);
  if (Crc32(in.data(), in.size() - 4) != stored) { error = "input checksum mismatch"; return false; }
  uint32_t v;
  if (!c.U32(&v)) { error = c.err; return false; }
  c.version = v;
  c.latin = latin;
  if (!c.Obj(kSaveFileClass, 0)) { error = c.err; return false; }
  if (c.p != c.size) { error = "schema did not consume the save"; return false; }
  const uint32_t crc = Crc32(c.out.data(), c.out.size());
  out = std::move(c.out);
  if (src_le) { out.push_back(uint8_t(crc >> 24)); out.push_back(uint8_t(crc >> 16)); out.push_back(uint8_t(crc >> 8)); out.push_back(uint8_t(crc)); }
  else { out.push_back(uint8_t(crc)); out.push_back(uint8_t(crc >> 8)); out.push_back(uint8_t(crc >> 16)); out.push_back(uint8_t(crc >> 24)); }
  if (version) *version = v;
  if (name_at) *name_at = c.name_at;
  if (name_units) *name_units = c.name_units;
  return true;
}
}  // namespace

bool SwapFirstName(std::vector<uint8_t>& xbox, std::string& error) {
  // Parse the Xbox save in place (big-endian in, little-endian out) only to find the name, then patch the BE bytes.
  std::vector<uint8_t> scratch;
  size_t at = 0, units = 0;
  if (!OneWay(xbox, scratch, error, false, nullptr, false, &at, &units)) return false;
  if (!units) { error = "no Player.FirstName found"; return false; }
  // `at` indexes the little-endian output; the string sits at the same offset in the input (same layout).
  if (at + units * 2 > xbox.size() - 4) { error = "name out of range"; return false; }
  for (size_t i = 0; i < units; ++i) std::swap(xbox[at + i * 2], xbox[at + i * 2 + 1]);
  const uint32_t crc = Crc32(xbox.data(), xbox.size() - 4);
  const size_t e = xbox.size() - 4;
  xbox[e] = uint8_t(crc >> 24); xbox[e + 1] = uint8_t(crc >> 16); xbox[e + 2] = uint8_t(crc >> 8); xbox[e + 3] = uint8_t(crc);
  return true;
}

bool Convert(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string& error, bool* input_was_pc,
             uint32_t* version, bool latin_first_name) {
  if (in.size() < 8) { error = "too small"; return false; }
  const uint32_t le = uint32_t(in[0]) | uint32_t(in[1]) << 8 | uint32_t(in[2]) << 16 | uint32_t(in[3]) << 24;
  const uint32_t be = uint32_t(in[3]) | uint32_t(in[2]) << 8 | uint32_t(in[1]) << 16 | uint32_t(in[0]) << 24;
  bool src_le;
  if (le < 0x100) src_le = true;
  else if (be < 0x100) src_le = false;
  else { error = "not an ME2 save (version word)"; return false; }
  if (input_was_pc) *input_was_pc = src_le;
  if (!OneWay(in, out, error, src_le, version)) return false;
  std::vector<uint8_t> back;
  if (!OneWay(out, back, error, !src_le, nullptr)) return false;
  if (back != in) { error = "round trip differs from the input"; return false; }
  if (latin_first_name) {  // the strict conversion above proved the schema; now the name in Latin letters
    std::vector<uint8_t> latin_out, check;
    std::string e2;
    if (OneWay(in, latin_out, e2, src_le, nullptr, true) && OneWay(latin_out, check, e2, !src_le, nullptr)) out = std::move(latin_out);
  }
  return true;
}

std::string ClassName(const std::vector<uint8_t>& save) {
  static const char* const names[] = {"Soldier", "Adept", "Engineer", "Sentinel", "Infiltrator", "Vanguard"};
  for (const char* n : names) {
    const size_t len = std::strlen(n);
    for (size_t i = 0; i + len <= save.size(); ++i)
      if (std::memcmp(save.data() + i, n, len) == 0) return n;
  }
  return "Soldier";
}
}  // namespace me3::me2save
