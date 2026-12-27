// See vcs_map.h.
#include "game/vcs_map.h"

#include "game/vcs_gps.h"
#include "game/vcs_guest.h"
#include "game/vcs_guest_call.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>

namespace vcs::map
{
    namespace
    {
        using guestcall::Caller;
        using vcs_guest::rd16;
        using vcs_guest::rd32;
        using vcs_guest::rd8;
        using vcs_guest::rdf;
        using vcs_guest::wr32;
        using vcs_guest::wrf;

        constexpr uint32_t kRadar = 0x0048F548u, kOptions = 0x0048F3D0u, kEmpires = 0x0048F050u, kHud = 0x0048F374u; // pointers
        // the radar: 75 marks of 0x30 bytes
        constexpr uint32_t kMarks = 0x280u, kMarkSize = 0x30u, kMarkCount = 75u;
        constexpr uint32_t kMarkColour = 0x0u, kMarkType = 0x4u, kMarkEntity = 0x8u, kMarkPosition = 0x10u, kMarkFlags = 0x20u,
                           kMarkSprite = 0x29u, kMarkUses = 0x2Au;
        constexpr uint32_t kPlaces = 0x1090u, kPlacesSize = 800u;        // the collectables: 100 (x, y) of a kind, FLT_MAX ends them
        constexpr uint32_t kInteriorOutside = 0x1AF0u, kInteriorOrigin = 0x1B00u; // where the interior's door is; its own origin
        constexpr uint32_t kNoMarks = 0x004CD121u, kRadarOff = 0x006F4D14u, kHudShown = 0x242Cu;
        constexpr uint32_t kOnMission = 0x004CD3D4u, kScriptSpace = 0x0048741Cu; // FUN_00255DA8
        // the pause menu's options
        constexpr uint32_t kTargetSet = 0x1Cu, kTargetMark = 0x24u, kTargetPosition = 0x44u, kKinds = 0x54u, kKindShown = 0x6Cu,
                           kEmpiresShown = 0x6Du;
        constexpr uint32_t kEmpiresKnown = 0x00488060u;
        constexpr uint32_t kAddMark = 0x00115030u;    // (radar, position) -> the mark's handle, -1 when all are in use
        constexpr uint32_t kRemoveMark = 0x001153B0u; // (radar, handle)
        constexpr uint32_t kPeds = 0x00487A94u, kVehicles = 0x00487A98u, kObjects = 0x00487AA4u; // pools
        constexpr uint32_t kPlayerPed = 0x004E4910u, kRemoteVehicle = 0x004E4914u, kPlayerInFocus = 0x004CD128u, kPlayerSize = 400u;
        constexpr uint32_t kZones = 0x00488C60u;
        constexpr int kTargetSprite = 0x10, kPlace = 7;

        struct Job
        {
            enum Kind { SetTarget, ClearTarget, ShowKind, ShowEmpires } kind;
            float x = 0, y = 0;
            int value = 0;
        };
        std::atomic<bool> g_asked{false};
        std::mutex g_mutex;
        std::vector<Job> g_jobs;
        std::shared_ptr<const menu::MapSnapshot> g_snapshot;

        struct Vec
        {
            float x = 0, y = 0, z = 0;
            bool any() const { return x != 0 || y != 0 || z != 0; }
        };

        class Reader
        {
        public:
            Reader(uint8_t *ram, Caller *call) : m_ram(ram), m_call(call) {}

            std::shared_ptr<menu::MapSnapshot> read()
            {
                auto out = std::make_shared<menu::MapSnapshot>();
                if (!begin())
                    return out;
                player(*out);
                marks(*out);
                out->routes = gps::routes(m_ram);
                collectables(*out);
                empires(*out);
                zones(*out);
                out->city = text("CITYZON");
                return out;
            }

            Trip trip()
            {
                Trip out;
                menu::MapSnapshot found;
                if (!begin())
                    return out;
                m_outside = {}; // (outdoors only: nothing is at a door)
                player(found);
                out.player = found.player;
                const uint32_t slot = uint32_t(rd8(m_ram, kPlayerInFocus)) * kPlayerSize, ped = rd32(m_ram, kPlayerPed + slot);
                out.vehicle = rd32(m_ram, kRemoteVehicle + slot) || (vcs_guest::inRam(ped, 0x484u) && rd32(m_ram, ped + 0x480u));
                out.x = found.playerX;
                out.y = found.playerY;
                out.z = m_player.z;
                out.forwardX = found.forwardX;
                out.forwardY = found.forwardY;
                marks(found, &out.goals);
                return out;
            }

