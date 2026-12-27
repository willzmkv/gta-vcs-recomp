// [vcs][sa] Mod Manager UX pure models: verdict, detail, group, and filter/sort view
// (Master Plan Task 5.6, Global Menu 2.0.0 shared base, #48-#53).
// Header-only pure C++20: zero ImGui/game dependency so both the game UI, launcher, and selftest share it.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace vcs::modmgr
{
    enum class VerdictKind
    {
        Clean,
        Winner,     // overrides lower-priority mod(s)
        Overridden, // shadowed by higher-priority mod(s)
        Warning,    // unsupported / misfit files present
        Disabled,
    };

    struct ModEntry
    {
        std::string name;
        std::string category; // "Vehicles", "Textures", "Scripts", "Audio", "Data", "Text", "Mixed"
        int priority = 50;
        bool enabled = true;
        size_t textures = 0;
        size_t models = 0;
        size_t scripts = 0;
        size_t audio = 0;
        size_t dataFiles = 0;
        size_t warnings = 0;
        std::vector<std::string> ownedKeys; // normalized resource keys (e.g. "admiral.dff", "handling.cfg")
    };

    struct ConflictInfo
    {
        std::string resourceKey;
        std::string otherMod;
        bool thisWins = true;
    };

    struct Verdict
    {
        VerdictKind kind = VerdictKind::Clean;
        std::string badge;
        std::vector<ConflictInfo> conflicts;
    };

    struct DetailView
    {
        std::string name;
        std::string summaryLine;
        Verdict verdict;
        std::vector<std::string> warnings;
    };

    struct GroupBucket
    {
        std::string title;
        std::vector<size_t> indices; // into ModEntry vector
    };

    enum class SortMode
    {
        PriorityDesc,
        NameAsc,
        CategoryAsc,
    };

    struct ViewFilter
    {
        std::string query;
        bool onlyEnabled = false;
        bool onlyConflicts = false;
        SortMode sort = SortMode::PriorityDesc;
    };

    inline std::string lowerStr(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return s;
    }

    inline std::string inferCategory(const ModEntry &m)
    {
        if (!m.category.empty())
            return m.category;
        int kinds = 0;
        std::string last = "Other";
        auto mark = [&](size_t n, const char *label) {
            if (n > 0)
            {
                ++kinds;
                last = label;
            }
        };
        mark(m.models, "Models");
        mark(m.textures, "Textures");
        mark(m.scripts, "Scripts");
        mark(m.audio, "Audio");
        mark(m.dataFiles, "Data");
        return kinds > 1 ? "Mixed" : last;
    }

    // Evaluates conflict/override verdicts across all mods in one pass.
    inline std::vector<Verdict> evaluateVerdicts(const std::vector<ModEntry> &mods)
    {
        std::vector<Verdict> out(mods.size());
        std::map<std::string, std::vector<size_t>> owners;
        for (size_t i = 0; i < mods.size(); ++i)
        {
            if (!mods[i].enabled)
                continue;
            for (const std::string &k : mods[i].ownedKeys)
                owners[lowerStr(k)].push_back(i);
        }

        for (size_t i = 0; i < mods.size(); ++i)
        {
            const ModEntry &m = mods[i];
            Verdict &v = out[i];
            if (!m.enabled)
            {
                v.kind = VerdictKind::Disabled;
                v.badge = "Off";
                continue;
            }
            bool anyWon = false, anyLost = false;
            for (const std::string &rawK : m.ownedKeys)
            {
                const std::string k = lowerStr(rawK);
                const auto it = owners.find(k);
                if (it == owners.end() || it->second.size() < 2)
                    continue;
                for (const size_t otherIdx : it->second)
                {
                    if (otherIdx == i)
                        continue;
                    const ModEntry &o = mods[otherIdx];
                    const bool wins = (m.priority > o.priority) || (m.priority == o.priority && i > otherIdx);
                    v.conflicts.push_back({k, o.name, wins});
                    if (wins)
                        anyWon = true;
                    else
                        anyLost = true;
                }
            }
            if (m.warnings > 0)
            {
                v.kind = VerdictKind::Warning;
                v.badge = "Warning";
            }
            else if (anyLost)
            {
                v.kind = VerdictKind::Overridden;
                v.badge = "Overridden";
            }
            else if (anyWon)
            {
                v.kind = VerdictKind::Winner;
                v.badge = "Overrides";
            }
            else
            {
                v.kind = VerdictKind::Clean;
                v.badge = "Active";
            }
        }
        return out;
    }

    inline DetailView buildDetail(const ModEntry &m, const Verdict &v)
    {
        DetailView d;
        d.name = m.name;
        d.verdict = v;
        d.summaryLine = inferCategory(m) + " | Priority " + std::to_string(m.priority) + " | " +
                        std::to_string(m.models) + " models, " + std::to_string(m.textures) + " textures, " +
                        std::to_string(m.scripts) + " scripts, " + std::to_string(m.audio) + " audio";
        if (m.warnings > 0)
            d.warnings.push_back(std::to_string(m.warnings) + " warning(s) reported during scan");
        return d;
    }

    inline std::vector<size_t> filterAndSort(const std::vector<ModEntry> &mods, const std::vector<Verdict> &verdicts,
                                             const ViewFilter &filter)
    {
        const std::string q = lowerStr(filter.query);
        std::vector<size_t> idx;
        for (size_t i = 0; i < mods.size(); ++i)
        {
            if (filter.onlyEnabled && !mods[i].enabled)
                continue;
            if (filter.onlyConflicts && (i >= verdicts.size() || verdicts[i].conflicts.empty()))
                continue;
            if (!q.empty() && lowerStr(mods[i].name).find(q) == std::string::npos &&
                lowerStr(inferCategory(mods[i])).find(q) == std::string::npos)
                continue;
            idx.push_back(i);
        }
        std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
            if (filter.sort == SortMode::PriorityDesc)
            {
                if (mods[a].priority != mods[b].priority)
                    return mods[a].priority > mods[b].priority;
                return lowerStr(mods[a].name) < lowerStr(mods[b].name);
            }
            if (filter.sort == SortMode::CategoryAsc)
            {
                const std::string ca = inferCategory(mods[a]), cb = inferCategory(mods[b]);
                if (ca != cb)
                    return ca < cb;
            }
            return lowerStr(mods[a].name) < lowerStr(mods[b].name);
        });
        return idx;
    }

    inline std::vector<GroupBucket> groupByCategory(const std::vector<ModEntry> &mods, const std::vector<size_t> &order)
    {
        std::map<std::string, std::vector<size_t>> buckets;
        for (const size_t i : order)
            buckets[inferCategory(mods[i])].push_back(i);
        std::vector<GroupBucket> out;
        for (auto &[title, list] : buckets)
            out.push_back({title, std::move(list)});
        return out;
    }
} // namespace vcs::modmgr
