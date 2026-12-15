#include "media/song.hpp"
#include "app.hpp"
#include "log.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace sphaira::media {

Song::~Song() {
    if (m_song) {
        audio::CloseSong(&m_song);
    }
    if (m_cover > 0) {
        nvgDeleteImage(App::GetVg(), m_cover);
    }
}

Result Song::Open(fs::Fs* fs, const fs::FsPath& path) {
    R_TRY(audio::OpenSong(fs, path, 0, &m_song));
    R_TRY(audio::GetInfo(m_song, &m_audio));

    audio::Meta meta{};
    audio::GetMeta(m_song, &meta);
    if (!meta.image.empty()) {
        m_cover = nvgCreateImageMem(App::GetVg(), 0, meta.image.data(), meta.image.size());
    }

    std::snprintf(m_info.title, sizeof(m_info.title), "%s", meta.title.c_str());
    std::snprintf(m_info.artist, sizeof(m_info.artist), "%s", meta.artist.c_str());
    std::snprintf(m_info.album, sizeof(m_info.album), "%s", meta.album.c_str());
    m_info.has_audio = true;
    if (m_audio.sample_rate) {
        m_info.duration = static_cast<double>(m_audio.sample_count) / m_audio.sample_rate;
    }

    // the format is all that is known of the codec.
    const auto ext = std::strrchr(path.s, '.');
    std::snprintf(m_info.codec, sizeof(m_info.codec), "%s", ext ? ext + 1 : "");
    std::snprintf(m_info.format, sizeof(m_info.format), "%s", m_info.codec);
    std::snprintf(m_track.codec, sizeof(m_track.codec), "%s", m_info.codec);
    m_track.channels = m_audio.channels;

    return audio::PlaySong(m_song);
}

void Song::Update() {
    audio::Progress progress{};
    if (R_FAILED(audio::GetProgress(m_song, &progress, &m_state))) {
        m_state = audio::State::Error;
        return;
    }
    if (m_audio.sample_rate) {
        m_position = static_cast<double>(progress.played) / m_audio.sample_rate;
    }
}

void Song::Seek(double position) {
    const auto sample = static_cast<u64>(std::max(position, 0.0) * m_audio.sample_rate);
    audio::SeekSong(m_song, std::min<u64>(sample, m_audio.sample_count));
    m_position = position;
}

void Song::SetVolume(float volume) {
    audio::SetVolumeSong(m_song, volume);
}

void Song::SetPaused(bool paused) {
    m_paused = paused;
    if (paused) {
        audio::PauseSong(m_song);
    } else {
        audio::PlaySong(m_song);
    }
}

auto Song::GetTrackCount(SphVideoTrackType type) const -> int {
    return type == SphVideoTrackType_Audio ? 1 : 0;
}

auto Song::GetTrack(SphVideoTrackType type, int index) const -> SphVideoTrack {
    return type == SphVideoTrackType_Audio ? m_track : SphVideoTrack{};
}

auto Song::GetCurrentTrack(SphVideoTrackType type) const -> int {
    return type == SphVideoTrackType_Audio ? 0 : -1;
}

} // namespace sphaira::media
