// [gta-recomp][sa] Untimed VU1 programs (docs/PERFORMANCE.md): whole VU1 programs listed with "@untimed" or
// "@untimed_segs" in game/vcs/vu1_uploads.txt (tools/vu1_recomp.py) run here as straight C++ over VU1 data memory
// instead of on VU1Interpreter.
//
// Switches:
//   VCS_UNTIMED=0          all off (VU1Interpreter runs everything as before)
//   VCS_UNTIMED_ONLY=a,b   enable only named untimed programs
//   VCS_UNTIMED_SKIP=a,b   skip named untimed programs
//   VCS_UNTIMED_VERIFY=1   run both untimed (on scratch) and VU1Interpreter; compare kicks & DMEM byte-by-byte
//   VCS_UNTIMED_STAT=1     periodic batch/kick/timing summary on stderr (+ remaining VU1 code signatures)
//   VCS_UNTIMED_WHY=1      log first mismatch byte offset for non-matching resident VU1 images (with STAT)
//   VCS_UNTIMED_DUMP=<dir> dump verify mismatch artifacts / remaining VU1 code images
//   VCS_UNTIMED_FLAG_LAT   override flag pipeline latency in pairs (default 4)
//   VCS_UNTIMED_Q_ADJ      subtract pairs from DIV / SQRT Q latency (default 0)

#include "game/vcs_hle_untimed.h"

#include "runtime/gs/gs_draw_source.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_host_std.h"
#include "runtime/ps2_vu1_tap.h"
#include "runtime/ps2_vu1_untimed.h"

