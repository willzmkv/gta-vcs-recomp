// Draw distances and the population as settings (docs/game-internals.md 9h) - Project2DFX's DrawDistance and the
// limit adjuster's pools, done the game's own way. Five sliders on Graphics > Distance and population, 0 (the game's
// own) to 100 (the most), as GTA IV's: view distance, detail distance, population distance, vehicle density,
// pedestrian density.
//
// View distance. VCS draws its entities (objects, the ped crowds, anything with a model info and LOD distances) as VC
// does: CRenderer's SetupEntityVisibility (FUN_0035EFD8) picks a model's atomic by `distance < lodDistance[i] *
// LODDistMultiplier` (GetAtomicFromDistance FUN_003A52F8, GetLargestLodDistance FUN_003A5380; the model info's LOD
// distances at +0x2C, its atomics at +0x28), fades it in past the last one and has it streamed 50 m before. The camera's
// LODDistMultiplier (0x6F4CAC, camera +0x7DC) is rebuilt every frame in CCamera::Process (FUN_00378DD8): 70 / FOV, more
// above 55 m, at most 2, copied to GenerationDistMultiplier (+0x7D0: the population's distances), then times
// CRenderer::ms_lodDistScale (0x4887F8) - a constant 1.0 that nothing writes and only CCamera::Process reads. Writing the
// view factor there before each CCamera::Process scales every entity's draw (and stream) distance and nothing else; the
// game's 1.0 at 0. The city itself (the streamed sectors, game/vcs_world.cpp) has no distance LOD.
//
// Detail distance. The last of a model's LOD distances is where it stops being drawn (the view distance), the ones
// before it where it changes to a less detailed atomic. GetAtomicFromDistance (a leaf) is done here when the two
// settings differ: the earlier distances times detail / view, at most the last one. The game's own code when they match.
//
// Population distance. GenerationDistMultiplier is read by seven functions: cars made 100-160 x and removed past 160 x
// (FUN_00430290, FUN_00433378), peds made 35-60 x and removed past 51-65 x (FUN_002AFE80, FUN_002B0200), the vehicles'
// LOD and fade distances 60-150 x (FUN_0036EBF8, VC's CVisibilityPlugins), FUN_003DA070 and FUN_003F29D8. The game
// thread runs them in CGame::Process and the render's setup, never inside CCamera::Process, which writes the value: the
// first of them after a CCamera::Process takes the fresh value as the frame's base (-1 written before CCamera::Process:
// still -1 means it wrote none and the previous base stays), and each of them, at its entry, writes the base times its
// own factor - the setting's for the traffic, at most 2 for the peds (small, gone in the fog, the costliest to simulate).
// Nothing is written while both factors are 1 from the start.
//
// Density. The numbers of cars and peds are the zone's density times the scripts' multipliers (0x48A968 cars,
// 0x487FF8 peds: missions set them) times two constants the PS2 version keeps low - 0x48A680 cars 0.7, 0x48A67C peds
// 0.4 (as VC's CarNumberMultiplier / PedNumberMultiplier) - capped by MaxNumberOfCarsInUse 0x48A9A8 (16) and the peds'
// 0x488004 / 0x488008 (25 / 30); GenerateRandomCars also stops at 30 random cars (a constant in the code, patched to 127
// in game/vcs/overrides.toml). The settings scale the constants and the caps by the density times the population
// distance squared (the same density over the larger area); the scripts' multipliers stay theirs. The caps share the
// pools: VCS has room for 70 peds and 40 vehicles (CPools::Initialise FUN_00288100); with the streaming heap in the upper
// memory (game/vcs_memory.h: the main heap keeps the 5.4 MB) the pools are built for 280 / 200 instead (their
// constructors FUN_00478F28 / FUN_00478FC0, called only from there, given the larger size).
//
// Traffic far away (game-internals.md 9h, random traffic): offscreen cars are kept within 60 m x the population factor
// (patched constants read from 0x7FF40..), the spot finder's node list moves ahead along its direction, and the road
// classes' spawn chances scale with the number of cars wanted.
#include "game/vcs_distance.h"
#include "game/vcs_distant.h"

#include "game/vcs_memory.h"
#include "game/vcs_spawnguard.h"
#include "game/vcs_world_hd.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "settings/settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

namespace vcs::distance
{
    namespace
    {
        constexpr uint32_t kCameraProcess = 0x00378DD8u; // CCamera::Process
        constexpr uint32_t kLodDistScale = 0x004887F8u;  // CRenderer::ms_lodDistScale (1.0)
        constexpr uint32_t kLodMultiplier = 0x006F4CACu; // TheCamera.LODDistMultiplier (camera 0x6F44D0 + 0x7DC)
        constexpr uint32_t kGenMultiplier = 0x006F4CA0u; // TheCamera.GenerationDistMultiplier (+0x7D0)
        constexpr uint32_t kCameraPos = 0x006F3C00u;     // the renderer's camera position
        constexpr uint32_t kCameraFront = 0x006F44E0u;   // TheCamera's matrix: forward (+0x10)
        constexpr uint32_t kAtomicFromDistance = 0x003A52F8u; // CBaseModelInfo::GetAtomicFromDistance (leaf)
        constexpr uint32_t kLargestLodDistance = 0x003A5380u; // CBaseModelInfo::GetLargestLodDistance (leaf)

        // Call-site return addresses of GetLargestLodDistance:
        // 1. SetupEntityVisibility 330m clamp:
        constexpr uint32_t kSetupEntityVisibility330ClampReturn = 0x0035F5ECu;
        // 2. SetupEntityVisibility prefetch (no fade / fade):
        constexpr uint32_t kSetupEntityVisibilityPrefetchNoFadeReturn = 0x0035F7A0u;
        constexpr uint32_t kSetupEntityVisibilityPrefetchWithFadeReturn = 0x0035F8BCu;
        // 3. SetupBigBuildingVisibility prefetch (no fade / fade):
        constexpr uint32_t kSetupBigBuildingPrefetchNoFadeReturn = 0x0035FA70u;
        constexpr uint32_t kSetupBigBuildingPrefetchWithFadeReturn = 0x0035FAA0u;

        // Call-site return addresses of GetAtomicFromDistance and GetAtomicFromDistanceWithFlags in SetupEntityVisibility:
        constexpr uint32_t kSetupEntityVisibilityAtomicReturn = 0x0035F64Cu;
        constexpr uint32_t kSetupEntityVisibilityFlagsReturn = 0x0035F7E4u;

        // the functions that read GenerationDistMultiplier (not FUN_00219898: its +0x7D0 is a ped's); the first two are
        // the peds'
        constexpr uint32_t kGenReaders[] = {0x002AFE80u, 0x002B0200u, 0x0036EBF8u, 0x003DA070u, 0x003F29D8u, 0x00430290u, 0x00433378u};
        constexpr size_t kReaderCount = sizeof(kGenReaders) / sizeof(kGenReaders[0]);
        constexpr size_t kPedReaders = 2;
        constexpr float kMaxPedDistance = 5.0f;        // real peds reach up to ~300-325 m at population slider 100
        constexpr float kMaxPedDensityDistance = 2.2f; // pool cap scaling factor so ped slots stay balanced with car drivers

        constexpr uint32_t kCarNumber = 0x0048A680u; // float, 0.7
        constexpr uint32_t kPedNumber = 0x0048A67Cu; // float, 0.4
        constexpr uint32_t kMaxCars = 0x0048A9A8u;   // int, 16
        constexpr uint32_t kMaxPeds = 0x00488004u;   // int, 25
        constexpr uint32_t kMaxPedsB = 0x00488008u;  // int, 30
        constexpr uint32_t kRandomCars = 0x0048A96Cu, kPeds = 0x004CD550u; // the counts the caps are compared with
        // guest RAM the patched GenerateOneRandomCar / vehicle removal read their offscreen distances from (60, 90, 70 m;
        // game/vcs/overrides.toml) - the EE kernel's area below the game, next to vcs_physics_timing's 0x7FF00..0x7FF0C
        constexpr uint32_t kOffscreenSlots = 0x0007FF40u;
        constexpr uint32_t kCarTries = 0x0007FF54u; // GenerateRandomCars' loop counter (game/vcs/overrides.toml; 4: six tries)
        constexpr uint32_t kRoadDensity = 0x00487498u; // bytes: a road density class's spawn chance (0, 4, 7, 15)

        constexpr uint32_t kPedPoolCtor = 0x00478F28u, kCarPoolCtor = 0x00478FC0u;   // (memory, size, name)
        constexpr uint32_t kPedPoolReturn = 0x00288144u, kCarPoolReturn = 0x00288168u; // their calls in FUN_00288100
        constexpr uint32_t kPedPool = 0x00487A94u, kCarPool = 0x00487A98u;           // CPool *: +8 size
        // Realistic Open Limit Adjuster (OLA) pools for Vice City:
        // 240 peds (PC GTA VC was 140) and 140 vehicles (PC GTA VC was 110)
        constexpr uint32_t kLargePeds = 240u, kLargeCars = 140u;
        constexpr uint32_t kCarsKept = 25u; // vehicle slots left for missions, parked cars, the player's
        constexpr uint32_t kPedsKept = 35u; // ped slots left for missions and the player, besides a driver a car

        PS2Runtime::RecompiledFunction g_original = nullptr, g_pedPoolCtor = nullptr, g_carPoolCtor = nullptr;
        PS2Runtime::RecompiledFunction g_atomicFromDistance = nullptr, g_func3A53E0 = nullptr, g_largestLodDistance = nullptr;
        PS2Runtime::RecompiledFunction g_setupEntityVisibility = nullptr;
        PS2Runtime::RecompiledFunction g_storeCarLightShadow = nullptr;
        PS2Runtime::RecompiledFunction g_renderHeadLightBeams = nullptr;
        PS2Runtime::RecompiledFunction g_process2dEffects = nullptr;

        constexpr uint32_t kFunc3A53E0 = 0x003A53E0u;
        constexpr uint32_t kSetupEntityVisibility = 0x0035EFD8u;
        constexpr uint32_t kStoreCarLightShadow = 0x002E1140u;
        constexpr uint32_t kRenderHeadLightBeams = 0x002E23A0u;
constexpr uint32_t kProcess2dEffects = 0x003C35A8u;
 
        // Frustum triangle hook (ScanSectorList_FrustumTriangle / FUN_0035DEA8) - extends on-foot frustum from 300m
        constexpr uint32_t kScanFrustumTriangle = 0x0035DEA8u;
        PS2Runtime::RecompiledFunction g_origScanFrustumTriangle = nullptr;
 
        PS2Runtime::RecompiledFunction g_readers[kReaderCount] = {};
        std::atomic<uint32_t> g_statClamp330Bypasses{0};
        std::atomic<uint32_t> g_statPrefetchLookahead{0};
        std::atomic<uint32_t> g_statSectorLookaheads{0};
        std::atomic<uint32_t> g_statPropsBoosted{0};
        std::atomic<float> g_cameraSpeed{0.0f};
        float g_lastCamX = 0.0f, g_lastCamY = 0.0f;
        bool g_lastCamInit = false;
        // percent of the game's: object draw distance (view), detail distance, population distance, densities
        std::atomic<int> g_view{100}, g_detail{100}, g_population{100}, g_traffic{100}, g_pedestrians{100};
        uint8_t *g_rdram = nullptr;
        // the population distance on GenerationDistMultiplier (game thread only): CCamera::Process has run since the last
        // reader; the value is ours to keep (a factor other than 1 since); the game's value this frame (unscaled)
        bool g_genFresh = false, g_genTouched = false;
        float g_genBase = 1.0f;
        constexpr float kGenUnwritten = -1.0f; // written before CCamera::Process: still there = it wrote none this frame

        // The spawn rings (2026-11-12, the player: "few people and few cars on the streets at 100", then "they spawn in
        // front of me"). With the population distance at its most every new ped stood 175-300 m away in view (the game's
        // 35-60 x a factor of 5) or 22-44 m out of view, every new car in view 300-480 m away, and the far peds - alive out
        // to ~325 m - held every slot of the cap: in view within 50 m 1.1-1.4 peds against the PS2's 10 (Little Havana /
        // the police station, noon). Bringing the rings in view near filled the street but made peds and cars appear in
        // plain sight (55-160 m), so what spawns in view stays far, and the street near the player fills from out of view:
        // peds there at the game's 10-20 m (g_pedOutK), the crowd at its cap recycling its farthest ped (trimCrowd), the
        // camera-cut fill (a new picture) within kFillInViewK. Knobs for a test: VCS_CAR_RINGS (n > 1: the car spawner's
        // distance cycles over n rings from the game's own out to the population distance - in view, so cars appear),
        // VCS_PED_INVIEW_K (k > 0: peds in view made within k x the game's distance), VCS_PED_OUT_K (0: the population
        // distance's, as before), VCS_PED_INVIEW_MIN. All of them are the game's own at population distance 0.
        float envFloat(const char *name, float fallback)
        {
            const char *v = std::getenv(name);
            return v && *v ? static_cast<float>(std::atof(v)) : fallback;
        }
        const int g_carRings = static_cast<int>(envFloat("VCS_CAR_RINGS", 1.0f));
        const float g_pedOutK = envFloat("VCS_PED_OUT_K", 1.0f);
        const float g_pedInMin = envFloat("VCS_PED_INVIEW_MIN", 55.0f);
        const float g_pedInMaxK = envFloat("VCS_PED_INVIEW_K", 0.0f);
        // (2026-11-13) The in-view ring is far (105-200 m with the population distance at its most) and nothing in view
        // nearer than 250 m is ever recycled: the new peds piled up in one band far down the street the player looks
        // along while the street near them stayed thin (the player's picture: "concentrated there, not spread over the
        // streets"). So the ring out of view reaches VCS_PED_OUT_FAR_K x the game's 20 m: the side streets and the ones
        // behind fill too (at the player's spot: 49-57 -> 41-43 in view within 200 m, the total kept at ~140).
        // VCS_PED_INVIEW_CAP=n closes the in-view ring while n peds stand in view beyond 90 m - off: the game makes
        // nearly all its peds through the in-view ring, and with it closed (n = 20) the city kept 40 peds of 140.
        const int g_pedInViewCap = static_cast<int>(envFloat("VCS_PED_INVIEW_CAP", 0.0f));
        const float g_pedOutFarK = envFloat("VCS_PED_OUT_FAR_K", 3.0f);
        constexpr float kFillInViewK = 1.5f; // the camera-cut fill's farthest in view (the picture is new then)
        // Crowd bands (docs/CROWD_BANDS_PLAN.md, the player's plan, 2026-11-13): with the population raised, few real peds -
        // VCS_CROWD_NEAR within 100 m, VCS_CROWD_MID at 100-200 m - and the decorative walkers from 200 m out
        // (realPedOuterRadius). No ring in view (a ped made there is seen standing up) but the camera-cut fill's; out of
        // view the ring goes to the band that is short; past 210 m a ped becomes a walker in view, fades out of view
        // (trimBands); walkers coming in become real peds (the handover). Graphics > Distance and population > Crowd bands
        // (world.crowd_bands, VCS_CROWD_BANDS; off).
        std::atomic<bool> g_bands{false};
        const int g_bandNearBase = static_cast<int>(envFloat("VCS_CROWD_NEAR", 25.0f));
        const int g_bandMidBase = static_cast<int>(envFloat("VCS_CROWD_MID", 15.0f));
        constexpr float kBandNear = 100.0f, kBandEdge = 200.0f, kBandOut = 210.0f, kBandMidSpawn = 155.0f, kBandMidFade = 120.0f;
        constexpr float kBandAdoptMax = 450.0f; // past it a ped in view is a few pixels: faded, not made a walker
        std::atomic<uint32_t> g_births{0}; // popview's births= (the ped count's rises, once a game frame)
        uint32_t g_carRing = 0;
        float g_carSpawnK = 1.0f; // the car spawner's factor this call (the node list's shift follows it)

        // the game's constants, read once
        bool g_haveDefaults = false;
        float g_carNumber = 0.7f, g_pedNumber = 0.4f;
        int32_t g_maxCars = 16, g_maxPeds = 25, g_maxPedsB = 30;
        uint8_t g_roadDensity[4] = {0, 4, 7, 15};

        float rdf(uint32_t addr)
        {
            float f;
            std::memcpy(&f, g_rdram + (addr & PS2_RAM_MASK), 4);
            return f;
        }
        int32_t rd32(uint32_t addr)
        {
            int32_t v;
            std::memcpy(&v, g_rdram + (addr & PS2_RAM_MASK), 4);
            return v;
        }
        uint16_t rd16(uint32_t addr)
        {
            uint16_t v;
            std::memcpy(&v, g_rdram + (addr & PS2_RAM_MASK), 2);
            return v;
        }
        uint8_t rd8(uint32_t addr)
        {
            return g_rdram[addr & PS2_RAM_MASK];
        }
        uint64_t rd64(uint32_t addr)
        {
            uint64_t v;
            std::memcpy(&v, g_rdram + (addr & PS2_RAM_MASK), 8);
            return v;
        }
        void wrf(uint32_t addr, float f) { std::memcpy(g_rdram + (addr & PS2_RAM_MASK), &f, 4); }
        void wr32(uint32_t addr, int32_t v) { std::memcpy(g_rdram + (addr & PS2_RAM_MASK), &v, 4); }
        void wr16(uint32_t addr, uint16_t v) { std::memcpy(g_rdram + (addr & PS2_RAM_MASK), &v, 2); }
        void wr8(uint32_t addr, uint8_t v) { g_rdram[addr & PS2_RAM_MASK] = v; }
        void wr64(uint32_t addr, uint64_t v) { std::memcpy(g_rdram + (addr & PS2_RAM_MASK), &v, 8); }

        uint32_t poolSize(uint32_t global)
        {
            const uint32_t pool = static_cast<uint32_t>(rd32(global));
            return pool ? static_cast<uint32_t>(rd32(pool + 8u)) : 0u;
        }

        float percent(const std::atomic<int> &v) { return static_cast<float>(v.load(std::memory_order_relaxed)) / 100.0f; }
        float carDistance() { return percent(g_population); }
        // Real pedestrians scale with the population distance slider up to kMaxPedDistance (~300-325 m at slider 100),
        // independent of decorative distant crowds (which only appear beyond realPedOuterRadius()).
        float pedDistance()
        {
            const float p = percent(g_population);
            return p <= 1.0f ? p : std::min(1.0f + (p - 1.0f) * 2.0f, kMaxPedDistance);
        }
        float pedDensityDistance() { return std::min(pedDistance(), kMaxPedDensityDistance); }
        bool bandsOn() { return g_bands.load(std::memory_order_relaxed) && pedDistance() > 1.0f; }

        // a random ped on foot that the crowd's numbers count: the population's own (+0x8F4 1), not in a vehicle, not dying
        // or dead (0x37, 0x39, 0x3A), not fading out (+0x1CC bit 31)
        bool crowdPed(uint32_t ped)
        {
            const int32_t state = rd32(ped + 0x8C4u);
            return rd32(ped + 0x8F4u) == 1 && state != 0x37 && state != 0x39 && state != 0x3A && rd32(ped + 0x538u) == 0;
        }
        bool fadingOut(uint32_t ped) { return (rd32(ped + 0x1CCu) & 0x80000000) != 0; }

