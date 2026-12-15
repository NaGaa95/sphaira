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
        ueventCreate(&m_finish_event, false);
        auto rc = utils::CreateThread(&m_thread, thread_func, this, 1024*32);
        if (R_SUCCEEDED(rc)) {
            rc = threadStart(&m_thread);
            if (R_FAILED(rc)) {
                threadClose(&m_thread);
            }
        }
        if (R_FAILED(rc)) {
            log_write("[USB] Failed to start install thread: 0x%X\n", R_VALUE(rc));
            m_state = State::Failed;
        } else {
            m_thread_started = true;
        }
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

    JoinWorker();

    // free usb source before re-enabling mtp.
    log_write("closing data!!!!\n");
    m_usb_source.reset();

    if (m_was_mtp_enabled) {
        App::Notify("Re-enabled MTP"_i18n);
        App::SetMtpEnable(true);
    }
}

void Menu::JoinWorker() {
    if (m_thread_started) {
        ueventSignal(&m_finish_event);
        threadWaitForExit(&m_thread);
        threadClose(&m_thread);
        m_thread_started = false;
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
    if (m_file_index >= m_names.size()) {
        ClearBatchProgress();
        m_state = State::Finishing;
        ueventSignal(&m_finish_event);
        return;
    }

    SetBatchProgress(m_file_index + 1, m_names.size());
    const auto index = static_cast<u32>(m_file_index);
    const auto file_name = m_names[m_file_index];
    auto config_override = yati::ConfigOverride{.defaults = yati::CaptureConfig()};

    StartJob(file_name, [this, index, file_name, config_override = std::move(config_override)](auto pbox) mutable -> Result {
        pbox->AddCancelEvent(m_usb_source->GetCancelEvent());
        ON_SCOPE_EXIT(pbox->RemoveCancelEvent(m_usb_source->GetCancelEvent()));

        s64 file_size{};
        R_TRY(m_usb_source->OpenFile(index, file_size));

        // if we are doing s2s install, skip verifying the nca contents.
        if (m_usb_source->IsStream()) {
            config_override.skip_nca_hash_verify = true;
            config_override.skip_rsa_header_fixed_key_verify = true;
            config_override.skip_rsa_npdm_fixed_key_verify = true;
        }

        pbox->SetTitle(file_name);
        const auto rc = yati::InstallFromSource(pbox, m_usb_source.get(), file_name, config_override, file_size);
        // Yati can return a different error than the failing USB read. Check
        // the transport itself before deciding whether the sender can continue.
        const auto read_rc = m_usb_source->GetTransportResult();
        if (read_rc != Result_UsbRemoteError) {
            R_TRY(read_rc);
        }
        R_TRY(pbox->ShouldExitResult());
        // Even if the package was invalid, finish the file exchange before
        // opening the next file. A failed close takes precedence over rc.
        R_TRY(m_usb_source->CloseFile());
        return R_FAILED(read_rc) ? read_rc : rc;
    }, [this](Result rc) {
        if (m_batch_cancelled || rc == Result_TransferCancelled || R_FAILED(m_usb_source->GetTransportResult())) {
            m_usb_source->SignalCancel();
            ClearBatchProgress();
            m_state = State::Stopped;
            ueventSignal(&m_finish_event);
            return;
        }

        m_file_index++;
        StartNextFile();
    });
}

void Menu::UpdateBackground() {
    install::Menu::UpdateBackground();

    if (m_usb_source && m_poll_ts.GetSeconds() >= 1) {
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
        case State::Finishing:
            break;

        case State::Done:
            SetIdleText("Finished! Press B to exit..."_i18n);
            break;

        case State::Stopped:
            // After a transport failure the sender might still be blocked in
            // a file exchange. Disconnect rather than sending another packet
            // into an unknown protocol state.
            if (m_usb_source) {
                JoinWorker();
                m_usb_source.reset();
                SetSubHeading("");
            }
            SetIdleText("Transfer stopped, press B to exit..."_i18n);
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
                // The UI starts each file; only resume protocol I/O once the
                // final file has been closed and the batch is ready to quit.
                waitSingle(waiterForUEvent(&m_finish_event), UINT64_MAX);
                if (!GetToken().stop_requested() && m_state == State::Finishing) {
                    const auto rc = m_usb_source->FinishBatch(FINISHED_TIMEOUT);
                    if (R_FAILED(rc)) {
                        log_write("[USB] CMD_QUIT failed: 0x%X\n", R_VALUE(rc));
                    }
                    m_state = R_SUCCEEDED(rc) ? State::Done : State::Stopped;
                }
                break;
            }
        }
    }
}

} // namespace sphaira::ui::menu::usb
