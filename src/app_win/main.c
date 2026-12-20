#include <windows.h>
#include <ole2.h>
#include <stdio.h>
#include "ui.h"
#include "headless.h"
#include "../backend_win/gpu_broker.h"

#ifdef ASB_VULKAN_WORKER
static HRESULT initialize_hdv_com_security(void)
{
    SECURITY_DESCRIPTOR security;
    union { TOKEN_USER user; BYTE data[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]; } token;
    union { ACL acl; BYTE data[sizeof(ACL) + 3 * (sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE)]; } access;
    BYTE system[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof(system), returned;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID vm;
    DWORD rights = COM_RIGHTS_EXECUTE | COM_RIGHTS_EXECUTE_LOCAL;
    HRESULT hr;
    if (!GetTokenInformation(GetCurrentProcessToken(), TokenUser, &token, sizeof(token), &returned) ||
        !CreateWellKnownSid(WinLocalSystemSid, NULL, system, &size) ||
        !AllocateAndInitializeSid(&nt, 2, SECURITY_VIRTUALSERVER_ID_BASE_RID, 0, 0, 0, 0, 0, 0, 0, &vm))
        return HRESULT_FROM_WIN32(GetLastError());
    if (!InitializeAcl(&access.acl, sizeof(access), ACL_REVISION) ||
        !AddAccessAllowedAce(&access.acl, ACL_REVISION, rights, token.user.User.Sid) ||
        !AddAccessAllowedAce(&access.acl, ACL_REVISION, rights, system) ||
        !AddAccessAllowedAce(&access.acl, ACL_REVISION, rights, vm) ||
        !InitializeSecurityDescriptor(&security, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorOwner(&security, token.user.User.Sid, FALSE) ||
        !SetSecurityDescriptorGroup(&security, token.user.User.Sid, FALSE) ||
        !SetSecurityDescriptorDacl(&security, TRUE, &access.acl, FALSE))
        hr = HRESULT_FROM_WIN32(GetLastError());
    else
        hr = CoInitializeSecurity(&security, -1, NULL, NULL, RPC_C_AUTHN_LEVEL_PKT_INTEGRITY,
            RPC_C_IMP_LEVEL_IDENTIFY, NULL, EOAC_SECURE_REFS | EOAC_DISABLE_AAA, NULL);
    FreeSid(vm);
    return hr;
}
#endif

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

    /* Headless daemon mode: appsandbox.exe --headless
       (normal launches pass no args, so the GUI path below is unaffected). */
    if (pCmdLine && wcsstr(pCmdLine, L"-headless")) {
        int rc = run_headless(hInstance, pCmdLine);
        OleUninitialize();
        return rc;
    }

    /* Single-instance: one AppSandbox (GUI or headless) at a time. The headless
       daemon (headless.c) acquires this SAME mutex, so GUI + headless are mutually
       exclusive -- required because both touch the one %ProgramData%\AppSandbox\
       vms.cfg (no file locking) and the machine-global HCN networks that asb_init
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

#ifdef ASB_VULKAN_WORKER
    if (FAILED(initialize_hdv_com_security()))
        OutputDebugStringW(L"App Sandbox: could not initialize COM security for HDV.\n");
#endif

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
