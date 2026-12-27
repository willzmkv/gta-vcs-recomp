// [vcs][sa] Name-based texture replacement implementation (Master Plan Task 5.4).
#include "mods/vcs_texmod.h"

#include "game/vcs_guest.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/ps2_control.h"
#include "runtime/ps2_disc_image.h"
#include "util/env.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace vcs::texmod
{
    namespace
    {
        constexpr uint32_t kGsPsmT8 = 0x13u;
        constexpr uint32_t kGsPsmT4 = 0x14u;

        // Guest RAM table addresses (docs/game-internals.md §9d, same as vcs_stream.cpp).
        constexpr uint32_t kFileTable = 0x5038A8u;
        constexpr uint32_t kFileCount = 0x486E8Cu;
        constexpr uint32_t kStreaming = 0x489FF8u;
        constexpr uint32_t kTxdPool = 0x489ECCu;
        constexpr uint32_t kTxdItem = 0x1Cu;
        constexpr uint32_t kResources = 8482u;

        std::string lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return s;
        }

        std::string utf8(const fs::path &p)
        {
            const auto u = p.u8string();
            return std::string(u.begin(), u.end());
        }

        uint32_t u32le(const std::vector<uint8_t> &b, size_t at)
        {
            if (at + 4 > b.size())
                return 0;
            uint32_t v = 0;
            std::memcpy(&v, b.data() + at, 4);
            return v;
        }

        uint32_t rd32(const uint8_t *rdram, uint32_t addr)
        {
            return vcs_guest::rd32Masked(rdram, addr);
        }

        std::string cString(const std::vector<uint8_t> &b, size_t start, size_t end)
        {
            end = std::min(end, b.size());
            std::string s;
            for (size_t i = start; i < end && b[i] != 0; ++i)
                s.push_back(static_cast<char>(b[i]));
            return s;
        }

        int csm1(int i) { return (i & ~0x18) | ((i & 0x08) << 1) | ((i & 0x10) >> 1); }

        // Checks whether a PNG file has an alpha channel (color type 4/6) or tRNS chunk by reading its IHDR/chunks.
        // DDS files are assumed valid (alpha handled by GPU format).
        bool imageCanHaveTransparency(const fs::path &path)
        {
            const std::string ext = lower(path.extension().string());
            if (ext == ".dds")
                return true;
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return true;
            uint8_t hdr[33]{};
            in.read(reinterpret_cast<char *>(hdr), sizeof(hdr));
            if (in.gcount() < 29)
                return true;
            static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
            if (std::memcmp(hdr, kSig, 8) != 0)
                return true;
            // IHDR starts at byte 8: len(4), "IHDR"(4), w(4), h(4), bitDepth(1), colorType(1) -> byte 25.
            const uint8_t colorType = hdr[25];
            if (colorType == 4u || colorType == 6u)
                return true;
            // Indexed / RGB PNGs may carry a tRNS chunk before IDAT.
            in.seekg(8);
            for (int guard = 0; guard < 32; ++guard)
            {
                uint8_t ch[8]{};
                if (!in.read(reinterpret_cast<char *>(ch), 8))
                    break;
                const uint32_t len = (uint32_t(ch[0]) << 24) | (uint32_t(ch[1]) << 16) | (uint32_t(ch[2]) << 8) | ch[3];
                if (std::memcmp(ch + 4, "tRNS", 4) == 0)
                    return true;
                if (std::memcmp(ch + 4, "IDAT", 4) == 0 || std::memcmp(ch + 4, "IEND", 4) == 0)
                    break;
                in.seekg(static_cast<std::streamoff>(len) + 4, std::ios::cur);
            }
            return false;
        }

        // Swizzles linear T4/T8 texels into GS 256-byte blocks matching gs_hw.cpp::appendReplacementHashLevel.
        bool computeTexelHash(const uint8_t *texels, uint32_t w, uint32_t h, int depth, uint64_t &outHash)
        {
            const uint32_t psm = depth == 4 ? kGsPsmT4 : kGsPsmT8;
            const uint32_t bw = depth == 4 ? 32u : 16u;
            const uint32_t bh = 16u;

            if (w < bw || h < bh)
            {
                std::vector<uint8_t> expanded;
                expanded.reserve(size_t(w) * h);
                if (depth == 8)
                {
                    expanded.assign(texels, texels + size_t(w) * h);
                }
                else
                {
                    for (uint32_t y = 0; y < h; ++y)
                        for (uint32_t x = 0; x < w; ++x)
                        {
                            const uint8_t byte = texels[(size_t(y) * w + x) >> 1];
                            expanded.push_back((x & 1u) ? (byte >> 4) : (byte & 0xFu));
                        }
                }
                outHash = render::textureHash(expanded.data(), expanded.size());
                return true;
            }

            // Compute minimal tbw in 64-pixel units (PS2 GS rule: tbw >= max(1, w / 64)).
            const uint32_t tbw = std::max<uint32_t>(1u, w / 64u);
            // Determine maximum VRAM block index touched so we allocate an exact scratch VRAM window.
            uint32_t maxBlock = 0;
            for (uint32_t y = 0; y < h; y += bh)
            {
                for (uint32_t x = 0; x < w; x += bw)
                {
                    uint32_t bit = 0, width = 0;
                    if (!GSMem::PixelBits(psm, 0u, tbw, x, y, bit, width))
                        return false;
                    maxBlock = std::max(maxBlock, bit >> 11);
                }
            }
            std::vector<uint8_t> vram(size_t(maxBlock + 1u) * 256u, 0);
            for (uint32_t y = 0; y < h; ++y)
            {
                for (uint32_t x = 0; x < w; ++x)
                {
                    uint32_t bit = 0, width = 0;
                    if (!GSMem::PixelBits(psm, 0u, tbw, x, y, bit, width))
                        return false;
                    const size_t byteIdx = bit >> 3;
                    if (byteIdx >= vram.size())
                        continue;
                    if (depth == 8)
                    {
                        vram[byteIdx] = texels[size_t(y) * w + x];
                    }
                    else
                    {
                        const uint8_t b = texels[(size_t(y) * w + x) >> 1];
                        const uint8_t nib = (x & 1u) ? (b >> 4) : (b & 0xFu);
                        if (bit & 4u)
                            vram[byteIdx] = static_cast<uint8_t>((vram[byteIdx] & 0x0Fu) | (nib << 4));
                        else
                            vram[byteIdx] = static_cast<uint8_t>((vram[byteIdx] & 0xF0u) | nib);
                    }
                }
            }

            std::vector<uint8_t> hashBytes;
            hashBytes.reserve((size_t(w) / bw) * (size_t(h) / bh) * 256u);
            for (uint32_t y = 0; y < h; y += bh)
            {
                for (uint32_t x = 0; x < w; x += bw)
                {
                    uint32_t bit = 0, width = 0;
                    if (!GSMem::PixelBits(psm, 0u, tbw, x, y, bit, width))
                        return false;
                    const uint8_t *p = vram.data() + size_t(bit >> 11) * 256u;
                    hashBytes.insert(hashBytes.end(), p, p + 256);
                }
            }
            outHash = render::textureHash(hashBytes.data(), hashBytes.size());
            return true;
        }

        struct IndexState
        {
            std::mutex mutex;
            bool discScanned = false;
            std::unordered_set<std::string> indexedDicts;
            std::vector<IndexedTexture> textures;
            std::unordered_map<std::string, std::vector<size_t>> byName;      // texName -> indices
            std::unordered_map<std::string, std::vector<size_t>> byDictAndTex; // "dict/tex" -> indices
            size_t lastResolved = 0;
            size_t lastRejectedAlpha = 0;
        };

        IndexState &state()
        {
            static IndexState s;
            return s;
        }

        void addEntriesLocked(IndexState &st, const std::string &dictName, const std::vector<IndexedTexture> &entries)
        {
            st.indexedDicts.insert(lower(dictName));
            for (const IndexedTexture &e : entries)
            {
                const size_t idx = st.textures.size();
                st.textures.push_back(e);
                st.byName[e.name].push_back(idx);
                st.byDictAndTex[e.dict + "/" + e.name].push_back(idx);
            }
        }
    } // namespace

    bool isPcsx2HashStem(const std::string &stem)
    {
        const size_t a = stem.find('-');
        if (a == std::string::npos)
            return false;
        const size_t b = stem.find('-', a + 1);
        auto isHex = [](std::string_view sv) {
            if (sv.empty())
                return false;
            uint64_t v = 0;
            const auto r = std::from_chars(sv.data(), sv.data() + sv.size(), v, 16);
            return r.ec == std::errc{} && r.ptr == sv.data() + sv.size();
        };
        if (!isHex(std::string_view(stem).substr(0, a)))
            return false;
        if (b != std::string::npos && !isHex(std::string_view(stem).substr(a + 1, b - a - 1)))
            return false;
        return isHex(std::string_view(stem).substr((b == std::string::npos ? a : b) + 1));
    }

    size_t parseXtx(const std::string &dictName, const std::vector<uint8_t> &d, std::vector<IndexedTexture> &out)
    {
        if (d.size() < 0x40 || u32le(d, 0) != 0x00746578u)
            return 0;
        const std::string dict = lower(dictName);
        size_t added = 0;
        uint32_t link = u32le(d, 0x28);
        for (int guard = 0; link && link != 0x28 && guard < 4096; ++guard)
        {
            if (link < 8 || link + 4 > d.size())
                break;
            const uint32_t tex = link - 8u;
            const uint32_t ras = u32le(d, tex);
            if (ras == 0 || ras + 16u > d.size())
                break;
            const uint32_t texelsOff = u32le(d, ras + 8u);
            const uint32_t flags = u32le(d, ras + 12u);
            const uint32_t tw = flags & 63u;
            const uint32_t th = (flags >> 6) & 63u;
            const int depth = static_cast<int>((flags >> 12) & 63u);
            const uint32_t nextLink = u32le(d, link);
            link = nextLink;

            if ((depth != 4 && depth != 8) || tw > 11u || th > 11u)
                continue;
            const uint32_t w = 1u << tw;
            const uint32_t h = 1u << th;
            const size_t texelBytes = size_t(w) * h * static_cast<size_t>(depth) / 8u;
            const size_t palEntries = depth == 4 ? 16u : 256u;
            const size_t palBytes = palEntries * 4u;
            if (texelsOff + texelBytes + palBytes > d.size())
                continue;

            const std::string texName = lower(cString(d, tex + 16u, tex + 48u));
            if (texName.empty())
                continue;

            const uint8_t *texPtr = d.data() + texelsOff;
            const uint8_t *palPtr = texPtr + texelBytes;

            // Expand palette in linear index order (undoing CSM1 for 8-bit) to match gs_hw.cpp::replacementPalette.
            std::vector<uint32_t> palRgba(palEntries, 0);
            bool hasTrans = false;
            for (size_t i = 0; i < palEntries; ++i)
            {
                const size_t srcIdx = (depth == 8) ? static_cast<size_t>(csm1(static_cast<int>(i))) : i;
                const uint8_t r = palPtr[srcIdx * 4 + 0];
                const uint8_t g = palPtr[srcIdx * 4 + 1];
                const uint8_t b = palPtr[srcIdx * 4 + 2];
                const uint8_t a = palPtr[srcIdx * 4 + 3];
                // GS alpha: 128 = opaque (255 in decoded RGBA). Any entry below 126 indicates partial/full transparency.
                if (a < 126u)
                    hasTrans = true;
                const uint32_t decA = std::min<uint32_t>(255u, uint32_t(a) * 2u);
                palRgba[i] = uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (decA << 24);
            }
            const uint64_t palHash = render::textureHash(palRgba.data(), palRgba.size() * 4u);
            uint64_t pxHash = 0;
            if (!computeTexelHash(texPtr, w, h, depth, pxHash))
                continue;

            const uint32_t psm = depth == 4 ? kGsPsmT4 : kGsPsmT8;
            const uint32_t bits = psm | (tw << 6) | (th << 10);
            out.push_back(IndexedTexture{dict, texName, pxHash, palHash, bits, w, h, static_cast<uint8_t>(depth), hasTrans});
            ++added;
        }
        return added;
    }

    size_t indexXtxBuffer(const std::string &dictName, const std::vector<uint8_t> &xtxBytes)
    {
        if (!vcs_env::defaultOn("VCS_TEXMOD"))
            return 0;
        std::vector<IndexedTexture> parsed;
        const size_t n = parseXtx(dictName, xtxBytes, parsed);
        if (!n)
            return 0;
        IndexState &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        addEntriesLocked(st, dictName, parsed);
        return n;
    }

    void indexDiscFromGuestTables(const uint8_t *rdram)
    {
        if (!rdram || !vcs_env::defaultOn("VCS_TEXMOD"))
            return;
        IndexState &st = state();
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            if (st.discScanned)
                return;
        }
        IPS2DiscImage *disc = ps2_disc::image();
        if (!disc)
            return;

        const uint32_t streamingOwner = rd32(rdram, kStreaming);
        const uint32_t count = rd32(rdram, kFileCount);
        const uint32_t pool = rd32(rdram, kTxdPool);
        if (!streamingOwner || !pool || !count || count > 4096u)
            return;
        const uint32_t streaming = rd32(rdram, streamingOwner + 200u);
        const uint32_t base = rd32(rdram, streamingOwner + 8u);
        const uint32_t items = rd32(rdram, pool);
        const uint32_t poolSize = rd32(rdram, pool + 8u);
        if (!streaming || !items || !poolSize || poolSize > 4096u)
            return;

        uint32_t imgLsn = 0, imgSectors = 0;
        for (uint32_t i = 0; i < count && !imgLsn; ++i)
        {
            const uint32_t entry = kFileTable + i * 16u;
            const uint32_t namePtr = rd32(rdram, entry);
            const std::string text = vcs_guest::readCString(rdram, namePtr, 48u);
            if (text.find("GTA3PS2.IMG") != std::string::npos)
            {
                imgLsn = rd32(rdram, entry + 8u);
                imgSectors = (rd32(rdram, entry + 12u) + 2047u) / 2048u;
            }
        }
        if (!imgLsn || !imgSectors)
            return;

        std::vector<std::pair<std::string, std::vector<IndexedTexture>>> batch;
        size_t totalTex = 0;
        std::vector<uint8_t> buf;
        for (uint32_t i = 0; i < poolSize; ++i)
        {
            const uint32_t resIdx = base + i;
            if (resIdx >= kResources)
                break;
            const uint32_t off = rd32(rdram, streaming + resIdx * 0x18u + 0x10u);
            const uint32_t sec = rd32(rdram, streaming + resIdx * 0x18u + 0x14u);
            if (off == 0xFFFFFFFFu || !sec || off + sec > imgSectors || sec > 4096u)
                continue;
            const std::string name = vcs_guest::readCString(rdram, items + i * kTxdItem + 8u, 20u);
            if (name.empty())
                continue;
            buf.resize(size_t(sec) * 2048u);
            if (!disc->readBytes(uint64_t(imgLsn + off) * 2048u, static_cast<uint32_t>(buf.size()), buf.data()))
                continue;
            std::vector<IndexedTexture> parsed;
            if (const size_t n = parseXtx(name, buf, parsed); n > 0)
            {
                totalTex += n;
                batch.emplace_back(name, std::move(parsed));
            }
        }

        std::lock_guard<std::mutex> lock(st.mutex);
        if (st.discScanned)
            return;
        st.discScanned = true;
        for (const auto &[dict, entries] : batch)
            addEntriesLocked(st, dict, entries);
        std::fprintf(stderr, "[texmod] indexed %zu disc .xtx dictionaries (%zu textures)\n", batch.size(), totalTex);
    }

    std::vector<render::TextureReplacements::NamedEntry> resolveMods(const std::vector<ModSource> &mods)
    {
        std::vector<render::TextureReplacements::NamedEntry> out;
        if (!vcs_env::defaultOn("VCS_TEXMOD"))
            return out;
        const bool alphaCheck = vcs_env::defaultOn("VCS_TEXMOD_ALPHA_CHECK");

        IndexState &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        st.lastResolved = 0;
        st.lastRejectedAlpha = 0;
        if (st.textures.empty())
            return out;

        for (const ModSource &mod : mods)
        {
            std::error_code ec;
            std::vector<fs::path> files;
            for (fs::recursive_directory_iterator it(mod.root, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec))
            {
                if (it->is_directory(ec))
                {
                    const std::string fn = lower(utf8(it->path().filename()));
                    if (fn == "dumps" || fn == "replacements")
                        it.disable_recursion_pending();
                }
                else if (it->is_regular_file(ec))
                {
                    const std::string ext = lower(it->path().extension().string());
                    if (ext == ".png" || ext == ".dds")
                        files.push_back(it->path());
                }
            }
            std::sort(files.begin(), files.end());

            for (const fs::path &file : files)
            {
                const std::string stem = lower(utf8(file.stem()));
                if (stem.empty() || isPcsx2HashStem(stem))
                    continue;

                // Scoped replacement: `<dict>.txd/<tex>.png` or `<dict>.xtx/<tex>.png`
                const std::string parent = lower(utf8(file.parent_path().filename()));
                std::string scopeDict;
                if (parent.size() > 4 && (parent.ends_with(".txd") || parent.ends_with(".xtx")))
                    scopeDict = parent.substr(0, parent.size() - 4);

                const std::vector<size_t> *matches = nullptr;
                if (!scopeDict.empty())
                {
                    const auto it = st.byDictAndTex.find(scopeDict + "/" + stem);
                    if (it != st.byDictAndTex.end())
                        matches = &it->second;
                }
                else
                {
                    const auto it = st.byName.find(stem);
                    if (it != st.byName.end())
                        matches = &it->second;
                }
                if (!matches || matches->empty())
                    continue;

                const bool imgHasAlpha = !alphaCheck || imageCanHaveTransparency(file);
                for (const size_t idx : *matches)
                {
                    const IndexedTexture &tex = st.textures[idx];
                    if (alphaCheck && tex.hasTransparency && !imgHasAlpha)
                    {
                        ++st.lastRejectedAlpha;
                        continue;
                    }
                    // Scoped entries receive a slight priority boost (+1) over loose global ones from the same mod.
                    out.push_back(render::TextureReplacements::NamedEntry{
                        tex.pixels, tex.palette, tex.bits, file, mod.priority + (scopeDict.empty() ? 0 : 1), true});
                    ++st.lastResolved;
                }
            }
        }
        return out;
    }

    void installControlCommand()
    {
        ps2control::addCommand("texmod", [](const std::string &args, ps2control::Reply reply) {
            const Stats s = stats();
            if (args.rfind("lookup ", 0) == 0)
            {
                const std::string key = lower(args.substr(7));
                IndexState &st = state();
                std::lock_guard<std::mutex> lock(st.mutex);
                const auto it = (key.find('/') != std::string::npos) ? st.byDictAndTex.find(key) : st.byName.find(key);
                const auto &mapRef = (key.find('/') != std::string::npos) ? st.byDictAndTex : st.byName;
                if (it == mapRef.end() || it->second.empty())
                    return reply("ok matches=0");
                const IndexedTexture &t = st.textures[it->second.front()];
                char buf[192];
                std::snprintf(buf, sizeof(buf), "ok matches=%zu first=%s/%s %llx-%llx-%08x %ux%u %ubpp",
                              it->second.size(), t.dict.c_str(), t.name.c_str(),
                              static_cast<unsigned long long>(t.pixels), static_cast<unsigned long long>(t.palette),
                              t.bits, t.width, t.height, t.depth);
                return reply(buf);
            }
            char buf[192];
            std::snprintf(buf, sizeof(buf), "ok enabled=%d dicts=%zu textures=%zu resolved=%zu rejected_alpha=%zu",
                          s.enabled ? 1 : 0, s.indexedDicts, s.indexedTextures, s.resolvedEntries, s.rejectedAlpha);
            reply(buf);
        });
    }

    void clearIndex()
    {
        IndexState &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        st.discScanned = false;
        st.indexedDicts.clear();
        st.textures.clear();
        st.byName.clear();
        st.byDictAndTex.clear();
        st.lastResolved = 0;
        st.lastRejectedAlpha = 0;
    }

    Stats stats()
    {
        IndexState &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        return Stats{st.indexedDicts.size(), st.textures.size(), st.lastResolved, st.lastRejectedAlpha,
                     vcs_env::defaultOn("VCS_TEXMOD")};
    }
} // namespace vcs::texmod
