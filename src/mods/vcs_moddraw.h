// [vcs][sa] Host-side hybrid PC model renderer (`vcs_moddraw`): full-resolution PC .dff / .txd meshes and RGBA8
// textures on the host without 128x128 4/8-bit XTX quantization or PS2 streaming heap inflation.
//
// Architectural note (Master Plan Task 5.3 Phase B): unlike SA (which uses `ps2_chain_observer.h`), VCS integrates
// natively with `vcs_rsl_render_native.cpp` and `GSNativeDraw::VcsLit` (`vcs_hle_world.cpp`).
// Supports:
//   - Full-res RGBA8 PC textures decoded via `vcs::rwconv::decodePcTxd`
//   - Primary / secondary / tertiary / quaternary vehicle paint tinting & paintjobs
//   - ImVehFt-style vehicle lights (headlights, taillights, brake, reverse, turn signals) & steering wheel angle
//   - Ped bone matrix palette skinning for PC ped skins
// Rule 1 switch: VCS_MODDRAW=0 disables host hybrid PC model rendering.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace vcs::moddraw
{
    struct PcVertex
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        float nx = 0.0f, ny = 0.0f, nz = 1.0f;
        float u = 0.0f, v = 0.0f;
        uint8_t boneIdx[4] = {0, 0, 0, 0};
        float boneWeight[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    };

    struct PcMaterial
    {
        std::string texture;
        uint8_t rgba[4] = {255, 255, 255, 255};
        int paintSlot = -1; // 0 primary, 1 secondary, 2 tertiary, 3 quaternary, -1 none
        bool isGlass = false;
        uint8_t lightMask = 0; // bit0 FL, bit1 FR, bit2 RL, bit3 RR, bit4 brake, bit5 reverse, bit6 turnL, bit7 turnR
    };

    struct PcSubMesh
    {
        uint32_t materialIndex = 0;
        std::vector<uint32_t> indices;
    };

    struct PcTexture
    {
        std::string name;
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> rgba;
    };

    struct PcModelAsset
    {
        uint32_t modelId = 0;
        std::string name;
        bool skinned = false;
        std::vector<PcVertex> vertices;
        std::vector<PcMaterial> materials;
        std::vector<PcSubMesh> meshes;
        std::vector<PcTexture> textures;
    };

    struct VehicleFeatures
    {
        uint8_t paintRgba[4][4] = {
            {255, 255, 255, 255},
            {255, 255, 255, 255},
            {192, 192, 192, 255},
            {176, 176, 176, 255},
        };
        int paintjob = -1;
        uint8_t activeLights = 0; // matches PcMaterial::lightMask bits
        float steerAngleRad = 0.0f;
    };

    struct PedPose
    {
        // Row-major 4x4 bone matrices (at most 64 bones).
        std::vector<std::array<float, 16>> bones;
    };

    struct LitVertex
    {
        float x, y, z;
        float nx, ny, nz;
        float u, v;
        uint32_t abgr;
    };

    struct LitBatch
    {
        std::string texture;
        bool translucent = false;
        bool emissive = false;
        std::vector<LitVertex> vertices;
        std::vector<uint32_t> indices;
    };

    bool enabled() noexcept;
    void setEnabled(bool on) noexcept;

    // Parses a PC RenderWare .dff (+ optional .txd) into a host-side PcModelAsset.
    bool loadPcModel(uint32_t modelId, const std::string &name, const std::vector<uint8_t> &dffBytes,
                     const std::vector<uint8_t> *txdBytes, PcModelAsset &out, std::string &report);

    void registerModel(PcModelAsset asset);
    void unregisterModel(uint32_t modelId);
    void clearModels();
    bool hasModel(uint32_t modelId) noexcept;
    size_t modelCount() noexcept;

    // Builds world-transformed GSNativeDraw::VcsLit-ready vertex batches for `modelId`.
    bool buildLitBatches(uint32_t modelId, const float worldMat4x4[16], const VehicleFeatures *veh,
                         const PedPose *pose, std::vector<LitBatch> &outBatches);

    void installControlCommand();
} // namespace vcs::moddraw