        // the crowd's peds by band (2D from the camera)
        struct Bands
        {
            int nearCount = 0, midCount = 0, outCount = 0, fading = 0;
        };
        Bands countBands()
        {
            Bands bands;
            const uint32_t pool = static_cast<uint32_t>(rd32(kPedPool));
            if (!pool)
                return bands;
            const uint32_t entries = static_cast<uint32_t>(rd32(pool)), flags = static_cast<uint32_t>(rd32(pool + 4u));
            const uint32_t size = std::min<uint32_t>(static_cast<uint32_t>(rd32(pool + 8u)), kLargePeds);
            const float cx = rdf(kCameraPos), cy = rdf(kCameraPos + 4u);
            for (uint32_t i = 0; i < size; ++i)
            {
                if (g_rdram[(flags + i) & PS2_RAM_MASK] & 0x80u)
                    continue;
                const uint32_t ped = entries + i * 0xD20u;
                if (!crowdPed(ped))
                    continue;
                if (fadingOut(ped))
                {
                    ++bands.fading;
                    continue;
                }
                const float d = std::hypot(rdf(ped + 0x30u) - cx, rdf(ped + 0x34u) - cy);
                (d < kBandNear ? bands.nearCount : d < kBandEdge ? bands.midCount : bands.outCount) += 1;
            }
            return bands;
        }
        // once a game frame and again when the game's ped count moved (the camera-cut fill makes up to 100 in one frame), on
        // the game thread (the control channel's popview counts its own)
        Bands bandCounts()
        {
            static int32_t frame = -1, peds = -1;
            static Bands bands;
            const int32_t now = rd32(0x004CD124u), count = rd32(kPeds); // the game's frame counter, its ped count
            if (now != frame || count != peds)
            {
                frame = now;
                peds = count;
                bands = countBands();
            }
            return bands;
        }
        // the densities as they apply now (updateBudget): the sliders' at a budget of 1; at 0 the game's own numbers of
        // cars and peds, spread over the population distance's area (the distances never change: spawns stay far)
        float g_budget = 1.0f;
        float governed(float density, float distance)
        {
            const float least = 1.0f / (distance * distance);
            return least + (density - least) * g_budget;
        }
        float trafficDensity() { return governed(percent(g_traffic), carDistance()); }
        float pedestrianDensity() { return governed(percent(g_pedestrians), pedDensityDistance()); }
        // the crowd bands' numbers: Pedestrian density's - VCS_CROWD_NEAR / _MID (25) at its 50 (2.5 x the game's),
        // 0.4 of them at 0, 1.6 at 100 - and towards the 0's with the frame-rate target's budget (2026-11-13: fixed at 25,
        // neither slider did anything to the peds with the bands on)
        int bandTarget(int base)
        {
            const float least = base * 0.4f, want = base * percent(g_pedestrians) / 2.5f;
            return static_cast<int>(std::lround(least + (want - least) * g_budget));
        }
        int bandNear() { return bandTarget(g_bandNearBase); }
        int bandMid() { return bandTarget(g_bandMidBase); }

        // GenerateOneRandomCar gives up on a found spot unless rand() & 15 <= the road's density class value (the lower
        // of the link's two nodes): 1, 5, 8 and 16 chances in 16. More cars over a larger area need more spots taken -
        // the chance times the traffic factor, at most every time.
        void applyRoadDensity(float factor)
        {
            for (uint32_t i = 0; i < 4; ++i)
            {
                const long v = std::lround((g_roadDensity[i] + 1) * factor) - 1;
                g_rdram[(kRoadDensity + i) & PS2_RAM_MASK] = static_cast<uint8_t>(std::clamp<long>(v, 0, 15));
            }
        }

        // The population & dynamic draw-distance frame-rate target (Graphics > Distance and population): when the
        // measured frame/build time exceeds the target, `g_budget` scales crowds toward the game's numbers and, when
        // dynamic draw distance (`world.dynamic_distance`) is enabled, `g_distBudget` (0..1) progressively trims small
        // prop range, ped render distance, model detail, HD city radius, and far view distance to hold the target FPS.
        std::atomic<int> g_fpsTarget{60};
        std::atomic<int> g_dynDist{1};
        float g_distBudget = 1.0f;
        int g_hdCap = 3;
        uint64_t g_lastFrameNs = 0, g_windowNs = 0, g_lastDistDownNs = 0, g_lastHdChangeNs = 0;
        uint32_t g_windowFrames = 0;
        bool dynamicDistActive()
        {
            return g_dynDist.load(std::memory_order_relaxed) != 0 && g_fpsTarget.load(std::memory_order_relaxed) > 0 &&
                   g_distBudget < 0.999f;
        }
        float effectiveView()
        {
            const float raw = percent(g_view);
            if (raw <= 1.0f || !dynamicDistActive())
                return raw;
            const float b = std::clamp(g_distBudget, 0.0f, 1.0f);
            if (b >= 0.65f)
                return raw;
            const float midFloor = std::max(std::min(raw, 3.5f), 0.55f * raw);
            if (b >= 0.30f)
            {
                const float t = (0.65f - b) / 0.35f;
                return raw + (midFloor - raw) * t;
            }
            const float lowFloor = std::max(std::min(raw, 2.2f), 0.25f * raw);
            const float t = (0.30f - b) / 0.30f;
            return midFloor + (lowFloor - midFloor) * t;
        }
        float effectiveDetail()
        {
            const float rawD = percent(g_detail), v = effectiveView();
            if (rawD <= 1.0f || !dynamicDistActive())
                return rawD;
            const float b = std::clamp(g_distBudget, 0.0f, 1.0f);
            const float t = std::clamp((1.0f - b) / 0.70f, 0.0f, 1.0f);
            const float scaled = 1.0f + (rawD - 1.0f) * (1.0f - 0.85f * t);
            return std::clamp(scaled, 1.0f, std::max(1.0f, v));
        }
        float effectivePropFloor(float viewFactor)
        {
            if (viewFactor <= 1.0f)
                return 0.0f;
            const float base = std::clamp(180.0f * viewFactor, 180.0f, 400.0f);
            if (!dynamicDistActive())
                return base;
            const float b = std::clamp(g_distBudget, 0.0f, 1.0f);
            float cap;
            if (b >= 0.65f)
                cap = 130.0f + (400.0f - 130.0f) * ((b - 0.65f) / 0.35f);
            else if (b >= 0.30f)
                cap = 70.0f + (130.0f - 70.0f) * ((b - 0.30f) / 0.35f);
            else
                cap = 40.0f + (70.0f - 40.0f) * (b / 0.30f);
            return std::min(base, cap);
        }
        float effectivePedDrawCap()
        {
            if (!dynamicDistActive())
                return 1e9f;
            const float b = std::clamp(g_distBudget, 0.0f, 1.0f);
            if (b >= 0.90f)
                return 1e9f;
            if (b >= 0.65f)
                return 130.0f + (200.0f - 130.0f) * ((b - 0.65f) / 0.25f);
            return 70.0f + (130.0f - 70.0f) * (b / 0.65f);
        }
        void syncHdDynamicCap(uint64_t nowNs)
        {
            const bool on = g_dynDist.load(std::memory_order_relaxed) != 0 && g_fpsTarget.load(std::memory_order_relaxed) > 0;
            if (!on)
            {
                if (g_hdCap != 3)
                {
                    g_hdCap = 3;
                    vcs::world_hd::setDynamicCap(3);
                }
                return;
            }
            const float b = g_distBudget;
            int nextCap = g_hdCap;
            const int downCap = (b < 0.35f) ? 1 : (b < 0.62f) ? 2 : 3;
            if (downCap < g_hdCap)
                nextCap = downCap;
            else if (g_hdCap < 3 && nowNs - g_lastHdChangeNs >= 2000000000ull)
            {
                if (g_hdCap == 1 && b >= 0.72f)
                    nextCap = 2;
                else if (g_hdCap == 2 && b >= 0.86f)
                    nextCap = 3;
            }
            if (nextCap != g_hdCap)
            {
                g_hdCap = nextCap;
                g_lastHdChangeNs = nowNs;
                vcs::world_hd::setDynamicCap(g_hdCap);
            }
        }
        void updateBudget()
        {
            const uint64_t now = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
            const uint64_t period = g_lastFrameNs ? now - g_lastFrameNs : 0;
            g_lastFrameNs = now;
            const int target = g_fpsTarget.load(std::memory_order_relaxed);
            const bool dynDist = g_dynDist.load(std::memory_order_relaxed) != 0;
            if (target <= 0)
            {
                g_budget = 1.0f;
                g_distBudget = 1.0f;
                syncHdDynamicCap(now);
                return;
            }
            if (!dynDist)
            {
                g_distBudget = 1.0f;
                syncHdDynamicCap(now);
            }
            if (!period || period > 250000000u) // a pause, a load: not the crowd's
                return;
            g_windowNs += period;
            if (++g_windowFrames < 8 || g_windowNs < 450000000u)
                return;
            const double wallMs = g_windowNs / 1e6 / g_windowFrames, goal = 1000.0 / target;
            const bool hasHeadroom = wallMs <= goal * 1.015;
            g_windowNs = 0;
            g_windowFrames = 0;
            if (wallMs > goal * 1.04)
            {
                g_budget = std::max(0.0f, g_budget - (wallMs > goal * 1.25 ? 0.15f : 0.05f));
                if (dynDist)
                {
                    g_distBudget = std::max(0.0f, g_distBudget - (wallMs > goal * 1.25 ? 0.10f : 0.04f));
                    g_lastDistDownNs = now;
                }
            }
            else if (hasHeadroom)
            {
                g_budget = std::min(1.0f, g_budget + 0.02f);
                if (dynDist && now - g_lastDistDownNs >= 1200000000ull)
                    g_distBudget = std::min(1.0f, g_distBudget + 0.03f);
            }
            syncHdDynamicCap(now);
        }

        // Peds above the cap (0x488008) fade out and go - the flag CPopulation's removal sets (+0x1C8 bit 63, bFadeOut; it
        // takes them away once faded): random peds on foot out of the camera's cone, the farthest first, at most two a
        // frame. Only while the budget holds the numbers below the sliders'.
        // Also while the crowd is at its cap with the population distance raised (2026-11-12): peds live out to ~325 m, so
        // the far ones held every slot and none was made near the player any more (by the police station 4 in view within
        // 50 m against the PS2's 11). Then one ped at a time goes - out of the camera's cone beyond 40 m or anywhere beyond
        // 250 m (in view only that far: a ped the player can make out never fades away), the farthest first, while fewer
        // than two fade - and the spawner fills its slot, near out of view or far in view.
        constexpr float kRecycleOutOfView = 40.0f, kRecycleAnywhere = 250.0f;
        // a ped model's info (CModelInfo::ms_modelInfoPtrs at *0x486518, 0x4CD10C entries; 0: none)
        uint32_t modelInfo(uint32_t model)
        {
            const uint32_t table = static_cast<uint32_t>(rd32(0x00486518u));
            return table && model < static_cast<uint32_t>(rd32(0x004CD10Cu)) ? static_cast<uint32_t>(rd32(table + model * 4u)) : 0u;
        }
        // the live peds wearing a model (a walker of it is drawn on one of them: vcs_distant.cpp's templates)
        int pedsOfModel(uint32_t model)
        {
            const uint32_t pool = static_cast<uint32_t>(rd32(kPedPool));
            if (!pool)
                return 0;
            const uint32_t entries = static_cast<uint32_t>(rd32(pool)), flags = static_cast<uint32_t>(rd32(pool + 4u));
            const uint32_t size = std::min<uint32_t>(static_cast<uint32_t>(rd32(pool + 8u)), kLargePeds);
            int n = 0;
            for (uint32_t i = 0; i < size; ++i)
            {
                const uint32_t ped = entries + i * 0xD20u;
                if (!(g_rdram[(flags + i) & PS2_RAM_MASK] & 0x80u) && rd16(ped + 0x56u) == model && !(rd32(ped + 0x4Cu) & 1))
                    ++n; // (not one leaving the world)
            }
            return n;
        }
        // Only the crowd's own class goes out as a walker (a walker is drawn on a live ped of this class: a policeman had
        // none, and came back through AddPed with his model for his cop type - game-internals.md 9h). VCS_HANDOVER_TYPES=0:
        // any ped, and AddPed given every model as it is (A / B)
        constexpr uint32_t kCivilianVtable = 0x00490840u;
        const bool g_handTypes = !(std::getenv("VCS_HANDOVER_TYPES") && std::getenv("VCS_HANDOVER_TYPES")[0] == '0');
        // "handin <model>": the walkers come in as this model (tests; 0: their own); "handin": the last ped made of one
        std::atomic<uint32_t> g_handForced{0}, g_handLast{0};
        std::atomic<uint32_t> g_handIns{0}, g_handOuts{0}; // popview's handovers: walkers made real, real peds made walkers
        // VCS_CROWD_BANDS_LOG: each handover logged, and a ped handed in looked at again a second later (still there, its
        // height and heading)
        const bool g_bandsLog = std::getenv("VCS_CROWD_BANDS_LOG") != nullptr;
        struct HandWatch
        {
            uint32_t ped = 0;
            int32_t frame = 0;
            float heading = 0.0f, z = 0.0f;
        };
        HandWatch g_handWatch[8];
        uint32_t g_handWatchNext = 0;
        void watchHandovers()
        {
            const int32_t now = rd32(0x004CD124u);
            for (HandWatch &w : g_handWatch)
                if (w.ped && now - w.frame >= 60)
                {
                    std::fprintf(stderr, "[bands] in +1 s: ped %08x model %d at %.1f %.1f %.1f (made at z %.1f) heading %.2f (made %.2f) state %#x\n",
                                 w.ped, rd16(w.ped + 0x56u), rdf(w.ped + 0x30u), rdf(w.ped + 0x34u), rdf(w.ped + 0x38u), w.z,
                                 rdf(w.ped + 0x8E0u), w.heading, rd32(w.ped + 0x8C4u));
                    w.ped = 0;
                }
        }

        // With the crowd bands: a ped past kBandOut in view (the walkers' cone, +-60 degrees) becomes a walker of its model
        // on the nearest pavement link and leaves the world at once (bRemoveFromWorld, +0x48 bit 32: CWorld::Process
        // removes it this frame; the walker is drawn this frame too) - while another ped wears its model (the walker's
        // template) and a walker is free, else it stays until out of view. Out of view a ped past kBandOut fades, and while
        // the bands hold more than their numbers (just switched on, the camera-cut fill's hundred tries) the farthest out
        // of view beyond 40 m; the farthest first, while fewer than four fade.
        void trimBands()
        {
            if (g_bandsLog)
                watchHandovers();
            const Bands bands = bandCounts();
            const bool over = bands.nearCount + bands.midCount > bandNear() + bandMid();
            // the middle band over its own number holds the near band's room (peds made near walk out into it in view,
            // and in view none faded: near 7-15 of 25 at a standing camera, the middle 35-58): its farthest go - out of
            // view, or in view past kBandMidFade, where they are a few pixels of a template's mesh (2026-11-13)
            const bool midOver = bands.midCount > bandMid();
            if (!over && !midOver && bands.outCount == 0)
                return;
            const uint32_t pool = static_cast<uint32_t>(rd32(kPedPool));
            if (!pool)
                return;
            const uint32_t entries = static_cast<uint32_t>(rd32(pool)), flags = static_cast<uint32_t>(rd32(pool + 4u));
            const uint32_t size = std::min<uint32_t>(static_cast<uint32_t>(rd32(pool + 8u)), kLargePeds);
            const float cx = rdf(kCameraPos), cy = rdf(kCameraPos + 4u);
            const float fx = rdf(kCameraFront), fy = rdf(kCameraFront + 4u), fl = std::max(0.001f, std::hypot(fx, fy));
            uint32_t pick[2] = {0, 0};
            float far[2] = {0.0f, 0.0f};
            int adopted = 0, adoptTries = 0; // (a failed try scans the pavement nodes: a few a frame)
            for (uint32_t i = 0; i < size; ++i)
            {
                if (g_rdram[(flags + i) & PS2_RAM_MASK] & 0x80u)
                    continue;
                const uint32_t ped = entries + i * 0xD20u;
                if (!crowdPed(ped) || fadingOut(ped) || (rd32(ped + 0x4Cu) & 1))
                    continue;
                const float dx = rdf(ped + 0x30u) - cx, dy = rdf(ped + 0x34u) - cy, d = std::hypot(dx, dy);
                const bool past = d > kBandOut;
                const float along = dx * fx + dy * fy;
                if (past && d < kBandAdoptMax && along >= 0.5f * d * fl)
                {
                    // walking away (forward (-sin, cos) of +0x8E0 from the camera): one coming back stays real
                    const uint32_t model = rd16(ped + 0x56u);
                    const float heading = rdf(ped + 0x8E0u), away = -std::sin(heading) * dx + std::cos(heading) * dy;
                    if (adopted < 4 && away > 0.0f && (!g_handTypes || static_cast<uint32_t>(rd32(ped + 0x5Cu)) == kCivilianVtable) &&
                        ++adoptTries <= 8 && pedsOfModel(model) >= 2 &&
                        vcs::distant::adoptPed(rdf(ped + 0x30u), rdf(ped + 0x34u), rdf(ped + 0x8E0u), model))
                    {
                        if (g_bandsLog)
                            std::fprintf(stderr, "[bands] out: ped %08x model %u at %.1f %.1f heading %.2f, %.0f m -> a walker\n", ped,
                                         model, rdf(ped + 0x30u), rdf(ped + 0x34u), rdf(ped + 0x8E0u), d);
                        wr32(ped + 0x4Cu, rd32(ped + 0x4Cu) | 1);
                        ++adopted;
                        g_handOuts.fetch_add(1, std::memory_order_relaxed);
                    }
                    continue; // in view: never faded
                }
                const bool outOfView = along <= 0.2f * d * fl;
                const bool spare = (over && d > kRecycleOutOfView && outOfView) ||
                                   (midOver && d >= kBandNear && (outOfView || d > kBandMidFade));
                if (!past && !spare)
                    continue;
                const float key = past ? d + 1e4f : d; // past the edge first
                for (int k = 0; k < 2; ++k)
                    if (key > far[k])
                    {
                        if (k == 0)
                        {
                            far[1] = far[0];
                            pick[1] = pick[0];
                        }
                        far[k] = key;
                        pick[k] = ped;
                        break;
                    }
            }
            for (int k = 0; k < std::min(2, 4 - bands.fading); ++k) // (none while four fade)
                if (pick[k])
                    wr32(pick[k] + 0x1CCu, rd32(pick[k] + 0x1CCu) | static_cast<int32_t>(0x80000000u));
        }

        void trimCrowd()
        {
            if (bandsOn())
                return trimBands();
            const int32_t count = rd32(kPeds);
            const int32_t cap = rd32(0x00489F7Cu) == 0 ? rd32(kMaxPeds) : rd32(kMaxPedsB); // CGame::currArea: outdoors
            const bool full = pedDistance() > 1.0f && count >= cap - 1;
            if (g_budget >= 1.0f && !full)
                return;
            const int32_t excess = g_budget < 1.0f ? count - rd32(kMaxPedsB) : 0;
            const uint32_t pool = static_cast<uint32_t>(rd32(kPedPool));
            if ((excess <= 0 && !full) || !pool)
                return;
            const uint32_t entries = static_cast<uint32_t>(rd32(pool)), flags = static_cast<uint32_t>(rd32(pool + 4u));
            const uint32_t size = std::min<uint32_t>(static_cast<uint32_t>(rd32(pool + 8u)), kLargePeds);
            const float cx = rdf(kCameraPos), cy = rdf(kCameraPos + 4u), cz = rdf(kCameraPos + 8u);
            const float fx = rdf(kCameraFront), fy = rdf(kCameraFront + 4u), fz = rdf(kCameraFront + 8u);
            const bool recycle = excess <= 0; // only the cap's recycling, not the budget's trim
            const float nearOut = recycle ? kRecycleOutOfView : 30.0f;
            uint32_t pick[2] = {0, 0};
            float far[2] = {0.0f, 0.0f};
            int fading = 0;
            for (uint32_t i = 0; i < size; ++i)
            {
                if (g_rdram[(flags + i) & PS2_RAM_MASK] & 0x80u)
                    continue;
                const uint32_t ped = entries + i * 0xD20u;
                const int32_t state = rd32(ped + 0x8C4u);
                if (rd32(ped + 0x8F4u) != 1 || state == 0x37 || state == 0x39 || state == 0x3A || rd32(ped + 0x538u) != 0)
                    continue;
                if (rd32(ped + 0x1CCu) & 0x80000000)
                {
                    ++fading;
                    continue;
                }
                const float dx = rdf(ped + 0x30u) - cx, dy = rdf(ped + 0x34u) - cy, dz = rdf(ped + 0x38u) - cz;
                const float d2 = dx * dx + dy * dy + dz * dz;
                const bool farAway = recycle && d2 > kRecycleAnywhere * kRecycleAnywhere;
                if (!farAway && (d2 < nearOut * nearOut || dx * fx + dy * fy + dz * fz > 0.2f * std::sqrt(d2)))
                    continue; // near, or in view
                for (int k = 0; k < 2; ++k)
                    if (d2 > far[k])
                    {
                        if (k == 0)
                        {
                            far[1] = far[0];
                            pick[1] = pick[0];
                        }
                        far[k] = d2;
                        pick[k] = ped;
                        break;
                    }
            }
            const int n = recycle ? (fading < 2 ? 1 : 0) : std::min(excess, 2);
            for (int k = 0; k < n; ++k)
                if (pick[k])
                    wr32(pick[k] + 0x1CCu, rd32(pick[k] + 0x1CCu) | static_cast<int32_t>(0x80000000u));
        }

