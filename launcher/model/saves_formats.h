// [vcs][sa] PS2 save container formats (.psu, .max LZARI, 8 MB raw/ECC .ps2 memory card image).
// Plain C++20 over byte vectors (util/bytes.h), shared by VCSLauncher and unit tests.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace launcher::savesnative::formats
{
    struct Item
    {
        std::string name; // card entry name: <= 31 bytes, no '/' or '\\'
        std::vector<uint8_t> data;
    };

    constexpr size_t kCardBytes = 8388608u;       // 8 MB raw card: 8192 clusters * 2 pages * 512 B
    constexpr size_t kCardEccBytes = 8650752u;    // 8 MB card with 16-byte ECC spare per 512 B page
    constexpr size_t kNameMax = 31u;

    // EMS / PSU (.psu) read & write (`stamp` = "YYYYMMDDHHMMSS").
    bool buildPsu(const std::string &folder, const std::vector<Item> &items, const std::string &stamp,
                  std::vector<uint8_t> &out, std::string &why);
    bool looksLikePsu(const std::vector<uint8_t> &bytes);
    bool parsePsu(const std::vector<uint8_t> &bytes, std::string &folder, std::vector<Item> &items, std::string &why);

    // Action Replay Max Drive (.max, Okumura LZARI) reader.
    bool looksLikeMax(const std::vector<uint8_t> &bytes);
    bool parseMax(const std::vector<uint8_t> &bytes, std::string &folder, std::vector<Item> &items, std::string &why);

    // PCSX2 8 MB PS2 memory card image (.ps2) builder & parser (supports both raw 8,388,608 B and ECC 8,650,752 B).
    bool buildCardImage(const std::string &folder, const std::vector<Item> &items, const std::string &stamp,
                        std::vector<uint8_t> &out, std::string &why);
    bool looksLikeCardImage(const std::vector<uint8_t> &bytes);
    bool parseCardImage(const std::vector<uint8_t> &bytes, const std::string &wantedFolder,
                        std::string &outFolder, std::vector<Item> &items, std::string &why);
} // namespace launcher::savesnative::formats
