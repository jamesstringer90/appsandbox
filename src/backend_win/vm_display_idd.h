#ifndef VM_DISPLAY_IDD_H
#define VM_DISPLAY_IDD_H

#include <windows.h>
#include "hcs_vm.h"

#define ASB_VIEWER_VM_ID_PROPERTY L"AppSandbox.ViewerVmId"

typedef struct VmDisplayIdd VmDisplayIdd;
typedef struct {
    RECT frame, panel;
    BOOL dragging;
} VmDisplayGrid;

/* Create IDD display window for VM. Connects to VM's AF_HYPERV channels
   (:0002 frames, :0003 input, :0005 clipboard writer, :0006 clipboard reader)
   and renders received frames via D3D11.
   main_hwnd receives WM_VM_DISPLAY_CLOSED when closed. */
VmDisplayIdd *vm_display_idd_create(VmInstance *vm, HINSTANCE hInstance, HWND main_hwnd, const VmDisplayGrid *grid);

HMENU vm_display_idd_options_menu(VmDisplayIdd *display, UINT toolbar, UINT shortcut);
BOOL vm_display_idd_refresh_usb(HMENU menu, UINT64 vm_id);
void vm_display_idd_select_option(VmDisplayIdd *display, HMENU menu, UINT command, UINT shortcut);
void vm_display_idd_set_grid(VmDisplayIdd *display, const VmDisplayGrid *grid);
void vm_display_idd_request_close(VmDisplayIdd *display);
BOOL vm_display_idd_wait_closed(VmDisplayIdd *display, DWORD timeout);
void vm_display_idd_destroy(VmDisplayIdd *display);
BOOL vm_display_idd_is_active(VmDisplayIdd *display);
BOOL vm_display_idd_is_open(VmDisplayIdd *display);
UINT_PTR vm_display_idd_token(VmDisplayIdd *display);
BOOL vm_display_idd_is_fullscreen(VmDisplayIdd *display);
BOOL vm_display_idd_set_fullscreen(VmDisplayIdd *display, BOOL enabled);

/* Bring an already-open display window to the foreground/focus.
   Safe to call from any thread; the work is marshaled to the window thread. */
void vm_display_idd_focus(VmDisplayIdd *display);

#endif /* VM_DISPLAY_IDD_H */
