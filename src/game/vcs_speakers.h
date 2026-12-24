// Who says a line of the game's: by its text's key (speakers.inc).
#pragma once

#include <string>

namespace vcs::speakers
{
    // null: not a spoken line known here; "": spoken, by someone without a name
    const char *of(const std::string &key);
}
