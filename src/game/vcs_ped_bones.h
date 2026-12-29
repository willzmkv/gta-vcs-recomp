// What dismemberment (vcs_gore.cpp) and the executions (vcs_executions.cpp) share: a ped's skeleton in the game's memory, and
// calls of the game's own routines from inside a hook. Game thread only.
#pragma once

#include "game/vcs_guest.h"
#include "game/vcs_hook.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace vcs::ped
{
    using vcs_guest::rd16;
    using vcs_guest::rd32;
    using vcs_guest::rd8;
    using vcs_guest::rdf;
    using vcs_guest::wrf;
    using Fn = PS2Runtime::RecompiledFunction;

    constexpr uint32_t kReturn = 0x0000FFF0u; // no function there
    constexpr uint32_t kMaxBones = 64u;
    constexpr uint32_t kAddParticle = 0x001E9040u;    // (type, position, direction, entity, ..., f12 size)

    struct Vec
    {
        float x = 0, y = 0, z = 0;
    };
    inline Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
    inline Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
    inline Vec operator*(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
    inline float dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    inline Vec cross(Vec a, Vec b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
    inline Vec unit(Vec a, Vec otherwise)
    {
        const float n = std::sqrt(dot(a, a));
        return n > 1e-4f ? a * (1.0f / n) : otherwise;
    }
    inline Vec turned(Vec v, Vec axis, float angle) // Rodrigues
    {
        const float c = std::cos(angle), s = std::sin(angle);
        return v * c + cross(axis, v) * s + axis * (dot(axis, v) * (1.0f - c));
    }
    inline Vec vecAt(const uint8_t *ram, uint32_t a) { return {rdf(ram, a), rdf(ram, a + 4u), rdf(ram, a + 8u)}; }
    inline void putVec(uint8_t *ram, uint32_t a, Vec v)
    {
        wrf(ram, a, v.x);
        wrf(ram, a + 4u, v.y);
        wrf(ram, a + 8u, v.z);
    }

    // A ped's bones: RpHAnim's flat tree (flags 2 push, 1 pop) and the world matrices, 64 bytes each.
    struct Skeleton
    {
        uint32_t matrices = 0, count = 0;
        std::array<uint8_t, kMaxBones> id{}, parent{};
        int index(uint8_t bone) const
        {
            for (uint32_t i = 0; i < count; ++i)
                if (id[i] == bone)
                    return static_cast<int>(i);
            return -1;
        }
        bool under(uint32_t bone, uint32_t root) const
        {
            for (; bone > root; bone = parent[bone])
                ;
            return bone == root;
        }
    };
    inline bool readSkeleton(const uint8_t *ram, uint32_t ped, Skeleton &s)
    {
        const uint32_t clump = rd32(ram, ped + 0x50u);
        const uint32_t link = clump ? rd32(ram, clump + 8u) : 0u;
        if (!link || link == clump + 8u)
            return false;
        const uint32_t hierarchy = rd32(ram, link - 0x1Cu + 0x2Cu);
        if (!hierarchy)
            return false;
        s.count = rd32(ram, hierarchy + 4u);
        s.matrices = rd32(ram, hierarchy + 0x28u);
        const uint32_t bones = rd32(ram, hierarchy + 0x30u);
        if (!s.count || s.count > kMaxBones || !vcs_guest::inRam(s.matrices, s.count * 64u) || !vcs_guest::inRam(bones, s.count * 8u))
            return false;
        std::array<uint8_t, kMaxBones> stack{};
        uint32_t depth = 0;
        uint8_t parent = 0;
        for (uint32_t i = 0; i < s.count; ++i)
        {
            const int flags = rd8(ram, bones + i * 8u + 2u);
            s.id[i] = static_cast<uint8_t>(rd8(ram, bones + i * 8u));
            s.parent[i] = parent;
            if ((flags & 2) && depth < kMaxBones)
                stack[depth++] = parent;
            if (!(flags & 1))
                parent = static_cast<uint8_t>(i);
            else if (depth)
                parent = stack[--depth];
        }
        return true;
    }

    // Calls of the game's bounded routines (DECISIONS.md, 2026-12-29); `false` from ok(): the thread is being unwound, leave
    // at once.
    class Caller
    {
    public:
        Caller(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime) : m_ram(ram), m_ctx(ctx), m_runtime(runtime) {}
        template <class Setup> bool operator()(uint32_t function, Setup setup, bool ownStack = true)
        {
            const Fn fn = m_runtime->lookupFunction(function);
            if (!fn || !m_ok)
                return false;
            const R5900Context saved = *m_ctx;
            if (ownStack)
                SET_GPR_U32(m_ctx, 29, item() - 0x40u);
            setup(m_ctx);
            {
                vcs_hook::CheckpointDefer defer;
                m_ok = vcs_hook::callGuest(fn, function, kReturn, m_ram, m_ctx, m_runtime) ||
                       vcs_hook::finishGuestCall(kReturn, m_ram, m_ctx, m_runtime);
            }
            if (!m_ok)
                return false;
            result = GPR_U32(m_ctx, 2);
            resultF = m_ctx->f[0];
            *m_ctx = saved;
            return true;
        }
        uint32_t item() const { return ((GPR_U32(m_ctx, 29) & 0x01FFFFFFu) - 0x100u) & ~0xFu; } // 0x40 bytes of the stack
        bool ok() const { return m_ok; }
        uint32_t result = 0;
        float resultF = 0.0f;

    private:
        uint8_t *m_ram;
        R5900Context *m_ctx;
        PS2Runtime *m_runtime;
        bool m_ok = true;
    };

    inline void blood(Caller &call, uint8_t *ram, uint32_t type, Vec at, Vec direction)
    {
        const uint32_t item = call.item();
        putVec(ram, item, at);
        putVec(ram, item + 0x10u, direction);
        call(kAddParticle, [&](R5900Context *c) {
            SET_GPR_U32(c, 4, type);
            SET_GPR_U32(c, 5, item);
            SET_GPR_U32(c, 6, item + 0x10u);
            for (int r = 7; r <= 11; ++r)
                SET_GPR_U32(c, r, 0);
            c->f[12] = 0.0f;
        });
    }
}
