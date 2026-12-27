// The global menu's draw list (menu/kit_frame.h) drawn through the RHI with the launcher's shader
// (launcher/render/d3d11/ui.hlsl). The launcher draws an instance per primitive; D3D11's side of the RHI has no
// per-instance attributes, so each primitive is four vertices holding the same data here. Main thread.
#pragma once

#include "menu/kit_frame.h"

#include <cstdint>
#include <future>
#include <memory>
#include <vector>

namespace rhi
{
    class Buffer;
    class Device;
    class Pipeline;
    class Sampler;
    class Texture;
}

namespace render
{
    class KitRenderer
    {
    public:
        KitRenderer();
        ~KitRenderer();
        // The atlases and buffers: before the pass the frame is drawn in.
        bool prepare(rhi::Device &device, const vcs::menu::KitFrame &frame);
        // Into the current pass, scaled to its width x height.
        void draw(rhi::Device &device, const vcs::menu::KitFrame &frame, float width, float height);

    private:
        bool init(rhi::Device &device);
        std::unique_ptr<rhi::Pipeline> m_pipeline;
        std::unique_ptr<rhi::Sampler> m_sampler;
        std::unique_ptr<rhi::Buffer> m_constants, m_vertices, m_indices;
        std::unique_ptr<rhi::Texture> m_glyphs, m_images, m_map;
        size_t m_capacity = 0; // primitives
        uint32_t m_glyphGeneration = 0, m_imageGeneration = 0;
        int m_glyphSize = 0;
        std::shared_ptr<const vcs::menu::MapPicture> m_mapPicture; // the one m_map holds, or will
        std::future<std::unique_ptr<rhi::Texture>> m_mapMaking;
        uint64_t m_glyphVersion = 0;
        bool m_failed = false;
        std::vector<vcs::menu::KitInstance> m_expanded;
        std::vector<uint8_t> m_rgba;
    };
}
