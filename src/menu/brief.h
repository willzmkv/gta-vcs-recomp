// The global menu's Brief page: the game's last messages as the game gives them. Main thread only.
#pragma once

#include <string>
#include <vector>

namespace vcs::menu
{
    constexpr char kControlFrom = '\x01', kControlTo = '\x02'; // around a control's name in a text: drawn as a key

    struct BriefLine
    {
        enum Kind { Dialogue, Help, Objective };
        Kind kind = Objective;
        std::string speaker; // Dialogue: their name; empty when it is not known
        std::string text;
    };

    class BriefSource
    {
    public:
        virtual ~BriefSource() = default;
        virtual void opened() = 0;
        virtual bool waiting() = 0;                      // the game has not answered yet
        virtual const std::vector<BriefLine> &lines() = 0; // the oldest first
    };
}
