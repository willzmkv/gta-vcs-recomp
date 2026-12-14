// [gta-recomp][sa] Untimed copies of whole VU1 programs: tools/vu1_recomp.py writes one C++ function per program listed
// with "@untimed NAME SOURCE..." / "@untimed_segs NAME ..." in game/vcs/vu1_uploads.txt. A game hook runs it on the
// MSCAL instead of the VU1. The arithmetic is the compiled code's (vu1v / vu1fast, the throughput variant), so the
// results match the VU1; of the timing model only what the program can observe is kept: one cycle per pair, the
// Q / P / MAC / clip result latencies and the DIV / EFU / XGKICK stalls. No cycle budget, no per-pair commit or
// GIF transfer bookkeeping: an XGKICK hands the whole packet over at once.
#pragma once

#include "runtime/ps2_vu1_compiled.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

// [gta-recomp][sa] Tuning of the untimed model (defined in ps2_vu1_core.cpp; configured by VCS_UNTIMED_FLAG_LAT /
// VCS_UNTIMED_Q_ADJ): pairs before MAC / clip flags become visible (VU1: 4) and Q latency adjustment.
extern uint32_t g_vu1UntimedFlagLat, g_vu1UntimedQAdj;

struct Vu1UntimedState
{
    Vu1UntimedState()
    {
        s.vf[0][3] = 1.0f; // VF00 = (0, 0, 0, 1)
        s.q = 1.0f;
        s.r = 0x3F800000u;
    }
    VU1State s{};
    uint64_t t = 0; // cycle (one per pair plus stalls)
    // Q (DIV / SQRT / RSQRT)
    bool qPending = false;
    uint64_t qReady = 0;
    float qValue = 0.0f;
    // P (EFU): two results in flight at most, in issue order
    struct PEntry
    {
        bool valid;
        uint64_t ready;
        float value;
    } pq[2]{};
    uint64_t efuFree = 0;
    // MAC / clip flag results in flight (issue order)
    struct FEntry
    {
        uint64_t ready;
        uint32_t value;
        bool clip;
    } fq[16]{};
    uint32_t fqHead = 0, fqCount = 0;
    uint32_t workingClip = 0;
    // XGKICK: the transfer is over at kickEnd (a later XGKICK waits for it)
    uint64_t kickEnd = 0;
    void (*kick)(void *ctx, const uint8_t *packet, uint32_t bytes) = nullptr;
    void *kickCtx = nullptr;
    uint8_t *data = nullptr;
    bool error = false;
    uint32_t errorPc = 0;
    uint64_t pairsRun = 0;
};

