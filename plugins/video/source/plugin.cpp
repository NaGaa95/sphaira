#include "player.hpp"
#include "sphaira_plugin.h"

#include <new>
#include <stdio.h>
#include <string.h>

using namespace video;

namespace video {

const SphVideoHost* g_host{};

} // namespace video

// the only parts of the c++ runtime that are used.
void* operator new(size_t size) { return av_malloc(size); }
void operator delete(void* data) noexcept { av_free(data); }
void operator delete(void* data, size_t) noexcept { av_free(data); }

namespace {

// ffmpeg has a lot to say, only its errors are of interest.
void OnLog(void* context, int level, const char* format, va_list args) {
    if (level <= (context ? AV_LOG_ERROR : AV_LOG_INFO)) {
        char message[512];
        vsnprintf(message, sizeof(message), format, args);
        g_host->log(message);
    }
}

const SphVideoPlugin PLUGIN{
    .open = [](const SphVideoIo* io, const SphVideoSubtitleFile* subtitles, size_t subtitle_count) -> SphVideoPlayer* {
        auto memory = av_mallocz(sizeof(SphVideoPlayer));
        if (!memory) {
            io->close(io->user);
            for (size_t i = 0; i < subtitle_count; i++) {
                subtitles[i].io.close(subtitles[i].io.user);
            }
            return nullptr;
        }

        auto player = new(memory) SphVideoPlayer{*io};
        for (size_t i = 0; i < subtitle_count; i++) {
            player->m_subtitles.AddFile(subtitles[i].io, subtitles[i].name, subtitles[i].language);
        }
        if (!player->Start()) {
            delete player;
            return nullptr;
        }
        return player;
    },
    .close = [](SphVideoPlayer* player) { delete player; },
    .cancel = [](SphVideoPlayer* player) { player->Cancel(); },

    .get_status = [](SphVideoPlayer* player, SphVideoStatus* out) { player->GetStatus(*out); },
    .get_info = [](SphVideoPlayer* player, SphVideoInfo* out) { player->GetInfo(*out); },

    .get_track_count = [](SphVideoPlayer* player, SphVideoTrackType type) { return player->GetTrackCount(type); },
    .get_track = [](SphVideoPlayer* player, SphVideoTrackType type, int index, SphVideoTrack* out) { return player->GetTrack(type, index, *out); },
    .get_current_track = [](SphVideoPlayer* player, SphVideoTrackType type) { return player->GetCurrentTrack(type); },
    .select_track = [](SphVideoPlayer* player, SphVideoTrackType type, int index, double position) { return player->SelectTrack(type, index, position); },

    .get_chapter_count = [](SphVideoPlayer* player) { return player->GetChapterCount(); },
    .get_chapter = [](SphVideoPlayer* player, int index, SphVideoChapter* out) { return player->GetChapter(index, *out); },

    .seek = [](SphVideoPlayer* player, double position) { player->Seek(position); },
    .set_speed = [](SphVideoPlayer* player, double speed, double position) { player->SetSpeed(speed, position); },

    .read_audio = [](SphVideoPlayer* player, int16_t* out, size_t samples, double* pts) { return player->ReadAudio(out, samples, pts); },

    .get_frame = [](SphVideoPlayer* player, double position, SphVideoFrame* out) { return player->GetFrame(position, *out); },
    .release_frame = [](SphVideoPlayer*, SphVideoFrame* frame) { SphVideoPlayer::ReleaseFrame(*frame); },
    .ref_memory = [](const SphVideoFrame* frame) { return SphVideoPlayer::RefMemory(*frame); },
    .unref_memory = [](void* ref) { SphVideoPlayer::UnrefMemory(ref); },

    .get_subtitle = [](SphVideoPlayer* player, double position, const SphVideoSubtitleArea* area, SphVideoSubtitle* out) {
        return player->m_subtitles.Render(position, *area, *out);
    },

    .get_thumbnail = [](const SphVideoIo* io, int max_width, int max_height, SphVideoImage* out) {
        return GetThumbnail(*io, max_width, max_height, *out);
    },
    .free_image = [](SphVideoImage* image) {
        av_freep(&image->pixels);
    },
};

} // namespace

#define PLUGIN_EXPORT extern "C" __attribute__((visibility("default")))

PLUGIN_EXPORT const SphairaPluginInfo sphaira_plugin_info;
const SphairaPluginInfo sphaira_plugin_info{SPHAIRA_PLUGIN_MAGIC, SPHAIRA_VIDEO_API};

PLUGIN_EXPORT const SphVideoPlugin* sphaira_plugin_main(const SphVideoHost* host);
const SphVideoPlugin* sphaira_plugin_main(const SphVideoHost* host) {
    g_host = host;
    av_log_set_callback(OnLog);
    return &PLUGIN;
}
