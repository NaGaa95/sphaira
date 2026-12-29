// see video/decoder.hpp. the system's decoder does the work, libounce talks to it.
#include "video/decoder.hpp"
#include "defines.hpp"
#include "log.hpp"

#include <switch.h>
#include <cmath>
#include <memory>
#include <new>

struct SphVideoDecoder {
    VideoDecoder decoder;
    // those that were handed out, by their slot.
    VideoFrame frames[VIDDEC_MAX_IMAGES];
    // how much of the data that is being submitted was taken.
    size_t submitted;
    // images that came back empty, in a row.
    int empty;
};

namespace sphaira::video {
namespace {

// it stops without an error on more than this, except for av1.
constexpr int MAX_WIDTH = 1920;
constexpr int MAX_HEIGHT = 1088;
constexpr int MAX_AV1_WIDTH = 3840;
constexpr int MAX_AV1_HEIGHT = 2160;
constexpr double MAX_FRAME_RATE = VIDEO_DECODER_MAX_FRAME_RATE + 0.5;

// of the data of a picture.
constexpr u64 MAX_SAMPLE_SIZE = 16 * 1024 * 1024;

// there may not be enough for two at once. the video that played before is
// closed in the background, so its decoder is waited for.
constexpr u64 CLOSE_TIMEOUT_NS = 3'000'000'000;
Mutex g_mutex{};
CondVar g_closed{};
int g_open_count{};

void OnClosed() {
    SCOPED_MUTEX(&g_mutex);
    g_open_count--;
    condvarWakeAll(&g_closed);
}

auto Open(const SphVideoDecoderConfig* config) -> SphVideoDecoder* {
    VideoDecoderConfig out{};
    switch (config->codec) {
        case SphVideoCodec_H264: out.codec = ViddecCodec_H264; break;
        case SphVideoCodec_VP8: out.codec = ViddecCodec_Vp8; break;
        case SphVideoCodec_VP9: out.codec = ViddecCodec_Vp9; break;
        case SphVideoCodec_AV1: out.codec = ViddecCodec_Av1; break;
    }

    const auto is_large = config->width > MAX_WIDTH || config->height > MAX_HEIGHT;
    if (is_large && (config->codec != SphVideoCodec_AV1 || config->width > MAX_AV1_WIDTH || config->height > MAX_AV1_HEIGHT)) {
        log_write("[VIDEO] too large for the decoder: %dx%d\n", config->width, config->height);
        return nullptr;
    }
    // the cpu can do more than that, up to this size.
    if (!is_large && config->frame_rate > MAX_FRAME_RATE) {
        log_write("[VIDEO] too fast for the decoder: %.2f\n", config->frame_rate);
        return nullptr;
    }

    // h264 is made of blocks of 16 pixels, 1080 lines are 1088 of which some are
    // cut off. without room for those it gets stuck.
    const auto align = config->codec == SphVideoCodec_H264 ? 16 : 2;
    out.width = (config->width + align - 1) / align * align;
    out.height = (config->height + align - 1) / align * align;
    out.max_sample_size = MAX_SAMPLE_SIZE;
    out.codec_config = config->headers;
    out.codec_config_size = config->headers_size;
    if (config->frame_rate >= 1.0 && config->frame_rate <= MAX_FRAME_RATE) {
        out.frame_rate = std::lround(config->frame_rate);
    }

    auto decoder = std::unique_ptr<SphVideoDecoder>(new(std::nothrow) SphVideoDecoder{});
    if (!decoder) {
        return nullptr;
    }

    {
        SCOPED_MUTEX(&g_mutex);
        while (g_open_count && R_SUCCEEDED(condvarWaitTimeout(&g_closed, &g_mutex, CLOSE_TIMEOUT_NS))) {}
        g_open_count++;
    }

    auto rc = videoDecoderCreate(&decoder->decoder, &out);
    if (R_FAILED(rc) && out.frame_rate) {
        // more than there is for this size, 0 takes what there is.
        log_write("[VIDEO] failed to open the decoder for %u frames per second: 0x%X\n", out.frame_rate, rc);
        out.frame_rate = 0;
        rc = videoDecoderCreate(&decoder->decoder, &out);
    }
    if (R_FAILED(rc)) {
        log_write("[VIDEO] failed to open the decoder: 0x%X\n", rc);
        OnClosed();
        return nullptr;
    }

    log_write("[VIDEO] opened the decoder, codec: %d size: %ux%u rate: %u\n", out.codec, out.width, out.height, out.frame_rate);
    return decoder.release();
}

void Close(SphVideoDecoder* decoder) {
    videoDecoderClose(&decoder->decoder);
    delete decoder;
    OnClosed();
}

void Flush(SphVideoDecoder* decoder) {
    decoder->submitted = 0;
    decoder->empty = 0;
    // videoDecoderFlush() would also forget about the image that is waited for,
    // which is not used again then. there are only a few of them, and nothing is
    // decoded anymore once the last one is gone.
    if (const auto rc = viddecDecoderFlush(&decoder->decoder.decoder); R_FAILED(rc)) {
        log_write("[VIDEO] failed to flush the decoder: 0x%X\n", rc);
    }
}

auto Submit(SphVideoDecoder* decoder, const void* data, size_t size, int64_t time, bool is_last, int timeout) -> SphVideoDecoderResult {
    const auto session = &decoder->decoder.decoder;
    const auto end = armGetSystemTick() + armNsToTicks(timeout * 1'000'000ULL);

    // videoDecoderSubmit() does the same, but does not tell how much was taken
    // when it gives up. the rest is all that can be submitted then.
    while (true) {
        u64 taken{};
        const auto left = size - decoder->submitted;
        auto rc = viddecDecoderSubmit(session, static_cast<const u8*>(data) + decoder->submitted, left, time * 1000, is_last, &taken);
        if (R_SUCCEEDED(rc)) {
            // 0 is all of it too.
            if (taken && taken < left) {
                decoder->submitted += taken;
                continue;
            }
            decoder->submitted = 0;
            return SphVideoDecoderResult_Ok;
        }

        const auto now = armGetSystemTick();
        if (rc == VIDDEC_RESULT_SUBMIT_BUSY) {
            if (now >= end) {
                return SphVideoDecoderResult_Busy;
            }
            rc = eventWait(&session->submission_ready, armTicksToNs(end - now));
        }
        if (R_FAILED(rc) && R_VALUE(rc) != KERNELRESULT(TimedOut)) {
            log_write("[VIDEO] failed to submit: 0x%X\n", rc);
            return SphVideoDecoderResult_Error;
        }
    }
}

auto Receive(SphVideoDecoder* decoder, SphVideoPicture* out, int timeout) -> SphVideoDecoderResult {
    VideoFrame frame;
    const auto rc = videoDecoderGetFrame(&decoder->decoder, &frame, timeout * 1'000'000ULL);
    if (R_VALUE(rc) == KERNELRESULT(TimedOut)) {
        return SphVideoDecoderResult_Busy;
    }
    if (R_FAILED(rc)) {
        // it has this image back already, the next one may be fine.
        log_write("[VIDEO] failed to get a picture: 0x%X\n", rc);
        return ++decoder->empty > VIDDEC_MAX_IMAGES ? SphVideoDecoderResult_Error : SphVideoDecoderResult_Busy;
    }

    decoder->empty = 0;
    decoder->frames[frame.slot] = frame;
    out->time = frame.timestamp_ns / 1000;
    out->width = frame.width;
    out->height = frame.height;
    out->is_last = frame.end_of_stream;
    out->handle = &decoder->frames[frame.slot];
    return SphVideoDecoderResult_Ok;
}

auto Copy(SphVideoDecoder* decoder, const SphVideoPicture* picture, uint8_t* luma, uint8_t* chroma, uint32_t pitch) -> bool {
    // two pixels share their colour, the last one of an odd size too.
    auto frame = *static_cast<const VideoFrame*>(picture->handle);
    frame.width = (frame.width + 1) / 2 * 2;
    frame.height = (frame.height + 1) / 2 * 2;
    if (const auto rc = videoDecoderCopyFrame(&decoder->decoder, &frame, luma, pitch, chroma, pitch); R_FAILED(rc)) {
        log_write("[VIDEO] failed to copy a picture: 0x%X\n", rc);
        return false;
    }
    return true;
}

void Release(SphVideoDecoder* decoder, SphVideoPicture* picture) {
    videoDecoderReleaseFrame(&decoder->decoder, static_cast<VideoFrame*>(picture->handle));
}

constexpr SphVideoDecoderApi DECODER{
    .open = Open,
    .close = Close,
    .flush = Flush,
    .submit = Submit,
    .receive = Receive,
    .copy = Copy,
    .release = Release,
};

} // namespace

auto GetDecoder() -> const SphVideoDecoderApi* {
    return &DECODER;
}

} // namespace sphaira::video
