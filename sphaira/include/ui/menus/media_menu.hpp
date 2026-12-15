#pragma once

#include "ui/menus/menu_base.hpp"
#include "ui/scrolling_text.hpp"
#include "media/library.hpp"
#include "option.hpp"

#include <memory>
#include <string>
#include <vector>

namespace sphaira::ui::menu::medialib {

// the images of the menus, shared by the screens of the media library.
struct Context;

// the media library tab: the libraries, what is being watched, and everything
// in the library on show, see media/library.hpp.
struct Menu final : MenuBase {
    Menu(u32 flags);
    ~Menu();

    auto GetShortTitle() const -> const char* override { return "Media"; };
    void Update(Controller* controller, TouchInfo* touch) override;
    void Draw(NVGcontext* vg, Theme* theme) override;
    void OnFocusGained() override;

private:
    // a video of continue watching.
    struct Card {
        s64 movie{-1};
        s64 show{-1};
        // the episode of the show.
        s64 episode{-1};
        std::string title{};
        std::string sub{};
        std::string image{};
        float progress{};
        u64 last_played{};
    };

    // a movie or a show of the grid.
    struct Tile {
        s64 movie{-1};
        s64 show{-1};
    };

    enum class Focus {
        Cards,
        Tiles,
    };

private:
    auto Current() const -> const media::library::Library*;
    void Reload();
    void Rebuild();
    void SetLibrary(s64 index);
    void SetHints();
    void UpdateHeadings();

    void Move(int dx, int dy);
    void ScrollToFocus();
    void OpenCard(s64 index);
    void OpenTile(s64 index);
    void DisplayOptions();
    void Search();

    auto GridTop() const -> float;
    auto CardRect(s64 index) const -> Vec4;
    auto TileRect(s64 index) const -> Vec4;
    auto PillRects(NVGcontext* vg) const -> std::vector<Vec4>;

    void DrawCards(NVGcontext* vg, Theme* theme);
    void DrawTiles(NVGcontext* vg, Theme* theme);

private:
    std::shared_ptr<Context> m_ctx;
    std::vector<media::library::Library> m_libs{};
    u32 m_generation{};
    s64 m_library{};

    std::vector<Card> m_cards{};
    std::vector<Tile> m_tiles{};
    Focus m_focus{Focus::Tiles};
    s64 m_card{};
    s64 m_tile{};
    float m_yoff{};
    float m_card_xoff{};

    std::string m_search{};
    std::string m_genre{};

    // where the list was when the finger went down.
    bool m_touching{};
    float m_touch_yoff{};

    ScrollingText m_scroll_name{};
    ScrollingText m_scroll_card{};

    static constexpr inline const char* INI_SECTION = "media";
    option::OptionLong m_library_id{INI_SECTION, "library", 0};
    option::OptionLong m_sort{INI_SECTION, "sort", 0};
    option::OptionLong m_order{INI_SECTION, "order", 0};
    option::OptionLong m_filter{INI_SECTION, "filter", 0};
};

} // namespace sphaira::ui::menu::medialib
