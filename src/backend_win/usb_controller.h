#pragma once

#include <windows.h>
#include "usb_transfer.h"

typedef struct UsbController UsbController;
struct UsbSelection;

#define ASB_USB_CLASS L"a5b0cafe-0c03-4000-8000-000000000001"
#define ASB_USB_INSTANCE L"a5b0cafe-0c03-4000-8000-000000000002"

HRESULT usb_controller_create(void *system, UsbController **out);
BOOL usb_controller_begin_change(UsbController *controller, const struct UsbSelection *selection);
HRESULT usb_controller_change(UsbController *controller, const struct UsbSelection *selection,
                              const wchar_t *disconnect_id, BOOL supported, BOOL force);
UINT usb_controller_current(UsbController *controller, struct UsbSelection *items, BOOL supported, BOOL *storage);
BOOL usb_controller_agent(UsbController *controller, char *watch, char *command,
                          char reports[][USB_REPORT_SIZE], UINT *pending);
void usb_controller_destroy(UsbController *controller);
