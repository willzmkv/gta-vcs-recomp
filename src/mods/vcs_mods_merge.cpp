// [vcs][sa] Keyed line-by-line data file merger implementation (Master Plan Task 5.4).
#include "mods/vcs_mods_merge.h"
#include "mods/vcs_mod_datafiles.h"
#include "util/env.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <unordered_map>

namespace vcs::mods::merge
{
    std::string trimCopy(const std::string &s)
    {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos)
            return {};
        const size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    }

    std::string upperCopy(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::toupper(c)); });
        return s;
    }

    std::string lowerCopy(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return s;
    }

    std::vector<std::string> splitLines(const std::vector<uint8_t> &bytes)
    {
        std::vector<std::string> lines;
        std::string cur;
        for (size_t i = 0; i < bytes.size(); ++i)
        {
            const char c = static_cast<char>(bytes[i]);
            if (c == '\n')
            {
                if (!cur.empty() && cur.back() == '\r')
                    cur.pop_back();
                lines.push_back(std::move(cur));
                cur.clear();
            }
            else
            {
                cur.push_back(c);
            }
        }
        if (!cur.empty())
        {
            if (cur.back() == '\r')
                cur.pop_back();
            lines.push_back(std::move(cur));
        }
        return lines;
    }

    std::vector<uint8_t> joinLines(const std::vector<std::string> &lines)
    {
        std::vector<uint8_t> out;
        size_t total = 0;
        for (const std::string &l : lines)
            total += l.size() + 2;
        out.reserve(total);
        for (const std::string &l : lines)
        {
            out.insert(out.end(), l.begin(), l.end());
            out.push_back('\r');
            out.push_back('\n');
        }
        return out;
    }

    std::vector<std::string> splitTokens(const std::string &line)
    {
        std::vector<std::string> tok;
        size_t i = 0;
        while (i < line.size())
        {
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == ','))
                ++i;
            if (i >= line.size())
                break;
            const size_t start = i;
            while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != ',')
                ++i;
            tok.push_back(line.substr(start, i - start));
        }
        return tok;
    }

    namespace
    {
        std::string fileNameOnly(const std::string &discPath)
        {
            const size_t sep = discPath.find_last_of("\\/");
            std::string f = sep == std::string::npos ? discPath : discPath.substr(sep + 1);
            if (const size_t semi = f.find(';'); semi != std::string::npos)
                f.resize(semi);
            return lowerCopy(f);
        }

        bool isCommentOrBlank(const std::string &trimmed)
        {
            return trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#' ||
                   (trimmed.size() >= 2 && trimmed[0] == '/' && trimmed[1] == '/');
        }

        struct KeyedLine
        {
            std::string key;
            std::string raw;
            size_t cols = 0;
            char marker = 0; // for handling / weapon expected column buckets
        };

        bool parseHandlingLine(const std::string &line, KeyedLine &out)
        {
            const std::string t = trimCopy(line);
            if (isCommentOrBlank(t))
                return false;
            const auto tok = splitTokens(t);
            if (tok.size() < 2)
                return false;
            const char c = tok[0][0];
            if (c == '%' || c == '!' || c == '$' || c == '^')
            {
                std::string id = tok[0].size() > 1 ? tok[0].substr(1) : (tok.size() > 1 ? tok[1] : std::string());
                if (id.empty())
                    return false;
                out.marker = c;
                out.key = std::string(1, c) + ":" + upperCopy(id);
                out.cols = tok.size();
                out.raw = line;
                return true;
            }
            out.marker = 'C';
            out.key = "C:" + upperCopy(tok[0]);
            out.cols = tok.size();
            out.raw = line;
            return true;
        }

        bool parseWeaponLine(const std::string &line, std::unordered_map<std::string, int> &occ, KeyedLine &out)
        {
            const std::string t = trimCopy(line);
            if (isCommentOrBlank(t) || upperCopy(t) == "ENDWEAPONDATA")
                return false;
            const auto tok = splitTokens(t);
            if (tok.size() < 3)
                return false;
            const unsigned char first = static_cast<unsigned char>(tok[0][0]);
            std::string baseKey;
            char marker = 'W';
            if (first == '$' || first == 0xA3u || first == '%' || first == '!')
            {
                marker = static_cast<char>(first);
                const std::string name = tok[0].size() > 1 ? tok[0].substr(1) : tok[1];
                baseKey = std::string(1, marker) + ":" + upperCopy(name);
            }
            else if (std::isalpha(first))
            {
                baseKey = "W:" + upperCopy(tok[0]);
            }
            else
            {
                return false;
            }
            const int n = occ[baseKey]++;
            out.marker = marker;
            out.key = baseKey + "#" + std::to_string(n);
            out.cols = tok.size();
            out.raw = line;
            return true;
        }

        Result mergeKeyedSimple(Kind kind, const std::vector<uint8_t> &base, const std::vector<Source> &mods, const Context &ctx)
        {
            Result res;
            std::vector<std::string> baseLines = splitLines(base);
            std::unordered_map<std::string, size_t> baseLineIdx;
            std::unordered_map<char, size_t> expectedCols;
            std::unordered_map<std::string, int> baseOcc;

            for (size_t i = 0; i < baseLines.size(); ++i)
            {
                KeyedLine kl;
                const bool ok = (kind == Kind::Handling) ? parseHandlingLine(baseLines[i], kl)
                                                         : parseWeaponLine(baseLines[i], baseOcc, kl);
                if (!ok)
                    continue;
                baseLineIdx[kl.key] = i;
                if (!expectedCols.count(kl.marker))
                    expectedCols[kl.marker] = kl.cols;
            }

            struct Winner
            {
                std::string mod;
                std::string raw;
                bool isNew = false;
            };
            std::unordered_map<std::string, Winner> winners;
            std::vector<std::string> newOrder;

            for (const Source &src : mods)
            {
                if (!src.bytes)
                    continue;
                const auto lines = splitLines(*src.bytes);
                std::unordered_map<std::string, int> modOcc;
                for (const std::string &l : lines)
                {
                    KeyedLine kl;
                    const bool ok = (kind == Kind::Handling) ? parseHandlingLine(l, kl)
                                                             : parseWeaponLine(l, modOcc, kl);
                    if (!ok)
                        continue;

                    // Strict column count check against disc schema.
                    if (ctx.guards)
                    {
                        const auto exp = expectedCols.find(kl.marker);
                        if (exp != expectedCols.end() && kl.cols != exp->second)
                        {
                            ++res.misfits;
                            res.guardNotes.push_back(src.mod + ": refused " + kl.key + " (expected " +
                                                     std::to_string(exp->second) + " cols, got " +
                                                     std::to_string(kl.cols) + ")");
                            continue;
                        }
                    }

                    const auto baseIt = baseLineIdx.find(kl.key);
                    if (baseIt != baseLineIdx.end())
                    {
                        // Ignore lines identical to the disc base so unmodified rows don't cause fake conflicts.
                        if (trimCopy(baseLines[baseIt->second]) == trimCopy(kl.raw))
                            continue;
                        auto winIt = winners.find(kl.key);
                        if (winIt != winners.end() && winIt->second.mod != src.mod)
                        {
                            ++res.conflicts;
                            res.notes.push_back(kl.key + ": " + winIt->second.mod + " and " + src.mod + "; " + src.mod + " wins");
                        }
                        winners[kl.key] = Winner{src.mod, kl.raw, false};
                    }
                    else
                    {
                        auto winIt = winners.find(kl.key);
                        if (winIt == winners.end())
                            newOrder.push_back(kl.key);
                        else if (winIt->second.mod != src.mod)
                        {
                            ++res.conflicts;
                            res.notes.push_back(kl.key + ": " + winIt->second.mod + " and " + src.mod + "; " + src.mod + " wins");
                        }
                        winners[kl.key] = Winner{src.mod, kl.raw, true};
                    }
                }
            }

            std::vector<std::string> outLines = baseLines;
            for (const auto &[k, w] : winners)
            {
                if (!w.isNew)
                {
                    outLines[baseLineIdx[k]] = w.raw;
                    ++res.changed;
                }
            }
            // Insert added lines before ENDWEAPONDATA (if weapon.dat) or at the end.
            size_t insertPos = outLines.size();
            if (kind == Kind::Weapon)
            {
                for (size_t i = outLines.size(); i > 0; --i)
                {
                    if (upperCopy(trimCopy(outLines[i - 1])) == "ENDWEAPONDATA")
                    {
                        insertPos = i - 1;
                        break;
                    }
                }
            }
            for (const std::string &k : newOrder)
            {
                outLines.insert(outLines.begin() + static_cast<std::ptrdiff_t>(insertPos), winners[k].raw);
                ++insertPos;
                ++res.added;
            }
            res.bytes = joinLines(outLines);
            return res;
        }

        Result mergeCarCols(const std::vector<uint8_t> &base, const std::vector<Source> &mods, const Context &ctx)
        {
            Result res;
            std::vector<std::string> baseLines = splitLines(base);

            struct SectionSpan
            {
                size_t start = 0;
                size_t end = 0;
                bool found = false;
            };
            std::map<std::string, SectionSpan> spans;
            std::unordered_map<std::string, size_t> keyToLine;

            std::string sec;
            int colIdx = 0;
            for (size_t i = 0; i < baseLines.size(); ++i)
            {
                const std::string t = trimCopy(baseLines[i]);
                if (isCommentOrBlank(t))
                    continue;
                const std::string low = lowerCopy(t);
                if (low == "col" || low == "car" || low == "car4")
                {
                    sec = low;
                    spans[sec] = {i + 1, i + 1, true};
                    colIdx = 0;
                    continue;
                }
                if (low == "end")
                {
                    if (!sec.empty())
                        spans[sec].end = i;
                    sec.clear();
                    continue;
                }
                if (sec == "col")
                {
                    keyToLine["col:" + std::to_string(colIdx++)] = i;
                }
                else if (sec == "car" || sec == "car4")
                {
                    const auto tok = splitTokens(t);
                    if (!tok.empty())
                        keyToLine[sec + ":" + lowerCopy(tok[0])] = i;
                }
            }

            struct Winner
            {
                std::string mod;
                std::string sec;
                std::string raw;
                bool isNew = false;
            };
            std::unordered_map<std::string, Winner> winners;
            std::vector<std::string> newOrder;

            for (const Source &src : mods)
            {
                if (!src.bytes)
                    continue;
                const auto lines = splitLines(*src.bytes);
                std::string msec;
                int mcol = 0;
                for (const std::string &l : lines)
                {
                    const std::string t = trimCopy(l);
                    if (isCommentOrBlank(t))
                        continue;
                    const std::string low = lowerCopy(t);
                    if (low == "col" || low == "car" || low == "car4")
                    {
                        msec = low;
                        mcol = 0;
                        continue;
                    }
                    if (low == "end")
                    {
                        msec.clear();
                        continue;
                    }
                    if (msec.empty())
                        continue;

                    const auto tok = splitTokens(t);
                    std::string key;
                    if (msec == "col")
                    {
                        const int idx = mcol++;
                        if (ctx.guards && tok.size() < 3)
                        {
                            ++res.misfits;
                            res.guardNotes.push_back(src.mod + ": refused carcols col #" + std::to_string(idx) + " (< 3 RGB fields)");
                            continue;
                        }
                        if (ctx.guards && idx >= 128)
                        {
                            ++res.guarded;
                            res.guardNotes.push_back(src.mod + ": refused carcols col #" + std::to_string(idx) + " (PS2 128-entry cap)");
                            continue;
                        }
                        key = "col:" + std::to_string(idx);
                    }
                    else
                    {
                        const size_t minCols = (msec == "car4") ? 5u : 3u;
                        if (ctx.guards && tok.size() < minCols)
                        {
                            ++res.misfits;
                            res.guardNotes.push_back(src.mod + ": refused carcols " + msec + " line (too few columns)");
                            continue;
                        }
                        key = msec + ":" + lowerCopy(tok[0]);
                    }

                    const auto baseIt = keyToLine.find(key);
                    if (baseIt != keyToLine.end())
                    {
                        if (trimCopy(baseLines[baseIt->second]) == t)
                            continue;
                        auto winIt = winners.find(key);
                        if (winIt != winners.end() && winIt->second.mod != src.mod)
                        {
                            ++res.conflicts;
                            res.notes.push_back(key + ": " + winIt->second.mod + " and " + src.mod + "; " + src.mod + " wins");
                        }
                        winners[key] = Winner{src.mod, msec, l, false};
                    }
                    else
                    {
                        auto winIt = winners.find(key);
                        if (winIt == winners.end())
                            newOrder.push_back(key);
                        else if (winIt->second.mod != src.mod)
                        {
                            ++res.conflicts;
                            res.notes.push_back(key + ": " + winIt->second.mod + " and " + src.mod + "; " + src.mod + " wins");
                        }
                        winners[key] = Winner{src.mod, msec, l, true};
                    }
                }
            }

            std::vector<std::string> outLines = baseLines;
            for (const auto &[k, w] : winners)
            {
                if (!w.isNew)
                {
                    outLines[keyToLine[k]] = w.raw;
                    ++res.changed;
                }
            }
            // Append added entries right before their section's `end`.
            for (const std::string &secName : {"col", "car", "car4"})
            {
                std::vector<std::string> toAdd;
                for (const std::string &k : newOrder)
                    if (winners[k].sec == secName)
                        toAdd.push_back(winners[k].raw);
                if (toAdd.empty())
                    continue;
                // Re-locate `end` for this section in outLines.
                size_t insertAt = outLines.size();
                bool inSec = false;
                for (size_t i = 0; i < outLines.size(); ++i)
                {
                    const std::string low = lowerCopy(trimCopy(outLines[i]));
                    if (low == secName)
                        inSec = true;
                    else if (inSec && low == "end")
                    {
                        insertAt = i;
                        break;
                    }
                }
                outLines.insert(outLines.begin() + static_cast<std::ptrdiff_t>(insertAt), toAdd.begin(), toAdd.end());
                res.added += toAdd.size();
            }

            res.bytes = joinLines(outLines);
            return res;
        }
    } // namespace

    Kind kindOf(const std::string &discPath)
    {
        const std::string name = fileNameOnly(discPath);
        if (name == "handling.cfg")
            return Kind::Handling;
        if (name == "weapon.dat")
            return Kind::Weapon;
        if (name == "carcols.dat")
            return Kind::CarCols;
        if (datafiles::handles(discPath))
            return Kind::DataFile;
        return Kind::None;
    }

    const char *kindName(Kind kind)
    {
        switch (kind)
        {
        case Kind::Handling: return "handling";
        case Kind::Weapon: return "weapon";
        case Kind::CarCols: return "carcols";
        case Kind::DataFile: return "datafile";
        default: return "none";
        }
    }

    Result run(Kind kind, const std::vector<uint8_t> &base, const std::vector<Source> &mods, const Context &ctx)
    {
        if (!vcs_env::defaultOn("VCS_DATA_MERGE") || kind == Kind::None)
        {
            Result res;
            if (!mods.empty() && mods.back().bytes)
                res.bytes = *mods.back().bytes;
            else
                res.bytes = base;
            return res;
        }
        if (kind == Kind::DataFile)
            return datafiles::run(ctx.discPath, base, mods, ctx);
        if (kind == Kind::CarCols)
            return mergeCarCols(base, mods, ctx);
        return mergeKeyedSimple(kind, base, mods, ctx);
    }
} // namespace vcs::mods::merge
