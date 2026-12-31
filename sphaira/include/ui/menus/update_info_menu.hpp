#pragma once

#include "i18n.hpp"
#include "ui/menus/menu_base.hpp"
#include "ui/nvg_util.hpp"
#include "ui/scrollable_text.hpp"

#include <functional>
#include <memory>
#include <string>

namespace sphaira::ui::menu {

// the changelog of a version, which can be installed from it.
class UpdateInfoMenu final : public MenuBase {
public:
    UpdateInfoMenu(const std::string& title, std::string version, std::string notes, bool update_available, std::function<void()> on_update)
    : MenuBase{title, MenuFlag_None}
    , m_version{std::move(version)}
    , m_update_available{update_available}
    , m_on_update{std::move(on_update)} {
        SetAction(Button::B, Action{"Back"_i18n, [this](){ SetPop(); }});
        if (m_update_available) {
            SetAction(Button::A, Action{"Update Now"_i18n, [this](){
                if (m_on_update) {
                    m_on_update();
                }
            }});
        }
        m_notes = std::make_unique<ScrollableText>(notes, 0.f, 205.f, 385.f, 1000.f, 20.f);
        SetTitleSubHeading(m_version.empty() ? "v" APP_DISPLAY_VERSION : m_version);
    }

    auto GetShortTitle() const -> const char* override { return "Update"; }

    void Update(Controller* controller, TouchInfo* touch) override {
        MenuBase::Update(controller, touch);
        m_notes->Update(controller, touch);
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        MenuBase::Draw(vg, theme);
        const auto status = m_update_available ? "New version available"_i18n : "You are already on the latest version."_i18n;
        gfx::drawText(vg, 110.f, 125.f, 25.f, theme->GetColour(ThemeEntryID_TEXT), status.c_str(), NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        gfx::drawText(vg, 110.f, 166.f, 20.f, theme->GetColour(ThemeEntryID_TEXT_INFO), "Changelog"_i18n.c_str(), NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        gfx::drawRect(vg, 110.f, 187.f, 1040.f, 1.f, theme->GetColour(ThemeEntryID_LINE_SEPARATOR));
        m_notes->Draw(vg, theme);
    }

private:
    std::string m_version;
    bool m_update_available{};
    std::function<void()> m_on_update;
    std::unique_ptr<ScrollableText> m_notes;
};

} // namespace sphaira::ui::menu
