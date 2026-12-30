#include <winsock2.h>
#include "../core/file_transfer.h"
#include "hcs_vm.h"
#include "usb_controller.h"
#include "usb_device.h"
#include "vm_agent.h"
#include "ui.h"
#include "disk_util.h"   /* ASB_IS_ARM64 */
#include "api_json.h"
#include <stdio.h>
#include <sddl.h>
#include <aclapi.h>
#include "../../tools/transport/asb_automation.h"
#include "../../tools/transport/asb_files.h"

/* ---- HCS function pointer types ---- */

typedef void (CALLBACK *HCS_OPERATION_COMPLETION)(HCS_OPERATION op, void *ctx);

typedef HCS_OPERATION (WINAPI *PFN_HcsCreateOperation)(
    const void *ctx, HCS_OPERATION_COMPLETION callback);
typedef HRESULT (WINAPI *PFN_HcsWaitForOperationResult)(
    HCS_OPERATION op, DWORD timeoutMs, PWSTR *resultDoc);
typedef void (WINAPI *PFN_HcsCloseOperation)(HCS_OPERATION op);

typedef HRESULT (WINAPI *PFN_HcsCreateComputeSystem)(
    PCWSTR id, PCWSTR configuration, HCS_OPERATION op,
    const SECURITY_DESCRIPTOR *sd, HCS_SYSTEM *cs);
typedef HRESULT (WINAPI *PFN_HcsStartComputeSystem)(
    HCS_SYSTEM cs, HCS_OPERATION op, PCWSTR options);
typedef HRESULT (WINAPI *PFN_HcsShutDownComputeSystem)(
    HCS_SYSTEM cs, HCS_OPERATION op, PCWSTR options);
typedef HRESULT (WINAPI *PFN_HcsTerminateComputeSystem)(
    HCS_SYSTEM cs, HCS_OPERATION op, PCWSTR options);
typedef void (WINAPI *PFN_HcsCloseComputeSystem)(HCS_SYSTEM cs);
typedef HRESULT (WINAPI *PFN_HcsPauseComputeSystem)(
    HCS_SYSTEM cs, HCS_OPERATION op, PCWSTR options);
typedef HRESULT (WINAPI *PFN_HcsResumeComputeSystem)(
    HCS_SYSTEM cs, HCS_OPERATION op, PCWSTR options);
typedef HRESULT (WINAPI *PFN_HcsSaveComputeSystem)(
    HCS_SYSTEM cs, HCS_OPERATION op, PCWSTR options);
typedef HRESULT (WINAPI *PFN_HcsGetComputeSystemProperties)(
    HCS_SYSTEM cs, HCS_OPERATION op, PCWSTR propertyQuery);
typedef HRESULT (WINAPI *PFN_HcsModifyComputeSystem)(
    HCS_SYSTEM cs, HCS_OPERATION op, PCWSTR configuration, HANDLE identity);
typedef HRESULT (WINAPI *PFN_HcsOpenComputeSystem)(
    PCWSTR id, DWORD requestedAccess, HCS_SYSTEM *cs);
typedef HRESULT (WINAPI *PFN_HcsGrantVmAccess)(
    PCWSTR vmId, PCWSTR filePath);
typedef HRESULT (WINAPI *PFN_HcsCreateEmptyGuestStateFile)(PCWSTR path);
typedef HRESULT (WINAPI *PFN_HcsCreateEmptyRuntimeStateFile)(PCWSTR path);
typedef HRESULT (WINAPI *PFN_HcsEnumerateComputeSystems)(
    PCWSTR query, HCS_OPERATION op);
typedef HRESULT (WINAPI *PFN_HcsGetServiceProperties)(
    PCWSTR propertyQuery, PWSTR *result);

/* HCS V1 callback API.
   HcsRegisterComputeSystemCallback / HcsUnregisterComputeSystemCallback */

typedef void *HCS_CALLBACK;  /* Opaque callback handle */

/* V1 notification types */
#define HCS_NOTIFY_INVALID                        0x00000000
#define HCS_NOTIFY_SYSTEM_EXITED                  0x00000001
#define HCS_NOTIFY_SYSTEM_CREATE_COMPLETED        0x00000002
#define HCS_NOTIFY_SYSTEM_START_COMPLETED         0x00000003
#define HCS_NOTIFY_SYSTEM_PAUSE_COMPLETED         0x00000004
#define HCS_NOTIFY_SYSTEM_RESUME_COMPLETED        0x00000005
#define HCS_NOTIFY_SYSTEM_CRASH_REPORT            0x00000006
#define HCS_NOTIFY_SYSTEM_SILO_JOB_CREATED        0x00000007
#define HCS_NOTIFY_SYSTEM_SAVE_COMPLETED          0x00000008
#define HCS_NOTIFY_SYSTEM_RDP_ENHANCED_CHANGED    0x00000009
#define HCS_NOTIFY_SYSTEM_SHUTDOWN_FAILED         0x0000000A
#define HCS_NOTIFY_SYSTEM_GET_PROPS_COMPLETED     0x0000000B
#define HCS_NOTIFY_SYSTEM_MODIFY_COMPLETED        0x0000000C
#define HCS_NOTIFY_SYSTEM_CRASH_INITIATED         0x0000000D
#define HCS_NOTIFY_SYSTEM_GUEST_CONN_CLOSED       0x0000000E
#define HCS_NOTIFY_SERVICE_DISCONNECT             0x01000000

/* V1 callback signature: (notificationType, context, notificationStatus, notificationData) */
typedef void (CALLBACK *HCS_NOTIFICATION_CALLBACK)(
    DWORD notificationType, void *context, HRESULT notificationStatus, PCWSTR notificationData);

typedef HRESULT (WINAPI *PFN_HcsRegisterComputeSystemCallback)(
    HCS_SYSTEM cs, HCS_NOTIFICATION_CALLBACK callback, void *context, HCS_CALLBACK *callbackHandle);
typedef HRESULT (WINAPI *PFN_HcsUnregisterComputeSystemCallback)(HCS_CALLBACK callbackHandle);

/* V2 callback API (HcsSetComputeSystemCallback) — fallback if V1 not available */
typedef enum {
    HcsEventOptionNone           = 0x00000000,
    HcsEventOptionEnableOperationCallbacks = 0x00000001
} HCS_EVENT_OPTIONS;

typedef struct {
    DWORD Type;
    PCWSTR EventData;
    HCS_OPERATION Operation;
} HCS_EVENT;

typedef void (CALLBACK *HCS_EVENT_CALLBACK)(HCS_EVENT *event, void *context);

typedef HRESULT (WINAPI *PFN_HcsSetComputeSystemCallback)(
    HCS_SYSTEM cs, HCS_EVENT_OPTIONS options, void *context,
    HCS_EVENT_CALLBACK callback);

/* ---- Loaded function pointers ---- */

static HMODULE g_hcs_dll = NULL;
static PTP_CLEANUP_GROUP g_vm_closes;

static PFN_HcsCreateOperation          pfnCreateOp;
static PFN_HcsWaitForOperationResult   pfnWaitOp;
static PFN_HcsCloseOperation           pfnCloseOp;
static PFN_HcsCreateComputeSystem      pfnCreate;
static PFN_HcsStartComputeSystem       pfnStart;
static PFN_HcsShutDownComputeSystem    pfnShutDown;
static PFN_HcsTerminateComputeSystem   pfnTerminate;
static PFN_HcsCloseComputeSystem       pfnClose;
static PFN_HcsPauseComputeSystem       pfnPause;
static PFN_HcsResumeComputeSystem      pfnResume;
static PFN_HcsSaveComputeSystem        pfnSave;
static PFN_HcsGetComputeSystemProperties pfnGetProps;
static PFN_HcsModifyComputeSystem      pfnModify;
static PFN_HcsOpenComputeSystem        pfnOpen;
static PFN_HcsGrantVmAccess           pfnGrantAccess;
static PFN_HcsCreateEmptyGuestStateFile   pfnCreateVmgs;
static PFN_HcsCreateEmptyRuntimeStateFile pfnCreateVmrs;
static PFN_HcsEnumerateComputeSystems     pfnEnumSystems;
static PFN_HcsGetServiceProperties        pfnGetServiceProps;
static PFN_HcsRegisterComputeSystemCallback pfnRegisterCallback;
static PFN_HcsUnregisterComputeSystemCallback pfnUnregisterCallback;
static PFN_HcsSetComputeSystemCallback    pfnSetCallback;  /* V2 fallback */
static BOOL g_using_v1_callback = FALSE;

typedef enum {
    HCS_BASIC_UNKNOWN,
    HCS_BASIC_RUNNING,
    HCS_BASIC_PAUSED,
    HCS_BASIC_STOPPED
} HcsBasicState;

typedef struct {
    wchar_t id[256];
    wchar_t state_text[32];
    GUID runtime_id;
    HcsBasicState state;
    BOOL has_id;
    BOOL has_state;
    BOOL has_runtime_id;
} HcsBasicRecord;

typedef struct {
    HRESULT immediate;
    HRESULT completion;
    BOOL completion_valid;
    HcsBasicRecord record;
} HcsBasicQuery;

static void query_basic_properties(HCS_SYSTEM handle, DWORD timeout, HcsBasicQuery *query);

/* ---- Helpers ---- */

static void escape_json_path(const wchar_t *in, wchar_t *out, size_t out_size)
{
    size_t j = 0;
    size_t i;
    for (i = 0; in[i] && j < out_size - 2; i++) {
        if (in[i] == L'\\') {
            out[j++] = L'\\';
            out[j++] = L'\\';
        } else if (in[i] == L'"') {
            out[j++] = L'\\';
            out[j++] = L'"';
        } else {
            out[j++] = in[i];
        }
    }
    out[j] = L'\0';
}

/* Fill `out` with the current process user's SID in string form
   (e.g. L"S-1-5-21-..."), suitable for the HCS VideoMonitor
   ConnectionOptions.AccessSids array. Returns TRUE on success.
   OpenProcessToken -> GetTokenInformation(TokenUser) -> ConvertSidToStringSidW.
   Caches the result since the process user can't change at runtime. */