        private:
            bool begin()
            {
                m_radar = rd32(m_ram, kRadar);
                m_options = rd32(m_ram, kOptions);
                if (!vcs_guest::inRam(m_radar, 0x1B10u) || !vcs_guest::inRam(m_options, 0x80u))
                    return false;
                m_outside = vec(m_radar + kInteriorOutside);
                m_origin = vec(m_radar + kInteriorOrigin);
                return true;
            }

            Vec vec(uint32_t at) const { return {rdf(m_ram, at), rdf(m_ram, at + 4), rdf(m_ram, at + 8)}; }

            std::string text(const std::string &key)
            {
                if (!m_call || key.empty() || key.size() > 15)
                    return "";
                const auto known = m_texts.find(key);
                if (known != m_texts.end())
                    return known->second;
                uint32_t at = 0;
                std::memset(m_ram + m_call->item(), 0, 16);
                std::memcpy(m_ram + m_call->item(), key.data(), key.size());
                std::string found;
                if ((*m_call)(guestcall::kFindText, rd32(m_ram, guestcall::kText), m_call->item(), at))
                    found = guestcall::trimmed(guestcall::textAt(m_ram, at));
                return m_texts[key] = found;
            }

            std::string keyAt(uint32_t at) const
            {
                std::string key;
                for (int c; key.size() < 8 && (c = rd8(m_ram, at + uint32_t(key.size()))) > 0;)
                    key += char(c);
                return key;
            }

            uint32_t pooled(uint32_t pool, uint32_t handle, uint32_t size) const // FUN_00471788 and its like
            {
                const uint32_t p = rd32(m_ram, pool);
                const int32_t i = int32_t(handle) >> 8;
                if (i < 0 || i >= int32_t(rd32(m_ram, p + 8)) || uint32_t(rd8(m_ram, rd32(m_ram, p + 4) + uint32_t(i))) != (handle & 0xFFu))
                    return 0;
                return rd32(m_ram, p) + uint32_t(i) * size;
            }

            // In an interior, which lies elsewhere in the world, what is with the player is shown at its door.
            void toDoor(Vec &p) const
            {
                if (!m_outside.any())
                    return;
                const Vec from = m_origin.any() ? m_origin : m_player;
                p.x += m_outside.x - from.x;
                p.y += m_outside.y - from.y;
            }

            void player(menu::MapSnapshot &out)
            {
                const uint32_t slot = uint32_t(rd8(m_ram, kPlayerInFocus)) * kPlayerSize;
                uint32_t entity = rd32(m_ram, kRemoteVehicle + slot);
                if (!entity)
                    entity = rd32(m_ram, kPlayerPed + slot);
                if (!vcs_guest::inRam(entity, 0x40u))
                    return;
                m_player = vec(entity + 0x30u);
                Vec at = m_player;
                toDoor(at);
                out.player = true;
                out.playerX = at.x;
                out.playerY = at.y;
                out.forwardX = rdf(m_ram, entity + 0x10u);
                out.forwardY = rdf(m_ram, entity + 0x14u);
                if (out.forwardX == 0 && out.forwardY == 0)
                    out.forwardY = 1;
            }

            static uint32_t colour(uint32_t index, bool bright) // FUN_00116928
            {
                static constexpr uint32_t kBright[8] = {0xFF484D, 0x5FA06A, 0x484DFF, 0xE1E1E1, 0xFFFF00, 0xFFA5C9, 0x1EFFFF, 0x6E103C};
                static constexpr uint32_t kDark[8] = {0x7F0000, 0x007F00, 0x00007F, 0x7F7F7F, 0x7F7F00, 0x6E103C, 0x005858, 0x6E103C};
                return index < 8 ? (bright ? kBright : kDark)[index] : index >> 8;
            }

            // FUN_00112498's names; `entity`: a coloured mark on a ped, vehicle or object, not on a place
            std::string name(int sprite, uint32_t colour, bool entity)
            {
                char key[8];
                switch (sprite)
                {
                case 0:
                    if (entity && (colour == 0xFF484D || colour == 0x7F0000))
                        return text("LG_51");
                    if (entity && (colour == 0x5FA06A || colour == 0x007F00))
                        return text("LG_53");
                    return text(entity || colour == 0x484DFF || colour == 0x00007F ? "LG_52" : "LG_50");
                case 30: return text("LG_54");
                case 31: return text("LG_55");
                case 32: case 33: case 34: return text("LG_29");
                case 48: return text("MO_USJ");
                case 49: return text("MO_RAMP");
                case 50: return text("MO_HP");
                default: break;
                }
                if (sprite >= 21 && sprite <= 28)
                    sprite = 2;
                std::snprintf(key, sizeof(key), "LG_%02d", sprite >= 35 && sprite <= 47 ? sprite - 1 : sprite);
                return text(key);
            }

