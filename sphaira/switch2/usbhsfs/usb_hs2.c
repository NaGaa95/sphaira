// usb:hs of Switch 2, for usb drives.
//
// libnx only speaks the Switch 1 version: Switch 2 closes the session on the
// first request that it sends. here a client with a filter is opened first, and
// the usb module offers the interfaces that match the filter to that client.
// everything is an object in the domain of the one session:
//
//   service    0  open a client: filter, u64 0, process handle
//   client     0  event: an interface is offered, or one of ours was closed
//              1  get the profile of the offered interface
//              2  acquire an interface: u32 id
//   interface  1  event: the control transfer has finished
//              2  start a control transfer: setup packet, u64 address, u64 unused
//              3  get the report of the control transfer
//              4  open an endpoint: u8 address, u32 urbs
//              5  reset the device
//             10  cancel the control transfer
//   endpoint   0  bind the memory: u32 data size, u32 report size, u64 data, reports
//              1  event: a transfer has finished
//              2  start a transfer: u32 offset, u32 unused, the size of each urb
//              3  cancel a transfer: u32 id
//
// this was worked out by USB Tool (github.com/ignotusbucius/usbtool-ns2) and by
// ounsu (github.com/NoelleTGS/ounsu), which read it from the usb module itself.
// how much can be moved in one go is from SeedFusion (github.com/yunwo-newbee).
//
// the usb module, and with it the console, does not survive everything:
// - an endpoint is only bound once, and nothing is bound after that has failed.
// - no other requests than these are sent, or with another layout.
// - there are few sessions, so only one is used, and it is never cloned.

#include "usb_hs2.h"
#include "log.hpp"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define HS2_PAGE            0x1000
#define HS2_URB_COUNT       4           // entries in the ring of reports.
#define HS2_XFER_SIZE       0x40000     // the most that is known to work.
#define HS2_XFER_ALIGNMENT  0x10000
#define HS2_MAX_ENDPOINTS   15          // of each direction, in libnx's struct.

#define HS2_CTRL_TIMEOUT    3000000000ULL
#define HS2_CANCEL_TIMEOUT  2000000000ULL
#define HS2_GONE_TIMEOUT    500000000ULL
#define HS2_POLL_INTERVAL   100000000ULL

#define HS2_RESULT_NO_REPORT 0x57D25    // the control transfer hasn't finished yet.

#define HS2_MIN(x, y) ((x) < (y) ? (x) : (y))
#define HS2_MAX(x, y) ((x) > (y) ? (x) : (y))

typedef struct {
    u8 present;
    u8 pad;
    u16 value;
} Hs2Filter16;

typedef struct {
    u8 present;
    u8 value;
} Hs2Filter8;

typedef struct {
    Hs2Filter16 idVendor;
    Hs2Filter16 idProduct;
    Hs2Filter16 bcdDevice_Min;
    Hs2Filter16 bcdDevice_Max;
    Hs2Filter8 bDeviceClass;
    Hs2Filter8 bDeviceSubClass;
    Hs2Filter8 bDeviceProtocol;
    Hs2Filter8 bInterfaceClass;
    Hs2Filter8 bInterfaceSubClass;
    Hs2Filter8 bInterfaceProtocol;
    u8 reserved[4];
} Hs2Filter;

typedef struct {
    u8 present;
    struct usb_endpoint_descriptor desc;
} NX_PACKED Hs2ProfileEndpoint;

typedef struct {
    u32 id;
    u8 unk_x4[0x14];
    struct usb_device_descriptor device_desc;
    struct usb_interface_descriptor interface_desc;
    u8 unk_x33[3];
    Hs2ProfileEndpoint endpoints[HS2_MAX_ENDPOINTS * 2];
    u8 unk_x126[2];
} NX_PACKED Hs2Profile;

typedef struct {
    u32 id; // written last. the usb module uses the entry again once this is 0.
    Result result;
    u64 address;
    u64 transferred;
} Hs2Report;

