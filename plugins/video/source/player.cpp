// the interface, the demuxer and the audio. see player_video.cpp for the video.
#include "player.hpp"

extern "C" {
#include <libavutil/avstring.h>
}

#include <math.h>
#include <string.h>

using namespace video;

namespace {

constexpr int MAX_QUEUE_BYTES = 32 * 1024 * 1024;
constexpr double MAX_QUEUE_SECONDS = 8.0;
constexpr int MAX_SAMPLES = SPHAIRA_VIDEO_SAMPLE_RATE / 2;
// timestamps further apart than this are broken, not a gap.
constexpr double MAX_AUDIO_GAP = 60.0;
constexpr double AUDIO_TOLERANCE = 0.1;
// a stream made for tv does not say where its key frames are. they are looked for
// this long before where it seeks to, one after the other.
constexpr double KEY_FRAME_MARGINS[]{2.0, 12.0, 40.0};
// more than there is in the longest of them, for files with broken times.
constexpr int64_t MAX_KEY_FRAME_BYTES = 256 * 1024 * 1024;
// the sound can be a bit ahead of its picture in the file.
constexpr double AUDIO_MARGIN = 0.5;

void CopyTag(const AVDictionary* tags, const char* name, char* out, size_t size) {
    if (const auto tag = av_dict_get(tags, name, nullptr, 0)) {
        av_strlcpy(out, tag->value, size);
    }
}

auto GetInterrupt(volatile int* abort) -> AVIOInterruptCB {
    return {[](void* user) { return *static_cast<volatile int*>(user); }, const_cast<int*>(abort)};
}

} // namespace

SphVideoPlayer::SphVideoPlayer(const SphVideoIo& io) : m_subtitles{GetInterrupt(&m_abort)}, m_io{io} {}

SphVideoPlayer::~SphVideoPlayer() {
    Cancel();

    // the demuxer starts the other two.
    if (m_has_demux_thread) {
        pthread_join(m_demux_thread, nullptr);
    } else if (m_io.close) {
        m_io.close(m_io.user);
    }
    if (m_has_video_thread) {
        pthread_join(m_video_thread, nullptr);
    }
    if (m_has_audio_thread) {
        pthread_join(m_audio_thread, nullptr);
    }

    Clear(m_video_queue);
    Clear(m_audio_queue);
    for (auto& e : m_frames) {
        ReleaseFrame(e);
    }

    av_frame_free(&m_skipped);
    avcodec_free_context(&m_video);
    m_engine.Close();
    avcodec_free_context(&m_audio);
    sws_freeContext(m_scaler);
    swr_free(&m_resampler);
    av_channel_layout_uninit(&m_resampler_layout);
    av_buffer_pool_uninit(&m_surfaces);
    av_buffer_unref(&m_device);
    CloseInput(m_format);
}

auto SphVideoPlayer::Start() -> bool {
    m_has_demux_thread = !pthread_create(&m_demux_thread, nullptr, DemuxEntry, this);
    return m_has_demux_thread;
}

void SphVideoPlayer::Cancel() {
    Lock lock{m_mutex};
    m_abort = 1;
    m_cond.Wake();
}

void* SphVideoPlayer::DemuxEntry(void* user) {
    static_cast<SphVideoPlayer*>(user)->DemuxMain();
    return nullptr;
}

void* SphVideoPlayer::VideoEntry(void* user) {
    static_cast<SphVideoPlayer*>(user)->VideoMain();
    return nullptr;
}

void* SphVideoPlayer::AudioEntry(void* user) {
    static_cast<SphVideoPlayer*>(user)->AudioMain();
    return nullptr;
}

// --- the interface --- //

void SphVideoPlayer::GetStatus(SphVideoStatus& out) {
    Lock lock{m_mutex};
    out = {};
    out.state = m_state;
    out.error = m_error;
    out.buffered = m_buffered;
    out.is_hardware = m_is_hardware;
    if (m_state != SphVideoState_Ready) {
        return;
    }

    const auto has_audio = m_audio_track >= 0;
    const auto has_video = m_video_stream >= 0;

    // audio that ends well before the video does: its end is only read once some
    // of the video that fills the queue was played, which waits for the audio.
    if (m_audio_queue.packets.count || m_samples.count) {
        m_is_audio_starved = false;
    } else if (IsFull()) {
        m_is_audio_starved = true;
    }

    out.is_audio_finished = !has_audio || ((m_audio_queue.is_done || m_is_audio_starved) && !m_samples.count);
    const auto is_video_finished = !has_video || (m_video_queue.is_done && !m_frames.count);

    if (out.is_audio_finished && is_video_finished) {
        out.state = SphVideoState_Ended;
    } else {
        const auto needs_video = has_video && !m_video_queue.is_done && !m_frames.count;
        const auto needs_audio = !out.is_audio_finished && !m_samples.count;
        out.is_buffering = needs_video || needs_audio;
    }
}

