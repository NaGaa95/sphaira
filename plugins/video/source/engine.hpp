#pragma once

#include "common.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
}

namespace video {

// decodes with SphVideoHost::decoder, and is used much like a decoder of ffmpeg.
//
// the frames that it returns only refer to a picture of the decoder, which does
// not have many of them. Copy() gets the pixels, and the picture is given back
// once the frame is unreferenced, which has to be before Close() and Flush().
struct Engine {
    Engine() = default;
    ~Engine() { Close(); }
    Engine(const Engine&) = delete;
    void operator=(const Engine&) = delete;

    // false if it cannot decode the stream.
    auto Open(AVFormatContext* format, AVStream* stream) -> bool;
    void Close();
    // forgets about everything that was queued.
    void Flush();

    auto IsOpen() const -> bool { return m_decoder; }
    // it was given the end of the stream, nothing can follow without Close().
    auto IsFinished() const -> bool { return m_is_finished; }
    // it decoded something since Open(), and since Flush() if there was one.
    auto HasWorked() const -> bool { return m_has_worked; }
    auto HasPicture() const -> bool { return m_has_picture; }

    // null for the end of the stream. 0 or an AVERROR, for a damaged packet too.
    // what comes before the first key frame is left out, it cannot be decoded.
    auto Queue(const AVPacket* packet) -> int;
    // gives the decoder what comes next in the queue. EAGAIN if it cannot take
    // more for now, and EOF once there is nothing left to give.
    auto Submit(int timeout) -> int;
    // EAGAIN if there is no picture for now, and EOF after the last one. it is
    // ETIMEDOUT if there should have been one a long time ago.
    auto Receive(AVFrame* out, int timeout) -> int;

    static auto IsFrame(const AVFrame* frame) -> bool;
    static auto Copy(const AVFrame* frame, uint8_t* luma, uint8_t* chroma, int pitch) -> bool;

private:
    // what the picture of a time was decoded from.
    struct Sent {
        int64_t time;
        int64_t pts;
        int64_t duration;
        bool is_shown;
    };

    void Clear();
    // false if nothing with about this time was given to it.
    auto TakeSent(int64_t time, Sent& out) -> bool;
    // there are more pictures to come of what it was given.
    auto IsAnyMissing() -> bool;

private:
    SphVideoDecoder* m_decoder{};
    AVBSFContext* m_filter{};
    const AVCodecParameters* m_parameters{};
    AVRational m_time_base{};
    // goes into every time, so that none is negative.
    int64_t m_time_offset{};

    Array<AVPacket*> m_queue{};
    Array<Sent> m_sent{};
    // how many were given to it since the last picture of one of them.
    int m_sent_count{};
    // how many were left out, since there was no key frame yet.
    int m_skip_count{};
    bool m_has_key{};
    // everything of the stream is in the queue.
    bool m_is_complete{};
    bool m_is_finished{};
    bool m_has_last{};
    bool m_has_worked{};
    bool m_has_picture{};
};

} // namespace video