_Static_assert(sizeof(Hs2Filter) == 0x20, "bad size");
_Static_assert(sizeof(Hs2ProfileEndpoint) == 0x8, "bad size");
_Static_assert(offsetof(Hs2Profile, device_desc) == 0x18, "bad offset");
_Static_assert(offsetof(Hs2Profile, interface_desc) == 0x2A, "bad offset");
_Static_assert(offsetof(Hs2Profile, endpoints) == 0x36, "bad offset");
_Static_assert(sizeof(Hs2Profile) == 0x128, "bad size");
_Static_assert(sizeof(Hs2Report) == 0x18, "bad size");

// what an endpoint is bound to, all of its transfers go through this.
typedef struct {
    u8* data;
    Hs2Report* reports;
    TransferMemory tmem; // of the reports.
    u32 xfer_id;
    bool pending; // the usb module may still use the memory.
} Hs2Memory;

static Service g_service;
static Service g_client;
static Event g_state_event;
static bool g_bind_failed;

// for the data of control transfers. there's one at a time, and the memory stays
// the same for as long as the usb module could have it mapped.
static Mutex g_ctrl_mutex;
static u8* g_ctrl_page;

static u64 GetElapsed(u64 start) {
    return armTicksToNs(armGetSystemTick() - start);
}

static Result GetEvent(Service* s, u32 cmd_id, Event* out) {
    Handle handle = INVALID_HANDLE;
    serviceAssumeDomain(s);
    const Result rc = serviceDispatch(s, cmd_id,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &handle,
    );
    if (R_SUCCEEDED(rc)) {
        eventLoadRemote(out, handle, false);
    }
    return rc;
}

static void CloseEvent(Event* event) {
    if (eventActive(event)) {
        eventClose(event);
    }
}

// the usb module maps the memory by its address, so make sure that it can.
static bool IsPlainHeap(const void* ptr, size_t size) {
    u64 addr = (u64)ptr;
    const u64 end = addr + size;
    while (addr < end) {
        MemoryInfo info = {0};
        u32 page_info = 0;
        if (R_FAILED(svcQueryMemory(&info, &page_info, addr))) {
            return false;
        }
        if (info.type != MemType_Heap || info.perm != Perm_Rw || info.attr) {
            log_write("[USBHS2] unexpected memory: %p type: %u perm: %u attr: %u\n", ptr, info.type, info.perm, info.attr);
            return false;
        }
        addr = info.addr + info.size;
    }
    return true;
}

static Result OpenClient(void) {
    const struct {
        Hs2Filter filter;
        u64 unk;
    } in = {
        .filter = {
            .bInterfaceClass = { true, USB_CLASS_MASS_STORAGE },
            .bInterfaceSubClass = { true, 0x06 }, // scsi.
            .bInterfaceProtocol = { true, 0x50 }, // bulk only.
        },
    };
    _Static_assert(sizeof(in) == 0x28, "bad size");

    serviceAssumeDomain(&g_service);
    return serviceDispatchIn(&g_service, 0, in,
        .in_num_handles = 1,
        .in_handles = { CUR_PROCESS_HANDLE },
        .out_num_objects = 1,
        .out_objects = &g_client,
    );
}

Result usbHs2Initialize(void) {
    // written before each step, in case that it's the last one.
    log_write("[USBHS2] opening usb:hs\n");
    Result rc = smGetService(&g_service, "usb:hs");

    if (R_SUCCEEDED(rc)) {
        log_write("[USBHS2] opening the client\n");
        rc = serviceConvertToDomain(&g_service);
    }
    if (R_SUCCEEDED(rc)) {
        rc = OpenClient();
    }
    if (R_SUCCEEDED(rc)) {
        rc = GetEvent(&g_client, 0, &g_state_event);
    }

    log_write("[USBHS2] init: 0x%X\n", rc);
    if (R_FAILED(rc)) {
        usbHs2Exit();
    }
    return rc;
}

