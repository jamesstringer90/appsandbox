#pragma once

#include <windows.h>
#include <cfgmgr32.h>
#include "ui.h"
#include "usb_transfer.h"

typedef struct UsbSelection {
    wchar_t id[MAX_DEVICE_ID_LEN];
    wchar_t device_id[21];
    wchar_t name[256];
    BOOL storage, restore_failed;
    UsbStorageKey key;
    UsbStorageState state;
} UsbSelection;

typedef struct HostUsbDevice HostUsbDevice;

typedef struct UsbRestore {
    struct UsbRestore *next;
    wchar_t id[MAX_DEVICE_ID_LEN];
} UsbRestore;

#define USB_ISO_FRAMES 8
#define USB_ISO_PACKETS 8

typedef struct UsbIso UsbIso;

ASB_API UINT usb_device_list(UsbSelection *items, UINT capacity, const wchar_t *device_id);
void usb_device_init(void);
BOOL usb_device_ready(void);
void usb_device_cleanup(void);
HRESULT usb_device_open(const UsbSelection *selection, HANDLE removed, HostUsbDevice **out, UINT32 *speed);
HRESULT usb_device_close(HostUsbDevice *device, UsbRestore *restore);
BOOL usb_restore_pending(UsbRestore *restore, BOOL retry);
void usb_restore_forget(UsbRestore *restore);
const UsbSelection *usb_device_selection(const HostUsbDevice *device);
BOOL usb_device_removed(HostUsbDevice *device);
void usb_device_reset(HostUsbDevice *device);
BOOL usb_device_endpoint(HostUsbDevice *device, UINT32 endpoint, UINT32 type);
int usb_device_submit(HostUsbDevice *device, UINT32 endpoint, AsbUsbSetup setup, BYTE *data, UINT32 length,
                      OVERLAPPED *io, UINT32 *actual);
int usb_device_complete(HostUsbDevice *device, OVERLAPPED *io, UINT32 *actual, BOOL cancel);
UsbIso *usb_iso_open(HostUsbDevice *device, UINT32 endpoint, UINT32 *packet_size, UINT32 *packets);
void usb_iso_close(UsbIso *iso);
BYTE *usb_iso_buffer(UsbIso *iso, UINT32 frame);
HANDLE usb_iso_submit(UsbIso *iso, UINT32 frame, UINT32 length);
int usb_iso_complete(UsbIso *iso, UINT32 frame, UINT32 *lengths);
