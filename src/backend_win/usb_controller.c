#include "usb_controller.h"
#include "usb_device.h"
#include <hypervdevicevirtualization.h>
#include <objbase.h>
#include <stdlib.h>

#define PCI_ID 0x0c03a5b0u
#define BAR_SIZE 0x4000
#define TABLE 0x3000
#define PENDING 0x3800
#define DOORBELL 0x2000
#define RUNTIME 0x1000
#define PORTSC 0x440
#define RUN 1u
#define INTE 4u
#define HALTED 1u
#define ERROR_HOST 4u
#define EVENT_INT 8u
#define PORT_CHANGE 16u
#define POWER (1u << 9)
#define RX_DETECT (5u << 5)
#define LINK_MASK (15u << 5)
#define CONNECT_CHANGE (1u << 17)
#define RESET_CHANGE (1u << 21)
#define LINK_CHANGE (1u << 22)
#define PORT_W1C 0xfe0000u
#define TRB_TYPE(t) (((t).control >> 10) & 63)
#define TRB_CODE(x) ((UINT32)(x) << 10)
#define SUCCESS 1
#define USB_TRANSACTION_ERROR 4
#define TRB_ERROR 5
#define NO_SLOTS 9
#define SLOT_DISABLED 11
#define RING_UNDERRUN 14
#define RING_OVERRUN 15
#define PARAMETER_ERROR 17
#define CONTEXT_STATE_ERROR 19
#define CHAIN (1u << 4)
#define IOC (1u << 5)
#define IDT (1u << 6)
#define TRANSFER_LIMIT 1024
#define STOP_WORKER 0
#define DEVICE_REMOVED 1
#define WORK 2
#define ROOT_PORTS (2 * ASB_USB_PORTS)
#define XHCI_PAGE_SIZE 4096u
#define PAYLOAD_WINDOW (16u * 1024u)
#define PAYLOAD_CACHE_SIZE (5u * 1024u * 1024u)

typedef struct {
    UINT64 address;
    BYTE *data;
    BOOL read_only;
} GuestMapping;

typedef struct {
    UINT64 ptr;
    UINT32 status;
    UINT32 control;
} Trb;

typedef struct {
    Trb trb;
    UINT64 address;
} TransferBlock;

typedef struct {
    UINT64 next;
    UINT32 length, count, capacity;
    BOOL input;
    TransferBlock *blocks;
} Transfer;

typedef struct {
    HANDLE signal;
    UINT32 count;
    Transfer packets[USB_ISO_PACKETS];
} IsoFrame;

typedef struct {
    UsbIso *stream;
    UINT64 next;
    UINT32 size, packets, head, queued;
    UINT32 consumed, lengths[USB_ISO_PACKETS];
    IsoFrame frames[USB_ISO_FRAMES];
} IsoQueue;

typedef struct {
    OVERLAPPED io;
    BYTE data[1];
} TransferBuffer;

typedef struct {
    TransferBuffer *buffer;
    IsoQueue *iso;
    BOOL pending;
} EndpointIo;

typedef struct {
    UINT64 cursor;
    GuestMapping ring;
    EndpointIo io;
    HANDLE doorbell;
    PTP_WAIT wait;
    UINT32 capacity, offset;
    Transfer td;
} Endpoint;

typedef struct {
    UINT32 command, status, notify, config;
    UINT64 crcr, dcbaa;
    UINT32 port[ROOT_PORTS];
    UINT32 iman, imod, erstsz;
    UINT64 erstba, erdp;
    UINT64 segment;
    UINT32 count, enqueue, cycle;
    UINT64 dequeue;
    GuestMapping commands, events;
    GuestMapping payload[PAYLOAD_CACHE_SIZE / PAYLOAD_WINDOW];
    UINT32 next_payload, payload_limit;
    BOOL commands_pending;
} Xhci;

typedef struct {
    HostUsbDevice *physical;
    ULONGLONG configuring_until;
    UINT32 speed;
    AsbUsbStorage storage;
    UsbSelection returning;
    UsbRestore restore;
} Port;

typedef struct {
    UsbController *controller;
    Port *port;
    UINT32 id, doors;
    UINT64 output;
    GuestMapping output_page;
    UINT32 context[ASB_USB_ENDPOINTS][8];
    Endpoint ep[ASB_USB_ENDPOINTS];
} Slot;

typedef HRESULT (WINAPI *PFN_HdvInitializeDeviceHost)(HCS_SYSTEM, HDV_HOST *);
typedef HRESULT (WINAPI *PFN_HdvCreateDeviceInstance)(HDV_HOST, HDV_DEVICE_TYPE, const GUID *, const GUID *,
                                                       const void *, void *, HDV_DEVICE *);
typedef HRESULT (WINAPI *PFN_HdvTeardownDeviceHost)(HDV_HOST);
typedef HRESULT (WINAPI *PFN_HdvDeliverGuestInterrupt)(HDV_DEVICE, UINT64, UINT32);
typedef HRESULT (WINAPI *PFN_HdvReadGuestMemory)(HDV_DEVICE, UINT64, UINT32, BYTE *);
typedef HRESULT (WINAPI *PFN_HdvWriteGuestMemory)(HDV_DEVICE, UINT64, UINT32, const BYTE *);
typedef HRESULT (WINAPI *PFN_HdvCreateGuestMemoryAperture)(HDV_DEVICE, UINT64, UINT32, BOOL, void **);
typedef HRESULT (WINAPI *PFN_HdvDestroyGuestMemoryAperture)(HDV_DEVICE, void *);
typedef HRESULT (WINAPI *PFN_HdvRegisterDoorbell)(HDV_DEVICE, HDV_PCI_BAR_SELECTOR, UINT64, UINT64, UINT64, HANDLE);
typedef HRESULT (WINAPI *PFN_HdvUnregisterDoorbell)(HDV_DEVICE, HDV_PCI_BAR_SELECTOR, UINT64, UINT64, UINT64);

struct UsbController {
    HMODULE module;
    PFN_HdvTeardownDeviceHost teardown;
    PFN_HdvRegisterDoorbell register_doorbell;
    PFN_HdvUnregisterDoorbell unregister_doorbell;
    PFN_HdvDeliverGuestInterrupt interrupt;
    PFN_HdvReadGuestMemory read;
    PFN_HdvWriteGuestMemory write;
    PFN_HdvCreateGuestMemoryAperture map;
    PFN_HdvDestroyGuestMemoryAperture unmap;
    HDV_HOST host;
    HDV_DEVICE device;
    SRWLOCK lock, connections;
    CONDITION_VARIABLE configured, idle;
    BOOL changing, attaching_storage, closing;
    UINT32 pci[64], msix[4], pending;
    UINT64 frequency;
    Xhci hc;
    HANDLE worker, ready, events[3];
    PTP_WORK removed;
    Port ports[ASB_USB_PORTS];
    Slot *slots[ASB_USB_PORTS + 1];
};

static void unmap_guest(UsbController *c, GuestMapping *page)
{
    if (page->data && FAILED(c->unmap(c->device, page->data))) c->map = NULL;
    *page = (GuestMapping){ 0 };
}

static void unmap_payload(UsbController *c)
{
    Xhci *x = &c->hc;
    for (UINT32 i = 0; i < x->payload_limit; ++i) unmap_guest(c, &x->payload[i]);
    x->next_payload = 0;
}

static BOOL reduce_payload_cache(UsbController *c, HRESULT hr)
{
    if (hr != HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_QUOTA) || !c->hc.payload_limit) return FALSE;
    unmap_payload(c);
    c->hc.payload_limit /= 2;
    return TRUE;
}

static BYTE *map_guest(UsbController *c, GuestMapping *page, UINT64 address, UINT32 size, BOOL read_only, UINT32 window)
{
    UINT32 offset = (UINT32)address & (window - 1);
    UINT64 base = address - offset;
    if (!c->map || !address || base > UINT64_MAX - window || size > window - offset) return NULL;
    if (page->address != base || page->read_only != read_only || !page->data) {
        unmap_guest(c, page);
        void *view = NULL;
        if (!c->map) return NULL;
        HRESULT hr = c->map(c->device, base, window, read_only, &view);
        if (FAILED(hr) || !view) {
            reduce_payload_cache(c, hr);
            return NULL;
        }
        page->read_only = read_only;
        page->address = base;
        page->data = view;
    }
    return page->data + offset;
}

static UINT32 half(UINT64 value, UINT32 offset)
{
    return (offset & 4) ? (UINT32)(value >> 32) : (UINT32)value;
}

static void set_half(UINT64 *dest, UINT32 offset, UINT32 value)
{
    if (offset & 4)
        *dest = (*dest & 0xffffffff) | ((UINT64)value << 32);
    else
        *dest = (*dest & ~0xffffffffULL) | value;
}

