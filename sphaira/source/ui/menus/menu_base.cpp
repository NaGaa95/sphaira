#include "app.hpp"
#include "log.hpp"
#include "ui/menus/menu_base.hpp"
#include "ui/nvg_util.hpp"
#include "ui/scrolling_text.hpp"
#include "ui/menus/media_player.hpp"
#include "i18n.hpp"

namespace sphaira::ui::menu {

auto MenuBase::GetPolledData(bool force_refresh) -> PolledData {
    static PolledData data{};
    static TimeStamp timestamp{};
    static bool has_init = false;

    if (!has_init) {
        has_init = true;
        force_refresh = true;
    }

    // update every second, do this in Draw because Update() isn't called if it
    // doesn't have focus.
    if (force_refresh || timestamp.GetSeconds() >= 1) {
        data.tm = {};
        data.type = {};
        data.status = {};
        data.strength = {};
        data.ip = {};
        // avoid divide by zero if getting the size fails, for whatever reason.
        data.sd_free = 1;
        data.sd_total = 1;
        data.emmc_free = 1;
        data.emmc_total = 1;

        const auto t = std::time(NULL);
        localtime_r(&t, &data.tm);
        nifmGetInternetConnectionStatus(&data.type, &data.strength, &data.status);
        nifmGetCurrentIpAddress(&data.ip);

        App::GetSdSize(&data.sd_free, &data.sd_total);
        App::GetEmmcSize(&data.emmc_free, &data.emmc_total);

        timestamp.Update();
    }

    return data;
}

MenuBase::MenuBase(const std::string& title, u32 flags) : m_title{title}, m_flags{flags} {
    // this->SetParent(this);
    this->SetPos(30, 87, 1220 - 30, 646 - 87);
    SetAction(Button::START, Action{App::Exit});
}

MenuBase::~MenuBase() {
}

namespace {

auto FormatTime(double seconds) -> std::string {
    const auto total = static_cast<u64>(std::max(seconds, 0.0));
    char buf[32];
    if (total >= 3600) {
        std::snprintf(buf, sizeof(buf), "%lu:%02lu:%02lu", total / 3600, total / 60 % 60, total % 60);
    } else {
        std::snprintf(buf, sizeof(buf), "%lu:%02lu", total / 60, total % 60);
    }
    return buf;
}

// in the place of the storage, at the top right of every menu.
constexpr Vec4 NOW_PLAYING{830.f, 12.f, 390.f, 64.f};
constexpr float NOW_PLAYING_BUTTON = 22.f;

auto GetPlayButton() -> Vec2 {
    return {NOW_PLAYING.x + NOW_PLAYING.w - NOW_PLAYING_BUTTON, NOW_PLAYING.y + NOW_PLAYING.h / 2.f};
}

void DrawNowPlaying(NVGcontext* vg, Theme* theme, const mediaplayer::NowPlaying& playing) {
    const auto& box = NOW_PLAYING;
    const Vec4 cover{box.x, box.y, box.h, box.h};
    if (playing.cover > 0) {
        gfx::drawImage(vg, cover, playing.cover, 6.f);
    } else {
        gfx::drawRect(vg, cover, theme->GetColour(ThemeEntryID_GRID), 6.f);
        DrawElement(cover.x + 12.f, cover.y + 12.f, cover.w - 24.f, cover.h - 24.f, ThemeEntryID_ICON_AUDIO);
    }

    const auto button = GetPlayButton();
    const auto x = cover.x + cover.w + 12.f;
    const auto right = button.x - NOW_PLAYING_BUTTON - 12.f;

    // a long name goes by, as long as it plays.
    static ScrollingText title;
    title.Draw(vg, !playing.is_paused, x, box.y + 2.f, right - x, 19.f, NVG_ALIGN_LEFT | NVG_ALIGN_TOP,
        theme->GetColour(ThemeEntryID_TEXT), playing.title);

    nvgSave(vg);
    nvgIntersectScissor(vg, x, box.y, right - x, box.h);

    auto time = FormatTime(playing.position);
    if (playing.duration > 0.0) {
        time += " / " + FormatTime(playing.duration);
    }
    const auto details = playing.artist.empty() ? time : playing.artist + "  ·  " + time;
    gfx::drawText(vg, x, box.y + 27.f, 15.f, theme->GetColour(ThemeEntryID_TEXT_INFO), details.c_str());
    nvgRestore(vg);

    const Vec4 bar{x, box.y + box.h - 6.f, right - x, 3.f};
    gfx::drawRect(vg, bar, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND), 1.5f);
    if (playing.duration > 0.0) {
        const auto progress = static_cast<float>(std::clamp(playing.position / playing.duration, 0.0, 1.0));
        gfx::drawRect(vg, bar.x, bar.y, bar.w * progress, bar.h, theme->GetColour(ThemeEntryID_TEXT_SELECTED), 1.5f);
    }

