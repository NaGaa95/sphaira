// SCSI over Bulk-Only Transport for usb drives on Switch 2.
//
// libusbhsfs is built with this in place of its usbhsfs_scsi.c and
// usbhsfs_request.c, which rely on how the usb module of Switch 1 behaves:
// - only commands that every drive knows are sent. a drive halts its endpoint
//   when it refuses one, and that is best avoided on Switch 2.
// - drives aren't ejected at exit, they'd have to be plugged in again to be of
//   any use. their cache is flushed instead.
// - nothing is signalled when a drive is unplugged, so drives which aren't in
//   use are asked now and then if they're still there.

#include "usbhsfs_utils.h"
#include "usbhsfs_scsi.h"
#include "scsi_switch2.h"
#include "log.hpp"

#define SECOND              1000000000ULL

#define COMMAND_TIMEOUT     (5 * SECOND)
#define TRANSFER_TIMEOUT    (30 * SECOND)   // a disk that was asleep has to spin up first.
#define STATUS_TIMEOUT      (3 * SECOND)    // after the data has failed.
#define READY_TIMEOUT       (20 * SECOND)
#define READY_INTERVAL      (SECOND / 4)
#define CHECK_INTERVAL      (1 * SECOND)
#define FLUSH_DELAY         (SECOND / 3)    // after the last command.

#define MAX_ATTEMPTS        4

#define MAX_COMMAND_SIZE    0x100000
#define SMALL_COMMAND_SIZE  0x10000
#define MIN_COMMAND_SIZE    0x4000

// small reads are mostly parts of the file system that are close to each other.
#define CACHE_LINE_COUNT    8
#define CACHE_LINE_SIZE     0x8000

#define CBW_SIGNATURE       0x43425355
#define CSW_SIGNATURE       0x53425355

#define SENSE_SIZE          18
#define INQUIRY_SIZE        36

typedef enum {
    ScsiCode_TestUnitReady      = 0x00,
    ScsiCode_RequestSense       = 0x03,
    ScsiCode_Inquiry            = 0x12,
    ScsiCode_StartStopUnit      = 0x1B,
    ScsiCode_ReadCapacity10     = 0x25,
    ScsiCode_Read10             = 0x28,
    ScsiCode_Write10            = 0x2A,
    ScsiCode_SynchronizeCache10 = 0x35,
    ScsiCode_Read16             = 0x88,
    ScsiCode_Write16            = 0x8A,
    ScsiCode_ServiceActionIn    = 0x9E,
} ScsiCode;

typedef enum {
    ScsiSenseKey_NoSense        = 0x0,
    ScsiSenseKey_RecoveredError = 0x1,
    ScsiSenseKey_NotReady       = 0x2,
    ScsiSenseKey_IllegalRequest = 0x5,
    ScsiSenseKey_UnitAttention  = 0x6,
    ScsiSenseKey_AbortedCommand = 0xB,
} ScsiSenseKey;

typedef struct {
    u32 signature;
    u32 tag;
    u32 size;
    u8 flags;
    u8 lun;
    u8 cdb_size;
    u8 cdb[16];
} NX_PACKED CommandBlockWrapper;

typedef struct {
    u32 signature;
    u32 tag;
    u32 residue;
    u8 status;
} NX_PACKED CommandStatusWrapper;

_Static_assert(sizeof(CommandBlockWrapper) == 31, "bad size");
_Static_assert(sizeof(CommandStatusWrapper) == 13, "bad size");

typedef struct {
    u8 cdb[16];
    u8 cdb_size;
    u8 lun;
    bool receive;
    bool allow_short;   // it's fine if the drive has less data than asked for.
    bool wait_ready;    // waits for the drive if it isn't ready.
    void* buf;
    u32 size;
    u64 timeout;
    u32 transferred;    // set by SendCommand().
} Command;

typedef enum {
    CommandStatus_Passed,
    CommandStatus_Failed,   // the drive refused it, the sense data says why.
    CommandStatus_Error,    // the drive doesn't answer, or nothing that makes sense.
} CommandStatus;

typedef struct {
    u8 key;
    u8 asc;
    u8 ascq;
} Sense;

