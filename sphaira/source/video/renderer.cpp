#include "video/renderer.hpp"
#include "log.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace sphaira::video {
namespace {

constexpr u8 VERTEX_SHADER[]{
    #embed "video_vsh.dksh"
};
constexpr u8 FRAGMENT_SHADER[]{
    #embed "video_fsh.dksh"
};

// see shaders/video_fsh.glsl.
struct Params {
    float corners[4][4];
    float matrix[3][4];
    float limits[4];
    float chroma[4];
    float tone[4];
};

// the swapchain has two buffers, so nothing older than that can be in use.
constexpr u32 DRAWS_IN_FLIGHT = 3;

// the brightest that hdr video usually gets, relative to white.
constexpr float HDR_PEAK = 1000.f / 203.f;

auto GetPixelSize(SphVideoFormat format) -> u32 {
    return format == SphVideoFormat_P010 ? 2 : 1;
}

// yuv to rgb, for the values that the gpu reads from the planes.
void GetMatrix(const SphVideoFrame& frame, float (&out)[3][4]) {
    float kr{}, kb{};
    switch (frame.matrix) {
        case SphVideoMatrix_BT601: kr = 0.299f; kb = 0.114f; break;
        case SphVideoMatrix_BT709: kr = 0.2126f; kb = 0.0722f; break;
        case SphVideoMatrix_BT2020: kr = 0.2627f; kb = 0.0593f; break;
    }
    const auto kg = 1.f - kr - kb;

    // p010 has its 10 bits at the top of 16.
    const auto is_10bit = frame.format == SphVideoFormat_P010;
    const auto steps = is_10bit ? 65535.f / 64.f : 255.f;
    const auto unit = is_10bit ? 4.f : 1.f;
    const auto black = frame.is_full_range ? 0.f : 16.f * unit;
    const auto luma = steps / (frame.is_full_range ? 256.f * unit - 1.f : 219.f * unit);
    const auto chroma = steps / (frame.is_full_range ? 256.f * unit - 1.f : 224.f * unit);
    const auto luma_offset = -black / steps * luma;
    const auto chroma_offset = -128.f * unit / steps * chroma;

    const float u[3]{0.f, -2.f * kb * (1.f - kb) / kg, 2.f * (1.f - kb)};
    const float v[3]{2.f * (1.f - kr), -2.f * kr * (1.f - kr) / kg, 0.f};
    for (int i = 0; i < 3; i++) {
        out[i][0] = luma;
        out[i][1] = u[i] * chroma;
        out[i][2] = v[i] * chroma;
        out[i][3] = luma_offset + (u[i] + v[i]) * chroma_offset;
    }
}

} // namespace

Renderer::Renderer(const SphVideoPlugin& plugin, SphVideoPlayer* player, const RenderTarget& target)
: m_plugin{plugin}
, m_player{player}
, m_device{target.device}
, m_queue{target.queue}
, m_code_pool{target.device, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code, 64 * 1024}
, m_data_pool{target.device, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, 128 * 1024} {
    if (!m_vertex_shader.loadFromMemory(m_code_pool, VERTEX_SHADER, sizeof(VERTEX_SHADER)) ||
        !m_fragment_shader.loadFromMemory(m_code_pool, FRAGMENT_SHADER, sizeof(FRAGMENT_SHADER))) {
        log_write("[VIDEO] failed to load the shaders\n");
    }

    m_uniforms = m_data_pool.allocate(sizeof(Params), DK_UNIFORM_BUF_ALIGNMENT);
    m_images.allocate(m_data_pool);
    m_samplers.allocate(m_data_pool);
    m_cmdbuf = dk::CmdBufMaker{m_device}.create();
    m_cmdmem.allocate(m_data_pool, CmdSize);
}

Renderer::~Renderer() {
    m_queue.waitIdle();
    if (m_frame.handle) {
        m_plugin.release_frame(m_player, &m_frame);
    }
    ReleaseRetired(0);
    ClearImports();
    m_uniforms.destroy();
}

void Renderer::SetFrame(const SphVideoFrame& frame) {
    // one that was never drawn is not used by the gpu, and is given back now:
    // only drawing gives back the others, and nothing is drawn with the screen
    // off.
    if (m_frame.handle && m_frame_drawn) {
        m_retired.emplace_back(m_frame, 0);
    } else if (m_frame.handle) {
        m_plugin.release_frame(m_player, &m_frame);
    }
    m_frame = frame;
    m_frame_drawn = false;
}