    nvgBeginPath(vg);
    nvgCircle(vg, button.x, button.y, NOW_PLAYING_BUTTON);
    nvgFillColor(vg, theme->GetColour(ThemeEntryID_TEXT_SELECTED));
    nvgFill(vg);
    nvgBeginPath(vg);
    if (playing.is_paused) {
        nvgMoveTo(vg, button.x - 6.f, button.y - 9.f);
        nvgLineTo(vg, button.x + 10.f, button.y);
        nvgLineTo(vg, button.x - 6.f, button.y + 9.f);
        nvgClosePath(vg);
    } else {
        nvgRoundedRect(vg, button.x - 8.f, button.y - 9.f, 5.f, 18.f, 1.5f);
        nvgRoundedRect(vg, button.x + 3.f, button.y - 9.f, 5.f, 18.f, 1.5f);
    }
    nvgFillColor(vg, nvgRGB(255, 255, 255));
    nvgFill(vg);
}

} // namespace

void MenuBase::Update(Controller* controller, TouchInfo* touch) {
    Widget::Update(controller, touch);

    // the music that plays in the background: its button plays or pauses it,
    // the rest brings its player back.
    if (touch->is_clicked && mediaplayer::GetNowPlaying()) {
        const auto button = GetPlayButton();
        const auto dx = touch->cur.x - button.x;
        const auto dy = touch->cur.y - button.y;
        if (dx * dx + dy * dy <= (NOW_PLAYING_BUTTON + 10.f) * (NOW_PLAYING_BUTTON + 10.f)) {
            mediaplayer::ToggleBackgroundPause();
        } else if (touch->in_range(NOW_PLAYING)) {
            mediaplayer::ShowBackground();
        }
    }
}


