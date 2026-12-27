// HD world further (FORK.md T2, docs/game-internals.md 9f / 9h / 9j): the detailed city drawn further than the game's
// own window, through the game's own world draw.
//
// What the game does (read from FUN_0023C188 / FUN_0023C820 / FUN_0023D740 / FUN_0023CED0 / FUN_0023E748 /
// FUN_00240ED8): the level keeps three cell slots (level + 0x248 current, + 0x250 previous / next, + 0x258 loading) and
// three area slots (+ 0x24C / 0x254 / 0x25C). A cell slot holds the cell's pieces (+ 0x1C count, + 0x20 the pieces;
// the first is the cell's sector list); an area slot holds the piece of a 3 x 3 area. Every piece starts with a pair
// list ({gid, geometry}) the game enters into the level's geometry table (**(level + 0x1C), 0xC per gid: geometry, its
// cached packet, owner). The world draw walks the current cell's list (eight buckets of 0x50-byte sector records) and
// draws each record whose table entry has geometry; the list holds the cell's detailed sectors (their geometry in the
// cell's and its area's pieces, ~260 m around it) and the low-detail sectors of the rest of the map, minus those the
// cell's detail replaces. A cell's list never names another cell's geometry (measured over the whole map,
// build/analysis/hd_world), so more detail needs more lists.
//
// What this does, with world.hd_radius > 0: the cells around the camera (not the current one) are read from the disc
// into the port's memory (vcs::memory::kHdWorldBase) with their area and conditional pieces, relocated as the game does
// (FUN_00324AC0) and their pairs entered into the table - only where the entry is empty, so the game's own entries are
// never touched. At the world draw the current slot's list is replaced by one built here: the game's records, the extra
// cells' detailed records (moved from their cell's centre to the current one's), and the current list's low-detail
// sectors that an extra cell's detail replaces marked hidden (0x8000, as the game marks them). During the cross-fade
// the previous slot gets the same. The game's own list is put back before any streaming code runs (the hooks below:
// read watch on the list pointer, only FUN_0023Cxxx-FUN_002413xx read it), so its streaming never sees ours.
//
// world.hd_radius = 0 installs nothing and leaves the game's path untouched (the reference).
#include "game/vcs_world_hd.h"

