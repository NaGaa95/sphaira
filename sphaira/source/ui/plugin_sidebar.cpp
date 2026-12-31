#include "ui/plugin_sidebar.hpp"

#include "app.hpp"
#include "defines.hpp"
#include "i18n.hpp"
#include "ui/nvg_util.hpp"
#include "ui/option_box.hpp"

#include <functional>

namespace sphaira::ui {
namespace {

constexpr u64 STATE_POLL_NS = 1'000'000'000;
constexpr u64 ACTION_POLL_NS = 100'000'000;

auto IsStop(kaihen::PluginAction action) -> bool {
    return action == kaihen::PluginAction::Stop || action == kaihen::PluginAction::ForceStop;
}

auto GetInfo(const kaihen::Plugin& plugin) -> std::string {
    auto info = i18n::get("plugin_info",
        "When it is on, it starts with kaiHEN.\n\n"
        "Press \uE0E2 to start, stop or restart it only for now.");
    if (plugin.requires_reboot) {
        info += "\n\n" + "Restart the console to apply it."_i18n;
    }
    return info;
}

} // namespace

// its name with what it is doing below, and whether it starts with kaihen.
class PluginSidebar::Entry final : public SidebarEntryBase {
public:
    Entry(PluginSidebar& parent, kaihen::Plugin& plugin)
    : SidebarEntryBase{plugin.name, GetInfo(plugin)}
    , m_parent{parent}
    , m_plugin{plugin} {
        SetAction(Button::A, Action{"OK"_i18n, [this](){
            m_parent.Toggle(m_plugin);
        }});
        // without a hint, there is no room for it. the info says what it does.
        SetAction(Button::X, Action{[this](){
            m_parent.DisplayOptions(m_plugin);
        }});
    }