static BOOL get_current_user_sid_string(wchar_t *out, size_t out_chars)
{
    static wchar_t cached[128] = {0};
    HANDLE token = NULL;
    DWORD needed = 0;
    PTOKEN_USER tu = NULL;
    LPWSTR sid_str = NULL;
    BOOL ok = FALSE;

    if (cached[0]) {
        wcscpy_s(out, out_chars, cached);
        return TRUE;
    }

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return FALSE;

    GetTokenInformation(token, TokenUser, NULL, 0, &needed);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && needed > 0) {
        tu = (PTOKEN_USER)HeapAlloc(GetProcessHeap(), 0, needed);
        if (tu && GetTokenInformation(token, TokenUser, tu, needed, &needed)) {
            if (ConvertSidToStringSidW(tu->User.Sid, &sid_str) && sid_str) {
                wcsncpy_s(cached, 128, sid_str, _TRUNCATE);
                wcscpy_s(out, out_chars, cached);
                LocalFree(sid_str);
                ok = TRUE;
            }
        }
        if (tu) HeapFree(GetProcessHeap(), 0, tu);
    }

    CloseHandle(token);
    return ok;
}

void hcs_service_guid(const wchar_t *os_type, unsigned port, GUID *out)
{
    /* Default to Windows-style GUIDs whenever os_type isn't explicitly
       set to a non-Windows value. Protects existing Windows VMs from any
       regression if their os_type field happens to be missing/empty —
       e.g. a vms.cfg entry from an older build that pre-dates the field.
       Only the explicit string "Linux" (or any other non-Windows guest
       string in the future) flips to the vsock-template GUIDs. */
    BOOL is_windows = !os_type
                   || os_type[0] == L'\0'
                   || _wcsicmp(os_type, L"Windows") == 0;
    if (is_windows) {
        /* a5b0cafe-<port>-4000-8000-000000000001 — the original AppSandbox
           service GUIDs, reached via AF_HYPERV from a Windows guest. */
        out->Data1    = 0xa5b0cafeu;
        out->Data2    = (unsigned short)port;
        out->Data3    = 0x4000;
        out->Data4[0] = 0x80; out->Data4[1] = 0x00;
        out->Data4[2] = 0x00; out->Data4[3] = 0x00;
        out->Data4[4] = 0x00; out->Data4[5] = 0x00;
        out->Data4[6] = 0x00; out->Data4[7] = 0x01;
    } else {
        /* <port>-FACB-11E6-BD58-64006A7986D3 — the Linux vsock template.
           A Linux guest calling bind/connect on AF_VSOCK port N is mapped
           by hv_sock onto exactly this GUID on the Hyper-V side. */
        out->Data1    = port;
        out->Data2    = 0xFACB;
        out->Data3    = 0x11E6;
        out->Data4[0] = 0xBD; out->Data4[1] = 0x58;
        out->Data4[2] = 0x64; out->Data4[3] = 0x00;
        out->Data4[4] = 0x6A; out->Data4[5] = 0x79;
        out->Data4[6] = 0x86; out->Data4[7] = 0xD3;
    }
}