static void CALLBACK completed(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WAIT wait, TP_WAIT_RESULT result)
{
    UNREFERENCED_PARAMETER(instance);
    UNREFERENCED_PARAMETER(wait);
    UNREFERENCED_PARAMETER(result);
    UsbController *c = context;
    SetEvent(c->events[WORK]);
}

static void cancel_io(HostUsbDevice *device, EndpointIo *io)
{
    if (io->iso) {
        usb_iso_close(io->iso->stream);
        for (UINT32 i = 0; i < USB_ISO_FRAMES; ++i)
            for (UINT32 j = 0; j < USB_ISO_PACKETS; ++j) free(io->iso->frames[i].packets[j].blocks);
        free(io->iso);
        io->iso = NULL;
    }
    if (io->pending) {
        UINT32 ignored;
        usb_device_complete(device, &io->buffer->io, &ignored, TRUE);
        io->pending = FALSE;
        ResetEvent(io->buffer->io.hEvent);
    }
}

static void free_buffer(TransferBuffer *buffer)
{
    if (buffer && buffer->io.hEvent) CloseHandle(buffer->io.hEvent);
    free(buffer);
}

static void cancel(Slot *s, UINT32 index)
{
    Endpoint *ep = &s->ep[index];
    if (ep->wait) SetThreadpoolWait(ep->wait, NULL, NULL);
    if (ep->doorbell) {
        UsbController *c = s->controller;
        if (FAILED(c->unregister_doorbell(c->device, HDV_PCI_BAR0, DOORBELL + s->id * 4, index,
                                          HDV_DOORBELL_FLAG_TRIGGER_SIZE_DWORD))) c->hc.status |= ERROR_HOST;
        CloseHandle(ep->doorbell);
        ep->doorbell = NULL;
    }
    cancel_io(s->port ? s->port->physical : NULL, &ep->io);
    ep->offset = 0;
    s->doors &= ~(1u << index);
}

static void disable_slot(UsbController *c, UINT32 id)
{
    Slot *s = c->slots[id];
    if (!s) return;
    for (UINT32 i = 1; i < ASB_USB_ENDPOINTS; ++i) {
        Endpoint *ep = &s->ep[i];
        cancel(s, i);
        if (ep->wait) {
            WaitForThreadpoolWaitCallbacks(ep->wait, TRUE);
            CloseThreadpoolWait(ep->wait);
        }
        free_buffer(ep->io.buffer);
        unmap_guest(c, &ep->ring);
        free(ep->td.blocks);
    }
    unmap_guest(c, &s->output_page);
    free(s);
    c->slots[id] = NULL;
}

static UINT32 port_number(UsbController *c, Port *port)
{
    return (UINT32)(port - c->ports) + (port->speed == 4 ? ASB_USB_PORTS : 0);
}

static UINT32 connected_port(Port *port)
{
    return POWER | (port->speed << 10) | (port->speed == 4 ? 3u : 1u | (7u << 5));
}

static void reset(UsbController *c)
{
    Xhci *x = &c->hc;
    if (c->ready) ResetEvent(c->ready);
    for (UINT32 i = 1; i <= ASB_USB_PORTS; i++) disable_slot(c, i);
    unmap_guest(c, &x->commands);
    unmap_guest(c, &x->events);
    unmap_payload(c);
    ZeroMemory(x, sizeof(*x));
    x->payload_limit = ARRAYSIZE(x->payload);
    c->pending = 0;
    x->status = HALTED;
    for (UINT32 i = 0; i < ROOT_PORTS; i++) x->port[i] = POWER | RX_DETECT;
    for (UINT32 i = 0; i < ASB_USB_PORTS; i++) {
        Port *port = &c->ports[i];
        if (port->physical) x->port[port_number(c, port)] = connected_port(port) | CONNECT_CHANGE;
    }
    x->cycle = 1;
}

static void signal_interrupt(UsbController *c)
{
    Xhci *x = &c->hc;
    if (!(x->command & INTE) || (x->iman & 3) != 3) return;
    if (!(c->pci[24] & 0x80000000) || (c->pci[24] & 0x40000000) || (c->msix[3] & 1)) {
        c->pending = 1;
        return;
    }
    c->pending = 0;
    x->erdp |= 8;
    x->iman &= ~1u;
    UINT64 address = ((UINT64)c->msix[1] << 32) | c->msix[0];
    if (FAILED(c->interrupt(c->device, address, c->msix[2]))) x->status |= ERROR_HOST;
}

static void raise_interrupt(UsbController *c)
{
    Xhci *x = &c->hc;
    x->status |= EVENT_INT;
    if (!(x->erdp & 8)) {
        x->iman |= 1;
        signal_interrupt(c);
    }
}

static BOOL read_guest(UsbController *c, UINT64 address, void *out, UINT32 size)
{
    if (address && address <= UINT64_MAX - size) {
        HRESULT hr = c->read(c->device, address, size, out);
        if (reduce_payload_cache(c, hr)) hr = c->read(c->device, address, size, out);
        if (SUCCEEDED(hr)) return TRUE;
    }
    c->hc.status |= ERROR_HOST;
    return FALSE;
}

static BOOL write_guest(UsbController *c, UINT64 address, const void *in, UINT32 size)
{
    if (address && address <= UINT64_MAX - size) {
        HRESULT hr = c->write(c->device, address, size, in);
        if (reduce_payload_cache(c, hr)) hr = c->write(c->device, address, size, in);
        if (SUCCEEDED(hr)) return TRUE;
    }
    c->hc.status |= ERROR_HOST;
    return FALSE;
}

static void event(UsbController *c, UINT64 ptr, UINT32 status, UINT32 control)
{
    Xhci *x = &c->hc;
    if (!x->count) {
        struct { UINT64 address; UINT32 count, reserved; } entry;
        if (!x->erstsz || !read_guest(c, x->erstba, &entry, sizeof(entry))) return;
        if (!entry.address || (entry.address & 63) || entry.count < 16 || entry.count > 4096 ||
            entry.address > UINT64_MAX - entry.count * sizeof(Trb)) {
            x->status |= ERROR_HOST;
            return;
        }
        x->segment = entry.address;
        x->count = entry.count;
    }
    Trb t = { ptr, status, control | x->cycle };
    UINT32 next = (x->enqueue + 1) % x->count;
    if (x->segment + next * sizeof(Trb) == (x->erdp & ~15ULL)) {
        x->status |= ERROR_HOST;
        return;
    }
    UINT64 address = x->segment + x->enqueue * sizeof(Trb);
    Trb *entry = (Trb *)map_guest(c, &x->events, address, sizeof(t), FALSE, XHCI_PAGE_SIZE);
    if (entry) {
        entry->ptr = t.ptr;
        entry->status = t.status;
        MemoryBarrier();
        entry->control = t.control;
    } else if (!write_guest(c, address, &t, sizeof(t))) return;
    x->enqueue = next;
    if (!next) x->cycle ^= 1;
    raise_interrupt(c);
}

static void port_change(UsbController *c, UINT32 index, UINT32 change)
{
    Xhci *x = &c->hc;
    x->port[index] |= change;
    x->status |= PORT_CHANGE;
    if (x->command & RUN)
        event(c, (UINT64)(index + 1) << 24, SUCCESS << 24, TRB_CODE(34));
}

static void write_port(UsbController *c, UINT32 index, UINT32 v)
{
    Xhci *x = &c->hc;
    UINT32 *port = &x->port[index];
    *port &= ~(v & PORT_W1C);
    *port = (*port & ~0x0e00c200u) | (v & 0x0e00c200u);
    if (!(*port & 1)) return;
    if (v & 0x80000010) {
        Port *target = &c->ports[index % ASB_USB_PORTS];
        for (UINT32 id = 1; id <= ASB_USB_PORTS; id++) {
            Slot *s = c->slots[id];
            if (s && s->port == target)
                for (UINT32 i = 1; i < ASB_USB_ENDPOINTS; i++) cancel(s, i);
        }
        usb_device_reset(target->physical);
        *port = (*port & ~LINK_MASK) | 2;
        port_change(c, index, RESET_CHANGE);
    } else if (v & 2) {
        *port &= ~2u;
    } else if (v & 0x10000) {
        *port = (*port & ~LINK_MASK) | (v & LINK_MASK);
        if (!(v & LINK_MASK)) port_change(c, index, LINK_CHANGE);
    }
}

