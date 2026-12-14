// VCS_SELFTEST=1: before booting, run a few recompiled libgcc helpers on known
// inputs and compare with native results. Catches recompiler/instruction bugs in
// code every other function depends on.
#include "selftest.h"

#include "game/vcs_guest.h"
#include "game/vcs_hle_untimed.h"
#include "game/vcs_hook.h"
#include "game/vcs_loading.h"
#include "game/vcs_memory.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_syscalls.h"
#include "runtime/ee_scheduler.h"
#include <ps2_recompiled_functions.h>

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "render/gs_shaders.h"
#include "render/presenter.h"
#include "render/upscaler.h"
#include "render/world_gpu_types.h"
#include "util/env.h"
#include "rhi/rhi.h"
#if defined(VCS_HAVE_VULKAN)
#include "rhi/vulkan/vk_pipeline_cache.h"
#endif
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_hw.h"
#include "runtime/ps2_host_std.h"
#include "runtime/ps2_present.h"
#include "runtime/ps2_render_worker.h"
#include "runtime/ps2_vu1_compiled.h"
#include "runtime/ps2_vu1_tap.h"
#include "runtime/ps2_vu1_untimed.h"

#include <atomic>
#include <cfenv>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>

namespace vcs
{
    namespace
    {
        using GuestFn = PS2Runtime::RecompiledFunction;

        uint64_t call2(PS2Runtime &runtime, GuestFn fn, uint32_t pc, uint64_t a, uint64_t b)
        {
            uint8_t *rdram = runtime.memory().getRDRAM();
            R5900Context storage{};
            R5900Context *ctx = &storage;
            SET_GPR_U64(ctx, 4, a);
            SET_GPR_U64(ctx, 5, b);
            SET_GPR_U32(ctx, 29, 0x01F00000u); // scratch stack, below the game's
            SET_GPR_U32(ctx, 31, 0u);
            ctx->pc = pc;
            fn(rdram, ctx, &runtime);
            return GPR_U64(ctx, 2);
        }

        // The MMI macros the recompiler emits for PADDUH, PSUBUH, PABSW, PABSH, PSLLVW, PSRLVW and PSRAVW against a
        // scalar model of the EE instruction (GitHub issue 80: all seven gave wrong values). Called the way the
        // generated code calls them: rd = op(rs, rt) for the adds, op(rt) for the abs, op(rt value, rs amount) for the
        // shifts. VCS itself uses none of the seven (none in generated/ee), so this is the only thing that runs them.
        int checkMmi()
        {
            struct Q
            {
                uint32_t w[4];
            };
            auto toVec = [](const Q &q) {
                __m128i v;
                std::memcpy(&v, q.w, sizeof(v));
                return v;
            };
            auto fromVec = [](__m128i v) {
                Q q;
                std::memcpy(q.w, &v, sizeof(q.w));
                return q;
            };
            auto half = [](const Q &q, int i) { return static_cast<uint16_t>(q.w[i / 2] >> ((i & 1) * 16)); };
            auto setHalf = [](Q &q, int i, uint16_t h) {
                const int s = (i & 1) * 16;
                q.w[i / 2] = (q.w[i / 2] & ~(0xFFFFu << s)) | (uint32_t(h) << s);
            };

            const char *names[] = {"PADDUH", "PSUBUH", "PABSW", "PABSH", "PSLLVW", "PSRLVW", "PSRAVW", "PEXEW"};
            auto model = [&](int op, const Q &rs, const Q &rt) {
                Q r{};
                switch (op)
                {
                case 0:
                case 1:
                    for (int i = 0; i < 8; ++i)
                    {
                        const int a = half(rs, i), b = half(rt, i);
                        const int v = op == 0 ? (a + b > 0xFFFF ? 0xFFFF : a + b) : (a - b < 0 ? 0 : a - b);
                        setHalf(r, i, static_cast<uint16_t>(v));
                    }
                    break;
                case 2:
                    for (int i = 0; i < 4; ++i)
                    {
                        const int64_t x = static_cast<int32_t>(rt.w[i]);
                        const int64_t a = x < 0 ? -x : x;
                        r.w[i] = static_cast<uint32_t>(a > 0x7FFFFFFF ? 0x7FFFFFFF : a);
                    }
                    break;
                case 3:
                    for (int i = 0; i < 8; ++i)
                    {
                        const int x = static_cast<int16_t>(half(rt, i));
                        const int a = x < 0 ? -x : x;
                        setHalf(r, i, static_cast<uint16_t>(a > 0x7FFF ? 0x7FFF : a));
                    }
                    break;
                case 7:
                    r.w[0] = rt.w[2];
                    r.w[1] = rt.w[1];
                    r.w[2] = rt.w[0];
                    r.w[3] = rt.w[3];
                    break;
                default:
                    for (int i = 0; i < 2; ++i)
                    {
                        const uint32_t v = rt.w[i * 2], n = rs.w[i * 2] & 31;
                        const uint32_t s = op == 4 ? v << n
                                         : op == 5 ? v >> n
                                                   : static_cast<uint32_t>(static_cast<int32_t>(v) >> n);
                        r.w[i * 2] = s;
                        r.w[i * 2 + 1] = (s & 0x80000000u) ? 0xFFFFFFFFu : 0u;
                    }
                    break;
                }
                return r;
            };
            auto run = [&](int op, const Q &rs, const Q &rt) {
                const __m128i s = toVec(rs), t = toVec(rt);
                switch (op)
                {
                case 0: return fromVec(PS2_PADDUH(s, t));
                case 1: return fromVec(PS2_PSUBUH(s, t));
                case 2: return fromVec(PS2_PABSW(t));
                case 3: return fromVec(PS2_PABSH(t));
                case 4: return fromVec(PS2_PSLLVW(t, s));
                case 5: return fromVec(PS2_PSRLVW(t, s));
                case 6: return fromVec(PS2_PSRAVW(t, s));
                default: return fromVec(PS2_PEXEW(t));
                }
            };

            // Inputs: the issue's PSLLVW example, then 63 pseudo-random pairs whose words are often edge values
            const uint32_t edges[] = {0, 1, 0x7FFF, 0x8000, 0xFFFF, 0x7FFFFFFF, 0x80000000u, 0xFFFFFFFFu, 0x80008000u,
                                      0x7FFF8000u, 0x0000FFFFu, 31, 32, 33};
            uint64_t seed = 0x9E3779B97F4A7C15ull;
            auto next = [&]() {
                seed = seed * 6364136223846793005ull + 1442695040888963407ull;
                const uint32_t r = static_cast<uint32_t>(seed >> 32);
                return (r & 3) == 0 ? edges[(r >> 8) % (sizeof(edges) / sizeof(edges[0]))] : r;
            };
            std::vector<std::pair<Q, Q>> inputs{
                {Q{{1, 0, 4, 0}}, Q{{0x40000000u, 0, 1, 0}}},
                {Q{{0, 0, 0, 0}}, Q{{0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u}}},
            };
            while (inputs.size() < 64)
            {
                Q rs, rt;
                for (uint32_t &w : rs.w)
                    w = next();
                for (uint32_t &w : rt.w)
                    w = next();
                inputs.push_back({rs, rt});
            }
            int failures = 0;
            for (int op = 0; op < 8; ++op)
            {
                int bad = 0;
                for (const auto &[rs, rt] : inputs)
                {
                    const Q want = model(op, rs, rt), got = run(op, rs, rt);
                    if (std::memcmp(want.w, got.w, sizeof(want.w)) != 0 && bad++ < 2)
                        std::fprintf(stderr,
                                     "[selftest] %s rs %08x %08x %08x %08x rt %08x %08x %08x %08x: got %08x %08x %08x "
                                     "%08x want %08x %08x %08x %08x\n",
                                     names[op], rs.w[0], rs.w[1], rs.w[2], rs.w[3], rt.w[0], rt.w[1], rt.w[2],
                                     rt.w[3], got.w[0], got.w[1], got.w[2], got.w[3], want.w[0], want.w[1], want.w[2],
                                     want.w[3]);
                }
                std::fprintf(stderr, "[selftest] %s mmi %s: %d of %zu inputs differ\n", bad ? "FAIL" : "ok  ", names[op],
                             bad, inputs.size());
                failures += bad ? 1 : 0;
            }
            return failures;
        }

        // [gta-recomp] R5900 COP1 compare / min / max (exp 255 as finite, exp 0 as +-0) and CCollision::TestLineSphere
        // (FUN_00129d70) on zero-length segments where 0/0 saturates to 0x7FFFFFFF (issues/#103).
        int checkFpu(PS2Runtime &runtime)
        {
            auto f = [](uint32_t bits) { return std::bit_cast<float>(bits); };
            const uint32_t vals[] = {
                0xFFFFFFFFu, // -PS2_MAX
                0xFF800001u, // exp 255 negative
                0xFF800000u, // -2^128
                0xBF800000u, // -1.0f
                0x80800000u, // -min_normal
                0x807FFFFFu, // -denorm (R5900 zero)
                0x80000000u, // -0.0f
                0x00000000u, // +0.0f
                0x00000001u, // +denorm (R5900 zero)
                0x00800000u, // +min_normal
                0x3F800000u, // +1.0f
                0x7F7FFFFFu, // +FLT_MAX
                0x7F800000u, // +2^128
                0x7FFFFFFFu, // +PS2_MAX (0/0)
            };
            auto rank = [](uint32_t u) -> int {
                if ((u & 0x7F800000u) == 0u)
                    return 0;
                const int mag = static_cast<int>(u & 0x7FFFFFFFu);
                return (u & 0x80000000u) ? -mag : mag;
            };
            int cmpFail = 0;
            for (uint32_t ua : vals)
            {
                for (uint32_t ub : vals)
                {
                    const float a = f(ua), b = f(ub);
                    const int ra = rank(ua), rb = rank(ub);
                    const bool wantEq = (ra == rb);
                    const bool wantLt = (ra < rb);
                    const bool wantLe = (ra <= rb);
                    const bool gotEq = FPU_C_EQ_S(a, b);
                    const bool gotLt = FPU_C_OLT_S(a, b);
                    const bool gotLe = FPU_C_OLE_S(a, b);
                    const bool gotUn = FPU_C_UN_S(a, b);
                    if (gotEq != wantEq || gotLt != wantLt || gotLe != wantLe || gotUn)
                        ++cmpFail;
                    const float mx = FPU_MAX_S(a, b), mn = FPU_MIN_S(a, b);
                    const int rmx = rank(std::bit_cast<uint32_t>(mx));
                    const int rmn = rank(std::bit_cast<uint32_t>(mn));
                    if (rmx != (ra >= rb ? ra : rb) || rmn != (ra <= rb ? ra : rb))
                        ++cmpFail;
                }
            }
            std::fprintf(stderr, "[selftest] %s r5900 fcmp/fmax/fmin: %d mismatch(es)\n", cmpFail ? "FAIL" : "ok  ", cmpFail);

            int sphFail = 0;
            uint8_t *rdram = runtime.memory().getRDRAM();
            constexpr uint32_t kLine = 0x01F80100u;
            constexpr uint32_t kSph = 0x01F80140u;
            auto testSph = [&](float x0, float y0, float z0, float x1, float y1, float z1, float cx, float cy, float cz, float r,
                               uint32_t want) {
                const float line[7] = {x0, y0, z0, 0.0f, x1, y1, z1};
                const float sph[4] = {cx, cy, cz, r};
                std::memcpy(rdram + kLine, line, sizeof(line));
                std::memcpy(rdram + kSph, sph, sizeof(sph));
                const uint32_t got = static_cast<uint32_t>(call2(runtime, FUN_00129d70_0x129d70, 0x00129D70u, kLine, kSph));
                const bool ok = (got == want);
                if (!ok)
                    ++sphFail;
                std::fprintf(stderr, "[selftest] %s TestLineSphere ([%g,%g,%g]->[%g,%g,%g], sph=[%g,%g,%g r=%g]): %u (want %u)\n",
                             ok ? "ok  " : "FAIL", x0, y0, z0, x1, y1, z1, cx, cy, cz, r, got, want);
            };
            // Exact #103 Hunter spawn geometry: zero-length segment outside and inside sphere -> 0; intersecting segment -> 1
            testSph(-0.0f, 0.0f, -1.5f, -0.0f, 0.0f, -1.5f, -0.0f, -6.360f, 0.071f, 0.610f, 0u);
            testSph(0.0f, -6.360f, 0.071f, 0.0f, -6.360f, 0.071f, 0.0f, -6.360f, 0.071f, 0.610f, 0u);
            testSph(0.0f, -8.0f, 0.0f, 0.0f, -5.0f, 0.0f, 0.0f, -6.360f, 0.071f, 0.610f, 1u);
            testSph(0.0f, 0.0f, -1.5f, 1.0f, 0.0f, -1.5f, 0.0f, -6.360f, 0.071f, 0.610f, 0u);
            return (cmpFail ? 1 : 0) + (sphFail ? 1 : 0);
        }

        int checkGpuM2Rhi(rhi::Device &dev, rhi::Backend bk, rhi::Pipeline &gp);
        int checkWorldArenaRhi(rhi::Device &dev, rhi::Backend bk, rhi::Pipeline &gp);
        int checkWorldArenaBindless(rhi::Device &dev, rhi::Backend bk);

        int checkWorldArenaTypes()
        {
            int fails = 0;
            static_assert(sizeof(render::GpuChunkMeta) == 64u && alignof(render::GpuChunkMeta) == 16u);
            static_assert(sizeof(render::GpuWorldConstants) == 384u && alignof(render::GpuWorldConstants) == 16u);

            // 1. ArenaFreeList: out-of-order deferFree, 3-frame reclaim boundary, left/right coalescing, growCapacity.
            {
                render::ArenaFreeList fl;
                fl.init(100u);
                uint32_t offA = 999u, offB = 999u, offC = 999u, offZ = 999u;
                bool flOk = fl.capacity() == 100u && fl.freeBlocks() == 1u && fl.pendingCount() == 0u &&
                            fl.allocatedCount() == 0u && fl.trailingFreeCount() == 100u;
                flOk = fl.allocate(0u, offZ) && offZ == 0u && flOk;
                flOk = fl.allocate(30u, offA) && offA == 0u && flOk;
                flOk = fl.allocate(20u, offB) && offB == 30u && flOk;
                flOk = fl.allocate(50u, offC) && offC == 50u && flOk;
                flOk = fl.freeBlocks() == 0u && fl.allocatedCount() == 100u && !fl.allocate(1u, offZ) && flOk;

                // Out-of-order deferFree: frame 2 before frame 1
                fl.deferFree(offB, 20u, 2u);
                fl.deferFree(offA, 30u, 1u);
                flOk = fl.pendingCount() == 2u && fl.freeBlocks() == 0u && flOk;

                // At serial 3 with default deferFrames=3: neither frame 1 (age 2) nor frame 2 (age 1) is ready
                fl.reclaim(3u);
                flOk = fl.pendingCount() == 2u && fl.freeBlocks() == 0u && flOk;
                // At serial 4: only frame 1 (age 3) is reclaimed
                fl.reclaim(4u);
                flOk = fl.pendingCount() == 1u && fl.freeBlocks() == 1u && fl.allocatedCount() == 70u &&
                       fl.blocks()[0].offset == 0u && fl.blocks()[0].count == 30u && flOk;
                // At serial 5: frame 2 (age 3) is reclaimed and coalesces [0,30) + [30,50) -> [0,50)
                fl.reclaim(5u);
                flOk = fl.pendingCount() == 0u && fl.freeBlocks() == 1u && fl.allocatedCount() == 50u &&
                       fl.blocks()[0].offset == 0u && fl.blocks()[0].count == 50u && flOk;

                // Free trailing [50, 100) and reclaim -> full coalesced {0, 100}, then growCapacity(200) -> {0, 200}
                fl.deferFree(offC, 50u, 5u);
                fl.reclaim(8u);
                flOk = fl.pendingCount() == 0u && fl.freeBlocks() == 1u && fl.allocatedCount() == 0u &&
                       fl.blocks()[0].offset == 0u && fl.blocks()[0].count == 100u && flOk;
                fl.growCapacity(200u);
                flOk = fl.capacity() == 200u && fl.freeBlocks() == 1u && fl.allocatedCount() == 0u &&
                       fl.blocks()[0].offset == 0u && fl.blocks()[0].count == 200u && flOk;

                // 3-way coalescing (left + middle + right) and explicit deferFrames=2 boundary check
                render::ArenaFreeList fl3;
                fl3.init(100u);
                uint32_t b0 = 0, b1 = 0, b2 = 0, b3 = 0;
                flOk = fl3.allocate(25u, b0) && fl3.allocate(25u, b1) && fl3.allocate(25u, b2) &&
                       fl3.allocate(25u, b3) && flOk;
                fl3.deferFree(b0, 25u, 1u);
                fl3.deferFree(b2, 25u, 2u);
                fl3.reclaim(3u, 2u); // frees frame 1 only
                flOk = fl3.pendingCount() == 1u && fl3.freeBlocks() == 1u && flOk;
                fl3.reclaim(5u, 2u); // frees frame 2 -> two separate blocks [0,25) and [50,75)
                flOk = fl3.pendingCount() == 0u && fl3.freeBlocks() == 2u && flOk;
                fl3.deferFree(b1, 25u, 5u);
                fl3.reclaim(8u); // merges [0,25) + [25,50) + [50,75) -> single [0,75)
                flOk = fl3.freeBlocks() == 1u && fl3.blocks()[0].offset == 0u && fl3.blocks()[0].count == 75u && flOk;

                std::fprintf(stderr, "[selftest] %s world arena free-list (coalesce+defer+grow)\n",
                             flOk ? "ok  " : "FAIL");
                if (!flOk)
                    ++fails;
            }

            // 2. buildWorldStripIndices: degenerate strip restart filtering, prefixCounts, AABB, boundingSphere.
            {
                struct WorldVert
                {
                    float x, y, z;
                    float u, v, q;
                    uint32_t col;
                    uint32_t pad;
                };
                static_assert(sizeof(WorldVert) == 32u);

                const WorldVert stripA[6] = {
                    {-2.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0xFFFFFFFFu, 0u},
                    { 2.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0xFFFFFFFFu, 0u},
                    { 0.0f, 4.0f, 0.0f, 0.5f, 1.0f, 1.0f, 0xFFFFFFFFu, 0u},
                    { 0.0f, 4.0f, 0.0f, 0.5f, 1.0f, 1.0f, 0xFFFFFFFFu, 0u}, // v3 == v2 degenerate join
                    { 2.0f, 4.0f, 6.0f, 1.0f, 1.0f, 1.0f, 0xFFFFFFFFu, 0u},
                    {-2.0f, 0.0f, 6.0f, 0.0f, 0.0f, 1.0f, 0xFFFFFFFFu, 0u},
                };
                std::vector<uint32_t> idx, prefix;
                float aabbMin[3]{}, aabbMax[3]{}, sphere[4]{};
                render::buildWorldStripIndices(stripA, 6u, idx, &prefix, aabbMin, aabbMax, sphere);

                const std::vector<uint32_t> wantIdxA = {0u, 1u, 2u, 4u, 3u, 5u};
                const std::vector<uint32_t> wantPreA = {0u, 0u, 0u, 3u, 3u, 3u, 6u};
                const float wantR = std::sqrt(17.0f);
                bool stripOk = (idx == wantIdxA) && (prefix == wantPreA) &&
                               std::fabs(aabbMin[0] + 2.0f) < 1e-5f && std::fabs(aabbMin[1] - 0.0f) < 1e-5f &&
                               std::fabs(aabbMin[2] - 0.0f) < 1e-5f &&
                               std::fabs(aabbMax[0] - 2.0f) < 1e-5f && std::fabs(aabbMax[1] - 4.0f) < 1e-5f &&
                               std::fabs(aabbMax[2] - 6.0f) < 1e-5f &&
                               std::fabs(sphere[0] - 0.0f) < 1e-5f && std::fabs(sphere[1] - 2.0f) < 1e-5f &&
                               std::fabs(sphere[2] - 3.0f) < 1e-5f && std::fabs(sphere[3] - wantR) < 1e-4f;

                // Also verify v3 == v4 degenerate join and empty input
                const WorldVert stripB[6] = {
                    {0.0f, 0.0f, 0.0f, 0, 0, 1, 0, 0},
                    {1.0f, 0.0f, 0.0f, 0, 0, 1, 0, 0},
                    {0.0f, 1.0f, 0.0f, 0, 0, 1, 0, 0},
                    {1.0f, 1.0f, 0.0f, 0, 0, 1, 0, 0},
                    {1.0f, 1.0f, 0.0f, 0, 0, 1, 0, 0}, // v4 == v3
                    {2.0f, 2.0f, 0.0f, 0, 0, 1, 0, 0},
                };
                render::buildWorldStripIndices(stripB, 6u, idx, &prefix, aabbMin, aabbMax, sphere);
                const std::vector<uint32_t> wantIdxB = {0u, 1u, 2u, 2u, 1u, 3u};
                const std::vector<uint32_t> wantPreB = {0u, 0u, 0u, 3u, 6u, 6u, 6u};
                stripOk = stripOk && (idx == wantIdxB) && (prefix == wantPreB);

                render::buildWorldStripIndices(nullptr, 0u, idx, &prefix, aabbMin, aabbMax, sphere);
                stripOk = stripOk && idx.empty() && prefix == std::vector<uint32_t>{0u} &&
                          sphere[0] == 0.0f && sphere[1] == 0.0f && sphere[2] == 0.0f && sphere[3] == 0.0f;

                std::fprintf(stderr, "[selftest] %s world strip expansion (degen+prefix+bounds)\n",
                             stripOk ? "ok  " : "FAIL");
                if (!stripOk)
                    ++fails;
            }
            return fails;
        }

        int checkGpuM2Rhi(rhi::Device &dev, rhi::Backend bk, rhi::Pipeline &gp);
        int checkWorldArenaRhi(rhi::Device &dev, rhi::Backend bk, rhi::Pipeline &gp);
        int checkWorldArenaBindless(rhi::Device &dev, rhi::Backend bk);
        int checkHiZPipeline(rhi::Device &dev, rhi::Backend bk);
        int checkGpuCullPipeline(rhi::Device &dev, rhi::Backend bk);

