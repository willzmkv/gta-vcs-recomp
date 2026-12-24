// The global menu's pages that are not settings (menu/list.h): the trainer (its rows: ui/trainer_pages.h) and the settings
// mods bring along (game/vcs_modsettings.h), the saves (game/vcs_saves.h, vcs::frontend::startErrand) quitting, and
// what the game's Brief and Stats pages show (game/vcs_records.h).
#pragma once

#include "menu/brief.h"
#include "menu/list.h"

namespace ui
{
    std::vector<vcs::menu::ListRow> trainerTexts(); // tests: every page of the trainer in English, its titles as labels
    vcs::menu::ListSource &trainerList();
    vcs::menu::ListSource &modSettingsList();
    vcs::menu::ListSource &gameList(); // save, load, delete, a new game
    vcs::menu::ListSource &quitList();
    vcs::menu::BriefSource &briefSource(); // the game's last messages
    vcs::menu::ListSource &statsList();
}