void Renderer::ReleaseRetired(u32 draws) {
    std::erase_if(m_retired, [this, draws](auto& e) {
        if (e.draws < draws) {
            return false;
        }
        m_plugin.release_frame(m_player, &e.frame);
        return true;
    });
}

void Renderer::ClearImports() {
    for (auto& e : m_imports) {
        e.block.destroy();
        m_plugin.unref_memory(e.ref);
    }
    m_imports.clear();
}

auto Renderer::GetSize() const -> Vec2 {
    auto size = Vec2{m_frame.width * m_frame.pixel_aspect, static_cast<float>(m_frame.height)};
    if (m_frame.rotation % 180) {
        std::swap(size.x, size.y);
    }
    return size;
}

void Renderer::InitLayouts(const SphVideoFrame& frame) {
    const auto pixel = GetPixelSize(frame.format);
    for (u32 i = 0; i < 2; i++) {
        const auto width = frame.pitch[i] / (pixel * (i + 1));
        const auto height = frame.plane_height / (i + 1);
        const auto format = pixel == 1
            ? (i ? DkImageFormat_RG8_Unorm : DkImageFormat_R8_Unorm)
            : (i ? DkImageFormat_RG16_Unorm : DkImageFormat_R16_Unorm);

        auto maker = dk::ImageLayoutMaker{m_device};
        maker.setFormat(format).setDimensions(width, height);
        if (frame.is_linear) {
            maker.setFlags(DkImageFlags_PitchLinear | DkImageFlags_Usage2DEngine).setPitchStride(frame.pitch[i]);
        } else {
            maker.setFlags(DkImageFlags_UsageVideo | DkImageFlags_Usage2DEngine);
        }
        maker.initialize(m_layouts[i]);
        m_texels[i] = {static_cast<float>(width), static_cast<float>(height)};
    }
}

auto Renderer::GetImport(const SphVideoFrame& frame, dk::CmdBuf cmdbuf) -> int {
    if (m_generation != frame.generation || m_imports.size() >= MaxImports) {
        // nothing may be reading the old ones.
        m_queue.waitIdle();
        ClearImports();
        InitLayouts(frame);
        m_generation = frame.generation;
    }

    const auto it = std::ranges::find(m_imports, frame.memory, &Import::memory);
    if (it != m_imports.end()) {
        return std::distance(m_imports.begin(), it);
    }

    // the reference keeps the decoder from freeing what the gpu has mapped.
    const auto ref = m_plugin.ref_memory(&frame);
    if (!ref) {
        return -1;
    }
    const auto block = dk::MemBlockMaker{m_device, frame.memory_size}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .setStorage(frame.memory)
        .create();
    if (!block) {
        log_write("[VIDEO] failed to map a frame\n");
        m_plugin.unref_memory(ref);
        return -1;
    }

    const auto index = static_cast<int>(m_imports.size());
    m_imports.emplace_back(frame.memory, ref, block);

    std::array<dk::ImageDescriptor, 2> descriptors;
    for (int i = 0; i < 2; i++) {
        dk::Image image;
        image.initialize(m_layouts[i], block, frame.offset[i]);
        descriptors[i].initialize(dk::ImageView{image});
    }
    m_images.update(cmdbuf, index * 2, descriptors);
    return index;
}

