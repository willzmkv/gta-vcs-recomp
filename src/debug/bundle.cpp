// [vcs][sa] Scrubbed debug bundle (.zip) writer implementation (Master Plan Task 6.1).
#include "debug/bundle.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace vcs_debug
{
    namespace
    {
        std::string lowerAscii(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return s;
        }

        void put16(std::vector<uint8_t> &b, uint16_t v)
        {
            b.push_back(static_cast<uint8_t>(v & 0xFFu));
            b.push_back(static_cast<uint8_t>(v >> 8));
        }

        void put32(std::vector<uint8_t> &b, uint32_t v)
        {
            b.push_back(static_cast<uint8_t>(v & 0xFFu));
            b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
            b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
            b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
        }

        fs::path u8Path(const std::string &s)
        {
            return fs::path(std::u8string_view(reinterpret_cast<const char8_t *>(s.data()), s.size()));
        }

        bool readBytes(const std::string &path, std::vector<uint8_t> &out)
        {
            std::ifstream in(u8Path(path), std::ios::binary | std::ios::ate);
            if (!in)
                return false;
            const auto sz = in.tellg();
            if (sz < 0 || sz > 64 * 1024 * 1024)
                return false;
            out.resize(static_cast<size_t>(sz));
            in.seekg(0);
            return sz == 0 || bool(in.read(reinterpret_cast<char *>(out.data()), out.size()));
        }
    } // namespace

    std::string megabytesText(size_t bytes)
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.1f MB", double(bytes) / 1048576.0);
        return buf;
    }

    std::vector<Item> itemsFromFolder(const std::string &dir, const std::string &prefix)
    {
        std::vector<Item> out;
        std::error_code ec;
        const fs::path root = u8Path(dir);
        if (!fs::is_directory(root, ec))
            return out;
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            if (it->is_regular_file(ec))
                files.push_back(it->path());
        }
        std::sort(files.begin(), files.end());
        for (const fs::path &p : files)
        {
            const std::string ext = lowerAscii(p.extension().string());
            Item::Kind kind = Item::Text;
            if (ext == ".txt" || ext == ".log" || ext == ".json" || ext == ".csv" || ext == ".md")
                kind = Item::Text;
            else if (ext == ".ini")
                kind = Item::Ini;
            else if (ext == ".png")
                kind = Item::Binary;
            else
                continue;
            const auto rel = fs::relative(p, root, ec);
            if (ec)
                continue;
            const auto uRel = rel.generic_u8string();
            const std::string relStr(uRel.begin(), uRel.end());
            if (!allowedName(relStr))
                continue;
            const auto uFull = p.u8string();
            out.push_back({prefix + relStr, std::string(uFull.begin(), uFull.end()), kind});
        }
        return out;
    }

    bool writeZip(const std::string &path, const std::vector<Entry> &entries, DeflateFn deflate, std::string &error)
    {
        std::vector<uint8_t> zip;
        struct CdRec
        {
            std::string name;
            uint16_t method;
            uint32_t crc;
            uint32_t compSize;
            uint32_t uncompSize;
            uint32_t localOffset;
        };
        std::vector<CdRec> cd;
        cd.reserve(entries.size());

        for (const Entry &e : entries)
        {
            const uint32_t crc = vcs_util::crc32(e.data.data(), e.data.size());
            std::vector<uint8_t> comp;
            uint16_t method = 0; // STORE
            const uint8_t *payload = e.data.data();
            size_t payloadSize = e.data.size();
            if (!e.store && deflate && !e.data.empty() && deflate(e.data.data(), e.data.size(), comp) && comp.size() < e.data.size())
            {
                method = 8; // DEFLATE
                payload = comp.data();
                payloadSize = comp.size();
            }

            const uint32_t localOff = static_cast<uint32_t>(zip.size());
            put32(zip, 0x04034B50u); // local file header
            put16(zip, 20);
            put16(zip, 0x0800); // UTF-8
            put16(zip, method);
            put16(zip, 0);
            put16(zip, 0);
            put32(zip, crc);
            put32(zip, static_cast<uint32_t>(payloadSize));
            put32(zip, static_cast<uint32_t>(e.data.size()));
            put16(zip, static_cast<uint16_t>(e.name.size()));
            put16(zip, 0);
            zip.insert(zip.end(), e.name.begin(), e.name.end());
            zip.insert(zip.end(), payload, payload + payloadSize);

            cd.push_back({e.name, method, crc, static_cast<uint32_t>(payloadSize), static_cast<uint32_t>(e.data.size()), localOff});
        }

        const uint32_t cdStart = static_cast<uint32_t>(zip.size());
        for (const CdRec &r : cd)
        {
            put32(zip, 0x02014B50u); // central directory header
            put16(zip, 20);
            put16(zip, 20);
            put16(zip, 0x0800);
            put16(zip, r.method);
            put16(zip, 0);
            put16(zip, 0);
            put32(zip, r.crc);
            put32(zip, r.compSize);
            put32(zip, r.uncompSize);
            put16(zip, static_cast<uint16_t>(r.name.size()));
            put16(zip, 0);
            put16(zip, 0);
            put16(zip, 0);
            put16(zip, 0);
            put32(zip, 0);
            put32(zip, r.localOffset);
            zip.insert(zip.end(), r.name.begin(), r.name.end());
        }
        const uint32_t cdSize = static_cast<uint32_t>(zip.size()) - cdStart;
        put32(zip, 0x06054B50u); // EOCD
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, static_cast<uint16_t>(cd.size()));
        put16(zip, static_cast<uint16_t>(cd.size()));
        put32(zip, cdSize);
        put32(zip, cdStart);
        put16(zip, 0);

        const fs::path dst = u8Path(path);
        const fs::path part = dst.string() + ".part";
        std::error_code ec;
        fs::create_directories(dst.parent_path(), ec);
        {
            std::ofstream out(part, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                error = "cannot create " + path;
                return false;
            }
            out.write(reinterpret_cast<const char *>(zip.data()), static_cast<std::streamsize>(zip.size()));
            if (!out.good())
            {
                error = "failed writing " + path;
                return false;
            }
        }
        fs::rename(part, dst, ec);
        if (ec)
        {
            error = "failed finalizing " + path + ": " + ec.message();
            return false;
        }
        return true;
    }

    Result makeBundle(const std::string &zipPath, const std::vector<Item> &items, const Options &options)
    {
        Result res;
        std::vector<Entry> entries;
        size_t totalBytes = 0;

        for (const Item &it : items)
        {
            if (!allowedName(it.name) || !allowedName(it.path))
            {
                res.notes.push_back("skipped blocked file: " + it.name);
                continue;
            }
            std::vector<uint8_t> raw;
            if (!readBytes(it.path, raw))
                continue;

            if (it.kind == Item::Binary)
            {
                if (totalBytes + raw.size() > options.maxBytes)
                {
                    res.notes.push_back("omitted image (size budget): " + it.name);
                    continue;
                }
                totalBytes += raw.size();
                entries.push_back({it.name, std::move(raw), true});
            }
            else
            {
                std::string text(reinterpret_cast<const char *>(raw.data()), raw.size());
                if (text.size() > options.textTail)
                {
                    const size_t cut = text.size() - options.textTail;
                    text = "[... " + std::to_string(cut) + " bytes cut ...]\n" + text.substr(cut);
                    res.notes.push_back("trimmed front of " + it.name);
                }
                const std::string scrubbed = (it.kind == Item::Ini) ? scrubIni(text, options.rules)
                                                                    : scrub(text, options.rules);
                std::vector<uint8_t> bytes(scrubbed.begin(), scrubbed.end());
                totalBytes += bytes.size();
                entries.push_back({it.name, std::move(bytes), false});
            }
        }

        // Prepend MANIFEST.txt describing every bundled file.
        std::ostringstream manifest;
        manifest << options.title << "\n";
        if (!options.intro.empty())
            manifest << scrub(options.intro, options.rules) << "\n";
        manifest << "\nFiles (" << entries.size() << "):\n";
        for (const Entry &e : entries)
            manifest << "  " << e.name << " (" << e.data.size() << " bytes)\n";
        if (!res.notes.empty())
        {
            manifest << "\nNotes:\n";
            for (const std::string &n : res.notes)
                manifest << "  - " << n << "\n";
        }
        const std::string mtext = manifest.str();
        entries.insert(entries.begin(), Entry{"MANIFEST.txt", std::vector<uint8_t>(mtext.begin(), mtext.end()), false});

        for (const Entry &e : entries)
            res.files.emplace_back(e.name, e.data.size());

        if (!writeZip(zipPath, entries, options.deflate, res.error))
            return res;

        std::error_code ec;
        res.zipBytes = static_cast<size_t>(fs::file_size(u8Path(zipPath), ec));
        res.ok = true;
        return res;
    }
} // namespace vcs_debug