static BOOL next_trb(UsbController *c, GuestMapping *ring, UINT64 *cursor, Trb *t, UINT64 *address)
{
    for (int links = 0; links < 32; links++) {
        UINT64 cycle = *cursor & 1;
        *address = *cursor & ~15ULL;
        if (*address > UINT64_MAX - sizeof(*t)) return FALSE;
        const Trb *entry = (const Trb *)map_guest(c, ring, *address, sizeof(*t), TRUE, XHCI_PAGE_SIZE);
        if (entry) {
            if ((entry->control & 1) != cycle) return FALSE;
            MemoryBarrier();
            memcpy(t, entry, sizeof(*t));
        } else if (!read_guest(c, *address, t, sizeof(*t))) return FALSE;
        if ((t->control & 1) != cycle) return FALSE;
        if (TRB_TYPE(*t) != 6) {
            *cursor = (*address + sizeof(*t)) | cycle;
            return TRUE;
        }
        *cursor = (t->ptr & ~15ULL) | (cycle ^ ((t->control >> 1) & 1));
    }
    c->hc.status |= ERROR_HOST;
    return FALSE;
}

static void sync_context(Slot *s, UINT32 ep)
{
    if (!s->output) return;
    if (ep) {
        s->context[ep][2] = (UINT32)s->ep[ep].cursor;
        s->context[ep][3] = (UINT32)(s->ep[ep].cursor >> 32);
    }
    UINT64 address = s->output + ep * 32;
    BYTE *view = map_guest(s->controller, &s->output_page, address, 32, FALSE, XHCI_PAGE_SIZE);
    if (view) memcpy(view, s->context[ep], 32);
    else write_guest(s->controller, address, s->context[ep], 32);
}

static void set_state(Slot *s, UINT32 ep, UINT32 state)
{
    s->context[ep][0] = (s->context[ep][0] & ~7u) | state;
    sync_context(s, ep);
}

static void transfer_event(Slot *s, UINT32 ep, UINT64 pointer, UINT32 length, UINT32 code, BOOL data)
{
    event(s->controller, pointer, (code << 24) | (length & 0xffffff),
          (s->id << 24) | (ep << 16) | TRB_CODE(32) | (data ? 4 : 0));
}

static void disable_endpoint(Slot *s, UINT32 ep)
{
    cancel(s, ep);
    unmap_guest(s->controller, &s->ep[ep].ring);
    s->ep[ep].cursor = 0;
    ZeroMemory(s->context[ep], 32);
    sync_context(s, ep);
}

static UINT32 update_context(Slot *s, const Trb *cmd)
{
    UsbController *c = s->controller;
    Xhci *x = &c->hc;
    UINT32 *slot = s->context[0];
    UINT32 in[ASB_USB_ENDPOINTS + 1][8];
    UINT32 type = TRB_TYPE(*cmd);
    UINT64 base = cmd->ptr & ~15ULL;
    BOOL deconfigure = type == 12 && (cmd->control & 512);
    if (type != 11 && !s->output) return CONTEXT_STATE_ERROR;
    if (deconfigure || type == 17) {
        for (UINT32 i = 2; i < ASB_USB_ENDPOINTS; i++)
            if (s->context[i][0] & 7) disable_endpoint(s, i);
        if (type == 17 && s->port) {
            cancel(s, 1);
            usb_device_reset(s->port->physical);
        }
        slot[0] = (slot[0] & 0x07ffffff) | (1u << 27);
        slot[3] = deconfigure ? ((2u << 27) | s->id) : (1u << 27);
        sync_context(s, 0);
        return SUCCESS;
    }
    if (base > UINT64_MAX - sizeof(in) || !read_guest(c, base, in, 64)) return TRB_ERROR;
    UINT32 drop = in[0][0];
    UINT32 add = in[0][1];
    for (UINT32 i = 1; i < ASB_USB_ENDPOINTS; i++) {
        if (!(add & (1u << i))) continue;
        if (!read_guest(c, base + 32 * (i + 1), in[i + 1], 32)) return TRB_ERROR;
        if (type != 13) {
            UINT32 mode = (in[i + 1][1] >> 3) & 7;
            if (i == 1 ? mode != 4 : !(mode & 3) || (mode >> 2) != (i & 1)) return PARAMETER_ERROR;
            if (!(in[i + 1][2] & ~15u) && !in[i + 1][3]) return TRB_ERROR;
        }
    }
    if (type == 13) {
        if (add & 1) {
            slot[1] = (slot[1] & 0xffff0000) | (in[1][1] & 0xffff);
            slot[2] = (slot[2] & 0x3fffff) | (in[1][2] & 0xffc00000);
            sync_context(s, 0);
        }
        if (add & 2) {
            s->context[1][1] = (s->context[1][1] & 0xffff) | (in[2][1] & 0xffff0000);
            sync_context(s, 1);
        }
        return SUCCESS;
    }
    if (type == 11) {
        UINT64 output;
        UINT32 root = ((in[1][1] >> 16) & 0xff) - 1;
        BOOL block_address = (cmd->control & 512) != 0;
        if ((add & 3) != 3 || root >= ROOT_PORTS || (in[1][0] & 0xfffff)) return TRB_ERROR;
        Port *port = &c->ports[root % ASB_USB_PORTS];
        if (!port->physical || port_number(c, port) != root || !(x->port[root] & 2)) port = NULL;
        if ((!block_address && !port) || (s->output && !s->port)) return USB_TRANSACTION_ERROR;
        if (s->output && s->port != port) return CONTEXT_STATE_ERROR;
        for (UINT32 id = 1; port && id <= ASB_USB_PORTS; id++) {
            Slot *other = c->slots[id];
            if (other && other != s && other->port == port) return CONTEXT_STATE_ERROR;
        }
        if (!x->dcbaa || x->dcbaa > UINT64_MAX - 8 * (s->id + 1) ||
            !read_guest(c, x->dcbaa + 8 * s->id, &output, sizeof(output)) ||
            !output || (output & 63) || output > UINT64_MAX - sizeof(s->context)) return TRB_ERROR;
        s->port = port;
        s->output = output;
        memcpy(slot, in[1], 32);
        slot[3] = block_address ? (1u << 27) : ((2u << 27) | s->id);
        add = 2;
        drop = 0;
    } else {
        slot[0] = (slot[0] & 0x07ffffff) | (in[1][0] & 0xf8000000);
        slot[3] = (3u << 27) | s->id;
        add &= ~3u;
        drop &= ~3u;
    }
    for (UINT32 i = 1; i < ASB_USB_ENDPOINTS; i++) {
        if (drop & (1u << i)) disable_endpoint(s, i);
        if (add & (1u << i)) {
            cancel(s, i);
            memcpy(s->context[i], in[i + 1], 32);
            s->ep[i].cursor = ((UINT64)in[i + 1][3] << 32) | (in[i + 1][2] & ~14u);
            set_state(s, i, 1);
        }
    }
    sync_context(s, 0);
    return SUCCESS;
}

static UINT32 endpoint_command(Slot *s, const Trb *cmd)
{
    UINT32 index = (cmd->control >> 16) & 31;
    UINT32 state = s->context[index][0] & 7;
    if (!index || !state) return 12;
    Endpoint *ep = &s->ep[index];
    switch (TRB_TYPE(*cmd)) {
    case 14:
        if (state != 2) return CONTEXT_STATE_ERROR;
        break;
    case 15: {
        if (state != 1) return CONTEXT_STATE_ERROR;
        Transfer *active = ep->io.pending || ep->offset ? &ep->td : NULL;
        if (ep->io.iso && ep->io.iso->queued && !ep->io.iso->consumed)
            active = &ep->io.iso->frames[ep->io.iso->head].packets[0];
        UINT32 residue = active ? active->blocks[0].trb.status & 0x1ffff : 0;
        UINT64 address = active ? active->blocks[0].address : 0;
        cancel(s, index);
        if (address) transfer_event(s, index, address, residue, 26, FALSE);
        break;
    }
    case 16:
        if (state != 3 && state != 4) return CONTEXT_STATE_ERROR;
        ep->cursor = cmd->ptr & ~14ULL;
        break;
    }
    set_state(s, index, 3);
    return SUCCESS;
}

static void commands(UsbController *c)
{
    Xhci *x = &c->hc;
    Trb t;
    UINT64 address;
    x->crcr |= 8;
    for (UINT32 n = 0; n < 256 && next_trb(c, &x->commands, &x->dequeue, &t, &address); n++) {
        UINT32 id = t.control >> 24;
        UINT32 code = SUCCESS;
        UINT32 type = TRB_TYPE(t);
        if (type >= 10 && type <= 17 && (!id || id > ASB_USB_PORTS || !c->slots[id])) code = SLOT_DISABLED;
        else switch (type) {
        case 9:
            for (id = 1; id <= x->config && c->slots[id]; id++) {}
            if (id > x->config || !(c->slots[id] = calloc(1, sizeof(Slot)))) {
                id = 0;
                code = NO_SLOTS;
            } else {
                c->slots[id]->controller = c;
                c->slots[id]->id = id;
            }
            break;
        case 10:
            disable_slot(c, id);
            break;
        case 11: case 12: case 13: case 17:
            code = update_context(c->slots[id], &t);
            break;
        case 14: case 15: case 16:
            code = endpoint_command(c->slots[id], &t);
            break;
        case 23:
            break;
        default:
            code = TRB_ERROR;
        }
        event(c, address, code << 24, TRB_CODE(33) | (id << 24));
    }
}