void hcs_service_guid_str(const wchar_t *os_type, unsigned port,
                          wchar_t *out, size_t out_chars)
{
    GUID g;
    hcs_service_guid(os_type, port, &g);
    swprintf_s(out, out_chars,
        L"%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        g.Data1, g.Data2, g.Data3,
        g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
        g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
}

/* HCS_E_OPERATION_TIMEOUT — returned by HcsWaitForOperationResult on timeout */
#ifndef HCS_E_OPERATION_TIMEOUT
#define HCS_E_OPERATION_TIMEOUT ((HRESULT)0x80370102L)
#endif

static DWORD g_ui_thread_id = 0;

/* Execute an HCS operation and wait for result.
   On the UI thread: polls with 200ms waits + message pump to keep UI responsive.
   On background threads: INFINITE wait (no pump needed). */
static HRESULT hcs_exec_and_wait(HRESULT call_result, HCS_OPERATION op)
{
    HRESULT hr = E_FAIL;
    PWSTR result_doc = NULL;

    if (FAILED(call_result)) {
        if (op) pfnCloseOp(op);
        return call_result;
    }

    if (g_ui_thread_id && GetCurrentThreadId() == g_ui_thread_id) {
        /* UI thread — pump messages while waiting */
        int elapsed = 0;
        while (elapsed < 30000) {
            MSG msg;
            hr = pfnWaitOp(op, 200, &result_doc);
            if (hr != HCS_E_OPERATION_TIMEOUT)
                break;
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            elapsed += 200;
        }
    } else {
        /* Background thread — block until done */
        hr = pfnWaitOp(op, INFINITE, &result_doc);
    }

    if (result_doc) {
        if (FAILED(hr))
            ui_log(L"HCS: %s", result_doc);
        LocalFree(result_doc);
    }
    pfnCloseOp(op);

    return hr;
}


/* ---- VM state change callback ---- */

static HcsVmStateCallback g_state_callback = NULL;

void hcs_set_state_callback(HcsVmStateCallback cb)
{
    g_state_callback = cb;
}

/* V1 names (HcsRegisterComputeSystemCallback notification numbering) */
static const wchar_t *hcs_notify_name_v1(DWORD type)
{
    switch (type) {
    case 0x00000000: return L"Invalid";
    case 0x00000001: return L"SystemExited";
    case 0x00000002: return L"SystemCreateCompleted";
    case 0x00000003: return L"SystemStartCompleted";
    case 0x00000004: return L"SystemPauseCompleted";
    case 0x00000005: return L"SystemResumeCompleted";
    case 0x00000006: return L"SystemCrashReport";
    case 0x00000007: return L"SystemSiloJobCreated";
    case 0x00000008: return L"SystemSaveCompleted";
    case 0x00000009: return L"SystemRdpEnhancedChanged";
    case 0x0000000A: return L"SystemShutdownFailed";
    case 0x0000000B: return L"SystemGetPropsCompleted";
    case 0x0000000C: return L"SystemModifyCompleted";
    case 0x0000000D: return L"SystemCrashInitiated";
    case 0x0000000E: return L"SystemGuestConnClosed";
    case 0x01000000: return L"ServiceDisconnect";
    default:         return L"Unknown";
    }
}

/* V2 names (HcsSetComputeSystemCallback — HCS_EVENT_TYPE numbering) */
static const wchar_t *hcs_notify_name_v2(DWORD type)
{
    switch (type) {
    case 0x00000000: return L"Invalid";
    case 0x00000001: return L"SystemExited";
    case 0x00000002: return L"SystemCrashReport";
    case 0x00000003: return L"SystemCrashInitiated";
    case 0x00000004: return L"SystemGuestConnClosed";
    case 0x00000005: return L"SystemStartCompleted";
    case 0x00000007: return L"SystemPauseCompleted";
    case 0x00000008: return L"SystemResumeCompleted";
    case 0x00000009: return L"SystemRdpEnhancedChanged";
    case 0x02000000: return L"ServiceDisconnect";
    default:         return L"Unknown";
    }
}

/* Log from HCS callback thread — write directly to file only.
   NEVER call ui_log() here: it uses SendMessageW which deadlocks
   if the UI thread is blocked on an HCS/COM operation. */
static void hcs_cb_log(const wchar_t *fmt, ...)
{
    FILE *lf = NULL;
    va_list ap;
    if (_wfopen_s(&lf, L"appsandbox.log", L"a") == 0 && lf) {
        va_start(ap, fmt);
        vfwprintf(lf, fmt, ap);
        va_end(ap);
        fwprintf(lf, L"\n");
        fclose(lf);
    }
}

/* V1 callback signature */
static void CALLBACK hcs_notify_cb_v1(
    DWORD notificationType, void *context, HRESULT notificationStatus, PCWSTR notificationData)
{
    VmInstance *instance = (VmInstance *)context;

    hcs_cb_log(L"HCS notify [V1]: %s (0x%08X) status=0x%08X for \"%s\"",
           hcs_notify_name_v1(notificationType), notificationType,
           notificationStatus,
           instance ? instance->name : L"(null)");

    if (notificationData && notificationData[0])
        hcs_cb_log(L"  Data: %.512s", notificationData);

    if (g_state_callback)
        g_state_callback(instance, notificationType);
}

/* V2 callback — HcsSetComputeSystemCallback (HCS_EVENT based) */
static void CALLBACK hcs_notify_cb_v2(HCS_EVENT *event, void *context)
{
    VmInstance *instance = (VmInstance *)context;
    DWORD type = event ? event->Type : 0;

    hcs_cb_log(L"HCS notify [V2]: %s (0x%08X) for \"%s\"",
           hcs_notify_name_v2(type), type,
           instance ? instance->name : L"(null)");

    if (event && event->EventData && event->EventData[0]) {
        hcs_cb_log(L"  Data: %.512s", event->EventData);
        /* Also show exit data in UI for debugging */
        if (type == 0x00000001)
            ui_log(L"HCS exit data: %.256s", event->EventData);
    }

    if (g_state_callback)
        g_state_callback(instance, type);
}

void hcs_register_vm_callback(VmInstance *instance)
{
    HRESULT hr;

    if (!instance->handle) {
        ui_log(L"HCS callback: No handle for \"%s\".", instance->name);
        return;
    }

    /* Try V1 first */
    if (pfnRegisterCallback) {
        HCS_CALLBACK cb_handle = NULL;
        hr = pfnRegisterCallback(instance->handle, hcs_notify_cb_v1, instance, &cb_handle);
        if (SUCCEEDED(hr)) {
            instance->hcs_callback = cb_handle;
            g_using_v1_callback = TRUE;
            ui_log(L"HCS callback registered [V1] for \"%s\".", instance->name);
            return;
        }
        ui_log(L"HCS V1 callback failed (0x%08X), trying V2...", hr);
    }

    /* Fall back to V2 */
    if (pfnSetCallback) {
        hr = pfnSetCallback(instance->handle, HcsEventOptionNone, instance, hcs_notify_cb_v2);
        if (SUCCEEDED(hr)) {
            g_using_v1_callback = FALSE;
            ui_log(L"HCS callback registered [V2] for \"%s\".", instance->name);
            return;
        }
        ui_log(L"HCS V2 callback failed (0x%08X).", hr);
    }

    ui_log(L"HCS callback: No callback API available.");
}

void hcs_unregister_vm_callback(VmInstance *instance)
{
    if (g_using_v1_callback && pfnUnregisterCallback && instance->hcs_callback) {
        pfnUnregisterCallback(instance->hcs_callback);
        instance->hcs_callback = NULL;
    } else if (!g_using_v1_callback && pfnSetCallback && instance->handle) {
        /* V2: clear callback by setting NULL */
        pfnSetCallback(instance->handle, HcsEventOptionNone, NULL, NULL);
    }
}

/* ---- Background VM monitor thread ---- */

/* WM_APP messages posted by the monitor thread to the UI */
#define WM_VM_MONITOR_DETECTED  (WM_APP + 6)
#define WM_VM_SHUTDOWN_TIMEOUT  (WM_APP + 9)

static HWND g_monitor_hwnd = NULL;

void hcs_set_monitor_hwnd(HWND hwnd)
{
    g_monitor_hwnd = hwnd;
}

static DWORD WINAPI vm_monitor_thread_proc(LPVOID param)
{
    VmInstance *inst = (VmInstance *)param;
    BOOL detected_exit = FALSE;

    hcs_cb_log(L"Monitor: started for \"%s\"", inst->name);

    while (!inst->monitor_stop) {
        DWORD interval;

        /* Adjust polling speed based on state */
        if (inst->shutdown_requested)
            interval = 2000;
        else if (inst->callbacks_dead)
            interval = 3000;
        else
            interval = 5000;

        /* Wait on stop event — wakes instantly when signaled */
        if (WaitForSingleObject(inst->monitor_stop_event, interval) == WAIT_OBJECT_0)
            break;

        if (inst->monitor_stop) break;
        if (!inst->running) break;
        if (!inst->handle) break;

        {
            HcsBasicQuery query;
            query_basic_properties(inst->handle, 5000, &query);
            if (FAILED(query.immediate) ||
                (query.completion_valid && FAILED(query.completion))) {
                hcs_cb_log(L"Monitor: props query failed for \"%s\" "
                           L"(immediate=0x%08X, completion=%s0x%08X)",
                           inst->name, query.immediate,
                           query.completion_valid ? L"" : L"not-run/",
                           query.completion);
            } else if (!query.record.has_id || _wcsicmp(query.record.id, inst->name)) {
                hcs_cb_log(L"Monitor: VM \"%s\" query returned no exact identity match.", inst->name);
            } else if (query.record.state == HCS_BASIC_STOPPED && inst->running) {
                hcs_cb_log(L"Monitor: VM \"%s\" stopped (callback missed).",
                           inst->name);
                detected_exit = TRUE;
                break;
            } else if (query.record.state == HCS_BASIC_UNKNOWN) {
                hcs_cb_log(L"Monitor: VM \"%s\" state is unknown%s%s.",
                           inst->name,
                           query.record.has_state ? L": " : L"",
                           query.record.has_state ? query.record.state_text : L"");
            }
        }

        /* Agent heartbeat timeout check */
        if (inst->agent_online && inst->last_heartbeat > 0) {
            ULONGLONG now = GetTickCount64();
            if (now - inst->last_heartbeat > 30000)
                hcs_cb_log(L"Monitor: agent heartbeat timeout for \"%s\" "
                           L"(%llu seconds)", inst->name,
                           (now - inst->last_heartbeat) / 1000);
        }

        /* Shutdown watchdog */
        if (inst->shutdown_requested && inst->shutdown_time > 0) {
            ULONGLONG elapsed = (GetTickCount64() - inst->shutdown_time) / 1000;

            if (elapsed > 60 && g_monitor_hwnd) {
                hcs_cb_log(L"Monitor: shutdown watchdog for \"%s\" "
                           L"(%llu seconds)", inst->name, elapsed);
                PostMessageW(g_monitor_hwnd, WM_VM_SHUTDOWN_TIMEOUT,
                             (WPARAM)elapsed, (LPARAM)inst->unique_id);
            } else if (elapsed > 30) {
                hcs_cb_log(L"Monitor: waiting for shutdown of \"%s\" "
                           L"(%llu seconds)...", inst->name, elapsed);
            }
        }
    }

    hcs_cb_log(L"Monitor: exiting for \"%s\"", inst->name);
    if (detected_exit && g_state_callback)
        g_state_callback(inst, HCS_NOTIFY_SYSTEM_EXITED);
    return 0;
}

void hcs_start_monitor(VmInstance *instance)
{
    if (instance->monitor_thread) return; /* Already running */

    instance->monitor_stop = FALSE;
    instance->callbacks_dead = FALSE;
    instance->shutdown_requested = FALSE;
    instance->shutdown_time = 0;

    instance->monitor_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    instance->monitor_thread = CreateThread(NULL, 0, vm_monitor_thread_proc,
                                            instance, 0, NULL);
    if (!instance->monitor_thread) {
        ui_log(L"Warning: Failed to start monitor thread for \"%s\".", instance->name);
        if (instance->monitor_stop_event) {
            CloseHandle(instance->monitor_stop_event);
            instance->monitor_stop_event = NULL;
        }
    }
}

void hcs_stop_monitor(VmInstance *instance)
{
    if (!instance->monitor_thread) return;

    instance->monitor_stop = TRUE;
    if (instance->monitor_stop_event)
        SetEvent(instance->monitor_stop_event);
    if (GetThreadId(instance->monitor_thread) != GetCurrentThreadId())
        WaitForSingleObject(instance->monitor_thread, 5000);
    CloseHandle(instance->monitor_thread);
    instance->monitor_thread = NULL;
    if (instance->monitor_stop_event) {
        CloseHandle(instance->monitor_stop_event);
        instance->monitor_stop_event = NULL;
    }
}

static BOOL parse_runtime_id_string(const wchar_t *guid_str, GUID *out)
{
    if (wcslen(guid_str) >= 36) {
        unsigned long d1;
        unsigned int d2, d3;
        unsigned int b[8];
        if (swscanf_s(guid_str,
                L"%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                &d1, &d2, &d3,
                &b[0], &b[1], &b[2], &b[3],
                &b[4], &b[5], &b[6], &b[7]) == 11) {
            out->Data1 = d1;
            out->Data2 = (unsigned short)d2;
            out->Data3 = (unsigned short)d3;
            out->Data4[0] = (unsigned char)b[0];
            out->Data4[1] = (unsigned char)b[1];
            out->Data4[2] = (unsigned char)b[2];
            out->Data4[3] = (unsigned char)b[3];
            out->Data4[4] = (unsigned char)b[4];
            out->Data4[5] = (unsigned char)b[5];
            out->Data4[6] = (unsigned char)b[6];
            out->Data4[7] = (unsigned char)b[7];
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL parse_basic_object(const ApiJson *json, int object, HcsBasicRecord *record)
{
    wchar_t runtime_id[64];
    int token;

    ZeroMemory(record, sizeof(*record));
    if (object < 0 || object >= json->count ||
        json->tokens[object].type != API_JSON_OBJECT)
        return FALSE;

    token = api_json_field(json, object, L"Id");
    if (token >= 0 && api_json_string(json, token, record->id, ARRAYSIZE(record->id)))
        record->has_id = TRUE;

    token = api_json_field(json, object, L"State");
    if (token >= 0 && api_json_string(json, token, record->state_text,
                                      ARRAYSIZE(record->state_text))) {
        record->has_state = TRUE;
        if (!wcscmp(record->state_text, L"Running"))
            record->state = HCS_BASIC_RUNNING;
        else if (!wcscmp(record->state_text, L"Paused"))
            record->state = HCS_BASIC_PAUSED;
        else if (!wcscmp(record->state_text, L"Stopped"))
            record->state = HCS_BASIC_STOPPED;
    }

    token = api_json_field(json, object, L"RuntimeId");
    if (token >= 0 && api_json_string(json, token, runtime_id, ARRAYSIZE(runtime_id)) &&
        parse_runtime_id_string(runtime_id, &record->runtime_id))
        record->has_runtime_id = TRUE;

    return record->has_id || record->has_state || record->has_runtime_id;
}

static BOOL parse_basic_document(const wchar_t *document, HcsBasicRecord *record)
{
    ApiJson json;
    ApiJsonToken *tokens;
    BOOL parsed;
    if (!document) return FALSE;
    tokens = (ApiJsonToken *)calloc(8192, sizeof(*tokens));
    if (!tokens) return FALSE;
    parsed = api_json_parse(&json, document, tokens, 8192) &&
             parse_basic_object(&json, 0, record);
    free(tokens);
    return parsed;
}

static void query_basic_properties(HCS_SYSTEM handle, DWORD timeout, HcsBasicQuery *query)
{
    HCS_OPERATION op;
    PWSTR document = NULL;

    ZeroMemory(query, sizeof(*query));
    query->immediate = E_NOTIMPL;
    query->completion = E_PENDING;
    if (!pfnCreateOp || !pfnGetProps || !pfnWaitOp || !pfnCloseOp || !handle)
        return;

    op = pfnCreateOp(NULL, NULL);
    if (!op) {
        query->immediate = E_OUTOFMEMORY;
        return;
    }

    query->immediate = pfnGetProps(handle, op, NULL);
    if (SUCCEEDED(query->immediate)) {
        query->completion_valid = TRUE;
        query->completion = pfnWaitOp(op, timeout, &document);
    }
    pfnCloseOp(op);

    if (query->completion_valid && SUCCEEDED(query->completion) && document)
        parse_basic_document(document, &query->record);
    if (document) LocalFree(document);
}

static void cache_runtime_id(VmInstance *instance)
{
    HcsBasicQuery query;

    if (!pfnGetProps || !instance->handle) return;

    query_basic_properties(instance->handle, 5000, &query);
    if (query.record.has_id && !_wcsicmp(query.record.id, instance->name) &&
        query.record.has_runtime_id) {
        instance->runtime_id = query.record.runtime_id;
        ui_log(L"Cached VM RuntimeId: %08lx-%04x-%04x-...",
               instance->runtime_id.Data1,
               instance->runtime_id.Data2,
               instance->runtime_id.Data3);
    } else if (FAILED(query.immediate) ||
               (query.completion_valid && FAILED(query.completion))) {
        ui_log(L"RuntimeId query failed (immediate=0x%08X, completion=%s0x%08X)",
               query.immediate, query.completion_valid ? L"" : L"not-run/",
               query.completion);
    }
}

/* ---- Public API ---- */

BOOL hcs_init(void)
{
    g_ui_thread_id = GetCurrentThreadId();

    g_hcs_dll = LoadLibraryW(L"computecore.dll");
    if (!g_hcs_dll)
        return FALSE;

    pfnCreateOp  = (PFN_HcsCreateOperation)GetProcAddress(g_hcs_dll, "HcsCreateOperation");
    pfnWaitOp    = (PFN_HcsWaitForOperationResult)GetProcAddress(g_hcs_dll, "HcsWaitForOperationResult");
    pfnCloseOp   = (PFN_HcsCloseOperation)GetProcAddress(g_hcs_dll, "HcsCloseOperation");
    pfnCreate    = (PFN_HcsCreateComputeSystem)GetProcAddress(g_hcs_dll, "HcsCreateComputeSystem");
    pfnStart     = (PFN_HcsStartComputeSystem)GetProcAddress(g_hcs_dll, "HcsStartComputeSystem");
    pfnShutDown  = (PFN_HcsShutDownComputeSystem)GetProcAddress(g_hcs_dll, "HcsShutDownComputeSystem");
    pfnTerminate = (PFN_HcsTerminateComputeSystem)GetProcAddress(g_hcs_dll, "HcsTerminateComputeSystem");
    pfnClose     = (PFN_HcsCloseComputeSystem)GetProcAddress(g_hcs_dll, "HcsCloseComputeSystem");
    pfnPause     = (PFN_HcsPauseComputeSystem)GetProcAddress(g_hcs_dll, "HcsPauseComputeSystem");
    pfnResume    = (PFN_HcsResumeComputeSystem)GetProcAddress(g_hcs_dll, "HcsResumeComputeSystem");
    pfnSave      = (PFN_HcsSaveComputeSystem)GetProcAddress(g_hcs_dll, "HcsSaveComputeSystem");
    pfnGetProps  = (PFN_HcsGetComputeSystemProperties)GetProcAddress(g_hcs_dll, "HcsGetComputeSystemProperties");
    pfnModify    = (PFN_HcsModifyComputeSystem)GetProcAddress(g_hcs_dll, "HcsModifyComputeSystem");
    pfnOpen      = (PFN_HcsOpenComputeSystem)GetProcAddress(g_hcs_dll, "HcsOpenComputeSystem");
    pfnGrantAccess = (PFN_HcsGrantVmAccess)GetProcAddress(g_hcs_dll, "HcsGrantVmAccess");
    pfnCreateVmgs  = (PFN_HcsCreateEmptyGuestStateFile)GetProcAddress(g_hcs_dll, "HcsCreateEmptyGuestStateFile");
    pfnCreateVmrs  = (PFN_HcsCreateEmptyRuntimeStateFile)GetProcAddress(g_hcs_dll, "HcsCreateEmptyRuntimeStateFile");
    pfnEnumSystems = (PFN_HcsEnumerateComputeSystems)GetProcAddress(g_hcs_dll, "HcsEnumerateComputeSystems");
    pfnGetServiceProps = (PFN_HcsGetServiceProperties)GetProcAddress(g_hcs_dll, "HcsGetServiceProperties");
    pfnRegisterCallback = (PFN_HcsRegisterComputeSystemCallback)GetProcAddress(g_hcs_dll, "HcsRegisterComputeSystemCallback");
    pfnUnregisterCallback = (PFN_HcsUnregisterComputeSystemCallback)GetProcAddress(g_hcs_dll, "HcsUnregisterComputeSystemCallback");
    pfnSetCallback = (PFN_HcsSetComputeSystemCallback)GetProcAddress(g_hcs_dll, "HcsSetComputeSystemCallback");

    /* Check that essential functions loaded */
    if (!pfnCreateOp || !pfnWaitOp || !pfnCloseOp ||
        !pfnCreate || !pfnStart || !pfnClose) {
        FreeLibrary(g_hcs_dll);
        g_hcs_dll = NULL;
        return FALSE;
    }

    g_vm_closes = CreateThreadpoolCleanupGroup();
    return TRUE;
}

void hcs_cleanup(BOOL detach)
{
    if (g_vm_closes) {
        CloseThreadpoolCleanupGroupMembers(g_vm_closes, FALSE, NULL);
        CloseThreadpoolCleanupGroup(g_vm_closes);
        g_vm_closes = NULL;
    }
    if (g_hcs_dll && !detach) {
        FreeLibrary(g_hcs_dll);
        g_hcs_dll = NULL;
    }
}

/* Pump messages and sleep for the given duration without blocking the UI */
static void pump_sleep(int ms)
{
    int elapsed = 0;
    while (elapsed < ms) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(100);
        elapsed += 100;
    }
}

void hcs_destroy_stale(const wchar_t *name)
{
    HCS_SYSTEM stale = NULL;
    HCS_OPERATION op;
    HRESULT hr;

    if (!g_hcs_dll || !pfnClose || !pfnOpen) return;

    hr = pfnOpen(name, GENERIC_ALL, &stale);
    if (FAILED(hr) || !stale) {
        /* Not registered with HCS — name is free, nothing to clean up. */
        return;
    }

    ui_log(L"hcs_destroy_stale: found stale system \"%s\", terminating...", name);

    if (pfnTerminate) {
        op = pfnCreateOp(NULL, NULL);
        if (op) {
            hr = pfnTerminate(stale, op, NULL);
            hr = hcs_exec_and_wait(hr, op);
            ui_log(L"hcs_destroy_stale: terminate result 0x%08X", hr);
        }
    }

    pfnClose(stale);

    /* Give vmwp.exe time to fully exit and release file handles */
    pump_sleep(2000);
}

/* Try to open an existing HCS compute system by name.
   If found and running, populates instance->handle and returns TRUE.
   If not found or not running, returns FALSE. */
BOOL hcs_try_open_vm(VmInstance *instance)
{
    HCS_SYSTEM sys = NULL;
    HRESULT hr;
    HcsBasicQuery query;
    BOOL is_running = FALSE;

    if (!g_hcs_dll || !pfnOpen || !pfnGetProps) {
        ui_log(L"hcs_try_open: HCS not loaded (dll=%p open=%p props=%p)",
               g_hcs_dll, pfnOpen, pfnGetProps);
        return FALSE;
    }

    hr = pfnOpen(instance->name, GENERIC_ALL, &sys);
    if (FAILED(hr) || !sys) {
        ui_log(L"hcs_try_open: \"%s\" open failed (0x%08X)", instance->name, hr);
        return FALSE;
    }

    query_basic_properties(sys, 5000, &query);
    if (query.record.has_id && !_wcsicmp(query.record.id, instance->name)) {
        is_running = query.record.state == HCS_BASIC_RUNNING;
        if (query.record.has_runtime_id)
            instance->runtime_id = query.record.runtime_id;
        if (!is_running)
            ui_log(L"hcs_try_open: \"%s\" state is %s.", instance->name,
                   query.record.has_state ? query.record.state_text : L"unknown");
    } else if (FAILED(query.immediate) ||
               (query.completion_valid && FAILED(query.completion))) {
        ui_log(L"hcs_try_open: \"%s\" query failed "
               L"(immediate=0x%08X, completion=%s0x%08X)",
               instance->name, query.immediate,
               query.completion_valid ? L"" : L"not-run/", query.completion);
    } else {
        ui_log(L"hcs_try_open: \"%s\" query returned no exact identity match.",
               instance->name);
    }

    if (is_running) {
        instance->handle = sys;
        instance->running = TRUE;
        ui_log(L"hcs_try_open: \"%s\" is running, reconnected.", instance->name);
        if (instance->runtime_id.Data1 != 0)
            ui_log(L"hcs_try_open: RuntimeId: %08lx-%04x-%04x-...",
                   instance->runtime_id.Data1,
                   instance->runtime_id.Data2,
                   instance->runtime_id.Data3);
        return TRUE;
    }

    ui_log(L"hcs_try_open: \"%s\" exists but not running.", instance->name);
    pfnClose(sys);
    return FALSE;
}

/* Wait for a file to become unlocked (vmwp.exe releasing handles after terminate).
   Returns TRUE if file is available, FALSE if still locked after timeout. */
static BOOL wait_for_file_available(const wchar_t *path, int timeout_ms)
{
    int elapsed = 0;
    HANDLE h;

    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
        return TRUE; /* File doesn't exist — that's fine */

    while (elapsed < timeout_ms) {
        MSG msg;
        h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            return TRUE;
        }
        if (GetLastError() != ERROR_SHARING_VIOLATION)
            return TRUE; /* Not a sharing issue */
        /* Pump messages so UI stays responsive during wait */
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(500);
        elapsed += 500;
    }

    return FALSE;
}

/* Nested virtualization (ExposeVirtualizationExtensions) host-capability gate.
   Mirrors WSL2 (WslCoreVm.cpp / hcs.cpp): query the host's ProcessorCapabilities
   via HcsGetServiceProperties and look for the "NestedVirt" feature string. Only
   when the host advertises it is ExposeVirtualizationExtensions safe to set — on
   ARM64, older CPUs, or hosts without nesting support the feature is absent and
   HcsCreateComputeSystem would otherwise reject the document. Probed once and
   cached: -1 = not probed, 0 = unsupported, 1 = supported. */
static int g_nested_virt = -1;

static BOOL hcs_nested_virt_supported(void)
{
    HRESULT hr;
    PWSTR result_doc = NULL;

    if (g_nested_virt >= 0)
        return g_nested_virt == 1;

    g_nested_virt = 0; /* assume unsupported until the host says otherwise */

    if (!pfnGetServiceProps) {
        ui_log(L"Nested virt: HcsGetServiceProperties unavailable; disabling.");
        return FALSE;
    }

    hr = pfnGetServiceProps(
        L"{\"PropertyQueries\":{\"ProcessorCapabilities\":{}}}", &result_doc);
    if (SUCCEEDED(hr) && result_doc) {
        if (wcsstr(result_doc, L"\"NestedVirt\"") != NULL)
            g_nested_virt = 1;
        ui_log(L"Nested virt: host %s (ProcessorCapabilities probed).",
               g_nested_virt ? L"supported" : L"NOT supported");
    } else {
        ui_log(L"Nested virt: ProcessorCapabilities query failed (0x%08X); disabling.",
               hr);
    }
    if (result_doc) LocalFree(result_doc);

    return g_nested_virt == 1;
}

static BOOL hcs_ensure_state_file(PCWSTR path, HRESULT (WINAPI *create_file)(PCWSTR))
{
    DWORD attributes = GetFileAttributesW(path);
    HRESULT hr;

    if (attributes != INVALID_FILE_ATTRIBUTES) {
        if (!(attributes & FILE_ATTRIBUTE_DIRECTORY))
            return TRUE;
        hr = HRESULT_FROM_WIN32(ERROR_DIRECTORY);
    } else {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND)
            hr = HRESULT_FROM_WIN32(error);
        else if (create_file)
            hr = create_file(path);
        else
            hr = HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }

    if (FAILED(hr))
        ui_log(L"Error: Could not prepare VM state file \"%s\" (0x%08X).", path, hr);
    return SUCCEEDED(hr);
}

/* "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX" (hex digits) */
static BOOL smbios_uuid_ok(const wchar_t *s)
{
    int i;
    if (!s || wcslen(s) != 36) return FALSE;
    for (i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != L'-') return FALSE; }
        else if (!iswxdigit(s[i])) return FALSE;
    }
    return TRUE;
}

