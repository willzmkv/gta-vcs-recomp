// [vcs][sa] Runtime text mods (.fxt & PC .gxt merged by key over CText::Get, Master Plan Task 5.4).
//
// Hooks VCS's CText::Get (`FUN_003FB1A8`, docs/game-internals.md) with a Rule 2 before-only override:
//   - If an active mod supplies a string for the requested GXT key (via `.fxt` or PC `.gxt`), writes
//     UTF-16LE into a rotating guest scratch ring buffer (`0x00066000..0x00067FFF`, 16 x 512 B) and
//     returns its guest address immediately without calling the original function.
//   - Otherwise tail-calls the original `CText::Get`.
//
// VCS_TEXTMOD=0 disables the hook and table loading completely.
// Control command: `textmod [status|get <key>]`.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

class PS2Runtime;

namespace vcs::textmod
{
    struct ModSource
    {
        std::string name;
        std::filesystem::path root;
        int priority = 50;
    };

    struct Stats
    {
        size_t filesLoaded = 0;
        size_t keysTotal = 0;
        uint64_t hits = 0;
        uint64_t misses = 0;
        bool installed = false;
        bool enabled = true;
    };

    // Pure parsers (also unit-tested in selftest.cpp):
    // Parses CLEO / Mod Loader `.fxt` bytes (`KEY  value`, `[TABLE]`, `#` comments, UTF-8 / UTF-16LE / CP1252).
    // Keys are stored upper-cased into `out` (key -> UTF-8 string). Returns count of entries parsed.
    size_t parseFxt(const std::vector<uint8_t> &bytes, std::unordered_map<std::string, std::string> &out);

    // Parses PC `.gxt` bytes (GTA III / VC 16-bit TKEY+TDAT or VC/SA TABL+TKEY+TDAT with 8-char ASCII keys).
    // Keys are stored upper-cased into `out` (key -> UTF-8 string). Returns count of entries parsed.
    size_t parseGxt(const std::vector<uint8_t> &bytes, std::unordered_map<std::string, std::string> &out);

    // Encodes a UTF-8 string to NUL-terminated UTF-16LE (clamped to maxUnits including NUL),
    // normalizing PC control tokens `~k~~ACT~` to VCS's `~k~ ~ACT~` spacing.
    std::vector<uint16_t> encodeVcsUtf16(const std::string &utf8, size_t maxUnits = 256);

    // Installs the `FUN_003FB1A8` (`CText::Get`) hook and `textmod` control command.
    void install(PS2Runtime &runtime);

    // Rebuilds the merged key map from active mods in priority order (called by modloader.cpp::apply()).
    void setActiveMods(const std::vector<ModSource> &mods);

    // Directly injects a key -> UTF-8 override (for tests / scripting).
    void setOverride(const std::string &key, const std::string &utf8Value);

    // Clears all active text overrides.
    void clear();

    // Looks up a key (case-insensitive) in the merged mod text table; returns true + UTF-8 value on hit.
    bool lookup(const std::string &key, std::string &utf8Out);

    Stats stats();
} // namespace vcs::textmod
