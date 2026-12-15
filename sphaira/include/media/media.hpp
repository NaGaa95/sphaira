#pragma once

#include "ui/types.hpp"
#include "sphaira_video.h"
#include <span>

namespace sphaira::video {
struct RenderTarget;
} // namespace sphaira::video

namespace sphaira::media {

// something that plays, for the player menu: a video or song read by the video
// plugin, or a song that sphaira can decode by itself.
struct Media {
    virtual ~Media() = default;

    // once for every frame on screen.
    virtual void Update() = 0;

    virtual void Seek(double position) = 0;
    virtual void SetPaused(bool paused) = 0;
    virtual void SetSpeed(double speed) {}
    // 1 is as loud as it is.
    virtual void SetVolume(float volume) = 0;
    virtual auto CanChangeSpeed() const -> bool { return false; }

    virtual auto GetTrackCount(SphVideoTrackType type) const -> int { return 0; }
    virtual auto GetTrack(SphVideoTrackType type, int index) const -> SphVideoTrack { return {}; }
    virtual auto GetCurrentTrack(SphVideoTrackType type) const -> int { return -1; }
    virtual void SelectTrack(SphVideoTrackType type, int index) {}
    virtual auto GetSubtitle(const SphVideoSubtitleArea& area, SphVideoSubtitle& out) -> SphVideoSubtitleResult {
        return SphVideoSubtitleResult_None;
    }
    virtual auto GetChapters() const -> std::span<const SphVideoChapter> { return {}; }

    virtual auto GetPosition() const -> double = 0;
    virtual auto GetSpeed() const -> double { return 1.0; }
    virtual auto IsPaused() const -> bool = 0;
    // its info is known.
    virtual auto IsOpen() const -> bool = 0;
    virtual auto IsEnded() const -> bool = 0;
    // should be playing, but has nothing to play.
    virtual auto IsStalled() const -> bool { return false; }
    // decoded by the gpu's video engine.
    virtual auto IsHardware() const -> bool { return false; }
    virtual auto HasFailed() const -> bool = 0;
    // how far it has been read, in seconds.
    virtual auto GetBuffered() const -> double { return 0.0; }
    virtual auto GetInfo() const -> const SphVideoInfo& = 0;

    // the video, or the cover of a song, which the gpu draws below the menus.
    virtual auto HasPicture() const -> bool { return false; }
    virtual auto GetPictureSize() const -> Vec2 { return {}; }
#ifdef ENABLE_VIDEO
    virtual void DrawPicture(const video::RenderTarget& target, const Vec4& rect) {}
#endif
    // the cover of a song that is drawn with nanovg, 0 if there is none.
    virtual auto GetCover() const -> int { return 0; }
};

} // namespace sphaira::media
