// the video decoder, and the frames that sphaira's renderer gets from it.
#include "player.hpp"

extern "C" {
#include <libavutil/hwcontext_nvtegra.h>
#include <libavutil/pixdesc.h>
}

#include <math.h>
#include <stdlib.h>
#include <string.h>

using namespace video;

namespace {

constexpr int MAX_FRAMES = 5;
// a 4k frame is 12 MiB, or twice that in hdr.
constexpr int MAX_FRAMES_4K = 3;
// this many packets in a row without a frame, and the hardware cannot do it.
constexpr int MAX_HARDWARE_ERRORS = 8;

// what a frame is made of: owner keeps the decoder from using the memory again,
// the memory itself can outlive it. a hardware frame also keeps its frames
// context, the pool that owner goes back to belongs to it: the decoder can drop
// it (a new size, the software fallback) while the frame is still on screen.
struct FrameRef {
    AVBufferRef* owner;
    AVBufferRef* memory;
    AVBufferRef* context;
};

auto MakeFrameRef(AVBufferRef* owner, AVBufferRef* memory, AVBufferRef* context = nullptr) -> FrameRef* {
    auto ref = static_cast<FrameRef*>(av_mallocz(sizeof(FrameRef)));
    if (ref) {
        ref->owner = av_buffer_ref(owner);
        ref->memory = av_buffer_ref(memory);
        ref->context = context ? av_buffer_ref(context) : nullptr;
        if (!ref->owner || !ref->memory || (context && !ref->context)) {
            av_buffer_unref(&ref->owner);
            av_buffer_unref(&ref->memory);
            av_buffer_unref(&ref->context);
            av_freep(&ref);
        }
    }
    return ref;
}

// a buffer of the pool only holds a reference to the memory, as the memory of a
// pool's buffer cannot be kept without keeping the buffer from being used again.
auto AllocSurface(size_t size) -> AVBufferRef* {
    const auto free_memory = [](void*, uint8_t* data) {
        free(data);
    };
    const auto free_surface = [](void*, uint8_t* data) {
        av_buffer_unref(reinterpret_cast<AVBufferRef**>(data));
        av_free(data);
    };

    auto surface = static_cast<AVBufferRef**>(av_mallocz(sizeof(AVBufferRef*)));
    auto data = static_cast<uint8_t*>(aligned_alloc(0x1000, size));
    if (surface && data) {
        memset(data, 0, size);
        *surface = av_buffer_create(data, size, free_memory, nullptr, 0);
    }
    if (!surface || !*surface) {
        free(data);
        av_free(surface);
        return nullptr;
    }

    auto out = av_buffer_create(reinterpret_cast<uint8_t*>(surface), sizeof(AVBufferRef*), free_surface, nullptr, 0);
    if (!out) {
        free_surface(nullptr, reinterpret_cast<uint8_t*>(surface));
    }
    return out;
}

auto HasHardware(const AVCodec* decoder) -> bool {
    // the console does not let us use its jpeg engine.
    if (decoder->id == AV_CODEC_ID_MJPEG) {
        return false;
    }
    for (int i = 0; const auto config = avcodec_get_hw_config(decoder, i); i++) {
        if (config->device_type == AV_HWDEVICE_TYPE_NVTEGRA && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
            return true;
        }
    }
    return false;
}

} // namespace

void SphVideoPlayer::ReleaseFrame(SphVideoFrame& frame) {
    if (auto ref = static_cast<FrameRef*>(frame.handle)) {
        av_buffer_unref(&ref->owner);
        av_buffer_unref(&ref->memory);
        // last, the pool of owner may be its.
        av_buffer_unref(&ref->context);
        av_free(ref);
        frame.handle = nullptr;
    }
}

auto SphVideoPlayer::RefMemory(const SphVideoFrame& frame) -> void* {
    return av_buffer_ref(static_cast<const FrameRef*>(frame.handle)->memory);
}

void SphVideoPlayer::UnrefMemory(void* ref) {
    auto buffer = static_cast<AVBufferRef*>(ref);
    av_buffer_unref(&buffer);
}

auto SphVideoPlayer::GetFormat(AVCodecContext* codec, const AVPixelFormat* formats) -> AVPixelFormat {
    for (auto format = formats; *format != AV_PIX_FMT_NONE; format++) {
        if (*format == AV_PIX_FMT_NVTEGRA && codec->hw_device_ctx) {
            return *format;
        }
    }

    // a profile that the hardware does not have.
    if (codec->hw_device_ctx) {
        static_cast<SphVideoPlayer*>(codec->opaque)->m_lost_hardware = true;
    }
    for (auto format = formats; *format != AV_PIX_FMT_NONE; format++) {
        const auto descriptor = av_pix_fmt_desc_get(*format);
        if (descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
            return *format;
        }
    }
    return AV_PIX_FMT_NONE;
}

