// [vcs][sa] Structured Help Card model for Global Menu 2.0.0 (Master Plan Task 5.6).
// Formats a setting or mod row's title, description, active badges (Restart required, Env override,
// Locked reason) without duplicating formatting strings across menu pages.
#pragma once

#include <string>
#include <vector>

namespace ui
{
    struct HelpCard
    {
        std::string title;
        std::string body;
        std::vector<std::string> badges;

        static HelpCard make(const std::string &label, const std::string &help, bool restartRequired,
                             bool envOverridden, const std::string &envName, bool locked,
                             const std::string &lockedNote)
        {
            HelpCard c;
            c.title = label;
            c.body = help;
            if (restartRequired)
                c.badges.push_back("Restart required");
            if (envOverridden)
                c.badges.push_back(envName.empty() ? "Environment override" : ("Env: " + envName));
            if (locked)
            {
                c.badges.push_back("Locked");
                if (!lockedNote.empty())
                {
                    if (!c.body.empty())
                        c.body += " ";
                    c.body += "(" + lockedNote + ")";
                }
            }
            return c;
        }
    };
} // namespace ui
