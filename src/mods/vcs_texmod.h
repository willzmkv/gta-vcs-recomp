// [vcs][sa] Name-based texture replacement (docs/MODS.md, Master Plan Task 5.4):
// Indexes VCS `.xtx` texture dictionaries (from GTA3PS2.IMG / loose disc files) into PCSX2-compatible
// (pixelsHash, paletteHash, bits) keys so mods can replace textures by name (`admiral.txd/body.png`,
// `admiral.xtx/body.dds`, or loose `body.png`) without requiring PCSX2 hex hash filenames.
//
// VCS_TEXMOD=0 disables name-based texture indexing and resolution.
// VCS_TEXMOD_ALPHA_CHECK=0 disables rejecting an opaque loose PNG onto a transparent disc texture.
// Control command: `texmod [status|lookup <name>]`.
#pragma once

#include "render/texture_replacements.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace vcs::texmod
{
    struct IndexedTexture
    {
        std::string dict; // lower-case dictionary name without extension (e.g. "admiral")
        std::string name; // lower-case texture name (e.g. "body")
        uint64_t pixels = 0;
        uint64_t palette = 0;
        uint32_t bits = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint8_t depth = 0;
        bool hasTransparency = false;
    };

    struct ModSource
    {
        std::string name;
        std::filesystem::path root;
        int priority = 50;
    };

    struct Stats
    {
        size_t indexedDicts = 0;
        size_t indexedTextures = 0;
        size_t resolvedEntries = 0;
        size_t rejectedAlpha = 0;
        bool enabled = true;
    };

    // Parses one VCS `.xtx` binary buffer (magic 0x00746578) and appends its texture hash entries.
    // Returns number of textures indexed from this buffer.
    size_t parseXtx(const std::string &dictName, const std::vector<uint8_t> &xtxBytes, std::vector<IndexedTexture> &out);

    // Returns true if a filename stem looks like a PCSX2 hash (`hex-hex` or `hex-hex-hex`).
    bool isPcsx2HashStem(const std::string &stem);

    // Registers an already-read `.xtx` dictionary into the global index (used by streaming/disc scan and unit tests).
    size_t indexXtxBuffer(const std::string &dictName, const std::vector<uint8_t> &xtxBytes);

    // Lazily scans GTA3PS2.IMG TXD entries from guest RAM tables + disc image once per session.
    void indexDiscFromGuestTables(const uint8_t *rdram);

    // Resolves named texture files inside active mods against the current index into TextureReplacements::NamedEntry list.
    std::vector<render::TextureReplacements::NamedEntry> resolveMods(const std::vector<ModSource> &mods);

    // Registers the `texmod` control-channel command.
    void installControlCommand();

    // Clears the in-memory index (for tests / rescan).
    void clearIndex();

    Stats stats();
} // namespace vcs::texmod
