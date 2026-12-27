// [vcs][sa] Scrubbed debug bundle (.zip) writer (Master Plan Task 6.1).
// Pure C++20 + util/crc32.h (no Python required). Every text/ini entry passes through vcs_debug::scrub.
#pragma once

#include "debug/scrub.h"
#include "util/crc32.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace vcs_debug
{
    using DeflateFn = bool (*)(const uint8_t *data, size_t size, std::vector<uint8_t> &out);

    struct Item
    {
        enum Kind
        {
            Text,
            Ini,
            Binary,
        };
        std::string name;
        std::string path;
        Kind kind = Text;
    };

    struct Options
    {
        ScrubRules rules;
        size_t maxBytes = 64u << 20;
        size_t textTail = 2u << 20;
        DeflateFn deflate = nullptr;
        std::string title = "GTA: Vice City Stories Recompiled - debug bundle";
        std::string intro;
    };

    struct Result
    {
        bool ok = false;
        std::string error;
        std::vector<std::pair<std::string, size_t>> files;
        std::vector<std::string> notes;
        size_t zipBytes = 0;
    };

    struct Entry
    {
        std::string name;
        std::vector<uint8_t> data;
        bool store = false;
    };

    std::vector<Item> itemsFromFolder(const std::string &dir, const std::string &prefix = "");
    bool writeZip(const std::string &path, const std::vector<Entry> &entries, DeflateFn deflate, std::string &error);
    Result makeBundle(const std::string &zipPath, const std::vector<Item> &items, const Options &options);
    std::string megabytesText(size_t bytes);
} // namespace vcs_debug
