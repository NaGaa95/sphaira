#include "ui/menus/install_dashboard_base.hpp"
#include "ui/menus/ftp_menu.hpp"
#include "ui/menus/mtp_menu.hpp"
#include "ui/menus/usb_menu.hpp"
#include "usb/usbds.hpp"
#include "app.hpp"
#include "defines.hpp"
#include "i18n.hpp"
#include "ui/nvg_util.hpp"
#include "ui/option_box.hpp"
#include "utils/utils.hpp"

#include <algorithm>
#include <cstdio>

namespace sphaira::ui::menu::install {
namespace {

constexpr s64 MAX_LOG_ENTRIES = 500;
constexpr float STATUS_PANEL_H = 140.f;
constexpr float PANEL_GAP = 15.f;
constexpr float LOG_ROW_H = 38.f;

struct Tab {
    const char* label;
    std::unique_ptr<Transport> (*create)(Menu&);
};

template<typename T>
auto CreateTransport(Menu& menu) -> std::unique_ptr<Transport> {
    return std::make_unique<T>(menu);
}

constexpr Tab TABS[] = {
#ifdef ENABLE_FTPSRV
    {"FTP", CreateTransport<ftp::Transport>},
#endif
#ifdef ENABLE_LIBHAZE
    {"MTP", CreateTransport<mtp::Transport>},
#endif
    {"USB", CreateTransport<usb::Transport>},
};

constexpr auto TAB_COUNT = std::size(TABS);
constexpr float CONTENT_Y = TAB_COUNT > 1 ? 170.f : 100.f;
constexpr Vec4 CONTENT{40.f, CONTENT_Y, 1200.f, 630.f - CONTENT_Y};

auto TabRect(size_t index) -> Vec4 {
    constexpr float width = 280.f;
    return {(SCREEN_WIDTH - width * TAB_COUNT) / 2.f + index * width, 100.f, width, 55.f};
}

auto MakeLogPanelRect(const Vec4& content) -> Vec4 {
    return {
        content.x,
        content.y + STATUS_PANEL_H + PANEL_GAP,
        content.w,
        std::max(120.f, content.h - STATUS_PANEL_H - PANEL_GAP),
    };
}

auto FormatDetail(Result rc, double elapsed) -> std::string {
    char buf[64];
    if (R_SUCCEEDED(rc)) {
        std::snprintf(buf, sizeof(buf), "%.1fs", elapsed);
        return buf;
    }

    std::snprintf(buf, sizeof(buf), "%s 0x%X", "Error"_i18n.c_str(), R_VALUE(rc));
    return buf;
}

void DrawCenteredMessage(NVGcontext* vg, const Vec4& area, float font_size, const NVGcolor& colour, const std::string& text) {
    if (text.empty()) {
        return;
    }

    float bounds[4]{};
    nvgFontSize(vg, font_size);
    gfx::textBounds(vg, 0.f, 0.f, bounds, text.c_str());

    const float text_w = bounds[2] - bounds[0];
    if (text_w <= area.w - 32.f) {
        gfx::drawText(vg, area.x + area.w / 2.f, area.y + area.h / 2.f, font_size, colour, text.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        return;
    }

    const float box_w = std::max(60.f, area.w - 40.f);
    nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
    nvgTextBoxBounds(vg, area.x + 20.f, 0.f, box_w, text.c_str(), nullptr, bounds);
    const float box_h = std::max(font_size, bounds[3] - bounds[1]);
    gfx::drawTextBox(vg, area.x + 20.f, area.y + (area.h - box_h) * 0.5f, font_size, box_w, colour, text.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
}

} // namespace

auto Transport::UpdateUsbStatus() -> std::string {
    UsbState state{UsbState_Detached};
    usbDsGetState(&state);
    UsbDeviceSpeed speed{(UsbDeviceSpeed)UsbDeviceSpeed_None};
    usbDsGetSpeed(&speed);

    const auto status = i18n::get(GetUsbDsStateStr(state));
    char buf[128];
    std::snprintf(buf, sizeof(buf), "State: %s | Speed: %s"_i18n.c_str(),
        status.c_str(), i18n::get(GetUsbDsSpeedStr(speed)).c_str());
    m_menu.SetSubHeading(buf);
    return status;
}

Menu::Menu(u32 flags) : MenuBase{"Install"_i18n, flags} {
    if (App::AcquireScreenToggle()) {
        m_screen_toggle_enabled = true;
    }
    App::SetAutoSleepDisabled(true);

    const Vec4 log_panel = MakeLogPanelRect(CONTENT);
    const s64 page = std::max<s64>(1, static_cast<s64>((log_panel.h - 60.f) / LOG_ROW_H));
    const float list_h = LOG_ROW_H * static_cast<float>(page);
    const Vec4 list_pos{log_panel.x + 12.f, log_panel.y + 50.f, log_panel.w - 38.f, list_h + 4.f};
    const Vec4 first_row{log_panel.x + 16.f, log_panel.y + 52.f, log_panel.w - 46.f, LOG_ROW_H};

    m_list = std::make_unique<ui::List>(1, page, list_pos, first_row);
    m_list->SetScrollBarPos(log_panel.x + log_panel.w - 18.f, log_panel.y + 52.f, list_h);

#ifdef ENABLE_LIBHAZE
    SelectTab(TAB_COUNT - 2);
#else
    SelectTab(TAB_COUNT - 1);
#endif

    SetAction(Button::B, Action{"Back"_i18n, [this](){
        if (!m_transport->CanDismiss()) {
            return;
        }
        if (IsJobActive()) {
            App::Push<OptionBox>("Are you sure you wish to cancel?"_i18n, "No"_i18n, "Yes"_i18n, 1, [this](auto op_index){
                if (op_index && *op_index && m_transport->CanDismiss()) {
                    if (IsJobActive()) {
                        m_transport->OnCancelActiveJob();
                    }
                    SetPop();
                }
            });
        } else {
            SetPop();
        }
    }});

    SetAction(Button::X, Action{"Options"_i18n, [this](){
        App::DisplayInstallOptions(false);
    }});

    RefreshActions();
}

Menu::~Menu() {
    m_transport.reset();
    CancelActiveJob();

    if (m_screen_toggle_enabled) {
        App::ReleaseScreenToggle();
        m_screen_toggle_enabled = false;
    }

    App::SetAutoSleepDisabled(false);
}

void Menu::SelectTab(size_t index) {
    if (m_transport) {
        if (index == m_tab || IsJobActive() || !m_transport->TryLeave()) {
            return;
        }
        m_transport.reset();
        App::PlaySoundEffect(SoundEffect::Focus);
    }

    m_tab = index;
    ClearBatchProgress();
    SetSubHeading("");
    m_status.clear();
    m_idle_text.clear();
    m_transport = TABS[index].create(*this);
    m_transport->UpdateConnection();
    m_poll_ts.Update();
    App::RequestActiveFrame();
}

void Menu::SetStatus(std::string text) {
    if (m_status != text) {
        m_status = std::move(text);
        App::RequestActiveFrame();
    }
}

void Menu::SetIdleText(std::string text) {
    if (m_idle_text != text) {
        m_idle_text = std::move(text);
        App::RequestActiveFrame();
    }
}

void Menu::SetBatchProgress(size_t current, size_t total) {
    if (m_batch_current != current || m_batch_total != total) {
        m_batch_current = current;
        m_batch_total = total;
        App::RequestActiveFrame();
    }
}

void Menu::ClearBatchProgress() {
    m_batch_current = 0;
    m_batch_total = 0;
}

void Menu::StartJob(const std::string& name, ProgressBoxCallback callback, std::function<void(Result)> on_done) {
    CancelActiveJob();

    SetTitleSubHeading(App::GetInstallSdEnable() ? "microSD card"_i18n : "System memory"_i18n);
    m_active_name = name;
    m_active_done = std::move(on_done);
    m_active_result = 0;
    m_job_start_ts.Update();

    // Kept off the widget stack (like InstallQueue) so the dashboard stays interactive.
    m_active_box = std::make_unique<ProgressBox>(
        0, "Installing "_i18n, name, std::move(callback),
        [this](Result rc) {
            m_active_result = rc;
        },
        ProgressBoxOption::None
    );

    RefreshActions();
    App::RequestActiveFrame();
}

void Menu::CancelActiveJob() {
    if (!m_active_box) {
        return;
    }

    m_active_box->RequestExit();
    m_active_done = {};
    m_active_box.reset();
    m_active_name.clear();
    m_active_result = 0;
    RefreshActions();
    App::RequestActiveFrame();
}

void Menu::PollActiveJob() {
    if (!m_active_box || !m_active_box->ShouldExit()) {
        return;
    }

    const auto name = std::move(m_active_name);
    const auto elapsed = m_job_start_ts.GetSecondsD();
    auto done = std::move(m_active_done);

    m_active_name.clear();
    m_active_done = {};
    m_active_box.reset();
    const Result rc = m_active_result;

    if (R_SUCCEEDED(rc)) {
        m_ok_count++;
        App::Notify(i18n::Reorder("Installed ", name));
    } else {
        m_fail_count++;
        char buf[32];
        std::snprintf(buf, sizeof(buf), " (0x%X)", R_VALUE(rc));
        App::Notify("Install failed!"_i18n + " " + name + buf);
    }

    if (static_cast<s64>(m_log.size()) >= MAX_LOG_ENTRIES) {
        m_log.erase(m_log.begin());
    }
    m_log.push_back(LogEntry{TABS[m_tab].label, name, FormatDetail(rc, elapsed), rc});

    const auto count = static_cast<s64>(m_log.size());
    const auto page = m_list->GetPage();
    m_list->SetYoff(count > page ? (count - page) * m_list->GetMaxY() : 0.f);
    SetIndex(count - 1);
    App::RequestActiveFrame();

    if (done) {
        done(rc);
    }
}

void Menu::UpdateBackground() {
    PollActiveJob();
    m_transport->Update();
    if (m_poll_ts.GetSeconds() >= 1) {
        m_transport->UpdateConnection();
        m_poll_ts.Update();
    }
}

void Menu::Update(Controller* controller, TouchInfo* touch) {
    MenuBase::Update(controller, touch);

    if (TAB_COUNT > 1 && !IsJobActive()) {
        if (controller->GotDown(Button::L)) {
            SelectTab((m_tab + TAB_COUNT - 1) % TAB_COUNT);
        } else if (controller->GotDown(Button::R)) {
            SelectTab((m_tab + 1) % TAB_COUNT);
        } else if (touch->is_clicked) {
            for (size_t i = 0; i < TAB_COUNT; ++i) {
                if (touch->in_range(TabRect(i))) {
                    SelectTab(i);
                    return;
                }
            }
        }
    }

    if (!m_log.empty()) {
        m_list->OnUpdate(controller, touch, m_index, m_log.size(), [this](bool touch_click, auto i) {
            if (touch_click && m_index == i) {
                FireAction(Button::A);
            } else {
                App::PlaySoundEffect(SoundEffect::Focus);
                SetIndex(i);
            }
        });
    }
}

void Menu::DrawTabs(NVGcontext* vg, Theme* theme) {
    for (size_t i = 0; i < TAB_COUNT; ++i) {
        const auto rect = TabRect(i);
        const bool selected = i == m_tab;
        const auto colour = theme->GetColour(selected ? ThemeEntryID_TEXT_SELECTED :
            IsJobActive() ? ThemeEntryID_TEXT_INFO : ThemeEntryID_TEXT);
        gfx::drawRect(vg, rect, theme->GetColour(selected ? ThemeEntryID_SELECTED_BACKGROUND : ThemeEntryID_POPUP));
        if (selected) {
            gfx::drawRect(vg, rect.x, rect.y + rect.h - 4.f, rect.w, 4.f, colour);
        }
        gfx::drawText(vg, rect.x + rect.w / 2.f, rect.y + rect.h / 2.f, 21.f, colour,
            TABS[i].label, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    }
}

void Menu::DrawStatusCard(NVGcontext* vg, Theme* theme, const Vec4& panel) {
    gfx::drawRect(vg, panel, theme->GetColour(ThemeEntryID_POPUP), 5.f);

    if (!m_active_box) {
        DrawCenteredMessage(vg, {panel.x, panel.y + 12.f, panel.w, 60.f}, 23.f, theme->GetColour(ThemeEntryID_TEXT), m_status);
        DrawCenteredMessage(vg, {panel.x, panel.y + 68.f, panel.w, 62.f}, 18.f, theme->GetColour(ThemeEntryID_TEXT_INFO), m_idle_text);
        return;
    }

    App::RequestActiveFrame();
    const auto snap = m_active_box->GetSnapshot(vg);
    const auto& title = snap.title.empty() ? m_active_name : snap.title;

    float content_x = panel.x + 24.f;
    if (snap.image > 0) {
        gfx::drawImage(vg, panel.x + 22.f, panel.y + 22.f, 96.f, 96.f, snap.image, gfx::ICON_RADIUS);
        content_x = panel.x + 136.f;
    }

    const float right_x = panel.x + panel.w - 24.f;
    float title_w = std::max(80.f, right_x - content_x);

    if (m_batch_total > 1) {
        char batch[32];
        std::snprintf(batch, sizeof(batch), "[%zu/%zu]", m_batch_current, m_batch_total);
        float bounds[4]{};
        nvgFontSize(vg, 17.f);
        gfx::textBounds(vg, 0.f, 0.f, bounds, batch);
        const float batch_w = std::max(0.f, bounds[2] - bounds[0]);
        title_w = std::max(60.f, title_w - batch_w - 14.f);
        gfx::drawText(vg, right_x, panel.y + 18.f, 17.f, theme->GetColour(ThemeEntryID_TEXT_INFO), batch, NVG_ALIGN_RIGHT | NVG_ALIGN_TOP);
    }

    m_scroll_title.Draw(vg, true, content_x, panel.y + 16.f, title_w, 22.f,
        NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT), title);

    if (!snap.transfer.empty()) {
        m_scroll_transfer.Draw(vg, true, content_x, panel.y + 46.f, std::max(80.f, right_x - content_x), 17.f,
            NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT_INFO), snap.transfer);
    }

    const float prog_y = panel.y + 82.f;
    const float prog_h = 12.f;
    const float prog_x = content_x + 38.f;
    const float prog_w = std::max(80.f, right_x - prog_x - 62.f);
    const Vec4 prog_bar{prog_x, prog_y, prog_w, prog_h};

    gfx::drawSpinner(vg, theme, content_x + 13.f, prog_y + prog_h * 0.5f, 12.f, armTicksToNs(armGetSystemTick()) / 1e+9);
    gfx::drawRect(vg, prog_bar, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND), 5.f);

