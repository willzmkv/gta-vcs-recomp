// Executions (vcs_executions.h; docs/game-internals.md 12l).
//
// San Andreas's bone numbers and bone spaces are Vice City Stories' too, so the mod's keys are used as they are: a bone's
// rotation is relative to its parent's, the root's to the ped. The pose is written over the ped's world matrices right before
// each use (PreRender, Render), so the weapon in the hand, the shadow and dismemberment see it as if the game had made it.
#include "game/vcs_executions.h"

#include "game/vcs_gore.h"
#include "game/vcs_ped_bones.h"
#include "game/vcs_sound.h"
#include "game/vcs_trainer.h"
#include "mods/modloader.h"
#include "runtime/ps2_control.h"
#include "settings/settings.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace vcs::executions
{
    namespace
    {
        namespace fs = std::filesystem;
        using namespace vcs::ped;

        constexpr uint32_t kInflictDamage = 0x001D7940u, kRemoveBodyPart = 0x001D8C20u, kPreRender = 0x00200660u,
                           kEntityRender = 0x003C3E58u;
        constexpr uint32_t kProcessLineOfSight = 0x001908C0u; // CWorld: (from, to, colpoint, entity *, buildings, vehicles, peds, objects, ...)
        constexpr uint32_t kPlayer = 0x004E4910u, kTimeMs = 0x004CD104u, kPedPool = 0x00487A94u, kPedSize = 0xD20u;
        constexpr float kReach = 1.7f, kChargeReach = 3.0f;
        constexpr float kPi = 3.14159265f;

        // ---- The mod's files -------------------------------------------------------------------------------------------

        struct Key
        {
            float time;
            float q[4];
            Vec move;
        };
        struct Animation
        {
            std::unordered_map<int, std::vector<Key>> bones;
            std::vector<std::pair<float, float>> path; // the root's way over the ground, `rate` places a second
            float rate = 30.0f;
        };

        std::string lower(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        }
        std::string trimmed(const std::string &s)
        {
            const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
            return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        }

        using Section = std::map<std::string, std::string>;
        using Ini = std::map<std::string, Section>; // names in lower case
        Ini readIni(const fs::path &path)
        {
            Ini ini;
            std::ifstream in(path);
            std::string line, section;
            while (std::getline(in, line))
            {
                line = trimmed(line);
                if (line.empty() || line[0] == ';')
                    continue;
                if (line[0] == '[')
                    section = lower(line.substr(1, line.find(']') - 1));
                else if (const size_t eq = line.find('='); eq != std::string::npos)
                    ini[section][lower(trimmed(line.substr(0, eq)))] = trimmed(line.substr(eq + 1));
            }
            return ini;
        }
        std::vector<float> numbers(const std::string &s)
        {
            std::vector<float> out;
            std::istringstream in(s);
            for (std::string word; in >> word;)
                out.push_back(std::strtof(word.c_str(), nullptr));
            return out;
        }

        std::vector<uint8_t> readFile(const fs::path &path)
        {
            std::ifstream in(path, std::ios::binary);
            return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        }
        template <class T> bool take(const std::vector<uint8_t> &d, size_t at, T &v)
        {
            if (at > d.size() || d.size() - at < sizeof(T))
                return false;
            std::memcpy(&v, d.data() + at, sizeof(T));
            return true;
        }
        // San Andreas's ANP3: keys of a rotation (x, y, z, w / 4096), a time (/ 60) and, for the root, a place (/ 1024) of
        // which the mod only fills in the height.
        bool readIfp(const fs::path &path, std::unordered_map<std::string, Animation> &out)
        {
            const std::vector<uint8_t> d = readFile(path);
            int32_t count = 0;
            if (d.size() < 36 || std::memcmp(d.data(), "ANP3", 4) || !take(d, 32, count))
                return false;
            size_t at = 36;
            for (int32_t a = 0; a < count; ++a)
            {
                int32_t bones = 0;
                if (!take(d, at + 24, bones))
                    return false;
                const char *raw = reinterpret_cast<const char *>(d.data() + at);
                Animation &animation = out[lower(std::string(raw, strnlen(raw, 24)))];
                at += 36;
                for (int32_t b = 0; b < bones; ++b)
                {
                    int32_t head[3]; // kind, keys, bone
                    if (!take(d, at + 24, head) || (head[0] != 3 && head[0] != 4) || head[1] < 0)
                        return false;
                    at += 36;
                    const size_t size = head[0] == 4 ? 16 : 10;
                    if (at > d.size() || static_cast<size_t>(head[1]) > (d.size() - at) / size)
                        return false;
                    std::vector<Key> &keys = animation.bones[head[2]];
                    for (int32_t k = 0; k < head[1]; ++k, at += size)
                    {
                        int16_t v[8] = {};
                        std::memcpy(v, d.data() + at, size);
                        Key key{v[4] / 60.0f, {v[0] / 4096.0f, v[1] / 4096.0f, v[2] / 4096.0f, v[3] / 4096.0f}, {}};
                        if (head[0] == 4)
                            key.move = {v[5] / 1024.0f, v[6] / 1024.0f, v[7] / 1024.0f};
                        keys.push_back(key);
                    }
                }
            }
            return true;
        }

        // The mod's .root: where the root is over the ground, for the animations of the .ifp.
        bool readPaths(const fs::path &path, std::unordered_map<std::string, Animation> &animations)
        {
            const std::vector<uint8_t> d = readFile(path);
            uint32_t count = 0;
            if (d.size() < 8 || std::memcmp(d.data(), "MHR1", 4) || !take(d, 4, count))
                return false;
            size_t at = 8;
            for (uint32_t a = 0; a < count; ++a)
            {
                uint32_t places = 0;
                float rate = 0;
                if (!take(d, at + 24, places) || !take(d, at + 28, rate) || places > (d.size() - at - 32) / 8u || !(rate > 1.0f))
                    return false;
                const char *raw = reinterpret_cast<const char *>(d.data() + at);
                const auto it = animations.find(lower(std::string(raw, strnlen(raw, 24))));
                at += 32;
                if (it != animations.end())
                {
                    it->second.rate = rate;
                    it->second.path.resize(places);
                    std::memcpy(it->second.path.data(), d.data() + at, places * 8u);
                }
                at += places * 8u;
            }
            return true;
        }

        struct Set // manhunt/ or manhunt2/
        {
            fs::path folder;
            std::unordered_map<std::string, Animation> animations;
            Ini executions, cameras;
            float behind = 0.9f;
        };
        std::unique_ptr<Set> g_sets[2];
        bool g_looked = false;
        std::atomic<bool> g_missing{false}; // looked, and there is no mod

        std::unique_ptr<Set> readSet(const fs::path &folder, const std::string &name)
        {
            auto set = std::make_unique<Set>();
            set->folder = folder;
            set->executions = readIni(folder / "executions.ini");
            set->cameras = readIni(folder / "cameras.ini");
            if (set->executions.empty() || !readIfp(folder / (name + ".ifp"), set->animations) ||
                !readPaths(folder / (name + ".root"), set->animations))
            {
                std::fprintf(stderr, "[executions] a folder of the mod is not complete or not readable\n");
                return nullptr;
            }
            if (const float behind = std::strtof(set->executions["general"]["behind"].c_str(), nullptr); behind > 0.3f && behind < 2.0f)
                set->behind = behind;
            return set;
        }

        // The mod's folders, wherever the player's copy has them inside modloader/ (a download holds them in Install/).
        void look()
        {
            if (std::exchange(g_looked, true))
                return;
            const char *env = std::getenv("VCS_EXECUTIONS_DIR");
            const fs::path root = env && *env ? fs::u8path(env) : vcs::mods::root();
            std::error_code ec;
            for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
            {
                std::error_code e;
                if (it.depth() >= 3)
                    it.disable_recursion_pending();
                if (!it->is_directory(e))
                    continue;
                const std::string name = lower(it->path().filename().string());
                if (name[0] == '.')
                    it.disable_recursion_pending(); // Mod Loader's way of hiding one
                else if (name == "manhunt" && !g_sets[0])
                    g_sets[0] = readSet(it->path(), "mhexec");
                else if (name == "manhunt2" && !g_sets[1])
                    g_sets[1] = readSet(it->path(), "mh2exec");
            }
            std::fprintf(stderr, "[executions] Manhunt: %s, Manhunt 2: %s\n", g_sets[0] ? "found" : "missing", g_sets[1] ? "found" : "missing");
            g_missing.store(!g_sets[0] && !g_sets[1], std::memory_order_relaxed);
        }

        // 16-bit mono, as all of the mod's are
        std::shared_ptr<std::vector<int16_t>> readWav(const fs::path &path, uint32_t &rate)
        {
            const std::vector<uint8_t> d = readFile(path);
            uint16_t channels = 0, bits = 0;
            if (d.size() < 12 || std::memcmp(d.data(), "RIFF", 4))
                return nullptr;
            for (size_t at = 12; at + 8 <= d.size();)
            {
                uint32_t size = 0;
                take(d, at + 4, size);
                size = static_cast<uint32_t>(std::min<size_t>(size, d.size() - at - 8));
                if (!std::memcmp(d.data() + at, "fmt ", 4) && size >= 16)
                {
                    take(d, at + 10, channels);
                    take(d, at + 12, rate);
                    take(d, at + 22, bits);
                }
                else if (!std::memcmp(d.data() + at, "data", 4))
                {
                    if (channels != 1 || bits != 16 || rate < 8000 || rate > 96000)
                        return nullptr;
                    auto pcm = std::make_shared<std::vector<int16_t>>(size / 2u);
                    std::memcpy(pcm->data(), d.data() + at + 8, pcm->size() * 2u);
                    return pcm;
                }
                at += 8u + size + (size & 1u);
            }
            return nullptr;
        }

        // The execution of each of the game's weapons: which of the two games', and its section there.
        struct WeaponClass
        {
            int weapon, set;
            const char *name;
        };
        constexpr WeaponClass kClasses[] = {
            {2, 1, "SHARD"},          {3, 1, "BAT"},             {4, 1, "SMALL_BAT"},  {5, 1, "SHARD"},     {6, 0, "Bat"},
            {7, 1, "FIREAXE"},        {8, 0, "Crowbar"},         {9, 0, "Cleaver"},    {10, 1, "KATANA"},   {11, 0, "Chainsaw"},
            {19, 1, "1HFIREARM"},     {20, 1, "6SHOOTER"},       {21, 1, "SHOTGUN"},   {22, 1, "SHOTGUN"},  {23, 1, "SHOTGUN"},
            {24, 1, "UZI"},           {25, 1, "UZI"},            {26, 1, "UZI"},       {27, 1, "UZI"},      {28, 1, "ASSAULTRIFLE"},
            {29, 1, "ASSAULTRIFLE"},  {30, 1, "2HFIREARM"},      {31, 1, "2HFIREARM"}, {34, 1, "ASSAULTRIFLE"},
        };
        const WeaponClass *classOf(uint32_t weapon)
        {
            for (const WeaponClass &c : kClasses)
                if (static_cast<uint32_t>(c.weapon) == weapon && g_sets[c.set])
                    return &c;
            return nullptr;
        }

        // ---- Poses -----------------------------------------------------------------------------------------------------

        struct Matrix // rows, as the game's: right, forward, up
        {
            Vec row[3];
        };
        Vec times(Vec v, const Matrix &m) { return m.row[0] * v.x + m.row[1] * v.y + m.row[2] * v.z; }
        Matrix times(const Matrix &a, const Matrix &b) { return {{times(a.row[0], b), times(a.row[1], b), times(a.row[2], b)}}; }
        Matrix rotation(const float *q)
        {
            const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
            if (n < 1e-4f)
                return {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
            const float x = q[0] / n, y = q[1] / n, z = q[2] / n, w = q[3] / n;
            return {{{1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w)},
                     {2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w)},
                     {2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)}}};
        }
        Matrix facing(float heading)
        {
            const float c = std::cos(heading), s = std::sin(heading);
            return {{{c, s, 0}, {-s, c, 0}, {0, 0, 1}}};
        }
        void sample(const std::vector<Key> &keys, float time, Matrix &turn, Vec &move)
        {
            const auto next = std::upper_bound(keys.begin(), keys.end(), time, [](float t, const Key &k) { return t < k.time; });
            const Key &b = next == keys.end() ? keys.back() : *next, &a = next == keys.begin() ? b : *(next - 1);
            const float t = b.time > a.time ? std::clamp((time - a.time) / (b.time - a.time), 0.0f, 1.0f) : 0.0f;
            const float same = a.q[0] * b.q[0] + a.q[1] * b.q[1] + a.q[2] * b.q[2] + a.q[3] * b.q[3] < 0 ? -1.0f : 1.0f;
            float q[4];
            for (int i = 0; i < 4; ++i)
                q[i] = a.q[i] * (1 - t) + b.q[i] * t * same;
            turn = rotation(q);
            move = a.move * (1 - t) + b.move * t;
        }

        struct Actor
        {
            uint32_t ped = 0, model = 0;
            int owner = 0; // the pool's flag byte: another ped in the same place has another
            const Animation *animation = nullptr;
            float seconds = 0;    // how long it moves; it keeps its last pose after
            uint32_t since = 0;   // the game's clock
            Vec origin;           // the ped's place in the animation's space, for the root's keys
            float heading = 0;
            Vec end;              // where the ped is left
            bool left = false;    // it has been put there; what moves it from then on moves the pose
            Skeleton bones;
            std::vector<Vec> joints; // each bone's place in its parent
            std::vector<Matrix> rest;
            std::vector<std::pair<Matrix, Vec>> pose;
        };

        uint32_t now(const uint8_t *ram) { return rd32(ram, kTimeMs); }
        uint32_t stateOf(const uint8_t *ram, uint32_t ped) { return rd32(ram, ped + 0x8C4u); }
        bool dying(const uint8_t *ram, uint32_t ped) { return stateOf(ram, ped) == 0x39u || stateOf(ram, ped) == 0x3Au; }
        int ownerOf(const uint8_t *ram, uint32_t ped)
        {
            const uint32_t pool = rd32(ram, kPedPool);
            return rd8(ram, rd32(ram, pool + 4u) + (ped - rd32(ram, pool)) / kPedSize);
        }
        bool pedInPool(const uint8_t *ram, uint32_t ped)
        {
            const uint32_t pool = rd32(ram, kPedPool), first = rd32(ram, pool), size = rd32(ram, pool + 8u);
            return ped >= first && (ped - first) % kPedSize == 0 && (ped - first) / kPedSize < size && !(ownerOf(ram, ped) & 0x80);
        }
        bool same(const uint8_t *ram, const Actor &a)
        {
            return a.ped && ownerOf(ram, a.ped) == a.owner && rd16(ram, a.ped + 0x56u) == a.model;
        }

        bool cast(const uint8_t *ram, Actor &a, uint32_t ped)
        {
            a.ped = ped;
            a.owner = ownerOf(ram, ped);
            a.model = rd16(ram, ped + 0x56u);
            a.since = now(ram);
            if (!readSkeleton(ram, ped, a.bones))
                return false;
            for (uint32_t i = 0; i < a.bones.count; ++i)
            {
                const uint32_t m = a.bones.matrices + i * 64u, p = a.bones.matrices + a.bones.parent[i] * 64u;
                Matrix own{{vecAt(ram, m), vecAt(ram, m + 16u), vecAt(ram, m + 32u)}};
                const Matrix up{{vecAt(ram, p), vecAt(ram, p + 16u), vecAt(ram, p + 32u)}};
                const Vec d = i ? vecAt(ram, m + 48u) - vecAt(ram, p + 48u) : Vec{};
                a.joints.push_back({dot(d, up.row[0]), dot(d, up.row[1]), dot(d, up.row[2])});
                if (i)
                    for (Vec &r : own.row)
                        r = {dot(r, up.row[0]), dot(r, up.row[1]), dot(r, up.row[2])};
                a.rest.push_back(own);
            }
            a.pose.resize(a.bones.count);
            return true;
        }

        float age(const uint8_t *ram, const Actor &a) { return static_cast<float>(now(ram) - a.since) * 0.001f; }

        void work(const uint8_t *ram, Actor &a)
        {
            const float time = std::min(age(ram, a), a.seconds);
            for (uint32_t i = 0; i < a.bones.count; ++i)
            {
                Matrix turn = a.rest[i];
                Vec move;
                // The jaw and the fingers stay the game's: here they are bones of another make, which San Andreas's keys (the same in
                // every animation) would pull out of the face and the hand.
                const uint8_t bone = a.bones.id[i];
                const bool own = bone == 6 || bone == 25 || bone == 35;
                if (const auto it = a.animation->bones.find(bone); it != a.animation->bones.end() && !own && !it->second.empty())
                    sample(it->second, time, turn, move);
                if (!i)
                {
                    if (const auto &path = a.animation->path; !path.empty())
                    {
                        const float at = std::min(time * a.animation->rate, static_cast<float>(path.size() - 1));
                        const size_t k = static_cast<size_t>(at), n = std::min(k + 1, path.size() - 1);
                        const float t = at - static_cast<float>(k);
                        move.x = path[k].first * (1 - t) + path[n].first * t;
                        move.y = path[k].second * (1 - t) + path[n].second * t;
                    }
                    const Matrix world = facing(a.heading);
                    a.pose[0] = {times(turn, world), a.origin + times(move, world)};
                    continue;
                }
                const auto &[parent, at] = a.pose[a.bones.parent[i]];
                a.pose[i] = {times(turn, parent), at + times(a.joints[i], parent)};
            }
        }

        void write(uint8_t *ram, const Actor &a)
        {
            Skeleton s;
            if (!readSkeleton(ram, a.ped, s) || s.count != a.bones.count)
                return;
            Vec moved; // a body that something drags along afterwards takes its pose with it
            if (a.left)
                if (const Vec d = vecAt(ram, a.ped + 0x30u) - a.end; dot(d, d) > 0.09f)
                    moved = d;
            // a head that is gone: its bones shrunk into the neck, as the game's PreRender does
            const int head = (rd32(ram, a.ped + 0x1C8u) & 0x400000u) ? s.index(5) : -1;
            for (uint32_t i = 0; i < s.count; ++i)
            {
                const uint32_t m = s.matrices + i * 64u;
                const bool gone = head >= 0 && i >= static_cast<uint32_t>(head) && s.under(i, static_cast<uint32_t>(head));
                for (uint32_t r = 0; r < 3; ++r)
                    putVec(ram, m + r * 16u, gone ? Vec{} : a.pose[i].first.row[r]);
                putVec(ram, m + 48u, a.pose[gone ? static_cast<size_t>(head) : i].second + moved);
            }
        }

        // The ped itself: where the game thinks he stands.
        void stand(uint8_t *ram, uint32_t ped, Vec at, float heading)
        {
            const Matrix m = facing(heading);
            for (uint32_t r = 0; r < 3; ++r)
                putVec(ram, ped + r * 16u, m.row[r]);
            putVec(ram, ped + 0x30u, at);
            putVec(ram, ped + 0x140u, {}); // his speed
            wrf(ram, ped + 0x8E0u, heading);
            wrf(ram, ped + 0x8E4u, heading);
        }

        // ---- One execution ---------------------------------------------------------------------------------------------

        struct Burst
        {
            float time;
            bool attacker;
            int bone;
            Vec at, direction;
        };
        struct CameraKey
        {
            float time;
            Vec from, to;
            float fov, roll, clear;
        };
        struct Playing
        {
            Actor player;
            Vec origin, playerEnd;
            float heading = 0, seconds = 0, killAt = 0, headAt = -1;
            uint32_t victim = 0, weapon = 0, lastTime = 0;
            bool killed = false, headless = false;
            std::vector<Burst> bursts;
            size_t burst = 0;
            std::vector<CameraKey> shots;
            Vec stood; // where the player was put last: somewhere else = the game moved him
        };
        std::unique_ptr<Playing> g_play;
        std::unordered_map<uint32_t, Actor> g_victims; // by ped (the pool's places: bounded); kept while the body lies there
        std::minstd_rand g_random{20031119u};
        Shot g_shot;

        std::atomic<bool> g_on{true}, g_playing{false}, g_ready{false}, g_strike{false}, g_held{false};
        std::atomic<int> g_count{0}, g_level{0};
        struct Ask
        {
            uint32_t ped = 0, weapon = 0;
            int level = 0;
        };
        std::mutex g_askMutex;
        Ask g_ask; // the "execute" command

        std::vector<Burst> readBursts(const std::string &text)
        {
            std::vector<Burst> out;
            std::istringstream in(text);
            for (std::string one; std::getline(in, one, ';');)
            {
                Burst b{};
                char who = 0, kind[16] = {};
                if (std::sscanf(one.c_str(), "%f %c %d %15s %f %f %f %f %f %f", &b.time, &who, &b.bone, kind, &b.at.x, &b.at.y, &b.at.z,
                                &b.direction.x, &b.direction.y, &b.direction.z) != 10 || std::strcmp(kind, "blood"))
                    continue;
                b.attacker = who == 'a';
                out.push_back(b);
            }
            std::stable_sort(out.begin(), out.end(), [](const Burst &a, const Burst &b) { return a.time < b.time; });
            return out;
        }

        // How much of the way from the look-at point to the camera is free (0..1).
        float clearWay(Caller &call, uint8_t *ram, Vec to, Vec from)
        {
            const uint32_t item = call.item();
            putVec(ram, item, to);
            putVec(ram, item + 0x10u, from);
            vcs_guest::wr32(ram, item + 0x20u, 0u);
            const bool ok = call(kProcessLineOfSight, [&](R5900Context *c) {
                SET_GPR_U32(c, 4, item);
                SET_GPR_U32(c, 5, item + 0x10u);
                SET_GPR_U32(c, 6, item + 0x30u);
                SET_GPR_U32(c, 7, item + 0x20u);
                SET_GPR_U32(c, 8, 1);
                SET_GPR_U32(c, 9, 1);
                SET_GPR_U32(c, 10, 0);
                SET_GPR_U32(c, 11, 1);
                for (uint32_t a = 0; a < 0x30u; a += 4u)
                    vcs_guest::wr32(ram, GPR_U32(c, 29) + a, 0u);
            });
            if (!ok || !(call.result & 0xFFu))
                return 1.0f;
            const Vec hit = vecAt(ram, item + 0x30u) - to, way = from - to;
            const float length = std::sqrt(dot(way, way));
            return length > 0.01f ? std::clamp((std::sqrt(dot(hit, hit)) - 0.12f) / length, 0.0f, 1.0f) : 1.0f;
        }

        // One of the stage's camera tracks whose shots are all free, by chance; else the freest; none at all in too tight a place.
        void pickCamera(Caller &call, uint8_t *ram, const Set &set, const std::string &stage, Playing &p)
        {
            const auto it = set.cameras.find(stage);
            if (it == set.cameras.end())
                return;
            const auto value = [&](const std::string &key) {
                const auto v = it->second.find(key);
                return v == it->second.end() ? std::vector<float>() : numbers(v->second);
            };
            const Matrix world = facing(p.heading);
            const std::vector<float> count = value("tracks");
            float best = 0.25f;
            for (int t = 1; !count.empty() && t <= static_cast<int>(count[0]); ++t)
            {
                std::vector<CameraKey> shots;
                float score = 1.0f + static_cast<float>(g_random() % 1000u) * 0.001f;
                for (int k = 1;; ++k)
                {
                    const std::vector<float> v = value("t" + std::to_string(t) + "k" + std::to_string(k));
                    if (v.size() < 11)
                        break;
                    CameraKey s{v[0], p.origin + times(Vec{v[2], v[3], v[4]}, world), p.origin + times(Vec{v[5], v[6], v[7]}, world), v[8], v[9], v[10]};
                    const float clear = clearWay(call, ram, s.to, s.from);
                    if (!call.ok())
                        return;
                    if (clear < s.clear)
                        score = std::min(score, clear);
                    s.from = s.to + (s.from - s.to) * clear;
                    shots.push_back(s);
                }
                if (!shots.empty() && score > best)
                {
                    best = score;
                    p.shots = std::move(shots);
                }
            }
        }

        bool begin(Caller &call, uint8_t *ram, uint32_t victim, uint32_t weapon, int level)
        {
            const uint32_t ped = rd32(ram, kPlayer);
            const WeaponClass *c = classOf(weapon);
            if (!c || g_play)
                return false;
            Set &set = *g_sets[c->set];
            const std::string name = lower(c->name);
            Section &e = set.executions[name];
            const std::string l = "l" + std::to_string(level);
            const auto mine = set.animations.find(lower(e[l + "player"])), theirs = set.animations.find(lower(e[l + "victim"]));
            if (mine == set.animations.end() || theirs == set.animations.end())
            {
                std::fprintf(stderr, "[executions] no animation for %s level %d\n", name.c_str(), level);
                return false;
            }
            const auto number = [&](const char *key, float otherwise) {
                const std::vector<float> v = numbers(e[l + key]);
                return v.empty() ? otherwise : v[0];
            };
            auto p = std::make_unique<Playing>();
            Actor v;
            if (!cast(ram, p->player, ped) || !cast(ram, v, victim))
                return false;
            p->victim = victim;
            p->weapon = weapon;
            p->origin = vecAt(ram, victim + 0x30u);
            p->heading = rdf(ram, victim + 0x8E0u);
            const Matrix world = facing(p->heading);
            p->lastTime = now(ram);
            p->seconds = number("duration", 3.0f);
            p->killAt = p->seconds;
            for (const char *key : {"gone", "headsever", "headexplode"})
                p->killAt = std::min(p->killAt, number(key, p->killAt));
            p->headAt = number("headsever", number("headexplode", -1.0f));
            p->bursts = readBursts(e[l + "bursts"]);

            p->player.animation = &mine->second;
            p->player.seconds = p->seconds;
            p->player.origin = p->origin + times(Vec{0, -set.behind, 0}, world);
            p->player.heading = v.heading = p->heading;
            v.animation = &theirs->second;
            v.seconds = number("victimduration", p->seconds);
            v.origin = p->origin;
            const std::vector<float> pe = numbers(e[l + "playerend"]), ve = numbers(e[l + "victimend"]);
            p->playerEnd = p->player.origin + times(pe.size() > 1 ? Vec{pe[0], pe[1], 0} : Vec{}, world);
            v.end = p->origin + times(ve.size() > 1 ? Vec{ve[0], ve[1], 0} : Vec{}, world);

            pickCamera(call, ram, set, name + "_" + std::to_string(level), *p);
            if (!call.ok())
                return false;
            p->stood = p->player.origin;
            stand(ram, ped, p->stood, p->heading);
            uint32_t rate = 44100;
            const float volume = numbers(set.executions["general"]["trackvolume"]).empty()
                                     ? 1.0f
                                     : numbers(set.executions["general"]["trackvolume"])[0] * 0.001f;
            const auto pcm = readWav(set.folder / "sounds" / (e[l + "sound"] + ".wav"), rate);
            if (pcm)
                vcs::playGameSound(pcm, rate, volume);
            g_victims[victim] = std::move(v);
            g_play = std::move(p);
            g_playing.store(true, std::memory_order_relaxed);
            g_count.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "[executions] %s level %d (weapon %u), %zu shots%s\n", name.c_str(), level, weapon,
                         g_play->shots.size(), pcm ? "" : ", no sound");
            return true;
        }

        void stop(bool finished)
        {
            if (!g_play)
                return;
            if (!g_play->killed)
                g_victims.erase(g_play->victim); // let go: he goes on as he was
            if (!finished)
            {
                vcs::playGameSound(nullptr, 0, 0);
                std::fprintf(stderr, "[executions] broken off\n");
            }
            g_play.reset();
            g_playing.store(false, std::memory_order_relaxed);
        }

        void hurt(Caller &call, uint8_t *ram, Playing &p, float time)
        {
            if (!p.killed && time >= p.killAt)
            {
                p.killed = true;
                // no critical hits (the scripts' own flag): what comes off is what the execution takes off
                vcs_guest::wr32(ram, p.victim + 0x1D0u, rd32(ram, p.victim + 0x1D0u) | 0x200u);
                if (!call(kInflictDamage, [&](R5900Context *c) {
                        SET_GPR_U32(c, 4, p.victim);
                        SET_GPR_U32(c, 5, rd32(ram, kPlayer));
                        SET_GPR_U32(c, 6, p.weapon);
                        SET_GPR_U32(c, 7, 0);
                        SET_GPR_U32(c, 8, 0);
                        SET_GPR_U32(c, 9, 0);
                        c->f[12] = 1000.0f;
                    }))
                    return;
            }
            if (!p.headless && p.headAt >= 0 && time >= p.headAt)
            {
                p.headless = true;
                call(kRemoveBodyPart, [&](R5900Context *c) {
                    SET_GPR_U32(c, 4, p.victim);
                    SET_GPR_U32(c, 5, 2);
                    SET_GPR_U32(c, 6, 0);
                });
            }
        }

        // One step of what plays; false: it is over.
        bool step(Caller &call, uint8_t *ram)
        {
            Playing &p = *g_play;
            const uint32_t ped = rd32(ram, kPlayer);
            const auto it = g_victims.find(p.victim);
            const Vec away = vecAt(ram, ped + 0x30u) - p.stood;
            if (!g_on.load(std::memory_order_relaxed) || ped != p.player.ped || !same(ram, p.player) || it == g_victims.end() ||
                !same(ram, it->second) || now(ram) < p.lastTime || dying(ram, ped) || rd32(ram, ped + 0x480u) ||
                dot(away, away) > 9.0f || (!p.killed && dying(ram, p.victim)))
            {
                stop(false);
                return false;
            }
            Actor &v = it->second;
            const float time = age(ram, p.player);
            p.lastTime = now(ram);
            if (time >= p.seconds)
            {
                work(ram, v);
                write(ram, v);
                hurt(call, ram, p, p.seconds);
                if (!call.ok())
                    return false;
                // the way he looks at the end: the root's first row is his front
                work(ram, p.player);
                const Vec front = p.player.pose[0].first.row[0];
                stand(ram, ped, p.playerEnd, std::atan2(-front.x, front.y));
                stop(true);
                return false;
            }
            stand(ram, ped, p.stood, p.heading);
            work(ram, p.player);
            work(ram, v);
            write(ram, v); // a part comes off from where it is in the execution
            hurt(call, ram, p, time);
            for (; call.ok() && p.burst < p.bursts.size() && p.bursts[p.burst].time <= time; ++p.burst)
            {
                const Burst &b = p.bursts[p.burst];
                const Actor &a = b.attacker ? p.player : v;
                const int bone = a.bones.index(static_cast<uint8_t>(b.bone));
                if (bone < 0)
                    continue;
                const auto &[turn, at] = a.pose[static_cast<size_t>(bone)];
                const Vec from = at + times(b.at, turn), way = times(b.direction, turn);
                for (int i = 0; i < 6 && call.ok(); ++i)
                {
                    const auto odd = [] { return (static_cast<float>(g_random() % 1000u) * 0.001f - 0.5f) * 0.03f; };
                    blood(call, ram, 8u, from, way * (0.03f + 0.008f * static_cast<float>(i)) + Vec{odd(), odd(), odd()});
                }
            }
            return call.ok();
        }

        // The bodies: put where the animation leaves them, and forgotten with the ped.
        void bodies(uint8_t *ram)
        {
            for (auto it = g_victims.begin(); it != g_victims.end();)
            {
                Actor &a = it->second;
                const bool mine = g_play && g_play->victim == it->first;
                if (!mine && (!g_on.load(std::memory_order_relaxed) || !same(ram, a) || !dying(ram, a.ped)))
                {
                    it = g_victims.erase(it);
                    continue;
                }
                if (!a.left)
                {
                    work(ram, a);
                    // his own height: he falls like any other while the pose is ours
                    const float t = std::clamp(age(ram, a) / std::max(a.seconds, 0.1f), 0.0f, 1.0f);
                    const Vec at = a.origin + (a.end - a.origin) * t;
                    stand(ram, a.ped, at, a.heading);
                    if (age(ram, a) >= a.seconds && !mine)
                    {
                        a.left = true;
                        a.end = at;
                    }
                }
                ++it;
            }
        }

        // ---- The trigger -----------------------------------------------------------------------------------------------

        struct Aim
        {
            uint32_t ped = 0, since = 0;
            int level = 0;
        };
        Aim g_aim;

        uint32_t weaponOf(const uint8_t *ram, uint32_t ped) { return rd32(ram, ped + 0x578u + rd8(ram, ped + 0x789u) * 0x1Cu); }

        // Somebody in front of him, seen from behind, who has not noticed: walking, standing, going somewhere.
        uint32_t unaware(const uint8_t *ram, uint32_t player, float reach)
        {
            const Vec at = vecAt(ram, player + 0x30u);
            Vec front = vecAt(ram, player + 0x10u);
            if (const uint32_t target = rd32(ram, player + 0x820u)) // aiming, his body may be turned well away from it
                front = vecAt(ram, target + 0x30u) - at, front.z = 0, front = unit(front, {0, 1, 0});
            uint32_t best = 0;
            float nearest = reach;
            const uint32_t count = std::min<uint32_t>(rd16(ram, player + 0x77Au), 10u);
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t ped = rd32(ram, player + 0x6F8u + i * 4u);
                if (!pedInPool(ram, ped) || ped == player || rd32(ram, ped + 0x480u) || rd32(ram, ped + 0x8F4u) == 2u)
                    continue; // in a vehicle; a mission's
                const uint32_t state = stateOf(ram, ped);
                if (!((state >= 1u && state <= 7u) || state == 0xBu) || g_victims.count(ped))
                    continue;
                const Vec to = vecAt(ram, ped + 0x30u) - at;
                const float d = std::sqrt(to.x * to.x + to.y * to.y);
                const Vec his = vecAt(ram, ped + 0x10u);
                if (d > nearest || d < 0.2f || std::fabs(to.z) > 0.35f || (his.x * to.x + his.y * to.y) < 0.55f * d ||
                    (front.x * to.x + front.y * to.y) < 0.6f * d)
                    continue;
                nearest = d;
                best = ped;
            }
            return best;
        }

        void trigger(Caller &call, uint8_t *ram)
        {
            const uint32_t player = rd32(ram, kPlayer);
            const bool strike = g_strike.exchange(false, std::memory_order_relaxed);
            const uint32_t weapon = weaponOf(ram, player), state = stateOf(ram, player);
            uint32_t ped = 0;
            if (!rd32(ram, player + 0x480u) && !dying(ram, player) && state != 0x3Fu && state != 0x3Du && classOf(weapon))
                ped = unaware(ram, player, kChargeReach);
            const bool held = g_held.load(std::memory_order_relaxed);
            if (!ped || ped != g_aim.ped || !held)
                g_aim = {ped, now(ram), 1};
            const Set *set = ped ? g_sets[classOf(weapon)->set].get() : nullptr;
            if (set)
            {
                const auto hold = [&](const char *key, float otherwise) {
                    const auto s = set->executions.find("general");
                    const auto v = s->second.find(key);
                    return v == s->second.end() ? otherwise : std::strtof(v->second.c_str(), nullptr);
                };
                const float seconds = static_cast<float>(now(ram) - g_aim.since) * 0.001f;
                const int level = seconds >= hold("gruesomehold", 5.0f) ? 3 : seconds >= hold("violenthold", 2.0f) ? 2 : 1;
                if (level > g_aim.level)
                    vcs::playMenuSound(vcs::MenuSound::Move); // heard: the next level is reached
                g_aim.level = level;
            }
            const Vec d = ped ? vecAt(ram, ped + 0x30u) - vecAt(ram, player + 0x30u) : Vec{};
            const bool ready = set && held && d.x * d.x + d.y * d.y <= kReach * kReach;
            g_ready.store(ready, std::memory_order_relaxed);
            g_level.store(ped && held ? g_aim.level : 0, std::memory_order_relaxed);
            if (ready && strike)
                begin(call, ram, ped, weapon, g_aim.level);
        }

        void aimShot(const Playing &p, float time)
        {
            const CameraKey *k = &p.shots.front();
            for (const CameraKey &s : p.shots)
                if (s.time <= time)
                    k = &s;
            const Vec front = unit(k->to - k->from, {0, 1, 0}), right = unit(cross(front, {0, 0, 1}), {1, 0, 0});
            const float r = k->roll * kPi / 180.0f;
            const Vec up = cross(right, front) * std::cos(r) + right * std::sin(r);
            g_shot = {{k->from.x, k->from.y, k->from.z}, {front.x, front.y, front.z}, {up.x, up.y, up.z}, k->fov};
        }

        Fn g_preRender = nullptr, g_entityRender = nullptr;

        // At PreRender for what it reads (it works the bones out anew itself), at Render for the picture.
        template <uint32_t Address, Fn *Original> PS2_GUEST_CC void posed(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ped = GPR_U32(ctx, 4);
            if (ctx->pc == Address && !gore::drawingPart() && (g_play || !g_victims.empty()))
            {
                if (g_play && ped == g_play->player.ped)
                    write(ram, g_play->player);
                else if (const auto it = g_victims.find(ped); it != g_victims.end() && same(ram, it->second))
                    write(ram, it->second);
            }
            (*Original)(ram, ctx, runtime);
        }
    }

    bool playing() { return g_playing.load(std::memory_order_relaxed); }

    bool filterPad(uint16_t &buttons, uint16_t attack, bool aiming, uint16_t kept)
    {
        static std::atomic<bool> taken{false}, down{false};
        if (!g_on.load(std::memory_order_relaxed))
            return false;
        g_held.store(aiming, std::memory_order_relaxed);
        const bool pressed = (buttons & attack) != 0, fresh = pressed && !down.exchange(pressed, std::memory_order_relaxed);
        down.store(pressed, std::memory_order_relaxed);
        if (fresh && g_held.load(std::memory_order_relaxed) && g_ready.load(std::memory_order_relaxed) && !playing())
        {
            taken.store(true, std::memory_order_relaxed);
            g_strike.store(true, std::memory_order_relaxed);
        }
        if (!pressed && !playing())
            taken.store(false, std::memory_order_relaxed);
        if (taken.load(std::memory_order_relaxed))
            buttons &= static_cast<uint16_t>(~attack); // until it is let go: no blow of the game's before or after
        if (!playing())
            return false;
        buttons &= kept;
        return true;
    }

    const Shot *update(uint8_t *ram, R5900Context *ctx, PS2Runtime *runtime, bool &unwound)
    {
        if (!g_on.load(std::memory_order_relaxed) && !g_play && g_victims.empty())
            return nullptr;
        if (!rd32(ram, kPlayer))
        {
            stop(false);
            g_victims.clear();
            return nullptr;
        }
        if (g_on.load(std::memory_order_relaxed))
            look();
        Caller call(ram, ctx, runtime);
        Ask ask;
        {
            std::lock_guard<std::mutex> lock(g_askMutex);
            std::swap(ask, g_ask);
        }
        if (ask.ped && pedInPool(ram, ask.ped))
            begin(call, ram, ask.ped, ask.weapon ? ask.weapon : weaponOf(ram, rd32(ram, kPlayer)), std::clamp(ask.level, 1, 3));
        if (call.ok() && g_play)
            step(call, ram);
        else if (call.ok() && g_on.load(std::memory_order_relaxed))
            trigger(call, ram);
        unwound = !call.ok();
        if (unwound)
            return nullptr;
        bodies(ram);
        if (!g_play || g_play->shots.empty())
            return nullptr;
        aimShot(*g_play, age(ram, g_play->player));
        return &g_shot;
    }

    void registerSettings()
    {
        settings::Spec s;
        s.key = "enhance.executions";
        s.page = "Enhancements";
        s.section = "Combat";
        s.label = "Executions";
        s.help = "Aim at somebody from behind who has not noticed you, with a blade, a club or a gun, and attack: one of Manhunt's "
                 "executions. The longer you aim, the crueller: two seconds, five seconds. Without aiming, an ordinary attack. "
                 "Needs the San Andreas mod SA Ultra Violence: the launcher's Mods page installs it.";
        s.type = settings::Type::Toggle;
        s.defaultValue = 1;
        s.env = "VCS_EXECUTIONS";
        s.onChange = [](int v) {
            g_on.store(v != 0, std::memory_order_relaxed);
            if (v && g_missing.load(std::memory_order_relaxed)) // switched on in the menu; not at every start
                vcs::trainer::notify("Executions: the mod SA Ultra Violence is not in modloader/");
        };
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        vcs_hook::replace(runtime, kPreRender, &posed<kPreRender, &g_preRender>, g_preRender, "executions");
        vcs_hook::replace(runtime, kEntityRender, &posed<kEntityRender, &g_entityRender>, g_entityRender, "executions");
        // execute -> ok <started> <playing> <ready> <level>; execute <ped, hex> <weapon, 0: the one in hand> <level>: starts one
        // (tools/exec_check.py)
        ps2control::addCommand("execute", [](const std::string &args, ps2control::Reply reply) {
            Ask a;
            if (std::sscanf(args.c_str(), "%x %u %d", &a.ped, &a.weapon, &a.level) == 3)
            {
                std::lock_guard<std::mutex> lock(g_askMutex);
                g_ask = a;
            }
            reply("ok " + std::to_string(g_count.load()) + " " + std::to_string(playing()) + " " + std::to_string(g_ready.load()) + " " +
                  std::to_string(g_level.load()));
        });
    }
}
