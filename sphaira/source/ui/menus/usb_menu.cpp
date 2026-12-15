#include "ui/menus/usb_menu.hpp"
#include "yati/yati.hpp"
#include "app.hpp"
#include "defines.hpp"
#include "log.hpp"
#ifdef ENABLE_LIBHAZE
#include "haze_helper.hpp"
#endif
#include "i18n.hpp"

#include "utils/thread.hpp"

#include <cstring>

namespace sphaira::ui::menu::usb {
namespace {

constexpr u64 CONNECTION_TIMEOUT = 3e+9;
constexpr u64 TRANSFER_TIMEOUT = 3e+9;
constexpr u64 FINISHED_TIMEOUT = 3e+9; // 3 seconds.

void thread_func(void* user) {
    static_cast<Transport*>(user)->ThreadFunction();
}

} // namespace

Transport::Transport(install::Menu& menu) : install::Transport{menu} {
    m_menu.SetStatus("USB");
    m_menu.SetIdleText("Waiting for connection..."_i18n);

#ifdef ENABLE_LIBHAZE
    m_was_mtp_enabled = libhaze::IsInit();
    if (m_was_mtp_enabled) {
        libhaze::Exit();
    }
#endif

    // 3 second timeout for transfers.
    m_usb_source = std::make_unique<yati::source::Usb>(TRANSFER_TIMEOUT);
    if (R_FAILED(m_usb_source->GetOpenResult())) {
        log_write("usb init open\n");
        m_state = State::Failed;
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

Transport::~Transport() {
    m_batch_cancelled = true;
    if (m_usb_source) {
        m_usb_source->SignalCancel();
    }
    m_stop_source.request_stop();

    // join any running install job before shutting down the usb thread/source.
    m_menu.CancelActiveJob();

    JoinWorker();

    // free usb source before re-enabling mtp.
    m_usb_source.reset();

#ifdef ENABLE_LIBHAZE
    if (m_was_mtp_enabled) {
        libhaze::Init();
    }
#endif
}

bool Transport::TryLeave() {
    const auto state = m_state.load();
    return state != State::Connected_StartingTransfer && state != State::Progress && state != State::Finishing;
}

void Transport::JoinWorker() {
    if (m_thread_started) {
        ueventSignal(&m_finish_event);
        threadWaitForExit(&m_thread);
        threadClose(&m_thread);
        m_thread_started = false;
    }
}

void Transport::OnCancelActiveJob() {
    m_batch_cancelled = true;
    if (m_usb_source) {
        m_usb_source->SignalCancel();
    }
    m_menu.CancelActiveJob();
}

void Transport::StartNextFile() {
    if (m_file_index >= m_names.size()) {
        m_menu.ClearBatchProgress();
        m_state = State::Finishing;
        ueventSignal(&m_finish_event);
        return;
    }

    m_menu.SetBatchProgress(m_file_index + 1, m_names.size());
    const auto index = static_cast<u32>(m_file_index);
    const auto file_name = m_names[m_file_index];
    auto config_override = yati::ConfigOverride{.defaults = yati::CaptureConfig()};

    m_menu.StartJob(file_name, [this, index, file_name, config_override = std::move(config_override)](auto pbox) mutable -> Result {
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
            m_menu.ClearBatchProgress();
            m_state = State::Stopped;
            ueventSignal(&m_finish_event);
            return;
        }

        m_file_index++;
        StartNextFile();
    });
}

void Transport::UpdateConnection() {
    if (m_usb_source && m_state != State::Failed) {
        UpdateUsbStatus();
    }
}

void Transport::Update() {
    const auto state = m_state.load();
    if (m_last_state == state) {
        return;
    }
    m_last_state = state;

    switch (state) {
        case State::None:
        case State::Connected_WaitForFileList:
            m_menu.SetStatus("USB  ·  " + (state == State::None
                ? "Waiting for connection..."_i18n : "Connected, waiting for file list..."_i18n));
            m_menu.SetIdleText("Select files in a USB installer on your computer and send them to the console."_i18n);
            break;

        case State::Failed:
            m_menu.SetIdleText("Failed to init usb, press B to exit..."_i18n);
            break;

        case State::Connected_StartingTransfer:
            m_state = State::Progress;
            m_file_index = 0;
            m_batch_cancelled = false;
            m_menu.SetIdleText("Waiting for files..."_i18n);
            StartNextFile();
            break;

        case State::Progress:
            break;

        case State::Finishing:
            m_menu.SetStatus("USB");
            break;

        case State::Done:
            m_menu.SetStatus("USB");
            m_menu.SetIdleText("Finished! Press B to exit..."_i18n);
            break;

        case State::Stopped:
            // After a transport failure the sender might still be blocked in
            // a file exchange. Disconnect rather than sending another packet
            // into an unknown protocol state.
            if (m_usb_source) {
                JoinWorker();
                m_usb_source.reset();
                m_menu.SetSubHeading("");
            }
            m_menu.SetStatus("USB");
            m_menu.SetIdleText("Transfer stopped, press B to exit..."_i18n);
            break;
    }
}

void Transport::ThreadFunction() {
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
