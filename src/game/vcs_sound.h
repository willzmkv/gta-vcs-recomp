// VCS sound without the IOP (docs/NATIVE_PORT_ROADMAP.md milestone 6 step 2; docs/game-internals.md 9).
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

class PS2Runtime;

namespace vcs
{
    // Serves CDSTREAM.IRX's two sound RPC servers on the host - 0x65686579 (sound effects: banks, the per-frame voice
    // block) and 0x65686578 (streamed music / radio / cutscene audio) - through a native libsd and its own SPU2 core,
    // and makes that SPU2 the audio output. False with VCS_NATIVE_SOUND=0, which keeps the emulated IOP's (the
    // reference).
    bool installSoundHooks(PS2Runtime &runtime);

    // The sound stands still while `held` (the global menu pauses the game): the driver's time stops after a short fade, the
    // output gets silence, and the radio, speech and effects go on from the same sample afterwards. Commands are still taken.
    // Nothing with VCS_NATIVE_SOUND=0. Any thread.
    void holdSound(bool held);
    // The game's own menu sounds, for the global menu: what its pause menu plays (game-internals.md 9), from the disc's effect
    // banks, at the effects' level - also while the sound is held. Nothing with VCS_NATIVE_SOUND=0. Any thread.
    enum class MenuSound { Toggle, Move, Confirm, Back }; // Toggle: the menu opens or closes
    void playMenuSound(MenuSound sound);
    // A sound of our own, 16-bit mono at `rate`, at the effects' level times `volume`; one at a time, and it stands still with the
    // game's (holdSound). Null: ends it. Nothing with VCS_NATIVE_SOUND=0. Any thread.
    void playGameSound(std::shared_ptr<const std::vector<int16_t>> pcm, uint32_t rate, float volume);
    void muteSound(bool muted); // any thread: nothing is heard, but its time goes on

    // The second output (the police radio on a DualSense's speaker, game/vcs_dualsense.cpp): the effect voices `pick`
    // says yes to - by their sound, its bank and the voice (0-43: core 0's 24, then core 1's 20) - leave the mix and go
    // to ps2AudioAuxPush, asked again at every voice block. Null: none (the mix as it was). Any thread.
    using VoicePick = bool (*)(int sound, int bank, unsigned voice);
    void setSecondOutput(VoicePick pick);
}