void usbHs2Exit(void) {
    CloseEvent(&g_state_event);
    // the drives go back to the system with this.
    serviceClose(&g_client);
    serviceClose(&g_service);
    free(g_ctrl_page);
    g_ctrl_page = NULL;
    log_write("[USBHS2] closed\n");
}

Event* usbHs2GetStateChangeEvent(void) {
    return &g_state_event;
}

Result usbHs2QueryAvailableInterface(UsbHsInterface* out) {
    Hs2Profile profile = {0};
    serviceAssumeDomain(&g_client);
    const Result rc = serviceDispatch(&g_client, 1,
        .buffer_attrs = { SfBufferAttr_FixedSize | SfBufferAttr_HipcPointer | SfBufferAttr_Out },
        .buffers = { { &profile, sizeof(profile) } },
    );
    if (R_FAILED(rc)) {
        return rc;
    }

    const struct usb_interface_descriptor* desc = &profile.interface_desc;
    if (!profile.id || desc->bInterfaceClass != USB_CLASS_MASS_STORAGE) {
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    }

    memset(out, 0, sizeof(*out));
    out->inf.ID = profile.id;
    out->inf.interface_desc = *desc;
    out->device_desc = profile.device_desc;

    u32 in_count = 0, out_count = 0;
    for (u32 i = 0; i < HS2_MAX_ENDPOINTS * 2; i++) {
        const Hs2ProfileEndpoint* e = &profile.endpoints[i];
        if (!e->present || e->desc.bDescriptorType != USB_DT_ENDPOINT) {
            continue;
        }

        if (e->desc.bEndpointAddress & USB_ENDPOINT_IN) {
            if (in_count < HS2_MAX_ENDPOINTS) {
                out->inf.input_endpoint_descs[in_count++] = e->desc;
            }
        } else if (out_count < HS2_MAX_ENDPOINTS) {
            out->inf.output_endpoint_descs[out_count++] = e->desc;
        }
    }
    return 0;
}

Result usbHs2AcquireUsbIf(UsbHsClientIfSession* s, const UsbHsInterface* interface) {
    memset(s, 0, sizeof(*s));

    const u32 id = interface->inf.ID;
    serviceAssumeDomain(&g_client);
    const Result rc = serviceDispatchIn(&g_client, 2, id,
        .out_num_objects = 1,
        .out_objects = &s->s,
    );
    log_write("[USBHS2] acquired: %u vid: %04x pid: %04x rc: 0x%X\n", id, interface->device_desc.idVendor, interface->device_desc.idProduct, rc);

    if (R_SUCCEEDED(rc)) {
        s->ID = id;
        s->inf = *interface;
    }
    return rc;
}

void usbHs2IfClose(UsbHsClientIfSession* s) {
    log_write("[USBHS2] closing: %d\n", s->ID);
    serviceClose(&s->s);
    CloseEvent(&s->eventCtrlXfer);
    memset(s, 0, sizeof(*s));
}

Result usbHs2IfResetDevice(UsbHsClientIfSession* s) {
    serviceAssumeDomain(&s->s);
    const Result rc = serviceDispatch(&s->s, 5);
    log_write("[USBHS2] reset: %d rc: 0x%X\n", s->ID, rc);
    return rc;
}

// waits until the control transfer has a report.
static Result WaitForCtrlReport(UsbHsClientIfSession* s, Hs2Report* out, u64 timeout) {
    const u64 start = armGetSystemTick();
    for (;;) {
        // cleared first, so a report that comes in after this signals it again.
        eventClear(&s->eventCtrlXfer);

        const Result rc = serviceDispatchOut(&s->s, 3, *out);
        if (rc != HS2_RESULT_NO_REPORT) {
            return rc;
        }

        const u64 elapsed = GetElapsed(start);
        if (elapsed >= timeout) {
            return MAKERESULT(Module_Libnx, LibnxError_Timeout);
        }
        eventWait(&s->eventCtrlXfer, HS2_MIN(timeout - elapsed, HS2_POLL_INTERVAL));
    }
}

