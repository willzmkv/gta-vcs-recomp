// [vcs][sa] Data file mergers & PC-to-PS2 column guards (Master Plan Task 5.4).
#include "mods/vcs_mod_datafiles.h"
#include "util/env.h"

#include <sstream>
#include <unordered_map>

namespace vcs::mods::datafiles
{
    namespace
    {
        std::string fileNameOnly(const std::string &discPath)
        {
            const size_t sep = discPath.find_last_of("\\/");
            std::string f = sep == std::string::npos ? discPath : discPath.substr(sep + 1);
            if (const size_t semi = f.find(';'); semi != std::string::npos)
                f.resize(semi);
            return merge::lowerCopy(f);
        }

        bool isCommentOrBlank(const std::string &trimmed)
        {
            return trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#' ||
                   (trimmed.size() >= 2 && trimmed[0] == '/' && trimmed[1] == '/');
        }

        // Merges `pedstats.dat`, `object.dat`, `surface.dat`, `ped.dat`: keyed by first column token,
        // validating exact column count against disc base lines.
        merge::Result mergeTableByFirstToken(const std::vector<uint8_t> &base, const std::vector<merge::Source> &mods,
                                             const merge::Context &ctx)
        {
            merge::Result res;
            std::vector<std::string> outLines = merge::splitLines(base);
            std::unordered_map<std::string, size_t> baseIdx;
            size_t expectedCols = 0;

            for (size_t i = 0; i < outLines.size(); ++i)
            {
                const std::string t = merge::trimCopy(outLines[i]);
                if (isCommentOrBlank(t))
                    continue;
                const auto tok = merge::splitTokens(t);
                if (tok.size() < 2)
                    continue;
                baseIdx[merge::upperCopy(tok[0])] = i;
                if (expectedCols == 0)
                    expectedCols = tok.size();
            }

            struct Winner
            {
                std::string mod;
                std::string raw;
                bool isNew = false;
            };
            std::unordered_map<std::string, Winner> winners;
            std::vector<std::string> newOrder;

            for (const merge::Source &src : mods)
            {
                if (!src.bytes)
                    continue;
                for (const std::string &l : merge::splitLines(*src.bytes))
                {
                    const std::string t = merge::trimCopy(l);
                    if (isCommentOrBlank(t))
                        continue;
                    const auto tok = merge::splitTokens(t);
                    if (tok.size() < 2)
                        continue;
                    const std::string key = merge::upperCopy(tok[0]);
                    if (ctx.guards && expectedCols > 0 && tok.size() != expectedCols)
                    {
                        ++res.misfits;
                        res.guardNotes.push_back(src.mod + ": refused " + key + " (expected " +
                                                 std::to_string(expectedCols) + " cols, got " +
                                                 std::to_string(tok.size()) + ")");
                        continue;
                    }
                    const auto bit = baseIdx.find(key);
                    if (bit != baseIdx.end())
                    {
                        if (merge::trimCopy(outLines[bit->second]) == t)
                            continue;
                        auto wit = winners.find(key);
                        if (wit != winners.end() && wit->second.mod != src.mod)
                        {
                            ++res.conflicts;
                            res.notes.push_back(key + ": " + wit->second.mod + " and " + src.mod + "; " + src.mod + " wins");
                        }
                        winners[key] = Winner{src.mod, l, false};
                    }
                    else
                    {
                        auto wit = winners.find(key);
                        if (wit == winners.end())
                            newOrder.push_back(key);
                        else if (wit->second.mod != src.mod)
                        {
                            ++res.conflicts;
                            res.notes.push_back(key + ": " + wit->second.mod + " and " + src.mod + "; " + src.mod + " wins");
                        }
                        winners[key] = Winner{src.mod, l, true};
                    }
                }
            }

            for (const auto &[k, w] : winners)
            {
                if (!w.isNew)
                {
                    outLines[baseIdx[k]] = w.raw;
                    ++res.changed;
                }
            }
            for (const std::string &k : newOrder)
            {
                outLines.push_back(winners[k].raw);
                ++res.added;
            }
            res.bytes = merge::joinLines(outLines);
            return res;
        }