static void ring(Slot *s, UINT32 index)
{
    s->doors |= 1u << index;
    SetEvent(s->controller->events[WORK]);
}

static void transfer_error(Slot *s, UINT32 index, const Transfer *td, UINT32 code)
{
    Endpoint *ep = &s->ep[index];
    UINT32 block = td->count > 1 && index == 1 ? 1 : 0;
    UINT64 address = td->blocks[block].address;
    ep->offset = 0;
    ep->cursor = address | (td->blocks[block].trb.control & 1);
    set_state(s, index, 2);
    transfer_event(s, index, address, td->blocks[block].trb.status & 0x1ffff, code, FALSE);
}

static BOOL copy_guest(UsbController *c, UINT64 address, BYTE *data, UINT32 size, BOOL input)
{
    if (!address || address > UINT64_MAX - size) return FALSE;
    Xhci *x = &c->hc;
    BOOL read_only = !input;
    while (size && c->map && x->payload_limit) {
        UINT64 base = address & ~((UINT64)PAYLOAD_WINDOW - 1);
        UINT32 index = 0;
        while (index < x->payload_limit &&
               (x->payload[index].address != base || x->payload[index].read_only != read_only)) ++index;
        if (index == x->payload_limit) index = x->next_payload++ % x->payload_limit;
        UINT32 part = min(size, PAYLOAD_WINDOW - (UINT32)(address - base));
        BYTE *view = map_guest(c, &x->payload[index], address, part, read_only, PAYLOAD_WINDOW);
        if (!view) break;
        if (input) memcpy(view, data, part);
        else memcpy(data, view, part);
        address += part;
        data += part;
        size -= part;
    }
    if (!size) return TRUE;
    return input ? write_guest(c, address, data, size) : read_guest(c, address, data, size);
}

static BOOL copy_payload(Slot *s, const Transfer *td, BYTE *data, UINT32 offset, UINT32 length)
{
    if (offset > td->length || length > td->length - offset) return FALSE;
    for (UINT32 i = 0; length && i < td->count; ++i) {
        const Trb *t = &td->blocks[i].trb;
        UINT32 type = TRB_TYPE(*t);
        if (type != 1 && type != 3 && type != 5) continue;
        UINT32 size = t->status & 0x1ffff;
        if (offset >= size) {
            offset -= size;
            continue;
        }
        UINT32 bytes = min(size - offset, length);
        if (t->control & IDT) {
            if (td->input || size > sizeof(t->ptr)) return FALSE;
            memcpy(data, (const BYTE *)&t->ptr + offset, bytes);
        } else {
            UINT64 address = t->ptr + offset;
            while (bytes < length && i + 1 < td->count) {
                const Trb *next = &td->blocks[i + 1].trb;
                if (TRB_TYPE(*next) != 1 || (next->control & IDT) || next->ptr != address + bytes) break;
                bytes += min(next->status & 0x1ffff, length - bytes);
                ++i;
            }
            if (!copy_guest(s->controller, address, data, bytes, td->input)) return FALSE;
        }
        data += bytes;
        length -= bytes;
        offset = 0;
    }
    return !length;
}

static BOOL report_transfer(Slot *s, UINT32 index, const Transfer *td, BYTE *data, int result, UINT32 actual)
{
    Endpoint *ep = &s->ep[index];
    UINT32 offset = ep->offset;
    ep->offset = 0;
    if (result != ASB_USB_COMPLETE || offset > td->length || actual > td->length - offset ||
        actual > ASB_USB_MAX_TRANSFER) {
        if (ep->io.iso) {
            ep->cursor = td->next;
            sync_context(s, index);
            transfer_event(s, index, td->blocks[0].address, td->length,
                           actual > td->length ? 3 : USB_TRANSACTION_ERROR, FALSE);
        } else transfer_error(s, index, td, result == ASB_USB_STALL ? 6 : USB_TRANSACTION_ERROR);
        return FALSE;
    }
    if (td->input && actual && !copy_payload(s, td, data, offset, actual)) {
        transfer_error(s, index, td, TRB_ERROR);
        return FALSE;
    }
    if (actual == ASB_USB_MAX_TRANSFER && actual < td->length - offset) {
        ep->offset = offset + actual;
        return TRUE;
    }
    actual += offset;
    UINT32 done = 0, accumulated = 0;
    BOOL short_packet = FALSE;
    ep->cursor = td->next;
    sync_context(s, index);
    for (UINT32 i = 0; i < td->count; i++) {
        const TransferBlock *block = &td->blocks[i];
        const Trb *t = &block->trb;
        UINT32 type = TRB_TYPE(*t);
        UINT32 residue = 0;
        BOOL notify = (t->control & IOC) != 0;
        if (type == 1 || type == 3 || type == 5) {
            UINT32 length = t->status & 0x1ffff;
            UINT32 bytes = min(length, actual - done);
            accumulated += bytes;
            done += bytes;
            residue = length - bytes;
            if (residue && !short_packet) {
                short_packet = TRUE;
                if (t->control & 4) notify = TRUE;
            }
        } else if (type == 4) {
            short_packet = FALSE;
            accumulated = 0;
        }
        if (notify)
            transfer_event(s, index, type == 7 ? t->ptr : block->address,
                           type == 7 ? accumulated : residue, short_packet ? 13 : SUCCESS, type == 7);
        if (type == 7) accumulated = 0;
    }
    return TRUE;
}

static int read_transfer(Slot *s, UINT32 index, UINT64 cursor, Transfer *td, AsbUsbSetup *setup)
{
    BOOL status = FALSE;
    td->count = td->length = 0;
    td->input = (index & 1) != 0;
    td->next = cursor;
    for (;;) {
        if (td->count == td->capacity) {
            if (td->capacity == TRANSFER_LIMIT) return -1;
            UINT32 capacity = td->capacity ? 2 * td->capacity : 4;
            TransferBlock *blocks = realloc(td->blocks, capacity * sizeof(*blocks));
            if (!blocks) {
                s->controller->hc.status |= ERROR_HOST;
                return FALSE;
            }
            td->blocks = blocks;
            td->capacity = capacity;
        }
        TransferBlock *block = &td->blocks[td->count];
        Trb *t = &block->trb;
        if (!next_trb(s->controller, &s->ep[index].ring, &td->next, t, &block->address)) return FALSE;
        UINT32 type = TRB_TYPE(*t);
        UINT32 size = t->status & 0x1ffff;
        td->count++;
        if (type == 8 && td->count == 1) return 1;
        if (index == 1 && td->count == 1) {
            if (!setup || type != 2 || !(t->control & IDT) || size != sizeof(*setup)) return -1;
            memcpy(setup, &t->ptr, sizeof(*setup));
            td->input = (setup->type & 0x80) != 0;
            continue;
        }
        if (type == 1 || (index == 1 && type == 3) || (type == 5 && !setup && td->count == 1)) {
            if (status || size > 65536 || (type == 3 && !!(t->control & 0x10000) != td->input)) return -1;
            if (t->control & IDT) {
                if (td->input || size > sizeof(t->ptr)) return -1;
            } else if (size && (!t->ptr || t->ptr > UINT64_MAX - size)) return -1;
            td->length += size;
        } else if (index == 1 && type == 4) {
            if (status) return -1;
            status = TRUE;
        } else if (type != 7) return -1;
        if ((index != 1 || status) && !(t->control & CHAIN)) break;
    }
    return 1;
}

static BOOL start_transfer(Slot *s, UINT32 index)
{
    Endpoint *ep = &s->ep[index];
    Transfer *td = &ep->td;
    AsbUsbSetup setup = { 0 };
    if (!ep->offset) {
        int ready = read_transfer(s, index, ep->cursor, td, &setup);
        if (!ready) return FALSE;
        if (ready < 0) goto invalid;
        if (TRB_TYPE(td->blocks[0].trb) == 8)
            return report_transfer(s, index, td, NULL, ASB_USB_COMPLETE, 0);
        if (index == 1 && td->length != setup.length) goto invalid;
        if (td->length > ASB_USB_MAX_TRANSFER && !usb_device_endpoint(s->port->physical, index, 2)) goto invalid;
    }
    UINT32 length = min(td->length - ep->offset, ASB_USB_MAX_TRANSFER);
    TransferBuffer *buffer = ep->io.buffer;
    if (!buffer || length > ep->capacity) {
        BOOL fresh = !buffer;
        TransferBuffer *bigger = realloc(buffer, sizeof(*bigger) + length);
        if (!bigger) goto invalid;
        if (fresh) bigger->io.hEvent = NULL;
        buffer = ep->io.buffer = bigger;
        ep->capacity = length;
    }
    if (!td->input && !copy_payload(s, td, buffer->data, ep->offset, length)) goto invalid;

    UINT32 actual;
    HANDLE signal = buffer->io.hEvent;
    if (!signal) {
        signal = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!signal) goto invalid;
    }
    buffer->io = (OVERLAPPED){ .hEvent = signal };
    ResetEvent(signal);
    int result = usb_device_submit(s->port->physical, index, setup, buffer->data, length, &buffer->io, &actual);
    if (index != 1 && s->port->configuring_until && (result == ASB_USB_COMPLETE || result == ASB_USB_FORWARD)) {
        s->port->configuring_until = 0;
        WakeAllConditionVariable(&s->controller->configured);
    }
    if (result == ASB_USB_FORWARD) {
        ep->io.pending = TRUE;
        SetThreadpoolWait(ep->wait, signal, NULL);
        return FALSE;
    }
    return report_transfer(s, index, td, buffer->data, result, actual);
