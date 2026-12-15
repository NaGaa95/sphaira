#include "subtitles.hpp"

extern "C" {
#include <libswscale/swscale.h>
}

#include <string.h>

namespace video {
namespace {

// far enough in to be past a black start, near enough to be fast to get to.
constexpr double POSITION = 0.1;
constexpr double MAX_POSITION = 30.0;
// a broken file stops here, instead of being read to its end.
constexpr int MAX_PACKETS = 600;

auto FindStream(const AVFormatContext* format) -> int {
    int cover = -1;
    for (unsigned i = 0; i < format->nb_streams; i++) {
        const auto stream = format->streams[i];
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO || !avcodec_find_decoder(stream->codecpar->codec_id)) {
            continue;
        }
        if (!(stream->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            return i;
        }
        if (cover < 0) {
            cover = i;
        }
    }
    return cover;
}

auto Decode(AVFormatContext* format, const AVStream* stream, AVCodecContext* codec, AVFrame* frame) -> bool {
    auto packet = av_packet_alloc();
    if (!packet) {
        return false;
    }

    bool found = false;
    if (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) {
        found = avcodec_send_packet(codec, &stream->attached_pic) >= 0 && avcodec_receive_frame(codec, frame) >= 0;
        if (!found) {
            avcodec_send_packet(codec, nullptr);
            found = avcodec_receive_frame(codec, frame) >= 0;
        }
    } else {
        for (int i = 0; i < MAX_PACKETS && !found; i++) {
            const auto rc = av_read_frame(format, packet);
            if (rc < 0) {
                // the decoder may still have one.
                avcodec_send_packet(codec, nullptr);
                found = avcodec_receive_frame(codec, frame) >= 0;
                break;
            }
            if (packet->stream_index == stream->index && avcodec_send_packet(codec, packet) >= 0) {
                found = avcodec_receive_frame(codec, frame) >= 0;
            }
            av_packet_unref(packet);
        }
    }

    av_packet_free(&packet);
    return found;
}

auto Convert(const AVFrame* frame, const AVStream* stream, AVFormatContext* format, int max_width, int max_height, SphVideoImage& out) -> bool {
    const auto rotation = GetRotation(stream);
    const auto aspect = av_guess_sample_aspect_ratio(format, const_cast<AVStream*>(stream), const_cast<AVFrame*>(frame));
    auto width = frame->width * (aspect.num > 0 && aspect.den > 0 ? av_q2d(aspect) : 1.0);
    auto height = static_cast<double>(frame->height);
    if (rotation % 180) {
        const auto swap = width;
        width = height;
        height = swap;
    }

    const auto scale = Min(Min(max_width / width, max_height / height), 1.0);
    const auto out_width = Max(static_cast<int>(width * scale + 0.5), 1);
    const auto out_height = Max(static_cast<int>(height * scale + 0.5), 1);
    // scaled before it is turned, so the other way around.
    const auto scaled_width = rotation % 180 ? out_height : out_width;
    const auto scaled_height = rotation % 180 ? out_width : out_height;

    auto scaler = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
        scaled_width, scaled_height, AV_PIX_FMT_RGBA, SWS_AREA, nullptr, nullptr, nullptr);
    auto scaled = static_cast<uint8_t*>(av_malloc(static_cast<size_t>(scaled_width) * scaled_height * 4));
    if (!scaler || !scaled) {
        sws_freeContext(scaler);
        av_free(scaled);
        return false;
    }

    uint8_t* planes[4]{scaled};
    const int pitches[4]{scaled_width * 4};
    sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, planes, pitches);
    sws_freeContext(scaler);

    if (!rotation) {
        out = {scaled, out_width, out_height};
        return true;
    }

    auto turned = static_cast<uint32_t*>(av_malloc(static_cast<size_t>(out_width) * out_height * 4));
    if (!turned) {
        av_free(scaled);
        return false;
    }
    const auto src = reinterpret_cast<const uint32_t*>(scaled);
    for (int y = 0; y < out_height; y++) {
        for (int x = 0; x < out_width; x++) {
            int sx, sy;
            switch (rotation) {
                case 90: sx = y; sy = scaled_height - 1 - x; break;
                case 180: sx = scaled_width - 1 - x; sy = scaled_height - 1 - y; break;
                default: sx = scaled_width - 1 - y; sy = x; break;
            }
            turned[y * out_width + x] = src[sy * scaled_width + sx];
        }
    }
    av_free(scaled);
    out = {reinterpret_cast<uint8_t*>(turned), out_width, out_height};
    return true;
}

} // namespace

auto GetThumbnail(const SphVideoIo& io, int max_width, int max_height, SphVideoImage& out) -> bool {
    out = {};
    int error{};
    static volatile int never{};
    const AVIOInterruptCB interrupt{[](void* user) { return *static_cast<volatile int*>(user); }, const_cast<int*>(&never)};
    auto format = OpenInput(io, interrupt, &error);
    if (!format) {
        return false;
    }

    bool done = false;
    AVCodecContext* codec{};
    AVFrame* frame = av_frame_alloc();
    const auto index = FindStream(format);
    if (index >= 0 && frame) {
        const auto stream = format->streams[index];
        const auto decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        codec = avcodec_alloc_context3(decoder);
        if (codec && avcodec_parameters_to_context(codec, stream->codecpar) >= 0) {
            // only the one frame, as fast as it can be had.
            codec->pkt_timebase = stream->time_base;
            codec->thread_count = 1;
            codec->skip_loop_filter = AVDISCARD_ALL;
            codec->flags2 |= AV_CODEC_FLAG2_FAST;

            if (avcodec_open2(codec, decoder, nullptr) >= 0) {
                for (unsigned i = 0; i < format->nb_streams; i++) {
                    format->streams[i]->discard = static_cast<int>(i) == index ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
                }

                const auto duration = format->duration > 0 ? format->duration / static_cast<double>(AV_TIME_BASE) : 0.0;
                const auto start = format->start_time != AV_NOPTS_VALUE ? format->start_time : 0;
                const auto position = Min(duration * POSITION, MAX_POSITION);
                if (!(stream->disposition & AV_DISPOSITION_ATTACHED_PIC) && position > 0.0) {
                    av_seek_frame(format, -1, start + static_cast<int64_t>(position * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
                }

                done = Decode(format, stream, codec, frame) && Convert(frame, stream, format, max_width, max_height, out);
            }
        }
    }

    av_frame_free(&frame);
    avcodec_free_context(&codec);
    CloseInput(format);
    return done;
}

} // namespace video
