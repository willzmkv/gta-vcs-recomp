// [vcs][sa] Unified dispatcher for port tool keys (see game/vcs_toolkeys.h).
#include "game/vcs_toolkeys.h"

#include "platform/platform.h"
#include "runtime/ps2_control.h"
#include "runtime/ps2_perf.h"
#include "settings/settings.h"
#include "ui/global_menu.h"
#include "ui/settings_menu.h"

#include <atomic>

namespace vcs::toolkeys
{
    namespace
    {
        bool heldNow(int k) { return platform::keyDown(k) || ps2control::keyDown(k); }

        Mods currentMods()
        {
            Mods m;
            m.ctrl = heldNow(platform::KEY_LEFT_CONTROL) || heldNow(platform::KEY_RIGHT_CONTROL);
            m.shift = heldNow(platform::KEY_LEFT_SHIFT) || heldNow(platform::KEY_RIGHT_SHIFT);
            m.alt = heldNow(platform::KEY_LEFT_ALT) || heldNow(platform::KEY_RIGHT_ALT);
            return m;
        }

        size_t collectToolKeys(int (&out)[kToolCount])
        {
            size_t n = 0;
            for (int i = 0; i < kToolCount; ++i)
                if (const int k = toolKey(static_cast<Tool>(i)); k > 0)
                    out[n++] = k;
            return n;
        }

        std::atomic<unsigned> g_pending{0};
        std::atomic<int> g_fired[kToolCount]{};
    } // namespace

    Mode toolMode() { return toolModeFrom(settings::value("controls.tool_keys")); }
    Chord chord() { return chordFrom(settings::value("controls.tool_chord")); }
    int toolKey(Tool t) { return settings::value(toolInfo(t).setting); }

    void startTool(Tool t) { g_pending.fetch_or(1u << static_cast<int>(t), std::memory_order_acq_rel); }
    bool requestPending(Tool t) { return ((g_pending.load(std::memory_order_acquire) >> static_cast<int>(t)) & 1u) != 0u; }