            void marks(menu::MapSnapshot &out, std::vector<Goal> *goals = nullptr) // FUN_00113418
            {
                if (rd8(m_ram, kNoMarks) || rd32(m_ram, kRadarOff) == 1 || !rd32(m_ram, rd32(m_ram, kHud) + kHudShown))
                    return;
                const uint32_t mission = rd32(m_ram, kOnMission);
                const bool onMission = mission && rd32(m_ram, rd32(m_ram, kScriptSpace) + mission) == 1;
                const uint32_t target = rd32(m_ram, m_options + kTargetSet) ? rd32(m_ram, m_options + kTargetMark) : 0xFFFFFFFFu;
                std::vector<std::pair<int, menu::MapMark>> found; // the pass it is painted in
                for (uint32_t i = 0; i < kMarkCount; ++i)
                {
                    const uint32_t m = m_radar + kMarks + i * kMarkSize, flags = rd32(m_ram, m + kMarkFlags), shown = flags >> 5 & 7;
                    const uint32_t type = rd32(m_ram, m + kMarkType);
                    if (!(flags & 4) || (flags & 1) || shown < 2 || shown > 3 || type < 1 || type > 5 || (type == 5 && onMission))
                        continue;
                    menu::MapMark mark;
                    mark.sprite = rd8(m_ram, m + kMarkSprite);
                    const bool entity = type < 4;
                    if (!entity && mark.sprite == kPlace) // (the game draws none of these)
                        continue;
                    Vec at = vec(m + kMarkPosition);
                    if (entity && !entityAt(type, rd32(m_ram, m + kMarkEntity), at))
                        continue;
                    if (!entity && !(flags >> 4 & 1))
                        toDoor(at);
                    mark.x = at.x;
                    mark.y = at.y;
                    if (!mark.sprite)
                    {
                        mark.color = colour(rd32(m_ram, m + kMarkColour), flags >> 1 & 1);
                        mark.level = m_player.z < at.z - 2 ? 1 : m_player.z > at.z + 4 ? -1 : 0;
                    }
                    mark.target = target == (i | rd16(m_ram, m + kMarkUses) << 16);
                    if (goals)
                    {
                        if (mark.target || !mark.sprite)
                            goals->push_back({i | rd16(m_ram, m + kMarkUses) << 16, mark.color, at.x, at.y, at.z, mark.target});
                        continue;
                    }
                    mark.name = name(mark.sprite, mark.color, entity);
                    const int s = mark.sprite;
                    const int pass = s == (entity ? 7 : 9) ? 0 : s == 4 || s == 5 || s == 6 || s == 8 || s == 29 ? 1 : entity ? 3 : 2;
                    found.emplace_back(mark.target ? 4 : pass, std::move(mark));
                }
                std::stable_sort(found.begin(), found.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
                for (auto &f : found)
                    out.marks.push_back(std::move(f.second));
            }

            bool entityAt(uint32_t type, uint32_t handle, Vec &at) const // FUN_00111C30
            {
                uint32_t e = 0;
                bool inside = false;
                if (type == 1 && (e = pooled(kVehicles, handle, 0x8C0u)))
                    inside = rd8(m_ram, e + 0x264u) == 2;
                else if (type == 2 && (e = pooled(kPeds, handle, 0xD20u)))
                    inside = rd32(m_ram, e + 0x8F4u) == 2;
                else if (type == 3 && (e = pooled(kObjects, handle, 0x220u)))
                    inside = rd8(m_ram, e + 0x1DCu) == 2;
                if (!e)
                    return false;
                at = vec(e + 0x30u);
                if (inside)
                    toDoor(at);
                return true;
            }

            void collectables(menu::MapSnapshot &out)
            {
                for (uint32_t i = 0; i < 3; ++i)
                    out.kinds.push_back(text(keyAt(rd32(m_ram, m_options + kKinds + i * 8))));
                out.kind = int8_t(rd8(m_ram, m_options + kKindShown));
                if (out.kind < 0 || out.kind > 2)
                {
                    out.kind = -1;
                    return;
                }
                out.kindSprite = int(rd16(m_ram, m_options + kKinds + uint32_t(out.kind) * 8 + 4));
                for (uint32_t i = 0, at = m_radar + kPlaces + uint32_t(out.kind) * kPlacesSize; i < 100; ++i, at += 8)
                {
                    const menu::MapPoint p{rdf(m_ram, at), rdf(m_ram, at + 4)};
                    if (std::fabs(p.x) > 1e5f || std::fabs(p.y) > 1e5f)
                        break;
                    out.places.push_back(p);
                }
            }

            void empires(menu::MapSnapshot &out) // FUN_00118360
            {
                const uint32_t all = rd32(m_ram, kEmpires);
                if (!rd32(m_ram, kEmpiresKnown) || !vcs_guest::inRam(all, 0x200u))
                    return;
                out.empiresShown = rd8(m_ram, m_options + kEmpiresShown) != 0;
                out.empireLabels[0] = text("E_OWNER");
                out.empireLabels[1] = text("PROP_SI");
                out.empireLabels[2] = text("E_BUSIN");
                const uint32_t count = std::min(rd32(m_ram, all + 0xCu), 64u), list = rd32(m_ram, all + 0x10u);
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t e = list + i * 0x50u;
                    const int32_t owner = int32_t(rd32(m_ram, e)), state = int32_t(rd32(m_ram, e + 0x10u));
                    const uint32_t size = rd32(m_ram, e + 8u);
                    menu::MapEmpire m;
                    m.x = rdf(m_ram, e + 0x30u);
                    m.y = rdf(m_ram, e + 0x34u);
                    m.sprite = state == 5 ? 31 : rd32(m_ram, e + 0x1Cu) ? 30 : 29;
                    m.attacked = state == 3;
                    const uint32_t c = owner == -1 ? 0x8CFF8Cu : rd32(m_ram, all + 0x120u + uint32_t(owner) * 4); // R in the low byte
                    m.color = owner == -1 ? c : (c & 0xFFu) << 16 | (c & 0xFF00u) | (c >> 16 & 0xFFu);
                    m.health = size >= 1 && size <= 3 ? std::clamp(float(int32_t(rd32(m_ram, e + 0xCu))) / float(size + 1), 0.0f, 1.0f) : 0.0f;
                    const int gang = rd8(m_ram, all + 0x144u + uint32_t(owner));
                    const std::string none = text("PR_NONE");
                    m.owner = gang < 10 ? text((gang < 9 ? "PR_GAN" : "PR_GA") + std::to_string(gang + 1)) : text("PROPST2");
                    m.business = state == 5 || gang >= 10 ? none : text("PROP_T" + std::to_string(int32_t(rd32(m_ram, e + 4u)) + 1));
                    m.size = state == 5 ? none : text("PROP_S" + std::to_string(size & 0xFFu));
                    out.empires.push_back(std::move(m));
                }
            }

