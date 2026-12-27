// See kit_renderer.h.
#include "render/kit_renderer.h"

#include "render/gs_shaders.h"
#include "rhi/rhi.h"

#include <chrono>
#include <cstddef>
#include <cstdio>

namespace render
{
    using vcs::menu::KitFrame;
    using vcs::menu::KitInstance;

    KitRenderer::KitRenderer() = default;
    KitRenderer::~KitRenderer() = default;

    bool KitRenderer::init(rhi::Device &device)
    {
        if (m_pipeline)
            return true;
        if (m_failed)
            return false;
        const GsShaders &shaders = gsShaders(device.backend());
        rhi::PipelineDesc pd;
        pd.vertex = shaders.kitVS;
        pd.pixel = shaders.kitPS;
        auto at = [](size_t offset) { return static_cast<uint32_t>(offset); };
        pd.attributes = {
            {"RECT", 0, rhi::VertexFormat::Float4, at(offsetof(KitInstance, rect))},
            {"UV", 0, rhi::VertexFormat::Float4, at(offsetof(KitInstance, uv))},
            {"RADII", 0, rhi::VertexFormat::Float4, at(offsetof(KitInstance, radii))},
            {"CLIP", 0, rhi::VertexFormat::Float4, at(offsetof(KitInstance, clip))},
            {"COLOR", 0, rhi::VertexFormat::UByte4Norm, at(offsetof(KitInstance, color0))},
            {"COLOR", 1, rhi::VertexFormat::UByte4Norm, at(offsetof(KitInstance, color1))},
            {"COLOR", 2, rhi::VertexFormat::UByte4Norm, at(offsetof(KitInstance, border))},
            {"KIND", 0, rhi::VertexFormat::UInt1, at(offsetof(KitInstance, kind))},
            {"PARAMS", 0, rhi::VertexFormat::Float4, at(offsetof(KitInstance, params))},
        };
        pd.stride = sizeof(KitInstance);
        pd.blend.enable = true; // premultiplied alpha
        pd.blend.srcColor = pd.blend.srcAlpha = rhi::BlendFactor::One;
        pd.blend.dstColor = pd.blend.dstAlpha = rhi::BlendFactor::InvSrcAlpha;
        pd.name = "menu kit";
        m_pipeline = device.createPipeline(pd);
        m_sampler = device.createSampler({rhi::Filter::Linear, rhi::Wrap::Clamp, rhi::Wrap::Clamp});
        m_constants = device.createBuffer({sizeof(float) * 4, rhi::BufferUsage::Constant, true, "menu kit constants"});
        if (m_pipeline && m_sampler && m_constants)
            return true;
        std::fprintf(stderr, "[gmenu] the kit's pipeline could not be made\n");
        m_pipeline.reset();
        m_failed = true;
        return false;
    }