auto SphVideoPlayer::OpenVideo(int index) -> bool {
    const auto stream = m_streams[index];
    const auto decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    m_video = decoder ? avcodec_alloc_context3(decoder) : nullptr;
    if (!m_video || avcodec_parameters_to_context(m_video, stream->codecpar) < 0) {
        avcodec_free_context(&m_video);
        return false;
    }

    m_video->pkt_timebase = stream->time_base;
    m_video->framerate = av_guess_frame_rate(m_format, stream, nullptr);
    m_video->opaque = this;
    m_video->get_format = GetFormat;
    m_lost_hardware = false;
    m_video_errors = 0;

    auto is_hardware = m_allow_hardware && HasHardware(decoder);
    if (is_hardware && !m_device) {
        if (const auto rc = av_hwdevice_ctx_create(&m_device, AV_HWDEVICE_TYPE_NVTEGRA, nullptr, nullptr, 0); rc < 0) {
            LOG_ERROR("no hardware decoding: %d\n", rc);
            is_hardware = false;
        }
    }
    if (is_hardware) {
        m_video->hw_device_ctx = av_buffer_ref(m_device);
        m_video->thread_count = 1;
    } else {
        // one for each core that homebrew has.
        m_video->thread_count = 3;
    }

    if (const auto rc = avcodec_open2(m_video, decoder, nullptr); rc < 0) {
        LOG_ERROR("failed to open the video decoder: %d\n", rc);
        avcodec_free_context(&m_video);
        return false;
    }

    LOG_INFO("video: %s hardware: %d\n", decoder->name, is_hardware);
    Lock lock{m_mutex};
    m_is_hardware = is_hardware;
    return true;
}

// starts over from the frame that was up next, with a decoder for it.
void SphVideoPlayer::UseSoftware(int serial) {
    LOG_INFO("falling back to software decoding\n");
    m_allow_hardware = false;
    avcodec_free_context(&m_video);
    av_frame_free(&m_skipped);

    Lock lock{m_mutex};
    if (serial == m_serial) {
        StartSeek(Max(Max(m_last_video_pts, m_video_target), 0.0));
        if (m_info.is_still) {
            m_seek_position = 0;
        }
    }
}

void SphVideoPlayer::VideoMain() {
    while (true) {
        Packet packet;
        {
            Lock lock{m_mutex};
            if (!Pop(lock, m_video_queue, packet)) {
                return;
            }
            if (packet.serial != m_video_serial) {
                // nothing is skipped when it plays from the start.
                m_video_target = packet.serial ? m_seek_position : -INFINITY;
            }
        }

        if (packet.serial != m_video_serial) {
            m_video_serial = packet.serial;
            m_last_video_pts = 0;
            av_frame_free(&m_skipped);
            if (m_video) {
                avcodec_flush_buffers(m_video);
            }
        }

        DecodeVideo(packet);
        av_packet_free(&packet.packet);
    }
}

void SphVideoPlayer::DecodeVideo(const Packet& packet) {
    const auto finish = [&] {
        Lock lock{m_mutex};
        if (packet.serial == m_serial) {
            m_video_queue.is_done = true;
            m_cond.Wake();
        }
    };

    if (!m_video && !OpenVideo(packet.stream)) {
        if (m_allow_hardware) {
            UseSoftware(packet.serial);
        } else {
            finish();
        }
        return;
    }

    if (!m_video->hw_device_ctx) {
        double lag;
        {
            Lock lock{m_mutex};
            lag = m_lag;
        }
        // the cpu is too slow, do less until it has caught up.
        m_video->skip_loop_filter = lag > 0.1 ? AVDISCARD_ALL : AVDISCARD_DEFAULT;
        m_video->skip_frame = lag > 0.4 ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    }

    auto rc = avcodec_send_packet(m_video, packet.packet);
    if (rc < 0 && rc != AVERROR_EOF) {
        m_video_errors++;
    }

    auto frame = av_frame_alloc();
    while (frame && !m_lost_hardware) {
        rc = avcodec_receive_frame(m_video, frame);
        if (rc < 0) {
            if (rc != AVERROR(EAGAIN) && rc != AVERROR_EOF) {
                m_video_errors++;
            }
            break;
        }

        m_video_errors = 0;
        const auto carry_on = OutputVideo(frame, packet.serial);
        av_frame_unref(frame);
        if (!carry_on) {
            av_frame_free(&frame);
            return;
        }
    }
    av_frame_free(&frame);

    if (m_video->hw_device_ctx && (m_lost_hardware || m_video_errors >= MAX_HARDWARE_ERRORS)) {
        UseSoftware(packet.serial);
        return;
    }

    if (!packet.packet) {
        if (auto last = m_skipped) {
            // past the end, show what comes closest.
            m_skipped = nullptr;
            m_video_target = -INFINITY;
            OutputVideo(last, packet.serial);
            av_frame_free(&last);
        }
        finish();
    }
}

