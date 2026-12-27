// [vcs][sa] SCM native bridge (see game/vcs_script.h).
#include "game/vcs_script.h"

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"
#include "game/vcs_rwcheck.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstring>

namespace vcs::script
{
    namespace
    {
        constexpr uint32_t kScriptSpacePtr = 0x0048741Cu;
        constexpr uint32_t kProcessOneCommand = 0x002560D8u;
        constexpr uint32_t kScriptSize = 0x218u;
        constexpr uint32_t kStackFrame = 0x240u; // 16-byte aligned scratch CRunningScript on EE stack
        constexpr uint32_t kLocalBase = 0x54u;   // +0x54: 0x6A 4-byte locals
        constexpr uint32_t kCodeOffset = 0x114u; // locals 48..91 (176 bytes of scratch bytecode)
        constexpr uint32_t kCodeMax = 0xB0u;
        constexpr int kMaxOutLocals = 16;

        void pushU8(std::vector<uint8_t> &out, uint8_t b) { out.push_back(b); }
        void pushU16(std::vector<uint8_t> &out, uint16_t v)
        {
            out.push_back(static_cast<uint8_t>(v & 0xFFu));
            out.push_back(static_cast<uint8_t>(v >> 8));
        }
        void pushU32(std::vector<uint8_t> &out, uint32_t v)
        {
            for (int k = 0; k < 4; ++k)
                out.push_back(static_cast<uint8_t>((v >> (8 * k)) & 0xFFu));
        }
    } // namespace

    bool encodeCommand(uint16_t opcode, const std::vector<Arg> &args, std::vector<uint8_t> &outCode,
                       std::vector<OutSlot> &outSlots)
    {
        outCode.clear();
        outSlots.clear();
        pushU16(outCode, opcode);
        int nextOut = 0;
        for (const Arg &a : args)
        {
            switch (a.kind)
            {
            case Arg::Kind::Int:
                if (a.i == 0)
                    pushU8(outCode, 0x01u);
                else if (a.i >= -128 && a.i < 128)
                {
                    pushU8(outCode, 0x07u);
                    pushU8(outCode, static_cast<uint8_t>(a.i));
                }
                else if (a.i >= -32768 && a.i < 32768)
                {
                    pushU8(outCode, 0x08u);
                    pushU16(outCode, static_cast<uint16_t>(a.i));
                }
                else
                {
                    pushU8(outCode, 0x06u);
                    pushU32(outCode, static_cast<uint32_t>(a.i));
                }
                break;
            case Arg::Kind::Float:
            {
                uint32_t bits = 0;
                std::memcpy(&bits, &a.f, 4);
                pushU8(outCode, 0x09u);
                pushU32(outCode, bits);
                break;
            }
            case Arg::Kind::String:
                pushU8(outCode, 0x0Au);
                for (char c : a.s)
                    if (c != '\0')
                        pushU8(outCode, static_cast<uint8_t>(c));
                pushU8(outCode, 0x00u);
                break;
            case Arg::Kind::Player:
                pushU8(outCode, 0xCFu);
                pushU8(outCode, 0xA5u);
                break;
            case Arg::Kind::OutInt:
            case Arg::Kind::OutFloat:
                if (nextOut >= kMaxOutLocals)
                    return false;
                pushU8(outCode, static_cast<uint8_t>(0x0Du + nextOut));
                outSlots.push_back({nextOut, a.kind == Arg::Kind::OutFloat});
                ++nextOut;
                break;
            }
            if (outCode.size() > kCodeMax)
                return false;
        }
        return outCode.size() <= kCodeMax;
    }

    namespace
    {
        // Rule 2 precondition (a): block opcodes that wait, yield, loop on streaming, or alter script flow so
        // ProcessOneCommand invoked from a deferred host callback never blocks or unwinds.
        bool isUnsafeDirectOpcode(uint16_t op) noexcept
        {
            switch (op)
            {
            case 0x0001u: // WAIT
            case 0x0002u: // GOTO
            case 0x0023u: // TERMINATE_THIS_SCRIPT
            case 0x0024u: // START_NEW_SCRIPT
            case 0x004Fu: // START_NEW_SCRIPT (alt)
            case 0x00C9u: // DO_FADE (can block/transition)
            case 0x0228u: // LOAD_ALL_MODELS_NOW (blocks on CD/streaming)
            case 0x0253u: // LOAD_SCENE (blocks on streaming)
            case 0x0289u: // LAUNCH_MISSION
                return true;
            default:
                return false;
            }
        }
    } // namespace