        // ManagePopulation (FUN_002B0200) deletes a ped at once when he is out of view and more than 20 m away, unless his
        // timer (+0x4EC, ms: 4 s ahead while he is within 20 m) still runs. The PS2 makes its peds out of view at 10-20 m; the
        // crowd here is made at 25-155 m, so all of it made out of view died the next frame, and everybody down the
        // street was gone when the camera turned away and back (the player's report, 2026-12-29). So with the population
        // distance raised the timer runs on within the real crowd's reach; the caps and trimCrowd hold the numbers. Not for
        // the dead and the police: the game's own rule. VCS_PED_KEEP=0: the game's for all.
        constexpr uint32_t kManagePopulation = 0x002B0200u, kTimeMs = 0x004CD104u;
        const bool g_pedKeep = envFloat("VCS_PED_KEEP", 1.0f) != 0.0f;
        void keepOutOfView()
        {
            const uint32_t pool = static_cast<uint32_t>(rd32(kPedPool));
            if (!g_pedKeep || pedDistance() <= 1.0f || !pool)
                return;
            const uint32_t entries = static_cast<uint32_t>(rd32(pool)), flags = static_cast<uint32_t>(rd32(pool + 4u));
            const uint32_t size = std::min<uint32_t>(static_cast<uint32_t>(rd32(pool + 8u)), kLargePeds);
            const float cx = rdf(kCameraPos), cy = rdf(kCameraPos + 4u);
            const int32_t until = rd32(kTimeMs) + 1000;
            for (uint32_t i = 0; i < size; ++i)
            {
                const uint32_t ped = entries + i * 0xD20u;
                if ((g_rdram[(flags + i) & PS2_RAM_MASK] & 0x80u) || !crowdPed(ped) || rd32(ped + 0x550u) == 6)
                    continue;
                if (rd32(ped + 0x4ECu) < until && std::hypot(rdf(ped + 0x30u) - cx, rdf(ped + 0x34u) - cy) < kBandEdge)
                    wr32(ped + 0x4ECu, until);
            }
        }

        // the numbers of cars and peds: the game's constants times the density and the population distance squared,
        // the caps within the pools
        void applyDensity()
        {
            if (!g_haveDefaults)
            {
                g_carNumber = rdf(kCarNumber);
                g_pedNumber = rdf(kPedNumber);
                g_maxCars = rd32(kMaxCars);
                g_maxPeds = rd32(kMaxPeds);
                g_maxPedsB = rd32(kMaxPedsB);
                std::memcpy(g_roadDensity, g_rdram + (kRoadDensity & PS2_RAM_MASK), 4);
                g_haveDefaults = true;
            }
            const float cars = trafficDensity() * carDistance() * carDistance();
            const float peds = pedestrianDensity() * pedDensityDistance() * pedDensityDistance();
            if (cars == 1.0f && peds == 1.0f)
            {
                wrf(kCarNumber, g_carNumber); // the game's own (a setting back at 0)
                wrf(kPedNumber, g_pedNumber);
                wr32(kMaxCars, g_maxCars);
                wr32(kMaxPeds, g_maxPeds);
                wr32(kMaxPedsB, g_maxPedsB);
                applyRoadDensity(1.0f);
                return;
            }
            // the caps share the ped pool: every random car takes a driver from it, the ambient peds the rest (less the
            // slots kept for missions and the player). Each keeps up to the game's own cap; what the settings ask beyond
            // that shares the room left, in proportion.
            // The caps are the pools' room, as Open Limit Adjuster's "unlimited" (2026-11-12, the player's choice): the
            // pools are made at their ceiling (240 / 140 here) and nothing below them stops the numbers - fixed 64 cars /
            // 104 peds were reached at 100 and held the crowd there (by the police station 99 peds, 138 with the pools'
            // room; game thread 11.9 -> 13.9 ms, PROGRESS.md 2026-11-12). The 1000-entity scenes of 2026-11-05 came from
            // the decorative proxies on top and pools of 280 / 200; the slots kept for missions stay kept.
            // VCS_POP_CAPS=cars,peds fixes them for a test (64,104: the caps before).
            static const std::pair<int32_t, int32_t> kCaps = [] {
                int cars = 0, peds = 0; // 0: the pools' room
                if (const char *e = std::getenv("VCS_POP_CAPS"))
                    std::sscanf(e, "%d,%d", &cars, &peds);
                return std::make_pair(cars > 0 ? cars : 1000, peds > 0 ? peds : 1000);
            }();
            const int32_t kOlaMaxCars = kCaps.first;
            const int32_t kOlaMaxPeds = kCaps.second;
            const int32_t carPool = static_cast<int32_t>(poolSize(kCarPool)), pedPool = static_cast<int32_t>(poolSize(kPedPool));
            const int32_t carRoom = std::clamp<int32_t>(carPool - static_cast<int32_t>(kCarsKept), g_maxCars, kOlaMaxCars);
            int32_t maxCars = std::clamp(static_cast<int32_t>(std::lround(g_maxCars * cars)), 0, carRoom);
            const int32_t pedRoom = std::clamp<int32_t>(pedPool - static_cast<int32_t>(kPedsKept), g_maxCars + g_maxPedsB, kOlaMaxCars + kOlaMaxPeds);
            int32_t maxPeds = std::clamp(static_cast<int32_t>(std::lround(g_maxPedsB * peds)), 0, kOlaMaxPeds);
            const int32_t baseCars = std::min(maxCars, g_maxCars), basePeds = std::min(maxPeds, g_maxPedsB);
            const int32_t extraCars = maxCars - baseCars, extraPeds = maxPeds - basePeds;
            const int32_t rest = pedRoom - baseCars - basePeds;
            if (extraCars + extraPeds > rest)
            {
                const double f = static_cast<double>(rest) / static_cast<double>(extraCars + extraPeds);
                maxCars = baseCars + static_cast<int32_t>(extraCars * f);
                maxPeds = basePeds + static_cast<int32_t>(extraPeds * f);
            }
            const float carFactor = std::min(cars, static_cast<float>(kOlaMaxCars) / g_maxCars);
            const float pedFactor = std::min(peds, static_cast<float>(kOlaMaxPeds) / g_maxPedsB);
            wrf(kCarNumber, g_carNumber * carFactor);
            wrf(kPedNumber, g_pedNumber * pedFactor);
            wr32(kMaxCars, maxCars);
            wr32(kMaxPeds, static_cast<int32_t>(std::lround(maxPeds * static_cast<double>(g_maxPeds) / g_maxPedsB)));
            wr32(kMaxPedsB, maxPeds);
            applyRoadDensity(carFactor);
        }

        // before the original (DECISIONS.md, hooks): it reads the scale once, near its end, and writes the multipliers
        PS2_GUEST_CC void cameraProcess(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;
            const float cx = rdf(kCameraPos), cy = rdf(kCameraPos + 4u);
            if (g_lastCamInit)
            {
                const float dist = std::hypot(cx - g_lastCamX, cy - g_lastCamY);
                const float instantSpeed = dist * 30.0f;
                const float current = g_cameraSpeed.load(std::memory_order_relaxed);
                g_cameraSpeed.store(current * 0.7f + std::min(instantSpeed, 120.0f) * 0.3f, std::memory_order_relaxed);
            }
            else
            {
                g_lastCamInit = true;
            }
            g_lastCamX = cx;
            g_lastCamY = cy;

            wrf(kLodDistScale, effectiveView());
            applyDensity();
            g_genFresh = true;
            if (percent(g_population) != 1.0f || g_genTouched)
            {
                g_genTouched = true;
                wrf(kGenMultiplier, kGenUnwritten);
            }
            g_original(rdram, ctx, runtime);
        }

        // FUN_0036EBF8(RwCamera) - VCS's CVisibilityPlugins setup, at each render - keeps the squared distances its render
        // callbacks compare with: 0x4CD5C0 vehicle components culled past 20 m x LODDistMultiplier (1e6 in two camera
        // modes), 0x4CD5D8 = 0x4CD5CC peds drawn up to 70 m x LODDistMultiplier (FUN_0036EB70), and the vehicles' LOD /
        // fade distances 60, 70, 90, 100, 150 m x GenerationDistMultiplier. LODDistMultiplier carries the View distance
        // (ms_lodDistScale), meant for objects: at 5.5x peds - drivers of far cars too - were drawn up to 385 m and car
        // parts to 110 m, a good share of the dense frames' draws. Done here when a setting differs: the components at the
        // camera's own multiplier (the view factor taken out), the peds as far as they live (times the peds' population
        // distance), the vehicles as the game computes them (the generation multiplier carries the traffic's distance).
        constexpr uint32_t kVisibilityInit = 0x0036EBF8u;
        bool visibilityInit(uint8_t *rdram, R5900Context *ctx)
        {
            const float view = effectiveView(), peds = pedDistance(), dynPedCap = effectivePedDrawCap();
            if (view == 1.0f && peds == 1.0f && dynPedCap >= 1e8f)
                return false;
            const uint32_t camera = GPR_U32(ctx, 4);
            wr32(0x00488E08u, static_cast<int32_t>(camera));
            wr32(0x00488E0Cu, rd32(camera + 4u) + 0x40); // the camera frame's position
            const uint32_t mode = rdram[0x006F4520u];
            int16_t camMode;
            std::memcpy(&camMode, rdram + 0x006F4540u + mode * 0x270u, 2);
            const float own = rdf(kLodMultiplier) / view, gen = rdf(kGenMultiplier), ped = own * peds;
            wrf(0x004CD5C0u, camMode == 1 || camMode == 0x25 ? 1e6f : own * (own * 400.0f));
            // [probe] VCS_PED_DRAW_MAX=<m>: peds drawn no farther than that (what drawing the far crowd costs)
            static const float pedDrawMax = envFloat("VCS_PED_DRAW_MAX", 1e9f);
            const float pedDraw = std::min(70.0f * ped, std::min(pedDrawMax, dynPedCap)) / 70.0f;
            wrf(0x004CD5D8u, pedDraw * (pedDraw * 4900.0f));
            wrf(0x004CD5CCu, pedDraw * (pedDraw * 4900.0f));
            wrf(0x004CD5BCu, gen * (gen * 4900.0f));
            wrf(0x004CD5C4u, gen * (gen * 22500.0f));
            wrf(0x004CD5D0u, gen * (gen * 8100.0f));
            wrf(0x004CD5D4u, gen * (gen * 10000.0f));
            wrf(0x004CD5C8u, gen * (gen * 3600.0f));
            ctx->pc = GPR_U32(ctx, 31);
            return true;
        }

        // The police after the player: their cars come out of the same spawner as the traffic, at its distance - with the
        // population distance's (up to 3 x) they appeared too far ever to catch a car, and came only once the player
        // stood still (the player's report, 2026-11-17). While the player is wanted, the spawner's ring **out of view**
        // (behind and beside the camera: 60 / 90 / 70 m, kOffscreenSlots) keeps the game's distance, the police come
        // from there as on the PS2; the ring in view stays far. (The first fix brought the whole spawner back to the
        // game's distance: every new car then appeared close and in plain sight - the player's report, 2026-11-18.)
        // VCS_CHASE_SPAWN=0 leaves both rings at the population distance's (for comparing).
        bool chased()
        {
            static const bool on = !(std::getenv("VCS_CHASE_SPAWN") && *std::getenv("VCS_CHASE_SPAWN") == '0');
            if (!on)
                return false;
            const uint32_t ped = rd32(0x004E4910u + rd8(0x004CD128u) * 0x190u); // CWorld::Players[in focus].m_pPed
            if (ped < 0x00100000u || ped >= 0x02000000u)
                return false;
            const uint32_t stars = rd32(ped + 0x920u); // the wanted level (game-internals.md 12e)
            return stars >= 1u && stars <= 6u;
        }

        // Room for the police's cars. GenerateOneRandomCar (FUN_00430290) returns at once when the random cars are as many
        // as the zone wants (0x48A96C >= the zone's density x 0x48A968 x 0x48A680) or all the counts reach the cap
        // 0x48A9A8 - and only after that does it choose a police car (wanted level > 1, the cop cars 0x48A970 fewer than
        // the level's +0x91A, the ped's +0x918 below +0x919: at 3 stars and more always, at 2 one in two; the model -
        // Cheetah, Enforcer... - from FUN_00432BE8 by the level). On the PS2 the traffic turns over within 60 m, so a
        // try gets through; with the population distance and density up the traffic stays at its number, nearly every
        // try returned before the police, and a 3- or 4-star chase brought one or two cars (the player's report,
        // 2026-11-18; build/analysis/decomp/gen_random_cars.c). While the police want a car, the number wanted and the
        // cap are raised just past the counts for the spawner's tries - one more car - and applyDensity writes the
        // frame's values back before the next frame's. VCS_CHASE_SPAWN=0 leaves them.
        void policeRoom()
        {
            if (!chased())
                return;
            const uint32_t ped = rd32(0x004E4910u + rd8(0x004CD128u) * 0x190u);
            const int32_t stars = static_cast<int32_t>(rd32(ped + 0x920u));
            const int32_t cops = static_cast<int32_t>(rd32(0x0048A970u));
            if (stars < 2 || cops >= static_cast<int32_t>(rd8(ped + 0x91Au)) || rd8(ped + 0x918u) >= rd8(ped + 0x919u))
                return;
            const int32_t random = static_cast<int32_t>(rd32(kRandomCars));
            const int32_t zone = std::max<int32_t>(static_cast<int16_t>(rd16(0x004E4A54u + rd8(0x004CD128u) * 400u)), 1);
            const float scripts = rdf(0x0048A968u);
            if (!(scripts > 0.0f))
                return; // a mission turned the traffic off: no police cars from it either (as on the PS2)
            const float need = (static_cast<float>(random) + 1.5f) / (static_cast<float>(zone) * scripts);
            if (need > rdf(kCarNumber))
                wrf(kCarNumber, need);
            int32_t sum = 0;
            for (uint32_t a : {0x0048A96Cu, 0x0048A970u, 0x0048A974u, 0x0048A978u, 0x0048A980u, 0x0048A984u})
                sum += static_cast<int32_t>(rd32(a));
            const int32_t room = static_cast<int32_t>(poolSize(kCarPool)) - static_cast<int32_t>(kCarsKept);
            if (static_cast<int32_t>(rd32(kMaxCars)) <= sum && sum + 1 <= room)
                wr32(kMaxCars, sum + 1);
        }

        constexpr uint32_t kClearRange = 0x00195380u; // CWorld::FindObjectsInRange (leaf)
        PS2Runtime::RecompiledFunction g_csClear = nullptr;

        // #35: Traffic spawner gate relaxation when population distance or vehicle density is raised above 0.
        // 1. clear20A (0x432010): when the player is on foot or stopped, FUN_00430290 checks boundRadius + 20.0f around
        //    the new car; clear10 (10 m) and clear20B (boundRadius) already prevent overlap (just as while driving, when
        //    0x24C($sp) == 0 skips clear20A). VCS_CAR_CLEAR20A_EXTRA=20 restores the original 20 m buffer.
        // 2. not_toward (0x4320F4): past the game's 160 m outer ring (carDistance() > 1), cars on one-way avenues at
        //    extended range driving away would be rejected 100% of the time; relax within (160*base, pct*160*base*k]
        //    so distant traffic populates without spawning right at the removal edge to vanish immediately.
        //    0x80($sp)/0x84($sp) are written at 0x431ce8/0x431cec and read only once at 0x4320cc/0x4320d4.
        float clear20AExtra()
        {
            static const float v = [] {
                if (const char *e = std::getenv("VCS_CAR_CLEAR20A_EXTRA"))
                    return std::clamp(std::strtof(e, nullptr), 0.0f, 20.0f);
                return 0.0f;
            }();
            return v;
        }
        enum NtMode : uint8_t { NtBand = 0, NtUnbounded, NtOrig };
        NtMode notTowardMode()
        {
            static const NtMode m = [] {
                if (const char *e = std::getenv("VCS_CAR_NT_MODE"))
                {
                    if (std::strcmp(e, "orig") == 0)
                        return NtOrig;
                    if (std::strcmp(e, "unbounded") == 0)
                        return NtUnbounded;
                }
                return NtBand;
            }();
            return m;
        }
        float ntMaxPct()
        {
            static const float v = [] {
                if (const char *e = std::getenv("VCS_CAR_NT_MAX_PCT"))
                    return std::clamp(std::strtof(e, nullptr), 0.0f, 2.0f);
                return 0.80f;
            }();
            return v;
        }
        PS2_GUEST_CC void csClear(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = GPR_U32(ctx, 31);
            const bool entry = (ctx->pc == kClearRange);
            if (entry && ra == 0x43206Cu &&
                (g_population.load(std::memory_order_relaxed) > 100 || g_traffic.load(std::memory_order_relaxed) > 100))
            {
                const float extra = clear20AExtra();
                if (extra < 20.0f)
                    ctx->f[12] = std::max(0.0f, ctx->f[12] - (20.0f - extra));
            }
            g_csClear(rdram, ctx, runtime);
            if (ra == 0x4320C4u && ctx->pc == 0x4320C4u && carDistance() > 1.0f && notTowardMode() != NtOrig)
            {
                g_rdram = rdram;
                const uint32_t sp = GPR_U32(ctx, 29);
                if (static_cast<int16_t>(rd16(sp + 0x1F0u)) == 0)
                {
                    const float vx = rdf(sp + 0x80u), vy = rdf(sp + 0x84u);
                    const float dx = rdf(sp + 0x90u), dy = rdf(sp + 0x94u);
                    const float dot = vx * dx + vy * dy;
                    if (dot >= 0.0f)
                    {
                        const float dist = std::hypot(dx, dy);
                        const float base = g_genBase > 0.0f ? g_genBase : 1.0f;
                        const float ntMin = 160.0f * base;
                        const float ntMax = 160.0f * base * carDistance() * ntMaxPct();
                        if (dist > ntMin && (notTowardMode() == NtUnbounded || dist <= ntMax))
                        {
                            wrf(sp + 0x80u, dot > 0.0f ? -vx : -dx);
                            wrf(sp + 0x84u, dot > 0.0f ? -vy : -dy);
                        }
                    }
                }
            }
        }

