#pragma once

#include "media/media.hpp"
#include "fs.hpp"
#include "utils/audio.hpp"
#include <string>

namespace sphaira::media {

// a song in one of the formats that sphaira decodes by itself, see
// utils/audio.cpp. these play without the video plugin.
struct Song final : Media {
    Song() = default;
    ~Song() override;

    Result Open(fs::Fs* fs, const fs::FsPath& path);

    void Update() override;
    void Seek(double position) override;
    void SetPaused(bool paused) override;
    void SetVolume(float volume) override;

    auto GetTrackCount(SphVideoTrackType type) const -> int override;
    auto GetTrack(SphVideoTrackType type, int index) const -> SphVideoTrack override;
    auto GetCurrentTrack(SphVideoTrackType type) const -> int override;

    auto GetPosition() const -> double override { return m_position; }
    auto IsPaused() const -> bool override { return m_paused; }
    auto IsOpen() const -> bool override { return true; }
    auto IsEnded() const -> bool override { return m_state == audio::State::Finished; }
    auto HasFailed() const -> bool override { return m_state == audio::State::Error; }
    auto GetBuffered() const -> double override { return m_info.duration; }
    auto GetInfo() const -> const SphVideoInfo& override { return m_info; }
    auto GetCover() const -> int override { return m_cover; }

private:
    audio::SongID m_song{};
    audio::Info m_audio{};
    audio::State m_state{audio::State::Playing};
    SphVideoInfo m_info{};
    SphVideoTrack m_track{};
    double m_position{};
    bool m_paused{};
    int m_cover{};
};

} // namespace sphaira::media
