#pragma once

// what libusbhsfs's drive manager needs on Switch 2, on top of usbhsfs_scsi.h.
// the drive's mutex has to be locked if anything else could be using the drive.

#include "usbhsfs_scsi.h"

/// Acquires the interface of the drive and opens its endpoints. The drive has to be closed as well if this fails.
bool usbHsFsScsiOpenDrive(UsbHsFsDriveContext *drive_ctx, const UsbHsInterface *usb_if);

/// Returns true if the drive was unplugged, or if it stopped working. Nothing is sent to it anymore.
bool usbHsFsScsiIsDriveGone(const UsbHsFsDriveContext *drive_ctx);

/// Returns true if there's something in a logical unit that wasn't started before, or for a started one if it's still in there.
/// The drive isn't asked every time, in between there's nothing new.
bool usbHsFsScsiCheckLogicalUnit(UsbHsFsDriveContext *drive_ctx, u8 lun);

/// Flushes the cache of the drive once it wasn't used for a moment.
void usbHsFsScsiFlushIdleDrive(UsbHsFsDriveContext *drive_ctx);

/// Closes the endpoints of the drive. Returns false if there's a transfer that couldn't be stopped.
bool usbHsFsScsiCloseEndpoints(UsbHsFsDriveContext *drive_ctx);

/// Returns true if the drive is plugged in, even if it doesn't work anymore. Only needs the interface to be open.
bool usbHsFsScsiIsDriveConnected(UsbHsFsDriveContext *drive_ctx);

/// Makes the system offer a drive again, with a new interface ID. Its endpoints have to be closed, with nothing left on them.
bool usbHsFsScsiResetDrive(UsbHsFsDriveContext *drive_ctx);