static u8* GetCtrlPage(void) {
    if (!g_ctrl_page) {
        // whole pages are mapped, so it can't be shared with anything else.
        u8* page = aligned_alloc(HS2_PAGE, HS2_PAGE);
        if (page && !IsPlainHeap(page, HS2_PAGE)) {
            free(page);
            page = NULL;
        }
        g_ctrl_page = page;
    }
    return g_ctrl_page;
}

static Result CtrlXfer(UsbHsClientIfSession* s, u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, void* buffer, u32* transferredSize) {
    if (!eventActive(&s->eventCtrlXfer)) {
        const Result rc = GetEvent(&s->s, 1, &s->eventCtrlXfer);
        if (R_FAILED(rc)) {
            return rc;
        }
    }

    u8* data = GetCtrlPage();
    if (!data || wLength > HS2_PAGE) {
        return MAKERESULT(Module_Libnx, !data ? LibnxError_OutOfMemory : LibnxError_BadInput);
    }

    const bool is_in = bmRequestType & USB_ENDPOINT_IN;
    memset(data, 0, HS2_PAGE);
    if (!is_in && wLength) {
        memcpy(data, buffer, wLength);
    }
    armDCacheFlush(data, HS2_PAGE);

    const struct {
        u8 bmRequestType;
        u8 bRequest;
        u16 wValue;
        u16 wIndex;
        u16 wLength;
        u64 address;
        u64 unk;
    } in = { bmRequestType, bRequest, wValue, wIndex, wLength, (u64)data, 0 };
    _Static_assert(sizeof(in) == 0x18, "bad size");

    eventClear(&s->eventCtrlXfer);
    serviceAssumeDomain(&s->s);
    Result rc = serviceDispatchIn(&s->s, 2, in);
    if (R_FAILED(rc)) {
        return rc;
    }

    Hs2Report report = {0};
    rc = WaitForCtrlReport(s, &report, HS2_CTRL_TIMEOUT);
    if (R_FAILED(rc)) {
        // it has a report as well once it's cancelled. if there's none then the
        // device may still use the memory, so it's lost.
        Hs2Report cancelled = {0};
        serviceDispatch(&s->s, 10);
        if (R_FAILED(WaitForCtrlReport(s, &cancelled, HS2_CANCEL_TIMEOUT))) {
            log_write("[USBHS2] control transfer can't be stopped\n");
            g_ctrl_page = NULL;
        }
        return rc;
    }

    if (R_SUCCEEDED(report.result)) {
        *transferredSize = HS2_MIN(report.transferred, wLength);
        if (is_in && *transferredSize) {
            armDCacheFlush(data, HS2_PAGE);
            memcpy(buffer, data, *transferredSize);
        }
    }
    return report.result;
}

Result usbHs2IfCtrlXfer(UsbHsClientIfSession* s, u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, void* buffer, u32* transferredSize) {
    *transferredSize = 0;
    mutexLock(&g_ctrl_mutex);
    const Result rc = CtrlXfer(s, bmRequestType, bRequest, wValue, wIndex, wLength, buffer, transferredSize);
    mutexUnlock(&g_ctrl_mutex);

    if (R_FAILED(rc)) {
        log_write("[USBHS2] control: %02x %02x value: %04x index: %04x rc: 0x%X\n", bmRequestType, bRequest, wValue, wIndex, rc);
    }
    return rc;
}

static void FreeMemory(Hs2Memory* mem) {
    if (mem) {
        free(mem->reports);
        free(mem->data);
        free(mem);
    }
}

static Hs2Memory* AllocateMemory(void) {
    Hs2Memory* mem = calloc(1, sizeof(*mem));
    if (!mem) {
        return NULL;
    }

    mem->data = aligned_alloc(HS2_XFER_ALIGNMENT, HS2_XFER_SIZE);
    mem->reports = aligned_alloc(HS2_PAGE, HS2_PAGE);
    if (!mem->data || !mem->reports || !IsPlainHeap(mem->data, HS2_XFER_SIZE) || !IsPlainHeap(mem->reports, HS2_PAGE)) {
        FreeMemory(mem);
        return NULL;
    }

    memset(mem->data, 0, HS2_XFER_SIZE);
    memset(mem->reports, 0, HS2_PAGE);
    return mem;
}