void MenuBase::Draw(NVGcontext* vg, Theme* theme) {
    DrawElement(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, ThemeEntryID_BACKGROUND);
    Widget::Draw(vg, theme);

    const auto pdata = GetPolledData();

    const float start_y = 70;
    const float font_size = 20;
    const float spacing = 30;

    float start_x = 1220;
    float bounds[4];

    nvgFontSize(vg, font_size);

    #define STORAGE_BAR_W   180
    #define STORAGE_BAR_H   8

    const auto rounding = 2;
    const auto storage_font = 19;
    const auto storage_y = start_y - 30;
    auto storage_x = start_x - STORAGE_BAR_W;

    if (const auto playing = mediaplayer::GetNowPlaying()) {
        // where the storage is shown otherwise, for the music that is playing.
        DrawNowPlaying(vg, theme, *playing);
    } else {
        gfx::drawTextArgs(vg, storage_x, storage_y, storage_font, NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT), "System %.1f GB"_i18n.c_str(), pdata.emmc_free / 1024.0 / 1024.0 / 1024.0);
        // gfx::drawTextArgs(vg, storage_x, storage_y, storage_font, NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT), "eMMC %.1f GB"_i18n.c_str(), pdata.emmc_free / 1024.0 / 1024.0 / 1024.0);
        #if 0
        Vec4 prog_bar{storage_x, storage_y + 24, STORAGE_BAR_W, STORAGE_BAR_H};
        gfx::drawRect(vg, prog_bar, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND), rounding);
        gfx::drawRect(vg, prog_bar.x, prog_bar.y, ((double)pdata.emmc_free / (double)pdata.emmc_total) * prog_bar.w, prog_bar.h, theme->GetColour(ThemeEntryID_PROGRESSBAR), rounding);
        #else
        gfx::drawRect(vg, storage_x, storage_y + 24, STORAGE_BAR_W, STORAGE_BAR_H, theme->GetColour(ThemeEntryID_TEXT_INFO), rounding);
        gfx::drawRect(vg, storage_x + 1, storage_y + 24 + 1, STORAGE_BAR_W - 2, STORAGE_BAR_H - 2, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND), rounding);
        gfx::drawRect(vg, storage_x + 2, storage_y + 24 + 2, STORAGE_BAR_W - (((double)pdata.emmc_free / (double)pdata.emmc_total) * STORAGE_BAR_W) - 4, STORAGE_BAR_H - 4, theme->GetColour(ThemeEntryID_TEXT_INFO), rounding);
        #endif

        storage_x -= (STORAGE_BAR_W + spacing);
        gfx::drawTextArgs(vg, storage_x, storage_y, storage_font, NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT), "microSD %.1f GB"_i18n.c_str(), pdata.sd_free / 1024.0 / 1024.0 / 1024.0);
        gfx::drawRect(vg, storage_x, storage_y + 24, STORAGE_BAR_W, STORAGE_BAR_H, theme->GetColour(ThemeEntryID_TEXT_INFO), rounding);
        gfx::drawRect(vg, storage_x + 1, storage_y + 24 + 1, STORAGE_BAR_W - 2, STORAGE_BAR_H - 2, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND), rounding);
        gfx::drawRect(vg, storage_x + 2, storage_y + 24 + 2, STORAGE_BAR_W - (((double)pdata.sd_free / (double)pdata.sd_total) * STORAGE_BAR_W) - 4, STORAGE_BAR_H - 4, theme->GetColour(ThemeEntryID_TEXT_INFO), rounding);
    }
    start_x -= (STORAGE_BAR_W + spacing) * 2;

    const auto status_right = start_x;
    auto status_content_left = status_right;
    const auto draw_status = [&](ThemeEntryID colour, const std::string& text, float y) {
        gfx::drawText(vg, status_right, y, font_size, theme->GetColour(colour), text.c_str(), NVG_ALIGN_RIGHT | NVG_ALIGN_BOTTOM);
        gfx::textBounds(vg, 0, 0, bounds, text.c_str());
        status_content_left = std::min(status_content_left, status_right - (bounds[2] - bounds[0]));
    };

    if (!App::IsApplication()) {
        draw_status(ThemeEntryID_ERROR, "[Applet Mode]"_i18n, start_y - 28.f);
    }

    if (App::GetApp()->m_show_ip_addr.Get()) {
        if (pdata.ip) {
            char ip_buf[32];
            std::snprintf(ip_buf, sizeof(ip_buf), "%u.%u.%u.%u", pdata.ip & 0xFF, (pdata.ip >> 8) & 0xFF, (pdata.ip >> 16) & 0xFF, (pdata.ip >> 24) & 0xFF);

            char type_buf[32];
            if (pdata.type == NifmInternetConnectionType_WiFi) {
                std::snprintf(type_buf, sizeof(type_buf), "Wi-Fi %.0f%%"_i18n.c_str(), ((float)pdata.strength / 3.F) * 100);
            } else if (pdata.type == NifmInternetConnectionType_Ethernet) {
                std::snprintf(type_buf, sizeof(type_buf), "Ethernet"_i18n.c_str());
            } else {
                std::snprintf(type_buf, sizeof(type_buf), "Unknown"_i18n.c_str());
            }

            draw_status(ThemeEntryID_TEXT, std::string{type_buf} + " | " + ip_buf, start_y);
        } else {
            draw_status(ThemeEntryID_TEXT, "No Internet"_i18n, start_y);
        }
    }

    gfx::drawRect(vg, 30.f, 86.f, 1220.f, 1.f, theme->GetColour(ThemeEntryID_LINE));
    gfx::drawRect(vg, 30.f, 646.0f, 1220.f, 1.f, theme->GetColour(ThemeEntryID_LINE));

    constexpr float header_left = 74.f;
    const auto text_w = SCREEN_WIDTH / 2 - 30;
    const auto header_right = std::min<float>(text_w, status_content_left - 15.f);
    const auto header_width = std::max(0.f, header_right - header_left);

    float title_width = header_width;
    float title_sub_x = header_right;
    float title_sub_width = 0.f;
    if (!m_title_sub_heading.empty() && header_width > 0.f) {
        nvgFontSize(vg, 28.f);
        gfx::textBounds(vg, 0, 0, bounds, m_title.c_str());
        const auto measured_title_width = std::max(0.f, bounds[2] - bounds[0]);
        const auto max_title_width = std::max(0.f, header_width * 0.55f);
        title_width = std::min(measured_title_width + 6.f, max_title_width);
        title_sub_x = header_left + title_width + 10.f;
        title_sub_width = std::max(0.f, header_right - title_sub_x);
    }

    m_scroll_title.Draw(vg, m_title != "Homebrew", header_left, start_y, title_width, 28.f,
        NVG_ALIGN_LEFT | NVG_ALIGN_BOTTOM, theme->GetColour(ThemeEntryID_TEXT), m_title);
    m_scroll_title_sub_heading.Draw(vg, true, title_sub_x, start_y, title_sub_width, 16.f,
        NVG_ALIGN_LEFT | NVG_ALIGN_BOTTOM, theme->GetColour(ThemeEntryID_TEXT_INFO), m_title_sub_heading);
    m_scroll_title_warning.Draw(vg, true, title_sub_x, start_y - 24.f, title_sub_width, 16.f,
        NVG_ALIGN_LEFT | NVG_ALIGN_BOTTOM, theme->GetColour(ThemeEntryID_ERROR), m_title_warning);
    m_scroll_sub_heading.Draw(vg, true, 80, 675, text_w - 160, 18, NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT), m_sub_heading.c_str());
}

} // namespace sphaira::ui::menu
