#include "subtitles.hpp"

extern "C" {
#include <libavutil/avstring.h>
#include <libavutil/imgutils.h>
}

#include <math.h>
#include <string.h>

namespace video {
namespace {

// fonts inside of a video are copied by libass, some have a hundred of them.
constexpr size_t MAX_FONT_BYTES = 64 * 1024 * 1024;
constexpr size_t MAX_SUBTITLE_FILE = 32 * 1024 * 1024;

auto IsPicture(AVCodecID id) -> bool {
    const auto descriptor = avcodec_descriptor_get(id);
    return descriptor && (descriptor->props & AV_CODEC_PROP_BITMAP_SUB);
}

auto NextCodepoint(const char*& text) -> uint32_t {
    const auto c = static_cast<uint8_t>(*text++);
    const auto extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    uint32_t out = extra ? c & (0x3F >> extra) : c;
    for (int i = 0; i < extra && (*text & 0xC0) == 0x80; i++) {
        out = (out << 6) | (*text++ & 0x3F);
    }
    return out;
}

auto IsUtf8(const uint8_t* data, int size) -> bool {
    auto end = data + size;
    while (data < end) {
        int32_t code;
        if (av_utf8_decode(&code, &data, end, AV_UTF8_FLAG_ACCEPT_ALL) < 0) {
            return false;
        }
    }
    return true;
}

// old subtitle files are often in windows' western encoding, ffmpeg only takes
// utf-8. other legacy encodings cannot be told apart from it.
auto ConvertToUtf8(const AVPacket* packet) -> AVPacket* {
    // 0x80 to 0x9F, the rest is the same as unicode.
    static constexpr uint16_t TABLE[0x20]{
        0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD,
        0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178,
    };

    auto out = av_packet_alloc();
    if (!out || av_new_packet(out, packet->size * 3) < 0) {
        av_packet_free(&out);
        return nullptr;
    }
    av_packet_copy_props(out, packet);

    int size{};
    for (int i = 0; i < packet->size; i++) {
        uint32_t c = packet->data[i];
        if (c >= 0x80 && c < 0xA0) {
            c = TABLE[c - 0x80];
        }

        if (c < 0x80) {
            out->data[size++] = c;
        } else if (c < 0x800) {
            out->data[size++] = 0xC0 | (c >> 6);
            out->data[size++] = 0x80 | (c & 0x3F);
        } else {
            out->data[size++] = 0xE0 | (c >> 12);
            out->data[size++] = 0x80 | ((c >> 6) & 0x3F);
            out->data[size++] = 0x80 | (c & 0x3F);
        }
    }

    av_shrink_packet(out, size);
    return out;
}

} // namespace

Subtitles::Subtitles(const AVIOInterruptCB& interrupt) : m_interrupt{interrupt} {}

Subtitles::~Subtitles() {
    CloseDecoder();
    ClearPictures();

    if (m_text) {
        ass_free_track(m_text);
    }
    if (m_renderer) {
        ass_renderer_done(m_renderer);
    }
    if (m_library) {
        ass_library_done(m_library);
    }
    for (auto& e : m_fonts) {
        FT_Done_Face(e.face);
    }
    if (m_freetype) {
        FT_Done_FreeType(m_freetype);
    }
    for (auto& e : m_tracks) {
        if (e.io.close) {
            e.io.close(e.io.user);
        }
    }
    av_free(m_pixels);
}

void Subtitles::AddStream(const AVStream* stream, double start_time) {
    if (!avcodec_find_decoder(stream->codecpar->codec_id)) {
        return;
    }

    Track track{};
    track.stream = stream;
    track.start_time = start_time;
    FillTrack(stream, track.info);

    Lock lock{m_mutex};
    m_tracks.Add(track);
}

void Subtitles::AddFont(const AVStream* stream) {
    const auto type = av_dict_get(stream->metadata, "mimetype", nullptr, 0);
    const auto name = av_dict_get(stream->metadata, "filename", nullptr, 0);
    const auto id = stream->codecpar->codec_id;
    const auto is_font = id == AV_CODEC_ID_TTF || id == AV_CODEC_ID_OTF
        || (type && (av_stristr(type->value, "font") || av_stristr(type->value, "opentype")));

    Lock lock{m_mutex};
    if (!is_font || !name || stream->codecpar->extradata_size <= 0) {
        return;
    }
    if (m_font_bytes + stream->codecpar->extradata_size > MAX_FONT_BYTES) {
        LOG_ERROR("too many fonts, skipping: %s\n", name->value);
        return;
    }
    m_font_bytes += stream->codecpar->extradata_size;

    if (!m_library) {
        m_library = ass_library_init();
    }
    if (m_library) {
        ass_add_font(m_library, name->value, reinterpret_cast<const char*>(stream->codecpar->extradata), stream->codecpar->extradata_size);
    }
}

void Subtitles::SetVideoSize(int width, int height) {
    Lock lock{m_mutex};
    m_video_width = width;
    m_video_height = height;
}

void Subtitles::AddFile(const SphVideoIo& io, const char* name, const char* language) {
    Track track{};
    track.io = io;
    av_strlcpy(track.info.name, name, sizeof(track.info.name));
    av_strlcpy(track.info.language, language, sizeof(track.info.language));

    Lock lock{m_mutex};
    if (!m_tracks.Add(track)) {
        io.close(io.user);
    }
}

auto Subtitles::GetCount() -> int {
    Lock lock{m_mutex};
    return m_tracks.count;
}

auto Subtitles::GetTrack(int index, SphVideoTrack& out) -> bool {
    Lock lock{m_mutex};
    if (index < 0 || index >= m_tracks.count) {
        return false;
    }
    out = m_tracks[index].info;
    return true;
}

auto Subtitles::IsStream(int index) -> bool {
    Lock lock{m_mutex};
    return index >= 0 && index < m_tracks.count && m_tracks[index].stream;
}

auto Subtitles::IsDefault(int index) -> bool {
    Lock lock{m_mutex};
    if (index < 0 || index >= m_tracks.count) {
        return false;
    }
    const auto stream = m_tracks[index].stream;
    return !stream || (stream->disposition & (AV_DISPOSITION_DEFAULT | AV_DISPOSITION_FORCED));
}

auto Subtitles::OpenDecoder(const AVStream* stream) -> bool {
    const auto decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    auto codec = decoder ? avcodec_alloc_context3(decoder) : nullptr;
    if (!codec) {
        return false;
    }

    codec->pkt_timebase = stream->time_base;
    if (avcodec_parameters_to_context(codec, stream->codecpar) < 0 || avcodec_open2(codec, decoder, nullptr) < 0) {
        avcodec_free_context(&codec);
        return false;
    }

    Lock lock{m_mutex};
    m_codec = codec;
    if (!IsPicture(codec->codec_id)) {
        InitText();
        if (m_library) {
            m_text = ass_new_track(m_library);
        }
        if (m_text && codec->subtitle_header) {
            ass_process_codec_private(m_text, reinterpret_cast<const char*>(codec->subtitle_header), codec->subtitle_header_size);
        }
        SetDefaultFont(0);
        m_is_plain_text = codec->codec_id != AV_CODEC_ID_ASS && codec->codec_id != AV_CODEC_ID_SSA;
    }
    return true;
}

void Subtitles::CloseDecoder() {
    Lock lock{m_mutex};
    avcodec_free_context(&m_codec);
    if (m_text) {
        ass_free_track(m_text);
        m_text = nullptr;
    }
}

void Subtitles::InitText() {
    if (m_renderer) {
        return;
    }

    if (!m_library) {
        m_library = ass_library_init();
    }
    m_renderer = m_library ? ass_renderer_init(m_library) : nullptr;
    if (!m_renderer) {
        return;
    }

    ass_set_message_cb(m_library, [](int level, const char* format, va_list args, void*) {
        if (level <= 1) {
            av_vlog(nullptr, AV_LOG_ERROR, format, args);
        }
    }, nullptr);
    ass_set_hinting(m_renderer, ASS_HINTING_NONE);

    if (!FT_Init_FreeType(&m_freetype)) {
        for (size_t i = 0; i < g_host->font_count; i++) {
            FT_Face face;
            const auto& font = g_host->fonts[i];
            if (!FT_New_Memory_Face(m_freetype, static_cast<const FT_Byte*>(font.data), font.size, 0, &face)) {
                m_fonts.Add({face, &font, false});
            }
        }
    }
    if (m_fonts.count) {
        SetDefaultFont(0);
    } else {
        ass_set_fonts(m_renderer, nullptr, "sans-serif", ASS_FONTPROVIDER_NONE, nullptr, 1);
    }
}

// the console has a font for each group of languages, and libass does not look
// for a character in more than one of them by itself.
auto Subtitles::FindFont(const char* text) const -> int {
    for (int i = 0; i < m_fonts.count; i++) {
        bool has_all = true;
        for (auto p = text; *p && has_all;) {
            const auto code = NextCodepoint(p);
            // the first font has all that comes before these, and symbols are
            // missing from every one.
            has_all = code < 0x2E80 || code >= 0xE000 || FT_Get_Char_Index(m_fonts.data[i].face, code);
        }
        if (has_all) {
            return i;
        }
    }
    return Max(m_font, 0);
}

auto Subtitles::AddFont(int index) -> const char* {
    auto& font = m_fonts[index];
    if (!font.is_added) {
        ass_add_font(m_library, font.face->family_name, static_cast<const char*>(font.data->data), font.data->size);
        font.is_added = true;
        // it is only found after this.
        ass_set_fonts(m_renderer, nullptr, m_fonts[Max(m_font, 0)].face->family_name, ASS_FONTPROVIDER_NONE, nullptr, 1);
    }
    return font.face->family_name;
}

void Subtitles::SetDefaultFont(int index) {
    if (m_fonts.count && index != m_font) {
        m_font = index;
        ass_set_fonts(m_renderer, nullptr, AddFont(index), ASS_FONTPROVIDER_NONE, nullptr, 1);
    }
}

// text is "order,layer,style,name,left,right,vertical,effect,text".
void Subtitles::AddText(const char* text, double start, double duration) {
    const auto start_ms = llrint(start * 1000.0);
    const auto duration_ms = llrint(duration * 1000.0);
    const auto font = FindFont(text);

    if (!m_is_plain_text) {
        // keep the fonts of the styles, this is for those that are missing.
        SetDefaultFont(font);
    } else if (font > 0) {
        auto line = text;
        for (int commas = 0; *line && commas < 8; line++) {
            commas += *line == ',';
        }
        if (auto changed = av_asprintf("%.*s{\\fn%s}%s", static_cast<int>(line - text), text, AddFont(font), line)) {
            ass_process_chunk(m_text, changed, strlen(changed), start_ms, duration_ms);
            av_free(changed);
        }
        return;
    }
    ass_process_chunk(m_text, text, strlen(text), start_ms, duration_ms);
}

void Subtitles::Hide() {
    Lock lock{m_mutex};
    m_is_hidden = true;
}

void Subtitles::Select(int index) {
    Track track{};
    {
        Lock lock{m_mutex};
        if (index == m_selected) {
            m_is_hidden = false;
            return;
        }
        m_selected = index;
        if (index >= 0 && index < m_tracks.count) {
            track = m_tracks[index];
        }
        m_force_change = true;
    }

    CloseDecoder();
    ClearPictures();
    {
        Lock lock{m_mutex};
        m_is_hidden = false;
    }
    m_stream_index = -1;
    m_start_time = track.start_time;

    if (track.stream) {
        if (OpenDecoder(track.stream)) {
            m_stream_index = track.stream->index;
        }
    } else if (track.io.read) {
        LoadFile(track);
    }
}

void Subtitles::LoadFile(const Track& track) {
    if (track.io.size <= 0 || static_cast<size_t>(track.io.size) > MAX_SUBTITLE_FILE) {
        return;
    }

    // the track keeps the file, to be able to select it again.
    auto io = track.io;
    io.close = nullptr;

    int error{};
    auto format = OpenInput(io, m_interrupt, &error);
    if (!format) {
        LOG_ERROR("could not open the subtitle file: %d\n", error);
        return;
    }

    auto packet = av_packet_alloc();
    if (packet && format->nb_streams && OpenDecoder(format->streams[0])) {
        while (av_read_frame(format, packet) >= 0) {
            if (packet->stream_index == 0) {
                DecodePacket(packet, 0);
            }
            av_packet_unref(packet);
        }
    }
    av_packet_free(&packet);
    CloseInput(format);
}

void Subtitles::Decode(const AVPacket* packet) {
    if (packet->stream_index == m_stream_index) {
        DecodePacket(packet, m_start_time);
    }
}

void Subtitles::DecodePacket(const AVPacket* packet, double start_time) {
    if (!m_codec || packet->pts == AV_NOPTS_VALUE) {
        return;
    }

    const auto is_picture = IsPicture(m_codec->codec_id);
    AVPacket* converted{};
    if (!is_picture && !IsUtf8(packet->data, packet->size)) {
        converted = ConvertToUtf8(packet);
        packet = converted;
        if (!packet) {
            return;
        }
    }

    AVSubtitle subtitle{};
    int has_subtitle{};
    const auto rc = avcodec_decode_subtitle2(m_codec, &subtitle, &has_subtitle, packet);
    const auto pts = packet->pts * av_q2d(m_codec->pkt_timebase) - start_time;
    av_packet_free(&converted);
    if (rc < 0 || !has_subtitle) {
        return;
    }

    const auto start = pts + subtitle.start_display_time / 1000.0;
    const auto has_end = subtitle.end_display_time && subtitle.end_display_time != UINT32_MAX;
    const auto end = has_end ? pts + subtitle.end_display_time / 1000.0 : 0;

    Lock lock{m_mutex};
    if (is_picture) {
        AddPicture(subtitle, start, has_end ? end : INFINITY);
    } else if (m_text) {
        for (unsigned i = 0; i < subtitle.num_rects; i++) {
            if (const auto text = subtitle.rects[i]->ass) {
                AddText(text, start, has_end ? end - start : 4.0);
            }
        }
    }
    avsubtitle_free(&subtitle);
}

void Subtitles::AddPicture(const AVSubtitle& subtitle, double start, double end) {
    // the next one ends those that did not know when to.
    for (auto& e : m_pictures) {
        if (e.end > start) {
            e.end = start;
        }
    }

    // forget what is long over.
    while (m_pictures.count > 16 && m_pictures[0].pixels != m_shown_picture) {
        av_free(m_pictures[0].pixels);
        m_pictures.RemoveFirst(1);
    }

    int x1 = INT_MAX, y1 = INT_MAX, x2 = 0, y2 = 0;
    for (unsigned i = 0; i < subtitle.num_rects; i++) {
        const auto& rect = *subtitle.rects[i];
        if (rect.type == SUBTITLE_BITMAP && rect.w > 0 && rect.h > 0 && rect.x >= 0 && rect.y >= 0) {
            x1 = Min(x1, rect.x);
            y1 = Min(y1, rect.y);
            x2 = Max(x2, rect.x + rect.w);
            y2 = Max(y2, rect.y + rect.h);
        }
    }
    if (x1 >= x2 || y1 >= y2 || av_image_check_size(x2, y2, 0, nullptr) < 0) {
        return;
    }

    Picture picture{};
    picture.start = start;
    picture.end = end;
    picture.x = x1;
    picture.y = y1;
    picture.width = x2 - x1;
    picture.height = y2 - y1;
    picture.canvas_width = Max(m_codec->width > 0 ? m_codec->width : m_video_width, x2);
    picture.canvas_height = Max(m_codec->height > 0 ? m_codec->height : m_video_height, y2);
    picture.pixels = static_cast<uint8_t*>(av_mallocz(static_cast<size_t>(picture.width) * picture.height * 4));
    if (!picture.pixels) {
        return;
    }

    for (unsigned i = 0; i < subtitle.num_rects; i++) {
        const auto& rect = *subtitle.rects[i];
        if (rect.type != SUBTITLE_BITMAP || rect.w <= 0 || rect.h <= 0 || rect.x < 0 || rect.y < 0) {
            continue;
        }

        const auto palette = reinterpret_cast<const uint32_t*>(rect.data[1]);
        for (int y = 0; y < rect.h; y++) {
            auto dst = picture.pixels + (static_cast<size_t>(rect.y - y1 + y) * picture.width + (rect.x - x1)) * 4;
            const auto src = rect.data[0] + y * rect.linesize[0];
            for (int x = 0; x < rect.w; x++, dst += 4) {
                const auto argb = palette[src[x]];
                const auto alpha = argb >> 24;
                dst[0] = ((argb >> 16) & 0xFF) * alpha / 255;
                dst[1] = ((argb >> 8) & 0xFF) * alpha / 255;
                dst[2] = (argb & 0xFF) * alpha / 255;
                dst[3] = alpha;
            }
        }
    }

    if (!m_pictures.Add(picture)) {
        av_free(picture.pixels);
    }
}

void Subtitles::ClearPictures() {
    Lock lock{m_mutex};
    for (auto& e : m_pictures) {
        av_free(e.pixels);
    }
    m_pictures.count = 0;
    m_shown_picture = nullptr;
    m_force_change = true;
}

void Subtitles::Flush() {
    // a file was loaded as a whole.
    if (m_stream_index < 0) {
        return;
    }

    ClearPictures();
    Lock lock{m_mutex};
    if (m_codec) {
        avcodec_flush_buffers(m_codec);
    }
    if (m_text) {
        ass_flush_events(m_text);
    }
}

auto Subtitles::Render(double position, const SphVideoSubtitleArea& area, SphVideoSubtitle& out) -> SphVideoSubtitleResult {
    Lock lock{m_mutex};
    auto result = SphVideoSubtitleResult_None;
    if (m_is_hidden) {
        // nothing.
    } else if (m_text) {
        result = RenderText(position, area, out);
    } else if (m_pictures.count) {
        result = RenderPicture(position, area, out);
    }

    if (result != SphVideoSubtitleResult_None && (!m_is_shown || m_force_change)) {
        result = SphVideoSubtitleResult_Changed;
    }
    m_is_shown = result != SphVideoSubtitleResult_None;
    m_force_change = false;
    return result;
}

auto Subtitles::ResizePixels(size_t size) -> bool {
    if (size > m_pixels_size) {
        av_freep(&m_pixels);
        m_pixels = static_cast<uint8_t*>(av_malloc(size));
        m_pixels_size = m_pixels ? size : 0;
    }
    return m_pixels;
}

auto Subtitles::RenderText(double position, const SphVideoSubtitleArea& area, SphVideoSubtitle& out) -> SphVideoSubtitleResult {
    if (!m_renderer) {
        return SphVideoSubtitleResult_None;
    }

    if (memcmp(&m_area, &area, sizeof(area))) {
        m_area = area;
        ass_set_frame_size(m_renderer, area.screen_width, area.screen_height);
        ass_set_storage_size(m_renderer, m_video_width, m_video_height);
        const auto left = static_cast<int>(lrintf(area.x));
        const auto top = static_cast<int>(lrintf(area.y));
        ass_set_margins(m_renderer, top, area.screen_height - top - static_cast<int>(lrintf(area.height)),
            left, area.screen_width - left - static_cast<int>(lrintf(area.width)));
    }
    // plain text may use the black bars, anything else has a fixed place.
    ass_set_use_margins(m_renderer, m_is_plain_text);
    ass_set_font_scale(m_renderer, area.scale);

    int change{};
    const auto images = ass_render_frame(m_renderer, m_text, llrint(position * 1000.0), &change);
    if (!images) {
        return SphVideoSubtitleResult_None;
    }
    if (!change && !m_force_change && m_is_shown) {
        out = m_last;
        return SphVideoSubtitleResult_Unchanged;
    }

    int x1 = INT_MAX, y1 = INT_MAX, x2 = 0, y2 = 0;
    for (auto e = images; e; e = e->next) {
        if (e->w && e->h) {
            x1 = Min(x1, e->dst_x);
            y1 = Min(y1, e->dst_y);
            x2 = Max(x2, e->dst_x + e->w);
            y2 = Max(y2, e->dst_y + e->h);
        }
    }
    x1 = Max(x1, 0);
    y1 = Max(y1, 0);
    x2 = Min(x2, area.screen_width);
    y2 = Min(y2, area.screen_height);
    if (x1 >= x2 || y1 >= y2) {
        return SphVideoSubtitleResult_None;
    }

    const auto width = x2 - x1;
    const auto height = y2 - y1;
    const auto size = static_cast<size_t>(width) * height * 4;
    if (!ResizePixels(size)) {
        return SphVideoSubtitleResult_None;
    }
    memset(m_pixels, 0, size);

    for (auto e = images; e; e = e->next) {
        const uint32_t alpha = 255 - (e->color & 0xFF);
        const uint32_t colour[3]{e->color >> 24, (e->color >> 16) & 0xFF, (e->color >> 8) & 0xFF};
        const auto left = Max(x1 - e->dst_x, 0);
        const auto right = Min(e->w, x2 - e->dst_x);
        for (int y = Max(y1 - e->dst_y, 0); y < Min(e->h, y2 - e->dst_y); y++) {
            const auto src = e->bitmap + y * e->stride;
            auto dst = m_pixels + (static_cast<size_t>(e->dst_y + y - y1) * width + (e->dst_x + left - x1)) * 4;
            for (int x = left; x < right; x++, dst += 4) {
                const auto a = src[x] * alpha / 255;
                if (!a) {
                    continue;
                }
                for (int c = 0; c < 3; c++) {
                    dst[c] = (colour[c] * a + dst[c] * (255 - a)) / 255;
                }
                dst[3] = a + dst[3] * (255 - a) / 255;
            }
        }
    }

    m_last = {
        .pixels = m_pixels,
        .width = width,
        .height = height,
        .x = static_cast<float>(x1),
        .y = static_cast<float>(y1),
        .draw_width = static_cast<float>(width),
        .draw_height = static_cast<float>(height),
    };
    out = m_last;
    return SphVideoSubtitleResult_Changed;
}

auto Subtitles::RenderPicture(double position, const SphVideoSubtitleArea& area, SphVideoSubtitle& out) -> SphVideoSubtitleResult {
    Picture* found{};
    for (auto& e : m_pictures) {
        if (position >= e.start && position < e.end) {
            found = &e;
        }
    }
    if (!found) {
        m_shown_picture = nullptr;
        return SphVideoSubtitleResult_None;
    }

    // the canvas of a blu-ray is larger than a picture without its black bars.
    auto scale_x = area.width / found->canvas_width;
    auto scale_y = area.height / found->canvas_height;
    if (found->canvas_width != m_video_width || found->canvas_height != m_video_height) {
        scale_y = scale_x;
    }

    // the demuxer may drop the picture while it is being drawn.
    const auto changed = found->pixels != m_shown_picture || m_force_change;
    if (changed) {
        const auto size = static_cast<size_t>(found->width) * found->height * 4;
        if (!ResizePixels(size)) {
            return SphVideoSubtitleResult_None;
        }
        memcpy(m_pixels, found->pixels, size);
        m_shown_picture = found->pixels;
    }

    out = {
        .pixels = m_pixels,
        .width = found->width,
        .height = found->height,
        .x = area.x + found->x * scale_x,
        .y = area.y + (area.height - found->canvas_height * scale_y) / 2.f + found->y * scale_y,
        .draw_width = found->width * scale_x,
        .draw_height = found->height * scale_y,
    };

    return changed ? SphVideoSubtitleResult_Changed : SphVideoSubtitleResult_Unchanged;
}

} // namespace video
