#include "service_guard.h"
#include <string.h>
#include "arm/cache.h"
#include "runtime/hosversion.h"
#include "services/usbhs.h"

static Service g_usbHsSrv;
static Event g_usbHsInterfaceStateChangeEvent = {0};

#if defined(__SWITCH2__)
// [Switch 2] usb:hs has another interface. Its root has one command, which opens a client with an interface filter.
// The service assigns matching interfaces to that client, one at a time. An endpoint is bound to memory once, and
// moves data only between the device and that memory.
#include <stddef.h>
#include "arm/counter.h"
#include "kernel/mutex.h"
#include "kernel/svc.h"
#include "../runtime/alloc.h"

#define USBHS_NO_INTERFACE   0x725     ///< Client command 1: no interface is assigned to the client.
#define USBHS_NO_CTRL_REPORT 0x57D25   ///< Command 3: no report yet, the event will be signaled again. Command 2: an earlier transfer has no report yet, or its report was not read.

#define USBHS_PAGE_SIZE      0x1000
#define USBHS_MAX_XFER_SIZE  0x40000   ///< Larger transfers were not tested.
#define USBHS_XFER_MEM_ALIGN 0x10000   ///< Transfers of USBHS_MAX_XFER_SIZE were tested with this alignment only.
#define USBHS_REPORT_COUNT   4         ///< Report slots of an endpoint. The service takes this count when the endpoint is opened.

#define USBHS_CANCEL_TIMEOUT_NS 2000000000UL
#define USBHS_RETURN_TIMEOUT_NS 1000000000UL
#define USBHS_POLL_NS           1000000UL
#define USBHS_CLOSE_CHECK_NS    100000000UL
#define USBHS_CTRL_TIMEOUT_NS   5000000000UL

/// Output of client command 1: the interface that is assigned to the client.
typedef struct {
    s32 ID;
    u32 unk_x4[5];
    struct usb_device_descriptor device_desc;
    struct usb_interface_descriptor interface_desc;
    u8 unk_x33[3];
    struct {
        u8 is_present;
        struct usb_endpoint_descriptor desc;
    } NX_PACKED endpoints[30];
    u16 unk_x126;
} NX_PACKED UsbHsAssignedInterface;

static_assert(offsetof(UsbHsAssignedInterface, endpoints) == 0x36, "UsbHsAssignedInterface endpoints offset");
static_assert(sizeof(UsbHsAssignedInterface) == 0x128, "UsbHsAssignedInterface size");

/// The result of one transfer. The service returns it for a control transfer, and writes it to a slot for an endpoint.
typedef struct {
    u32 xfer_id;   ///< Not 0 in a filled slot. The service writes this after the other members, we clear it to free the slot.
    Result res;
    u64 address;
    u64 transferred_size;
} UsbHsNativeReport;

static_assert(sizeof(UsbHsNativeReport) == 0x18, "UsbHsNativeReport size");

/// An open endpoint, see UsbHsClientEpSession::ringbuf. The service has access to the data and to the report page.
typedef struct UsbHsEpMemory {
    u8 data[USBHS_MAX_XFER_SIZE];
    union {
        UsbHsNativeReport reports[USBHS_REPORT_COUNT];
        u8 report_page[USBHS_PAGE_SIZE];
    };

    struct UsbHsEpMemory* next;
    Service s;
    Event event;
    TransferMemory tmem;

    u32 xfer_id;           ///< 0 while no transfer is running.
    u32 requested_size;
    void* user_buffer;
    u64 user_id;
} UsbHsEpMemory;

static Service g_usbHsClient;
static Mutex g_usbHsEpMutex;           ///< Protects the list, and the transfer state of the endpoints in it.
static UsbHsEpMemory* g_usbHsEpList;   ///< The open endpoints.

static void _usbHsEpDelete(UsbHsEpMemory* mem);

NX_GENERATE_SERVICE_GUARD(usbHs);

Result _usbHsInitialize(void) {
    Result rc = smGetService(&g_usbHsSrv, "usb:hs");

    if (R_SUCCEEDED(rc))
        rc = serviceConvertToDomain(&g_usbHsSrv);

    return rc;
}

void _usbHsCleanup(void) {
    // The service keeps the memory of an endpoint that is still open.
    mutexLock(&g_usbHsEpMutex);
    while (g_usbHsEpList) {
        UsbHsEpMemory* mem = g_usbHsEpList;
        g_usbHsEpList = mem->next;
        _usbHsEpDelete(mem);
    }
    mutexUnlock(&g_usbHsEpMutex);

    serviceClose(&g_usbHsClient);
    // A copy of the caller's available event, see usbHsCreateInterfaceAvailableEvent: not ours to close.
    memset(&g_usbHsInterfaceStateChangeEvent, 0, sizeof(g_usbHsInterfaceStateChangeEvent));
    serviceClose(&g_usbHsSrv);
}

Service* usbHsGetServiceSession(void) {
    return &g_usbHsSrv;
}

Event* usbHsGetInterfaceStateChangeEvent(void) {
    return &g_usbHsInterfaceStateChangeEvent;
}

static Result _usbHsGetEvent(Service* srv, Event* out_event, bool autoclear, u32 cmd_id) {
    Handle tmp_handle = INVALID_HANDLE;

    serviceAssumeDomain(srv);
    Result rc = serviceDispatch(srv, cmd_id,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &tmp_handle,
    );
    if (R_SUCCEEDED(rc)) eventLoadRemote(out_event, tmp_handle, autoclear);
    return rc;
}

static Result _usbHsOpenClientSession(const UsbHsInterfaceFilter* filter) {
    // The service has a rule for each field: the value in the upper half, and 1 in the lowest byte if the rule is used.
    #define _RULE(_name, _shift) ((filter->Flags & UsbHsInterfaceFilterFlags_##_name) ? ((u32)filter->_name << (_shift)) | 1 : 0)
    const struct {
        u32 device_rules[4];
        u16 class_rules[6];
        u32 unk_x1c;
        u64 unk_x20;
    } in = {
        .device_rules = { _RULE(idVendor, 16), _RULE(idProduct, 16), _RULE(bcdDevice_Min, 16), _RULE(bcdDevice_Max, 16) },
        .class_rules = {
            _RULE(bDeviceClass, 8), _RULE(bDeviceSubClass, 8), _RULE(bDeviceProtocol, 8),
            _RULE(bInterfaceClass, 8), _RULE(bInterfaceSubClass, 8), _RULE(bInterfaceProtocol, 8),
        },
    };
    #undef _RULE
    static_assert(sizeof(in) == 0x28, "Size of the client filter");

    serviceAssumeDomain(&g_usbHsSrv);
    return serviceDispatchIn(&g_usbHsSrv, 0, in,
        .in_num_handles = 1,
        .in_handles = { CUR_PROCESS_HANDLE },
        .out_num_objects = 1,
        .out_objects = &g_usbHsClient,
    );
}

