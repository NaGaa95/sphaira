#include "ui/menus/mtp_menu.hpp"
#include "app.hpp"
#include "i18n.hpp"
#include "haze_helper.hpp"

namespace sphaira::ui::menu::mtp {

Transport::Transport(install::Menu& menu) : stream::Transport{menu} {
    m_menu.SetStatus("MTP");
    if (!App::GetApp()->m_mtp_show_install.Get()) {
        m_menu.SetIdleText("MTP Options"_i18n + " · " + "Show install"_i18n + " · " + "Disabled"_i18n);
        return;
    }

    if (!libhaze::IsInit()) {
        m_started_mtp = libhaze::Init();
        if (!m_started_mtp) {
            m_menu.SetIdleText("Failed to start the server"_i18n);
            return;
        }
    }

    m_menu.SetIdleText("Drag'n'Drop (NSP, XCI, NSZ, XCZ, MSP) to the install folder"_i18n);
    libhaze::InitInstallMode(
        [this](const char* path){ return OnInstallStart(path); },
        [this](const void *buf, size_t size){ return OnInstallWrite(buf, size); },
        [this](){ return OnInstallClose(); }
    );
}

Transport::~Transport() {
    CancelInstallMode();
    if (m_started_mtp) {
        libhaze::Exit();
    }
}

void Transport::UpdateConnection() {
    if (IsInstallModeActive()) {
        m_menu.SetStatus("MTP  ·  " + UpdateUsbStatus());
    }
}

void Transport::OnDisableInstallMode() {
    libhaze::DisableInstallMode();
}

bool Transport::IsInstallModeActive() const {
    return libhaze::IsInstallModeEnabled();
}

} // namespace sphaira::ui::menu::mtp
