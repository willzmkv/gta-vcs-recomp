// [vcs][sa] Keyboard / Binding Map model (Master Plan Task 5.6, Global Menu 2.0.0).
// Builds a read-only ownership map of every registered `settings::Type::Key` binding and detects
// accidental same-group key conflicts so the Keyboard Map screen (picture/list view) stays driven
// directly by the settings registry.
#pragma once

#include "settings/settings.h"

#include <map>
#include <string>
#include <vector>

namespace vcs::keymap
{
    struct BindingEntry
    {
        std::string settingKey;
        std::string label;
        std::string group;
        int keyCode = 0;
        bool optional = false;
    };

    struct KeyConflict
    {
        int keyCode = 0;
        std::string group;
        std::string firstAction;
        std::string secondAction;
    };

    struct MapSnapshot
    {
        std::map<int, std::vector<BindingEntry>> byKeyCode;
        std::vector<KeyConflict> conflicts;

        static MapSnapshot build(const std::vector<BindingEntry> &entries)
        {
            MapSnapshot snap;
            for (const BindingEntry &e : entries)
            {
                if (e.keyCode <= 0)
                    continue;
                auto &list = snap.byKeyCode[e.keyCode];
                for (const BindingEntry &prev : list)
                {
                    if (!e.group.empty() && prev.group == e.group)
                        snap.conflicts.push_back({e.keyCode, e.group, prev.label, e.label});
                }
                list.push_back(e);
            }
            return snap;
        }

        static MapSnapshot fromSettings()
        {
            std::vector<BindingEntry> entries;
            for (const settings::Spec &s : settings::all())
            {
                if (s.type != settings::Type::Key)
                    continue;
                entries.push_back({s.key, s.label, s.group, settings::value(s.key), s.optional});
            }
            return build(entries);
        }
    };
} // namespace vcs::keymap