Result usbHs2IfOpenUsbEp(UsbHsClientIfSession* s, UsbHsClientEpSession* ep, const struct usb_endpoint_descriptor* desc) {
    memset(ep, 0, sizeof(*ep));
    if (g_bind_failed) {
        return MAKERESULT(Module_Libnx, LibnxError_ShouldNotHappen);
    }

    Hs2Memory* mem = AllocateMemory();
    if (!mem) {
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    }

    Result rc = tmemCreateFromMemory(&mem->tmem, mem->reports, HS2_PAGE, Perm_Rw);
    if (R_FAILED(rc)) {
        FreeMemory(mem);
        return rc;
    }

    const struct {
        u8 address;
        u8 pad[3];
        u32 urb_count;
    } open_in = { desc->bEndpointAddress, {0}, HS2_URB_COUNT };
    _Static_assert(sizeof(open_in) == 0x8, "bad size");

    serviceAssumeDomain(&s->s);
    rc = serviceDispatchIn(&s->s, 4, open_in,
        .out_num_objects = 1,
        .out_objects = &ep->s,
    );
    if (R_FAILED(rc)) {
        log_write("[USBHS2] open endpoint: 0x%02X rc: 0x%X\n", desc->bEndpointAddress, rc);
        tmemClose(&mem->tmem);
        FreeMemory(mem);
        memset(ep, 0, sizeof(*ep));
        return rc;
    }

    ep->maxUrbCount = HS2_URB_COUNT;
    ep->ringbuf = mem;
    ep->desc = *desc;

    const struct {
        u32 data_size;
        u32 report_size;
        u64 data;
    } bind_in = { HS2_XFER_SIZE, HS2_PAGE, (u64)mem->data };
    _Static_assert(sizeof(bind_in) == 0x10, "bad size");

    serviceAssumeDomain(&ep->s);
    rc = serviceDispatchIn(&ep->s, 0, bind_in,
        .in_num_handles = 1,
        .in_handles = { mem->tmem.handle },
    );
    if (R_FAILED(rc)) {
        g_bind_failed = true;
    } else {
        rc = GetEvent(&ep->s, 1, &ep->eventXfer);
    }

    log_write("[USBHS2] open endpoint: 0x%02X packet: %u rc: 0x%X\n", desc->bEndpointAddress, desc->wMaxPacketSize, rc);
    if (R_FAILED(rc)) {
        usbHs2EpClose(ep);
    }
    return rc;
}

// takes one report out of the ring.
static bool TakeReport(Hs2Memory* mem, Hs2Report* out) {
    for (u32 i = 0; i < HS2_URB_COUNT; i++) {
        volatile Hs2Report* report = &mem->reports[i];
        const u32 id = __atomic_load_n(&report->id, __ATOMIC_ACQUIRE);
        if (id) {
            out->id = id;
            out->result = report->result;
            out->address = report->address;
            out->transferred = report->transferred;
            __atomic_store_n(&report->id, 0, __ATOMIC_SEQ_CST);
            return true;
        }
    }
    return false;
}

// waits until the transfer has a report.
static Result WaitForReport(UsbHsClientEpSession* s, Hs2Report* out, u64 timeout) {
    Hs2Memory* mem = s->ringbuf;
    const u64 start = armGetSystemTick();
    for (;;) {
        // cleared first, so a report that comes in after this signals it again.
        eventClear(&s->eventXfer);

        while (TakeReport(mem, out)) {
            if (out->id == mem->xfer_id) {
                mem->pending = false;
                return 0;
            }
            log_write("[USBHS2] report of another transfer: %u expected: %u rc: 0x%X\n", out->id, mem->xfer_id, out->result);
        }

        const u64 elapsed = GetElapsed(start);
        if (elapsed >= timeout) {
            return MAKERESULT(Module_Libnx, LibnxError_Timeout);
        }
        eventWait(&s->eventXfer, HS2_MIN(timeout - elapsed, HS2_POLL_INTERVAL));
    }
}

