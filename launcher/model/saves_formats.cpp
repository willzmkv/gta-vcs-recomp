// [vcs][sa] PS2 save container formats (.psu, .max LZARI, .ps2 memory card image) implementation.
#include "saves_formats.h"

#include "util/bytes.h"

#include <cstddef>
#include <algorithm>
#include <cstring>

namespace launcher::savesnative::formats
{
    namespace
    {
        constexpr uint16_t kDirMode = 0x8427u;
        constexpr uint16_t kFileMode = 0x8497u;
        constexpr uint16_t kHiddenDotDot = 0xA426u;
        constexpr size_t kEntry = 512u;
        constexpr size_t kMaxItems = 600u;
        constexpr uint64_t kMaxFile = 16ull << 20;
        constexpr size_t kMaxHeader = 0x5Cu;
        constexpr uint64_t kMaxUnpacked = 32ull << 20;

        void putStamp(uint8_t *p, const std::string &stamp)
        {
            auto two = [&](size_t at) {
                return stamp.size() >= at + 2 ? (stamp[at] - '0') * 10 + (stamp[at + 1] - '0') : 0;
            };
            const int year = stamp.size() >= 4 ? two(0) * 100 + two(2) : 2000;
            p[0] = 0;
            p[1] = static_cast<uint8_t>(two(12));
            p[2] = static_cast<uint8_t>(two(10));
            p[3] = static_cast<uint8_t>(two(8));
            p[4] = static_cast<uint8_t>(std::max(1, two(6)));
            p[5] = static_cast<uint8_t>(std::max(1, two(4)));
            p[6] = static_cast<uint8_t>(year & 0xFF);
            p[7] = static_cast<uint8_t>(year >> 8);
        }

        std::vector<uint8_t> dirEntry(uint16_t mode, uint32_t length, uint32_t cluster, uint32_t index,
                                      const std::string &name, const std::string &stamp)
        {
            std::vector<uint8_t> e(kEntry, 0);
            e[0] = static_cast<uint8_t>(mode & 0xFFu);
            e[1] = static_cast<uint8_t>(mode >> 8);
            for (int i = 0; i < 4; ++i)
            {
                e[4 + i] = static_cast<uint8_t>(length >> (8 * i));
                e[0x10 + i] = static_cast<uint8_t>(cluster >> (8 * i));
                e[0x14 + i] = static_cast<uint8_t>(index >> (8 * i));
            }
            putStamp(&e[8], stamp);
            putStamp(&e[0x18], stamp);
            std::memcpy(&e[0x40], name.data(), std::min<size_t>(name.size(), kNameMax));
            return e;
        }

        bool checkNames(const std::string &folder, const std::vector<Item> &items, std::string &why)
        {
            auto bad = [&](const std::string &n) {
                if (n.empty() || n.size() > kNameMax || n == "." || n == ".." ||
                    n.find('/') != std::string::npos || n.find('\\') != std::string::npos)
                {
                    why = "the name \"" + n + "\" does not fit a PS2 card (at most " + std::to_string(kNameMax) + " chars)";
                    return true;
                }
                return false;
            };
            if (bad(folder))
                return false;
            for (const Item &i : items)
                if (bad(i.name))
                    return false;
            if (items.size() > kMaxItems)
            {
                why = "too many files";
                return false;
            }
            return true;
        }

        class Lzari
        {
        public:
            Lzari(const uint8_t *data, size_t size) : m_data(data), m_size(size) {}

            bool decode(size_t outSize, std::vector<uint8_t> &out)
            {
                startModel();
                for (unsigned i = 0; i < kM + 2; ++i)
                    m_buf = 2 * m_buf + bit();
                std::vector<uint8_t> text(kN, ' ');
                size_t r = kN - kF;
                out.clear();
                out.reserve(outSize);
                while (out.size() < outSize)
                {
                    const unsigned sym = decodeSym(m_symCum, kNChar);
                    if (!sym)
                        return false;
                    const unsigned c = m_symToChar[sym];
                    update(sym);
                    if (c < 256)
                    {
                        out.push_back(static_cast<uint8_t>(c));
                        text[r] = static_cast<uint8_t>(c);
                        r = (r + 1) & (kN - 1);
                        continue;
                    }
                    const unsigned pos = decodeSym(m_posCum, kN);
                    if (!pos)
                        return false;
                    const size_t from = (r + kN - (pos - 1) - 1) & (kN - 1);
                    for (unsigned k = 0, n = c - 255 + kThreshold; k < n; ++k)
                    {
                        const uint8_t b = text[(from + k) & (kN - 1)];
                        out.push_back(b);
                        text[r] = b;
                        r = (r + 1) & (kN - 1);
                    }
                }
                out.resize(outSize);
                return true;
            }

