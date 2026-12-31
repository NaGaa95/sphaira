#pragma once

#include "kaihen.hpp"
#include "ui/sidebar.hpp"
#include <string>
#include <vector>

namespace sphaira::ui {

// the plugins of kaiHEN, only on Switch 2.
class PluginSidebar final : public Sidebar {
public:
    // says so instead if there are none.
    static void Show();

    explicit PluginSidebar(std::vector<kaihen::Plugin> plugins);

    auto Update(Controller* controller, TouchInfo* touch) -> void override;
    auto OnFocusGained() noexcept -> void override;

private:
    class Entry;

    void Toggle(kaihen::Plugin& plugin);
    void DisplayOptions(kaihen::Plugin& plugin);

    void Run(kaihen::Plugin& plugin, kaihen::PluginAction action);
    // follows the action, or what the plugins are doing when there is none.
    void Poll();
    void OnActionFinished(Result rc);

    auto GetStateText(const kaihen::Plugin& plugin) const -> std::string;

private:
    // the entries point into it, so it stays as it is.
    std::vector<kaihen::Plugin> m_plugins;

    // the one that kaihen is busy with.
    kaihen::Plugin* m_active{};
    kaihen::PluginAction m_action{};
    bool m_busy{};
    u64 m_next_poll{};
};

} // namespace sphaira::ui