void Renderer::Draw(const RenderTarget& target, const Vec4& rect) {
    for (auto& e : m_retired) {
        e.draws++;
    }
    ReleaseRetired(DRAWS_IN_FLIGHT);

    m_cmdmem.begin(m_cmdbuf);
    m_cmdbuf.clearColor(0, DkColorMask_RGBA, 0.f, 0.f, 0.f, 1.f);

    const auto import = m_frame.handle && m_vertex_shader && m_fragment_shader ? GetImport(m_frame, m_cmdbuf) : -1;
    m_frame_drawn |= m_frame.handle != nullptr;
    if (import >= 0) {
        if (!m_has_sampler) {
            m_has_sampler = true;
            dk::SamplerDescriptor descriptor;
            descriptor.initialize(dk::Sampler{}
                .setFilter(DkFilter_Linear, DkFilter_Linear)
                .setWrapMode(DkWrapMode_ClampToEdge, DkWrapMode_ClampToEdge));
            m_samplers.update(m_cmdbuf, 0, descriptor);
        }
        // the decoder writes to the memory without the gpu knowing.
        m_cmdbuf.barrier(DkBarrier_None, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);

        Params params{};
        const auto& f = m_frame;
        const auto left = rect.x / target.width * 2.f - 1.f;
        const auto right = (rect.x + rect.w) / target.width * 2.f - 1.f;
        const auto top = 1.f - rect.y / target.height * 2.f;
        const auto bottom = 1.f - (rect.y + rect.h) / target.height * 2.f;
        const float positions[4][2]{{left, top}, {right, top}, {left, bottom}, {right, bottom}};

        const auto u1 = f.x / m_texels[0].x;
        const auto v1 = f.y / m_texels[0].y;
        const auto u2 = (f.x + f.width) / m_texels[0].x;
        const auto v2 = (f.y + f.height) / m_texels[0].y;
        const float coordinates[4][2]{{u1, v1}, {u2, v1}, {u1, v2}, {u2, v2}};
        // which corner of the picture goes to each corner of the rect.
        static constexpr u8 ROTATIONS[4][4]{{0, 1, 2, 3}, {2, 0, 3, 1}, {3, 2, 1, 0}, {1, 3, 0, 2}};
        const auto& rotation = ROTATIONS[(f.rotation / 90) % 4];

        for (int i = 0; i < 4; i++) {
            params.corners[i][0] = positions[i][0];
            params.corners[i][1] = positions[i][1];
            params.corners[i][2] = coordinates[rotation[i]][0];
            params.corners[i][3] = coordinates[rotation[i]][1];
        }

        GetMatrix(f, params.matrix);
        for (int i = 0; i < 2; i++) {
            params.limits[i * 2 + 0] = u2 - 0.5f / m_texels[i].x;
            params.limits[i * 2 + 1] = v2 - 0.5f / m_texels[i].y;
        }
        // the colour of two pixels belongs to the left one of them.
        params.chroma[0] = 0.25f / m_texels[1].x;
        params.tone[0] = f.transfer == SphVideoTransfer_PQ ? 1.f : f.transfer == SphVideoTransfer_HLG ? 2.f : 0.f;
        params.tone[1] = HDR_PEAK;

        m_cmdbuf.pushConstants(m_uniforms.getGpuAddr(), m_uniforms.getSize(), 0, sizeof(params), &params);

        m_images.bindForImages(m_cmdbuf);
        m_samplers.bindForSamplers(m_cmdbuf);
        m_cmdbuf.bindShaders(DkStageFlag_GraphicsMask, {m_vertex_shader, m_fragment_shader});
        m_cmdbuf.bindUniformBuffer(DkStage_Vertex, 0, m_uniforms.getGpuAddr(), m_uniforms.getSize());
        m_cmdbuf.bindUniformBuffer(DkStage_Fragment, 0, m_uniforms.getGpuAddr(), m_uniforms.getSize());
        m_cmdbuf.bindTextures(DkStage_Fragment, 0, {dkMakeTextureHandle(import * 2, 0), dkMakeTextureHandle(import * 2 + 1, 0)});
        m_cmdbuf.bindRasterizerState(dk::RasterizerState{}.setCullMode(DkFace_None));
        m_cmdbuf.bindColorState(dk::ColorState{});
        m_cmdbuf.bindColorWriteState(dk::ColorWriteState{});
        m_cmdbuf.bindDepthStencilState(dk::DepthStencilState{});
        m_cmdbuf.bindVtxAttribState({});
        m_cmdbuf.bindVtxBufferState({});
        m_cmdbuf.draw(DkPrimitive_TriangleStrip, 4, 1, 0, 0);

        // the menus are drawn next, nanovg sets up everything but these.
        m_cmdbuf.bindRasterizerState(dk::RasterizerState{});
        target.renderer->BindDescriptorSets(m_cmdbuf);
    }

    m_queue.submitCommands(m_cmdmem.end(m_cmdbuf));
}

} // namespace sphaira::video