/* 1-63 of A-Z a-z 0-9 - _ . (nothing that needs JSON escaping) */
static BOOL smbios_serial_ok(const wchar_t *s)
{
    size_t i, n = s ? wcslen(s) : 0;
    if (n == 0 || n > 63) return FALSE;
    for (i = 0; i < n; i++)
        if (!(iswalnum(s[i]) || s[i] == L'-' || s[i] == L'_' || s[i] == L'.')) return FALSE;
    return TRUE;
}

BOOL hcs_build_vm_json(const VmConfig *config, const wchar_t *endpoint_guid,
                       wchar_t *json_out, size_t json_out_chars)
{
    wchar_t vhdx_esc[MAX_PATH * 2];
    wchar_t res_esc[MAX_PATH * 2];
    wchar_t vmgs_esc[MAX_PATH * 2];
    wchar_t vmrs_esc[MAX_PATH * 2];
    wchar_t res_section[512];
    wchar_t net_section[512];
    wchar_t secureboot_section[512];
    wchar_t smbios_section[768];
    wchar_t nested_section[128];
    wchar_t security_section[512];
    wchar_t guest_state_section[1024];
    wchar_t video_section[2048];
    wchar_t comports_section[512];
    wchar_t plan9_section[5120];
    wchar_t service_table[2048];
    wchar_t vmgs_path[MAX_PATH];
    wchar_t vmrs_path[MAX_PATH];
    wchar_t dir[MAX_PATH];
    BOOL is_windows;
    int written;

    if (!config || !json_out || json_out_chars < 8192)
        return FALSE;

    is_windows = (_wcsicmp(config->os_type, L"Windows") == 0);

    escape_json_path(config->vhdx_path, vhdx_esc, MAX_PATH * 2);

    /* Optional resources ISO at SCSI slot 2 (autounattend + agent + helpers) */
    res_section[0] = L'\0';
    if (config->resources_iso_path[0] != L'\0') {
        escape_json_path(config->resources_iso_path, res_esc, MAX_PATH * 2);
        swprintf_s(res_section, 512,
            L",\"2\":{\"Type\":\"Iso\",\"Path\":\"%s\"}", res_esc);
    }

    /* Network adapter — skip for template VMs (no network during template creation) */
    net_section[0] = L'\0';
    if (endpoint_guid && endpoint_guid[0] != L'\0' && !config->is_template) {
        if (!config->mac_address[0]) return FALSE;
        swprintf_s(net_section, 512,
            L",\"NetworkAdapters\":{\"Default\":{\"EndpointId\":\"%s\",\"MacAddress\":\"%s\"}}",
            endpoint_guid, config->mac_address);
    }

    /* Secure Boot — uses ApplySecureBootTemplate + SecureBootTemplateId
       inside the Uefi section. No BootThis — UEFI auto-discovers boot devices.
       Skip when test_mode is enabled (required for test-signed drivers like VDD).
       Linux: never applies a template — the direct-ISO->VHDX build produces an
       unsigned GRUB/kernel chain, so Secure Boot would block boot. Only the
       Windows, non-test-mode path applies the MS UEFI CA template below. */
    secureboot_section[0] = L'\0';
    if (config->test_mode) {
        /* No Secure Boot — allows test-signed drivers to load */
    } else if (is_windows) {
        wcscpy_s(secureboot_section, 512,
            L",\"ApplySecureBootTemplate\":\"Apply\""
            L",\"SecureBootTemplateId\":\"1734c6e8-3154-4dda-ba5f-a874cc483422\"");
    } else {
        wcscpy_s(secureboot_section, 512,
            L",\"ApplySecureBootTemplate\":\"Skip\"");
    }

    wcscpy_s(dir, MAX_PATH, config->vhdx_path);
    {
        wchar_t *last_slash = wcsrchr(dir, L'\\');
        if (last_slash) *last_slash = L'\0';
    }
    swprintf_s(vmgs_path, MAX_PATH, L"%s\\vm.vmgs", dir);
    swprintf_s(vmrs_path, MAX_PATH, L"%s\\vm.vmrs", dir);

    if (!hcs_ensure_state_file(vmgs_path, pfnCreateVmgs) ||
        !hcs_ensure_state_file(vmrs_path, pfnCreateVmrs))
        return FALSE;

    /* Grant VM access to VMGS/VMRS files */
    if (pfnGrantAccess) {
        pfnGrantAccess(config->name, vmgs_path);
        pfnGrantAccess(config->name, vmrs_path);
    }

    escape_json_path(vmgs_path, vmgs_esc, MAX_PATH * 2);
    escape_json_path(vmrs_path, vmrs_esc, MAX_PATH * 2);

    /* GuestState — always included */
    swprintf_s(guest_state_section, 1024,
        L",\"GuestState\":{"
        L"\"GuestStateFilePath\":\"%s\","
        L"\"RuntimeStateFilePath\":\"%s\""
        L"}", vmgs_esc, vmrs_esc);

    /* VideoMonitor is REQUIRED for all OSes — vmwp.exe crashes (0xC0000005)
       without it. No ConnectionOptions/named pipe — IDD via agent is the
       display path. (Matches master branch hcs_vm.c.) */
    wcscpy_s(video_section, 1024,
        L"\"VideoMonitor\":{"
            L"\"HorizontalResolution\":1024,"
            L"\"VerticalResolution\":768"
        L"},");

    /* ComPorts — virtual COM1 wired to a named pipe (\\.\pipe\<vm>.com1)
       for Linux VMs. systemd's StandardOutput=journal+console writes
       firstboot script output to /dev/console (= /dev/ttyS0 = com1),
       which is the only practical way to debug agent / DKMS build
       failures from the host without an SSH session into the guest.
       Windows VMs omit it. */
    comports_section[0] = L'\0';
    if (!is_windows) {
        wchar_t name_esc[MAX_PATH * 2];
        escape_json_path(config->name, name_esc, MAX_PATH * 2);
        swprintf_s(comports_section, 512,
            L"\"ComPorts\":{"
                L"\"0\":{\"NamedPipe\":\"\\\\\\\\.\\\\pipe\\\\%s.com1\"}"
            L"},",
            name_esc);
    }

    /* ARM Windows HCS supports neither a vTPM nor guest-state isolation, so
       SecuritySettings is x64-only; on ARM the Win11 Setup TPM/SecureBoot check
       is bypassed via the autounattend LabConfig keys (disk_util.c). */
    security_section[0] = L'\0';
#if !ASB_IS_ARM64
    if (is_windows) {
        wcscpy_s(security_section, 512,
            L",\"SecuritySettings\":{"
            L"\"EnableTpm\":true,"
            L"\"Isolation\":{\"IsolationType\":\"GuestStateOnly\"}"
            L"}");
    }
#endif

    /* Plan9 shares — GPU driver directories for agent p9copy.
       Skip for template VMs (no GPU assigned during template creation). */
    plan9_section[0] = L'\0';
    if (config->gpu_mode == GPU_DEFAULT && !config->is_template) {
        wchar_t esc_buf[MAX_PATH * 2];
        wchar_t shares[8192];
        int share_count = 0;
        int i;

        shares[0] = L'\0';

        /* Add a Plan9 share for each GPU driver directory */
        for (i = 0; i < config->gpu_shares.count; i++) {
            const GpuDriverShare *ds = &config->gpu_shares.shares[i];
            char share_name_a[128];
            wchar_t name_esc[256];

            if (GetFileAttributesW(ds->host_path) == INVALID_FILE_ATTRIBUTES)
                continue;

            if (pfnGrantAccess) pfnGrantAccess(config->name, ds->host_path);
            escape_json_path(ds->host_path, esc_buf, MAX_PATH * 2);

            /* Share name must be narrow for JSON */
            WideCharToMultiByte(CP_UTF8, 0, ds->share_name, -1,
                                share_name_a, 128, NULL, NULL);
            wcscpy_s(name_esc, 256, ds->share_name);

            swprintf_s(shares + wcslen(shares), 8192 - wcslen(shares),
                L"%s{\"Name\":\"%s\","
                L"\"AccessName\":\"%s\","
                L"\"Path\":\"%s\","
                L"\"Port\":50001,"
                L"\"Flags\":1}",
                share_count > 0 ? L"," : L"",
                name_esc, name_esc, esc_buf);
            share_count++;
            ui_log(L"Plan9 share: %s -> %s", ds->share_name, ds->host_path);
        }

        if (share_count > 0) {
            swprintf_s(plan9_section, 5120,
                L",\"Plan9\":{\"Shares\":[%s]}", shares);
        }
    }

    /* ServiceTable: list the AppSandbox service GUIDs the guest is
       permitted to bind on. Windows guests get the a5b0cafe-XXXX-...
       form (reached via AF_HYPERV from the in-VM agent and helpers).
       Linux guests get the vsock-template form so a guest doing
       bind(AF_VSOCK, port=N) ends up registered as the corresponding
       <N>-FACB-... GUID on the host side. Same security descriptors
       for both. Ports 1–6 cover agent + frame + input + audio + the
       two clipboard channels. */

    {
        wchar_t entry[256];
        wchar_t guid_str[64];
        unsigned port;
        service_table[0] = L'\0';
        BOOL windows_guest=_wcsicmp(config->os_type,L"Windows")==0;
        unsigned last_port=ASB_CH_FILES;
        for (port = 1; port <= last_port; port++) {
            if (!windows_guest && port==7) continue;
            hcs_service_guid_str(config->os_type, port, guid_str, 64);
            swprintf_s(entry, 256,
                L"%s\"%s\":{"
                    L"\"BindSecurityDescriptor\":\"D:P(A;;FA;;;WD)\","
                    L"\"ConnectSecurityDescriptor\":\"D:P(A;;FA;;;WD)\","
                    L"\"AllowWildcardBinds\":true"
                L"}",
                (port > 1) ? L"," : L"", guid_str);
            wcscat_s(service_table, 2048, entry);
        }
    }

    /* Nested virtualization — default ON, gated on host capability exactly like
       WSL2. Probed once via HcsGetServiceProperties (ProcessorCapabilities ->
       "NestedVirt"); emitted only when the host supports it so VM creation never
       fails on hardware that can't nest. */
    /* Fixed hardware identity. The compute system is re-created on every
       start, and without these members Hyper-V generates a new SMBIOS UUID
       and serial numbers each time - guest software that ties itself to the
       machine (licence activation, trusted-device registration) then sees a
       new PC after every restart. Values come from vms.cfg (SmbiosUuid= /
       SmbiosSerial=) and are only emitted when well-formed. */
    smbios_section[0] = L'\0';
    if (smbios_uuid_ok(config->smbios_uuid)) {
        wchar_t serials[512];
        serials[0] = L'\0';
        if (smbios_serial_ok(config->smbios_serial))
            swprintf_s(serials, ARRAYSIZE(serials),
                L",\"BiosSerialNumber\":\"%s\",\"BaseBoardSerialNumber\":\"%s\","
                L"\"ChassisSerialNumber\":\"%s\",\"ChassisAssetTag\":\"%s\"",
                config->smbios_serial, config->smbios_serial,
                config->smbios_serial, config->smbios_serial);
        swprintf_s(smbios_section, ARRAYSIZE(smbios_section),
            L",\"SystemInformation\":{"
                L"\"Manufacturer\":\"Microsoft Corporation\","
                L"\"ProductName\":\"Virtual Machine\","
                L"\"UUID\":\"%s\"%s%s%s"
            L"},"
            L"\"BiosGUID\":\"%s\"%s",
            config->smbios_uuid,
            smbios_serial_ok(config->smbios_serial) ? L",\"SerialNumber\":\"" : L"",
            smbios_serial_ok(config->smbios_serial) ? config->smbios_serial : L"",
            smbios_serial_ok(config->smbios_serial) ? L"\"" : L"",
            config->smbios_uuid, serials);
    }

    nested_section[0] = L'\0';
    if (hcs_nested_virt_supported())
        wcscpy_s(nested_section, 128, L",\"ExposeVirtualizationExtensions\":true");

    written = swprintf_s(json_out, json_out_chars,
        L"{"
        L"\"SchemaVersion\":{\"Major\":2,\"Minor\":1},"
        L"\"Owner\":\"%s\","
        L"\"ShouldTerminateOnLastHandleClosed\":true,"
        L"\"VirtualMachine\":{"
            L"\"Chipset\":{"
                L"\"Uefi\":{"
                    L"\"Console\":\"Default\""
                    L"%s"
                L"}"
                L"%s"
            L"},"
            L"\"ComputeTopology\":{"
                L"\"Memory\":{"
                    L"\"SizeInMB\":%lu,"
                    L"\"AllowOvercommit\":true,"
                    L"\"EnableDeferredCommit\":true,"
                    L"\"EnableColdDiscardHint\":true"
                L"},"
                L"\"Processor\":{"
                    L"\"Count\":%lu"
                    L"%s"
                L"}"
            L"},"
            L"\"Devices\":{"
                L"\"Scsi\":{"
                    L"\"Primary\":{"
                        L"\"Attachments\":{"
                            L"\"0\":{\"Type\":\"VirtualDisk\",\"Path\":\"%s\"}"
                            L"%s"
                        L"}"
                    L"}"
                L"},"
                L"%s"
                L"%s"
                L"\"HvSocket\":{\"HvSocketConfig\":{"
                    L"\"ServiceTable\":{%s}"
                L"}},"
                L"\"Keyboard\":{},"
                L"\"Mouse\":{}"
                L"%s"
                L"%s"
            L"}"
            L"%s"
            L"%s"
        L"}"
        L"}",
        config->name,
        secureboot_section,
        smbios_section,
        config->ram_mb,
        config->cpu_cores,
        nested_section,
        vhdx_esc,
        res_section,
        video_section,
        comports_section,
        service_table,
        net_section,
        plan9_section,
        security_section,
        guest_state_section);

    return written > 0;
}

