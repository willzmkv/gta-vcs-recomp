// [gta-recomp][sa] Runtime stability guard for entity world insertion (CWorld::Add / CPhysical::Add) and ped spawning
// (CPopulation::AddPed) in GTA: Vice City Stories (SLUS-21590).
//
// Switches (Rule 1):
//   VCS_SPAWNGUARD=0  disable spawn/world-add validation guards (default: on)
//   VCS_BUOYANCY_GUARD=0  sweep an empty collision box in water as the original does: it never ends (default: on)
#pragma once

#include "game/vcs_guest.h"

#include <cstdint>

class PS2Runtime;

namespace vcs
{
    // The cop type (0 street, 1 .. 6: CCopPed's constructor FUN_00324D08, its table at 0x4B7700) whose policeman wears a
    // model; -1: no policeman's model.
    constexpr int copTypeOfModel(uint32_t model) noexcept
    {
        switch (model)
        {
        case 8u: return 0;
        case 10u: return 1;
        case 9u: return 2;
        case 11u: return 4;
        case 0x75u:
        case 0x76u: return 5;
        case 0x77u: return 6;
        default: return -1;
        }
    }
}

namespace vcs::spawnguard
{
    // Verified VCS SLUS-21590 CEntity offsets (docs/game-internals.md): vtable lives at +0x5C (NOT +0x00 like SA).
    constexpr uint32_t kEntityFlagsOff = 0x48u;
    constexpr uint32_t kEntityVtableOff = 0x5Cu;
    constexpr uint64_t kFlagBigBuilding = 0x00800000ULL;
    constexpr uint32_t kVtableAddSlotOff = 0x08u;          // called by CWorld::Add (0x0018F8F8)
    constexpr uint32_t kVtableGetBoundRectSlotOff = 0x2Cu; // called by CPhysical::Add (0x00347348)

    enum class RejectReason : uint8_t
    {
        Ok = 0,
        NullOrUnaligned,
        OutOfRam,
        BadVtable,
        MissingVtableTarget,
        InvalidModelId,
        BadPosPtr,
    };

    using FunctionExistsFn = bool (*)(uint32_t addr, void *user) noexcept;

    // Pure testable seam: validate `entityAddr` bounds and (when `requireVtable`) its `+0x5C` vtable dispatch target.
    RejectReason validateEntityVtableCall(const uint8_t *ram, uint32_t entityAddr, uint32_t entityMinSize,
                                          uint32_t vtableSlotOff, bool requireVtable, FunctionExistsFn fnExists,
                                          void *user, const vcs_guest::ExtendedLayout &layout) noexcept;

    // Pure testable seam: validate CPopulation::AddPed (0x002B2908) modelId and CVector* pos arguments.
    // Note: modelId == 0 is VALID in VCS (FUN_002D85C8 substitutes the player's model index).
    RejectReason validateAddPedArgs(const uint8_t *ram, int32_t modelId, uint32_t posAddr, uint32_t modelCount,
                                    const vcs_guest::ExtendedLayout &layout) noexcept;

    void install(PS2Runtime &runtime);
    bool enabled() noexcept;
}