void SphVideoPlayer::GetInfo(SphVideoInfo& out) {
    Lock lock{m_mutex};
    out = {};
    if (m_state == SphVideoState_Ready) {
        out = m_info;
    }
}

auto SphVideoPlayer::GetTrackCount(SphVideoTrackType type) -> int {
    if (type == SphVideoTrackType_Subtitle) {
        return m_subtitles.GetCount();
    }
    Lock lock{m_mutex};
    return m_state == SphVideoState_Ready ? m_audio_streams.count : 0;
}

auto SphVideoPlayer::GetTrack(SphVideoTrackType type, int index, SphVideoTrack& out) -> bool {
    if (type == SphVideoTrackType_Subtitle) {
        return m_subtitles.GetTrack(index, out);
    }
    Lock lock{m_mutex};
    if (m_state != SphVideoState_Ready || index < 0 || index >= m_audio_streams.count) {
        return false;
    }
    FillTrack(m_streams[m_audio_streams[index]], out);
    return true;
}

auto SphVideoPlayer::GetCurrentTrack(SphVideoTrackType type) -> int {
    Lock lock{m_mutex};
    return type == SphVideoTrackType_Subtitle ? m_subtitle_track : m_audio_track;
}

auto SphVideoPlayer::SelectTrack(SphVideoTrackType type, int index, double position) -> bool {
    const auto is_stream = type == SphVideoTrackType_Audio || m_subtitles.IsStream(index);

    Lock lock{m_mutex};
    if (m_state != SphVideoState_Ready) {
        return false;
    }

    if (type == SphVideoTrackType_Audio) {
        if (index < 0 || index >= m_audio_streams.count || index == m_audio_track) {
            return false;
        }
        m_audio_track = index;
    } else if (index == m_subtitle_track) {
        return false;
    } else {
        m_subtitles.Hide();
        m_subtitle_track = index;
    }

    // what was read ahead does not have the packets of the new track.
    if (is_stream) {
        StartSeek(position);
    }
    m_cond.Wake();
    return is_stream;
}

auto SphVideoPlayer::GetChapterCount() -> int {
    Lock lock{m_mutex};
    return m_state == SphVideoState_Ready ? static_cast<int>(m_format->nb_chapters) : 0;
}

auto SphVideoPlayer::GetChapter(int index, SphVideoChapter& out) -> bool {
    Lock lock{m_mutex};
    if (m_state != SphVideoState_Ready || index < 0 || index >= static_cast<int>(m_format->nb_chapters)) {
        return false;
    }

    const auto chapter = m_format->chapters[index];
    out = {};
    out.start = chapter->start * av_q2d(chapter->time_base) - m_start_time;
    CopyTag(chapter->metadata, "title", out.title, sizeof(out.title));
    return true;
}

void SphVideoPlayer::Seek(double position) {
    Lock lock{m_mutex};
    if (m_state == SphVideoState_Ready) {
        StartSeek(position);
    }
}

void SphVideoPlayer::SetSpeed(double speed, double position) {
    Lock lock{m_mutex};
    if (speed != m_speed) {
        m_speed = speed;
        if (m_state == SphVideoState_Ready) {
            StartSeek(position);
        }
    }
}

auto SphVideoPlayer::ReadAudio(int16_t* out, size_t samples, double* pts) -> size_t {
    Lock lock{m_mutex};
    const auto count = Min(static_cast<int>(samples), m_samples.count / 2);
    if (!count) {
        return 0;
    }

    *pts = m_samples_pts;
    memcpy(out, m_samples.data, count * 2 * sizeof(int16_t));
    m_samples.RemoveFirst(count * 2);
    m_samples_pts += count * m_speed / SPHAIRA_VIDEO_SAMPLE_RATE;
    m_cond.Wake();
    return count;
}