Result usbHsCreateInterfaceAvailableEvent(Event* out_event, bool autoclear, u8 index, const UsbHsInterfaceFilter* filter) {
    NX_IGNORE_ARG(index);

    // usbHsDestroyInterfaceAvailableEvent closes the client only for an active event, so a failed call must not leave one.
    memset(out_event, 0, sizeof(*out_event));

    // Without a filter the service would assign every device to this client, those of the system included.
    if (filter->Flags == 0)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (serviceIsActive(&g_usbHsClient))
        return MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized);

    Result rc = _usbHsOpenClientSession(filter);
    if (R_SUCCEEDED(rc)) {
        rc = _usbHsGetEvent(&g_usbHsClient, out_event, autoclear, 0);
        if (R_FAILED(rc)) {
            serviceAssumeDomain(&g_usbHsClient);
            serviceClose(&g_usbHsClient);
        }
    }
    // The service has no state change event, and a process may not create one (svcCreateEvent is privileged).
    // Callers wait on both, so they get the same event twice. The first one in a waitMulti list takes the signal.
    if (R_SUCCEEDED(rc))
        g_usbHsInterfaceStateChangeEvent = *out_event;
    return rc;
}

Result usbHsDestroyInterfaceAvailableEvent(Event* event, u8 index) {
    NX_IGNORE_ARG(index);

    // The client belongs to the caller that got the event.
    if (eventActive(event)) {
        serviceClose(&g_usbHsClient);
        memset(&g_usbHsInterfaceStateChangeEvent, 0, sizeof(g_usbHsInterfaceStateChangeEvent));
    }
    eventClose(event);
    return 0;
}

// The service has one endpoint list for both directions, with unused entries at any index. UsbHsInterface has one packed list for each direction.
static void _usbHsConvertAssignedInterface(const UsbHsAssignedInterface* in, UsbHsInterface* out) {
    const size_t max_in = sizeof(out->inf.input_endpoint_descs) / sizeof(out->inf.input_endpoint_descs[0]);
    const size_t max_out = sizeof(out->inf.output_endpoint_descs) / sizeof(out->inf.output_endpoint_descs[0]);
    size_t num_in = 0, num_out = 0;

    memset(out, 0, sizeof(*out));
    out->inf.ID = in->ID;
    out->inf.interface_desc = in->interface_desc;
    out->device_desc = in->device_desc;

    for (size_t i=0; i<sizeof(in->endpoints)/sizeof(in->endpoints[0]); i++) {
        if (!in->endpoints[i].is_present) continue;

        const struct usb_endpoint_descriptor* desc = &in->endpoints[i].desc;
        if (desc->bEndpointAddress & USB_ENDPOINT_IN) {
            if (num_in < max_in) out->inf.input_endpoint_descs[num_in++] = *desc;
        }
        else {
            if (num_out < max_out) out->inf.output_endpoint_descs[num_out++] = *desc;
        }
    }
}

Result usbHsQueryAvailableInterfaces(const UsbHsInterfaceFilter* filter, UsbHsInterface* interfaces, size_t interfaces_maxsize, s32* total_entries) {
    NX_IGNORE_ARG(filter);

    if (!serviceIsActive(&g_usbHsClient))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (interfaces_maxsize < sizeof(UsbHsInterface))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    UsbHsAssignedInterface assigned = {0};

    serviceAssumeDomain(&g_usbHsClient);
    Result rc = serviceDispatch(&g_usbHsClient, 1,
        .buffer_attrs = { SfBufferAttr_FixedSize | SfBufferAttr_HipcPointer | SfBufferAttr_Out },
        .buffers = { { &assigned, sizeof(assigned) } },
    );
    if (R_FAILED(rc) && rc != USBHS_NO_INTERFACE) return rc;

    const s32 total = R_SUCCEEDED(rc) ? 1 : 0;
    if (total) _usbHsConvertAssignedInterface(&assigned, interfaces);
    if (total_entries) *total_entries = total;
    return 0;
}

Result usbHsQueryAllInterfaces(const UsbHsInterfaceFilter* filter, UsbHsInterface* interfaces, size_t interfaces_maxsize, s32* total_entries) {
    NX_IGNORE_ARG(filter);
    NX_IGNORE_ARG(interfaces);
    NX_IGNORE_ARG(interfaces_maxsize);
    NX_IGNORE_ARG(total_entries);
    return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
}

Result usbHsQueryAcquiredInterfaces(UsbHsInterface* interfaces, size_t interfaces_maxsize, s32* total_entries) {
    NX_IGNORE_ARG(interfaces);
    NX_IGNORE_ARG(interfaces_maxsize);
    NX_IGNORE_ARG(total_entries);
    return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
}

Result usbHsAcquireUsbIf(UsbHsClientIfSession* s, UsbHsInterface *interface) {
    if (!serviceIsActive(&g_usbHsClient))
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    memset(s, 0, sizeof(UsbHsClientIfSession));
    memcpy(&s->inf, interface, sizeof(UsbHsInterface));
    s->ID = interface->inf.ID;

    const u32 id = s->ID;
    serviceAssumeDomain(&g_usbHsClient);
    return serviceDispatchIn(&g_usbHsClient, 2, id,
        .out_num_objects = 1,
        .out_objects = &s->s,
    );
}

void usbHsIfClose(UsbHsClientIfSession* s) {
    serviceAssumeDomain(&s->s);
    serviceClose(&s->s);
    eventClose(&s->eventCtrlXfer);
    memset(s, 0, sizeof(UsbHsClientIfSession));
}

Result usbHsIfSetInterface(UsbHsClientIfSession* s, UsbHsInterfaceInfo* inf, u8 id) {
    NX_IGNORE_ARG(s);
    NX_IGNORE_ARG(inf);
    NX_IGNORE_ARG(id);
    return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
}

Result usbHsIfGetAlternateInterface(UsbHsClientIfSession* s, UsbHsInterfaceInfo* inf, u8 id) {
    NX_IGNORE_ARG(s);
    NX_IGNORE_ARG(inf);
    NX_IGNORE_ARG(id);
    return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
}

Result usbHsIfGetInterface(UsbHsClientIfSession* s, UsbHsInterfaceInfo* inf) {
    NX_IGNORE_ARG(s);
    NX_IGNORE_ARG(inf);
    return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
}

Result usbHsIfGetCurrentFrame(UsbHsClientIfSession* s, u32* out) {
    NX_IGNORE_ARG(s);
    NX_IGNORE_ARG(out);
    return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
}

