// Dismemberment: heads and limbs come off a ped killed by a gun, a blade or an explosion, and lie where they fall. The game
// kept GTA III's CPed::RemoveBodyPart but only ever hides the head; after the San Andreas mod Ultra Violence (rules only, no
// asset of it). docs/game-internals.md 12k.
#pragma once

#include <cstdint>

class PS2Runtime;

namespace vcs::gore
{
    void registerSettings(); // Enhancements > Combat > Dismemberment
    void install(PS2Runtime &runtime); // after distant::install: its CEntity::Render hook has to be the inner one

    // Game thread: this ped has lost a part (never the model the distant crowd is drawn with).
    bool severed(uint32_t ped);
    bool drawingPart(); // game thread: inside the draw of a part, the ped's bones are the part's
}