typedef struct {
    u64 addr;
    u32 count; // 0 if nothing is cached.
    u32 last_used;
    u8 lun;
} CacheLine;

// a card reader has one of these for every slot, what's in there can change while the drive stays open.
typedef struct {
    bool known;         // what is in there was started before, there's no use in trying it again.
    bool started;       // it's mounted, or this is being tried.
    bool replaced;      // it was taken out since it was started, nothing is read or written anymore.
    bool dirty;         // the drive may still have written data in its cache.
    u64 last_command;
} LunState;

typedef struct {
    bool gone;          // nothing is sent to the drive anymore.
    bool cant_flush;
    u32 failed_size;    // of the command that the drive stopped working with.
    u32 tag;
    u64 last_command;
    LunState luns[UMS_MAX_LUN];
    u32 cache_clock;
    CacheLine cache[CACHE_LINE_COUNT];
} DriveState;

// how much is moved with one command. more is faster, but a few drives stop working with that.
static u32 g_command_size = MAX_COMMAND_SIZE;

static DriveState* GetState(UsbHsFsDriveContext* drive_ctx) {
    return drive_ctx->state;
}

static bool IsTimeout(Result rc) {
    return rc == MAKERESULT(Module_Libnx, LibnxError_Timeout);
}

static u64 GetElapsed(u64 start) {
    return armTicksToNs(armGetSystemTick() - start);
}

static void SetGone(UsbHsFsDriveContext* drive_ctx, const Command* cmd) {
    log_write("[USBHS2] drive: %d stopped working, command: 0x%02X size: %u moved: %u\n", drive_ctx->usb_if_id, cmd->cdb[0], cmd->size, cmd->transferred);
    GetState(drive_ctx)->gone = true;
    GetState(drive_ctx)->failed_size = cmd->size;
}

static void SetReplaced(UsbHsFsDriveContext* drive_ctx, u8 lun) {
    LunState* lun_state = &GetState(drive_ctx)->luns[lun];
    lun_state->known = false;
    if (lun_state->started && !lun_state->replaced) {
        log_write("[USBHS2] drive: %d lun: %u was taken out\n", drive_ctx->usb_if_id, lun);
        lun_state->replaced = true;
    }
}

// a drive halts an endpoint if it has nothing to send, or doesn't want what is sent.
static bool ClearHalt(UsbHsFsDriveContext* drive_ctx, UsbHsClientEpSession* ep) {
    u32 size = 0;
    const Result rc = usbHs2IfCtrlXfer(&drive_ctx->usb_if_session,
        USB_ENDPOINT_OUT | USB_REQUEST_TYPE_STANDARD | USB_RECIPIENT_ENDPOINT, USB_REQUEST_CLEAR_FEATURE,
        USB_FEATURE_ENDPOINT_HALT, ep->desc.bEndpointAddress, 0, NULL, &size);
    // the usb module keeps some requests for itself. if that's one of them, then the next transfer tells if it was cleared.
    return R_SUCCEEDED(rc) || rc == USBHS2_RESULT_NOT_ALLOWED;
}

static bool IsStatusWrapper(const void* data, u32 size, u32 tag) {
    CommandStatusWrapper csw;
    if (size != sizeof(csw)) {
        return false;
    }
    memcpy(&csw, data, sizeof(csw));
    return csw.signature == CSW_SIGNATURE && csw.tag == tag;
}

static CommandStatus ParseStatusWrapper(const void* data) {
    CommandStatusWrapper csw;
    memcpy(&csw, data, sizeof(csw));
    switch (csw.status) {
        case 0: return CommandStatus_Passed;
        case 1: return CommandStatus_Failed;
        // the drive lost track of the command.
        default: return CommandStatus_Error;
    }
}

static CommandStatus ReceiveStatus(UsbHsFsDriveContext* drive_ctx, u32 tag, u64 timeout) {
    UsbHsClientEpSession* ep = &drive_ctx->usb_in_ep_session[0];
    for (u32 i = 0; i < 2; i++) {
        u8 data[sizeof(CommandStatusWrapper)] = {0};
        u32 size = 0;
        const Result rc = usbHs2EpXfer(ep, data, sizeof(data), &size, timeout);
        if (R_FAILED(rc)) {
            // this is allowed to happen once.
            if (IsTimeout(rc) || !ClearHalt(drive_ctx, ep)) {
                return CommandStatus_Error;
            }
        } else if (IsStatusWrapper(data, size, tag)) {
            return ParseStatusWrapper(data);
        } else if (size) {
            return CommandStatus_Error;
        }
        // some drives end the data with an empty packet, which ends up here.
    }
    return CommandStatus_Error;
}