static Result _usbHsIfCtrlXferAsync(UsbHsClientIfSession* s, u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, void* buffer) {
    const struct {
        u8 bmRequestType;
        u8 bRequest;
        u16 wValue;
        u16 wIndex;
        u16 wLength;
        u64 buffer;
        u64 unk_x10;
    } in = { bmRequestType, bRequest, wValue, wIndex, wLength, (u64)buffer, 0 };

    serviceAssumeDomain(&s->s);
    return serviceDispatchIn(&s->s, 2, in);
}

static Result _usbHsIfGetCtrlXferReport(UsbHsClientIfSession* s, UsbHsNativeReport* report) {
    serviceAssumeDomain(&s->s);
    return serviceDispatchOut(&s->s, 3, *report);
}

// The service can keep memory for a short time after it has finished with it. Memory that does not come back is not freed.
static void _usbHsFreeSharedMemory(void* memory, size_t size) {
    const u64 start = armGetSystemTick();
    uintptr_t cursor = (uintptr_t)memory;
    const uintptr_t end = cursor + size;

    while (cursor < end) {
        MemoryInfo info;
        u32 page_info;
        if (R_SUCCEEDED(svcQueryMemory(&info, &page_info, cursor)) && info.perm == Perm_Rw && info.attr == 0)
            cursor = info.addr + info.size;
        else if (armTicksToNs(armGetSystemTick() - start) < USBHS_RETURN_TIMEOUT_NS)
            svcSleepThread(USBHS_POLL_NS);
        else
            return;
    }
    __libnx_free(memory);
}

// cancelled: set when command 10 was sent. NULL: a transfer without a result after limit is left running.
static Result _usbHsIfCtrlXfer(UsbHsClientIfSession* s, u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, void* buffer, u32* transferredSize, u64 limit, bool* cancelled) {
    Result rc=0;
    bool dir = (bmRequestType & USB_ENDPOINT_IN) != 0;
    UsbHsNativeReport report;

    if (wLength > USBHS_PAGE_SIZE) return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    // The event is not loaded when the interface is acquired, only here at the first control transfer.
    if (!eventActive(&s->eventCtrlXfer)) {
        rc = _usbHsGetEvent(&s->s, &s->eventCtrlXfer, false, 1);
        if (R_FAILED(rc)) return rc;
    }

    // A transfer that was given up can end later, and the service refuses a new one while its report is unread.
    // The report is taken if it is there. If not, the new transfer is tried all the same: one may never come.
    // event0 holds no event on Switch 2: its autoclear member marks such a transfer of this session.
    if (s->event0.autoclear) {
        eventClear(&s->eventCtrlXfer);
        if (R_SUCCEEDED(_usbHsIfGetCtrlXferReport(s, &report))) s->event0.autoclear = false;
    }

    // The service only accepts a whole page, also when there is no data.
    void* page = __libnx_aligned_alloc(USBHS_PAGE_SIZE, USBHS_PAGE_SIZE);
    if (page == NULL) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);

    memset(page, 0, USBHS_PAGE_SIZE); // Old heap data must not reach the caller or the device.
    if (!dir && wLength) memcpy(page, buffer, wLength);

    // Needed for both directions: a dirty line could be written back over the data from the device.
    armDCacheFlush(page, USBHS_PAGE_SIZE);

    rc = _usbHsIfCtrlXferAsync(s, bmRequestType, bRequest, wValue, wIndex, wLength, page);
    if (R_FAILED(rc)) {
        _usbHsFreeSharedMemory(page, USBHS_PAGE_SIZE);
        if (R_VALUE(rc) != USBHS_NO_CTRL_REPORT) return rc;
        s->event0.autoclear = true; // An earlier transfer still holds the interface: the next call takes its report.
        return KERNELRESULT(TimedOut);
    }
    s->event0.autoclear = false; // The service took this transfer, so it holds no older one.

    memset(&report, 0, sizeof(report));
    u64 start = armGetSystemTick();
    bool given_up = false; // command 10 was sent
    do {
        // On failure the transfer can still use the page, so the page is not freed.
        // The wait is short: the report is also asked for without a signal.
        rc = eventWait(&s->eventCtrlXfer, USBHS_CLOSE_CHECK_NS);
        if (R_FAILED(rc) && R_VALUE(rc) != KERNELRESULT(TimedOut)) goto left;

        // Clear before the query: a signal that comes after the query then stays for the next wait.
        eventClear(&s->eventCtrlXfer);
        rc = _usbHsIfGetCtrlXferReport(s, &report);

        // A device that does not answer must not stop the caller for ever.
        const u64 waited = armTicksToNs(armGetSystemTick() - start);
        if (R_VALUE(rc) == USBHS_NO_CTRL_REPORT && !given_up && waited >= limit) {
            if (!cancelled) {
                rc = KERNELRESULT(TimedOut);
                goto left;
            }
            serviceAssumeDomain(&s->s);
            serviceDispatch(&s->s, 10);
            given_up = *cancelled = true;
            start = armGetSystemTick(); // The cancelled transfer gets its own time to report.
        } else if (R_VALUE(rc) == USBHS_NO_CTRL_REPORT && given_up && waited >= USBHS_CANCEL_TIMEOUT_NS) {
            rc = KERNELRESULT(TimedOut);
            goto left;
        }
    } while (R_VALUE(rc) == USBHS_NO_CTRL_REPORT);
    if (R_FAILED(rc)) goto left;
    if (given_up) report.res = KERNELRESULT(TimedOut);

    u32 size = report.transferred_size < wLength ? report.transferred_size : wLength;
    if (dir && size) {
        armDCacheFlush(page, size); // Remove stale lines before the read.
        memcpy(buffer, page, size);
    }
    _usbHsFreeSharedMemory(page, USBHS_PAGE_SIZE);

    *transferredSize = size;
    return report.res;

left: // The page is not freed here, see above.
    s->event0.autoclear = true;
    return rc;
}

Result usbHsIfCtrlXfer(UsbHsClientIfSession* s, u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, void* buffer, u32* transferredSize) {
    bool cancelled = false;
    const Result rc = _usbHsIfCtrlXfer(s, bmRequestType, bRequest, wValue, wIndex, wLength, buffer, transferredSize, USBHS_CTRL_TIMEOUT_NS, &cancelled);
    // After command 10, bulk transfers of the interface may not move until another control transfer completes.
    // GET_STATUS of the device does it. It is not cancelled itself: that would make the same state again.
    if (cancelled) {
        u16 status;
        u32 size;
        _usbHsIfCtrlXfer(s, USB_ENDPOINT_IN, USB_REQUEST_GET_STATUS, 0, 0, sizeof(status), &status, &size, USBHS_CANCEL_TIMEOUT_NS, NULL);
    }
    return rc;
}