invalid:
    transfer_error(s, index, td, TRB_ERROR);
    return FALSE;
}

static void iso_transfers(Slot *s, UINT32 index)
{
    Endpoint *ep = &s->ep[index];
    IsoQueue *q = ep->io.iso;
    if (!q) {
        q = ep->io.iso = calloc(1, sizeof(*q));
        if (!q) {
            s->controller->hc.status |= ERROR_HOST;
            return;
        }
        q->next = ep->cursor;
        q->stream = usb_iso_open(s->port->physical, index, &q->size, &q->packets);
        if (!q->stream) {
            cancel(s, index);
            set_state(s, index, 2);
            transfer_event(s, index, ep->cursor & ~15ULL, 0, USB_TRANSACTION_ERROR, FALSE);
            return;
        }
    }
    BOOL input = index & 1;
    BOOL scheduled = q->queued != 0;
    SetThreadpoolWait(ep->wait, NULL, NULL);
    while (q->queued) {
        IsoFrame *frame = &q->frames[q->head];
        int result = ASB_USB_COMPLETE;
        if (!q->consumed) {
            if (frame->signal && WaitForSingleObject(frame->signal, 0) != WAIT_OBJECT_0) break;
            result = frame->signal ? usb_iso_complete(q->stream, q->head, q->lengths) : ASB_USB_ERROR;
        }
        BOOL received = input && result == ASB_USB_COMPLETE;
        UINT32 count = received ? q->packets : frame->count;
        BYTE *buffer = usb_iso_buffer(q->stream, q->head);
        for (; q->consumed < count; q->consumed++) {
            UINT32 i = q->consumed;
            Transfer *td = &frame->packets[i];
            if (i >= frame->count) {
                int ready = read_transfer(s, index, q->next, td, NULL);
                if (!ready) return;
                q->next = td->next;
                if (ready < 0 || td->length > q->size || TRB_TYPE(td->blocks[0].trb) == 8) {
                    int status = ready > 0 && !td->length ? ASB_USB_COMPLETE : ASB_USB_ERROR;
                    report_transfer(s, index, td, NULL, status, 0);
                    ring(s, index);
                    return;
                }
            }
            UINT32 actual = received ? q->lengths[i] : td->length;
            if (TRB_TYPE(td->blocks[0].trb) == 8)
                report_transfer(s, index, td, NULL, ASB_USB_COMPLETE, 0);
            else if (actual == UINT32_MAX)
                report_transfer(s, index, td, NULL, ASB_USB_ERROR, 0);
            else report_transfer(s, index, td, buffer + i * q->size, result, actual);
        }
        q->consumed = 0;
        q->queued--;
        q->head = (q->head + 1) % USB_ISO_FRAMES;
    }
    while (q->queued < USB_ISO_FRAMES) {
        UINT32 pos = (q->head + q->queued) % USB_ISO_FRAMES;
        if (input && q->queued) {
            IsoFrame *last = &q->frames[(pos + USB_ISO_FRAMES - 1) % USB_ISO_FRAMES];
            if (last->signal && last->count < q->packets) break;
        }
        IsoFrame *frame = &q->frames[pos];
        BYTE *buffer = usb_iso_buffer(q->stream, pos);
        UINT32 length = 0;
        frame->count = 0;
        BOOL submit = TRUE;
        while (frame->count < q->packets) {
            Transfer *td = &frame->packets[frame->count];
            int ready = read_transfer(s, index, q->next, td, NULL);
            if (!ready) break;
            if (ready < 0 || td->length > q->size || TRB_TYPE(td->blocks[0].trb) == 8 ||
                (!td->input && !copy_payload(s, td, buffer + length, 0, td->length))) {
                if (!frame->count) {
                    frame->count++;
                    q->next = td->next;
                    submit = FALSE;
                }
                break;
            }
            q->next = td->next;
            length += td->length;
            frame->count++;
            if (!td->input && td->length < q->size) break;
        }
        if (!frame->count) break;
        frame->signal = submit ? usb_iso_submit(q->stream, pos, length) : NULL;
        ++q->queued;
    }
    if (q->queued) {
        HANDLE signal = q->frames[q->head].signal;
        if (signal) SetThreadpoolWait(ep->wait, signal, NULL);
        else ring(s, index);
    } else if (scheduled) transfer_event(s, index, 0, 0, input ? RING_OVERRUN : RING_UNDERRUN, FALSE);
}

static void transfers(Slot *s, UINT32 index)
{
    Endpoint *ep = &s->ep[index];
    UINT32 state = s->context[index][0] & 7;
    if (!ep->cursor || ep->io.pending || (state != 1 && state != 3)) return;
    UINT32 type = (s->context[index][1] >> 3) & 3;
    if (!s->port || !(s->controller->hc.port[port_number(s->controller, s->port)] & 2) ||
        (index != 1 && !usb_device_endpoint(s->port->physical, index, type))) {
        cancel(s, index);
        AsbUsbSetup setup;
        int ready = read_transfer(s, index, ep->cursor, &ep->td, &setup);
        if (ready) transfer_error(s, index, &ep->td, ready < 0 ? TRB_ERROR : USB_TRANSACTION_ERROR);
        return;
    }
    if (state == 3) set_state(s, index, 1);
    if (!ep->wait) {
        ep->wait = CreateThreadpoolWait(completed, s->controller, NULL);
        if (!ep->wait) {
            s->controller->hc.status |= ERROR_HOST;
            return;
        }
    }
    if (index != 1 && type == 1) {
        iso_transfers(s, index);
        return;
    }
    UsbController *c = s->controller;
    if (index != 1 && c->register_doorbell && !ep->doorbell) {
        HANDLE wake = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (wake && SUCCEEDED(c->register_doorbell(c->device, HDV_PCI_BAR0, DOORBELL + s->id * 4, index,
                                                    HDV_DOORBELL_FLAG_TRIGGER_SIZE_DWORD, wake))) {
            ep->doorbell = wake;
        } else {
            if (wake) CloseHandle(wake);
            c->register_doorbell = NULL;
        }
    }
    for (UINT32 n = 0; n < 32; n++)
        if (!start_transfer(s, index)) return;
    ring(s, index);
}

static HostUsbDevice *disconnect_port(UsbController *c, Port *port, EndpointIo *retired)
{
    HostUsbDevice *device = port->physical;
    for (UINT32 id = 1; id <= ASB_USB_PORTS; ++id) {
        Slot *s = c->slots[id];
        if (!s || s->port != port) continue;
        for (UINT32 i = 1; i < ASB_USB_ENDPOINTS; ++i) {
            retired[i] = s->ep[i].io;
            s->ep[i].io = (EndpointIo){0};
            s->ep[i].capacity = 0;
            cancel(s, i);
        }
        s->port = NULL;
    }
    UINT32 index = port_number(c, port);
    AcquireSRWLockExclusive(&c->connections);
    UsbStorageState state = port->storage.state;
    ZeroMemory(port, sizeof(*port));
    if (usb_device_selection(device)->storage) {
        port->returning = *usb_device_selection(device);
        port->returning.state = state == USB_STORAGE_EJECTED ? state : USB_STORAGE_RELEASING;
    }
    ReleaseSRWLockExclusive(&c->connections);
    WakeAllConditionVariable(&c->configured);
    c->hc.port[index] = POWER | RX_DETECT;
    port_change(c, index, CONNECT_CHANGE);
    for (UINT32 i = 0; i < ASB_USB_PORTS; ++i)
        if (c->ports[i].physical) return device;
    unmap_payload(c);
    return device;
}

static HRESULT close_port(HostUsbDevice *device, EndpointIo *retired, UsbRestore *watch)
{
    for (UINT32 i = 1; i < ASB_USB_ENDPOINTS; ++i) {
        cancel_io(device, &retired[i]);
        free_buffer(retired[i].buffer);
    }
    return usb_device_close(device, watch);
}

