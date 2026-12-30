#ifndef UI_H
#define UI_H

#include <windows.h>

/* DLL export/import — matches asb_core.h */
#ifndef ASB_API
#ifdef ASB_BUILDING_DLL
#define ASB_API __declspec(dllexport)
#else
#define ASB_API __declspec(dllimport)
#endif
#endif

/* Create and show the main application window.
   Returns the window handle, or NULL on failure. */
HWND ui_create_main_window(HINSTANCE hInstance, int nCmdShow);

/* Write a line to appsandbox.log and forward it to the registered
   AsbLogCallback (if any). Thread-safe: can be called from any thread.
   Implemented in asb_core.c (DLL). */
ASB_API void ui_log(const wchar_t *fmt, ...);

/* Get the HINSTANCE used to create the main window.
   Implemented in asb_core.c (DLL). */
ASB_API HINSTANCE ui_get_instance(void);

#define WM_EXIT_VIEWER_GRID (WM_APP + 33)
#define WM_GRID_OPTIONS (WM_APP + 35)
#define WM_VIEWER_POWER (WM_APP + 36)
BOOL ui_make_borderless(HWND hwnd,WINDOWPLACEMENT *placement,LONG_PTR *style);
void ui_restore_window(HWND hwnd,const WINDOWPLACEMENT *placement,LONG_PTR style);
BOOL ui_fit_fullscreen(HWND hwnd,HMONITOR target);

BOOL ui_grid_active(void);
const wchar_t *ui_grid_status(void);
HMONITOR ui_grid_monitor(void);
BOOL ui_show_grid(HMONITOR target,UINT64 expanded);
BOOL ui_command_active(void);
void ui_refresh_from_core(void);
BOOL ui_display_is_open(UINT64 id);
BOOL ui_display_is_fullscreen(UINT64 id);
BOOL ui_display_set_fullscreen(UINT64 id, BOOL enabled);
BOOL ui_display_open(UINT64 id);
void ui_display_close(UINT64 id);

#endif /* UI_H */