static Result _usbHsIfOpenUsbEp(UsbHsClientIfSession* s, Service* out, u8 bEndpointAddress) {
    const struct {
        u8 bEndpointAddress;
        u8 pad[3];
        u32 report_count;
    } in = { bEndpointAddress, {0}, USBHS_REPORT_COUNT };

    serviceAssumeDomain(&s->s);
    return serviceDispatchIn(&s->s, 4, in,
        .out_num_objects = 1,
        .out_objects = out,
    );
}

// The service accepts this once per endpoint.
static Result _usbHsEpBindMemory(UsbHsEpMemory* mem) {
    const struct {
        u32 data_size;
        u32 report_size;
        u64 data;
    } in = { sizeof(mem->data), sizeof(mem->report_page), (u64)mem->data };

    serviceAssumeDomain(&mem->s);
    return serviceDispatchIn(&mem->s, 0, in,
        .in_num_handles = 1,
        .in_handles = { mem->tmem.handle },
    );
}

// Moves the report of the running transfer to out, which ends the transfer. Returns false if there is no report yet.
static bool _usbHsEpPollXfer(UsbHsEpMemory* mem, UsbHsXferReport* out) {
    bool found = false;

    for (UsbHsNativeReport* slot = mem->reports; slot < mem->reports + USBHS_REPORT_COUNT; slot++) {
        const u32 xfer_id = __atomic_load_n(&slot->xfer_id, __ATOMIC_ACQUIRE);
        // One transfer runs at a time, so any report is its report.
        if (xfer_id && mem->xfer_id) {
            out->xferId = mem->xfer_id;
            out->res = slot->res;
            out->requestedSize = mem->requested_size;
            out->transferredSize = slot->transferred_size < mem->requested_size ? slot->transferred_size : mem->requested_size;
            out->id = mem->user_id;
            found = true;
        }
        if (xfer_id) __atomic_store_n(&slot->xfer_id, 0, __ATOMIC_RELEASE);
    }

    if (found) mem->xfer_id = 0;
    return found;
}

// Closes an endpoint that is not in the list, so no other thread uses its memory.
static void _usbHsEpDelete(UsbHsEpMemory* mem) {
    if (mem->xfer_id) {
        serviceAssumeDomain(&mem->s);
        serviceDispatchIn(&mem->s, 3, mem->xfer_id);

        // A cancelled transfer ends with a report, like any other. The event is not used here: another thread can clear it.
        UsbHsXferReport report;
        const u64 start = armGetSystemTick();
        while (!_usbHsEpPollXfer(mem, &report) && armTicksToNs(armGetSystemTick() - start) < USBHS_CANCEL_TIMEOUT_NS)
            svcSleepThread(USBHS_POLL_NS);
    }

    serviceClose(&mem->s);
    eventClose(&mem->event);
    tmemClose(&mem->tmem);

    // A transfer that did not stop can still use the memory, so it is not freed then.
    if (mem->xfer_id == 0) _usbHsFreeSharedMemory(mem, offsetof(UsbHsEpMemory, next));
}

// Returns the link to the endpoint of a session, which is NULL after usbHsEpClose or usbHsExit. g_usbHsEpMutex must be locked.
// Memory can get the address of an endpoint that was closed before, so this compares the handle of the event too.
static UsbHsEpMemory** _usbHsEpFind(const UsbHsClientEpSession* s) {
    UsbHsEpMemory** link = &g_usbHsEpList;
    while (*link && (*link != s->ringbuf || (*link)->event.revent != s->eventXfer.revent))
        link = &(*link)->next;
    return link;
}

Result usbHsIfOpenUsbEp(UsbHsClientIfSession* s, UsbHsClientEpSession* ep, u16 maxUrbCount, u32 maxXferSize, struct usb_endpoint_descriptor *desc) {
    NX_IGNORE_ARG(maxXferSize);
    memset(ep, 0, sizeof(UsbHsClientEpSession));

    UsbHsEpMemory* mem = __libnx_aligned_alloc(USBHS_XFER_MEM_ALIGN, sizeof(UsbHsEpMemory));
    if (mem == NULL)
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    memset(mem, 0, sizeof(UsbHsEpMemory));
    armDCacheFlush(mem->data, sizeof(mem->data));

    Result rc = tmemCreateFromMemory(&mem->tmem, mem->report_page, sizeof(mem->report_page), Perm_Rw);
    if (R_SUCCEEDED(rc)) rc = _usbHsIfOpenUsbEp(s, &mem->s, desc->bEndpointAddress);
    if (R_SUCCEEDED(rc)) rc = _usbHsEpBindMemory(mem);
    if (R_SUCCEEDED(rc)) rc = _usbHsGetEvent(&mem->s, &mem->event, false, 1);

    if (R_FAILED(rc)) {
        _usbHsEpDelete(mem);
        return rc;
    }

    ep->s = mem->s;
    ep->eventXfer = mem->event;
    ep->maxUrbCount = maxUrbCount;
    ep->ringbuf = mem;
    ep->desc = *desc;

    mutexLock(&g_usbHsEpMutex);
    mem->next = g_usbHsEpList;
    g_usbHsEpList = mem;
    mutexUnlock(&g_usbHsEpMutex);
    return 0;
}

Result usbHsIfResetDevice(UsbHsClientIfSession* s) {
    serviceAssumeDomain(&s->s);
    return serviceDispatch(&s->s, 5);
}

void usbHsEpClose(UsbHsClientEpSession* s) {
    mutexLock(&g_usbHsEpMutex);
    UsbHsEpMemory** link = _usbHsEpFind(s);
    UsbHsEpMemory* mem = *link;
    if (mem) *link = mem->next;
    memset(s, 0, sizeof(UsbHsClientEpSession));
    mutexUnlock(&g_usbHsEpMutex);

    if (mem) _usbHsEpDelete(mem);
}

static Result _usbHsEpStartXfer(UsbHsEpMemory* mem, u32 size, u32* xfer_id) {
    const struct {
        u32 offset;
        u32 unk_x4;
    } in = { 0, 0 };

    serviceAssumeDomain(&mem->s);
    return serviceDispatchInOut(&mem->s, 2, in, *xfer_id,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In },
        .buffers = { { &size, sizeof(size) } },
    );
}