// false if the frame belongs to before a seek.
auto SphVideoPlayer::OutputVideo(AVFrame* frame, int serial) -> bool {
    const auto stream = m_streams[m_video_stream];
    const auto base = av_q2d(stream->time_base);
    auto duration = frame->duration > 0 ? frame->duration * base : 0.0;
    if (duration <= 0.0 && m_info.frame_rate > 0.0) {
        duration = 1.0 / m_info.frame_rate;
    }
    const auto pts = frame->best_effort_timestamp != AV_NOPTS_VALUE
        ? frame->best_effort_timestamp * base - m_start_time : m_last_video_pts + duration;

    av_frame_free(&m_skipped);
    if (pts + duration / 2 < m_video_target && !m_info.is_still) {
        m_skipped = av_frame_clone(frame);
        Lock lock{m_mutex};
        return serial == m_serial && !m_abort;
    }
    m_last_video_pts = pts;

    SphVideoFrame out{};
    out.pts = pts;
    out.duration = duration;
    out.rotation = GetRotation(stream);

    const auto aspect = av_guess_sample_aspect_ratio(m_format, stream, frame);
    out.pixel_aspect = aspect.num > 0 && aspect.den > 0 ? static_cast<float>(av_q2d(aspect)) : 1.f;

    out.is_full_range = frame->color_range == AVCOL_RANGE_JPEG;
    switch (frame->color_trc) {
        case AVCOL_TRC_SMPTE2084: out.transfer = SphVideoTransfer_PQ; break;
        case AVCOL_TRC_ARIB_STD_B67: out.transfer = SphVideoTransfer_HLG; break;
        default: out.transfer = SphVideoTransfer_SDR; break;
    }
    switch (frame->colorspace) {
        case AVCOL_SPC_BT709: out.matrix = SphVideoMatrix_BT709; break;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL: out.matrix = SphVideoMatrix_BT2020; break;
        case AVCOL_SPC_FCC:
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
        case AVCOL_SPC_SMPTE240M: out.matrix = SphVideoMatrix_BT601; break;
        default:
            // most files do not say, this is what they mean.
            if (out.transfer != SphVideoTransfer_SDR) {
                out.matrix = SphVideoMatrix_BT2020;
            } else {
                out.matrix = frame->height >= 720 || frame->width >= 1280 ? SphVideoMatrix_BT709 : SphVideoMatrix_BT601;
            }
            break;
    }

    const auto is_made = frame->format == AV_PIX_FMT_NVTEGRA ? MakeHardwareFrame(frame, out) : MakeSoftwareFrame(frame, out);
    if (!is_made) {
        LOG_ERROR("unsupported frame format: %d\n", frame->format);
        return true;
    }
    return PushFrame(out, serial);
}

auto SphVideoPlayer::MakeHardwareFrame(AVFrame* frame, SphVideoFrame& out) -> bool {
    const auto frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
    if (frames->sw_format != AV_PIX_FMT_NV12 && frames->sw_format != AV_PIX_FMT_P010) {
        return false;
    }

    const auto surface = reinterpret_cast<const AVNVTegraFrame*>(frame->buf[0]->data);
    const auto map = av_nvtegra_frame_get_fbuf_map(frame);
    const auto ref = MakeFrameRef(frame->buf[0], surface->map_ref, frame->hw_frames_ctx);
    if (!ref) {
        return false;
    }

    // a new size can get a frames context at the same address, the layout
    // depends on what it holds too.
    const auto shape = (static_cast<uint64_t>(frames->width) << 40) | (static_cast<uint64_t>(frames->height) << 16) |
        (static_cast<uint64_t>(frames->sw_format) << 1) | static_cast<uint64_t>(map->is_linear);
    if (m_generation_key != frames || m_generation_shape != shape) {
        m_generation_key = frames;
        m_generation_shape = shape;
        m_generation++;
    }

    out.handle = ref;
    out.generation = m_generation;
    out.format = frames->sw_format == AV_PIX_FMT_P010 ? SphVideoFormat_P010 : SphVideoFormat_NV12;
    out.memory = av_nvtegra_map_get_addr(map);
    out.memory_size = av_nvtegra_map_get_size(map);
    out.is_linear = map->is_linear;
    for (int i = 0; i < 2; i++) {
        out.offset[i] = frame->data[i] - static_cast<const uint8_t*>(out.memory);
        out.pitch[i] = frame->linesize[i];
    }
    out.x = frame->crop_left;
    out.y = frame->crop_top;
    out.width = frame->width - frame->crop_left;
    out.height = frame->height - frame->crop_top;
    out.plane_height = FFALIGN(frames->height, 2);
    return true;
}