static void service_slot(Slot *s)
{
    if (!s->port && !s->doors) return;
    UINT32 doors = s->doors;
    s->doors = 0;
    for (UINT32 i = 1; i < ASB_USB_ENDPOINTS; i++) {
        Endpoint *ep = &s->ep[i];
        BOOL ready = (doors & (1u << i)) != 0;
        BOOL finished = s->port && ep->io.pending && HasOverlappedIoCompleted(&ep->io.buffer->io);
        if (finished) {
            UINT32 actual = 0;
            SetThreadpoolWait(ep->wait, NULL, NULL);
            int result = usb_device_complete(s->port->physical, &ep->io.buffer->io, &actual, FALSE);
            ep->io.pending = FALSE;
            ready = report_transfer(s, i, &ep->td, ep->io.buffer->data, result, actual);
        }
        if (ep->io.iso && ep->io.iso->queued && !ep->io.iso->consumed) {
            HANDLE signal = ep->io.iso->frames[ep->io.iso->head].signal;
            if (!signal || WaitForSingleObject(signal, 0) == WAIT_OBJECT_0) ready = TRUE;
        }
        if (ep->doorbell && !ep->io.pending && WaitForSingleObject(ep->doorbell, 0) == WAIT_OBJECT_0) {
            ResetEvent(ep->doorbell);
            ready = TRUE;
        }
        if (ready && (s->controller->hc.command & RUN)) transfers(s, i);
        if ((finished || ready) && ep->doorbell && !ep->io.pending)
            SetThreadpoolWait(ep->wait, ep->doorbell, NULL);
    }
}

static void CALLBACK return_devices(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    UNREFERENCED_PARAMETER(instance);
    UNREFERENCED_PARAMETER(work);
    UsbController *c = context;
    Port *selected = NULL;
    EndpointIo retired[ASB_USB_ENDPOINTS] = {0};
    AcquireSRWLockExclusive(&c->lock);
    AcquireSRWLockShared(&c->connections);
    for (UINT i = 0; i < ASB_USB_PORTS; ++i) {
        Port *port = &c->ports[i];
        if (!asb_usb_returning(port->storage.state) && !usb_device_removed(port->physical)) continue;
        if (selected) {
            SetEvent(c->events[DEVICE_REMOVED]);
            break;
        }
        selected = port;
    }
    ReleaseSRWLockShared(&c->connections);
    HostUsbDevice *device = selected ? disconnect_port(c, selected, retired) : NULL;
    ReleaseSRWLockExclusive(&c->lock);
    if (!device) return;
    BOOL storage = usb_device_selection(device)->storage;
    HRESULT hr = close_port(device, retired, storage ? &selected->restore : NULL);
    if (storage) {
        AcquireSRWLockExclusive(&c->connections);
        if (FAILED(hr) && usb_restore_pending(&selected->restore, FALSE)) {
            selected->returning.restore_failed = TRUE;
            selected->returning.state = USB_STORAGE_FAILED;
        } else selected->returning.storage = FALSE;
        ReleaseSRWLockExclusive(&c->connections);
    }
}

static DWORD WINAPI worker(void *context)
{
    UsbController *c = context;
    for (;;) {
        DWORD ready = WaitForMultipleObjects(ARRAYSIZE(c->events), c->events, FALSE, INFINITE);
        if (ready == WAIT_OBJECT_0 || ready >= ARRAYSIZE(c->events)) break;
        AcquireSRWLockExclusive(&c->lock);
        if (ready == DEVICE_REMOVED) {
            SubmitThreadpoolWork(c->removed);
        } else {
            if (c->hc.commands_pending) {
                c->hc.commands_pending = FALSE;
                if ((c->hc.command & RUN) && c->hc.dequeue) commands(c);
            }
            for (UINT32 id = 1; id <= ASB_USB_PORTS; id++)
                if (c->slots[id]) service_slot(c->slots[id]);
        }
        ReleaseSRWLockExclusive(&c->lock);
    }
    return 0;
}

static UINT storage_drives(UsbController *c, AsbUsbStorage **drives)
{
    UINT count = 0;
    for (UINT i = 0; i < ASB_USB_PORTS; ++i)
        if (c->ports[i].storage.key.token) drives[count++] = &c->ports[i].storage;
    return count;
}

BOOL usb_controller_agent(UsbController *c, char *watch, char *command,
                          char reports[][USB_REPORT_SIZE], UINT *pending)
{
    if (!TryAcquireSRWLockExclusive(&c->connections)) return FALSE;
    AsbUsbStorage *drives[ASB_USB_PORTS];
    UINT count = storage_drives(c, drives);
    for (UINT i = 0; i < *pending; ++i) {
        AsbUsbStorage *drive = asb_usb_report(drives, count, reports[i]);
        if (drive && drive->state == USB_STORAGE_EJECTED) SetEvent(c->events[DEVICE_REMOVED]);
    }
    *pending = 0;
    BOOL send = asb_usb_command(drives, count, watch, command, GetTickCount64()) > 0;
    ReleaseSRWLockExclusive(&c->connections);
    return send;
}

static const UsbSelection *port_device(Port *port)
{
    if (port->physical) return usb_device_selection(port->physical);
    if (!port->returning.storage) return NULL;
    if (port->returning.restore_failed && !usb_restore_pending(&port->restore, FALSE)) return NULL;
    return &port->returning;
}

UINT usb_controller_current(UsbController *c, UsbSelection *items, BOOL supported, BOOL *storage)
{
    UINT count = 0;
    AcquireSRWLockShared(&c->connections);
    AsbUsbStorage *drives[ASB_USB_PORTS];
    UINT drive_count = items ? storage_drives(c, drives) : 0;
    if (storage) *storage = c->attaching_storage;
    for (UINT i = 0; i < ASB_USB_PORTS; i++) {
        Port *port = &c->ports[i];
        const UsbSelection *item = port_device(port);
        if (!item) continue;
        if (storage && item->storage && !item->restore_failed) *storage = TRUE;
        if (items) {
            items[count] = *item;
            if (port->storage.key.token)
                items[count].state = asb_usb_state(drives, drive_count, &port->storage, supported);
        }
        count++;
    }
    ReleaseSRWLockShared(&c->connections);
    return count;
}

static HRESULT select_port(UsbController *c, BOOL connect, const wchar_t *device_id, Port **port)
{
    unsigned occupied = 0, matches = 0, index;
    for (UINT i = 0; i < ASB_USB_PORTS; ++i) {
        const UsbSelection *item = port_device(&c->ports[i]);
        if (!item) continue;
        occupied |= 1u << i;
        if (device_id && !wcscmp(device_id, item->device_id)) matches |= 1u << i;
    }
    DWORD error = asb_usb_select_port(occupied, matches, connect, device_id != NULL, &index);
    *port = error || index == ASB_USB_PORTS ? NULL : &c->ports[index];
    return HRESULT_FROM_WIN32(error);
}

static HRESULT disconnect_device(UsbController *c, const wchar_t *device_id, BOOL supported, BOOL force)
{
    if (force && !device_id) return E_INVALIDARG;
    Port *port;
    AcquireSRWLockExclusive(&c->connections);
    HRESULT hr = select_port(c, FALSE, device_id, &port);
    if (!port) {
        ReleaseSRWLockExclusive(&c->connections);
        return hr;
    }
    if (port->returning.restore_failed) {
        usb_restore_pending(&port->restore, TRUE);
        ReleaseSRWLockExclusive(&c->connections);
        return S_OK;
    }
    if (port->storage.key.token || port->returning.storage) {
        AsbUsbStorage *drives[ASB_USB_PORTS];
        UINT count = storage_drives(c, drives);
        UsbStorageState state = port->returning.storage ? port->returning.state :
            asb_usb_request(drives, count, &port->storage, supported, force);
        if (asb_usb_returning(state) && port->physical) SetEvent(c->events[DEVICE_REMOVED]);
        ReleaseSRWLockExclusive(&c->connections);
        if (state == USB_STORAGE_OFFLINE) return HRESULT_FROM_WIN32(ERROR_SERVICE_NOT_ACTIVE);
        if (state == USB_STORAGE_MANUAL) return HRESULT_FROM_WIN32(ERROR_UNABLE_TO_UNLOAD_MEDIA);
        return S_OK;
    }
    ReleaseSRWLockExclusive(&c->connections);
    AcquireSRWLockExclusive(&c->lock);
    DWORD delay;
    while ((delay = asb_usb_remaining_ms(port->configuring_until)) != 0)
        if (!SleepConditionVariableSRW(&c->configured, &c->lock, delay, 0)) break;
    EndpointIo retired[ASB_USB_ENDPOINTS] = {0};
    HostUsbDevice *device = port->physical ? disconnect_port(c, port, retired) : NULL;
    ReleaseSRWLockExclusive(&c->lock);
    if (!device && device_id) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    return close_port(device, retired, NULL);
}

