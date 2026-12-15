// [vcs][sa] Named mod profiles & pre-switch snapshots implementation (Master Plan Task 5.6).
#include "mods/vcs_modprofiles.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>

namespace fs = std::filesystem;

namespace vcs::modprofiles
{
    namespace
    {
        constexpr size_t kMaxSnapshots = 20u;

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
            std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
            return buf;
        }

        std::string slugFor(const std::string &s)
        {
            std::string out;
            for (const unsigned char c : s)
                out.push_back(std::isalnum(c) ? char(std::tolower(c)) : '_');
            return out;
        }

        fs::path metaPath(const fs::path &root) { return root / "mods_meta.json"; }
        fs::path snapshotsDir(const fs::path &root) { return root / "mods_snapshots"; }

        std::string readText(const fs::path &p)
        {
            std::ifstream in(p, std::ios::binary);
            return in ? std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()) : std::string();
        }

        bool writeText(const fs::path &p, const std::string &txt)
        {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
            const fs::path tmp = p.string() + ".tmp";
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                if (!out)
                    return false;
                out.write(txt.data(), static_cast<std::streamsize>(txt.size()));
                if (!out.good())
                    return false;
            }
            fs::rename(tmp, p, ec);
            return !ec;
        }

        // Compact deterministic line format inside mods_meta.json / snapshot files (serialized cleanly as JSON-compatible
        // records with zero external parser dependency).
        std::string escape(const std::string &s)
        {
            std::string out;
            for (const char c : s)
            {
                if (c == '"' || c == '\\')
                    out.push_back('\\');
                if (c != '\r' && c != '\n')
                    out.push_back(c);
            }
            return out;
        }

        std::string serializeMeta(const std::string &active, const std::vector<ProfileInfo> &profiles)
        {
            std::ostringstream oss;
            oss << "{\n  \"version\": 1,\n  \"active\": \"" << escape(active) << "\",\n  \"profiles\": [\n";
            for (size_t i = 0; i < profiles.size(); ++i)
            {
                const ProfileInfo &p = profiles[i];
                oss << "    {\"name\":\"" << escape(p.name) << "\",\"updated\":\"" << escape(p.updatedUtc) << "\",\"mods\":[";
                for (size_t j = 0; j < p.mods.size(); ++j)
                {
                    if (j)
                        oss << ",";
                    oss << "{\"folder\":\"" << escape(p.mods[j].folder) << "\",\"enabled\":"
                        << (p.mods[j].enabled ? 1 : 0) << ",\"priority\":" << p.mods[j].priority << "}";
                }
                oss << "]}" << (i + 1 < profiles.size() ? "," : "") << "\n";
            }
            oss << "  ]\n}\n";
            return oss.str();
        }

        bool extractStr(const std::string &s, size_t from, const std::string &key, std::string &out, size_t &nextPos)
        {
            const std::string pat = "\"" + key + "\":\"";
            const size_t a = s.find(pat, from);
            if (a == std::string::npos)
                return false;
            size_t i = a + pat.size();
            std::string val;
            while (i < s.size())
            {
                if (s[i] == '\\' && i + 1 < s.size())
                {
                    val.push_back(s[i + 1]);
                    i += 2;
                }
                else if (s[i] == '"')
                {
                    out = std::move(val);
                    nextPos = i + 1;
                    return true;
                }
                else
                {
                    val.push_back(s[i++]);
                }
            }
            return false;
        }

        bool extractInt(const std::string &s, size_t from, const std::string &key, int &out, size_t &nextPos)
        {
            const std::string pat = "\"" + key + "\":";
            const size_t a = s.find(pat, from);
            if (a == std::string::npos)
                return false;
            size_t i = a + pat.size();
            while (i < s.size() && s[i] == ' ')
                ++i;
            char *end = nullptr;
            out = static_cast<int>(std::strtol(s.c_str() + i, &end, 10));
            if (!end || end == s.c_str() + i)
                return false;
            nextPos = static_cast<size_t>(end - s.c_str());
            return true;
        }

        std::vector<ModState> parseModArray(const std::string &slice)
        {
            std::vector<ModState> out;
            size_t pos = 0;
            while (pos < slice.size())
            {
                ModState m;
                int en = 1, pri = 50;
                if (!extractStr(slice, pos, "folder", m.folder, pos))
                    break;
                extractInt(slice, pos, "enabled", en, pos);
                extractInt(slice, pos, "priority", pri, pos);
                m.enabled = (en != 0);
                m.priority = std::clamp(pri, 1, 100);
                out.push_back(std::move(m));
            }
            return out;
        }

        void loadMeta(const fs::path &root, std::string &active, std::vector<ProfileInfo> &profiles)
        {
            active.clear();
            profiles.clear();
            const std::string txt = readText(metaPath(root));
            if (txt.empty())
                return;
            size_t pos = 0;
            extractStr(txt, 0, "active", active, pos);
            const size_t arrStart = txt.find("\"profiles\":", pos);
            if (arrStart == std::string::npos)
                return;
            size_t cur = arrStart;
            while (cur < txt.size())
            {
                ProfileInfo p;
                if (!extractStr(txt, cur, "name", p.name, cur))
                    break;
                extractStr(txt, cur, "updated", p.updatedUtc, cur);
                const size_t mPos = txt.find("\"mods\":[", cur);
                if (mPos == std::string::npos)
                    break;
                const size_t mEnd = txt.find("]}", mPos);
                if (mEnd == std::string::npos)
                    break;
                p.mods = parseModArray(txt.substr(mPos + 8, mEnd - (mPos + 8)));
                p.active = (!active.empty() && p.name == active);
                profiles.push_back(std::move(p));
                cur = mEnd + 2;
            }
        }

        std::string takeSnapshot(const fs::path &root, const std::string &reason, const std::vector<ModState> &current)
        {
            std::string id = nowStamp();
            std::error_code ec;
            for (int n = 1; fs::exists(snapshotsDir(root) / (id + ".json"), ec); ++n)
                id = nowStamp() + "-" + std::to_string(n);

            std::ostringstream oss;
            oss << "{\"id\":\"" << escape(id) << "\",\"reason\":\"" << escape(reason) << "\",\"mods\":[";
            for (size_t i = 0; i < current.size(); ++i)
            {
                if (i)
                    oss << ",";
                oss << "{\"folder\":\"" << escape(current[i].folder) << "\",\"enabled\":"
                    << (current[i].enabled ? 1 : 0) << ",\"priority\":" << current[i].priority << "}";
            }
            oss << "]}\n";
            if (!writeText(snapshotsDir(root) / (id + ".json"), oss.str()))
                return {};

            // Prune oldest snapshots beyond kMaxSnapshots.
            std::vector<fs::path> snaps;
            for (const auto &e : fs::directory_iterator(snapshotsDir(root), ec))
                if (e.is_regular_file(ec) && e.path().extension() == ".json")
                    snaps.push_back(e.path());
            std::sort(snaps.begin(), snaps.end(), std::greater<fs::path>());
            for (size_t i = kMaxSnapshots; i < snaps.size(); ++i)
                fs::remove(snaps[i], ec);
            return id;
        }

        Outcome diffCurrentVsTarget(const std::vector<ModState> &cur, const std::vector<ModState> &target)
        {
            Outcome o;
            o.ok = true;
            std::map<std::string, ModState> curMap, tgtMap;
            for (const ModState &m : cur)
                curMap[m.folder] = m;
            for (const ModState &m : target)
                tgtMap[m.folder] = m;

            for (const auto &[folder, tm] : tgtMap)
            {
                const auto it = curMap.find(folder);
                if (it == curMap.end())
                {
                    o.missing.push_back(folder);
                    continue;
                }
                if (!it->second.enabled && tm.enabled)
                    ++o.turnOn;
                else if (it->second.enabled && !tm.enabled)
                    ++o.turnOff;
                if (it->second.priority != tm.priority)
                    ++o.moved;
            }
            for (const auto &[folder, cm] : curMap)
            {
                if (!tgtMap.count(folder) && cm.enabled)
                    ++o.turnOff;
            }
            o.message = changeText(o);
            return o;
        }
    } // namespace

    std::vector<ProfileInfo> listProfiles(const fs::path &modsRoot)
    {
        std::string active;
        std::vector<ProfileInfo> profiles;
        loadMeta(modsRoot, active, profiles);
        return profiles;
    }

    std::vector<SnapshotInfo> listSnapshots(const fs::path &modsRoot)
    {
        std::vector<SnapshotInfo> out;
        std::error_code ec;
        for (const auto &e : fs::directory_iterator(snapshotsDir(modsRoot), ec))
        {
            if (!e.is_regular_file(ec) || e.path().extension() != ".json")
                continue;
            const std::string txt = readText(e.path());
            SnapshotInfo s;
            s.id = e.path().stem().string();
            size_t pos = 0;
            extractStr(txt, 0, "reason", s.reason, pos);
            const size_t mPos = txt.find("\"mods\":[");
            if (mPos != std::string::npos)
            {
                const auto mods = parseModArray(txt.substr(mPos + 8));
                for (const ModState &m : mods)
                    if (m.enabled)
                        ++s.enabledCount;
            }
            out.push_back(std::move(s));
        }
        std::sort(out.begin(), out.end(), [](const SnapshotInfo &a, const SnapshotInfo &b) { return a.id > b.id; });
        return out;
    }

    Outcome saveProfile(const fs::path &modsRoot, const std::string &name, const std::vector<ModState> &current)
    {
        Outcome o;
        if (slugFor(name).empty())
        {
            o.message = "profile name is empty";
            return o;
        }
        std::string active;
        std::vector<ProfileInfo> profiles;
        loadMeta(modsRoot, active, profiles);
        bool updated = false;
        for (ProfileInfo &p : profiles)
        {
            if (p.name == name)
            {
                p.updatedUtc = nowStamp();
                p.mods = current;
                updated = true;
                break;
            }
        }
        if (!updated)
            profiles.push_back(ProfileInfo{name, nowStamp(), true, current});
        if (!writeText(metaPath(modsRoot), serializeMeta(name, profiles)))
        {
            o.message = "failed to write mods_meta.json";
            return o;
        }
        o.ok = true;
        o.message = "Saved mod profile \"" + name + "\"";
        return o;
    }

    Outcome previewSwitch(const fs::path &modsRoot, const std::string &name, const std::vector<ModState> &current)
    {
        std::string active;
        std::vector<ProfileInfo> profiles;
        loadMeta(modsRoot, active, profiles);
        for (const ProfileInfo &p : profiles)
            if (p.name == name)
                return diffCurrentVsTarget(current, p.mods);
        return Outcome{false, "mod profile not found: " + name};
    }

    Outcome switchTo(const fs::path &modsRoot, const std::string &name, const std::vector<ModState> &current,
                     std::vector<ModState> &outTarget)
    {
        std::string active;
        std::vector<ProfileInfo> profiles;
        loadMeta(modsRoot, active, profiles);
        for (const ProfileInfo &p : profiles)
        {
            if (p.name == name)
            {
                Outcome o = diffCurrentVsTarget(current, p.mods);
                o.snapshotId = takeSnapshot(modsRoot, "switch-" + slugFor(name), current);
                writeText(metaPath(modsRoot), serializeMeta(name, profiles));
                outTarget = p.mods;
                o.message = "Switched to \"" + name + "\" (" + changeText(o) + ")";
                return o;
            }
        }
        return Outcome{false, "mod profile not found: " + name};
    }

    Outcome deleteProfile(const fs::path &modsRoot, const std::string &name)
    {
        std::string active;
        std::vector<ProfileInfo> profiles;
        loadMeta(modsRoot, active, profiles);
        const size_t before = profiles.size();
        profiles.erase(std::remove_if(profiles.begin(), profiles.end(), [&](const ProfileInfo &p) { return p.name == name; }),
                       profiles.end());
        if (profiles.size() == before)
            return Outcome{false, "mod profile not found: " + name};
        if (active == name)
            active.clear();
        writeText(metaPath(modsRoot), serializeMeta(active, profiles));
        return Outcome{true, "Deleted mod profile \"" + name + "\""};
    }

    Outcome restoreSnapshot(const fs::path &modsRoot, const std::string &snapshotId, std::vector<ModState> &outRestored)
    {
        const std::string txt = readText(snapshotsDir(modsRoot) / (snapshotId + ".json"));
        const size_t mPos = txt.find("\"mods\":[");
        if (txt.empty() || mPos == std::string::npos)
            return Outcome{false, "snapshot not found: " + snapshotId};
        outRestored = parseModArray(txt.substr(mPos + 8));
        return Outcome{true, "Restored snapshot " + snapshotId};
    }

    std::string changeText(const Outcome &o)
    {
        std::vector<std::string> parts;
        if (o.turnOn > 0)
            parts.push_back(std::to_string(o.turnOn) + " on");
        if (o.turnOff > 0)
            parts.push_back(std::to_string(o.turnOff) + " off");
        if (o.moved > 0)
            parts.push_back(std::to_string(o.moved) + " move");
        if (parts.empty())
            return "nothing changes";
        std::string s;
        for (size_t i = 0; i < parts.size(); ++i)
        {
            if (i)
                s += ", ";
            s += parts[i];
        }
        return s;
    }
} // namespace vcs::modprofiles