Result usbHsEpPostBufferAsync(UsbHsClientEpSession* s, void* buffer, u32 size, u64 id, u32* xferId) {
    Result rc=0;

    mutexLock(&g_usbHsEpMutex);
    UsbHsEpMemory* mem = *_usbHsEpFind(s);
    if (mem == NULL)
        rc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    else if (size == 0 || size > USBHS_MAX_XFER_SIZE || mem->xfer_id)
        rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);

    if (R_SUCCEEDED(rc)) {
        if (!(s->desc.bEndpointAddress & USB_ENDPOINT_IN)) memcpy(mem->data, buffer, size);
        armDCacheFlush(mem->data, size);
        eventClear(&mem->event);
        UsbHsXferReport unused;
        _usbHsEpPollXfer(mem, &unused); // No transfer runs: this only empties the report slots.
        rc = _usbHsEpStartXfer(mem, size, xferId);
    }
    if (R_SUCCEEDED(rc)) {
        mem->xfer_id = *xferId;
        mem->requested_size = size;
        mem->user_buffer = buffer;
        mem->user_id = id;
    }
    mutexUnlock(&g_usbHsEpMutex);
    return rc;
}

Result usbHsEpGetXferReport(UsbHsClientEpSession* s, UsbHsXferReport* reports, u32 max_reports, u32* count) {
    Result rc=0;

    *count = 0;
    mutexLock(&g_usbHsEpMutex);
    UsbHsEpMemory* mem = *_usbHsEpFind(s);
    if (mem == NULL)
        rc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    else if (max_reports && _usbHsEpPollXfer(mem, reports)) {
        if ((s->desc.bEndpointAddress & USB_ENDPOINT_IN) && reports->transferredSize) {
            armDCacheFlush(mem->data, reports->transferredSize);
            memcpy(mem->user_buffer, mem->data, reports->transferredSize);
        }
        *count = 1;
    }
    mutexUnlock(&g_usbHsEpMutex);
    return rc;
}

Result usbHsEpPostBuffer(UsbHsClientEpSession* s, void* buffer, u32 size, u32* transferredSize) {
    u32 total=0;
    Result rc=0;

    do {
        const u32 remaining = size - total;
        const u32 chunk = remaining < USBHS_MAX_XFER_SIZE ? remaining : USBHS_MAX_XFER_SIZE;
        u32 xferId=0, count=0;
        UsbHsXferReport report = {0};

        rc = usbHsEpPostBufferAsync(s, (u8*)buffer + total, chunk, 0, &xferId);

        while (R_SUCCEEDED(rc) && count == 0) {
            // The wait has an end: another thread can close the endpoint, and then a signal is not certain to arrive.
            rc = eventWait(&s->eventXfer, USBHS_CLOSE_CHECK_NS);
            if (R_SUCCEEDED(rc)) eventClear(&s->eventXfer);
            if (R_SUCCEEDED(rc) || R_VALUE(rc) == KERNELRESULT(TimedOut)) rc = usbHsEpGetXferReport(s, &report, 1, &count);
        }

        if (R_SUCCEEDED(rc)) rc = report.res;
        total += report.transferredSize;
        if (report.transferredSize < chunk) break; // Also the end of the data, if the device sends less.
    } while (R_SUCCEEDED(rc) && total < size);

    *transferredSize = total;
    return rc;
}

Result usbHsEpBatchBufferAsync(UsbHsClientEpSession* s, void* buffer, u32* urbs, u32 urbCount, u64 id, u32 unk1, u32 unk2, u32* xferId) {
    NX_IGNORE_ARG(s);
    NX_IGNORE_ARG(buffer);
    NX_IGNORE_ARG(urbs);
    NX_IGNORE_ARG(urbCount);
    NX_IGNORE_ARG(id);
    NX_IGNORE_ARG(unk1);
    NX_IGNORE_ARG(unk2);
    NX_IGNORE_ARG(xferId);
    return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
}

Result usbHsEpCreateSmmuSpace(UsbHsClientEpSession* s, void* buffer, u32 size) {
    NX_IGNORE_ARG(s);
    NX_IGNORE_ARG(buffer);
    NX_IGNORE_ARG(size);
    return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
}

Result usbHsEpShareReportRing(UsbHsClientEpSession* s, void* buffer, size_t size) {
    NX_IGNORE_ARG(s);
    NX_IGNORE_ARG(buffer);
    NX_IGNORE_ARG(size);
    return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
}
#else
static Result _usbHsBindClientProcess(Handle prochandle);
static Result _usbHsGetEvent(Service* srv, Event* out_event, bool autoclear, u32 cmd_id);

NX_GENERATE_SERVICE_GUARD(usbHs);

Result _usbHsInitialize(void) {
    Result rc = 0;

    rc = smGetService(&g_usbHsSrv, "usb:hs");

    if (R_SUCCEEDED(rc)) {
        rc = serviceConvertToDomain(&g_usbHsSrv);
    }

    if (R_SUCCEEDED(rc) && hosversionAtLeast(2,0,0))
        rc = _usbHsBindClientProcess(CUR_PROCESS_HANDLE);

    // GetInterfaceStateChangeEvent
    if (R_SUCCEEDED(rc))
        rc = _usbHsGetEvent(&g_usbHsSrv, &g_usbHsInterfaceStateChangeEvent, false, hosversionAtLeast(2,0,0) ? 6 : 5);

    return rc;
}

void _usbHsCleanup(void) {
    eventClose(&g_usbHsInterfaceStateChangeEvent);
    serviceClose(&g_usbHsSrv);
}

Service* usbHsGetServiceSession(void) {
    return &g_usbHsSrv;
}

Event* usbHsGetInterfaceStateChangeEvent(void) {
    return &g_usbHsInterfaceStateChangeEvent;
}

static Result _usbHsGetHandle(Service* srv, Handle* handle_out, u32 cmd_id) {
    serviceAssumeDomain(srv);
    return serviceDispatch(srv, cmd_id,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = handle_out,
    );
}

static Result _usbHsGetEvent(Service* srv, Event* out_event, bool autoclear, u32 cmd_id) {
    Handle tmp_handle = INVALID_HANDLE;
    Result rc = 0;

    rc = _usbHsGetHandle(srv, &tmp_handle, cmd_id);
    if (R_SUCCEEDED(rc)) eventLoadRemote(out_event, tmp_handle, autoclear);
    return rc;
}

static Result _usbHsCmdNoIO(Service* srv, u64 cmd_id) {
    serviceAssumeDomain(srv);
    return serviceDispatch(srv, cmd_id);
}

static Result _usbHsCmdInU8NoOut(Service* srv, u8 inval, u32 cmd_id) {
    serviceAssumeDomain(srv);
    return serviceDispatchIn(srv, cmd_id, inval);
}

static Result _usbDsCmdNoInOutU32(Service* srv, u32 *out, u32 cmd_id) {
    serviceAssumeDomain(srv);
    return serviceDispatchOut(srv, cmd_id, *out);
}