static HRESULT connect_device(UsbController *c, const wchar_t *device_id, BOOL supported)
{
    UsbSelection selection;
    if (!usb_device_list(&selection, 1, device_id)) return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    if (!supported && selection.storage) return HRESULT_FROM_WIN32(ERROR_SERVICE_NOT_ACTIVE);
    if (WaitForSingleObject(c->ready, 8000) != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    Port *port = NULL;
    AcquireSRWLockExclusive(&c->connections);
    HRESULT hr = c->closing ? HRESULT_FROM_WIN32(ERROR_BUSY) : select_port(c, TRUE, NULL, &port);
    if (SUCCEEDED(hr)) c->attaching_storage = selection.storage;
    ReleaseSRWLockExclusive(&c->connections);
    if (FAILED(hr)) return hr;
    HostUsbDevice *device = NULL;
    UINT32 speed;
    hr = usb_device_open(&selection, c->events[DEVICE_REMOVED], &device, &speed);
    if (FAILED(hr)) return hr;
    if (!supported && usb_device_selection(device)->storage) {
        usb_device_close(device, NULL);
        return HRESULT_FROM_WIN32(ERROR_SERVICE_NOT_ACTIVE);
    }
    AcquireSRWLockExclusive(&c->lock);
    AcquireSRWLockExclusive(&c->connections);
    if (c->closing || usb_device_removed(device) || !(c->hc.command & RUN)) {
        ReleaseSRWLockExclusive(&c->connections);
        ReleaseSRWLockExclusive(&c->lock);
        usb_device_close(device, NULL);
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    }
    port->returning = (UsbSelection){0};
    port->physical = device;
    port->storage.key = usb_device_selection(device)->key;
    ReleaseSRWLockExclusive(&c->connections);
    port->configuring_until = asb_usb_now_ms() + ASB_USB_CONFIGURE_MS;
    port->speed = speed;
    UINT32 index = port_number(c, port);
    c->hc.port[index] = connected_port(port);
    port_change(c, index, CONNECT_CHANGE);
    ReleaseSRWLockExclusive(&c->lock);
    return S_OK;
}

BOOL usb_controller_begin_change(UsbController *c)
{
    AcquireSRWLockExclusive(&c->connections);
    BOOL allowed = !c->changing && !c->closing;
    if (allowed) c->changing = TRUE;
    ReleaseSRWLockExclusive(&c->connections);
    return allowed;
}

HRESULT usb_controller_change(UsbController *c, BOOL connect, const wchar_t *device_id,
                              BOOL supported, BOOL force)
{
    HRESULT hr = connect ? connect_device(c, device_id, supported) :
                           disconnect_device(c, device_id, supported, force);
    AcquireSRWLockExclusive(&c->connections);
    c->changing = c->attaching_storage = FALSE;
    WakeConditionVariable(&c->idle);
    ReleaseSRWLockExclusive(&c->connections);
    return hr;
}

static UINT32 read_register(UsbController *c, UINT32 offset)
{
    Xhci *x = &c->hc;
    if (offset >= PORTSC && offset < PORTSC + ROOT_PORTS * 16 && !(offset & 15))
        return x->port[(offset - PORTSC) / 16];
    switch (offset) {
    case 0x00: return 0x01000040;
    case 0x04: return (ROOT_PORTS << 24) | 0x100 | ASB_USB_PORTS;
    case 0x08: return 0;
    case 0x0c: return 0;
    case 0x10: return 0x00400001;
    case 0x14: return DOORBELL;
    case 0x18: return RUNTIME;
    case 0x40: return x->command;
    case 0x44: return x->status;
    case 0x48: return 1;
    case 0x54: return x->notify;
    case 0x58: return (UINT32)x->crcr & 8;
    case 0x70: case 0x74: return half(x->dcbaa, offset);
    case 0x78: return x->config;
    case 0x100: return 0x02000402;
    case 0x104: case 0x114: return 0x20425355;
    case 0x108: return (ASB_USB_PORTS << 8) | 1;
    case 0x110: return 0x03000002;
    case 0x118: return (ASB_USB_PORTS << 8) | (ASB_USB_PORTS + 1);
    case RUNTIME: {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return (UINT32)(((UINT64)now.QuadPart * 8000 / c->frequency) & 0x3fff);
    }
    case RUNTIME + 0x20: return x->iman;
    case RUNTIME + 0x24: return x->imod;
    case RUNTIME + 0x28: return x->erstsz;
    case RUNTIME + 0x30: case RUNTIME + 0x34: return half(x->erstba, offset);
    case RUNTIME + 0x38: case RUNTIME + 0x3c: return half(x->erdp, offset);
    case TABLE: case TABLE + 4: case TABLE + 8: case TABLE + 12:
        return c->msix[(offset - TABLE) / 4];
    case PENDING: return c->pending;
    default: return 0;
    }
}

static void write_register(UsbController *c, UINT32 off, UINT32 v)
{
    Xhci *x = &c->hc;
    if (off >= PORTSC && off < PORTSC + ROOT_PORTS * 16 && !(off & 15)) {
        write_port(c, (off - PORTSC) / 16, v);
        return;
    }
    if (off > DOORBELL && off <= DOORBELL + ASB_USB_PORTS * 4) {
        Slot *s = c->slots[(off - DOORBELL) / 4];
        if ((x->command & RUN) && s && v && v < ASB_USB_ENDPOINTS) ring(s, v);
        return;
    }
    switch (off) {
    case 0x40: {
        UINT32 old = x->command;
        if (v & 2) {
            reset(c);
            for (UINT32 i = 0; i < ASB_USB_PORTS; i++) usb_device_reset(c->ports[i].physical);
            break;
        }
        x->command = v & 0xc0d;
        if (v & RUN) {
            SetEvent(c->ready);
            x->status &= ~HALTED;
            if (!(old & RUN)) {
                for (UINT32 i = 0; i < ROOT_PORTS; i++)
                    if (x->port[i] & PORT_W1C) port_change(c, i, 0);
            }
            if (!(old & INTE)) signal_interrupt(c);
        } else {
            ResetEvent(c->ready);
            x->status |= HALTED;
            x->crcr &= ~8ULL;
        }
        break;
    }
    case 0x44: x->status &= ~(v & 0x41c); break;
    case 0x54: x->notify = v & 0xffff; break;
    case 0x58:
        if ((v & 6) && (x->crcr & 8)) {
            x->crcr &= ~8ULL;
            event(c, x->dequeue & ~15ULL, 24u << 24, TRB_CODE(33));
        } else if (!(x->crcr & 8)) {
            set_half(&x->crcr, off, v & ~62u);
            x->dequeue = x->crcr;
        }
        break;
    case 0x5c:
        if (!(x->crcr & 8)) {
            set_half(&x->crcr, off, v);
            x->dequeue = x->crcr;
        }
        break;
    case 0x70: case 0x74:
        set_half(&x->dcbaa, off, v);
        x->dcbaa &= ~63ULL;
        break;
    case 0x78: x->config = min(v & 255u, ASB_USB_PORTS); break;
    case RUNTIME + 0x20:
        x->iman = (x->iman & ~v & 1) | (v & 2);
        signal_interrupt(c);
        break;
    case RUNTIME + 0x24: x->imod = v; break;
    case RUNTIME + 0x28: x->erstsz = v & 0xffff; break;
    case RUNTIME + 0x30: case RUNTIME + 0x34:
        set_half(&x->erstba, off, v);
        x->erstba &= ~63ULL;
        x->count = x->enqueue = 0;
        x->cycle = 1;
        break;
    case RUNTIME + 0x38: case RUNTIME + 0x3c: {
        UINT64 busy = x->erdp & 8;
        set_half(&x->erdp, off, v);
        if (!(off & 4)) {
            x->erdp = (x->erdp & ~15ULL) | ((v & 8) ? 0 : busy);
            if ((v & 8) && x->count && (x->erdp & ~15ULL) != x->segment + x->enqueue * sizeof(Trb))
                raise_interrupt(c);
        }
        break;
    }
    case DOORBELL:
        if ((x->command & RUN) && x->dequeue) {
            x->commands_pending = TRUE;
            SetEvent(c->events[WORK]);
        }
        break;
    case TABLE: case TABLE + 4: case TABLE + 8: case TABLE + 12:
        c->msix[(off - TABLE) / 4] = v;
        if (c->pending) signal_interrupt(c);
        break;
    }
}

static HRESULT CALLBACK initialize(void *context)
{
    UNREFERENCED_PARAMETER(context);
    return S_OK;
}

static void CALLBACK stop(void *context)
{
    UsbController *c = context;
    AcquireSRWLockExclusive(&c->lock);
    reset(c);
    ReleaseSRWLockExclusive(&c->lock);
}

static HRESULT CALLBACK configure(void *context, UINT32 count, LPCWSTR const *values)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(count);
    UNREFERENCED_PARAMETER(values);
    return S_OK;
}