    if (snap.size > 0) {
        const float ratio = std::clamp<float>(static_cast<float>(snap.offset) / static_cast<float>(snap.size), 0.f, 1.f);
        const u32 percentage = static_cast<u32>(ratio * 100.0f);
        gfx::drawRect(vg, prog_bar.x, prog_bar.y, ratio * prog_bar.w, prog_bar.h, theme->GetColour(ThemeEntryID_PROGRESSBAR), 5.f);
        gfx::drawTextArgs(vg, prog_bar.x + prog_bar.w + 14.f, prog_y + prog_h * 0.5f, 18.f,
            NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE, theme->GetColour(ThemeEntryID_TEXT), "%u%%", percentage);

        const float stats_cx = (content_x + right_x) * 0.5f;
        if (snap.speed > 0) {
            const auto eta = ProgressBox::FormatEta(snap.size - snap.offset, snap.speed);
            gfx::drawTextArgs(vg, stats_cx, prog_y + prog_h + 14.f, 16.f,
                NVG_ALIGN_CENTER | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT_INFO),
                "%s (%s)", eta.c_str(), utils::formatSizeNetwork(snap.speed).c_str());
        } else {
            gfx::drawTextArgs(vg, stats_cx, prog_y + prog_h + 14.f, 16.f,
                NVG_ALIGN_CENTER | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT_INFO),
                "%s / %s", utils::formatSizeStorage(snap.offset).c_str(), utils::formatSizeStorage(snap.size).c_str());
        }
    } else {
        gfx::drawTextArgs(vg, prog_bar.x + prog_bar.w + 14.f, prog_y + prog_h * 0.5f, 18.f,
            NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE, theme->GetColour(ThemeEntryID_TEXT_INFO), "...");
    }
}

