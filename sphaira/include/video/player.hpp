#pragma once

#include "defines.hpp"
#include "fs.hpp"
#include "plugin.hpp"
#include "media/media.hpp"
#include "video/renderer.hpp"
#include "sphaira_video.h"

#include <switch.h>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sphaira::video {

constexpr fs::FsPath PLUGIN_PATH{"/config/sphaira/plugins/video.plugin"};
// where it is extracted to, see InstallPlugin().
constexpr fs::FsPath PLUGIN_STAGING{"/config/sphaira/plugins/video.plugin.tmp"};
// where it is in sphaira.zip, see build_release.sh.
constexpr std::string_view PLUGIN_ZIP_NAME{"config/sphaira/plugins/video.plugin"};

struct LoadedPlugin {
    plugin::Module module{};
    std::vector<SphVideoFont> fonts{};
    SphVideoHost host{};
    const SphVideoPlugin* api{};
};

// the player and the thumbnails of the file browser share the plugin, which is
// unloaded once neither of them needs it anymore.
auto AcquirePlugin(Result& rc) -> std::shared_ptr<const LoadedPlugin>;

// true if the plugin is there and made for us. only reads it the first time.
auto IsPluginReady() -> bool;

// replaces the plugin with the one in PLUGIN_STAGING if it works, which is
// deleted if not. for_update allows one that is made for another version.
Result InstallPlugin(bool for_update);

// players are closed in the background, this waits until they are, for before
// what they read from goes away.
void WaitForClosed();

// cancel, if given, makes reads fail as soon as it is set.
Result OpenFile(const std::shared_ptr<fs::Fs>& fs, const fs::FsPath& path, SphVideoIo& out, const std::atomic_bool* cancel = nullptr);

// a video and the subtitle files that belong to it.
struct Source {
    Source() = default;
    ~Source();

    Source(Source&& other);
    Source(const Source&) = delete;
    void operator=(const Source&) = delete;

    SphVideoIo io{};
    std::vector<SphVideoSubtitleFile> subtitles{};
};

// plays the audio that the plugin decoded, and knows how far it got.
struct AudioOutput final {
    AudioOutput(const SphVideoPlugin& plugin, SphVideoPlayer* player);
    ~AudioOutput();

    void SetPaused(bool paused);
    // 1 leaves it as it is, above that can clip.
    void SetVolume(float volume);
    // runs change, which returns true if it made the plugin start over at
    // position. nothing from before that is heard then.
    void Restart(double position, double speed, const std::function<bool()>& change);

    // false if nothing is playing, position is where it stopped then.
    auto GetPosition(double& position) -> bool;

private:
    struct Queued {
        double pts;
        // in seconds of the video, and of real time.
        double media;
        double real;
    };

    static void ThreadFunc(void* arg);
    auto Fill() -> bool;
    void Release();
    void Pop();

private:
    static constexpr u32 BufferCount = 4;
    static constexpr u32 BufferSamples = 1024;
    static constexpr u32 BufferSize = BufferSamples * 2 * sizeof(s16);

    const SphVideoPlugin& m_plugin;
    SphVideoPlayer* m_player;

    Thread m_thread{};
    bool m_has_thread{};
    std::atomic_bool m_exit{};
    // plays to nowhere if there is none.
    bool m_has_device{};

    // also guards the audout service.
    Mutex m_mutex{};
    void* m_memory{};
    AudioOutBuffer m_buffers[BufferCount]{};
    u32 m_next_buffer{};
    // samples in the next buffer, which is queued once it is full.
    u32 m_filled{};
    double m_filled_pts{};
    float m_volume{1.f};
    std::deque<Queued> m_queue{};
    // when the first of the queue started.
    u64 m_started{};
    double m_stopped{};
    double m_speed{1.0};
    bool m_paused{};
};

// a video, or a song that sphaira cannot decode by itself, read by the plugin.
struct Player final : media::Media {
    Player() = default;
    ~Player() override;

    Player(const Player&) = delete;
    void operator=(const Player&) = delete;

    Result Open(Source&& source, const RenderTarget& target);

    void Update() override;
    void Seek(double position) override;
    void SetPaused(bool paused) override;
    void SetSpeed(double speed) override;
    void SetVolume(float volume) override;
    auto CanChangeSpeed() const -> bool override { return true; }

    auto GetTrackCount(SphVideoTrackType type) const -> int override;
    auto GetTrack(SphVideoTrackType type, int index) const -> SphVideoTrack override;
    auto GetCurrentTrack(SphVideoTrackType type) const -> int override;
    void SelectTrack(SphVideoTrackType type, int index) override;
    auto GetSubtitle(const SphVideoSubtitleArea& area, SphVideoSubtitle& out) -> SphVideoSubtitleResult override;
    auto GetChapters() const -> std::span<const SphVideoChapter> override { return m_chapters; }

    auto GetPosition() const -> double override { return m_position; }
    auto GetSpeed() const -> double override { return m_speed; }
    auto IsPaused() const -> bool override { return m_paused; }
    auto IsOpen() const -> bool override { return m_status.state == SphVideoState_Ready || m_status.state == SphVideoState_Ended; }
    auto IsEnded() const -> bool override { return m_is_ended; }
    auto IsStalled() const -> bool override { return m_is_stalled; }
    auto IsHardware() const -> bool override { return m_status.is_hardware; }
    auto HasFailed() const -> bool override { return m_status.state == SphVideoState_Error; }
    auto GetBuffered() const -> double override { return m_status.buffered; }
    auto GetInfo() const -> const SphVideoInfo& override { return m_info; }

    auto HasPicture() const -> bool override { return m_renderer->HasFrame(); }
    auto GetPictureSize() const -> Vec2 override { return m_renderer->GetSize(); }
    void DrawPicture(const RenderTarget& target, const Vec4& rect) override { m_renderer->Draw(target, rect); }

private:
    std::shared_ptr<const LoadedPlugin> m_loaded{};
    const SphVideoPlugin* m_plugin{};
    SphVideoPlayer* m_player{};
    std::unique_ptr<Renderer> m_renderer{};
    std::unique_ptr<AudioOutput> m_audio{};
    std::vector<SphVideoChapter> m_chapters{};

    SphVideoStatus m_status{};
    SphVideoInfo m_info{};
    double m_position{};
    double m_speed{1.0};
    u64 m_updated{};
    bool m_paused{};
    bool m_is_ended{};
    bool m_is_stalled{};
};

} // namespace sphaira::video