            void zones(menu::MapSnapshot &out)
            {
                const uint32_t root = rd32(m_ram, rd32(m_ram, kZones) + 0xCu);
                if (!vcs_guest::inRam(root, 0x38u))
                    return;
                std::map<uint32_t, int> index;
                std::vector<uint32_t> at{root};
                index[root] = 0;
                auto number = [&](uint32_t zone) {
                    if (!vcs_guest::inRam(zone, 0x38u) || (at.size() >= 1000 && !index.count(zone)))
                        return -1;
                    const auto [it, added] = index.try_emplace(zone, int(at.size()));
                    if (added)
                        at.push_back(zone);
                    return it->second;
                };
                for (size_t i = 0; i < at.size(); ++i)
                {
                    const uint32_t z = at[i];
                    menu::MapZone zone;
                    for (uint32_t a = 0; a < 3; ++a)
                    {
                        zone.low[a] = rdf(m_ram, z + 8u + a * 4);
                        zone.high[a] = rdf(m_ram, z + 0x14u + a * 4);
                    }
                    zone.type = int(rd32(m_ram, z + 0x20u));
                    zone.child = number(rd32(m_ram, z + 0x2Cu));
                    zone.next = number(rd32(m_ram, z + 0x34u));
                    zone.name = text(keyAt(z));
                    out.zones.push_back(std::move(zone));
                }
            }

            uint8_t *m_ram;
            Caller *m_call; // null: no texts
            uint32_t m_radar = 0, m_options = 0;
            Vec m_player, m_outside, m_origin;
            std::map<std::string, std::string> m_texts;
        };

        void clearTarget(uint8_t *ram, Caller &call) // as Square on the game's map
        {
            const uint32_t options = rd32(ram, kOptions);
            uint32_t unused = 0;
            if (!rd32(ram, options + kTargetSet))
                return;
            wr32(ram, options + kTargetSet, 0);
            call(kRemoveMark, rd32(ram, kRadar), rd32(ram, options + kTargetMark), unused);
            wr32(ram, options + kTargetMark, 0);
        }

