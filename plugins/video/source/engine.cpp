// see engine.hpp.
#include "engine.hpp"

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/mathematics.h>
}

namespace video {
namespace {

constexpr AVRational MICROSECONDS{1, 1000000};
// files can start a little before 0.
constexpr int64_t TIME_OFFSET = 10'000'000;
// this much given to the decoder without a picture, and none will come.
constexpr int MAX_SENT = 100;
// ts files start anywhere, and so does a seek in them. if there was no key frame
// for this long then the file does not tell which ones they are.
constexpr int MAX_SKIPPED = 1000;
// how far the time of a picture can be from the one that was given, less than
// half a frame.
constexpr int64_t TIME_TOLERANCE = 2000;
// what is this much older than a picture was not shown, and never will be.
constexpr int64_t MAX_SENT_AGE = 1'000'000;
constexpr uint8_t START_CODE[]{0, 0, 0, 1};

// what a frame holds on to.
struct PictureRef {
    SphVideoDecoder* decoder;
    SphVideoPicture picture;
};

void FreePicture(void*, uint8_t* data) {
    auto ref = reinterpret_cast<PictureRef*>(data);
    g_host->decoder->release(ref->decoder, &ref->picture);
    av_free(ref);
}

// what a h264 decoder has to know before anything else. files have more than
// that in there, and shorter start codes.
auto GetHeaders(const AVCodecParameters* parameters, Array<uint8_t>& out) -> bool {
    constexpr auto SPS = 7;
    constexpr auto PPS = 8;

    const auto data = parameters->extradata;
    const auto size = parameters->extradata_size;
    const auto is_zeros = [&](int i) { return i + 2 < size && !data[i] && !data[i + 1]; };

    bool has_sps{}, has_pps{};
    for (int i = 0; i < size;) {
        if (!is_zeros(i) || data[i + 2] != 1) {
            i++;
            continue;
        }

        const auto start = i + 3;
        for (i = start; i < size && !(is_zeros(i) && data[i + 2] <= 1); i++) {}

        const auto type = start < size ? data[start] & 0x1F : 0;
        if (type != SPS && type != PPS) {
            continue;
        }
        has_sps |= type == SPS;
        has_pps |= type == PPS;
        for (const auto e : START_CODE) {
            out.Add(e);
        }
        for (int j = start; j < i; j++) {
            out.Add(data[j]);
        }
    }
    return has_sps && has_pps;
}

} // namespace

auto Engine::Open(AVFormatContext* format, AVStream* stream) -> bool {
    Close();

    const auto parameters = stream->codecpar;
    SphVideoDecoderConfig config{};
    const char* name = "null";
    switch (parameters->codec_id) {
        case AV_CODEC_ID_H264: config.codec = SphVideoCodec_H264; name = "h264_mp4toannexb"; break;
        case AV_CODEC_ID_VP8: config.codec = SphVideoCodec_VP8; break;
        case AV_CODEC_ID_VP9: config.codec = SphVideoCodec_VP9; name = "vp9_superframe_split"; break;
        case AV_CODEC_ID_AV1: config.codec = SphVideoCodec_AV1; break;
        default: return false;
    }
    if (parameters->format != AV_PIX_FMT_YUV420P && parameters->format != AV_PIX_FMT_YUVJ420P) {
        return false;
    }
    if (parameters->field_order > AV_FIELD_PROGRESSIVE) {
        return false;
    }

    const auto filter = av_bsf_get_by_name(name);
    if (!filter || av_bsf_alloc(filter, &m_filter) < 0 || avcodec_parameters_copy(m_filter->par_in, parameters) < 0) {
        Close();
        return false;
    }
    m_filter->time_base_in = stream->time_base;
    if (av_bsf_init(m_filter) < 0) {
        Close();
        return false;
    }

    Array<uint8_t> headers;
    if (config.codec == SphVideoCodec_H264) {
        if (!GetHeaders(m_filter->par_out, headers)) {
            Close();
            return false;
        }
        config.headers = headers.data;
        config.headers_size = headers.count;
    }

    // for files without a fixed rate, such as from phones, the first is what all of
    // their times are a multiple of, and can be a lot more than there is.
    const auto get_rate = [](AVRational rate) { return rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0.0; };
    const auto rate = get_rate(av_guess_frame_rate(format, stream, nullptr));
    const auto average = get_rate(stream->avg_frame_rate);
    config.width = parameters->width;
    config.height = parameters->height;
    config.frame_rate = average > 0.0 && average < rate ? average : rate;
    m_decoder = g_host->decoder->open(&config);
    if (!m_decoder) {
        Close();
        return false;
    }

    m_parameters = parameters;
    m_time_base = stream->time_base;
    m_time_offset = TIME_OFFSET;
    if (stream->start_time != AV_NOPTS_VALUE) {
        m_time_offset -= av_rescale_q(stream->start_time, m_time_base, MICROSECONDS);
    }
    return true;
}

void Engine::Close() {
    Clear();
    m_has_worked = false;
    if (m_decoder) {
        g_host->decoder->close(m_decoder);
        m_decoder = nullptr;
    }
    av_bsf_free(&m_filter);
}

void Engine::Flush() {
    Clear();
    av_bsf_flush(m_filter);
    g_host->decoder->flush(m_decoder);
}

void Engine::Clear() {
    for (auto& e : m_queue) {
        av_packet_free(&e);
    }
    m_queue.count = 0;
    m_sent.count = 0;
    m_sent_count = 0;
    m_skip_count = 0;
    m_has_key = false;
    m_is_complete = false;
    m_is_finished = false;
    m_has_last = false;
    m_has_picture = false;
}

auto Engine::Queue(const AVPacket* packet) -> int {
    auto in = packet ? av_packet_clone(packet) : nullptr;
    if (packet && !in) {
        return AVERROR(ENOMEM);
    }
    auto rc = av_bsf_send_packet(m_filter, in);
    av_packet_free(&in);

    while (rc >= 0) {
        auto out = av_packet_alloc();
        rc = out ? av_bsf_receive_packet(m_filter, out) : AVERROR(ENOMEM);
        m_has_key |= rc >= 0 && (out->flags & AV_PKT_FLAG_KEY);
        // some are only side data.
        if (rc < 0 || !out->size) {
            av_packet_free(&out);
        } else if (!m_has_key) {
            av_packet_free(&out);
            rc = ++m_skip_count > MAX_SKIPPED ? AVERROR_INVALIDDATA : 0;
        } else if (!m_queue.Add(out)) {
            av_packet_free(&out);
            rc = AVERROR(ENOMEM);
        }
    }

    m_is_complete |= !packet;
    return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF ? 0 : rc;
}

auto Engine::Submit(int timeout) -> int {
    // it has to be told which one is the last, so one is always kept back.
    if (m_queue.count < (m_is_complete ? 1 : 2)) {
        return AVERROR_EOF;
    }

    auto packet = m_queue[0];
    auto pts = packet->pts;
    if (pts == AV_NOPTS_VALUE) {
        // the pictures of h264 are not in this order.
        if (m_parameters->codec_id == AV_CODEC_ID_H264) {
            return AVERROR(ENOSYS);
        }
        // a part of the one that follows, which is not shown.
        pts = packet->dts != AV_NOPTS_VALUE ? packet->dts : 0;
    }

    const auto time = Max<int64_t>(av_rescale_q(pts, m_time_base, MICROSECONDS) + m_time_offset, 0);
    const auto is_last = m_is_complete && m_queue.count == 1;
    switch (g_host->decoder->submit(m_decoder, packet->data, packet->size, time, is_last, timeout)) {
        case SphVideoDecoderResult_Ok: break;
        case SphVideoDecoderResult_Busy: return AVERROR(EAGAIN);
        case SphVideoDecoderResult_Error: return AVERROR_EXTERNAL;
    }

    // some are only there for those that follow, such as what was cut off.
    const auto is_shown = !(packet->flags & AV_PKT_FLAG_DISCARD);
    if (packet->pts != AV_NOPTS_VALUE && !m_sent.Add({time, pts, packet->duration, is_shown})) {
        return AVERROR(ENOMEM);
    }
    m_sent_count++;
    m_is_finished |= is_last;
    av_packet_free(&packet);
    m_queue.RemoveFirst(1);
    return 0;
}

auto Engine::TakeSent(int64_t time, Sent& out) -> bool {
    const auto get_distance = [time](const Sent& e) { return e.time < time ? time - e.time : e.time - time; };

    int found = -1;
    for (int i = 0; i < m_sent.count; i++) {
        const auto distance = get_distance(m_sent[i]);
        if (distance <= TIME_TOLERANCE && (found < 0 || distance < get_distance(m_sent[found]))) {
            found = i;
        }
    }
    if (found < 0) {
        return false;
    }
    out = m_sent[found];

    int count{};
    for (int i = 0; i < m_sent.count; i++) {
        if (i != found && m_sent[i].time + MAX_SENT_AGE > time) {
            m_sent[count++] = m_sent[i];
        }
    }
    m_sent.count = count;
    return true;
}

auto Engine::IsAnyMissing() -> bool {
    for (const auto& e : m_sent) {
        if (e.is_shown) {
            return true;
        }
    }
    return false;
}

auto Engine::Receive(AVFrame* out, int timeout) -> int {
    while (!m_has_last) {
        SphVideoPicture picture{};
        const auto result = g_host->decoder->receive(m_decoder, &picture, timeout);
        if (result == SphVideoDecoderResult_Error) {
            return AVERROR_EXTERNAL;
        }
        if (result == SphVideoDecoderResult_Busy) {
            return m_sent_count > MAX_SENT ? AVERROR(ETIMEDOUT) : AVERROR(EAGAIN);
        }

        Sent sent;
        const auto is_known = TakeSent(picture.time, sent);
        if (is_known) {
            m_sent_count = 0;
        } else {
            // it was in there before a flush. if there are only such ones, their
            // times are not to be trusted.
            LOG_INFO("a picture of another time: %lld\n", static_cast<long long>(picture.time - m_time_offset));
        }
        // the last one that it was given is not always the last one to be shown.
        m_has_last = m_is_finished && picture.is_last && !IsAnyMissing();
        if (!is_known || !sent.is_shown || picture.width <= 0 || picture.height <= 0) {
            g_host->decoder->release(m_decoder, &picture);
            if (m_sent_count > MAX_SENT) {
                return AVERROR(ETIMEDOUT);
            }
            continue;
        }

        auto ref = static_cast<PictureRef*>(av_mallocz(sizeof(PictureRef)));
        if (ref) {
            *ref = {m_decoder, picture};
            out->buf[0] = av_buffer_create(reinterpret_cast<uint8_t*>(ref), sizeof(PictureRef), FreePicture, nullptr, AV_BUFFER_FLAG_READONLY);
        }
        if (!out->buf[0]) {
            av_free(ref);
            g_host->decoder->release(m_decoder, &picture);
            return AVERROR(ENOMEM);
        }

        m_has_worked = m_has_picture = true;
        out->opaque = out->buf[0]->data;
        out->format = AV_PIX_FMT_NV12;
        out->width = picture.width;
        out->height = picture.height;
        out->pts = out->best_effort_timestamp = sent.pts;
        out->duration = sent.duration;
        out->sample_aspect_ratio = m_parameters->sample_aspect_ratio;
        out->color_range = m_parameters->format == AV_PIX_FMT_YUVJ420P ? AVCOL_RANGE_JPEG : m_parameters->color_range;
        out->color_trc = m_parameters->color_trc;
        out->colorspace = m_parameters->color_space;
        return 0;
    }
    return AVERROR_EOF;
}

auto Engine::IsFrame(const AVFrame* frame) -> bool {
    return frame->buf[0] && frame->opaque == frame->buf[0]->data;
}

auto Engine::Copy(const AVFrame* frame, uint8_t* luma, uint8_t* chroma, int pitch) -> bool {
    const auto ref = static_cast<const PictureRef*>(frame->opaque);
    return g_host->decoder->copy(ref->decoder, &ref->picture, luma, chroma, pitch);
}

} // namespace video
