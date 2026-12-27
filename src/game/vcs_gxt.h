// The disc's text files (TEXT GXT; docs/game-internals.md 6n): "TABL" size {name[8], offset}..., MAIN first; a table is its name
// (not MAIN's), "TKEY" size {u32 text, key[8]}..., sorted by key, and "TDAT" size UTF-16 texts, each ended by a zero.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace vcs::gxt
{
    using Table = std::map<std::string, std::u16string>;       // key -> text, in the file's order
    using File = std::vector<std::pair<std::string, Table>>;   // MAIN first

    bool parse(const std::vector<uint8_t> &bytes, File &out);
    std::vector<uint8_t> build(const File &file);
    std::vector<uint8_t> readDisc(const char *name); // "ENGLISH.GXT"; empty: no disc yet, or no such file
}