        // Headless GPU smoke test for compute -> storage texture & UAV barrier -> indirect indexed draw with bindless sampling.
        int checkGpuComputeIndirect()
        {
            int fails = checkWorldArenaTypes();
            const char *rhiDebugEnv = std::getenv("PS2X_RHI_DEBUG");
            const bool rhiDebug = rhiDebugEnv && *rhiDebugEnv && *rhiDebugEnv != '0';
            for (rhi::Backend bk : {rhi::Backend::D3D12, rhi::Backend::Vulkan})
            {
                if (!rhi::backendBuilt(bk))
                    continue;
                std::string err;
                rhi::DeviceDesc dd{};
                dd.backend = bk;
                dd.nativeWindow = nullptr; // headless offscreen
                dd.offscreen = true;
                dd.width = 64;
                dd.height = 64;
                dd.debug = rhiDebug;
                auto dev = rhi::createDevice(dd, err);
                if (!dev)
                {
                    if (bk == rhi::Backend::Vulkan)
                    {
                        std::fprintf(stderr, "[selftest] skip gpu compute->indirect (Vulkan): %s\n", err.c_str());
                        continue; // optional if no Vulkan ICD installed
                    }
                    std::fprintf(stderr, "[selftest] FAIL rhi(%s): %s\n", rhi::backendName(bk), err.c_str());
                    ++fails;
                    continue;
                }
                const auto caps = dev->capabilities();
                if (!caps.compute || !caps.indirectCount || !caps.bindlessTextures)
                {
                    std::fprintf(stderr, "[selftest] FAIL rhi(%s) caps: c=%d ic=%d b=%d\n", rhi::backendName(bk),
                                 int(caps.compute), int(caps.indirectCount), int(caps.bindlessTextures));
                    ++fails;
                    continue;
                }
                const auto &sh = render::gsShaders(bk);
                auto cs = dev->createComputePipeline({sh.gpuSelfTestCS, "gpu selftest cs"});
                struct V
                {
                    float x, y, u, v;
                };
                const V quad[4] = {{-1, -1, 0, 1}, {1, -1, 1, 1}, {1, 1, 1, 0}, {-1, 1, 0, 0}};
                const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
                auto vb = dev->createBuffer({sizeof(quad), rhi::BufferUsage::Vertex, false, "st vb"}, quad);
                auto ib = dev->createBuffer({sizeof(idx), rhi::BufferUsage::Index, false, "st ib"}, idx);
                auto args = dev->createBuffer({20, rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false, "st args", 20});
                auto cnt = dev->createBuffer({8, rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false, "st cnt", 4});
                auto ids = dev->createBuffer({8, rhi::BufferUsage::Storage | rhi::BufferUsage::Vertex, false, "st ids", 4});
                auto meta = dev->createBuffer({64, rhi::BufferUsage::Storage, false, "st meta", 32});
                auto cb = dev->createBuffer({16, rhi::BufferUsage::Constant, true, "st cb"});
                auto tex = dev->createTexture({2, 2, rhi::Format::RGBA8, rhi::UsageSampled | rhi::UsageStorage, "st tex"});
                auto samp = dev->createSampler({});
                auto rt = dev->createTexture({64, 64, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "st rt"});
                const uint32_t slot = dev->registerBindlessTexture(tex.get(), samp.get());
                const uint32_t params[4] = {slot, std::bit_cast<uint32_t>(0.5f), std::bit_cast<uint32_t>(1.0f),
                                            std::bit_cast<uint32_t>(1.0f)};
                if (cb)
                    dev->updateBuffer(*cb, params, sizeof(params));

                rhi::PipelineDesc pd{};
                pd.vertex = sh.gpuSelfTestVS;
                pd.pixel = sh.gpuSelfTestPS;
                pd.stride = sizeof(V);
                pd.instanceStride = 4;
                pd.depth.test = false;
                pd.depth.write = false;
                pd.bindless = true;
                pd.attributes = {
                    {"POSITION", 0, rhi::VertexFormat::Float2, 0, 0, false},
                    {"TEXCOORD", 0, rhi::VertexFormat::Float2, 8, 0, false},
                    {"CHUNK_ID", 0, rhi::VertexFormat::UInt1, 0, 1, true},
                };
                pd.name = "gpu selftest gfx";
                auto gp = dev->createPipeline(pd);
                const bool created = cs && gp && vb && ib && args && cnt && ids && meta && cb && tex && samp && rt && slot > 0u;
                std::vector<uint8_t> px(64u * 64u * 4u, 0);
                std::vector<uint8_t> pxZero(64u * 64u * 4u, 0xCCu);
                bool readOk = false;
                bool drawOk = false;
                bool drawZeroOk = false;
                if (created)
                {
                    dev->setComputePipeline(cs.get());
                    dev->setComputeConstants(0, cb.get());
                    dev->setStorageBuffer(0, args.get(), false);
                    dev->setStorageBuffer(1, cnt.get(), false);
                    dev->setStorageBuffer(2, ids.get(), false);
                    dev->setStorageBuffer(3, meta.get(), false);
                    dev->setStorageTexture(0, tex.get(), 0, false);
                    dev->dispatch(1, 1, 1);
                    dev->uavBarrier(args.get(), tex.get());
                    dev->uavBarrier();

                    rhi::PassDesc pass{};
                    pass.color = rt.get();
                    pass.clearColor = true;
                    pass.clearRgba[3] = 0.0f;
                    pass.name = "gpu selftest pass";
                    dev->beginPass(pass);
                    dev->setPipeline(*gp);
                    dev->setVertexBufferSlot(0, vb.get(), 0, sizeof(V));
                    dev->setVertexBufferSlot(1, ids.get(), 0, 4);
                    dev->setIndexBuffer(*ib, false);
                    dev->setGraphicsStorageBuffer(0, meta.get());
                    dev->drawIndexedIndirectCount(*args, 0, *cnt, 0, 1, 20);
                    dev->endPass();

                    readOk = dev->readTexture(*rt, 0, 0, 64, 64, px.data(), 64u * 4u);
                    if (readOk)
                    {
                        drawOk = true;
                        for (size_t i = 0; i < px.size(); i += 4u)
                        {
                            if (std::abs(int(px[i + 0]) - 128) > 2 || std::abs(int(px[i + 1]) - 128) > 2 ||
                                std::abs(int(px[i + 2]) - 64) > 2 || px[i + 3] < 253)
                            {
                                drawOk = false;
                                break;
                            }
                        }
                    }

                    // Zero-count indirect draw (countOffset = 4 -> gOutCount[1] == 0) must keep cleared target untouched.
                    pass.name = "gpu selftest zero-count";
                    dev->beginPass(pass);
                    dev->setPipeline(*gp);
                    dev->setVertexBufferSlot(0, vb.get(), 0, sizeof(V));
                    dev->setVertexBufferSlot(1, ids.get(), 0, 4);
                    dev->setIndexBuffer(*ib, false);
                    dev->setGraphicsStorageBuffer(0, meta.get());
                    dev->drawIndexedIndirectCount(*args, 0, *cnt, 4, 1, 20);
                    dev->endPass();
                    if (dev->readTexture(*rt, 0, 0, 64, 64, pxZero.data(), 64u * 4u))
                    {
                        drawZeroOk = std::all_of(pxZero.begin(), pxZero.end(), [](uint8_t v) { return v == 0u; });
                    }
                    else
                    {
                        readOk = false;
                    }
                }
                const size_t off = (32u * 64u + 32u) * 4u;
                const bool ok = created && readOk && drawOk && drawZeroOk;
                const char *stage = !created ? "create" : !readOk ? "readback" : !drawOk ? "draw" : "zeroCount";
                if (ok)
                    std::fprintf(stderr, "[selftest] ok   gpu compute->indirect (%s): rgba=(%u,%u,%u,%u) slot=%u\n",
                                 rhi::backendName(bk), px[off + 0], px[off + 1], px[off + 2], px[off + 3], slot);
                else
                    std::fprintf(stderr, "[selftest] FAIL gpu compute->indirect (%s) stage=%s: rgba=(%u,%u,%u,%u) slot=%u\n",
                                 rhi::backendName(bk), stage, px[off + 0], px[off + 1], px[off + 2], px[off + 3], slot);
                dev->unregisterBindlessTexture(slot);
                dev->unregisterBindlessTexture(slot);
                if (ok)
                {
                    fails += checkGpuM2Rhi(*dev, bk, *gp);
                    fails += checkWorldArenaRhi(*dev, bk, *gp);
                    fails += checkWorldArenaBindless(*dev, bk);
                    fails += checkHiZPipeline(*dev, bk);
                    fails += checkGpuCullPipeline(*dev, bk);
                }
                else
                    ++fails;
            }
            return fails;
        }

        // Milestone 2 RHI checks: updateBufferRegion (preserving surrounding bytes + >4MiB staging), copyBuffer
        // (Storage|Vertex, Storage|Index, same-resource BufferPages + overlapping), drawIndexedInstanced(firstInstance),
        // and Set 1 setBindlessSampler (repeat vs reset-to-clamp).
        int checkGpuM2Rhi(rhi::Device &dev, rhi::Backend bk, rhi::Pipeline &gp)
        {
            struct V
            {
                float x, y, u, v;
            };
            struct Meta
            {
                float r, g, b, a;
                uint32_t texIndex, pad0, pad1, pad2;
            };
            static_assert(sizeof(V) == 16u && sizeof(Meta) == 32u);

            const V quad[4] = {{-1, -1, 0, 1}, {1, -1, 1, 1}, {1, 1, 1, 0}, {-1, 1, 0, 0}};
            const V uvQuad[4] = {{-1, -1, 1.125f, 0.75f}, {1, -1, 1.375f, 0.75f}, {1, 1, 1.375f, 0.25f}, {-1, 1, 1.125f, 0.25f}};
            const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
            const uint32_t chunkIds[4] = {0u, 1u, 2u, 3u};

            const uint8_t whitePx[4] = {255u, 255u, 255u, 255u};
            const uint8_t splitPx[16] = {
                255u, 0u, 0u, 255u, 0u, 255u, 0u, 255u,
                255u, 0u, 0u, 255u, 0u, 255u, 0u, 255u,
            };
            auto whiteTex = dev.createTexture({1, 1, rhi::Format::RGBA8, rhi::UsageSampled, "m2 white"}, whitePx, 4u);
            auto splitTex = dev.createTexture({2, 2, rhi::Format::RGBA8, rhi::UsageSampled, "m2 split"}, splitPx, 8u);
            auto repeatSamp = dev.createSampler({rhi::Filter::Nearest, rhi::Wrap::Repeat, rhi::Wrap::Repeat, 0u});
            auto rt = dev.createTexture({64, 64, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "m2 rt"});

            auto megaVb = dev.createBuffer({512, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "m2 megaVb"});
            auto megaVb2 = dev.createBuffer({512, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "m2 megaVb2"});
            auto megaIb = dev.createBuffer({256, rhi::BufferUsage::Index | rhi::BufferUsage::Storage, false, "m2 megaIb"});
            auto megaIb2 = dev.createBuffer({256, rhi::BufferUsage::Index | rhi::BufferUsage::Storage, false, "m2 megaIb2"});
            auto plainVb = dev.createBuffer({256, rhi::BufferUsage::Vertex, false, "m2 plainVb"});
            auto plainVb2 = dev.createBuffer({256, rhi::BufferUsage::Vertex, false, "m2 plainVb2"});
            auto uvVb = dev.createBuffer({sizeof(uvQuad), rhi::BufferUsage::Vertex, false, "m2 uvVb"}, uvQuad);
            auto ids = dev.createBuffer({64, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "m2 ids", 4});
            auto meta = dev.createBuffer({128, rhi::BufferUsage::Storage, false, "m2 meta", 32});
            auto metaCopy = dev.createBuffer({128, rhi::BufferUsage::Storage, false, "m2 metaCopy", 32});
            constexpr size_t kBigBufBytes = 9ull << 20;
            constexpr size_t kBigChunkBytes = 5ull << 20; // > kRingChunk/2 (4 MiB) -> exercises temp staging upload
            auto bigSrc = dev.createBuffer({kBigBufBytes, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "m2 bigSrc"});
            auto bigDst = dev.createBuffer({kBigBufBytes, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "m2 bigDst"});

            const uint32_t whiteSlot = dev.registerBindlessTexture(whiteTex.get());
            const uint32_t splitSlot = dev.registerBindlessTexture(splitTex.get());
            const bool created = whiteTex && splitTex && repeatSamp && rt && megaVb && megaVb2 && megaIb && megaIb2 &&
                                 plainVb && plainVb2 && uvVb && ids && meta && metaCopy && bigSrc && bigDst &&
                                 whiteSlot > 0u && splitSlot > 0u;
            if (!created)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu m2 rhi (%s) stage=create\n", rhi::backendName(bk));
                dev.unregisterBindlessTexture(whiteSlot);
                dev.unregisterBindlessTexture(splitSlot);
                return 1;
            }

            const Meta m0{0.25f, 0.50f, 0.75f, 1.0f, whiteSlot, 0u, 0u, 0u}; // ~(64, 128, 191, 255)
            const Meta m1{1.00f, 0.25f, 0.50f, 1.0f, whiteSlot, 0u, 0u, 0u}; // ~(255, 64, 128, 255)
            const Meta m2{0.50f, 0.75f, 0.25f, 1.0f, whiteSlot, 0u, 0u, 0u}; // ~(128, 191, 64, 255)
            const Meta mTex{1.0f, 1.0f, 1.0f, 1.0f, splitSlot, 0u, 0u, 0u};

            // Write m0 at [0..32), m2 at [64..96), mTex at [96..128), then m1 at [32..64): must preserve m0 and m2.
            dev.updateBufferRegion(*meta, 0u, &m0, sizeof(m0));
            dev.updateBufferRegion(*meta, 64u, &m2, sizeof(m2));
            dev.updateBufferRegion(*meta, 96u, &mTex, sizeof(mTex));
            dev.updateBufferRegion(*meta, 32u, &m1, sizeof(m1));
            dev.copyBuffer(*metaCopy, 32u, *meta, 0u, 96u); // metaCopy[1]=m0, metaCopy[2]=m1, metaCopy[3]=m2

            dev.updateBufferRegion(*ids, 0u, chunkIds, sizeof(chunkIds));
            dev.updateBufferRegion(*megaVb, 128u, quad, sizeof(quad));
            dev.copyBuffer(*megaVb2, 256u, *megaVb, 128u, sizeof(quad));
            dev.updateBufferRegion(*megaIb, 32u, idx, sizeof(idx));
            dev.copyBuffer(*megaIb2, 64u, *megaIb, 32u, sizeof(idx)); // firstIndex = 32

            // BufferPages static Vertex buffers + same-resource overlapping self-copy check
            dev.updateBufferRegion(*plainVb, 64u, quad, sizeof(quad));
            dev.copyBuffer(*plainVb2, 128u, *plainVb, 64u, sizeof(quad));
            dev.copyBuffer(*plainVb2, 0u, *plainVb2, 128u, sizeof(quad));
            dev.copyBuffer(*plainVb2, 32u, *plainVb2, 0u, sizeof(quad)); // overlaps [0..64) -> [32..96)

            // Large (> 4 MiB) initial createBuffer + updateBufferRegion + GPU copy check
            std::unique_ptr<rhi::Buffer> bigInit;
            {
                std::vector<uint8_t> bigPayload(kBigChunkBytes, 0u);
                std::memcpy(bigPayload.data() + kBigChunkBytes - sizeof(quad), quad, sizeof(quad));
                bigInit = dev.createBuffer({kBigChunkBytes, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "m2 bigInit"},
                                           bigPayload.data());
                dev.updateBufferRegion(*bigSrc, 1ull << 20, bigPayload.data(), bigPayload.size());
                dev.copyBuffer(*bigDst, 3ull << 20, *bigSrc, 1ull << 20, kBigChunkBytes);
            }
            if (!bigInit)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu m2 rhi (%s) stage=bigInit\n", rhi::backendName(bk));
                dev.unregisterBindlessTexture(whiteSlot);
                dev.unregisterBindlessTexture(splitSlot);
                return 1;
            }

            std::vector<uint8_t> px(64u * 64u * 4u, 0);
            auto renderAndExpect = [&](const char *label, rhi::Buffer &vb, uint32_t vbOff, rhi::Buffer &storageMeta,
                                       uint32_t firstInst, uint8_t er, uint8_t eg, uint8_t eb) -> bool {
                rhi::PassDesc pass{};
                pass.color = rt.get();
                pass.clearColor = true;
                pass.clearRgba[3] = 0.0f;
                pass.name = label;
                dev.beginPass(pass);
                dev.setPipeline(gp);
                dev.setVertexBufferSlot(0, &vb, vbOff, sizeof(V));
                dev.setVertexBufferSlot(1, ids.get(), 0, 4);
                dev.setIndexBuffer(*megaIb2, false);
                dev.setGraphicsStorageBuffer(0, &storageMeta);
                dev.drawIndexedInstanced(6u, 1u, 32u, 0, firstInst);
                dev.endPass();
                if (!dev.readTexture(*rt, 0, 0, 64, 64, px.data(), 64u * 4u))
                {
                    std::fprintf(stderr, "[selftest] FAIL gpu m2 rhi (%s) %s: readback failed\n", rhi::backendName(bk), label);
                    return false;
                }
                const size_t off = (32u * 64u + 32u) * 4u;
                const bool match = std::abs(int(px[off + 0]) - int(er)) <= 2 &&
                                   std::abs(int(px[off + 1]) - int(eg)) <= 2 &&
                                   std::abs(int(px[off + 2]) - int(eb)) <= 2 && px[off + 3] >= 253;
                if (!match)
                    std::fprintf(stderr,
                                 "[selftest] FAIL gpu m2 rhi (%s) %s: rgba=(%u,%u,%u,%u) want=(%u,%u,%u,255)\n",
                                 rhi::backendName(bk), label, px[off + 0], px[off + 1], px[off + 2], px[off + 3], er, eg, eb);
                return match;
            };

            bool ok = true;
            ok = renderAndExpect("preserve-before", *megaVb2, 256u, *meta, 0u, 64u, 128u, 191u) && ok;
            ok = renderAndExpect("firstInstance-1", *megaVb2, 256u, *meta, 1u, 255u, 64u, 128u) && ok;
            ok = renderAndExpect("preserve-after", *megaVb2, 256u, *meta, 2u, 128u, 191u, 64u) && ok;
            ok = renderAndExpect("overlap-page-copy", *plainVb2, 32u, *metaCopy, 2u, 255u, 64u, 128u) && ok;
            ok = renderAndExpect("big-init-upload", *bigInit, static_cast<uint32_t>(kBigChunkBytes - sizeof(quad)), *metaCopy,
                                 1u, 64u, 128u, 191u) &&
                 ok;
            ok = renderAndExpect("big-staging-copy", *bigDst, static_cast<uint32_t>((8ull << 20) - sizeof(quad)), *metaCopy, 1u,
                                 64u, 128u, 191u) &&
                 ok;

            // Mid-pass updateBufferRegion must end the active pass cleanly and make updated bytes visible to the next pass.
            {
                rhi::PassDesc midPass{};
                midPass.color = rt.get();
                midPass.clearColor = true;
                midPass.name = "mid-pass-update";
                dev.beginPass(midPass);
                const Meta m0Updated{0.25f, 0.75f, 0.25f, 1.0f, whiteSlot, 0u, 0u, 0u}; // ~(64, 191, 64, 255)
                dev.updateBufferRegion(*meta, 0u, &m0Updated, sizeof(m0Updated));
                dev.endPass();
                ok = renderAndExpect("mid-pass-region", *megaVb2, 256u, *meta, 0u, 64u, 191u, 64u) && ok;
            }

            // Default sampler slot 0 is Point+Clamp -> u in [1.125, 1.375] clamps to right column (green).
            ok = renderAndExpect("sampler-default-clamp", *uvVb, 0u, *meta, 3u, 0u, 255u, 0u) && ok;
            // After readTexture() GPU idle, configure repeat sampler on slots 0 and 2 -> wraps to left column (red).
            dev.setBindlessSampler(0u, repeatSamp.get());
            {
                auto tempSamp = dev.createSampler({rhi::Filter::Nearest, rhi::Wrap::Repeat, rhi::Wrap::Repeat, 0u});
                dev.setBindlessSampler(2u, tempSamp.get());
            } // destroying tempSamp while bound on slot 2 exercises Vulkan unbind() deferred reset
            dev.setBindlessSampler(16u, repeatSamp.get()); // out-of-bounds ignored safely
            ok = renderAndExpect("sampler-repeat", *uvVb, 0u, *meta, 3u, 255u, 0u, 0u) && ok;
            // Reset slots 0, 1, 2 cleanly back to defaults after readTexture() GPU idle -> clamps to green again.
            dev.setBindlessSampler(0u, nullptr);
            dev.setBindlessSampler(1u, nullptr);
            dev.setBindlessSampler(2u, nullptr);
            ok = renderAndExpect("sampler-reset-clamp", *uvVb, 0u, *meta, 3u, 0u, 255u, 0u) && ok;

