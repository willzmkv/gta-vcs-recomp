// [gta-recomp][sa] Runtime stability guard for physics state (NaN/Inf/absurd pos/vel/matrix) and sector/entry linked
// lists in GTA: Vice City Stories (SLUS-21590).
//
// Switches (Rule 1):
//   VCS_PHYSGUARD=0        disable all physics sanitization and list cycle guards (default: on)
//   VCS_PHYS_LOOP_GUARD=0  disable sector / moving / EntryInfoNode cycle breaking (default: on)
#pragma once

#include "game/vcs_guest.h"

#include <cstdint>

class PS2Runtime;

namespace vcs::physguard
{
    // Verified VCS SLUS-21590 CEntity / CPhysical / CWorld layout constants (docs/game-internals.md).
    constexpr uint32_t kEntitySize = 0x60u;
    constexpr uint32_t kPhysicalMinSize = 0x150u;
    constexpr uint32_t kMatrixRightOff = 0x00u;
    constexpr uint32_t kMatrixForwardOff = 0x10u;
    constexpr uint32_t kMatrixUpOff = 0x20u;
    constexpr uint32_t kMatrixPosOff = 0x30u;
    constexpr uint32_t kExtMatrixPtrOff = 0x40u;
    constexpr uint32_t kEntityFlagsOff = 0x48u;
    constexpr uint32_t kTurnSpeedOff = 0x70u;
    constexpr uint32_t kFrictionMoveSpeedOff = 0x80u;
    constexpr uint32_t kFrictionTurnSpeedOff = 0x90u;
    constexpr uint32_t kEntryInfoListOff = 0xE4u;
    constexpr uint32_t kMoveSpeedOff = 0x140u;

    // CPtrNodeDoubleLink (0x0C bytes): { +0x00 item, +0x04 prev, +0x08 next }.
    constexpr uint32_t kPtrNodeSize = 0x0Cu;
    constexpr uint32_t kPtrNodeNextOff = 0x08u;

    // CEntryInfoNode (0x14 bytes): { +0x00 listPtr, +0x04 ptrNode, +0x08 sector, +0x0C prev, +0x10 next }.
    constexpr uint32_t kEntryNodeSize = 0x14u;
    constexpr uint32_t kEntryNodeNextOff = 0x10u;

    // Generous ceilings: Rockstar games legitimately park objects far below the map (z <= -2000) and move kinematic
    // objects (e.g. Ferris Wheel carriages) hundreds of units on placement; EE float overflow produces +-3e36 / NaN.
    constexpr float kMaxPosXY = 100000.0f;
    constexpr float kMinPosZ = -100000.0f;
    constexpr float kMaxPosZ = 100000.0f;
    constexpr float kMaxMoveSpeed = 25.0f;         // ~4500 km/h for vehicles/peds (ApplyMoveForce clamps to 4.0)
    constexpr float kMaxObjectMoveSpeed = 2000.0f; // allows 1-frame kinematic script placement of CObjects
    constexpr float kMaxTurnSpeed = 20.0f;         // rad/step (matches SA's kMaxTurn; crashes reach ~5 rad/step)
    constexpr float kMaxBasisComponent = 100.0f;

    struct SanitizeResult
    {
        bool invalidEntity = false;
        bool modified = false;
        bool posFixed = false;
        bool velFixed = false;
        bool matFixed = false;
        bool extMatFixed = false;
    };

    struct ListRepairResult
    {
        uint32_t visited = 0;
        bool brokeCycle = false;
        bool brokeBadLink = false;
        bool truncated = false;
    };

    // Pure testable seam: validate/repair one CPhysical's embedded matrix, external RslMatrix*, and velocity vectors.
    // Updates `lastGoodPos` / `hasLastGood` when position is valid; restores `lastGoodPos` (or safe default) if invalid.
    SanitizeResult sanitizePhysical(uint8_t *ram, uint32_t entityAddr, float lastGoodPos[3], bool &hasLastGood,
                                    const vcs_guest::ExtendedLayout &layout) noexcept;

    // Pure testable seam: Floyd cycle detection + bad-pointer/cap breaking for an intrusive singly/doubly-linked list
    // whose head pointer lives at `headFieldAddr`, with next-pointer offset `nextOff` inside `nodeSize`-byte nodes.
    ListRepairResult breakPtrListCycle(uint8_t *ram, uint32_t headFieldAddr, uint32_t nextOff, uint32_t nodeSize,
                                       uint32_t maxNodes, const vcs_guest::ExtendedLayout &layout) noexcept;

    void install(PS2Runtime &runtime);
    bool enabled() noexcept;
    bool loopGuardEnabled() noexcept;
}
