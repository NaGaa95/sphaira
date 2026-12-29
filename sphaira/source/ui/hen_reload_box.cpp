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

HenReloadBox::HenReloadBox() {
    m_pos.w = BOX_WIDTH;
    m_pos.h = BOX_HEIGHT;
    m_pos.x = (SCREEN_WIDTH / 2.f) - (m_pos.w / 2.f);
    m_pos.y = (SCREEN_HEIGHT / 2.f) - (m_pos.h / 2.f);
    SetupConfirmActions();
}

void HenReloadBox::SetupConfirmActions() {
    RemoveActions();
    SetActions(
        std::make_pair(Button::LEFT, Action{[this](){
            m_confirm_cancel = false;
        }}),
        std::make_pair(Button::RIGHT, Action{[this](){
            m_confirm_cancel = true;
        }}),
        std::make_pair(Button::A, Action{[this](){
            HandleConfirm();
        }}),
        std::make_pair(Button::B, Action{[this](){
            SetPop();
        }})
    );
}

void HenReloadBox::SetupResultActions(bool exit_home) {
    RemoveActions();
    m_result_exit_home = exit_home;
    SetAction(Button::A, Action{[this](){
        HandleResultConfirm();
    }});
    if (!exit_home) {
        SetAction(Button::B, Action{[this](){
            SetPop();
        }});
    }
}

void HenReloadBox::HandleConfirm() {
    if (m_confirm_cancel) {
        SetPop();
        return;
    }
    m_stage = Stage::Busy;
    RemoveActions();
    hen_reload::Start();
    if (const auto view = hen_reload::GetView(); view.phase == hen_reload::Phase::Result) {
        m_stage = Stage::Result;
        SetupResultActions(view.exit_home);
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
            m_stage = Stage::Result;
            SetupResultActions(view.exit_home);
        }
        return;
    }

    if (!touch->is_clicked) {
        return;
    }

    if (m_stage == Stage::Confirm) {
        Vec4 left_btn{m_pos.x, m_pos.y + CONTENT_HEIGHT, m_pos.w / 2.f, BUTTON_HEIGHT};
        Vec4 right_btn{left_btn.x + left_btn.w, left_btn.y, left_btn.w, BUTTON_HEIGHT};
        if (touch->in_range(left_btn)) {
            m_confirm_cancel = false;
            HandleConfirm();
        } else if (touch->in_range(right_btn)) {
            m_confirm_cancel = true;
            HandleConfirm();
        }
    } else if (m_stage == Stage::Result) {
        Vec4 btn{m_pos.x, m_pos.y + CONTENT_HEIGHT, m_pos.w, BUTTON_HEIGHT};
        if (touch->in_range(btn)) {
            HandleResultConfirm();
        }
    }
}

auto HenReloadBox::Draw(NVGcontext* vg, Theme* theme) -> void {
    const auto view = hen_reload::GetView();

    gfx::dimBackground(vg);
    gfx::drawRect(vg, m_pos, theme->GetColour(ThemeEntryID_POPUP), 5.f);

    if (m_stage == Stage::Result) {
        const auto accent = view.good
            ? theme->GetColour(ThemeEntryID_PROGRESSBAR)
            : theme->GetColour(ThemeEntryID_ERROR);
        gfx::drawRect(vg, m_pos.x, m_pos.y, m_pos.w, 4.f, accent);
    }

    const float pad = 34.f;
    const float text_x = m_pos.x + pad;
    const float text_w = m_pos.w - pad * 2.f;

    const auto title = (m_stage == Stage::Confirm) ? "Reload kaiHEN"_i18n : view.title;
    const auto body = (m_stage == Stage::Confirm) ? GetInfo() : view.text;

    nvgSave(vg);
    nvgIntersectScissor(vg, m_pos.x, m_pos.y, m_pos.w, m_pos.h);

    gfx::drawText(vg, text_x, m_pos.y + 42.f, 26.f, theme->GetColour(ThemeEntryID_TEXT), title.c_str(),
                  NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
    nvgTextLineHeight(vg, 1.35f);
    gfx::drawTextBox(vg, text_x, m_pos.y + 88.f, 20.f, text_w,
                     theme->GetColour(ThemeEntryID_TEXT_INFO), body.c_str(),
                     NVG_ALIGN_LEFT | NVG_ALIGN_TOP);

    if (m_stage == Stage::Confirm) {
        gfx::drawRect(vg, m_pos.x, m_pos.y + CONTENT_HEIGHT - 2.f, m_pos.w, 2.f,
                      theme->GetColour(ThemeEntryID_LINE_SEPARATOR));

        const Vec4 left_btn{m_pos.x, m_pos.y + CONTENT_HEIGHT, m_pos.w / 2.f, BUTTON_HEIGHT};
        const Vec4 right_btn{left_btn.x + left_btn.w, left_btn.y, left_btn.w, BUTTON_HEIGHT};
        const std::string labels[2] = { "Reload kaiHEN"_i18n, "Cancel"_i18n };
        const Vec4 btns[2] = { left_btn, right_btn };
        for (int i = 0; i < 2; i++) {
            const bool sel = (i == 1) == m_confirm_cancel;
            if (sel) {
                gfx::drawRectOutline(vg, theme, 4.f, btns[i]);
            }
            gfx::drawText(vg, btns[i].x + btns[i].w / 2.f, btns[i].y + btns[i].h / 2.f, 26.f,
                          theme->GetColour(sel ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT),
                          labels[i].c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        }
    } else if (m_stage == Stage::Busy) {
        const Vec4 bar{text_x, m_pos.y + m_pos.h - 92.f, text_w, 16.f};
        gfx::drawRect(vg, bar, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND), 6.f);
        if (view.fraction > 0.f) {
            const float f = std::clamp(view.fraction, 0.f, 1.f);
            gfx::drawRect(vg, bar.x, bar.y, bar.w * f, bar.h,
                          theme->GetColour(ThemeEntryID_PROGRESSBAR), 6.f);
        }
        if (view.locked) {
            gfx::drawText(vg, m_pos.x + m_pos.w / 2.f, m_pos.y + m_pos.h - 36.f, 18.f,
                          theme->GetColour(ThemeEntryID_TEXT_INFO),
                          "Do not turn off the console. The HOME button is locked."_i18n.c_str(),
                          NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        }
    } else if (m_stage == Stage::Result) {
        gfx::drawRect(vg, m_pos.x, m_pos.y + CONTENT_HEIGHT - 2.f, m_pos.w, 2.f,
                      theme->GetColour(ThemeEntryID_LINE_SEPARATOR));

        const Vec4 btn{m_pos.x, m_pos.y + CONTENT_HEIGHT, m_pos.w, BUTTON_HEIGHT};
        gfx::drawRectOutline(vg, theme, 4.f, btn);
        const auto label = m_result_exit_home ? "Close to HOME Menu"_i18n : "OK"_i18n;
        gfx::drawText(vg, btn.x + btn.w / 2.f, btn.y + btn.h / 2.f, 26.f,
                      theme->GetColour(ThemeEntryID_TEXT_SELECTED), label.c_str(),
                      NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    }

    nvgRestore(vg);
}

} // namespace sphaira::ui
