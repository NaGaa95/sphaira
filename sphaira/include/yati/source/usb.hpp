#pragma once

#include "base.hpp"
#include "usb/usb_installer.hpp"

#include <atomic>
#include <string>
#include <vector>
#include <memory>
#include <switch.h>

namespace sphaira::yati::source {

struct Usb final : Base {
    Usb(u64 transfer_timeout) {
        m_usb = std::make_unique<usb::install::Usb>(transfer_timeout);
    }

    void SignalCancel() override {
        m_usb->SignalCancel();
    }

    bool IsStream() const override {
        return m_usb->GetFlags() & usb::api::FLAG_STREAM;
    }

    Result Read(void* buf, s64 off, s64 size, u64* bytes_read) override {
        return RecordTransportResult(m_usb->Read(buf, off, size, bytes_read));
    }

    Result IsUsbConnected(u64 timeout) {
        return m_usb->IsUsbConnected(timeout);
    }

    Result WaitForConnection(u64 timeout, std::vector<std::string>& names) {
        return m_usb->WaitForConnection(timeout, names);
    }

    Result OpenFile(u32 index, s64& file_size) {
        m_transport_result = 0;
        const auto rc = m_usb->OpenFile(index, file_size);
        // A sender that rejected the open is still between files.
        return rc == Result_UsbRemoteError ? rc : RecordTransportResult(rc);
    }

    Result CloseFile() {
        // An acknowledged read error leaves the sender waiting for the close.
        Result remote_error = Result_UsbRemoteError;
        m_transport_result.compare_exchange_strong(remote_error, 0);
        return RecordTransportResult(m_usb->CloseFile());
    }

    Result FinishBatch(u64 timeout) {
        return m_usb->FinishBatch(timeout);
    }

    Result GetTransportResult() const {
        return m_transport_result.load();
    }

    auto GetOpenResult() const {
        return m_usb->GetOpenResult();
    }

    auto GetCancelEvent() {
        return m_usb->GetCancelEvent();
    }

private:
    Result RecordTransportResult(Result rc) {
        if (R_FAILED(rc)) {
            auto current = m_transport_result.load();
            while (R_SUCCEEDED(current) || (current == Result_UsbRemoteError && rc != Result_UsbRemoteError)) {
                if (m_transport_result.compare_exchange_weak(current, rc)) {
                    break;
                }
            }
        }
        return rc;
    }

    std::unique_ptr<usb::install::Usb> m_usb{};
    std::atomic<Result> m_transport_result{};
};

} // namespace sphaira::yati::source