static CommandStatus SendCommand(UsbHsFsDriveContext* drive_ctx, Command* cmd) {
    DriveState* state = GetState(drive_ctx);
    UsbHsClientEpSession* out_ep = &drive_ctx->usb_out_ep_session[0];
    UsbHsClientEpSession* data_ep = cmd->receive ? &drive_ctx->usb_in_ep_session[0] : out_ep;

    CommandBlockWrapper cbw = {
        .signature = CBW_SIGNATURE,
        .tag = ++state->tag,
        .size = cmd->size,
        .flags = cmd->receive ? USB_ENDPOINT_IN : USB_ENDPOINT_OUT,
        .lun = cmd->lun,
        .cdb_size = cmd->cdb_size,
    };
    memcpy(cbw.cdb, cmd->cdb, sizeof(cbw.cdb));

    cmd->transferred = 0;
    u32 size = 0;
    Result rc = usbHs2EpXfer(out_ep, &cbw, sizeof(cbw), &size, COMMAND_TIMEOUT);
    if (R_FAILED(rc) || size != sizeof(cbw)) {
        return CommandStatus_Error;
    }

    u64 status_timeout = cmd->timeout;

    if (cmd->size) {
        rc = usbHs2EpXfer(data_ep, cmd->buf, cmd->size, &cmd->transferred, cmd->timeout);
        if (R_FAILED(rc)) {
            // the status still follows after this, if that was the reason.
            if (IsTimeout(rc) || !ClearHalt(drive_ctx, data_ep)) {
                return CommandStatus_Error;
            }
            status_timeout = STATUS_TIMEOUT;
        } else if (cmd->receive && cmd->transferred != cmd->size && IsStatusWrapper(cmd->buf, cmd->transferred, cbw.tag)) {
            // the drive left out the data and sent the status right away.
            cmd->transferred = 0;
            return ParseStatusWrapper(cmd->buf);
        }
    }

    return ReceiveStatus(drive_ctx, cbw.tag, status_timeout);
}

static CommandStatus RequestSense(UsbHsFsDriveContext* drive_ctx, u8 lun, Sense* out) {
    u8 data[SENSE_SIZE] = {0};
    Command cmd = {
        .cdb = { ScsiCode_RequestSense, 0, 0, 0, sizeof(data) },
        .cdb_size = 6,
        .lun = lun,
        .receive = true,
        .buf = data,
        .size = sizeof(data),
        .timeout = COMMAND_TIMEOUT,
    };

    memset(out, 0, sizeof(*out));
    const CommandStatus status = SendCommand(drive_ctx, &cmd);
    if (status == CommandStatus_Passed) {
        const u8 code = data[0] & 0x7F;
        if (code == 0x72 || code == 0x73) {
            out->key = data[1] & 0xF;
            out->asc = data[2];
            out->ascq = data[3];
        } else {
            out->key = data[2] & 0xF;
            out->asc = data[12];
            out->ascq = data[13];
        }
    }
    return status;
}

static void StartUnit(UsbHsFsDriveContext* drive_ctx, u8 lun) {
    Command cmd = {
        .cdb = { ScsiCode_StartStopUnit, 0, 0, 0, 1 },
        .cdb_size = 6,
        .lun = lun,
        .timeout = TRANSFER_TIMEOUT,
    };
    if (SendCommand(drive_ctx, &cmd) == CommandStatus_Error) {
        SetGone(drive_ctx, &cmd);
    }
}