auto SphVideoPlayer::MakeSoftwareFrame(AVFrame* frame, SphVideoFrame& out) -> bool {
    auto format = static_cast<AVPixelFormat>(frame->format);
    // these are the same, but swscale would change their range.
    switch (format) {
        case AV_PIX_FMT_YUVJ420P: format = AV_PIX_FMT_YUV420P; out.is_full_range = true; break;
        case AV_PIX_FMT_YUVJ422P: format = AV_PIX_FMT_YUV422P; out.is_full_range = true; break;
        case AV_PIX_FMT_YUVJ444P: format = AV_PIX_FMT_YUV444P; out.is_full_range = true; break;
        default: break;
    }

    const auto descriptor = av_pix_fmt_desc_get(format);
    if (!descriptor || (descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
        return false;
    }
    if (descriptor->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL)) {
        out.matrix = SphVideoMatrix_BT601;
        out.is_full_range = false;
    }

    const auto is_10bit = descriptor->comp[0].depth > 8;
    const auto target = is_10bit ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
    const auto pitch = FFALIGN(FFALIGN(frame->width, 2) * (is_10bit ? 2 : 1), 256);
    const auto height = FFALIGN(frame->height, 2);
    const auto size = FFALIGN(pitch * height * 3 / 2, 0x1000);

    if (!m_surfaces || m_surface_size != size) {
        av_buffer_pool_uninit(&m_surfaces);
        m_surfaces = av_buffer_pool_init2(size, nullptr, [](void*, size_t bytes) { return AllocSurface(bytes); }, nullptr);
        m_surface_size = size;
        m_generation_key = nullptr;
    }

    m_scaler = sws_getCachedContext(m_scaler, frame->width, frame->height, format,
        frame->width, frame->height, target, SWS_BILINEAR, nullptr, nullptr, nullptr);
    auto surface = m_surfaces ? av_buffer_pool_get(m_surfaces) : nullptr;
    if (!m_scaler || !surface) {
        av_buffer_unref(&surface);
        return false;
    }

    const auto memory = *reinterpret_cast<AVBufferRef**>(surface->data);
    uint8_t* const planes[4]{memory->data, memory->data + pitch * height};
    const int pitches[4]{pitch, pitch};
    sws_scale(m_scaler, frame->data, frame->linesize, 0, frame->height, planes, pitches);

    const auto ref = MakeFrameRef(surface, memory);
    av_buffer_unref(&surface);
    if (!ref) {
        return false;
    }

    // the layout depends on more than the size of the memory.
    const auto key = reinterpret_cast<const void*>((static_cast<uintptr_t>(frame->width) << 32) | (frame->height << 1) | is_10bit);
    if (m_generation_key != key) {
        m_generation_key = key;
        m_generation_shape = 0;
        m_generation++;
    }

    out.handle = ref;
    out.generation = m_generation;
    out.format = is_10bit ? SphVideoFormat_P010 : SphVideoFormat_NV12;
    out.memory = memory->data;
    out.memory_size = size;
    out.is_linear = true;
    out.offset[1] = pitch * height;
    out.pitch[0] = out.pitch[1] = pitch;
    out.width = frame->width;
    out.height = frame->height;
    out.plane_height = height;
    return true;
}

auto SphVideoPlayer::PushFrame(const SphVideoFrame& frame, int serial) -> bool {
    Lock lock{m_mutex};
    const auto limit = static_cast<uint64_t>(frame.width) * frame.height > 2048 * 1152 ? MAX_FRAMES_4K : MAX_FRAMES;
    while (!m_abort && serial == m_serial && m_frames.count >= limit) {
        m_cond.Wait(lock);
    }

    if (m_abort || serial != m_serial || !m_frames.Add(frame)) {
        auto copy = frame;
        ReleaseFrame(copy);
        return !m_abort && serial == m_serial;
    }
    m_cond.Wake();
    return true;
}
