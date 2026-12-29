// the interface between sphaira and its video plugin.
//
// the plugin demuxes and decodes on its own threads. sphaira owns everything
// the user sees and hears: it asks for the audio to play next, the frame to
// show at a given time and the subtitles on top of it.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// bump this with every change to this file, sphaira refuses another version.
#define SPHAIRA_VIDEO_API 4

// always signed 16 bit stereo.
#define SPHAIRA_VIDEO_SAMPLE_RATE 48000

typedef struct SphVideoPlayer SphVideoPlayer;

// where a file is read from. read is called from the plugin's threads, one at a
// time for each file, and returns the number of bytes read or a negative value.
typedef struct SphVideoIo {
    void* user;
    int64_t size;
    int64_t (*read)(void* user, int64_t offset, void* buffer, size_t size);
    void (*close)(void* user);
} SphVideoIo;

typedef struct SphVideoSubtitleFile {
    SphVideoIo io;
    char name[64];
    char language[16];
} SphVideoSubtitleFile;

typedef struct SphVideoFont {
    const void* data;
    size_t size;
} SphVideoFont;

typedef enum SphVideoCodec {
    SphVideoCodec_H264,
    SphVideoCodec_VP8,
    SphVideoCodec_VP9,
    SphVideoCodec_AV1,
} SphVideoCodec;

// always 8 bit 4:2:0, and never interlaced.
typedef struct SphVideoDecoderConfig {
    SphVideoCodec codec;
    int width;
    int height;
    // 0 if unknown.
    double frame_rate;
    // the parameter sets of h264, each after a start code of four bytes.
    const uint8_t* headers;
    size_t headers_size;
} SphVideoDecoderConfig;

typedef enum SphVideoDecoderResult {
    SphVideoDecoderResult_Ok,
    // nothing happened for now, the same can be tried again.
    SphVideoDecoderResult_Busy,
    SphVideoDecoderResult_Error,
} SphVideoDecoderResult;

typedef struct SphVideoPicture {
    // of the data that it was decoded from.
    int64_t time;
    int width;
    int height;
    // no more will come.
    bool is_last;
    void* handle;
} SphVideoPicture;

typedef struct SphVideoDecoder SphVideoDecoder;

// the video engine of a console that ffmpeg has no support for. a decoder is
// used by one thread at a time.
typedef struct SphVideoDecoderApi {
    // null if it cannot decode this.
    SphVideoDecoder* (*open)(const SphVideoDecoderConfig* config);
    // every picture has to be released before these two.
    void (*close)(SphVideoDecoder* decoder);
    void (*flush)(SphVideoDecoder* decoder);

    // gives it the data of one picture and its time in microseconds, which is not
    // negative. waits up to timeout, in milliseconds, for when it can be taken.
    SphVideoDecoderResult (*submit)(SphVideoDecoder* decoder, const void* data, size_t size, int64_t time, bool is_last, int timeout);
    // hands out the next picture, in the order that they are shown in.
    SphVideoDecoderResult (*receive)(SphVideoDecoder* decoder, SphVideoPicture* out, int timeout);
    // copies a picture to nv12 planes, which have an even width and height.
    bool (*copy)(SphVideoDecoder* decoder, const SphVideoPicture* picture, uint8_t* luma, uint8_t* chroma, uint32_t pitch);
    void (*release)(SphVideoDecoder* decoder, SphVideoPicture* picture);
} SphVideoDecoderApi;

typedef struct SphVideoHost {
    void (*log)(const char* message);
    // for subtitles without a font of their own, in order of preference. they
    // have to stay valid for as long as the plugin is loaded.
    const SphVideoFont* fonts;
    size_t font_count;
    // null if ffmpeg can use the console's video engine by itself.
    const SphVideoDecoderApi* decoder;
    // how many cores there are to decode with.
    int core_count;
} SphVideoHost;

typedef enum SphVideoState {
    SphVideoState_Opening,
    SphVideoState_Ready,
    // everything was decoded and handed out.
    SphVideoState_Ended,
    SphVideoState_Error,
} SphVideoState;

typedef enum SphVideoTrackType {
    SphVideoTrackType_Audio,
    SphVideoTrackType_Subtitle,
    SphVideoTrackType_Count,
} SphVideoTrackType;

typedef struct SphVideoTrack {
    char name[64];
    char language[16];
    char codec[24];
    // 0 for subtitles.
    int channels;
} SphVideoTrack;

// valid once the state is Ready.
typedef struct SphVideoInfo {
    char title[128];
    char artist[128];
    char album[128];
    // in seconds, 0 if unknown.
    double duration;
    double frame_rate;
    int width;
    int height;
    char codec[24];
    // the name of the container, such as "matroska".
    char format[32];
    // of the whole file, in bits per second, 0 if unknown.
    int64_t bitrate;
    // a single picture, such as the cover of a song.
    bool is_still;
    bool has_video;
    bool has_audio;
} SphVideoInfo;

typedef struct SphVideoChapter {
    // in seconds.
    double start;
    char title[64];
} SphVideoChapter;

typedef struct SphVideoStatus {
    SphVideoState state;
    // an AVERROR when the state is Error.
    int error;
    // demuxed up to here, in seconds.
    double buffered;
    // nothing is ready to play and more has to be read first.
    bool is_buffering;
    // no more audio will come, the rest of the video is silent.
    bool is_audio_finished;
    // decoded by the gpu's video engine.
    bool is_hardware;
} SphVideoStatus;