// sends a command until it passes, or until it's clear that it won't.
static bool RunCommand(UsbHsFsDriveContext* drive_ctx, Command* cmd, Sense* sense) {
    DriveState* state = GetState(drive_ctx);
    LunState* lun_state = &state->luns[cmd->lun];
    const u64 start = armGetSystemTick();
    bool started = false;
    u32 attempts = 0;

    memset(sense, 0, sizeof(*sense));
    while (!state->gone && !lun_state->replaced) {
        CommandStatus status = SendCommand(drive_ctx, cmd);
        const bool passed = status == CommandStatus_Passed;
        const bool complete = cmd->transferred == cmd->size || cmd->allow_short;
        if (status == CommandStatus_Failed) {
            status = RequestSense(drive_ctx, cmd->lun, sense);
        }
        state->last_command = lun_state->last_command = armGetSystemTick();

        if (passed && complete) {
            return true;
        }

        if (status == CommandStatus_Error) {
            SetGone(drive_ctx, cmd);
            return false;
        }

        if (sense->key == ScsiSenseKey_RecoveredError && complete) {
            return true;
        }

        if (sense->key == ScsiSenseKey_NotReady) {
            // no card in the reader.
            if (sense->asc == 0x3A) {
                SetReplaced(drive_ctx, cmd->lun);
                return false;
            }
            // the drive was stopped, and doesn't start by itself.
            if (sense->asc == 0x04 && sense->ascq == 0x02 && !started) {
                started = true;
                StartUnit(drive_ctx, cmd->lun);
                continue;
            }
            if (!cmd->wait_ready || GetElapsed(start) >= READY_TIMEOUT) {
                return false;
            }
            svcSleepThread(READY_INTERVAL);
            continue;
        }

        // another card was put in, nothing that is known about the old one is true anymore.
        if (sense->key == ScsiSenseKey_UnitAttention && sense->asc == 0x28) {
            SetReplaced(drive_ctx, cmd->lun);
        }

        const bool retry = sense->key == ScsiSenseKey_NoSense || sense->key == ScsiSenseKey_RecoveredError ||
            sense->key == ScsiSenseKey_UnitAttention || sense->key == ScsiSenseKey_AbortedCommand;
        if (!retry || ++attempts >= MAX_ATTEMPTS) {
            log_write("[USBHS2] command: 0x%02X failed, size: %u moved: %u sense: %x/%02x/%02x\n",
                cmd->cdb[0], cmd->size, cmd->transferred, sense->key, sense->asc, sense->ascq);
            return false;
        }
    }
    return false;
}

static bool TestUnitReady(UsbHsFsDriveContext* drive_ctx, u8 lun, bool wait_ready) {
    Command cmd = {
        .cdb = { ScsiCode_TestUnitReady },
        .cdb_size = 6,
        .lun = lun,
        .wait_ready = wait_ready,
        .timeout = COMMAND_TIMEOUT,
    };
    Sense sense;
    return RunCommand(drive_ctx, &cmd, &sense);
}

static void FlushLogicalUnit(UsbHsFsDriveContext* drive_ctx, u8 lun) {
    DriveState* state = GetState(drive_ctx);
    LunState* lun_state = &state->luns[lun];
    if (!lun_state->dirty) {
        return;
    }

    lun_state->dirty = false;
    if (!state->cant_flush) {
        Command cmd = {
            .cdb = { ScsiCode_SynchronizeCache10 },
            .cdb_size = 10,
            .lun = lun,
            .timeout = TRANSFER_TIMEOUT,
        };
        Sense sense;
        state->cant_flush = !RunCommand(drive_ctx, &cmd, &sense) && sense.key == ScsiSenseKey_IllegalRequest;
    }
}

static Result GetMaxLun(UsbHsFsDriveContext* drive_ctx, u8* out) {
    UsbHsClientIfSession* usb_if_session = &drive_ctx->usb_if_session;
    u32 size = 0;
    *out = 0;
    return usbHs2IfCtrlXfer(usb_if_session,
        USB_ENDPOINT_IN | USB_REQUEST_TYPE_CLASS | USB_RECIPIENT_INTERFACE, USB_REQUEST_BOT_GET_MAX_LUN,
        0, usb_if_session->inf.inf.interface_desc.bInterfaceNumber, sizeof(*out), out, &size);
}

