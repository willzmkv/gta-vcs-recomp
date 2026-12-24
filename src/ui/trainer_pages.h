// The trainer's pages (docs/TRAINER.md): the rows of each, built from the trainer's state every time they are asked for, so a
// row always shows what is true now. Both menus show them: the trainer's own panel (ui/trainer_menu.h) and the global menu's
// Trainer page (ui/menu_lists.h). Main thread only.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace ui::trainerpages
{
    enum Page
    {
        Main,
        Player,
        Weapons,
        WeaponList,
        Vehicles,
        VehicleList,
        Teleport,
        Camera,
        World,
        Missions,
        StoryList,
        JobList,
    };
    constexpr int kPageCount = JobList + 1;
    enum class Value
    {
        None,
        On,
        Off,
        Choice,
        Page,
    };

    struct Row
    {
        std::string label;
        Value kind = Value::None;
        std::string value; // Choice
        std::string help;
        std::function<void()> select;    // Enter / A
        std::function<void(int)> change; // Left / Right: -1 / +1
        bool enabled = true;
        bool leaves = false; // the player wants to see it happen: the global menu closes and lets the game run
    };

    struct Level
    {
        Page page;
        int selected = 0;
        int top = 0; // first row shown
    };

    const char *title(Page page);
    int wrap(int v, int n); // into 0..n-1
    void opened();          // a menu with these pages just opened: the hour shown is the game's

    // `stack`: the pages open, the shown one last; a row that opens a page pushes it. It must outlive the rows.
    std::vector<Row> build(Page page, std::vector<Level> &stack);
}