        private:
            static constexpr unsigned kN = 4096, kF = 60, kThreshold = 2, kNChar = 256 - kThreshold + kF, kM = 15;
            static constexpr int64_t kQ1 = int64_t(1) << kM, kQ2 = 2 * kQ1, kQ3 = 3 * kQ1, kQ4 = 4 * kQ1, kMaxCum = kQ1 - 1;
            const uint8_t *m_data;
            size_t m_size, m_bit = 0;
            int64_t m_buf = 0, m_low = 0, m_high = kQ4;
            unsigned m_symFreq[kNChar + 1] = {}, m_symCum[kNChar + 1] = {}, m_symToChar[kNChar + 1] = {}, m_charToSym[kNChar] = {};
            unsigned m_posCum[kN + 1] = {};

            int bit()
            {
                const size_t i = m_bit >> 3;
                const int b = i < m_size ? (m_data[i] >> (7 - (m_bit & 7))) & 1 : 0;
                ++m_bit;
                return b;
            }

            void startModel()
            {
                m_symCum[kNChar] = 0;
                for (unsigned sym = kNChar; sym >= 1; --sym)
                {
                    m_charToSym[sym - 1] = sym;
                    m_symToChar[sym] = sym - 1;
                    m_symFreq[sym] = 1;
                    m_symCum[sym - 1] = m_symCum[sym] + 1;
                }
                m_symFreq[0] = 0;
                m_posCum[kN] = 0;
                for (unsigned i = kN; i >= 1; --i)
                    m_posCum[i - 1] = m_posCum[i] + 10000 / (i + 200);
            }

            void update(unsigned sym)
            {
                if (m_symCum[0] >= kMaxCum)
                {
                    unsigned c = 0;
                    for (unsigned i = kNChar; i > 0; --i)
                    {
                        m_symCum[i] = c;
                        m_symFreq[i] = (m_symFreq[i] + 1) >> 1;
                        c += m_symFreq[i];
                    }
                    m_symCum[0] = c;
                }
                unsigned i = sym;
                while (m_symFreq[i] == m_symFreq[i - 1])
                    --i;
                if (i < sym)
                {
                    const unsigned ci = m_symToChar[i], cs = m_symToChar[sym];
                    m_symToChar[i] = cs;
                    m_symToChar[sym] = ci;
                    m_charToSym[ci] = sym;
                    m_charToSym[cs] = i;
                }
                ++m_symFreq[i];
                while (i-- > 0)
                    ++m_symCum[i];
            }

            unsigned decodeSym(const unsigned *cum, unsigned n)
            {
                const int64_t range = m_high - m_low;
                if (range <= 0 || cum[0] == 0)
                    return 0;
                const int64_t x = ((m_buf - m_low + 1) * cum[0] - 1) / range;
                unsigned i = 1, j = n;
                while (i < j)
                {
                    const unsigned k = (i + j) / 2;
                    if (static_cast<int64_t>(cum[k]) > x)
                        i = k + 1;
                    else
                        j = k;
                }
                m_high = m_low + range * cum[i - 1] / cum[0];
                m_low += range * cum[i] / cum[0];
                for (;;)
                {
                    if (m_low >= kQ2)
                    {
                        m_buf -= kQ2;
                        m_low -= kQ2;
                        m_high -= kQ2;
                    }
                    else if (m_low >= kQ1 && m_high <= kQ3)
                    {
                        m_buf -= kQ1;
                        m_low -= kQ1;
                        m_high -= kQ1;
                    }
                    else if (m_high > kQ2)
                        break;
                    m_low += m_low;
                    m_high += m_high;
                    m_buf = 2 * m_buf + bit();
                }
                return i;
            }
        };