HRESULT hcs_create_vm(const VmConfig *config, VmInstance *instance)
{
    wchar_t json[16384];
    HCS_OPERATION op;
    HRESULT hr;

    if (!g_hcs_dll || !pfnCreate)
        return E_NOT_VALID_STATE;

    /* Wait for VHDX to be released by old vmwp.exe (up to 3s) */
    if (!wait_for_file_available(config->vhdx_path, 3000)) {
        ui_log(L"Error: VHDX file is still locked. Reboot or kill vmwp.exe in Task Manager.");
        return HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
    }

    /* Grant VM access to VHDX and ISO files (required by vmwp.exe).
       After reboot, stale HcsGrantVmAccess ACLs may persist on reused files —
       reset DACL if grant fails with ACCESS_DENIED. */
    if (pfnGrantAccess) {
        HRESULT grant_hr;
        grant_hr = pfnGrantAccess(config->name, config->vhdx_path);
        if (FAILED(grant_hr)) {
            ui_log(L"GrantVmAccess failed on VHDX (0x%08X), resetting DACL...", grant_hr);
            { wchar_t tmp[MAX_PATH]; wcscpy_s(tmp, MAX_PATH, config->vhdx_path);
            SetNamedSecurityInfoW(tmp, SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION, NULL, NULL, NULL, NULL); }
            grant_hr = pfnGrantAccess(config->name, config->vhdx_path);
            if (FAILED(grant_hr))
                ui_log(L"Warning: GrantVmAccess retry on VHDX failed (0x%08X)", grant_hr);
        }
        if (config->resources_iso_path[0] != L'\0')
            pfnGrantAccess(config->name, config->resources_iso_path);
    }

    /* Build JSON — endpoint_guid is set later by caller if networking is used */
    if (!hcs_build_vm_json(config, NULL, json, 16384))
        return E_FAIL;

    /* Dump JSON to file for debugging */
    {
        FILE *dbg = NULL;
        _wfopen_s(&dbg, L"C:\\ProgramData\\AppSandbox\\last_vm.json", L"w,ccs=UTF-8");
        if (dbg) { fwprintf(dbg, L"%s", json); fclose(dbg); }
    }

    /* Destroy any stale system with the same name before creating */
    hcs_destroy_stale(config->name);

    op = pfnCreateOp(NULL, NULL);
    if (!op)
        return E_OUTOFMEMORY;

    hr = pfnCreate(config->name, json, op, NULL, &instance->handle);
    hr = hcs_exec_and_wait(hr, op);

    /* Retry once — hcs_destroy_stale may have terminated a stuck system */
    if (hr == (HRESULT)0x8037010DL || hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
        ui_log(L"Retrying VM create after stale cleanup...");
        pump_sleep(2000);
        op = pfnCreateOp(NULL, NULL);
        if (op) {
            hr = pfnCreate(config->name, json, op, NULL, &instance->handle);
            hr = hcs_exec_and_wait(hr, op);
        }
    }

    if (SUCCEEDED(hr)) {
        wcscpy_s(instance->name, 256, config->name);
        wcscpy_s(instance->os_type, 32, config->os_type);
        wcscpy_s(instance->vhdx_path, MAX_PATH, config->vhdx_path);
        wcscpy_s(instance->image_path, MAX_PATH, config->image_path);
        instance->ram_mb = config->ram_mb;
        instance->hdd_gb = config->hdd_gb;
        instance->cpu_cores = config->cpu_cores;
        instance->gpu_mode = config->gpu_mode;
        wcscpy_s(instance->gpu_id, 512, config->gpu_id);
        instance->network_mode = config->network_mode;
        instance->is_template = config->is_template;
        instance->test_mode = config->test_mode;
        wcscpy_s(instance->admin_user, 128, config->admin_user);
        instance->ssh_enabled = config->ssh_enabled;
        memcpy(&instance->gpu_shares, &config->gpu_shares, sizeof(GpuDriverShareList));
        instance->running = FALSE;

        /* Register callback after create, before start */
        hcs_register_vm_callback(instance);
    }

    return hr;
}

