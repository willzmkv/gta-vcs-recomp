// [vcs][sa] Tool keys core decision logic (header-only, no game/SDL state: tested in selftest.cpp).
//
// Single source of truth for how port tool keys fire (F8 screenshot, F3 debug overlay, F4 perf CSV,
// F9 bugshot, F12 video record) in Plain, Chord (Ctrl+Shift+F*), or Off mode, and which keys are
// hidden from mod scripts.
#pragma once

#include "platform/platform.h"

#include <cstddef>
#include <string>

namespace vcs::toolkeys
{
    // controls.tool_keys (VCS_TOOL_KEYS=0|1|2): how tool hotkeys are read.
    enum class Mode
    {
        Off = 0,   // no direct tool keys at all
        Chord = 1, // Ctrl+Shift (controls.tool_chord) + key; leaves plain F-keys free for mods
        Plain = 2, // plain F-keys (authentic VCS port default)
    };

    // controls.tool_chord (VCS_TOOL_CHORD=0|1|2): modifiers required in Chord mode.
    enum class Chord
    {
        CtrlShift = 0, // default: avoids Alt+F4 on Windows
        AltShift = 1,
        CtrlAlt = 2,
    };

    enum class Tool
    {
        Screenshot,
        BugCapture,
        Record,
        DebugOverlay,
        PerfLog,
        Count,
    };
    constexpr int kToolCount = static_cast<int>(Tool::Count);

    struct ToolInfo
    {
        Tool tool;
        const char *id;
        const char *label;
        const char *setting;
        int defaultKey;
    };

    inline const ToolInfo &toolInfo(Tool t) noexcept
    {
        static const ToolInfo table[kToolCount] = {
            {Tool::Screenshot, "screenshot", "Screenshot", "controls.screenshot_key", platform::KEY_F8},
            {Tool::BugCapture, "bugshot", "Bug capture", "controls.bugshot_key", platform::KEY_F9},
            {Tool::Record, "record", "Record video", "controls.record_key", platform::KEY_F12},
            {Tool::DebugOverlay, "debug", "Debug overlay", "controls.dbg_key", platform::KEY_F3},
            {Tool::PerfLog, "perf", "Performance log (CSV)", "controls.perf_key", platform::KEY_F4},
        };
        const int idx = static_cast<int>(t);
        return table[(idx >= 0 && idx < kToolCount) ? idx : 0];
    }

    struct Mods
    {
        bool ctrl = false;
        bool shift = false;
        bool alt = false;
    };

    inline Mode toolModeFrom(int v) noexcept
    {
        return v == 0 ? Mode::Off : v == 1 ? Mode::Chord : Mode::Plain;
    }

    inline Chord chordFrom(int v) noexcept
    {
        return v == 1 ? Chord::AltShift : v == 2 ? Chord::CtrlAlt : Chord::CtrlShift;
    }

    inline bool chordHeld(Chord c, const Mods &m) noexcept
    {
        switch (c)
        {
        case Chord::AltShift: return m.alt && m.shift;
        case Chord::CtrlAlt: return m.ctrl && m.alt;
        case Chord::CtrlShift: break;
        }
        return m.ctrl && m.shift;
    }

    inline bool fires(Mode mode, Chord chord, const Mods &m, bool bound, bool keyEdge) noexcept
    {
        if (!bound || !keyEdge)
            return false;
        switch (mode)
        {
        case Mode::Off: return false;
        case Mode::Plain: return true;
        case Mode::Chord: break;
        }
        return chordHeld(chord, m);
    }

    inline bool swallowedForMods(Mode mode, Chord chord, const Mods &m, int key, const int *toolKeys, size_t n) noexcept
    {
        if (mode != Mode::Chord || key <= 0 || !chordHeld(chord, m))
            return false;
        for (size_t i = 0; i < n; ++i)
            if (toolKeys[i] == key)
                return true;
        return false;
    }

    inline bool portKey(int key, int menuKey, int trainerKey = platform::KEY_F5) noexcept
    {
        return key > 0 && (key == platform::KEY_ESCAPE || key == menuKey || key == trainerKey || key == platform::KEY_INSERT);
    }

    inline const char *chordName(Chord c) noexcept
    {
        switch (c)
        {
        case Chord::AltShift: return "Alt+Shift";
        case Chord::CtrlAlt: return "Ctrl+Alt";
        case Chord::CtrlShift: break;
        }
        return "Ctrl+Shift";
    }

    inline std::string chordLabel(Mode mode, Chord chord, const std::string &keyName)
    {
        if (mode == Mode::Off || keyName.empty())
            return "";
        return mode == Mode::Chord ? std::string(chordName(chord)) + "+" + keyName : keyName;
    }
} // namespace vcs::toolkeys