        std::vector<uint8_t> stripEccIfPresent(const std::vector<uint8_t> &raw)
        {
            if (raw.size() != kCardEccBytes)
                return raw;
            std::vector<uint8_t> out(kCardBytes);
            constexpr size_t kPages = kCardBytes / 512u;
            for (size_t p = 0; p < kPages; ++p)
                std::memcpy(out.data() + p * 512u, raw.data() + p * 528u, 512u);
            return out;
        }
    } // namespace

    bool buildPsu(const std::string &folder, const std::vector<Item> &items, const std::string &stamp,
                  std::vector<uint8_t> &out, std::string &why)
    {
        if (!checkNames(folder, items, why))
            return false;
        out.clear();
        auto add = [&](const std::vector<uint8_t> &e) { out.insert(out.end(), e.begin(), e.end()); };
        add(dirEntry(kDirMode, static_cast<uint32_t>(items.size() + 2), 0, 0, folder, stamp));
        add(dirEntry(kDirMode, 0, 0, 0, ".", stamp));
        add(dirEntry(kDirMode, 0, 0, 0, "..", stamp));
        for (const Item &i : items)
        {
            add(dirEntry(kFileMode, static_cast<uint32_t>(i.data.size()), 0, 0, i.name, stamp));
            out.insert(out.end(), i.data.begin(), i.data.end());
            if (i.data.size() % 1024u)
                out.insert(out.end(), 1024u - i.data.size() % 1024u, 0);
        }
        return true;
    }

    bool looksLikePsu(const std::vector<uint8_t> &b)
    {
        if (b.size() < 3 * kEntry)
            return false;
        const unsigned mode = vcs_util::le16(b.data());
        const uint32_t count = vcs_util::le32(b.data() + 4);
        return (mode & 0x8020u) == 0x8020u && count >= 2 && count <= kMaxItems + 2 && b[0x40] != 0;
    }

    bool parsePsu(const std::vector<uint8_t> &b, std::string &folder, std::vector<Item> &items, std::string &why)
    {
        auto name = [&](size_t at) {
            const char *p = reinterpret_cast<const char *>(&b[at + 0x40]);
            return std::string(p, strnlen(p, 32));
        };
        if (!looksLikePsu(b))
        {
            why = "not a PS2 .psu save file";
            return false;
        }
        folder = name(0);
        const uint32_t count = vcs_util::le32(b.data() + 4);
        size_t pos = kEntry;
        items.clear();
        for (uint32_t i = 0; i < count; ++i)
        {
            if (pos + kEntry > b.size())
            {
                why = "damaged .psu file (truncated entry)";
                return false;
            }
            const unsigned mode = vcs_util::le16(&b[pos]);
            const uint32_t length = vcs_util::le32(&b[pos + 4]);
            const std::string n = name(pos);
            pos += kEntry;
            if (mode & 0x20u)
                continue;
            if (!(mode & 0x10u) || n.empty() || n.find('/') != std::string::npos || n.find('\\') != std::string::npos ||
                n == "." || n == "..")
            {
                why = "damaged .psu file (invalid file entry)";
                return false;
            }
            if (length > kMaxFile || pos + length > b.size())
            {
                why = "damaged .psu file (\"" + n + "\" is truncated)";
                return false;
            }
            items.push_back({n, std::vector<uint8_t>(b.begin() + static_cast<std::ptrdiff_t>(pos),
                                                     b.begin() + static_cast<std::ptrdiff_t>(pos + length))});
            pos += length;
            if (length % 1024u)
                pos += 1024u - length % 1024u;
        }
        return true;
    }

    bool looksLikeMax(const std::vector<uint8_t> &b)
    {
        return b.size() > kMaxHeader && std::memcmp(b.data(), "Ps2PowerSave", 12) == 0;
    }

