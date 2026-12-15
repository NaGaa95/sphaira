#pragma once

#include "ui/menus/install_stream_menu_base.hpp"

namespace sphaira::ui::menu::ftp {

struct Transport final : stream::Transport {
    explicit Transport(install::Menu& menu);
    ~Transport() override;

    void UpdateConnection() override;
    void OnDisableInstallMode() override;
    bool IsInstallModeActive() const override;

private:
    bool m_started_ftp{};
};

} // namespace sphaira::ui::menu::ftp
