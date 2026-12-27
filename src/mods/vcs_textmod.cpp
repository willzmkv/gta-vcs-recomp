// [vcs][sa] Runtime text mods (.fxt & PC .gxt) over VCS CText::Get (`FUN_003FB1A8`).
#include "mods/vcs_textmod.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "util/env.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <shared_mutex>

namespace fs = std::filesystem;

namespace vcs::textmod
{
    namespace
    {
        // Verified from generated/ee/FUN_003fb1a8.cpp (docs/game-internals.md):
        // uint16_t *CText::Get(CText *this ($a0), const char *key ($a1)) -> UTF-16LE string in $v0.
        constexpr uint32_t kCTextGet = 0x003FB1A8u;

        // Guest scratch in unused EE kernel space, clear of the others' (vcs_aim 0x60000, vcs_prompts 0x61000..0x6BFFF). The
        // game keeps the pointers it gets (a message on screen, Brief), so a text stays in its slot while it is asked for,
        // and the slot used longest ago is taken for a new one.
        constexpr uint32_t kScratchBase = 0x00070000u;
        constexpr uint32_t kSlotBytes = 512u; // 256 UTF-16LE code units (255 + NUL)
        constexpr uint32_t kSlotCount = 32u;  // 0x00070000..0x00073FFF

        PS2Runtime::RecompiledFunction g_origGet = nullptr;
        bool g_installed = false;
        struct Slot
        {
            std::string text;
            uint64_t used = 0;
        };
        Slot g_slots[kSlotCount]; // game thread
        uint64_t g_asked = 0;
        std::atomic<uint64_t> g_hits{0};
        std::atomic<uint64_t> g_misses{0};

        std::shared_mutex g_mutex;
        std::unordered_map<std::string, std::string> g_entries; // UPPER_KEY -> UTF-8 value
        size_t g_filesLoaded = 0;