        void setTarget(uint8_t *ram, Caller &call, float x, float y)
        {
            clearTarget(ram, call);
            const uint32_t options = rd32(ram, kOptions), at = call.item();
            const float position[4] = {x, y, 0, 0};
            for (uint32_t i = 0; i < 4; ++i)
                wrf(ram, at + i * 4, position[i]);
            uint32_t mark = 0;
            if (!call(kAddMark, rd32(ram, kRadar), at, mark) || !mark || mark == 0xFFFFFFFFu) // (none free: no target)
                return;
            wrf(ram, options + kTargetPosition, x);
            wrf(ram, options + kTargetPosition + 4, y);
            wr32(ram, options + kTargetMark, mark);
            wr32(ram, options + kTargetSet, 1);
        }

        class Source : public menu::MapSource
        {
        public:
            void opened() override
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_snapshot.reset();
                g_jobs.clear();
                g_asked = true;
            }
            std::shared_ptr<const menu::MapSnapshot> now() override
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                return g_snapshot;
            }
            void setTarget(float x, float y) override { put({Job::SetTarget, x, y}); }
            void clearTarget() override { put({Job::ClearTarget}); }
            void showKind(int kind) override { put({Job::ShowKind, 0, 0, kind}); }
            void showEmpires(bool on) override { put({Job::ShowEmpires, 0, 0, on}); }

        private:
            void put(Job job)
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_jobs.push_back(job);
                g_asked = true;
            }
        };
    }

    menu::MapSource &source()
    {
        static Source s;
        return s;
    }

    Trip trip(uint8_t *ram) { return Reader(ram, nullptr).trip(); }

    bool onFrameKick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!rdram || !ctx || !runtime)
            return true;
        if (const uint32_t options = rd32(rdram, kOptions); vcs_guest::inRam(options, 0x80u) && rd32(rdram, options + kTargetSet) &&
            vcs_guest::inRam(rd32(rdram, kRadar), 0x1B10u) && gps::arrived(rdram))
        {
            Caller call(rdram, ctx, runtime);
            if (call.ready())
                clearTarget(rdram, call);
            if (call.stopping())
                return false;
        }
        if (!g_asked.load(std::memory_order_relaxed))
            return true;
        std::vector<Job> jobs;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_asked = false;
            jobs.swap(g_jobs);
        }
        Caller call(rdram, ctx, runtime);
        std::shared_ptr<menu::MapSnapshot> made;
        const uint32_t options = rd32(rdram, kOptions);
        if (call.ready() && vcs_guest::inRam(options, 0x80u) && vcs_guest::inRam(rd32(rdram, kRadar), 0x1B10u))
        {
            for (const Job &job : jobs)
                switch (job.kind)
                {
                case Job::SetTarget: setTarget(rdram, call, job.x, job.y); break;
                case Job::ClearTarget: clearTarget(rdram, call); break;
                case Job::ShowKind: rdram[options + kKindShown] = uint8_t(int8_t(std::clamp(job.value, -1, 2))); break;
                case Job::ShowEmpires: rdram[options + kEmpiresShown] = job.value ? 1 : 0; break;
                }
            made = Reader(rdram, &call).read();
        }
        else
            made = std::make_shared<menu::MapSnapshot>();
        if (call.stopping())
            return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_asked) // asked again meanwhile: the next frame's
            g_snapshot = std::move(made);
        return true;
    }
}

namespace vcs::menu
{
    const std::string &MapSnapshot::zoneAt(float x, float y) const // FUN_00367C98, at the height the game asks for
    {
        const float p[3] = {x, y, 25};
        auto inside = [&](const MapZone &z) {
            for (int a = 0; a < 3; ++a)
                if (p[a] < z.low[a] || p[a] > z.high[a])
                    return false;
            return true;
        };
        int found = -1;
        if (!zones.empty() && inside(zones[0]))
        {
            found = zones[0].type ? 0 : -1;
            for (int at = zones[0].child, steps = 0; at >= 0 && steps < 2000; ++steps)
            {
                const MapZone &z = zones[size_t(at)];
                if (!inside(z))
                    at = z.next;
                else
                {
                    if (!z.type)
                        found = at;
                    at = z.child;
                }
            }
        }
        return found >= 0 && !zones[size_t(found)].name.empty() ? zones[size_t(found)].name : city;
    }
}