HRESULT hcs_create_vm_with_endpoint(const VmConfig *config, const wchar_t *endpoint_guid,
                                     VmInstance *instance)
{
    wchar_t json[16384];
    HCS_OPERATION op;
    HRESULT hr;

    if (!g_hcs_dll || !pfnCreate)
        return E_NOT_VALID_STATE;

    /* Wait for VHDX to be released by old vmwp.exe (up to 3s) */
    if (!wait_for_file_available(config->vhdx_path, 3000)) {
        ui_log(L"Error: VHDX file is still locked. Reboot or kill vmwp.exe in Task Manager.");
        return HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
    }

    /* Grant VM access to VHDX and ISO files (required by vmwp.exe).
       After reboot, stale HcsGrantVmAccess ACLs may persist on reused files —
       reset DACL if grant fails. */
    if (pfnGrantAccess) {
        HRESULT grant_hr;
        grant_hr = pfnGrantAccess(config->name, config->vhdx_path);
        if (FAILED(grant_hr)) {
            ui_log(L"GrantVmAccess failed on VHDX (0x%08X), resetting DACL...", grant_hr);
            { wchar_t tmp[MAX_PATH]; wcscpy_s(tmp, MAX_PATH, config->vhdx_path);
            SetNamedSecurityInfoW(tmp, SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION, NULL, NULL, NULL, NULL); }
            grant_hr = pfnGrantAccess(config->name, config->vhdx_path);
            if (FAILED(grant_hr))
                ui_log(L"Warning: GrantVmAccess retry on VHDX failed (0x%08X)", grant_hr);
        }
        if (config->resources_iso_path[0] != L'\0')
            pfnGrantAccess(config->name, config->resources_iso_path);
    }

    if (!hcs_build_vm_json(config, endpoint_guid, json, 16384))
        return E_FAIL;

    /* Dump JSON to file for debugging */
    {
        FILE *dbg = NULL;
        _wfopen_s(&dbg, L"C:\\ProgramData\\AppSandbox\\last_vm.json", L"w,ccs=UTF-8");
        if (dbg) { fwprintf(dbg, L"%s", json); fclose(dbg); }
    }

    /* Destroy any stale system with the same name before creating */
    hcs_destroy_stale(config->name);

    op = pfnCreateOp(NULL, NULL);
    if (!op)
        return E_OUTOFMEMORY;

    hr = pfnCreate(config->name, json, op, NULL, &instance->handle);
    hr = hcs_exec_and_wait(hr, op);

    /* Retry once — hcs_destroy_stale may have terminated a stuck system */
    if (hr == (HRESULT)0x8037010DL || hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
        ui_log(L"Retrying VM create after stale cleanup...");
        pump_sleep(2000);
        op = pfnCreateOp(NULL, NULL);
        if (op) {
            hr = pfnCreate(config->name, json, op, NULL, &instance->handle);
            hr = hcs_exec_and_wait(hr, op);
        }
    }

    if (SUCCEEDED(hr)) {
        wcscpy_s(instance->name, 256, config->name);
        wcscpy_s(instance->os_type, 32, config->os_type);
        wcscpy_s(instance->vhdx_path, MAX_PATH, config->vhdx_path);
        wcscpy_s(instance->image_path, MAX_PATH, config->image_path);
        instance->ram_mb = config->ram_mb;
        instance->hdd_gb = config->hdd_gb;
        instance->cpu_cores = config->cpu_cores;
        instance->gpu_mode = config->gpu_mode;
        wcscpy_s(instance->gpu_id, 512, config->gpu_id);
        instance->network_mode = config->network_mode;
        instance->is_template = config->is_template;
        instance->test_mode = config->test_mode;
        wcscpy_s(instance->admin_user, 128, config->admin_user);
        instance->ssh_enabled = config->ssh_enabled;
        memcpy(&instance->gpu_shares, &config->gpu_shares, sizeof(GpuDriverShareList));
        instance->running = FALSE;

        /* Register callback after create, before start */
        hcs_register_vm_callback(instance);
    }

    return hr;
}