static bool OpenEndpoint(UsbHsFsDriveContext* drive_ctx, UsbHsClientEpSession* ep, const struct usb_endpoint_descriptor* descs) {
    for (u32 i = 0; i < 15; i++) {
        if (descs[i].bLength && (descs[i].bmAttributes & USB_TRANSFER_TYPE_MASK) == USB_TRANSFER_TYPE_BULK) {
            return R_SUCCEEDED(usbHs2IfOpenUsbEp(&drive_ctx->usb_if_session, ep, &descs[i]));
        }
    }
    return false;
}

bool usbHsFsScsiOpenDrive(UsbHsFsDriveContext *drive_ctx, const UsbHsInterface *usb_if) {
    UsbHsClientIfSession* usb_if_session = &drive_ctx->usb_if_session;

    drive_ctx->state = calloc(1, sizeof(DriveState));
    drive_ctx->xfer_buf = malloc(CACHE_LINE_COUNT * CACHE_LINE_SIZE);
    if (!drive_ctx->state || !drive_ctx->xfer_buf) {
        return false;
    }

    drive_ctx->usb_if_id = usb_if->inf.ID;
    drive_ctx->vid = usb_if->device_desc.idVendor;
    drive_ctx->pid = usb_if->device_desc.idProduct;

    if (R_FAILED(usbHs2AcquireUsbIf(usb_if_session, usb_if)) ||
        !OpenEndpoint(drive_ctx, &drive_ctx->usb_out_ep_session[0], usb_if->inf.output_endpoint_descs) ||
        !OpenEndpoint(drive_ctx, &drive_ctx->usb_in_ep_session[0], usb_if->inf.input_endpoint_descs)) {
        return false;
    }

    // drives that only have one may refuse to answer.
    u8 max_lun;
    drive_ctx->max_lun = R_SUCCEEDED(GetMaxLun(drive_ctx, &max_lun)) && max_lun < UMS_MAX_LUN ? max_lun + 1 : 1;
    log_write("[USBHS2] opened drive: %d luns: %u\n", drive_ctx->usb_if_id, drive_ctx->max_lun);
    return true;
}

bool usbHsFsScsiIsDriveGone(const UsbHsFsDriveContext *drive_ctx) {
    return ((const DriveState*)drive_ctx->state)->gone;
}

bool usbHsFsScsiCheckLogicalUnit(UsbHsFsDriveContext *drive_ctx, u8 lun) {
    const DriveState* state = GetState(drive_ctx);
    const LunState* lun_state = &state->luns[lun];

    const bool ask = GetElapsed(lun_state->last_command) >= CHECK_INTERVAL;
    const bool ready = ask && TestUnitReady(drive_ctx, lun, false);
    if (lun_state->started) {
        // it may also have gone to sleep, that's fine.
        return !state->gone && !lun_state->replaced;
    }
    return ready && !lun_state->known;
}

void usbHsFsScsiFlushIdleDrive(UsbHsFsDriveContext *drive_ctx) {
    if (GetElapsed(GetState(drive_ctx)->last_command) >= FLUSH_DELAY) {
        for (u8 i = 0; i < drive_ctx->max_lun; i++) {
            FlushLogicalUnit(drive_ctx, i);
        }
    }
}

bool usbHsFsScsiCloseEndpoints(UsbHsFsDriveContext *drive_ctx) {
    UsbHsClientEpSession* eps[] = { &drive_ctx->usb_out_ep_session[0], &drive_ctx->usb_in_ep_session[0] };
    bool stopped = true;
    for (u32 i = 0; i < 2; i++) {
        if (serviceIsActive(&eps[i]->s)) {
            stopped &= usbHs2EpClose(eps[i]);
        }
    }
    return stopped;
}

bool usbHsFsScsiIsDriveConnected(UsbHsFsDriveContext *drive_ctx) {
    UsbHsClientIfSession* usb_if_session = &drive_ctx->usb_if_session;
    if (!usbHsIfIsActive(usb_if_session)) {
        return false;
    }

    u8 max_lun;
    Result rc = GetMaxLun(drive_ctx, &max_lun);
    if (R_FAILED(rc) && !IsTimeout(rc)) {
        // not every drive knows that one. this gets the languages that its name is available in.
        u8 desc[4];
        u32 size = 0;
        rc = usbHs2IfCtrlXfer(usb_if_session,
            USB_ENDPOINT_IN | USB_REQUEST_TYPE_STANDARD | USB_RECIPIENT_DEVICE, USB_REQUEST_GET_DESCRIPTOR,
            USB_DT_STRING << 8, 0, sizeof(desc), desc, &size);
    }
    return R_SUCCEEDED(rc);
}

