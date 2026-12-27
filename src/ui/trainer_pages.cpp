// See trainer_pages.h.
#include "ui/trainer_pages.h"

#include "game/vcs_trainer.h"

#include <algorithm>
#include <cstdio>
#include <iterator>

namespace ui::trainerpages
{
    namespace tr = vcs::trainer;

    namespace
    {
        const char *const kPageTitles[] = {"MAIN MENU", "PLAYER", "WEAPONS", "GIVE WEAPON", "VEHICLES", "SPAWN VEHICLE",
                                           "TELEPORT", "CAMERA", "WORLD", "MISSIONS", "STORY", "SIDE JOBS"};

        // the choices' current values (the menu's own; applied with Enter, or at once where noted)
        int g_wanted = 3;
        int g_moneyIndex = 1;
        int g_loadout = 0;
        int g_hour = 12;
        int g_weather = 0; // index into tr::weathers()
        constexpr int kMoney[] = {1000, 10000, 100000, 1000000};

        // ---- Pages ------------------------------------------------------------------------------------------------
        Row pageRow(std::vector<Level> &stack, const char *label, Page page, const char *help)
        {
            Row r{label, Value::Page, {}, help};
            r.select = [&stack, page] { stack.push_back({page}); };
            return r;
        }

        Row toggleRow(const char *label, tr::Toggle t, const char *help)
        {
            Row r{label, tr::toggle(t) ? Value::On : Value::Off, {}, help};
            r.select = [t] { tr::setToggle(t, !tr::toggle(t)); };
            r.change = [t](int) { tr::setToggle(t, !tr::toggle(t)); };
            return r;
        }

        Row actionRow(const std::string &label, std::function<void()> fn, const std::string &help, bool enabled = true)
        {
            Row r{label, Value::None, {}, help};
            r.select = std::move(fn);
            r.enabled = enabled;
            return r;
        }

        Row choiceRow(const char *label, std::string value, std::function<void(int)> change, std::function<void()> apply,
                      const char *help)
        {
            Row r{label, Value::Choice, std::move(value), help};
            r.change = std::move(change);
            r.select = std::move(apply);
            return r;
        }

        std::string money(int v)
        {
            std::string digits = std::to_string(v), out;
            for (size_t k = 0; k < digits.size(); ++k)
            {
                if (k && (digits.size() - k) % 3 == 0)
                    out += ',';
                out += digits[k];
            }
            return "$" + out;
        }
    }

    int wrap(int v, int n) { return ((v % n) + n) % n; }
    const char *title(Page page) { return kPageTitles[page]; }
    void opened() { g_hour = tr::clockHour(); }

