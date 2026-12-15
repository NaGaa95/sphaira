#pragma once

#include "ui/widget.hpp"
#include "ui/scrolling_text.hpp"
#include "fs.hpp"
#include "option.hpp"
#include "media/media.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sphaira::ui::menu::mediaplayer {

struct Item {
    std::string title{};
    // where it stopped is saved under this name.
    std::string id{};
    // it is opened by the video plugin, which may have to be downloaded first.
    bool needs_plugin{};
    // starts from the beginning, not from where it stopped.
    bool from_start{};
    std::function<Result(std::unique_ptr<media::Media>& out)> open{};
    // told where it stopped when it is left, with finished set once it was
    // watched to the end, see the media library.
    std::function<void(double position, double duration, bool finished)> on_progress{};
};

// forgets where the item of this id stopped.
void ClearProgress(const std::string& id);

// a song that sphaira can decode by itself, see utils/audio.cpp.
auto MakeSongItem(const std::shared_ptr<fs::Fs>& fs, const fs::FsPath& path) -> Item;
#ifdef ENABLE_VIDEO
// anything else, along with the subtitles that are next to it.
auto MakeFileItem(const std::shared_ptr<fs::Fs>& fs, const fs::FsPath& path) -> Item;
// a clip of the console's album.
auto MakeClipItem(const CapsAlbumFileId& file_id, const std::string& title) -> Item;
#endif

// opens the player, and offers to download the video plugin first if the item
// needs it. on_change is called when another item is played.
void Show(std::vector<Item> items, s64 index, const std::function<void(s64 index)>& on_change = nullptr);

// keeps the music going that plays after its player was left, see the option
// "Play in background". the app calls these.
void UpdateBackground();
void StopBackground();

struct NowPlaying {
    std::string title{};
    std::string artist{};
    double position{};
    double duration{};
    // 0 if there is none.
    int cover{};
    bool is_paused{};
};

// what plays in the background, shown at the top of the menus.
auto GetNowPlaying() -> std::optional<NowPlaying>;
void ToggleBackgroundPause();
// the player of what plays in the background, back on screen.
void ShowBackground();

struct Menu final : Widget {
    Menu(std::vector<Item>&& items, s64 index, const std::function<void(s64 index)>& on_change);
    ~Menu();

    void Update(Controller* controller, TouchInfo* touch) override;
    void Draw(NVGcontext* vg, Theme* theme) override;
    void DrawBackground() override;

    auto IsMenu() const -> bool override {
        return true;
    }

    // for the music that plays in the background.
    auto IsPlaying(const std::string& id) const -> bool;
    // the same items, in the same order.
    auto HasItems(const std::vector<Item>& items) const -> bool;
    void SetOnChange(const std::function<void(s64 index)>& on_change);
    void UpdateInBackground();
    void TogglePause();
    auto GetNowPlaying() const -> NowPlaying;

private:
    void Leave();
    void Open(s64 index);
    void Close();
    void OnOpened();
    void OnEnded();
    void SaveProgress();

    void SetPaused(bool paused);
    void SetAwake(bool awake);
    void SeekBy(double seconds);
    void SeekTo(double position);
    void CycleSubtitles();
    void DisplayOptions();
    void DisplayInfo();
    auto GetChapter() const -> int;

    void ShowControls();
    auto IsControlsShown() const -> bool;
    auto IsAudioOnly() const -> bool;
    auto GetShownPosition() const -> double;
    void SetHints();
    void UpdateTouch(TouchInfo* touch);
    void UpdatePlayer();
    void UpdateSubtitle();

    // where the picture goes, in the coordinates of the menus.
    auto GetPictureRect() const -> Vec4;

    void DrawControls(NVGcontext* vg, Theme* theme, float alpha);
    void DrawSong(NVGcontext* vg, Theme* theme);
    void DrawSubtitle(NVGcontext* vg);

private:
    const std::vector<Item> m_items;
    std::function<void(s64 index)> m_on_change;
    s64 m_index{};

    std::unique_ptr<media::Media> m_player{};
    bool m_is_opened{};
    bool m_is_awake{};
    bool m_has_screen_toggle{};

    // the controls fade out a while after they were last used.
    TimeStamp m_used{};
    bool m_is_hidden{};
    float m_alpha{1.f};
    bool m_is_touch{};
    TimeStamp m_stalled{};

    // presses add up until there are no more for a moment.
    std::optional<double> m_seek{};
    double m_seek_from{};
    TimeStamp m_seek_time{};
    // the bar is being dragged.
    std::optional<double> m_scrub{};
    TimeStamp m_tapped{};
    bool m_has_tapped{};

    std::string m_message{};
    TimeStamp m_message_time{};
    bool m_can_restart{};
    // the first item is played from its beginning, see Item::from_start.
    bool m_from_start{};
    bool m_was_opened{};

    int m_subtitle{};
    // turned back on with the subtitles.
    int m_subtitle_track{};
    Vec4 m_subtitle_rect{};
    // for this video only, 0 is what it says itself.
    s64 m_aspect{};
    float m_volume{1.f};

    ScrollingText m_scroll_title{};
    // the header is drawn again when the time it shows changes.
    s64 m_shown_second{-1};

    mutable option::OptionLong m_picture{"video", "picture", 0};
    option::OptionLong m_subtitle_scale{"video", "subtitle_size", 1};
    option::OptionBool m_play_next{"player", "play_next", false};
    option::OptionBool m_play_background{"player", "background", true};
};

} // namespace sphaira::ui::menu::mediaplayer