bool usbHsFsScsiResetDrive(UsbHsFsDriveContext *drive_ctx) {
    const DriveState* state = GetState(drive_ctx);
    const u32 failed_size = state ? state->failed_size : 0;
    if (failed_size > MIN_COMMAND_SIZE) {
        const u32 size = failed_size > SMALL_COMMAND_SIZE ? SMALL_COMMAND_SIZE : MIN_COMMAND_SIZE;
        if (g_command_size > size) {
            log_write("[USBHS2] using smaller commands: %u\n", size);
            g_command_size = size;
        }
    }
    return R_SUCCEEDED(usbHs2IfResetDevice(&drive_ctx->usb_if_session));
}

static bool Transfer(UsbHsFsDriveLogicalUnitContext* lun_ctx, void* buf, u64 addr, u32 count, bool receive) {
    const u32 max_count = g_command_size / lun_ctx->block_length;
    u8* ptr = buf;

    while (count) {
        const u32 cmd_count = count < max_count ? count : max_count;
        Command cmd = {
            .lun = lun_ctx->lun,
            .receive = receive,
            .wait_ready = true,
            .buf = ptr,
            .size = cmd_count * lun_ctx->block_length,
            .timeout = TRANSFER_TIMEOUT,
        };

        const u32 count_be = __builtin_bswap32(cmd_count);
        if (lun_ctx->long_lba) {
            const u64 addr_be = __builtin_bswap64(addr);
            cmd.cdb_size = 16;
            cmd.cdb[0] = receive ? ScsiCode_Read16 : ScsiCode_Write16;
            memcpy(cmd.cdb + 2, &addr_be, sizeof(addr_be));
            memcpy(cmd.cdb + 10, &count_be, sizeof(count_be));
        } else {
            const u32 addr_be = __builtin_bswap32(addr);
            cmd.cdb_size = 10;
            cmd.cdb[0] = receive ? ScsiCode_Read10 : ScsiCode_Write10;
            memcpy(cmd.cdb + 2, &addr_be, sizeof(addr_be));
            cmd.cdb[7] = cmd_count >> 8;
            cmd.cdb[8] = cmd_count;
        }

        Sense sense;
        if (!RunCommand(lun_ctx->drive_ctx, &cmd, &sense)) {
            log_write("[USBHS2] %s failed, block: %lu count: %u\n", receive ? "read" : "write", addr, cmd_count);
            return false;
        }

        ptr += cmd.size;
        addr += cmd_count;
        count -= cmd_count;
    }
    return true;
}

static u8* GetCacheData(UsbHsFsDriveContext* drive_ctx, const CacheLine* line) {
    return drive_ctx->xfer_buf + (line - GetState(drive_ctx)->cache) * CACHE_LINE_SIZE;
}

// gets the data that starts at addr, which has to be the start of a line.
static const u8* GetCachedBlocks(UsbHsFsDriveLogicalUnitContext* lun_ctx, u64 addr) {
    UsbHsFsDriveContext* drive_ctx = lun_ctx->drive_ctx;
    DriveState* state = GetState(drive_ctx);
    CacheLine* oldest = &state->cache[0];

    state->cache_clock++;
    for (u32 i = 0; i < CACHE_LINE_COUNT; i++) {
        CacheLine* line = &state->cache[i];
        if (line->count && line->lun == lun_ctx->lun && line->addr == addr) {
            line->last_used = state->cache_clock;
            return GetCacheData(drive_ctx, line);
        }
        if (oldest->count && (!line->count || line->last_used < oldest->last_used)) {
            oldest = line;
        }
    }

    const u32 max_count = CACHE_LINE_SIZE / lun_ctx->block_length;
    const u32 count = lun_ctx->block_count - addr < max_count ? lun_ctx->block_count - addr : max_count;
    oldest->count = 0;
    if (!Transfer(lun_ctx, GetCacheData(drive_ctx, oldest), addr, count, true)) {
        return NULL;
    }

    oldest->addr = addr;
    oldest->count = count;
    oldest->lun = lun_ctx->lun;
    oldest->last_used = state->cache_clock;
    return GetCacheData(drive_ctx, oldest);
}