static HRESULT CALLBACK details(void *context, HDV_PCI_PNP_ID *id, UINT32 count, UINT32 *bars)
{
    UNREFERENCED_PARAMETER(context);
    if (!count) return E_INVALIDARG;
    ZeroMemory(bars, count * sizeof(*bars));
    bars[0] = ~(BAR_SIZE - 1u);
    id->VendorID = id->SubVendorID = (UINT16)(PCI_ID & 0xffff);
    id->DeviceID = id->SubSystemID = PCI_ID >> 16;
    id->BaseClass = 0x0c;
    id->SubClass = 3;
    id->ProgIf = 0x30;
    id->RevisionID = 1;
    return S_OK;
}

static HRESULT CALLBACK read_config(void *context, UINT32 offset, UINT32 *value)
{
    UsbController *c = context;
    AcquireSRWLockShared(&c->lock);
    *value = offset < sizeof(c->pci) ? c->pci[offset / 4] : 0;
    ReleaseSRWLockShared(&c->lock);
    return S_OK;
}

static HRESULT CALLBACK write_config(void *context, UINT32 offset, UINT32 value)
{
    UsbController *c = context;
    AcquireSRWLockExclusive(&c->lock);
    switch (offset) {
    case 0x04: c->pci[1] = 0x00100000 | (value & 0x0407); break;
    case 0x10: c->pci[4] = value & ~(BAR_SIZE - 1u); break;
    case 0x48: c->pci[18] = value & 0xffff; break;
    case 0x50: c->pci[20] = 0x00110000 | (value & 0xffff); break;
    case 0x60:
        c->pci[24] = 0x11 | (value & 0xc0000000);
        if (c->pending) signal_interrupt(c);
        break;
    }
    ReleaseSRWLockExclusive(&c->lock);
    return S_OK;
}

static HRESULT CALLBACK read_mmio(void *context, HDV_PCI_BAR_SELECTOR bar, UINT64 offset,
                                  UINT64 length, BYTE *value)
{
    UsbController *c = context;
    if (bar || offset >= BAR_SIZE || length > BAR_SIZE - offset) return E_INVALIDARG;
    AcquireSRWLockShared(&c->lock);
    while (length) {
        UINT32 i = (UINT32)offset & 3;
        UINT32 size = (UINT32)min(4u - i, length);
        UINT32 reg = read_register(c, (UINT32)offset - i);
        memcpy(value, (BYTE *)&reg + i, size);
        length -= size;
        offset += size;
        value += size;
    }
    ReleaseSRWLockShared(&c->lock);
    return S_OK;
}

static HRESULT CALLBACK write_mmio(void *context, HDV_PCI_BAR_SELECTOR bar, UINT64 offset,
                                   UINT64 length, const BYTE *value)
{
    UsbController *c = context;
    if (bar || offset >= BAR_SIZE || length > BAR_SIZE - offset) return E_INVALIDARG;
    AcquireSRWLockExclusive(&c->lock);
    while (length) {
        UINT32 i = (UINT32)offset & 3;
        UINT32 size = (UINT32)min(4u - i, length);
        UINT32 reg = size == 4 ? 0 : read_register(c, (UINT32)offset - i);
        memcpy((BYTE *)&reg + i, value, size);
        write_register(c, (UINT32)offset - i, reg);
        length -= size;
        offset += size;
        value += size;
    }
    ReleaseSRWLockExclusive(&c->lock);
    return S_OK;
}

HRESULT usb_controller_create(void *system, UsbController **out)
{
    static const HDV_PCI_DEVICE_INTERFACE callbacks = {
        HdvPciDeviceInterfaceVersion1, initialize, stop, configure, details, initialize,
        stop, read_config, write_config, read_mmio, write_mmio
    };
    if (!usb_device_ready()) return E_NOTIMPL;
    GUID cls, id;
    LARGE_INTEGER frequency;
    UsbController *c = calloc(1, sizeof(*c));
    if (!c) return E_OUTOFMEMORY;
    c->module = LoadLibraryExW(L"vmdevicehost.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!c->module) {
        free(c);
        return E_NOTIMPL;
    }
    PFN_HdvInitializeDeviceHost init = (PFN_HdvInitializeDeviceHost)GetProcAddress(c->module, "HdvInitializeDeviceHost");
    PFN_HdvCreateDeviceInstance create = (PFN_HdvCreateDeviceInstance)GetProcAddress(c->module, "HdvCreateDeviceInstance");
    c->teardown = (PFN_HdvTeardownDeviceHost)GetProcAddress(c->module, "HdvTeardownDeviceHost");
    c->interrupt = (PFN_HdvDeliverGuestInterrupt)GetProcAddress(c->module, "HdvDeliverGuestInterrupt");
    c->read = (PFN_HdvReadGuestMemory)GetProcAddress(c->module, "HdvReadGuestMemory");
    c->write = (PFN_HdvWriteGuestMemory)GetProcAddress(c->module, "HdvWriteGuestMemory");
    c->map = (PFN_HdvCreateGuestMemoryAperture)GetProcAddress(c->module, "HdvCreateGuestMemoryAperture");
    c->unmap = (PFN_HdvDestroyGuestMemoryAperture)GetProcAddress(c->module, "HdvDestroyGuestMemoryAperture");
    if (!c->unmap) c->map = NULL;
    c->register_doorbell = (PFN_HdvRegisterDoorbell)GetProcAddress(c->module, "HdvRegisterDoorbell");
    c->unregister_doorbell = (PFN_HdvUnregisterDoorbell)GetProcAddress(c->module, "HdvUnregisterDoorbell");
    if (!c->unregister_doorbell) c->register_doorbell = NULL;
    if (!init || !create || !c->teardown || !c->interrupt || !c->read || !c->write) {
        FreeLibrary(c->module);
        free(c);
        return E_NOTIMPL;
    }
    QueryPerformanceFrequency(&frequency);
    c->frequency = frequency.QuadPart;
    c->pci[0] = c->pci[11] = PCI_ID;
    c->pci[1] = 0x00100000;
    c->pci[2] = 0x0c033001;
    c->pci[13] = 0x40;
    c->pci[16] = 0x00026010;
    c->pci[19] = 0x11;
    c->pci[20] = 0x00110000;
    c->pci[24] = 0x11;
    c->pci[25] = TABLE;
    c->pci[26] = PENDING;
    c->msix[3] = 1;
    reset(c);
    HRESULT hr = CLSIDFromString(L"{" ASB_USB_CLASS L"}", &cls);
    if (SUCCEEDED(hr)) hr = CLSIDFromString(L"{" ASB_USB_INSTANCE L"}", &id);
    HRESULT apartment = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) hr = init(system, &c->host);
    if (SUCCEEDED(hr)) hr = create(c->host, HdvDeviceTypePCI,
        &cls, &id, &callbacks, c, &c->device);
    if (SUCCEEDED(apartment)) CoUninitialize();
    c->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!c->ready) hr = HRESULT_FROM_WIN32(GetLastError());
    for (UINT32 i = 0; SUCCEEDED(hr) && i < ARRAYSIZE(c->events); i++) {
        c->events[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!c->events[i]) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (SUCCEEDED(hr)) {
        c->removed = CreateThreadpoolWork(return_devices, c, NULL);
        if (!c->removed) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (SUCCEEDED(hr)) {
        c->worker = CreateThread(NULL, 0, worker, c, 0, NULL);
        if (!c->worker) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (FAILED(hr)) {
        usb_controller_destroy(c);
        return hr;
    }
    *out = c;
    return S_OK;
}

void usb_controller_destroy(UsbController *c)
{
    if (!c) return;
    AcquireSRWLockExclusive(&c->connections);
    c->closing = TRUE;
    if (c->changing) SetEvent(c->ready);
    while (c->changing) SleepConditionVariableSRW(&c->idle, &c->connections, INFINITE, 0);
    ReleaseSRWLockExclusive(&c->connections);
    if (c->worker) {
        SetEvent(c->events[STOP_WORKER]);
        WaitForSingleObject(c->worker, INFINITE);
        CloseHandle(c->worker);
    }
    if (c->removed) {
        WaitForThreadpoolWorkCallbacks(c->removed, FALSE);
        CloseThreadpoolWork(c->removed);
    }
    AcquireSRWLockExclusive(&c->lock);
    reset(c);
    ReleaseSRWLockExclusive(&c->lock);
    if (c->host) c->teardown(c->host);
    FreeLibrary(c->module);
    if (c->ready) CloseHandle(c->ready);
    for (UINT32 i = 0; i < ASB_USB_PORTS; i++) {
        usb_restore_forget(&c->ports[i].restore);
        usb_device_close(c->ports[i].physical, NULL);
    }
    for (UINT32 i = 0; i < ARRAYSIZE(c->events); i++)
        if (c->events[i]) CloseHandle(c->events[i]);
    free(c);
}