#include <algorithm>
#include <cfenv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace vcs::hleuntimed
{
    namespace
    {
        bool envFlag(const char *name, bool fallback)
        {
            const char *v = std::getenv(name);
            if (!v || !*v)
                return fallback;
            return v[0] != '0';
        }

        uint32_t envU32(const char *name, uint32_t fallback)
        {
            const char *v = std::getenv(name);
            if (!v || !*v)
                return fallback;
            return static_cast<uint32_t>(std::max(0, std::atoi(v)));
        }

        bool inCsvList(const char *envName, const char *target)
        {
            const char *raw = std::getenv(envName);
            if (!raw || !*raw || !target)
                return false;
            const size_t tlen = std::strlen(target);
            const char *p = raw;
            while (*p)
            {
                while (*p == ',' || *p == ' ' || *p == '\t')
                    ++p;
                const char *start = p;
                while (*p && *p != ',')
                    ++p;
                const char *end = p;
                while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
                    --end;
                if (static_cast<size_t>(end - start) == tlen && std::memcmp(start, target, tlen) == 0)
                    return true;
                if (*p == ',')
                    ++p;
            }
            return false;
        }

        const bool kTuned = [] {
            g_vu1UntimedFlagLat = envU32("VCS_UNTIMED_FLAG_LAT", 4u);
            g_vu1UntimedQAdj = envU32("VCS_UNTIMED_Q_ADJ", 0u);
            return true;
        }();

        const bool kEnabled = envFlag("VCS_UNTIMED", true);
        const bool kVerify = envFlag("VCS_UNTIMED_VERIFY", false);
        const bool kStat = envFlag("VCS_UNTIMED_STAT", false);

        struct Entry
        {
            const char *name;
            uint32_t tag;
            const Vu1UntimedProgram *prog = nullptr;
            bool enabled = true;
            bool broken = false;
            bool resident = false;
            uint64_t codeGen = ~0ull;
            uint64_t batches = 0, kicks = 0, ns = 0, vuNs = 0;
            uint64_t verified = 0, differed = 0;
        };

        Entry g_entries[] = {
            {"vcs_setup_2b50", 0x2b50u},
            {"vcs_0030_d0629d8e", 0x0030u},
        };
        constexpr size_t kEntries = sizeof(g_entries) / sizeof(g_entries[0]);
        constexpr uint64_t kMaxPairs = 50'000'000u;

        void initEntries()
        {
            static bool done = false;
            if (done)
                return;
            done = true;
            const char *onlyEnv = std::getenv("VCS_UNTIMED_ONLY");
            const bool hasOnly = onlyEnv && *onlyEnv;
            for (Entry &e : g_entries)
            {
                e.prog = vu1FindUntimed(e.name);
                e.enabled = (!hasOnly || inCsvList("VCS_UNTIMED_ONLY", e.name)) && !inCsvList("VCS_UNTIMED_SKIP", e.name);
                if (kEnabled && e.enabled && !e.prog)
                    std::fprintf(stderr, "[vcs-untimed] generated VU1 lacks %s (run tools/recompile.py): falling back to VU1\n",
                                 e.name);
            }
        }

        Vu1UntimedState g_u;

        // Verify mode buffers and state
        std::vector<uint8_t> g_scratch, g_input;
        Vu1UntimedState g_stateBefore;
        uint32_t g_startPc = 0;
        std::vector<std::vector<uint8_t>> g_nativeKicks, g_vuKicks;
        bool g_verifyPending = false;
        Entry *g_verifyEntry = nullptr;
        std::chrono::steady_clock::time_point g_vuStart;
        uint64_t g_verified = 0, g_mismatches = 0;

        int g_callerRounding = FE_TONEAREST;
        uint32_t g_tag = 0;
        uint64_t g_kickCount = 0;

        void sendKick(void *, const uint8_t *packet, uint32_t bytes)
        {
            GS *gs = ps2hle::gs();
            if (!gs)
                return;
            ++g_kickCount;
            std::fesetround(g_callerRounding);
            gsSetPath1Producer(g_tag, false);
            gsSetCurrentGifPath(1u);
            gs->processGIFPacket(packet, bytes);
            gsSetCurrentGifPath(3u);
            std::fesetround(FE_TOWARDZERO);
        }

        void captureKick(void *, const uint8_t *packet, uint32_t bytes)
        {
            g_nativeKicks.emplace_back(packet, packet + bytes);
        }

        void packedMasks(uint32_t desc, uint32_t m[4])
        {
            m[0] = m[1] = m[2] = m[3] = 0xFFFFFFFFu;
            switch (desc)
            {
            case 0x0: m[0] = 0x7FFu; m[1] = m[2] = m[3] = 0u; break;                               // PRIM
            case 0x1: m[0] = m[1] = m[2] = m[3] = 0xFFu; break;                                    // RGBAQ
            case 0x2: m[3] = 0u; break;                                                            // ST
            case 0x3: m[0] = m[1] = 0x3FFFu; m[2] = m[3] = 0u; break;                              // UV
            case 0x4: case 0xD: m[0] = m[1] = 0xFFFFu; m[2] = 0x0FFFFFF0u; m[3] = 0x8FF0u; break; // XYZF2 / XYZF3
            case 0x5: case 0xC: m[0] = m[1] = 0xFFFFu; m[3] = 0x8000u; break;                      // XYZ2 / XYZ3
            case 0xA: m[0] = m[1] = m[2] = 0u; m[3] = 0x0FF0u; break;                              // FOG
            case 0xF: m[0] = m[1] = m[2] = m[3] = 0u; break;                                       // NOP
            default: break;
            }
        }

        bool packetsEqual(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, size_t &firstByte)
        {
            firstByte = 0;
            if (a.size() != b.size())
            {
                firstByte = std::min(a.size(), b.size());
                return false;
            }
            size_t pos = 0;
            while (pos + 16 <= a.size())
            {
                if (std::memcmp(&a[pos], &b[pos], 16) != 0)
                {
                    firstByte = pos;
                    return false;
                }
                uint64_t lo, hi;
                std::memcpy(&lo, &a[pos], 8);
                std::memcpy(&hi, &a[pos + 8], 8);
                pos += 16;
                const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu);
                const uint32_t flg = static_cast<uint32_t>((lo >> 58) & 3u);
                uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu);
                if (nreg == 0u)
                    nreg = 16u;
                const size_t qwords = flg == 0 ? size_t(nloop) * nreg : flg == 1 ? (size_t(nloop) * nreg + 1) / 2 : nloop;
                for (size_t q = 0; q < qwords && pos + 16 <= a.size(); ++q, pos += 16)
                {
                    uint32_t m[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
                    if (flg == 0)
                        packedMasks(static_cast<uint32_t>((hi >> (4 * (q % nreg))) & 0xFu), m);
                    uint32_t x[4], y[4];
                    std::memcpy(x, &a[pos], 16);
                    std::memcpy(y, &b[pos], 16);
                    for (int w = 0; w < 4; ++w)
                    {
                        if ((x[w] ^ y[w]) & m[w])
                        {
                            firstByte = pos + size_t(w) * 4;
                            return false;
                        }
                    }
                }
            }
            return true;
        }

        Entry *residentEntry(const ps2hle::MscalContext &c)
        {
            for (Entry &e : g_entries)
            {
                if (!e.prog || !e.enabled || e.broken)
                    continue;
                if (c.startPc < e.prog->vuAddress || c.startPc >= e.prog->vuAddress + e.prog->bytes)
                    continue;
                if (c.codeGeneration != e.codeGen)
                {
                    e.codeGen = c.codeGeneration;
                    e.resident = c.vuCode && e.prog->vuAddress + e.prog->bytes <= 0x4000u &&
                                 std::memcmp(c.vuCode + e.prog->vuAddress, e.prog->code, e.prog->bytes) == 0;
                }
                if (e.resident)
                    return &e;
            }
            return nullptr;
        }

        void settle()
        {
            g_u.t += 1000u;
            Vu1Untimed::commitQ(g_u);
            Vu1Untimed::commitP(g_u);
            Vu1Untimed::commitFlags(g_u);
        }

        uint64_t g_whyGen = ~0ull, g_whyHash = 0;
        bool g_whyNew = false;
        std::map<std::pair<uint32_t, uint32_t>, std::pair<uint64_t, uint64_t>> g_vu1Left;

        void report()
        {
            static auto last = ps2x::hostNow();
            const auto now = ps2x::hostNow();
            if (now - last < std::chrono::seconds(5))
                return;
            last = now;
            for (Entry &e : g_entries)
            {
                if (e.batches == 0)
                    continue;
                std::fprintf(stderr, "[vcs-untimed] %-18s batches %llu kicks %llu untimed %.1f ms%s",
                             e.name, (unsigned long long)e.batches, (unsigned long long)e.kicks, e.ns / 1e6,
                             kVerify ? "" : "\n");
                if (kVerify)
                    std::fprintf(stderr, " | VU1 %.1f ms (%.2fx)\n", e.vuNs / 1e6,
                                 e.ns ? double(e.vuNs) / double(e.ns) : 0.0);
                e.batches = e.kicks = e.ns = e.vuNs = 0;
            }
            for (const auto &kv : g_vu1Left)
                std::fprintf(stderr, "[vcs-untimed] VU1 still runs pc 0x%04x image %08x: %llu batches, %llu vertices\n",
                             kv.first.first, kv.first.second,
                             (unsigned long long)kv.second.first, (unsigned long long)kv.second.second);
            g_vu1Left.clear();
        }

        void logResidualImage(const ps2hle::MscalContext &c)
        {
            static std::set<uint64_t> s_whySeen;
            if (c.codeGeneration != g_whyGen)
            {
                g_whyGen = c.codeGeneration;
                uint64_t h = 1469598103934665603ull;
                for (uint32_t i = 0; i < 0x4000u; ++i)
                    h = (h ^ c.vuCode[i]) * 1099511628211ull;
                g_whyNew = envFlag("VCS_UNTIMED_WHY", false) && s_whySeen.insert(h).second;
                g_whyHash = h;
            }
            auto &l = g_vu1Left[{c.startPc, static_cast<uint32_t>(g_whyHash)}];
            if (g_whyNew)
            {
                g_whyNew = false;
                if (const char *dir = std::getenv("VCS_UNTIMED_DUMP"); dir && *dir)
                {
                    char path[512];
                    std::snprintf(path, sizeof(path), "%s/left_%04x_%08x_code.bin", dir, c.startPc,
                                  static_cast<uint32_t>(g_whyHash));
                    if (FILE *f = std::fopen(path, "wb"))
                    {
                        std::fwrite(c.vuCode, 1, 0x4000u, f);
                        std::fclose(f);
                    }
                }
                for (const Entry &x : g_entries)
                {
                    if (!x.prog || x.prog->vuAddress + x.prog->bytes > 0x4000u)
                        continue;
                    const uint8_t *want = reinterpret_cast<const uint8_t *>(x.prog->code);
                    uint32_t at = 0;
                    while (at < x.prog->bytes && c.vuCode[x.prog->vuAddress + at] == want[at])
                        ++at;
                    if (at < x.prog->bytes)
                        std::fprintf(stderr, "[vcs-untimed] pc 0x%04x image %08x: %s differs first at VU 0x%04x (of 0x%x)\n",
                                     c.startPc, static_cast<uint32_t>(g_whyHash), x.name, x.prog->vuAddress + at,
                                     x.prog->bytes);
                }
            }
            ++l.first;
            l.second += c.itop;
            if (!kVerify)
                report();
        }

        void writeVerifyDump(std::FILE *f, const std::vector<std::vector<uint8_t>> &nativeKicks,
                             const std::vector<std::vector<uint8_t>> &vuKicks, const uint8_t *scratch,
                             const uint8_t *vuData, const uint8_t *input, uint32_t startPc, const VU1State &before)
        {
            auto put = [f](const std::vector<std::vector<uint8_t>> &kicks) {
                const uint32_t n = static_cast<uint32_t>(kicks.size());
                std::fwrite(&n, 4, 1, f);
                for (const auto &k : kicks)
                {
                    const uint32_t b = static_cast<uint32_t>(k.size());
                    std::fwrite(&b, 4, 1, f);
                    std::fwrite(k.data(), 1, k.size(), f);
                }
            };
            put(nativeKicks);
            put(vuKicks);
            std::fwrite(scratch, 1, 0x4000u, f);
            std::fwrite(vuData, 1, 0x4000u, f);
            std::fwrite(input, 1, 0x4000u, f);
            std::fwrite(&startPc, 4, 1, f);
            std::fwrite(&before, sizeof(VU1State), 1, f);
        }
    }

    bool beforeMscal(const ps2hle::MscalContext &c)
    {
        (void)kTuned;
        if (!kEnabled || !c.vuData)
            return false;
        initEntries();
        Entry *e = residentEntry(c);
        if (!e)
        {
            if (kStat && c.vuCode)
                logResidualImage(c);
            return false;
        }
        VU1State *const vs = vu1RuntimeState();
        if (!vs)
            return false;

        const uint32_t startPc = c.startPc;
        static bool s_announced[kEntries] = {};
        const size_t idx = static_cast<size_t>(e - g_entries);
        if (!s_announced[idx])
        {
            s_announced[idx] = true;
            std::fprintf(stderr, "[vcs-untimed] %s runs untimed%s (VCS_UNTIMED=0: VU1)\n", e->name,
                         kVerify ? ", verifying against VU1" : "");
        }

        const VU1State vuBefore = *vs;
        g_u.s = vuBefore;
        g_u.qPending = false;
        g_u.fqCount = g_u.fqHead = 0;
        g_u.pq[0].valid = g_u.pq[1].valid = false;
        g_u.workingClip = vuBefore.clip & 0xFFFFFFu;
        g_u.efuFree = g_u.kickEnd = 0;
        g_u.t += 1000u;
        g_u.s.top = c.top;
        g_u.s.itop = c.itop;
        g_u.error = false;
        g_tag = e->tag;
        if (kVerify)
        {
            g_scratch.assign(c.vuData, c.vuData + 0x4000u);
            g_input = g_scratch;
            g_stateBefore = g_u;
            g_startPc = startPc;
            g_u.data = g_scratch.data();
            g_u.kick = &captureKick;
            g_nativeKicks.clear();
        }
        else
        {
            g_u.data = c.vuData;
            g_u.kick = &sendKick;
        }
        g_u.kickCtx = nullptr;
        g_callerRounding = std::fegetround();
        const uint64_t kicks0 = g_kickCount;
        const auto t0 = kStat ? ps2x::hostNow() : std::chrono::steady_clock::time_point{};
        std::fesetround(FE_TOWARDZERO);
        const Vu1UntimedResult r = e->prog->fn(g_u, startPc, kMaxPairs);
        std::fesetround(g_callerRounding);

        if (kStat)
        {
            e->ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ps2x::hostNow() - t0).count());
            ++e->batches;
            e->kicks += kVerify ? g_nativeKicks.size() : (g_kickCount - kicks0);
            if (!kVerify)
                report();
        }
        if (r != Vu1UntimedResult::Ended)
        {
            const bool sentKicks = (g_kickCount > kicks0);
            std::fprintf(stderr,
                         "[vcs-untimed] %s stopped at VU 0x%04x (start 0x%04x, %s): disabling untimed entry\n",
                         e->name, g_u.errorPc, startPc,
                         sentKicks ? "kicks already sent" : "no kicks sent");
            e->broken = true;
            return !kVerify && sentKicks;
        }
        if (!kVerify)
        {
            settle();
            *vs = g_u.s;
            vs->cycles = vuBefore.cycles;
            vs->ebit = vuBefore.ebit;
            vs->haltAfterDelaySlot = vuBefore.haltAfterDelaySlot;
            vs->branchPending = vuBefore.branchPending;
            vs->branchTarget = vuBefore.branchTarget;
            vs->branchDelay = vuBefore.branchDelay;
            vs->dBitEnabled = vuBefore.dBitEnabled;
            vs->tBitEnabled = vuBefore.tBitEnabled;
            vs->stoppedByD = vuBefore.stoppedByD;
            vs->stoppedByT = vuBefore.stoppedByT;
            return true;
        }

        g_vuKicks.clear();
        ps2vu1tap::g_kicks = &g_vuKicks;
        g_verifyPending = true;
        g_verifyEntry = e;
        g_vuStart = ps2x::hostNow();
        return false;
    }

    void afterMscal(const ps2hle::MscalContext &c)
    {
        if (!g_verifyPending)
            return;
        g_verifyPending = false;
        ps2vu1tap::g_kicks = nullptr;
        ++g_verified;
        Entry *const e = g_verifyEntry;
        if (e)
            ++e->verified;
        if (kStat && e)
            e->vuNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ps2x::hostNow() - g_vuStart).count());

        bool same = g_nativeKicks.size() == g_vuKicks.size();
        size_t firstKick = 0, firstByte = 0;
        for (size_t k = 0; same && k < g_vuKicks.size(); ++k)
        {
            if (!packetsEqual(g_nativeKicks[k], g_vuKicks[k], firstByte))
            {
                same = false;
                firstKick = k;
            }
        }
        size_t memDiff = 0, firstMem = 0;
        if (c.vuData)
        {
            for (size_t i = 0; i < 0x4000u; ++i)
            {
                if (g_scratch[i] != c.vuData[i] && memDiff++ == 0)
                    firstMem = i;
            }
        }
        if (!same || memDiff != 0u)
        {
            if (const char *dumpDir = std::getenv("VCS_UNTIMED_DUMP"); dumpDir && *dumpDir && g_mismatches < 8)
            {
                char path[512];
                std::snprintf(path, sizeof(path), "%s/untimed_%s_%llu.bin", dumpDir, e ? e->name : "x",
                              (unsigned long long)g_verified);
                if (FILE *f = std::fopen(path, "wb"))
                {
                    writeVerifyDump(f, g_nativeKicks, g_vuKicks, g_scratch.data(), c.vuData, g_input.data(), g_startPc,
                                    g_stateBefore.s);
                    std::fclose(f);
                }
            }
            ++g_mismatches;
            if (e)
                ++e->differed;
            if (g_mismatches <= 30)
            {
                std::fprintf(stderr,
                             "[vcs-untimed] verify #%llu %s start 0x%04x: kicks %zu/%zu%s (kick %zu byte %zu), DMEM diffs %zu (first 0x%zx)\n",
                             (unsigned long long)g_verified, e ? e->name : "?", g_startPc, g_nativeKicks.size(),
                             g_vuKicks.size(), same ? " same" : " DIFFER", firstKick, firstByte, memDiff, firstMem);
            }
        }
        if ((g_verified & 255u) == 0u || (!same || memDiff != 0u))
        {
            std::fprintf(stderr, "[vcs-untimed] verify summary: %llu checked, %llu differed",
                         (unsigned long long)g_verified, (unsigned long long)g_mismatches);
            for (const Entry &x : g_entries)
                if (x.verified)
                    std::fprintf(stderr, " %s=%llu/%llu", x.name, (unsigned long long)x.differed,
                                 (unsigned long long)x.verified);
            std::fprintf(stderr, "\n");
        }
        if (kStat)
            report();
    }
}
