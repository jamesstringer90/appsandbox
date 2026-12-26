#ifndef HEADLESS_H
#define HEADLESS_H

#include <windows.h>
#include "webview2_bridge.h"

/* Run the AppSandbox headless daemon (appsandbox.exe --headless).
   Owns the core for the process lifetime and serves a local HTTP API.
   Returns the process exit code. */
int run_headless(HINSTANCE hInst, const wchar_t *cmdline);

#define WM_ASB_API_REQUEST (WM_APP + 30)
#define WM_ASB_API_SHUTDOWN (WM_APP + 31)
BOOL asb_api_start(HINSTANCE instance, HWND owner);
void asb_api_append_mcp_info(JsonBuilder *json);
void asb_api_stop(void);
LRESULT asb_api_dispatch(void *request);
BOOL asb_api_busy(void);
void asb_api_append_cached_images(JsonBuilder *json);
void asb_api_append_network_choices(JsonBuilder *json);

typedef void (*HostMonitorVisitor)(void *context, HMONITOR monitor, const MONITORINFOEXW *info, const wchar_t *name);
BOOL asb_enum_host_monitors(HostMonitorVisitor visit, void *context);
HMONITOR asb_find_host_monitor(const wchar_t *id);
char *asb_host_monitor_entries(void);

#endif /* HEADLESS_H */
