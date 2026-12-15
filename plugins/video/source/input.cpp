#include "subtitles.hpp"

extern "C" {
#include <libavutil/avstring.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
}

#include <math.h>
#include <stdio.h>
#include <string.h>

namespace video {
namespace {

constexpr int BUFFER_SIZE = 128 * 1024;

struct Reader {
    SphVideoIo io;
    int64_t offset;
};

int OnRead(void* user, uint8_t* buffer, int size) {
    auto reader = static_cast<Reader*>(user);
    const auto left = reader->io.size - reader->offset;
    if (left <= 0) {
        return AVERROR_EOF;
    }

    const auto rc = reader->io.read(reader->io.user, reader->offset, buffer, Min<int64_t>(size, left));
    if (rc < 0) {
        return AVERROR(EIO);
    }
    reader->offset += rc;
    return rc ? static_cast<int>(rc) : AVERROR_EOF;
}

int64_t OnSeek(void* user, int64_t offset, int whence) {
    auto reader = static_cast<Reader*>(user);
    switch (whence & ~AVSEEK_FORCE) {
        case AVSEEK_SIZE: return reader->io.size;
        case SEEK_SET: break;
        case SEEK_CUR: offset += reader->offset; break;
        case SEEK_END: offset += reader->io.size; break;
        default: return AVERROR(EINVAL);
    }

    if (offset < 0) {
        return AVERROR(EINVAL);
    }
    reader->offset = offset;
    return offset;
}

void CloseReader(AVIOContext* avio) {
    if (avio) {
        auto reader = static_cast<Reader*>(avio->opaque);
        if (reader->io.close) {
            reader->io.close(reader->io.user);
        }
        av_free(reader);
        av_freep(&avio->buffer);
        avio_context_free(&avio);
    }
}

} // namespace

auto OpenInput(const SphVideoIo& io, const AVIOInterruptCB& interrupt, int* error) -> AVFormatContext* {
    auto reader = static_cast<Reader*>(av_mallocz(sizeof(Reader)));
    auto buffer = static_cast<uint8_t*>(av_malloc(BUFFER_SIZE));
    auto avio = reader && buffer ? avio_alloc_context(buffer, BUFFER_SIZE, 0, reader, OnRead, nullptr, OnSeek) : nullptr;
    if (!avio) {
        av_free(buffer);
        av_free(reader);
        if (io.close) {
            io.close(io.user);
        }
        *error = AVERROR(ENOMEM);
        return nullptr;
    }
    reader->io = io;

    auto format = avformat_alloc_context();
    if (!format) {
        CloseReader(avio);
        *error = AVERROR(ENOMEM);
        return nullptr;
    }
    format->pb = avio;
    format->interrupt_callback = interrupt;

    // frees the context if it fails.
    *error = avformat_open_input(&format, nullptr, nullptr, nullptr);
    if (*error < 0) {
        CloseReader(avio);
        return nullptr;
    }

    *error = avformat_find_stream_info(format, nullptr);
    if (*error < 0) {
        CloseInput(format);
        return nullptr;
    }
    return format;
}

void CloseInput(AVFormatContext*& format) {
    if (format) {
        const auto avio = format->pb;
        avformat_close_input(&format);
        CloseReader(avio);
    }
}

void FillTrack(const AVStream* stream, SphVideoTrack& out) {
    const auto title = av_dict_get(stream->metadata, "title", nullptr, 0);
    const auto language = av_dict_get(stream->metadata, "language", nullptr, 0);

    out = {};
    if (title) {
        av_strlcpy(out.name, title->value, sizeof(out.name));
    }
    if (language && strcmp(language->value, "und")) {
        av_strlcpy(out.language, language->value, sizeof(out.language));
    }
    av_strlcpy(out.codec, avcodec_get_name(stream->codecpar->codec_id), sizeof(out.codec));
    out.channels = stream->codecpar->ch_layout.nb_channels;
}

auto GetRotation(const AVStream* stream) -> int {
    const auto parameters = stream->codecpar;
    const auto data = av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (!data || data->size < sizeof(int32_t) * 9) {
        return 0;
    }

    // the matrix turns counterclockwise.
    const auto angle = -av_display_rotation_get(reinterpret_cast<const int32_t*>(data->data));
    return isnan(angle) ? 0 : ((static_cast<int>(lrint(angle / 90.0)) % 4 + 4) % 4) * 90;
}

} // namespace video