static HRESULT hcs_update_gpu(VmInstance *instance, const wchar_t *json)
{
    HCS_OPERATION op = pfnCreateOp(NULL, NULL);
    if (!op) return E_OUTOFMEMORY;
    return hcs_exec_and_wait(pfnModify(instance->handle, op, json, NULL), op);
}

/* Apply GPU-PV via HcsModifyComputeSystem AFTER VM start.
   Sequence: Create → Start → ModifyGpu. */
static HRESULT hcs_apply_gpu(VmInstance *instance)
{
    HRESULT hr = E_FAIL;
    wchar_t modify_json[2048];
    wchar_t gpu_id_esc[1024];
    int attempt;

    if (!pfnModify || !instance->handle)
        return E_NOT_VALID_STATE;
    if (instance->gpu_mode != GPU_DEFAULT)
        return S_OK;

    ui_log(L"Applying GPU-PV...");

    for (attempt = 0; attempt < 2; attempt++) {
        if (instance->gpu_id[0] &&
            !gpu_is_available(instance->gpu_id)) {
            instance->gpu_id[0] = L'\0';
            wcscpy_s(instance->gpu_name, 256, L"Default GPU");
        }
        if (instance->gpu_id[0]) {
            escape_json_path(instance->gpu_id, gpu_id_esc, 1024);
            swprintf_s(modify_json, 2048,
                L"{"
                L"\"ResourcePath\":\"VirtualMachine/ComputeTopology/Gpu\","
                L"\"RequestType\":\"Update\","
                L"\"Settings\":{"
                    L"\"AssignmentMode\":\"List\","
                    L"\"AssignmentRequest\":{\"%s\":65535},"
                    L"\"AllowVendorExtension\":true"
                L"}"
                L"}", gpu_id_esc);
        } else {
            wcscpy_s(modify_json, 2048,
                L"{"
                L"\"ResourcePath\":\"VirtualMachine/ComputeTopology/Gpu\","
                L"\"RequestType\":\"Update\","
                L"\"Settings\":{"
                    L"\"AssignmentMode\":\"Default\","
                    L"\"AllowVendorExtension\":true"
                L"}"
                L"}");
        }

        hr = hcs_update_gpu(instance, modify_json);
        if (attempt == 0 && hr == (HRESULT)0x80041001L) {
            ui_log(L"GPU-PV assignment failed for \"%s\". Clearing and retrying in 500 ms.", instance->name);
            Sleep(500);
            hr = hcs_update_gpu(instance,
                L"{\"ResourcePath\":\"VirtualMachine/ComputeTopology/Gpu\","
                L"\"RequestType\":\"Update\",\"Settings\":{\"AssignmentMode\":\"Disabled\"}}");
            if (SUCCEEDED(hr))
                hr = hcs_update_gpu(instance, modify_json);
        }
        if (SUCCEEDED(hr) || !instance->gpu_id[0] || gpu_is_available(instance->gpu_id))
            break;
        instance->gpu_id[0] = L'\0';
        wcscpy_s(instance->gpu_name, 256, L"Default GPU");
    }

    if (FAILED(hr))
        ui_log(L"Warning: GPU-PV apply failed (0x%08X). VM will run without GPU.", hr);
    else
        ui_log(L"GPU-PV applied successfully.");

    return hr;
}

HRESULT hcs_start_vm(VmInstance *instance)
{
    HCS_OPERATION op;
    HRESULT hr;

    if (!g_hcs_dll || !pfnStart || !instance->handle)
        return E_NOT_VALID_STATE;

    op = pfnCreateOp(NULL, NULL);
    if (!op) return E_OUTOFMEMORY;

    if (!instance->is_template && pfnModify && !instance->usb) {
        static LONG64 next_usb_session;
        HRESULT usb = usb_controller_create(instance->handle, &instance->usb);
        if (FAILED(usb)) ui_log(L"USB controller unavailable (0x%08X).", usb);
        else instance->usb_session = InterlockedIncrement64(&next_usb_session);
    }
    hr = pfnStart(instance->handle, op, NULL);
    hr = hcs_exec_and_wait(hr, op);

    if (SUCCEEDED(hr)) {
        instance->running = TRUE;

        /* Cache RuntimeId for AF_HYPERV agent connections */
        cache_runtime_id(instance);
        asb_file_activate(instance->unique_id,&instance->runtime_id);

        if (instance->usb) {
            static const wchar_t attach[] =
                L"{\"ResourcePath\":\"VirtualMachine/Devices/FlexibleIov/" ASB_USB_INSTANCE
                L"\",\"RequestType\":\"Add\",\"Settings\":{\"EmulatorId\":\"" ASB_USB_CLASS
                L"\",\"HostingModel\":\"External\"}}";
            op = pfnCreateOp(NULL, NULL);
            HRESULT usb = op ? hcs_exec_and_wait(pfnModify(instance->handle, op, attach, NULL), op) : E_OUTOFMEMORY;
            if (FAILED(usb)) {
                ui_log(L"Could not attach the USB controller (0x%08X).", usb);
                hcs_release_usb(instance);
            }
        }

        /* Apply GPU-PV after start (Create → Start → ModifyGpu).
           Skip for template VMs (no GPU during template creation). */
        if (instance->gpu_mode != GPU_NONE && !instance->is_template)
            hcs_apply_gpu(instance);
    } else hcs_release_usb(instance);

    return hr;
}

ASB_API int hcs_get_usb(VmInstance *vm, UsbSelection *items, BOOL *storage)
{
    if (!vm || !TryAcquireSRWLockShared(&vm->usb_lock)) return -1;
    int active = !vm->running || !vm->usb ? -2 : (int)usb_controller_current(vm->usb, items, vm->usb_eject_supported, storage);
    ReleaseSRWLockShared(&vm->usb_lock);
    return active;
}

ASB_API HRESULT hcs_set_usb(VmInstance *vm, UINT64 session, BOOL connect, const wchar_t *device_id, BOOL force)
{
    HRESULT hr = S_OK;
    if (connect && (!device_id || !*device_id || force)) return E_INVALIDARG;
    if (!TryAcquireSRWLockShared(&vm->usb_lock)) return HRESULT_FROM_WIN32(ERROR_BUSY);
    UsbController *usb = vm->usb;
    BOOL supported = vm->usb_eject_supported;
    if (!vm->running || !vm->handle || vm->shutdown_requested || vm->is_template || session != vm->usb_session)
        hr = E_NOT_VALID_STATE;
    else if (!usb) hr = E_NOTIMPL;
    else if (!usb_controller_begin_change(usb)) hr = HRESULT_FROM_WIN32(ERROR_BUSY);
    ReleaseSRWLockShared(&vm->usb_lock);
    return FAILED(hr) ? hr : usb_controller_change(usb, connect, device_id, supported, force);
}

static UsbController *take_usb(VmInstance *vm)
{
    AcquireSRWLockExclusive(&vm->usb_lock);
    UsbController *usb = vm->usb;
    vm->usb = NULL;
    vm->usb_session = 0;
    ReleaseSRWLockExclusive(&vm->usb_lock);
    return usb;
}

void hcs_release_usb(VmInstance *vm)
{
    usb_controller_destroy(take_usb(vm));
}

/* Hot-detach the network adapter from a running VM so that HCS can
   deliver SystemExited when the guest shuts down. */