static void CancelXfer(UsbHsClientEpSession* s) {
    Hs2Memory* mem = s->ringbuf;
    Hs2Report report = {0};

    // this is refused if the device is gone, the transfer then ends by itself.
    const u32 id = mem->xfer_id;
    serviceAssumeDomain(&s->s);
    const Result rc = serviceDispatchIn(&s->s, 3, id);
    WaitForReport(s, &report, R_SUCCEEDED(rc) ? HS2_CANCEL_TIMEOUT : HS2_GONE_TIMEOUT);
    log_write("[USBHS2] cancelled: %u rc: 0x%X%s\n", id, rc, mem->pending ? " still pending" : "");
}

bool usbHs2EpClose(UsbHsClientEpSession* s) {
    Hs2Memory* mem = s->ringbuf;
    if (mem && mem->pending) {
        CancelXfer(s);
    }
    const bool stopped = !mem || !mem->pending;

    // the usb module lets go of the memory with this.
    serviceClose(&s->s);
    CloseEvent(&s->eventXfer);

    if (mem) {
        tmemClose(&mem->tmem);
        // it's lost if the transfer couldn't be stopped, the device may still use it.
        if (stopped) {
            FreeMemory(mem);
        }
    }
    memset(s, 0, sizeof(*s));
    return stopped;
}

// moves up to HS2_XFER_SIZE bytes, to or from the memory of the endpoint.
static Result Xfer(UsbHsClientEpSession* s, u32 size, u32* transferred, u64 timeout) {
    Hs2Memory* mem = s->ringbuf;
    Hs2Report report = {0};

    // from a transfer that could not be cancelled in time.
    if (mem->pending && R_FAILED(WaitForReport(s, &report, 0))) {
        return MAKERESULT(Module_Libnx, LibnxError_Timeout);
    }

    armDCacheFlush(mem->data, size);
    eventClear(&s->eventXfer);

    const struct {
        u32 offset;
        u32 unk;
    } in = {0};
    _Static_assert(sizeof(in) == 0x8, "bad size");

    const u32 urb_sizes[1] = { size };
    u32 id = 0;
    serviceAssumeDomain(&s->s);
    Result rc = serviceDispatchInOut(&s->s, 2, in, id,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In },
        .buffers = { { urb_sizes, sizeof(urb_sizes) } },
    );
    if (R_FAILED(rc)) {
        return rc;
    }

    mem->xfer_id = id;
    mem->pending = true;
    rc = WaitForReport(s, &report, timeout);
    if (R_FAILED(rc)) {
        CancelXfer(s);
        return rc;
    }

    if (report.transferred > size) {
        return MAKERESULT(Module_Libnx, LibnxError_BadUsbCommsRead);
    }
    *transferred = report.transferred;
    armDCacheFlush(mem->data, size);
    return report.result;
}

Result usbHs2EpXfer(UsbHsClientEpSession* s, void* buffer, u32 size, u32* transferredSize, u64 timeout) {
    Hs2Memory* mem = s->ringbuf;
    const bool is_in = s->desc.bEndpointAddress & USB_ENDPOINT_IN;
    u8* ptr = buffer;

    *transferredSize = 0;
    while (size) {
        const u32 chunk = HS2_MIN(size, HS2_XFER_SIZE);
        if (!is_in) {
            memcpy(mem->data, ptr, chunk);
        }

        u32 moved = 0;
        const Result rc = Xfer(s, chunk, &moved, timeout);
        if (is_in) {
            memcpy(ptr, mem->data, moved);
        }
        *transferredSize += moved;

        // a short transfer is the last one.
        if (R_FAILED(rc) || moved != chunk) {
            return rc;
        }
        ptr += chunk;
        size -= chunk;
    }
    return 0;
}