    bool parseMax(const std::vector<uint8_t> &b, std::string &folder, std::vector<Item> &items, std::string &why)
    {
        if (!looksLikeMax(b))
        {
            why = "not a PS2 Max Drive (.max) save";
            return false;
        }
        const char *fn = reinterpret_cast<const char *>(&b[0x10]);
        folder.assign(fn, strnlen(fn, 32));
        const uint32_t count = vcs_util::le32(&b[0x54]);
        const uint64_t unpacked = vcs_util::le32(&b[0x58]);
        if (count == 0 || count > kMaxItems || unpacked == 0 || unpacked > kMaxUnpacked)
        {
            why = "damaged .max file (bad header)";
            return false;
        }
        std::vector<uint8_t> d;
        if (!Lzari(b.data() + kMaxHeader, b.size() - kMaxHeader).decode(static_cast<size_t>(unpacked), d))
        {
            why = "damaged .max file (LZARI decode failed)";
            return false;
        }
        size_t pos = 0;
        items.clear();
        for (uint32_t i = 0; i < count; ++i)
        {
            if (pos + 36 > d.size())
            {
                why = "damaged .max file (truncated file record)";
                return false;
            }
            const uint32_t length = vcs_util::le32(&d[pos]);
            const char *p = reinterpret_cast<const char *>(&d[pos + 4]);
            const std::string n(p, strnlen(p, 32));
            if (n.empty() || n.find('/') != std::string::npos || n.find('\\') != std::string::npos ||
                n == "." || n == ".." || length > kMaxFile || pos + 36 + length > d.size())
            {
                why = "damaged .max file (invalid entry name or size)";
                return false;
            }
            items.push_back({n, std::vector<uint8_t>(d.begin() + static_cast<std::ptrdiff_t>(pos + 36),
                                                     d.begin() + static_cast<std::ptrdiff_t>(pos + 36 + length))});
            const size_t end = pos + 36 + length;
            pos = end + (8 + 16 - end % 16) % 16;
        }
        return true;
    }

    bool buildCardImage(const std::string &folder, const std::vector<Item> &items, const std::string &stamp,
                        std::vector<uint8_t> &out, std::string &why)
    {
        if (!checkNames(folder, items, why))
            return false;
        constexpr uint32_t kCs = 1024, kClusters = 8192, kIfc = 8, kFat0 = 9, kFatCount = 32, kAllocOffset = 41, kAllocEnd = 8135;
        out.assign(kCardBytes, 0xFF);
        auto put32 = [&](size_t at, uint32_t v) {
            for (int i = 0; i < 4; ++i)
                out[at + i] = static_cast<uint8_t>(v >> (8 * i));
        };
        auto put16 = [&](size_t at, uint32_t v) {
            out[at] = static_cast<uint8_t>(v);
            out[at + 1] = static_cast<uint8_t>(v >> 8);
        };

        const char magic[] = "Sony PS2 Memory Card Format 1.2.0.0";
        std::memset(&out[0], 0, 0x28);
        std::memcpy(&out[0], magic, sizeof(magic) - 1);
        put16(0x28, 512);
        put16(0x2A, 2);
        put16(0x2C, 16);
        put16(0x2E, 0);
        put32(0x30, kClusters);
        put32(0x34, kAllocOffset);
        put32(0x38, kAllocEnd);
        put32(0x3C, 0);
        put32(0x40, 1023);
        put32(0x44, 1022);
        std::memset(&out[0x48], 0, 8);
        for (int i = 0; i < 32; ++i)
            put32(0x50 + 4 * i, i == 0 ? kIfc : 0xFFFFFFFFu);
        out[0x150] = 2;
        out[0x151] = 0x2B;

        std::vector<uint32_t> fat(kAllocEnd, 0x7FFFFFFFu);
        uint32_t next = 0;
        bool full = false;
        auto alloc = [&](uint32_t n) {
            const uint32_t first = next;
            if (next + n > kAllocEnd)
            {
                full = true;
                return 0u;
            }
            for (uint32_t i = 0; i < n; ++i)
                fat[first + i] = i + 1 == n ? 0xFFFFFFFFu : 0x80000000u | (first + i + 1);
            next += n;
            return first;
        };
        auto write = [&](uint32_t first, const std::vector<uint8_t> &data) {
            uint32_t c = first;
            for (size_t off = 0;; off += kCs)
            {
                const size_t at = static_cast<size_t>(kAllocOffset + c) * kCs;
                std::fill(out.begin() + static_cast<std::ptrdiff_t>(at), out.begin() + static_cast<std::ptrdiff_t>(at + kCs), 0);
                if (off < data.size())
                    std::copy(data.begin() + static_cast<std::ptrdiff_t>(off),
                              data.begin() + static_cast<std::ptrdiff_t>(std::min(data.size(), off + kCs)),
                              out.begin() + static_cast<std::ptrdiff_t>(at));
                if (off + kCs >= data.size())
                    break;
                c = fat[c] & 0x7FFFFFFFu;
            }
        };
        auto clustersFor = [&](size_t bytes) { return static_cast<uint32_t>(std::max<size_t>(1, (bytes + kCs - 1) / kCs)); };
        auto add = [](std::vector<uint8_t> &to, const std::vector<uint8_t> &e) { to.insert(to.end(), e.begin(), e.end()); };

        const uint32_t folderEntries = static_cast<uint32_t>(items.size() + 2);
        const uint32_t rootAt = alloc(clustersFor(3 * kEntry));
        const uint32_t folderAt = alloc(clustersFor(folderEntries * kEntry));
        std::vector<uint8_t> folderDir;
        add(folderDir, dirEntry(kDirMode, folderEntries, rootAt, 2, ".", stamp));
        add(folderDir, dirEntry(kDirMode, 3, rootAt, 0, "..", stamp));
        for (const Item &i : items)
        {
            const uint32_t at = alloc(clustersFor(i.data.size()));
            if (full)
                break;
            write(at, i.data);
            add(folderDir, dirEntry(kFileMode, static_cast<uint32_t>(i.data.size()), at, 0, i.name, stamp));
        }
        if (full)
        {
            why = "the saves do not fit on an 8 MB memory card";
            return false;
        }
        write(folderAt, folderDir);
        std::vector<uint8_t> rootDir;
        add(rootDir, dirEntry(kDirMode, 3, 0, 0, ".", stamp));
        add(rootDir, dirEntry(kHiddenDotDot, 0, 0, 0, "..", stamp));
        add(rootDir, dirEntry(kDirMode, folderEntries, folderAt, 0, folder, stamp));
        write(rootAt, rootDir);

        std::fill(out.begin() + kIfc * kCs, out.begin() + (kIfc + 1) * kCs, 0xFF);
        for (uint32_t i = 0; i < kFatCount; ++i)
            put32(static_cast<size_t>(kIfc) * kCs + 4 * i, kFat0 + i);
        fat.resize(kFatCount * (kCs / 4), 0xFFFFFFFFu);
        for (size_t i = 0; i < fat.size(); ++i)
            put32(static_cast<size_t>(kFat0) * kCs + 4 * i, fat[i]);
        return true;
    }