        std::string upperAscii(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::toupper(c)); });
            return s;
        }

        std::string lowerAscii(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return s;
        }

        std::string trim(const std::string &s)
        {
            const size_t a = s.find_first_not_of(" \t\r\n");
            if (a == std::string::npos)
                return {};
            const size_t b = s.find_last_not_of(" \t\r\n");
            return s.substr(a, b - a + 1);
        }

        uint16_t u16le(const std::vector<uint8_t> &b, size_t at)
        {
            if (at + 2 > b.size())
                return 0;
            return static_cast<uint16_t>(b[at] | (uint16_t(b[at + 1]) << 8));
        }

        uint32_t u32le(const std::vector<uint8_t> &b, size_t at)
        {
            if (at + 4 > b.size())
                return 0;
            uint32_t v = 0;
            std::memcpy(&v, b.data() + at, 4);
            return v;
        }

        void appendUtf8(std::string &out, uint32_t cp)
        {
            if (cp < 0x80u)
            {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp < 0x800u)
            {
                out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else if (cp < 0x10000u)
            {
                out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else
            {
                out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
        }

        bool isValidUtf8(const std::vector<uint8_t> &b, size_t start)
        {
            size_t i = start;
            while (i < b.size())
            {
                const uint8_t c = b[i];
                if (c < 0x80u)
                {
                    ++i;
                }
                else if ((c & 0xE0u) == 0xC0u)
                {
                    if (i + 1 >= b.size() || (b[i + 1] & 0xC0u) != 0x80u)
                        return false;
                    i += 2;
                }
                else if ((c & 0xF0u) == 0xE0u)
                {
                    if (i + 2 >= b.size() || (b[i + 1] & 0xC0u) != 0x80u || (b[i + 2] & 0xC0u) != 0x80u)
                        return false;
                    i += 3;
                }
                else if ((c & 0xF8u) == 0xF0u)
                {
                    if (i + 3 >= b.size() || (b[i + 1] & 0xC0u) != 0x80u || (b[i + 2] & 0xC0u) != 0x80u ||
                        (b[i + 3] & 0xC0u) != 0x80u)
                        return false;
                    i += 4;
                }
                else
                {
                    return false;
                }
            }
            return true;
        }

        // Decodes text file bytes (UTF-8 BOM, UTF-16LE BOM, valid UTF-8, or CP1252 fallback) to UTF-8.
        std::string decodeTextBytes(const std::vector<uint8_t> &b)
        {
            if (b.size() >= 2 && b[0] == 0xFFu && b[1] == 0xFEu)
            {
                std::string out;
                for (size_t i = 2; i + 1 < b.size(); i += 2)
                {
                    const uint16_t u = static_cast<uint16_t>(b[i] | (uint16_t(b[i + 1]) << 8));
                    if (u != 0)
                        appendUtf8(out, u);
                }
                return out;
            }
            size_t start = 0;
            if (b.size() >= 3 && b[0] == 0xEFu && b[1] == 0xBBu && b[2] == 0xBFu)
                start = 3;
            if (start == 3 || isValidUtf8(b, start))
                return std::string(reinterpret_cast<const char *>(b.data() + start), b.size() - start);
            // CP1252 fallback
            static constexpr uint16_t kCp1252[32] = {
                0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
                0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
            };
            std::string out;
            out.reserve(b.size() + 32);
            for (const uint8_t c : b)
            {
                if (c < 0x80u)
                    out.push_back(static_cast<char>(c));
                else if (c < 0xA0u)
                    appendUtf8(out, kCp1252[c - 0x80u]);
                else
                    appendUtf8(out, c);
            }
            return out;
        }

        std::string normalizeTokens(const std::string &in)
        {
            // PC GXT writes `~k~~PED_SPRINT~`; VCS's expander (`FUN_003AFF20`) expects `~k~ ~PED_SPRINT~`.
            std::string out;
            out.reserve(in.size() + 8);
            for (size_t i = 0; i < in.size(); ++i)
            {
                if (i + 3 < in.size() && in[i] == '~' && (in[i + 1] == 'k' || in[i + 1] == 'K') && in[i + 2] == '~' && in[i + 3] == '~')
                {
                    out += "~k~ ";
                    i += 2; // next iteration sees the second '~'
                }
                else
                {
                    out.push_back(in[i]);
                }
            }
            return out;
        }

        size_t parseTkeyTdat(const std::vector<uint8_t> &b, size_t pos, bool is16Bit, std::unordered_map<std::string, std::string> &out)
        {
            if (pos + 8 > b.size() || std::memcmp(b.data() + pos, "TKEY", 4) != 0)
                return 0;
            const uint32_t tkeySize = u32le(b, pos + 4);
            const size_t tkeyData = pos + 8;
            const size_t tdatHdr = tkeyData + tkeySize;
            if (tdatHdr + 8 > b.size() || std::memcmp(b.data() + tdatHdr, "TDAT", 4) != 0)
                return 0;
            const uint32_t tdatSize = u32le(b, tdatHdr + 4);
            const size_t tdatData = tdatHdr + 8;
            if (tdatData + tdatSize > b.size())
                return 0;

            size_t count = 0;
            // Classic VC / III TKEY entry: { uint32_t offset; char key[8]; } = 12 bytes.
            const size_t nEntries = tkeySize / 12u;
            for (size_t i = 0; i < nEntries; ++i)
            {
                const size_t e = tkeyData + i * 12u;
                const uint32_t off = u32le(b, e);
                char keyBuf[9]{};
                std::memcpy(keyBuf, b.data() + e + 4u, 8);
                const std::string key = upperAscii(trim(keyBuf));
                if (key.empty() || off >= tdatSize)
                    continue;
                std::string val;
                if (is16Bit)
                {
                    for (size_t p = tdatData + off; p + 1 < tdatData + tdatSize; p += 2)
                    {
                        const uint16_t u = u16le(b, p);
                        if (u == 0)
                            break;
                        appendUtf8(val, u);
                    }
                }
                else
                {
                    for (size_t p = tdatData + off; p < tdatData + tdatSize && b[p] != 0; ++p)
                    {
                        const uint8_t c = b[p];
                        if (c < 0x80u)
                            val.push_back(static_cast<char>(c));
                        else
                            appendUtf8(val, c);
                    }
                }
                if (!val.empty())
                {
                    out[key] = std::move(val);
                    ++count;
                }
            }
            return count;
        }

        std::vector<uint8_t> readWhole(const fs::path &p)
        {
            std::ifstream in(p, std::ios::binary | std::ios::ate);
            if (!in)
                return {};
            const auto sz = in.tellg();
            if (sz <= 0 || sz > 32 * 1024 * 1024)
                return {};
            std::vector<uint8_t> buf(static_cast<size_t>(sz));
            in.seekg(0);
            if (!in.read(reinterpret_cast<char *>(buf.data()), buf.size()))
                return {};
            return buf;
        }

        // Rule 2 before-only hook on CText::Get (`FUN_003FB1A8`).
        void PS2_GUEST_CC hookCTextGet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (vcs_env::defaultOn("VCS_TEXTMOD"))
            {
                const uint32_t keyAddr = GPR_U32(ctx, 5); // $a1 = const char *key
                if (keyAddr >= 0x10000u && keyAddr < PS2_RAM_SIZE)
                {
                    char rawKey[64]{};
                    for (size_t i = 0; i < sizeof(rawKey) - 1; ++i)
                    {
                        const char c = static_cast<char>(rdram[(keyAddr + i) & PS2_RAM_MASK]);
                        if (!c)
                            break;
                        rawKey[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    }
                    if (rawKey[0])
                    {
                        std::string found;
                        {
                            std::shared_lock<std::shared_mutex> lock(g_mutex);
                            const auto it = g_entries.find(rawKey);
                            if (it != g_entries.end())
                                found = it->second;
                        }
                        if (!found.empty())
                        {
                            const std::vector<uint16_t> u16 = encodeVcsUtf16(found, kSlotBytes / 2u);
                            Slot *slotOf = &g_slots[0];
                            for (Slot &s : g_slots)
                            {
                                if (s.used && s.text == found)
                                {
                                    slotOf = &s;
                                    break;
                                }
                                if (s.used < slotOf->used)
                                    slotOf = &s;
                            }
                            slotOf->text = found;
                            slotOf->used = ++g_asked;
                            const uint32_t slot = static_cast<uint32_t>(slotOf - g_slots);
                            const uint32_t dst = kScratchBase + slot * kSlotBytes;
                            std::memcpy(rdram + (dst & PS2_RAM_MASK), u16.data(), u16.size() * 2u);
                            g_hits.fetch_add(1u, std::memory_order_relaxed);
                            SET_GPR_U32(ctx, 2, dst);     // $v0
                            ctx->pc = GPR_U32(ctx, 31);   // jr $ra
                            return;
                        }
                        g_misses.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            }
            g_origGet(rdram, ctx, runtime);
        }
    } // namespace

    size_t parseFxt(const std::vector<uint8_t> &bytes, std::unordered_map<std::string, std::string> &out)
    {
        const std::string text = decodeTextBytes(bytes);
        size_t added = 0;
        size_t pos = 0;
        while (pos < text.size())
        {
            size_t nl = text.find('\n', pos);
            if (nl == std::string::npos)
                nl = text.size();
            std::string line = text.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            pos = nl + 1;

            const size_t first = line.find_first_not_of(" \t");
            if (first == std::string::npos)
                continue;
            const char lead = line[first];
            if (lead == '#' || lead == ';' || lead == '[')
                continue;
            const size_t sep = line.find_first_of(" \t", first);
            if (sep == std::string::npos)
                continue;
            const std::string key = upperAscii(line.substr(first, sep - first));
            const size_t valStart = line.find_first_not_of(" \t", sep);
            if (key.empty() || valStart == std::string::npos)
                continue;
            out[key] = line.substr(valStart);
            ++added;
        }
        return added;
    }

    size_t parseGxt(const std::vector<uint8_t> &b, std::unordered_map<std::string, std::string> &out)
    {
        if (b.size() < 16)
            return 0;
        // Case 1: direct TKEY+TDAT (GTA III / VC single-table 16-bit GXT).
        if (std::memcmp(b.data(), "TKEY", 4) == 0)
            return parseTkeyTdat(b, 0, true, out);

        // Case 2: TABL block at offset 0 (VC 16-bit multi-table GXT) or offset 4 (SA version 4 header: u16 ver=4, u16 bits=8|16).
        size_t tablOff = 0;
        bool is16Bit = true;
        if (std::memcmp(b.data(), "TABL", 4) == 0)
        {
            tablOff = 0;
            is16Bit = true;
        }
        else if (b.size() >= 12 && std::memcmp(b.data() + 4, "TABL", 4) == 0)
        {
            const uint16_t bits = u16le(b, 2);
            tablOff = 4;
            is16Bit = (bits == 16u);
        }
        else
        {
            return 0;
        }

        const uint32_t tablSize = u32le(b, tablOff + 4);
        const size_t tablData = tablOff + 8;
        if (tablData + tablSize > b.size())
            return 0;

        size_t total = 0;
        const size_t nTables = tablSize / 12u;
        for (size_t i = 0; i < nTables; ++i)
        {
            const size_t e = tablData + i * 12u;
            const uint32_t subOff = u32le(b, e + 8u);
            if (subOff >= b.size())
                continue;
            // Sub-tables past MAIN may be prefixed with an 8-byte table name right before "TKEY".
            size_t tkeyPos = subOff;
            if (tkeyPos + 4 <= b.size() && std::memcmp(b.data() + tkeyPos, "TKEY", 4) != 0 &&
                tkeyPos + 12 <= b.size() && std::memcmp(b.data() + tkeyPos + 8, "TKEY", 4) == 0)
                tkeyPos += 8;
            total += parseTkeyTdat(b, tkeyPos, is16Bit, out);
        }
        return total;
    }

    std::vector<uint16_t> encodeVcsUtf16(const std::string &utf8, size_t maxUnits)
    {
        const std::string norm = normalizeTokens(utf8);
        std::vector<uint16_t> out;
        if (maxUnits == 0)
            return out;
        out.reserve(std::min<size_t>(norm.size() + 1, maxUnits));
        size_t i = 0;
        while (i < norm.size() && out.size() + 1 < maxUnits)
        {
            const uint8_t c = static_cast<uint8_t>(norm[i]);
            uint32_t cp = 0;
            if (c < 0x80u)
            {
                cp = c;
                ++i;
            }
            else if ((c & 0xE0u) == 0xC0u && i + 1 < norm.size())
            {
                cp = ((c & 0x1Fu) << 6) | (static_cast<uint8_t>(norm[i + 1]) & 0x3Fu);
                i += 2;
            }
            else if ((c & 0xF0u) == 0xE0u && i + 2 < norm.size())
            {
                cp = ((c & 0x0Fu) << 12) | ((static_cast<uint8_t>(norm[i + 1]) & 0x3Fu) << 6) |
                     (static_cast<uint8_t>(norm[i + 2]) & 0x3Fu);
                i += 3;
            }
            else if ((c & 0xF8u) == 0xF0u && i + 3 < norm.size())
            {
                cp = '?'; // VCS bitmap font covers BMP only
                i += 4;
            }
            else
            {
                cp = c;
                ++i;
            }
            out.push_back(static_cast<uint16_t>(cp <= 0xFFFFu ? cp : '?'));
        }
        out.push_back(0);
        return out;
    }

    void install(PS2Runtime &runtime)
    {
        if (!g_installed && vcs_env::defaultOn("VCS_TEXTMOD"))
        {
            g_installed = vcs_hook::replace(runtime, kCTextGet, &hookCTextGet, g_origGet, "textmod");
            if (g_installed)
                std::fprintf(stderr, "[textmod] hooked CText::Get (0x%08X)\n", kCTextGet);
        }

        ps2control::addCommand("textmod", [](const std::string &args, ps2control::Reply reply) {
            if (args.rfind("get ", 0) == 0)
            {
                std::string val;
                if (lookup(args.substr(4), val))
                    return reply("ok " + val);
                return reply("ok (miss)");
            }
            const Stats s = stats();
            char buf[192];
            std::snprintf(buf, sizeof(buf), "ok enabled=%d installed=%d files=%zu keys=%zu hits=%llu misses=%llu",
                          s.enabled ? 1 : 0, s.installed ? 1 : 0, s.filesLoaded, s.keysTotal,
                          static_cast<unsigned long long>(s.hits), static_cast<unsigned long long>(s.misses));
            reply(buf);
        });
    }

    void setActiveMods(const std::vector<ModSource> &mods)
    {
        std::unordered_map<std::string, std::string> merged;
        size_t files = 0;

        if (vcs_env::defaultOn("VCS_TEXTMOD"))
        {
            // Sort ascending by priority so higher-priority mods overwrite lower-priority ones cleanly.
            std::vector<ModSource> ordered = mods;
            std::stable_sort(ordered.begin(), ordered.end(),
                             [](const ModSource &a, const ModSource &b) { return a.priority < b.priority; });

            for (const ModSource &m : ordered)
            {
                std::error_code ec;
                std::vector<fs::path> fxtFiles, gxtFiles;
                for (fs::recursive_directory_iterator it(m.root, fs::directory_options::skip_permission_denied, ec), end;
                     !ec && it != end; it.increment(ec))
                {
                    if (it->is_directory(ec) && it->path().filename() == "dumps")
                        it.disable_recursion_pending();
                    else if (it->is_regular_file(ec))
                    {
                        const std::string ext = lowerAscii(it->path().extension().string());
                        if (ext == ".fxt")
                            fxtFiles.push_back(it->path());
                        else if (ext == ".gxt")
                        {
                            // the game reads a whole language itself, in place of the disc's file of its name
                            // (vcs::setStreamFiles): taken in here too, its texts lay in the slots above and changed
                            // under the game
                            static constexpr const char *kDiscs[] = {"english", "french", "german", "italian", "spanish"};
                            const std::string stem = lowerAscii(it->path().stem().string());
                            if (std::none_of(std::begin(kDiscs), std::end(kDiscs), [&](const char *d) { return stem == d; }))
                                gxtFiles.push_back(it->path());
                        }
                    }
                }
                std::sort(gxtFiles.begin(), gxtFiles.end());
                std::sort(fxtFiles.begin(), fxtFiles.end());
                for (const fs::path &p : gxtFiles)
                {
                    if (parseGxt(readWhole(p), merged) > 0)
                        ++files;
                }
                for (const fs::path &p : fxtFiles)
                {
                    if (parseFxt(readWhole(p), merged) > 0)
                        ++files;
                }
            }
        }

        std::unique_lock<std::shared_mutex> lock(g_mutex);
        g_entries = std::move(merged);
        g_filesLoaded = files;
        if (files > 0)
            std::fprintf(stderr, "[textmod] loaded %zu text mod file(s) (%zu keys)\n", files, g_entries.size());
    }

    void setOverride(const std::string &key, const std::string &utf8Value)
    {
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        g_entries[upperAscii(key)] = utf8Value;
    }

    void clear()
    {
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        g_entries.clear();
        g_filesLoaded = 0;
    }

    bool lookup(const std::string &key, std::string &utf8Out)
    {
        static const bool on = vcs_env::defaultOn("VCS_TEXTMOD"); // (every text the game looks up comes through here)
        if (!on)
            return false;
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        const auto it = g_entries.find(upperAscii(key));
        if (it == g_entries.end())
            return false;
        utf8Out = it->second;
        return true;
    }

    Stats stats()
    {
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        return Stats{g_filesLoaded, g_entries.size(), g_hits.load(std::memory_order_relaxed),
                     g_misses.load(std::memory_order_relaxed), g_installed, vcs_env::defaultOn("VCS_TEXTMOD")};
    }
} // namespace vcs::textmod