void hcs_detach_network(VmInstance *instance)
{
    HCS_OPERATION op;
    HRESULT hr;
    static const wchar_t detach_json[] =
        L"{\"ResourcePath\":\"VirtualMachine/Devices/NetworkAdapters/Default\","
        L"\"RequestType\":\"Remove\"}";

    if (!pfnModify || !instance->handle)
        return;
    if (instance->network_mode == NET_NONE)
        return;

    op = pfnCreateOp(NULL, NULL);
    if (!op) return;

    hr = pfnModify(instance->handle, op, detach_json, NULL);
    hr = hcs_exec_and_wait(hr, op);

    if (SUCCEEDED(hr))
        ui_log(L"Network adapter detached from VM.");
    else
        ui_log(L"Network adapter detach failed (0x%08X).", hr);
}

HRESULT hcs_stop_vm(VmInstance *instance)
{
    if (!instance->handle)
        return E_NOT_VALID_STATE;

    /* Try our guest agent first — sends shutdown via Hyper-V socket.
       Don't detach network or modify the VM — let it shut down undisturbed.
       Cleanup happens when SystemExited arrives via HCS callback. */
    ui_log(L"Requesting graceful shutdown via guest agent...");
    if (vm_agent_shutdown(instance)) {
        ui_log(L"Guest agent accepted shutdown. Waiting for VM to exit...");
        return S_OK;
    }

    ui_log(L"Guest agent unavailable. Use Force Stop to terminate the VM.");
    return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
}

HRESULT hcs_terminate_vm(VmInstance *instance)
{
    HCS_OPERATION op;
    HRESULT hr;

    if (!g_hcs_dll || !pfnTerminate || !instance->handle)
        return E_NOT_VALID_STATE;

    op = pfnCreateOp(NULL, NULL);
    if (!op) return E_OUTOFMEMORY;

    hr = pfnTerminate(instance->handle, op, NULL);
    hr = hcs_exec_and_wait(hr, op);

    instance->running = FALSE;
    return hr;
}

HRESULT hcs_pause_vm(VmInstance *instance)
{
    HCS_OPERATION op;
    HRESULT hr;

    if (!g_hcs_dll || !pfnPause || !instance->handle)
        return E_NOT_VALID_STATE;

    op = pfnCreateOp(NULL, NULL);
    if (!op) return E_OUTOFMEMORY;

    hr = pfnPause(instance->handle, op, NULL);
    hr = hcs_exec_and_wait(hr, op);
    return hr;
}

HRESULT hcs_resume_vm(VmInstance *instance)
{
    HCS_OPERATION op;
    HRESULT hr;

    if (!g_hcs_dll || !pfnResume || !instance->handle)
        return E_NOT_VALID_STATE;

    op = pfnCreateOp(NULL, NULL);
    if (!op) return E_OUTOFMEMORY;

    hr = pfnResume(instance->handle, op, NULL);
    hr = hcs_exec_and_wait(hr, op);
    return hr;
}

HRESULT hcs_save_vm(VmInstance *instance, const wchar_t *state_path)
{
    wchar_t save_json[1024];
    wchar_t path_esc[MAX_PATH * 2];
    HCS_OPERATION op;
    HRESULT hr;

    if (!g_hcs_dll || !pfnSave || !instance->handle)
        return E_NOT_VALID_STATE;

    escape_json_path(state_path, path_esc, MAX_PATH * 2);
    swprintf_s(save_json, 1024,
        L"{\"SaveType\":\"ToFile\",\"SaveStateFilePath\":\"%s\"}", path_esc);

    op = pfnCreateOp(NULL, NULL);
    if (!op) return E_OUTOFMEMORY;

    hr = pfnSave(instance->handle, op, save_json);
    hr = hcs_exec_and_wait(hr, op);
    return hr;
}

typedef struct {
    HCS_SYSTEM handle;
    UsbController *usb;
} ClosingVm;

static void CALLBACK close_vm_thread(PTP_CALLBACK_INSTANCE callback, void *context)
{
    ClosingVm *vm = context;
    usb_controller_destroy(vm->usb);
    hcs_close_handle_sync(vm->handle);
    if (callback) free(vm);
}

void hcs_close_vm(VmInstance *instance)
{
    /* Unregister callback before closing handle. Must NOT hold any locks
       during unregister (it waits for pending callbacks). */
    hcs_unregister_vm_callback(instance);
    ClosingVm closing = { instance->handle, take_usb(instance) };
    instance->handle = NULL;
    if (!closing.handle && !closing.usb) return;
    ClosingVm *job = g_vm_closes ? malloc(sizeof(*job)) : NULL;
    if (job) {
        *job = closing;
        TP_CALLBACK_ENVIRON env;
        InitializeThreadpoolEnvironment(&env);
        SetThreadpoolCallbackCleanupGroup(&env, g_vm_closes, NULL);
        SetThreadpoolCallbackRunsLong(&env);
        BOOL submitted = TrySubmitThreadpoolCallback(close_vm_thread, job, &env);
        DestroyThreadpoolEnvironment(&env);
        if (submitted) return;
        free(job);
    }
    close_vm_thread(NULL, &closing);
}

void hcs_close_handle_sync(HCS_SYSTEM handle)
{
    if (g_hcs_dll && pfnClose && handle)
        pfnClose(handle);
}

BOOL hcs_query_guest_status(VmInstance *instance)
{
    HCS_OPERATION op;
    HRESULT hr;
    PWSTR result_doc = NULL;
    BOOL ic_ok = FALSE;

    if (!g_hcs_dll || !pfnGetProps || !instance->handle)
        return FALSE;

    /* Query GuestConnection — returns protocol version, schema versions,
       guest-defined capabilities. Available once guest IC services connect. */
    op = pfnCreateOp(NULL, NULL);
    if (op) {
        hr = pfnGetProps(instance->handle, op,
            L"{\"PropertyTypes\":[\"GuestConnection\"]}");
        if (SUCCEEDED(hr))
            hr = pfnWaitOp(op, 5000, &result_doc);
        if (SUCCEEDED(hr) && result_doc) {
            ui_log(L"GuestConnection: %s", result_doc);
            ic_ok = TRUE;
        } else {
            ui_log(L"GuestConnection query failed (0x%08X)", hr);
        }
        if (result_doc) { LocalFree(result_doc); result_doc = NULL; }
        pfnCloseOp(op);
    }

    /* Query ICHeartbeatStatus — shows if integration components are alive */
    op = pfnCreateOp(NULL, NULL);
    if (op) {
        hr = pfnGetProps(instance->handle, op,
            L"{\"PropertyTypes\":[\"ICHeartbeatStatus\"]}");
        if (SUCCEEDED(hr))
            hr = pfnWaitOp(op, 5000, &result_doc);
        if (SUCCEEDED(hr) && result_doc) {
            ui_log(L"ICHeartbeat: %s", result_doc);
        } else {
            ui_log(L"ICHeartbeat query failed (0x%08X)", hr);
        }
        if (result_doc) { LocalFree(result_doc); result_doc = NULL; }
        pfnCloseOp(op);
    }

    return ic_ok;
}

wchar_t *hcs_query_properties(VmInstance *instance, const wchar_t *query)
{
    HCS_OPERATION op;
    HRESULT hr;
    wchar_t *doc = NULL;

    if (!g_hcs_dll || !pfnGetProps || !instance->handle) {
        ui_log(L"hcs_query_properties: not ready (dll=%p props=%p handle=%p)",
               g_hcs_dll, pfnGetProps, instance->handle);
        return NULL;
    }

    op = pfnCreateOp(NULL, NULL);
    if (!op) return NULL;

    hr = pfnGetProps(instance->handle, op, query);
    if (SUCCEEDED(hr))
        hr = pfnWaitOp(op, 5000, &doc);
    pfnCloseOp(op);

    if (FAILED(hr)) {
        ui_log(L"hcs_query_properties: failed (0x%08X)", hr);
        if (doc) LocalFree(doc);
        return NULL;
    }
    return doc; /* Caller must LocalFree */
}

static BOOL hcs_find_enum_record(const wchar_t *vm_name, HcsBasicRecord *record)
{
    HCS_OPERATION op;
    HRESULT immediate;
    HRESULT completion = E_PENDING;
    PWSTR result_doc = NULL;
    ApiJson json;
    ApiJsonToken *tokens = NULL;
    BOOL found = FALSE;

    if (!g_hcs_dll || !pfnEnumSystems || !pfnCreateOp || !pfnWaitOp)
        return FALSE;

    op = pfnCreateOp(NULL, NULL);
    if (!op) return FALSE;

    immediate = pfnEnumSystems(NULL, op);
    if (SUCCEEDED(immediate))
        completion = pfnWaitOp(op, 5000, &result_doc);
    pfnCloseOp(op);

    if (FAILED(immediate) || FAILED(completion) || !result_doc) {
        ui_log(L"HCS enumerate failed (immediate=0x%08X, completion=%s0x%08X)",
               immediate, SUCCEEDED(immediate) ? L"" : L"not-run/", completion);
        if (result_doc) LocalFree(result_doc);
        return FALSE;
    }

    tokens = (ApiJsonToken *)calloc(8192, sizeof(*tokens));
    if (tokens && api_json_parse(&json, result_doc, tokens, 8192) &&
        json.tokens[0].type == API_JSON_ARRAY) {
        int i;
        for (i = 1; i < json.tokens[0].next; i = json.tokens[i].next) {
            HcsBasicRecord candidate;
            if (!parse_basic_object(&json, i, &candidate) || !candidate.has_id ||
                _wcsicmp(candidate.id, vm_name))
                continue;
            if (found) {
                found = FALSE;
                break;
            }
            *record = candidate;
            found = TRUE;
        }
    }

    free(tokens);
    LocalFree(result_doc);
    return found;
}

BOOL hcs_is_running_by_enum(const wchar_t *vm_name)
{
    HcsBasicRecord record;
    return hcs_find_enum_record(vm_name, &record) &&
           record.state == HCS_BASIC_RUNNING;
}

BOOL hcs_find_runtime_id(const wchar_t *vm_name, GUID *out)
{
    HcsBasicRecord record;
    if (!hcs_find_enum_record(vm_name, &record) || !record.has_runtime_id) {
        ui_log(L"hcs_find_runtime_id: VM \"%s\" has no exact RuntimeId match",
               vm_name);
        return FALSE;
    }
    *out = record.runtime_id;
    ui_log(L"hcs_find_runtime_id: found %08lx-%04x-%04x-...",
           out->Data1, out->Data2, out->Data3);
    return TRUE;
}
