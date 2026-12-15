// [vcs][sa] Native VCS memory card save manager implementation (Master Plan Task 5.6).
#include "saves_native.h"
#include "saves_formats.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <set>

namespace fs = std::filesystem;

namespace launcher::savesnative
{
    namespace
    {
        std::string utf8(const fs::path &p)
        {
            const auto u = p.u8string();
            return std::string(u.begin(), u.end());
        }

        std::string nowStamp()
        {
            const std::time_t t = std::time(nullptr);
            std::tm tm{};
#if defined(_WIN32)
            gmtime_s(&tm, &t);
#else
            gmtime_r(&t, &tm);
#endif
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y%m%d%H%M%S", &tm);
            return buf;
        }

        bool readFile(const fs::path &p, std::vector<uint8_t> &out)
        {
            std::ifstream in(p, std::ios::binary | std::ios::ate);
            if (!in)
                return false;
            const auto sz = in.tellg();
            if (sz < 0 || sz > 32 * 1024 * 1024)
                return false;
            out.resize(static_cast<size_t>(sz));
            in.seekg(0);
            return sz == 0 || bool(in.read(reinterpret_cast<char *>(out.data()), out.size()));
        }

        bool writeFile(const fs::path &p, const std::vector<uint8_t> &data)
        {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
            std::ofstream out(p, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            if (!data.empty())
                out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
            return out.good();
        }

        bool isHeaderEntry(const std::string &name)
        {
            return name == "icon.sys" || name == "vcsicon.ico" || name == kSaveFolder;
        }

        std::vector<formats::Item> readSaveFolderItems(const fs::path &saveDir)
        {
            std::vector<formats::Item> out;
            std::error_code ec;
            if (!fs::is_directory(saveDir, ec))
                return out;

            // Emit header files in strict VCS order first, then slot files sorted deterministically.
            const char *kFixed[3] = {"icon.sys", "vcsicon.ico", kSaveFolder};
            std::set<std::string> emitted;
            for (const char *fixed : kFixed)
            {
                std::vector<uint8_t> data;
                if (readFile(saveDir / fixed, data))
                {
                    out.push_back({fixed, std::move(data)});
                    emitted.insert(fixed);
                }
            }
            std::vector<fs::path> rest;
            for (const auto &e : fs::directory_iterator(saveDir, ec))
            {
                if (!e.is_regular_file(ec))
                    continue;
                const std::string name = utf8(e.path().filename());
                if (name.empty() || name[0] == '.' || emitted.count(name))
                    continue;
                rest.push_back(e.path());
            }
            std::sort(rest.begin(), rest.end());
            for (const fs::path &p : rest)
            {
                std::vector<uint8_t> data;
                if (readFile(p, data))
                    out.push_back({utf8(p.filename()), std::move(data)});
            }
            return out;
        }
    } // namespace

    bool isValidVcsSlotData(const std::vector<uint8_t> &data) noexcept
    {
        return data.size() == kVcsSlotSize && std::memcmp(data.data(), "SIMP", 4) == 0;
    }

