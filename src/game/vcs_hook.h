// [gta-recomp][sa] Shared guest hook installation, defer guard, and bounded guest-call helpers (src/game/vcs_hook.h).
//
// RULE 2 COMPLIANCE (docs/DECISIONS.md - hooks on recompiled functions):
// - A generated function can yield to the EE scheduler mid-body (at a checkpoint / DelayThread) and later resume via
//   the function table directly at the resume address, bypassing any entry wrapper.
// - Therefore, hooks on recompiled functions MUST remain before-only or full-replacement by default, never relying on
//   cleanup/restore code running after `orig(...)` returns on a yieldable path.
// - Any use of `callGuest` / `finishGuestCall` with post-call state restoration requires ALL four preconditions:
//     (a) the target callee is proven leaf or strictly bounded without blocking syscalls or DelayThread;
//     (b) `CheckpointDefer` is active across the call so preemption/unwind is deferred cleanly (unified in
//         `EeScheduler::deferCheckpoints`/`resumeCheckpoints` with a 65536-skip safety cap and immediate stop-request
//         unwind; blocking syscalls/DelayThread still yield);
//     (c) explicit post-call guard `!g_checkpointUnwind && ctx->pc == ra` skips restoration if cut short;
//     (d) explicit entry and approval in `docs/DECISIONS.md`.
#pragma once

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>

// Runtime checkpoint-defer entry points (unified in EeScheduler.cpp -> EeScheduler::deferCheckpoints/resumeCheckpoints).
extern void ps2PushCheckpointDefer() noexcept;
extern void ps2PopCheckpointDefer() noexcept;

namespace vcs_hook
{
    // Replace guest entry `addr` with `fn` and store the previous handler in `orig`.
    // Returns false and clears `orig` if `fn` is null, `addr` has no function, or replacement fails (silent).
    inline bool tryReplace(PS2Runtime &runtime, uint32_t addr, PS2Runtime::RecompiledFunction fn,
                           PS2Runtime::RecompiledFunction &orig)
    {
        if (!fn)
        {
            orig = nullptr;
            return false;
        }
        orig = runtime.lookupFunction(addr);
        if (!orig || !runtime.replaceFunction(addr, fn))
        {
            orig = nullptr;
            return false;
        }
        return true;
    }

    // Same as tryReplace, logging `[vcs-<tag>] cannot hook 0x<addr>` on failure.
    inline bool replace(PS2Runtime &runtime, uint32_t addr, PS2Runtime::RecompiledFunction fn,
                        PS2Runtime::RecompiledFunction &orig, const char *tag)
    {
        if (tryReplace(runtime, addr, fn, orig))
            return true;
        std::fprintf(stderr, "[vcs-%s] cannot hook 0x%x\n", tag ? tag : "hook", addr);
        return false;
    }

    // Invoke one guest function `fn` at `entry`, returning to `ra`.
    // Returns false if invalid arguments, checkpoint unwind, or stop request prevent invocation or cut it short.
    inline bool callGuest(PS2Runtime::RecompiledFunction fn, uint32_t entry, uint32_t ra, uint8_t *rdram,
                          R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!fn || !rdram || !ctx || !runtime || ra == 0u || g_checkpointUnwind || runtime->isStopRequested())
            return false;
        SET_GPR_U32(ctx, 31, ra);
        ctx->pc = entry;
        fn(rdram, ctx, runtime);
        return !g_checkpointUnwind && !runtime->isStopRequested() && ctx->pc == ra;
    }

    // Resume an in-progress guest call chain (after an internal tail/goto return leaves `ctx->pc != ra`) up to `ra`.
    // Returns false immediately if interrupted by a checkpoint unwind, stop request, missing target, or `maxSteps`.
    inline bool finishGuestCall(uint32_t ra, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                int maxSteps = 4096)
    {
        if (!rdram || !ctx || !runtime || ra == 0u)
            return false;
        for (int i = 0; i < maxSteps; ++i)
        {
            if (g_checkpointUnwind || ctx->pc == 0u || runtime->isStopRequested())
                return false;
            if (ctx->pc == ra)
                return true;
            PS2Runtime::RecompiledFunction fn = runtime->lookupFunction(ctx->pc);
            if (!fn)
                return false;
            fn(rdram, ctx, runtime);
        }
        return !g_checkpointUnwind && !runtime->isStopRequested() && ctx->pc == ra;
    }

    // RAII guard deferring EE clock checkpoints across bounded leaf guest calls (mirrors ps2PushCheckpointDefer).
    struct CheckpointDefer
    {
        bool active = false;
        explicit CheckpointDefer(bool enable = true) noexcept : active(enable)
        {
            if (active)
                ps2PushCheckpointDefer();
        }
        void popNow() noexcept
        {
            if (active)
            {
                active = false;
                ps2PopCheckpointDefer();
            }
        }
        ~CheckpointDefer() noexcept { popNow(); }
        CheckpointDefer(const CheckpointDefer &) = delete;
        CheckpointDefer &operator=(const CheckpointDefer &) = delete;
    };
}
