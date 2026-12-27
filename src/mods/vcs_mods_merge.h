// [vcs][sa] Keyed line-by-line data file merger for mods (Master Plan Task 5.4).
// Combines multiple mods modifying `handling.cfg`, `weapon.dat`, `carcols.dat`, `pedstats.dat`,
// `timecyc.dat`, etc. line by line with strict column count validation so incompatible PC rows
// are refused without breaking the PS2 game's sscanf readers.
//
// VCS_DATA_MERGE=0 disables keyed merging (falls back to whole-file replacement).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vcs::mods::merge
{
    enum class Kind
    {
        None,
        Handling, // handling.cfg
        Weapon,   // weapon.dat
        CarCols,  // carcols.dat
        DataFile, // timecyc.dat, pedstats.dat, ped.dat, object.dat, surface.dat (vcs_mod_datafiles)
    };

    Kind kindOf(const std::string &discPath);
    const char *kindName(Kind kind);

    struct Source
    {
        std::string mod;
        const std::vector<uint8_t> *bytes = nullptr;
    };

    struct Context
    {
        bool guards = true;
        std::string discPath;
    };

    struct Result
    {
        std::vector<uint8_t> bytes;
        size_t changed = 0;
        size_t added = 0;
        size_t conflicts = 0;
        size_t misfits = 0; // refused lines (wrong column count / malformed)
        size_t guarded = 0; // lines rewritten or capped for PS2 safety
        std::vector<std::string> notes;
        std::vector<std::string> guardNotes;
    };

    // Merges `mods` (in ascending priority order: later wins) onto `base` (the disc's file).
    Result run(Kind kind, const std::vector<uint8_t> &base, const std::vector<Source> &mods, const Context &ctx = {});

    // Utility helpers shared with vcs_mod_datafiles.
    std::vector<std::string> splitLines(const std::vector<uint8_t> &bytes);
    std::vector<uint8_t> joinLines(const std::vector<std::string> &lines);
    std::vector<std::string> splitTokens(const std::string &line);
    std::string trimCopy(const std::string &s);
    std::string upperCopy(std::string s);
    std::string lowerCopy(std::string s);
} // namespace vcs::mods::merge