    bool writeVcsOrderFile(const fs::path &saveDir, std::string &error)
    {
        std::error_code ec;
        if (!fs::is_directory(saveDir, ec))
        {
            error = "save directory does not exist";
            return false;
        }
        const char *kFixed[3] = {"icon.sys", "vcsicon.ico", kSaveFolder};
        std::vector<std::string> order;
        std::set<std::string> seen;
        for (const char *fixed : kFixed)
        {
            if (fs::is_regular_file(saveDir / fixed, ec))
            {
                order.emplace_back(fixed);
                seen.insert(fixed);
            }
        }
        std::vector<std::string> slots;
        for (const auto &e : fs::directory_iterator(saveDir, ec))
        {
            if (!e.is_regular_file(ec))
                continue;
            const std::string name = utf8(e.path().filename());
            if (name.empty() || name[0] == '.' || seen.count(name))
                continue;
            slots.push_back(name);
        }
        std::sort(slots.begin(), slots.end());
        for (const std::string &s : slots)
            order.push_back(s);

        const fs::path orderPath = saveDir / ".ps2x-order";
        const fs::path tmpPath = saveDir / ".ps2x-order.tmp";
        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                error = "cannot write .ps2x-order";
                return false;
            }
            for (const std::string &line : order)
                out << line << "\n";
            if (!out.good())
            {
                error = "failed writing .ps2x-order";
                return false;
            }
        }
        fs::rename(tmpPath, orderPath, ec);
        if (ec)
        {
            error = "cannot commit .ps2x-order: " + ec.message();
            return false;
        }
        return true;
    }

    Outcome run(const fs::path &dataDir, const std::vector<std::string> &args)
    {
        Outcome out;
        if (args.empty())
        {
            out.code = 1;
            out.stderrText = "usage: list | import <path> | export <dest.psu|dest.ps2>";
            return out;
        }
        const fs::path saveDir = dataDir / "mc0" / kSaveFolder;
        const std::string &cmd = args[0];

        if (cmd == "list")
        {
            const auto items = readSaveFolderItems(saveDir);
            std::string json = "{\"folder\":\"" + std::string(kSaveFolder) + "\",\"slots\":[";
            bool first = true;
            for (const auto &it : items)
            {
                if (isHeaderEntry(it.name) || !isValidVcsSlotData(it.data))
                    continue;
                if (!first)
                    json += ",";
                first = false;
                json += "{\"name\":\"" + it.name + "\",\"bytes\":" + std::to_string(it.data.size()) + "}";
            }
            json += "]}";
            out.code = 0;
            out.stdoutText = std::move(json);
            return out;
        }

        if (cmd == "export" && args.size() >= 2)
        {
            const auto items = readSaveFolderItems(saveDir);
            if (items.empty())
            {
                out.code = 1;
                out.stderrText = "no VCS save folder found to export";
                return out;
            }
            const fs::path dest(std::u8string_view(reinterpret_cast<const char8_t *>(args[1].data()), args[1].size()));
            std::string ext = dest.extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            std::vector<uint8_t> bytes;
            std::string why;
            bool ok = false;
            if (ext == ".ps2")
                ok = formats::buildCardImage(kSaveFolder, items, nowStamp(), bytes, why);
            else
                ok = formats::buildPsu(kSaveFolder, items, nowStamp(), bytes, why);
            if (!ok || !writeFile(dest, bytes))
            {
                out.code = 1;
                out.stderrText = why.empty() ? ("cannot write " + args[1]) : why;
                return out;
            }
            out.code = 0;
            out.stdoutText = "exported " + std::to_string(items.size()) + " file(s) to " + args[1];
            return out;
        }

        if (cmd == "import" && args.size() >= 2)
        {
            const fs::path src(std::u8string_view(reinterpret_cast<const char8_t *>(args[1].data()), args[1].size()));
            std::vector<formats::Item> incoming;
            std::string folder = kSaveFolder, why;
            std::error_code ec;
            if (fs::is_directory(src, ec))
            {
                incoming = readSaveFolderItems(src);
            }
            else
            {
                std::vector<uint8_t> raw;
                if (!readFile(src, raw))
                {
                    out.code = 1;
                    out.stderrText = "cannot read " + args[1];
                    return out;
                }
                if (formats::looksLikePsu(raw))
                {
                    if (!formats::parsePsu(raw, folder, incoming, why))
                    {
                        out.code = 1;
                        out.stderrText = why;
                        return out;
                    }
                }
                else if (formats::looksLikeMax(raw))
                {
                    if (!formats::parseMax(raw, folder, incoming, why))
                    {
                        out.code = 1;
                        out.stderrText = why;
                        return out;
                    }
                }
                else if (formats::looksLikeCardImage(raw))
                {
                    if (!formats::parseCardImage(raw, kSaveFolder, folder, incoming, why))
                    {
                        out.code = 1;
                        out.stderrText = why;
                        return out;
                    }
                }
                else if (isValidVcsSlotData(raw))
                {
                    incoming.push_back({utf8(src.filename()), std::move(raw)});
                }
                else
                {
                    out.code = 1;
                    out.stderrText = "unsupported save file (expected .psu, .max, .ps2, or 98,304 B VCS SIMP slot)";
                    return out;
                }
            }

            if (folder != kSaveFolder)
            {
                out.code = 1;
                out.stderrText = "save folder \"" + folder + "\" is not GTA: Vice City Stories (" + std::string(kSaveFolder) + ")";
                return out;
            }

            fs::create_directories(saveDir, ec);
            int written = 0;
            for (const auto &it : incoming)
            {
                if (!isHeaderEntry(it.name) && !isValidVcsSlotData(it.data))
                    continue;
                // Keep existing header files intact if already present; never overwrite existing slot files of same name.
                const fs::path dst = saveDir / it.name;
                if (fs::exists(dst, ec))
                    continue;
                if (writeFile(dst, it.data))
                    ++written;
            }
            std::string orderErr;
            if (!writeVcsOrderFile(saveDir, orderErr))
            {
                out.code = 1;
                out.stderrText = orderErr;
                return out;
            }
            out.code = 0;
            out.stdoutText = "imported " + std::to_string(written) + " file(s) into " + std::string(kSaveFolder);
            return out;
        }

        out.code = 1;
        out.stderrText = "unknown saves command: " + cmd;
        return out;
    }
} // namespace launcher::savesnative
