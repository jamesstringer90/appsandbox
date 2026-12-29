#include <windows.h>
#include <ole2.h>
#include <stdio.h>
#include <stdlib.h>
#include "ui.h"
#include "headless.h"
#include "../backend_win/gpu_broker.h"
#include "../backend_win/data_dir.h"

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR pCmdLine, int nCmdShow)
{
    HWND hwnd;
    MSG msg;
    int broker_result;

    if (asb_gpu_broker_dispatch(&broker_result)) return broker_result;

    (void)hPrevInstance;
    (void)pCmdLine;

    /* Per-monitor DPI awareness (Windows 10 1703+) */
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    /* Initialize OLE/COM (required for WebView2) */
    OleInitialize(NULL);
    CoInitializeSecurity(NULL, -1, NULL, NULL, RPC_C_AUTHN_LEVEL_PKT_PRIVACY,
                         RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE, NULL);

    /* Headless daemon mode: appsandbox.exe --headless
       (normal launches pass no args, so the GUI path below is unaffected). */
    if (pCmdLine && wcsstr(pCmdLine, L"-headless")) {
        int rc = run_headless(hInstance, pCmdLine);
        OleUninitialize();
        return rc;
    }

    /* Relaunched after switching setups: wait for the old instance to finish
       shutting down so the single-instance check below does not trip. */
    if (pCmdLine) {
        const wchar_t *after = wcsstr(pCmdLine, L"--after-pid ");
        if (after) {
            DWORD pid = wcstoul(after + 12, NULL, 10);
            HANDLE old = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : NULL;
            if (old) {
                WaitForSingleObject(old, 60000);
                CloseHandle(old);
            }
        }
    }

    /* Single-instance: one AppSandbox (GUI or headless) at a time. The headless
       daemon (headless.c) acquires this SAME mutex, so GUI + headless are mutually
       exclusive -- required because both touch the one <data folder>\vms.cfg
       (see data_dir.h) (no file locking) and the machine-global HCN networks that asb_init
       wipes (hcn_cleanup_stale_networks). Global\ name = machine-wide (any folder),
       fixed string = path-independent. OS auto-releases on crash.
       The handle is intentionally held (leaked) for the process lifetime. */
    {
        HANDLE inst_mutex = CreateMutexW(NULL, FALSE, L"Global\\AppSandboxCoreHost");
        if (inst_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            MessageBoxW(NULL,
                L"AppSandbox is already running (either the app window or the "
                L"headless service). Only one can run at a time.",
                L"App Sandbox", MB_ICONINFORMATION | MB_OK);
            OleUninitialize();
            return 0;
        }
    }

    /* Data folder: ask where App Sandbox should keep its data (VM list,
       templates, keys, settings) on first launch, when the chosen folder is
       gone, or whenever started with --choose-data-dir. Must run before the
       core starts and reads vms.cfg. */
    {
        BOOL force = pCmdLine && wcsstr(pCmdLine, L"--choose-data-dir") != NULL;
        if (!asb_data_dir_prompt(NULL, force)) {
            OleUninitialize();
            return 0;
        }
        asb_data_dir_ensure();
    }

    /* Create main window */
    hwnd = ui_create_main_window(hInstance, nCmdShow);
    if (!hwnd) {
        MessageBoxW(NULL, L"Failed to create main window.", L"App Sandbox", MB_ICONERROR);
        OleUninitialize();
        return 1;
    }

    /* Message loop */
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    OleUninitialize();
    return (int)msg.wParam;
}
