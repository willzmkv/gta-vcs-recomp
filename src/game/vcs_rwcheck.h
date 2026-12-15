// [gta-recomp][sa] RSL hierarchy cycle guard and RslObject ownership/delete guard for GTA: Vice City Stories
// (SLUS-21590).
//
// Switches (Rule 1):
//   VCS_RW_GUARD=0       disable all RSL hierarchy and RslObject delete guards (default: on)
//   VCS_RW_LOOP_GUARD=0  disable RslNode tree cycle / bad-link sanitization (default: on)
//   VCS_RW_CHECK=1       enable diagnostic logging of shared/dangling RslObject transitions (default: off)
#pragma once

#include "game/vcs_guest.h"

#include <array>
#include <cstddef>
#include <cstdint>

class PS2Runtime;

namespace vcs::rwcheck
{
    // Verified VCS SLUS-21590 RSL layout constants (docs/game-internals.md).
    constexpr uint32_t kRslNodeSize = 0x9Cu;
    constexpr uint32_t kRslNodeFlagsOff = 0x03u;
    constexpr uint32_t kRslNodeParentOff = 0x04u;
    constexpr uint32_t kRslNodeChildOff = 0x90u;
    constexpr uint32_t kRslNodeSiblingOff = 0x94u;
    constexpr uint32_t kRslNodeRootOff = 0x98u;
    constexpr uint32_t kRslObjMinSize = 0x1Cu; // RslElementGroupDestroy (0x002C0178) reads +0x18

    constexpr uint32_t kEntityExtMatrixOff = 0x40u;
    constexpr uint32_t kEntityRwObjectOff = 0x50u;
    constexpr uint32_t kEntityMinSize = 0x60u;

    // Normal VCS skeletons have < 50 bones; 256 fast steps triggers zero-cost cycle sanitization only on anomalies.
    constexpr uint32_t kFastStepCap = 256u;
    constexpr uint32_t kMaxSanitizeNodes = 512u;

    struct NodeTreeRepair
    {
        uint32_t visited = 0;
        uint32_t cyclesBroken = 0;
        uint32_t badLinksCleared = 0;
        bool badRoot = false;
        bool truncated = false;
    };

    enum class DeleteDecision : uint8_t
    {
        Proceed = 0,
        SkipNull,
        InvalidEntity,
        ClearCorrupt,
        DetachShared,
    };

    // Pure testable seam: iteratively sanitize an RslNode subtree rooted at `rootChildAddr`, severing any
    // child (+0x90) / sibling (+0x94) cycles and clearing out-of-RAM / misaligned links (zero heap allocation).
    NodeTreeRepair sanitizeNodeTree(uint8_t *ram, uint32_t rootChildAddr, uint32_t maxNodes,
                                    const vcs_guest::ExtendedLayout &layout) noexcept;

    // Pure testable seam: fixed-capacity, zero-allocation ownership tracker for `RslObject* -> owner CEntity*`
    // handoffs across AttachToRwObject / DetachFromRwObject / DeleteRwObject / RslElementDestroy /
    // RslElementGroupDestroy. Bounded size prevents unbounded guest-address map growth (#115).
    class RslOwnershipTable
    {
    public:
        static constexpr size_t kCapacity = 4096u; // power of 2; direct-mapped with 4-way set associativity
        static constexpr size_t kWays = 4u;
        static constexpr size_t kSets = kCapacity / kWays;

        void onAttach(uint32_t entityAddr, uint32_t rwObjAddr) noexcept;
        void onDetach(uint32_t entityAddr, uint32_t rwObjAddr) noexcept;
        void onDestroy(uint32_t rwObjAddr) noexcept;
        uint32_t ownerOf(uint32_t rwObjAddr) const noexcept;
        size_t size() const noexcept { return m_count; }
        void clear() noexcept;

        // Inspect entity+0x50 before DeleteRwObject; repairs corrupt pointer or detaches shared ownership without destroy.
        DeleteDecision checkDeleteRwObject(uint8_t *ram, uint32_t entityAddr,
                                           const vcs_guest::ExtendedLayout &layout) noexcept;

    private:
        struct Slot
        {
            uint32_t rwObj = 0u;
            uint32_t owner = 0u;
            uint32_t stamp = 0u;
        };
        std::array<Slot, kCapacity> m_slots{};
        size_t m_count = 0u;
        uint32_t m_stamp = 0u;
    };

    void install(PS2Runtime &runtime);
    bool enabled() noexcept;
    bool loopGuardEnabled() noexcept;

    // Cold-path hook called by rwFrameUpdateNative in vcs_overrides.cpp only when an RslNode tree exceeds
    // kFastStepCap steps or encounters an out-of-RAM/misaligned pointer.
    bool sanitizeFrameUpdateAnomaly(uint8_t *ram, uint32_t rootChildAddr) noexcept;

    // Fast validation for native RSL fast paths (e.g., frameGetLtmImpl / frameUpdateRootImpl in vcs_rsl_render_native)
    // that bypass the guest 0x001B5040 hook; records and blocks corrupt root pointers when loopGuardEnabled().
    bool validateNodeRoot(uint32_t rootAddr, const char *where) noexcept;

    // Current extended guest-RAM layout reflecting live world_hd::radius().
    vcs_guest::ExtendedLayout activeGuestLayout() noexcept;
}
