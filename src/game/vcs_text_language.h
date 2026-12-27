// The language of the game's text. Which one it shows is told by the text itself: the disc's file for English may hold a
// translation (a Portuguese one; game-internals.md 6n), which the game's own setting cannot say. The global menu follows it
// (menu/language.h). Display > Language chooses it, at once: the game reads its text again with its own routine.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

class PS2Runtime;

namespace vcs::textlanguage
{
    void registerSettings(void (*changed)()); // changed: the mods' files are to be worked out again
    void install(PS2Runtime &runtime);
    void onFrameKick(const uint8_t *rdram);
    int current(); // a vcs::menu::Language; -1: no text read yet, or none of these. Any thread

    // For the mod loader (mods/modloader.cpp), whose files the text comes from.
    constexpr const char *kPortugueseMod = "mods.pt_br__vcs_rec_"; // the translation that ships with the releases
    bool usesMod(bool switchedOn);  // the translation's mod is read: its own switch, or what the language chosen says
    bool decidesMod();              // the language chosen decides it, not its switch
    std::vector<uint8_t> english(); // for ENGLISH.GXT, when English is chosen and the disc's file is a translation; else empty
    void filesReady(const std::string &which); // the files are in place; `which` tells one state of them from another
}