        // a reader of GenerationDistMultiplier: the frame's base (the game's value) times this reader's factor
        template <size_t I>
        PS2_GUEST_CC void genReader(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // the offscreen vehicle distances the patched code reads (game/vcs/overrides.toml): always written, the RAM
            // there starts at zero
            g_rdram = rdram;
            if (kGenReaders[I] == 0x002AFE80u) // CPopulation::Update: once a game frame
            {
                updateBudget();
                trimCrowd();
                // the population's births, roughly: the rises of the game's ped count from one frame to the next
                static int32_t lastPeds = -1;
                const int32_t peds = rd32(kPeds);
                if (lastPeds >= 0 && peds > lastPeds)
                    g_births.fetch_add(static_cast<uint32_t>(peds - lastPeds), std::memory_order_relaxed);
                lastPeds = peds;
            }
            if (kGenReaders[I] == 0x00430290u) // GenerateOneRandomCar
            {
                policeRoom();
                // the tries a frame (#35): GenerateRandomCars FUN_00430148 calls it once, then loops on a counter of 4 -
                // six tries - which game/vcs/overrides.toml reads from kCarTries (written here at the first call, before
                // the loop reads it). Kept at the game's 4: up to 24 tries a frame at Vehicle density 100 left the
                // standing traffic as it was (Little Havana, two runs each: ~43 cars at 0 and at 100) - the spots, not
                // the tries, are what runs out. VCS_CAR_TRIES=<n> for experiments.
                static const int tries = std::getenv("VCS_CAR_TRIES") ? std::clamp(std::atoi(std::getenv("VCS_CAR_TRIES")), 0, 60) : 4;
                wr32(kCarTries, tries);
            }
            if (kGenReaders[I] == kManagePopulation && ctx->pc == kManagePopulation)
                keepOutOfView();
            const float cars = carDistance();
            const float offscreen = chased() ? 1.0f : cars; // (the police's ring: chased() above)
            wrf(kOffscreenSlots, 60.0f * offscreen);
            wrf(kOffscreenSlots + 4u, 90.0f * offscreen);
            wrf(kOffscreenSlots + 8u, 70.0f * offscreen);
            if (g_genTouched)
            {
                if (g_genFresh)
                {
                    const float v = rdf(kGenMultiplier);
                    g_genBase = v == kGenUnwritten ? g_genBase : v;
                }
                float k = I < kPedReaders ? pedDistance() : cars;
                if (kGenReaders[I] == 0x00430290u)
                {
                    // the car spawner: its rings spread from the game's distance out to the population distance's (the
                    // spawn rings' note at g_carRings; the removal, FUN_00433378, keeps the population distance)
                    const int rings = std::max(g_carRings, 1);
                    if (rings > 1)
                        k = 1.0f + (cars - 1.0f) * static_cast<float>(g_carRing++ % rings) / static_cast<float>(rings - 1);
                    g_carSpawnK = k;
                }
                wrf(kGenMultiplier, g_genBase * k);
                if (percent(g_population) == 1.0f) // back at the game's own: this frame keeps it, the next is left alone
                    g_genTouched = false;
            }
            g_genFresh = false;
            if (kGenReaders[I] == kVisibilityInit && visibilityInit(rdram, ctx))
                return;
            g_readers[I](rdram, ctx, runtime);
        }

        template <size_t... I>
        void hookReaders(PS2Runtime &runtime, std::index_sequence<I...>)
        {
            const PS2Runtime::RecompiledFunction hooks[] = {&genReader<I>...};
            for (size_t i = 0; i < kReaderCount; ++i)
                if ((g_readers[i] = runtime.lookupFunction(kGenReaders[i])))
                    runtime.replaceFunction(kGenReaders[i], hooks[i]);
        }

        // GetAtomicFromDistance(model info, distance): the first atomic from the start index (flags +0x3A: & 3 when bit 3
        // is set, else 0) to the count (+0x38) whose LOD distance (+0x2C) times LODDistMultiplier is beyond the distance,
        // 0 past the last. With a detail distance other than the view's, the distances before the last are scaled by
        // detail / view (at most the last); the original otherwise.
        // For extended view distance, small attached props (dishes, antennas, signs, foliage) have tiny .IDE ranges (25m-40m).
        // We enforce a propFloor (350m-950m) so they stay visible matching the parent building's LOD.
        // Furthermore, foliage (bit 6/0x40 in flags) and distance-fading entities (bit 36 in entity flags) were hard-culled
        // at 30m by Rockstar to protect the PS2's GS fillrate. When viewFactor > 1.0f, clearing bit 0x40 and bit 36 routes
        // them to the primary opaque/transparent render lists (0x744AC0/0x742B80), eliminating the 30m pop-in wall.
        PS2_GUEST_CC void atomicFromDistance(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const float view = effectiveView(), detail = effectiveDetail();
            g_rdram = rdram;
            const uint32_t mi = GPR_U32(ctx, 4);
            const float distance = ctx->f[12];
            const uint32_t atomics = static_cast<uint32_t>(rd32(mi + 0x28u));
            uint32_t result = 0;
            if (atomics)
            {
                uint16_t flags;
                std::memcpy(&flags, rdram + ((mi + 0x3Au) & PS2_RAM_MASK), 2);
                const int count = rdram[(mi + 0x38u) & PS2_RAM_MASK];
                const float mult = rdf(kLodMultiplier);
                const float viewFactor = view;
                const float baseLod = count > 0 ? rdf(mi + 0x2Cu) : 0.0f;
                const bool isSmallProp = (baseLod <= 80.0f) || ((flags & 0x6040u) != 0);
                const float propFloor = isSmallProp ? effectivePropFloor(viewFactor) : 0.0f;
                const float last = count > 0 ? std::max(rdf(mi + 0x2Cu + 4u * static_cast<uint32_t>(count - 1)) * mult, isSmallProp ? propFloor : 0.0f) : 0.0f;
                for (int i = (flags & 8u) ? (flags & 3u) : 0; i < count; ++i)
                {
                    float limit = rdf(mi + 0x2Cu + 4u * static_cast<uint32_t>(i)) * mult;
                    if (i < count - 1)
                    {
                        limit = std::min(limit * detail / view, last);
                        if (isSmallProp && propFloor > 0.0f)
                            limit = std::max(limit, propFloor);
                    }
                    else if (isSmallProp && propFloor > 0.0f)
                    {
                        limit = std::max(limit, propFloor);
                    }
                    if (distance < limit)
                    {
                        uint32_t atomicPtr = static_cast<uint32_t>(rd32(atomics + 4u * static_cast<uint32_t>(i)));
                        if (!atomicPtr)
                            atomicPtr = static_cast<uint32_t>(rd32(atomics));
                        result = atomicPtr;
                        break;
                    }
                }
                if (viewFactor > 1.0f && result != 0)
                {
                    // 1. Model info: Set alpha to 255 (fully visible, avoids 16-frame fade delay & return 2)
                    wr8(mi + 0x39u, 0xFFu);

                    // 2. Model info: Clear bit 6 (0x40 DRAW_LAST / alpha foliage), which forces SetupEntityVisibility
                    // to return 2 and route to the 30m PS2 discard trap
                    if (flags & 0x40u)
                    {
                        flags &= ~0x40u;
                        wr16(mi + 0x3Au, flags);
                    }

                    // 3. Entity: If called from SetupEntityVisibility (0x0035F64C), clear bit 36 (bDistanceFade),
                    // which causes SetupEntityVisibility to return 2 and route to the 30m PS2 discard trap.
                    const uint32_t ra = GPR_U32(ctx, 31);
                    if (ra == kSetupEntityVisibilityAtomicReturn)
                    {
                        const uint32_t ent = GPR_U32(ctx, 16);
                        if (ent >= 0x00010000u && ent < 0x02000000u)
                        {
                            const uint32_t hiFlags = static_cast<uint32_t>(rd32(ent + 0x4Cu));
                            constexpr uint32_t kHiDistanceFade = 1u << 4; // bit 36 in 64-bit entity flags
                            if (hiFlags & kHiDistanceFade)
                            {
                                wr32(ent + 0x4Cu, static_cast<int32_t>(hiFlags & ~kHiDistanceFade));
                            }
                        }
                    }
                    g_statPropsBoosted.fetch_add(1, std::memory_order_relaxed);
                }
            }
            SET_GPR_U32(ctx, 2, result);
            ctx->pc = GPR_U32(ctx, 31);
        }

        // CBaseModelInfo::GetAtomicFromDistanceWithFlags (FUN_003A53E0):
        // SetupEntityVisibility calls this for fading entities and models with flags. Without this hook,
        // rooftop clutter, satellite dishes, antennas, and storefront signs pop abruptly at 25m-40m.
        PS2_GUEST_CC void func3A53E0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const float view = effectiveView();
            g_rdram = rdram;
            const uint32_t mi = GPR_U32(ctx, 4);
            const float distance = ctx->f[12];
            const uint32_t atomics = static_cast<uint32_t>(rd32(mi + 0x28u));
            uint32_t result = 0;
            if (atomics)
            {
                const int count = rdram[(mi + 0x38u) & PS2_RAM_MASK];
                if (count > 0)
                {
                    uint16_t flags;
                    std::memcpy(&flags, rdram + ((mi + 0x3Au) & PS2_RAM_MASK), 2);
                    int idx = count - 1;
                    if (!(flags & 8u) && (flags & 3u))
                        idx = static_cast<int>(flags & 3u) - 1;
                    idx = std::clamp(idx, 0, count - 1);
                    const float mult = rdf(kLodMultiplier);
                    const float viewFactor = view;
                    const float baseLod = rdf(mi + 0x2Cu);
                    const bool isSmallProp = (baseLod <= 80.0f) || ((flags & 0x6040u) != 0);
                    const float propFloor = isSmallProp ? effectivePropFloor(viewFactor) : 0.0f;
                    const float limit = std::max(rdf(mi + 0x2Cu + 4u * static_cast<uint32_t>(idx)) * mult, propFloor);
                    if (distance < limit)
                    {
                        uint32_t atomicPtr = static_cast<uint32_t>(rd32(atomics + 4u * static_cast<uint32_t>(idx)));
                        if (!atomicPtr)
                            atomicPtr = static_cast<uint32_t>(rd32(atomics));
                        result = atomicPtr;
                    }
                    if (viewFactor > 1.0f && result != 0)
                    {
                        wr8(mi + 0x39u, 0xFFu);
                        if (flags & 0x40u)
                        {
                            flags &= ~0x40u;
                            wr16(mi + 0x3Au, flags);
                        }
                        const uint32_t ra = GPR_U32(ctx, 31);
                        if (ra == kSetupEntityVisibilityFlagsReturn)
                        {
                            const uint32_t ent = GPR_U32(ctx, 16);
                            if (ent >= 0x00010000u && ent < 0x02000000u)
                            {
                                const uint32_t hiFlags = static_cast<uint32_t>(rd32(ent + 0x4Cu));
                                constexpr uint32_t kHiDistanceFade = 1u << 4;
                                if (hiFlags & kHiDistanceFade)
                                {
                                    wr32(ent + 0x4Cu, static_cast<int32_t>(hiFlags & ~kHiDistanceFade));
                                }
                            }
                        }
                        g_statPropsBoosted.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            SET_GPR_U32(ctx, 2, result);
            ctx->pc = GPR_U32(ctx, 31);
        }

        // CBaseModelInfo::GetLargestLodDistance (FUN_003A5380):
        // SetupEntityVisibility (0x0035EFD8) has a hardcoded 330m check at 0x35F5AC. When distance > 330.0f,
        // it calls GetLargestLodDistance at 0x35F5E4 (return 0x35F5EC). If distance < largestLodDistance,
        // it clamps distance = largestLodDistance (mov.s $f20, $f0 at 0x35F604), which causes GetAtomicFromDistance
        // to return NULL, forcing a hard pop-in wall at exactly 330m! Returning 0.0f here makes `distance < 0.0f`
        // evaluate false, taking bc1fl 0x35f60c to skip the clamp completely so objects render at their true extended
        // LOD distance.
        // Furthermore, SetupEntityVisibility and SetupBigBuildingVisibility check `distance - 50.0f < largestLodDistance`
        // to decide whether to stream in models. At high speed (144 km/h = 40 m/s), a static 50m margin only gives 1.2s
        // of advance warning, causing billboards, streetlamps, and trees to pop in late. For streaming call sites,
        // we add a velocity-aware prefetch bonus so models stream well ahead of high-speed travel.
        // Small attached props have tiny IDE distances (25m-40m); enforcing a 400m floor ensures CStreaming
        // queues them well before the camera reaches propFloor (350m-950m).
        PS2_GUEST_CC void largestLodDistance(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = GPR_U32(ctx, 31);
            const float viewFactor = effectiveView();

            g_largestLodDistance(rdram, ctx, runtime);

            if (viewFactor <= 1.0f)
                return;

            if (ra == kSetupEntityVisibility330ClampReturn)
            {
                ctx->f[0] = 0.0f;
                g_statClamp330Bypasses.fetch_add(1, std::memory_order_relaxed);
            }
            else if (ra == kSetupEntityVisibilityPrefetchNoFadeReturn ||
                     ra == kSetupEntityVisibilityPrefetchWithFadeReturn ||
                     ra == kSetupBigBuildingPrefetchNoFadeReturn ||
                     ra == kSetupBigBuildingPrefetchWithFadeReturn)
            {
                const float speed = g_cameraSpeed.load(std::memory_order_relaxed);
                // Advance streaming prefetch proportional to vehicle speed and view distance
                const float prefetchBonus = std::max(60.0f, speed * 3.5f) * (viewFactor - 1.0f);
                ctx->f[0] += prefetchBonus;
                g_statPrefetchLookahead.fetch_add(1, std::memory_order_relaxed);
            }
        }

        bool isVehicle(uint32_t entity)
        {
            const uint32_t pool = static_cast<uint32_t>(rd32(kCarPool));
            if (!pool)
                return false;
            const uint32_t entries = static_cast<uint32_t>(rd32(pool));
            const uint32_t size = std::min<uint32_t>(static_cast<uint32_t>(rd32(pool + 8u)), 1024u);
            constexpr uint32_t kCarSize = 0x8C0u;
            return entity >= entries && entity < entries + size * kCarSize && ((entity - entries) % kCarSize == 0u);
        }

        // SetupEntityVisibility (0x0035EFD8):
        // Rockstar's PS2 GS fillrate clamp subject entities returning 2 (foliage with bit 0x40, distance-fading entities
        // with bit 36, storefront signs, fences, street poles, and trees) to an aggressive 30m box clamp in ScanSectorList
        // and ScanBigBuildingList (abs(dx) < 30.0f && abs(dy) < 30.0f). Any entity >= 30.0f away is immediately discarded.
        // When viewFactor > 1.0f, overriding return value 2 -> 1 routes them directly to the primary 2000-capacity render
        // lists (0x744AC0 opaque, 0x742B80 transparent), rendering them natively at their full extended LOD distance.
        PS2_GUEST_CC void setupEntityVisibility(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ent = GPR_U32(ctx, 4);
            g_setupEntityVisibility(rdram, ctx, runtime);
            const float viewFactor = effectiveView();
            if (viewFactor > 1.0f && GPR_U32(ctx, 2) == 2u)
            {
                SET_GPR_U32(ctx, 2, 1u);
                if (ent >= 0x00010000u && ent < 0x02000000u)
                {
                    const uint32_t hi = static_cast<uint32_t>(rd32(ent + 0x4Cu));
                    constexpr uint32_t kHiDistanceFade = 1u << 4; // bit 36 in 64-bit entity flags
                    if (hi & kHiDistanceFade)
                        wr32(ent + 0x4Cu, static_cast<int32_t>(hi & ~kHiDistanceFade));
                }
                g_statPropsBoosted.fetch_add(1, std::memory_order_relaxed);
            }
}
 
// ScanSectorList_FrustumTriangle (FUN_0035DEA8) - extends on-foot frustum from 300m to view distance
        // Rockstar's on-foot sector rasterization uses a hardcoded 300m frustum ray depth (0x43960000).
        // This hook scales the ray endpoints to match the view distance setting.
        PS2_GUEST_CC void scanFrustumTriangleHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const float view = percent(g_view);
            if (view > 1.0f)
            {
                // TODO: Implement frustum ray depth scaling.
                // The function computes frustum triangle vertices with 300m ray depth.
                // The VU1 microprogram reads the ray depth from VU1 data memory.
                // Need to patch the 300m value in VU1 data memory after the original writes it.
                // For now, just call the original.
            }
            g_origScanFrustumTriangle(rdram, ctx, runtime);
        }
 
        // CShadows::StoreCarLightShadow (0x002E1140):
        // Prevents parked / stationary cars (m_pDriver == nullptr at vehicle +0x384) from storing headlight beam shadows.
        PS2_GUEST_CC void storeCarLightShadow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t veh = GPR_U32(ctx, 4);
            if (veh >= 0x00010000u && veh < 0x02000000u && !rd32(veh + 0x384u))
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_storeCarLightShadow(rdram, ctx, runtime);
        }

        // CShadows::RenderHeadLightBeams (0x002E23A0):
        // Deactivates any headlight beam slot belonging to a parked car before RegisterCorona is called.
        PS2_GUEST_CC void renderHeadLightBeams(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            constexpr uint32_t kSlots = 0x0051E510u;
            for (uint32_t i = 0; i < 32u; ++i)
            {
                const uint32_t slot = kSlots + i * 80u;
                if (rd8(slot + 0x34u))
                {
                    const uint32_t veh = static_cast<uint32_t>(rd32(slot + 0x2Cu));
                    if (veh >= 0x00010000u && veh < 0x02000000u && !rd32(veh + 0x384u))
                    {
                        wr8(slot + 0x34u, 0u);
                    }
                }
            }
            g_renderHeadLightBeams(rdram, ctx, runtime);
        }

        // CEntity::Process2dEffects (0x003C35A8):
        // Prevents parked cars (no driver) from processing 2DFX headlight / tail light coronas.
        PS2_GUEST_CC void process2dEffects(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ent = GPR_U32(ctx, 4);
            if (ent >= 0x00010000u && ent < 0x02000000u && isVehicle(ent) && !rd32(ent + 0x384u))
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_process2dEffects(rdram, ctx, runtime);
        }

        // The spot finder FUN_00267928(x, y, dirx, diry, distance, cos, nodes, ...) looks for a road node `distance` (110 x
        // GenerationDistMultiplier for traffic) ahead along dir, among a list it rebuilds every 64 frames with FUN_00269228:
        // up to 250 nodes in a square of +-310 m around the player, in grid order. With the population distance the ring
        // in view a new car has to stand in (100-160 x gen) moves past that square, and nearly every new car was deleted.
        // The list's centre moves ahead instead, distance x (1 - 1 / factor) along the finder's direction: the same square,
        // so no more nodes than the game's, over the ring. The game's own at 0.
        constexpr uint32_t kSpotFinder = 0x00267928u, kSpotFinderEnd = 0x00267E98u, kNodeList = 0x00269228u;
        constexpr uint32_t kPedSpotFinder = 0x00268048u, kPedNodeListReturn = 0x0026812Cu;
        PS2Runtime::RecompiledFunction g_spotFinder = nullptr, g_pedSpotFinder = nullptr, g_nodeList = nullptr;
        float g_spotDir[2] = {0.0f, 0.0f}, g_spotDistance = 0.0f;
        float g_pedNodeShift = 0.0f;
        bool g_pedFarWindow = false;
        uint32_t g_pedSpotPass = 0;
        PS2_GUEST_CC void spotFinder(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kSpotFinder)
            {
                g_spotDir[0] = ctx->f[14];
                g_spotDir[1] = ctx->f[15];
                g_spotDistance = ctx->f[16];
            }
            g_spotFinder(rdram, ctx, runtime);
        }
        // FUN_00268048(CPathFind, pos, ..., nearestInView $f12, farthestInView $f13, nearestOut $f14, farthestOut $f15):
        // Stratifies the in-view real pedestrian spawn ring across close, medium, and far sub-bands within the currently
        // cached pavement node window so raising Population distance populates the visible range without leaving a hollow
        // gap near the player. It begins at the caller's nearest (35 x the factor: 175 m at the most) - nearer, peds appear
        // in plain sight; VCS_PED_INVIEW_K brings it in for a test (the spawn rings' note above).
        // the peds in view (+-40 degrees round the camera's forward) beyond 90 m, counted once a game frame
        int farInView()
        {
            static int32_t frame = -1;
            static int count = 0;
            const int32_t now = rd32(0x004CD124u); // the game's frame counter (kFrameCounter, below)
            if (now == frame)
                return count;
            frame = now;
            count = 0;
            const uint32_t pool = static_cast<uint32_t>(rd32(kPedPool));
            if (!pool)
                return 0;
            const uint32_t entries = static_cast<uint32_t>(rd32(pool)), flags = static_cast<uint32_t>(rd32(pool + 4u));
            const uint32_t size = static_cast<uint32_t>(rd32(pool + 8u));
            const float cx = rdf(kCameraPos), cy = rdf(kCameraPos + 4u);
            float fx = rdf(kCameraFront), fy = rdf(kCameraFront + 4u);
            const float fl = std::hypot(fx, fy);
            fx /= fl > 0.0f ? fl : 1.0f;
            fy /= fl > 0.0f ? fl : 1.0f;
            for (uint32_t i = 0; i < size && i < 512u; ++i)
            {
                if (g_rdram[(flags + i) & PS2_RAM_MASK] & 0x80u)
                    continue;
                const uint32_t e = entries + i * 0xD20u;
                if (rd32(e + 0x8F4u) != 1) // the population's own (not the player, cops, a mission's)
                    continue;
                const float dx = rdf(e + 0x30u) - cx, dy = rdf(e + 0x34u) - cy, d = std::hypot(dx, dy);
                count += d > 90.0f && dx * fx + dy * fy >= 0.766f * d;
            }
            return count;
        }

