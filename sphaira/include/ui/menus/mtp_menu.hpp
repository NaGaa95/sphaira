#pragma once

#include "ui/menus/install_stream_menu_base.hpp"

namespace sphaira::ui::menu::mtp {

struct Transport final : stream::Transport {
    explicit Transport(install::Menu& menu);
    ~Transport() override;

    void UpdateConnection() override;
    void OnDisableInstallMode() override;
    bool IsInstallModeActive() const override;

private:
    bool m_started_mtp{};
};

} // namespace sphaira::ui::menu::mtp
