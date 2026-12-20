// ME3 (2026-12-18): Mass Effect 2 save conversion, PC (.pcsav, little-endian) <-> Xbox 360 (.xbsav, big-endian), for the
// New Game -> Import ME2 Character list. The C++ twin of tools/me3/me2_import/me2_save_convert.py (same tables, from
// gen_schema.py): every 32-bit value, string length, list count, UTF-16 unit and GUID part swapped, Gibbed's CRC32
// appended in the output's order. No engine dependencies (host-testable).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace me3::me2save {
// Converts to the other byte order. Fails (false, error) if the input checksum is wrong, the schema does not consume
// the whole save or the reverse conversion does not give the input back.
// latin_first_name: Player.FirstName written in Latin letters when it has Cyrillic ones (the default Russian names
// become John / Jane); the English game's fonts have no Cyrillic (squares). The result must still parse and check out.
bool Convert(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string& error, bool* input_was_pc = nullptr,
             uint32_t* version = nullptr, bool latin_first_name = false);
// Xbox (big-endian) save in place: Player.FirstName's UTF-16 units get their two bytes exchanged and the checksum is
// rewritten. ME3's own import code reads the name that way round (2026-12-19: a name stored as the game expects it, big
// endian, shows squares; the exchanged one shows right). Fails if the save does not parse.
bool SwapFirstName(std::vector<uint8_t>& xbox, std::string& error);
// The first of the six class names found in the save's bytes ("Soldier" when none).
std::string ClassName(const std::vector<uint8_t>& save);
}  // namespace me3::me2save
