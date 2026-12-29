#pragma once

// usb:hs as it is on Switch 2, see usb_hs2.c. libusbhsfs is built with these
// functions in place of libnx's, which only speak the Switch 1 version.

#include <switch.h>

#define USBHS2_RESULT_NOT_ALLOWED 0x1125 // a control transfer that the usb module keeps for itself.

// opens usb:hs for mass storage interfaces, nothing else can be acquired.
Result usbHs2Initialize(void);
// every interface has to be closed before.
void usbHs2Exit(void);

// signalled when a drive is offered to us, and when one of ours was closed.
// a drive that is unplugged does not signal it, only its transfers fail.
Event* usbHs2GetStateChangeEvent(void);

// gets the drive that is offered to us, fails if there is none.
// its ID is new each time that a drive is plugged in.
Result usbHs2QueryAvailableInterface(UsbHsInterface* out);

Result usbHs2AcquireUsbIf(UsbHsClientIfSession* s, const UsbHsInterface* interface);
// every endpoint has to be closed before.
void usbHs2IfClose(UsbHsClientIfSession* s);
// the device is then offered again, with a new ID. every endpoint has to be closed
// before, and the interface can only be closed once the device is back.
Result usbHs2IfResetDevice(UsbHsClientIfSession* s);
// a few standard requests are not allowed. wLength can be a page at most.
Result usbHs2IfCtrlXfer(UsbHsClientIfSession* s, u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, void* buffer, u32* transferredSize);
Result usbHs2IfOpenUsbEp(UsbHsClientIfSession* s, UsbHsClientEpSession* ep, const struct usb_endpoint_descriptor* desc);

// returns false if a transfer couldn't be stopped, its memory is lost then.
bool usbHs2EpClose(UsbHsClientEpSession* s);
// moves size bytes, or less if the device ends the transfer before that.
// transferredSize is also set if it fails. buffer can be any memory.
Result usbHs2EpXfer(UsbHsClientEpSession* s, void* buffer, u32 size, u32* transferredSize, u64 timeout);

// implemented by the app. the console can freeze if something goes wrong in the
// usb module, so this is set while something is done with it for the first time.
// if that was the last thing that happened, then it can be avoided the next time.
void usbHs2SetGuard(bool active);

// for the parts of libusbhsfs that are used as they are.
#define usbHsInitialize                     usbHs2Initialize
#define usbHsExit                           usbHs2Exit
#define usbHsGetInterfaceStateChangeEvent   usbHs2GetStateChangeEvent
#define usbHsAcquireUsbIf                   usbHs2AcquireUsbIf
#define usbHsIfClose                        usbHs2IfClose
#define usbHsIfResetDevice                  usbHs2IfResetDevice
#define usbHsIfCtrlXfer                     usbHs2IfCtrlXfer
#define usbHsEpClose                        usbHs2EpClose
