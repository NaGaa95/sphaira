#include "ui/hen_reload_box.hpp"

#include "app.hpp"
#include "hen_reload.hpp"
#include "i18n.hpp"
#include "ui/nvg_util.hpp"

#include <algorithm>

namespace sphaira::ui {
namespace {

constexpr float BOX_WIDTH = 770.f;
constexpr float BOX_HEIGHT = 360.f;
constexpr float BUTTON_HEIGHT = 75.f;
constexpr float CONTENT_HEIGHT = BOX_HEIGHT - BUTTON_HEIGHT;

} // namespace

auto HenReloadBox::GetInfo() -> std::string {
    return i18n::get("hen_reload_info",
        "Reload kaiHEN without restarting the console.\n\n"
        "Running plugins will restart and Sphaira will close to the HOME Menu when the reload finishes."
    );
}

HenReloadBox::HenReloadBox(bool updated) {
    m_pos.w = BOX_WIDTH;
    m_pos.h = BOX_HEIGHT;
    m_pos.x = (SCREEN_WIDTH / 2.f) - (m_pos.w / 2.f);
    m_pos.y = (SCREEN_HEIGHT / 2.f) - (m_pos.h / 2.f);
    if (updated) {
        Start(updated);
    } else {
        SetupConfirm();
    }
}

void HenReloadBox::SetupConfirm() {
    const Vec4 left{m_pos.x, m_pos.y + CONTENT_HEIGHT, m_pos.w / 2.f, BUTTON_HEIGHT};
    const Vec4 right{left.x + left.w, left.y, left.w, left.h};
    m_entries.emplace_back("Reload kaiHEN"_i18n, left);
    m_entries.emplace_back("Cancel"_i18n, right);
    SetIndex(0);

    SetActions(
        std::make_pair(Button::LEFT, Action{[this](){
            SetIndex(0);
        }}),
        std::make_pair(Button::RIGHT, Action{[this](){
            SetIndex(1);
        }}),
        std::make_pair(Button::A, Action{[this](){
            HandleConfirm();
        }}),
        std::make_pair(Button::B, Action{[this](){
            SetPop();
        }})
    );
}

void HenReloadBox::SetupResult(bool exit_home) {
    m_stage = Stage::Result;
    m_result_exit_home = exit_home;
    m_entries.emplace_back(exit_home ? "Close to HOME Menu"_i18n : "OK"_i18n,
        Vec4{m_pos.x, m_pos.y + CONTENT_HEIGHT, m_pos.w, BUTTON_HEIGHT});
    SetIndex(0);

    SetAction(Button::A, Action{[this](){
        HandleResultConfirm();
    }});
    if (!exit_home) {
        SetAction(Button::B, Action{[this](){
            SetPop();
        }});
    }
}

void HenReloadBox::SetIndex(s64 index) {
    m_index = index;
    for (s64 i = 0; i < std::ssize(m_entries); i++) {
        m_entries[i].Selected(i == index);
    }
}

void HenReloadBox::HandleConfirm() {
    if (m_index) {
        SetPop();
        return;
    }
    Start(false);
}

void HenReloadBox::Start(bool updated) {
    m_stage = Stage::Busy;
    m_entries.clear();
    RemoveActions();
    hen_reload::Start(updated);
    if (const auto view = hen_reload::GetView(); view.phase == hen_reload::Phase::Result) {
        SetupResult(view.exit_home);
    }
}

void HenReloadBox::HandleResultConfirm() {
    if (m_result_exit_home) {
        App::ExitToHome();
        return;
    }
    SetPop();
}

auto HenReloadBox::Update(Controller* controller, TouchInfo* touch) -> void {
    Widget::Update(controller, touch);

    if (m_stage == Stage::Busy) {
        App::RequestActiveFrame();
        hen_reload::Poll();
        const auto view = hen_reload::GetView();
        if (view.phase == hen_reload::Phase::Result) {
            SetupResult(view.exit_home);
        }
        return;
    }

    if (touch->is_clicked) {
        for (s64 i = 0; i < std::ssize(m_entries); i++) {
            if (touch->in_range(m_entries[i].GetPos())) {
                SetIndex(i);
                FireAction(Button::A);
                break;
            }
        }
    }
}

// laid out as OptionBox, and as ProgressBox while it is busy.
auto HenReloadBox::Draw(NVGcontext* vg, Theme* theme) -> void {
    const auto view = hen_reload::GetView();
    const auto confirm = m_stage == Stage::Confirm;
    const auto busy = m_stage == Stage::Busy;
    const auto failed = m_stage == Stage::Result && !view.good;

    const auto title = confirm ? "Reload kaiHEN"_i18n : view.title;
    const auto body = confirm ? GetInfo() : view.text;

    constexpr float padding = 30.f;
    const auto center_x = m_pos.x + m_pos.w / 2.f;
    const auto text_x = m_pos.x + padding;
    const auto text_w = m_pos.w - padding * 2.f;

    gfx::dimBackground(vg);
    gfx::drawRect(vg, m_pos, theme->GetColour(ThemeEntryID_POPUP), 5.f);

    // only the text is clipped, the cursor is drawn around its button.
    nvgSave(vg);
    nvgIntersectScissor(vg, m_pos.x, m_pos.y, m_pos.w, busy ? m_pos.h : CONTENT_HEIGHT - 2.f);

    gfx::drawText(vg, center_x, m_pos.y + 28.f, 26.f,
        theme->GetColour(failed ? ThemeEntryID_ERROR : ThemeEntryID_TEXT), title.c_str(),
        NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
    nvgTextLineHeight(vg, 1.35f);
    gfx::drawTextBox(vg, text_x, m_pos.y + (busy ? 120.f : 78.f), 20.f, text_w,
        theme->GetColour(ThemeEntryID_TEXT), body.c_str(),
        (busy ? NVG_ALIGN_CENTER : NVG_ALIGN_LEFT) | NVG_ALIGN_TOP);

    if (busy) {
        constexpr float bar_w = 540.f;
        const Vec4 bar{center_x - bar_w / 2.f, m_pos.y + m_pos.h - 125.f, bar_w, 12.f};
        gfx::drawRect(vg, bar, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND), 5.f);
        if (view.fraction > 0.f) {
            gfx::drawRect(vg, bar.x, bar.y, bar.w * std::min(view.fraction, 1.f), bar.h,
                theme->GetColour(ThemeEntryID_PROGRESSBAR), 5.f);
        }
        if (view.locked) {
            gfx::drawTextBox(vg, text_x, bar.y + bar.h + 30.f, 18.f, text_w,
                theme->GetColour(ThemeEntryID_TEXT_INFO),
                "Do not turn off the console. The HOME button is locked."_i18n.c_str(),
                NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
        }
    }

    nvgRestore(vg);

    if (!busy) {
        gfx::drawRect(vg, m_pos.x, m_pos.y + CONTENT_HEIGHT - 2.f, m_pos.w, 2.f,
            theme->GetColour(ThemeEntryID_LINE_SEPARATOR));
        for (auto& entry : m_entries) {
            entry.Draw(vg, theme);
        }
    }
}

} // namespace sphaira::ui
