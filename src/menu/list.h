// A page of the global menu whose rows are not settings: the game gives the rows and takes what the player does with them (the
// trainer and the mods' own settings, ui/menu_lists.h). Main thread only.
#pragma once

#include <string>
#include <vector>

namespace vcs::menu
{
    struct ListRow
    {
        enum Kind
        {
            Action,
            On,
            Off,
            Choice, // `value` between arrows
            Opens,  // another page
            Key,    // `value`: the key's name; bind() gives it another
        };
        std::string section, label;
        Kind kind = Action;
        std::string value, help;
        bool enabled = true;
    };

    class ListSource
    {
    public:
        virtual ~ListSource() = default;
        virtual void opened() {}              // the menu came to this page
        virtual std::string title() = 0;      // of the page shown; empty: the list's first
        virtual std::vector<ListRow> rows() = 0; // every frame
        virtual int row() { return 0; }       // the one to select on a page just shown
        virtual bool select(int row) = 0;     // true: the menu closes and the game runs
        virtual void change(int row, int direction) = 0;
        virtual void bind(int /*row*/, int /*key*/) {} // a platform::Key
        virtual bool back() { return false; } // to the page before; false: this was the first
    };
}