    bool execOnGameThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint16_t opcode,
                          const std::vector<Arg> &args, Result &res)
    {
        res = Result{};
        if (!rdram || !ctx || !runtime)
        {
            res.error = "runtime not ready";
            return false;
        }
        if (isUnsafeDirectOpcode(opcode))
        {
            res.error = "blocking or flow-control opcode forbidden in synchronous execOnGameThread";
            return false;
        }
        const vcs_guest::ExtendedLayout layout = vcs::rwcheck::activeGuestLayout();
        uint32_t space = 0;
        if (!vcs_guest::readIn(rdram, kScriptSpacePtr, space, layout) || space == 0u)
        {
            res.error = "script engine not running yet";
            return false;
        }
        std::vector<uint8_t> code;
        std::vector<OutSlot> slots;
        if (!encodeCommand(opcode, args, code, slots))
        {
            res.error = "SCM command too large or too many outputs";
            return false;
        }
        const PS2Runtime::RecompiledFunction fn = runtime->lookupFunction(kProcessOneCommand);
        if (!fn)
        {
            res.error = "ProcessOneCommand not found";
            return false;
        }
        const uint32_t oldSp = GPR_U32(ctx, 29);
        if (oldSp < 0x00020000u + kStackFrame)
        {
            res.error = "guest stack too low";
            return false;
        }
        const uint32_t scriptAddr = (oldSp - kStackFrame) & ~0xFu;
        if (!vcs_guest::inRam(scriptAddr, kScriptSize, layout))
        {
            res.error = "scratch script outside guest RAM";
            return false;
        }

        // Prepare scratch CRunningScript on guest stack (never linked into active/idle script lists).
        std::memset(rdram + scriptAddr, 0, kScriptSize);
        const uint32_t relIp = (scriptAddr + kCodeOffset) - space; // 32-bit wrap-around matches rig::startCodeScript
        vcs_guest::wr32(rdram, scriptAddr + 0x10u, relIp);
        rdram[scriptAddr + 0x208u] = 1u; // active
        std::memcpy(rdram + scriptAddr + 0x20Fu, "lua", 4);
        std::memcpy(rdram + scriptAddr + kCodeOffset, code.data(), code.size());

        constexpr uint32_t kReturnSentinel = 0x0000FFF0u;
        const R5900Context saved = *ctx;
        SET_GPR_U32(ctx, 29, scriptAddr);
        SET_GPR_U32(ctx, 4, scriptAddr); // a0 = this (CRunningScript *)
        bool finished = false;
        {
            vcs_hook::CheckpointDefer defer;
            finished = vcs_hook::callGuest(fn, kProcessOneCommand, kReturnSentinel, rdram, ctx, runtime);
            if (!finished && !g_checkpointUnwind && !runtime->isStopRequested() && ctx->pc != 0u)
                finished = vcs_hook::finishGuestCall(kReturnSentinel, rdram, ctx, runtime);
        }
        // Rule 2 precondition (c): only inspect outputs and restore `*ctx = saved` when the call returned cleanly to sentinel.
        if (!finished || g_checkpointUnwind || runtime->isStopRequested() || ctx->pc != kReturnSentinel)
        {
            res.error = "guest call interrupted";
            return false;
        }
        const bool cond = rdram[scriptAddr + 0x20Du] != 0u;
        res.outs.reserve(slots.size());
        for (const OutSlot &slot : slots)
        {
            OutValue ov{};
            ov.isFloat = slot.isFloat;
            const uint32_t addr = scriptAddr + kLocalBase + static_cast<uint32_t>(slot.localIndex) * 4u;
            if (slot.isFloat)
                ov.f = vcs_guest::rdf(rdram, addr);
            else
                ov.i = static_cast<int32_t>(vcs_guest::rd32(rdram, addr));
            res.outs.push_back(ov);
        }
        *ctx = saved;
        res.ok = true;
        res.cond = cond;
        return true;
    }
} // namespace vcs::script