        // The crowd bands' rings (g_bands), as AddToPopulation's four floats ($f12..$f15): a ring only where a band is short
        // - the near band first, in view and out of view (in view from 10 m for the camera-cut fill: the picture is new); a closed ring
        // (nearest = farthest) finds no spot. Set at AddToPopulation's entry and again at its spot finder's call (0x2B1E34): on one
        // path it makes its in-view ring again from its own 35 / 60 m (0x2B1A00, with the cars below their cap), and on
        // retries it adds 30-60 m to that ring - closed it stays closed.
        constexpr uint32_t kAddToPopulationFinds = 0x002B1E3Cu; // the return address of its call to FUN_00268048
        bool g_bandFill = false;
        void bandRings(R5900Context *ctx)
        {
            const Bands bands = bandCounts();
            // the total too: peds made in view near walk out into the middle band, where a ped in view never fades - at a
            // standing camera the middle band grew to 70+ of 25 (2026-11-13)
            const bool room = bands.nearCount + bands.midCount < bandNear() + bandMid();
            const bool nearShort = room && bands.nearCount < bandNear(), midShort = room && bands.midCount < bandMid();
            // Both rings span their band (2026-11-13: out of view 10-60 m alone, the in-view ring closed, put the whole
            // crowd in a knot around the player and none down the street). In view no nearer than before the bands (a ped
            // made there is seen standing up; farther the faster the camera); the middle band to 155 m, the node list's
            // reach (160 m).
            const float inMin = g_bandFill ? 10.0f : std::max(55.0f, 40.0f + 1.5f * g_cameraSpeed.load(std::memory_order_relaxed));
            auto ring = [&](int lo, int hi, float nearLo) {
                const float a = nearShort ? nearLo : midShort ? std::max(nearLo, kBandNear) : 0.0f;
                const float b = nearShort ? kBandNear : midShort ? kBandMidSpawn : 0.0f;
                ctx->f[lo] = a < b ? a : 0.0f;
                ctx->f[hi] = a < b ? b : 0.0f;
            };
            ring(14, 15, 25.0f);
            ring(12, 13, inMin);
            // the farthest in view is also the radius the finder takes links within, out of view too (FUN_00267E98):
            // a closed in-view ring is empty (nearest = farthest) at the out-of-view ring's reach, never 0
            if (ctx->f[13] <= ctx->f[12])
                ctx->f[12] = ctx->f[13] = ctx->f[15];
        }

        // The crowd bands' handover in (CROWD_BANDS_PLAN.md step 4): a walker come in past 200 m in view becomes a real ped
        // in its place through AddToPopulation's own making of one - its spot finder answered with the walker's place
        // and link (here), AddPed given its model, type and place (addPed), the new ped turned its way and set walking
        // that way (setWanderPath: +0x8E0 / +0x8E4 the rotation now / wanted, forward (-sin, cos); +0x78A the wander
        // direction, 0 north .. 7 north-west clockwise - game-internals.md "The ped spot finder"). One per AddToPopulation
        // call, while the middle band has room and a ped of its model lives (its model is loaded).
        constexpr uint32_t kAddPed = 0x002B2908u, kAddPedReturn = 0x002B2568u;
        constexpr uint32_t kSetWanderPath = 0x00206568u, kSetWanderReturn = 0x002B2764u;
        struct HandIn
        {
            bool active = false, made = false;
            vcs::distant::Handover h{};
        };
        HandIn g_handIn;

        PS2_GUEST_CC void pedSpotFinder(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram; // (farInView reads through it)
            if (ctx->pc == kPedSpotFinder && g_handIn.active && GPR_U32(ctx, 31) == kAddToPopulationFinds)
            {
                // the walker's spot: position (a3), its link's nodes (t0, t1) and place along it (t2); found
                const vcs::distant::Handover &h = g_handIn.h;
                const uint32_t pos = GPR_U32(ctx, 7);
                wrf(pos, h.x);
                wrf(pos + 4u, h.y);
                wrf(pos + 8u, h.z);
                wr32(GPR_U32(ctx, 8), h.from);
                wr32(GPR_U32(ctx, 9), h.to);
                wrf(GPR_U32(ctx, 10), h.t);
                SET_GPR_U32(ctx, 2, 1);
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            if (ctx->pc == kPedSpotFinder && bandsOn() && GPR_U32(ctx, 31) == kAddToPopulationFinds)
                bandRings(ctx);
            if (ctx->pc == kPedSpotFinder)
            {
                const float k = pedDistance();
                if (k > 1.0f && !bandsOn()) // (the crowd bands set the rings in addToPopulation)
                {
                    const float base = g_genBase > 0.0f ? g_genBase : 1.0f;
                    const float speed = g_cameraSpeed.load(std::memory_order_relaxed);
                    // Safe forward distance so pedestrians never pop in immediately in front of the vehicle/player bumper:
                    // stationary: 55m; at 30 m/s (108 km/h): 85m; at 50 m/s (180 km/h): 115m.
                    const float safeInViewMin = std::max(g_pedInMin, 40.0f + speed * 1.5f);
                    const float kIn = g_pedInMaxK > 0.0f ? std::min(k, g_pedInMaxK) : k; // the spawn rings: genReader's note
                    const float minLo = std::max(safeInViewMin, std::min(ctx->f[12], 35.0f * base * kIn));
                    const float cacheReach = 155.0f + g_pedNodeShift;
                    const float maxHi = std::max(minLo + 45.0f, std::min(70.0f * base * kIn, cacheReach));
                    const uint32_t pass = g_pedSpotPass++ & 3u;
                    if (g_pedInViewCap > 0 && farInView() >= g_pedInViewCap)
                    {
                        // enough far down the street already: no ring in view this time (out of view only). Empty at
                        // the out-of-view reach, not (1e6, 0): the farthest in view is the radius the finder takes
                        // links within (FUN_00267E98), so 0 closed both rings - why this cap starved the city
                        ctx->f[12] = ctx->f[13] = std::max(ctx->f[13], ctx->f[15]);
                    }
                    else if (maxHi > minLo + 40.0f)
                    {
                        const float span = maxHi - minLo;
                        const float band = std::max(55.0f, span * 0.42f);
                        const float t = static_cast<float>(pass) / 3.0f;
                        ctx->f[12] = minLo + (span - band) * t;
                        ctx->f[13] = ctx->f[12] + band;
                    }
                    else
                    {
                        ctx->f[12] = minLo;
                        ctx->f[13] = maxHi;
                    }
                }
            }
            g_pedSpotFinder(rdram, ctx, runtime);
        }
        PS2_GUEST_CC void nodeList(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kNodeList)
            {
                const float k = g_carRings > 1 ? g_carSpawnK : carDistance(), kp = pedDistance();
                const uint32_t ra = GPR_U32(ctx, 31);
                if (k > 1.0f && ra >= kSpotFinder && ra < kSpotFinderEnd)
                {
                    g_rdram = rdram;
                    const uint32_t pos = GPR_U32(ctx, 5); // the centre (x, y) on the finder's stack
                    const float shift = g_spotDistance * (1.0f - 1.0f / k);
                    wrf(pos, rdf(pos) + g_spotDir[0] * shift);
                    wrf(pos + 4u, rdf(pos + 4u) + g_spotDir[1] * shift);
                }
                else if (ra == kPedNodeListReturn)
                {
                    if (kp > 1.0f && !bandsOn()) // (the crowd bands' rings lie round the player: the game's window)
                    {
                        g_rdram = rdram;
                        g_pedFarWindow = !g_pedFarWindow;
                        const float shift = g_pedFarWindow
                                                ? (145.0f * std::min(1.0f, (kp - 1.0f) / 3.5f))
                                                : (40.0f * std::min(1.0f, (kp - 1.0f) / 3.0f));
                        g_pedNodeShift = shift;
                        const uint32_t pos = GPR_U32(ctx, 5);
                        wrf(pos, rdf(pos) + rdf(kCameraFront) * shift);
                        wrf(pos + 4u, rdf(pos + 4u) + rdf(kCameraFront + 4u) * shift);
                    }
                    else
                    {
                        g_pedNodeShift = 0.0f;
                    }
                }
            }
            g_nodeList(rdram, ctx, runtime);
        }

