// PC VC RenderWare files converted into VCS's own (docs/MODS.md "PC VC cars in VCS", FORK.md T9): the same
// conversions as tools/dff2mdl.py and tools/txd2xtx.py, byte for byte (tools/rwconv_check.py compares them), so a VC car
// mod's `comet.dff` + `comet.txd` in a mod folder load as VCS's `comet` without a step ahead of time.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vcs::rwconv
{
    // A VC car's .dff onto a VCS vehicle model (an `ldm` resource: the vehicle replaced, from the disc) - its handling,
    // collision and wheels stay - or a weapon's onto a VCS weapon's (a model of one element). `txd`: the .txd beside it
    // (its texture names; may be null). `weapon`: the VCS weapon replaced (a weapon's model) - its parts move from VC's
    // place in the hand to VCS's (tools/weaponfit.py), and its HUD icon (the texture of its name in VCS's dictionary)
    // stays: materials naming VC's texture of that name use it as `<name>_pc`, as txdToXtx writes it.
    // False (and `report` says why) when either file is not what it should be.
    bool dffToMdl(const std::vector<uint8_t> &dff, const std::vector<uint8_t> &templateMdl, const std::vector<uint8_t> *txd,
                  std::vector<uint8_t> &out, std::string &report, const std::string &weapon = {});

    // [vcs][sa] Pure helpers for Phase A fixes (unit-tested in selftest.cpp):
    // Maps PC vehicle material marker colors: 0=primary (60,255,0), 1=secondary (255,0,175),
    // 2=tertiary (0,255,255 -> secondary/neutral), 3=quaternary (255,0,255 -> primary/neutral), -1=none.
    int classifyVehiclePaintColor(uint8_t r, uint8_t g, uint8_t b, bool extraColors) noexcept;
    // Matches a VCS dummy base name (e.g. "bonnet") against PC atomic frame names including common typos ("bonet_ok").
    int matchDamageablePartName(const std::string &dummyBase, bool damaged, const std::vector<std::string> &atomicNames,
                                const std::vector<char> &used) noexcept;
    // Computes translation needed to recenter a misplaced damaged part onto its paired intact part's local AABB center.
    bool computeDamagedAtOkShift(const double okMin[3], const double okMax[3], const double damMin[3],
                                 const double damMax[3], double outShift[3]) noexcept;

    // [vcs][sa] Extracts one named wheel frame (or first wheel frame) from a PC wheels.dff onto a VCS single-element wheel .mdl.
    bool dffToWheelMdl(const std::vector<uint8_t> &dff, const std::vector<uint8_t> &templateMdl,
                       const std::vector<uint8_t> *txd, const std::string &wheelPartName, std::vector<uint8_t> &out,
                       std::string &report);

    // [vcs][sa] Full-resolution RGBA8 decoded PC .txd entry (no 128px downscale or 4/8-bit palette quantization):
    // shared by vcs_moddraw (host hybrid PC renderer) and vcs_texmod (name-based texture replacement).
    struct DecodedPcTexture
    {
        std::string name;
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> rgba; // tightly packed width * height * 4
    };
    bool decodePcTxd(const std::vector<uint8_t> &txd, std::vector<DecodedPcTexture> &out, std::string &report);

    // A PC (D3D8: VC's, D3D9: SA's) .txd into a VCS texture dictionary (a `tex` resource): each texture's top level, halved down to
    // `maxSize` pixels, quantised to 4 or 8 bit. `keep`: the VCS dictionary it replaces (may be null) - its textures
    // the .txd has no name for follow as they are (the parts of the VCS model the conversion keeps use them).
    // `preserve`: the .txd's texture of that name is written as `<name>_pc`, so VCS's own stays (dffToMdl).
    bool txdToXtx(const std::vector<uint8_t> &txd, int maxSize, const std::vector<uint8_t> *keep, std::vector<uint8_t> &out,
                  std::string &report, const std::string &preserve = {});

    // The VCS model a VC car's or weapon's file name stands for: VCS shortened some names to 8 letters (`police` ->
    // `policem`) and has some weapons under its own (`colt45` -> `beretta`); the name itself otherwise (lower case).
    // tools/dff2mdl.py VC_NAMES.
    std::string vcsName(const std::string &vcName);

    // `vcs.exe --rwconv-dff DFF TEMPLATE OUT [TXD] [--weapon NAME]` / `--rwconv-txd TXD OUT [VCS.xtx] [--preserve NAME]`: the
    // conversions on their own (for tools/rwconv_check.py); returns the exit code, or -1 when argv is no such command.
    int commandLine(int argc, char *argv[]);
}
