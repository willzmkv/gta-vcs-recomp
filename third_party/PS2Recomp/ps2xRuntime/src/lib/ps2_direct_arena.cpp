// [gta-recomp] Direct 4 GiB virtual guest memory arena (PS2X_DIRECT_ARENA).
#include "runtime/ps2_direct_arena.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_write_watch.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(__linux__)
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace ps2directarena
{
    namespace
    {
        constexpr size_t kMaxArenas = 4;
        constexpr uint32_t kPageShift = 12u;
        constexpr uint32_t kPageSize = 1u << kPageShift;
        constexpr uint8_t kWatchWrite = 1u;
        constexpr uint8_t kWatchRead = 2u;

        struct ArenaSlot
        {
            uint8_t *base = nullptr;
            size_t ramSize = 0;
            PS2Runtime *runtime = nullptr;
            bool writeWatchAttached = false;
            bool scratchpadInArena = false;
        };

        std::mutex g_arenaMutex;
        ArenaSlot g_arenas[kMaxArenas]{};
        std::atomic<int> g_activeCount{0};

        // Watchpoint page masks for primary RDRAM (128 MB -> 32768 pages) and Scratchpad (16 KB -> 4 pages).
        constexpr uint32_t kRdramPages = PS2_RAM_SIZE >> kPageShift;
        constexpr uint32_t kScratchPages = PS2_SCRATCHPAD_SIZE >> kPageShift;
        uint8_t g_rdramWatchMask[kRdramPages]{};
        uint8_t g_scratchWatchMask[kScratchPages]{};
        std::atomic<uint32_t> g_activeWatchCount{0};

        std::atomic<uint64_t> g_mmioReads{0};
        std::atomic<uint64_t> g_mmioWrites{0};
        std::atomic<uint64_t> g_mirrorReads{0};
        std::atomic<uint64_t> g_mirrorWrites{0};
        std::atomic<uint64_t> g_wrapReads{0};
        std::atomic<uint64_t> g_wrapWrites{0};
        std::atomic<uint64_t> g_scratchReads{0};
        std::atomic<uint64_t> g_scratchWrites{0};
        std::atomic<uint64_t> g_watchHits{0};
        std::atomic<uint64_t> g_rwatchHits{0};
        std::atomic<uint32_t> g_lastTrapMxcsr{0}; // the MXCSR the last trapped access was carried out in (the self-test)

        thread_local R5900Context *t_guestCtx = nullptr;

        struct alignas(8) Ps2PcRawEntry
        {
            uint32_t offset;
            uint32_t guestPc;
        };

        struct SortedPcEntry
        {
            uintptr_t rip;
            uint32_t guestPc;
        };

        std::once_flag g_pcTableOnce;
        std::vector<SortedPcEntry> g_pcTable;

#if defined(_WIN32)
        extern "C"
        {
            __attribute__((section("ps2pc$a"), used)) const Ps2PcRawEntry g_ps2PcBegin{0u, 0u};
            __attribute__((section("ps2pc$z"), used)) const Ps2PcRawEntry g_ps2PcEnd{0u, 0u};
        }

        void *g_vehHandle = nullptr;
        std::mutex g_stepMutex;
        struct StepState
        {
            DWORD tid = 0;
            uint32_t count = 0;
            void *pages[2]{};
            DWORD restoreProt[2]{};
        } g_stepState;
#elif defined(__linux__)
        extern "C"
        {
            extern const Ps2PcRawEntry __start_ps2pc[] __attribute__((weak));
            extern const Ps2PcRawEntry __stop_ps2pc[] __attribute__((weak));
        }

        struct sigaction g_prevSegv{};
        struct sigaction g_prevTrap{};
        bool g_sigInstalled = false;
        std::mutex g_stepMutex;
        struct StepState
        {
            pid_t tid = 0;
            uint32_t count = 0;
            void *pages[2]{};
            int restoreProt[2]{};
        } g_stepState;
#endif

        void initPcTable()
        {
            std::call_once(g_pcTableOnce, []() {
#if defined(_WIN32)
                const uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
                const Ps2PcRawEntry *begin = &g_ps2PcBegin + 1;
                const Ps2PcRawEntry *end = &g_ps2PcEnd;
                if (end > begin)
                {
                    g_pcTable.reserve(static_cast<size_t>(end - begin));
                    for (const Ps2PcRawEntry *p = begin; p < end; ++p)
                    {
                        if (p->offset == 0u && p->guestPc == 0u)
                            continue;
                        g_pcTable.push_back({imageBase + p->offset, p->guestPc});
                    }
                }
#elif defined(__linux__)
                if (__start_ps2pc && __stop_ps2pc && __stop_ps2pc > __start_ps2pc)
                {
                    g_pcTable.reserve(static_cast<size_t>(__stop_ps2pc - __start_ps2pc));
                    for (const Ps2PcRawEntry *p = __start_ps2pc; p < __stop_ps2pc; ++p)
                    {
                        if (p->offset == 0u && p->guestPc == 0u)
                            continue;
                        const int32_t rel = static_cast<int32_t>(p->offset);
                        const uintptr_t rip = reinterpret_cast<uintptr_t>(&p->offset) + static_cast<intptr_t>(rel);
                        g_pcTable.push_back({rip, p->guestPc});
                    }
                }
#endif
                std::sort(g_pcTable.begin(), g_pcTable.end(),
                          [](const SortedPcEntry &a, const SortedPcEntry &b) { return a.rip < b.rip; });
            });
        }

        uint32_t lookupGuestPc(uintptr_t rip)
        {
            initPcTable();
            if (g_pcTable.empty())
                return ~0u;
            const auto it = std::lower_bound(
                g_pcTable.begin(), g_pcTable.end(), rip,
                [](const SortedPcEntry &e, uintptr_t key) { return e.rip < key; });
            if (it != g_pcTable.end() && it->rip == rip)
                return it->guestPc;
            return ~0u;
        }

        ArenaSlot *findSlotByBase(const uint8_t *base)
        {
            if (!base)
                return nullptr;
            for (ArenaSlot &s : g_arenas)
                if (s.base == base)
                    return &s;
            return nullptr;
        }

        ArenaSlot *findSlotByFaultAddr(uintptr_t addr)
        {
            for (ArenaSlot &s : g_arenas)
            {
                if (!s.base)
                    continue;
                const uintptr_t base = reinterpret_cast<uintptr_t>(s.base);
                if (addr >= base && addr < base + kArenaReserveBytes)
                    return &s;
            }
            return nullptr;
        }

        uint8_t watchMaskForGuestOffset(uint64_t off)
        {
            if (g_activeWatchCount.load(std::memory_order_relaxed) == 0u)
                return 0u;
            if (off < PS2_RAM_SIZE)
                return g_rdramWatchMask[off >> kPageShift];
            if (off >= kArenaScratchpadOffset && off < kArenaScratchpadOffset + PS2_SCRATCHPAD_SIZE)
                return g_scratchWatchMask[(off - kArenaScratchpadOffset) >> kPageShift];
            return 0u;
        }

        bool logTelemetryEnabled()
        {
            static const bool on = []() {
                const char *e = std::getenv("PS2X_DIRECT_ARENA_LOG");
                return e && *e && e[0] != '0';
            }();
            return on;
        }

        struct DecodedMov
        {
            uint32_t size = 0;      // 1, 2, 4, 8, 16
            uint32_t instrLen = 0;  // byte length of instruction
            uint8_t reg = 0;        // 0..15 (GPR or XMM)
            bool isWrite = false;
            bool isXmm = false;
            bool highByteReg = false; // AH/CH/DH/BH (!hasRex && size==1 && reg in 4..7)
            uintptr_t ea = 0;         // effective memory address
        };

#if defined(_WIN32)
        uint64_t readHostGpr(const CONTEXT *c, uint8_t idx)
        {
            switch (idx & 15u)
            {
            case 0: return c->Rax;
            case 1: return c->Rcx;
            case 2: return c->Rdx;
            case 3: return c->Rbx;
            case 4: return c->Rsp;
            case 5: return c->Rbp;
            case 6: return c->Rsi;
            case 7: return c->Rdi;
            case 8: return c->R8;
            case 9: return c->R9;
            case 10: return c->R10;
            case 11: return c->R11;
            case 12: return c->R12;
            case 13: return c->R13;
            case 14: return c->R14;
            default: return c->R15;
            }
        }

        void writeHostGpr(CONTEXT *c, uint8_t idx, uint64_t val)
        {
            switch (idx & 15u)
            {
            case 0: c->Rax = val; break;
            case 1: c->Rcx = val; break;
            case 2: c->Rdx = val; break;
            case 3: c->Rbx = val; break;
            case 4: c->Rsp = val; break;
            case 5: c->Rbp = val; break;
            case 6: c->Rsi = val; break;
            case 7: c->Rdi = val; break;
            case 8: c->R8 = val; break;
            case 9: c->R9 = val; break;
            case 10: c->R10 = val; break;
            case 11: c->R11 = val; break;
            case 12: c->R12 = val; break;
            case 13: c->R13 = val; break;
            case 14: c->R14 = val; break;
            default: c->R15 = val; break;
            }
        }

        __m128i readHostXmm(const CONTEXT *c, uint8_t idx)
        {
            const M128A *xmms = &c->Xmm0;
            __m128i out;
            std::memcpy(&out, &xmms[idx & 15u], sizeof(out));
            return out;
        }

        void writeHostXmm(CONTEXT *c, uint8_t idx, __m128i val)
        {
            M128A *xmms = &c->Xmm0;
            std::memcpy(&xmms[idx & 15u], &val, sizeof(val));
        }

        uint32_t osProtForWatchMask(uint8_t mask)
        {
            if (mask & kWatchRead)
                return PAGE_NOACCESS;
            if (mask & kWatchWrite)
                return PAGE_READONLY;
            return PAGE_READWRITE;
        }
#elif defined(__linux__)
        constexpr int kRegMap[16] = {
            REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
            REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};

        uint64_t readHostGpr(const ucontext_t *uc, uint8_t idx)
        {
            return static_cast<uint64_t>(uc->uc_mcontext.gregs[kRegMap[idx & 15u]]);
        }

        void writeHostGpr(ucontext_t *uc, uint8_t idx, uint64_t val)
        {
            uc->uc_mcontext.gregs[kRegMap[idx & 15u]] = static_cast<greg_t>(val);
        }

        __m128i readHostXmm(const ucontext_t *uc, uint8_t idx)
        {
            __m128i out{};
            if (uc->uc_mcontext.fpregs)
                std::memcpy(&out, &uc->uc_mcontext.fpregs->_xmm[idx & 15u], sizeof(out));
            return out;
        }

        void writeHostXmm(ucontext_t *uc, uint8_t idx, __m128i val)
        {
            if (uc->uc_mcontext.fpregs)
                std::memcpy(&uc->uc_mcontext.fpregs->_xmm[idx & 15u], &val, sizeof(val));
        }

        int osProtForWatchMask(uint8_t mask)
        {
            if (mask & kWatchRead)
                return PROT_NONE;
            if (mask & kWatchWrite)
                return PROT_READ;
            return PROT_READ | PROT_WRITE;
        }
#endif

        template <typename HostCtx>
        bool decodeArenaMov(uintptr_t rip, const HostCtx *hc, DecodedMov &out)
        {
            const uint8_t *code = reinterpret_cast<const uint8_t *>(rip);
            uint32_t pos = 0;
            bool has66 = false;
            bool hasF3 = false;
            bool hasRex = false;
            uint8_t rex = 0;
            bool isVex = false;
            uint8_t vexR = 0, vexX = 0, vexB = 0;

            // Legacy prefixes
            for (int i = 0; i < 4; ++i)
            {
                const uint8_t b = code[pos];
                if (b == 0x66u)
                    has66 = true, ++pos;
                else if (b == 0xF3u)
                    hasF3 = true, ++pos;
                else if (b == 0xF2u || b == 0x67u || b == 0x26u || b == 0x2Eu || b == 0x36u || b == 0x3Eu ||
                         b == 0x64u || b == 0x65u || b == 0xF0u)
                    ++pos;
                else
                    break;
            }

            if (code[pos] == 0xC5u)
            {
                isVex = true;
                const uint8_t b1 = code[pos + 1];
                pos += 2;
                vexR = ((~b1) >> 7) & 1u;
                const uint8_t pp = b1 & 3u;
                const uint8_t l = (b1 >> 2) & 1u;
                if (pp != 2u || l != 0u) // require F3 prefix and 128-bit XMM
                    return false;
            }
            else if (code[pos] == 0xC4u)
            {
                isVex = true;
                const uint8_t b1 = code[pos + 1];
                const uint8_t b2 = code[pos + 2];
                pos += 3;
                if ((b1 & 0x1Fu) != 1u) // require 0F map
                    return false;
                vexR = ((~b1) >> 7) & 1u;
                vexX = ((~b1) >> 6) & 1u;
                vexB = ((~b1) >> 5) & 1u;
                const uint8_t pp = b2 & 3u;
                const uint8_t l = (b2 >> 2) & 1u;
                if (pp != 2u || l != 0u)
                    return false;
            }
            else if ((code[pos] & 0xF0u) == 0x40u)
            {
                hasRex = true;
                rex = code[pos++];
            }

            const uint8_t rBit = isVex ? vexR : ((rex >> 2) & 1u);
            const uint8_t xBit = isVex ? vexX : ((rex >> 1) & 1u);
            const uint8_t bBit = isVex ? vexB : (rex & 1u);
            const bool rexW = !isVex && ((rex & 0x08u) != 0u);

            const uint8_t op = code[pos++];
            if (isVex)
            {
                if (op == 0x6Fu)
                    out.size = 16u, out.isWrite = false, out.isXmm = true;
                else if (op == 0x7Fu)
                    out.size = 16u, out.isWrite = true, out.isXmm = true;
                else
                    return false;
            }
            else if (op == 0x0Fu)
            {
                const uint8_t op2 = code[pos++];
                if (op2 == 0xB6u)
                    out.size = 1u, out.isWrite = false, out.isXmm = false;
                else if (op2 == 0xB7u)
                    out.size = 2u, out.isWrite = false, out.isXmm = false;
                else if (op2 == 0x6Fu && hasF3)
                    out.size = 16u, out.isWrite = false, out.isXmm = true;
                else if (op2 == 0x7Fu && hasF3)
                    out.size = 16u, out.isWrite = true, out.isXmm = true;
                else
                    return false;
            }
            else if (op == 0x8Bu)
            {
                out.size = rexW ? 8u : 4u;
                out.isWrite = false;
                out.isXmm = false;
            }
            else if (op == 0x88u)
            {
                out.size = 1u;
                out.isWrite = true;
                out.isXmm = false;
            }
            else if (op == 0x89u)
            {
                out.size = rexW ? 8u : (has66 ? 2u : 4u);
                out.isWrite = true;
                out.isXmm = false;
            }
            else
            {
                return false;
            }

            const uint8_t modrm = code[pos++];
            const uint8_t mod = (modrm >> 6) & 3u;
            if (mod == 3u)
                return false; // must be memory operand
            const uint8_t regField = (modrm >> 3) & 7u;
            const uint8_t rmField = modrm & 7u;

            out.reg = static_cast<uint8_t>(regField | (rBit << 3));
            out.highByteReg = (!hasRex && !out.isXmm && out.size == 1u && out.isWrite && regField >= 4u);

            uint64_t ea = 0;
            bool needDisp32 = false;
            bool ripRel = false;

            if (rmField == 4u)
            {
                const uint8_t sib = code[pos++];
                const uint8_t scale = static_cast<uint8_t>(1u << ((sib >> 6) & 3u));
                const uint8_t idx = static_cast<uint8_t>(((sib >> 3) & 7u) | (xBit << 3));
                const uint8_t baseField = sib & 7u;
                const uint8_t baseReg = static_cast<uint8_t>(baseField | (bBit << 3));
                if (mod == 0u && baseField == 5u)
                    needDisp32 = true;
                else
                    ea += readHostGpr(hc, baseReg);
                if (idx != 4u)
                    ea += readHostGpr(hc, idx) * scale;
            }
            else if (mod == 0u && rmField == 5u)
            {
                needDisp32 = true;
                ripRel = true;
            }
            else
            {
                ea += readHostGpr(hc, static_cast<uint8_t>(rmField | (bBit << 3)));
            }

            if (mod == 1u)
            {
                const int8_t disp8 = static_cast<int8_t>(code[pos]);
                pos += 1u;
                ea += static_cast<int64_t>(disp8);
            }
            else if (mod == 2u || needDisp32)
            {
                int32_t disp32 = 0;
                std::memcpy(&disp32, code + pos, 4u);
                pos += 4u;
                if (ripRel)
                    ea = static_cast<uint64_t>(rip + pos) + static_cast<int64_t>(disp32);
                else
                    ea += static_cast<int64_t>(disp32);
            }

            out.instrLen = pos;
            out.ea = static_cast<uintptr_t>(ea);
            return true;
        }

        R5900Context *resolveGuestContext(PS2Runtime *rt, uint32_t guestPc, R5900Context &fallback)
        {
            R5900Context *ctx = t_guestCtx;
            if (!ctx && rt)
                ctx = rt->eeScheduler().currentContext();
            if (!ctx)
            {
                fallback = R5900Context{};
                ctx = &fallback;
            }
            if (guestPc != ~0u)
                ctx->pc = guestPc;
            return ctx;
        }

        void recordTrapTelemetry(uint32_t guestAddr, bool isWrite)
        {
            if (PS2Runtime::isSpecialAddress(guestAddr))
            {
                if (ps2IsScratchpadAddress(guestAddr))
                {
                    if (isWrite)
                        g_scratchWrites.fetch_add(1, std::memory_order_relaxed);
                    else
                        g_scratchReads.fetch_add(1, std::memory_order_relaxed);
                }
                else
                {
                    if (isWrite)
                        g_mmioWrites.fetch_add(1, std::memory_order_relaxed);
                    else
                        g_mmioReads.fetch_add(1, std::memory_order_relaxed);
                }
            }
            else if ((guestAddr & PS2_RAM_MASK) == guestAddr && guestAddr >= PS2_RAM_SIZE - 16u)
            {
                if (isWrite)
                    g_wrapWrites.fetch_add(1, std::memory_order_relaxed);
                else
                    g_wrapReads.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                if (isWrite)
                    g_mirrorWrites.fetch_add(1, std::memory_order_relaxed);
                else
                    g_mirrorReads.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // Temporarily unprotect physical RDRAM pages touched by a mirror/wrap access if any of them
        // carry a watchpoint, then restore after ps2ReadChecked/ps2WriteChecked finishes.
        struct TempUnprotectWatchedPages
        {
            uint8_t *base = nullptr;
            uint32_t pages[2]{};
            uint8_t masks[2]{};
            uint32_t count = 0;

            TempUnprotectWatchedPages(uint8_t *rdramBase, uint32_t guestAddr, uint32_t size)
                : base(rdramBase)
            {
                if (g_activeWatchCount.load(std::memory_order_relaxed) == 0u || PS2Runtime::isSpecialAddress(guestAddr))
                    return;
                const uint32_t p0 = (guestAddr & PS2_RAM_MASK) >> kPageShift;
                const uint32_t p1 = ((guestAddr + size - 1u) & PS2_RAM_MASK) >> kPageShift;
                auto addPage = [&](uint32_t p) {
                    if (p < kRdramPages && g_rdramWatchMask[p] != 0u)
                    {
                        for (uint32_t i = 0; i < count; ++i)
                            if (pages[i] == p)
                                return;
                        pages[count] = p;
                        masks[count] = g_rdramWatchMask[p];
                        ++count;
#if defined(_WIN32)
                        DWORD oldProt = 0;
                        VirtualProtect(base + (static_cast<size_t>(p) << kPageShift), kPageSize, PAGE_READWRITE, &oldProt);
#elif defined(__linux__)
                        mprotect(base + (static_cast<size_t>(p) << kPageShift), kPageSize, PROT_READ | PROT_WRITE);
#endif
                    }
                };
                addPage(p0);
                addPage(p1);
            }

            ~TempUnprotectWatchedPages()
            {
                for (uint32_t i = 0; i < count; ++i)
                {
#if defined(_WIN32)
                    DWORD oldProt = 0;
                    VirtualProtect(base + (static_cast<size_t>(pages[i]) << kPageShift), kPageSize,
                                   osProtForWatchMask(masks[i]), &oldProt);
#elif defined(__linux__)
                    mprotect(base + (static_cast<size_t>(pages[i]) << kPageShift), kPageSize,
                             osProtForWatchMask(masks[i]));
#endif
                }
            }
        };

        template <typename HostCtx>
        bool handleDecodedGuestAccess(ArenaSlot &slot,
                                      HostCtx *hc,
                                      const DecodedMov &dm,
                                      uint32_t guestAddr,
                                      uint32_t guestPc)
        {
            PS2Runtime *rt = slot.runtime;
            if (!rt && PS2Runtime::isSpecialAddress(guestAddr))
                return false;

            R5900Context fallbackCtx{};
            R5900Context *guestCtx = resolveGuestContext(rt, guestPc, fallbackCtx);
            recordTrapTelemetry(guestAddr, dm.isWrite);
            g_lastTrapMxcsr.store(_mm_getcsr(), std::memory_order_relaxed);
            if (logTelemetryEnabled())
            {
                static std::atomic<uint32_t> s_trapLogs{0};
                const uint32_t idx = s_trapLogs.fetch_add(1, std::memory_order_relaxed);
                if (idx < 16u)
                {
                    std::fprintf(stderr, "[direct-arena] trap #%u %s addr=0x%08x size=%u pc=0x%08x ctx_pc=0x%08x ra=0x%08x\n",
                                 idx, dm.isWrite ? "W" : "R", guestAddr, dm.size, guestPc,
                                 guestCtx ? guestCtx->pc : 0u, guestCtx ? GPR_U32(guestCtx, 31) : 0u);
                    std::fflush(stderr);
                }
            }
            TempUnprotectWatchedPages unprotectGuard(slot.base, guestAddr, dm.size);

            if (!dm.isWrite)
            {
                if (dm.size == 1u)
                {
                    const uint8_t v = ps2ReadChecked<uint8_t>(slot.base, guestCtx, rt, guestAddr, guestPc);
                    writeHostGpr(hc, dm.reg, static_cast<uint64_t>(v));
                }
                else if (dm.size == 2u)
                {
                    const uint16_t v = ps2ReadChecked<uint16_t>(slot.base, guestCtx, rt, guestAddr, guestPc);
                    writeHostGpr(hc, dm.reg, static_cast<uint64_t>(v));
                }
                else if (dm.size == 4u)
                {
                    const uint32_t v = ps2ReadChecked<uint32_t>(slot.base, guestCtx, rt, guestAddr, guestPc);
                    writeHostGpr(hc, dm.reg, static_cast<uint64_t>(v));
                }
                else if (dm.size == 8u)
                {
                    const uint64_t v = ps2ReadChecked<uint64_t>(slot.base, guestCtx, rt, guestAddr, guestPc);
                    writeHostGpr(hc, dm.reg, v);
                }
                else
                {
                    const __m128i v = ps2ReadChecked<__m128i>(slot.base, guestCtx, rt, guestAddr, guestPc);
                    writeHostXmm(hc, dm.reg, v);
                }
            }
            else
            {
                if (dm.size == 1u)
                {
                    uint8_t v = 0;
                    if (dm.highByteReg)
                        v = static_cast<uint8_t>((readHostGpr(hc, dm.reg & 3u) >> 8) & 0xFFu);
                    else
                        v = static_cast<uint8_t>(readHostGpr(hc, dm.reg) & 0xFFu);
                    ps2WriteChecked<uint8_t>(slot.base, guestCtx, rt, guestAddr, v, guestPc);
                }
                else if (dm.size == 2u)
                {
                    const uint16_t v = static_cast<uint16_t>(readHostGpr(hc, dm.reg) & 0xFFFFu);
                    ps2WriteChecked<uint16_t>(slot.base, guestCtx, rt, guestAddr, v, guestPc);
                }
                else if (dm.size == 4u)
                {
                    const uint32_t v = static_cast<uint32_t>(readHostGpr(hc, dm.reg) & 0xFFFFFFFFu);
                    ps2WriteChecked<uint32_t>(slot.base, guestCtx, rt, guestAddr, v, guestPc);
                }
                else if (dm.size == 8u)
                {
                    const uint64_t v = readHostGpr(hc, dm.reg);
                    ps2WriteChecked<uint64_t>(slot.base, guestCtx, rt, guestAddr, v, guestPc);
                }
                else
                {
                    const __m128i v = readHostXmm(hc, dm.reg);
                    ps2WriteChecked<__m128i>(slot.base, guestCtx, rt, guestAddr, v, guestPc);
                }
            }
            return true;
        }

        template <typename HostCtx>
        void traceWatchedFault(ArenaSlot &slot,
                               HostCtx *hc,
                               uint64_t faultOff,
                               bool isWriteFault,
                               bool haveDecoded,
                               const DecodedMov &dm,
                               uint32_t guestPc)
        {
            uint32_t guestAddr = haveDecoded
                ? static_cast<uint32_t>(dm.ea - reinterpret_cast<uintptr_t>(slot.base))
                : static_cast<uint32_t>(faultOff);
            if (guestAddr >= kArenaScratchpadOffset && guestAddr < kArenaScratchpadOffset + PS2_SCRATCHPAD_SIZE)
                guestAddr = PS2_SCRATCHPAD_BASE + (guestAddr - kArenaScratchpadOffset);
            const uint32_t size = haveDecoded ? dm.size : 4u;
            R5900Context fallbackCtx{};
            R5900Context *guestCtx = resolveGuestContext(slot.runtime, guestPc, fallbackCtx);

            if (isWriteFault)
            {
                uint64_t valLo = 0, valHi = 0;
                const char *op = "HOST_WRITE";
                if (haveDecoded)
                {
                    if (size == 16u)
                    {
                        const __m128i v = readHostXmm(hc, dm.reg);
                        alignas(16) uint64_t parts[2]{};
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(parts), v);
                        valLo = parts[0];
                        valHi = parts[1];
                        op = "WRITE128";
                    }
                    else
                    {
                        valLo = readHostGpr(hc, dm.reg);
                        if (dm.highByteReg)
                            valLo = (readHostGpr(hc, dm.reg & 3u) >> 8) & 0xFFu;
                        else if (size == 1u)
                            valLo &= 0xFFu;
                        else if (size == 2u)
                            valLo &= 0xFFFFu;
                        else if (size == 4u)
                            valLo &= 0xFFFFFFFFu;
                        op = (size == 1u) ? "WRITE8" : (size == 2u) ? "WRITE16" : (size == 4u) ? "WRITE32" : "WRITE64";
                    }
                }
                const uint32_t phys = guestAddr & 0x1FFFFFFFu;
                if (g_ps2WriteWatch.span != 0u &&
                    (phys + size > g_ps2WriteWatch.lo) && (phys < g_ps2WriteWatch.lo + g_ps2WriteWatch.span))
                {
                    g_watchHits.fetch_add(1, std::memory_order_relaxed);
                }
                ps2TraceGuestWrite(slot.base, guestAddr, size, valLo, valHi, op, guestCtx);
            }
            else
            {
                const uint32_t phys = guestAddr & 0x1FFFFFFFu;
                if (g_ps2ReadWatch.span != 0u &&
                    (phys + size > g_ps2ReadWatch.lo) && (phys < g_ps2ReadWatch.lo + g_ps2ReadWatch.span))
                {
                    g_rwatchHits.fetch_add(1, std::memory_order_relaxed);
                }
                ps2TraceGuestRead(guestAddr, size, guestCtx);
            }
        }

#if defined(_WIN32)
        LONG WINAPI onVectoredException(EXCEPTION_POINTERS *info)
        {
            const DWORD code = info->ExceptionRecord->ExceptionCode;
            if (code == EXCEPTION_SINGLE_STEP)
            {
                const DWORD tid = GetCurrentThreadId();
                if (g_stepState.tid == tid && g_stepState.count > 0u)
                {
                    for (uint32_t i = 0; i < g_stepState.count; ++i)
                    {
                        DWORD oldProt = 0;
                        VirtualProtect(g_stepState.pages[i], kPageSize, g_stepState.restoreProt[i], &oldProt);
                    }
                    info->ContextRecord->EFlags &= ~0x100u;
                    g_stepState.count = 0u;
                    g_stepState.tid = 0u;
                    g_stepMutex.unlock();
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
                return EXCEPTION_CONTINUE_SEARCH;
            }

            if (code != EXCEPTION_ACCESS_VIOLATION || info->ExceptionRecord->NumberParameters < 2)
                return EXCEPTION_CONTINUE_SEARCH;

            const uintptr_t faultAddr = static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
            ArenaSlot *slot = findSlotByFaultAddr(faultAddr);
            if (!slot)
                return EXCEPTION_CONTINUE_SEARCH;

            const uint64_t faultOff = static_cast<uint64_t>(faultAddr - reinterpret_cast<uintptr_t>(slot->base));
            const uint8_t watchMask = watchMaskForGuestOffset(faultOff);
            const bool isWriteFault = info->ExceptionRecord->ExceptionInformation[0] == 1;

            DecodedMov dm{};
            const uintptr_t rip = static_cast<uintptr_t>(info->ContextRecord->Rip);
            const bool haveDecoded = decodeArenaMov(rip, info->ContextRecord, dm) &&
                                     dm.ea >= reinterpret_cast<uintptr_t>(slot->base) &&
                                     dm.ea < reinterpret_cast<uintptr_t>(slot->base) + kArenaReserveBytes;

            if (watchMask != 0u)
            {
                const uint32_t guestPc = haveDecoded ? lookupGuestPc(rip) : ~0u;
                traceWatchedFault(*slot, info->ContextRecord, faultOff, isWriteFault, haveDecoded, dm, guestPc);

                const DWORD tid = GetCurrentThreadId();
                if (g_stepState.tid != tid)
                    g_stepMutex.lock();
                g_stepState.tid = tid;
                void *pagePtr = reinterpret_cast<void *>(faultAddr & ~uintptr_t(kPageSize - 1u));
                bool alreadyTracked = false;
                for (uint32_t i = 0; i < g_stepState.count; ++i)
                    if (g_stepState.pages[i] == pagePtr)
                        alreadyTracked = true;
                if (!alreadyTracked && g_stepState.count < 2u)
                {
                    g_stepState.pages[g_stepState.count] = pagePtr;
                    g_stepState.restoreProt[g_stepState.count] = osProtForWatchMask(watchMask);
                    ++g_stepState.count;
                }
                DWORD oldProt = 0;
                VirtualProtect(pagePtr, kPageSize, PAGE_READWRITE, &oldProt);
                info->ContextRecord->EFlags |= 0x100u;
                return EXCEPTION_CONTINUE_EXECUTION;
            }

            if (!haveDecoded)
                return EXCEPTION_CONTINUE_SEARCH;

            uint32_t guestAddr = static_cast<uint32_t>(dm.ea - reinterpret_cast<uintptr_t>(slot->base));
            if (guestAddr >= kArenaScratchpadOffset && guestAddr < kArenaScratchpadOffset + PS2_SCRATCHPAD_SIZE)
                guestAddr = PS2_SCRATCHPAD_BASE + (guestAddr - kArenaScratchpadOffset);
            const uint32_t guestPc = lookupGuestPc(rip);
            if (!handleDecodedGuestAccess(*slot, info->ContextRecord, dm, guestAddr, guestPc))
                return EXCEPTION_CONTINUE_SEARCH;

            info->ContextRecord->Rip += dm.instrLen;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
#elif defined(__linux__)
        void chainSignal(int sig, siginfo_t *info, void *ucontext, const struct sigaction &prev)
        {
            if ((prev.sa_flags & SA_SIGINFO) && prev.sa_sigaction)
            {
                prev.sa_sigaction(sig, info, ucontext);
                return;
            }
            if (prev.sa_handler != SIG_IGN && prev.sa_handler != SIG_DFL && prev.sa_handler != nullptr)
            {
                prev.sa_handler(sig);
                return;
            }
            signal(sig, SIG_DFL);
            raise(sig);
        }

        // [gta-recomp] The kernel starts a signal handler with the default MXCSR (0x1F80), where Windows' vectored handler
        // keeps the thread's. A trapped access can run a DMA kick - VU1, the GS's work, items queued with this MXCSR - so
        // the handler takes the interrupted code's (rounding toward zero, FTZ / DAZ); the kernel restores the thread's own
        // at the return.
        void adoptInterruptedMxcsr(const ucontext_t *uc)
        {
            if (uc && uc->uc_mcontext.fpregs)
                _mm_setcsr(uc->uc_mcontext.fpregs->mxcsr);
        }

        void onSigTrap(int sig, siginfo_t *info, void *context)
        {
            ucontext_t *uc = static_cast<ucontext_t *>(context);
            const pid_t tid = static_cast<pid_t>(syscall(SYS_gettid));
            if (uc && g_stepState.tid == tid && g_stepState.count > 0u)
            {
                for (uint32_t i = 0; i < g_stepState.count; ++i)
                    mprotect(g_stepState.pages[i], kPageSize, g_stepState.restoreProt[i]);
                uc->uc_mcontext.gregs[REG_EFL] &= ~0x100ll;
                g_stepState.count = 0u;
                g_stepState.tid = 0;
                g_stepMutex.unlock();
                return;
            }
            chainSignal(sig, info, context, g_prevTrap);
        }

        void onSigSegv(int sig, siginfo_t *info, void *context)
        {
            ucontext_t *uc = static_cast<ucontext_t *>(context);
            if (!uc || !info)
            {
                chainSignal(sig, info, context, g_prevSegv);
                return;
            }
            const uintptr_t faultAddr = reinterpret_cast<uintptr_t>(info->si_addr);
            ArenaSlot *slot = findSlotByFaultAddr(faultAddr);
            if (!slot)
            {
                chainSignal(sig, info, context, g_prevSegv);
                return;
            }
            adoptInterruptedMxcsr(uc);

            const uint64_t faultOff = static_cast<uint64_t>(faultAddr - reinterpret_cast<uintptr_t>(slot->base));
            const uint8_t watchMask = watchMaskForGuestOffset(faultOff);
            const bool isWriteFault = (uc->uc_mcontext.gregs[REG_ERR] & 2ll) != 0;

            DecodedMov dm{};
            const uintptr_t rip = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
            const bool haveDecoded = decodeArenaMov(rip, uc, dm) &&
                                     dm.ea >= reinterpret_cast<uintptr_t>(slot->base) &&
                                     dm.ea < reinterpret_cast<uintptr_t>(slot->base) + kArenaReserveBytes;

            if (watchMask != 0u)
            {
                const uint32_t guestPc = haveDecoded ? lookupGuestPc(rip) : ~0u;
                traceWatchedFault(*slot, uc, faultOff, isWriteFault, haveDecoded, dm, guestPc);

                const pid_t tid = static_cast<pid_t>(syscall(SYS_gettid));
                if (g_stepState.tid != tid)
                    g_stepMutex.lock();
                g_stepState.tid = tid;
                void *pagePtr = reinterpret_cast<void *>(faultAddr & ~uintptr_t(kPageSize - 1u));
                bool alreadyTracked = false;
                for (uint32_t i = 0; i < g_stepState.count; ++i)
                    if (g_stepState.pages[i] == pagePtr)
                        alreadyTracked = true;
                if (!alreadyTracked && g_stepState.count < 2u)
                {
                    g_stepState.pages[g_stepState.count] = pagePtr;
                    g_stepState.restoreProt[g_stepState.count] = osProtForWatchMask(watchMask);
                    ++g_stepState.count;
                }
                mprotect(pagePtr, kPageSize, PROT_READ | PROT_WRITE);
                uc->uc_mcontext.gregs[REG_EFL] |= 0x100ll;
                return;
            }

            if (!haveDecoded)
            {
                chainSignal(sig, info, context, g_prevSegv);
                return;
            }

            uint32_t guestAddr = static_cast<uint32_t>(dm.ea - reinterpret_cast<uintptr_t>(slot->base));
            if (guestAddr >= kArenaScratchpadOffset && guestAddr < kArenaScratchpadOffset + PS2_SCRATCHPAD_SIZE)
                guestAddr = PS2_SCRATCHPAD_BASE + (guestAddr - kArenaScratchpadOffset);
            const uint32_t guestPc = lookupGuestPc(rip);
            if (!handleDecodedGuestAccess(*slot, uc, dm, guestAddr, guestPc))
            {
                chainSignal(sig, info, context, g_prevSegv);
                return;
            }

            uc->uc_mcontext.gregs[REG_RIP] += static_cast<greg_t>(dm.instrLen);
        }
#endif

        void installFaultHandlerLocked()
        {
#if defined(_WIN32)
            if (!g_vehHandle)
                g_vehHandle = AddVectoredExceptionHandler(1, &onVectoredException);
#elif defined(__linux__)
            if (!g_sigInstalled)
            {
                struct sigaction sa{};
                sa.sa_sigaction = &onSigSegv;
                sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
                sigemptyset(&sa.sa_mask);
                sigaction(SIGSEGV, &sa, &g_prevSegv);

                struct sigaction saTrap{};
                saTrap.sa_sigaction = &onSigTrap;
                saTrap.sa_flags = SA_SIGINFO | SA_ONSTACK;
                sigemptyset(&saTrap.sa_mask);
                sigaction(SIGTRAP, &saTrap, &g_prevTrap);
                g_sigInstalled = true;
            }
#endif
        }

        void removeFaultHandlerLocked()
        {
#if defined(_WIN32)
            if (g_vehHandle)
            {
                RemoveVectoredExceptionHandler(g_vehHandle);
                g_vehHandle = nullptr;
            }
#elif defined(__linux__)
            if (g_sigInstalled)
            {
                sigaction(SIGSEGV, &g_prevSegv, nullptr);
                sigaction(SIGTRAP, &g_prevTrap, nullptr);
                g_sigInstalled = false;
            }
#endif
        }

        void applyWatchRange(uint8_t *rdram, uint32_t lo, uint32_t hi, uint8_t bit)
        {
            if (!rdram || hi <= lo)
                return;
            const uint32_t physLo = lo & 0x1FFFFFFFu;
            const uint32_t physHi = hi & 0x1FFFFFFFu;
            const uint32_t end = (physHi > physLo) ? physHi : 0x20000000u;

            auto updateRange = [&](uint32_t guestBase, uint32_t arenaOffset, uint32_t regionSize, uint8_t *masks, uint32_t pageCount) {
                const uint32_t rLo = std::max(physLo, guestBase);
                const uint32_t rHi = std::min(end, guestBase + regionSize);
                if (rHi <= rLo)
                    return;
                const uint32_t pStart = (rLo - guestBase) >> kPageShift;
                const uint32_t pEnd = ((rHi - 1u - guestBase) >> kPageShift) + 1u;
                for (uint32_t p = pStart; p < pEnd && p < pageCount; ++p)
                {
                    if (masks[p] == 0u)
                        g_activeWatchCount.fetch_add(1, std::memory_order_relaxed);
                    masks[p] |= bit;
                    void *addr = rdram + arenaOffset + (static_cast<size_t>(p) << kPageShift);
#if defined(_WIN32)
                    DWORD oldProt = 0;
                    VirtualProtect(addr, kPageSize, osProtForWatchMask(masks[p]), &oldProt);
#elif defined(__linux__)
                    mprotect(addr, kPageSize, osProtForWatchMask(masks[p]));
#endif
                }
            };

            updateRange(0u, 0u, PS2_RAM_SIZE, g_rdramWatchMask, kRdramPages);
            updateRange(PS2_SCRATCHPAD_BASE, kArenaScratchpadOffset, PS2_SCRATCHPAD_SIZE, g_scratchWatchMask, kScratchPages);
        }
    } // namespace

    TlsContextScope::TlsContextScope(R5900Context *ctx) noexcept : prev(t_guestCtx) { t_guestCtx = ctx; }
    TlsContextScope::~TlsContextScope() { t_guestCtx = prev; }
    R5900Context *currentTlsContext() noexcept { return t_guestCtx; }

    uint8_t *allocate(size_t ramSize, bool wantWriteWatch, uint8_t *&scratchpadOut)
    {
        const char *env = std::getenv("PS2X_DIRECT_ARENA");
        const bool wantDirectScratchpad = !(env && env[0] == '0');

#if PS2X_DIRECT_ARENA
        uint8_t *base = nullptr;
        bool writeWatchActive = false;
        bool scratchInArena = false;

#if defined(_WIN32)
        if (wantWriteWatch && !ps2writewatch::enabled())
        {
            base = static_cast<uint8_t *>(
                VirtualAlloc(nullptr, kArenaReserveBytes, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS));
            if (base)
                writeWatchActive = true;
        }
        if (!base)
        {
            base = static_cast<uint8_t *>(VirtualAlloc(nullptr, kArenaReserveBytes, MEM_RESERVE, PAGE_NOACCESS));
            if (wantWriteWatch && !ps2writewatch::enabled() && !base)
                std::fprintf(stderr, "[direct-arena] VirtualAlloc(4GB) failed (%lu)\n", GetLastError());
        }
        if (base)
        {
            if (!VirtualAlloc(base, ramSize, MEM_COMMIT, PAGE_READWRITE))
            {
                std::fprintf(stderr, "[direct-arena] VirtualAlloc commit RDRAM failed (%lu)\n", GetLastError());
                VirtualFree(base, 0, MEM_RELEASE);
                return nullptr;
            }
            if (writeWatchActive)
                writeWatchActive = ps2writewatch::attach(base, ramSize);
            if (wantDirectScratchpad &&
                VirtualAlloc(base + kArenaScratchpadOffset, PS2_SCRATCHPAD_SIZE, MEM_COMMIT, PAGE_READWRITE))
            {
                scratchpadOut = base + kArenaScratchpadOffset;
                scratchInArena = true;
            }
            else
            {
                scratchpadOut = new uint8_t[PS2_SCRATCHPAD_SIZE];
                std::memset(scratchpadOut, 0, PS2_SCRATCHPAD_SIZE);
            }
        }
#elif defined(__linux__)
        void *p = mmap(nullptr, kArenaReserveBytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p != MAP_FAILED)
        {
            base = static_cast<uint8_t *>(p);
            if (mprotect(base, ramSize, PROT_READ | PROT_WRITE) != 0)
            {
                munmap(base, kArenaReserveBytes);
                return nullptr;
            }
            if (wantWriteWatch && !ps2writewatch::enabled())
                writeWatchActive = ps2writewatch::attach(base, ramSize);
            if (wantDirectScratchpad && mprotect(base + kArenaScratchpadOffset, PS2_SCRATCHPAD_SIZE, PROT_READ | PROT_WRITE) == 0)
            {
                scratchpadOut = base + kArenaScratchpadOffset;
                scratchInArena = true;
            }
            else
            {
                scratchpadOut = new uint8_t[PS2_SCRATCHPAD_SIZE];
                std::memset(scratchpadOut, 0, PS2_SCRATCHPAD_SIZE);
            }
        }
#endif

        if (base)
        {
            std::lock_guard<std::mutex> lock(g_arenaMutex);
            for (ArenaSlot &s : g_arenas)
            {
                if (!s.base)
                {
                    s = ArenaSlot{base, ramSize, nullptr, writeWatchActive, scratchInArena};
                    break;
                }
            }
            g_activeCount.fetch_add(1, std::memory_order_relaxed);
            installFaultHandlerLocked();
            if (!wantDirectScratchpad)
                std::fprintf(stderr, "[direct-arena] PS2X_DIRECT_ARENA=0: scratchpad routed via trap path\n");
            return base;
        }
#endif

        (void)wantDirectScratchpad;
        uint8_t *ram = wantWriteWatch ? ps2writewatch::allocate(ramSize) : nullptr;
        if (!ram)
        {
            ram = new uint8_t[ramSize];
            std::memset(ram, 0, ramSize);
        }
        scratchpadOut = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(scratchpadOut, 0, PS2_SCRATCHPAD_SIZE);
        return ram;
    }

    void release(uint8_t *rdram, uint8_t *scratchpad)
    {
        if (logTelemetryEnabled())
        {
            const Stats s = stats();
            std::fprintf(stderr,
                         "[direct-arena] traps: mmio(r=%llu w=%llu) scratch(r=%llu w=%llu) mirror(r=%llu w=%llu) "
                         "wrap(r=%llu w=%llu) watch=%llu rwatch=%llu\n",
                         (unsigned long long)s.mmioReads, (unsigned long long)s.mmioWrites,
                         (unsigned long long)s.scratchReads, (unsigned long long)s.scratchWrites,
                         (unsigned long long)s.mirrorReads, (unsigned long long)s.mirrorWrites,
                         (unsigned long long)s.wrapReads, (unsigned long long)s.wrapWrites,
                         (unsigned long long)s.watchHits, (unsigned long long)s.rwatchHits);
        }

        bool foundInArena = false;
        bool writeWatchAttached = false;
        bool scratchInArena = false;
        {
            std::lock_guard<std::mutex> lock(g_arenaMutex);
            if (ArenaSlot *slot = findSlotByBase(rdram))
            {
                foundInArena = true;
                writeWatchAttached = slot->writeWatchAttached;
                scratchInArena = slot->scratchpadInArena;
                *slot = ArenaSlot{};
                if (g_activeCount.fetch_sub(1, std::memory_order_relaxed) == 1)
                    removeFaultHandlerLocked();
            }
        }

        if (foundInArena)
        {
            if (writeWatchAttached)
                ps2writewatch::detach(rdram);
            if (scratchpad && !scratchInArena)
                delete[] scratchpad;
#if defined(_WIN32)
            VirtualFree(rdram, 0, MEM_RELEASE);
#elif defined(__linux__)
            munmap(rdram, kArenaReserveBytes);
#endif
            return;
        }

        if (rdram)
            ps2writewatch::release(rdram);
        if (scratchpad)
            delete[] scratchpad;
    }

    void bindRuntime(uint8_t *rdram, PS2Runtime *runtime)
    {
        std::lock_guard<std::mutex> lock(g_arenaMutex);
        if (ArenaSlot *slot = findSlotByBase(rdram))
            slot->runtime = runtime;
    }

    bool active()
    {
        return PS2X_DIRECT_ARENA != 0 && g_activeCount.load(std::memory_order_relaxed) > 0;
    }

    bool isArenaAddress(const void *ptr)
    {
        if (!ptr)
            return false;
        std::lock_guard<std::mutex> lock(g_arenaMutex);
        return findSlotByFaultAddr(reinterpret_cast<uintptr_t>(ptr)) != nullptr;
    }

    bool isScratchpadInArena(const uint8_t *rdram, const uint8_t *scratchpad)
    {
        return rdram && scratchpad && scratchpad == (rdram + kArenaScratchpadOffset);
    }

    uint32_t lastTrapMxcsr()
    {
        return g_lastTrapMxcsr.load(std::memory_order_relaxed);
    }

    bool verifyOutOfArenaChaining()
    {
        int local = 0;
        if (isArenaAddress(nullptr) || isArenaAddress(&local))
            return false;
#if defined(_WIN32)
        if (std::getenv("VCS_CRASH_FIRST_CHANCE"))
            return true;
        void *guard = VirtualAlloc(nullptr, kPageSize, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
        if (!guard || isArenaAddress(guard))
        {
            if (guard)
                VirtualFree(guard, 0, MEM_RELEASE);
            return false;
        }
        static void *s_target = nullptr;
        static std::atomic<bool> s_caught{false};
        s_target = guard;
        s_caught.store(false, std::memory_order_relaxed);
        auto bottomHandler = [](EXCEPTION_POINTERS *info) -> LONG {
            if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
                info->ExceptionRecord->NumberParameters >= 2 &&
                reinterpret_cast<void *>(info->ExceptionRecord->ExceptionInformation[1]) == s_target)
            {
                s_caught.store(true, std::memory_order_relaxed);
                DWORD oldProt = 0;
                VirtualProtect(s_target, kPageSize, PAGE_READONLY, &oldProt);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            return EXCEPTION_CONTINUE_SEARCH;
        };
        void *h = AddVectoredExceptionHandler(0, static_cast<PVECTORED_EXCEPTION_HANDLER>(bottomHandler));
        volatile uint32_t val = *reinterpret_cast<volatile uint32_t *>(guard);
        (void)val;
        RemoveVectoredExceptionHandler(h);
        s_target = nullptr;
        VirtualFree(guard, 0, MEM_RELEASE);
        return s_caught.load(std::memory_order_relaxed);
#else
        return true;
#endif
    }

    void setWriteWatch(uint8_t *rdram, uint32_t lo, uint32_t hi)
    {
        std::lock_guard<std::mutex> lock(g_arenaMutex);
        if (!findSlotByBase(rdram))
            return;
        applyWatchRange(rdram, lo, hi, kWatchWrite);
    }

    void setReadWatch(uint8_t *rdram, uint32_t lo, uint32_t hi)
    {
        std::lock_guard<std::mutex> lock(g_arenaMutex);
        if (!findSlotByBase(rdram))
            return;
        applyWatchRange(rdram, lo, hi, kWatchRead);
    }

    void clearWatches(uint8_t *rdram)
    {
        std::lock_guard<std::mutex> lock(g_arenaMutex);
        if (!findSlotByBase(rdram))
            return;
        auto restore = [&](uint32_t baseOffset, uint8_t *masks, uint32_t pageCount) {
            for (uint32_t p = 0; p < pageCount; ++p)
            {
                if (masks[p] == 0u)
                    continue;
                masks[p] = 0u;
                void *addr = rdram + baseOffset + (static_cast<size_t>(p) << kPageShift);
#if defined(_WIN32)
                DWORD oldProt = 0;
                VirtualProtect(addr, kPageSize, PAGE_READWRITE, &oldProt);
#elif defined(__linux__)
                mprotect(addr, kPageSize, PROT_READ | PROT_WRITE);
#endif
            }
        };
        restore(0u, g_rdramWatchMask, kRdramPages);
        restore(kArenaScratchpadOffset, g_scratchWatchMask, kScratchPages);
        g_activeWatchCount.store(0u, std::memory_order_relaxed);
    }

    Stats stats()
    {
        Stats s{};
        s.mmioReads = g_mmioReads.load(std::memory_order_relaxed);
        s.mmioWrites = g_mmioWrites.load(std::memory_order_relaxed);
        s.mirrorReads = g_mirrorReads.load(std::memory_order_relaxed);
        s.mirrorWrites = g_mirrorWrites.load(std::memory_order_relaxed);
        s.wrapReads = g_wrapReads.load(std::memory_order_relaxed);
        s.wrapWrites = g_wrapWrites.load(std::memory_order_relaxed);
        s.scratchReads = g_scratchReads.load(std::memory_order_relaxed);
        s.scratchWrites = g_scratchWrites.load(std::memory_order_relaxed);
        s.watchHits = g_watchHits.load(std::memory_order_relaxed);
        s.rwatchHits = g_rwatchHits.load(std::memory_order_relaxed);
        return s;
    }

    void resetStats()
    {
        g_mmioReads.store(0, std::memory_order_relaxed);
        g_mmioWrites.store(0, std::memory_order_relaxed);
        g_mirrorReads.store(0, std::memory_order_relaxed);
        g_mirrorWrites.store(0, std::memory_order_relaxed);
        g_wrapReads.store(0, std::memory_order_relaxed);
        g_wrapWrites.store(0, std::memory_order_relaxed);
        g_scratchReads.store(0, std::memory_order_relaxed);
        g_scratchWrites.store(0, std::memory_order_relaxed);
        g_watchHits.store(0, std::memory_order_relaxed);
        g_rwatchHits.store(0, std::memory_order_relaxed);
    }
} // namespace ps2directarena
