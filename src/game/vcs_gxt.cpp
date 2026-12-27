// See vcs_gxt.h.
#include "game/vcs_gxt.h"

#include "runtime/ps2_disc_image.h"

#include <cstring>

namespace vcs::gxt
{
    namespace
    {
        uint32_t u32(const std::vector<uint8_t> &d, size_t at)
        {
            uint32_t v = 0;
            if (at + 4 <= d.size())
                std::memcpy(&v, d.data() + at, 4);
            return v;
        }
        bool tagged(const std::vector<uint8_t> &d, size_t at, const char *tag) { return at + 8 <= d.size() && !std::memcmp(d.data() + at, tag, 4); }

        std::string name8(const uint8_t *p)
        {
            size_t n = 0;
            while (n < 8 && p[n])
                ++n;
            return {reinterpret_cast<const char *>(p), n};
        }

        void put32(std::vector<uint8_t> &out, uint32_t v)
        {
            for (int i = 0; i < 4; ++i)
                out.push_back(static_cast<uint8_t>(v >> (8 * i)));
        }
        void putTag(std::vector<uint8_t> &out, const char *tag) { out.insert(out.end(), tag, tag + 4); }
        void putName(std::vector<uint8_t> &out, const std::string &name)
        {
            for (size_t i = 0; i < 8; ++i)
                out.push_back(i < name.size() ? static_cast<uint8_t>(name[i]) : 0);
        }
    }

    bool parse(const std::vector<uint8_t> &d, File &out)
    {
        out.clear();
        if (!tagged(d, 0, "TABL"))
            return false;
        const size_t tables = u32(d, 4) / 12;
        for (size_t t = 0; t < tables; ++t)
        {
            const size_t entry = 8 + t * 12;
            if (entry + 12 > d.size())
                return false;
            const size_t keys = u32(d, entry + 8) + (t ? 8u : 0u);
            if (!tagged(d, keys, "TKEY"))
                return false;
            const size_t keyBytes = u32(d, keys + 4), data = keys + 8 + keyBytes;
            if (keyBytes > d.size() || !tagged(d, data, "TDAT"))
                return false;
            Table table;
            for (size_t e = keys + 8; e + 12 <= data; e += 12)
            {
                std::u16string s;
                for (size_t p = data + 8 + u32(d, e); p + 2 <= d.size(); p += 2)
                {
                    const char16_t ch = static_cast<char16_t>(d[p] | (d[p + 1] << 8));
                    if (!ch)
                        break;
                    s.push_back(ch);
                }
                table.emplace(name8(d.data() + e + 4), std::move(s));
            }
            out.emplace_back(name8(d.data() + entry), std::move(table));
        }
        return !out.empty() && out[0].first == "MAIN";
    }

    std::vector<uint8_t> build(const File &file)
    {
        std::vector<uint8_t> out, body;
        const uint32_t head = 8 + static_cast<uint32_t>(file.size()) * 12;
        putTag(out, "TABL");
        put32(out, head - 8);
        for (const auto &[name, table] : file)
        {
            putName(out, name);
            put32(out, head + static_cast<uint32_t>(body.size()));
            if (name != "MAIN")
                putName(body, name);
            std::vector<uint8_t> texts;
            putTag(body, "TKEY");
            put32(body, static_cast<uint32_t>(table.size()) * 12);
            for (const auto &[key, text] : table)
            {
                put32(body, static_cast<uint32_t>(texts.size()));
                putName(body, key);
                for (const char16_t c : text)
                {
                    texts.push_back(static_cast<uint8_t>(c));
                    texts.push_back(static_cast<uint8_t>(c >> 8));
                }
                texts.insert(texts.end(), 2, 0);
            }
            texts.resize((texts.size() + 3) & ~size_t(3)); // the next table's words stay on theirs
            putTag(body, "TDAT");
            put32(body, static_cast<uint32_t>(texts.size()));
            body.insert(body.end(), texts.begin(), texts.end());
        }
        out.insert(out.end(), body.begin(), body.end());
        return out;
    }

    std::vector<uint8_t> readDisc(const char *name)
    {
        IPS2DiscImage *disc = ps2_disc::image();
        uint32_t lsn = 0, size = 0;
        bool dir = false;
        if (!disc || !disc->findFile(std::string("cdrom0:\\") + name + ";1", lsn, size, dir) || dir || size < 64 || size > (8u << 20))
            return {};
        std::vector<uint8_t> d(size);
        if (!disc->readBytes(static_cast<uint64_t>(lsn) * 2048u, size, d.data()))
            return {};
        return d;
    }
}
