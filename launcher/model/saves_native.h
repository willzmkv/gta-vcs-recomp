// [vcs][sa] Native VCS memory card save manager (.psu, .max, .ps2, folder, raw SIMP slot; Master Plan Task 5.6).
// Adapted strictly to VCS's real PS2 save layout (docs/game-internals.md:3031-3059):
//   - Folder: `BASLUS-21590GTA40001/`
//   - Fixed header entries: `icon.sys` (964 B), `vcsicon.ico`, `BASLUS-21590GTA40001` (179,350 B)
//   - Save slots: `"<slot> <mission name>"` (98,304 B, magic `"SIMP"` — NO `.b` files in VCS)
//   - `.ps2x-order` MUST list `icon.sys`, `vcsicon.ico`, `BASLUS-21590GTA40001` first, then the slots
//     (because `FUN_00276bf0` skips directory entries 0..4).
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace launcher::savesnative
{
    struct Outcome
    {
        int code = 0;
        std::string stdoutText;
        std::string stderrText;
    };

    constexpr uint32_t kVcsSlotSize = 98304u;
    constexpr uint32_t kVcsIconSysSize = 964u;
    constexpr uint32_t kVcsMainDataSize = 179350u;
    constexpr int kMaxSlots = 8;
    inline constexpr const char *kSaveFolder = "BASLUS-21590GTA40001";

    // Validates whether `data` is a valid VCS save slot (98,304 bytes, magic "SIMP").
    bool isValidVcsSlotData(const std::vector<uint8_t> &data) noexcept;

    // Writes `.ps2x-order` strictly ordering `icon.sys`, `vcsicon.ico`, `BASLUS-21590GTA40001` first, then slots.
    bool writeVcsOrderFile(const std::filesystem::path &saveDir, std::string &error);

    // Commands: `list`, `import <path>`, `export <dest.psu|dest.ps2>`.
    Outcome run(const std::filesystem::path &dataDir, const std::vector<std::string> &args);
} // namespace launcher::savesnative