            if (ok)
                std::fprintf(stderr, "[selftest] ok   gpu m2 rhi (%s): region+copy+instanced+bindlessSampler\n",
                             rhi::backendName(bk));
            dev.unregisterBindlessTexture(whiteSlot);
            dev.unregisterBindlessTexture(splitSlot);
            return ok ? 0 : 1;
        }

        // Task 3 RHI integration check: WorldArena megabuffer creation, GpuChunkMeta / GpuWorldConstants storage
        // buffers, x2 arena growth via copyBuffer, lazy bindless registration/unregistration, and 32-bit IB draw.
        int checkWorldArenaRhi(rhi::Device &dev, rhi::Backend bk, rhi::Pipeline &gp)
        {
            struct V
            {
                float x, y, u, v;
            };
            struct Meta
            {
                float r, g, b, a;
                uint32_t texIndex, pad0, pad1, pad2;
            };
            static_assert(sizeof(V) == 16u && sizeof(Meta) == 32u);

            const V quad[4] = {{-1, -1, 0, 1}, {1, -1, 1, 1}, {1, 1, 1, 0}, {-1, 1, 0, 0}};
            const uint32_t triIdx[6] = {0u, 1u, 2u, 2u, 1u, 3u};
            const uint32_t chunkIds[16] = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u};
            const uint8_t pxA[4] = {255u, 0u, 255u, 255u};
            const uint8_t pxB[4] = {0u, 255u, 255u, 255u};

            auto texA = dev.createTexture({1, 1, rhi::Format::RGBA8, rhi::UsageSampled, "wa texA"}, pxA, 4u);
            auto texB = dev.createTexture({1, 1, rhi::Format::RGBA8, rhi::UsageSampled, "wa texB"}, pxB, 4u);
            auto rt = dev.createTexture({64, 64, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "wa rt"});
            auto samp0 = dev.createSampler({rhi::Filter::Nearest, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
            auto samp1 = dev.createSampler({rhi::Filter::Linear, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
            auto samp2 = dev.createSampler({rhi::Filter::Linear, rhi::Wrap::Repeat, rhi::Wrap::Repeat});

            uint32_t vbCapVerts = 64u;
            uint32_t ibCapIndices = 16u;
            render::ArenaFreeList vbAlloc, ibAlloc;
            vbAlloc.init(vbCapVerts);
            ibAlloc.init(ibCapIndices);

            auto worldVb = dev.createBuffer(
                {size_t(vbCapVerts) * 32u, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "wa vb"});
            auto worldIb = dev.createBuffer(
                {size_t(ibCapIndices) * sizeof(uint32_t), rhi::BufferUsage::Index | rhi::BufferUsage::Storage, false, "wa ib"});
            auto chunkIdVb = dev.createBuffer({sizeof(chunkIds), rhi::BufferUsage::Vertex, false, "wa ids"}, chunkIds);
            auto chunkMeta = dev.createBuffer(
                {16u * sizeof(render::GpuChunkMeta), rhi::BufferUsage::Storage, false, "wa meta",
                 sizeof(render::GpuChunkMeta)});
            auto chunkConst = dev.createBuffer(
                {16u * sizeof(render::GpuWorldConstants), rhi::BufferUsage::Storage, false, "wa const",
                 sizeof(render::GpuWorldConstants)});
            auto drawMeta = dev.createBuffer({64u, rhi::BufferUsage::Storage, false, "wa drawMeta", 32u});

            if (!texA || !texB || !rt || !samp0 || !samp1 || !samp2 || !worldVb || !worldIb || !chunkIdVb ||
                !chunkMeta || !chunkConst || !drawMeta)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu world-arena (%s) stage=create\n", rhi::backendName(bk));
                return 1;
            }

            for (uint32_t s = 0u; s < 10u; ++s)
                dev.setBindlessSampler(s, (s == 0u) ? samp0.get() : (s == 2u) ? samp2.get() : samp1.get());

            const uint32_t slotA = dev.registerBindlessTexture(texA.get());
            if (slotA == 0u)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu world-arena (%s) stage=bindlessA\n", rhi::backendName(bk));
                for (uint32_t s = 0u; s < 10u; ++s)
                    dev.setBindlessSampler(s, nullptr);
                return 1;
            }

            // Ingest quad (4 * 16B = 64B = 2 * 32B slots) + 6 uint32 indices into initial arena buffers.
            uint32_t vbOff0 = 0u, ibOff0 = 0u, vbOffFill = 0u, ibOffFill = 0u;
            bool ok = vbAlloc.allocate(2u, vbOff0) && ibAlloc.allocate(6u, ibOff0) &&
                      vbAlloc.allocate(60u, vbOffFill) && ibAlloc.allocate(8u, ibOffFill);
            if (ok)
            {
                dev.updateBufferRegion(*worldVb, size_t(vbOff0) * 32u, quad, sizeof(quad));
                dev.updateBufferRegion(*worldIb, size_t(ibOff0) * sizeof(uint32_t), triIdx, sizeof(triIdx));

                render::GpuChunkMeta cm{};
                cm.boundingSphere[3] = 1.0f;
                cm.texSlot = slotA;
                cm.samplerSlot = 0u;
                cm.firstIndex = ibOff0;
                cm.indexCount = 6u;
                cm.baseVertex = static_cast<int32_t>(vbOff0);
                cm.flags = 3u;
                dev.updateBufferRegion(*chunkMeta, 0u, &cm, sizeof(cm));

                render::GpuWorldConstants wc{};
                wc.fogColor[0] = 255.0f;
                dev.updateBufferRegion(*chunkConst, 0u, &wc, sizeof(wc));
            }

            // Force x2 growth via copyBuffer on both worldVb and worldIb and verify old data survives at vbOff0 / ibOff0.
            uint32_t vbOff2 = 0u, ibOff2 = 0u;
            if (ok && !vbAlloc.allocate(8u, vbOff2))
            {
                const uint32_t newCap = vbCapVerts * 2u;
                auto newVb = dev.createBuffer(
                    {size_t(newCap) * 32u, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "wa vb grown"});
                if (newVb)
                {
                    dev.copyBuffer(*newVb, 0u, *worldVb, 0u, size_t(vbCapVerts) * 32u);
                    worldVb = std::move(newVb);
                    vbCapVerts = newCap;
                    vbAlloc.growCapacity(newCap);
                    ok = vbAlloc.allocate(8u, vbOff2);
                }
                else
                    ok = false;
            }
            if (ok && !ibAlloc.allocate(8u, ibOff2))
            {
                const uint32_t newCap = ibCapIndices * 2u;
                auto newIb = dev.createBuffer(
                    {size_t(newCap) * sizeof(uint32_t), rhi::BufferUsage::Index | rhi::BufferUsage::Storage, false,
                     "wa ib grown"});
                if (newIb)
                {
                    dev.copyBuffer(*newIb, 0u, *worldIb, 0u, size_t(ibCapIndices) * sizeof(uint32_t));
                    worldIb = std::move(newIb);
                    ibCapIndices = newCap;
                    ibAlloc.growCapacity(newCap);
                    ok = ibAlloc.allocate(8u, ibOff2);
                }
                else
                    ok = false;
            }

            // Lazy bindless unregister -> register cycle
            dev.unregisterBindlessTexture(slotA);
            const uint32_t slotB = dev.registerBindlessTexture(texB.get());
            ok = ok && (slotB > 0u);

            std::vector<uint8_t> px(64u * 64u * 4u, 0u);
            if (ok)
            {
                const Meta m{1.0f, 1.0f, 1.0f, 1.0f, slotB, 0u, 0u, 0u};
                dev.updateBufferRegion(*drawMeta, 0u, &m, sizeof(m));

                rhi::PassDesc pass{};
                pass.color = rt.get();
                pass.clearColor = true;
                pass.clearRgba[3] = 0.0f;
                pass.name = "world-arena-grow";
                dev.beginPass(pass);
                dev.setPipeline(gp);
                dev.setVertexBufferSlot(0, worldVb.get(), vbOff0 * 32u, sizeof(V));
                dev.setVertexBufferSlot(1, chunkIdVb.get(), 0u, 4u);
                dev.setIndexBuffer(*worldIb, true);
                dev.setGraphicsStorageBuffer(0, drawMeta.get());
                dev.drawIndexedInstanced(6u, 1u, ibOff0, 0, 0u);
                dev.endPass();

                ok = dev.readTexture(*rt, 0u, 0u, 64u, 64u, px.data(), 64u * 4u);
                const size_t off = (32u * 64u + 32u) * 4u;
                ok = ok && px[off + 0] <= 2u && px[off + 1] >= 253u && px[off + 2] >= 253u && px[off + 3] >= 253u;
            }

            const size_t off = (32u * 64u + 32u) * 4u;
            std::fprintf(stderr, "[selftest] %s gpu world-arena (%s): vbCap=%u ibCap=%u slotB=%u rgba=(%u,%u,%u,%u)\n",
                         ok ? "ok  " : "FAIL", rhi::backendName(bk), vbCapVerts, ibCapIndices, slotB,
                         px[off + 0], px[off + 1], px[off + 2], px[off + 3]);

            dev.unregisterBindlessTexture(slotB);
            for (uint32_t s = 0u; s < 10u; ++s)
                dev.setBindlessSampler(s, nullptr);
            return ok ? 0 : 1;
        }

        // Task 4 end-to-end shader test: executes real gsShaders(bk).worldArenaVS + worldArenaPS[0][0]
        // through WorldArena 2-stream IA (WorldIn 32B + CHUNK_ID instanceRate), 32-bit IB from buildWorldStripIndices,
        // t8 GpuChunkMeta, t9 GpuWorldConstants, Set 1 bindless texture & samplerSlot, and startInstance = 1.
        int checkWorldArenaBindless(rhi::Device &dev, rhi::Backend bk)
        {
            const render::GsShaders &sh = render::gsShaders(bk);
            if (!sh.worldArenaVS.data || !sh.worldArenaPS[0][0][0].data)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu world-arena-bindless (%s) stage=shaders\n", rhi::backendName(bk));
                return 1;
            }
            struct WorldV
            {
                float x, y, z;
                float u, v, q;
                uint32_t col;
            };
            static_assert(sizeof(WorldV) == 28u);
            uint8_t vbBytes[4u * 32u]{};
            const float xs[4] = {0.0f, 640.0f, 0.0f, 640.0f};
            const float ys[4] = {0.0f, 0.0f, 448.0f, 448.0f};
            for (uint32_t i = 0; i < 4u; ++i)
            {
                const WorldV wv{xs[i], ys[i], 0.5f, 0.5f, 0.5f, 1.0f, 0x80808080u};
                std::memcpy(vbBytes + size_t(i) * 32u, &wv, sizeof(wv));
            }
            std::vector<uint32_t> indices;
            float aabbMin[3]{}, aabbMax[3]{}, sphere[4]{};
            render::buildWorldStripIndices(vbBytes, 4u, indices, nullptr, aabbMin, aabbMax, sphere);

            const uint32_t chunkIds[2] = {0u, 1u};
            const uint8_t texPx[16] = {
                255u, 128u, 64u, 255u, 255u, 128u, 64u, 255u,
                255u, 128u, 64u, 255u, 255u, 128u, 64u, 255u,
            };
            struct DrawCb
            {
                float targetRtFix[4];
                int32_t tmeTfxTccFst[4];
                int32_t linearIipFgeAte[4];
                int32_t atstArefAfailRt[4];
                int32_t texSizeWrap[4];
                int32_t region[4];
                float rtOrigin[4];
                int32_t blendCPremul[4];
                float fogColor[4];
                float filterSize[4];
                float filterDest[4];
                float dstScale[4];
            };
            static_assert(sizeof(DrawCb) == 192u);
            DrawCb dc{};
            dc.targetRtFix[0] = 640.0f;
            dc.targetRtFix[1] = 448.0f;
            dc.targetRtFix[3] = 128.0f;

            auto rt = dev.createTexture({64u, 64u, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "wab rt"});
            auto tex = dev.createTexture({2u, 2u, rhi::Format::RGBA8, rhi::UsageSampled, "wab tex"}, texPx, 8u);
            auto samp = dev.createSampler({rhi::Filter::Nearest, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
            auto vb = dev.createBuffer({sizeof(vbBytes), rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "wab vb"}, vbBytes);
            auto ib = dev.createBuffer({indices.size() * sizeof(uint32_t), rhi::BufferUsage::Index | rhi::BufferUsage::Storage, false, "wab ib"},
                                       indices.data());
            auto idVb = dev.createBuffer({sizeof(chunkIds), rhi::BufferUsage::Vertex, false, "wab ids"}, chunkIds);
            auto cb = dev.createBuffer({sizeof(dc), rhi::BufferUsage::Constant, true, "wab drawcb"}, &dc);
            auto metaBuf = dev.createBuffer(
                {2u * sizeof(render::GpuChunkMeta), rhi::BufferUsage::Storage, false, "wab meta", sizeof(render::GpuChunkMeta)});
            auto constBuf = dev.createBuffer(
                {2u * sizeof(render::GpuWorldConstants), rhi::BufferUsage::Storage, false, "wab const", sizeof(render::GpuWorldConstants)});

            rhi::PipelineDesc pd{};
            pd.vertex = sh.worldArenaVS;
            pd.pixel = sh.worldArenaPS[0][0][0];
            pd.attributes = {
                {"POSITION", 0, rhi::VertexFormat::Float3, 0u, 0u, false},
                {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12u, 0u, false},
                {"COLOR", 0, rhi::VertexFormat::UInt1, 24u, 0u, false},
                {"CHUNK_ID", 0, rhi::VertexFormat::UInt1, 0u, 1u, true},
            };
            pd.stride = 32u;
            pd.instanceStride = 4u;
            pd.topology = rhi::Topology::Triangles;
            pd.depthClip = false;
            pd.bindless = true;
            pd.name = "selftest world arena bindless";
            auto pipe = dev.createPipeline(pd);

            if (!rt || !tex || !samp || !vb || !ib || !idVb || !cb || !metaBuf || !constBuf || !pipe || indices.size() != 6u)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu world-arena-bindless (%s) stage=create\n", rhi::backendName(bk));
                return 1;
            }
            const uint32_t slot = dev.registerBindlessTexture(tex.get());
            dev.setBindlessSampler(0u, samp.get());
            if (slot == 0u)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu world-arena-bindless (%s) stage=slot\n", rhi::backendName(bk));
                dev.setBindlessSampler(0u, nullptr);
                return 1;
            }

            render::GpuChunkMeta metas[2]{};
            metas[1].texSlot = slot;
            metas[1].samplerSlot = 0u;
            metas[1].firstIndex = 0u;
            metas[1].indexCount = static_cast<uint32_t>(indices.size());
            metas[1].baseVertex = 0;
            metas[1].flags = 3u;
            dev.updateBufferRegion(*metaBuf, 0u, metas, sizeof(metas));

            render::GpuWorldConstants consts[2]{};
            // chunkId = 0 is zero-poisoned; chunkId = 1 holds identity GS window / clip / UV / color transform.
            consts[1].nat[0][0] = 1.0f;
            consts[1].nat[1][1] = 1.0f;
            consts[1].nat[2][2] = 1.0f;
            consts[1].nat[3][3] = 1.0f;
            consts[1].nat[4][0] = 1.0f;
            consts[1].nat[5][1] = 1.0f;
            consts[1].nat[6][2] = 1.0f;
            consts[1].nat[7][0] = consts[1].nat[7][1] = consts[1].nat[7][2] = consts[1].nat[7][3] = 1.0f;
            consts[1].nat[9][0] = consts[1].nat[9][1] = consts[1].nat[9][2] = consts[1].nat[9][3] = 255.0f;
            consts[1].nat[11][0] = 1.0f;
            consts[1].nat[12][1] = 1.0f;
            consts[1].nat[13][2] = 1.0f;
            consts[1].nat[14][3] = 1.0f;
            consts[1].nat31[2] = 1.0f;
            consts[1].tmeTfxTccFst[0] = 1; // tme
            consts[1].tmeTfxTccFst[2] = 1; // tcc
            consts[1].tmeTfxTccFst[3] = 1; // fst
            consts[1].linearIipFgeAte[1] = 1; // iip
            consts[1].texSizeWrap[0] = 2;
            consts[1].texSizeWrap[1] = 2;
            consts[1].texSizeWrap[2] = 1; // clamp
            consts[1].texSizeWrap[3] = 1;
            consts[1].texScaleFilter[3] = 128.0f;
            dev.updateBufferRegion(*constBuf, 0u, consts, sizeof(consts));

            rhi::PassDesc pass{};
            pass.color = rt.get();
            pass.clearColor = true;
            pass.name = "world-arena-bindless";
            dev.beginPass(pass);
            dev.setPipeline(*pipe);
            dev.setConstants(0u, *cb);
            dev.setGraphicsStorageBuffer(0u, metaBuf.get());
            dev.setGraphicsStorageBuffer(1u, constBuf.get());
            dev.setVertexBufferSlot(0u, vb.get(), 0u, 32u);
            dev.setVertexBufferSlot(1u, idVb.get(), 0u, 4u);
            dev.setIndexBuffer(*ib, true);
            dev.drawIndexedInstanced(static_cast<uint32_t>(indices.size()), 1u, 0u, 0, 1u);
            dev.endPass();

            std::vector<uint8_t> px(64u * 64u * 4u, 0u);
            const bool readOk = dev.readTexture(*rt, 0u, 0u, 64u, 64u, px.data(), 64u * 4u);
            const size_t off = (32u * 64u + 32u) * 4u;
            const bool ok = readOk && px[off + 0] >= 253u && std::abs(int(px[off + 1]) - 128) <= 2 &&
                            std::abs(int(px[off + 2]) - 64) <= 2 && px[off + 3] >= 253u;
            std::fprintf(stderr, "[selftest] %s gpu world-arena-bindless (%s): rgba=(%u,%u,%u,%u)\n",
                         ok ? "ok  " : "FAIL", rhi::backendName(bk), px[off + 0], px[off + 1], px[off + 2], px[off + 3]);

            dev.unregisterBindlessTexture(slot);
            dev.setBindlessSampler(0u, nullptr);
            return ok ? 0 : 1;
        }

        // Milestone 3 Hi-Z check: clear an odd-sized 15x11 D32F target to far 0.25f, overwrite [0..12, 0..8] to
        // near 0.90f, downsample via cs_hiz_mip0 + cs_hiz_downsample down to 1x1 (mip 3), and verify via SampleLevel
        // that mip 3 conservatively preserves the odd-edge 0.25f minimum (chunk at 0.50f is NOT culled), while
        // overwriting the full 15x11 target to 0.90f raises mip 3 to 0.90f and DOES cull the 0.50f chunk.
        int checkHiZPipeline(rhi::Device &dev, rhi::Backend bk)
        {
            const auto &sh = render::gsShaders(bk);
            if (!sh.hizMip0CS.data || !sh.hizDownsampleCS.data || !sh.gpuCullPass1CS.data || !sh.quadVS.data ||
                !sh.fillDepthPS.data || !sh.worldArenaVS.data || !sh.worldArenaPS[0][0][0].data)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu hiz (%s) stage=shaders\n", rhi::backendName(bk));
                return 1;
            }
            auto csMip0 = dev.createComputePipeline({sh.hizMip0CS, "selftest hiz mip0"});
            auto csDown = dev.createComputePipeline({sh.hizDownsampleCS, "selftest hiz down"});
            auto csTail = sh.hizTailCS.data ? dev.createComputePipeline({sh.hizTailCS, "selftest hiz tail"}) : nullptr;
            auto csCull = dev.createComputePipeline({sh.gpuCullPass1CS, "selftest hiz cull"});

            rhi::PipelineDesc depthFd{};
            depthFd.vertex = sh.quadVS;
            depthFd.pixel = sh.fillDepthPS;
            depthFd.topology = rhi::Topology::TriangleStrip;
            depthFd.depth.test = true;
            depthFd.depth.write = true;
            depthFd.depth.func = rhi::Compare::Always;
            depthFd.blend.writeMask = 0u;
            depthFd.name = "selftest hiz fill depth";
            auto pDepthFill = dev.createPipeline(depthFd);

            rhi::PipelineDesc arenaPd{};
            arenaPd.vertex = sh.worldArenaVS;
            arenaPd.pixel = sh.worldArenaPS[0][0][0];
            arenaPd.attributes = {
                {"POSITION", 0, rhi::VertexFormat::Float3, 0, 0, false},
                {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12, 0, false},
                {"COLOR", 0, rhi::VertexFormat::UInt1, 24, 0, false},
                {"CHUNK_ID", 0, rhi::VertexFormat::UInt1, 0, 1, true},
            };
            arenaPd.stride = 32;
            arenaPd.instanceStride = 4;
            arenaPd.topology = rhi::Topology::Triangles;
            arenaPd.depthClip = false;
            arenaPd.bindless = true;
            arenaPd.name = "selftest hiz probe";
            auto pArena = dev.createPipeline(arenaPd);

            constexpr uint32_t W = 15u, H = 11u;
            const uint32_t hizMips = render::calcMipLevels(W, H);
            auto depthTex = dev.createTexture({W, H, rhi::Format::D32F, rhi::UsageDepth | rhi::UsageSampled, "st hiz depth", 1, 1});
            auto hizTex = dev.createTexture({W, H, rhi::Format::R32F, rhi::UsageSampled | rhi::UsageStorage, "st hiz r32f", 1, hizMips});
            auto probeRt = dev.createTexture({W, H, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "st hiz out", 1, 1});
            if (!csMip0 || !csDown || !csCull || !pDepthFill || !pArena || !depthTex || !hizTex || !probeRt ||
                hizTex->desc().mipLevels < 4u)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu hiz (%s) stage=create mips=%u\n", rhi::backendName(bk),
                             hizTex ? hizTex->desc().mipLevels : 0u);
                return 1;
            }

            struct QuadConsts { float rect[4], uvRect[4], color[4], params[4]; };
            struct ArenaV { float x, y, z, u, v, q; uint32_t col, pad; };
            auto quadCb = dev.createBuffer({sizeof(QuadConsts), rhi::BufferUsage::Constant, true, "st hiz qcb"});
            auto hizCb = dev.createBuffer({sizeof(render::GpuHiZParams), rhi::BufferUsage::Constant, true, "st hiz cb"});
            auto cullCb = dev.createBuffer({sizeof(render::GpuCullParams), rhi::BufferUsage::Constant, true, "st hiz ccb"});
            auto drawCb = dev.createBuffer({384u, rhi::BufferUsage::Constant, true, "st hiz dcb"});
            const ArenaV verts[4] = {
                {0.0f, 0.0f, 0.5f, 0, 0, 1, 0x8000FF00u, 0},
                {15.0f, 0.0f, 0.5f, 0, 0, 1, 0x8000FF00u, 0},
                {0.0f, 11.0f, 0.5f, 0, 0, 1, 0x8000FF00u, 0},
                {15.0f, 11.0f, 0.5f, 0, 0, 1, 0x8000FF00u, 0},
            };
            const uint32_t idx[6] = {0u, 1u, 2u, 2u, 1u, 3u};
            auto vb = dev.createBuffer({sizeof(verts), rhi::BufferUsage::Vertex, false, "st hiz vb"}, verts);
            auto ib = dev.createBuffer({sizeof(idx), rhi::BufferUsage::Index, false, "st hiz ib"}, idx);

            render::GpuChunkMeta meta{};
            meta.aabbMin[0] = 0.0f; meta.aabbMin[1] = 0.0f; meta.aabbMin[2] = 0.5f;
            meta.aabbMax[0] = 15.0f; meta.aabbMax[1] = 11.0f; meta.aabbMax[2] = 0.5f;
            meta.indexCount = 6u;
            render::GpuWorldConstants wc{};
            wc.nat[0][0] = 1.0f; wc.nat[1][1] = 1.0f; wc.nat[2][2] = 1.0f; wc.nat[3][3] = 1.0f;
            wc.nat[7][0] = wc.nat[7][1] = wc.nat[7][2] = wc.nat[7][3] = 1.0f;
            wc.nat[9][0] = wc.nat[9][1] = wc.nat[9][2] = wc.nat[9][3] = 255.0f;
            wc.nat[14][3] = 1.0f;
            wc.nat31[2] = 1.0f;
            wc.blendCPremul[0] = 1;
            render::GpuCullCandidate cand{0u, 0u, 0u, 0u};
            const uint32_t zeroUint = 0u;
            auto metaBuf = dev.createBuffer({sizeof(meta), rhi::BufferUsage::Storage, false, "st hiz meta", sizeof(meta)}, &meta);
            auto constBuf = dev.createBuffer({sizeof(wc), rhi::BufferUsage::Storage, false, "st hiz consts", sizeof(wc)}, &wc);
            auto candBuf = dev.createBuffer({sizeof(cand), rhi::BufferUsage::Storage, false, "st hiz cands", sizeof(cand)}, &cand);
            auto roDummy = dev.createBuffer({64u, rhi::BufferUsage::Storage, false, "st hiz rodummy", 4u});
            auto argsBuf = dev.createBuffer({sizeof(render::GpuDrawIndexedArgs), rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false, "st hiz args", sizeof(render::GpuDrawIndexedArgs)});
            auto cntBuf = dev.createBuffer({64u, rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false, "st hiz cnt", 4u});
            auto visIdsBuf = dev.createBuffer({16u, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "st hiz vids", 4u});
            auto rwDummy = dev.createBuffer({64u, rhi::BufferUsage::Storage, false, "st hiz rwdummy", 4u});

            float drawBufData[96]{};
            drawBufData[0] = float(W); drawBufData[1] = float(H);
            dev.updateBuffer(*drawCb, drawBufData, sizeof(drawBufData));

            auto runCase = [&](float fillRight, float fillBottom, bool expectVisible) -> bool {
                rhi::PassDesc dp{};
                dp.color = probeRt.get();
                dp.depth = depthTex.get();
                dp.clearColor = true;
                dp.clearDepth = true;
                dp.clearDepthValue = 0.25f;
                dp.name = "st hiz depth setup";
                dev.beginPass(dp);
                QuadConsts qc{{-1.0f, 1.0f, fillRight, fillBottom}, {0, 0, 1, 1}, {0, 0, 0, 0}, {0.9f, 0, 0, 0}};
                dev.updateBuffer(*quadCb, &qc, sizeof(qc));
                dev.setPipeline(*pDepthFill);
                dev.setConstants(0u, *quadCb);
                dev.draw(4u, 0u);
                dev.endPass();

                // Build Hi-Z chain (mip 0 .. maxMip)
                dev.setStorageTexture(1u, nullptr, 0u, true);
                dev.setStorageTexture(0u, depthTex.get(), ~0u, true);
                dev.setStorageTexture(0u, hizTex.get(), 0u, false);
                render::GpuHiZParams hp{W, H, W, H};
                dev.updateBuffer(*hizCb, &hp, sizeof(hp));
                dev.setComputePipeline(csMip0.get());
                dev.setComputeConstants(0u, hizCb.get());
                dev.dispatch((W + 7u) / 8u, (H + 7u) / 8u, 1u);
                dev.uavBarrier(nullptr, hizTex.get());

                uint32_t mw = W, mh = H;
                const uint32_t mips = hizTex->desc().mipLevels;
                for (uint32_t m = 0u; m + 1u < mips; ++m)
                {
                    const uint32_t nw = std::max(1u, mw >> 1u);
                    const uint32_t nh = std::max(1u, mh >> 1u);
                    render::GpuHiZParams dp2{mw, mh, nw, nh};
                    dev.updateBuffer(*hizCb, &dp2, sizeof(dp2));
                    dev.setStorageTexture(0u, hizTex.get(), m, true);
                    dev.setStorageTexture(0u, hizTex.get(), m + 1u, false);
                    dev.setComputePipeline(csDown.get());
                    dev.setComputeConstants(0u, hizCb.get());
                    dev.dispatch((nw + 7u) / 8u, (nh + 7u) / 8u, 1u);
                    dev.uavBarrier(nullptr, hizTex.get());
                    mw = nw;
                    mh = nh;
                }

                // Clear compute RW slots before binding hizTex full SRV & cull buffers
                dev.setStorageTexture(0u, nullptr, 0u, false);
                dev.updateBufferRegion(*cntBuf, 0u, &zeroUint, sizeof(zeroUint));
                render::GpuCullParams cp{};
                cp.screenParams[0] = float(W); cp.screenParams[1] = float(H);
                cp.hizDims[0] = float(W); cp.hizDims[1] = float(H);
                cp.hizDims[2] = float(mips - 1u); cp.hizDims[3] = 1e-4f;
                cp.counts[0] = 1u; cp.counts[1] = 1u; cp.counts[2] = 1u | 8u; cp.counts[3] = 1u; // singlePassHiZ=1
                dev.updateBuffer(*cullCb, &cp, sizeof(cp));
                dev.setComputePipeline(csCull.get());
                dev.setComputeConstants(0u, cullCb.get());
                dev.setStorageTexture(0u, hizTex.get(), ~0u, true);
                dev.setStorageBuffer(0u, metaBuf.get(), true);
                dev.setStorageBuffer(1u, constBuf.get(), true);
                dev.setStorageBuffer(2u, candBuf.get(), true);
                dev.setStorageBuffer(3u, roDummy.get(), true);
                dev.setStorageBuffer(0u, argsBuf.get(), false);
                dev.setStorageBuffer(1u, cntBuf.get(), false);
                dev.setStorageBuffer(2u, visIdsBuf.get(), false);
                dev.setStorageBuffer(3u, rwDummy.get(), false);
                dev.dispatch(1u, 1u, 1u);
                dev.uavBarrier(argsBuf.get());
                dev.uavBarrier(cntBuf.get());
                dev.uavBarrier(visIdsBuf.get());

                rhi::PassDesc drawPass{};
                drawPass.color = probeRt.get();
                drawPass.clearColor = true;
                drawPass.name = "st hiz draw";
                dev.beginPass(drawPass);
                dev.setPipeline(*pArena);
                dev.setConstants(0u, *drawCb);
                dev.setGraphicsStorageBuffer(0u, metaBuf.get());
                dev.setGraphicsStorageBuffer(1u, constBuf.get());
                dev.setVertexBufferSlot(0u, vb.get(), 0u, 32u);
                dev.setVertexBufferSlot(1u, visIdsBuf.get(), 0u, 4u);
                dev.setIndexBuffer(*ib, true);
                dev.drawIndexedIndirectCount(*argsBuf, 0u, *cntBuf, 0u, 1u, sizeof(render::GpuDrawIndexedArgs));
                dev.endPass();

                std::vector<uint8_t> px(W * H * 4u, 0u);
                if (!dev.readTexture(*probeRt, 0u, 0u, W, H, px.data(), W * 4u))
                    return false;
                const size_t mid = ((H / 2u) * W + (W / 2u)) * 4u;
                return expectVisible ? (px[mid + 1] > 200u) : (px[mid + 1] < 10u);
            };

            const bool oddEdgeOk = runCase(13.0f / 15.0f * 2.0f - 1.0f, 1.0f - 9.0f / 11.0f * 2.0f, true);
            const bool fullCovOk = runCase(1.0f, -1.0f, false);
            bool oddShiftOk = false;
            {
                // Verify cs_hiz_tail (30x22 -> 15x11 -> 7x5 -> 3x2 -> 1x1, rem=4) + integer Load vs floor-mip UV drift:
                // With [0..24] occluded (0.90) and [24..30] clear (0.25), mip 2 width is 7 where texels 0..5 cover [0..23]
                // (80%) and texel 6 covers [24..29]. A 1.55x4 box at x=[24.05..25.60] (uv [0.802..0.853]) maps to mip 2
                // where normalized UV sampling (< 6/7 = 0.857) wrongly reads texel 5 and culls it.
                constexpr uint32_t TW = 30u, TH = 22u;
                const uint32_t tmips = render::calcMipLevels(TW, TH);
                auto tDepth = dev.createTexture({TW, TH, rhi::Format::D32F, rhi::UsageDepth | rhi::UsageSampled, "st hizt depth", 1, 1});
                auto tHiz = dev.createTexture({TW, TH, rhi::Format::R32F, rhi::UsageSampled | rhi::UsageStorage, "st hizt r32f", 1, tmips});
                auto tRt = dev.createTexture({TW, TH, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "st hizt out", 1, 1});
                const ArenaV tVerts[4] = {
                    {24.05f, 8.0f, 0.5f, 0, 0, 1, 0x8000FF00u, 0},
                    {25.60f, 8.0f, 0.5f, 0, 0, 1, 0x8000FF00u, 0},
                    {24.05f, 12.0f, 0.5f, 0, 0, 1, 0x8000FF00u, 0},
                    {25.60f, 12.0f, 0.5f, 0, 0, 1, 0x8000FF00u, 0},
                };
                auto tVb = dev.createBuffer({sizeof(tVerts), rhi::BufferUsage::Vertex, false, "st hizt vb"}, tVerts);
                render::GpuChunkMeta tMeta{};
                tMeta.aabbMin[0] = 24.05f; tMeta.aabbMin[1] = 8.0f; tMeta.aabbMin[2] = 0.5f;
                tMeta.aabbMax[0] = 25.60f; tMeta.aabbMax[1] = 12.0f; tMeta.aabbMax[2] = 0.5f;
                tMeta.indexCount = 6u;
                auto tMetaBuf = dev.createBuffer({sizeof(tMeta), rhi::BufferUsage::Storage, false, "st hizt meta", sizeof(tMeta)}, &tMeta);
                if (tDepth && tHiz && tRt && tVb && tMetaBuf && tmips == 5u)
                {
                    rhi::PassDesc dp{};
                    dp.color = tRt.get(); dp.depth = tDepth.get();
                    dp.clearColor = true; dp.clearDepth = true; dp.clearDepthValue = 0.25f;
                    dp.name = "st hizt depth";
                    dev.beginPass(dp);
                    QuadConsts qc{{-1.0f, 1.0f, 24.0f / float(TW) * 2.0f - 1.0f, -1.0f}, {0, 0, 1, 1}, {0, 0, 0, 0}, {0.9f, 0, 0, 0}};
                    dev.updateBuffer(*quadCb, &qc, sizeof(qc));
                    dev.setPipeline(*pDepthFill);
                    dev.setConstants(0u, *quadCb);
                    dev.draw(4u, 0u);
                    dev.endPass();

                    dev.setStorageTexture(1u, nullptr, 0u, true);
                    dev.setStorageTexture(0u, tDepth.get(), ~0u, true);
                    dev.setStorageTexture(0u, tHiz.get(), 0u, false);
                    render::GpuHiZParams thp0{TW, TH, TW, TH};
                    dev.updateBuffer(*hizCb, &thp0, sizeof(thp0));
                    dev.setComputePipeline(csMip0.get());
                    dev.setComputeConstants(0u, hizCb.get());
                    dev.dispatch((TW + 7u) / 8u, (TH + 7u) / 8u, 1u);
                    dev.uavBarrier(nullptr, tHiz.get());

                    uint32_t mw = TW, mh = TH;
                    for (uint32_t m = 0u; m + 1u < tmips; ++m)
                    {
                        const uint32_t rem = tmips - 1u - m;
                        if (csTail && mw <= 31u && mh <= 31u && rem >= 2u && rem <= 4u)
                        {
                            render::GpuHiZParams thpTail{mw, mh, rem, 0u};
                            dev.updateBuffer(*hizCb, &thpTail, sizeof(thpTail));
                            dev.setStorageTexture(0u, tHiz.get(), m, true);
                            for (uint32_t k = 0u; k < 4u; ++k)
                                dev.setStorageTexture(k, k < rem ? tHiz.get() : nullptr, k < rem ? m + 1u + k : 0u, false);
                            dev.setComputePipeline(csTail.get());
                            dev.setComputeConstants(0u, hizCb.get());
                            dev.dispatch(1u, 1u, 1u);
                            dev.uavBarrier(nullptr, tHiz.get());
                            break;
                        }
                        const uint32_t nw = std::max(1u, mw >> 1u), nh = std::max(1u, mh >> 1u);
                        render::GpuHiZParams dhp{mw, mh, nw, nh};
                        dev.updateBuffer(*hizCb, &dhp, sizeof(dhp));
                        dev.setStorageTexture(0u, tHiz.get(), m, true);
                        dev.setStorageTexture(0u, tHiz.get(), m + 1u, false);
                        dev.setComputePipeline(csDown.get());
                        dev.setComputeConstants(0u, hizCb.get());
                        dev.dispatch((nw + 7u) / 8u, (nh + 7u) / 8u, 1u);
                        dev.uavBarrier(nullptr, tHiz.get());
                        mw = nw; mh = nh;
                    }
                    for (uint32_t k = 0u; k < 4u; ++k)
                        dev.setStorageTexture(k, nullptr, 0u, false);

                    dev.updateBufferRegion(*cntBuf, 0u, &zeroUint, sizeof(zeroUint));
                    render::GpuCullParams cp{};
                    cp.screenParams[0] = float(TW); cp.screenParams[1] = float(TH);
                    cp.hizDims[0] = float(TW); cp.hizDims[1] = float(TH);
                    cp.hizDims[2] = float(tmips - 1u); cp.hizDims[3] = 1e-4f;
                    cp.counts[0] = 1u; cp.counts[1] = 1u; cp.counts[2] = 1u | 8u; cp.counts[3] = 1u;
                    dev.updateBuffer(*cullCb, &cp, sizeof(cp));
                    dev.setComputePipeline(csCull.get());
                    dev.setComputeConstants(0u, cullCb.get());
                    dev.setStorageTexture(0u, tHiz.get(), ~0u, true);
                    dev.setStorageBuffer(0u, tMetaBuf.get(), true);
                    dev.setStorageBuffer(1u, constBuf.get(), true);
                    dev.setStorageBuffer(2u, candBuf.get(), true);
                    dev.setStorageBuffer(3u, roDummy.get(), true);
                    dev.setStorageBuffer(0u, argsBuf.get(), false);
                    dev.setStorageBuffer(1u, cntBuf.get(), false);
                    dev.setStorageBuffer(2u, visIdsBuf.get(), false);
                    dev.setStorageBuffer(3u, rwDummy.get(), false);
                    dev.dispatch(1u, 1u, 1u);
                    dev.uavBarrier(argsBuf.get());
                    dev.uavBarrier(cntBuf.get());
                    dev.uavBarrier(visIdsBuf.get());

                    float tDrawData[96]{};
                    tDrawData[0] = float(TW); tDrawData[1] = float(TH);
                    dev.updateBuffer(*drawCb, tDrawData, sizeof(tDrawData));
                    rhi::PassDesc drawPass{};
                    drawPass.color = tRt.get(); drawPass.clearColor = true; drawPass.name = "st hizt draw";
                    dev.beginPass(drawPass);
                    dev.setPipeline(*pArena);
                    dev.setConstants(0u, *drawCb);
                    dev.setGraphicsStorageBuffer(0u, tMetaBuf.get());
                    dev.setGraphicsStorageBuffer(1u, constBuf.get());
                    dev.setVertexBufferSlot(0u, tVb.get(), 0u, 32u);
                    dev.setVertexBufferSlot(1u, visIdsBuf.get(), 0u, 4u);
                    dev.setIndexBuffer(*ib, true);
                    dev.drawIndexedIndirectCount(*argsBuf, 0u, *cntBuf, 0u, 1u, sizeof(render::GpuDrawIndexedArgs));
                    dev.endPass();

                    std::vector<uint8_t> tpx(TW * TH * 4u, 0u);
                    if (dev.readTexture(*tRt, 0u, 0u, TW, TH, tpx.data(), TW * 4u))
                        oddShiftOk = tpx[(10u * TW + 24u) * 4u + 1u] > 200u;
                }
            }
            const bool ok = oddEdgeOk && fullCovOk && oddShiftOk;
            std::fprintf(stderr, "[selftest] %s gpu hiz (%s): oddEdge=%d fullCov=%d oddShift=%d\n", ok ? "ok  " : "FAIL",
                         rhi::backendName(bk), int(oddEdgeOk), int(fullCovOk), int(oddShiftOk));
            return ok ? 0 : 1;
        }

        // Milestone 3 Two-Pass GPU Cull check: Pass 1 draws occluder + near-plane straddling chunk while rejecting
        // off-frustum chunk; Hi-Z captures occluder (0.8); Pass 2 culls behind-wall chunk (0.2) and recovers
        // newly-disoccluded chunk (0.5) in the same frame; cs_update_vis persists visibility into Frame 1 Pass 1.
        int checkGpuCullPipeline(rhi::Device &dev, rhi::Backend bk)
        {
            const auto &sh = render::gsShaders(bk);
            if (!sh.hizMip0CS.data || !sh.hizDownsampleCS.data || !sh.gpuCullPass1CS.data || !sh.gpuCullPass2CS.data ||
                !sh.gpuUpdateVisCS.data || !sh.worldArenaVS.data || !sh.worldArenaPS[0][0][0].data)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu cull (%s) stage=shaders\n", rhi::backendName(bk));
                return 1;
            }
            auto csMip0 = dev.createComputePipeline({sh.hizMip0CS, "st cull mip0"});
            auto csDown = dev.createComputePipeline({sh.hizDownsampleCS, "st cull down"});
            auto csP1 = dev.createComputePipeline({sh.gpuCullPass1CS, "st cull p1"});
            auto csP2 = dev.createComputePipeline({sh.gpuCullPass2CS, "st cull p2"});
            auto csUpd = dev.createComputePipeline({sh.gpuUpdateVisCS, "st cull upd"});

            rhi::PipelineDesc arenaPd{};
            arenaPd.vertex = sh.worldArenaVS;
            arenaPd.pixel = sh.worldArenaPS[0][0][0];
            arenaPd.attributes = {
                {"POSITION", 0, rhi::VertexFormat::Float3, 0, 0, false},
                {"TEXCOORD", 0, rhi::VertexFormat::Float3, 12, 0, false},
                {"COLOR", 0, rhi::VertexFormat::UInt1, 24, 0, false},
                {"CHUNK_ID", 0, rhi::VertexFormat::UInt1, 0, 1, true},
            };
            arenaPd.stride = 32;
            arenaPd.instanceStride = 4;
            arenaPd.topology = rhi::Topology::Triangles;
            arenaPd.depth.test = true;
            arenaPd.depth.write = true;
            arenaPd.depth.func = rhi::Compare::GreaterEqual;
            arenaPd.depthClip = false;
            arenaPd.bindless = true;
            arenaPd.name = "st cull arena";
            auto pArena = dev.createPipeline(arenaPd);

            arenaPd.depth.test = false;
            arenaPd.depth.write = false;
            arenaPd.name = "st cull arena no-depth";
            auto pArenaNoDepth = dev.createPipeline(arenaPd);

            constexpr uint32_t W = 64u, H = 64u;
            const uint32_t hizMips = render::calcMipLevels(W, H);
            auto colorRt0 = dev.createTexture({W, H, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "st cull rt0", 1, 1});
            auto colorRt1 = dev.createTexture({W, H, rhi::Format::RGBA8, rhi::UsageRenderTarget | rhi::UsageSampled, "st cull rt1", 1, 1});
            auto depthTex = dev.createTexture({W, H, rhi::Format::D32F, rhi::UsageDepth | rhi::UsageSampled, "st cull depth", 1, 1});
            auto hizTex = dev.createTexture({W, H, rhi::Format::R32F, rhi::UsageSampled | rhi::UsageStorage, "st cull hiz", 1, hizMips});
            if (!csMip0 || !csDown || !csP1 || !csP2 || !csUpd || !pArena || !pArenaNoDepth || !colorRt0 || !colorRt1 ||
                !depthTex || !hizTex)
            {
                std::fprintf(stderr, "[selftest] FAIL gpu cull (%s) stage=create\n", rhi::backendName(bk));
                return 1;
            }

            struct ArenaV { float x, y, z, u, v, q; uint32_t col, pad; };
            std::vector<ArenaV> allVerts;
            std::vector<uint32_t> allIdx;
            render::GpuChunkMeta metas[5]{};
            render::GpuWorldConstants consts[5]{};
            auto addChunk = [&](uint32_t ci, float x0, float y0, float x1, float y1, float z, uint32_t abgr128,
                                float clipZRowX, float clipZW) {
                const uint32_t baseV = static_cast<uint32_t>(allVerts.size());
                const uint32_t firstI = static_cast<uint32_t>(allIdx.size());
                allVerts.push_back({x0, y0, z, 0, 0, 1, abgr128, 0});
                allVerts.push_back({x1, y0, z, 0, 0, 1, abgr128, 0});
                allVerts.push_back({x0, y1, z, 0, 0, 1, abgr128, 0});
                allVerts.push_back({x1, y1, z, 0, 0, 1, abgr128, 0});
                const uint32_t quadIdx[6] = {0u, 1u, 2u, 2u, 1u, 3u};
                allIdx.insert(allIdx.end(), quadIdx, quadIdx + 6);
                metas[ci].aabbMin[0] = x0; metas[ci].aabbMin[1] = y0; metas[ci].aabbMin[2] = z;
                metas[ci].aabbMax[0] = x1; metas[ci].aabbMax[1] = y1; metas[ci].aabbMax[2] = z;
                metas[ci].firstIndex = firstI;
                metas[ci].indexCount = 6u;
                metas[ci].baseVertex = static_cast<int32_t>(baseV);
                consts[ci].nat[0][0] = 1.0f; consts[ci].nat[1][1] = 1.0f; consts[ci].nat[2][2] = 1.0f; consts[ci].nat[3][3] = 1.0f;
                consts[ci].nat[7][0] = consts[ci].nat[7][1] = consts[ci].nat[7][2] = consts[ci].nat[7][3] = 1.0f;
                consts[ci].nat[9][0] = consts[ci].nat[9][1] = consts[ci].nat[9][2] = consts[ci].nat[9][3] = 255.0f;
                consts[ci].nat[11][2] = clipZRowX;
                consts[ci].nat[14][2] = clipZW;
                consts[ci].nat[14][3] = 1.0f;
                consts[ci].nat31[2] = 1.0f;
                consts[ci].blendCPremul[0] = 1;
            };
            addChunk(0u, 8.0f, 8.0f, 56.0f, 56.0f, 0.8f, 0x8000FF00u, 0.0f, 0.0f);   // Green occluder
            addChunk(1u, 18.0f, 18.0f, 30.0f, 30.0f, 0.2f, 0x800000FFu, 0.0f, 0.0f); // Red occluded (12x12 -> mip4 inside [8..56])
            addChunk(2u, 2.0f, 2.0f, 6.0f, 6.0f, 0.5f, 0x80FF0000u, 0.0f, 0.0f);     // Blue disoccluded
            addChunk(3u, 80.0f, 80.0f, 90.0f, 90.0f, 0.5f, 0x80FF00FFu, 0.0f, 0.0f); // Off-screen frustum culled
            addChunk(4u, 58.0f, 2.0f, 62.0f, 6.0f, 0.6f, 0x8000FFFFu, 0.25f, -16.0f); // Near-plane straddling yellow (x=60..62 passes clip)

            const render::GpuCullCandidate cands[5] = {
                {0u, 0u, 0u, 0u}, {1u, 1u, 0u, 0u}, {2u, 2u, 0u, 0u}, {3u, 3u, 0u, 0u}, {4u, 4u, 0u, 0u}
            };
            const uint32_t initVis[8] = {1u, 0u, 0u, 1u, 0u, 0u, 0u, 0u};

            auto vb = dev.createBuffer({allVerts.size() * sizeof(ArenaV), rhi::BufferUsage::Vertex, false, "st cull vb"}, allVerts.data());
            auto ib = dev.createBuffer({allIdx.size() * sizeof(uint32_t), rhi::BufferUsage::Index, false, "st cull ib"}, allIdx.data());
            auto metaBuf = dev.createBuffer({sizeof(metas), rhi::BufferUsage::Storage, false, "st cull meta", sizeof(render::GpuChunkMeta)}, metas);
            auto constBuf = dev.createBuffer({sizeof(consts), rhi::BufferUsage::Storage, false, "st cull consts", sizeof(render::GpuWorldConstants)}, consts);
            auto candBuf = dev.createBuffer({sizeof(cands), rhi::BufferUsage::Storage, false, "st cull cands", sizeof(render::GpuCullCandidate)}, cands);
            auto visBuf = dev.createBuffer({sizeof(initVis), rhi::BufferUsage::Storage, false, "st cull vis", 4u}, initVis);
            auto retryBuf = dev.createBuffer({64u, rhi::BufferUsage::Storage, false, "st cull retry", 4u});
            auto argsBuf = dev.createBuffer({16u * sizeof(render::GpuDrawIndexedArgs), rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false, "st cull args", sizeof(render::GpuDrawIndexedArgs)});
            auto cntBuf = dev.createBuffer({64u, rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect, false, "st cull cnt", 4u});
            auto visIdsBuf = dev.createBuffer({64u, rhi::BufferUsage::Vertex | rhi::BufferUsage::Storage, false, "st cull vids", 4u});
            auto drawCb = dev.createBuffer({384u, rhi::BufferUsage::Constant, true, "st cull dcb"});
            auto cullCb = dev.createBuffer({sizeof(render::GpuCullParams), rhi::BufferUsage::Constant, true, "st cull ccb"});
            auto hizCb = dev.createBuffer({sizeof(render::GpuHiZParams), rhi::BufferUsage::Constant, true, "st cull hcb"});

            float drawBufData[96]{};
            drawBufData[0] = float(W); drawBufData[1] = float(H);
            dev.updateBuffer(*drawCb, drawBufData, sizeof(drawBufData));

            const uint32_t zeroCnt[2] = {0u, 0u};
            const uint32_t zeroOne = 0u;
            dev.updateBufferRegion(*cntBuf, 0u, zeroCnt, sizeof(zeroCnt));
            dev.updateBufferRegion(*retryBuf, 0u, &zeroOne, sizeof(zeroOne));

            render::GpuCullParams cp{};
            cp.screenParams[0] = float(W); cp.screenParams[1] = float(H);
            cp.hizDims[0] = float(W); cp.hizDims[1] = float(H);
            cp.hizDims[2] = float(hizTex->desc().mipLevels - 1u); cp.hizDims[3] = 1e-4f;
            cp.counts[0] = 5u; cp.counts[1] = 15u; cp.counts[2] = 1u; cp.counts[3] = 1u; // enableHiZ=1
            dev.updateBuffer(*cullCb, &cp, sizeof(cp));

            dev.setComputePipeline(csP1.get());
            dev.setComputeConstants(0u, cullCb.get());
            dev.setStorageTexture(0u, nullptr, 0u, true);
            dev.setStorageTexture(0u, nullptr, 0u, false);
            dev.setStorageBuffer(0u, metaBuf.get(), true);
            dev.setStorageBuffer(1u, constBuf.get(), true);
            dev.setStorageBuffer(2u, candBuf.get(), true);
            dev.setStorageBuffer(3u, visBuf.get(), true);
            dev.setStorageBuffer(0u, argsBuf.get(), false);
            dev.setStorageBuffer(1u, cntBuf.get(), false);
            dev.setStorageBuffer(2u, visIdsBuf.get(), false);
            dev.setStorageBuffer(3u, retryBuf.get(), false);
            dev.dispatch(1u, 1u, 1u);
            dev.uavBarrier(argsBuf.get());
            dev.uavBarrier(cntBuf.get());
            dev.uavBarrier(visIdsBuf.get());
            dev.uavBarrier(retryBuf.get());

            auto bindArenaPass = [&](rhi::Texture &rt, rhi::Pipeline &pipe, bool clr) {
                rhi::PassDesc p{};
                p.color = &rt;
                p.depth = depthTex.get();
                p.clearColor = clr;
                p.clearDepth = clr;
                p.clearDepthValue = 0.0f;
                p.name = clr ? "st cull p1" : "st cull p2";
                dev.beginPass(p);
                dev.setPipeline(pipe);
                dev.setConstants(0u, *drawCb);
                dev.setGraphicsStorageBuffer(0u, metaBuf.get());
                dev.setGraphicsStorageBuffer(1u, constBuf.get());
                dev.setVertexBufferSlot(0u, vb.get(), 0u, 32u);
                dev.setVertexBufferSlot(1u, visIdsBuf.get(), 0u, 4u);
                dev.setIndexBuffer(*ib, true);
            };

            bindArenaPass(*colorRt0, *pArena, true);
            dev.drawIndexedIndirectCount(*argsBuf, 0u, *cntBuf, 0u, 5u, sizeof(render::GpuDrawIndexedArgs));
            dev.endPass();

            // Build Frame 0 Hi-Z pyramid
            dev.setStorageBuffer(3u, nullptr, true);
            dev.setStorageBuffer(3u, nullptr, false);
            dev.setStorageTexture(0u, depthTex.get(), ~0u, true);
            dev.setStorageTexture(0u, hizTex.get(), 0u, false);
            render::GpuHiZParams hp{W, H, W, H};
            dev.updateBuffer(*hizCb, &hp, sizeof(hp));
            dev.setComputePipeline(csMip0.get());
            dev.setComputeConstants(0u, hizCb.get());
            dev.dispatch(W / 8u, H / 8u, 1u);
            dev.uavBarrier(nullptr, hizTex.get());
            uint32_t mw = W, mh = H;
            for (uint32_t m = 0u; m + 1u < hizTex->desc().mipLevels; ++m)
            {
                const uint32_t nw = std::max(1u, mw >> 1u), nh = std::max(1u, mh >> 1u);
                render::GpuHiZParams dhp{mw, mh, nw, nh};
                dev.updateBuffer(*hizCb, &dhp, sizeof(dhp));
                dev.setStorageTexture(0u, hizTex.get(), m, true);
                dev.setStorageTexture(0u, hizTex.get(), m + 1u, false);
                dev.setComputePipeline(csDown.get());
                dev.setComputeConstants(0u, hizCb.get());
                dev.dispatch(std::max(1u, (nw + 7u) / 8u), std::max(1u, (nh + 7u) / 8u), 1u);
                dev.uavBarrier(nullptr, hizTex.get());
                mw = nw; mh = nh;
            }
            dev.setStorageTexture(0u, nullptr, 0u, false);

            // Pass 2 disocclusion re-test writing into bucket offset 5 (resetting count buffer first).
            // Use pArenaNoDepth so if Hi-Z failed to cull Red, Red overwrites Green at (24, 24).
            dev.updateBufferRegion(*cntBuf, 0u, zeroCnt, sizeof(zeroCnt));
            cp.bucketArgBase[0] = 5u;
            dev.updateBuffer(*cullCb, &cp, sizeof(cp));
            dev.setComputePipeline(csP2.get());
            dev.setComputeConstants(0u, cullCb.get());
            dev.setStorageTexture(0u, hizTex.get(), ~0u, true);
            dev.setStorageBuffer(0u, metaBuf.get(), true);
            dev.setStorageBuffer(1u, constBuf.get(), true);
            dev.setStorageBuffer(2u, candBuf.get(), true);
            dev.setStorageBuffer(3u, retryBuf.get(), true);
            dev.setStorageBuffer(0u, argsBuf.get(), false);
            dev.setStorageBuffer(1u, cntBuf.get(), false);
            dev.setStorageBuffer(2u, visIdsBuf.get(), false);
            dev.setStorageBuffer(3u, visBuf.get(), false);
            dev.dispatch(1u, 1u, 1u);
            dev.uavBarrier(argsBuf.get());
            dev.uavBarrier(cntBuf.get());
            dev.uavBarrier(visIdsBuf.get());
            dev.uavBarrier(visBuf.get());

            bindArenaPass(*colorRt0, *pArenaNoDepth, false);
            dev.drawIndexedIndirectCount(*argsBuf, 5u * sizeof(render::GpuDrawIndexedArgs), *cntBuf, 0u, 5u,
                                         sizeof(render::GpuDrawIndexedArgs));
            dev.endPass();

            // Update vis history + verify Frame 1 Pass 1 auto-promotes Blue (Chunk 2) cleanly without Pass 2!
            dev.setComputePipeline(csUpd.get());
            dev.setComputeConstants(0u, cullCb.get());
            dev.setStorageBuffer(3u, visBuf.get(), false);
            dev.dispatch(1u, 1u, 1u);
            dev.uavBarrier(visBuf.get());

            dev.setStorageBuffer(3u, nullptr, false);
            dev.setStorageTexture(0u, nullptr, 0u, true);
            dev.updateBufferRegion(*cntBuf, 0u, zeroCnt, sizeof(zeroCnt));
            dev.updateBufferRegion(*retryBuf, 0u, &zeroOne, sizeof(zeroOne));
            cp.bucketArgBase[0] = 0u;
            dev.updateBuffer(*cullCb, &cp, sizeof(cp));
            dev.setComputePipeline(csP1.get());
            dev.setComputeConstants(0u, cullCb.get());
            dev.setStorageBuffer(3u, visBuf.get(), true);
            dev.setStorageBuffer(3u, retryBuf.get(), false);
            dev.dispatch(1u, 1u, 1u);
            dev.uavBarrier(argsBuf.get());
            dev.uavBarrier(cntBuf.get());
            dev.uavBarrier(visIdsBuf.get());

            bindArenaPass(*colorRt1, *pArena, true);
            dev.drawIndexedIndirectCount(*argsBuf, 0u, *cntBuf, 0u, 5u, sizeof(render::GpuDrawIndexedArgs));
            dev.endPass();

            std::vector<uint8_t> px0(W * H * 4u, 0u), px1(W * H * 4u, 0u);
            const bool r0 = dev.readTexture(*colorRt0, 0u, 0u, W, H, px0.data(), W * 4u);
            const bool r1 = dev.readTexture(*colorRt1, 0u, 0u, W, H, px1.data(), W * 4u);
            auto pxAt = [&](const std::vector<uint8_t> &buf, uint32_t x, uint32_t y) {
                return &buf[(y * W + x) * 4u];
            };
            const bool p1OccOk = r0 && pxAt(px0, 24, 24)[0] < 5u && pxAt(px0, 24, 24)[1] > 200u; // Green kept, Red occluded in Hi-Z
            const bool p2DisoccOk = r0 && pxAt(px0, 4, 4)[2] > 200u;                              // Blue recovered in Pass 2
            const bool nearOk = r0 && pxAt(px0, 61, 4)[0] > 200u && pxAt(px0, 61, 4)[1] > 200u;    // Yellow near-straddle forced in P1
            const bool f1PromotedOk = r1 && pxAt(px1, 4, 4)[2] > 200u;                             // Chunk 2 promoted to F1 Pass 1!
            const bool ok = p1OccOk && p2DisoccOk && nearOk && f1PromotedOk;
            std::fprintf(stderr, "[selftest] %s gpu cull (%s): p1Occ=%d p2Disocc=%d near=%d f1Prom=%d\n",
                         ok ? "ok  " : "FAIL", rhi::backendName(bk), int(p1OccOk), int(p2DisoccOk), int(nearOk),
                         int(f1PromotedOk));
            return ok ? 0 : 1;
        }

        int checkSetupThread(PS2Runtime &runtime)
        {
            uint8_t *rdram = runtime.memory().getRDRAM();
            auto runCase = [&](uint32_t gp, uint32_t stackArg, uint32_t sizeArg, uint32_t wantSp, uint32_t wantInitialStack,
                               const char *label) -> int {
                R5900Context ctxStorage{};
                R5900Context *ctx = &ctxStorage;
                ctx->pc = 0x00100000u;
                SET_GPR_U32(ctx, 29, PS2_GUEST_RAM_SIZE - 0x10u);
                SET_GPR_U32(ctx, 4, gp);
                SET_GPR_U32(ctx, 5, stackArg);
                SET_GPR_U32(ctx, 6, sizeArg);
                runtime.eeScheduler().reset(rdram, *ctx);
                ps2_syscalls::SetupThread(rdram, ctx, &runtime);
                const uint32_t gotSp = GPR_U32(ctx, 2);
                const GuestThread *th = runtime.eeScheduler().thread(runtime.eeScheduler().currentThreadId());
                const bool ok = th != nullptr && gotSp == wantSp && th->stack == wantInitialStack &&
                                th->stackSize == (static_cast<int32_t>(sizeArg) > 0 ? sizeArg : 0u) && th->gp == gp;
                std::fprintf(stderr,
                             "[selftest] %s SetupThread (%s): sp=0x%08x (want 0x%08x) init=0x%08x (want 0x%08x)\n",
                             ok ? "ok  " : "FAIL", label, gotSp, wantSp, th ? th->stack : 0u, wantInitialStack);
                return ok ? 0 : 1;
            };

            int failures = 0;
            failures += runCase(0x0036A7F0u, 0xFFFFFFFFu, 0x4000u, PS2_GUEST_RAM_SIZE & ~0xFu,
                                (PS2_GUEST_RAM_SIZE - 0x4000u) & ~0xFu, "auto-stack 16KB");
            failures += runCase(0x0036A7F0u, 0xFFFFFFFFu, 0x4004u, PS2_GUEST_RAM_SIZE & ~0xFu,
                                (PS2_GUEST_RAM_SIZE - 0x4004u) & ~0xFu, "auto-stack unaligned");
            failures += runCase(0x0036A7F0u, 0xFFFFFFFFu, PS2_GUEST_RAM_SIZE, PS2_GUEST_RAM_SIZE & ~0xFu,
                                PS2_GUEST_RAM_SIZE & ~0xFu, "auto-stack >= guest RAM");
            failures += runCase(0x0036A7F0u, 0x01000000u, 0x8000u, 0x01008000u, 0x01000000u, "explicit stack");
            return failures;
        }

        // Texture cache keying seam (Task 2.1): verifies content-keying across VRAM addresses (ANYADDR)
        // and origin-upload retention when secondary non-origin uploads share the same dbp (ORIGIN).
        int checkTexKeying()
        {
            std::vector<uint8_t> vram(4u << 20u);
            auto hw = makeHwRasterBackend({});
            if (!hw)
                return 1;
            hw->Initialize(vram.data(), static_cast<uint32_t>(vram.size()));

            auto uploadBlock = [&](uint32_t dbp, uint8_t dbw, uint16_t dsax, uint16_t dsay,
                                   uint16_t w, uint16_t h, const std::vector<uint8_t> &px, uint32_t raster) {
                GSTransferCommand tr{};
                tr.bitbltbuf.dbp = dbp;
                tr.bitbltbuf.dbw = dbw;
                tr.bitbltbuf.dpsm = GS_PSM_CT32;
                tr.trxpos.dsax = dsax;
                tr.trxpos.dsay = dsay;
                tr.trxreg.rrw = w;
                tr.trxreg.rrh = h;
                tr.direction = 0;
                hw->BeginTransfer(tr);
                gsHwSetUploadSource(raster, static_cast<uint32_t>(px.size()));
                hw->UploadImage(px.data(), static_cast<uint32_t>(px.size()));
            };

            auto drawTex = [&](uint32_t tbp0, uint8_t tbw, uint8_t twLog2, uint8_t thLog2, uint16_t w, uint16_t h) {
                GSPrimitiveBatch batch{};
                batch.state.context.frame = {0u, 1u, GS_PSM_CT32, 0u};
                batch.state.context.scissor = {0u, 15u, 0u, 15u};
                batch.state.context.test = 0x50000ull; // zte=1, ztst=ALWAYS (2)
                batch.state.context.tex0.tbp0 = tbp0;
                batch.state.context.tex0.tbw = tbw;
                batch.state.context.tex0.psm = GS_PSM_CT32;
                batch.state.context.tex0.tw = twLog2;
                batch.state.context.tex0.th = thLog2;
                batch.state.context.tex0.tcc = 1;
                batch.state.context.tex1 = (1ull << 5) | (3ull << 2);
                batch.state.textureWidth = w;
                batch.state.textureHeight = h;
                batch.state.linearFilter = true;
                batch.state.prim.type = GS_PRIM_SPRITE;
                batch.state.prim.tme = true;
                batch.state.prim.fst = true;
                batch.vertexCount = 2;
                batch.vertices[0].x = 0.0f;
                batch.vertices[0].y = 0.0f;
                batch.vertices[0].z = 1.0;
                batch.vertices[0].r = batch.vertices[0].g = batch.vertices[0].b = batch.vertices[0].a = 128u;
                batch.vertices[1].x = 16.0f;
                batch.vertices[1].y = 16.0f;
                batch.vertices[1].z = 1.0;
                batch.vertices[1].r = batch.vertices[1].g = batch.vertices[1].b = batch.vertices[1].a = 128u;
                batch.vertices[1].u = static_cast<uint16_t>(w << 4u);
                batch.vertices[1].v = static_cast<uint16_t>(h << 4u);
                hw->Submit(batch);
            };

            std::vector<uint8_t> imgA(16u * 16u * 4u, 0x2Au);
            std::vector<uint8_t> imgB(16u * 16u * 4u, 0x7Fu);
            const uint32_t rA = 0x70010001u, rB = 0x70010002u, rC = 0x70010003u;
            uploadBlock(1024u, 1u, 0u, 0u, 16u, 16u, imgA, rA);
            drawTex(1024u, 1u, 4u, 4u, 16u, 16u);
            const uint64_t kA = gsHwTextureForRaster(rA);

            uploadBlock(2048u, 1u, 0u, 0u, 16u, 16u, imgA, rB);
            drawTex(2048u, 1u, 4u, 4u, 16u, 16u);
            const uint64_t kB = gsHwTextureForRaster(rB);

            uploadBlock(2048u, 1u, 0u, 0u, 16u, 16u, imgB, rC);
            drawTex(2048u, 1u, 4u, 4u, 16u, 16u);
            const uint64_t kC = gsHwTextureForRaster(rC);

            // Origin preservation: 128x128 upload at (0,0) followed by 128x64 secondary upload at (0,64)
            std::vector<uint8_t> imgBig(128u * 128u * 4u, 0x55u);
            std::vector<uint8_t> imgHalf(128u * 64u * 4u, 0x99u);
            std::vector<uint8_t> imgBig2(128u * 128u * 4u, 0x55u);
            const uint32_t rOrig1 = 0x70010004u, rOrig2 = 0x70010005u, rSec1 = 0x70010006u, rSec2 = 0x70010007u;
            uploadBlock(3072u, 2u, 0u, 0u, 128u, 128u, imgBig, rOrig1);
            uploadBlock(3072u, 2u, 0u, 64u, 128u, 64u, imgHalf, rSec1);
            drawTex(3072u, 2u, 7u, 6u, 128u, 64u);
            const uint64_t kOrig1 = gsHwTextureForRaster(rOrig1);

            uploadBlock(4096u, 2u, 0u, 0u, 128u, 128u, imgBig2, rOrig2);
            uploadBlock(4096u, 2u, 0u, 64u, 128u, 64u, imgHalf, rSec2);
            drawTex(4096u, 2u, 7u, 6u, 128u, 64u);
            const uint64_t kOrig2 = gsHwTextureForRaster(rOrig2);

            const bool anyAddrOk = (kA != 0u) && (kB != 0u) && (kC != 0u) && (kA == kB) && (kA != kC);
            const bool originOk = (kOrig1 != 0u) && (kOrig2 != 0u) && (kOrig1 == kOrig2) && (kOrig1 != kA);
            std::fprintf(stderr,
                         "[selftest] %s tex-anyaddr (kA=%llx kB=%llx kC=%llx)\n",
                         anyAddrOk ? "ok  " : "FAIL", (unsigned long long)kA,
                         (unsigned long long)kB, (unsigned long long)kC);
            std::fprintf(stderr,
                         "[selftest] %s tex-origin  (kOrig1=%llx kOrig2=%llx)\n",
                         originOk ? "ok  " : "FAIL", (unsigned long long)kOrig1,
                         (unsigned long long)kOrig2);
            return (anyAddrOk ? 0 : 1) + (originOk ? 0 : 1);
        }

        // GS TEX1 mipmap & LOD bias helpers (Task 2.1): MXL=0 / MMIN<2 -> -63.5 bias; K=s.4 signed bias -> float LOD.
        int checkTex1Mips()
        {
            struct Case
            {
                uint64_t tex1;
                bool wantNoMips;
                int16_t wantK;
                float wantBias;
                const char *label;
            };
            const auto mkTex1 = [](uint32_t mxl, uint32_t mmin, int32_t kSigned) -> uint64_t {
                return (uint64_t(mxl & 7u) << 2u) | (1ull << 5u) | (uint64_t(mmin & 7u) << 6u) |
                       (uint64_t(static_cast<uint32_t>(kSigned) & 0xFFFu) << 32u);
            };
            const Case cases[] = {
                {mkTex1(0u, 5u, 0), true, 0, -63.5f, "MXL=0"},
                {mkTex1(4u, 0u, 16), true, 16, -63.5f, "MMIN=NEAREST"},
                {mkTex1(4u, 1u, -32), true, -32, -63.5f, "MMIN=LINEAR"},
                {mkTex1(3u, 5u, 0), false, 0, 0.0f, "MXL=3 K=0"},
                {mkTex1(3u, 5u, -64), false, -64, -4.0f, "K=-4.0"},
                {mkTex1(3u, 5u, 32), false, 32, 2.0f, "K=+2.0"},
                {mkTex1(3u, 5u, 2047), false, 2047, 60.0f, "K=+max clamp"},
                {mkTex1(3u, 5u, -2048), false, -2048, -60.0f, "K=-min clamp"},
            };
            int fails = 0;
            for (const Case &c : cases)
            {
                const bool noMips = gsTex1NoMips(c.tex1);
                const int16_t k = gsTex1MipK(c.tex1);
                const float bias = gsFilterSpareToBias(gsPackFilterSpare(noMips, k));
                const bool ok = (noMips == c.wantNoMips) && (k == c.wantK) && (bias == c.wantBias);
                if (!ok)
                    ++fails;
                std::fprintf(stderr, "[selftest] %s tex1 (%s): noMips=%d k=%d bias=%.1f (want %d %d %.1f)\n",
                             ok ? "ok  " : "FAIL", c.label, noMips ? 1 : 0, k, bias, c.wantNoMips ? 1 : 0, c.wantK,
                             c.wantBias);
            }
            return fails;
        }

        // RenderWorker & GS Stage batching + stage state-lock hold/pause handshake (Task 2.2).
        int checkGsStageBatchAndHold(PS2Runtime &runtime)
        {
            GS &gs = runtime.gs();
            gs.lockStateForStage();
            gs.unlockStateForStage();
            if (!ps2_render_worker::enabled() || !ps2_render_worker::gsStageActive())
            {
                std::fprintf(stderr, "[selftest] ok   gs-stage batch/hold (skipped: worker/stage inactive)\n");
                return 0;
            }
            const uint64_t origDimx = gs.getDebugSnapshot().dimx;
            constexpr uint64_t kSentinel = 0x1122334455667788ull;

            // 1) Partial trailing batch (< PS2X_GS_BATCH) must still be published before item work ends.
            ps2_render_worker::post([&gs] {
                for (int i = 0; i < 46; ++i)
                    gs.writeRegister(0x7Fu, 0u); // NOP
                gs.writeRegister(0x44u /* GS_REG_DIMX */, kSentinel);
            }, false);
            ps2_render_worker::fence(ps2_render_worker::FenceReason::Other);
            const uint64_t gotDimx = gs.getDebugSnapshot().dimx;
            const bool publishOk = gotDimx == kSentinel;

            // 2) Stage holds m_stateMutex across batched records (> PS2X_GS_HOLD), and drops it via
            //    setGsPauseHandler before running a runOnGsStage callback or going idle.
            std::mutex mtx;
            std::condition_variable cv;
            bool inCallback = false;
            bool lockAcquiredInsideWork = false;
            bool acquiredInTime = false;
            std::thread probe([&] {
                std::unique_lock<std::mutex> lock(mtx);
                if (!ps2x::waitFor(cv, lock, std::chrono::milliseconds(1000), [&] { return inCallback; }))
                    return;
                lock.unlock();
                (void)gs.getDebugSnapshot(); // acquires m_stateMutex; blocks if GsStage held it across kGsRun
                lock.lock();
                lockAcquiredInsideWork = true;
                cv.notify_all();
            });

            ps2_render_worker::post([&] {
                for (int i = 0; i < 40; ++i)
                    gs.writeRegister(0x7Fu, 0u);
                ps2_render_worker::runOnGsStage([&] {
                    std::unique_lock<std::mutex> lock(mtx);
                    inCallback = true;
                    cv.notify_all();
                    acquiredInTime = ps2x::waitFor(cv, lock, std::chrono::milliseconds(500),
                                                   [&] { return lockAcquiredInsideWork; });
                }, false);
            }, false);
            ps2_render_worker::fence(ps2_render_worker::FenceReason::Other);
            probe.join();
            const bool pauseOk = acquiredInTime;

            // 3) Multiple frameEnd barriers across worker -> GS stage complete cleanly without missed wakeups.
            for (int f = 0; f < 6; ++f)
            {
                ps2_render_worker::post([&gs, f] {
                    for (int i = 0; i < 45; ++i)
                        gs.writeRegister(0x7Fu, static_cast<uint64_t>(f));
                    ps2_render_worker::runOnGsStage([] {}, true);
                }, true);
            }
            ps2_render_worker::post([&gs, origDimx] { gs.writeRegister(0x44u /* GS_REG_DIMX */, origDimx); }, false);
            ps2_render_worker::fence(ps2_render_worker::FenceReason::Other);
            const bool restoredOk = gs.getDebugSnapshot().dimx == origDimx;

            const bool allOk = publishOk && pauseOk && restoredOk;
            std::fprintf(stderr, "[selftest] %s gs-stage batch/hold (publish=%d pause=%d restore=%d)\n",
                         allOk ? "ok  " : "FAIL", publishOk ? 1 : 0, pauseOk ? 1 : 0, restoredOk ? 1 : 0);
            return allOk ? 0 : 1;
        }

        // DMA I/O PC rules (Task 2.3): reads/stores at registered guest PCs must bypass RenderWorker fences
        // while keeping unregistered PCs fenced and preserving FIFO store visibility via postIORegisterStore.
        int checkIoPcRules(PS2Runtime &rt)
        {
            if (!ps2_render_worker::enabled())
            {
                std::fprintf(stderr, "[selftest] ok   io-pc-rules (skipped: worker inactive)\n");
                return 0;
            }
            constexpr uint32_t kTestReadPc = 0xFFFFFFFCu;
            constexpr uint32_t kTestStorePc = 0xFFFFFFF8u;
            constexpr uint32_t kUnregisteredPc = 0xFFFFFFF4u;
            constexpr uint32_t kVif1Stat = 0x10003C00u;
            constexpr uint32_t kGifMode = 0x10003010u;
            constexpr uint32_t kReadSentinel = 0xCAFEBABEu;

            const size_t savedRules = rt.ioPcRuleCount();
            const uint32_t origGifMode = rt.memory().read32(kGifMode);
            const uint32_t storeSentinel = (origGifMode == 0x5u) ? 0x3u : 0x5u;

            rt.addIoReadAtPc(kTestReadPc, kVif1Stat, kReadSentinel);
            rt.addIoStorePostedAtPc(kTestStorePc, kGifMode);

            uint8_t *rdram = rt.memory().getRDRAM();
            R5900Context ctx{};
            const auto guestRead32 = [](PS2Runtime *runtime, R5900Context *ctx, uint8_t *rdram, uint32_t addr,
                                        uint32_t guestPc) {
                ctx->pc = 0u;
                if (guestPc == kTestReadPc)
                {
                    constexpr uint32_t ps2AccessPc = kTestReadPc;
                    return READ32(addr);
                }
                constexpr uint32_t ps2AccessPc = kUnregisteredPc;
                return READ32(addr);
            };
            const auto guestWrite32 = [](PS2Runtime *runtime, R5900Context *ctx, uint8_t *rdram, uint32_t addr,
                                         uint32_t val, uint32_t guestPc) {
                ctx->pc = 0u;
                if (guestPc == kTestStorePc)
                {
                    constexpr uint32_t ps2AccessPc = kTestStorePc;
                    WRITE32(addr, val);
                    return;
                }
                constexpr uint32_t ps2AccessPc = kUnregisteredPc;
                WRITE32(addr, val);
            };

            const uint32_t unregVal = guestRead32(&rt, &ctx, rdram, 0xB0000000u | kVif1Stat, kUnregisteredPc);
            const bool unregOk = (unregVal != kReadSentinel);

            std::atomic<bool> workerRunning{false};
            std::atomic<bool> workerBlocked{true};
            std::atomic<bool> timedOut{false};
            uint32_t valueAtEndOfBlocker = ~origGifMode;
            std::thread safety([&] {
                for (int i = 0; i < 150 && workerBlocked.load(std::memory_order_acquire); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if (workerBlocked.exchange(false, std::memory_order_acq_rel))
                    timedOut.store(true, std::memory_order_release);
            });
            struct JoinGuard
            {
                std::atomic<bool> &blocked;
                std::thread &th;
                ~JoinGuard()
                {
                    blocked.store(false, std::memory_order_release);
                    if (th.joinable())
                        th.join();
                }
            } safetyGuard{workerBlocked, safety};

            ps2_render_worker::post([&] {
                workerRunning.store(true, std::memory_order_release);
                while (workerBlocked.load(std::memory_order_acquire))
                {
                    ps2x::cpuRelax();
                    std::this_thread::yield();
                }
                // Blocker runs ahead of the posted store in the worker FIFO, so GIF_MODE must still hold origGifMode
                // until the worker reaches the posted lambda (avoid calling read32 from caller thread while blocked,
                // as readIORegister fences non-rule threads).
                valueAtEndOfBlocker = rt.memory().read32(kGifMode);
            }, false);
            while (!workerRunning.load(std::memory_order_acquire) && !timedOut.load(std::memory_order_acquire))
            {
                ps2x::cpuRelax();
                std::this_thread::yield();
            }

            const uint32_t readVal = guestRead32(&rt, &ctx, rdram, 0xB0000000u | kVif1Stat, kTestReadPc);
            const bool readNoFence = (readVal == kReadSentinel) && !timedOut.load(std::memory_order_acquire);

            guestWrite32(&rt, &ctx, rdram, 0xB0000000u | kGifMode, storeSentinel, kTestStorePc);
            const bool storeNoFence = !timedOut.load(std::memory_order_acquire);

            workerBlocked.store(false, std::memory_order_release);
            safety.join();
            ps2_render_worker::fence(ps2_render_worker::FenceReason::Other);

            const uint32_t afterFence = rt.memory().read32(kGifMode);
            const bool postedOrderOk = (valueAtEndOfBlocker == origGifMode) && (afterFence == storeSentinel);

            // Restore rules before restoring GIF_MODE so the cleanup write goes through synchronously.
            rt.restoreIoPcRuleCount(savedRules);
            guestWrite32(&rt, &ctx, rdram, 0xB0000000u | kGifMode, origGifMode, kUnregisteredPc);
            ps2_render_worker::fence(ps2_render_worker::FenceReason::Other);

            const bool ok = unregOk && readNoFence && storeNoFence && postedOrderOk;
            std::fprintf(stderr, "[selftest] %s io-pc-rules (read=%08x unreg=%d noFence=%d storeOk=%d)\n",
                         ok ? "ok  " : "FAIL", readVal, unregOk ? 1 : 0, (readNoFence && storeNoFence) ? 1 : 0,
                         postedOrderOk ? 1 : 0);
            return ok ? 0 : 1;
        }

        // Present dedup decision + Vulkan pipeline cache path/header validation (Task 2.4).
        int checkPresentDedupAndVkCache()
        {
            int fails = 0;

            // 1) Pure present dedup logic (works across all present modes including VSync).
            (void)gsHwLastBatchBlank();
            auto makeIn = [](uint32_t framesTaken, bool blank, double sincePresent, double sinceNew, bool dedup = true,
                             bool repeat = true) {
                PS2PresentDedupInput in{};
                in.dedupEnabled = dedup;
                in.repeatEnabled = repeat;
                in.hwRenderer = true;
                in.framesTaken = framesTaken;
                in.lastBatchBlank = blank;
                in.sinceLastPresentMs = sincePresent;
                in.sinceLastNewPictureMs = sinceNew;
                in.dedupMs = 50.0;
                in.repeatMs = 8.0;
                return in;
            };

            const bool cFirstTick = ps2ShouldPresentHostTick(makeIn(0u, false, 1e9, 1e9));
            const bool cNewPic = ps2ShouldPresentHostTick(makeIn(1u, false, 2.0, 0.0));
            const bool cBlankSkip = !ps2ShouldPresentHostTick(makeIn(1u, true, 16.7, 16.7));
            const bool cBlankTimeout = ps2ShouldPresentHostTick(makeIn(1u, true, 50.0, 50.0));
            const bool cDedupOff = ps2ShouldPresentHostTick(makeIn(1u, true, 16.7, 16.7, false, true));
            const bool cIdleHold = !ps2ShouldPresentHostTick(makeIn(0u, false, 5.0, 10.0));
            const bool cIdleRepeatSkip = !ps2ShouldPresentHostTick(makeIn(0u, false, 4.0, 80.0));
            const bool cIdleRepeatDue = ps2ShouldPresentHostTick(makeIn(0u, false, 9.0, 80.0));
            auto cResizeIn = makeIn(1u, true, 2.0, 2.0);
            cResizeIn.winResized = true;
            const bool cForceResize = ps2ShouldPresentHostTick(cResizeIn);
            auto cStatsIn = makeIn(1u, true, 2.0, 2.0);
            cStatsIn.frameStats = true;
            const bool cForceStats = ps2ShouldPresentHostTick(cStatsIn);

            const bool dedupOk = cFirstTick && cNewPic && cBlankSkip && cBlankTimeout && cDedupOff && cIdleHold &&
                                 cIdleRepeatSkip && cIdleRepeatDue && cForceResize && cForceStats;
            if (!dedupOk)
                ++fails;
            std::fprintf(stderr,
                         "[selftest] %s present-dedup (init=%d new=%d skip=%d tmo=%d off=%d hold=%d rSkip=%d rDue=%d rsz=%d st=%d)\n",
                         dedupOk ? "ok  " : "FAIL", cFirstTick ? 1 : 0, cNewPic ? 1 : 0, cBlankSkip ? 1 : 0,
                         cBlankTimeout ? 1 : 0, cDedupOff ? 1 : 0, cIdleHold ? 1 : 0, cIdleRepeatSkip ? 1 : 0,
                         cIdleRepeatDue ? 1 : 0, cForceResize ? 1 : 0, cForceStats ? 1 : 0);

#if defined(VCS_HAVE_VULKAN)
            namespace fs = std::filesystem;
            const bool envWordsOff = rhi::vkcache::isEnvDisabled("0") && rhi::vkcache::isEnvDisabled("FALSE") &&
                                     rhi::vkcache::isEnvDisabled("off") && rhi::vkcache::isEnvDisabled("No") &&
                                     !rhi::vkcache::isEnvDisabled("D:/custom/vk.bin");
            const fs::path pOff = rhi::vkcache::resolveCachePath("0", "D:/data", "C:/Local", nullptr, nullptr);
            const fs::path pCustom = rhi::vkcache::resolveCachePath("D:/custom/vk.bin", "D:/data", nullptr, nullptr, nullptr);
            const fs::path pDataDir = rhi::vkcache::resolveCachePath(nullptr, "D:/data", "C:/Local", nullptr, nullptr);
            const fs::path wantDataDir = fs::path("D:/data") / "cache" / "vk_pipelines.bin";
            const fs::path pXdg = rhi::vkcache::resolveCachePath(nullptr, nullptr, nullptr, "/xdg/data", "/home/u");
            const fs::path wantXdg = fs::path("/xdg/data") / "VCSRecomp" / "cache" / "vk_pipelines.bin";
            const fs::path pHome = rhi::vkcache::resolveCachePath(nullptr, nullptr, nullptr, nullptr, "/home/u");
            const fs::path wantHome = fs::path("/home/u") / ".local" / "share" / "VCSRecomp" / "cache" / "vk_pipelines.bin";
#if defined(_WIN32)
            const fs::path pLocal = rhi::vkcache::resolveCachePath(nullptr, nullptr, "C:/Local", "/xdg/data", "/home/u");
            const bool platformPathOk = (pLocal == (fs::path("C:/Local") / "VCSRecomp" / "cache" / "vk_pipelines.bin"));
#else
            const bool platformPathOk = true;
#endif
            const bool pathOk = envWordsOff && pOff.empty() && (pCustom == fs::path("D:/custom/vk.bin")) &&
                                (pDataDir == wantDataDir) && (pXdg == wantXdg) && (pHome == wantHome) && platformPathOk;

            std::vector<uint8_t> hdr(64u, 0xAAu);
            const uint32_t kVendor = 0x1002u, kDevice = 0x747Eu;
            const uint8_t kUuid[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
            const uint32_t fields[4] = {32u, 1u /* VK_PIPELINE_CACHE_HEADER_VERSION_ONE */, kVendor, kDevice};
            std::memcpy(hdr.data(), fields, sizeof(fields));
            std::memcpy(hdr.data() + 16, kUuid, 16);
            const bool hdrValid = rhi::vkcache::isValidHeader(hdr.data(), hdr.size(), kVendor, kDevice, kUuid);
            std::vector<uint8_t> badVendor = hdr;
            const uint32_t wrongVendor = 0x10DEu;
            std::memcpy(badVendor.data() + 8, &wrongVendor, 4);
            const bool hdrRejectVendor = !rhi::vkcache::isValidHeader(badVendor.data(), badVendor.size(), kVendor, kDevice, kUuid);
            std::vector<uint8_t> badUuid = hdr;
            badUuid[16] ^= 0xFFu;
            const bool hdrRejectUuid = !rhi::vkcache::isValidHeader(badUuid.data(), badUuid.size(), kVendor, kDevice, kUuid);
            const bool hdrRejectSmall = !rhi::vkcache::isValidHeader(hdr.data(), 32u, kVendor, kDevice, kUuid);
            std::vector<uint8_t> badSize = hdr;
            const uint32_t oversizedHdr = 128u;
            std::memcpy(badSize.data(), &oversizedHdr, 4);
            const bool hdrRejectOversize = !rhi::vkcache::isValidHeader(badSize.data(), badSize.size(), kVendor, kDevice, kUuid);

            bool roundTripOk = true;
            if (rhi::backendBuilt(rhi::Backend::Vulkan))
            {
                const fs::path tmpDir = fs::temp_directory_path() / "vcs_selftest_vkcache";
                const fs::path tmpCache = tmpDir / "sub" / "vk_pipelines.bin";
                std::error_code ec;
                fs::remove_all(tmpDir, ec);

                const char *prevEnv = std::getenv("VCS_VK_PIPELINE_CACHE");
                const bool hadPrevEnv = (prevEnv != nullptr);
                const std::string savedEnv = prevEnv ? std::string(prevEnv) : std::string();
                const auto setCacheEnv = [](const char *val) {
#if defined(_WIN32)
                    _putenv_s("VCS_VK_PIPELINE_CACHE", val ? val : "");
#else
                    if (val && *val)
                        setenv("VCS_VK_PIPELINE_CACHE", val, 1);
                    else
                        unsetenv("VCS_VK_PIPELINE_CACHE");
#endif
                };

                const std::string tmpStr = tmpCache.string();
                setCacheEnv(tmpStr.c_str());

                auto tryMakeVk = [&](std::unique_ptr<rhi::Device> &outDev, std::string &err) {
                    rhi::DeviceDesc desc{};
                    desc.backend = rhi::Backend::Vulkan;
                    desc.width = 64u;
                    desc.height = 64u;
                    desc.offscreen = true;
                    outDev = rhi::createDevice(desc, err);
                };

                std::string err1;
                std::unique_ptr<rhi::Device> dev1;
                tryMakeVk(dev1, err1);
                if (!dev1)
                {
                    std::fprintf(stderr, "[selftest] skip vk-pipeline-cache round-trip (Vulkan): %s\n", err1.c_str());
                }
                else
                {
                    const auto &sh = render::gsShaders(rhi::Backend::Vulkan);
                    rhi::ComputePipelineDesc cpd{};
                    cpd.compute = sh.hizDownsampleCS;
                    cpd.name = "st vk cache pipe";
                    const bool firstPipeOk = (dev1->createComputePipeline(cpd) != nullptr);
                    dev1.reset(); // synchronous savePipelineCache(false) runs in ~VulkanDevice()

                    const bool fileCreated = fs::exists(tmpCache, ec) && fs::file_size(tmpCache, ec) > 32u;
                    bool blobMatchesDevice = false;
                    bool blobRejectsMismatch = false;
                    if (fileCreated)
                    {
                        std::vector<char> raw;
                        std::ifstream in(tmpCache, std::ios::binary | std::ios::ate);
                        const std::streamoff sz = in.is_open() ? static_cast<std::streamoff>(in.tellg()) : std::streamoff{0};
                        if (sz > 32)
                        {
                            raw.resize(static_cast<size_t>(sz));
                            in.seekg(0, std::ios::beg);
                            in.read(raw.data(), static_cast<std::streamsize>(raw.size()));
                        }
                        if (raw.size() > 32u)
                        {
                            uint32_t flds[4]{};
                            uint8_t fileUuid[16]{};
                            std::memcpy(flds, raw.data(), sizeof(flds));
                            std::memcpy(fileUuid, raw.data() + 16, sizeof(fileUuid));
                            bool mmOk = false, mmBad = false;
                            const auto good = rhi::vkcache::loadValidatedBlob(tmpCache, flds[2], flds[3], fileUuid, mmOk);
                            const auto bad = rhi::vkcache::loadValidatedBlob(tmpCache, flds[2] ^ 1u, flds[3], fileUuid, mmBad);
                            blobMatchesDevice = !good.empty() && !mmOk;
                            blobRejectsMismatch = bad.empty() && mmBad;
                        }
                    }

                    std::unique_ptr<rhi::Device> dev2;
                    std::string err2;
                    tryMakeVk(dev2, err2);
                    const bool secondPipeOk = dev2 && (dev2->createComputePipeline(cpd) != nullptr);
                    dev2.reset();

                    roundTripOk = firstPipeOk && fileCreated && blobMatchesDevice && blobRejectsMismatch && secondPipeOk;
                }

                setCacheEnv(hadPrevEnv ? savedEnv.c_str() : nullptr);
                fs::remove_all(tmpDir, ec);
            }

            const bool vkOk = pathOk && hdrValid && hdrRejectVendor && hdrRejectUuid && hdrRejectSmall &&
                              hdrRejectOversize && roundTripOk;
            if (!vkOk)
                ++fails;
            std::fprintf(stderr, "[selftest] %s vk-pipeline-cache (path=%d hdr=%d rej=%d%d%d%d disk=%d)\n",
                         vkOk ? "ok  " : "FAIL", pathOk ? 1 : 0, hdrValid ? 1 : 0, hdrRejectVendor ? 1 : 0,
                         hdrRejectUuid ? 1 : 0, hdrRejectSmall ? 1 : 0, hdrRejectOversize ? 1 : 0, roundTripOk ? 1 : 0);
#endif
            return fails;
        }

        // VU1 @untimed microprogram execution & macFlags verification (Task 2.5).
        int checkVu1Untimed(PS2Runtime &runtime)
        {
            int fails = 0;

            // 1) vu1v::macFlags per-lane Zero / Sign / Underflow / Overflow bits (bits x=8,y=4,z=2,w=1 shifted by Z=0,S=4,U=8,O=12).
            const vu1v::V vZero = vu1v::splat(0.0f);
            const vu1v::V vNegOne = vu1v::splat(-1.0f);
            const vu1v::V vHuge = vu1v::splat(3.0e38f);
            const vu1v::V vTiny = vu1v::splat(1.0e-38f);
            const vu1v::V vHalf = vu1v::splat(0.25f);
            const uint32_t macZero = vu1v::macFlags<0xFu, vu1v::MacAdd>(vZero, vZero, vZero);
            const uint32_t macNeg = vu1v::macFlags<0xFu, vu1v::MacSub>(vZero, vu1v::splat(1.0f), vZero);
            const uint32_t macOvf = vu1v::macFlags<0xFu, vu1v::MacAdd>(vHuge, vHuge, vZero);
            const uint32_t macUdf = vu1v::macFlags<0x5u, vu1v::MacMul>(vTiny, vHalf, vZero);
            const uint32_t macMsub = vu1v::macFlags<0xFu, vu1v::MacMsub>(vNegOne, vNegOne, vZero);
            const bool macFlagsOk = (macZero == 0x000Fu) && (macNeg == 0x00F0u) && ((macOvf & 0xF000u) == 0xF000u) &&
                                    ((macUdf & 0x0F00u) == 0x0A00u) && (macMsub == 0x00F0u);
            if (!macFlagsOk)
            {
                ++fails;
                std::fprintf(stderr, "[selftest] FAIL vu1-macflags (z=0x%04x neg=0x%04x ovf=0x%04x udf=0x%04x msub=0x%04x)\n",
                             macZero, macNeg, macOvf, macUdf, macMsub);
            }

            // 1b) Vu1Untimed flag queue latency + commitFlags + FMAND lower op.
            {
                Vu1UntimedState um;
                um.s.vi[2] = 0x00FFu;
                um.t = 10u;
                Vu1Untimed::queueMac(um, 0x000Fu); // ready at t = 14
                Vu1Untimed::lower(um, (0x1Au << 25) | (3u << 16) | (2u << 11)); // before ready: mac still 0
                const bool beforeReadyZero = (um.s.vi[3] == 0);
                um.t = 14u;
                Vu1Untimed::lower(um, (0x1Au << 25) | (3u << 16) | (2u << 11)); // after ready: vi3 = 0xF
                const bool afterReadySet = (um.s.vi[3] == 0x000F);
                if (!beforeReadyZero || !afterReadySet)
                {
                    ++fails;
                    std::fprintf(stderr, "[selftest] FAIL vu1-untimed flag queue (before=%d after=%d)\n",
                                 beforeReadyZero ? 1 : 0, afterReadySet ? 1 : 0);
                }
            }

            // 2) Registered @untimed / @untimed_segs programs from generated/vu1.
            const Vu1UntimedProgram *progWorld = vu1FindUntimed("vcs_0030_d0629d8e");
            const Vu1UntimedProgram *progSetup2b50 = vu1FindUntimed("vcs_setup_2b50");
            const bool regOk = (progWorld != nullptr) && (progWorld->fn != nullptr) && (progWorld->bytes > 0u) &&
                               (progSetup2b50 != nullptr) && (progSetup2b50->fn != nullptr) && (progSetup2b50->bytes > 0u) &&
                               (vu1FindUntimed("nonexistent_vu1_prog") == nullptr) && (vu1RuntimeState() != nullptr);
            if (!regOk)
                ++fails;

            // 3) Run compiled untimed programs vs VU1Interpreter on identical VU1 code & data memory.
            bool equivOk = false;
            if (progWorld && progWorld->fn && progSetup2b50 && progSetup2b50->fn)
            {
                auto runEquiv = [&](const Vu1UntimedProgram &prog, uint32_t startPc, uint32_t top, uint32_t itop,
                                    const auto &initData) -> bool {
                    std::vector<uint8_t> vuCode(0x4000u, 0u);
                    const uint32_t copyBytes = std::min<uint32_t>(prog.bytes, static_cast<uint32_t>(vuCode.size()) - prog.vuAddress);
                    std::memcpy(vuCode.data() + prog.vuAddress, prog.code, copyBytes);

                    std::vector<uint8_t> dataInterp(0x4000u, 0u);
                    initData(dataInterp.data());
                    std::vector<uint8_t> dataUntimed = dataInterp;

                    // Heap-allocate GS and VU1Interpreter so their embedded packet/decode buffers do not overflow stack.
                    auto gs = std::make_unique<GS>();
                    std::vector<std::vector<uint8_t>> interpKicks;
                    ps2vu1tap::g_kicks = &interpKicks;
                    auto interp = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
                    interp->reset();
                    interp->state().pc = startPc;
                    const int prevRound = std::fegetround();
                    interp->execute(vuCode.data(), static_cast<uint32_t>(vuCode.size()), dataInterp.data(),
                                    static_cast<uint32_t>(dataInterp.size()), *gs, nullptr, startPc, top, itop, 200000);
                    ps2vu1tap::g_kicks = nullptr;

                    // Run untimed C++ function with identical starting VF/VI registers and capture kicks.
                    std::vector<std::vector<uint8_t>> untimedKicks;
                    Vu1UntimedState u;
                    u.s.top = top;
                    u.s.itop = itop;
                    u.data = dataUntimed.data();
                    u.kickCtx = &untimedKicks;
                    u.kick = [](void *ctx, const uint8_t *pkt, uint32_t bytes) {
                        auto *out = static_cast<std::vector<std::vector<uint8_t>> *>(ctx);
                        out->emplace_back(pkt, pkt + bytes);
                    };
                    std::fesetround(FE_TOWARDZERO);
                    const Vu1UntimedResult res = prog.fn(u, startPc, 200000u);
                    std::fesetround(prevRound);
                    if (res != Vu1UntimedResult::Ended || u.error)
                    {
                        std::fprintf(stderr, "[selftest] FAIL vu1-untimed %s start 0x%04x errPc=0x%04x\n", prog.name, startPc, u.errorPc);
                        return false;
                    }

                    const bool kicksMatch = (interpKicks == untimedKicks);
                    const bool memMatch = (std::memcmp(dataInterp.data(), dataUntimed.data(), 0x4000u) == 0);
                    const bool pcMatch = (u.s.pc == interp->state().pc);
                    const bool pMatch = (u.s.p == interp->state().p);
                    const bool qMatch = (u.s.q == interp->state().q);
                    // Only compare s.mac when FMAC flags match fast mode (nullptr memory leaves m_codeReadsMacStatus=true).
                    const bool macMatch = (startPc == 0x0148u || startPc == 0x0250u) || (u.s.mac == interp->state().mac);
                    const bool clipMatch = (u.s.clip == interp->state().clip);
                    bool viMatch = true, vfMatch = true;
                    for (int r = 1; viMatch && r < 16; ++r)
                        viMatch = (u.s.vi[r] == interp->state().vi[r]);
                    for (int r = 0; vfMatch && r < 32; ++r)
                        vfMatch = (std::memcmp(u.s.vf[r], interp->state().vf[r], 16) == 0);
                    const bool match = kicksMatch && memMatch && pcMatch && pMatch && qMatch && macMatch && clipMatch && viMatch && vfMatch;
                    if (!match)
                    {
                        std::fprintf(stderr,
                                     "[selftest] FAIL vu1-untimed %s start 0x%04x: kicks=%d(%zu/%zu) mem=%d pc=%d(0x%x/0x%x) "
                                     "p=%d(%.6f/%.6f) q=%d mac=%d(0x%x/0x%x) clip=%d vi=%d vf=%d\n",
                                     prog.name, startPc, kicksMatch ? 1 : 0, untimedKicks.size(), interpKicks.size(),
                                     memMatch ? 1 : 0, pcMatch ? 1 : 0, u.s.pc, interp->state().pc,
                                     pMatch ? 1 : 0, u.s.p, interp->state().p, qMatch ? 1 : 0,
                                     macMatch ? 1 : 0, u.s.mac, interp->state().mac, clipMatch ? 1 : 0,
                                     viMatch ? 1 : 0, vfMatch ? 1 : 0);
                    }
                    return match;
                };

                // Setup 0x0148 (clear end tag), 0x0250 (lighting 0x2700 ERLENG/WAITP/MFP + non-empty XGKICK),
                // and 0x2b50 (bone matrix block copy).
                const auto initSetup = [](uint8_t *d) {
                    const uint32_t hdr[4] = {2u, 0u, 0x20u, 0u};
                    std::memcpy(d + 0x10u * 16u, hdr, 16);
                    for (uint32_t q = 1; q <= 8u; ++q)
                    {
                        const float v[4] = {static_cast<float>(q), static_cast<float>(q) + 0.5f, -1.0f, 1.0f};
                        std::memcpy(d + (0x10u + q) * 16u, v, 16);
                    }
                    const float r0[4] = {3.0f, 4.0f, 0.0f, 0.0f};
                    const float r1[4] = {0.0f, 5.0f, 12.0f, 0.0f};
                    const float r2[4] = {-8.0f, 6.0f, 0.0f, 0.0f};
                    std::memcpy(d + 0u * 16u, r0, 16);
                    std::memcpy(d + 1u * 16u, r1, 16);
                    std::memcpy(d + 2u * 16u, r2, 16);
                    const uint32_t slot0[4] = {0x4E0u, 0x9Cu, 0u, 0u};
                    const uint32_t slotNop[4] = {0x3Au, 0u, 0u, 0u};
                    std::memcpy(d + 34u * 16u, slot0, 16);
                    std::memcpy(d + 35u * 16u, slotNop, 16);
                    std::memcpy(d + 36u * 16u, slotNop, 16);
                    std::memcpy(d + 37u * 16u, slotNop, 16);
                    // Non-empty 1-qword A+D GIF packet at qword 58 writing GS NOP register (0x7F).
                    const uint64_t gifTag[2] = {1ull | (1ull << 15) | (1ull << 60), 0xEull};
                    const uint64_t adNop[2] = {0ull, 0x7Full};
                    std::memcpy(d + 58u * 16u, gifTag, 16);
                    std::memcpy(d + 59u * 16u, adNop, 16);
                    for (uint32_t i = 0; i < 3u; ++i)
                    {
                        const float l[4] = {0.5f * static_cast<float>(i + 1u), -0.25f, 0.75f, 1.0f};
                        std::memcpy(d + (0x9Cu + i) * 16u, l, 16);
                    }
                };
                const bool s148Ok = runEquiv(*progWorld, 0x0148u, 0x10u, 0u, initSetup);
                const bool s250Ok = runEquiv(*progWorld, 0x0250u, 0x10u, 0u, initSetup);
                const bool s2b50Ok = runEquiv(*progSetup2b50, 0x2b50u, 0x10u, 0u, initSetup);

                // startPc outside [vuAddress, vuAddress + bytes) must be declined (not passed to an unrelated piece).
                std::vector<uint8_t> code2b50(0x4000u, 0u);
                std::memcpy(code2b50.data() + progSetup2b50->vuAddress, progSetup2b50->code, progSetup2b50->bytes);
                std::vector<uint8_t> dummyData(0x4000u, 0u);
                ps2hle::MscalContext oobCtx;
                oobCtx.startPc = 0x0148u;
                oobCtx.vuCode = code2b50.data();
                oobCtx.vuData = dummyData.data();
                oobCtx.codeGeneration = 0xABCDEF0123456789ull;
                const bool oobDeclined = !vcs::hleuntimed::beforeMscal(oobCtx);
                equivOk = s148Ok && s250Ok && s2b50Ok && oobDeclined;
            }
            if (!equivOk)
                ++fails;

            std::fprintf(stderr, "[selftest] %s vu1-untimed (mac=%d reg=%d equiv=%d)\n",
                         (macFlagsOk && regOk && equivOk) ? "ok  " : "FAIL",
                         macFlagsOk ? 1 : 0, regOk ? 1 : 0, equivOk ? 1 : 0);
            (void)runtime;
            return fails;
        }

        // [gta-recomp][sa] Verify split register_functions*.cpp parts all ran and populated the function table end-to-end.
        int checkFunctionTableSplit(PS2Runtime &runtime)
        {
            int fails = 0;
            const uint32_t base = g_ps2RecompiledFunctionTableBase;
            const uint32_t end = g_ps2RecompiledFunctionTableEnd;
            const uint32_t slots = g_ps2RecompiledFunctionTableSlotCount;
            const bool rangeOk = base != 0u && end > base && (base & 3u) == 0u && (end & 3u) == 0u &&
                                 slots == ((end - base) >> 2);
            const bool edgesOk = rangeOk && slots > 0u &&
                                 g_ps2RecompiledFunctionTable[0] != nullptr &&
                                 g_ps2RecompiledFunctionTable[slots - 1u] != nullptr;
            const bool entryOk = runtime.hasFunction(0x001dd6a0u) &&
                                 runtime.hasFunction(0x004431F8u);
            uint32_t populated = 0u;
            bool decilesOk = rangeOk && slots >= 10u;
            if (rangeOk)
            {
                constexpr uint32_t kDeciles = 10u;
                uint32_t decileCounts[kDeciles] = {};
                for (uint32_t i = 0; i < slots; ++i)
                {
                    if (g_ps2RecompiledFunctionTable[i] != nullptr)
                    {
                        ++populated;
                        const uint32_t d = static_cast<uint32_t>((static_cast<uint64_t>(i) * kDeciles) / slots);
                        ++decileCounts[d < kDeciles ? d : (kDeciles - 1u)];
                    }
                }
                for (uint32_t d = 0; d < kDeciles; ++d)
                {
                    if (decileCounts[d] < 1000u)
                        decilesOk = false;
                }
            }
            const bool countOk = populated >= 200000u && decilesOk;
            if (!rangeOk || !edgesOk || !entryOk || !countOk)
                ++fails;
            std::fprintf(stderr, "[selftest] %s function-table (base=0x%x end=0x%x slots=%u populated=%u edges=%d entry=%d deciles=%d)\n",
                         (fails == 0) ? "ok  " : "FAIL", base, end, slots, populated,
                         edgesOk ? 1 : 0, entryOk ? 1 : 0, decilesOk ? 1 : 0);
            return fails;
        }

        // [gta-recomp][sa] Offline/headfull FSR 1 (EASU + RCAS) and gsHwSetRenderPercent self-test across backends.
        int checkFsrUpscaler()
        {
            int fails = 0;
            const int prevPct = gsHwRenderPercent();
            const render::upscale::Mode prevMode = render::upscale::mode();
            const float prevSharp = render::upscale::sharpness();

            gsHwSetRenderPercent(10);
            const bool clampLow = (gsHwRenderPercent() == 25);
            gsHwSetRenderPercent(150);
            const bool clampHigh = (gsHwRenderPercent() == 100);
            gsHwSetRenderPercent(67);
            const bool setMid = (gsHwRenderPercent() == 67);
            gsHwSetRenderPercent(prevPct);
            const bool pctOk = clampLow && clampHigh && setMid;
            if (!pctOk)
                ++fails;

            auto verifyDevice = [&](rhi::Device &dev, const char *label) -> bool {
                constexpr int kSrc = 16;
                constexpr int kDst = 32;
                std::vector<uint8_t> srcRgba(static_cast<size_t>(kSrc) * kSrc * 4u, 255u);
                for (int y = 0; y < kSrc; ++y)
                {
                    for (int x = 0; x < kSrc; ++x)
                    {
                        uint8_t *p = &srcRgba[(static_cast<size_t>(y) * kSrc + x) * 4u];
                        if (y < 12)
                        {
                            const uint8_t v = (x < 8) ? 0u : 255u;
                            p[0] = p[1] = p[2] = v;
                        }
                        else
                        {
                            p[0] = 100u;
                            p[1] = 120u;
                            p[2] = 140u;
                        }
                        p[3] = 255u;
                    }
                }
                auto srcTex = dev.createTexture(
                    {static_cast<uint32_t>(kSrc), static_cast<uint32_t>(kSrc), rhi::Format::RGBA8, rhi::UsageSampled, "fsr st src"},
                    srcRgba.data(), static_cast<uint32_t>(kSrc * 4));
                auto dstTex = dev.createTexture(
                    {static_cast<uint32_t>(kDst), static_cast<uint32_t>(kDst), rhi::Format::RGBA8,
                     rhi::UsageRenderTarget | rhi::UsageSampled, "fsr st dst"});
                if (!srcTex || !dstTex)
                {
                    render::upscale::shutdown();
                    return false;
                }

                render::upscale::Prepared up;
                render::upscale::setMode(render::upscale::Mode::Off);
                const bool offSkipped = !render::upscale::prepare(dev, *srcTex, kSrc, kSrc, 0, 0, kDst, kDst, render::upscale::Slot::Capture, up);

                render::upscale::setMode(render::upscale::Mode::Fsr1);
                const bool sameSkipped = !render::upscale::prepare(dev, *srcTex, kSrc, kSrc, 0, 0, kSrc, kSrc, render::upscale::Slot::Capture, up);
                const bool mixedSkipped = !render::upscale::prepare(dev, *srcTex, kSrc, kSrc, 0, 0, kDst, kSrc, render::upscale::Slot::Capture, up);

                auto runStep = [&](float sharp, float exposure, const char *passName, std::vector<uint8_t> &out) -> bool {
                    render::upscale::setSharpness(sharp);
                    if (!render::upscale::prepare(dev, *srcTex, kSrc, kSrc, 0, 0, kDst, kDst, render::upscale::Slot::Capture, up) || !up.texture)
                        return false;
                    rhi::PassDesc pass{};
                    pass.color = dstTex.get();
                    pass.clearColor = true;
                    pass.name = passName;
                    dev.beginPass(pass);
                    render::upscale::draw(dev, up, kDst, kDst, exposure);
                    dev.endPass();
                    out.assign(static_cast<size_t>(kDst) * kDst * 4u, 0u);
                    return dev.readTexture(*dstTex, 0, 0, kDst, kDst, out.data());
                };

                std::vector<uint8_t> out0, outExp;
                const bool prep0 = runStep(0.0f, 1.0f, "fsr st0", out0);
                const auto px = [](const std::vector<uint8_t> &buf, int x, int y) {
                    return &buf[(static_cast<size_t>(y) * kDst + x) * 4u];
                };
                const bool edgeOk = prep0 && px(out0, 2, 4)[0] <= 2u && px(out0, 29, 4)[0] >= 253u &&
                                    px(out0, 14, 4)[0] <= px(out0, 17, 4)[0] && px(out0, 2, 4)[3] == 255u;
                const uint8_t *flat0 = prep0 ? px(out0, 16, 28) : srcRgba.data();
                const bool flatOk = prep0 && std::abs(static_cast<int>(flat0[0]) - 100) <= 2 &&
                                    std::abs(static_cast<int>(flat0[1]) - 120) <= 2 &&
                                    std::abs(static_cast<int>(flat0[2]) - 140) <= 2;

                const bool prep1 = runStep(1.0f, 1.5f, "fsr st1", outExp); // exposure^2 = 2.25
                const uint8_t *flatExp = prep1 ? px(outExp, 16, 28) : srcRgba.data();
                const bool expOk = prep1 && std::abs(static_cast<int>(flatExp[0]) - 225) <= 6;

                const bool slot0Prep =
                    render::upscale::prepare(dev, *srcTex, kSrc, kSrc, 0, 0, kDst, kDst, render::upscale::Slot::Window, up) &&
                    up.texture != nullptr;
                const std::string repOn = render::upscale::report();
                render::upscale::setMode(render::upscale::Mode::Off);
                const std::string repOff = render::upscale::report();
                const bool repOk = slot0Prep && repOn.find("kind=fsr1 running=fsr1") != std::string::npos &&
                                   repOff.find("kind=off running=off") != std::string::npos;

                render::upscale::shutdown();
                const bool ok = offSkipped && sameSkipped && mixedSkipped && edgeOk && flatOk && expOk && repOk;
                std::fprintf(stderr, "[selftest] %s fsr1 (%s): off=%d one=%d mix=%d edge=%d flat=%d(%u,%u,%u) exp=%d(%u) rep=%d\n",
                             ok ? "ok  " : "FAIL", label, int(offSkipped), int(sameSkipped), int(mixedSkipped),
                             int(edgeOk), int(flatOk), flat0[0], flat0[1], flat0[2], int(expOk), flatExp[0], int(repOk));
                return ok;
            };

            const char *rhiDebugEnv = std::getenv("PS2X_RHI_DEBUG");
            const bool rhiDebug = rhiDebugEnv && *rhiDebugEnv && *rhiDebugEnv != '0';
            int tested = 0;
            if (rhi::Device *active = present::device(); active && active->backend() != rhi::Backend::Null)
            {
                ++tested;
                if (!verifyDevice(*active, rhi::backendName(active->backend())))
                    ++fails;
            }
            for (rhi::Backend bk : {rhi::Backend::D3D12, rhi::Backend::Vulkan})
            {
                if (!rhi::backendBuilt(bk))
                    continue;
                std::string err;
                rhi::DeviceDesc dd{};
                dd.backend = bk;
                dd.offscreen = true;
                dd.width = 64;
                dd.height = 64;
                dd.debug = rhiDebug;
                auto dev = rhi::createDevice(dd, err);
                if (!dev)
                {
                    if (bk == rhi::Backend::Vulkan)
                        continue;
                    std::fprintf(stderr, "[selftest] FAIL fsr1(%s): %s\n", rhi::backendName(bk), err.c_str());
                    ++fails;
                    continue;
                }
                ++tested;
                if (!verifyDevice(*dev, (std::string(rhi::backendName(bk)) + "-offscreen").c_str()))
                    ++fails;
            }
            if (tested == 0)
            {
                std::fprintf(stderr, "[selftest] FAIL fsr1: no backend tested\n");
                ++fails;
            }

            render::upscale::setMode(prevMode);
            render::upscale::setSharpness(prevSharp);
            std::fprintf(stderr, "[selftest] %s fsr1-pct=%d\n", pctOk ? "ok  " : "FAIL", int(pctOk));
            return fails;
        }

        int checkEnvHelpers()
        {
            struct EnvGuard
            {
                const char *names[3] = {"VCS_SELFTEST_ENV_A", "VCS_SELFTEST_ENV_B", "VCS_SELFTEST_ENV_C"};
                static void setVar(const char *k, const char *v)
                {
#ifdef _WIN32
                    ::_putenv_s(k, v ? v : "");
#else
                    if (v)
                        ::setenv(k, v, 1);
                    else
                        ::unsetenv(k);
#endif
                }
                ~EnvGuard()
                {
                    for (const char *n : names)
                        setVar(n, nullptr);
                }
            } guard;

            constexpr const char *kA = "VCS_SELFTEST_ENV_A";
            constexpr const char *kB = "VCS_SELFTEST_ENV_B";
            constexpr const char *kC = "VCS_SELFTEST_ENV_C";

            EnvGuard::setVar(kA, nullptr);
            EnvGuard::setVar(kB, nullptr);
            EnvGuard::setVar(kC, nullptr);

            int fails = 0;
            // Unset defaults & nullptr safety
            bool ok = !vcs_env::isSet(kA) && !vcs_env::isNonEmpty(kA) && vcs_env::rawValue(nullptr) == nullptr &&
                      vcs_env::strOr(kA, "fallback") == "fallback" && vcs_env::defaultOn(kA) && !vcs_env::off(kA) &&
                      !vcs_env::nonZero(kA) && !vcs_env::is1(kA) && !vcs_env::opt(kA).has_value() &&
                      !vcs_env::optExact(kA).has_value() && !vcs_env::optSet(kA).has_value() &&
                      vcs_env::intOr(kA, 42) == 42 && vcs_env::intClamped(kA, 999, 0, 100) == 999 &&
                      std::abs(vcs_env::doubleOr(kA, 1.5) - 1.5) < 1e-9;

            // "0" vs "00" vs "1" vs "2" vs "yes"
            EnvGuard::setVar(kA, "0");
            ok = ok && vcs_env::isSet(kA) && !vcs_env::defaultOn(kA) && vcs_env::off(kA) && !vcs_env::nonZero(kA) &&
                 !vcs_env::is1(kA) && vcs_env::opt(kA) == false && vcs_env::optExact(kA) == false;

            EnvGuard::setVar(kA, "00");
            ok = ok && !vcs_env::defaultOn(kA) && vcs_env::off(kA) && !vcs_env::nonZero(kA) &&
                 vcs_env::flagExact(kA, false) && vcs_env::optExact(kA) == true && vcs_env::optBool(kA) == false;

            EnvGuard::setVar(kA, "false");
            ok = ok && !vcs_env::defaultOn(kA) && vcs_env::off(kA) && !vcs_env::nonZero(kA) &&
                 vcs_env::optBool(kA) == false && vcs_env::optExact(kA) == false;

            EnvGuard::setVar(kA, "OFF");
            ok = ok && !vcs_env::defaultOn(kA) && vcs_env::flag(kA, true) == false;

            EnvGuard::setVar(kA, "2");
            ok = ok && vcs_env::defaultOn(kA) && vcs_env::nonZero(kA) && !vcs_env::is1(kA) && vcs_env::firstIs(kA, '2') &&
                 vcs_env::intClamped(kA, 0, 10, 50) == 10 && vcs_env::ulongOr(kA, 9) == 2u;

            EnvGuard::setVar(kA, "150");
            ok = ok && vcs_env::is1(kA) && vcs_env::intOr(kA, 0) == 150 && vcs_env::intClamped(kA, 0, 10, 100) == 100 &&
                 vcs_env::int64Or(kA, 0) == 150 && vcs_env::optInt(kA) == 150;

            EnvGuard::setVar(kB, "alpha,beta,gamma");
            EnvGuard::setVar(kC, "3.25");
            ok = ok && vcs_env::inList(kB, "beta") && !vcs_env::inList(kB, "bet") && !vcs_env::inList(kB, "") &&
                 vcs_env::equalsAny(kC, {"1", "3.25"}) == true && vcs_env::equalsAny(kC, {"1", "2"}) == false &&
                 std::abs(vcs_env::optDouble(kC).value_or(0.0) - 3.25) < 1e-9 &&
                 vcs_env::firstNonEmpty({nullptr, "VCS_SELFTEST_UNSET_ZZ", kB, kC}) == "alpha,beta,gamma";

            // Invalid numeric / overflow / negative unsigned inputs must reject cleanly without UB
            EnvGuard::setVar(kA, "notanumber");
            ok = ok && !vcs_env::optInt(kA).has_value() && vcs_env::intOr(kA, 77) == 77 &&
                 !vcs_env::optDouble(kA).has_value() && std::abs(vcs_env::doubleOr(kA, 2.5) - 2.5) < 1e-9 &&
                 vcs_env::ulongOr(kA, 99u) == 99u;
            EnvGuard::setVar(kA, "-5");
            ok = ok && vcs_env::ulongOr(kA, 55u) == 55u && vcs_env::intOr(kA, 0) == -5;
            EnvGuard::setVar(kA, "9999999999999999999999999");
            ok = ok && !vcs_env::optInt(kA).has_value() && !vcs_env::optInt64(kA).has_value() &&
                 vcs_env::ulongOr(kA, 123u) == 123u;

            if (!ok)
                ++fails;
            std::fprintf(stderr, "[selftest] %s env-helpers (ok=%d)\n", ok ? "ok  " : "FAIL", int(ok));
            return fails;
        }

        int checkGuestMemoryHelpers(PS2Runtime &runtime)
        {
            uint8_t *ram = runtime.memory().getRDRAM();
            vcs_guest::ExtendedLayout layOff{};
            layOff.streamingEnd = 0u;
            layOff.hdWorldMapped = false;
            layOff.packetHeapMapped = false;
            layOff.packetBufExpanded = false;
            layOff.hdCoronasMapped = false;
            layOff.topReserveBytes = 0u;

            vcs_guest::ExtendedLayout layFull{};
            layFull.streamingEnd = 0x03E00000u; // 30 MB streaming heap at 0x02000000..0x03E00000
            layFull.hdWorldMapped = true;
            layFull.packetHeapMapped = true;
            layFull.packetBufExpanded = true;
            layFull.hdCoronasMapped = true;
            layFull.topReserveBytes = vcs_guest::kNodeOverflowBytes;

            // Base 32 MB RAM & low kernel/wrap checks
            bool boundsOk = !vcs_guest::inRam(0u, 4u, layOff) &&
                            !vcs_guest::inRam(0x0000FFFCu, 4u, layOff) &&
                            vcs_guest::inRam(0x00064040u, 4u, layOff) &&
                            vcs_guest::inRam(0x01FFFFFCu, 4u, layOff) &&
                            !vcs_guest::inRam(0x01FFFFFEu, 4u, layOff) &&
                            !vcs_guest::inRam(0x01FFFFFEu, 4u, layFull) && // never cross 32MB boundary
                            !vcs_guest::inRam(0x02000000u, 4u, layOff) &&
                            !vcs_guest::inRam(0x04000000u, 4u, layOff) &&  // disabled when hdWorldMapped=false
                            !vcs_guest::inSpan(0xFFFFFFFCu, 8u, PS2_RAM_SIZE) &&
                            !vcs_guest::inSpan(0x01000000u, 0u, PS2_RAM_SIZE);

            // >32 MB mapped regions vs unmapped holes
            boundsOk = boundsOk &&
                       vcs_guest::inRam(0x02000000u, 4u, layFull) &&
                       vcs_guest::inRam(0x03DFFFC0u, 64u, layFull) &&
                       !vcs_guest::inRam(0x03DFFFE0u, 64u, layFull) && // crosses streamingEnd
                       !vcs_guest::inRam(0x03E00000u, 4u, layFull) &&  // unmapped hole before 0x04000000
                       vcs_guest::inRam(0x04000000u, 4u, layFull) &&   // kHdWorldBase
                       !vcs_guest::inRam(0x06FFFFFEu, 4u, layFull) &&  // never cross into kPacketHeapBase
                       vcs_guest::inRam(0x07000000u, 4u, layFull) &&   // kPacketHeapBase
                       vcs_guest::inRam(0x07800000u, 4u, layFull) &&   // kPacketBufferBase
                       vcs_guest::inRam(0x07C00000u, 4u, layFull) &&   // kHdCoronasBase
                       !vcs_guest::inRam(0x07C40000u, 4u, layFull) &&  // unmapped gap before 0x07E00000
                       vcs_guest::inRam(0x07E00000u, 4u, layFull) &&   // top EntryInfoNode reserve
                       !vcs_guest::inRam(0x07E29040u, 4u, layFull) &&  // past populated EntryInfoNode reserve
                       !vcs_guest::inRam(0x07FFFFFCu, 8u, layFull) &&
                       !vcs_guest::inRam(0x08000000u, 4u, layFull);

            // KSEG / mirror folding accepts base <32MB mirrors and rejects >32MB mirrors, I/O, VU, GS, invalid high bits
            boundsOk = boundsOk &&
                       vcs_guest::inRamMasked(0x80123400u, 4u, layFull) &&
                       vcs_guest::inRamMasked(0xA0123400u, 4u, layFull) &&
                       vcs_guest::inRamMasked(0x20123400u, 4u, layFull) &&
                       !vcs_guest::inRamMasked(0x82000000u, 4u, layFull) &&
                       !vcs_guest::inRamMasked(0x11008000u, 4u, layFull) &&
                       !vcs_guest::inRamMasked(0x12000000u, 4u, layFull) &&
                       !vcs_guest::inRamMasked(0x40123400u, 4u, layFull);

            // Safe reads/writes & string reading inside RAM scratch slot (including cross-region boundary stop)
            constexpr uint32_t kScratch = 0x01F90000u;
            uint8_t saved[32];
            std::memcpy(saved, ram + kScratch, sizeof(saved));
            const bool rwOk = vcs_guest::writeIn<uint32_t>(ram, kScratch, 0x12345678u) &&
                              vcs_guest::rd32(ram, kScratch) == 0x12345678u &&
                              vcs_guest::rd32(ram, kScratch + 1u) == 0u && // misaligned rd32 -> 0
                              vcs_guest::rd32Masked(ram, (0x80000000u | kScratch) + 1u) == 0u && // misaligned masked -> 0
                              !vcs_guest::writeIn<uint32_t>(ram, kScratch + 2u, 1u) &&
                              vcs_guest::rd16(ram, kScratch) == 0x5678u &&
                              vcs_guest::rd8(ram, kScratch + 3u) == 0x12 &&
                              (vcs_guest::wrf(ram, kScratch + 4u, -3.5f),
                               std::abs(vcs_guest::rdf(ram, kScratch + 4u) + 3.5f) < 1e-6f) &&
                              vcs_guest::rd32Masked(ram, 0x80000000u | kScratch) == 0x12345678u;

            std::memcpy(ram + kScratch + 8u, "VCS_TEST", 9);
            uint8_t savedEdge[8];
            std::memcpy(savedEdge, ram + 0x01FFFFFCu, 8);
            std::memcpy(ram + 0x01FFFFFCu, "ABCD\0\0\0\0", 8);
            const bool strOk = vcs_guest::readCString(ram, 0x80000000u | (kScratch + 8u), 256u, layFull) == "VCS_TEST" &&
                               vcs_guest::readCString(ram, 0x01FFFFFEu, 256u, layFull) == "CD" && // stops at 0x02000000 boundary!
                               vcs_guest::readCString(ram, 0x12000000u, 256u, layFull).empty();
            std::memcpy(ram + 0x01FFFFFCu, savedEdge, 8);
            std::memcpy(ram + kScratch, saved, sizeof(saved));

            const bool guestRamPtrOk = (vcs::memory::guestRam() == nullptr || vcs::memory::guestRam() == ram);
            const bool ok = boundsOk && rwOk && strOk && guestRamPtrOk;
            std::fprintf(stderr, "[selftest] %s guest-helpers (bounds=%d rw=%d str=%d ptr=%d)\n",
                         ok ? "ok  " : "FAIL", int(boundsOk), int(rwOk), int(strOk), int(guestRamPtrOk));
            return ok ? 0 : 1;
        }

        PS2_GUEST_CC void testHookLeaf(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            SET_GPR_U32(ctx, 2, 0xCAFEu);
            ctx->pc = GPR_U32(ctx, 31);
        }

        PS2_GUEST_CC void testHookStep(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t nextPc = GPR_U32(ctx, 4);
            ctx->pc = nextPc ? nextPc : GPR_U32(ctx, 31);
        }

        int checkHookHelpers(PS2Runtime &runtime)
        {
            uint32_t slotA = 0u, slotB = 0u;
            for (uint32_t pc = g_ps2RecompiledFunctionTableBase; pc < g_ps2RecompiledFunctionTableEnd; pc += 4u)
            {
                if (!runtime.hasFunction(pc))
                {
                    if (!slotA)
                        slotA = pc;
                    else
                    {
                        slotB = pc;
                        break;
                    }
                }
            }
            if (!slotA || !slotB)
            {
                std::fprintf(stderr, "[selftest] FAIL hook-helpers (no free slots)\n");
                return 1;
            }

            PS2Runtime::RecompiledFunction orig = &testHookLeaf;
            const bool badMiss = !vcs_hook::tryReplace(runtime, 0x00001000u, &testHookLeaf, orig) && orig == nullptr;
            orig = &testHookLeaf;
            const bool badRep = !vcs_hook::replace(runtime, 0x00001000u, &testHookLeaf, orig, "selftest") && orig == nullptr;

            runtime.registerFunction(slotA, &testHookLeaf);
            runtime.registerFunction(slotB, &testHookStep);
            const bool repOk = vcs_hook::replace(runtime, slotA, &testHookStep, orig, "selftest") &&
                               orig == &testHookLeaf && runtime.lookupFunction(slotA) == &testHookStep;

            R5900Context ctx{};
            R5900Context *const ctxPtr = &ctx;
            uint8_t *ram = runtime.memory().getRDRAM();
            constexpr uint32_t kRa = 0x00222220u;
            const bool callOk = vcs_hook::callGuest(&testHookLeaf, slotA, kRa, ram, ctxPtr, &runtime) &&
                                GPR_U32(ctxPtr, 2) == 0xCAFEu && ctx.pc == kRa;

            // Multi-step continuation via finishGuestCall (slotA transfers mid-chain to slotB -> kRa)
            SET_GPR_U32(ctxPtr, 4, slotB);
            SET_GPR_U32(ctxPtr, 31, kRa);
            ctx.pc = slotA;
            // First step transfers to slotB; clear $a0 so slotB finishes cleanly to $ra.
            testHookStep(ram, ctxPtr, &runtime);
            SET_GPR_U32(ctxPtr, 4, 0u);
            const bool finOk = vcs_hook::finishGuestCall(kRa, ram, ctxPtr, &runtime) && ctx.pc == kRa;

            // Verify unified CheckpointDefer routes directly into EeScheduler::checkpointDeferDepth().
            EeScheduler &sched = runtime.eeScheduler();
            R5900Context bindCtx{};
            sched.bindMainContextForSyscall(bindCtx, ram);
            bool deferOk = sched.checkpointDeferDepth() == 0u;
            {
                vcs_hook::CheckpointDefer defer(true);
                deferOk = deferOk && sched.checkpointDeferDepth() == 1u;
                defer.popNow();
                deferOk = deferOk && sched.checkpointDeferDepth() == 0u;
            }
            deferOk = deferOk && sched.checkpointDeferDepth() == 0u;

            const bool prevUnwind = g_checkpointUnwind;
            g_checkpointUnwind = true;
            const bool unwindOk = !vcs_hook::callGuest(&testHookLeaf, slotA, kRa, ram, ctxPtr, &runtime) &&
                                  !vcs_hook::callGuest(&testHookLeaf, slotA, kRa, nullptr, ctxPtr, &runtime) &&
                                  !vcs_hook::callGuest(&testHookLeaf, slotA, 0u, ram, ctxPtr, &runtime) &&
                                  !vcs_hook::finishGuestCall(kRa, ram, ctxPtr, &runtime) &&
                                  !vcs_hook::finishGuestCall(0u, ram, ctxPtr, &runtime);
            g_checkpointUnwind = prevUnwind;

            runtime.registerFunction(slotA, nullptr);
            runtime.registerFunction(slotB, nullptr);

            const bool ok = badMiss && badRep && repOk && callOk && finOk && deferOk && unwindOk;
            std::fprintf(stderr, "[selftest] %s hook-helpers (miss=%d rep=%d call=%d fin=%d defer=%d unwind=%d)\n",
                         ok ? "ok  " : "FAIL", int(badMiss && badRep), int(repOk), int(callOk), int(finOk),
                         int(deferOk), int(unwindOk));
            return ok ? 0 : 1;
        }

        // [gta-recomp][sa] Task 3.2 Seam 1 & 2: unified EeScheduler checkpoint deferral and idleStep.
        int checkSchedulerDeferAndIdle(PS2Runtime &runtime)
        {
            uint8_t *ram = runtime.memory().getRDRAM();
            R5900Context ctx{};
            EeScheduler &sched = runtime.eeScheduler();
            auto resetSched = [&]() {
                sched.reset(ram, ctx);
                sched.bindMainContextForSyscall(ctx, ram);
            };
            resetSched();

            // 1) Deferral suppresses a pending external event, nested depth holds until final resume, then fires.
            sched.postEvent(EeEvent{EeEventType::ExternalWake, 1u, 1u});
            sched.deferCheckpoints();
            sched.deferCheckpoints();
            const bool nestedDepthOk = sched.checkpointDeferDepth() == 2u;
            const bool suppressed1 = !sched.checkpointDue(32u);
            sched.resumeCheckpoints();
            const bool stillSuppressed = sched.checkpointDeferDepth() == 1u && !sched.checkpointDue(32u);
            sched.resumeCheckpoints();
            const bool resumedFires = sched.checkpointDeferDepth() == 0u && sched.checkpointDue(32u);

            // 2) Stop request unwinds immediately even while deferred.
            resetSched();
            sched.deferCheckpoints();
            sched.requestStop();
            const bool stopImmediateOk = sched.checkpointDue(32u);

            // 3) Deadline reached while deferred latches m_checkpointPending and fires on first check after resume.
            resetSched();
            sched.deferCheckpoints();
            const uint64_t nextDeadline = sched.fastClock().deadline->load(std::memory_order_acquire);
            sched.fastClock().cycle = nextDeadline;
            const bool deadlineDeferred = !sched.checkpointDue(32u);
            sched.resumeCheckpoints();
            const bool deadlineLatched = sched.checkpointDue(32u);

            // 4) idleStep(false, 100u) advances by 100 * (294912000 / 1000000) = 29400 cycles when below deadline,
            //    and latches m_checkpointPending without advancing past the deadline when at/past it.
            resetSched();
            const uint64_t c0 = sched.fastClock().cycle;
            const bool steppedAdv = sched.idleStep(false, 100u);
            const uint64_t c1 = sched.fastClock().cycle;
            const bool idleAdvanceOk = steppedAdv && (c1 - c0) == 29400ull;

            const uint64_t dl = sched.fastClock().deadline->load(std::memory_order_acquire);
            sched.fastClock().cycle = dl;
            const bool steppedDl = sched.idleStep(false, 100u);
            const bool idleAtDeadlineOk = steppedDl && sched.fastClock().cycle == dl && sched.checkpointDue(0u);

            // 5) idleStep(true, 50000u) returns promptly when stop is requested (must not sleep 50 ms).
            resetSched();
            sched.requestStop();
            const auto t0 = ps2x::hostNow();
            const bool steppedRt = sched.idleStep(true, 50000u);
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(ps2x::hostNow() - t0).count();
            const bool idleRealTimeStopOk = steppedRt && elapsedMs < 20;

            // Reset scheduler cleanly for subsequent tests / boot.
            resetSched();

            const bool ok = nestedDepthOk && suppressed1 && stillSuppressed && resumedFires &&
                            stopImmediateOk && deadlineDeferred && deadlineLatched &&
                            idleAdvanceOk && idleAtDeadlineOk && idleRealTimeStopOk;
            std::fprintf(stderr,
                         "[selftest] %s scheduler-defer-idle (nested=%d sup=%d resume=%d stop=%d latch=%d adv=%d dl=%d rt=%d)\n",
                         ok ? "ok  " : "FAIL", int(nestedDepthOk), int(suppressed1 && stillSuppressed),
                         int(resumedFires), int(stopImmediateOk), int(deadlineDeferred && deadlineLatched),
                         int(idleAdvanceOk), int(idleAtDeadlineOk), int(idleRealTimeStopOk));
            return ok ? 0 : 1;
        }

        // [gta-recomp][sa] Task 3.2 Seam 3: vcs::loading pure policy predicates and state toggles.
        int checkLoadingPolicy()
        {
            const bool saveMsgOk =
                vcs::loading::shouldFastSkipSaveMessage(0x003BA5D8u, true, 39) &&
                vcs::loading::shouldFastSkipSaveMessage(0x003BA618u, true, 0) &&
                vcs::loading::shouldFastSkipSaveMessage(0x003BA6F8u, true, 69) &&
                !vcs::loading::shouldFastSkipSaveMessage(0x003BA788u, true, 69) &&
                !vcs::loading::shouldFastSkipSaveMessage(0x003BA840u, true, 69) &&
                !vcs::loading::shouldFastSkipSaveMessage(0x003BA5D8u, false, 39) &&
                !vcs::loading::shouldFastSkipSaveMessage(0x003BA5D8u, true, -1) &&
                !vcs::loading::shouldFastSkipSaveMessage(0x0021E558u, true, 10);

            const bool pollDelayOk =
                vcs::loading::isPollDelayCaller(0x00241208u, 1000u) &&
                vcs::loading::isPollDelayCaller(0x002A63F8u, 1000u) &&
                vcs::loading::isPollDelayCaller(0x002A6408u, 1000u) &&
                vcs::loading::isPollDelayCaller(0x002207F8u, 1000u) &&
                vcs::loading::isPollDelayCaller(0x00221398u, 1000u) &&
                vcs::loading::isPollDelayCaller(0x00221508u, 1000u) &&
                !vcs::loading::isPollDelayCaller(0x00241208u, 0u) &&
                !vcs::loading::isPollDelayCaller(0x00241208u, 50000u) &&
                !vcs::loading::isPollDelayCaller(0x001892B0u, 1000u);

            const bool prevFast = vcs::loading::fastLoadingScreens();
            vcs::loading::setFastLoadingScreens(false);
            const bool offOk = !vcs::loading::fastLoadingScreens();
            vcs::loading::setFastLoadingScreens(true);
            const bool onOk = vcs::loading::fastLoadingScreens();
            vcs::loading::setFastLoadingScreens(prevFast);

            const bool stateOk = offOk && onOk && !vcs::loading::screenUp();
            const bool ok = saveMsgOk && pollDelayOk && stateOk;
            std::fprintf(stderr, "[selftest] %s loading-policy (msg=%d poll=%d state=%d)\n",
                         ok ? "ok  " : "FAIL", int(saveMsgOk), int(pollDelayOk), int(stateOk));
            return ok ? 0 : 1;
        }
    }

    bool runSelfTest(PS2Runtime &runtime)
    {
        if (!std::getenv("VCS_SELFTEST"))
            return true;
        struct Case
        {
            uint64_t a, b;
        };
        const Case cases[] = {
            {100, 7}, {65521ull * 3 + 5, 65521}, {0xFFFFFFFFull, 65521}, {0x123456789ABCDEFull, 65521},
            {0xFFFFFFFFFFFFFFFFull, 3}, {0x100000000ull, 0x10001}, {0x8000000000000000ull, 0xFFFFFFFFull},
            {12345678901234ull, 987654321ull},
        };
        int failures = 0;
        for (const Case &c : cases)
        {
            const uint64_t div = call2(runtime, FUN_00443c30_0x443c30, 0x00443C30u, c.a, c.b);
            const uint64_t mod = call2(runtime, FUN_00444200_0x444200, 0x00444200u, c.a, c.b);
            const uint64_t mul = call2(runtime, FUN_00443bc8_0x443bc8, 0x00443BC8u, c.a, c.b);
            const bool ok = div == c.a / c.b && mod == c.a % c.b && mul == c.a * c.b;
            failures += ok ? 0 : 1;
            std::fprintf(stderr, "[selftest] %s %llx,%llx: udiv %llx (%llx) umod %llx (%llx) mul %llx (%llx)\n",
                         ok ? "ok  " : "FAIL", (unsigned long long)c.a, (unsigned long long)c.b,
                         (unsigned long long)div, (unsigned long long)(c.a / c.b),
                         (unsigned long long)mod, (unsigned long long)(c.a % c.b),
                         (unsigned long long)mul, (unsigned long long)(c.a * c.b));
        }
        // RenderWare's clip-flag helper (0x32E508: VCLIPw.xyz on a clip-space vertex, the flags read back from vi18):
        // bit 0 x > +|w|, bit 1 x < -|w|, then y, z. The recompiler had + / - swapped and compared with w, not |w|, so
        // the Im3D line clipper cut lines at the wrong plane (the plane trails across the screen, game-internals.md 6k)
        {
            struct ClipCase
            {
                float v[4];
                uint32_t flags;
            };
            const ClipCase clipCases[] = {
                {{2, 0, 0, 1}, 0x01},     {{-2, 0, 0, 1}, 0x02},     {{0, 2, 0, 1}, 0x04},  {{0, -2, 0, 1}, 0x08},
                {{0, 0, 2, 1}, 0x10},     {{0, 0, -2, 1}, 0x20},     {{0.5f, 0, 0, 1}, 0},  {{0.5f, -0.5f, 0, -1}, 0},
                {{2, -3, 0.5f, -1}, 0x09}, {{-2, 3, -4, -1}, 0x26}, {{1, 0, 0, 0}, 0x01},  {{0, 0, 0, 0}, 0},
            };
            constexpr uint32_t kScratch = 0x01F80000u; // free before boot
            uint8_t *rdram = runtime.memory().getRDRAM();
            for (const ClipCase &c : clipCases)
            {
                std::memcpy(rdram + kScratch, c.v, sizeof(c.v));
                const uint32_t got = static_cast<uint32_t>(call2(runtime, FUN_0032e508_0x32e508, 0x0032E508u, kScratch, 0));
                const bool ok = got == c.flags;
                failures += ok ? 0 : 1;
                std::fprintf(stderr, "[selftest] %s vclip (%g, %g, %g, %g): flags %02x (%02x)\n", ok ? "ok  " : "FAIL", c.v[0],
                             c.v[1], c.v[2], c.v[3], got, c.flags);
            }
        }
        // GS host->local PSMT8 upload, then T8 reads must give back the linear input
        // (VCS_SELFTEST_XTX=<loading screen .XTX>: 512x512 indices at 0x4B0).
        if (const char *xtx = std::getenv("VCS_SELFTEST_XTX"))
        {
            std::vector<uint8_t> file;
            if (FILE *f = std::fopen(xtx, "rb"))
            {
                file.resize(263372);
                file.resize(std::fread(file.data(), 1, file.size(), f));
                std::fclose(f);
            }
            if (file.size() >= 0x4B0 + 512 * 512)
            {
                std::vector<uint8_t> vram(4u << 20u);
                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                GSTransferCommand t{};
                t.bitbltbuf.dbp = 8960;
                t.bitbltbuf.dbw = 8;
                t.bitbltbuf.dpsm = GS_PSM_T8;
                t.trxreg.rrw = 512;
                t.trxreg.rrh = 512;
                t.direction = 0;
                gs.BeginTransfer(t);
                gs.UploadImage(file.data() + 0x4B0, 512 * 512);
                int bad = 0;
                for (uint32_t y = 0; y < 512; ++y)
                    for (uint32_t x = 0; x < 512; ++x)
                        if (gs.ReadVram(GS_PSM_T8, 8960, 8, x, y) != file[0x4B0 + y * 512 + x] && bad++ < 4)
                            std::fprintf(stderr, "[selftest] T8 mismatch at %u,%u: read %u want %u\n", x, y,
                                         gs.ReadVram(GS_PSM_T8, 8960, 8, x, y), file[0x4B0 + y * 512 + x]);
                std::fprintf(stderr, "[selftest] T8 upload/read round trip: %d mismatches\n", bad);
                failures += bad ? 1 : 0;
            }
        }
        failures += checkMmi();
        failures += checkSetupThread(runtime);
        failures += checkFpu(runtime);
        failures += checkGpuComputeIndirect();
        failures += checkTexKeying();
        failures += checkTex1Mips();
        failures += checkGsStageBatchAndHold(runtime);
        failures += checkIoPcRules(runtime);
        failures += checkPresentDedupAndVkCache();
        failures += checkVu1Untimed(runtime);
        failures += checkFunctionTableSplit(runtime);
        failures += checkFsrUpscaler();
        failures += checkEnvHelpers();
        failures += checkGuestMemoryHelpers(runtime);
        failures += checkHookHelpers(runtime);
        failures += checkSchedulerDeferAndIdle(runtime);
        failures += checkLoadingPolicy();
        std::fprintf(stderr, "[selftest] %d failure(s)\n", failures);
        return failures == 0;
    }
}