static Result _usbHsCmdRecvBufNoOut(Service* srv, void* buffer, size_t size, u32 cmd_id) {
    serviceAssumeDomain(srv);
    return serviceDispatch(srv, cmd_id,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { buffer, size } },
    );
}

static Result _usbHsBindClientProcess(Handle prochandle) {
    serviceAssumeDomain(&g_usbHsSrv);
    return serviceDispatch(&g_usbHsSrv, 0,
        .in_num_handles = 1,
        .in_handles = { prochandle },
    );
}

// The INPUT/OUTPUT endpoint descriptors were swapped with [8.0.0+], however the sysmodule code which writes this output struct was basically unchanged.
static void _usbHsConvertInterfaceInfoToV8(UsbHsInterfaceInfo *info) {
    UsbHsInterfaceInfo tmp;
    if (hosversionAtLeast(8,0,0) || info==NULL) return;

    memcpy(&tmp, info, sizeof(UsbHsInterfaceInfo));

    memcpy(info->output_endpoint_descs, tmp.input_endpoint_descs, sizeof(tmp.input_endpoint_descs));
    memcpy(info->input_endpoint_descs, tmp.output_endpoint_descs, sizeof(tmp.output_endpoint_descs));
    memcpy(info->output_ss_endpoint_companion_descs, tmp.input_ss_endpoint_companion_descs, sizeof(tmp.input_ss_endpoint_companion_descs));
    memcpy(info->input_ss_endpoint_companion_descs, tmp.output_ss_endpoint_companion_descs, sizeof(tmp.output_ss_endpoint_companion_descs));
}

static void _usbHsConvertInterfacesToV8(UsbHsInterface* interfaces, s32 total_entries) {
    for (s32 i=0; i<total_entries; i++) {
        _usbHsConvertInterfaceInfoToV8(&interfaces[i].inf);
    }
}

static Result _usbHsQueryInterfaces(u32 base_cmdid, const UsbHsInterfaceFilter* filter, UsbHsInterface* interfaces, size_t interfaces_maxsize, s32* total_entries) {
    serviceAssumeDomain(&g_usbHsSrv);
    s32 tmp=0;
    Result rc = serviceDispatchInOut(&g_usbHsSrv, hosversionAtLeast(2,0,0) ? base_cmdid+1 : base_cmdid, *filter, tmp,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { interfaces, interfaces_maxsize } },
    );
    if (R_SUCCEEDED(rc) && total_entries) *total_entries = tmp;
    if (R_SUCCEEDED(rc)) _usbHsConvertInterfacesToV8(interfaces, tmp);
    return rc;
}

Result usbHsQueryAllInterfaces(const UsbHsInterfaceFilter* filter, UsbHsInterface* interfaces, size_t interfaces_maxsize, s32* total_entries) {
    return _usbHsQueryInterfaces(0, filter, interfaces, interfaces_maxsize, total_entries);
}

Result usbHsQueryAvailableInterfaces(const UsbHsInterfaceFilter* filter, UsbHsInterface* interfaces, size_t interfaces_maxsize, s32* total_entries) {
    return _usbHsQueryInterfaces(1, filter, interfaces, interfaces_maxsize, total_entries);
}

Result usbHsQueryAcquiredInterfaces(UsbHsInterface* interfaces, size_t interfaces_maxsize, s32* total_entries) {
    serviceAssumeDomain(&g_usbHsSrv);
    s32 tmp=0;
    Result rc = serviceDispatchOut(&g_usbHsSrv, hosversionAtLeast(2,0,0) ? 3 : 2, tmp,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { interfaces, interfaces_maxsize } },
    );
    if (R_SUCCEEDED(rc) && total_entries) *total_entries = tmp;
    if (R_SUCCEEDED(rc)) _usbHsConvertInterfacesToV8(interfaces, tmp);
    return rc;
}

Result usbHsCreateInterfaceAvailableEvent(Event* out_event, bool autoclear, u8 index, const UsbHsInterfaceFilter* filter) {
    const struct {
        u8 index;
        u8 pad;
        UsbHsInterfaceFilter filter;
    } in = { index, 0, *filter };

    Handle tmp_handle = INVALID_HANDLE;
    serviceAssumeDomain(&g_usbHsSrv);
    Result rc = serviceDispatchIn(&g_usbHsSrv, hosversionAtLeast(2,0,0) ? 4 : 3, in,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &tmp_handle,
    );
    if (R_SUCCEEDED(rc)) eventLoadRemote(out_event, tmp_handle, autoclear);
    return rc;
}

Result usbHsDestroyInterfaceAvailableEvent(Event* event, u8 index) {
    Result rc = _usbHsCmdInU8NoOut(&g_usbHsSrv, index, hosversionAtLeast(2,0,0) ? 5 : 4);
    eventClose(event);
    return rc;
}

static Result _usbHsAcquireUsbIfOld(UsbHsClientIfSession* s, UsbHsInterface *interface) { // pre-2.0.0
    serviceAssumeDomain(&g_usbHsSrv);
    return serviceDispatchIn(&g_usbHsSrv, 6, s->ID,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { &s->inf.inf, sizeof(UsbHsInterfaceInfo) } },
        .out_num_objects = 1,
        .out_objects = &s->s,
    );
}

static Result _usbHsAcquireUsbIf(UsbHsClientIfSession* s, UsbHsInterface *interface) { // [2.0.0+]
    // These buffer addresses are the inverse of what official sw does - needed to get the correct UsbHsInterface output for some reason.
    serviceAssumeDomain(&g_usbHsSrv);
    return serviceDispatchIn(&g_usbHsSrv, 7, s->ID,
        .buffer_attrs = {
            SfBufferAttr_HipcMapAlias | SfBufferAttr_Out,
            SfBufferAttr_HipcMapAlias | SfBufferAttr_Out,
        },
        .buffers = {
            { &s->inf.pathstr, sizeof(UsbHsInterface) - sizeof(UsbHsInterfaceInfo) },
            { &s->inf.inf, sizeof(UsbHsInterfaceInfo) },
        },
        .out_num_objects = 1,
        .out_objects = &s->s,
    );
}

Result usbHsAcquireUsbIf(UsbHsClientIfSession* s, UsbHsInterface *interface) {
    Result rc=0;

    memset(s, 0, sizeof(UsbHsClientIfSession));
    memcpy(&s->inf, interface, sizeof(UsbHsInterface));
    s->ID = interface->inf.ID;

    if (hosversionAtLeast(2,0,0))
        rc = _usbHsAcquireUsbIf(s, interface);
    else
        rc = _usbHsAcquireUsbIfOld(s, interface);

    if (R_SUCCEEDED(rc)) {
        _usbHsConvertInterfaceInfoToV8(&interface->inf);
        rc = _usbHsGetEvent(&s->s, &s->event0, false, 0);
        if (hosversionAtLeast(2,0,0)) rc = _usbHsGetEvent(&s->s, &s->eventCtrlXfer, false, 6);

        if (R_FAILED(rc)) usbHsIfClose(s);
    }

    return rc;
}