// keeps the cache the same as the drive after a write, data is null if that has failed.
static void UpdateCachedBlocks(UsbHsFsDriveLogicalUnitContext* lun_ctx, const u8* data, u64 addr, u32 count) {
    UsbHsFsDriveContext* drive_ctx = lun_ctx->drive_ctx;
    DriveState* state = GetState(drive_ctx);
    for (u32 i = 0; i < CACHE_LINE_COUNT; i++) {
        CacheLine* line = &state->cache[i];
        const u64 start = addr > line->addr ? addr : line->addr;
        const u64 end = addr + count < line->addr + line->count ? addr + count : line->addr + line->count;
        if (!line->count || line->lun != lun_ctx->lun || start >= end) {
            continue;
        }

        if (data) {
            const u32 block_length = lun_ctx->block_length;
            memcpy(GetCacheData(drive_ctx, line) + (start - line->addr) * block_length, data + (start - addr) * block_length, (end - start) * block_length);
        } else {
            line->count = 0;
        }
    }
}

static void CopyString(char* out, const u8* data, u32 size) {
    memcpy(out, data, size);
    out[size] = '\0';
    usbHsFsUtilsTrimString(out);
}

static u32 ReadBe32(const u8* data) {
    u32 value;
    memcpy(&value, data, sizeof(value));
    return __builtin_bswap32(value);
}

static u64 ReadBe64(const u8* data) {
    u64 value;
    memcpy(&value, data, sizeof(value));
    return __builtin_bswap64(value);
}

bool usbHsFsScsiStartDriveLogicalUnit(UsbHsFsDriveLogicalUnitContext *lun_ctx) {
    UsbHsFsDriveContext* drive_ctx = lun_ctx->drive_ctx;
    DriveState* state = GetState(drive_ctx);
    const u8 lun = lun_ctx->lun;
    Sense sense;

    state->luns[lun].known = true;
    state->luns[lun].started = true;
    for (u32 i = 0; i < CACHE_LINE_COUNT; i++) {
        if (state->cache[i].lun == lun) {
            state->cache[i].count = 0;
        }
    }

    u8 inquiry[INQUIRY_SIZE] = {0};
    Command inquiry_cmd = {
        .cdb = { ScsiCode_Inquiry, 0, 0, 0, sizeof(inquiry) },
        .cdb_size = 6,
        .lun = lun,
        .receive = true,
        .allow_short = true,
        .wait_ready = true,
        .buf = inquiry,
        .size = sizeof(inquiry),
        .timeout = COMMAND_TIMEOUT,
    };
    // the first byte is 0 for a disk which is there.
    if (!RunCommand(drive_ctx, &inquiry_cmd, &sense) || inquiry[0]) {
        log_write("[USBHS2] lun: %u is not a disk, type: 0x%02X\n", lun, inquiry[0]);
        return false;
    }

    // it was ready a moment ago, but it may just have gone to sleep.
    if (!TestUnitReady(drive_ctx, lun, true)) {
        return false;
    }

    u8 capacity10[8] = {0};
    Command capacity10_cmd = {
        .cdb = { ScsiCode_ReadCapacity10 },
        .cdb_size = 10,
        .lun = lun,
        .receive = true,
        .wait_ready = true,
        .buf = capacity10,
        .size = sizeof(capacity10),
        .timeout = COMMAND_TIMEOUT,
    };
    if (!RunCommand(drive_ctx, &capacity10_cmd, &sense)) {
        return false;
    }

    // both return the address of the last block.
    u64 block_count = (u64)ReadBe32(capacity10) + 1;
    u32 block_length = ReadBe32(capacity10 + 4);
    bool long_lba = false;

    if (block_count > UINT32_MAX) {
        u8 capacity16[32] = {0};
        Command capacity16_cmd = {
            .cdb = { ScsiCode_ServiceActionIn, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, sizeof(capacity16) },
            .cdb_size = 16,
            .lun = lun,
            .receive = true,
            .allow_short = true,
            .buf = capacity16,
            .size = sizeof(capacity16),
            .timeout = COMMAND_TIMEOUT,
        };
        if (!RunCommand(drive_ctx, &capacity16_cmd, &sense) || capacity16_cmd.transferred < 12) {
            return false;
        }
        block_count = ReadBe64(capacity16) + 1;
        block_length = ReadBe32(capacity16 + 8);
        long_lba = true;
    }

    log_write("[USBHS2] lun: %u blocks: %lu of: %u\n", lun, block_count, block_length);
    if (!block_count || (block_length != 512 && block_length != 1024 && block_length != 2048 && block_length != 4096)) {
        return false;
    }

    lun_ctx->removable = inquiry[1] & 0x80;
    CopyString(lun_ctx->vendor_id, inquiry + 8, 8);
    CopyString(lun_ctx->product_id, inquiry + 16, 16);
    lun_ctx->long_lba = long_lba;
    lun_ctx->block_count = block_count;
    lun_ctx->block_length = block_length;
    lun_ctx->capacity = block_count * block_length;

    // this is needed next, and it's what a disk that has gone to sleep takes long for.
    return GetCachedBlocks(lun_ctx, 0) != NULL;
}

