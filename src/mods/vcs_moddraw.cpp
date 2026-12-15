// [vcs][sa] Host-side hybrid PC model renderer (see mods/vcs_moddraw.h).
#include "mods/vcs_moddraw.h"

#include "mods/rwconv.h"
#include "runtime/ps2_control.h"
#include "util/env.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace vcs::moddraw
{
    namespace
    {
        constexpr uint32_t kStruct = 0x01u, kString = 0x02u, kExtension = 0x03u, kTexture = 0x06u, kMaterial = 0x07u,
                           kMatList = 0x08u, kGeometry = 0x0Fu, kClump = 0x10u, kGeomList = 0x1Au, kBinMesh = 0x50Eu;

        std::atomic<bool> g_enabled{true};
        std::atomic<size_t> g_count{0};
        std::mutex g_mu;
        std::unordered_map<uint32_t, PcModelAsset> g_models;

        std::string lower(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        }

        uint32_t rdU32(const std::vector<uint8_t> &d, size_t at) noexcept
        {
            if (at + 4u > d.size())
                return 0u;
            uint32_t v = 0;
            std::memcpy(&v, d.data() + at, 4);
            return v;
        }

        float rdF32(const std::vector<uint8_t> &d, size_t at) noexcept
        {
            const uint32_t bits = rdU32(d, at);
            float f = 0.0f;
            std::memcpy(&f, &bits, 4);
            return std::isfinite(f) ? f : 0.0f;
        }

        uint32_t rwVersion(uint32_t libid) noexcept
        {
            return (libid & 0xFFFF0000u) ? ((((libid >> 14) & 0x3FF00u) + 0x30000u) | ((libid >> 16) & 0x3Fu))
                                         : (libid << 8);
        }

        struct RwChunk
        {
            uint32_t type = 0, libid = 0;
            size_t begin = 0, end = 0;
        };

        std::vector<RwChunk> listChunks(const std::vector<uint8_t> &d, size_t begin, size_t end)
        {
            std::vector<RwChunk> out;
            size_t at = begin;
            while (at + 12u <= end)
            {
                const uint32_t type = rdU32(d, at), sz = rdU32(d, at + 4u), lib = rdU32(d, at + 8u);
                const size_t ce = std::min(end, at + 12u + static_cast<size_t>(sz));
                out.push_back({type, lib, at + 12u, ce});
                at = ce;
            }
            return out;
        }

        bool findChild(const std::vector<uint8_t> &d, size_t begin, size_t end, uint32_t type, RwChunk &out)
        {
            for (const RwChunk &c : listChunks(d, begin, end))
                if (c.type == type)
                {
                    out = c;
                    return true;
                }
            return false;
        }

        uint8_t classifyLightMask(uint8_t r, uint8_t g, uint8_t b) noexcept
        {
            if (r == 0xFFu && g == 0xAFu && b == 0x00u) return 1u << 0; // front left
            if (r == 0x00u && g == 0xFFu && b == 0xC8u) return 1u << 1; // front right
            if (r == 0xB9u && g == 0xFFu && b == 0x00u) return 1u << 2; // rear left
            if (r == 0xFFu && g == 0x3Cu && b == 0x00u) return 1u << 3; // rear right
            if (r == 0xAFu && g == 0x00u && b == 0xFFu) return 1u << 4; // brake
            if (r == 0xFFu && g == 0xFFu && b == 0x00u) return 1u << 5; // reverse
            if (r == 0xFFu && g == 0x80u && b == 0x00u) return 1u << 6; // turn left
            if (r == 0x80u && g == 0xFFu && b == 0x00u) return 1u << 7; // turn right
            return 0u;
        }
    } // namespace

    bool enabled() noexcept { return g_enabled.load(std::memory_order_relaxed); }
    void setEnabled(bool on) noexcept { g_enabled.store(on, std::memory_order_relaxed); }

    bool loadPcModel(uint32_t modelId, const std::string &name, const std::vector<uint8_t> &dffBytes,
                     const std::vector<uint8_t> *txdBytes, PcModelAsset &out, std::string &report)
    {
        out = PcModelAsset{};
        out.modelId = modelId;
        out.name = name;
        report.clear();
        const auto top = listChunks(dffBytes, 0, dffBytes.size());
        if (top.empty() || top[0].type != kClump)
        {
            report = "not a RenderWare clump (.dff)";
            return false;
        }
        RwChunk gl{};
        if (!findChild(dffBytes, top[0].begin, top[0].end, kGeomList, gl))
        {
            report = "missing geometry list";
            return false;
        }
        for (const RwChunk &gc : listChunks(dffBytes, gl.begin, gl.end))
        {
            if (gc.type != kGeometry)
                continue;
            RwChunk st{};
            if (!findChild(dffBytes, gc.begin, gc.end, kStruct, st) || st.end - st.begin < 16u)
                continue;
            size_t at = st.begin;
            const uint32_t flags = rdU32(dffBytes, at), ntris = rdU32(dffBytes, at + 4u), nverts = rdU32(dffBytes, at + 8u);
            at += 16u;
            if (rwVersion(gc.libid) < 0x34000u)
                at += 12u;
            if (flags & 0x08u)
                at += static_cast<size_t>(nverts) * 4u;
            uint32_t nsets = (flags >> 16) & 0xFFu;
            if (!nsets)
                nsets = (flags & 0x80u) ? 2u : (flags & 0x04u) ? 1u : 0u;
            const size_t uvAt = at;
            at += static_cast<size_t>(nsets) * nverts * 8u;
            const size_t triAt = at;
            at += static_cast<size_t>(ntris) * 8u + 16u;
            if (at + 8u > st.end)
                continue;
            const uint32_t hasNormals = rdU32(dffBytes, at + 4u);
            at += 8u;
            const size_t posAt = at;
            at += static_cast<size_t>(nverts) * 12u;
            const size_t normAt = at;
            if (posAt + static_cast<size_t>(nverts) * 12u > st.end)
                continue;

            const uint32_t baseVert = static_cast<uint32_t>(out.vertices.size());
            out.vertices.reserve(out.vertices.size() + nverts);
            for (uint32_t i = 0; i < nverts; ++i)
            {
                PcVertex v{};
                v.x = rdF32(dffBytes, posAt + i * 12u);
                v.y = rdF32(dffBytes, posAt + i * 12u + 4u);
                v.z = rdF32(dffBytes, posAt + i * 12u + 8u);
                if (hasNormals && normAt + static_cast<size_t>(nverts) * 12u <= st.end)
                {
                    v.nx = rdF32(dffBytes, normAt + i * 12u);
                    v.ny = rdF32(dffBytes, normAt + i * 12u + 4u);
                    v.nz = rdF32(dffBytes, normAt + i * 12u + 8u);
                }
                if (nsets > 0u)
                {
                    v.u = rdF32(dffBytes, uvAt + i * 8u);
                    v.v = rdF32(dffBytes, uvAt + i * 8u + 4u);
                }
                out.vertices.push_back(v);
            }

            const uint32_t baseMat = static_cast<uint32_t>(out.materials.size());
            RwChunk ml{};
            if (findChild(dffBytes, gc.begin, gc.end, kMatList, ml))
            {
                for (const RwChunk &mc : listChunks(dffBytes, ml.begin, ml.end))
                {
                    if (mc.type != kMaterial)
                        continue;
                    PcMaterial pm{};
                    RwChunk ms{};
                    if (findChild(dffBytes, mc.begin, mc.end, kStruct, ms) && ms.end - ms.begin >= 8u)
                    {
                        for (int k = 0; k < 4; ++k)
                            pm.rgba[k] = dffBytes[ms.begin + 4u + k];
                    }
                    pm.paintSlot = vcs::rwconv::classifyVehiclePaintColor(pm.rgba[0], pm.rgba[1], pm.rgba[2], true);
                    pm.lightMask = classifyLightMask(pm.rgba[0], pm.rgba[1], pm.rgba[2]);
                    pm.isGlass = pm.rgba[3] < 245u;
                    RwChunk tc{}, sc{};
                    if (findChild(dffBytes, mc.begin, mc.end, kTexture, tc) && findChild(dffBytes, tc.begin, tc.end, kString, sc))
                    {
                        std::string tname;
                        for (size_t p = sc.begin; p < sc.end && dffBytes[p] != 0u; ++p)
                            tname.push_back(static_cast<char>(dffBytes[p]));
                        pm.texture = lower(tname);
                    }
                    out.materials.push_back(std::move(pm));
                }
            }
            if (out.materials.size() == baseMat)
                out.materials.push_back(PcMaterial{});

            // Prefer BinMesh PLG when present, otherwise use Geometry struct triangles.
            bool gotBinMesh = false;
            RwChunk ext{}, bm{};
            if (findChild(dffBytes, gc.begin, gc.end, kExtension, ext) &&
                findChild(dffBytes, ext.begin, ext.end, kBinMesh, bm) && bm.end - bm.begin >= 12u)
            {
                const uint32_t bflags = rdU32(dffBytes, bm.begin), nmesh = rdU32(dffBytes, bm.begin + 4u);
                size_t p = bm.begin + 12u;
                for (uint32_t m = 0; m < nmesh && p + 8u <= bm.end; ++m)
                {
                    const uint32_t cnt = rdU32(dffBytes, p), mat = rdU32(dffBytes, p + 4u);
                    p += 8u;
                    if (p + static_cast<size_t>(cnt) * 4u > bm.end)
                        break;
                    PcSubMesh sm{};
                    sm.materialIndex = std::min<uint32_t>(baseMat + mat, static_cast<uint32_t>(out.materials.size() - 1u));
                    if (bflags & 1u)
                    {
                        for (uint32_t j = 0; j + 2u < cnt; ++j)
                        {
                            const uint32_t a = rdU32(dffBytes, p + j * 4u);
                            const uint32_t b = rdU32(dffBytes, p + (j + 1u) * 4u);
                            const uint32_t c = rdU32(dffBytes, p + (j + 2u) * 4u);
                            if (a < nverts && b < nverts && c < nverts && a != b && b != c && a != c)
                            {
                                sm.indices.push_back(baseVert + ((j & 1u) ? b : a));
                                sm.indices.push_back(baseVert + ((j & 1u) ? a : b));
                                sm.indices.push_back(baseVert + c);
                            }
                        }
                    }
                    else
                    {
                        for (uint32_t j = 0; j + 2u < cnt; j += 3u)
                        {
                            const uint32_t a = rdU32(dffBytes, p + j * 4u);
                            const uint32_t b = rdU32(dffBytes, p + (j + 1u) * 4u);
                            const uint32_t c = rdU32(dffBytes, p + (j + 2u) * 4u);
                            if (a < nverts && b < nverts && c < nverts)
                            {
                                sm.indices.push_back(baseVert + a);
                                sm.indices.push_back(baseVert + b);
                                sm.indices.push_back(baseVert + c);
                            }
                        }
                    }
                    p += static_cast<size_t>(cnt) * 4u;
                    if (!sm.indices.empty())
                    {
                        out.meshes.push_back(std::move(sm));
                        gotBinMesh = true;
                    }
                }
            }
            if (!gotBinMesh && ntris > 0u)
            {
                PcSubMesh sm{};
                sm.materialIndex = baseMat;
                for (uint32_t i = 0; i < ntris; ++i)
                {
                    const uint32_t w0 = rdU32(dffBytes, triAt + i * 8u);
                    const uint32_t w1 = rdU32(dffBytes, triAt + i * 8u + 4u);
                    const uint32_t a = w0 >> 16, b = w0 & 0xFFFFu, c = w1 >> 16;
                    if (a < nverts && b < nverts && c < nverts)
                    {
                        sm.indices.push_back(baseVert + a);
                        sm.indices.push_back(baseVert + b);
                        sm.indices.push_back(baseVert + c);
                    }
                }
                if (!sm.indices.empty())
                    out.meshes.push_back(std::move(sm));
            }
        }

        if (txdBytes && !txdBytes->empty())
        {
            std::vector<vcs::rwconv::DecodedPcTexture> dec;
            std::string txdErr;
            if (vcs::rwconv::decodePcTxd(*txdBytes, dec, txdErr))
            {
                out.textures.reserve(dec.size());
                for (auto &t : dec)
                    out.textures.push_back({lower(t.name), t.width, t.height, std::move(t.rgba)});
            }
        }

        if (out.vertices.empty() || out.meshes.empty())
        {
            report = "no renderable geometry in .dff";
            return false;
        }
        report = "loaded " + std::to_string(out.vertices.size()) + " verts, " + std::to_string(out.meshes.size()) +
                 " meshes, " + std::to_string(out.textures.size()) + " full-res textures";
        return true;
    }

    void registerModel(PcModelAsset asset)
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_models[asset.modelId] = std::move(asset);
        g_count.store(g_models.size(), std::memory_order_release);
    }

    void unregisterModel(uint32_t modelId)
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_models.erase(modelId);
        g_count.store(g_models.size(), std::memory_order_release);
    }

    void clearModels()
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_models.clear();
        g_count.store(0, std::memory_order_release);
    }

    bool hasModel(uint32_t modelId) noexcept
    {
        if (!enabled() || g_count.load(std::memory_order_acquire) == 0u)
            return false;
        std::lock_guard<std::mutex> lock(g_mu);
        return g_models.find(modelId) != g_models.end();
    }

    size_t modelCount() noexcept { return g_count.load(std::memory_order_acquire); }

    bool buildLitBatches(uint32_t modelId, const float m[16], const VehicleFeatures *veh, const PedPose *pose,
                         std::vector<LitBatch> &outBatches)
    {
        outBatches.clear();
        if (!enabled() || !m)
            return false;
        std::lock_guard<std::mutex> lock(g_mu);
        auto it = g_models.find(modelId);
        if (it == g_models.end())
            return false;
        const PcModelAsset &asset = it->second;
        outBatches.reserve(asset.meshes.size());

        for (const PcSubMesh &sm : asset.meshes)
        {
            const PcMaterial &mat = asset.materials[std::min<size_t>(sm.materialIndex, asset.materials.size() - 1u)];
            uint8_t rgba[4] = {mat.rgba[0], mat.rgba[1], mat.rgba[2], mat.rgba[3]};
            if (veh && mat.paintSlot >= 0 && mat.paintSlot < 4)
            {
                rgba[0] = veh->paintRgba[mat.paintSlot][0];
                rgba[1] = veh->paintRgba[mat.paintSlot][1];
                rgba[2] = veh->paintRgba[mat.paintSlot][2];
            }
            const bool emissive = veh && mat.lightMask != 0u && ((veh->activeLights & mat.lightMask) != 0u);
            if (emissive)
            {
                rgba[0] = 255u;
                rgba[1] = 255u;
                rgba[2] = 255u;
            }
            const uint32_t abgr = static_cast<uint32_t>(rgba[0]) | (static_cast<uint32_t>(rgba[1]) << 8) |
                                  (static_cast<uint32_t>(rgba[2]) << 16) | (static_cast<uint32_t>(rgba[3]) << 24);

            LitBatch batch;
            batch.texture = mat.texture;
            batch.translucent = mat.isGlass;
            batch.emissive = emissive;
            batch.indices.reserve(sm.indices.size());
            batch.vertices.reserve(sm.indices.size());
            for (const uint32_t vi : sm.indices)
            {
                const PcVertex &v = asset.vertices[vi];
                float lx = v.x, ly = v.y, lz = v.z;
                float lnx = v.nx, lny = v.ny, lnz = v.nz;
                if (asset.skinned && pose && !pose->bones.empty())
                {
                    float sx = 0, sy = 0, sz = 0;
                    for (int b = 0; b < 4; ++b)
                    {
                        const float w = v.boneWeight[b];
                        if (w <= 0.0f || v.boneIdx[b] >= pose->bones.size())
                            continue;
                        const auto &bm = pose->bones[v.boneIdx[b]];
                        sx += w * (v.x * bm[0] + v.y * bm[4] + v.z * bm[8] + bm[12]);
                        sy += w * (v.x * bm[1] + v.y * bm[5] + v.z * bm[9] + bm[13]);
                        sz += w * (v.x * bm[2] + v.y * bm[6] + v.z * bm[10] + bm[14]);
                    }
                    lx = sx; ly = sy; lz = sz;
                }
                LitVertex lv{};
                lv.x = lx * m[0] + ly * m[4] + lz * m[8] + m[12];
                lv.y = lx * m[1] + ly * m[5] + lz * m[9] + m[13];
                lv.z = lx * m[2] + ly * m[6] + lz * m[10] + m[14];
                lv.nx = lnx * m[0] + lny * m[4] + lnz * m[8];
                lv.ny = lnx * m[1] + lny * m[5] + lnz * m[9];
                lv.nz = lnx * m[2] + lny * m[6] + lnz * m[10];
                lv.u = v.u;
                lv.v = v.v;
                lv.abgr = abgr;
                batch.indices.push_back(static_cast<uint32_t>(batch.vertices.size()));
                batch.vertices.push_back(lv);
            }
            outBatches.push_back(std::move(batch));
        }
        return !outBatches.empty();
    }

    void installControlCommand()
    {
        g_enabled.store(vcs_env::defaultOn("VCS_MODDRAW"), std::memory_order_relaxed);
        ps2control::addCommand("moddraw", [](const std::string &args, ps2control::Reply reply) {
            if (args == "0" || args == "off")
                setEnabled(false);
            else if (args == "1" || args == "on")
                setEnabled(true);
            reply("ok enabled=" + std::to_string(enabled() ? 1 : 0) + " models=" + std::to_string(modelCount()));
        });
    }
} // namespace vcs::moddraw
