// See keybind.h.
#include "settings/keybind.h"

#include "platform/platform.h"
#include "settings/settings.h"

#include <algorithm>
#include <iterator>

namespace settings
{
    const Spec *find(const std::string &key)
    {
        for (const Spec &s : all())
            if (s.key == key)
                return &s;
        return nullptr;
    }

    int bindableKey(const Spec &s, int pressed)
    {
        using namespace platform;
        if (std::string(keyName(pressed)) == "?")
            return 0;
        if (s.optional)
            switch (pressed)
            {
            case KEY_RIGHT_SHIFT: return KEY_LEFT_SHIFT;
            case KEY_RIGHT_CONTROL: return KEY_LEFT_CONTROL;
            case KEY_RIGHT_ALT: return KEY_LEFT_ALT;
            case KEY_KP_ENTER: return KEY_ENTER;
            case KEY_ESCAPE: return 0;
            default: return pressed;
            }
        static constexpr int kTaken[] = {KEY_ESCAPE, KEY_ENTER, KEY_KP_ENTER, KEY_BACKSPACE, KEY_SPACE, KEY_Q, KEY_E};
        const bool taken = std::find(std::begin(kTaken), std::end(kTaken), pressed) != std::end(kTaken) ||
                           (pressed >= KEY_RIGHT && pressed <= KEY_UP) || pressed >= KEY_LEFT_SHIFT;
        return taken ? 0 : pressed;
    }

    bool bindKey(const Spec &s, int key, std::string &refusal)
    {
        if (key != 0 && !s.group.empty())
            for (const Spec &o : all())
                if (&o != &s && o.type == Type::Key && !o.group.empty() && (o.group == s.group || !o.optional || !s.optional) &&
                    value(o.key) == key)
                {
                    if (!o.optional || !s.optional) // a menu key never takes a control's key, nor gives its own
                    {
                        refusal = std::string(platform::keyName(key)) + " is already \"" + o.label + "\" (" + o.page + ").";
                        return false;
                    }
                    set(o.key, 0);
                }
        refusal.clear();
        return set(s.key, key);
    }
}