    std::vector<Row> build(Page page, std::vector<Level> &stack)
    {
        const bool inCar = tr::inVehicle();
        std::vector<Row> rows;
        switch (page)
        {
        case Main:
            rows.push_back(pageRow(stack, "Player", Player, "God mode, health, wanted level, money."));
            rows.push_back(pageRow(stack, "Weapons", Weapons, "Any weapon, loadouts, unlimited ammo."));
            rows.push_back(pageRow(stack, "Vehicles", Vehicles, "Spawn any vehicle; repair, flip and boost the one you drive."));
            rows.push_back(pageRow(stack, "Teleport", Teleport, "Every district of Vice City, and a position of your own."));
            rows.push_back(pageRow(stack, "Camera", Camera, "Free camera: fly anywhere. Hide the HUD."));
            rows.push_back(pageRow(stack, "World", World, "Time of day, weather, game speed."));
            rows.push_back(pageRow(stack, "Missions", Missions, "Start any story mission or side job."));
            break;
        case Player:
            rows.push_back(toggleRow("God mode", tr::GodMode,
                                     "No damage from bullets, fire, explosions, falls or fists; no drowning; health "
                                     "kept full."));
            rows.push_back(actionRow("Heal", tr::heal, "Health and armour to full."));
            rows.push_back(toggleRow("Never wanted", tr::NeverWanted, "The police forget you as soon as they notice you."));
            rows.push_back(choiceRow("Set wanted level", std::string(g_wanted, '*') + (g_wanted ? "" : "none"),
                                     [](int d) { g_wanted = std::clamp(g_wanted + d, 0, 6); },
                                     [] { tr::setWanted(g_wanted); }, "Left / Right: how many stars. Enter: set it."));
            rows.push_back(choiceRow("Add money", money(kMoney[g_moneyIndex]),
                                     [](int d) { g_moneyIndex = wrap(g_moneyIndex + d, static_cast<int>(std::size(kMoney))); },
                                     [] { tr::addMoney(kMoney[g_moneyIndex]); }, "Left / Right: how much. Enter: add it."));
            rows.push_back(toggleRow("Infinite sprint", tr::InfiniteSprint, "Run as long as you like."));
            rows.push_back(toggleRow("Police ignore you", tr::PoliceIgnore, "Cops leave you alone, whatever you do."));
            rows.push_back(toggleRow("Everyone ignores you", tr::EveryoneIgnores, "Nobody reacts to you: cops, gangs, people."));
            break;
        case Weapons:
        {
            rows.push_back(pageRow(stack, "Give weapon", WeaponList, "Any of the game's weapons, with ammunition."));
            const std::vector<tr::Entry> loadouts = tr::loadouts();
            g_loadout = std::clamp(g_loadout, 0, static_cast<int>(loadouts.size()) - 1);
            rows.push_back(choiceRow("Give loadout", loadouts[g_loadout].name,
                                     [n = static_cast<int>(loadouts.size())](int d) { g_loadout = wrap(g_loadout + d, n); },
                                     [] { tr::giveLoadout(g_loadout); },
                                     "Street: bat, molotovs, pistol, shotgun, micro SMG. Military: machete, grenades, "
                                     "Equalizer, Spaz, AK, sniper, rocket launcher. Heavy: chainsaw, grenades, "
                                     "Equalizer, Spaz, SMG, assault rifle, laser sniper, minigun."));
            rows.push_back(toggleRow("Unlimited ammo", tr::UnlimitedAmmo, "Firing never uses up reserve ammo (you still reload unless No reload is on)."));
            rows.push_back(toggleRow("No reload", tr::NoReload, "The clip never runs out: fire without reloading."));
            rows.push_back(toggleRow("Fast reload", tr::FastReload, "The game's own quick reload."));
            rows.push_back(actionRow("Remove all weapons", tr::removeWeapons, "Empty hands."));
            break;
        }
        case WeaponList:
            for (const tr::Entry &e : tr::weapons())
                rows.push_back(actionRow(e.name, [id = e.id] { tr::giveWeapon(id); }, "Enter: give it, with ammunition, "
                                                                                   "and hold it."));
            break;
        case Vehicles:
        {
            const char *needCar = "Get in a vehicle first.";
            rows.push_back(pageRow(stack, "Spawn vehicle", VehicleList, "Every car, bike, boat and aircraft in the game."));
            rows.push_back(toggleRow("Get in spawned vehicles", tr::WarpIntoSpawned,
                                     "On: you are put behind the wheel. Off: it appears ahead of you."));
            rows.push_back(toggleRow("Vehicle invincible", tr::VehicleInvincible,
                                     "The vehicle you drive takes no damage and does not burn."));
            rows.push_back(actionRow("Repair vehicle", tr::repairVehicle,
                                     inCar ? "Engine and health to full; puts a fire out. (The dents stay: a Pay 'n' "
                                             "Spray fixes those.)" : needCar, inCar));
            rows.push_back(actionRow("Flip upright", tr::flipVehicle, inCar ? "Back on its wheels, facing the same way." : needCar, inCar));
            rows.push_back(actionRow("Boost", tr::boostVehicle, inCar ? "A shove forward." : needCar, inCar));
            rows.push_back(actionRow("Random paint", tr::paintVehicle, inCar ? "New colours." : needCar, inCar));
            break;
        }
        case VehicleList:
        {
            const std::vector<tr::Entry> list = tr::vehicles();
            if (list.empty())
                rows.push_back(actionRow("(the game's names are not loaded yet)", {}, "", false));
            for (const tr::Entry &e : list)
                rows.push_back(actionRow(e.name, [id = e.id] { tr::spawnVehicle(id); },
                                         tr::toggle(tr::WarpIntoSpawned) ? "Enter: spawn it and get in." : "Enter: spawn it ahead of you."));
            break;
        }
        case Missions:
            rows.push_back(pageRow(stack, "Story missions", StoryList, "Every story mission, in story order."));
            rows.push_back(pageRow(stack, "Side jobs", JobList, "Paramedic, Vigilante, Fire Truck, Air Rescue, Taxi."));
            break;
        case StoryList:
        case JobList:
        {
            const std::vector<tr::Entry> list = tr::missions(page == StoryList);
            if (list.empty())
                rows.push_back(actionRow("(the game's names are not loaded yet)", {}, "", false));
            const bool running = tr::missionRunning();
            const std::string help = running ? "A mission is running: finish or fail it first."
                                             : "Enter: start it here, as its marker would. Saving after a mission "
                                               "played out of turn keeps what it changed.";
            for (const tr::Entry &e : list)
                rows.push_back(actionRow(e.name, [id = e.id] { tr::launchMission(id); }, help, !running));
            break;
        }
        case Teleport:
            rows.push_back(actionRow("Save position", tr::savePosition, "Remember where you are now."));
            rows.push_back(actionRow("Return to saved position", tr::returnToSaved,
                                     tr::hasSavedPosition() ? "Back to the position you saved." : "Save a position first.",
                                     tr::hasSavedPosition()));
            for (const tr::Entry &e : tr::landmarks())
                rows.push_back(actionRow(e.name, [id = e.id] { tr::teleport(id); }, "Enter: go there (in your vehicle, if you drive one)."));
            break;
        case Camera:
        {
            rows.push_back(toggleRow("Free camera", tr::FreeCamera,
                                     "Fly: W / A / S / D, E up, Q down, the mouse looks, Shift faster, Ctrl slower, "
                                     "Z / X zoom. Gamepad: sticks, RT / LT, A / B, D-pad. The player waits. Hotkey: "
                                     "F6 (Back + LB)."));
            static const int kSpeeds[] = {5, 10, 20, 40, 80};
            int at = 0;
            while (at + 1 < static_cast<int>(std::size(kSpeeds)) && kSpeeds[at] < tr::freeCameraSpeed())
                ++at;
            char speed[16];
            std::snprintf(speed, sizeof(speed), "%d m/s", kSpeeds[at]);
            rows.push_back(choiceRow("Free camera speed", speed,
                                     [at](int d) {
                                         const int n = static_cast<int>(std::size(kSpeeds));
                                         tr::setFreeCameraSpeed(kSpeeds[std::clamp(at + d, 0, n - 1)]);
                                     },
                                     [] { tr::setFreeCameraSpeed(20); }, "Left / Right: slower or faster. Enter: 20 m/s."));
            rows.push_back(actionRow("Teleport player here", tr::teleportToCamera,
                                     tr::toggle(tr::FreeCamera) ? "Puts you on the ground below the camera and ends it."
                                                                : "Turn the free camera on first.",
                                     tr::toggle(tr::FreeCamera)));
            rows.push_back(toggleRow("Hide HUD", tr::HideHud, "No radar, money, weapon or stars: for clean pictures."));
            break;
        }
        case World:
        {
            char hour[16];
            std::snprintf(hour, sizeof(hour), "%02d:00", g_hour);
            rows.push_back(choiceRow("Time of day", hour, [](int d) { g_hour = wrap(g_hour + d, 24); tr::setTime(g_hour); },
                                     [] { tr::setTime(g_hour); }, "Left / Right: an hour back or on."));
            rows.push_back(toggleRow("Freeze time", tr::FreezeTime, "The clock stands still at the time it shows now."));
            const std::vector<tr::Entry> weathers = tr::weathers();
            g_weather = std::clamp(g_weather, 0, static_cast<int>(weathers.size()) - 1);
            rows.push_back(choiceRow("Weather", weathers[g_weather].name,
                                     [n = static_cast<int>(weathers.size())](int d) {
                                         g_weather = wrap(g_weather + d, n);
                                         tr::setWeather(tr::weathers()[g_weather].id);
                                     },
                                     [] { tr::setWeather(tr::weathers()[g_weather].id); },
                                     "Left / Right: change it now. Normal lets it change by itself again."));
            char speed[16];
            std::snprintf(speed, sizeof(speed), "%d%%", tr::gameSpeed());
            rows.push_back(choiceRow("Game speed", speed,
                                     [](int d) { tr::setGameSpeed(std::clamp(tr::gameSpeed() + d * 25, 25, 200)); },
                                     [] { tr::setGameSpeed(100); }, "Left / Right: slower or faster. Enter: normal speed."));
            break;
        }
        }
        for (Row &r : rows)
            r.leaves = r.kind != Value::Page && (page == VehicleList || page == StoryList || page == JobList ||
                                                 (page == Teleport && r.label != "Save position") || r.label == "Boost" ||
                                                 (page == Camera && r.kind != Value::Choice && r.label != "Hide HUD"));
        if (!tr::ready())
            for (Row &r : rows)
                if (r.kind != Value::Page)
                {
                    r.enabled = false;
                    r.help = "Available once you are in the game.";
                }
        return rows;
    }
}
