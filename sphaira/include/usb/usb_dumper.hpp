#pragma once

#include "usb/usbds.hpp"
#include "usb/usb_api.hpp"

#include <vector>
#include <memory>
#include <string_view>
#include <switch.h>

namespace sphaira::usb::dump {

struct Usb {
    Usb(u64 transfer_timeout);
    ~Usb();

    Result Write(const void* buf, u64 off, u32 size);
    void SignalCancel();

    // waits for connection and then sends file list.
    Result IsUsbConnected(u64 timeout);
    // file_size is sent so that the pc can check that it got the whole file,
    // pass 0 if the size isn't known.
    Result WaitForConnection(std::string_view path, s64 file_size, u64 timeout);

    // true if the pc already has the file opened by the last WaitForConnection.
    // such a file must not be written, and CloseFile must not be called for it.
    auto WasSkipped() const {
        return m_skipped;
    }

    // Result OpenFile(u32 index, s64& file_size);
    Result CloseFile();

    auto GetOpenResult() const {
        return m_open_result;
    }

    auto GetCancelEvent() {
        return m_usb->GetCancelEvent();
    }

private:
    Result SendAndVerify(const void* data, u32 size, u64 timeout, api::ResultPacket* out = nullptr);
    Result SendAndVerify(const void* data, u32 size, api::ResultPacket* out = nullptr);

private:
    std::unique_ptr<usb::UsbDs> m_usb{};
    Result m_open_result{};
    bool m_was_connected{};
    bool m_skipped{};
};

} // namespace sphaira::usb::dumpl