auto SphVideoPlayer::GetFrame(double position, SphVideoFrame& out) -> bool {
    Lock lock{m_mutex};
    if (!m_frames.count) {
        return false;
    }

    if (!m_show_first) {
        // skip those that another one follows in time.
        while (m_frames.count > 1 && m_frames[1].pts <= position) {
            ReleaseFrame(m_frames[0]);
            m_frames.RemoveFirst(1);
            m_cond.Wake();
        }
        if (m_frames[0].pts > position) {
            return false;
        }
        m_lag = position - m_frames[0].pts;
    }

    out = m_frames[0];
    m_frames.RemoveFirst(1);
    m_show_first = false;
    m_cond.Wake();
    return true;
}

// --- demuxer --- //

auto SphVideoPlayer::Open() -> int {
    int error{};
    const auto io = m_io;
    m_io.close = nullptr;
    m_format = OpenInput(io, GetInterrupt(&m_abort), &error);
    if (!m_format) {
        return error;
    }

    m_start_time = m_format->start_time == AV_NOPTS_VALUE ? 0.0 : m_format->start_time / static_cast<double>(AV_TIME_BASE);

    // the streams as they are now: the demuxer can add some while it reads (an
    // mpeg-ts file), which moves its array under the other threads.
    for (unsigned i = 0; i < m_format->nb_streams; i++) {
        if (!m_streams.Add(m_format->streams[i])) {
            return AVERROR(ENOMEM);
        }
    }

    const auto is_supported = [](const AVStream* stream) {
        return avcodec_find_decoder(stream->codecpar->codec_id) != nullptr;
    };

    auto audio = av_find_best_stream(m_format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    auto video = av_find_best_stream(m_format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (audio >= 0 && !is_supported(m_format->streams[audio])) {
        audio = -1;
    }
    if (video >= 0 && !is_supported(m_format->streams[video])) {
        video = -1;
    }

    int unsupported{};
    int audio_track = -1;
    for (unsigned i = 0; i < m_format->nb_streams; i++) {
        const auto index = static_cast<int>(i);
        const auto stream = m_format->streams[i];
        const auto type = stream->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_AUDIO && is_supported(stream)) {
            if (audio < 0) {
                audio = index;
            }
            if (index == audio) {
                audio_track = m_audio_streams.count;
            }
            m_audio_streams.Add(index);
        } else if (type == AVMEDIA_TYPE_VIDEO && is_supported(stream)) {
            // a cover is only used if there is nothing else.
            const auto is_cover = [](const AVStream* s) { return (s->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0; };
            if (video < 0 || (is_cover(m_format->streams[video]) && !is_cover(stream))) {
                video = index;
            }
        } else if (type == AVMEDIA_TYPE_SUBTITLE) {
            m_subtitles.AddStream(stream, m_start_time);
        } else if (type == AVMEDIA_TYPE_ATTACHMENT) {
            m_subtitles.AddFont(stream);
        } else if (type == AVMEDIA_TYPE_AUDIO || type == AVMEDIA_TYPE_VIDEO) {
            unsupported++;
        }
    }

    if (video < 0 && audio < 0) {
        return unsupported ? AVERROR_DECODER_NOT_FOUND : AVERROR_STREAM_NOT_FOUND;
    }

    auto& info = m_info;
    info.duration = m_format->duration > 0 ? m_format->duration / static_cast<double>(AV_TIME_BASE) : 0.0;
    info.has_audio = audio >= 0;
    info.has_video = video >= 0;
    CopyTag(m_format->metadata, "title", info.title, sizeof(info.title));
    CopyTag(m_format->metadata, "artist", info.artist, sizeof(info.artist));
    CopyTag(m_format->metadata, "album", info.album, sizeof(info.album));
    av_strlcpy(info.format, m_format->iformat->name, sizeof(info.format));
    info.bitrate = m_format->bit_rate > 0 ? m_format->bit_rate : 0;

    if (video >= 0) {
        const auto stream = m_format->streams[video];
        const auto rate = av_guess_frame_rate(m_format, stream, nullptr);
        info.frame_rate = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0.0;
        info.width = stream->codecpar->width;
        info.height = stream->codecpar->height;
        info.is_still = (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
        av_strlcpy(info.codec, avcodec_get_name(stream->codecpar->codec_id), sizeof(info.codec));
        m_subtitles.SetVideoSize(info.width, info.height);
    } else {
        av_strlcpy(info.codec, avcodec_get_name(m_format->streams[audio]->codecpar->codec_id), sizeof(info.codec));
    }

    // a file next to the video was put there to be used, the ones inside of it
    // only if the video says so.
    int subtitle_track = -1;
    for (int i = 0; i < m_subtitles.GetCount() && subtitle_track < 0; i++) {
        if (m_subtitles.IsDefault(i)) {
            subtitle_track = i;
        }
    }

    Lock lock{m_mutex};
    m_video_stream = video;
    m_audio_track = audio_track;
    m_subtitle_track = subtitle_track;
    return 0;
}

void SphVideoPlayer::SetError(int error) {
    LOG_ERROR("failed to open: %d\n", error);
    Lock lock{m_mutex};
    m_state = SphVideoState_Error;
    m_error = error;
}

void SphVideoPlayer::Clear(Queue& queue) {
    for (auto& e : queue.packets) {
        av_packet_free(&e.packet);
    }
    queue.packets.count = 0;
    queue.bytes = 0;
    queue.duration = 0;
    queue.is_done = false;
}

void SphVideoPlayer::StartSeek(double position) {
    m_serial++;
    m_seek_pending = true;
    m_seek_position = position;
    m_is_eof = false;
    m_is_audio_starved = false;
    m_buffered = position;
    m_show_first = true;
    m_lag = 0;

    Clear(m_video_queue);
    Clear(m_audio_queue);
    for (auto& e : m_frames) {
        ReleaseFrame(e);
    }
    m_frames.count = 0;
    m_samples.count = 0;
    m_cond.Wake();
}

void SphVideoPlayer::SeekTo(double position) {
    const auto target = static_cast<int64_t>((Max(position, 0.0) + m_start_time) * AV_TIME_BASE);
    auto rc = avformat_seek_file(m_format, -1, INT64_MIN, target, target, 0);
    if (rc < 0) {
        rc = av_seek_frame(m_format, -1, target, AVSEEK_FLAG_BACKWARD);
    }
    if (rc < 0) {
        LOG_ERROR("failed to seek: %d\n", rc);
    }
    m_subtitles.Flush();
}

// reads up to the position, and queues what comes after the last key frame in
// there. nothing can be decoded from anywhere else.
void SphVideoPlayer::SeekToKeyFrame(double position, int audio, int serial) {
    Array<AVPacket*> video_packets;
    Array<AVPacket*> audio_packets;
    const auto clear = [](Array<AVPacket*>& packets) {
        for (auto& e : packets) {
            av_packet_free(&e);
        }
        packets.count = 0;
    };

    for (const auto margin : KEY_FRAME_MARGINS) {
        SeekTo(position - margin);

        bool is_found{};
        // since the last key frame, and all of it.
        int64_t bytes{}, total{};
        for (bool is_done{}; !is_done;) {
            auto packet = av_packet_alloc();
            const auto rc = packet ? av_read_frame(m_format, packet) : AVERROR(ENOMEM);
            {
                Lock lock{m_mutex};
                is_done = m_abort || serial != m_serial;
            }
            if (rc < 0 || is_done) {
                av_packet_free(&packet);
                is_done |= rc != AVERROR(EAGAIN);
                continue;
            }

            const auto stream = packet->stream_index;
            const auto timestamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
            const auto time = timestamp != AV_NOPTS_VALUE
                ? timestamp * av_q2d(m_format->streams[stream]->time_base) - m_start_time : -INFINITY;

            Array<AVPacket*>* packets{};
            if (stream == m_video_stream) {
                is_done = time > position;
                if (!is_done && (packet->flags & AV_PKT_FLAG_KEY)) {
                    is_found = true;
                    clear(video_packets);
                    bytes = 0;
                }
                packets = is_found ? &video_packets : nullptr;
                // if there was one then the rest is read once there is room for it.
                bytes += packet->size;
                total += packet->size;
                is_done |= bytes >= MAX_QUEUE_BYTES || total >= MAX_KEY_FRAME_BYTES;
            } else if (stream == audio) {
                packets = time >= position - AUDIO_MARGIN ? &audio_packets : nullptr;
            } else {
                m_subtitles.Decode(packet);
            }
            if (!packets || !packets->Add(packet)) {
                av_packet_free(&packet);
            }
        }

        if (is_found) {
            // these check if there was another seek in the meantime.
            for (auto e : video_packets) {
                Push(m_video_queue, e, m_video_stream, serial);
            }
            for (auto e : audio_packets) {
                Push(m_audio_queue, e, audio, serial);
            }
            return;
        }

        clear(audio_packets);
        Lock lock{m_mutex};
        if (m_abort || serial != m_serial) {
            return;
        }
        if (position <= margin) {
            break;
        }
    }

    // there is none, or it is not known which ones they are.
    SeekTo(position - KEY_FRAME_MARGINS[0]);
}

auto SphVideoPlayer::IsFull() -> bool {
    if (m_video_queue.bytes + m_audio_queue.bytes >= MAX_QUEUE_BYTES) {
        return true;
    }

    const auto is_full = [](const Queue& queue) {
        return queue.packets.count >= 32 && queue.duration >= MAX_QUEUE_SECONDS;
    };
    const auto needs_video = m_video_stream >= 0 && !m_info.is_still;
    const auto needs_audio = m_audio_track >= 0;
    return (!needs_video || is_full(m_video_queue)) && (!needs_audio || is_full(m_audio_queue));
}

void SphVideoPlayer::Push(Queue& queue, AVPacket* packet, int stream, int serial) {
    const auto base = av_q2d(m_streams[stream]->time_base);

    Lock lock{m_mutex};
    if (serial != m_serial || !queue.packets.Add({packet, stream, serial})) {
        av_packet_free(&packet);
        return;
    }

    if (packet) {
        queue.bytes += packet->size;
        queue.duration += packet->duration * base;
        if (packet->pts != AV_NOPTS_VALUE) {
            m_buffered = Max(m_buffered, packet->pts * base - m_start_time);
        }
    }
    m_cond.Wake();
}

// the cover is not among the packets, and one is all that there is.
void SphVideoPlayer::PushStill(int serial) {
    if (m_info.is_still) {
        if (auto packet = av_packet_clone(&m_format->streams[m_video_stream]->attached_pic)) {
            Push(m_video_queue, packet, m_video_stream, serial);
        }
        Push(m_video_queue, nullptr, m_video_stream, serial);
    }
}

void SphVideoPlayer::DemuxMain() {
    if (const auto error = Open(); error < 0) {
        SetError(error);
        return;
    }

    {
        Lock lock{m_mutex};
        if (m_video_stream >= 0) {
            m_has_video_thread = !pthread_create(&m_video_thread, nullptr, VideoEntry, this);
        }
        if (m_audio_track >= 0) {
            m_has_audio_thread = !pthread_create(&m_audio_thread, nullptr, AudioEntry, this);
        }
        if ((m_video_stream >= 0 && !m_has_video_thread) || (m_audio_track >= 0 && !m_has_audio_thread)) {
            m_state = SphVideoState_Error;
            m_error = AVERROR(ENOMEM);
            return;
        }
    }

    PushStill(0);

    const auto name = m_format->iformat->name;
    const auto has_index = strcmp(name, "mpegts") && strcmp(name, "mpeg");

    int subtitle = -1;
    int audio = -1;
    bool is_first = true;
    while (true) {
        bool seek;
        double position;
        int serial;
        int next_subtitle;
        int next_audio;
        {
            Lock lock{m_mutex};
            while (!m_abort && !is_first && !m_seek_pending && m_subtitle_track == subtitle && (m_is_eof || IsFull())) {
                m_cond.Wait(lock);
            }
            if (m_abort) {
                return;
            }

            seek = m_seek_pending;
            m_seek_pending = false;
            position = m_seek_position;
            serial = m_serial;
            next_subtitle = m_subtitle_track;
            next_audio = m_audio_track >= 0 ? m_audio_streams[m_audio_track] : -1;
        }

        const auto is_changed = is_first || next_subtitle != subtitle || next_audio != audio;
        if (is_changed) {
            subtitle = next_subtitle;
            audio = next_audio;
            m_subtitles.Select(subtitle);
            for (unsigned i = 0; i < m_format->nb_streams; i++) {
                const auto index = static_cast<int>(i);
                const auto is_used = index == m_video_stream || index == audio || index == m_subtitles.GetStreamIndex();
                m_format->streams[i]->discard = is_used ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
            }
        }

        if (is_first) {
            is_first = false;
            Lock lock{m_mutex};
            m_state = SphVideoState_Ready;
        }

        if (seek) {
            if (has_index || m_video_stream < 0 || m_info.is_still) {
                SeekTo(position);
            } else {
                SeekToKeyFrame(position, audio, serial);
            }
            PushStill(serial);
            continue;
        }

        if (is_changed) {
            // there may be nothing to read for now.
            continue;
        }

        auto packet = av_packet_alloc();
        const auto rc = packet ? av_read_frame(m_format, packet) : AVERROR(ENOMEM);
        if (rc < 0) {
            av_packet_free(&packet);
            if (rc == AVERROR(EAGAIN)) {
                continue;
            }
            if (rc != AVERROR_EOF) {
                LOG_ERROR("failed to read: %d\n", rc);
            }

            if (m_video_stream >= 0 && !m_info.is_still) {
                Push(m_video_queue, nullptr, m_video_stream, serial);
            }
            if (audio >= 0) {
                Push(m_audio_queue, nullptr, audio, serial);
            }
            Lock lock{m_mutex};
            if (serial == m_serial) {
                m_is_eof = true;
            }
            continue;
        }

        if (packet->stream_index == m_video_stream && !m_info.is_still) {
            Push(m_video_queue, packet, m_video_stream, serial);
        } else if (packet->stream_index == audio) {
            Push(m_audio_queue, packet, audio, serial);
        } else {
            m_subtitles.Decode(packet);
            av_packet_free(&packet);
        }
    }
}

auto SphVideoPlayer::Pop(Lock& lock, Queue& queue, Packet& out) -> bool {
    while (!m_abort && !queue.packets.count) {
        m_cond.Wait(lock);
    }
    if (m_abort) {
        return false;
    }

    out = queue.packets[0];
    queue.packets.RemoveFirst(1);
    if (out.packet) {
        queue.bytes -= out.packet->size;
        queue.duration -= out.packet->duration * av_q2d(m_streams[out.stream]->time_base);
    }
    m_cond.Wake();
    return true;
}

// --- audio --- //

auto SphVideoPlayer::OpenAudio(int index) -> bool {
    avcodec_free_context(&m_audio);
    m_audio_stream = index;

    const auto stream = m_streams[index];
    const auto decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    m_audio = decoder ? avcodec_alloc_context3(decoder) : nullptr;
    if (!m_audio) {
        return false;
    }

    m_audio->pkt_timebase = stream->time_base;
    if (avcodec_parameters_to_context(m_audio, stream->codecpar) < 0 || avcodec_open2(m_audio, decoder, nullptr) < 0) {
        LOG_ERROR("failed to open the audio decoder: %s\n", decoder->name);
        avcodec_free_context(&m_audio);
        return false;
    }

    LOG_INFO("audio: %s\n", decoder->name);
    return true;
}

void SphVideoPlayer::AudioMain() {
    while (true) {
        Packet packet;
        double speed;
        {
            Lock lock{m_mutex};
            if (!Pop(lock, m_audio_queue, packet)) {
                return;
            }
            if (packet.serial != m_audio_serial) {
                m_audio_target = packet.serial ? m_seek_position : -INFINITY;
            }
            speed = m_speed;
        }

        if (packet.serial != m_audio_serial) {
            m_audio_serial = packet.serial;
            m_audio_started = false;
            m_tempo_speed = speed;
            m_tempo.Reset(speed);
            if (m_audio) {
                avcodec_flush_buffers(m_audio);
            }
            swr_free(&m_resampler);
        }
        if (packet.stream != m_audio_stream) {
            OpenAudio(packet.stream);
        }

        DecodeAudio(packet);
        av_packet_free(&packet.packet);
    }
}

void SphVideoPlayer::DecodeAudio(const Packet& packet) {
    if (m_audio) {
        avcodec_send_packet(m_audio, packet.packet);
        auto frame = av_frame_alloc();
        while (frame && avcodec_receive_frame(m_audio, frame) >= 0) {
            OutputAudio(frame, packet.serial);
            av_frame_unref(frame);
        }
        av_frame_free(&frame);
    }

    // without a decoder there is nothing to wait for either.
    if (!packet.packet || !m_audio) {
        Lock lock{m_mutex};
        if (packet.serial == m_serial) {
            m_audio_queue.is_done = true;
            m_cond.Wake();
        }
    }
}

void SphVideoPlayer::OutputAudio(const AVFrame* frame, int serial) {
    constexpr auto RATE = SPHAIRA_VIDEO_SAMPLE_RATE;

    if (!m_resampler || m_resampler_format != frame->format || m_resampler_rate != frame->sample_rate ||
        av_channel_layout_compare(&m_resampler_layout, &frame->ch_layout)) {
        // files do not always say which channels they have.
        AVChannelLayout layout{};
        if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
            av_channel_layout_default(&layout, frame->ch_layout.nb_channels);
        } else {
            av_channel_layout_copy(&layout, &frame->ch_layout);
        }

        AVChannelLayout stereo{};
        av_channel_layout_default(&stereo, 2);
        swr_free(&m_resampler);
        const auto rc = swr_alloc_set_opts2(&m_resampler, &stereo, AV_SAMPLE_FMT_S16, RATE,
            &layout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate, 0, nullptr);
        av_channel_layout_uninit(&layout);
        if (rc < 0 || swr_init(m_resampler) < 0) {
            LOG_ERROR("unsupported audio format\n");
            swr_free(&m_resampler);
            return;
        }

        av_channel_layout_uninit(&m_resampler_layout);
        av_channel_layout_copy(&m_resampler_layout, &frame->ch_layout);
        m_resampler_format = frame->format;
        m_resampler_rate = frame->sample_rate;
    }

    const auto capacity = swr_get_out_samples(m_resampler, frame->nb_samples);
    auto samples = capacity > 0 ? static_cast<int16_t*>(av_malloc_array(capacity, 2 * sizeof(int16_t))) : nullptr;
    if (!samples) {
        return;
    }

    uint8_t* planes[1]{reinterpret_cast<uint8_t*>(samples)};
    auto count = swr_convert(m_resampler, planes, capacity, const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
    auto data = static_cast<const int16_t*>(samples);

    const auto base = av_q2d(m_streams[m_audio_stream]->time_base);
    auto pts = frame->pts != AV_NOPTS_VALUE ? frame->pts * base - m_start_time : m_audio_in;

    if (!m_audio_started) {
        // start on the exact sample that was asked for.
        const auto early = (m_audio_target - pts) * RATE;
        const auto skip = early > 0 ? static_cast<int>(Min<double>(early, Max(count, 0))) : 0;
        data += skip * 2;
        count -= skip;
        pts += skip / static_cast<double>(RATE);
        if (count > 0) {
            m_audio_started = true;
            m_audio_in = m_audio_out = pts;
        }
    } else {
        // the clock counts samples, so they have to follow the timestamps.
        const auto gap = pts - m_audio_in;
        if (gap > AUDIO_TOLERANCE && gap < MAX_AUDIO_GAP) {
            static constexpr int16_t SILENCE[1024 * 2]{};
            for (auto left = static_cast<int>(gap * RATE); left > 0; left -= 1024) {
                PushSamples(SILENCE, Min(left, 1024), serial);
            }
        } else if (gap < -AUDIO_TOLERANCE && gap > -MAX_AUDIO_GAP) {
            const auto skip = Min(static_cast<int>(-gap * RATE), Max(count, 0));
            data += skip * 2;
            count -= skip;
        }
    }

    if (count > 0) {
        PushSamples(data, count, serial);
    }
    av_free(samples);
}

void SphVideoPlayer::PushSamples(const int16_t* samples, int count, int serial) {
    const auto append = [&](const int16_t* out, int out_count) {
        Lock lock{m_mutex};
        while (!m_abort && serial == m_serial && m_samples.count / 2 >= MAX_SAMPLES) {
            m_cond.Wait(lock);
        }
        if (m_abort || serial != m_serial) {
            return;
        }

        if (!m_samples.count) {
            m_samples_pts = m_audio_out;
        }
        for (int i = 0; i < out_count * 2; i++) {
            if (!m_samples.Add(out[i])) {
                return;
            }
        }
        m_audio_out += out_count * m_tempo_speed / SPHAIRA_VIDEO_SAMPLE_RATE;
        m_cond.Wake();
    };

    m_audio_in += count / static_cast<double>(SPHAIRA_VIDEO_SAMPLE_RATE);
    if (m_tempo.IsActive()) {
        m_tempo.Process(samples, count, append);
    } else {
        append(samples, count);
    }
}
