// The native world draw (vcs_hle_world.cpp) as the RSL world draws (vcs_rsl_world.cpp) use it: a world packet's mesh -
// its content key and converted vertices - kept with a recorded geometry block so a replay needs neither the hashing nor
// the conversion. Both are per thread and cover one MSCAL.
#pragma once

#include <cstdint>
#include <vector>

namespace vcs::hleworld
{
    struct WorldMesh
    {
        bool valid = false;
        uint64_t key = 0;
        uint32_t count = 0;
        // [perf] Top-relative VU1 vertex ranges consumed only on capture or VU1 fallback:
        // uv/col are unused when replay supplies WorldMesh; pos is also unused when 52.x != 0xE9 (no clipTest).
        uint16_t relPosBase = 0, relUvBase = 0, relColBase = 0;
        bool topMasked = false;
        bool skipPosOnReplay = false;
        std::vector<uint8_t> vertices; // count x 32 bytes (vs_world's layout)
    };

    // the next world packet the native handler draws stores its mesh here (it is marked valid when it does)
    void setMeshCapture(WorldMesh *capture);
    // the next world packet takes its mesh from here when it has the same vertex count (the replay of the same block)
    // and may invoke `onFallback(fallbackCtx)` before letting the VU1 interpreter run if skipped unpacks must be restored.
    using ReplayFallbackFn = void (*)(void *);
    void setMeshHint(const WorldMesh *hint, ReplayFallbackFn onFallback = nullptr, void *fallbackCtx = nullptr);
}