    bool KitRenderer::prepare(rhi::Device &device, const KitFrame &f)
    {
        if (!f.count || !f.glyphs || f.glyphSize <= 0 || !init(device))
            return false;

        if (!m_glyphs || m_glyphSize != f.glyphSize || m_glyphGeneration != f.glyphGeneration || m_glyphVersion != f.glyphVersion)
        {
            // (the RHI has no one-channel format: coverage in all four)
            // Only what the new glyphs changed: text that slides needs new ones almost every frame (each quarter of a pixel is
            // a glyph of its own), and the whole atlas took tens of milliseconds.
            int x0 = 0, y0 = 0, x1 = f.glyphSize, y1 = f.glyphSize;
            const bool part = m_glyphs && m_glyphSize == f.glyphSize && m_glyphGeneration == f.glyphGeneration && f.glyphVersion == m_glyphVersion + 1;
            if (part)
            {
                x0 = f.glyphDirty[0];
                y0 = f.glyphDirty[1];
                x1 = f.glyphDirty[2];
                y1 = f.glyphDirty[3];
            }
            m_rgba.resize(static_cast<size_t>(x1 - x0) * static_cast<size_t>(y1 - y0) * 4);
            uint8_t *to = m_rgba.data();
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x, to += 4)
                    to[0] = to[1] = to[2] = to[3] = f.glyphs[static_cast<size_t>(y) * f.glyphSize + x];
            const uint32_t size = static_cast<uint32_t>(f.glyphSize);
            if (!m_glyphs || m_glyphSize != f.glyphSize)
            {
                rhi::TextureDesc desc;
                desc.width = desc.height = size;
                desc.name = "menu glyphs";
                m_glyphs = device.createTexture(desc, m_rgba.data());
            }
            else
                device.updateTexture(*m_glyphs, static_cast<uint32_t>(x0), static_cast<uint32_t>(y0), static_cast<uint32_t>(x1 - x0),
                                     static_cast<uint32_t>(y1 - y0), m_rgba.data());
            m_glyphSize = f.glyphSize;
            m_glyphGeneration = f.glyphGeneration;
            m_glyphVersion = f.glyphVersion;
        }
        if (!m_images || m_imageGeneration != f.imageGeneration)
        {
            const uint32_t none = 0;
            const bool has = f.images && f.imageWidth > 0 && f.imageHeight > 0;
            rhi::TextureDesc desc;
            desc.width = has ? static_cast<uint32_t>(f.imageWidth) : 1u;
            desc.height = has ? static_cast<uint32_t>(f.imageHeight) : 1u;
            desc.name = "menu pictures";
            m_images = device.createTexture(desc, has ? static_cast<const void *>(f.images) : &none);
            m_imageGeneration = f.imageGeneration;
        }
        if (!m_map)
        {
            const uint32_t none = 0;
            rhi::TextureDesc desc;
            desc.width = desc.height = 1;
            desc.name = "menu map";
            m_map = device.createTexture(desc, &none);
        }
        if (m_mapPicture != f.map)
        {
            m_mapPicture = f.map;
            // 85 MB: beside the frames where the device allows it, or the menu's way in would stop for it
            auto make = [&device, picture = f.map]() -> std::unique_ptr<rhi::Texture> {
                std::vector<const void *> levels;
                for (const std::vector<uint8_t> &l : picture->levels)
                    levels.push_back(l.data());
                rhi::TextureDesc desc;
                desc.width = desc.height = static_cast<uint32_t>(picture->size);
                desc.name = "menu map";
                return device.createTextureLevels(desc, levels.data(), static_cast<uint32_t>(levels.size()));
            };
            if (m_mapPicture)
                m_mapMaking = std::async(device.freeThreadedCreation() ? std::launch::async : std::launch::deferred, make);
        }
        if (m_mapMaking.valid() && m_mapMaking.wait_for(std::chrono::seconds(0)) != std::future_status::timeout)
            if (std::unique_ptr<rhi::Texture> made = m_mapMaking.get())
                m_map = std::move(made);

        if (!m_vertices || !m_indices || m_capacity < f.count)
        {
            m_capacity = f.count + f.count / 2 + 256;
            std::vector<uint32_t> indices(m_capacity * 6);
            for (size_t i = 0; i < m_capacity; ++i)
            {
                const uint32_t v = static_cast<uint32_t>(i * 4);
                const uint32_t quad[6] = {v, v + 1, v + 2, v + 2, v + 1, v + 3};
                for (int k = 0; k < 6; ++k)
                    indices[i * 6 + static_cast<size_t>(k)] = quad[k];
            }
            m_vertices = device.createBuffer({m_capacity * 4 * sizeof(KitInstance), rhi::BufferUsage::Vertex, true, "menu vertices"});
            // (static: a dynamic buffer's contents last one frame on D3D12 and Vulkan)
            m_indices = device.createBuffer({indices.size() * sizeof(uint32_t), rhi::BufferUsage::Index, false, "menu indices"}, indices.data());
        }
        if (!m_glyphs || !m_images || !m_map || !m_vertices || !m_indices)
            return false;
        m_expanded.resize(f.count * 4);
        for (size_t i = 0; i < f.count; ++i)
            for (size_t k = 0; k < 4; ++k)
                m_expanded[i * 4 + k] = f.instances[i];
        device.updateBuffer(*m_vertices, m_expanded.data(), m_expanded.size() * sizeof(KitInstance));
        const float constants[4] = {f.width, f.height, 1.0f / static_cast<float>(f.glyphSize), 1.0f / static_cast<float>(f.glyphSize)};
        device.updateBuffer(*m_constants, constants, sizeof(constants));
        return true;
    }

    void KitRenderer::draw(rhi::Device &device, const KitFrame &f, float width, float height)
    {
        device.setViewport(0.0f, 0.0f, width, height);
        device.setPipeline(*m_pipeline);
        device.setVertexBuffer(*m_vertices);
        device.setIndexBuffer(*m_indices, true);
        device.setConstants(0, *m_constants);
        device.setTexture(0, m_glyphs.get(), m_sampler.get());
        device.setTexture(1, m_images.get(), m_sampler.get());
        device.setTexture(2, m_map.get(), m_sampler.get());
        device.drawIndexed(static_cast<uint32_t>(f.count * 6));
        device.setTexture(0, nullptr, nullptr);
        device.setTexture(1, nullptr, nullptr);
        device.setTexture(2, nullptr, nullptr);
    }
}
