// The global menu's Brief page: what was said, by whom, the help and the objectives, one kind of them or all.
#pragma once

#include "menu/brief.h"
#include "menu/screen.h"

#include <string>

namespace menuscreen
{
    void briefOpened(vcs::menu::BriefSource *source);
    // under the pages' bar. False: back
    bool briefPage(const Nav &nav, vcs::menu::BriefSource *source, float enter);
    std::string briefDescribe();
    std::string briefList(vcs::menu::BriefSource *source); // tests: "kind|speaker|text" of each line shown, between " | "
}