void usbHsFsScsiStopDriveLogicalUnit(UsbHsFsDriveLogicalUnitContext *lun_ctx) {
    UsbHsFsDriveContext* drive_ctx = lun_ctx->drive_ctx;
    LunState* lun_state = &GetState(drive_ctx)->luns[lun_ctx->lun];
    FlushLogicalUnit(drive_ctx, lun_ctx->lun);
    lun_state->started = false;
    lun_state->replaced = false;
}

static bool IsValidRange(const UsbHsFsDriveLogicalUnitContext* lun_ctx, u64 addr, u32 count) {
    const DriveState* state = GetState(lun_ctx->drive_ctx);
    if (state->gone || state->luns[lun_ctx->lun].replaced) {
        return false;
    }
    if (addr >= lun_ctx->block_count || count > lun_ctx->block_count - addr) {
        log_write("[USBHS2] past the end of the drive, block: %lu count: %u of: %lu\n", addr, count, lun_ctx->block_count);
        return false;
    }
    return true;
}

bool usbHsFsScsiReadLogicalUnitBlocks(UsbHsFsDriveLogicalUnitContext *lun_ctx, void *buf, u64 block_addr, u32 block_count) {
    if (!IsValidRange(lun_ctx, block_addr, block_count)) {
        return false;
    }

    const u32 line_count = CACHE_LINE_SIZE / lun_ctx->block_length;
    if (block_count >= line_count) {
        return Transfer(lun_ctx, buf, block_addr, block_count, true);
    }

    u8* ptr = buf;
    while (block_count) {
        const u32 offset = block_addr % line_count;
        const u32 count = block_count < line_count - offset ? block_count : line_count - offset;
        const u32 size = count * lun_ctx->block_length;

        const u8* data = GetCachedBlocks(lun_ctx, block_addr - offset);
        if (data) {
            memcpy(ptr, data + offset * lun_ctx->block_length, size);
        } else if (!Transfer(lun_ctx, ptr, block_addr, count, true)) {
            // only the blocks that are needed were tried again, others may be damaged.
            return false;
        }

        ptr += size;
        block_addr += count;
        block_count -= count;
    }
    return true;
}

bool usbHsFsScsiWriteLogicalUnitBlocks(UsbHsFsDriveLogicalUnitContext *lun_ctx, const void *buf, u64 block_addr, u32 block_count) {
    if (!IsValidRange(lun_ctx, block_addr, block_count) || lun_ctx->write_protect) {
        return false;
    }

    GetState(lun_ctx->drive_ctx)->luns[lun_ctx->lun].dirty = true;
    const bool ok = Transfer(lun_ctx, (void*)buf, block_addr, block_count, false);
    UpdateCachedBlocks(lun_ctx, ok ? buf : NULL, block_addr, block_count);
    return ok;
}