void usbHsIfClose(UsbHsClientIfSession* s) {
    serviceAssumeDomain(&s->s);
    serviceClose(&s->s);
    eventClose(&s->event0);
    eventClose(&s->eventCtrlXfer);
    memset(s, 0, sizeof(UsbHsClientIfSession));
}

static Result _usbHsIfGetInf(UsbHsClientIfSession* s, UsbHsInterfaceInfo* inf, u8 id, u32 cmd_id) {
    if (inf==NULL) inf = &s->inf.inf;

    serviceAssumeDomain(&s->s);
    Result rc = serviceDispatchIn(&s->s, cmd_id, id,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { inf, sizeof(UsbHsInterfaceInfo) } },
    );
    if (R_SUCCEEDED(rc)) _usbHsConvertInterfaceInfoToV8(inf);
    return rc;
}

Result usbHsIfSetInterface(UsbHsClientIfSession* s, UsbHsInterfaceInfo* inf, u8 id) {
    return _usbHsIfGetInf(s, inf, id, 1);
}

Result usbHsIfGetAlternateInterface(UsbHsClientIfSession* s, UsbHsInterfaceInfo* inf, u8 id) {
    return _usbHsIfGetInf(s, inf, id, 3);
}

Result usbHsIfGetInterface(UsbHsClientIfSession* s, UsbHsInterfaceInfo* inf) {
    if (inf==NULL) inf = &s->inf.inf;

    Result rc = _usbHsCmdRecvBufNoOut(&s->s, inf, sizeof(UsbHsInterfaceInfo), 2);
    if (R_SUCCEEDED(rc)) _usbHsConvertInterfaceInfoToV8(inf);
    return rc;
}

Result usbHsIfGetCurrentFrame(UsbHsClientIfSession* s, u32* out) {
    return _usbDsCmdNoInOutU32(&s->s, out, hosversionAtLeast(2,0,0) ? 4 : 5);
}

static Result _usbHsIfSubmitControlRequest(UsbHsClientIfSession* s, u8 bRequest, u8 bmRequestType, u16 wValue, u16 wIndex, u16 wLength, void* buffer, u32 timeoutInMs, u32* transferredSize) {
    bool dir = (bmRequestType & USB_ENDPOINT_IN) != 0;
    size_t bufsize = (wLength + 0xFFF) & ~0xFFF;

    armDCacheFlush(buffer, wLength);

    const struct {
        u8 bRequest;
        u8 bmRequestType;
        u16 wValue;
        u16 wIndex;
        u16 wLength;
        u32 timeoutInMs;
    } in = { bRequest, bmRequestType, wValue, wIndex, wLength, timeoutInMs };

    serviceAssumeDomain(&s->s);
    Result rc = serviceDispatchInOut(&s->s, dir ? 6 : 7, in, *transferredSize,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | (dir ? SfBufferAttr_Out : SfBufferAttr_In) },
        .buffers = { { buffer, bufsize } },
    );
    if (dir) armDCacheFlush(buffer, wLength);
    return rc;
}

static Result _usbHsIfCtrlXferAsync(UsbHsClientIfSession* s, u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, void* buffer) {
    const struct {
        u8 bmRequestType;
        u8 bRequest;
        u16 wValue;
        u16 wIndex;
        u16 wLength;
        u64 buffer;
    } in = { bmRequestType, bRequest, wValue, wIndex, wLength, (u64)buffer };

    serviceAssumeDomain(&s->s);
    return serviceDispatchIn(&s->s, 5, in);
}

static Result _usbHsIfGetCtrlXferReport(UsbHsClientIfSession* s, UsbHsXferReport* report) {
    return _usbHsCmdRecvBufNoOut(&s->s, report, sizeof(UsbHsXferReport), 7);
}

Result usbHsIfCtrlXfer(UsbHsClientIfSession* s, u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, void* buffer, u32* transferredSize) {
    Result rc=0;
    UsbHsXferReport report;

    if (hosversionBefore(2,0,0)) return _usbHsIfSubmitControlRequest(s, bRequest, bmRequestType, wValue, wIndex, wLength, buffer, 0, transferredSize);

    rc = _usbHsIfCtrlXferAsync(s, bmRequestType, bRequest, wValue, wIndex, wLength, buffer);
    if (R_FAILED(rc)) return rc;

    rc = eventWait(&s->eventCtrlXfer, UINT64_MAX);
    if (R_FAILED(rc)) return rc;
    eventClear(&s->eventCtrlXfer);

    memset(&report, 0, sizeof(report));
    rc = _usbHsIfGetCtrlXferReport(s, &report);
    if (R_FAILED(rc)) return rc;

    *transferredSize = report.transferredSize;
    rc = report.res;

    return rc;
}

static Result _usbHsIfOpenUsbEp(UsbHsClientIfSession* s, UsbHsClientEpSession* ep, u16 maxUrbCount, u32 maxXferSize, struct usb_endpoint_descriptor *desc) {
    const struct {
        u16 maxUrbCount;
        u16 pad;
        u32 epType;
        u32 epNumber;
        u32 epDirection;
        u32 maxXferSize;
    } in = {
        maxUrbCount,
        0,
        (desc->bmAttributes & USB_TRANSFER_TYPE_MASK) + 1,
        desc->bEndpointAddress & USB_ENDPOINT_ADDRESS_MASK,
        (desc->bEndpointAddress & USB_ENDPOINT_IN) == 0 ? 0x1 : 0x2,
        maxXferSize
    };

    serviceAssumeDomain(&s->s);
    return serviceDispatchInOut(&s->s, hosversionAtLeast(2,0,0) ? 9 : 4, in, ep->desc,
        .out_num_objects = 1,
        .out_objects = &ep->s,
    );
}

Result usbHsIfOpenUsbEp(UsbHsClientIfSession* s, UsbHsClientEpSession* ep, u16 maxUrbCount, u32 maxXferSize, struct usb_endpoint_descriptor *desc) {
    memset(ep, 0, sizeof(UsbHsClientEpSession));
    Result rc = _usbHsIfOpenUsbEp(s, ep, maxUrbCount, maxXferSize, desc);
    if (R_SUCCEEDED(rc)) {
        if (hosversionAtLeast(2,0,0)) {
            rc = _usbHsCmdNoIO(&ep->s, 3);//Populate
            if (R_SUCCEEDED(rc)) rc = _usbHsGetEvent(&ep->s, &ep->eventXfer, false, 2);
        }

        if (R_SUCCEEDED(rc)) ep->maxUrbCount = maxUrbCount;

        if (R_FAILED(rc)) {
            serviceAssumeDomain(&ep->s);
            serviceClose(&ep->s);
            eventClose(&ep->eventXfer);
        }
    }
    return rc;
}

