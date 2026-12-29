// [vcs][sa] Sandboxed Lua 5.4 script engine for mods (see game/vcs_lua.h).
#include "game/vcs_lua.h"

#include "debug/rig.h"
#include "game/vcs_guest.h"
#include "game/vcs_lua_hud.h"
#include "game/vcs_modsettings.h"
#include "game/vcs_overlaysync.h"
#include "game/vcs_rwcheck.h"
#include "game/vcs_script.h"
#include "game/vcs_toolkeys.h"
#include "game/vcs_trainer.h"
#include "platform/platform.h"
#include "ps2_runtime.h"
#include "runtime/ps2_control.h"
#include "runtime/ps2_host_std.h"
#include "settings/settings.h"
#include "util/env.h"

#include <lua.hpp>
#include "../../third_party/stb/stb_image.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace vcs::lua
{
    namespace
    {
        constexpr size_t kMaxMemBytes = 64u * 1024u * 1024u; // 64 MB per mod
        constexpr int kWatchdogMs = 250;                      // 250 ms max unyielded run
        constexpr size_t kMaxLogLines = 128u;
        constexpr size_t kMaxWriteBytes = 2u * 1024u * 1024u;

        // Verified VCS SLUS-21590 addresses (game_info.cpp, vcs_trainer.cpp).
        constexpr uint32_t kPlayerPed = 0x004E4910u;
        constexpr uint32_t kPedPos = 0x30u;
        constexpr uint32_t kPedVehicle = 0x480u;
        constexpr uint32_t kPedHealth = 0x4E4u;
        constexpr uint32_t kPedArmour = 0x4E8u;
        constexpr uint32_t kPedWanted = 0x920u;
        constexpr uint32_t kPedWeapons = 0x578u, kPedWeaponSize = 0x1Cu, kPedWeaponSlots = 10u; // {type, state, clip, total ...}
        constexpr uint32_t kPedWeaponSlot = 0x789u;                                             // s8: the slot in use
        constexpr uint32_t kCarHealth = 0x278u;
        constexpr uint32_t kGameTimeMs = 0x004CD104u;
        constexpr uint32_t kTimeStep = 0x004CD110u;
        constexpr uint32_t kClockHours = 0x004CD148u;
        constexpr uint32_t kClockMinutes = 0x004CD149u;
        constexpr uint32_t kWeatherNow = 0x004CD29Eu; // CWeather::OldWeatherType (u16; game-internals.md 577, 4322)
        constexpr uint32_t kPlayerMoney = 0x004E49CCu; // CPlayerInfo money (i32; game_info.cpp:30)

        struct ExecContext
        {
            uint8_t *rdram = nullptr;
            R5900Context *ctx = nullptr;
            PS2Runtime *runtime = nullptr;
            uint32_t frame = 0;
            uint64_t hostMs = 0;
        };

        struct ModVm
        {
            std::string name;
            fs::path dir;
            fs::path scriptPath;
            fs::file_time_type lastMtime{};
            lua_State *L = nullptr;
            lua_State *co = nullptr;
            int coRef = LUA_NOREF;
            size_t memUsed = 0;
            size_t memLimit = kMaxMemBytes;
            std::chrono::steady_clock::time_point deadline{};
            bool running = false;
            bool faulted = false;
            uint64_t wakeAtMs = 0;
            std::string lastError;
            std::deque<std::string> logs;
            std::vector<int32_t> spawnedCars;
            ExecContext *exec = nullptr;

            void log(const std::string &line)
            {
                if (logs.size() >= kMaxLogLines)
                    logs.pop_front();
                logs.push_back(line);
                std::fprintf(stderr, "[lua:%s] %s\n", name.c_str(), line.c_str());
            }

            ~ModVm()
            {
                if (L)
                    lua_close(L);
            }
        };

        // Per-Lua-state allocator enforcing `memLimit` bytes.
        void *sandboxAlloc(void *ud, void *ptr, size_t osize, size_t nsize)
        {
            auto *vm = static_cast<ModVm *>(ud);
            const size_t oldBytes = ptr ? osize : 0u;
            if (nsize == 0u)
            {
                std::free(ptr);
                vm->memUsed = vm->memUsed >= oldBytes ? vm->memUsed - oldBytes : 0u;
                return nullptr;
            }
            if (nsize > oldBytes && vm->memUsed + (nsize - oldBytes) > vm->memLimit)
                return nullptr;
            void *p = std::realloc(ptr, nsize);
            if (p)
                vm->memUsed = vm->memUsed - oldBytes + nsize;
            return p;
        }

        void watchdogHook(lua_State *L, lua_Debug *)
        {
            void *ud = nullptr;
            lua_getallocf(L, &ud);
            auto *vm = static_cast<ModVm *>(ud);
            if (vm && ps2x::hostNow() > vm->deadline)
                luaL_error(L, "script watchdog timeout (>%d ms without yielding)", kWatchdogMs);
        }

        ModVm *vmOf(lua_State *L)
        {
            void *ud = nullptr;
            lua_getallocf(L, &ud);
            return static_cast<ModVm *>(ud);
        }

        std::string lower(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        }

        int keyCodeFromLua(lua_State *L, int idx)
        {
            if (lua_isinteger(L, idx))
                return static_cast<int>(lua_tointeger(L, idx));
            const char *s = lua_tostring(L, idx);
            if (!s || !*s)
                return 0;
            const std::string l = lower(s);
            if (l.size() == 1 && l[0] >= 'a' && l[0] <= 'z')
                return platform::KEY_A + (l[0] - 'a');
            if (l.size() == 1 && l[0] >= '0' && l[0] <= '9')
                return platform::KEY_ZERO + (l[0] - '0');
            if (l.size() >= 2 && l[0] == 'f')
            {
                const int n = std::atoi(l.c_str() + 1);
                if (n >= 1 && n <= 12)
                    return platform::KEY_F1 + (n - 1);
            }
            if (l == "space") return platform::KEY_SPACE;
            if (l == "enter" || l == "return") return platform::KEY_ENTER;
            if (l == "tab") return platform::KEY_TAB;
            if (l == "up") return platform::KEY_UP;
            if (l == "down") return platform::KEY_DOWN;
            if (l == "left") return platform::KEY_LEFT;
            if (l == "right") return platform::KEY_RIGHT;
            if (l == "shift" || l == "lshift") return platform::KEY_LEFT_SHIFT;
            if (l == "ctrl" || l == "lctrl") return platform::KEY_LEFT_CONTROL;
            if (l == "alt" || l == "lalt") return platform::KEY_LEFT_ALT;
            return 0;
        }

        // ---- Lua C API bindings -----------------------------------------------------------------------------------
        int l_print(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const int n = lua_gettop(L);
            std::string line;
            for (int i = 1; i <= n; ++i)
            {
                size_t len = 0;
                const char *s = luaL_tolstring(L, i, &len);
                if (i > 1)
                    line += '\t';
                if (s)
                    line.append(s, len);
                lua_pop(L, 1);
            }
            if (vm)
                vm->log(line);
            return 0;
        }

        int l_wait(lua_State *L)
        {
            const lua_Integer ms = std::max<lua_Integer>(0, luaL_optinteger(L, 1, 0));
            lua_pushinteger(L, ms);
            return lua_yield(L, 1);
        }

        // load(chunk [, name [, mode [, env]]]) for text only: Lua does not check bytecode, and a crafted chunk corrupts
        // the process's memory. A mod's "b" / "bt" mode is ignored; string.dump is removed with it.
        int l_load_text(lua_State *L)
        {
            const bool hasEnv = !lua_isnone(L, 4);
            lua_settop(L, 4);
            lua_pushliteral(L, "t");
            lua_replace(L, 3);
            if (!hasEnv)
                lua_settop(L, 3); // (a nil env would be the chunk's environment)
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_insert(L, 1);
            lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
            return lua_gettop(L);
        }

        // game.native(opcode, arg1, arg2, ...)
        int l_game_native(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec || !vm->exec->rdram)
                return luaL_error(L, "game.native requires an active game frame");
            const lua_Integer opVal = luaL_checkinteger(L, 1);
            if (opVal < 0 || opVal > 0xFFFF)
                return luaL_error(L, "invalid SCM opcode");
            std::vector<vcs::script::Arg> args;
            const int n = lua_gettop(L);
            for (int i = 2; i <= n; ++i)
            {
                if (lua_isinteger(L, i))
                    args.push_back(vcs::script::Arg::makeInt(static_cast<int32_t>(lua_tointeger(L, i))));
                else if (lua_isnumber(L, i))
                    args.push_back(vcs::script::Arg::makeFloat(static_cast<float>(lua_tonumber(L, i))));
                else if (lua_isboolean(L, i))
                    args.push_back(vcs::script::Arg::makeInt(lua_toboolean(L, i) ? 1 : 0));
                else if (lua_isstring(L, i))
                    args.push_back(vcs::script::Arg::makeString(lua_tostring(L, i)));
                else if (lua_istable(L, i))
                {
                    lua_getfield(L, i, "out");
                    const char *outKind = lua_tostring(L, -1);
                    if (outKind && std::strcmp(outKind, "float") == 0)
                        args.push_back(vcs::script::Arg::makeOutFloat());
                    else if (outKind)
                        args.push_back(vcs::script::Arg::makeOutInt());
                    else
                    {
                        lua_pop(L, 1);
                        lua_getfield(L, i, "player");
                        if (lua_toboolean(L, -1))
                            args.push_back(vcs::script::Arg::makePlayer());
                        else
                            args.push_back(vcs::script::Arg::makeInt(0));
                    }
                    lua_pop(L, 1);
                }
                else
                    args.push_back(vcs::script::Arg::makeInt(0));
            }
            vcs::script::Result res;
            if (!vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime,
                                               static_cast<uint16_t>(opVal), args, res))
            {
                lua_pushboolean(L, 0);
                lua_pushstring(L, res.error.c_str());
                return 2;
            }
            lua_pushboolean(L, res.cond ? 1 : 0);
            for (const auto &ov : res.outs)
            {
                if (ov.isFloat)
                    lua_pushnumber(L, ov.f);
                else
                    lua_pushinteger(L, ov.i);
            }
            return 1 + static_cast<int>(res.outs.size());
        }

        // ---- player.* ----
        int l_player_pos(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec || !vm->exec->rdram)
                return 0;
            const auto layout = vcs::rwcheck::activeGuestLayout();
            uint32_t ped = 0;
            if (!vcs_guest::readIn(vm->exec->rdram, kPlayerPed, ped, layout) || !vcs_guest::inRam(ped, 0x100u, layout))
                return 0;
            float x = 0, y = 0, z = 0;
            vcs_guest::readIn(vm->exec->rdram, ped + kPedPos, x, layout);
            vcs_guest::readIn(vm->exec->rdram, ped + kPedPos + 4u, y, layout);
            vcs_guest::readIn(vm->exec->rdram, ped + kPedPos + 8u, z, layout);
            lua_pushnumber(L, x);
            lua_pushnumber(L, y);
            lua_pushnumber(L, z);
            return 3;
        }

        int l_player_set_pos(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec || !vm->exec->rdram)
                return 0;
            const float x = static_cast<float>(luaL_checknumber(L, 1));
            const float y = static_cast<float>(luaL_checknumber(L, 2));
            const float z = static_cast<float>(luaL_checknumber(L, 3));
            vcs::script::Result res;
            vcs::script::execOnGameThread(
                vm->exec->rdram, vm->exec->ctx, vm->exec->runtime, vcs::script::op::kSetCharCoordinates,
                {vcs::script::Arg::makePlayer(), vcs::script::Arg::makeFloat(x), vcs::script::Arg::makeFloat(y),
                 vcs::script::Arg::makeFloat(z)},
                res);
            lua_pushboolean(L, res.ok ? 1 : 0);
            return 1;
        }

        int l_player_health(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const auto layout = vcs::rwcheck::activeGuestLayout();
            uint32_t ped = 0;
            float hp = 0.0f;
            if (vm && vm->exec && vm->exec->rdram && vcs_guest::readIn(vm->exec->rdram, kPlayerPed, ped, layout))
                vcs_guest::readIn(vm->exec->rdram, ped + kPedHealth, hp, layout);
            lua_pushnumber(L, hp);
            return 1;
        }

        int l_player_set_health(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const float hp = static_cast<float>(luaL_checknumber(L, 1));
            const auto layout = vcs::rwcheck::activeGuestLayout();
            uint32_t ped = 0;
            if (vm && vm->exec && vm->exec->rdram && vcs_guest::readIn(vm->exec->rdram, kPlayerPed, ped, layout) &&
                vcs_guest::inRam(ped, kPedHealth + 4u, layout))
                vcs_guest::wrf(vm->exec->rdram, ped + kPedHealth, std::clamp(hp, 0.0f, 1000.0f));
            return 0;
        }

        int l_player_armour(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const auto layout = vcs::rwcheck::activeGuestLayout();
            uint32_t ped = 0;
            float ar = 0.0f;
            if (vm && vm->exec && vm->exec->rdram && vcs_guest::readIn(vm->exec->rdram, kPlayerPed, ped, layout))
                vcs_guest::readIn(vm->exec->rdram, ped + kPedArmour, ar, layout);
            lua_pushnumber(L, ar);
            return 1;
        }

        int l_player_set_armour(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const float ar = static_cast<float>(luaL_checknumber(L, 1));
            const auto layout = vcs::rwcheck::activeGuestLayout();
            uint32_t ped = 0;
            if (vm && vm->exec && vm->exec->rdram && vcs_guest::readIn(vm->exec->rdram, kPlayerPed, ped, layout) &&
                vcs_guest::inRam(ped, kPedArmour + 4u, layout))
                vcs_guest::wrf(vm->exec->rdram, ped + kPedArmour, std::clamp(ar, 0.0f, 200.0f));
            return 0;
        }

        int l_player_in_vehicle(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const auto layout = vcs::rwcheck::activeGuestLayout();
            uint32_t ped = 0, veh = 0;
            if (vm && vm->exec && vm->exec->rdram && vcs_guest::readIn(vm->exec->rdram, kPlayerPed, ped, layout))
                vcs_guest::readIn(vm->exec->rdram, ped + kPedVehicle, veh, layout);
            lua_pushboolean(L, veh != 0u ? 1 : 0);
            return 1;
        }

        int l_player_vehicle(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec || !vm->exec->rdram)
                return 0;
            vcs::script::Result res;
            if (vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime,
                                              vcs::script::op::kStoreCarCharIsInNoSave,
                                              {vcs::script::Arg::makePlayer(), vcs::script::Arg::makeOutInt()}, res) &&
                res.ok && !res.outs.empty() && res.outs[0].i > 0)
            {
                lua_pushinteger(L, res.outs[0].i);
                return 1;
            }
            lua_pushnil(L);
            return 1;
        }

        int l_player_money(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const auto layout = vcs::rwcheck::activeGuestLayout();
            int32_t m = 0;
            if (vm && vm->exec && vm->exec->rdram)
                vcs_guest::readIn(vm->exec->rdram, kPlayerMoney, m, layout);
            lua_pushinteger(L, m);
            return 1;
        }

        int l_player_add_money(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const int32_t delta = static_cast<int32_t>(luaL_checkinteger(L, 1));
            if (vm && vm->exec && vm->exec->rdram)
            {
                vcs::script::Result res;
                vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime, vcs::script::op::kAddScore,
                                              {vcs::script::Arg::makePlayer(), vcs::script::Arg::makeInt(delta)}, res);
            }
            return 0;
        }

        int l_player_wanted(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            uint32_t ped = 0;
            int32_t level = 0;
            const auto layout = vcs_guest::defaultLayout();
            if (vm && vm->exec && vm->exec->rdram && vcs_guest::readIn(vm->exec->rdram, kPlayerPed, ped, layout) && ped)
                vcs_guest::readIn(vm->exec->rdram, ped + kPedWanted, level, layout);
            lua_pushinteger(L, level);
            return 1;
        }

        // type, slot, in the clip, in all (the clip included); nil without a player
        int l_player_weapon(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            uint32_t ped = 0;
            int8_t slot = -1;
            const auto layout = vcs_guest::defaultLayout();
            if (!vm || !vm->exec || !vm->exec->rdram || !vcs_guest::readIn(vm->exec->rdram, kPlayerPed, ped, layout) || !ped ||
                !vcs_guest::readIn(vm->exec->rdram, ped + kPedWeaponSlot, slot, layout) || slot < 0 ||
                static_cast<uint32_t>(slot) >= kPedWeaponSlots)
            {
                lua_pushnil(L);
                return 1;
            }
            const uint32_t at = ped + kPedWeapons + static_cast<uint32_t>(slot) * kPedWeaponSize;
            int32_t type = 0, clip = 0, total = 0;
            vcs_guest::readIn(vm->exec->rdram, at, type, layout);
            vcs_guest::readIn(vm->exec->rdram, at + 8u, clip, layout);
            vcs_guest::readIn(vm->exec->rdram, at + 12u, total, layout);
            for (const int32_t v : {type, static_cast<int32_t>(slot), clip, total})
                lua_pushinteger(L, v);
            return 4;
        }

        int l_player_set_wanted(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const int32_t stars = std::clamp<int32_t>(static_cast<int32_t>(luaL_checkinteger(L, 1)), 0, 6);
            if (vm && vm->exec && vm->exec->rdram)
            {
                vcs::script::Result res;
                if (stars == 0)
                    vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime,
                                                  vcs::script::op::kClearWantedLevel, {vcs::script::Arg::makePlayer()}, res);
                else
                    vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime,
                                                  vcs::script::op::kAlterWantedLevelNoDrop,
                                                  {vcs::script::Arg::makePlayer(), vcs::script::Arg::makeInt(stars)}, res);
            }
            return 0;
        }

        // ---- world / clock / weather / camera / vehicle / ped ----
        int l_world_time(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const auto layout = vcs::rwcheck::activeGuestLayout();
            uint8_t h = 0, m = 0;
            if (vm && vm->exec && vm->exec->rdram)
            {
                vcs_guest::readIn(vm->exec->rdram, kClockHours, h, layout);
                vcs_guest::readIn(vm->exec->rdram, kClockMinutes, m, layout);
            }
            lua_pushinteger(L, h);
            lua_pushinteger(L, m);
            return 2;
        }

        int l_world_set_time(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const int32_t h = std::clamp<int32_t>(static_cast<int32_t>(luaL_checkinteger(L, 1)), 0, 23);
            const int32_t m = std::clamp<int32_t>(static_cast<int32_t>(luaL_optinteger(L, 2, 0)), 0, 59);
            if (vm && vm->exec && vm->exec->rdram)
            {
                vcs::script::Result res;
                vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime, vcs::script::op::kSetTimeOfDay,
                                              {vcs::script::Arg::makeInt(h), vcs::script::Arg::makeInt(m)}, res);
            }
            return 0;
        }

        int l_weather_get(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const auto layout = vcs::rwcheck::activeGuestLayout();
            uint16_t w = 0;
            if (vm && vm->exec && vm->exec->rdram)
                vcs_guest::readIn(vm->exec->rdram, kWeatherNow, w, layout);
            lua_pushinteger(L, w);
            return 1;
        }

        int l_weather_set(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const int32_t w = static_cast<int32_t>(luaL_checkinteger(L, 1));
            if (vm && vm->exec && vm->exec->rdram)
            {
                vcs::script::Result res;
                vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime,
                                              vcs::script::op::kForceWeatherNow, {vcs::script::Arg::makeInt(w)}, res);
            }
            return 0;
        }

        int l_clock_ms(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const auto layout = vcs::rwcheck::activeGuestLayout();
            uint32_t ms = 0;
            if (vm && vm->exec && vm->exec->rdram)
                vcs_guest::readIn(vm->exec->rdram, kGameTimeMs, ms, layout);
            lua_pushinteger(L, ms);
            return 1;
        }

        int l_clock_dt(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const auto layout = vcs::rwcheck::activeGuestLayout();
            float step = 1.6667f;
            if (vm && vm->exec && vm->exec->rdram)
                vcs_guest::readIn(vm->exec->rdram, kTimeStep, step, layout);
            lua_pushnumber(L, step / 50.0);
            return 1;
        }

        int l_clock_frame(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            lua_pushinteger(L, (vm && vm->exec) ? vm->exec->frame : 0);
            return 1;
        }

        int l_camera_pos(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec || !vm->exec->rdram)
                return 0;
            const auto v = vcs::overlaysync::readLiveView(vm->exec->rdram);
            lua_pushnumber(L, v.pos[0]);
            lua_pushnumber(L, v.pos[1]);
            lua_pushnumber(L, v.pos[2]);
            return 3;
        }

        int l_camera_fwd(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec || !vm->exec->rdram)
                return 0;
            const auto v = vcs::overlaysync::readLiveView(vm->exec->rdram);
            lua_pushnumber(L, v.fwd[0]);
            lua_pushnumber(L, v.fwd[1]);
            lua_pushnumber(L, v.fwd[2]);
            return 3;
        }

        int l_camera_mode(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec || !vm->exec->rdram)
                return 0;
            lua_pushinteger(L, vcs::overlaysync::readLiveView(vm->exec->rdram).mode);
            return 1;
        }

        int l_vehicle_spawn(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec || !vm->exec->rdram)
                return 0;
            const int32_t model = static_cast<int32_t>(luaL_checkinteger(L, 1));
            const float x = static_cast<float>(luaL_checknumber(L, 2));
            const float y = static_cast<float>(luaL_checknumber(L, 3));
            const float z = static_cast<float>(luaL_checknumber(L, 4));
            vcs::script::Result reqRes;
            vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime, vcs::script::op::kRequestModel,
                                          {vcs::script::Arg::makeInt(model)}, reqRes);
            vcs::script::Result res;
            if (vcs::script::execOnGameThread(
                    vm->exec->rdram, vm->exec->ctx, vm->exec->runtime, vcs::script::op::kCreateCar,
                    {vcs::script::Arg::makeInt(model), vcs::script::Arg::makeFloat(x), vcs::script::Arg::makeFloat(y),
                     vcs::script::Arg::makeFloat(z), vcs::script::Arg::makeOutInt()},
                    res) &&
                res.ok && !res.outs.empty() && res.outs[0].i > 0)
            {
                vm->spawnedCars.push_back(res.outs[0].i);
                lua_pushinteger(L, res.outs[0].i);
                return 1;
            }
            lua_pushnil(L);
            return 1;
        }

        int l_vehicle_delete(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const int32_t handle = static_cast<int32_t>(luaL_checkinteger(L, 1));
            if (vm && vm->exec && vm->exec->rdram && handle > 0)
            {
                vcs::script::Result res;
                vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime,
                                              vcs::script::op::kMarkCarAsNoLongerNeeded, {vcs::script::Arg::makeInt(handle)},
                                              res);
                vm->spawnedCars.erase(std::remove(vm->spawnedCars.begin(), vm->spawnedCars.end(), handle),
                                      vm->spawnedCars.end());
            }
            return 0;
        }

        int l_vehicle_set_health(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const int32_t handle = static_cast<int32_t>(luaL_checkinteger(L, 1));
            const int32_t hp = static_cast<int32_t>(luaL_checkinteger(L, 2));
            if (vm && vm->exec && vm->exec->rdram && handle > 0)
            {
                vcs::script::Result res;
                vcs::script::execOnGameThread(vm->exec->rdram, vm->exec->ctx, vm->exec->runtime, vcs::script::op::kSetCarHealth,
                                              {vcs::script::Arg::makeInt(handle), vcs::script::Arg::makeInt(hp)}, res);
            }
            return 0;
        }

        int l_vehicle_pos(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const int32_t handle = static_cast<int32_t>(luaL_checkinteger(L, 1));
            if (!vm || !vm->exec || !vm->exec->rdram || handle <= 0)
                return 0;
            vcs::script::Result res;
            if (vcs::script::execOnGameThread(
                    vm->exec->rdram, vm->exec->ctx, vm->exec->runtime, vcs::script::op::kGetCarCoordinates,
                    {vcs::script::Arg::makeInt(handle), vcs::script::Arg::makeOutFloat(), vcs::script::Arg::makeOutFloat(),
                     vcs::script::Arg::makeOutFloat()},
                    res) &&
                res.ok && res.outs.size() == 3)
            {
                lua_pushnumber(L, res.outs[0].f);
                lua_pushnumber(L, res.outs[1].f);
                lua_pushnumber(L, res.outs[2].f);
                return 3;
            }
            return 0;
        }

        // ---- keys / pad ----
        int l_keys_down(lua_State *L)
        {
            const int k = keyCodeFromLua(L, 1);
            const bool down = k > 0 && !vcs::toolkeys::hiddenFromMods(k) &&
                              (platform::keyDown(k) || ps2control::keyDown(k));
            lua_pushboolean(L, down ? 1 : 0);
            return 1;
        }

        int l_keys_pressed(lua_State *L)
        {
            const int k = keyCodeFromLua(L, 1);
            const bool p = k > 0 && !vcs::toolkeys::hiddenFromMods(k) &&
                           (platform::keyPressed(k) || ps2control::keyPressed(k));
            lua_pushboolean(L, p ? 1 : 0);
            return 1;
        }

        int l_pad_down(lua_State *L)
        {
            const int b = static_cast<int>(luaL_checkinteger(L, 1));
            const bool down = b >= 0 && b < platform::GAMEPAD_BUTTON_COUNT &&
                              platform::gamepadButton(static_cast<platform::GamepadButton>(b));
            lua_pushboolean(L, down ? 1 : 0);
            return 1;
        }

        int l_pad_axis(lua_State *L)
        {
            const int a = static_cast<int>(luaL_checkinteger(L, 1));
            const float v = (a >= 0 && a < platform::AXIS_COUNT) ? platform::gamepadAxis(static_cast<platform::GamepadAxis>(a))
                                                                 : 0.0f;
            lua_pushnumber(L, v);
            return 1;
        }

        // ---- hud.* / ui.* ----
        int l_hud_toast(lua_State *L)
        {
            const char *msg = luaL_checkstring(L, 1);
            vcs::trainer::notifyScreenshot(msg);
            return 0;
        }

        bool resolveModPath(const fs::path &baseDir, const std::string &rel, bool forWrite, fs::path &out);

        // A file of the mod's own, as a whole path
        std::string modFile(lua_State *L, ModVm &vm, const char *rel)
        {
            fs::path p;
            if (!resolveModPath(vm.dir, rel, false, p))
                luaL_error(L, "hud: path outside mod folder");
            const std::u8string whole = p.generic_u8string();
            return {reinterpret_cast<const char *>(whole.data()), whole.size()};
        }

        // r, g, b, a, anchor and outline of the options table at `at`
        void itemOptions(lua_State *L, int at, vcs::luahud::Item &it)
        {
            it.size = 0.0f;
            if (!lua_istable(L, at))
                return;
            const std::pair<const char *, uint8_t *> bytes[] = {{"r", &it.r}, {"g", &it.g}, {"b", &it.b}, {"a", &it.a}};
            for (const auto &[key, value] : bytes)
            {
                lua_getfield(L, at, key);
                if (lua_isnumber(L, -1))
                    *value = static_cast<uint8_t>(std::clamp(lua_tonumber(L, -1), 0.0, 255.0));
                lua_pop(L, 1);
            }
            lua_getfield(L, at, "outline");
            if (lua_isnumber(L, -1))
                it.size = static_cast<float>(lua_tonumber(L, -1));
            lua_pop(L, 1);
            lua_getfield(L, at, "anchor");
            if (const char *an = lua_tostring(L, -1))
                it.anchor = std::strcmp(an, "left") == 0    ? vcs::luahud::AnchorLeft
                            : std::strcmp(an, "right") == 0 ? vcs::luahud::AnchorRight
                                                            : vcs::luahud::AnchorCentre;
            lua_pop(L, 1);
        }

        int submitItem(lua_State *L, ModVm &vm, vcs::luahud::Item &&it)
        {
            lua_pushboolean(L, vcs::luahud::sharedModel().submit(vm.name, vm.exec->frame, std::move(it)) ? 1 : 0);
            return 1;
        }

        // hud.circle(x, y, radius, {r, g, b, a, outline, anchor})
        int l_hud_circle(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec)
                return 0;
            vcs::luahud::Item it{};
            it.kind = vcs::luahud::Item::Circle;
            it.x = static_cast<float>(luaL_checknumber(L, 1));
            it.y = static_cast<float>(luaL_checknumber(L, 2));
            it.w = static_cast<float>(luaL_checknumber(L, 3));
            itemOptions(L, 4, it);
            return submitItem(L, *vm, std::move(it));
        }

        // hud.poly({x, y, x, y, ...}, {r, g, b, a, outline, anchor}): filled, any simple shape
        int l_hud_poly(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec)
                return 0;
            luaL_checktype(L, 1, LUA_TTABLE);
            const lua_Integer n = luaL_len(L, 1);
            if (n < 6 || n % 2 != 0 || n > static_cast<lua_Integer>(vcs::luahud::kMaxPoints * 2u))
                return luaL_error(L, "hud.poly: 3 to %d points", static_cast<int>(vcs::luahud::kMaxPoints));
            float at[vcs::luahud::kMaxPoints * 2u];
            for (lua_Integer i = 1; i <= n; ++i)
            {
                lua_geti(L, 1, i);
                at[i - 1] = static_cast<float>(luaL_checknumber(L, -1));
                if (!std::isfinite(at[i - 1]))
                    return luaL_error(L, "hud.poly: not a number");
                lua_pop(L, 1);
            }
            vcs::luahud::Item it{};
            it.kind = vcs::luahud::Item::Poly;
            it.points.assign(at, at + n);
            itemOptions(L, 2, it);
            return submitItem(L, *vm, std::move(it));
        }

        // hud.image("pictures/heart.png", x, y, w, h, {r, g, b, a, anchor}): the colours multiply the picture's
        int l_hud_image(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec)
                return 0;
            const char *rel = luaL_checkstring(L, 1);
            const float x = static_cast<float>(luaL_checknumber(L, 2)), y = static_cast<float>(luaL_checknumber(L, 3));
            const float w = static_cast<float>(luaL_checknumber(L, 4)), h = static_cast<float>(luaL_checknumber(L, 5));
            vcs::luahud::Item it{};
            it.kind = vcs::luahud::Item::Image;
            it.x = x, it.y = y, it.w = w, it.h = h;
            itemOptions(L, 6, it);
            it.file = modFile(L, *vm, rel);
            return submitItem(L, *vm, std::move(it));
        }

        // hud.image_size("pictures/heart.png") -> width, height; nil when it is no usable picture. Reads the file: ask once.
        int l_hud_image_size(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm)
                return 0;
            fs::path p;
            if (!resolveModPath(vm->dir, luaL_checkstring(L, 1), false, p))
                return luaL_error(L, "hud: path outside mod folder");
            std::error_code ec;
            const auto size = fs::file_size(p, ec);
            int w = 0, h = 0, channels = 0;
            if (!ec && size <= static_cast<uintmax_t>(vcs::luahud::kMaxImageBytes))
            {
                std::ifstream in(p, std::ios::binary);
                const std::vector<char> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
                if (!stbi_info_from_memory(reinterpret_cast<const stbi_uc *>(bytes.data()), static_cast<int>(bytes.size()), &w, &h, &channels))
                    w = h = 0;
            }
            if (w <= 0 || h <= 0 || w > vcs::luahud::kMaxImageSide || h > vcs::luahud::kMaxImageSide)
            {
                lua_pushnil(L);
                return 1;
            }
            lua_pushinteger(L, w);
            lua_pushinteger(L, h);
            return 2;
        }

        // hud.hide("money" [, false]): the game's own piece put away, or back; all come back when the mod goes
        int l_hud_hide(lua_State *L)
        {
            static constexpr const char *names[] = {"health", "armour", "wanted", "money", "weapon", "clock", nullptr};
            ModVm *vm = vmOf(L);
            if (!vm)
                return 0;
            const int part = luaL_checkoption(L, 1, nullptr, names);
            const bool on = lua_isnoneornil(L, 2) || lua_toboolean(L, 2);
            lua_pushboolean(L, vcs::luahud::sharedModel().hide(vm->name, 1u << part, on) ? 1 : 0);
            return 1;
        }

        // hud.with_game(true): this mod's items show only while the game draws its own HUD
        int l_hud_with_game(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const bool on = lua_isnone(L, 1) || lua_toboolean(L, 1);
            lua_pushboolean(L, vm && vcs::luahud::sharedModel().withGame(vm->name, on) ? 1 : 0);
            return 1;
        }

        int l_hud_text(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec)
                return 0;
            vcs::luahud::Item it{};
            it.kind = vcs::luahud::Item::Text;
            it.x = static_cast<float>(luaL_checknumber(L, 1));
            it.y = static_cast<float>(luaL_checknumber(L, 2));
            it.text = luaL_checkstring(L, 3);
            if (lua_istable(L, 4))
            {
                auto optNum = [&](const char *k, float &dst) {
                    lua_getfield(L, 4, k);
                    if (lua_isnumber(L, -1))
                        dst = static_cast<float>(lua_tonumber(L, -1));
                    lua_pop(L, 1);
                };
                auto optByte = [&](const char *k, uint8_t &dst) {
                    lua_getfield(L, 4, k);
                    if (lua_isnumber(L, -1))
                        dst = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(lua_tointeger(L, -1)), 0, 255));
                    lua_pop(L, 1);
                };
                optNum("size", it.size);
                optNum("wrap", it.w);
                lua_getfield(L, 4, "font");
                if (const char *rel = lua_tostring(L, -1))
                    it.file = modFile(L, *vm, rel);
                lua_pop(L, 1);
                lua_getfield(L, 4, "shadow");
                if (lua_isboolean(L, -1))
                    it.shadow = lua_toboolean(L, -1) != 0;
                lua_pop(L, 1);
                optByte("r", it.r);
                optByte("g", it.g);
                optByte("b", it.b);
                optByte("a", it.a);
                lua_getfield(L, 4, "align");
                if (const char *al = lua_tostring(L, -1))
                {
                    if (std::strcmp(al, "center") == 0 || std::strcmp(al, "centre") == 0) it.align = vcs::luahud::AlignCentre;
                    else if (std::strcmp(al, "right") == 0) it.align = vcs::luahud::AlignRight;
                }
                lua_pop(L, 1);
                lua_getfield(L, 4, "anchor");
                if (const char *an = lua_tostring(L, -1))
                {
                    if (std::strcmp(an, "left") == 0) it.anchor = vcs::luahud::AnchorLeft;
                    else if (std::strcmp(an, "right") == 0) it.anchor = vcs::luahud::AnchorRight;
                }
                lua_pop(L, 1);
            }
            lua_pushboolean(L, vcs::luahud::sharedModel().submit(vm->name, vm->exec->frame, std::move(it)) ? 1 : 0);
            return 1;
        }

        int l_hud_rect(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec)
                return 0;
            vcs::luahud::Item it{};
            it.kind = vcs::luahud::Item::Rect;
            it.x = static_cast<float>(luaL_checknumber(L, 1));
            it.y = static_cast<float>(luaL_checknumber(L, 2));
            it.w = static_cast<float>(luaL_checknumber(L, 3));
            it.h = static_cast<float>(luaL_checknumber(L, 4));
            itemOptions(L, 5, it);
            if (lua_istable(L, 5))
            {
                lua_getfield(L, 5, "round");
                if (lua_isnumber(L, -1))
                    it.round = static_cast<float>(lua_tonumber(L, -1));
                lua_pop(L, 1);
            }
            return submitItem(L, *vm, std::move(it));
        }

        int l_hud_say(lua_State *L, vcs::luahud::Message::Kind kind)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec)
                return 0;
            const char *txt = luaL_checkstring(L, 1);
            const uint64_t ms = static_cast<uint64_t>(std::max<lua_Integer>(100, luaL_optinteger(L, 2, 3000)));
            if (!*txt)
                vcs::luahud::sharedModel().clearMessages(vm->name);
            else
                vcs::luahud::sharedModel().say(vm->name, kind, txt, vm->exec->hostMs, ms);
            return 0;
        }
        int l_hud_print(lua_State *L) { return l_hud_say(L, vcs::luahud::Message::Print); }
        int l_hud_big(lua_State *L) { return l_hud_say(L, vcs::luahud::Message::Big); }
        int l_hud_help(lua_State *L) { return l_hud_say(L, vcs::luahud::Message::Help); }

        int l_ui_menu(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            if (!vm || !vm->exec)
                return 0;
            const char *title = luaL_checkstring(L, 1);
            luaL_checktype(L, 2, LUA_TTABLE);
            std::vector<vcs::luahud::MenuEntry> entries;
            const lua_Integer n = luaL_len(L, 2);
            for (lua_Integer i = 1; i <= n && entries.size() < 32u; ++i)
            {
                lua_geti(L, 2, i);
                if (lua_istable(L, -1))
                {
                    vcs::luahud::MenuEntry e{};
                    lua_getfield(L, -1, "label");
                    if (const char *s = lua_tostring(L, -1)) e.label = s;
                    lua_pop(L, 1);
                    lua_getfield(L, -1, "value");
                    if (const char *s = lua_tostring(L, -1)) e.value = s;
                    lua_pop(L, 1);
                    lua_getfield(L, -1, "selected");
                    e.selected = lua_toboolean(L, -1) != 0;
                    lua_pop(L, 1);
                    entries.push_back(std::move(e));
                }
                else if (const char *s = lua_tostring(L, -1))
                {
                    entries.push_back({s, {}, false});
                }
                lua_pop(L, 1);
            }
            vcs::luahud::sharedModel().submitMenu(vm->name, vm->exec->frame, title, std::move(entries));
            return 0;
        }

        // ---- fs.* (strictly jailed to `<mod>/` read and `<mod>/save/` write) ----
        bool resolveModPath(const fs::path &baseDir, const std::string &rel, bool forWrite, fs::path &out)
        {
            if (!vcs::modsettings::safeRelative(rel))
                return false;
            const fs::path root = forWrite ? (baseDir / "save") : baseDir;
            std::error_code ec;
            if (forWrite)
                fs::create_directories(root, ec);
            const fs::path rootC = fs::weakly_canonical(root, ec);
            const fs::path target = fs::weakly_canonical(root / fs::path(reinterpret_cast<const char8_t *>(rel.c_str())), ec);
            if (ec)
                return false;
            const std::u8string rU = rootC.generic_u8string();
            const std::u8string tU = target.generic_u8string();
            const std::string rS(reinterpret_cast<const char *>(rU.data()), rU.size());
            const std::string tS(reinterpret_cast<const char *>(tU.data()), tU.size());
            if (tS != rS && tS.rfind(rS + "/", 0) != 0)
                return false;
            out = target;
            return true;
        }

        int l_fs_exists(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const char *rel = luaL_checkstring(L, 1);
            fs::path p;
            std::error_code ec;
            const bool ok = vm && resolveModPath(vm->dir, rel, false, p) && fs::is_regular_file(p, ec);
            lua_pushboolean(L, ok ? 1 : 0);
            return 1;
        }

        int l_fs_read(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const char *rel = luaL_checkstring(L, 1);
            fs::path p;
            if (!vm || !resolveModPath(vm->dir, rel, false, p))
                return luaL_error(L, "fs.read: path outside mod folder");
            std::ifstream in(p, std::ios::binary);
            if (!in)
            {
                lua_pushnil(L);
                return 1;
            }
            in.seekg(0, std::ios::end);
            const std::streamoff sz = in.tellg();
            if (sz < 0 || static_cast<size_t>(sz) > kMaxWriteBytes)
                return luaL_error(L, "fs.read: file too large");
            in.seekg(0);
            std::string buf(static_cast<size_t>(sz), '\0');
            if (sz > 0)
                in.read(buf.data(), sz);
            lua_pushlstring(L, buf.data(), buf.size());
            return 1;
        }

        int l_fs_write(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const char *rel = luaL_checkstring(L, 1);
            size_t len = 0;
            const char *data = luaL_checklstring(L, 2, &len);
            if (len > kMaxWriteBytes)
                return luaL_error(L, "fs.write: payload exceeds 2 MB cap");
            fs::path p;
            if (!vm || !resolveModPath(vm->dir, rel, true, p))
                return luaL_error(L, "fs.write: path outside mod save/ folder");
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
            std::ofstream out(p, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            if (len > 0)
                out.write(data, static_cast<std::streamsize>(len));
            lua_pushboolean(L, out.good() ? 1 : 0);
            return 1;
        }

        // ---- settings.* ----
        int l_settings_register(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            luaL_checktype(L, 1, LUA_TTABLE);
            std::vector<vcs::modsettings::Def> defs;
            const lua_Integer n = luaL_len(L, 1);
            for (lua_Integer i = 1; i <= n; ++i)
            {
                lua_geti(L, 1, i);
                if (lua_istable(L, -1))
                {
                    vcs::modsettings::Def d{};
                    d.fromLua = true;
                    auto getStr = [&](const char *k) -> std::string {
                        lua_getfield(L, -1, k);
                        std::string v = lua_tostring(L, -1) ? lua_tostring(L, -1) : "";
                        lua_pop(L, 1);
                        return v;
                    };
                    d.key = getStr("key");
                    d.label = getStr("label");
                    d.help = getStr("help");
                    d.file = getStr("file");
                    d.iniKey = getStr("ini_key");
                    const std::string type = getStr("type");
                    const std::string def = getStr("default");
                    std::string opts;
                    lua_getfield(L, -1, "options");
                    if (lua_istable(L, -1))
                    {
                        const lua_Integer on = luaL_len(L, -1);
                        for (lua_Integer j = 1; j <= on; ++j)
                        {
                            lua_geti(L, -1, j);
                            if (const char *os = lua_tostring(L, -1))
                                d.options.emplace_back(os);
                            lua_pop(L, 1);
                        }
                    }
                    else if (const char *os = lua_tostring(L, -1))
                        opts = os;
                    lua_pop(L, 1);
                    lua_getfield(L, -1, "min");
                    if (lua_isnumber(L, -1)) d.min = lua_tonumber(L, -1);
                    lua_pop(L, 1);
                    lua_getfield(L, -1, "max");
                    if (lua_isnumber(L, -1)) d.max = lua_tonumber(L, -1);
                    lua_pop(L, 1);
                    lua_getfield(L, -1, "step");
                    if (lua_isnumber(L, -1)) d.step = lua_tonumber(L, -1);
                    lua_pop(L, 1);
                    std::string why;
                    if (vcs::modsettings::makeDef(d, type, def, opts, nullptr, why))
                        defs.push_back(std::move(d));
                    else if (vm)
                        vm->log("settings.register: " + why);
                }
                lua_pop(L, 1);
            }
            if (vm)
                vcs::modsettings::host::mergeLuaDefs(vm->name, vm->dir, defs);
            lua_pushinteger(L, static_cast<lua_Integer>(defs.size()));
            return 1;
        }

        int l_settings_get(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const char *key = luaL_checkstring(L, 1);
            bool found = false;
            const std::string val = vm ? vcs::modsettings::host::getValue(vm->name, key, &found) : std::string();
            if (!found)
            {
                lua_pushnil(L);
                return 1;
            }
            lua_pushstring(L, val.c_str());
            return 1;
        }

        int l_settings_set(lua_State *L)
        {
            ModVm *vm = vmOf(L);
            const char *key = luaL_checkstring(L, 1);
            const char *val = luaL_checkstring(L, 2);
            const bool ok = vm && vcs::modsettings::host::setValue(vm->name, key, val);
            lua_pushboolean(L, ok ? 1 : 0);
            return 1;
        }

        void registerTable(lua_State *L, const char *name, const luaL_Reg *funcs)
        {
            lua_newtable(L);
            luaL_setfuncs(L, funcs, 0);
            lua_setglobal(L, name);
        }

        constexpr const char *kLuaPrelude = R"LUA(
events = { _h = {} }
function events.on(name, fn)
    if type(name) ~= "string" or type(fn) ~= "function" then return end
    local list = events._h[name]
    if not list then list = {}; events._h[name] = list end
    list[#list + 1] = fn
end
function events._emit(name, ...)
    local list = events._h[name]
    if not list then return end
    for i = 1, #list do list[i](...) end
end
function settings.on_change(fn)
    events.on("setting", fn)
end
)LUA";

        bool initSandbox(ModVm &vm)
        {
            vm.L = lua_newstate(&sandboxAlloc, &vm);
            if (!vm.L)
                return false;
            lua_State *L = vm.L;
            // Open ONLY safe standard libraries (NO io, os, package, debug).
            luaL_requiref(L, "_G", luaopen_base, 1); lua_pop(L, 1);
            luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1); lua_pop(L, 1);
            luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1); lua_pop(L, 1);
            luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1); lua_pop(L, 1);
            luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1); lua_pop(L, 1);
            luaL_requiref(L, LUA_COLIBNAME, luaopen_coroutine, 1); lua_pop(L, 1);

            // Remove filesystem/unsafe base functions.
            for (const char *ban : {"dofile", "loadfile", "io", "os", "package", "debug", "require"})
            {
                lua_pushnil(L);
                lua_setglobal(L, ban);
            }

            // Text chunks only (l_load_text), and nothing that makes bytecode.
            lua_getglobal(L, "load");
            lua_pushcclosure(L, l_load_text, 1);
            lua_setglobal(L, "load");
            lua_getglobal(L, LUA_STRLIBNAME);
            lua_pushnil(L);
            lua_setfield(L, -2, "dump");
            lua_pop(L, 1);

            lua_pushcfunction(L, l_print); lua_setglobal(L, "print");
            lua_pushcfunction(L, l_wait); lua_setglobal(L, "wait");

            static const luaL_Reg kGame[] = {{"native", l_game_native}, {nullptr, nullptr}};
            static const luaL_Reg kPlayer[] = {
                {"pos", l_player_pos}, {"set_pos", l_player_set_pos}, {"health", l_player_health},
                {"set_health", l_player_set_health}, {"armour", l_player_armour}, {"set_armour", l_player_set_armour},
                {"in_vehicle", l_player_in_vehicle}, {"vehicle", l_player_vehicle}, {"money", l_player_money},
                {"add_money", l_player_add_money}, {"set_wanted", l_player_set_wanted},
                {"wanted", l_player_wanted}, {"weapon", l_player_weapon}, {nullptr, nullptr}};
            static const luaL_Reg kWorld[] = {
                {"time", l_world_time}, {"set_time", l_world_set_time}, {"weather", l_weather_get},
                {"set_weather", l_weather_set}, {nullptr, nullptr}};
            static const luaL_Reg kWeather[] = {{"get", l_weather_get}, {"set", l_weather_set}, {nullptr, nullptr}};
            static const luaL_Reg kClock[] = {{"ms", l_clock_ms}, {"dt", l_clock_dt}, {"frame", l_clock_frame}, {nullptr, nullptr}};
            static const luaL_Reg kCamera[] = {{"pos", l_camera_pos}, {"fwd", l_camera_fwd}, {"mode", l_camera_mode}, {nullptr, nullptr}};
            static const luaL_Reg kVehicle[] = {
                {"spawn", l_vehicle_spawn}, {"delete", l_vehicle_delete}, {"set_health", l_vehicle_set_health},
                {"pos", l_vehicle_pos}, {nullptr, nullptr}};
            static const luaL_Reg kKeys[] = {{"down", l_keys_down}, {"pressed", l_keys_pressed}, {nullptr, nullptr}};
            static const luaL_Reg kPad[] = {{"down", l_pad_down}, {"axis", l_pad_axis}, {nullptr, nullptr}};
            static const luaL_Reg kHud[] = {
                {"toast", l_hud_toast}, {"text", l_hud_text}, {"rect", l_hud_rect},
                {"print", l_hud_print}, {"big", l_hud_big}, {"help", l_hud_help},
                {"circle", l_hud_circle}, {"poly", l_hud_poly}, {"image", l_hud_image}, {"image_size", l_hud_image_size},
                {"hide", l_hud_hide}, {"with_game", l_hud_with_game}, {nullptr, nullptr}};
            static const luaL_Reg kUi[] = {{"menu", l_ui_menu}, {nullptr, nullptr}};
            static const luaL_Reg kFs[] = {{"exists", l_fs_exists}, {"read", l_fs_read}, {"write", l_fs_write}, {nullptr, nullptr}};
            static const luaL_Reg kSettings[] = {
                {"register", l_settings_register}, {"get", l_settings_get}, {"set", l_settings_set}, {nullptr, nullptr}};

            registerTable(L, "game", kGame);
            registerTable(L, "player", kPlayer);
            registerTable(L, "world", kWorld);
            registerTable(L, "weather", kWeather);
            registerTable(L, "clock", kClock);
            registerTable(L, "camera", kCamera);
            registerTable(L, "vehicle", kVehicle);
            registerTable(L, "keys", kKeys);
            registerTable(L, "pad", kPad);
            registerTable(L, "hud", kHud);
            registerTable(L, "ui", kUi);
            registerTable(L, "fs", kFs);
            registerTable(L, "settings", kSettings);

            lua_sethook(L, &watchdogHook, LUA_MASKCOUNT, 2000);
            vm.deadline = ps2x::hostNow() + std::chrono::milliseconds(kWatchdogMs);
            if (luaL_dostring(L, kLuaPrelude) != LUA_OK)
            {
                vm.lastError = lua_tostring(L, -1) ? lua_tostring(L, -1) : "prelude error";
                lua_pop(L, 1);
                return false;
            }
            return true;
        }

        void cleanupModEntities(ModVm &vm, ExecContext *exec)
        {
            vcs::luahud::sharedModel().drop(vm.name);
            if (exec && exec->rdram && !vm.spawnedCars.empty())
            {
                for (int32_t h : vm.spawnedCars)
                {
                    vcs::script::Result res;
                    vcs::script::execOnGameThread(exec->rdram, exec->ctx, exec->runtime,
                                                  vcs::script::op::kMarkCarAsNoLongerNeeded, {vcs::script::Arg::makeInt(h)},
                                                  res);
                }
            }
            vm.spawnedCars.clear();
        }

        bool loadModScript(ModVm &vm)
        {
            std::error_code ec;
            vm.lastMtime = fs::last_write_time(vm.scriptPath, ec);
            std::ifstream in(vm.scriptPath, std::ios::binary);
            if (!in)
            {
                vm.lastError = "cannot open script";
                vm.faulted = true;
                return false;
            }
            std::ostringstream ss;
            ss << in.rdbuf();
            const std::string src = ss.str();

            if (!initSandbox(vm))
            {
                vm.faulted = true;
                return false;
            }
            vm.co = lua_newthread(vm.L);
            vm.coRef = luaL_ref(vm.L, LUA_REGISTRYINDEX);
            lua_sethook(vm.co, &watchdogHook, LUA_MASKCOUNT, 2000);
            const std::string chunkName = "@" + vm.name + "/scripts/main.lua";
            if (luaL_loadbufferx(vm.co, src.data(), src.size(), chunkName.c_str(), "t") != LUA_OK)
            {
                vm.lastError = lua_tostring(vm.co, -1) ? lua_tostring(vm.co, -1) : "syntax error";
                vm.log("load error: " + vm.lastError);
                vm.faulted = true;
                return false;
            }
            vm.running = true;
            vm.faulted = false;
            vm.wakeAtMs = 0;
            vm.log("loaded scripts/main.lua");
            return true;
        }

        void stepVm(ModVm &vm, ExecContext &exec)
        {
            if (vm.faulted || !vm.L)
                return;
            vm.exec = &exec;
            vm.deadline = ps2x::hostNow() + std::chrono::milliseconds(kWatchdogMs);

            // Resume main coroutine if still alive and wake timer expired.
            if (vm.running && vm.co && exec.hostMs >= vm.wakeAtMs)
            {
                int nres = 0;
                const int st = lua_resume(vm.co, nullptr, 0, &nres);
                if (st == LUA_YIELD)
                {
                    const lua_Integer waitMs = (nres >= 1 && lua_isinteger(vm.co, -nres)) ? lua_tointeger(vm.co, -nres) : 0;
                    vm.wakeAtMs = exec.hostMs + static_cast<uint64_t>(std::max<lua_Integer>(0, waitMs));
                    lua_pop(vm.co, nres);
                }
                else if (st == LUA_OK)
                {
                    lua_pop(vm.co, nres);
                    vm.running = false; // main coroutine finished; events.on("frame") listeners may still run
                }
                else
                {
                    vm.lastError = lua_tostring(vm.co, -1) ? lua_tostring(vm.co, -1) : "runtime error";
                    vm.log("error: " + vm.lastError);
                    vm.running = false;
                    vm.faulted = true;
                    cleanupModEntities(vm, &exec);
                }
            }

            // Fire `events.on("frame", fn)` listeners.
            if (!vm.faulted && vm.L)
            {
                lua_getglobal(vm.L, "events");
                if (lua_istable(vm.L, -1))
                {
                    lua_getfield(vm.L, -1, "_emit");
                    if (lua_isfunction(vm.L, -1))
                    {
                        lua_pushstring(vm.L, "frame");
                        lua_pushinteger(vm.L, exec.frame);
                        if (lua_pcall(vm.L, 2, 0, 0) != LUA_OK)
                        {
                            vm.lastError = lua_tostring(vm.L, -1) ? lua_tostring(vm.L, -1) : "frame event error";
                            vm.log("frame error: " + vm.lastError);
                            lua_pop(vm.L, 1);
                            vm.faulted = true;
                            cleanupModEntities(vm, &exec);
                        }
                    }
                    else
                        lua_pop(vm.L, 1);
                }
                lua_pop(vm.L, 1);
            }
            vcs::luahud::sharedModel().commit(vm.name);
            vm.exec = nullptr;
        }

        // ---- Global engine state ----
        bool g_enabled = true;
        std::mutex g_mu;
        std::vector<std::pair<std::string, fs::path>> g_desiredMods;
        bool g_modsChanged = false;
        std::vector<std::unique_ptr<ModVm>> g_vms;
        std::atomic<int> g_runningCount{0};
        std::atomic<uint32_t> g_lastGameFrame{0};
        std::chrono::steady_clock::time_point g_lastReloadCheck{};

        struct PendingLuaCmd
        {
            enum class Kind { List, Reload, Log, Exec } kind = Kind::List;
            std::string mod, code;
            ps2control::Reply reply;
        };
        std::deque<PendingLuaCmd> g_cmds;

        struct SettingChange
        {
            std::string mod, key, val;
        };
        std::deque<SettingChange> g_settingChanges;

        uint64_t hostNowMs()
        {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(ps2x::hostNow().time_since_epoch()).count());
        }

        void syncActiveModsLocked(ExecContext *exec)
        {
            for (auto &vm : g_vms)
                cleanupModEntities(*vm, exec);
            g_vms.clear();
            for (const auto &[name, dir] : g_desiredMods)
            {
                vcs::modsettings::host::registerMod(name, dir);
                const fs::path mainLua = dir / "scripts" / "main.lua";
                std::error_code ec;
                if (!fs::is_regular_file(mainLua, ec))
                    continue;
                auto vm = std::make_unique<ModVm>();
                vm->name = name;
                vm->dir = dir;
                vm->scriptPath = mainLua;
                loadModScript(*vm);
                g_vms.push_back(std::move(vm));
            }
        }
    } // namespace

    void install(PS2Runtime &)
    {
        g_enabled = vcs_env::defaultOn("VCS_LUA");
        vcs::modsettings::host::setChangeCallback([](const std::string &mod, const std::string &key, const std::string &val) {
            std::lock_guard<std::mutex> lock(g_mu);
            g_settingChanges.push_back({mod, key, val});
        });

        ps2control::addCommand("lua", [](const std::string &args, ps2control::Reply reply) {
            if (!g_enabled)
                return reply("error disabled (VCS_LUA=0)");
            PendingLuaCmd c;
            c.reply = std::move(reply);
            if (args.empty() || args == "list")
            {
                c.kind = PendingLuaCmd::Kind::List;
            }
            else if (args == "reload" || args.rfind("reload ", 0) == 0)
            {
                c.kind = PendingLuaCmd::Kind::Reload;
                if (args.size() > 7)
                    c.mod = args.substr(7);
            }
            else if (args == "log" || args.rfind("log ", 0) == 0)
            {
                c.kind = PendingLuaCmd::Kind::Log;
                if (args.size() > 4)
                    c.mod = args.substr(4);
            }
            else if (args.rfind("exec ", 0) == 0)
            {
                c.kind = PendingLuaCmd::Kind::Exec;
                const std::string rest = args.substr(5);
                const size_t sp = rest.find(' ');
                if (sp == std::string::npos)
                    return c.reply("error usage: lua exec <mod> <code>");
                c.mod = rest.substr(0, sp);
                c.code = rest.substr(sp + 1);
            }
            else
            {
                return c.reply("error usage: lua list | reload [mod] | log [mod] | exec <mod> <code>");
            }
            std::lock_guard<std::mutex> lock(g_mu);
            g_cmds.push_back(std::move(c));
        });
    }

    void setActiveMods(std::vector<std::pair<std::string, fs::path>> mods)
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_desiredMods = std::move(mods);
        g_modsChanged = true;
    }

    void onGameFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_enabled)
            return;
        ExecContext exec{rdram, ctx, runtime, static_cast<uint32_t>(vcs::rig::gameFrames()), hostNowMs()};
        g_lastGameFrame.store(exec.frame, std::memory_order_relaxed);

        std::lock_guard<std::mutex> lock(g_mu);
        if (g_modsChanged)
        {
            g_modsChanged = false;
            syncActiveModsLocked(&exec);
        }

        // Poll hot-reload mtimes every 500 ms.
        const auto now = ps2x::hostNow();
        if (now - g_lastReloadCheck >= std::chrono::milliseconds(500))
        {
            g_lastReloadCheck = now;
            std::error_code ec;
            for (auto &vm : g_vms)
            {
                const auto mt = fs::last_write_time(vm->scriptPath, ec);
                if (!ec && mt != vm->lastMtime)
                {
                    vm->log("hot-reloading scripts/main.lua");
                    cleanupModEntities(*vm, &exec);
                    if (vm->L)
                    {
                        lua_close(vm->L);
                        vm->L = nullptr;
                        vm->co = nullptr;
                    }
                    loadModScript(*vm);
                }
            }
        }

        // Deliver per-mod setting change events.
        while (!g_settingChanges.empty())
        {
            const SettingChange sc = std::move(g_settingChanges.front());
            g_settingChanges.pop_front();
            for (auto &vm : g_vms)
                if (!vm->faulted && vm->L && lower(vm->name) == lower(sc.mod))
                {
                    vm->exec = &exec;
                    vm->deadline = ps2x::hostNow() + std::chrono::milliseconds(kWatchdogMs);
                    lua_getglobal(vm->L, "events");
                    if (lua_istable(vm->L, -1))
                    {
                        lua_getfield(vm->L, -1, "_emit");
                        if (lua_isfunction(vm->L, -1))
                        {
                            lua_pushstring(vm->L, "setting");
                            lua_pushstring(vm->L, sc.key.c_str());
                            lua_pushstring(vm->L, sc.val.c_str());
                            if (lua_pcall(vm->L, 3, 0, 0) != LUA_OK)
                                lua_pop(vm->L, 1);
                        }
                        else
                            lua_pop(vm->L, 1);
                    }
                    lua_pop(vm->L, 1);
                    vm->exec = nullptr;
                }
        }

        // Drain `lua` control commands.
        while (!g_cmds.empty())
        {
            PendingLuaCmd c = std::move(g_cmds.front());
            g_cmds.pop_front();
            if (c.kind == PendingLuaCmd::Kind::List)
            {
                std::string out = "ok";
                for (const auto &vm : g_vms)
                    out += " " + vm->name + ":" + (vm->faulted ? "fault" : "ok") + ":" +
                           std::to_string(vm->memUsed / 1024u) + "KB";
                c.reply(out);
            }
            else if (c.kind == PendingLuaCmd::Kind::Reload)
            {
                int reloaded = 0;
                for (auto &vm : g_vms)
                    if (c.mod.empty() || lower(vm->name) == lower(c.mod))
                    {
                        cleanupModEntities(*vm, &exec);
                        if (vm->L)
                        {
                            lua_close(vm->L);
                            vm->L = nullptr;
                            vm->co = nullptr;
                        }
                        loadModScript(*vm);
                        ++reloaded;
                    }
                c.reply("ok reloaded=" + std::to_string(reloaded));
            }
            else if (c.kind == PendingLuaCmd::Kind::Log)
            {
                std::string out = "ok";
                for (const auto &vm : g_vms)
                    if (c.mod.empty() || lower(vm->name) == lower(c.mod))
                        for (const std::string &l : vm->logs)
                            out += "\n[" + vm->name + "] " + l;
                c.reply(out);
            }
            else if (c.kind == PendingLuaCmd::Kind::Exec)
            {
                ModVm *target = nullptr;
                for (auto &vm : g_vms)
                    if (lower(vm->name) == lower(c.mod))
                    {
                        target = vm.get();
                        break;
                    }
                if (!target || !target->L)
                {
                    c.reply("error mod not running: " + c.mod);
                }
                else
                {
                    target->exec = &exec;
                    target->deadline = ps2x::hostNow() + std::chrono::milliseconds(kWatchdogMs);
                    if (luaL_dostring(target->L, c.code.c_str()) == LUA_OK)
                        c.reply("ok");
                    else
                    {
                        const std::string err = lua_tostring(target->L, -1) ? lua_tostring(target->L, -1) : "error";
                        lua_pop(target->L, 1);
                        c.reply("error " + err);
                    }
                    target->exec = nullptr;
                }
            }
        }

        int alive = 0;
        for (auto &vm : g_vms)
        {
            stepVm(*vm, exec);
            if (!vm->faulted)
                ++alive;
        }
        g_runningCount.store(alive, std::memory_order_relaxed);
    }

    void drawScriptHud()
    {
        if (!g_enabled)
            return;
        vcs::luahud::draw(g_lastGameFrame.load(std::memory_order_relaxed), hostNowMs(), settings::value("display.hud"));
    }

    int runningCount() { return g_runningCount.load(std::memory_order_relaxed); }

    void shutdown()
    {
        std::lock_guard<std::mutex> lock(g_mu);
        for (auto &vm : g_vms)
            vcs::luahud::sharedModel().drop(vm->name);
        g_vms.clear();
        g_runningCount.store(0, std::memory_order_relaxed);
    }

    bool runSandboxSelfTest(std::string &detail)
    {
        std::error_code ec;
        const fs::path tmp = fs::temp_directory_path(ec) / "vcs_selftest_lua";
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp, ec);

        // 1. Forbidden libraries absent + fs jail + settings + hud submission
        ModVm vm;
        vm.name = "selftest_mod";
        vm.dir = tmp;
        ExecContext exec{};
        exec.frame = 42u;
        exec.hostMs = 1000u;
        vm.exec = &exec;
        const bool initOk = initSandbox(vm);
        bool apiOk = false;
        if (initOk)
        {
            vm.deadline = ps2x::hostNow() + std::chrono::milliseconds(kWatchdogMs);
            const char *script = R"LUA(
assert(io == nil and os == nil and debug == nil and package == nil and dofile == nil and loadfile == nil)
assert(string.dump == nil and ("").dump == nil)
assert(load("return 41 + 1")() == 42)
assert(load("return x", "c", "t", {x = 7})() == 7)
local parts, at = {"return ", "5"}, 0
assert(load(function() at = at + 1; return parts[at] end)() == 5)
for _, mode in ipairs({"t", "b", "bt"}) do
    local f, err = load("\27Lua\84\0\25\147\r\n\26\n", "bytecode", mode)
    assert(f == nil and err:find("binary chunk"))
end
assert(fs.write("data.txt", "hello-vcs") == true)
assert(fs.read("save/data.txt") == "hello-vcs")
local okBad = pcall(function() fs.read("../escape.txt") end)
assert(not okBad)
local okBadW = pcall(function() fs.write("../escape.txt", "x") end)
assert(not okBadW)
assert(settings.register({
    {key="speed", label="Speed", type="number", min=1, max=10, step=1, default="5"},
    {key="glow", label="Glow", type="toggle", default="on"}
}) == 2)
assert(settings.get("speed") == "5")
assert(settings.set("speed", "99") == true)
assert(settings.get("speed") == "10")
assert(hud.text(100, 100, "hi") == true)
assert(hud.rect(10, 10, 50, 20, {r=255, g=0, b=0, a=180}) == true)
assert(hud.circle(10, 10, 5, {outline=1, anchor="left"}) == true)
assert(hud.poly({0, 0, 10, 0, 5, 10}, {a=300}) == true)
assert(hud.image("none.png", 0, 0, 10, 10) == true)
assert(hud.image_size("save/data.txt") == nil)
assert(hud.hide("money") == true and hud.hide("clock") == true and hud.hide("clock", false) == true)
assert(hud.with_game(true) == true)
assert(player.weapon() == nil and player.wanted() == 0)
for _, bad in ipairs({
    function() hud.image("../escape.png", 0, 0, 1, 1) end,
    function() hud.image_size("../escape.png") end,
    function() hud.text(0, 0, "x", {font="../escape.ttf"}) end,
    function() hud.poly({0, 0, 1, 1}) end,
    function() hud.poly({0, 0, 1, 1, 0/0, 2}) end,
    function() hud.hide("nothing") end }) do
    assert(not pcall(bad))
end
)LUA";
            vcs::luahud::Model &model = vcs::luahud::sharedModel();
            const uint32_t before = model.hiddenParts();
            apiOk = luaL_dostring(vm.L, script) == LUA_OK && model.itemCount("selftest_mod") == 0u &&
                    model.hiddenParts() == (before | vcs::luahud::PartMoney);
            model.commit("selftest_mod");
            apiOk = apiOk && model.itemCount("selftest_mod") == 5u;
            if (!apiOk && lua_gettop(vm.L) > 0)
                detail = lua_tostring(vm.L, -1) ? lua_tostring(vm.L, -1) : "api test failed";
        }
        vcs::luahud::sharedModel().drop("selftest_mod");

        // 2. Memory cap enforcement (use tight 512 KB cap in test so it triggers cleanly in <1 ms)
        ModVm memVm;
        memVm.name = "selftest_mem";
        memVm.dir = tmp;
        memVm.memLimit = 512u * 1024u;
        bool memCapOk = false;
        if (initSandbox(memVm))
        {
            memVm.deadline = ps2x::hostNow() + std::chrono::milliseconds(kWatchdogMs);
            const int rc = luaL_dostring(memVm.L, "local t={}; for i=1,100000 do t[i]=string.rep('a', 64) end");
            memCapOk = (rc == LUA_ERRMEM || rc != LUA_OK);
        }

        // 3. Watchdog timeout enforcement (tight 25 ms deadline in test so selftest stays fast)
        ModVm wdVm;
        wdVm.name = "selftest_wd";
        wdVm.dir = tmp;
        bool watchdogOk = false;
        if (initSandbox(wdVm))
        {
            wdVm.deadline = ps2x::hostNow() + std::chrono::milliseconds(25);
            const int rc = luaL_dostring(wdVm.L, "while true do end");
            const std::string err = (rc != LUA_OK && lua_tostring(wdVm.L, -1)) ? lua_tostring(wdVm.L, -1) : "";
            watchdogOk = rc != LUA_OK && err.find("watchdog") != std::string::npos;
        }

        fs::remove_all(tmp, ec);
        if (detail.empty())
            detail = "init=" + std::to_string(int(initOk)) + " api=" + std::to_string(int(apiOk)) +
                     " mem=" + std::to_string(int(memCapOk)) + " wd=" + std::to_string(int(watchdogOk));
        return initOk && apiOk && memCapOk && watchdogOk;
    }
} // namespace vcs::lua