    bool looksLikeCardImage(const std::vector<uint8_t> &bytes)
    {
        if (bytes.size() != kCardBytes && bytes.size() != kCardEccBytes)
            return false;
        return std::memcmp(bytes.data(), "Sony PS2 Memory Card Format ", 28) == 0;
    }

    bool parseCardImage(const std::vector<uint8_t> &bytes, const std::string &wantedFolder,
                        std::string &outFolder, std::vector<Item> &items, std::string &why)
    {
        if (!looksLikeCardImage(bytes))
        {
            why = "not a PS2 8 MB memory card (.ps2) image";
            return false;
        }
        const std::vector<uint8_t> card = stripEccIfPresent(bytes);
        const uint16_t pageLen = vcs_util::le16(card.data() + 0x28);
        const uint16_t pagesPerCluster = vcs_util::le16(card.data() + 0x2A);
        const uint32_t clusterSize = uint32_t(pageLen) * uint32_t(pagesPerCluster);
        const uint32_t allocOffset = vcs_util::le32(card.data() + 0x34);
        const uint32_t allocEnd = vcs_util::le32(card.data() + 0x38);
        const uint32_t rootCluster = vcs_util::le32(card.data() + 0x3C);
        if (clusterSize != 1024u || allocOffset >= 8192u || allocEnd == 0u || allocOffset + allocEnd > 8192u)
        {
            why = "unsupported PS2 memory card superblock geometry";
            return false;
        }

        // Read FAT entries through indirect FAT table at 0x50..0xCF.
        std::vector<uint32_t> fat;
        for (int i = 0; i < 32; ++i)
        {
            const uint32_t ifc = vcs_util::le32(card.data() + 0x50 + i * 4);
            if (ifc == 0xFFFFFFFFu || ifc >= 8192u)
                break;
            for (uint32_t j = 0; j < 256u; ++j)
            {
                const uint32_t fatCluster = vcs_util::le32(card.data() + size_t(ifc) * clusterSize + j * 4);
                if (fatCluster == 0xFFFFFFFFu || fatCluster >= 8192u)
                    break;
                for (uint32_t k = 0; k < 256u; ++k)
                    fat.push_back(vcs_util::le32(card.data() + size_t(fatCluster) * clusterSize + k * 4));
            }
        }
        if (fat.empty())
        {
            why = "empty FAT in memory card image";
            return false;
        }

        auto readChain = [&](uint32_t firstCluster, uint32_t byteLen, std::vector<uint8_t> &dest) -> bool {
            dest.clear();
            if (byteLen == 0)
                return true;
            dest.reserve(byteLen);
            uint32_t cur = firstCluster;
            size_t guard = 0;
            while (dest.size() < byteLen && guard++ < 8192u)
            {
                if (cur >= allocEnd || cur >= fat.size())
                    return false;
                const size_t at = size_t(allocOffset + cur) * clusterSize;
                if (at + clusterSize > card.size())
                    return false;
                const size_t take = std::min<size_t>(clusterSize, byteLen - dest.size());
                dest.insert(dest.end(), card.begin() + static_cast<std::ptrdiff_t>(at),
                            card.begin() + static_cast<std::ptrdiff_t>(at + take));
                const uint32_t next = fat[cur];
                if (next == 0xFFFFFFFFu || (next & 0x80000000u) == 0u)
                    break;
                cur = next & 0x7FFFFFFFu;
            }
            return dest.size() == byteLen;
        };

        // Read root directory entries.
        std::vector<uint8_t> rootHead;
        if (!readChain(rootCluster, kEntry, rootHead) || rootHead.size() < kEntry)
        {
            why = "cannot read root directory";
            return false;
        }
        const uint32_t rootCount = std::min<uint32_t>(vcs_util::le32(rootHead.data() + 4), 256u);
        std::vector<uint8_t> rootDir;
        if (!readChain(rootCluster, rootCount * kEntry, rootDir))
        {
            why = "truncated root directory";
            return false;
        }

        uint32_t foundCluster = 0xFFFFFFFFu, foundCount = 0;
        for (uint32_t i = 0; i < rootCount; ++i)
        {
            const uint8_t *e = rootDir.data() + size_t(i) * kEntry;
            const uint16_t mode = vcs_util::le16(e);
            if (!(mode & 0x8000u) || !(mode & 0x20u))
                continue;
            const char *p = reinterpret_cast<const char *>(e + 0x40);
            const std::string name(p, strnlen(p, 32));
            if (name == "." || name == "..")
                continue;
            if (wantedFolder.empty() || name == wantedFolder)
            {
                outFolder = name;
                foundCount = vcs_util::le32(e + 4);
                foundCluster = vcs_util::le32(e + 0x10);
                break;
            }
        }
        if (foundCluster == 0xFFFFFFFFu || foundCount > kMaxItems + 2)
        {
            why = wantedFolder.empty() ? "no save folder found in .ps2 image"
                                       : ("save folder \"" + wantedFolder + "\" not found in .ps2 image");
            return false;
        }

        std::vector<uint8_t> subDir;
        if (!readChain(foundCluster, foundCount * kEntry, subDir))
        {
            why = "truncated save folder in .ps2 image";
            return false;
        }

        items.clear();
        for (uint32_t i = 0; i < foundCount; ++i)
        {
            const uint8_t *e = subDir.data() + size_t(i) * kEntry;
            const uint16_t mode = vcs_util::le16(e);
            if (!(mode & 0x8000u) || !(mode & 0x10u))
                continue;
            const char *p = reinterpret_cast<const char *>(e + 0x40);
            const std::string name(p, strnlen(p, 32));
            if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
                name.find('\\') != std::string::npos)
                continue;
            const uint32_t len = vcs_util::le32(e + 4);
            const uint32_t cl = vcs_util::le32(e + 0x10);
            if (len > kMaxFile)
                continue;
            std::vector<uint8_t> data;
            if (!readChain(cl, len, data))
            {
                why = "damaged file \"" + name + "\" inside .ps2 image";
                return false;
            }
            items.push_back({name, std::move(data)});
        }
        return true;
    }
} // namespace launcher::savesnative::formats