namespace Vu1Untimed
{
    VU1_FORCEINLINE void commitFlags(Vu1UntimedState &u)
    {
        while (u.fqCount != 0u && u.fq[u.fqHead].ready <= u.t)
        {
            const Vu1UntimedState::FEntry &e = u.fq[u.fqHead];
            if (e.clip)
                u.s.clip = e.value;
            else
                u.s.mac = e.value;
            u.fqHead = (u.fqHead + 1u) & 15u;
            --u.fqCount;
        }
    }
    VU1_FORCEINLINE void pushFlag(Vu1UntimedState &u, uint32_t value, bool clip)
    {
        if (u.fqCount == 16u)
        {
            // more than 16 in flight cannot be (4-cycle latency): drop the oldest
            u.fqHead = (u.fqHead + 1u) & 15u;
            --u.fqCount;
        }
        Vu1UntimedState::FEntry &e = u.fq[(u.fqHead + u.fqCount) & 15u];
        e.ready = u.t + g_vu1UntimedFlagLat; // VU1Interpreter::kFmacLatency (4)
        e.value = value;
        e.clip = clip;
        ++u.fqCount;
    }
    VU1_FORCEINLINE void queueMac(Vu1UntimedState &u, uint32_t mac) { pushFlag(u, mac & 0xFFFFu, false); }
    VU1_FORCEINLINE void queueClip(Vu1UntimedState &u, uint32_t clip)
    {
        u.workingClip = ((u.workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
        pushFlag(u, u.workingClip, true);
    }
    VU1_FORCEINLINE void queueFcset(Vu1UntimedState &u, uint32_t clip)
    {
        u.workingClip = clip & 0xFFFFFFu;
        pushFlag(u, u.workingClip, true);
    }

    VU1_FORCEINLINE void commitQ(Vu1UntimedState &u)
    {
        if (u.qPending && u.qReady <= u.t)
        {
            u.s.q = u.qValue;
            u.qPending = false;
        }
    }
    // a DIV / SQRT / RSQRT / WAITQ pair waits for the one in flight
    VU1_FORCEINLINE void waitQ(Vu1UntimedState &u)
    {
        if (u.qPending)
        {
            if (u.qReady > u.t)
                u.t = u.qReady;
            commitQ(u);
        }
    }
    VU1_FORCEINLINE void queueQ(Vu1UntimedState &u, float value, uint32_t latency)
    {
        u.qPending = true;
        u.qReady = u.t + (latency > g_vu1UntimedQAdj ? latency - g_vu1UntimedQAdj : 0u);
        u.qValue = vu1fast::result(value);
    }
    inline void div(Vu1UntimedState &u, float numRaw, float denRaw)
    {
        const float num = vu1fast::operand(numRaw);
        const float den = vu1fast::operand(denRaw);
        float value;
        if (den == 0.0f)
            value = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        else
            value = num / den;
        queueQ(u, value, 7u);
    }
    inline void sqrt(Vu1UntimedState &u, float valueRaw)
    {
        const float value = vu1fast::operand(valueRaw);
        queueQ(u, std::sqrt(std::fabs(value)), 7u);
    }
    inline void rsqrt(Vu1UntimedState &u, float numRaw, float radicandRaw)
    {
        const float num = vu1fast::operand(numRaw);
        const float den = std::sqrt(std::fabs(vu1fast::operand(radicandRaw)));
        float value;
        if (den != 0.0f)
            value = num / den;
        else
            value = std::signbit(num) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        queueQ(u, value, 13u);
    }

    VU1_FORCEINLINE void commitP(Vu1UntimedState &u)
    {
        for (;;)
        {
            Vu1UntimedState::PEntry *earliest = nullptr;
            for (Vu1UntimedState::PEntry &e : u.pq)
                if (e.valid && e.ready <= u.t && (!earliest || e.ready < earliest->ready))
                    earliest = &e;
            if (!earliest)
                break;
            u.s.p = earliest->value;
            earliest->valid = false;
        }
    }
    VU1_FORCEINLINE void waitEfu(Vu1UntimedState &u)
    {
        if (u.efuFree > u.t)
            u.t = u.efuFree;
        commitP(u);
    }
    // Wait until all pending EFU results have finished and commit P (used by WAITP before upper+lower).
    VU1_FORCEINLINE void waitP(Vu1UntimedState &u)
    {
        waitEfu(u);
        for (const Vu1UntimedState::PEntry &e : u.pq)
            if (e.valid && e.ready > u.t)
                u.t = e.ready;
        commitP(u);
    }
    inline void queueP(Vu1UntimedState &u, float value, uint32_t latency)
    {
        value = vu1fast::result(value);
        for (Vu1UntimedState::PEntry &e : u.pq)
            if (!e.valid)
            {
                e = {true, u.t + latency, value};
                u.efuFree = u.t + (latency > 0u ? latency - 1u : 0u);
                return;
            }
        u.error = true;
        u.errorPc = u.s.pc;
    }

    VU1_FORCEINLINE void queueStore(Vu1UntimedState &u, uint32_t address, const uint32_t words[4], uint8_t laneMask)
    {
        uint8_t *const d = u.data + address;
        if (laneMask == 0xFu)
            std::memcpy(d, words, 16u);
        else
            for (uint32_t c = 0; c < 4u; ++c)
                if ((laneMask & (8u >> c)) != 0u)
                    std::memcpy(d + c * 4u, &words[c], 4u);
    }

    // XGKICK: the packet (GIF tags up to the EOP one) goes over now; the transfer takes 2 cycles a qword
    inline void startXgkick(Vu1UntimedState &u, uint32_t qwordAddress)
    {
        if (u.kickEnd > u.t)
            u.t = u.kickEnd;
        uint32_t at = (qwordAddress * 16u) & 0x3FFFu;
        uint8_t packet[0x4000];
        uint32_t bytes = 0u;
        for (;;)
        {
            if (bytes + 16u > sizeof(packet))
            {
                u.error = true;
                return;
            }
            uint64_t tag;
            std::memcpy(&tag, u.data + at, 8u);
            const uint32_t nloop = static_cast<uint32_t>(tag & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tag >> 58) & 3u);
            uint32_t nreg = static_cast<uint32_t>((tag >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            uint32_t tagBytes = 16u;
            if (nloop != 0u)
            {
                if (format == 0u)
                    tagBytes += nloop * nreg * 16u;
                else if (format == 1u)
                    tagBytes += ((nloop * nreg + 1u) & ~1u) * 8u;
                else if (format == 2u)
                    tagBytes += nloop * 16u;
                else
                {
                    u.error = true;
                    return;
                }
            }
            if (bytes + tagBytes > sizeof(packet))
            {
                u.error = true;
                return;
            }
            for (uint32_t q = 0; q < tagBytes; q += 16u)
                std::memcpy(packet + bytes + q, u.data + ((at + q) & 0x3FFFu), 16u);
            bytes += tagBytes;
            at = (at + tagBytes) & 0x3FFFu;
            if ((tag >> 15) & 1u)
                break;
        }
        u.kickEnd = u.t + 2u * (bytes / 16u) - 1u;
        if (u.kick)
            u.kick(u.kickCtx, packet, bytes);
    }

    // the lower instructions the generator leaves to a helper (EFU, MFP, MAC flag reads)
    inline void lower(Vu1UntimedState &u, uint32_t instr)
    {
        VU1State &s = u.s;
        const uint32_t op = (instr >> 25) & 0x7Fu;
        const uint32_t it = (instr >> 16) & 0xFu, is = (instr >> 11) & 0xFu;
        const uint32_t ft = (instr >> 16) & 0x1Fu, fs = (instr >> 11) & 0x1Fu;
        if (op == 0x18u || op == 0x1Au || op == 0x1Bu) // FMEQ / FMAND / FMOR
        {
            commitFlags(u);
            if (it != 0u)
            {
                const uint32_t v = static_cast<uint32_t>(static_cast<uint16_t>(s.vi[is]));
                s.vi[it] = op == 0x18u ? ((s.mac & 0xFFFFu) == v ? 1 : 0) : op == 0x1Au ? static_cast<int32_t>(s.mac & v)
                                                                                         : static_cast<int32_t>(s.mac | v);
            }
            return;
        }
        if (op == 0x40u && (instr & 0x3Cu) == 0x3Cu)
        {
            const uint32_t sp = ((instr >> 4) & 0x7Cu) | (instr & 3u);
            const uint32_t comp = (instr >> 21) & 3u;
            switch (sp)
            {
            case 0x64: // MFP
            {
                commitP(u);
                const uint32_t dest = (instr >> 21) & 0xFu;
                for (uint32_t c = 0; c < 4u; ++c)
                    if (dest & (8u >> c))
                        s.vf[ft][c] = s.p;
                if (ft == 0u)
                {
                    static const float vf0[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                    std::memcpy(s.vf[0], vf0, 16);
                }
                return;
            }
            case 0x40: // RNEXT (as VU1Interpreter::execLower)
            case 0x41: // RGET
            {
                if (sp == 0x40u)
                {
                    const uint32_t x = (s.r >> 4) & 1u, y = (s.r >> 22) & 1u;
                    s.r = (((s.r << 1) ^ x ^ y) & 0x007FFFFFu) | 0x3F800000u;
                }
                float value;
                std::memcpy(&value, &s.r, sizeof(value));
                const uint32_t dest = (instr >> 21) & 0xFu;
                for (uint32_t c = 0; c < 4u; ++c)
                    if (dest & (8u >> c))
                        s.vf[ft][c] = value;
                if (ft == 0u)
                {
                    static const float vf0[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                    std::memcpy(s.vf[0], vf0, 16);
                }
                return;
            }
            case 0x42: // RINIT
            case 0x43: // RXOR
            {
                uint32_t bits;
                std::memcpy(&bits, &s.vf[fs][comp], sizeof(bits));
                s.r = 0x3F800000u | ((sp == 0x43u ? (s.r ^ bits) : bits) & 0x007FFFFFu);
                return;
            }
            case 0x70: // ESADD
            case 0x71: // ERSADD
            case 0x72: // ELENG
            case 0x73: // ERLENG
            {
                waitEfu(u);
                const float x = vu1fast::operand(s.vf[fs][0]);
                const float y = vu1fast::operand(s.vf[fs][1]);
                const float z = vu1fast::operand(s.vf[fs][2]);
                const float sum = x * x + y * y + z * z;
                if (sp == 0x70u)
                    queueP(u, sum, 11u);
                else if (sp == 0x71u)
                    queueP(u, sum != 0.0f ? 1.0f / sum : sum, 18u);
                else if (sp == 0x72u)
                    queueP(u, std::sqrt(sum), 18u);
                else // 0x73 ERLENG (used by VCS lighting/env routines 0x2700 / 0x2bf0)
                {
                    const float len = std::sqrt(sum);
                    queueP(u, len != 0.0f ? 1.0f / len : len, 24u);
                }
                return;
            }
            case 0x76: // ESUM
            {
                waitEfu(u);
                const float sum = vu1fast::operand(s.vf[fs][0]) + vu1fast::operand(s.vf[fs][1]) +
                                  vu1fast::operand(s.vf[fs][2]) + vu1fast::operand(s.vf[fs][3]);
                queueP(u, sum, 12u);
                return;
            }
            case 0x7A: // ERCPR
            {
                waitEfu(u);
                const float value = vu1fast::operand(s.vf[fs][comp]);
                queueP(u, value != 0.0f ? 1.0f / value : value, 12u);
                return;
            }
            case 0x78: // ESQRT
            {
                waitEfu(u);
                const float value = vu1fast::operand(s.vf[fs][comp]);
                queueP(u, value >= 0.0f ? std::sqrt(value) : value, 12u);
                return;
            }
            case 0x77: // ERSQRT
            {
                waitEfu(u);
                float value = vu1fast::operand(s.vf[fs][comp]);
                if (value >= 0.0f)
                {
                    value = std::sqrt(value);
                    if (value != 0.0f)
                        value = 1.0f / value;
                }
                queueP(u, value, 18u);
                return;
            }
            case 0x7B: // WAITP
                waitP(u);
                return;
            default:
                break;
            }
        }
        u.error = true; // not supported here: the caller falls back / reports
        u.errorPc = s.pc;
    }
}

enum class Vu1UntimedResult : uint8_t
{
    Ended,    // the program ran its E-bit delay slot
    Error,    // an instruction the untimed copy cannot run, a jump out of the program or the pair limit
};
using Vu1UntimedFn = Vu1UntimedResult (*)(Vu1UntimedState &u, uint32_t startPc, uint64_t maxPairs);

struct Vu1UntimedProgram
{
    const char *name;
    uint32_t vuAddress;  // where the code sits in VU1 code memory
    uint32_t bytes;
    const uint32_t *code; // the program's words (compare with VU1 code memory before running it)
    Vu1UntimedFn fn;
};

void vu1RegisterUntimed(const Vu1UntimedProgram *programs, size_t count);
// null when the generated code has no such program (recompiled before it was listed)
const Vu1UntimedProgram *vu1FindUntimed(const char *name);
// Live VU1 interpreter state pointer registered by PS2Runtime::initialize().
void vu1SetRuntimeState(VU1State *state);
VU1State *vu1RuntimeState();
