#pragma once

#include "common.hpp"
#include "engine.hpp"
#include "subtitles.hpp"
#include "tempo.hpp"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <math.h>

// packets go from the demuxer thread to a thread for the video and one for the
// audio, which keep a few frames and half a second of samples ready.
//
// one mutex guards everything that the threads share. every seek starts a new
// serial, whatever belongs to an older one is thrown away.
struct SphVideoPlayer {
private:
    // read without the mutex by ffmpeg's interrupt callback.
    volatile int m_abort{};

public:
    explicit SphVideoPlayer(const SphVideoIo& io);
    ~SphVideoPlayer();

    auto Start() -> bool;
    void Cancel();

    void GetStatus(SphVideoStatus& out);
    void GetInfo(SphVideoInfo& out);

    auto GetTrackCount(SphVideoTrackType type) -> int;
    auto GetTrack(SphVideoTrackType type, int index, SphVideoTrack& out) -> bool;
    auto GetCurrentTrack(SphVideoTrackType type) -> int;
    auto SelectTrack(SphVideoTrackType type, int index, double position) -> bool;

    auto GetChapterCount() -> int;
    auto GetChapter(int index, SphVideoChapter& out) -> bool;

    void Seek(double position);
    void SetSpeed(double speed, double position);

    auto ReadAudio(int16_t* out, size_t samples, double* pts) -> size_t;
    auto GetFrame(double position, SphVideoFrame& out) -> bool;
    static void ReleaseFrame(SphVideoFrame& frame);
    static auto RefMemory(const SphVideoFrame& frame) -> void*;
    static void UnrefMemory(void* ref);

    video::Subtitles m_subtitles;

private:
    struct Packet {
        // null once there are no more.
        AVPacket* packet;
        int stream;
        int serial;
    };

    struct Queue {
        video::Array<Packet> packets{};
        int64_t bytes{};
        double duration{};
        // the decoder has nothing left to give.
        bool is_done{};
    };

    static void* DemuxEntry(void* user);
    static void* VideoEntry(void* user);
    static void* AudioEntry(void* user);

    // demuxer.
    void DemuxMain();
    auto Open() -> int;
    void SetError(int error);
    auto IsFull() -> bool;
    void Push(Queue& queue, AVPacket* packet, int stream, int serial);
    void PushStill(int serial);
    void StartSeek(double position);
    // both are what the demuxer does about it.
    void SeekTo(double position);
    void SeekToKeyFrame(double position, int audio, int serial);
    void Clear(Queue& queue);

    // waits for a packet, false if the player is closing.
    auto Pop(video::Lock& lock, Queue& queue, Packet& out) -> bool;

    // video.
    void VideoMain();
    auto OpenVideo(int stream) -> bool;
    auto GetVideoPosition() const -> double;
    void RestartVideo(int serial);
    void UseSoftware(int serial);
    void DecodeVideo(const Packet& packet);
    auto DecodeEngine(const Packet& packet) -> bool;
    void FinishVideo(int serial);
    auto OutputVideo(AVFrame* frame, int serial) -> bool;
    auto MakeSurface(int width, int height, bool is_10bit, SphVideoFrame& out) -> bool;
    auto MakeHardwareFrame(AVFrame* frame, SphVideoFrame& out) -> bool;
    auto MakeEngineFrame(const AVFrame* frame, SphVideoFrame& out) -> bool;
    auto MakeSoftwareFrame(AVFrame* frame, SphVideoFrame& out) -> bool;
    auto PushFrame(const SphVideoFrame& frame, int serial) -> bool;
    static auto GetFormat(AVCodecContext* codec, const AVPixelFormat* formats) -> AVPixelFormat;

    // audio.
    void AudioMain();
    auto OpenAudio(int stream) -> bool;
    void DecodeAudio(const Packet& packet);
    void OutputAudio(const AVFrame* frame, int serial);
    void PushSamples(const int16_t* samples, int count, int serial);

private:
    video::Mutex m_mutex{};
    video::Cond m_cond{};
    pthread_t m_demux_thread{};
    pthread_t m_video_thread{};
    pthread_t m_audio_thread{};
    bool m_has_demux_thread{};
    bool m_has_video_thread{};
    bool m_has_audio_thread{};

    // set by the demuxer before the state is ready, constant after that.
    SphVideoIo m_io;
    AVFormatContext* m_format{};
    // the streams that were there when it was opened, see Open().
    video::Array<AVStream*> m_streams{};
    video::Array<int> m_audio_streams{};
    int m_video_stream{-1};
    double m_start_time{};
    SphVideoInfo m_info{};

    // shared.
    SphVideoState m_state{SphVideoState_Opening};
    int m_error{};
    int m_serial{};
    bool m_seek_pending{};
    double m_seek_position{};
    bool m_is_eof{};
    // the queue is full without any audio in it, see GetStatus().
    bool m_is_audio_starved{};
    double m_buffered{};
    int m_audio_track{-1};
    int m_subtitle_track{-1};
    double m_speed{1.0};
    Queue m_video_queue{};
    Queue m_audio_queue{};
    video::Array<SphVideoFrame> m_frames{};
    // the first frame after a seek is shown no matter its time.
    bool m_show_first{true};
    bool m_is_hardware{};
    // how far behind the last frame was when it was shown.
    double m_lag{};
    video::Array<int16_t> m_samples{};
    double m_samples_pts{};

    // video thread, one of these two is open.
    AVCodecContext* m_video{};
    video::Engine m_engine{};
    // the engine is opened again for every seek if not.
    bool m_can_flush{true};
    // it failed because it took too long, not with an error.
    bool m_engine_is_silent{};
    double m_engine_failed_at{-INFINITY};
    AVBufferRef* m_device{};
    bool m_allow_hardware{true};
    bool m_lost_hardware{};
    int m_video_errors{};
    int m_video_serial{-1};
    double m_video_target{};
    double m_last_video_pts{};
    // the last frame before the seek target, for when it is past the end.
    AVFrame* m_skipped{};
    SwsContext* m_scaler{};
    AVBufferPool* m_surfaces{};
    int m_surface_size{};
    const void* m_generation_key{};
    uint64_t m_generation_shape{};
    uint32_t m_generation{};

    // audio thread.
    AVCodecContext* m_audio{};
    int m_audio_stream{-1};
    SwrContext* m_resampler{};
    AVChannelLayout m_resampler_layout{};
    int m_resampler_format{-1};
    int m_resampler_rate{};
    video::Tempo m_tempo{};
    double m_tempo_speed{1.0};
    int m_audio_serial{-1};
    double m_audio_target{};
    // the time of the next sample that goes into the tempo, and out of it.
    double m_audio_in{};
    double m_audio_out{};
    bool m_audio_started{};
};