void Menu::DrawLogPanel(NVGcontext* vg, Theme* theme, const Vec4& panel) {
    gfx::drawRect(vg, panel, theme->GetColour(ThemeEntryID_POPUP), 5.f);

    gfx::drawText(vg, panel.x + 22.f, panel.y + 14.f, 20.f, theme->GetColour(ThemeEntryID_TEXT), "Session Log"_i18n.c_str());
    gfx::drawTextArgs(vg, panel.x + panel.w - 22.f, panel.y + 16.f, 18.f,
        NVG_ALIGN_RIGHT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT_INFO),
        "Installed: %zu  |  Failed: %zu"_i18n.c_str(), m_ok_count, m_fail_count);
    gfx::drawRect(vg, panel.x + 15.f, panel.y + 44.f, panel.w - 30.f, 1.f, theme->GetColour(ThemeEntryID_LINE_SEPARATOR));

    if (m_log.empty()) {
        DrawCenteredMessage(vg, {panel.x, panel.y + 48.f, panel.w, panel.h - 48.f}, 20.f, theme->GetColour(ThemeEntryID_TEXT_INFO), "Waiting for files..."_i18n);
        return;
    }

    constexpr float row_pad = 14.f;
    m_list->Draw(vg, theme, m_log.size(), [this](auto* vg, auto* theme, const auto& v, auto i) {
        const auto& [x, y, w, h] = v;
        const auto& entry = m_log[static_cast<size_t>(i)];

        auto text_id = ThemeEntryID_TEXT;
        if (m_index == i) {
            text_id = ThemeEntryID_TEXT_SELECTED;
            gfx::drawRectOutline(vg, theme, 4.f, v);
        } else if (i != static_cast<s64>(m_log.size()) - 1) {
            gfx::drawRect(vg, x, y + h, w, 1.f, theme->GetColour(ThemeEntryID_LINE_SEPARATOR));
        }

        const bool ok = R_SUCCEEDED(entry.rc);
        const char* icon = ok ? "\uE14B" : "\uE140";
        const auto status_colour = theme->GetColour(ok ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_ERROR);
        gfx::drawText(vg, x + row_pad, y + h * 0.5f, 21.f, icon, nullptr, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE, status_colour);

        constexpr float detail_w = 240.f;
        const float method_x = x + w - row_pad - detail_w - 48.f;
        gfx::drawText(vg, method_x, y + h * 0.5f, 17.f, theme->GetColour(ThemeEntryID_TEXT_INFO),
            entry.method, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

        const float name_x = x + row_pad + 32.f;
        const float name_w = method_x - name_x - 52.f;
        m_scroll_row_name.Draw(vg, m_index == i, name_x, y + h * 0.5f, name_w, 19.f,
            NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE, theme->GetColour(text_id), entry.name);

        nvgSave(vg);
        nvgIntersectScissor(vg, x + w - row_pad - detail_w - 2.f, y, detail_w + 4.f, h);
        gfx::drawText(vg, x + w - row_pad, y + h * 0.5f, 17.f,
            ok ? theme->GetColour(ThemeEntryID_TEXT_INFO) : status_colour,
            entry.detail.c_str(), NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
        nvgRestore(vg);
    });
}

void Menu::Draw(NVGcontext* vg, Theme* theme) {
    if (!IsJobActive()) {
        SetTitleSubHeading(App::GetInstallSdEnable() ? "microSD card"_i18n : "System memory"_i18n);
    }
    MenuBase::Draw(vg, theme);
    if (TAB_COUNT > 1) {
        DrawTabs(vg, theme);
    }

    const Vec4 status_panel{CONTENT.x, CONTENT.y, CONTENT.w, STATUS_PANEL_H};
    const Vec4 log_panel = MakeLogPanelRect(CONTENT);

    DrawStatusCard(vg, theme, status_panel);
    DrawLogPanel(vg, theme, log_panel);
}

void Menu::SetIndex(s64 index) {
    if (m_log.empty()) {
        m_index = 0;
        m_list->SetYoff(0);
    } else {
        m_index = std::clamp<s64>(index, 0, static_cast<s64>(m_log.size()) - 1);
        if (!m_index) {
            m_list->SetYoff(0);
        }
    }

    RefreshActions();
}

void Menu::RefreshActions() {
    if (IsJobActive()) {
        if (m_screen_toggle_enabled) {
            SetAction(Button::Y, Action{"Screen Off"_i18n, [](){
                App::SetScreenDisabled(true);
            }});
        } else {
            RemoveAction(Button::Y);
        }
    } else if (!m_log.empty()) {
        SetAction(Button::Y, Action{"Clear finished"_i18n, [this](){
            m_log.clear();
            m_ok_count = 0;
            m_fail_count = 0;
            SetIndex(0);
        }});
    } else {
        RemoveAction(Button::Y);
    }

    if (!m_log.empty() && R_FAILED(m_log[static_cast<size_t>(m_index)].rc)) {
        SetAction(Button::A, Action{"Details"_i18n, [this](){
            const auto& entry = m_log[static_cast<size_t>(m_index)];
            App::PushErrorBox(entry.rc, entry.name);
        }});
    } else {
        RemoveAction(Button::A);
    }
}

} // namespace sphaira::ui::menu::install
