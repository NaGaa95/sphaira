#pragma once

#include "ui/menus/install_dashboard_base.hpp"
#include "yati/source/usb.hpp"

namespace sphaira::ui::menu::usb {

enum class State {
    // not connected.
    None,
    // just connected, waiting for file list.
    Connected_WaitForFileList,
    // just connected, starts the transfer.
    Connected_StartingTransfer,
    // set whilst transfer is in progress.
    Progress,
    // waiting for the sender to acknowledge CMD_QUIT.
    Finishing,
    // set when the transfer is finished.
    Done,
    Stopped,
    // failed to connect.
    Failed,
};

struct Menu final : install::Menu {
    Menu(u32 flags);
    ~Menu();

    auto GetShortTitle() const -> const char* override { return "USB"; };
    void UpdateBackground() override;

    void ThreadFunction();

protected:
    void OnCancelActiveJob() override;
    bool CanDismiss() const override { return m_state != State::Finishing; }

private:
    void StartNextFile();
    void JoinWorker();

private:
    std::unique_ptr<yati::source::Usb> m_usb_source{};
    bool m_was_mtp_enabled{};

    Thread m_thread{};
    UEvent m_finish_event{};
    bool m_thread_started{};
    TimeStamp m_poll_ts{};
    std::atomic<State> m_state{State::None};
    std::vector<std::string> m_names{};
    size_t m_file_index{};
    bool m_batch_cancelled{};
};

} // namespace sphaira::ui::menu::usb
