#pragma once

#include "ui/types.hpp"
#include "nanovg/dk_renderer.hpp"
#include "nanovg/framework/CMemPool.h"
#include "nanovg/framework/CDescriptorSet.h"
#include "nanovg/framework/CCmdMemRing.h"
#include "nanovg/framework/CShader.h"
#include "sphaira_video.h"
#include <vector>

namespace sphaira::video {

// what the renderer needs of the app.
struct RenderTarget {
    dk::Device device;
    dk::Queue queue;
    nvg::DkRenderer* renderer;
    u32 width;
    u32 height;
};

// draws the frames of the plugin. the gpu reads them right from the memory that
// they were decoded to, they are never copied.
struct Renderer final {
    Renderer(const SphVideoPlugin& plugin, SphVideoPlayer* player, const RenderTarget& target);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    void operator=(const Renderer&) = delete;

    // takes over the frame, and gives the one before back once it is not on
    // screen anymore.
    void SetFrame(const SphVideoFrame& frame);

    auto HasFrame() const -> bool {
        return m_frame.handle;
    }

    // the size that the picture is meant to be shown with.
    auto GetSize() const -> Vec2;

    // clears the screen and draws the frame to rect, in pixels.
    void Draw(const RenderTarget& target, const Vec4& rect);

private:
    // a block of memory that the decoder uses, it has only a few of them.
    struct Import {
        void* memory;
        void* ref;
        dk::MemBlock block;
    };

    // a frame that the gpu may still be reading.
    struct Retired {
        SphVideoFrame frame;
        u32 draws;
    };

    auto GetImport(const SphVideoFrame& frame, dk::CmdBuf cmdbuf) -> int;
    void InitLayouts(const SphVideoFrame& frame);
    void ClearImports();
    void ReleaseRetired(u32 draws);

private:
    static constexpr u32 MaxImports = 64;
    static constexpr u32 CmdSize = 0x4000;

    const SphVideoPlugin& m_plugin;
    SphVideoPlayer* m_player;
    dk::Device m_device;
    dk::Queue m_queue;

    CMemPool m_code_pool;
    CMemPool m_data_pool;
    CShader m_vertex_shader{};
    CShader m_fragment_shader{};
    CMemPool::Handle m_uniforms{};
    CDescriptorSet<MaxImports * 2> m_images{};
    CDescriptorSet<1> m_samplers{};
    dk::UniqueCmdBuf m_cmdbuf{};
    CCmdMemRing<3> m_cmdmem{};
    bool m_has_sampler{};

    SphVideoFrame m_frame{};
    // the gpu may still read it, see SetFrame().
    bool m_frame_drawn{};
    std::vector<Retired> m_retired{};
    std::vector<Import> m_imports{};
    u32 m_generation{};
    dk::ImageLayout m_layouts[2]{};
    Vec2 m_texels[2]{};
};

} // namespace sphaira::video