    void Draw(NVGcontext* vg, Theme* theme, const Vec4& root_pos, bool left) override {
        // one that isn't on the sd card is gone for good once it stops.
        if (!m_plugin.on_sd && m_plugin.state == kaihen::PluginState::Stopped) {
            SetHidden();
        }

        SidebarEntryBase::Draw(vg, theme, root_pos, left);

        constexpr float padding = 15.f;
        const auto text_x = m_pos.x + padding;
        const auto text_w = m_pos.w - padding * 3 - gfx::TOGGLE_RADIUS * 2;
        m_scolling_title.Draw(vg, HasFocus(), text_x, m_pos.y + 25.f, text_w, 20.f,
            NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE, theme->GetColour(ThemeEntryID_TEXT), m_title);
        gfx::drawText(vg, text_x, m_pos.y + 50.f, 16.f,
            theme->GetColour(ThemeEntryID_TEXT_INFO), m_parent.GetStateText(m_plugin).c_str(), NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        gfx::drawToggle(vg, theme, m_pos.x + m_pos.w - padding - gfx::TOGGLE_RADIUS, m_pos.y + m_pos.h / 2, m_plugin.enabled, m_plugin.on_sd);
    }

private:
    PluginSidebar& m_parent;
    kaihen::Plugin& m_plugin;
};

void PluginSidebar::Show() {
    auto plugins = kaihen::GetPlugins();
    if (plugins.empty()) {
        App::Notify("There are no plugins in /kaihen/plugins"_i18n);
        return;
    }
    App::Push<PluginSidebar>(std::move(plugins));
}

PluginSidebar::PluginSidebar(std::vector<kaihen::Plugin> plugins)
: Sidebar{"Plugins"_i18n, Side::LEFT}
, m_plugins{std::move(plugins)} {
    for (auto& e : m_plugins) {
        Add<Entry>(*this, e);
    }
}

auto PluginSidebar::Update(Controller* controller, TouchInfo* touch) -> void {
    Sidebar::Update(controller, touch);
    Poll();
}

auto PluginSidebar::OnFocusGained() noexcept -> void {
    Sidebar::OnFocusGained();
    m_next_poll = 0;
}

void PluginSidebar::Toggle(kaihen::Plugin& plugin) {
    if (m_busy) {
        return;
    }

    // there is nothing to change on the sd card, it can only be stopped.
    if (!plugin.on_sd) {
        Run(plugin, kaihen::PluginAction::Stop);
        return;
    }

    const auto enable = !plugin.enabled;
    if (R_FAILED(App::PushErrorBox(kaihen::SetPluginEnabled(plugin, enable), "Failed to change the plugin"_i18n))) {
        return;
    }
    plugin.enabled = enable;

    const auto stopped = plugin.state == kaihen::PluginState::Stopped;
    if (plugin.requires_reboot) {
        App::Notify("Restart the console to apply it."_i18n);
    } else if (enable && stopped) {
        Run(plugin, kaihen::PluginAction::Start);
    } else if (!enable && !stopped) {
        Run(plugin, kaihen::PluginAction::Stop);
    }
}

void PluginSidebar::DisplayOptions(kaihen::Plugin& plugin) {
    if (m_busy) {
        return;
    }

    auto options = std::make_unique<Sidebar>(plugin.name, Side::LEFT);
    ON_SCOPE_EXIT(App::Push(std::move(options)));

    if (plugin.state == kaihen::PluginState::Stopped) {
        options->Add<SidebarEntryCallback>("Start"_i18n, [this, &plugin](){
            Run(plugin, kaihen::PluginAction::Start);
        }, true, "Starts it now. This does not change whether it starts with kaiHEN."_i18n);
        return;
    }

    if (plugin.on_sd) {
        options->Add<SidebarEntryCallback>("Restart"_i18n, [this, &plugin](){
            Run(plugin, kaihen::PluginAction::Restart);
        }, true, "Starts it again, from the file that is on the microSD card now."_i18n);
    }

    options->Add<SidebarEntryCallback>("Stop"_i18n, [this, &plugin](){
        Run(plugin, kaihen::PluginAction::Stop);
    }, true, "Stops it now. This does not change whether it starts with kaiHEN."_i18n);
}

void PluginSidebar::Run(kaihen::Plugin& plugin, kaihen::PluginAction action) {
    m_active = &plugin;
    m_action = action;

    if (const auto rc = kaihen::RunPluginAction(plugin.name, action); R_FAILED(rc)) {
        OnActionFinished(rc);
        return;
    }
    m_busy = true;
    m_next_poll = 0;
}

void PluginSidebar::Poll() {
    if (m_busy) {
        App::RequestActiveFrame();
    }

    const auto now = armTicksToNs(armGetSystemTick());
    if (now < m_next_poll) {
        return;
    }
    m_next_poll = now + (m_busy ? ACTION_POLL_NS : STATE_POLL_NS);

    Result rc{};
    if (m_busy) {
        kaihen::PluginActionStatus status{};
        rc = kaihen::GetPluginActionStatus(status);
        if (R_SUCCEEDED(rc) && status.phase != kaihen::PluginActionPhase::Finished) {
            return;
        }
        rc = R_FAILED(rc) ? rc : status.result;
    }

    for (auto& e : m_plugins) {
        if (const auto state = kaihen::GetPluginState(e); state != e.state) {
            e.state = state;
            App::RequestActiveFrame();
        }
    }

    if (m_busy) {
        m_busy = false;
        OnActionFinished(rc);
    }
}

void PluginSidebar::OnActionFinished(Result rc) {
    const auto show = [this](const std::string& text) {
        App::Push<OptionBox>(m_active->name + "\n" + text, "OK"_i18n);
    };

    switch (rc) {
        case 0:
            break;
        case kaihen::Result_BadPluginFile:
            show("Its file is damaged. Copy it to the microSD card again."_i18n);
            break;
        case kaihen::Result_PluginExited:
            show("The plugin crashed or closed when it started."_i18n);
            break;
        case kaihen::Result_PluginBusy:
            show("kaiHEN is busy. Try again."_i18n);
            break;
        case kaihen::Result_PluginUnknown:
            show("Restart the console to be able to stop it."_i18n);
            break;
        case kaihen::Result_PluginStillRunning:
            // it was asked to close, and can have something to undo first.
            App::Push<OptionBox>(m_active->name + "\n" + "It is still closing. Force it to stop?"_i18n, "Back"_i18n, "Force stop"_i18n, 0, [this](auto op_index){
                if (op_index && *op_index) {
                    Run(*m_active, IsStop(m_action) ? kaihen::PluginAction::ForceStop : kaihen::PluginAction::ForceRestart);
                }
            });
            break;
        default:
            App::PushErrorBox(rc, IsStop(m_action) ? "Failed to stop the plugin"_i18n : "Failed to start the plugin"_i18n);
            break;
    }
}

auto PluginSidebar::GetStateText(const kaihen::Plugin& plugin) const -> std::string {
    if (m_busy && &plugin == m_active) {
        return IsStop(m_action) ? "Stopping"_i18n : "Starting"_i18n;
    }

    switch (plugin.state) {
        case kaihen::PluginState::Stopped: return "Stopped"_i18n;
        case kaihen::PluginState::Running: return "Running"_i18n;
        case kaihen::PluginState::Unknown: return "Unknown"_i18n;
        case kaihen::PluginState::Closing: return "Stopping"_i18n;
    }
    return {};
}

} // namespace sphaira::ui