Result usbHsIfResetDevice(UsbHsClientIfSession* s) {
    return _usbHsCmdNoIO(&s->s, 8);
}

void usbHsEpClose(UsbHsClientEpSession* s) {
    if (!serviceIsActive(&s->s)) return;

    _usbHsCmdNoIO(&s->s, hosversionAtLeast(2,0,0) ? 1 : 3);//Close

    serviceAssumeDomain(&s->s);
    serviceClose(&s->s);
    eventClose(&s->eventXfer);
    memset(s, 0, sizeof(UsbHsClientEpSession));
}

static Result _usbHsEpSubmitRequest(UsbHsClientEpSession* s, void* buffer, u32 size, u32 timeoutInMs, u32* transferredSize) {
    bool dir = (s->desc.bEndpointAddress & USB_ENDPOINT_IN) != 0;
    size_t bufsize = (size + 0xFFF) & ~0xFFF;

    armDCacheFlush(buffer, size);

    const struct {
        u32 size;
        u32 timeoutInMs;//?
    } in = { size, timeoutInMs };

    serviceAssumeDomain(&s->s);
    Result rc = serviceDispatchInOut(&s->s, dir ? 1 : 0, in, *transferredSize,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | (dir ? SfBufferAttr_Out : SfBufferAttr_In) },
        .buffers = { { buffer, bufsize } },
    );
    if (dir) armDCacheFlush(buffer, size);
    return rc;
}

Result usbHsEpPostBufferAsync(UsbHsClientEpSession* s, void* buffer, u32 size, u64 id, u32* xferId) {
    if (hosversionBefore(2,0,0))
        return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);

    const struct {
        u32 size;
        u32 pad;
        u64 buffer;
        u64 id;
    } in = { size, 0, (u64)buffer, id };

    serviceAssumeDomain(&s->s);
    return serviceDispatchInOut(&s->s, 4, in, *xferId);
}

Result usbHsEpGetXferReport(UsbHsClientEpSession* s, UsbHsXferReport* reports, u32 max_reports, u32* count) {
    if (hosversionBefore(2,0,0))
        return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);

    if (s->ringbuf == NULL) {
        serviceAssumeDomain(&s->s);
        return serviceDispatchInOut(&s->s, 5, max_reports, *count,
        .buffer_attrs = { (hosversionBefore(3,0,0) ? SfBufferAttr_HipcMapAlias : SfBufferAttr_HipcAutoSelect) | SfBufferAttr_Out },
        .buffers = { { reports, max_reports*sizeof(UsbHsXferReport) } },
        );
    }

    u32 total=0;

    UsbHsRingHeader *hdr = (UsbHsRingHeader*)s->ringbuf;
    UsbHsXferReport *ring_reports = (UsbHsXferReport*)(hdr+1);

    memset(reports, 0, max_reports*sizeof(UsbHsXferReport));

    for (u32 i=0; i<max_reports; i++) {
        u64 write_index = hdr->write_index;
        u64 read_index = hdr->read_index;

        if (write_index == read_index) break;

        if (read_index >= s->max_reports) return MAKERESULT(Module_Libnx, LibnxError_ShouldNotHappen); // Official sw would Abort here.
        reports[i] = ring_reports[read_index];
        __asm__ __volatile__ ("dmb sy" ::: "memory");
        read_index = hdr->read_index;
        hdr->read_index = (read_index+1) % s->max_reports;
        total++;
    }

    *count = total;

    return 0;
}

Result usbHsEpPostBuffer(UsbHsClientEpSession* s, void* buffer, u32 size, u32* transferredSize) {
    Result rc=0;
    u32 xferId=0;
    u32 count=0;
    UsbHsXferReport report;

    if (hosversionBefore(2,0,0)) return _usbHsEpSubmitRequest(s, buffer, size, 0, transferredSize);

    rc = usbHsEpPostBufferAsync(s, buffer, size, 0, &xferId);
    if (R_FAILED(rc)) return rc;

    rc = eventWait(&s->eventXfer, UINT64_MAX);
    if (R_FAILED(rc)) return rc;
    eventClear(&s->eventXfer);

    memset(&report, 0, sizeof(report));
    rc = usbHsEpGetXferReport(s, &report, 1, &count);
    if (R_FAILED(rc)) return rc;

    if (count<1) return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    *transferredSize = report.transferredSize;
    rc = report.res;

    return rc;
}

Result usbHsEpBatchBufferAsync(UsbHsClientEpSession* s, void* buffer, u32* urbs, u32 urbCount, u64 id, u32 unk1, u32 unk2, u32* xferId) {
    if (hosversionBefore(2,0,0))
        return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);

    const struct {
        u32 urbCount;
        u32 unk1;
        u32 unk2;
        u32 pad;
        u64 buffer;
        u64 id;
    } in = { urbCount, unk1, unk2, 0, (u64)buffer, id };

    serviceAssumeDomain(&s->s);
    return serviceDispatchInOut(&s->s, 6, in, *xferId,
        .buffer_attrs = { (hosversionBefore(3,0,0) ? SfBufferAttr_HipcMapAlias : SfBufferAttr_HipcAutoSelect) | SfBufferAttr_In },
        .buffers = { { urbs, urbCount*sizeof(u32) } },
    );
}

Result usbHsEpCreateSmmuSpace(UsbHsClientEpSession* s, void* buffer, u32 size) {
    if (hosversionBefore(4,0,0))
        return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);

    const struct {
        u32 size;
        u32 pad;
        u64 buffer;
    } in = { size, 0, (u64)buffer };

    serviceAssumeDomain(&s->s);
    return serviceDispatchIn(&s->s, 7, in);
}

Result usbHsEpShareReportRing(UsbHsClientEpSession* s, void* buffer, size_t size) {
    if (hosversionBefore(4,0,0))
        return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
    if (s->ringbuf)
        return MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized);

    s->max_reports = s->maxUrbCount * 0x21;

    TransferMemory tmem={};
    Result rc = tmemCreateFromMemory(&tmem, buffer, size, Perm_Rw);
    if (R_FAILED(rc)) return rc;

    serviceAssumeDomain(&s->s);
    rc = serviceDispatchIn(&s->s, 8, size,
        .in_num_handles = 1,
        .in_handles = { tmem.handle },
    );
    tmemClose(&tmem);
    if (R_SUCCEEDED(rc)) s->ringbuf = buffer;
    return rc;
}

#endif
