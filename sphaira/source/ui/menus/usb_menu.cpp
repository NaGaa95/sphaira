#include "ui/menus/usb_menu.hpp"
#include "yati/yati.hpp"
#include "app.hpp"
#include "defines.hpp"
#include "log.hpp"
#include "ui/nvg_util.hpp"
#include "i18n.hpp"

#include "utils/thread.hpp"

#include <cstring>

namespace sphaira::ui::menu::usb {
namespace {

constexpr u64 CONNECTION_TIMEOUT = 3e+9;
constexpr u64 TRANSFER_TIMEOUT = 3e+9;
constexpr u64 FINISHED_TIMEOUT = 3e+9; // 3 seconds.

void thread_func(void* user) {
    auto app = static_cast<Menu*>(user);
    app->ThreadFunction();
}

} // namespace

Menu::Menu(u32 flags) : install::Menu{"USB"_i18n, flags} {
    SetIdleText("Waiting for connection..."_i18n);

    // if mtp is enabled, disable it for now.
    m_was_mtp_enabled = App::GetMtpEnable();
    if (m_was_mtp_enabled) {
        App::Notify("Disable MTP for usb install"_i18n);
        App::SetMtpEnable(false);
    }

    // 3 second timeout for transfers.
    m_usb_source = std::make_unique<yati::source::Usb>(TRANSFER_TIMEOUT);
    if (R_FAILED(m_usb_source->GetOpenResult())) {
        log_write("usb init open\n");
        m_state = State::Failed;
        SetIdleText("Failed to init usb, press B to exit..."_i18n);
    }

    if (m_state != State::Failed) {
        utils::CreateThread(&m_thread, thread_func, this, 1024*32);
        threadStart(&m_thread);
        m_thread_started = true;
    }
}

Menu::~Menu() {
    m_batch_cancelled = true;
    if (m_usb_source) {
        m_usb_source->SignalCancel();
    }
    m_stop_source.request_stop();

    // join any running install job before shutting down the usb thread/source.
    CancelActiveJob();

    if (m_thread_started) {
        threadWaitForExit(&m_thread);
        threadClose(&m_thread);
    }

    // free usb source before re-enabling mtp.
    log_write("closing data!!!!\n");
    m_usb_source.reset();

    if (m_was_mtp_enabled) {
        App::Notify("Re-enabled MTP"_i18n);
        App::SetMtpEnable(true);
    }
}

void Menu::OnCancelActiveJob() {
    m_batch_cancelled = true;
    if (m_usb_source) {
        m_usb_source->SignalCancel();
    }
    CancelActiveJob();
}

void Menu::StartNextFile() {
    if (m_batch_cancelled || m_file_index >= m_names.size()) {
        ClearBatchProgress();
        m_state = State::Done;
        SetIdleText(m_batch_cancelled ? "Transfer stopped, press B to exit..."_i18n : "Finished! Press B to exit..."_i18n);
        return;
    }

    SetBatchProgress(m_file_index + 1, m_names.size());
    const auto index = static_cast<u32>(m_file_index);
    const auto file_name = m_names[m_file_index];

    StartJob(file_name, [this, index, file_name](auto pbox) -> Result {
        pbox->AddCancelEvent(m_usb_source->GetCancelEvent());
        ON_SCOPE_EXIT(pbox->RemoveCancelEvent(m_usb_source->GetCancelEvent()));

        s64 file_size{};
        R_TRY(m_usb_source->OpenFile(index, file_size));
        ON_SCOPE_EXIT(m_usb_source->CloseFile());

        // if we are doing s2s install, skip verifying the nca contents.
        yati::ConfigOverride config_override{};
        if (m_usb_source->IsStream()) {
            config_override.skip_nca_hash_verify = true;
            config_override.skip_rsa_header_fixed_key_verify = true;
            config_override.skip_rsa_npdm_fixed_key_verify = true;
        }

        pbox->SetTitle(file_name);
        const auto rc = yati::InstallFromSource(pbox, m_usb_source.get(), file_name, config_override, file_size);
        if (R_FAILED(rc) && (rc == Result_TransferCancelled || R_MODULE(rc) == Module_Usb || R_MODULE(rc) == Module_Libnx)) {
            m_usb_source->SignalCancel();
        }
        return rc;
    }, [this](Result rc) {
        const bool fatal_transport = m_batch_cancelled || rc == Result_TransferCancelled ||
            R_MODULE(rc) == Module_Usb || R_MODULE(rc) == Module_Libnx;
        if (fatal_transport) {
            if (m_usb_source) {
                m_usb_source->SignalCancel();
            }
            ClearBatchProgress();
            m_state = State::Done;
            SetIdleText("Transfer stopped, press B to exit..."_i18n);
            return;
        }

        m_file_index++;
        StartNextFile();
    });
}

void Menu::Update(Controller* controller, TouchInfo* touch) {
    install::Menu::Update(controller, touch);

    if (m_poll_ts.GetSeconds() >= 1) {
        m_poll_ts.Update();

        UsbState state{UsbState_Detached};
        usbDsGetState(&state);

        UsbDeviceSpeed speed{(UsbDeviceSpeed)UsbDeviceSpeed_None};
        usbDsGetSpeed(&speed);

        char buf[128];
        std::snprintf(buf, sizeof(buf), "State: %s | Speed: %s"_i18n.c_str(), i18n::get(GetUsbDsStateStr(state)).c_str(), i18n::get(GetUsbDsSpeedStr(speed)).c_str());
        SetSubHeading(buf);
    }

    switch (m_state.load()) {
        case State::None:
            SetIdleText("Waiting for connection..."_i18n);
            break;

        case State::Connected_WaitForFileList:
            SetIdleText("Connected, waiting for file list..."_i18n);
            break;

        case State::Failed:
            SetIdleText("Failed to init usb, press B to exit..."_i18n);
            break;

        case State::Connected_StartingTransfer:
            log_write("set to progress\n");
            m_state = State::Progress;
            m_file_index = 0;
            m_batch_cancelled = false;
            SetIdleText("Waiting for files..."_i18n);
            StartNextFile();
            break;

        case State::Progress:
        case State::Done:
            break;
    }
}

void Menu::ThreadFunction() {
    for (;;) {
        if (GetToken().stop_requested()) {
            break;
        }

        const auto rc = m_usb_source->IsUsbConnected(CONNECTION_TIMEOUT);
        if (rc == Result_UsbCancelled) {
            break;
        }

        // set connected status
        if (R_SUCCEEDED(rc)) {
            m_state = State::Connected_WaitForFileList;
        } else {
            m_state = State::None;
        }

        if (R_SUCCEEDED(rc)) {
            std::vector<std::string> names;
            if (R_SUCCEEDED(m_usb_source->WaitForConnection(CONNECTION_TIMEOUT, names))) {
                m_names = names;
                m_state = State::Connected_StartingTransfer;
                break;
            }
        }
    }
}

} // namespace sphaira::ui::menu::usb
