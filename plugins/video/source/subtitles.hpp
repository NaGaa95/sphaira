#pragma once

#include "common.hpp"

extern "C" {
#include <ass/ass.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace video {

// opens a format context that reads from io, null if it failed.
auto OpenInput(const SphVideoIo& io, const AVIOInterruptCB& interrupt, int* error) -> AVFormatContext*;
void CloseInput(AVFormatContext*& format);
void FillTrack(const AVStream* stream, SphVideoTrack& out);
// clockwise, 0, 90, 180 or 270.
auto GetRotation(const AVStream* stream) -> int;

auto GetThumbnail(const SphVideoIo& io, int max_width, int max_height, SphVideoImage& out) -> bool;

// the subtitles of the video and of the files next to it. text is drawn with
// libass, dvd and blu-ray subtitles are pictures already.
class Subtitles {
public:
    explicit Subtitles(const AVIOInterruptCB& interrupt);
    ~Subtitles();

    // these are called before playback starts.
    void AddStream(const AVStream* stream, double start_time);
    void AddFont(const AVStream* stream);
    void SetVideoSize(int width, int height);

    void AddFile(const SphVideoIo& io, const char* name, const char* language);

    auto GetCount() -> int;
    auto GetTrack(int index, SphVideoTrack& out) -> bool;
    // a part of the video and not a file next to it.
    auto IsStream(int index) -> bool;
    // should be shown without being asked for.
    auto IsDefault(int index) -> bool;

    // nothing is shown until the next call to Select().
    void Hide();
    // from the demuxer thread. loads the whole file, if the track is one.
    void Select(int index);
    // the stream that packets are needed from, -1 if none.
    auto GetStreamIndex() const -> int { return m_stream_index; }
    void Decode(const AVPacket* packet);
    void Flush();

    auto Render(double position, const SphVideoSubtitleArea& area, SphVideoSubtitle& out) -> SphVideoSubtitleResult;

private:
    struct Track {
        SphVideoTrack info;
        const AVStream* stream;
        double start_time;
        // only set if the track is a file.
        SphVideoIo io;
    };

    struct Picture {
        double start;
        double end;
        uint8_t* pixels;
        int x, y, width, height;
        int canvas_width, canvas_height;
    };

    struct Font {
        FT_Face face;
        const SphVideoFont* data;
        bool is_added;
    };

    auto OpenDecoder(const AVStream* stream) -> bool;
    void CloseDecoder();
    void LoadFile(const Track& track);
    void DecodePacket(const AVPacket* packet, double start_time);
    void AddPicture(const AVSubtitle& subtitle, double start, double end);
    void ClearPictures();
    void InitText();
    // the font that has the characters of the text.
    auto FindFont(const char* text) const -> int;
    auto AddFont(int index) -> const char*;
    void SetDefaultFont(int index);
    void AddText(const char* text, double start, double duration);

    auto ResizePixels(size_t size) -> bool;
    auto RenderText(double position, const SphVideoSubtitleArea& area, SphVideoSubtitle& out) -> SphVideoSubtitleResult;
    auto RenderPicture(double position, const SphVideoSubtitleArea& area, SphVideoSubtitle& out) -> SphVideoSubtitleResult;

private:
    Mutex m_mutex{};
    AVIOInterruptCB m_interrupt;
    Array<Track> m_tracks{};
    int m_selected{-1};
    int m_stream_index{-1};
    double m_start_time{};
    int m_video_width{};
    int m_video_height{};

    AVCodecContext* m_codec{};
    bool m_is_plain_text{};

    // text.
    ASS_Library* m_library{};
    ASS_Renderer* m_renderer{};
    ASS_Track* m_text{};
    FT_Library m_freetype{};
    Array<Font> m_fonts{};
    int m_font{-1};
    size_t m_font_bytes{};
    SphVideoSubtitleArea m_area{};
    uint8_t* m_pixels{};
    size_t m_pixels_size{};
    SphVideoSubtitle m_last{};

    // pictures.
    Array<Picture> m_pictures{};
    uint8_t* m_shown_picture{};

    bool m_is_shown{};
    bool m_is_hidden{};
    bool m_force_change{};
};

} // namespace video
