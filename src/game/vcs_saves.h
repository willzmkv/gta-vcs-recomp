// The memory card's saves as the global menu lists them, read from the card's host folder (game-internals.md 10): one of
// each slot, as the game's own lists show them - the newest file, by the date in its header. Reading only: saving,
// loading and deleting are the game's (vcs::frontend::startErrand).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>

namespace vcs::saves
{
    struct Slot
    {
        bool used = false;
        std::string name;   // the last mission passed, UTF-8
        std::string date;   // "2026-12-23 21:17"
        int64_t written = 0; // the file's time, for a save just made
    };

    void setCard(const std::filesystem::path &mcRoot); // the card's host folder (mc0)
    std::array<Slot, 8> slots();
}