        // Merges `timecyc.dat` by sequential data-row slot `(rowIndex)`:
        // PC timecyc files often append extra columns (e.g. Amb_bl / Amb_Obj_bl); when a mod line has
        // MORE columns than the PS2 disc schema, trim it to the disc column count (`guarded`);
        // when it has FEWER columns, refuse it (`misfit`) so the PS2 reader never reads garbage.
        merge::Result mergeTimecyc(const std::vector<uint8_t> &base, const std::vector<merge::Source> &mods,
                                   const merge::Context &ctx)
        {
            merge::Result res;
            std::vector<std::string> outLines = merge::splitLines(base);
            std::vector<size_t> baseDataRowLines;
            size_t baseCols = 0;

            for (size_t i = 0; i < outLines.size(); ++i)
            {
                const std::string t = merge::trimCopy(outLines[i]);
                if (isCommentOrBlank(t))
                    continue;
                const auto tok = merge::splitTokens(t);
                if (tok.size() < 10)
                    continue;
                baseDataRowLines.push_back(i);
                if (baseCols == 0)
                    baseCols = tok.size();
            }

            struct Winner
            {
                std::string mod;
                std::string raw;
            };
            std::unordered_map<size_t, Winner> winners;

            for (const merge::Source &src : mods)
            {
                if (!src.bytes)
                    continue;
                size_t row = 0;
                for (const std::string &l : merge::splitLines(*src.bytes))
                {
                    const std::string t = merge::trimCopy(l);
                    if (isCommentOrBlank(t))
                        continue;
                    const auto tok = merge::splitTokens(t);
                    if (tok.size() < 10)
                        continue;
                    const size_t curRow = row++;
                    if (curRow >= baseDataRowLines.size())
                    {
                        if (ctx.guards)
                        {
                            ++res.misfits;
                            res.guardNotes.push_back(src.mod + ": ignored extra timecyc row #" + std::to_string(curRow));
                        }
                        continue;
                    }

                    std::string applied = l;
                    if (ctx.guards && baseCols > 0)
                    {
                        if (tok.size() < baseCols)
                        {
                            ++res.misfits;
                            res.guardNotes.push_back(src.mod + ": refused timecyc row #" + std::to_string(curRow) +
                                                     " (expected " + std::to_string(baseCols) + " cols, got " +
                                                     std::to_string(tok.size()) + ")");
                            continue;
                        }
                        if (tok.size() > baseCols)
                        {
                            // Trim trailing PC-only columns to match PS2 schema cleanly.
                            std::ostringstream oss;
                            for (size_t c = 0; c < baseCols; ++c)
                            {
                                if (c)
                                    oss << ' ';
                                oss << tok[c];
                            }
                            applied = oss.str();
                            ++res.guarded;
                            if (res.guarded <= 4)
                                res.guardNotes.push_back(src.mod + ": trimmed PC timecyc row #" + std::to_string(curRow) +
                                                         " from " + std::to_string(tok.size()) + " to " +
                                                         std::to_string(baseCols) + " cols");
                        }
                    }

                    if (merge::trimCopy(outLines[baseDataRowLines[curRow]]) == merge::trimCopy(applied))
                        continue;
                    auto wit = winners.find(curRow);
                    if (wit != winners.end() && wit->second.mod != src.mod)
                    {
                        ++res.conflicts;
                        res.notes.push_back("timecyc#" + std::to_string(curRow) + ": " + wit->second.mod + " and " +
                                            src.mod + "; " + src.mod + " wins");
                    }
                    winners[curRow] = Winner{src.mod, std::move(applied)};
                }
            }

            for (const auto &[rowIdx, w] : winners)
            {
                outLines[baseDataRowLines[rowIdx]] = w.raw;
                ++res.changed;
            }
            res.bytes = merge::joinLines(outLines);
            return res;
        }
    } // namespace

    bool handles(const std::string &discPath)
    {
        if (!vcs_env::defaultOn("VCS_DATA_MERGE"))
            return false;
        return label(discPath)[0] != '\0';
    }

    const char *label(const std::string &discPath)
    {
        const std::string f = fileNameOnly(discPath);
        if (f == "timecyc.dat")
            return "timecyc";
        if (f == "pedstats.dat")
            return "pedstats";
        if (f == "ped.dat")
            return "ped";
        if (f == "object.dat")
            return "object";
        if (f == "surface.dat")
            return "surface";
        return "";
    }

    merge::Result run(const std::string &discPath, const std::vector<uint8_t> &base,
                      const std::vector<merge::Source> &mods, const merge::Context &ctx)
    {
        if (!ctx.guards || !vcs_env::defaultOn("VCS_DATA_MERGE"))
        {
            merge::Result res;
            res.bytes = (!mods.empty() && mods.back().bytes) ? *mods.back().bytes : base;
            return res;
        }
        const std::string f = fileNameOnly(discPath);
        if (f == "timecyc.dat")
            return mergeTimecyc(base, mods, ctx);
        return mergeTableByFirstToken(base, mods, ctx);
    }
} // namespace vcs::mods::datafiles