#include "disc/iso_image.h"
#include "game/vcs_memory.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_control.h"
#include "settings/settings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vcs::world_hd
{
    namespace
    {
        constexpr uint32_t kLevelPtr = 0x0048F4F8u;
        constexpr uint32_t kHour = 0x004CD148u;      // the clock's hour (byte), FUN_002287E8's
        constexpr uint32_t kCameraPos = 0x006F4500u; // TheCamera's matrix position (0x6F44D0 + 0x30)
        constexpr uint32_t kFileTable = 0x005058A8u; // CdStream's open files: 0x14 each, +4 the first sector
        constexpr uint32_t kClassTable = 0x006EE048u, kGlobals = 0x006EE0C8u; // FUN_00324AC0's fixups

        constexpr uint32_t kChooseArea = 0x0023C820u;      // every frame, CGame::Process: picks / swaps the areas
        constexpr uint32_t kAreaForPosition = 0x0023C188u; // loads and teleports
        constexpr uint32_t kSwapArea = 0x0023D740u;
        constexpr uint32_t kDropPrevious = 0x0023CED0u;
        constexpr uint32_t kFlush = 0x002418F0u;
        // FUN_0023BAF0(level, id, ...): the level's data (east 1 / west 2) read again into the same level object and the
        // same geometry table - the bridge between the islands, a load (FUN_0023C188 calls it when level + 0x18 differs
        // from 0x4CD118)
        constexpr uint32_t kLevelLoad = 0x0023BAF0u;
        constexpr uint32_t kLevelId = 0x004CD118u;
        constexpr uint32_t kWorldDraw = 0x0023E748u; // FUN_0023E748(level, pass)

        constexpr uint32_t kDlrw = 0x57524C44u; // 'DLRW': a cell / conditional piece's index entry
        constexpr uint32_t kRecord = 0x50u;
        constexpr uint32_t kOwnerTag = 0x20000000u; // ours | y << 16 | x (the game's: 0x40000000 cells, 0x80000000 areas)
        constexpr uint32_t kMaxGid = 0x8000u;
        // sector ids: the detailed city below 3500, the low-detail sectors from 5500 (none between; whatever piece their
        // geometry is in - measured over every cell list on the disc, build/analysis/hd_world)
        constexpr uint16_t kLodIds = 4000u;
        constexpr uint32_t kSynthBytes = 0x80000u; // one built list: header + up to ~6500 records
        constexpr int kSynthBuffers = 3;            // per slot: a list is rewritten two builds after it was drawn
        // frames before freed memory is reused (the GS may still read it); VCS_HD_FREE_DELAY=<frames> for a test
        const uint64_t kFreeDelay = [] {
            const char *e = std::getenv("VCS_HD_FREE_DELAY");
            return e && *e ? uint64_t(std::strtoull(e, nullptr, 10)) : uint64_t(8);
        }();

        // the setting's rings: how far from the camera extra cells are kept
        constexpr float kReach[] = {0.0f, 190.0f, 320.0f, 460.0f};
        constexpr float kKeepMargin = 110.0f;

        std::atomic<int> g_radius{0};
        std::atomic<int> g_dynCap{3};
        int activeRadius()
        {
            return std::min(std::clamp(g_radius.load(std::memory_order_relaxed), 0, 3),
                            std::clamp(g_dynCap.load(std::memory_order_relaxed), 1, 3));
        }
        uint8_t *g_ram = nullptr;
        PS2Runtime::RecompiledFunction g_choose = nullptr, g_areaForPosition = nullptr, g_swap = nullptr, g_drop = nullptr,
                                       g_flush = nullptr, g_draw = nullptr, g_sector = nullptr, g_levelLoad = nullptr;
        constexpr uint32_t kSectorDraw = 0x00240ED8u; // FUN_00240ED8(level, record)
        constexpr uint32_t kPacketBuffer = 0x00520F90u; // the frame's packet buffer (FUN_00476770: its use)
        uint32_t g_sectorCalls = 0, g_sectorSkips = 0, g_bufferPeak = 0;
        double g_costUs = 0.0, g_costPeakUs = 0.0;
        uint64_t g_costPeakFrame = 0;
        struct Cost // adds its scope's time to the frame's
        {
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            ~Cost() { g_costUs += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count(); }
        };
        std::recursive_mutex g_mutex;

        // ---- guest memory ----
        bool valid(uint32_t a, uint32_t n = 4)
        {
            a &= 0x1FFFFFFFu;
            return a >= 0x00100000u && a < PS2_RAM_SIZE && n <= PS2_RAM_SIZE - a;
        }
        uint32_t rd32(uint32_t a)
        {
            uint32_t v;
            std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 4);
            return v;
        }
        uint16_t rd16(uint32_t a)
        {
            uint16_t v;
            std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 2);
            return v;
        }
        uint8_t rd8(uint32_t a) { return g_ram[a & PS2_RAM_MASK]; }
        float rdf(uint32_t a)
        {
            float v;
            std::memcpy(&v, g_ram + (a & PS2_RAM_MASK), 4);
            return v;
        }
        void wr32(uint32_t a, uint32_t v) { std::memcpy(g_ram + (a & PS2_RAM_MASK), &v, 4); }
        void wr16(uint32_t a, uint16_t v) { std::memcpy(g_ram + (a & PS2_RAM_MASK), &v, 2); }
        void wrf(uint32_t a, float v) { std::memcpy(g_ram + (a & PS2_RAM_MASK), &v, 4); }

        float half(uint16_t h) // the records' centres and radii (FUN_00471E20)
        {
            const uint32_t sign = uint32_t(h & 0x8000u) << 16, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu;
            uint32_t bits;
            if (exp == 0)
                bits = sign; // (no subnormals in the records)
            else if (exp == 31)
                bits = sign | 0x7F800000u | (man << 13);
            else
                bits = sign | ((exp + 112u) << 23) | (man << 13);
            float f;
            std::memcpy(&f, &bits, 4);
            return f;
        }

        // FUN_00241F00's cell centre
        void centre(int x, int y, float &cx, float &cy)
        {
            cx = ((float(x) + 0.5f) - float(y & 1) * 0.5f) * 125.0f - 2400.0f;
            cy = (float(y) + 0.5f) * 108.25f - 2000.0f;
        }

        // FUN_002287E8: is the hour inside [from, to) (wrapping at midnight)
        bool hourWindow(uint8_t from, uint8_t to)
        {
            const uint8_t h = rd8(kHour);
            if (to < from)
            {
                if (from <= h)
                    return true;
            }
            else if (h < from)
                return false;
            return h < to;
        }

        // ---- the port's memory for the cells: first fit, frees held back a few frames ----
        struct Arena
        {
            std::map<uint32_t, uint32_t> free; // start -> bytes
            struct Pending
            {
                uint32_t at, bytes;
                uint64_t frame;
            };
            std::vector<Pending> pending;
            uint32_t used = 0;

            uint32_t largest() const
            {
                uint32_t n = 0;
                for (const auto &[at, bytes] : free)
                    n = std::max(n, bytes);
                return n;
            }
            void reset()
            {
                free.clear();
                pending.clear();
                free[vcs::memory::kHdWorldBase] = vcs::memory::kHdWorldSize;
                used = 0;
            }
            uint32_t alloc(uint32_t bytes)
            {
                bytes = (bytes + 127u) & ~127u;
                for (auto it = free.begin(); it != free.end(); ++it)
                    if (it->second >= bytes)
                    {
                        const uint32_t at = it->first, rest = it->second - bytes;
                        free.erase(it);
                        if (rest)
                            free[at + bytes] = rest;
                        used += bytes;
                        return at;
                    }
                return 0;
            }
            void release(uint32_t at, uint32_t bytes, uint64_t frame)
            {
                if (at)
                    pending.push_back({at, (bytes + 127u) & ~127u, frame});
            }
            void settle(uint64_t frame)
            {
                for (size_t i = 0; i < pending.size();)
                {
                    if (frame < pending[i].frame + kFreeDelay)
                    {
                        ++i;
                        continue;
                    }
                    const Pending p = pending[i];
                    pending[i] = pending.back();
                    pending.pop_back();
                    used -= p.bytes;
                    auto next = free.emplace(p.at, p.bytes).first;
                    auto after = std::next(next);
                    if (after != free.end() && next->first + next->second == after->first)
                    {
                        next->second += after->second;
                        free.erase(after);
                    }
                    if (next != free.begin())
                    {
                        auto before = std::prev(next);
                        if (before->first + before->second == next->first)
                        {
                            before->second += next->second;
                            free.erase(next);
                        }
                    }
                }
            }
        };

        struct Piece
        {
            uint32_t at = 0, bytes = 0;
            std::vector<std::pair<uint32_t, uint32_t>> pairs; // gid, geometry
        };

        struct Area
        {
            int ax = 0, ay = 0, users = 0;
            Piece piece;
        };

        struct Cell
        {
            int x = 0, y = 0;
            float cx = 0, cy = 0;
            Piece list;                                // the cell's piece: its sector list
            std::vector<Piece> conditional;            // pieces its list switches on (state, hour)
            std::array<uint64_t, 4> condMask{};        // which of its list's conditions were on when it was read
            std::unordered_set<uint16_t> condGids;     // gids from active non-hour conditional pieces (kind < 0x80)
            uint64_t area = 0;                         // key into g_areas
            std::unordered_map<uint32_t, uint32_t> geometry; // gid -> our geometry (cell, conditional, area pieces)
            std::bitset<0x8000> ids;                  // the sector ids in its list
            uint32_t owner = 0, areaOwner = 0;         // the table entries' owner tags of ours
            std::vector<std::array<float, 3>> hd;      // the centres of its list's detailed sectors (id < kLodIds) and their gid
            double leaving = 0.0;                      // out of reach since (seconds): fading out, then dropped
        };

        struct Installed
        {
            uint32_t slot = 0, original = 0, built = 0, z = 0;
        };

        struct Built // a slot's last built list, kept while its inputs are the same
        {
            uint32_t slot = 0, original = 0, cellX = 0, cellY = 0, zBits = 0;
            uint64_t version = 0, epoch = 0, frame = 0, slots = 0;
            uint32_t at = 0;
            int next = 0;
            std::array<uint32_t, kSynthBuffers> buffers{};
        };

        struct Stats
        {
            uint64_t loads = 0, unloads = 0, failures = 0, builds = 0, installs = 0, restores = 0;
            uint32_t added = 0, hiddenLod = 0, ownRecords = 0, coarser = 0;
            // the last frame's sectors drawn fading (through the translucent list), low-detail ones kept while detail
            // fades in over them (the last build)
            uint32_t fading = 0, lodHeld = 0;
            // the last frame's sector draws (FUN_00240ED8): calls, those the full packet buffer skipped, its most used
            uint32_t sectors = 0, skipped = 0, bufferPeak = 0;
            // the hooks' own time: the last frame's, and the most of the last 600 frames (microseconds)
            uint32_t costUs = 0, costPeakUs = 0;
            // world draws without our list: level gone / forced cell / current cell not in / island data / build refused
            std::array<uint64_t, 5> fallback{};
        };

        Arena g_arena;
        std::map<uint64_t, std::unique_ptr<Cell>> g_cells; // key: y << 32 | x
        std::map<uint64_t, Area> g_areas;
        std::map<uint64_t, bool> g_empty;      // cells without a piece on the disc (the sea)
        std::map<uint64_t, uint64_t> g_retry;  // cells whose load failed (the arena, the disc): not before this frame
        std::vector<Installed> g_installed;
        std::array<Built, 2> g_built{};
        uint64_t g_frame = 0, g_version = 1, g_epoch = 1;

        // Fades (the player's wish, 2026-11-11: the detail coming and going on the horizon without popping). An extra
        // cell's detailed sectors come in through the game's translucent list - FUN_0023E548, the way its own cross-fade
        // draws the incoming list - their alpha rising over kFadeSeconds; the low-detail sectors they replace stay until
        // then. A cell out of reach fades out the same way before it is dropped, the low detail back behind it at once.
        // VCS_HD_FADE=<seconds> for a test (0: none).
        const double kFadeSeconds = [] {
            const char *e = std::getenv("VCS_HD_FADE");
            return e && *e ? std::max(0.0, std::strtod(e, nullptr)) : 1.0;
        }();
        // (Only the opaque buckets fade. The translucent ones - 6 and 7, leaves and bushes - drawn with a lower alpha made
        // the game's own foliage near the camera flicker, a frame at a time, while anything faded: with a fixed camera,
        // 86 flickering pixels a burst with them, none without; so they come in as they are.)
        constexpr double kRecentlyDrawn = 2.0; // seconds: a sector drawn this recently comes back without a fade
        // Only sectors beyond kFadeFrom fade (the horizon); nearer ones come and go as they are. (Leaving out the extra
        // sectors near the camera altogether was tried: what an extra cell's list showed from afar then vanished within
        // 200 m and came back only once the game's own list had it - signs and parts of buildings; the player's report.)
        constexpr float kFadeFrom = 250.0f;
        constexpr uint32_t kAppendTranslucent = 0x0023E548u; // FUN_0023E548(level, record, bucket, alpha, list)
        constexpr uint32_t kMainWalkReturn = 0x0023F4BCu;     // FUN_0023E748's sector draw outside a cross-fade
        constexpr uint32_t kLodWalkReturn = 0x00240030u;      // its walk of the low-detail buckets 0-2 (VCS_HD_GLOW)
        enum : uint8_t { kNoFade, kFadeIn, kFadeOut, kGlow };
        // Night lights of the low-detail city (VCS_HD_GLOW=1, experimental): a building's low-detail model carries its
        // night lights brighter than its detailed one (game-internals.md 9j, "Lit low-detail models"). At night a
        // low-detail sector the detail replaces is drawn anyway, through the translucent list with alpha kGlowAlpha -
        // the renderer draws a sector with that alpha as its lights alone (vcs_hle_world / gs_draw.hlsl). Fades stay
        // below it.
        const bool g_glow = std::getenv("VCS_HD_GLOW") && *std::getenv("VCS_HD_GLOW") == '1';
        constexpr uint32_t kGlowAlpha = 252u, kFadeAlphaMax = 250u;
        struct Fade
        {
            double start = 0.0;
            uint8_t kind = kNoFade;
        };
        std::array<Fade, 0x8000> g_fades{};          // by sector id
        std::array<double, 0x8000> g_drawnAt{};      // by sector id: when a built list last drew it
        std::array<double, 0x8000> g_replacedSince{}; // by low-detail id: since when detail replaces it (0: not)
        // VCS_HD_OSC=1: sectors whose state in the current slot's built list (absent / shown / hidden) changes four times
        // or more within 10 s are logged ([hdworld-osc]) - models switching back and forth
        const bool g_oscLog = std::getenv("VCS_HD_OSC") != nullptr;
        std::array<uint8_t, 0x8000> g_oscState{};
        std::array<uint8_t, 0x8000> g_oscFlips{};
        std::array<double, 0x8000> g_oscSince{};
        std::array<uint64_t, 0x8000> g_oscSource{}; // the extra cell (y << 32 | x) an added sector came from, + 1
        uint32_t g_oscLogged = 0;
        // why an extra cell's sector was left out of the last build (VCS_HD_OSC): 1 the game's list has it, 2 another
        // extra cell gave it, 3 its geometry entry not drawable (the entry's value kept); 0: no loaded extra list named it
        std::array<uint8_t, 0x8000> g_oscWhy{};
        std::array<uint32_t, 0x8000> g_oscEntry{};
        std::array<uint8_t, 0x8000> g_oscGoneWhy{};   // the reason the last time it went from shown to absent
        std::array<uint32_t, 0x8000> g_oscGoneEntry{};
        std::array<uint64_t, 0x8000> g_oscGoneSlot{};  // the slot's cell then (y << 32 | x)
        std::array<float, 0x8000> g_oscDist{};         // its centre's distance from the camera at the last build
        // VCS_HD_LATE: a detailed sector first drawn near the camera while it moves (a building that pops in close)
        const bool g_lateLog = std::getenv("VCS_HD_LATE") != nullptr;
        // VCS_HD_PROBE=x,y,r[,s]: at a build (at most every s seconds, 5 by default) every record whose sphere reaches
        // within r of (x, y) - the game's and each extra cell's - with what the build did with it (a part of the map
        // missing)
        struct Probe
        {
            bool on = false;
            float x = 0.0f, y = 0.0f, r = 0.0f, every = 5.0f;
            Probe()
            {
                if (const char *e = std::getenv("VCS_HD_PROBE"))
                    on = std::sscanf(e, "%f,%f,%f,%f", &x, &y, &r, &every) >= 3;
            }
        } const g_probe;
        double g_probeAt = 0.0;
        // keeplod id,id,... (control command, bisecting a missing landmark): these low-detail sectors never replaced
        std::bitset<0x8000> g_keepLod;
        // skipextra id,id,... (control command, bisecting): these sector ids never added from an extra cell
        std::bitset<0x8000> g_skipExtra;
        // Low-detail sectors that hold a part no detailed sector has, so they are never left out. The game's own data:
        // the Little Havana crane's jib exists only in low-detail sector 5997 - the lists of the cells around it hide that
        // sector (or do not name it) with no detailed jib, so the original loses the jib near the crane too; with the
        // detailed city drawn far that was from 700 m on (the player, 2026-11-12). Found with build/analysis/hd_world/
        // bisect_lod.py (keeplod over the replaced ones in view, the part's box measured in the picture).
        constexpr uint16_t kAlwaysKeepLod[] = {5997};
        uint32_t g_probeLogs = 0;
        std::array<uint8_t, 0x8000> g_lateState{};
        uint32_t g_lateLogged = 0;
        float g_lateCamX = 0.0f, g_lateCamY = 0.0f;
        double g_lateQuietUntil = 0.0; // after a jump of the camera (teleport, campose)
        std::array<uint8_t, 0x8000> g_lateWhy{};   // g_oscWhy at the last build that left it out
        std::array<uint32_t, 0x8000> g_lateEntry{};
        uint32_t g_fadeDraws = 0;
        const bool g_drawDiff = std::getenv("VCS_HD_DRAWDIFF") != nullptr; // (below: drawDiffFrame)
        uint32_t g_dropLogged = 0;

        double seconds()
        {
            static const auto start = std::chrono::steady_clock::now();
            return 1.0 + std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        }

        // 0..1, the sector's opacity now
        double opacity(uint16_t id, double t)
        {
            const Fade &f = g_fades[id & 0x7FFFu];
            if (f.kind == kNoFade || kFadeSeconds <= 0.0)
                return 1.0;
            const double a = std::clamp((t - f.start) / kFadeSeconds, 0.0, 1.0);
            return f.kind == kFadeIn ? a : 1.0 - a;
        }
        // frames to wait after the level's data was read (boot, a save's load, the bridge): the game's slots go through
        // states the extra lists must not be built from (VU1 fed garbage while a save loaded, 2026-11-11)
        uint32_t g_hold = 300;
        uint32_t g_level = 0, g_info = 0, g_levelLoaded = 0;
        uint64_t g_imageBase = 0;
        bool g_arenaReady = false;
        Stats g_stats;
        std::unique_ptr<vcs::IsoImage> g_iso;
        bool g_isoFailed = false;

        uint64_t key(int x, int y) { return (uint64_t(uint32_t(y)) << 32) | uint32_t(x); }

        vcs::IsoImage *iso()
        {
            if (!g_iso && !g_isoFailed)
            {
                auto image = std::make_unique<vcs::IsoImage>();
                if (image->open(PS2Runtime::getIoPaths().cdImage))
                    g_iso = std::move(image);
                else
                {
                    g_isoFailed = true;
                    std::fprintf(stderr, "[hdworld] the disc image cannot be opened: no extra cells\n");
                }
            }
            return g_iso.get();
        }

        // ---- the geometry table ----
        constexpr uint32_t kRingPush = 0x0023B830u, kHeapFree = 0x002BC9F8u, kPacketHeapObject = 0x006F3DB8u;
        // Rule 1 toggle: VCS_HD_SWEEP_BOUNDS=0 restores unbounded kMaxGid scans across table & unguarded freePacket calls.
        bool sweepBoundsGuard()
        {
            static const bool enabled = !(std::getenv("VCS_HD_SWEEP_BOUNDS") && *std::getenv("VCS_HD_SWEEP_BOUNDS") == '0');
            return enabled;
        }
        uint32_t tableCount()
        {
            if (!sweepBoundsGuard())
                return kMaxGid;
            if (!g_ram || !valid(g_info, 0x130u))
                return 0u;
            const uint32_t count = rd32(g_info + 0x12Cu);
            return count <= kMaxGid ? count : kMaxGid;
        }
        bool inPacketHeap(uint32_t packet)
        {
            if (!sweepBoundsGuard())
                return g_ram && valid(packet, 16u);
            if (!g_ram || !packet || (packet & 0xFu) != 0u || !valid(packet, 16u))
                return false;
            const uint32_t hBase = rd32(kPacketHeapObject + 0xCu);
            const uint32_t hSize = rd32(kPacketHeapObject);
            if (hBase >= 0x00100000u && hSize >= 0x1000u && packet >= hBase &&
                uint64_t(packet) < uint64_t(hBase) + uint64_t(hSize))
                return true;
            return packet >= vcs::memory::kPacketHeapBase &&
                   packet < vcs::memory::kPacketHeapBase + vcs::memory::kPacketHeapSize;
        }
        uint32_t tableEntry(uint32_t gid) { return rd32(g_info) + gid * 0xCu; }

        // VCS_HD_PKTDEBUG=1: every cached packet put on the free ring (by the game: its caller; by us: 0xF000000n, the
        // site) and every free from the packet heap, checked: a packet put on twice before it is freed, a packet freed
        // while a table entry still holds it ([hdworld-pkt] lines)
        const bool g_pktDebug = std::getenv("VCS_HD_PKTDEBUG") != nullptr;
        PS2Runtime::RecompiledFunction g_ringPush = nullptr, g_heapFree = nullptr;
        struct Pending
        {
            uint32_t by;
            uint64_t frame;
        };
        std::unordered_map<uint32_t, Pending> g_pending;
        struct History
        {
            uint32_t by = 0, gid = 0;
            uint64_t pushed = 0, freed = 0;
        };
        std::unordered_map<uint32_t, History> g_history; // packet -> its last push / free
        std::mutex g_pendingMutex;
        int g_pktLogged = 0;

        void notePush(uint32_t packet, uint32_t by)
        {
            if (!g_pktDebug || !packet)
                return;
            uint32_t holder = 0;
            const uint32_t count = tableCount();
            if (g_ram && valid(g_info, 4u))
                for (uint32_t gid = 1, table = rd32(g_info); gid < count && !holder; ++gid)
                    if (valid(table + gid * 0xCu, 0xCu) && rd32(table + gid * 0xCu + 4u) == packet)
                        holder = gid;
            std::lock_guard<std::mutex> lock(g_pendingMutex);
            g_history[packet] = History{by, holder, g_frame, 0};
            const auto [it, added] = g_pending.try_emplace(packet, Pending{by, g_frame});
            if (!added && g_pktLogged < 300)
            {
                ++g_pktLogged;
                std::fprintf(stderr, "[hdworld-pkt] 0x%08x on the ring twice: by 0x%08x frame %llu, again by 0x%08x frame %llu\n", packet,
                             it->second.by, (unsigned long long)it->second.frame, by, (unsigned long long)g_frame);
            }
        }

        // Cached packets put on the free ring since the last world draw, the game's (FUN_0023B830) and ours: a sector's
        // cached packet CALLs the cached packets of other entries (its textures', the same table), and the game frees
        // those with the area that holds them - for its own sectors, which go with that area too. A sector of ours
        // outlives them: its packet goes as well, before the next draw (sweepDependents).
        std::vector<uint32_t> g_pushed;
        bool g_collect = false; // the setting on, or entries of ours left
        uint64_t g_dependents = 0;

        // FUN_0023B830: a cached packet onto the level's deferred free ring
        void freePacket(uint32_t packet, uint32_t site)
        {
            notePush(packet, 0xF0000000u | site);
            if (g_collect)
                g_pushed.push_back(packet);
            const uint32_t ring = rd32(g_level + 0x5ACu), index = rd32(g_level + 0x5BCu), size = rd32(g_level + 0x5C0u);
            if (!valid(ring) || size == 0 || (size & (size - 1u)) || !valid(ring + index * 4u))
                return;
            wr32(ring + index * 4u, packet);
            wr32(g_level + 0x5BCu, (index + 1u) & (size - 1u));
        }

        std::unordered_map<uint32_t, uint32_t> g_registered; // gid -> the geometry of ours its table entry holds
        uint32_t g_maxGid = 0; // the highest gid any piece names (the table's used part)

        // Flat mirrors indexed directly by gid for hot per-record visibility/texture checks in entryOk()/good();
        // g_registered/g_game/g_gameCopies stay in sync for logging and VCS_HD_FLAT_MAP=0 fallback.
        constexpr uint32_t kFlatGids = 0x10000u;
        bool flatMapEnabled()
        {
            static const bool on = [] {
                const char *e = std::getenv("VCS_HD_FLAT_MAP");
                return !(e && e[0] == '0');
            }();
            return on;
        }
        std::array<uint32_t, kFlatGids> g_registeredFlat{};
        std::array<uint32_t, kFlatGids> g_gameCopyA{};
        std::array<uint32_t, kFlatGids> g_gameCopyB{};
        std::array<uint8_t, kFlatGids> g_gameCopyCount{};

        void clearGameFlat() { g_gameCopyCount.fill(0u); }
        void recordGameFlat(uint32_t gid, uint32_t val)
        {
            if (gid >= kFlatGids)
                return;
            const uint8_t n = g_gameCopyCount[gid];
            if (n == 0u)
            {
                g_gameCopyA[gid] = val;
                g_gameCopyCount[gid] = 1u;
            }
            else if (n == 1u)
            {
                if (g_gameCopyA[gid] != val)
                {
                    g_gameCopyB[gid] = val;
                    g_gameCopyCount[gid] = 2u;
                }
            }
            else if (n == 2u && g_gameCopyA[gid] != val && g_gameCopyB[gid] != val)
                g_gameCopyCount[gid] = 3u;
        }

        // What the game's slots hold now: gid -> geometry, from the pairs of every piece of its three cell slots and its
        // three area slots. An entry is good when it is ours or this; anything else is stale - the game never clears an
        // area's entries (geometry and textures alike) when it unloads it, and reads the next area into that buffer.
        // (A sector's meshes name their textures by gid too: a stale texture entry drew another area's raster, its size
        // and format garbage - full-screen textures, the VU1 fed garbage; the player's report, 2026-11-11.)
        // A gid can be in pieces of both slots (current and next) at two addresses, either one in the entry: every copy
        // is good (g_gameCopies: gid << 32 | geometry); g_game keeps the current slot's, the one handed back.
        std::unordered_map<uint32_t, uint32_t> g_game;
        std::unordered_set<uint64_t> g_gameCopies;
        uint64_t g_gameState = 0;
        uint64_t slotState();

        void gatherGame()
        {
            g_game.clear();
            g_gameCopies.clear();
            clearGameFlat();
            // the current and the next slots only: the third (level + 0x258 / 0x25C) is the one being read into - its piece
            // pointers are recorded before the asynchronous read lands, over what the buffer held before
            for (uint32_t k = 0; k < 2; ++k)
            {
                const uint32_t cs = rd32(g_level + (k ? 0x250u : 0x248u)), n = valid(cs, 0xA0u) ? rd32(cs + 0x1Cu) : 0u;
                for (uint32_t i = 0; i < n && i < 32u; ++i)
                {
                    const uint32_t p = rd32(cs + 0x20u + i * 4u);
                    if (!valid(p, 8u))
                        continue;
                    const uint32_t pairs = rd32(p), count = rd16(p + 4u);
                    if (!count || count > 0x4000u || !valid(pairs, count * 8u))
                        continue;
                    for (uint32_t j = 0; j < count; ++j)
                    {
                        const uint32_t gid = rd32(pairs + j * 8u);
                        if (gid == 0 || gid >= tableCount())
                            continue;
                        g_maxGid = std::max(g_maxGid, gid);
                        const uint32_t geom = rd32(pairs + j * 8u + 4u);
                        g_game.try_emplace(gid, geom);
                        g_gameCopies.insert(uint64_t(gid) << 32 | geom);
                        recordGameFlat(gid, geom);
                    }
                }
                const uint32_t as = rd32(g_level + (k ? 0x254u : 0x24Cu));
                if (!valid(as, 0x14u) || !rd32(as))
                    continue;
                const uint32_t buf = rd32(as + 0x10u);
                if (!valid(buf, 0x28u))
                    continue;
                const uint32_t count = rd32(buf + 0x20u), pairs = rd32(buf + 0x24u);
                if (!count || count > 0x4000u || !valid(pairs, count * 8u))
                    continue;
                for (uint32_t j = 0; j < count; ++j)
                {
                    const uint32_t gid = rd16(pairs + j * 8u), geom = rd32(pairs + j * 8u + 4u);
                    g_game.try_emplace(gid, geom);
                    g_gameCopies.insert(uint64_t(gid) << 32 | geom);
                    recordGameFlat(gid, geom);
                }
            }
            g_gameState = slotState();
        }

        // the game's streamed pieces live in its slot buffers; resident level data below them (game-internals.md 9f)
        bool inSlotBuffers(uint32_t p) { return p >= 0x00CB7A80u && p < 0x0112A660u; }
        bool inArena(uint32_t p)
        {
            return p >= vcs::memory::kHdWorldBase && p < vcs::memory::kHdWorldBase + vcs::memory::kHdWorldSize;
        }

        bool good(uint32_t gid, uint32_t now)
        {
            if (!now)
                return false;
            if (flatMapEnabled() && gid < kFlatGids)
            {
                if (g_registeredFlat[gid] == now)
                    return true;
                const uint8_t n = g_gameCopyCount[gid];
                if (n == 0u)
                    return false;
                if (g_gameCopyA[gid] == now || (n >= 2u && g_gameCopyB[gid] == now))
                    return true;
                if (n <= 2u)
                    return false;
                return g_gameCopies.count(uint64_t(gid) << 32 | now) != 0;
            }
            const auto mine = g_registered.find(gid);
            if (mine != g_registered.end() && mine->second == now)
                return true;
            return g_gameCopies.count(uint64_t(gid) << 32 | now) != 0;
        }

        uint64_t g_reclaimed = 0;

        // our geometry into the entry when it is empty or stale (the game's current entries are never touched)
        void enter(const Piece &piece, uint32_t owner, Cell &cell)
        {
            const uint32_t count = tableCount();
            for (const auto &[gid, geometry] : piece.pairs)
            {
                if (gid == 0 || gid >= count)
                    continue;
                g_maxGid = std::max(g_maxGid, gid);
                cell.geometry[gid] = geometry;
                const uint32_t e = tableEntry(gid), now = rd32(e);
                if (now && good(gid, now))
                    continue; // the game's, or another extra cell's (the same data)
                if (now)
                    ++g_reclaimed;
                g_registered[gid] = geometry;
                if (gid < kFlatGids)
                    g_registeredFlat[gid] = geometry;
                if (const uint32_t packet = rd32(e + 4u))
                {
                    freePacket(packet, 1u);
                    wr32(e + 4u, 0);
                }
                wr32(e, geometry);
                wr32(e + 8u, owner);
            }
        }

        // ours out of the entry: back to the game's copy when a slot of the game holds the gid, else empty
        void leave(const Piece &piece)
        {
            for (const auto &[gid, geometry] : piece.pairs)
            {
                const uint32_t e = tableEntry(gid);
                const auto mine = g_registered.find(gid);
                if (mine != g_registered.end() && mine->second == geometry)
                {
                    g_registered.erase(mine);
                    if (gid < kFlatGids)
                        g_registeredFlat[gid] = 0u;
                }
                if (rd32(e) != geometry)
                    continue; // the game took the entry over
                const auto game = g_game.find(gid);
                wr32(e, game != g_game.end() ? game->second : 0u);
                if (const uint32_t packet = rd32(e + 4u))
                {
                    freePacket(packet, 2u);
                    wr32(e + 4u, 0);
                }
                wr32(e + 8u, 0);
            }
        }

        std::vector<std::pair<uint32_t, uint32_t>> g_freed; // pieces released since the last sweep: [from, to)
        uint64_t g_sweptPackets = 0;

        void release(Piece &piece)
        {
            if (piece.at)
                g_freed.emplace_back(piece.at, piece.at + piece.bytes);
            g_arena.release(piece.at, piece.bytes, g_frame);
            piece = Piece{};
        }

        // does a cached packet (FUN_00240ED8 / FUN_002409C8: DMA tags, CNT data inline, REFs into the geometry, RET at
        // the end) point into memory just released
        bool packetPointsInto(uint32_t packet)
        {
            const bool heap = (packet >= vcs::memory::kPacketHeapBase &&
                               packet < vcs::memory::kPacketHeapBase + vcs::memory::kPacketHeapSize) ||
                              (packet >= 0x00100000u && packet < PS2_GUEST_RAM_SIZE);
            if (!heap)
                return false;
            uint32_t p = packet;
            for (int n = 0; n < 1024 && valid(p, 16u); ++n)
            {
                const uint32_t w0 = rd32(p), id = (w0 >> 28) & 7u, qwc = w0 & 0xFFFFu, addr = rd32(p + 4u) & 0x7FFFFFFFu;
                if (id == 0u || id == 3u || id == 4u || id == 5u)
                    for (const auto &[from, to] : g_freed)
                        if (addr >= from && addr < to)
                            return true;
                if (id == 1u)
                    p += 16u + qwc * 16u;
                else if (id == 0u || id == 6u || id == 7u)
                    return false;
                else if (id == 2u)
                    return false; // NEXT: not in these packets
                else
                    p += 16u;
            }
            return false;
        }

        // Cached packets built from our geometry outlive it when the game puts its own copy of the gid into the entry
        // without freeing them (the cross-fade swap clears the previous cell's geometry and fills it again, the packet
        // left as it was): released pieces leave no packet pointing into them - else, once the memory holds the next
        // cell, every frame CALLs garbage (the VU1 fed garbage, full-screen textures; 2026-11-11).
        void sweepPackets()
        {
            if (g_freed.empty() || !valid(g_info, 4u))
                return;
            const uint32_t table = rd32(g_info);
            const uint32_t count = tableCount();
            for (uint32_t gid = 1; gid <= g_maxGid && gid < count; ++gid)
            {
                const uint32_t e = table + gid * 0xCu, packet = rd32(e + 4u), geometry = rd32(e);
                for (const auto &[from, to] : g_freed)
                    if (geometry >= from && geometry < to)
                    {
                        const auto game = g_game.find(gid);
                        wr32(e, game != g_game.end() ? game->second : 0u);
                        break;
                    }
                if (packet && inPacketHeap(packet) && packetPointsInto(packet))
                {
                    freePacket(packet, 3u);
                    wr32(e + 4u, 0);
                    ++g_sweptPackets;
                }
            }
            g_freed.clear();
        }

        // does a cached packet CALL one of these
        bool callsInto(uint32_t packet, const std::unordered_set<uint32_t> &targets)
        {
            uint32_t p = packet;
            for (int n = 0; n < 1024 && valid(p, 16u); ++n)
            {
                const uint32_t w0 = rd32(p), id = (w0 >> 28) & 7u, qwc = w0 & 0xFFFFu;
                if (id == 5u && targets.count(rd32(p + 4u) & 0x7FFFFFFFu))
                    return true;
                if (id == 1u)
                    p += 16u + qwc * 16u;
                else if (id == 0u || id == 2u || id == 6u || id == 7u)
                    return false;
                else
                    p += 16u;
            }
            return false;
        }

        // every cached packet that CALLs a packet put on the ring since the last draw goes too (the ring frees two
        // frames later: what the frame already holds is sent by then), and so on for the ones that CALL those
        void sweepDependents()
        {
            if (g_pushed.empty())
                return;
            std::unordered_set<uint32_t> gone(g_pushed.begin(), g_pushed.end());
            g_pushed.clear();
            if (!valid(g_info, 4u))
                return;
            const uint32_t table = rd32(g_info), count = tableCount();
            for (bool more = true; more;)
            {
                more = false;
                for (uint32_t gid = 1; gid <= g_maxGid && gid < count; ++gid)
                {
                    const uint32_t e = table + gid * 0xCu, packet = rd32(e + 4u);
                    if (!packet || !inPacketHeap(packet) || gone.count(packet) || !callsInto(packet, gone))
                        continue;
                    freePacket(packet, 4u);
                    wr32(e + 4u, 0);
                    gone.insert(packet);
                    more = true;
                    ++g_dependents;
                }
            }
            g_pushed.clear();
        }

        // ---- reading pieces (FUN_002417D0 / FUN_002414E8, then FUN_00324AC0 as FUN_00241278 / FUN_0023BF38 do) ----
        bool readImage(uint32_t fileOffset, uint32_t bytes, uint32_t to)
        {
            vcs::IsoImage *image = iso();
            return image && image->readBytes(g_imageBase + fileOffset, bytes, g_ram + (to & PS2_RAM_MASK));
        }

        // a 'DLRW' piece (a cell's list, a conditional piece): its index entry gives the size, the relocations (base =
        // the piece - 0x20, as FUN_00241278 passes the slot's cursor) and the file offset
        bool loadIndexed(uint32_t entry, Piece &out)
        {
            if (!valid(entry, 0x20u) || rd32(entry) != kDlrw)
                return false;
            const uint32_t bytes = rd32(entry + 8u), relocAt = rd32(entry + 0x10u), relocs = rd32(entry + 0x14u),
                           fileOffset = rd32(entry + 0x18u);
            if (bytes < 0x40u || bytes > 0x200000u || rd16(entry + 0x1Cu) || rd16(entry + 0x1Eu) ||
                relocAt < 0x20u || relocAt + uint64_t(relocs) * 4u > bytes + 0x20u)
                return false;
            const uint32_t at = g_arena.alloc(bytes);
            if (!at)
                return false;
            if (!readImage(fileOffset, bytes, at))
            {
                g_arena.release(at, bytes, 0);
                return false;
            }
            const uint32_t base = at - 0x20u;
            for (uint32_t i = 0; i < relocs; ++i)
            {
                const uint32_t off = rd32(base + relocAt + i * 4u);
                if (off < 0x20u || off + 4u > bytes + 0x20u)
                {
                    g_arena.release(at, bytes, 0);
                    return false;
                }
                wr32(base + off, rd32(base + off) + base);
            }
            out.at = at;
            out.bytes = bytes;
            const uint32_t pairs = rd32(at), count = rd16(at + 4u);
            if (count && (pairs < at || pairs + count * 8u > at + bytes))
            {
                g_arena.release(at, bytes, 0);
                out = Piece{};
                return false;
            }
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t gid = rd32(pairs + i * 8u), geometry = rd32(pairs + i * 8u + 4u);
                if (gid && gid < kMaxGid && geometry >= at && geometry < at + bytes)
                    out.pairs.emplace_back(gid, geometry);
            }
            return true;
        }

        // an area's piece: the header is the piece's own first 0x20 bytes (base = the piece), then the class and global
        // fixups; its pairs at +0x20 ({count, pointer}, u16 gids)
        bool loadArea(uint32_t entry, Piece &out)
        {
            const uint32_t fileOffset = rd32(entry + 4u), bytes = rd32(entry + 8u);
            if (bytes < 0x40u || bytes > 0x200000u)
                return false;
            const uint32_t at = g_arena.alloc(bytes);
            if (!at)
                return false;
            auto fail = [&] {
                g_arena.release(at, bytes, 0);
                out = Piece{};
                return false;
            };
            if (!readImage(fileOffset, bytes, at))
                return fail();
            const uint32_t relocAt = rd32(at + 0x10u), relocs = rd32(at + 0x14u), fixAt = rd32(at + 0x18u);
            const uint32_t classes = rd16(at + 0x1Cu), globals = rd16(at + 0x1Eu);
            if (relocAt + uint64_t(relocs) * 4u > bytes || fixAt + uint64_t(classes + globals) * 4u > bytes)
                return fail();
            for (uint32_t i = 0; i < relocs; ++i)
            {
                const uint32_t off = rd32(at + relocAt + i * 4u);
                if (off + 4u > bytes)
                    return fail();
                wr32(at + off, rd32(at + off) + at);
            }
            for (uint32_t i = 0; i < classes; ++i)
            {
                const uint32_t p = rd32(at + fixAt + i * 4u);
                if (p < at || p + 4u > at + bytes)
                    return fail();
                const uint32_t id = rd32(p);
                uint32_t found = 0;
                for (uint32_t k = 0; k < 64u; ++k)
                {
                    const uint32_t c = rd32(kClassTable + k * 4u);
                    if (!valid(c, 8u))
                        break;
                    if (rd32(c) == id)
                    {
                        found = c;
                        break;
                    }
                }
                if (!found || !valid(rd32(found + 4u)))
                    return fail();
                wr32(p, rd32(rd32(found + 4u)));
            }
            for (uint32_t i = 0; i < globals; ++i)
            {
                const uint32_t p = rd32(at + fixAt + (classes + i) * 4u);
                if (p < at || p + 4u > at + bytes || rd32(p) >= 0x400u)
                    return fail();
                wr32(p, rd32(kGlobals + rd32(p) * 4u));
            }
            out.at = at;
            out.bytes = bytes;
            const uint32_t count = rd32(at + 0x20u), pairs = rd32(at + 0x24u);
            if (count > 0x4000u || (count && (pairs < at || pairs + count * 8u > at + bytes)))
                return fail();
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t gid = rd16(pairs + i * 8u), geometry = rd32(pairs + i * 8u + 4u);
                if (gid && geometry >= at && geometry < at + bytes)
                    out.pairs.emplace_back(gid, geometry);
            }
            return true;
        }

        // the cell's index entry (FUN_002415B0: rows of 8 bytes at info + 4: {first entry, first x}, the next row's first
        // entry ends it)
        uint32_t cellEntry(int x, int y)
        {
            if (y < 0 || y >= 0x24 || x < 0)
                return 0;
            const uint32_t row = g_info + 4u + uint32_t(y) * 8u, first = rd32(row), firstX = rd32(row + 4u), end = rd32(row + 8u);
            if (int(firstX) > x)
                return 0;
            const uint32_t e = first + uint32_t(x - int(firstX)) * 0x20u;
            return e < end ? e : 0;
        }

        uint32_t areaEntry(int ax, int ay)
        {
            const uint32_t count = rd32(g_info + 0x2D0u), list = rd32(g_info + 0x2D4u);
            if (count > 0x400u || !valid(list, count * 0x10u))
                return 0;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t e = list + i * 0x10u;
                if (rd16(e) == ax && rd16(e + 2u) == ay)
                    return rd32(e + 8u) ? e : 0;
            }
            return 0;
        }

        // FUN_0023D600's test: is a conditional piece (or a switched sector, FUN_0023D740) on
        bool switchedOn(uint8_t kind, uint8_t value)
        {
            if (kind == 0xFFu)
                return true;
            if (!(kind & 0x80u))
                return rd32(g_level + 0x418u + kind * 4u) == value;
            return hourWindow(value, kind & 0x7Fu);
        }

        void enterCell(Cell &cell)
        {
            enter(cell.list, cell.owner, cell);
            for (const Piece &p : cell.conditional)
                enter(p, cell.owner, cell);
            const auto a = g_areas.find(cell.area);
            if (a != g_areas.end())
                enter(a->second.piece, cell.areaOwner, cell);
        }

        // entries emptied (one of ours unloaded, or the game dropped its copy of a gid we also hold): ours again
        bool g_reenter = false;
        uint32_t bufferEnd(uint32_t from);
        std::array<uint32_t, 2> g_loadingSwept{}; // the slot buffers being read into, already swept

        // A cached packet holds REFs straight into the texture data its sector used when it was built - the game's copy
        // in a slot buffer, for a sector of ours as well. When the game starts reading the next cell / area into that
        // buffer, those REFs read the new data as it lands: textures of noise for some frames (purple blocks, leaves
        // changing; the player's report and VCS_HD_DRAWCHECK, 2026-11-11). Every packet pointing into a buffer that
        // has just started a read goes (the game builds it again from the entries as they are now).
        void sweepLoading()
        {
            const uint32_t slots[2] = {rd32(g_level + 0x258u), rd32(g_level + 0x25Cu)};
            for (int i = 0; i < 2; ++i)
            {
                const uint32_t buf = valid(slots[i], 0x14u) ? rd32(slots[i] + 0x10u) : 0u;
                if (buf == g_loadingSwept[size_t(i)])
                    continue;
                g_loadingSwept[size_t(i)] = buf;
                if (buf && inSlotBuffers(buf))
                    g_freed.emplace_back(buf, bufferEnd(buf));
            }
            sweepPackets();
        }

        void reenterAll()
        {
            gatherGame();
            for (auto &[k, cell] : g_cells)
                enterCell(*cell);
            sweepLoading();
            g_reenter = false;
            ++g_version;
        }

        void forget(Cell &cell)
        {
            if (slotState() != g_gameState)
                gatherGame();
            leave(cell.list);
            for (Piece &p : cell.conditional)
                leave(p);
            release(cell.list);
            for (Piece &p : cell.conditional)
                release(p);
            auto a = g_areas.find(cell.area);
            if (a != g_areas.end() && --a->second.users <= 0)
            {
                leave(a->second.piece);
                release(a->second.piece);
                g_areas.erase(a);
            }
        }

        // A cell list's conditions (FUN_0023D600: {kind, value, piece index} at +0x30, count +0x2C), the ones on now as bits.
        // The pieces they switch hold, among others, the buildings' lit windows at night: read once with the cell, a cell
        // read in the afternoon kept its dark towers all night (the player's downtown tower, 2026-11-12) - update() reads a
        // cell again when its mask changes.
        std::array<uint64_t, 4> condMask(uint32_t list, uint32_t bytes)
        {
            const uint32_t conds = rd16(list + 0x2Cu), condAt = rd32(list + 0x30u);
            std::array<uint64_t, 4> mask{};
            if (conds && conds < 0x100u && condAt >= list && condAt + conds * 4u <= list + bytes)
                for (uint32_t i = 0; i < conds; ++i)
                    if (switchedOn(rd8(condAt + i * 4u), rd8(condAt + i * 4u + 1u)))
                        mask[i >> 6] |= uint64_t(1) << (i & 63u);
            return mask;
        }

        bool load(int x, int y)
        {
            const uint32_t entry = cellEntry(x, y);
            if (!entry || rd32(entry) != kDlrw || rd32(entry + 8u) == 0)
                return false;
            auto cell = std::make_unique<Cell>();
            cell->x = x;
            cell->y = y;
            centre(x, y, cell->cx, cell->cy);
            const uint32_t owner = kOwnerTag | uint32_t(y) << 16 | uint32_t(x);
            if (!loadIndexed(entry, cell->list))
                return false;
            const uint32_t list = cell->list.at;
            cell->condMask = condMask(list, cell->list.bytes);
            // conditional pieces (FUN_0023D600): {kind, value, piece index} at the list's +0x30, count +0x2C
            const uint32_t conds = rd16(list + 0x2Cu), condAt = rd32(list + 0x30u);
            if (conds && conds < 0x100u && condAt >= list && condAt + conds * 4u <= list + cell->list.bytes)
                for (uint32_t i = 0; i < conds; ++i)
                {
                    const uint32_t c = condAt + i * 4u;
                    const uint8_t kind = rd8(c);
                    if (!switchedOn(kind, rd8(c + 1u)))
                        continue;
                    Piece p;
                    if (loadIndexed(rd32(g_info + 4u) + uint32_t(rd16(c + 2u)) * 0x20u, p))
                    {
                        if (!(kind & 0x80u))
                            for (const auto &[gid, geom] : p.pairs)
                                cell->condGids.insert(static_cast<uint16_t>(gid));
                        cell->conditional.push_back(std::move(p));
                    }
                }
            // its area (FUN_0023BDF8: cell / 3)
            const int ax = x / 3, ay = y / 3;
            cell->area = key(ax, ay);
            auto a = g_areas.find(cell->area);
            if (a == g_areas.end())
            {
                Area area;
                area.ax = ax;
                area.ay = ay;
                if (const uint32_t ae = areaEntry(ax, ay))
                    loadArea(ae, area.piece);
                a = g_areas.emplace(cell->area, std::move(area)).first;
            }
            ++a->second.users;
            cell->owner = owner;
            cell->areaOwner = kOwnerTag | 0x08000000u | uint32_t(ay) << 16 | uint32_t(ax);
            enterCell(*cell);
            // its records: the ids, where its detail is
            const uint32_t b0 = rd32(list + 8u), b8 = rd32(list + 0x28u);
            if (b0 >= list && b8 >= b0 && b8 <= list + cell->list.bytes && (b8 - b0) % kRecord == 0)
                for (uint32_t r = b0; r < b8; r += kRecord)
                {
                    const uint16_t id = rd16(r) & 0x7FFFu;
                    cell->ids.set(id);
                    if (id >= 0x20u && id < kLodIds)
                        cell->hd.push_back({half(rd16(r + 4u)), half(rd16(r + 6u)), static_cast<float>(rd16(r + 2u))});
                }
            g_cells[key(x, y)] = std::move(cell);
            ++g_stats.loads;
            ++g_version;
            return true;
        }

        void dropAll(bool tableValid)
        {
            for (auto &[k, cell] : g_cells)
            {
                if (tableValid)
                    forget(*cell);
                else
                {
                    release(cell->list);
                    for (Piece &p : cell->conditional)
                        release(p);
                }
            }
            if (!tableValid)
                for (auto &[k, a] : g_areas)
                    release(a.piece);
            if (tableValid)
                sweepPackets();
            g_freed.clear();
            g_cells.clear();
            g_areas.clear();
            g_empty.clear();
            g_retry.clear();
            g_registered.clear();
            g_registeredFlat.fill(0u);
            ++g_version;
        }

        // ---- the built lists ----
        // the game's list back in every slot that has ours; the records' z moved by the draw (FUN_0023E748's start: slot
        // + 0x14 against the origin's z) moved in the game's records the same way
        void restore()
        {
            for (const Installed &i : g_installed)
            {
                if (!valid(i.slot, 0x24u) || rd32(i.slot + 0x20u) != i.built)
                    continue;
                wr32(i.slot + 0x20u, i.original);
                const uint32_t z = rd32(i.slot + 0x14u);
                if (z != i.z)
                {
                    float before, after;
                    std::memcpy(&before, &i.z, 4);
                    std::memcpy(&after, &z, 4);
                    // (the header checked as build() does: a walk from a header that is no list wrote floats anywhere)
                    const uint32_t b0 = rd32(i.original + 8u), b8 = rd32(i.original + 0x28u);
                    if (b8 < b0 || (b8 - b0) % kRecord || (b8 - b0) / kRecord > 0x2000u || !valid(b0, b8 - b0))
                        continue;
                    for (uint32_t r = b0; r < b8; r += kRecord)
                        wrf(r + 0x48u, rdf(r + 0x48u) + (before - after));
                }
                ++g_stats.restores;
            }
            g_installed.clear();
        }

        // VCS_HD_DRAWMODE (bisecting): 1 the game's records only, 2 + the extra detailed ones, 3 everything (default)
        int drawMode()
        {
            static const int mode = std::getenv("VCS_HD_DRAWMODE") ? std::atoi(std::getenv("VCS_HD_DRAWMODE")) : 3;
            return mode;
        }

        // points on a 64 m grid: is one inside a circle (with a test on its tag)
        struct Grid
        {
            static constexpr float kSize = 64.0f;
            struct Point
            {
                float x, y;
                int tag;
                uint16_t gid;
            };
            std::unordered_map<int64_t, std::vector<Point>> cells;

            static int64_t at(int gx, int gy) { return (int64_t(gx) << 32) ^ uint32_t(gy); }
            void add(float x, float y, int tag, uint16_t gid = 0)
            {
                cells[at(int(std::floor(x / kSize)), int(std::floor(y / kSize)))].push_back({x, y, tag, gid});
            }
            template <typename Test = bool (*)(int, uint16_t)>
            bool any(float x, float y, float radius, Test test = [](int, uint16_t) { return true; }) const
            {
                if (!(radius > 0.0f) || radius > 2000.0f)
                    return false;
                const int x0 = int(std::floor((x - radius) / kSize)), x1 = int(std::floor((x + radius) / kSize));
                const int y0 = int(std::floor((y - radius) / kSize)), y1 = int(std::floor((y + radius) / kSize));
                for (int gy = y0; gy <= y1; ++gy)
                    for (int gx = x0; gx <= x1; ++gx)
                    {
                        const auto it = cells.find(at(gx, gy));
                        if (it == cells.end())
                            continue;
                        for (const Point &p : it->second)
                            if ((p.x - x) * (p.x - x) + (p.y - y) * (p.y - y) < radius * radius && test(p.tag, p.gid))
                                return true;
                    }
                return false;
            }
        };

        struct Rec
        {
            uint16_t id;
            uint32_t from;
            float dx, dy, dz;
            int hide; // -1 keep, 0 show, 1 hide
        };

        // the slots' buffers (cells: level + 0x2C + k * 0xA0, + 0x10; areas: level + 0x20C + k * 0x14, + 0x10) share
        // 0xCB7A80..0x112A660: a buffer ends where the next one starts
        uint32_t bufferEnd(uint32_t from)
        {
            uint32_t end = 0x0112A660u;
            for (int k = 0; k < 3; ++k)
                for (const uint32_t b : {rd32(g_level + 0x3Cu + uint32_t(k) * 0xA0u), rd32(g_level + 0x21Cu + uint32_t(k) * 0x14u)})
                    if (b > from && b < end)
                        end = b;
            return std::min(end, from + 0x200000u);
        }

        // what the game's six slots hold (a list built for one state is wrong for another: entries the game left stale)
        uint64_t slotState()
        {
            uint64_t h = 0xCBF29CE484222325ull;
            auto mix = [&](uint32_t v) { h = (h ^ v) * 0x100000001B3ull; };
            for (int k = 0; k < 3; ++k)
            {
                const uint32_t cs = g_level + 0x2Cu + uint32_t(k) * 0xA0u, as = g_level + 0x20Cu + uint32_t(k) * 0x14u;
                for (const uint32_t o : {0x0u, 0x8u, 0xCu, 0x10u, 0x18u, 0x1Cu})
                    mix(rd32(cs + o));
                for (const uint32_t o : {0x0u, 0x8u, 0xCu, 0x10u})
                    mix(rd32(as + o));
            }
            for (const uint32_t o : {0x248u, 0x24Cu, 0x250u, 0x254u, 0x258u, 0x25Cu, 0x270u, 0x27Cu})
                mix(rd32(g_level + o));
            return h;
        }

        // the switched sectors (FUN_0023D740): the last entry naming the id decides
        int switched(uint16_t id)
        {
            const uint32_t count = rd32(g_info + 0x2B8u), list = rd32(g_info + 0x2BCu);
            int hide = -1;
            if (count > 0x1000u || !valid(list, count * 4u))
                return hide;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t e = list + i * 4u;
                if (rd16(e + 2u) == id)
                    hide = switchedOn(rd8(e), rd8(e + 1u)) ? 0 : 1;
            }
            return hide;
        }

        // the list drawn for a slot: the game's records (low detail that an extra cell's detail replaces hidden), and the
        // extra cells' detailed records moved to the slot's cell
        uint32_t build(Built &b, uint32_t slot, uint32_t original)
        {
            const uint32_t b0 = rd32(original + 8u), b8 = rd32(original + 0x28u);
            if (b8 < b0 || (b8 - b0) % kRecord || (b8 - b0) / kRecord > 0x2000u || !valid(b0, b8 - b0))
                return 0;
            std::array<uint32_t, 9> bucket{};
            for (int k = 0; k < 9; ++k)
            {
                bucket[k] = rd32(original + 8u + k * 4u);
                if (bucket[k] < b0 || bucket[k] > b8 || (k && bucket[k] < bucket[k - 1]))
                    return 0;
            }
            const int sx = int(rd32(slot + 8u)), sy = int(rd32(slot + 0xCu));
            float scx, scy;
            centre(sx, sy, scx, scy);
            const float zShift = rdf(slot + 0x14u);
            const uint32_t table = rd32(g_info);

            std::bitset<0x8000> ids;
            for (uint32_t r = b0; r < b8; r += kRecord)
                ids.set(rd16(r) & 0x7FFFu);

            // the extra cells, nearest the camera first
            const float camX = rdf(kCameraPos), camY = rdf(kCameraPos + 4u);
            std::vector<Cell *> extra;
            for (auto &[k, c] : g_cells)
                if (!(c->x == sx && c->y == sy))
                    extra.push_back(c.get());
            // (the ones fading out last: a sector another cell also lists stays that cell's)
            std::sort(extra.begin(), extra.end(), [&](const Cell *a, const Cell *c) {
                if ((a->leaving != 0.0) != (c->leaving != 0.0))
                    return a->leaving == 0.0;
                return std::hypot(a->cx - camX, a->cy - camY) < std::hypot(c->cx - camX, c->cy - camY);
            });
            const double t = seconds();

            // Sector ids are the world's (one centre each, whichever list names them). Detailed sectors (id < kLodIds) of
            // every list are drawn, once each. A low-detail sector is left out where a list leaves it out for its own
            // detail - the rule the lists were made by (9h: replaced where that list's detailed sectors lie inside it):
            // otherwise a neighbour's coarse sectors for the places it sees from afar cover the slot's detail.
            Grid hd; // every list's detailed sectors; tag 0 the slot's, i + 1 extra[i]'s
            // A sector of the low-detail ids on the very sphere of a detailed one of the slot's list (the same centre's
            // halves, x y z, the radius within 2 %) is no low detail but the same building's other version, which the game
            // switches in with a mission: never replaced, the game's flags decide (Phil's warehouse in Boomshine Blowout:
            // 3167 the shell, 6285 the building with its inside, both at -1210,-267, radius 29.05 / 29.02 - in free roam
            // 3167 shown, in the mission 6285, in its cutscene both, whose camera is inside: with 6285 replaced the
            // warehouse was gone around it - the player's reports, 2026-11-13 / 14). Its real low detail 5829 sits lower
            // (another z half, r 28.9).
            std::unordered_map<uint64_t, float> twins;
            static const bool twinLog = std::getenv("VCS_HD_TWINS") != nullptr;
            uint32_t twinKept = 0; // (VCS_HD_TWINS: how many a build kept so, and which)
            std::vector<uint32_t> twinKeptAt;
            auto centreKey = [&](uint32_t r) {
                return uint64_t(rd16(r + 4u)) | uint64_t(rd16(r + 6u)) << 16 | uint64_t(rd16(r + 8u)) << 32;
            };
            auto twin = [&](uint32_t r) {
                const auto it = twins.find(centreKey(r));
                return it != twins.end() && std::fabs(half(rd16(r + 0xAu)) - it->second) <= 0.02f * it->second;
            };
            // Active non-hour conditional pieces (kind < 0x80: story / mission building switches, FUN_0023D600): some
            // differ in centre or radius from their detailed version (kind=9 MEN_C6: 6296-6299; kind=32 Downtown:
            // 6326-6327), so twin() alone cannot tell them apart from ordinary coarse LODs. Collect their gids from
            // extra cells and the slot's own conditional pieces; in the slot's own list they are never replaced, and
            // in extra cells they are replaced only if the slot itself already draws a conditional sector inside
            // their sphere (e.g. far LOD 6299 covered by close conditional tanks 6298 at MEN_C6).
            std::unordered_set<uint16_t> condGids;
            for (const Cell *c : extra)
                condGids.insert(c->condGids.begin(), c->condGids.end());
            const uint32_t conds = rd16(original + 0x2Cu), condAt = rd32(original + 0x30u);
            const uint32_t slotPieces = rd32(slot + 0x1Cu);
            if (conds && conds < 0x100u && valid(condAt, conds * 4u) && slotPieces > 1u && slotPieces <= 32u)
            {
                std::vector<uint8_t> onKinds;
                onKinds.reserve(slotPieces - 1u);
                for (int i = int(conds) - 1; i >= 0; --i)
                {
                    const uint32_t e = condAt + uint32_t(i) * 4u;
                    if (switchedOn(rd8(e), rd8(e + 1u)))
                        onKinds.push_back(rd8(e));
                }
                if (onKinds.size() == slotPieces - 1u)
                    for (size_t j = 0; j < onKinds.size(); ++j)
                        if (!(onKinds[j] & 0x80u))
                        {
                            const uint32_t p = rd32(slot + 0x20u + uint32_t(j + 1u) * 4u);
                            if (!valid(p, 8u))
                                continue;
                            const uint32_t pairs = rd32(p), cnt = rd16(p + 4u);
                            if (cnt && cnt <= 0x4000u && valid(pairs, cnt * 8u))
                                for (uint32_t m = 0; m < cnt; ++m)
                                    condGids.insert(static_cast<uint16_t>(rd32(pairs + m * 8u)));
                        }
            }
            Grid slotCondHd;
            for (uint32_t r = b0; r < b8; r += kRecord)
                if (const uint16_t id = rd16(r) & 0x7FFFu; id >= 0x20u)
                {
                    if (id < kLodIds)
                    {
                        hd.add(half(rd16(r + 4u)), half(rd16(r + 6u)), 0);
                        twins[centreKey(r)] = half(rd16(r + 0xAu));
                    }
                    else if (!(rd16(r) & 0x8000u) && condGids.count(rd16(r + 2u)))
                        slotCondHd.add(half(rd16(r + 4u)), half(rd16(r + 6u)), 0);
                }
            for (size_t i = 0; i < extra.size(); ++i)
                for (const auto &p : extra[i]->hd)
                    hd.add(p[0], p[1], int(i + 1), static_cast<uint16_t>(p[2]));
            // (a cell fading out replaces nothing: the low detail is back behind it at once)
            std::bitset<0x8000> replacedNow;
            uint32_t lodHeld = 0;
            // drawable()'s answer without its side effects (it may take an emptied entry back with our copy): whether a
            // detailed sector of cell c could be drawn now
            auto loadedFor = [&](const Cell *c, uint16_t gid) {
                const uint32_t now = rd32(table + gid * 0xCu);
                const bool mine = c->geometry.find(gid) != c->geometry.end();
                if (!mine && !inSlotBuffers(now))
                    return now != 0;
                if (now == 0 && mine)
                    return true;
                return good(gid, now);
            };
            auto keepLod = [&](uint16_t id) {
                return g_keepLod.test(id) || std::find(std::begin(kAlwaysKeepLod), std::end(kAlwaysKeepLod), id) != std::end(kAlwaysKeepLod);
            };
            auto replaced = [&](uint16_t id, uint32_t r, bool fromExtra) {
                if (keepLod(id))
                    return false;
                if (condGids.count(rd16(r + 2u)))
                    return fromExtra && slotCondHd.any(half(rd16(r + 4u)), half(rd16(r + 6u)), half(rd16(r + 0xAu)));
                if (twin(r))
                {
                    ++twinKept;
                    if (twinLog && std::find(twinKeptAt.begin(), twinKeptAt.end(), r) == twinKeptAt.end())
                        twinKeptAt.push_back(r);
                    return false;
                }
                const float x = half(rd16(r + 4u)), y = half(rd16(r + 6u)), radius = half(rd16(r + 0xAu));
                const bool is = hd.any(x, y, radius, [&](int tag, uint16_t gid) {
                    if (tag == 0)
                        return !ids.test(id);
                    const Cell *c = extra[size_t(tag - 1)];
                    // a neighbour's detail replaces the low detail only once its geometry is there: from 300-400 m
                    // away Phil's warehouse had neither version - 3167's entry not yet loaded (SKIPPED (entry)), 6285
                    // left out for it (#32, 62 builds of 137 approaching from the north)
                    return c->leaving == 0.0 && !c->ids.test(id) && loadedFor(c, gid);
                });
                if (!is)
                    return false;
                // replaced, but left out only once the detail over it has faded in
                replacedNow.set(id);
                double &since = g_replacedSince[id];
                if (since == 0.0)
                    since = t;
                if (t - since >= kFadeSeconds)
                    return true;
                ++lodHeld;
                return false;
            };
            // a gid's table entry holds geometry we know is there: resident (no piece of the list has it), ours, or the
            // game's copy while the slot that entered it still holds its cell / area
            // a gid's entry holds geometry we know is there: resident (no piece of the list has it), ours, or what a slot of
            // the game holds now (the stale ones were taken back before the build: reenterAll)
            // An entry the game has just emptied (dropping a slot clears the entries that still held that slot's copy -
            // a gid our cells hold too) is taken with our copy on the spot: until the next re-entry the sector was left
            // out, then back - models switching back and forth at every change of the game's cell (VCS_HD_OSC: 315 of
            // 347 flips; the player's report, 2026-11-12).
            auto drawable = [&](const Cell *c, uint16_t gid) {
                const uint32_t e = table + gid * 0xCu, now = rd32(e);
                const auto mine = c->geometry.find(gid);
                if (mine == c->geometry.end() && !inSlotBuffers(now))
                    return now != 0; // the level's resident data
                if (now == 0 && mine != c->geometry.end())
                {
                    if (const uint32_t packet = rd32(e + 4u))
                    {
                        freePacket(packet, 5u);
                        wr32(e + 4u, 0);
                    }
                    wr32(e, mine->second);
                    wr32(e + 8u, c->owner);
                    g_registered[gid] = mine->second;
                    if (gid < kFlatGids)
                        g_registeredFlat[gid] = mine->second;
                    ++g_reclaimed;
                    return true;
                }
                return good(gid, now);
            };

            std::array<std::vector<Rec>, 8> out;
            uint32_t hiddenLod = 0, added = 0, coarser = 0;
            std::bitset<0x8000> fading; // the sectors with a fade (or the night glow): the added ones, glowing low detail
            const bool glowNow = g_glow && hourWindow(20, 7);
            const bool probing = g_probe.on && &b == &g_built[0] && t - g_probeAt > g_probe.every && g_probeLogs < 400u;
            auto probeNear = [&](uint32_t r) {
                return std::hypot(half(rd16(r + 4u)) - g_probe.x, half(rd16(r + 6u)) - g_probe.y) - half(rd16(r + 0xAu)) < g_probe.r;
            };
            if (probing)
            {
                g_probeAt = t;
                ++g_probeLogs;
                std::fprintf(stderr, "[hdprobe] build: slot cell %d,%d, camera %.0f,%.0f\n", sx, sy, camX, camY);
            }
            for (int k = 0; k < 8; ++k)
                for (uint32_t r = bucket[k]; r < bucket[k + 1]; r += kRecord)
                {
                    Rec rec{uint16_t(rd16(r) & 0x7FFFu), r, 0.0f, 0.0f, 0.0f, -1};
                    if (std::find(std::begin(kAlwaysKeepLod), std::end(kAlwaysKeepLod), rec.id) != std::end(kAlwaysKeepLod))
                        rec.hide = 0; // (shown even where the game's own list hides it)
                    if (drawMode() >= 3 && rec.id >= kLodIds && !(rd16(r) & 0x8000u) && rd32(r + 0xCu) == 0 && replaced(rec.id, r, false))
                    {
                        if (glowNow)
                        {
                            g_fades[rec.id] = {t, kGlow};
                            fading.set(rec.id);
                        }
                        else
                        {
                            rec.hide = 1;
                            ++hiddenLod;
                        }
                    }
                    if (probing && probeNear(r))
                        std::fprintf(stderr, "[hdprobe]   game  id %5u gid %5u at %.0f,%.0f r %.0f [%04x %04x %04x %04x] mat 0x%08x flag %u -> %s\n", rec.id,
                                     rd16(r + 2u), half(rd16(r + 4u)), half(rd16(r + 6u)), half(rd16(r + 0xAu)), rd16(r + 4u), rd16(r + 6u),
                                     rd16(r + 8u), rd16(r + 0xAu), rd32(r + 0xCu),
                                     rd16(r) >> 15, rec.hide == 1 ? "HIDDEN (replaced)" : (rd16(r) & 0x8000u) ? "hidden by the game" : "drawn");
                    out[k].push_back(rec);
                }
            if ((g_oscLog || g_lateLog) && &b == &g_built[0])
                g_oscWhy.fill(0);
            // A sector id is taken from one list only (the game's, or the nearest extra cell naming it) - but with all of
            // that list's records for it: a sector can be several records, one id and a gid each (the parts of a model -
            // the Little Havana crane's mast and jib, id 1033 gids 1516 / 1522). Taking the id at its first record left the
            // other parts out while their low-detail sector was hidden: the crane's top gone near it (the player,
            // 2026-11-12; found with VCS_HD_PROBE and keeplod).
            std::bitset<0x8000> taken = ids;
            static std::array<const Cell *, 0x8000> takenBy;
            takenBy.fill(nullptr);
            auto takenElsewhere = [&](uint16_t id, const Cell *c) { return taken.test(id) && takenBy[id] != c; };
            const uint32_t room = (kSynthBytes - 0x40u) / kRecord;
            uint32_t total = (b8 - b0) / kRecord;
            auto isHidden = [&](const Rec &rec) {
                return rec.hide == 1 || (rec.hide < 0 && (rd16(rec.from) & 0x8000u));
            };
            // A detailed sector under another id with the same sphere as one already taken: the same geometry twice (the
            // same gid: 55 / 3193 by Fort Baxter's road, 3143 / 3184 and 3147 / 3185 by the docks) or two versions of one
            // large piece of ground (r >= 20: 2562 / 2527, the airport's apron) - drawn on the same plane they fought over
            // depth (#37, VCS_HD_DUPES). Taken from the first list that names it; small props sharing a sphere with a
            // different gid are kept (two parts of one thing), and multiple records of the same sector id (different
            // buckets, e.g. opaque + translucent glass of Downtown's 914/915) are always kept.
            struct Sphere
            {
                uint16_t id;
                uint16_t gid;
                float r;
            };
            std::unordered_map<uint64_t, Sphere> detailed;
            for (int k = 0; k < 8; ++k)
                for (const Rec &rec : out[k])
                    if (rec.id < kLodIds && !isHidden(rec))
                        detailed.emplace(centreKey(rec.from), Sphere{rec.id, rd16(rec.from + 2u), half(rd16(rec.from + 0xAu))});
            static const bool sameIdDupes = std::getenv("VCS_HD_SAME_ID_DUPES") && *std::getenv("VCS_HD_SAME_ID_DUPES") == '1';
            auto sameSphere = [&](uint32_t r, uint16_t id, uint16_t gid) {
                const auto it = detailed.find(centreKey(r));
                if (it == detailed.end())
                    return false;
                if (!sameIdDupes && it->second.id == id)
                    return false;
                const float rr = half(rd16(r + 0xAu));
                return std::fabs(rr - it->second.r) <= 0.02f * std::max(rr, it->second.r) && (it->second.gid == gid || rr >= 20.0f);
            };
            static const bool keepDupes = std::getenv("VCS_HD_KEEPDUPES") && *std::getenv("VCS_HD_KEEPDUPES") == '1';
            for (const Cell *c : extra)
            {
                if (drawMode() < 2)
                    break;
                const uint32_t list = c->list.at;
                for (int k = 0; k < 8; ++k)
                {
                    const uint32_t from = rd32(list + 8u + k * 4u), to = rd32(list + 0xCu + k * 4u);
                    if (from < list || to < from || to > list + c->list.bytes)
                        continue;
                    for (uint32_t r = from; r < to && total < room; r += kRecord)
                    {
                        const uint16_t id = rd16(r) & 0x7FFFu, gid = rd16(r + 2u);
                        if ((g_oscLog || g_lateLog) && id >= 0x20u && !rd32(r + 0xCu))
                        {
                            if (ids.test(id))
                                g_oscWhy[id] = 1;
                            else if (takenElsewhere(id, c))
                                g_oscWhy[id] = 2;
                            else if (!drawable(c, gid))
                            {
                                g_oscWhy[id] = 3;
                                g_oscEntry[id] = rd32(table + gid * 0xCu);
                            }
                        }
                        const char *skipWhy = id < 0x20u ? "SKIPPED (moving)" : takenElsewhere(id, c) ? "taken already" :
                                              rd32(r + 0xCu) ? "SKIPPED (matrix)" : g_skipExtra.test(id) ? "SKIPPED (skipextra)" :
                                              !drawable(c, gid) ? "SKIPPED (entry)" : nullptr;
                        const bool isCond = !skipWhy && condGids.count(gid) != 0;
                        const bool skipTwin = !skipWhy && drawMode() >= 3 && id >= kLodIds && !isCond && twin(r);
                        const bool skipDupe = !skipWhy && id < kLodIds && !keepDupes && sameSphere(r, id, gid);
                        static const bool showHiddenExtra = std::getenv("VCS_HD_SHOW_HIDDEN_EXTRA") && *std::getenv("VCS_HD_SHOW_HIDDEN_EXTRA") == '1';
                        const int sw = skipWhy ? -1 : switched(id);
                        // Respect the extra cell's own 0x8000 (hidden) flag unless an active switch or keepLod overrides it (#90);
                        // forcing flag 1 -> 0 un-hid Fort Baxter LOD slabs (5889/5890) over detailed streets while cells reloaded.
                        const bool cellHidden = !skipWhy && !showHiddenExtra && (rd16(r) & 0x8000u) != 0 && !keepLod(id);
                        const int hide = sw >= 0 ? sw : (cellHidden ? 1 : 0);
                        if (probing && probeNear(r))
                            std::fprintf(stderr, "[hdprobe]   cell %d,%d id %5u gid %5u at %.0f,%.0f r %.0f mat 0x%08x flag %u -> %s\n", c->x, c->y, id, gid,
                                         half(rd16(r + 4u)), half(rd16(r + 6u)), half(rd16(r + 0xAu)), rd32(r + 0xCu), rd16(r) >> 15,
                                         skipWhy ? skipWhy : skipTwin ? "SKIPPED (twin)" : skipDupe ? "SKIPPED (dupe)" :
                                         sw == 1 ? "added, switched off" : sw == 0 ? "added, switched on" :
                                         cellHidden ? "hidden by cell" :
                                         id >= kLodIds && replaced(id, r, true) ? "coarser, replaced" : "added");
                        if (skipWhy)
                            continue;
                        const float near = std::hypot(half(rd16(r + 4u)) - camX, half(rd16(r + 6u)) - camY); // (its centre)
                        if (id >= kLodIds && drawMode() < 3)
                            continue;
                        // A neighbour's low-detail twin of a building the slot's list has in detail (the same sphere): the
                        // same building again, its coarse triangles over the detailed one - light triangles on walls and
                        // pavements that shift with the camera, the doors cut through (5976 over 2519 at -1217,-1154; 5952
                        // over 2800 at -986,-1153 - the player's reports, 2026-11-17). replaced() keeps twins for the
                        // game's own list, where the game's flags pick the version (Phil's warehouse); from a neighbour's
                        // list the slot's own records already decide which version shows.
                        if (skipTwin)
                        {
                            ++coarser;
                            continue;
                        }
                        if (skipDupe)
                            continue; // (the same detailed sector under another id: above)
                        if (hide == 1)
                        {
                            taken.set(id);
                            takenBy[id] = c;
                            out[k].push_back({id, r, c->cx - scx, c->cy - scy, -zShift, 1});
                            ++total;
                            continue;
                        }
                        const bool glowing = id >= kLodIds && replaced(id, r, true);
                        if (glowing && (!glowNow || isCond))
                        {
                            ++coarser;
                            continue;
                        }
                        taken.set(id);
                        takenBy[id] = c;
                        if (id < kLodIds)
                            detailed.emplace(centreKey(r), Sphere{id, gid, half(rd16(r + 0xAu))});
                        out[k].push_back({id, r, c->cx - scx, c->cy - scy, -zShift, hide});
                        g_oscSource[id] = (uint64_t(uint32_t(c->y)) << 32 | uint32_t(c->x)) + 1u;
                        g_oscDist[id] = near;
                        ++added;
                        ++total;
                        // its fade: in when it was not drawn lately, out while its cell leaves (from where it is now)
                        Fade &f = g_fades[id];
                        if (glowing)
                        {
                            f = {t, kGlow};
                            fading.set(id);
                            continue;
                        }
                        const double a = opacity(id, t);
                        if (near < kFadeFrom)
                            f = {}; // (not on the horizon: as it is)
                        else if (c->leaving != 0.0)
                        {
                            if (f.kind != kFadeOut)
                                f = {t - (1.0 - a) * kFadeSeconds, kFadeOut};
                        }
                        else if (f.kind == kFadeOut)
                            f = {t - a * kFadeSeconds, kFadeIn};
                        else if (f.kind == kNoFade && t - g_drawnAt[id] > kRecentlyDrawn)
                            f = {t, kFadeIn};
                        fading.set(id);
                    }
                }
            }
            g_stats.coarser = coarser;
            // VCS_HD_DUPES=1 (every 10 s): detailed sectors drawn twice under two ids - the same sphere (centre halves equal,
            // radius within 2 %) in two lists; drawn on the same plane they fight over depth (the player's flickering
            // pavement, 2026-11-17)
            static const bool dupeLog = std::getenv("VCS_HD_DUPES") != nullptr;
            static double dupeAt = 0.0;
            if (dupeLog && &b == &g_built[0] && t - dupeAt > 10.0)
            {
                dupeAt = t;
                struct Seen
                {
                    uint32_t from;
                    bool own;
                };
                std::unordered_map<uint64_t, Seen> byCentre; // centre -> first drawn record
                uint32_t dupes = 0, ownDupes = 0, extraDupes = 0, drawn = 0;
                for (int k = 0; k < 8; ++k)
                    for (const Rec &rec : out[k])
                    {
                        if (rec.id >= kLodIds || isHidden(rec))
                            continue;
                        ++drawn;
                        const bool own = rec.hide < 0;
                        const auto [it, fresh] = byCentre.emplace(centreKey(rec.from), Seen{rec.from, own});
                        if (fresh || (rd16(it->second.from) & 0x7FFFu) == rec.id)
                            continue;
                        const float ra = half(rd16(it->second.from + 0xAu)), rb = half(rd16(rec.from + 0xAu));
                        if (std::fabs(ra - rb) > 0.02f * std::max(ra, rb))
                            continue;
                        const bool bothOwn = it->second.own && own;
                        if (bothOwn)
                            ++ownDupes;
                        else
                            ++extraDupes;
                        if (dupes++ < 20u)
                            std::fprintf(stderr, "[hddupe] %u (gid %u) and %u (gid %u) at %.0f,%.0f,%.0f r %.1f / %.1f (%s)\n",
                                         rd16(it->second.from) & 0x7FFFu, rd16(it->second.from + 2u), rec.id, rd16(rec.from + 2u),
                                         half(rd16(rec.from + 4u)), half(rd16(rec.from + 6u)), half(rd16(rec.from + 8u)), ra, rb,
                                         bothOwn ? "game list" : it->second.own ? "game+extra" : "extra");
                    }
                std::fprintf(stderr, "[hddupe] %u detailed sectors drawn, %u twice under two ids (game: %u, extra: %u)\n",
                             drawn, dupes, ownDupes, extraDupes);
            }
            // VCS_HD_TWINS=1 (once a minute): of the low-detail sectors left out as replaced, how many have a detailed
            // twin (a record of id < kLodIds at the very same centre and radius - the half floats equal) in the lists
            static double twinAt = 0.0;
            if (twinLog && &b == &g_built[0] && t - twinAt > 60.0)
            {
                twinAt = t;
                std::unordered_set<uint64_t> details;
                auto key = [&](uint32_t r) { return uint64_t(rd16(r + 4u)) << 32 | uint64_t(rd16(r + 6u)) << 16 | rd16(r + 0xAu); };
                for (uint32_t r = b0; r < b8; r += kRecord)
                    if ((rd16(r) & 0x7FFFu) < kLodIds)
                        details.insert(key(r));
                for (const Cell *c : extra)
                {
                    const uint32_t from = rd32(c->list.at + 8u), to = rd32(c->list.at + 0x28u);
                    for (uint32_t r = from; r >= c->list.at && r < to && to <= c->list.at + c->list.bytes; r += kRecord)
                        if ((rd16(r) & 0x7FFFu) < kLodIds)
                            details.insert(key(r));
                }
                uint32_t twins = 0, alone = 0, logged = 0;
                for (int k = 0; k < 8; ++k)
                    for (const Rec &rec : out[k])
                        if (rec.id >= kLodIds && (rec.hide == 1 || replacedNow.test(rec.id)))
                        {
                            if (details.count(key(rec.from)))
                                ++twins;
                            else
                            {
                                ++alone;
                                if (logged++ < 30u)
                                    std::fprintf(stderr, "[hdtwin] lod %u at %.0f,%.0f r %.0f: no twin\n", rec.id, half(rd16(rec.from + 4u)),
                                                 half(rd16(rec.from + 6u)), half(rd16(rec.from + 0xAu)));
                            }
                        }
                std::fprintf(stderr, "[hdtwin] replaced low-detail sectors: %u with a detailed twin, %u without; kept as another version: %u\n",
                             twins, alone, twinKept);
                for (const uint32_t r : twinKeptAt)
                {
                    uint32_t detail = 0;
                    for (uint32_t q = b0; q < b8 && !detail; q += kRecord)
                    {
                        const uint16_t qid = rd16(q) & 0x7FFFu;
                        if (qid >= 0x20u && qid < kLodIds && centreKey(q) == centreKey(r) &&
                            std::fabs(half(rd16(q + 0xAu)) - half(rd16(r + 0xAu))) <= 0.02f * half(rd16(q + 0xAu)))
                            detail = q;
                    }
                    std::fprintf(stderr, "[hdtwin]   kept %u (flag %u) gid %u at %.0f,%.0f r %.2f; its detailed twin %u (flag %u) gid %u r %.2f\n",
                                 rd16(r) & 0x7FFFu, rd16(r) >> 15, rd16(r + 2u), half(rd16(r + 4u)), half(rd16(r + 6u)),
                                 half(rd16(r + 0xAu)), detail ? rd16(detail) & 0x7FFFu : 0u, detail ? rd16(detail) >> 15 : 0u,
                                 detail ? rd16(detail + 2u) : 0u, detail ? half(rd16(detail + 0xAu)) : 0.0f);
                }
            }

            // write it: header (the game's, the buckets ours), records by bucket sorted by id (FUN_0023E748's merge)
            const uint32_t at = b.buffers[b.next];
            b.next = (b.next + 1) % kSynthBuffers;
            std::memcpy(g_ram + (at & PS2_RAM_MASK), g_ram + (original & PS2_RAM_MASK), 0x34u);
            uint32_t cursor = at + 0x40u;
            for (int k = 0; k < 8; ++k)
            {
                wr32(at + 8u + k * 4u, cursor);
                std::stable_sort(out[k].begin(), out[k].end(), [](const Rec &a, const Rec &c) { return a.id < c.id; });
                for (const Rec &rec : out[k])
                {
                    std::memcpy(g_ram + (cursor & PS2_RAM_MASK), g_ram + (rec.from & PS2_RAM_MASK), kRecord);
                    if (rec.dx != 0.0f || rec.dy != 0.0f || rec.dz != 0.0f)
                    {
                        wrf(cursor + 0x40u, rdf(cursor + 0x40u) + rec.dx);
                        wrf(cursor + 0x44u, rdf(cursor + 0x44u) + rec.dy);
                        wrf(cursor + 0x48u, rdf(cursor + 0x48u) + rec.dz);
                    }
                    if (rec.hide >= 0)
                        wr16(cursor, uint16_t((rd16(cursor) & 0x7FFFu) | (rec.hide ? 0x8000u : 0u)));
                    cursor += kRecord;
                }
            }
            wr32(at + 0x28u, cursor);
            for (int k = 0; k < 8; ++k)
                for (const Rec &rec : out[k])
                    if (rec.hide != 1)
                        g_drawnAt[rec.id] = t;
            if (g_oscLog && &b == &g_built[0])
            {
                std::array<uint8_t, 0x8000> now{};
                for (int k = 0; k < 8; ++k)
                    for (const Rec &rec : out[k])
                        now[rec.id] = rec.hide == 1 || (rec.hide < 0 && (rd16(rec.from) & 0x8000u)) ? 2 : 1;
                for (uint32_t id = 0; id < 0x8000u; ++id)
                {
                    if (now[id] == g_oscState[id])
                        continue;
                    if (now[id] == 0 && g_oscState[id] == 1)
                    {
                        g_oscGoneWhy[id] = g_oscWhy[id];
                        g_oscGoneEntry[id] = g_oscEntry[id];
                        g_oscGoneSlot[id] = uint64_t(uint32_t(sy)) << 32 | uint32_t(sx);
                    }
                    if (now[id] != 1 && g_oscState[id] != 1)
                    {
                        g_oscState[id] = now[id]; // (hidden <-> absent: not drawn either way)
                        continue;
                    }
                    if (t - g_oscSince[id] > 10.0)
                    {
                        g_oscSince[id] = t;
                        g_oscFlips[id] = 0;
                    }
                    if (++g_oscFlips[id] == 4 && g_oscLogged < 400u)
                    {
                        ++g_oscLogged;
                        const uint64_t src = g_oscSource[id];
                        std::fprintf(stderr, "[hdworld-osc] frame %llu: sector %u (%s) %u -> %u, 4 changes in %.1f s; in the game's list %d, "
                                     "low detail replaced since %.1f s, fade %u, last added from cell %d,%d; slot cell %d,%d; left out: %u entry 0x%08x; last gone: %u entry 0x%08x slot %d,%d; %.0f m away\n",
                                     (unsigned long long)g_frame, id, id >= kLodIds ? "low detail" : "detail", g_oscState[id], now[id],
                                     t - g_oscSince[id], int(ids.test(id)), g_replacedSince[id] ? t - g_replacedSince[id] : -1.0,
                                     g_fades[id].kind, src ? int(uint32_t(src - 1u)) : -1, src ? int((src - 1u) >> 32) : -1, sx, sy,
                                     g_oscWhy[id], g_oscEntry[id], g_oscGoneWhy[id], g_oscGoneEntry[id],
                                     int(uint32_t(g_oscGoneSlot[id])), int(g_oscGoneSlot[id] >> 32), g_oscDist[id]);
                    }
                    g_oscState[id] = now[id];
                }
            }
            if (g_lateLog && &b == &g_built[0])
            {
                if (std::hypot(camX - g_lateCamX, camY - g_lateCamY) > 30.0f)
                    g_lateQuietUntil = t + 8.0;
                g_lateCamX = camX;
                g_lateCamY = camY;
                std::array<uint8_t, 0x8000> now{};
                std::array<uint32_t, 0x8000> from{};
                for (int k = 0; k < 8; ++k)
                    for (const Rec &rec : out[k])
                    {
                        now[rec.id] = rec.hide == 1 || (rec.hide < 0 && (rd16(rec.from) & 0x8000u)) ? 2 : 1;
                        from[rec.id] = rec.from;
                    }
                for (uint32_t id = 0x20u; id < kLodIds; ++id)
                {
                    if (now[id] == 1 && g_lateState[id] != 1 && t > g_lateQuietUntil && g_lateLogged < 2000u)
                    {
                        const float x = half(rd16(from[id] + 4u)), y = half(rd16(from[id] + 6u)), radius = half(rd16(from[id] + 0xAu));
                        const float d = std::hypot(x - camX, y - camY);
                        if (d - radius < 150.0f)
                        {
                            ++g_lateLogged;
                            const uint64_t src = g_oscSource[id];
                            std::fprintf(stderr, "[hdworld-late] frame %llu: sector %u at %.0f,%.0f r %.0f, %.0f m from the camera (%.0f,%.0f); "
                                         "was %u; in the game's list %d; added from cell %d,%d; slot cell %d,%d; left out before: %u entry 0x%08x; last gone: %u\n",
                                         (unsigned long long)g_frame, id, x, y, radius, d, camX, camY, g_lateState[id], int(ids.test(id)),
                                         src ? int(uint32_t(src - 1u)) : -1, src ? int((src - 1u) >> 32) : -1, sx, sy, g_lateWhy[id],
                                         g_lateEntry[id], g_oscGoneWhy[id]);
                        }
                    }
                    if (now[id] != 1)
                    {
                        g_lateWhy[id] = g_oscWhy[id];
                        g_lateEntry[id] = g_oscEntry[id];
                    }
                    g_lateState[id] = now[id];
                }
            }
            for (uint32_t id = 0; &b == &g_built[0] && id < 0x8000u; ++id) // (the current slot's list decides)
            {
                if (!fading.test(id) || (g_fades[id].kind == kFadeIn && t - g_fades[id].start >= kFadeSeconds))
                    g_fades[id] = {};
                if (!replacedNow.test(id))
                    g_replacedSince[id] = 0.0;
            }
            g_stats.added = added;
            g_stats.hiddenLod = hiddenLod;
            if (&b == &g_built[0])
                g_stats.lodHeld = lodHeld;
            g_stats.ownRecords = (b8 - b0) / kRecord;
            ++g_stats.builds;
            return at;
        }

        bool levelUsable()
        {
            const uint32_t level = rd32(kLevelPtr);
            if (!valid(level, 0x600u))
                return false;
            const uint32_t info = rd32(level + 0x1Cu), loaded = rd32(level + 0x18u);
            if (level != g_level || info != g_info || loaded != g_levelLoaded)
            {
                if (g_level)
                    dropAll(false); // another level's data: the table is not what we entered into
                if (sweepBoundsGuard())
                    g_maxGid = 0;
                g_level = level;
                g_info = info;
                g_levelLoaded = loaded;
                g_imageBase = 0;
            }
            if (loaded != rd32(kLevelId))
                return false; // the other island's data is about to be read
            const uint32_t count = sweepBoundsGuard() && valid(info, 0x130u) ? rd32(info + 0x12Cu) : 0x1000u;
            if (!valid(info, 0x300u) || count == 0u || count > kMaxGid || !valid(rd32(info), count * 0xCu))
                return false;
            const uint32_t handle = rd32(level + 0x278u);
            if (handle >= 64u)
                return false;
            g_imageBase = uint64_t(rd32(kFileTable + handle * 0x14u + 4u)) * vcs::IsoImage::kSectorSize;
            return g_imageBase != 0;
        }

        std::array<uint32_t, 40> g_lastSwitches{};

        // Unload cached extra cells whose conditional pieces no longer match level + 0x418..+0x4B8 (or hour window).
        void syncCondCells(bool checkHour)
        {
            std::array<uint32_t, 40> curSwitches{};
            std::memcpy(curSwitches.data(), g_ram + ((g_level + 0x418u) & PS2_RAM_MASK), sizeof(curSwitches));
            const bool switchesChanged = curSwitches != g_lastSwitches;
            if (switchesChanged)
                g_lastSwitches = curSwitches;
            if ((!switchesChanged && !checkHour) || g_cells.empty())
                return;
            bool unloaded = false;
            for (auto it = g_cells.begin(); it != g_cells.end();)
            {
                Cell &c = *it->second;
                if (condMask(c.list.at, c.list.bytes) != c.condMask)
                {
                    forget(*it->second);
                    it = g_cells.erase(it);
                    ++g_stats.unloads;
                    ++g_version;
                    g_reenter = true;
                    unloaded = true;
                }
                else
                    ++it;
            }
            if (unloaded)
                sweepPackets();
        }

        void drawDiffFrame();

        // every frame, before the game's chooser: the extra cells around the camera
        void update()
        {
            ++g_frame;
            g_stats.fading = g_fadeDraws;
            g_fadeDraws = 0;
            drawDiffFrame();
            if (!g_arenaReady)
            {
                g_arena.reset();
                for (Built &b : g_built)
                    for (uint32_t &buf : b.buffers)
                        buf = g_arena.alloc(kSynthBytes);
                g_arenaReady = true;
            }
            g_arena.settle(g_frame);
            const int radius = activeRadius();
            if (!levelUsable())
                return;
            const uint32_t current = rd32(g_level + 0x248u);
            if (radius == 0)
            {
                if (!g_cells.empty())
                    dropAll(true);
                return;
            }
            if (g_hold)
            {
                --g_hold;
                return;
            }
            // nothing new while a cell is forced (level + 0x260: interiors, cutscenes) or the current cell is not in yet:
            // the cells stay (dropping them there made the world fall back to the game's and come back one cell a frame)
            if (rd32(g_level + 0x260u) != 0 || !valid(current, 0x40u) || rd32(current + 0x18u) == 0)
                return;
            const float camX = rdf(kCameraPos), camY = rdf(kCameraPos + 4u);
            if (!std::isfinite(camX) || !std::isfinite(camY))
                return;
            const float reach = kReach[radius];
            // entries the game left stale (or emptied) since: ours again - every change of its slots, and once a second
            if (g_reenter || slotState() != g_gameState || g_frame % 60u == 0u)
                reenterAll();
            // too far now: dropped (and once a second for clock windows, or right away when any switch at level + 0x418 changes,
            // a cell whose conditional pieces switched - read again)
            const double t = seconds();
            for (auto it = g_cells.begin(); it != g_cells.end();)
            {
                Cell &c = *it->second;
                const bool far = std::hypot(c.cx - camX, c.cy - camY) > reach + kKeepMargin;
                if (!far && c.leaving != 0.0)
                {
                    c.leaving = 0.0; // back in reach while fading out
                    ++g_version;
                }
                if (far && c.leaving == 0.0 && kFadeSeconds > 0.0)
                {
                    c.leaving = t;
                    ++g_version;
                }
                if (far && t - c.leaving >= kFadeSeconds)
                {
                    forget(*it->second);
                    it = g_cells.erase(it);
                    ++g_stats.unloads;
                    ++g_version;
                    g_reenter = true;
                }
                else
                    ++it;
            }
            syncCondCells(g_frame % 60u == 30u);
            sweepPackets();
            // the nearest wanted one not in yet (one a frame: ~0.2-0.7 MB copied from the mapped disc image)
            const int cy0 = int((camY + 2000.0f) * 0.009237875f);
            const int cx0 = int((camX + 2400.0f) * 0.008f + float(cy0 & 1) * 0.5f);
            const int span = int(reach / 100.0f) + 2;
            float best = 1e9f;
            int bx = 0, by = 0;
            for (int y = cy0 - span; y <= cy0 + span; ++y)
                for (int x = cx0 - span; x <= cx0 + span; ++x)
                {
                    if (x < 0 || y < 0 || y >= 0x24)
                        continue;
                    if (x == int(rd32(current + 8u)) && y == int(rd32(current + 0xCu)))
                        continue;
                    const uint64_t k = key(x, y);
                    if (g_cells.count(k) || g_empty.count(k))
                        continue;
                    if (const auto r = g_retry.find(k); r != g_retry.end() && g_frame < r->second)
                        continue;
                    float cx, cy;
                    centre(x, y, cx, cy);
                    const float d = std::hypot(cx - camX, cy - camY);
                    if (d <= reach && d < best)
                        best = d, bx = x, by = y;
                }
            // (a full arena waits for frees: the largest pieces are ~0.9 MB)
            if (best < 1e9f && g_arena.largest() >= 0x180000u)
            {
                const uint32_t entry = cellEntry(bx, by);
                if (!entry || rd32(entry) != kDlrw || rd32(entry + 8u) == 0)
                    g_empty[key(bx, by)] = true;
                else if (!load(bx, by))
                {
                    // tried again in ~5 s (marking it empty for good left a hole in the detailed city, 2026-11-11)
                    g_retry[key(bx, by)] = g_frame + 300u;
                    if (++g_stats.failures <= 50u)
                        std::fprintf(stderr, "[hdworld] cell %d,%d not read (arena %u KB used, largest free %u KB): again later; entry 0x%08x: "
                                     "%08x %08x %08x %08x %08x %08x %08x %08x\n", bx, by, g_arena.used / 1024u, g_arena.largest() / 1024u,
                                     entry, rd32(entry), rd32(entry + 4u), rd32(entry + 8u), rd32(entry + 0xCu), rd32(entry + 0x10u),
                                     rd32(entry + 0x14u), rd32(entry + 0x18u), rd32(entry + 0x1Cu));
                }
            }
        }

        // at the world draw: our lists in the current slot (and the previous one while they cross-fade)
        void install()
        {
            static const bool noDraw = std::getenv("VCS_HD_NODRAW") && *std::getenv("VCS_HD_NODRAW") == '1'; // bisecting
            if (g_cells.empty() || noDraw)
                return;
            // the frames drawn with the game's own list only (the extra detail gone for them), by why
            int why = -1;
            if (!valid(g_level, 0x600u) || rd32(kLevelPtr) != g_level)
                why = 0;
            else if (rd32(g_level + 0x260u) != 0)
                why = 1;
            else if (!valid(rd32(g_level + 0x248u), 0x40u) || rd32(rd32(g_level + 0x248u) + 0x18u) == 0)
                why = 2;
            else if (rd32(g_level + 0x18u) != g_levelLoaded || g_levelLoaded != rd32(kLevelId) || g_hold)
                why = 3;
            if (why >= 0)
            {
                ++g_stats.fallback[why];
                return;
            }
            // Sync conditional switches toggled during scripts this frame, and re-enter if the game's slots changed.
            syncCondCells(false);
            if (g_reenter || slotState() != g_gameState)
                reenterAll();
            if (g_cells.empty())
                return;
            const uint32_t current = rd32(g_level + 0x248u), previous = rd32(g_level + 0x250u);
            const bool fading = int32_t(rd32(g_level + 0x264u)) >= 1 && valid(previous, 0x40u) && int32_t(rd32(previous + 8u)) >= 1;
            const std::pair<uint32_t, uint32_t> slots[2] = {{current, rd32(g_level + 0x24Cu)},
                                                            {fading ? previous : 0u, rd32(g_level + 0x254u)}};
            for (int i = 0; i < 2; ++i)
            {
                const uint32_t slot = slots[i].first;
                if (!valid(slot, 0x40u) || rd32(slot + 0x1Cu) == 0)
                    continue;
                const uint32_t piece = rd32(slot + 0x20u);
                bool mine = false;
                for (const Installed &in : g_installed)
                    mine |= in.slot == slot && in.built == piece;
                if (mine || !valid(piece, 0x34u))
                    continue;
                Built &b = g_built[i];
                const uint32_t zBits = rd32(slot + 0x14u);
                const uint64_t slots = slotState();
                if (!(b.at && b.slot == slot && b.original == piece && b.cellX == rd32(slot + 8u) && b.cellY == rd32(slot + 0xCu) &&
                      b.zBits == zBits && b.version == g_version && b.epoch == g_epoch && b.slots == slots && g_frame < b.frame + 30u))
                {
                    b.at = build(b, slot, piece);
                    b.slot = slot;
                    b.original = piece;
                    b.cellX = rd32(slot + 8u);
                    b.cellY = rd32(slot + 0xCu);
                    b.zBits = zBits;
                    b.version = g_version;
                    b.epoch = g_epoch;
                    b.slots = slots;
                    b.frame = g_frame;
                }
                if (!b.at)
                {
                    ++g_stats.fallback[4];
                    continue;
                }
                wr32(slot + 0x20u, b.at);
                g_installed.push_back({slot, piece, b.at, zBits});
                ++g_stats.installs;
            }
        }

        // ---- hooks: the work before the original (DECISIONS.md, hooks on recompiled functions) ----
        // FUN_00476770: bytes used in the frame's packet buffer (actual bytes across both ends)
        uint32_t bufferUsed()
        {
            return vcs::memory::packetUsedRaw(g_ram, kPacketBuffer);
        }

        // counts only (FUN_00240ED8 returns at once when fewer than 0x12C00 bytes are free)
        bool fromBuiltList(uint32_t record)
        {
            for (const Built &b : g_built)
                for (const uint32_t at : b.buffers)
                    if (at && record >= at && record < at + kSynthBytes)
                        return true;
            return false;
        }

        // A gid whose entry must be checked: one a slot of the game or one of ours streams (the resident ones are the
        // level's own, set at its load)
        bool entryOk(uint32_t gid, uint32_t now)
        {
            if (!now)
                return true; // nothing drawn from it
            if (flatMapEnabled() && gid < kFlatGids)
            {
                if (!g_registeredFlat[gid] && g_gameCopyCount[gid] == 0u && !inSlotBuffers(now) && !inArena(now))
                    return now >= 0x00100000u && now < PS2_GUEST_RAM_SIZE;
                return good(gid, now);
            }
            if (!g_registered.count(gid) && !g_game.count(gid) && !inSlotBuffers(now) && !inArena(now))
                return now >= 0x00100000u && now < PS2_GUEST_RAM_SIZE;
            return good(gid, now);
        }

        uint64_t g_refused = 0;

        // at the draw, for a record of a built list: its geometry and every mesh's texture entry still good - whatever
        // changed since the list was built, nothing stale goes to the GS (FUN_002409C8's mesh walk: count at +0, the
        // meshes 0x18 each from +4, the texture gid at mesh + 4)
        // where a pointer is: one of our live pieces, our memory not in a live piece (freed), the game's slot buffers
        const char *whereIs(uint32_t p)
        {
            if (p < vcs::memory::kHdWorldBase || p >= vcs::memory::kHdWorldBase + vcs::memory::kHdWorldSize)
                return p >= 0x00CB7A80u && p < 0x0112A660u ? "game slot buffers" : "elsewhere";
            for (const auto &[k, c] : g_cells)
            {
                if (p >= c->list.at && p < c->list.at + c->list.bytes)
                    return "our cell piece";
                for (const Piece &q : c->conditional)
                    if (p >= q.at && p < q.at + q.bytes)
                        return "our conditional piece";
            }
            for (const auto &[k, a] : g_areas)
                if (p >= a.piece.at && p < a.piece.at + a.piece.bytes)
                    return "our area piece";
            return "OUR FREED MEMORY";
        }

        bool drawableNow(uint32_t record, int8_t knownOurs = -1)
        {
            const uint32_t table = rd32(g_info);
            const uint32_t rawWord = rd32(record);
            const uint32_t gid = rawWord >> 16;
            if (gid == 0 || gid >= kMaxGid)
                return true;
            const uint32_t geometry = rd32(table + gid * 0xCu);
            const char *why = nullptr;
            uint32_t bad = gid, value = geometry;
            if (!entryOk(gid, geometry))
                why = "geometry";
            else if (geometry)
            {
                const uint32_t meshes = rd16(geometry);
                if (!valid(geometry, 4u + meshes * 0x18u) || meshes > 512u)
                    why = "mesh table";
                for (uint32_t i = 0; !why && i < meshes; ++i)
                {
                    const uint32_t tex = rd16(geometry + 4u + i * 0x18u + 4u);
                    if (tex == 0xFFFFu || tex >= kMaxGid)
                        continue;
                    const uint32_t raster = rd32(table + tex * 0xCu);
                    if (!entryOk(tex, raster))
                        why = "texture", bad = tex, value = raster;
                }
            }
            if (!why)
                return true;
            const bool ours = knownOurs >= 0 ? (knownOurs != 0) : fromBuiltList(record);
            if (g_refused++ < 60)
                std::fprintf(stderr, "[hdworld] %s record %u (gid %u) bad: %s gid %u entry 0x%08x (%s) packet 0x%08x owner 0x%08x "
                             "(ours 0x%08x, game 0x%08x)\n",
                             ours ? "built-list" : "GAME-list", rawWord & 0x7FFFu, gid, why, bad, value, whereIs(value),
                             rd32(table + bad * 0xCu + 4u), rd32(table + bad * 0xCu + 8u),
                             g_registered.count(bad) ? g_registered[bad] : 0u, g_game.count(bad) ? g_game[bad] : 0u);
            return !ours; // ours not drawn; the game's own drawn as it would be (logged: is it ours that broke it?)
        }

        // VCS_HD_PKTDEBUG: the packets a sector's cached packet CALLs, checked before it is drawn (a DMA tag's bits 16-27
        // are zero; a freed block's first words are the heap's links)
        void checkCalls(uint32_t record)
        {
            const uint32_t gid = rd16(record + 2u);
            if (!valid(g_info, 4u) || gid == 0 || gid >= kMaxGid)
                return;
            const uint32_t e = rd32(g_info) + gid * 0xCu, packet = valid(e, 0xCu) ? rd32(e + 4u) : 0u;
            uint32_t p = packet;
            for (int n = 0; packet && n < 1024 && valid(p, 16u); ++n)
            {
                const uint32_t w0 = rd32(p), id = (w0 >> 28) & 7u, qwc = w0 & 0xFFFFu, addr = rd32(p + 4u) & 0x7FFFFFFFu;
                if (id == 5u)
                {
                    const uint32_t t = valid(addr, 16u) ? rd32(addr) : 0xFFFFFFFFu;
                    static std::unordered_map<uint32_t, uint64_t> told;
                    if ((t & 0x0FFF0000u) != 0u && g_pktLogged < 300 && !told.count(addr))
                    {
                        told[addr] = g_frame;
                        ++g_pktLogged;
                        History h;
                        {
                            std::lock_guard<std::mutex> lock(g_pendingMutex);
                            if (const auto it = g_history.find(addr); it != g_history.end())
                                h = it->second;
                        }
                        const auto mine = g_registered.find(gid);
                        std::fprintf(stderr, "[hdworld-pkt] frame %llu: gid %u (record id %u, owner 0x%08x, ours %d) packet 0x%08x CALLs 0x%08x = %08x %08x: "
                                     "last put on the ring by 0x%08x frame %llu (held by gid %u), freed frame %llu\n",
                                     (unsigned long long)g_frame, gid, rd16(record) & 0x7FFFu, rd32(e + 8u), mine != g_registered.end() ? 1 : 0, packet, addr, t,
                                     rd32(addr + 4u), h.by, (unsigned long long)h.pushed, h.gid, (unsigned long long)h.freed);
                    }
                }
                if (id == 1u)
                    p += 16u + qwc * 16u;
                else if (id == 0u || id == 6u || id == 7u || id == 2u)
                    return;
                else
                    p += 16u;
            }
        }

        // the bucket (0-7) of a record of a built list, -1 for any other
        int bucketOf(uint32_t record)
        {
            for (const Built &b : g_built)
                for (const uint32_t at : b.buffers)
                    if (at && record >= at && record < at + kSynthBytes)
                        for (int k = 0; k < 8; ++k)
                            if (record >= rd32(at + 8u + k * 4u) && record < rd32(at + 0xCu + k * 4u))
                                return k;
            return -1;
        }

        // VCS_HD_DRAWCHECK=1: every sector drawn, its cached packet and the packets it CALLs (its textures') walked: a REF
        // into a slot buffer the game is reading into (level + 0x258 / 0x25C), or a CALL into something that is not a
        // packet, is logged once per gid and target ([hdworld-draw]) - textures read from memory being overwritten
        const bool g_drawCheck = std::getenv("VCS_HD_DRAWCHECK") != nullptr;
        // VCS_HD_DRAWDIFF=1: the sector ids drawn each frame (FUN_00240ED8 from every caller, and the translucent list's
        // appends); one drawn the frame before and the frame after but not in between is logged ([hdworld-drop])
        std::array<std::bitset<0x8000>, 3> g_drawnIds{}; // [0] this frame, [1] the last, [2] the one before
        std::array<uint32_t, 0x8000> g_lastRecord{};

        void noteDrawn(uint32_t record, const char *how)
        {
            const uint16_t id = rd16(record) & 0x7FFFu;
            (void)how;
            g_drawnIds[0].set(id);
            g_lastRecord[id] = record;
        }

        void drawDiffFrame()
        {
            if (!g_drawDiff)
                return;
            // [1] dropped: in [2] and [0], not in [1]
            const std::bitset<0x8000> dropped = g_drawnIds[2] & g_drawnIds[0] & ~g_drawnIds[1];
            if (dropped.any() && g_dropLogged < 200000u)
            {
                ++g_dropLogged;
                std::string ids;
                for (uint32_t id = 0; id < 0x8000u && ids.size() < 400u; ++id)
                    if (dropped.test(id))
                        ids += " " + std::to_string(id) + "(" + std::to_string(rd16(g_lastRecord[id] + 2u)) + (g_fades[id].kind ? ",fade" : "") + ")";
                std::fprintf(stderr, "[hdworld-drop] frame %llu: %zu sectors missing for one frame:%s\n", (unsigned long long)g_frame, dropped.count(), ids.c_str());
            }
            g_drawnIds[2] = g_drawnIds[1];
            g_drawnIds[1] = g_drawnIds[0];
            g_drawnIds[0].reset();
        }
        uint64_t g_drawCheckLogged = 0;

        void drawCheck(uint32_t record, uint32_t ra)
        {
            const uint32_t gid = rd16(record + 2u);
            if (!valid(g_info, 4u) || !valid(g_level, 0x600u) || gid == 0 || gid >= kMaxGid || g_drawCheckLogged > 400u)
                return;
            // the buffers being read into
            uint32_t loading[2][2] = {};
            const uint32_t ls = rd32(g_level + 0x258u), la = rd32(g_level + 0x25Cu);
            if (valid(ls, 0x14u) && rd32(ls + 0x10u))
                loading[0][0] = rd32(ls + 0x10u), loading[0][1] = bufferEnd(rd32(ls + 0x10u));
            if (valid(la, 0x14u) && rd32(la + 0x10u))
                loading[1][0] = rd32(la + 0x10u), loading[1][1] = bufferEnd(rd32(la + 0x10u));
            auto inLoading = [&](uint32_t a) {
                for (const auto &b : loading)
                    if (b[0] && a >= b[0] && a < b[1])
                        return true;
                return false;
            };
            static std::set<uint64_t> told;
            auto walk = [&](uint32_t packet, uint32_t depth, auto &&self) -> void {
                uint32_t p = packet;
                for (int n = 0; n < 2048 && valid(p, 16u); ++n)
                {
                    const uint32_t w0 = rd32(p), id = (w0 >> 28) & 7u, qwc = w0 & 0xFFFFu, addr = rd32(p + 4u) & 0x7FFFFFFFu;
                    const char *why = nullptr;
                    if (w0 & 0x0FFF0000u)
                        why = "not a DMA tag";
                    else if ((id == 0u || id == 3u || id == 4u) && inLoading(addr))
                        why = "REF into the slot buffer being read";
                    if (why)
                    {
                        if (told.insert(uint64_t(gid) << 32 | p).second)
                        {
                            ++g_drawCheckLogged;
                            const auto mine = g_registered.find(gid);
                            std::fprintf(stderr, "[hdworld-draw] frame %llu: record id %u gid %u (entry 0x%08x %s, ra 0x%08x) packet 0x%08x depth %u: "
                                         "tag@0x%08x %08x %08x - %s; loading cell 0x%08x..0x%08x area 0x%08x..0x%08x\n",
                                         (unsigned long long)g_frame, rd16(record) & 0x7FFFu, gid, rd32(rd32(g_info) + gid * 0xCu),
                                         mine != g_registered.end() ? "ours" : "the game's", ra, packet, depth, p, w0, rd32(p + 4u), why,
                                         loading[0][0], loading[0][1], loading[1][0], loading[1][1]);
                        }
                        return;
                    }
                    if (id == 5u && depth < 2u)
                        self(addr, depth + 1u, self);
                    if (id == 1u || id == 5u)
                        p += 16u + qwc * 16u;
                    else if (id == 0u || id == 2u || id == 6u || id == 7u)
                        return;
                    else
                        p += 16u;
                }
            };
            if (const uint32_t packet = rd32(rd32(g_info) + gid * 0xCu + 4u))
                walk(packet, 0u, walk);
        }

        PS2_GUEST_CC void sectorHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_ram = rdram;
            const uint32_t record = getRegU32(ctx, 5);
            const uint32_t ra = getRegU32(ctx, 31);
            const bool validRec = valid(record, kRecord);
            if (validRec)
            {
                if (g_pktDebug)
                    checkCalls(record);
                if (g_drawCheck)
                    drawCheck(record, ra);
                if (g_drawDiff)
                    noteDrawn(record, "draw");
            }
            const uint32_t used = bufferUsed();
            ++g_sectorCalls;
            const uint32_t half = vcs::memory::packetHalfBytes(kPacketBuffer);
            const uint32_t space = used < half ? (half - used) : 0u;
            if (space < 0x12C00u)
                ++g_sectorSkips;
            if (used > g_bufferPeak)
                g_bufferPeak = used;
            // (not while a cell is forced - interiors, cutscenes: nothing of ours is installed, and the forced slot's copies
            // are not among the ones gatherGame knows - every record of the shop's list was reported in shakedown.py)
            if (!g_cells.empty() && validRec)
            {
                const int8_t knownOurs = rd32(g_level + 0x260u) == 0 ? int8_t(-1) : (fromBuiltList(record) ? int8_t(1) : int8_t(0));
                if (knownOurs != 0 && !drawableNow(record, knownOurs))
                {
                    ctx->pc = ra; // not drawn (FUN_00240ED8 returns nothing)
                    return;
                }
            }
            const uint16_t sectorId = validRec ? (rd16(record) & 0x7FFFu) : 0u;
            const uint8_t fadeKind = validRec ? g_fades[sectorId].kind : uint8_t(kNoFade);
            if (g_glow && validRec && fadeKind == kGlow)
            {
                // (VCS_HD_GLOW: where the glowing low-detail sectors are drawn from, every ~5 s)
                static std::map<uint64_t, uint32_t> seen;
                static auto at = std::chrono::steady_clock::now();
                const int bkt = bucketOf(record) & 0xFF;
                ++seen[uint64_t(ra) << 8 | uint32_t(bkt)];
                static const int watch = std::getenv("VCS_HD_GLOWID") ? std::atoi(std::getenv("VCS_HD_GLOWID")) : -1;
                if (int(sectorId) == watch)
                    ++seen[uint64_t(0xFF0000u | (ra & 0xFFFFu)) << 8 | uint32_t(bkt)];
                if (std::chrono::steady_clock::now() - at > std::chrono::seconds(5))
                {
                    at = std::chrono::steady_clock::now();
                    std::fprintf(stderr, "[hdglow]");
                    for (const auto &[k, c] : seen)
                        std::fprintf(stderr, " ra 0x%06llx bucket %d x%u", (unsigned long long)(k >> 8), int(int8_t(k & 0xFF)), c);
                    std::fprintf(stderr, "\n");
                    seen.clear();
                }
            }
            // a fading sector of ours, outside the game's own cross-fade: into the translucent list with its alpha
            // (drawn there, sorted far to near, through this function again from another caller)
            if (kFadeSeconds > 0.0 && validRec && fadeKind != kNoFade &&
                (ra == kMainWalkReturn || (ra == kLodWalkReturn && fadeKind == kGlow)))
            {
                const bool glow = fadeKind == kGlow;
                const double a = glow ? double(kGlowAlpha) / 255.0 : opacity(sectorId, seconds());
                const int k = a < 1.0 ? bucketOf(record) : -1;
                if (k >= 0)
                {
                    if (a < 0.04)
                    {
                        ctx->pc = ra; // not yet / no more
                        return;
                    }
                    ++g_fadeDraws;
                    if (g_drawDiff && g_dropLogged < 200000u)
                    {
                        ++g_dropLogged;
                        std::fprintf(stderr, "[hdworld-fade] frame %llu: redirect id %u alpha %.2f bucket %d\n", (unsigned long long)g_frame,
                                     sectorId, a, k);
                    }
                    SET_GPR_U32(ctx, 6, uint32_t(k));
                    SET_GPR_U32(ctx, 7, glow ? kGlowAlpha : std::min(uint32_t(a * 255.0), kFadeAlphaMax));
                    SET_GPR_U32(ctx, 8, 0u); // the current slot's list
                    ctx->pc = kAppendTranslucent; // a guest tail call: it returns to our caller
                    return;
                }
            }
            g_sector(rdram, ctx, runtime);
        }

        // FUN_0023B830(level, packet): what goes on the ring, for sweepDependents
        PS2_GUEST_CC void ringPushHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            notePush(getRegU32(ctx, 5), getRegU32(ctx, 31));
            if (g_collect && getRegU32(ctx, 5))
            {
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                g_pushed.push_back(getRegU32(ctx, 5));
            }
            g_ringPush(rdram, ctx, runtime);
        }

        // VCS_HD_PKTDEBUG: FUN_002BC9F8(heap, block) for the packet heap
        PS2_GUEST_CC void heapFreeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t packet = getRegU32(ctx, 5);
            if (getRegU32(ctx, 4) == kPacketHeapObject && packet)
            {
                Pending was{0, 0};
                {
                    std::lock_guard<std::mutex> lock(g_pendingMutex);
                    if (const auto it = g_pending.find(packet); it != g_pending.end())
                    {
                        was = it->second;
                        g_pending.erase(it);
                    }
                    g_history[packet].freed = g_frame;
                }
                // (FUN_0023BAF0's own loop frees every entry's packet before it clears the table: not a finding)
                if (g_ram && valid(g_info, 4u) && g_pktLogged < 300 && getRegU32(ctx, 31) != 0x0023BBFCu)
                {
                    const uint32_t table = rd32(g_info), count = tableCount();
                    for (uint32_t gid = 1; gid <= g_maxGid && gid < count; ++gid)
                    {
                        const uint32_t e = table + gid * 0xCu;
                        if (!valid(e, 0xCu) || rd32(e + 4u) != packet)
                            continue;
                        ++g_pktLogged;
                        const auto mine = g_registered.find(gid);
                        const auto game = g_game.find(gid);
                        std::fprintf(stderr, "[hdworld-pkt] 0x%08x freed (ra 0x%08x frame %llu) while gid %u holds it: geometry 0x%08x owner 0x%08x "
                                     "ours 0x%08x game 0x%08x; put on the ring by 0x%08x frame %llu\n",
                                     packet, getRegU32(ctx, 31), (unsigned long long)g_frame, gid, rd32(e), rd32(e + 8u),
                                     mine != g_registered.end() ? mine->second : 0u, game != g_game.end() ? game->second : 0u, was.by,
                                     (unsigned long long)was.frame);
                    }
                }
            }
            g_heapFree(rdram, ctx, runtime);
        }

        PS2_GUEST_CC void chooseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            {
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                g_ram = rdram;
                g_stats.sectors = g_sectorCalls;
                g_sectorCalls = 0;
                g_stats.skipped = g_sectorSkips;
                g_sectorSkips = 0;
                g_stats.bufferPeak = g_bufferPeak;
                g_bufferPeak = 0;
                g_stats.costUs = uint32_t(g_costUs);
                if (g_costUs > g_costPeakUs || g_frame > g_costPeakFrame + 600u)
                {
                    g_costPeakUs = g_costUs;
                    g_costPeakFrame = g_frame;
                }
                g_stats.costPeakUs = uint32_t(g_costPeakUs);
                g_costUs = 0.0;
                Cost cost;
                restore();
                update();
                // every ~10 s with the setting on: what the log needs for a player's report
                static auto lastLog = std::chrono::steady_clock::now();
                const auto now = std::chrono::steady_clock::now();
                if ((g_radius.load(std::memory_order_relaxed) > 0 || !g_cells.empty()) && now - lastLog > std::chrono::seconds(10))
                {
                    lastLog = now;
                    std::fprintf(stderr,
                                 "[hdworld] radius %d: %zu cells, %zu areas, %u KB; drawn %u sectors (+%u extra, %u low detail "
                                 "hidden), skipped %u; cost %u us (peak %u); reclaimed %llu, refused %llu, packets swept %llu + %llu callers; loads %llu unloads %llu failures %llu builds %llu; "
                                 "fallback frames %llu/%llu/%llu/%llu/%llu\n",
                                 g_radius.load(), g_cells.size(), g_areas.size(), g_arena.used / 1024u, g_stats.sectors,
                                 g_stats.added, g_stats.hiddenLod, g_stats.skipped, g_stats.costUs, g_stats.costPeakUs,
                                 (unsigned long long)g_reclaimed, (unsigned long long)g_refused, (unsigned long long)g_sweptPackets, (unsigned long long)g_dependents,
                                 (unsigned long long)g_stats.loads, (unsigned long long)g_stats.unloads,
                                 (unsigned long long)g_stats.failures, (unsigned long long)g_stats.builds,
                                 (unsigned long long)g_stats.fallback[0], (unsigned long long)g_stats.fallback[1],
                                 (unsigned long long)g_stats.fallback[2], (unsigned long long)g_stats.fallback[3],
                                 (unsigned long long)g_stats.fallback[4]);
                }
            }
            g_choose(rdram, ctx, runtime);
        }
        template <PS2Runtime::RecompiledFunction *Original>
        PS2_GUEST_CC void restoreHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            {
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                g_ram = rdram;
                restore();
                g_reenter = !g_cells.empty(); // it may drop the game's copies of gids we hold too
            }
            (*Original)(rdram, ctx, runtime);
        }
        // before the level's data is read again: our entries out of the table while it is still the one we entered
        // them into (as the game drops its own slots there)
        PS2_GUEST_CC void levelLoadHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            {
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                g_ram = rdram;
                restore();
                if (!g_cells.empty() && valid(g_level, 0x600u) && rd32(g_level + 0x1Cu) == g_info &&
                    rd32(g_level + 0x18u) == g_levelLoaded)
                {
                    // the level's data is read again: our entries emptied, not handed back to the slots being torn down
                    g_game.clear();
                    g_gameCopies.clear();
                    clearGameFlat();
                    g_gameState = slotState();
                    dropAll(true);
                }
                else if (!g_cells.empty())
                    dropAll(false);
                g_levelLoaded = ~0u; // read again at the next frame
                g_hold = 90;
            }
            g_levelLoad(rdram, ctx, runtime);
        }

        // The world draw's list of translucent sectors and objects (12 bytes each: distance, record, flags; sorted and
        // drawn at the end of FUN_0023E748) is an array inside the level object (level + 0x3300, start + 0x32B4, cursor
        // + 0x32B8) that FUN_0023E548 appends to with no bound: ~40 entries in the game's own frame, hundreds with the
        // extra cells - it ran over the level object's next fields (the garbage the VU1 was fed, 2026-11-11). Moved to
        // a buffer of ours while the extra cells are on, at the first pass (where the draw resets the cursor to it).
        constexpr uint32_t kTranslucentEntries = 8192u;
        uint32_t g_translucent = 0, g_translucentGame = 0;

        void moveTranslucentList(uint32_t pass)
        {
            const uint32_t level = rd32(kLevelPtr);
            if (pass != 0u || !valid(level, 0x3400u) || !g_arenaReady)
                return;
            const bool want = g_radius.load(std::memory_order_relaxed) > 0 || !g_cells.empty();
            const uint32_t now = rd32(level + 0x32B4u);
            if (want)
            {
                if (!g_translucent)
                    g_translucent = g_arena.alloc(kTranslucentEntries * 12u);
                if (g_translucent && now != g_translucent)
                {
                    g_translucentGame = now;
                    wr32(level + 0x32B4u, g_translucent);
                }
            }
            else if (g_translucent && now == g_translucent && g_translucentGame)
                wr32(level + 0x32B4u, g_translucentGame);
        }

        PS2_GUEST_CC void drawHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            {
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                g_collect = g_radius.load(std::memory_order_relaxed) > 0 || !g_registered.empty();
                if (!g_collect)
                    g_pushed.clear();
            }
            if (g_radius.load(std::memory_order_relaxed) > 0 || !g_installed.empty() || g_translucent)
            {
                std::lock_guard<std::recursive_mutex> lock(g_mutex);
                g_ram = rdram;
                moveTranslucentList(getRegU32(ctx, 5));
                Cost cost;
                sweepDependents();
                install();
            }
            g_draw(rdram, ctx, runtime);
        }
    } // namespace

    int radius() { return activeRadius(); }
    void setDynamicCap(int maxRadius) { g_dynCap.store(std::clamp(maxRadius, 1, 3), std::memory_order_relaxed); }

    void registerSettings()
    {
        settings::Spec s;
        s.key = "world.hd_radius";
        s.page = "Graphics";
        s.section = "Distance and population (experimental)";
        s.label = "Detailed city distance";
        s.help = "How far the city's detailed buildings reach. The game draws them ~260 m around the camera and its "
                 "low-detail image beyond; more reads the cells around into extra memory and draws them too.";
        s.type = settings::Type::Choice;
        s.choices = {{"Original (~260 m)", 0}, {"~450 m", 1}, {"~580 m", 2}, {"~720 m", 3}};
        s.defaultValue = 0;
        s.env = "VCS_HD_RADIUS";
        s.onChange = [](int v) { g_radius.store(std::clamp(v, 0, 3), std::memory_order_relaxed); };
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        struct Hook
        {
            uint32_t at;
            PS2Runtime::RecompiledFunction *original;
            PS2Runtime::RecompiledFunction hook;
        } hooks[] = {
            {kChooseArea, &g_choose, &chooseHook},
            {kAreaForPosition, &g_areaForPosition, &restoreHook<&g_areaForPosition>},
            {kSwapArea, &g_swap, &restoreHook<&g_swap>},
            {kDropPrevious, &g_drop, &restoreHook<&g_drop>},
            {kFlush, &g_flush, &restoreHook<&g_flush>},
            {kLevelLoad, &g_levelLoad, &levelLoadHook},
            {kWorldDraw, &g_draw, &drawHook},
            {kSectorDraw, &g_sector, &sectorHook},
        };
        for (const Hook &h : hooks)
            if (!(*h.original = runtime.lookupFunction(h.at)))
            {
                std::fprintf(stderr, "[hdworld] FUN_%08X not found: the detailed city stays the game's\n", h.at);
                return;
            }
        for (const Hook &h : hooks)
            runtime.replaceFunction(h.at, h.hook);
        if ((g_ringPush = runtime.lookupFunction(kRingPush)))
            runtime.replaceFunction(kRingPush, &ringPushHook);
        if (g_pktDebug && (g_heapFree = runtime.lookupFunction(kHeapFree)))
            runtime.replaceFunction(kHeapFree, &heapFreeHook);

        ps2control::addCommand("hdpairs", [](const std::string &, ps2control::Reply reply) {
            std::lock_guard<std::recursive_mutex> lock(g_mutex);
            if (!g_ram || !levelUsable())
                return reply("error no level");
            vcs::IsoImage *image = iso();
            if (!image)
                return reply("error no iso");

            auto centreKey = [](uint16_t hx, uint16_t hy, uint16_t hz) {
                return uint64_t(hx) | (uint64_t(hy) << 16) | (uint64_t(hz) << 32);
            };
            auto rdBuf16 = [](const std::vector<uint8_t> &b, uint32_t off) {
                uint16_t v;
                std::memcpy(&v, b.data() + off, 2);
                return v;
            };
            auto rdBuf32 = [](const std::vector<uint8_t> &b, uint32_t off) {
                uint32_t v;
                std::memcpy(&v, b.data() + off, 4);
                return v;
            };
            auto wrBuf32 = [](std::vector<uint8_t> &b, uint32_t off, uint32_t v) {
                std::memcpy(b.data() + off, &v, 4);
            };
            auto readRawPiece = [&](uint32_t entry, std::vector<uint8_t> &buf) -> bool {
                if (!entry || rd32(entry) != kDlrw)
                    return false;
                const uint32_t bytes = rd32(entry + 8u), relocAt = rd32(entry + 0x10u), relocs = rd32(entry + 0x14u),
                               fileOffset = rd32(entry + 0x18u);
                if (bytes < 0x40u || bytes > 0x200000u || rd16(entry + 0x1Cu) || rd16(entry + 0x1Eu) ||
                    relocAt < 0x20u || relocAt + uint64_t(relocs) * 4u > bytes + 0x20u)
                    return false;
                buf.resize(bytes);
                if (!image->readBytes(g_imageBase + fileOffset, bytes, buf.data()))
                    return false;
                for (uint32_t i = 0; i < relocs; ++i)
                {
                    const uint32_t off = rdBuf32(buf, relocAt - 0x20u + i * 4u);
                    if (off < 0x20u || off + 4u > bytes + 0x20u)
                        return false;
                    const uint32_t o = off - 0x20u;
                    wrBuf32(buf, o, rdBuf32(buf, o) - 0x20u);
                }
                return true;
            };
            auto readRawCell = [&](int x, int y, std::vector<uint8_t> &buf, uint32_t &b0, uint32_t &b8,
                                   uint32_t &conds, uint32_t &condAt) -> bool {
                if (!readRawPiece(cellEntry(x, y), buf))
                    return false;
                b0 = rdBuf32(buf, 8u);
                b8 = rdBuf32(buf, 0x28u);
                if (b8 < b0 || b8 > buf.size() || (b8 - b0) % kRecord != 0)
                    return false;
                conds = rdBuf16(buf, 0x2Cu);
                condAt = rdBuf32(buf, 0x30u);
                return true;
            };

            const uint32_t levelId = rd32(kLevelId);
            const uint32_t swCount = rd32(g_info + 0x2B8u), swList = rd32(g_info + 0x2BCu);
            std::fprintf(stderr, "[hdpairs] level %u (loaded %u) info=0x%08x cached_cells=%zu switch_entries=%u\n",
                         levelId, g_levelLoaded, g_info, g_cells.size(), swCount);
            if (swCount <= 0x1000u && valid(swList, swCount * 4u))
            {
                for (uint32_t i = 0; i < swCount; ++i)
                {
                    const uint32_t e = swList + i * 4u;
                    const uint8_t kind = rd8(e), val = rd8(e + 1u);
                    const uint16_t id = rd16(e + 2u);
                    const uint32_t state = (kind != 0xFFu && !(kind & 0x80u)) ? rd32(g_level + 0x418u + kind * 4u) : 0u;
                    std::fprintf(stderr, "[hdpairs]   switch[%u]: id=%u kind=%u (0x%02x) val=%u state=%u on=%d\n",
                                 i, id, kind, kind, val, state, switchedOn(kind, val) ? 1 : 0);
                }
            }

            // 1. Pairs inside each cached cell list in g_cells
            uint32_t cachedPairs = 0;
            for (const auto &[ck, cell] : g_cells)
            {
                const uint32_t list = cell->list.at;
                const uint32_t b0 = rd32(list + 8u), b8 = rd32(list + 0x28u);
                if (b0 < list || b8 < b0 || b8 > list + cell->list.bytes || (b8 - b0) % kRecord != 0)
                    continue;
                struct Entry { uint16_t id, gid, flag, hx, hy, hz; float r; };
                std::unordered_map<uint64_t, std::vector<Entry>> byCentre;
                for (uint32_t r = b0; r < b8; r += kRecord)
                {
                    const uint16_t raw = rd16(r), id = raw & 0x7FFFu;
                    const uint16_t hx = rd16(r + 4u), hy = rd16(r + 6u), hz = rd16(r + 8u);
                    byCentre[centreKey(hx, hy, hz)].push_back({id, rd16(r + 2u), uint16_t(raw >> 15), hx, hy, hz, half(rd16(r + 0xAu))});
                }
                for (const auto &[cKey, listRecs] : byCentre)
                    for (const Entry &d : listRecs)
                    {
                        if (d.id >= kLodIds)
                            continue;
                        for (const Entry &l : listRecs)
                        {
                            if (l.id < kLodIds)
                                continue;
                            if (std::fabs(d.r - l.r) <= 0.02f * std::max(d.r, l.r))
                            {
                                ++cachedPairs;
                                std::fprintf(stderr,
                                             "[hdpairs] cached cell %d,%d: det %u (gid %u flag %u) <-> lod %u (gid %u flag %u) "
                                             "at %.1f,%.1f,%.1f [%04x %04x %04x] r %.2f/%.2f switched %d/%d\n",
                                             cell->x, cell->y, d.id, d.gid, d.flag, l.id, l.gid, l.flag,
                                             half(d.hx), half(d.hy), half(d.hz), d.hx, d.hy, d.hz, d.r, l.r,
                                             switched(d.id), switched(l.id));
                            }
                        }
                    }
            }

            // 2. Flag differences (bit 0x8000) between the game's active slot list(s) and our cached/disc copy
            uint32_t flagDiffs = 0, geom0Diffs = 0;
            const uint32_t table = rd32(g_info);
            for (int si = 0; si < 2; ++si)
            {
                const uint32_t slot = rd32(g_level + (si ? 0x250u : 0x248u));
                if (!valid(slot, 0x40u) || rd32(slot + 0x1Cu) == 0)
                    continue;
                uint32_t orig = rd32(slot + 0x20u);
                for (const Installed &in : g_installed)
                    if (in.slot == slot)
                        orig = in.original;
                if (!valid(orig, 0x34u))
                    continue;
                const uint32_t gb0 = rd32(orig + 8u), gb8 = rd32(orig + 0x28u);
                if (gb8 < gb0 || (gb8 - gb0) % kRecord != 0 || (gb8 - gb0) / kRecord > 0x2000u || !valid(gb0, gb8 - gb0))
                    continue;
                const int sx = int(rd32(slot + 8u)), sy = int(rd32(slot + 0xCu));
                std::vector<uint8_t> buf;
                uint32_t db0 = 0, db8 = 0, conds = 0, condAt = 0;
                if (!readRawCell(sx, sy, buf, db0, db8, conds, condAt))
                    continue;
                const uint32_t gCount = (gb8 - gb0) / kRecord, dCount = (db8 - db0) / kRecord;
                if (gCount != dCount)
                    std::fprintf(stderr, "[hdpairs] slot%d(%d,%d) count differs: game=%u disc=%u\n", si, sx, sy, gCount, dCount);
                for (uint32_t i = 0; i < gCount && i < dCount; ++i)
                {
                    const uint32_t gr = gb0 + i * kRecord, dr = db0 + i * kRecord;
                    const uint16_t gRaw = rd16(gr), dRaw = rdBuf16(buf, dr);
                    const uint16_t gid = rd16(gr + 2u);
                    if ((gRaw & 0x7FFFu) != (dRaw & 0x7FFFu))
                        continue;
                    const uint16_t id = gRaw & 0x7FFFu;
                    const uint32_t gf = gRaw >> 15, df = dRaw >> 15;
                    if (gf == df)
                        continue;
                    const uint32_t geom = (gid < kMaxGid) ? rd32(table + gid * 0xCu) : 0u;
                    const int sw = switched(id);
                    if (geom == 0u && gf == 1u && df == 0u && sw < 0)
                    {
                        if (geom0Diffs++ < 10u)
                            std::fprintf(stderr, "[hdpairs] slot%d(%d,%d) flag-diff(no-geom) rec#%u id %u gid %u: game=%u disc=%u\n",
                                         si, sx, sy, i, id, gid, gf, df);
                    }
                    else
                    {
                        ++flagDiffs;
                        std::fprintf(stderr,
                                     "[hdpairs] slot%d(%d,%d) flag-diff rec#%u id %u gid %u: game=%u disc=%u geom=0x%08x sw=%d at %.1f,%.1f,%.1f\n",
                                     si, sx, sy, i, id, gid, gf, df, geom, sw,
                                     half(rd16(gr + 4u)), half(rd16(gr + 6u)), half(rd16(gr + 8u)));
                    }
                }
            }

            // 3. Full-level scan of all cell lists on disc (same-cell and cross-cell pairs, plus non-hour conditions)
            struct GlobalRec
            {
                uint16_t id, gid, flag, hx, hy, hz;
                float r;
                int x, y;
            };
            struct PairInfo
            {
                uint16_t detGid, lodGid, detFlag, lodFlag, hx, hy, hz;
                float detR, lodR;
                int firstX, firstY;
                uint32_t sameCellCount;
            };
            std::unordered_map<uint64_t, std::vector<GlobalRec>> globalByCentre;
            std::map<uint32_t, PairInfo> uniquePairs;
            struct CondSector
            {
                uint16_t flag;
                float x, y, z, r;
            };
            std::map<uint64_t, CondSector> condSectors;
            uint32_t levelCells = 0, condSwitches = 0;
            for (int y = 0; y < 0x24; ++y)
            {
                const uint32_t row = g_info + 4u + uint32_t(y) * 8u;
                const uint32_t first = rd32(row), firstX = rd32(row + 4u), end = rd32(row + 8u);
                if (end < first || (end - first) % 0x20u != 0)
                    continue;
                const uint32_t rowCount = (end - first) / 0x20u;
                for (uint32_t xi = 0; xi < rowCount; ++xi)
                {
                    const int x = int(firstX) + int(xi);
                    std::vector<uint8_t> buf;
                    uint32_t b0 = 0, b8 = 0, conds = 0, condAt = 0;
                    if (!readRawCell(x, y, buf, b0, b8, conds, condAt))
                        continue;
                    ++levelCells;
                    if (conds && conds < 0x100u && condAt + conds * 4u <= buf.size())
                    {
                        for (uint32_t i = 0; i < conds; ++i)
                        {
                            const uint8_t kind = buf[condAt + i * 4u], val = buf[condAt + i * 4u + 1u];
                            const uint16_t pieceIdx = rdBuf16(buf, condAt + i * 4u + 2u);
                            if (kind != 0xFFu && !(kind & 0x80u))
                            {
                                ++condSwitches;
                                std::vector<uint8_t> pbuf;
                                if (readRawPiece(rd32(g_info + 4u) + uint32_t(pieceIdx) * 0x20u, pbuf))
                                {
                                    const uint32_t pairs = rdBuf32(pbuf, 0u), pcount = rdBuf16(pbuf, 4u);
                                    if (pcount && pairs + pcount * 8u <= pbuf.size())
                                    {
                                        std::unordered_set<uint16_t> pgids;
                                        for (uint32_t j = 0; j < pcount; ++j)
                                            pgids.insert(uint16_t(rdBuf32(pbuf, pairs + j * 8u)));
                                        for (uint32_t r = b0; r < b8; r += kRecord)
                                        {
                                            const uint16_t raw = rdBuf16(buf, r), id = raw & 0x7FFFu, gid = rdBuf16(buf, r + 2u);
                                            if (pgids.count(gid))
                                            {
                                                const uint64_t ck = (uint64_t(kind) << 40) | (uint64_t(val) << 32) | (uint32_t(id) << 16) | gid;
                                                condSectors.try_emplace(ck, CondSector{uint16_t(raw >> 15), half(rdBuf16(buf, r + 4u)),
                                                                                       half(rdBuf16(buf, r + 6u)), half(rdBuf16(buf, r + 8u)),
                                                                                       half(rdBuf16(buf, r + 0xAu))});
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    std::unordered_map<uint64_t, std::vector<GlobalRec>> cellByCentre;
                    for (uint32_t r = b0; r < b8; r += kRecord)
                    {
                        const uint16_t raw = rdBuf16(buf, r), id = raw & 0x7FFFu;
                        const uint16_t hx = rdBuf16(buf, r + 4u), hy = rdBuf16(buf, r + 6u), hz = rdBuf16(buf, r + 8u);
                        const GlobalRec gr{id, rdBuf16(buf, r + 2u), uint16_t(raw >> 15), hx, hy, hz, half(rdBuf16(buf, r + 0xAu)), x, y};
                        const uint64_t ck = centreKey(hx, hy, hz);
                        cellByCentre[ck].push_back(gr);
                        globalByCentre[ck].push_back(gr);
                    }
                    for (const auto &[ck, recs] : cellByCentre)
                        for (const GlobalRec &d : recs)
                        {
                            if (d.id >= kLodIds)
                                continue;
                            for (const GlobalRec &l : recs)
                            {
                                if (l.id < kLodIds)
                                    continue;
                                if (std::fabs(d.r - l.r) <= 0.02f * std::max(d.r, l.r))
                                {
                                    const uint32_t pk = (uint32_t(d.id) << 16) | l.id;
                                    auto [it, inserted] = uniquePairs.emplace(
                                        pk, PairInfo{d.gid, l.gid, d.flag, l.flag, d.hx, d.hy, d.hz, d.r, l.r, x, y, 0});
                                    ++it->second.sameCellCount;
                                }
                            }
                        }
                }
            }
            for (const auto &[ck, recs] : globalByCentre)
                for (const GlobalRec &d : recs)
                {
                    if (d.id >= kLodIds)
                        continue;
                    for (const GlobalRec &l : recs)
                    {
                        if (l.id < kLodIds)
                            continue;
                        if (std::fabs(d.r - l.r) <= 0.02f * std::max(d.r, l.r))
                        {
                            const uint32_t pk = (uint32_t(d.id) << 16) | l.id;
                            uniquePairs.emplace(pk, PairInfo{d.gid, l.gid, d.flag, l.flag, d.hx, d.hy, d.hz, d.r, l.r, d.x, d.y, 0});
                        }
                    }
                }
            for (const auto &[pk, info] : uniquePairs)
            {
                const uint16_t did = uint16_t(pk >> 16), lid = uint16_t(pk & 0xFFFFu);
                std::fprintf(stderr,
                             "[hdpairs] level-pair det %u (gid %u flag %u sw %d) <-> lod %u (gid %u flag %u sw %d) "
                             "at %.1f,%.1f,%.1f [%04x %04x %04x] r %.2f/%.2f same_cells=%u (cell %d,%d)\n",
                             did, info.detGid, info.detFlag, switched(did), lid, info.lodGid, info.lodFlag, switched(lid),
                             half(info.hx), half(info.hy), half(info.hz), info.hx, info.hy, info.hz,
                             info.detR, info.lodR, info.sameCellCount, info.firstX, info.firstY);
            }
            for (const auto &[ck, cs] : condSectors)
                std::fprintf(stderr, "[hdpairs] cond-sector kind=%u val=%u id=%u gid=%u at %.1f,%.1f,%.1f r %.2f flag=%u\n",
                             unsigned((ck >> 40) & 0xFFu), unsigned((ck >> 32) & 0xFFu), unsigned((ck >> 16) & 0xFFFFu),
                             unsigned(ck & 0xFFFFu), cs.x, cs.y, cs.z, cs.r, cs.flag);

            char ans[256];
            std::snprintf(ans, sizeof(ans),
                          "ok level=%u cached_cells=%zu cached_pairs=%u flag_diffs=%u geom0_diffs=%u level_cells=%u level_pairs=%zu switch_entries=%u cond_switches=%u",
                          levelId, g_cells.size(), cachedPairs, flagDiffs, geom0Diffs, levelCells, uniquePairs.size(), swCount, condSwitches);
            reply(ans);
        });

        // hdworld -> ok radius=<n> cells=<n> areas=<n> mem=<KB> added=<records> hidden=<low detail> own=<records> ...
        // hdcompare -> ok ...: our copy of the game's current cell piece and area piece read and relocated as for an
        // extra cell, compared word by word with the game's (a relocated word may differ by the two bases only); the
        // first differences go to the log ([hdcompare])
        ps2control::addCommand("hdcompare", [](const std::string &, ps2control::Reply reply) {
            std::lock_guard<std::recursive_mutex> lock(g_mutex);
            if (!g_ram || !levelUsable())
                return reply("error no level");
            const uint32_t slot = rd32(g_level + 0x248u), area = rd32(g_level + 0x24Cu);
            std::string out = "ok";
            auto compare = [&](const char *name, uint32_t game, const Piece &ours, uint32_t length, uint32_t gameBase, uint32_t oursBase) {
                uint32_t same = 0, moved = 0, differ = 0;
                for (uint32_t o = 0; o + 4u <= length; o += 4u)
                {
                    const uint32_t g = rd32(game + o), m = rd32(ours.at + o);
                    if (g == m)
                        ++same;
                    else if (m - oursBase == g - gameBase)
                        ++moved;
                    else if (differ++ < 24)
                        std::fprintf(stderr, "[hdcompare] %s +0x%05x: game 0x%08x ours 0x%08x\n", name, o, g, m);
                }
                char t[160];
                std::snprintf(t, sizeof(t), " %s: %u bytes, same %u, relocated %u, differ %u;", name, length, same, moved, differ);
                out += t;
            };
            Piece cell, ar;
            const int x = int(rd32(slot + 8u)), y = int(rd32(slot + 0xCu));
            if (loadIndexed(cellEntry(x, y), cell))
            {
                compare("cell", rd32(slot + 0x20u), cell, rd32(cellEntry(x, y) + 0xCu) & ~3u, rd32(slot + 0x20u) - 0x20u, cell.at - 0x20u);
                g_arena.release(cell.at, cell.bytes, 0);
            }
            else
                out += " cell: not read;";
            if (valid(area, 0x14u) && rd32(area))
            {
                if (const uint32_t ae = areaEntry(int(rd32(area + 8u)), int(rd32(area + 0xCu))); ae && loadArea(ae, ar))
                {
                    compare("area", rd32(area + 0x10u), ar, ar.bytes, rd32(area + 0x10u), ar.at);
                    g_arena.release(ar.at, ar.bytes, 0);
                }
                else
                    out += " area: not read;";
            }
            reply(out);
        });

        ps2control::addCommand("skipextra", [](const std::string &args, ps2control::Reply reply) {
            std::lock_guard<std::recursive_mutex> lock(g_mutex);
            g_skipExtra.reset();
            for (const char *p = args.c_str(); *p;)
            {
                char *end = nullptr;
                const unsigned long v = std::strtoul(p, &end, 10);
                if (end == p)
                    break;
                if (v < 0x8000u)
                    g_skipExtra.set(v);
                p = *end ? end + 1 : end;
            }
            ++g_version;
            reply("ok " + std::to_string(g_skipExtra.count()));
        });
        ps2control::addCommand("keeplod", [](const std::string &args, ps2control::Reply reply) {
            std::lock_guard<std::recursive_mutex> lock(g_mutex);
            g_keepLod.reset();
            for (const char *p = args.c_str(); *p;)
            {
                char *end = nullptr;
                const unsigned long v = std::strtoul(p, &end, 10);
                if (end == p)
                    break;
                if (v < 0x8000u)
                    g_keepLod.set(v);
                p = *end ? end + 1 : end;
            }
            ++g_version;
            reply("ok " + std::to_string(g_keepLod.count()));
        });
        ps2control::addCommand("hdworld", [](const std::string &, ps2control::Reply reply) {
            std::lock_guard<std::recursive_mutex> lock(g_mutex);
            char text[512];
            std::snprintf(text, sizeof(text),
                          "ok radius=%d cells=%zu areas=%zu empty=%zu mem=%u added=%u coarser=%u hidden=%u own=%u sectors=%u skipped=%u "
                          "buffer_peak=%u cost_us=%u cost_peak_us=%u loads=%llu unloads=%llu failures=%llu builds=%llu installs=%llu restores=%llu "
                          "fading=%u lod_held=%u",
                          g_radius.load(), g_cells.size(), g_areas.size(), g_empty.size(), g_arena.used / 1024u, g_stats.added,
                          g_stats.coarser, g_stats.hiddenLod, g_stats.ownRecords, g_stats.sectors, g_stats.skipped,
                          g_stats.bufferPeak, g_stats.costUs, g_stats.costPeakUs, (unsigned long long)g_stats.loads,
                          (unsigned long long)g_stats.unloads, (unsigned long long)g_stats.failures,
                          (unsigned long long)g_stats.builds, (unsigned long long)g_stats.installs,
                          (unsigned long long)g_stats.restores, g_stats.fading, g_stats.lodHeld);
            reply(text);
        });
    }
}