    bool pressed(Tool t)
    {
        const unsigned bit = 1u << static_cast<int>(t);
        if ((g_pending.fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u)
        {
            g_fired[static_cast<int>(t)].fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        const int k = toolKey(t);
        if (k <= 0 || ui::settingsMenuWaitingForKey() || ui::globalMenuWaitingForKey())
            return false;
        const bool edge = platform::keyPressed(k) || ps2control::keyPressed(k);
        return fires(toolMode(), chord(), edge ? currentMods() : Mods{}, true, edge);
    }

    std::string toolKeyLabel(Tool t)
    {
        const int k = toolKey(t);
        return chordLabel(toolMode(), chord(), k > 0 ? platform::keyName(k) : "");
    }

    std::string toolKeysText()
    {
        std::string out;
        for (int i = 0; i < kToolCount; ++i)
        {
            const std::string l = toolKeyLabel(static_cast<Tool>(i));
            if (!l.empty())
                out += (out.empty() ? "" : ", ") + l + " " + toolInfo(static_cast<Tool>(i)).label;
        }
        return out;
    }

    bool hiddenFromMods(int key)
    {
        if (portKey(key, settings::value("controls.menu_key"), settings::value("controls.trainer_key")))
            return true;
        int keys[kToolCount];
        const size_t n = collectToolKeys(keys);
        return swallowedForMods(toolMode(), chord(), currentMods(), key, keys, n);
    }

    bool isPortSetting(const std::string &settingKey)
    {
        if (settingKey == "controls.menu_key" || settingKey == "controls.trainer_key" ||
            settingKey == "controls.freecam_key" || settingKey == "controls.global_menu_key")
            return true;
        for (int i = 0; i < kToolCount; ++i)
            if (settingKey == toolInfo(static_cast<Tool>(i)).setting)
                return true;
        return false;
    }

    std::vector<Reserved> reservedKeys()
    {
        std::vector<Reserved> r;
        if (const int mk = settings::value("controls.menu_key"); mk > 0)
            r.push_back({mk, "Settings menu", "controls.menu_key", false});
        if (const int tk = settings::value("controls.trainer_key"); tk > 0)
            r.push_back({tk, "Trainer menu", "controls.trainer_key", false});
        if (const int gk = settings::value("controls.global_menu_key"); gk > 0)
            r.push_back({gk, "New menu", "controls.global_menu_key", false});
        if (const int fk = settings::value("controls.freecam_key"); fk > 0)
            r.push_back({fk, "Free camera", "controls.freecam_key", false});
        r.push_back({platform::KEY_INSERT, "Trainer menu", "", false});
        r.push_back({platform::KEY_ESCAPE, "Pause menu", "", true});
        if (toolMode() == Mode::Plain)
            for (int i = 0; i < kToolCount; ++i)
                if (const int k = toolKey(static_cast<Tool>(i)); k > 0)
                    r.push_back({k, toolInfo(static_cast<Tool>(i)).label, toolInfo(static_cast<Tool>(i)).setting, false});
        return r;
    }

    void registerSettings()
    {
        using settings::Spec;
        using settings::Type;
        constexpr const char *kKeysPage = "Keyboard & mouse";
        constexpr const char *kMenusSec = "Menus";

        Spec s{};
        s.key = "controls.tool_keys";
        s.page = kKeysPage;
        s.section = kMenusSec;
        s.label = "Tool keys";
        s.help = "How tool keys (screenshot, debug overlay, perf log) trigger. Chord (Ctrl+Shift + key) leaves plain F-keys free for mods.";
        s.type = Type::Choice;
        s.choices = {{"Plain F-keys", static_cast<int>(Mode::Plain)},
                     {"Chord (Ctrl+Shift + key)", static_cast<int>(Mode::Chord)},
                     {"Off", static_cast<int>(Mode::Off)}};
        s.defaultValue = static_cast<int>(Mode::Plain);
        s.env = "VCS_TOOL_KEYS";
        settings::add(s);

        s = {};
        s.key = "controls.tool_chord";
        s.page = kKeysPage;
        s.section = kMenusSec;
        s.label = "Tool keys chord";
        s.help = "The modifier keys held with a tool's key when Tool keys is set to Chord.";
        s.type = Type::Choice;
        s.choices = {{"Ctrl+Shift", static_cast<int>(Chord::CtrlShift)},
                     {"Alt+Shift", static_cast<int>(Chord::AltShift)},
                     {"Ctrl+Alt", static_cast<int>(Chord::CtrlAlt)}};
        s.defaultValue = static_cast<int>(Chord::CtrlShift);
        s.env = "VCS_TOOL_CHORD";
        s.locked = [] { return toolMode() != Mode::Chord; };
        s.lockedValue = static_cast<int>(Chord::CtrlShift);
        s.lockedNote = "Used only when Tool keys is set to Chord.";
        settings::add(s);

        s = {};
        s.key = toolInfo(Tool::DebugOverlay).setting;
        s.page = kKeysPage;
        s.section = kMenusSec;
        s.label = toolInfo(Tool::DebugOverlay).label;
        s.help = "Toggles the performance and game-state debug overlay.";
        s.type = Type::Key;
        s.optional = true;
        s.group = "keys";
        s.defaultValue = toolInfo(Tool::DebugOverlay).defaultKey;
        settings::add(s);

        s = {};
        s.key = toolInfo(Tool::PerfLog).setting;
        s.page = kKeysPage;
        s.section = kMenusSec;
        s.label = toolInfo(Tool::PerfLog).label;
        s.help = "Starts and stops recording a frame-time CSV next to vcs.exe.";
        s.type = Type::Key;
        s.optional = true;
        s.group = "keys";
        s.defaultValue = toolInfo(Tool::PerfLog).defaultKey;
        settings::add(s);
    }

    void install()
    {
        ps2control::addCommand("toolkeys", [](const std::string &args, ps2control::Reply reply) {
            if (args.rfind("request ", 0) == 0)
            {
                const std::string id = args.substr(8);
                for (int i = 0; i < kToolCount; ++i)
                    if (id == toolInfo(static_cast<Tool>(i)).id)
                    {
                        startTool(static_cast<Tool>(i));
                        return reply("ok");
                    }
                return reply("error unknown tool");
            }
            std::string out = "ok mode=" + std::to_string(static_cast<int>(toolMode())) +
                              " chord=" + std::to_string(static_cast<int>(chord()));
            for (int i = 0; i < kToolCount; ++i)
                out += std::string(" ") + toolInfo(static_cast<Tool>(i)).id + "=" +
                       toolKeyLabel(static_cast<Tool>(i)) + "/" +
                       std::to_string(g_fired[i].load(std::memory_order_relaxed));
            reply(out);
        });
        ps2perf::setKeyTest([](bool perfLog) { return pressed(perfLog ? Tool::PerfLog : Tool::DebugOverlay); });
    }
} // namespace vcs::toolkeys
