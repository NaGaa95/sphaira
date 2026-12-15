#include "ui/menus/ftp_menu.hpp"
#include "app.hpp"
#include "i18n.hpp"
#include "ftpsrv_helper.hpp"

#include <cstdio>

namespace sphaira::ui::menu::ftp {

Transport::Transport(install::Menu& menu) : stream::Transport{menu} {
    m_menu.SetStatus("FTP");
    if (!App::GetApp()->m_ftp_show_install.Get()) {
        m_menu.SetIdleText("FTP Options"_i18n + " · " + "Show install"_i18n + " · " + "Disabled"_i18n);
        return;
    }

    if (!ftpsrv::IsInit()) {
        m_started_ftp = ftpsrv::Init();
        if (!m_started_ftp) {
            m_menu.SetIdleText("Failed to start the server"_i18n);
            return;
        }
    }

    m_menu.SetIdleText("Drag'n'Drop (NSP, XCI, NSZ, XCZ, MSP) to the install folder"_i18n);
    ftpsrv::InitInstallMode(
        [this](const char* path){ return OnInstallStart(path); },
        [this](const void *buf, size_t size){ return OnInstallWrite(buf, size); },
        [this](){ (void)OnInstallClose(); }
    );
}

Transport::~Transport() {
    CancelInstallMode();
    if (m_started_ftp) {
        ftpsrv::Exit();
    }
}

void Transport::UpdateConnection() {
    if (!IsInstallModeActive()) {
        return;
    }

    const auto data = MenuBase::GetPolledData();
    if (!data.ip) {
        m_menu.SetStatus("FTP  ·  " + "Connection Type: None"_i18n);
        m_menu.SetSubHeading("");
        return;
    }

    char host[48];
    std::snprintf(host, sizeof(host), "%u.%u.%u.%u:%u", data.ip & 0xFF, (data.ip >> 8) & 0xFF,
        (data.ip >> 16) & 0xFF, data.ip >> 24, ftpsrv::GetPort());
    auto status = std::string{"FTP  ·  "} + host;
    if (!ftpsrv::IsAnon()) {
        status += "  ·  " + "Username:"_i18n + " " + ftpsrv::GetUser();
    }
    m_menu.SetStatus(std::move(status));
    m_menu.SetSubHeading(std::string{data.type == NifmInternetConnectionType_WiFi ? "Wi-Fi  ·  " : "Ethernet  ·  "} + host);
}

void Transport::OnDisableInstallMode() {
    ftpsrv::DisableInstallMode();
}

bool Transport::IsInstallModeActive() const {
    return ftpsrv::IsInstallModeEnabled();
}

} // namespace sphaira::ui::menu::ftp