typedef enum SphVideoFormat {
    // 8 bit luma plane and an interleaved chroma plane.
    SphVideoFormat_NV12,
    // the same with 10 bits, in the upper bits of 16.
    SphVideoFormat_P010,
} SphVideoFormat;

typedef enum SphVideoMatrix {
    SphVideoMatrix_BT601,
    SphVideoMatrix_BT709,
    SphVideoMatrix_BT2020,
} SphVideoMatrix;

typedef enum SphVideoTransfer {
    SphVideoTransfer_SDR,
    SphVideoTransfer_PQ,
    SphVideoTransfer_HLG,
} SphVideoTransfer;

typedef struct SphVideoFrame {
    double pts;
    double duration;

    // page aligned memory that holds both planes, which the gpu can map.
    void* memory;
    uint32_t memory_size;
    // frames with the same generation share their layout and reuse the same
    // few memory blocks.
    uint32_t generation;
    uint32_t offset[2];
    uint32_t pitch[2];
    // false for the tiled layout of the video engine.
    bool is_linear;

    SphVideoFormat format;
    SphVideoMatrix matrix;
    SphVideoTransfer transfer;
    bool is_full_range;

    // the picture within the planes, in luma pixels.
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    // of the whole luma plane.
    uint32_t plane_height;
    // width / height of a pixel.
    float pixel_aspect;
    // clockwise, 0, 90, 180 or 270.
    int rotation;

    void* handle;
} SphVideoFrame;

typedef struct SphVideoSubtitle {
    // premultiplied rgba, valid until the next call.
    const uint8_t* pixels;
    int width;
    int height;
    // where to draw it, in pixels of the screen.
    float x;
    float y;
    float draw_width;
    float draw_height;
} SphVideoSubtitle;

// rgba, not premultiplied.
typedef struct SphVideoImage {
    uint8_t* pixels;
    int width;
    int height;
} SphVideoImage;

typedef enum SphVideoSubtitleResult {
    SphVideoSubtitleResult_None,
    SphVideoSubtitleResult_Unchanged,
    SphVideoSubtitleResult_Changed,
} SphVideoSubtitleResult;

typedef struct SphVideoSubtitleArea {
    int screen_width;
    int screen_height;
    // the picture on the screen.
    float x;
    float y;
    float width;
    float height;
    float scale;
} SphVideoSubtitleArea;

typedef struct SphVideoPlugin {
    // takes over the files. opening carries on in the background, see
    // get_status. subtitles are the files next to the video.
    SphVideoPlayer* (*open)(const SphVideoIo* io, const SphVideoSubtitleFile* subtitles, size_t subtitle_count);
    // every frame and memory reference has to be released first.
    void (*close)(SphVideoPlayer* player);
    // makes pending reads return as soon as they can, close follows.
    void (*cancel)(SphVideoPlayer* player);

    void (*get_status)(SphVideoPlayer* player, SphVideoStatus* out);
    void (*get_info)(SphVideoPlayer* player, SphVideoInfo* out);

    int (*get_track_count)(SphVideoPlayer* player, SphVideoTrackType type);
    bool (*get_track)(SphVideoPlayer* player, SphVideoTrackType type, int index, SphVideoTrack* out);
    // -1 if there is none.
    int (*get_current_track)(SphVideoPlayer* player, SphVideoTrackType type);
    // index -1 turns subtitles off. true if the change makes playback start over
    // from position, the same as a seek does.
    bool (*select_track)(SphVideoPlayer* player, SphVideoTrackType type, int index, double position);

    // valid once the state is Ready, in the order that they play in.
    int (*get_chapter_count)(SphVideoPlayer* player);
    bool (*get_chapter)(SphVideoPlayer* player, int index, SphVideoChapter* out);

    void (*seek)(SphVideoPlayer* player, double position);
    void (*set_speed)(SphVideoPlayer* player, double speed, double position);

    // returns the number of samples written, 0 if none are ready. pts is the
    // time of the first one, and each of them lasts speed / sample rate.
    size_t (*read_audio)(SphVideoPlayer* player, int16_t* out, size_t samples, double* pts);

    // the frame to show at position, false if the last one is still current.
    bool (*get_frame)(SphVideoPlayer* player, double position, SphVideoFrame* out);
    void (*release_frame)(SphVideoPlayer* player, SphVideoFrame* frame);
    // keeps the memory of a frame allocated after the frame was released.
    void* (*ref_memory)(const SphVideoFrame* frame);
    void (*unref_memory)(void* ref);

    SphVideoSubtitleResult (*get_subtitle)(SphVideoPlayer* player, double position, const SphVideoSubtitleArea* area, SphVideoSubtitle* out);

    // a picture of a video, or the cover of a song, that fits into max_width
    // by max_height. takes over io, and can be called from any thread.
    bool (*get_thumbnail)(const SphVideoIo* io, int max_width, int max_height, SphVideoImage* out);
    void (*free_image)(SphVideoImage* image);
} SphVideoPlugin;

typedef const SphVideoPlugin* (*SphVideoPluginMain)(const SphVideoHost* host);

#ifdef __cplusplus
}
#endif