        // FUN_0018F5D0 (the world's clear before a load / restart) deletes the peds with `for (i = 0; i < pool size; i++)
        // if ((ped = GetAt(pool, i))) delete ped;` - GetAt FUN_00471788 takes a handle (slot << 8 | the slot's flag byte),
        // so i is slot 0 with flag byte i: below 128 that matches slot 0's 7-bit id when it is in use (the PS2 deletes
        // that one ped; the pool's flags are reset after). From 128 up it matches slot 0's byte when it is FREE (bit 7):
        // with more than 128 peds a load "deleted" a ped that was not there and corrupted memory - freezes within
        // seconds, the heap's count negative, broken atomic lists (game-internals.md 9h). The call from there gets an
        // invalid handle for i >= 128: what the PS2's 70 slots did.
        constexpr uint32_t kPedGetAt = 0x00471788u, kClearGetAtReturn = 0x0018F870u;
        PS2Runtime::RecompiledFunction g_pedGetAt = nullptr;
        PS2_GUEST_CC void pedGetAt(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 31) == kClearGetAtReturn && GPR_U32(ctx, 5) >= 128u)
                SET_GPR_U32(ctx, 5, 0xFFFFFFFFu);
            g_pedGetAt(rdram, ctx, runtime);
        }

        // CPed::IsPedPointerValid_NotInWorld (FUN_0020C3C8) and CPed::IsPedPointerValid (FUN_0020C400) take GetHandle's
        // slot (FUN_004701B8: (ped - entries) / 0xD20 by its multiply, -1 outside the pool) and compare it with the PS2's
        // pool size compiled in (sltiu 0x47 / 0x46): every ped in a slot from 70 up was "not valid". IsPedPointerValid is
        // what CPed::ScanForEntities' every-frame pass (FUN_001EEEB8) drops near peds by, and CWeapon::FireMelee
        // (FUN_002C1D80) only tries the attacker's near peds (+0x6F8), so with the larger pool most of the street's peds
        // could not be punched, clubbed or knifed - bullets and cars, which go through the world's collision, still hurt
        // them (the player's report, 2026-11-15; game-internals.md 9h / 12h). Both done here against the pool's own size:
        // GetHandle already gives -1 past it, so for the PS2's 70 slots the answers are the game's. VCS_PED_VALID=0: the
        // original functions (A / B).
        constexpr uint32_t kPedValidNotInWorld = 0x0020C3C8u, kPedValid = 0x0020C400u;
        constexpr uint32_t kPlayers = 0x004E4910u, kPlayerInFocus = 0x004CD128u; // CWorld::Players (0x190 each), byte
        std::atomic<uint64_t> g_pedValidCalls{0}, g_pedValidHigh{0}; // "pedvalid": calls, true answers for slots >= 70
        bool pedSlotValid(uint32_t ped)
        {
            const uint32_t pool = static_cast<uint32_t>(rd32(kPedPool));
            const uint32_t slot = (ped - static_cast<uint32_t>(rd32(pool))) * 0xD8FD8FD9u >> 5;
            const bool valid = slot < static_cast<uint32_t>(rd32(pool + 8u));
            g_pedValidCalls.fetch_add(1, std::memory_order_relaxed);
            if (valid && slot >= 70u)
                g_pedValidHigh.fetch_add(1, std::memory_order_relaxed);
            return valid;
        }
        PS2_GUEST_CC void pedValidNotInWorld(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            g_rdram = rdram;
            const uint32_t ped = GPR_U32(ctx, 4);
            SET_GPR_U32(ctx, 2, ped != 0u && pedSlotValid(ped) ? 1u : 0u);
            ctx->pc = GPR_U32(ctx, 31);
        }
        PS2_GUEST_CC void pedValid(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            g_rdram = rdram;
            const uint32_t ped = GPR_U32(ctx, 4);
            // in the world (an entry list at +0xE4), or the player in focus (FindPlayerPed, FUN_0024A430)
            const bool valid = ped != 0u && pedSlotValid(ped) &&
                               (rd32(ped + 0xE4u) != 0 || static_cast<int32_t>(ped) == rd32(kPlayers + rd8(kPlayerInFocus) * 0x190u));
            SET_GPR_U32(ctx, 2, valid ? 1u : 0u);
            ctx->pc = GPR_U32(ctx, 31);
        }

        // CVehicle::IsVehiclePointerValid_NotInWorld (FUN_003EA008) and the SCM command FUN_003D64C8 (opcode 0x034B,
        // DOES_VEHICLE_EXIST) hardcode the PS2's 40-slot vehicle pool (`sltiu 0x29` in FUN_003EA008; `((slot - 1) < 0x27)`
        // in FUN_003D64C8). With `kLargeCars` (140), any vehicle spawned from slot 40 up - such as DomestoBot in DIA_C3
        // when sub_1e8d runs OP 0x034B($G1517) after Armando's cutscene (issue 207) - fails 0x034B, skips 0x0325(car, 0)
        // to clear its frozen flags, and stays stuck in place. Both check the pool's dynamic size instead. VCS_CAR_VALID=0:
        // keep the original PS2 bounds (A / B).
        constexpr uint32_t kCarValidNotInWorld = 0x003EA008u;
        constexpr uint32_t kCarScriptValid = 0x003D64C8u, kCarScriptValidResume = 0x003D64F0u;
        constexpr uint32_t kCollectScriptParams = 0x00254B90u, kScriptParam0 = 0x0050DEF8u;
        std::atomic<uint64_t> g_carValidCalls{0}, g_carValidHigh{0};
        std::atomic<uint64_t> g_carScriptCalls{0}, g_carScriptHigh{0};
        bool carSlotValid(uint32_t veh)
        {
            const uint32_t pool = static_cast<uint32_t>(rd32(kCarPool));
            if (!pool)
                return false;
            const uint32_t diff = veh - static_cast<uint32_t>(rd32(pool));
            const uint32_t size = static_cast<uint32_t>(rd32(pool + 8u));
            const bool valid = diff < size * 0x8C0u && (diff % 0x8C0u) == 0u;
            g_carValidCalls.fetch_add(1, std::memory_order_relaxed);
            if (valid && diff >= 40u * 0x8C0u)
                g_carValidHigh.fetch_add(1, std::memory_order_relaxed);
            return valid;
        }
        PS2_GUEST_CC void carValidNotInWorld(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            g_rdram = rdram;
            const uint32_t veh = GPR_U32(ctx, 4);
            SET_GPR_U32(ctx, 2, veh != 0u && carSlotValid(veh) ? 1u : 0u);
            ctx->pc = GPR_U32(ctx, 31);
        }
        bool carHandleScriptValid(int32_t handle)
        {
            const int32_t slot = handle >> 8;
            const uint32_t pool = static_cast<uint32_t>(rd32(kCarPool));
            if (!pool || slot <= 0)
                return false;
            const uint32_t size = static_cast<uint32_t>(rd32(pool + 8u));
            if (size <= 1u || static_cast<uint32_t>(slot) >= size)
                return false;
            const uint32_t entries = static_cast<uint32_t>(rd32(pool));
            const uint32_t flags = static_cast<uint32_t>(rd32(pool + 4u));
            return entries != 0u && rd8(flags + static_cast<uint32_t>(slot)) == (static_cast<uint32_t>(handle) & 0xFFu);
        }
        PS2_GUEST_CC void carScriptValid(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;
            if (ctx->pc != kCarScriptValidResume)
            {
                const uint32_t sp = ADD32(GPR_U32(ctx, 29), static_cast<uint32_t>(-0x20));
                SET_GPR_S32(ctx, 29, static_cast<int32_t>(sp));
                wr64(sp, GPR_U64(ctx, 16));
                wr64(ADD32(sp, 8u), GPR_U64(ctx, 17));
                wr64(ADD32(sp, 16u), GPR_U64(ctx, 31));
                const uint32_t script = GPR_U32(ctx, 4);
                SET_GPR_U64(ctx, 16, GPR_U64(ctx, 4));
                SET_GPR_S32(ctx, 17, 0x00510000);
                SET_GPR_S32(ctx, 5, static_cast<int32_t>(ADD32(script, 0x10u)));
                SET_GPR_S32(ctx, 6, 1);
                SET_GPR_S32(ctx, 7, static_cast<int32_t>(kScriptParam0));
                SET_GPR_U32(ctx, 31, kCarScriptValidResume);
                if (!runtime->dispatchGuestBranch(rdram, ctx, kCollectScriptParams, 0x003D64E8u, kCarScriptValidResume,
                                                  PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
                {
                    return;
                }
                g_rdram = rdram;
            }
            const uint32_t script = GPR_U32(ctx, 16);
            const int32_t handle = rd32(kScriptParam0);
            bool cond = carHandleScriptValid(handle);
            g_carScriptCalls.fetch_add(1, std::memory_order_relaxed);
            if (cond && (handle >> 8) >= 40)
                g_carScriptHigh.fetch_add(1, std::memory_order_relaxed);
            if (rd8(script + 0x20Cu) != 0u)
                cond = !cond;
            const uint16_t andor = rd16(script + 0x206u);
            if (andor == 0u)
            {
                wr8(script + 0x209u, cond ? 1u : 0u);
            }
            else
            {
                const uint16_t nextAndOr = static_cast<uint16_t>(andor - 1u);
                wr16(script + 0x206u, nextAndOr);
                if (andor < 9u)
                {
                    if (rd8(script + 0x209u) != 0u)
                        wr8(script + 0x209u, cond ? 1u : 0u);
                }
                else
                {
                    if (rd8(script + 0x209u) != 0u)
                        cond = true;
                    wr8(script + 0x209u, cond ? 1u : 0u);
                    if (nextAndOr < 21u)
                        wr16(script + 0x206u, 0u);
                }
            }
            const uint32_t sp = GPR_U32(ctx, 29);
            SET_GPR_U64(ctx, 16, rd64(sp));
            SET_GPR_U64(ctx, 2, 0u);
            SET_GPR_U64(ctx, 17, rd64(ADD32(sp, 8u)));
            const uint64_t ra = rd64(ADD32(sp, 16u));
            SET_GPR_U64(ctx, 31, ra);
            SET_GPR_S32(ctx, 29, static_cast<int32_t>(ADD32(sp, 0x20u)));
            ctx->pc = static_cast<uint32_t>(ra);
        }

        // the pools' constructors, from CPools::Initialise only: larger pools when the main heap has the room.
        // VCS_POOLS=peds,vehicles sets the sizes for a test (0 or missing: the game's).
        bool largePools() { return true; }
        uint32_t poolSizeFor(uint32_t requested, int which, uint32_t large)
        {
            if (const char *env = std::getenv("VCS_POOLS"))
            {
                unsigned peds = 0, cars = 0;
                std::sscanf(env, "%u,%u", &peds, &cars);
                const unsigned want = which ? cars : peds;
                return want ? want : requested;
            }
            return largePools() ? std::max(requested, large) : requested;
        }
        PS2_GUEST_CC void pedPoolCtor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 31) == kPedPoolReturn)
                SET_GPR_U32(ctx, 5, poolSizeFor(GPR_U32(ctx, 5), 0, kLargePeds));
            g_pedPoolCtor(rdram, ctx, runtime);
        }
        PS2_GUEST_CC void carPoolCtor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 31) == kCarPoolReturn)
                SET_GPR_U32(ctx, 5, poolSizeFor(GPR_U32(ctx, 5), 1, kLargeCars));
            g_carPoolCtor(rdram, ctx, runtime);
        }

        // CCarGenerators::Process (FUN_0040a9e0) evaluates parked/static car generators in 16 time slices
        // across frames. In the original game, generators used hardcoded squared distance limits of
        // 25600.0f (160m) for CheckForSpawning and 28900.0f (170m) for CCarGenerator::Process.
        // At high driving speeds (e.g. Banshee at 45-55 m/s), 160m only provides ~3 seconds lookahead,
        // which across 16 frame slices is insufficient for CStreaming to queue, load, and instantiate the
        // vehicle (e.g. Firetruck at the Downtown fire station, parked cars near Pay 'n' Spray).
        // We replace CCarGenerators::Process with a speed-scaled lookahead of 450m-625m so parked vehicles
        // are streamed and placed well before arrival.
        constexpr uint32_t kCarGeneratorsProcess = 0x0040A9E0u;
        constexpr uint32_t kFindPlayerCoors = 0x0024A150u;
        constexpr uint32_t kFindPlayerPed = 0x0024A2D0u;
        constexpr uint32_t kFunc408058 = 0x00408058u;
        constexpr uint32_t kCheckForSpawning = 0x0040A418u;
        constexpr uint32_t kCarGeneratorProcess = 0x0040B348u;

        PS2Runtime::RecompiledFunction g_carGeneratorsProcess = nullptr;
        PS2Runtime::RecompiledFunction g_findPlayerCoors = nullptr;
        PS2Runtime::RecompiledFunction g_findPlayerPed = nullptr;
        PS2Runtime::RecompiledFunction g_func408058 = nullptr;
        PS2Runtime::RecompiledFunction g_checkForSpawning = nullptr;
        PS2Runtime::RecompiledFunction g_carGenProcess = nullptr;

        std::atomic<uint32_t> g_statCarGenChecks{0};
        std::atomic<uint32_t> g_statCarGenActive{0};

        // The parked cars at the population distance (2026-11-11, the player's report: parked cars and the hospital's
        // ambulance appearing right in front of them with the detailed city drawn far). FUN_0040A9E0 spawns a generator's
        // car when the player comes within 160 m (25600.0, squared) and handles a queued one within 170 m (28900.0) -
        // immediates, patched in game/vcs/overrides.toml to read guest RAM kCarGenSlots / + 4, written here before every
        // call: the game's values times the population distance squared (the game's own at 100 %). The removal
        // (FUN_00433378) takes parked cars away out of view past 160 m x GenerationDistMultiplier, which the same setting
        // scales: spawned within it, they stay.
        constexpr uint32_t kCarGenSlots = 0x0007FF4Cu; // next to kOffscreenSlots
        PS2_GUEST_CC void carGeneratorsHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;
            const float k = carDistance();
            wrf(kCarGenSlots, 25600.0f * k * k);
            wrf(kCarGenSlots + 4u, 28900.0f * k * k);
            g_carGeneratorsProcess(rdram, ctx, runtime);
        }

        // (unused: a previous agent's rewrite, which calls guest functions from host code - AGENTS.md rule 2)
        PS2_GUEST_CC void carGeneratorsProcess(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;

            const uint32_t returnAddress = GPR_U32(ctx, 31);
            const uint32_t originalSp = GPR_U32(ctx, 29);
            const uint32_t sp = originalSp - 0x190u;
            SET_GPR_U32(ctx, 29, sp);

            uint64_t saved_s[8];
            for (int i = 0; i < 8; ++i)
                saved_s[i] = GPR_U64(ctx, 16 + i);
            const float saved_f20 = ctx->f[20];

            wr32(sp + 0x40u, 0);
            wr32(sp + 0x48u, 0);
            wr32(sp + 0x90u, 0);
            wr32(sp + 0x98u, 0);

            const uint32_t frameCounter = static_cast<uint32_t>(rd32(0x4CD124u));
            const uint32_t slice = frameCounter & 0x0Fu;

            SET_GPR_U32(ctx, 4, sp + 0xF0u);
            SET_GPR_U32(ctx, 31, 0x40AA44u);
            ctx->pc = kFindPlayerCoors;
            g_findPlayerCoors(rdram, ctx, runtime);

            const float playerX = rdf(sp + 0xF0u);
            const float playerY = rdf(sp + 0xF4u);

            SET_GPR_U32(ctx, 31, 0x40AA68u);
            ctx->pc = kFindPlayerPed;
            g_findPlayerPed(rdram, ctx, runtime);
            const uint32_t playerPed = GPR_U32(ctx, 2);

            const int16_t numGenerators = static_cast<int16_t>(rd16(0x4CD674u));
            int32_t startIdx = static_cast<int32_t>((slice * 300) >> 4);
            int32_t endIdx = static_cast<int32_t>(((slice + 1) * 300) >> 4);
            if (endIdx > numGenerators)
                endIdx = numGenerators;

            const float speed = g_cameraSpeed.load(std::memory_order_relaxed);
            const float viewFactor = percent(g_view);
            const float mult = std::max(1.0f, std::min(viewFactor, 1.5f));
            const float baseDist = std::max(500.0f, 380.0f + speed * 4.0f) * mult;
            const float thresh1Sq = baseDist * baseDist;
            const float dist2 = baseDist + 25.0f;
            const float thresh2Sq = dist2 * dist2;

            const uint32_t pathsPtr = static_cast<uint32_t>(rd32(0x487490u));
            const uint32_t coordsTable = pathsPtr ? static_cast<uint32_t>(rd32(pathsPtr)) : 0u;

            if (coordsTable && startIdx < endIdx)
            {
                for (int32_t i = startIdx; i < endIdx; ++i)
                {
                    g_statCarGenChecks.fetch_add(1, std::memory_order_relaxed);
                    const int16_t genIndex = static_cast<int16_t>(rd16(0x74D0E8u + static_cast<uint32_t>(i) * 2u));
                    const uint32_t entryPtr = coordsTable + static_cast<uint32_t>(genIndex) * 10u;
                    const int16_t rawX = static_cast<int16_t>(rd16(entryPtr));
                    const int16_t rawY = static_cast<int16_t>(rd16(entryPtr + 2u));
                    const float genX = static_cast<float>(rawX) * 0.125f;
                    const float genY = static_cast<float>(rawY) * 0.125f;

                    const float dx = genX - playerX;
                    const float dy = genY - playerY;
                    const float distSq = dx * dx + dy * dy;

                    const uint32_t activeAddr = 0x74D340u + static_cast<uint32_t>(i);
                    if (distSq < thresh1Sq)
                    {
                        const uint8_t bActive = rd8(activeAddr);
                        if (bActive == 0)
                        {
                            wr8(activeAddr, 1);
                            g_statCarGenActive.fetch_add(1, std::memory_order_relaxed);
                            if (playerPed != 0)
                            {
                                SET_GPR_U32(ctx, 31, 0x40AB9Cu);
                                ctx->pc = kFunc408058;
                                g_func408058(rdram, ctx, runtime);
                                const uint32_t randVal = GPR_U32(ctx, 2) & 100u;

                                const uint8_t playerIdx = rd8(0x4CD128u);
                                const uint32_t multPtr = static_cast<uint32_t>(rd32(0x4E4910u + static_cast<uint32_t>(playerIdx) * 400u));
                                const uint16_t thresh = multPtr ? rd16(multPtr + 0x91Cu) : 0u;

                                if (randVal < thresh)
                                {
                                    SET_GPR_U32(ctx, 4, static_cast<uint32_t>(genIndex));
                                    SET_GPR_U32(ctx, 31, 0x40ABD0u);
                                    ctx->pc = kCheckForSpawning;
                                    g_checkForSpawning(rdram, ctx, runtime);
                                }
                            }
                        }
                    }
                    else
                    {
                        wr8(activeAddr, 0);
                    }
                }
            }

            const uint32_t sliceEntry = 0x7166F0u + slice * 48u;
            const uint32_t state = static_cast<uint32_t>(rd32(sliceEntry + 32u));
            if (state != 0)
            {
                const float p1x = rdf(sliceEntry + 0u);
                const float p1y = rdf(sliceEntry + 4u);
                const float p1z = rdf(sliceEntry + 8u);
                const float p2x = rdf(sliceEntry + 16u);
                const float p2y = rdf(sliceEntry + 20u);
                const float p2z = rdf(sliceEntry + 24u);

                const float midX = (p1x + p2x) * 0.5f;
                const float midY = (p1y + p2y) * 0.5f;
                const float midZ = (p1z + p2z) * 0.5f;

                SET_GPR_U32(ctx, 4, sp + 0x130u);
                SET_GPR_U32(ctx, 31, 0x40AC88u);
                ctx->pc = kFindPlayerCoors;
                g_findPlayerCoors(rdram, ctx, runtime);

                const float curPx = rdf(sp + 0x130u);
                const float curPy = rdf(sp + 0x134u);
                const float curPz = rdf(sp + 0x138u);

                const float dx = midX - curPx;
                const float dy = midY - curPy;
                const float dz = midZ - curPz;
                const float distSq = dx * dx + dy * dy + dz * dz;

                if (distSq < thresh2Sq)
                {
                    std::memcpy(rdram + ((sp + 0x120u) & PS2_RAM_MASK), rdram + (sliceEntry & PS2_RAM_MASK), 16);
                    std::memcpy(rdram + ((sp + 0x130u) & PS2_RAM_MASK), rdram + ((sliceEntry + 16u) & PS2_RAM_MASK), 16);

                    SET_GPR_U32(ctx, 4, sp + 0x120u);
                    SET_GPR_U32(ctx, 5, sp + 0x130u);
                    SET_GPR_U32(ctx, 31, 0x40AD30u);
                    ctx->pc = kCarGeneratorProcess;
                    g_carGenProcess(rdram, ctx, runtime);
                }

                wr32(sliceEntry + 32u, 0);
            }

            for (int i = 0; i < 8; ++i)
                SET_GPR_U64(ctx, 16 + i, saved_s[i]);
            ctx->f[20] = saved_f20;
            SET_GPR_U32(ctx, 29, originalSp);
            ctx->pc = returnAddress;
        }

        // Crowd LOD (the simulation by distance, as GTA IV / Project2DFX keep far things cheap). CWorld::Process
        // (FUN_001933C0) runs, for every moving entity, UpdateAnim (vtable +0x48, CEntity's FUN_003C50A8), ProcessControl
        // (+0x30; a random ped's FUN_002D8788) and ProcessCollision (+0x34, CPhysical's FUN_00348D40), one pass each,
        // in order. With the population distance most peds are beyond the PS2's own ped range (~65 m), and each costs
        // ~0.06 ms a frame (game-internals.md 9h). A random ped on foot farther than kLodDistance from the camera is
        // processed every second frame (every third past kLodFar; its slot against the frame counter spreads them) and
        // skips all three on the others. Its animation then advances by that many frames' time (UpdateAnim passes the
        // step to FUN_00154D10 in $f12 - a register, no global changes): the ped's speed comes from its animation's root
        // movement over the frame's step (FUN_001F1D38), so it walks the same distance a second and turns at a fraction
        // of the rate - at 70 m and more. And a random ped outside the camera's cone gets the root-only animation update
        // the game already gives vehicles and objects out of view ($a1 = 0; for peds UpdateAnim always asks the full one).
        // Only while a population slider is above 0: the game's own otherwise.
        // VCS_CROWD_LOD=0 turns it off (A / B measures).
        constexpr uint32_t kUpdateAnim = 0x003C50A8u, kRandomPedControl = 0x002D8788u, kProcessCollision = 0x00348D40u;
        constexpr uint32_t kAnimUpdate = 0x00154D10u; // RpAnimBlendClumpUpdateAnimations(dt $f12, clump $a0, all $a1)
        constexpr uint32_t kFrameCounter = 0x004CD124u;
        constexpr float kLodDistance = 70.0f, kLodFar = 110.0f; // every second frame past the first, every third past this
        // (2026-11-12) every fourth past 150 m and every sixth past 220 m: the crowd there is drawn as proxies (vcs_distant)
        // and is most of the population's simulation cost (CWorld::Process 2.1 -> 5.4 ms at sliders 50, PERFORMANCE.md 44).
        // First past 110 / 180 m: a walker there moving 15 / 10 times a second read as fake (the player's report), so
        // 110-150 m keep the third. VCS_CROWD_LOD_TIERS=a,b: the every-N past 150 / 220 m (3,3: as before)
        const std::pair<int, int> kLodTiers = [] {
            int far = 4, farther = 6;
            if (const char *e = std::getenv("VCS_CROWD_LOD_TIERS"))
                std::sscanf(e, "%d,%d", &far, &farther);
            return std::make_pair(std::clamp(far, 1, 30), std::clamp(farther, 1, 30));
        }();
        constexpr float kLodTier = 150.0f, kLodFarther = 220.0f;
        PS2Runtime::RecompiledFunction g_updateAnim = nullptr, g_randomPedControl = nullptr, g_processCollision = nullptr,
                                       g_animUpdate = nullptr;
        struct LodState
        {
            int32_t frame = -1;
            uint8_t every = 1;     // processed one frame in `every` (1: every frame, not a LOD ped)
            bool skip = false;     // not this frame
            bool unseen = false;   // a random ped outside the camera's cone: the cheap animation update
        };
        LodState g_lod[kLargePeds];
        uint32_t g_animClump = 0;  // the clump the next animation update is for, and how
        float g_animTimes = 1.0f;
        bool g_animCheap = false;
        uint64_t g_lodSkipped = 0, g_lodProcessed = 0, g_lodCheap = 0;
        bool crowdLodOn()
        {
            static const bool on = !(std::getenv("VCS_CROWD_LOD") && std::getenv("VCS_CROWD_LOD")[0] == '0');
            return on;
        }
        // this frame's decision for a ped (nullptr: not a ped, or the LOD off)
        const LodState *crowdLod(uint32_t ent)
        {
            const uint32_t pool = static_cast<uint32_t>(rd32(kPedPool));
            const bool larger = g_population.load(std::memory_order_relaxed) > 100 ||
                                g_traffic.load(std::memory_order_relaxed) > 100 ||
                                g_pedestrians.load(std::memory_order_relaxed) > 100;
            if (!pool || !crowdLodOn() || !larger)
                return nullptr;
            const uint32_t entries = static_cast<uint32_t>(rd32(pool)), size = static_cast<uint32_t>(rd32(pool + 8u));
            if (ent < entries || ent >= entries + size * 0xD20u || (ent - entries) % 0xD20u)
                return nullptr;
            const uint32_t slot = (ent - entries) / 0xD20u;
            if (slot >= kLargePeds)
                return nullptr;
            LodState &s = g_lod[slot];
            const int32_t frame = rd32(kFrameCounter);
            if (s.frame != frame)
            {
                s.frame = frame;
                const int32_t createdBy = rd32(ent + 0x8F4u), state = rd32(ent + 0x8C4u);
                const bool random = createdBy == 1 && state != 0x37 && state != 0x39 && state != 0x3A && rd32(ent + 0x538u) == 0;
                const float dx = rdf(ent + 0x30u) - rdf(kCameraPos), dy = rdf(ent + 0x34u) - rdf(kCameraPos + 4u);
                const float dz = rdf(ent + 0x38u) - rdf(kCameraPos + 8u);
                const float d2 = dx * dx + dy * dy;
                s.every = !random                         ? 1
                          : d2 > kLodFarther * kLodFarther ? static_cast<uint8_t>(kLodTiers.second)
                          : d2 > kLodTier * kLodTier       ? static_cast<uint8_t>(kLodTiers.first)
                          : d2 > kLodFar * kLodFar         ? 3
                          : d2 > kLodDistance * kLodDistance ? 2
                                                             : 1;
                s.skip = (static_cast<uint32_t>(frame) + slot) % s.every != 0;
                // outside a cone of acos(0.2) = 78 degrees around the camera's direction (wider than any field of view)
                const float along = dx * rdf(kCameraFront) + dy * rdf(kCameraFront + 4u) + dz * rdf(kCameraFront + 8u);
                s.unseen = random && d2 > 25.0f && along < 0.2f * std::sqrt(d2 + dz * dz);
            }
            return &s;
        }
        PS2_GUEST_CC void skipCall(R5900Context *ctx) { ctx->pc = GPR_U32(ctx, 31); }
        PS2_GUEST_CC void updateAnim(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;
            const uint32_t ent = GPR_U32(ctx, 4);
            const LodState *s = crowdLod(ent);
            g_animClump = 0;
            if (s)
            {
                if (s->skip)
                {
                    ++g_lodSkipped;
                    return skipCall(ctx);
                }
                g_lodProcessed += s->every > 1;
                g_lodCheap += s->unseen;
                g_animClump = static_cast<uint32_t>(rd32(ent + 0x50u));
                g_animTimes = static_cast<float>(s->every);
                g_animCheap = s->unseen;
            }
            g_updateAnim(rdram, ctx, runtime);
        }
        // UpdateAnim's call: the step times the frames it stands for; outside the camera's cone the root's movement only
        // ($a1 = 0: the update the game gives vehicles and objects out of view - FUN_001552F8, the root-motion node)
        PS2_GUEST_CC void animUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_animClump && GPR_U32(ctx, 4) == g_animClump)
            {
                ctx->f[12] *= g_animTimes;
                if (g_animCheap)
                    SET_GPR_U32(ctx, 5, 0u);
            }
            g_animClump = 0;
            g_animUpdate(rdram, ctx, runtime);
        }
        PS2_GUEST_CC void randomPedControl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;
            if (const LodState *l = crowdLod(GPR_U32(ctx, 4)); l && l->skip)
                return skipCall(ctx);
            g_randomPedControl(rdram, ctx, runtime);
        }
        PS2_GUEST_CC void processCollision(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rdram = rdram;
            if (const LodState *l = crowdLod(GPR_U32(ctx, 4)); l && l->skip)
                return skipCall(ctx);
            g_processCollision(rdram, ctx, runtime);
        }

        // The sector entries (EntryInfoNode: one per entity and 80 m world cell it touches, 0x14 bytes {list, ptr node,
        // sector, prev, next}, chained at the entity's +0xE4) come from a CPool of 5200 in the game image (GAME.DTZ's
        // header hands it to *0x487A90; FUN_003321F0). The city's buildings and dummies hold ~4810 of them; a ped or a
        // vehicle takes 1-4. With the larger crowds it reached 5020 (Little Havana, 143 peds, 41 vehicles) and nothing
        // checks a full pool: CWorld::Add / Move (FUN_00347348 / FUN_00347740) then write the node at address 0 and leave
        // the entity in a sector list without its back link - out of the collision scans, or a dangling pointer once it is
        // deleted. FUN_00478BF0 (New for the 0x14-byte pools: a ring search from +0xC, wrapping once) and FUN_00478C88
        // (Delete) are done here: for that pool, past its last free entry, from an overflow pool of kNodeOverflowCount in
        // the port's reserve at the top of the upper memory (game/vcs_memory.h); Delete knows both. The other pools, and
        // this one while it has room, run the original. (Open Limit Adjuster's EntryInfoNode, game-internals.md 9h.)
        constexpr uint32_t kNodeNew = 0x00478BF0u, kNodeDelete = 0x00478C88u, kEntryInfoPool = 0x00487A90u;
        constexpr uint32_t kNodeOverflowCount = 8000u, kNodeSize = 0x14u;
        constexpr uint32_t kNodeOverflowEntries = PS2_RAM_SIZE - 2u * 1024u * 1024u; // the reserve's start
        constexpr uint32_t kNodeOverflowFlags = kNodeOverflowEntries + kNodeOverflowCount * kNodeSize;
        PS2Runtime::RecompiledFunction g_nodeNew = nullptr, g_nodeDelete = nullptr;
        bool g_overflowReady = false;
        uint32_t g_overflowNext = kNodeOverflowCount - 1u, g_overflowUsed = 0, g_overflowPeak = 0;
        // the original's search on a pool {entries, flags, size, last}: the next free entry after `last`, wrapping once
        uint32_t poolNew(uint8_t *rdram, uint32_t entries, uint32_t flags, uint32_t size, uint32_t &last)
        {
            bool wrapped = false;
            for (;;)
            {
                if (++last == size)
                {
                    if (wrapped)
                        return 0;
                    last = 0;
                    wrapped = true;
                }
                uint8_t &f = rdram[(flags + last) & PS2_RAM_MASK];
                if (f & 0x80u)
                {
                    f = static_cast<uint8_t>((f & 0x7Fu) + 1u) & 0x7Fu;
                    return entries + last * kNodeSize;
                }
            }
        }
        PS2_GUEST_CC void nodeNew(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t pool = GPR_U32(ctx, 4);
            g_rdram = rdram;
            if (pool != static_cast<uint32_t>(rd32(kEntryInfoPool)))
                return g_nodeNew(rdram, ctx, runtime);
            // VCS_NODE_OVERFLOW_TEST=1: every new entry from the overflow pool (its path checked without a crowd)
            static const bool test = std::getenv("VCS_NODE_OVERFLOW_TEST") != nullptr;
            uint32_t last = static_cast<uint32_t>(rd32(pool + 12u));
            uint32_t node = test ? 0u : poolNew(rdram, static_cast<uint32_t>(rd32(pool)), static_cast<uint32_t>(rd32(pool + 4u)),
                                    static_cast<uint32_t>(rd32(pool + 8u)), last);
            wr32(pool + 12u, static_cast<int32_t>(last));
            if (!node)
            {
                if (!g_overflowReady)
                {
                    std::memset(rdram + kNodeOverflowFlags, 0x80, kNodeOverflowCount);
                    g_overflowReady = true;
                    std::fprintf(stderr, "[distance] sector entries: the game's 5200 are in use, the overflow pool of %u "
                                         "at 0x%08x takes the next\n", kNodeOverflowCount, kNodeOverflowEntries);
                }
                node = poolNew(rdram, kNodeOverflowEntries, kNodeOverflowFlags, kNodeOverflowCount, g_overflowNext);
                if (node)
                    g_overflowPeak = std::max(g_overflowPeak, ++g_overflowUsed);
            }
            SET_GPR_U32(ctx, 2, node);
            ctx->pc = GPR_U32(ctx, 31);
        }
        PS2_GUEST_CC void nodeDelete(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t node = GPR_U32(ctx, 5);
            if (node < kNodeOverflowEntries || node >= kNodeOverflowFlags)
                return g_nodeDelete(rdram, ctx, runtime);
            const uint32_t index = (node - kNodeOverflowEntries) / kNodeSize;
            rdram[kNodeOverflowFlags + index] |= 0x80u;
            if (index < g_overflowNext)
                g_overflowNext = index;
            --g_overflowUsed;
            ctx->pc = GPR_U32(ctx, 31);
        }

        // AddToPopulation(nearest, farthest in view, nearest, farthest out of view) (FUN_002B17A8) places a ped on a pavement
        // node in one of two rings around the player: in view 35-60 x GenerationDistMultiplier (scaled with the peds'
        // reader), out of view a fixed 10-20 m (CPopulation::Update FUN_002AFE80: factor x 20 - 10 .. factor x 20). After a
        // camera cut (a teleport, a load, a cutscene's end, an interior's door, a respawn) Update counts down 0x4CD3BA
        // and fills the streets at once: FUN_002B0070 calls it 100 times with 10 m .. factor x 60 for both. The ring out
        // of view is the easiest to fill, so with the larger caps the crowd gathered around the player: 92 of 152 peds
        // within 30 m in Little Havana, the densest and slowest frames (game thread 15-27 ms). The ring out of view, and
        // the fill's both, are times the peds' population distance here - the area the caps were scaled for: 42 of 82
        // within 30 m, 7 ms. The game's own at 0. Since 2026-11-12 the ring out of view is the game's (g_pedOutK = 1):
        // with the in-view ring pushed far (since brought near) the crowd had gone from the player's street altogether,
        // 1-2 peds in view within 50 m; the caps (104) keep the total down now.
        constexpr uint32_t kAddToPopulation = 0x002B17A8u, kFill = 0x002B0070u, kFillEnd = 0x002B0200u;
        PS2Runtime::RecompiledFunction g_addToPopulation = nullptr;
        PS2_GUEST_CC void addToPopulation(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kAddToPopulation)
            {
                const uint32_t ra = GPR_U32(ctx, 31);
                const float k = pedDistance(), kd = pedDensityDistance();
                g_rdram = rdram;
                g_handIn.active = g_handIn.made = false;
                if (bandsOn())
                {
                    g_bandFill = ra >= kFill && ra < kFillEnd;
                    bandRings(ctx);
                    if (!g_bandFill && bandCounts().midCount < bandMid() &&
                        bandCounts().nearCount + bandCounts().midCount < bandNear() + bandMid() && vcs::distant::pendingHandover(g_handIn.h))
                    {
                        const uint32_t forced = g_handForced.load(std::memory_order_relaxed);
                        if (forced)
                            g_handIn.h.model = forced;
                        if (modelInfo(g_handIn.h.model) && (forced || pedsOfModel(g_handIn.h.model) > 0))
                            g_handIn.active = true;
                    }
                    return g_addToPopulation(rdram, ctx, runtime);
                }
                if (ra >= kFill && ra < kFillEnd)
                {
                    ctx->f[12] *= kd; // nearest in view
                    ctx->f[13] *= std::min(k, kFillInViewK); // farthest in view: near, the picture has just been cut
                }
                const float ko = g_pedOutK > 0.0f ? g_pedOutK : kd;
                ctx->f[14] *= ko; // nearest out of view
                // farthest out of view: the side streets too - not for the camera-cut fill (already factor x 60 there)
                ctx->f[15] *= ko * (k > 1.0f && !(ra >= kFill && ra < kFillEnd) ? g_pedOutFarK : 1.0f);
            }
            g_addToPopulation(rdram, ctx, runtime);
        }

        // AddPed's second argument is the model only for the types whose class takes one (its switch at 0x2B2968): for a
        // policeman (type 6) it is the cop type 0..6, from which CCopPed's constructor (FUN_00324D08) picks the model, and
        // the medic and the fireman (16, 17) ignore it. A cop type past 6 makes a ped without a model (-1), whose empty
        // collision box hangs the buoyancy's loop when he touches water. False: AddPed cannot make this one.
        bool addPedArgument(uint32_t type, uint32_t model, uint32_t &argument)
        {
            argument = model;
            if (type == 6u)
            {
                const int cop = vcs::copTypeOfModel(model);
                argument = static_cast<uint32_t>(cop);
                return cop >= 0;
            }
            return type == 4u || type == 5u || (type >= 7u && type <= 15u) || type == 18u || type == 20u;
        }

        // the handover's AddPed (AddToPopulation's call): the walker's model, its ped type (model info +0x34, as
        // AddToPopulation reads it) and its place (x, y: the game has spread the spot across the pavement since)
        PS2Runtime::RecompiledFunction g_addPed = nullptr, g_setWanderPath = nullptr;
        PS2_GUEST_CC void addPed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kAddPed && g_handIn.active && GPR_U32(ctx, 31) == kAddPedReturn)
            {
                g_rdram = rdram;
                g_handIn.active = false; // (a group's next peds are the game's own)
                const vcs::distant::Handover &h = g_handIn.h;
                if (const uint32_t info = modelInfo(h.model))
                {
                    const uint32_t type = static_cast<uint32_t>(rd32(info + 0x34u));
                    uint32_t argument = h.model;
                    if (g_handTypes && !addPedArgument(type, h.model, argument))
                    {
                        vcs::distant::handoverTaken(h.slot); // the walker goes; the ped made here is the game's own choice
                        return g_addPed(rdram, ctx, runtime);
                    }
                    SET_GPR_U32(ctx, 4, type);
                    SET_GPR_U32(ctx, 5, argument);
                    if (type == 6u && g_handTypes)
                        SET_GPR_U32(ctx, 7, h.model == 0x76u ? 4u : 0u); // cop type 5: model 0x75 for 0..3, else 0x76
                    const uint32_t pos = GPR_U32(ctx, 6);
                    wrf(pos, h.x);
                    wrf(pos + 4u, h.y);
                    g_handIn.made = true;
                    vcs::distant::handoverTaken(h.slot);
                    g_handIns.fetch_add(1, std::memory_order_relaxed);
                }
            }
            g_addPed(rdram, ctx, runtime);
        }
        // the handover's new ped, set walking (AddToPopulation's call, right after AddPed): turned the walker's way, its
        // wander direction the nearest of the eight
        PS2_GUEST_CC void setWanderPath(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc == kSetWanderPath && g_handIn.made && GPR_U32(ctx, 31) == kSetWanderReturn)
            {
                g_rdram = rdram;
                g_handIn.made = false;
                const uint32_t ped = GPR_U32(ctx, 4);
                if (ped < 0x00100000u) // (no ped)
                    return g_setWanderPath(rdram, ctx, runtime);
                g_handLast.store(ped, std::memory_order_relaxed);
                const float h = g_handIn.h.heading, sn = std::sin(h), cs = std::cos(h);
                wrf(ped + 0x8E0u, h);
                wrf(ped + 0x8E4u, h);
                wrf(ped, cs); // right
                wrf(ped + 4u, sn);
                wrf(ped + 8u, 0.0f);
                wrf(ped + 0x10u, -sn); // forward
                wrf(ped + 0x14u, cs);
                wrf(ped + 0x18u, 0.0f);
                const long dir = std::lround(-h / 0.78539816f);
                SET_GPR_U32(ctx, 5, static_cast<uint32_t>(((dir % 8) + 8) % 8));
                if (g_bandsLog)
                {
                    g_handWatch[g_handWatchNext++ % 8] = {ped, rd32(0x004CD124u), h, g_handIn.h.z};
                }
                if (g_bandsLog)
                    std::fprintf(stderr, "[bands] in: walker %.1f %.1f %.1f model %u -> ped %.1f %.1f %.1f model %d (%.2f m off), %.0f m\n",
                                 g_handIn.h.x, g_handIn.h.y, g_handIn.h.z, g_handIn.h.model, rdf(ped + 0x30u), rdf(ped + 0x34u),
                                 rdf(ped + 0x38u), rd16(ped + 0x56u),
                                 std::hypot(rdf(ped + 0x30u) - g_handIn.h.x, rdf(ped + 0x34u) - g_handIn.h.y),
                                 std::hypot(g_handIn.h.x - rdf(kCameraPos), g_handIn.h.y - rdf(kCameraPos + 4u)));
            }
            g_setWanderPath(rdram, ctx, runtime);
        }

        // a slider 0..100 (0 the game's own) to a percent of the game's, up to `most`
        void addSlider(const char *key, const char *label, const char *help, const char *env, int most, std::atomic<int> &to)
        {
            settings::Spec s;
            s.key = key;
            s.page = "Graphics";
            s.section = "Distance and population (experimental)";
            s.label = label;
            s.help = help;
            s.type = settings::Type::Integer;
            s.min = 0;
            s.max = 100;
            s.format = "%d";
            s.defaultValue = 0;
            s.env = env;
            s.onChange = [&to, most](int v) { to.store(100 + (most - 100) * std::clamp(v, 0, 100) / 100, std::memory_order_relaxed); };
            settings::add(s);
        }
    }


    // [T2 probe] VCS_PHASES=1: where the game thread's frame goes - every call the frame function and CGame::Process
    // make is stamped at its entry; a step lasts until the next one (the last one to the next frame: the frame's tail,
    // the limiter's wait). `phases` lists the costliest steps, ms a frame.
    namespace phases
    {
        // [T2 probe] (call site, callee) of the frame function FUN_0021E950 and CGame::Process FUN_003BA8D8, in order
        constexpr uint32_t kPhaseSites[][2] = {
            {0x21E978u, 0x2217F0u}, {0x21E980u, 0x2BB658u}, {0x21E988u, 0x2BBCA0u}, {0x21E994u, 0x2BBCA0u}, {0x21E9B0u, 0x2BBCA0u}, {0x21E9B8u, 0x3DFC50u},
            {0x21E9D0u, 0x3BA8D8u}, {0x3BA8FCu, 0x255D88u}, {0x3BA904u, 0x2559C8u}, {0x3BA910u, 0x378DD8u}, {0x3BA918u, 0x3CBE90u}, {0x3BA928u, 0x378DD8u},
            {0x3BA930u, 0x3CBE90u}, {0x3BA93Cu, 0x284390u}, {0x3BA96Cu, 0x2AAC20u}, {0x3BA984u, 0x472CF8u}, {0x3BA98Cu, 0x280450u}, {0x3BA9A0u, 0x472CF8u},
            {0x3BA9D8u, 0x3AC960u}, {0x3BA9E4u, 0x471400u}, {0x3BA9ECu, 0x3B5138u}, {0x3BAA14u, 0x367450u}, {0x3BAA1Cu, 0x2F4D98u}, {0x3BAA24u, 0x3CB9D8u},
            {0x3BAA2Cu, 0x2F4D98u}, {0x3BAA44u, 0x46FFB8u}, {0x3BAA4Cu, 0x2E4428u}, {0x3BAA74u, 0x3DFC50u}, {0x3BAA7Cu, 0x2FCC38u}, {0x3BAA84u, 0x2FCC50u},
            {0x3BAA8Cu, 0x2850B0u}, {0x3BAAA4u, 0x228840u}, {0x3BAAB8u, 0x3E3720u}, {0x3BAAC0u, 0x2559C8u}, {0x3BAAD4u, 0x244D48u}, {0x3BAADCu, 0x3A6860u},
            {0x3BAAE4u, 0x22D1F8u}, {0x3BAAECu, 0x2E9D00u}, {0x3BAAF4u, 0x2A9578u}, {0x3BAAFCu, 0x407590u}, {0x3BAB04u, 0x2BAF78u}, {0x3BAB0Cu, 0x12C370u},
            {0x3BAB14u, 0x279240u}, {0x3BAB1Cu, 0x1E9C90u}, {0x3BAB28u, 0x2BD478u}, {0x3BAB3Cu, 0x2F4D98u}, {0x3BAB44u, 0x2AFE80u}, {0x3BAB4Cu, 0x2F4D78u},
            {0x3BAB54u, 0x2F4CF0u}, {0x3BAB5Cu, 0x2C0D88u}, {0x3BAB70u, 0x472CF8u}, {0x3BAB88u, 0x3DA278u}, {0x3BAB90u, 0x25F140u}, {0x3BAB98u, 0x18CD88u},
            {0x3BABA0u, 0x243730u}, {0x3BABA8u, 0x1878F0u}, {0x3BABC8u, 0x23B260u}, {0x3BABD0u, 0x1933C0u}, {0x3BABDCu, 0x408C30u}, {0x3BABE4u, 0x1DD978u},
            {0x3BABECu, 0x25BBA8u}, {0x3BABF4u, 0x36AFD0u}, {0x3BABFCu, 0x167610u}, {0x3BAC04u, 0x225B38u}, {0x3BAC10u, 0x1CCEC0u}, {0x3BAC18u, 0x40CE30u},
            {0x3BAC38u, 0x378DD8u}, {0x3BAC40u, 0x24C428u}, {0x3BAC48u, 0x175620u}, {0x3BAC5Cu, 0x27E1C8u}, {0x3BAC64u, 0x27C308u}, {0x3BAC6Cu, 0x38D710u},
            {0x3BAC74u, 0x38D7A0u}, {0x3BAC80u, 0x2EF6A8u}, {0x3BAC88u, 0x430148u}, {0x3BAC90u, 0x40A9E0u}, {0x3BAC98u, 0x433008u}, {0x3BACA0u, 0x433188u},
            {0x21E9F0u, 0x2FA3D0u}, {0x21E9F8u, 0x1A6310u}, {0x21EA1Cu, 0x376D90u}, {0x21EA24u, 0x21DEB0u}, {0x21EA2Cu, 0x21DBF0u}, {0x21EA4Cu, 0x377418u},
            {0x21EA60u, 0x3B10C8u}, {0x21EAACu, 0x376D90u}, {0x21EAB8u, 0x37B620u}, {0x21EACCu, 0x21E170u}, {0x21EAF8u, 0x471400u}, {0x21EB00u, 0x3B5130u},
            {0x21EB10u, 0x377418u}, {0x21EB30u, 0x40D478u}, {0x21EB5Cu, 0x21CE80u}, {0x21EB8Cu, 0x21CE80u}, {0x21EB94u, 0x19B118u}, {0x21EBB0u, 0x18F400u},
            {0x21EBC4u, 0x18F4A8u}, {0x21EBCCu, 0x21EEF0u}, {0x21EBDCu, 0x476770u}, {0x21EBF4u, 0x21EFB8u}, {0x21EBFCu, 0x21EFB0u}, {0x21EC04u, 0x476770u},
            {0x21EC1Cu, 0x37BF10u}, {0x21EC24u, 0x21F348u}, {0x21EC34u, 0x2653F0u}, {0x21EC50u, 0x44A3C0u}, {0x21EC68u, 0x1AB9E0u}, {0x21EC70u, 0x36EBF8u},
            {0x21EC78u, 0x2D7870u}, {0x21EC8Cu, 0x18F4A0u}, {0x21EC94u, 0x21F7D8u}, {0x21EC9Cu, 0x21D068u}, {0x21ECC0u, 0x21DAD8u}, {0x21ECD0u, 0x21F900u},
            {0x21ECD8u, 0x272E78u}, {0x21ECE4u, 0x21DAD8u}, {0x21ECF8u, 0x21DEB0u}, {0x21ED00u, 0x21DBF0u}, {0x21ED10u, 0x376D90u}, {0x21ED30u, 0x2F4960u},
            {0x21ED38u, 0x21E948u}, {0x21ED50u, 0x21E728u},
        };
        constexpr size_t kSites = sizeof(kPhaseSites) / sizeof(kPhaseSites[0]);
        constexpr size_t kMaxTargets = 128;
        uint32_t g_targets[kMaxTargets] = {};
        PS2Runtime::RecompiledFunction g_orig[kMaxTargets] = {};
        size_t g_targetCount = 0;
        double g_sum[kSites] = {};
        uint64_t g_frames = 0, g_lastNs = 0;
        int g_last = -1;
        uint64_t nowNs()
        {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        }
        template <size_t I>
        PS2_GUEST_CC void hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = GPR_U32(ctx, 31);
            for (size_t s = 0; s < kSites; ++s)
                if (kPhaseSites[s][0] + 8u == ra && kPhaseSites[s][1] == g_targets[I])
                {
                    const uint64_t now = nowNs();
                    if (g_last >= 0)
                        g_sum[g_last] += (now - g_lastNs) / 1e6;
                    if (s == 0)
                        ++g_frames;
                    g_last = static_cast<int>(s);
                    g_lastNs = now;
                    break;
                }
            g_orig[I](rdram, ctx, runtime);
        }
        template <size_t... I>
        void install(PS2Runtime &runtime, std::index_sequence<I...>)
        {
            if (!std::getenv("VCS_PHASES"))
                return;
            for (const auto &site : kPhaseSites)
                if (std::find(g_targets, g_targets + g_targetCount, site[1]) == g_targets + g_targetCount && g_targetCount < kMaxTargets)
                    g_targets[g_targetCount++] = site[1];
            const PS2Runtime::RecompiledFunction hooks[] = {&hook<I>...};
            for (size_t i = 0; i < g_targetCount; ++i)
                if ((g_orig[i] = runtime.lookupFunction(g_targets[i])))
                    runtime.replaceFunction(g_targets[i], hooks[i]);
            // phases [reset] -> ok frames=<n> then "<site>:<callee>=<ms a frame>" for the 30 costliest steps
            ps2control::addCommand("phases", [](const std::string &args, ps2control::Reply reply) {
                std::vector<std::pair<double, size_t>> v;
                for (size_t s = 0; s < kSites; ++s)
                    v.push_back({g_frames ? g_sum[s] / g_frames : 0.0, s});
                std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.first > b.first; });
                std::string text = "ok frames=" + std::to_string(g_frames);
                for (size_t i = 0; i < v.size() && i < 30; ++i)
                {
                    char b[64];
                    std::snprintf(b, sizeof(b), " %06x:%06x=%.2f", kPhaseSites[v[i].second][0], kPhaseSites[v[i].second][1], v[i].first);
                    text += b;
                }
                if (args.find("reset") != std::string::npos)
                {
                    std::fill(std::begin(g_sum), std::end(g_sum), 0.0);
                    g_frames = 0;
                }
                reply(text);
            });
        }
    }

    void registerSettings()
    {
        addSlider("world.view_distance", "View distance",
                  "How far away objects are drawn: 0 is the original, 100 ten times as far (props, trees, crowds - "
                  "anything the game fades in with distance; the city's buildings stream by area).",
                  "VCS_VIEW_DISTANCE", 1000, g_view);
        addSlider("world.detail_distance", "Detail distance",
                  "How far away objects keep their detailed models: 0 is the original, 100 ten times as far (never "
                  "beyond the view distance).",
                  "VCS_DETAIL_DISTANCE", 1000, g_detail);
        addSlider("world.population_distance", "Population distance",
                  "How far away cars and people appear and stay: 0 is the original, 100 three times as far for cars "
                  "(up to five times as far for people, ~325 m). Their numbers grow with the area, so the streets stay as busy.",
                  "VCS_POPULATION_DISTANCE", 300, g_population);
        {
            settings::Spec s;
            s.key = "world.fps_target";
            s.page = "Graphics";
            s.section = "Distance and population (experimental)";
            s.label = "Frame-rate target";
            s.help = "Below this frame rate, crowds trim toward the game's numbers and (with Dynamic draw distance on) "
                     "prop range, model detail, HD city radius and view distance scale down smoothly until the target is met. "
                     "Off: always keep the sliders fixed.";
            s.type = settings::Type::Choice;
            s.choices = {{"Off", 0}, {"45", 45}, {"60", 60}, {"70", 70}, {"90", 90}, {"120", 120}, {"144", 144}};
            s.defaultValue = 60;
            s.env = "VCS_POPULATION_FPS";
            s.onChange = [](int v) {
                g_fpsTarget.store(v, std::memory_order_relaxed);
                if (v <= 0)
                {
                    g_budget = 1.0f;
                    g_distBudget = 1.0f;
                    g_hdCap = 3;
                    vcs::world_hd::setDynamicCap(3);
                }
            };
            settings::add(s);
        }
        {
            settings::Spec s;
            s.key = "world.dynamic_distance";
            s.page = "Graphics";
            s.section = "Distance and population (experimental)";
            s.label = "Dynamic draw distance";
            s.help = "Automatically trims small props, detail distance, HD city radius and view distance when frame times exceed "
                     "the Frame-rate target, restoring them once headroom returns. Off: keep slider distances fixed.";
            s.type = settings::Type::Toggle;
            s.defaultValue = 1;
            s.env = "VCS_DYN_DIST";
            s.onChange = [](int v) {
                g_dynDist.store(v != 0 ? 1 : 0, std::memory_order_relaxed);
                if (!v)
                {
                    g_distBudget = 1.0f;
                    g_hdCap = 3;
                    vcs::world_hd::setDynamicCap(3);
                }
            };
            settings::add(s);
        }
        addSlider("world.vehicle_density", "Vehicle density",
                  "How many cars drive around: 0 is the original (the PS2 keeps it low), 100 four times as many. Missions "
                  "still empty the streets when they want. More than the PS2 needs Streaming memory above PS2.",
                  "VCS_VEHICLE_DENSITY", 400, g_traffic);
        addSlider("world.pedestrian_density", "Pedestrian density",
                  "How many people walk around: 0 is the original (the PS2 keeps it low), 100 four times as many. "
                  "Missions still empty the streets when they want. More than the PS2 needs Streaming memory above PS2.",
                  "VCS_PEDESTRIAN_DENSITY", 400, g_pedestrians);
        {
            settings::Spec s;
            s.key = "world.crowd_bands";
            s.page = "Graphics";
            s.section = "Distance and population (experimental)";
            s.label = "Crowd bands";
            s.help = "With the population distance raised: about 25 real people within 100 m and 15 more out to 200 m (at "
                     "Pedestrian density 50; 10/6 at 0, 40/24 at 100), "
                     "and past that the distant crowd (Distant crowds) - a person walking in from it becomes a real one in "
                     "its place, and back. Fewer real people to simulate for the same busy streets.";
            s.type = settings::Type::Toggle;
            s.defaultValue = 0;
            s.env = "VCS_CROWD_BANDS";
            s.onChange = [](int v) { g_bands.store(v != 0, std::memory_order_relaxed); };
            settings::add(s);
        }
    }

    float realCarOuterRadius()
    {
        const float base = g_genBase > 0.0f ? g_genBase : 1.0f;
        return 160.0f * base * carDistance();
    }

    float realPedOuterRadius()
    {
        if (bandsOn()) // the walkers take over at the bands' edge (CROWD_BANDS_PLAN.md)
            return kBandEdge;
        const float base = g_genBase > 0.0f ? g_genBase : 1.0f;
        return 65.0f * base * pedDistance();
    }

    bool crowdBands()
    {
        return bandsOn();
    }

    bool populationRaised()
    {
        return g_population.load(std::memory_order_relaxed) > 100 || g_traffic.load(std::memory_order_relaxed) > 100 ||
               g_pedestrians.load(std::memory_order_relaxed) > 100;
    }

    void install(PS2Runtime &runtime)
    {
        g_original = runtime.lookupFunction(kCameraProcess);
        if (!g_original)
        {
            std::fprintf(stderr, "[distance] CCamera::Process 0x%x not found: the draw distance settings do nothing\n", kCameraProcess);
            return;
        }
        runtime.replaceFunction(kCameraProcess, &cameraProcess);
        hookReaders(runtime, std::make_index_sequence<kReaderCount>{});
        if ((g_atomicFromDistance = runtime.lookupFunction(kAtomicFromDistance)))
            runtime.replaceFunction(kAtomicFromDistance, &atomicFromDistance);
        if ((g_func3A53E0 = runtime.lookupFunction(kFunc3A53E0)))
            runtime.replaceFunction(kFunc3A53E0, &func3A53E0);
        if ((g_largestLodDistance = runtime.lookupFunction(kLargestLodDistance)))
            runtime.replaceFunction(kLargestLodDistance, &largestLodDistance);
        if ((g_setupEntityVisibility = runtime.lookupFunction(kSetupEntityVisibility)))
            runtime.replaceFunction(kSetupEntityVisibility, &setupEntityVisibility);
        if ((g_origScanFrustumTriangle = runtime.lookupFunction(kScanFrustumTriangle)))
            runtime.replaceFunction(kScanFrustumTriangle, &scanFrustumTriangleHook);
        // Diagnostic legacy opt-in only: 0x002E1140/0x002E23A0 were misidentified as shadow/headlight beam hooks
        // but are actually CExplosion::AddExplosion/Update; CEntity::Process2dEffects (0x003C35A8) handles parked coronas.
        static const bool legacyExplosionHooks =
            std::getenv("VCS_LEGACY_EXPLOSION_SUPPRESSION") && *std::getenv("VCS_LEGACY_EXPLOSION_SUPPRESSION") == '1';
        if (legacyExplosionHooks)
        {
            if ((g_storeCarLightShadow = runtime.lookupFunction(kStoreCarLightShadow)))
                runtime.replaceFunction(kStoreCarLightShadow, &storeCarLightShadow);
            if ((g_renderHeadLightBeams = runtime.lookupFunction(kRenderHeadLightBeams)))
                runtime.replaceFunction(kRenderHeadLightBeams, &renderHeadLightBeams);
        }
        if ((g_process2dEffects = runtime.lookupFunction(kProcess2dEffects)))
            runtime.replaceFunction(kProcess2dEffects, &process2dEffects);
        if ((g_pedPoolCtor = runtime.lookupFunction(kPedPoolCtor)))
            runtime.replaceFunction(kPedPoolCtor, &pedPoolCtor);
        if ((g_carPoolCtor = runtime.lookupFunction(kCarPoolCtor)))
            runtime.replaceFunction(kCarPoolCtor, &carPoolCtor);
        if ((g_pedGetAt = runtime.lookupFunction(kPedGetAt)))
            runtime.replaceFunction(kPedGetAt, &pedGetAt);
        if (!(std::getenv("VCS_PED_VALID") && std::getenv("VCS_PED_VALID")[0] == '0'))
        {
            runtime.replaceFunction(kPedValidNotInWorld, &pedValidNotInWorld);
            runtime.replaceFunction(kPedValid, &pedValid);
        }
        // pedvalid -> ok calls=N high=N: the ped pointer checks so far and their true answers for slots from 70 up
        ps2control::addCommand("pedvalid", [](const std::string &, ps2control::Reply reply) {
            char text[96];
            std::snprintf(text, sizeof(text), "ok calls=%llu high=%llu",
                          static_cast<unsigned long long>(g_pedValidCalls.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_pedValidHigh.load(std::memory_order_relaxed)));
            reply(text);
        });
        if (!(std::getenv("VCS_CAR_VALID") && std::getenv("VCS_CAR_VALID")[0] == '0'))
        {
            runtime.replaceFunction(kCarValidNotInWorld, &carValidNotInWorld);
            runtime.replaceFunction(kCarScriptValid, &carScriptValid);
            runtime.replaceFunction(kCarScriptValidResume, &carScriptValid);
        }
        ps2control::addCommand("carvalid", [](const std::string &, ps2control::Reply reply) {
            char text[128];
            std::snprintf(text, sizeof(text), "ok calls=%llu high=%llu script=%llu script_high=%llu",
                          static_cast<unsigned long long>(g_carValidCalls.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_carValidHigh.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_carScriptCalls.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(g_carScriptHigh.load(std::memory_order_relaxed)));
            reply(text);
        });
        ps2control::addCommand("handin", [](const std::string &args, ps2control::Reply reply) {
            if (!args.empty())
            {
                g_handForced.store(static_cast<uint32_t>(std::strtoul(args.c_str(), nullptr, 0)), std::memory_order_relaxed);
                g_handLast.store(0, std::memory_order_relaxed);
            }
            char text[32];
            std::snprintf(text, sizeof(text), "ok 0x%x", g_handLast.load(std::memory_order_relaxed));
            reply(text);
        });
        if ((g_spotFinder = runtime.lookupFunction(kSpotFinder)))
            runtime.replaceFunction(kSpotFinder, &spotFinder);
        if ((g_pedSpotFinder = runtime.lookupFunction(kPedSpotFinder)))
            runtime.replaceFunction(kPedSpotFinder, &pedSpotFinder);
        if ((g_nodeList = runtime.lookupFunction(kNodeList)))
            runtime.replaceFunction(kNodeList, &nodeList);
        if ((g_addToPopulation = runtime.lookupFunction(kAddToPopulation)))
            runtime.replaceFunction(kAddToPopulation, &addToPopulation);
        // the crowd bands' handover (CROWD_BANDS_PLAN.md step 4; they pass the call on unless one is under way)
        if ((g_addPed = runtime.lookupFunction(kAddPed)))
            runtime.replaceFunction(kAddPed, &addPed);
        if ((g_setWanderPath = runtime.lookupFunction(kSetWanderPath)))
            runtime.replaceFunction(kSetWanderPath, &setWanderPath);
        if ((g_nodeNew = runtime.lookupFunction(kNodeNew)))
            runtime.replaceFunction(kNodeNew, &nodeNew);
        if ((g_nodeDelete = runtime.lookupFunction(kNodeDelete)))
            runtime.replaceFunction(kNodeDelete, &nodeDelete);
        if ((g_updateAnim = runtime.lookupFunction(kUpdateAnim)))
            runtime.replaceFunction(kUpdateAnim, &updateAnim);
        if ((g_animUpdate = runtime.lookupFunction(kAnimUpdate)))
            runtime.replaceFunction(kAnimUpdate, &animUpdate);
        if ((g_randomPedControl = runtime.lookupFunction(kRandomPedControl)))
            runtime.replaceFunction(kRandomPedControl, &randomPedControl);
        if ((g_processCollision = runtime.lookupFunction(kProcessCollision)))
            runtime.replaceFunction(kProcessCollision, &processCollision);
        if ((g_carGeneratorsProcess = runtime.lookupFunction(kCarGeneratorsProcess)))
            runtime.replaceFunction(kCarGeneratorsProcess, &carGeneratorsHook);
        if ((g_csClear = runtime.lookupFunction(kClearRange)))
            runtime.replaceFunction(kClearRange, &csClear);
        // if ((g_carGeneratorsProcess = runtime.lookupFunction(kCarGeneratorsProcess)) &&
        //     (g_findPlayerCoors = runtime.lookupFunction(kFindPlayerCoors)) &&
        //     (g_findPlayerPed = runtime.lookupFunction(kFindPlayerPed)) &&
        //     (g_func408058 = runtime.lookupFunction(kFunc408058)) &&
        //     (g_checkForSpawning = runtime.lookupFunction(kCheckForSpawning)) &&
        //     (g_carGenProcess = runtime.lookupFunction(kCarGeneratorProcess)))
        // {
        //     runtime.replaceFunction(kCarGeneratorsProcess, &carGeneratorsProcess);
        // }
        phases::install(runtime, std::make_index_sequence<phases::kMaxTargets>{});
        // crowdlod -> ok skipped=<ped updates skipped> processed=<LOD updates run> overflow=<sector entries in the
        //             overflow pool> peak=<most at once>
        ps2control::addCommand("crowdlod", [](const std::string &, ps2control::Reply reply) {
            reply("ok skipped=" + std::to_string(g_lodSkipped) + " processed=" + std::to_string(g_lodProcessed) +
                  " cheap=" + std::to_string(g_lodCheap) +
                  " overflow=" + std::to_string(g_overflowUsed) + " peak=" + std::to_string(g_overflowPeak));
        });
        // lodstats -> ok clamp330_skips=<skips> prefetch_expanded=<lookaheads> sectors_expanded=<lookaheads> props_boosted=<props> cargen_checks=<checks> cargen_active=<active> camspeed=<speed m/s>
        ps2control::addCommand("lodstats", [](const std::string &, ps2control::Reply reply) {
            char text[256];
            std::snprintf(text, sizeof(text),
                          "ok clamp330_skips=%u prefetch_expanded=%u sectors_expanded=%u props_boosted=%u cargen_checks=%u cargen_active=%u camspeed=%.1f",
                          g_statClamp330Bypasses.load(std::memory_order_relaxed),
                          g_statPrefetchLookahead.load(std::memory_order_relaxed),
                          g_statSectorLookaheads.load(std::memory_order_relaxed),
                          g_statPropsBoosted.load(std::memory_order_relaxed),
                          g_statCarGenChecks.load(std::memory_order_relaxed),
                          g_statCarGenActive.load(std::memory_order_relaxed),
                          g_cameraSpeed.load(std::memory_order_relaxed));
            reply(text);
        });
        // distancestate -> ok view=<%> detail=<%> scale=<ms_lodDistScale> lod=<LODDistMultiplier>
        //                  gen=<GenerationDistMultiplier> population=<%> traffic=<%> pedestrians=<%> cars=<random>/<cap>
        //                  peds=<peds>/<cap> pools=<peds>,<vehicles> numbers=<car>,<ped>
        // popview -> ok peds=<total> <in view within 50 / 100 / 200 m> cars=<total> <in view within 50 / 100 / 200 m>: what the
        // player sees of the population (a cone of +-40 degrees round the camera's forward), not the pools' totals;
        // bands=<on> near=<n>/<number> mid=<n>/<number> out=<past 200 m> fading=<n>: the crowd bands' counts (all around);
        // births=<the ped count's rises so far> handin=<walkers made real> handout=<real peds made walkers> (the handovers)
        ps2control::addCommand("popview", [](const std::string &, ps2control::Reply reply) {
            if (!g_rdram)
                return reply("error the camera has not run yet");
            const float cx = rdf(kCameraPos), cy = rdf(kCameraPos + 4u);
            float fx = rdf(kCameraFront), fy = rdf(kCameraFront + 4u);
            const float fl = std::hypot(fx, fy);
            fx /= fl > 0.0f ? fl : 1.0f;
            fy /= fl > 0.0f ? fl : 1.0f;
            auto count = [&](uint32_t global, uint32_t stride, int out[4]) {
                const uint32_t pool = static_cast<uint32_t>(rd32(global));
                if (!pool)
                    return;
                const uint32_t entries = static_cast<uint32_t>(rd32(pool)), flags = static_cast<uint32_t>(rd32(pool + 4u));
                const uint32_t size = static_cast<uint32_t>(rd32(pool + 8u));
                for (uint32_t i = 0; i < size; ++i)
                {
                    if (g_rdram[(flags + i) & PS2_RAM_MASK] & 0x80u)
                        continue;
                    ++out[0];
                    const uint32_t e = entries + i * stride;
                    const float dx = rdf(e + 0x30u) - cx, dy = rdf(e + 0x34u) - cy, d = std::hypot(dx, dy);
                    if (d < 1.0f || (dx * fx + dy * fy) < 0.766f * d)
                        continue;
                    out[1] += d < 50.0f;
                    out[2] += d < 100.0f;
                    out[3] += d < 200.0f;
                }
            };
            int peds[4] = {0, 0, 0, 0}, cars[4] = {0, 0, 0, 0};
            count(kPedPool, 0xD20u, peds);
            count(kCarPool, 0x8C0u, cars);
            const Bands bands = countBands();
            char text[256];
            std::snprintf(text, sizeof(text), "ok peds=%d %d %d %d cars=%d %d %d %d bands=%d near=%d/%d mid=%d/%d out=%d fading=%d births=%u handin=%u handout=%u",
                          peds[0], peds[1], peds[2], peds[3], cars[0], cars[1], cars[2], cars[3], bandsOn() ? 1 : 0,
                          bands.nearCount, bandNear(), bands.midCount, bandMid(), bands.outCount, bands.fading,
                          g_births.load(std::memory_order_relaxed), g_handIns.load(std::memory_order_relaxed),
                          g_handOuts.load(std::memory_order_relaxed));
            reply(text);
        });
        ps2control::addCommand("distancestate", [](const std::string &, ps2control::Reply reply) {
            if (!g_rdram)
                return reply("error the camera has not run yet");
            const float cx = rdf(kCameraPos), cy = rdf(kCameraPos + 4u);
            auto maxPoolDist = [&](uint32_t global, uint32_t entrySize, bool isVehiclePool) {
                const uint32_t pool = static_cast<uint32_t>(rd32(global));
                if (!pool)
                    return 0.0f;
                const uint32_t entries = static_cast<uint32_t>(rd32(pool));
                const uint32_t flags = static_cast<uint32_t>(rd32(pool + 4u));
                const uint32_t size = std::min<uint32_t>(static_cast<uint32_t>(rd32(pool + 8u)), 1024u);
                float maxD = 0.0f;
                for (uint32_t i = 0; i < size; ++i)
                {
                    if (g_rdram[(flags + i) & PS2_RAM_MASK] & 0x80u)
                        continue;
                    const uint32_t e = entries + i * entrySize;
                    if (isVehiclePool && static_cast<uint32_t>(rd32(e + 0x5Cu)) == 0x004901C8u)
                        continue;
                    if (!isVehiclePool && (rd32(e + 0x538u) != 0 || rd32(e + 0x8C4u) == 0x39))
                        continue;
                    const float d = std::hypot(rdf(e + 0x30u) - cx, rdf(e + 0x34u) - cy);
                    if (d < 2000.0f)
                        maxD = std::max(maxD, d);
                }
                return maxD;
            };
            const float maxCarD = maxPoolDist(kCarPool, 0x8C0u, true);
            const float maxPedD = maxPoolDist(kPedPool, 0xD20u, false);
            char text[400];
            std::snprintf(text, sizeof(text),
                          "ok view=%d detail=%d scale=%.3f lod=%.3f gen=%.3f population=%d traffic=%d pedestrians=%d "
                          "cars=%d/%d peds=%d/%d pools=%u,%u numbers=%.3f,%.3f budget=%.2f peddist=%.2f maxcard=%.0f maxpedd=%.0f dyn=%.2f hdcap=%d",
                          g_view.load(), g_detail.load(), rdf(kLodDistScale), rdf(kLodMultiplier), rdf(kGenMultiplier),
                          g_population.load(), g_traffic.load(), g_pedestrians.load(), rd32(kRandomCars), rd32(kMaxCars),
                          rd32(kPeds), rd32(kMaxPeds), poolSize(kPedPool), poolSize(kCarPool), rdf(kCarNumber), rdf(kPedNumber),
                          g_budget, pedDistance(), maxCarD, maxPedD, g_distBudget, g_hdCap);
            reply(text);
        });
    }
}
