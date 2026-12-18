#include <windows.h>
#include <dbt.h>
#include <wtsapi32.h>
#include <stdlib.h>
#include <errno.h>
#include <d3dkmthk.h>
#include "../transport/gpu-control.h"
#include "display_settings.h"

#pragma comment(lib, "wtsapi32.lib")

static HANDLE g_display_changed;
static HANDLE g_display_stop;
static BOOL g_publish_metal_mode;
static HANDLE g_display_events[ASB_DISPLAY_EVENT_COUNT];
static BOOL g_monitor_hdr;
static BOOL g_prune_displays = TRUE;

static BOOL is_appsandbox_display(const DISPLAYCONFIG_PATH_INFO *path)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME target = {0};
    target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    target.header.size = sizeof(target);
    target.header.adapterId = path->targetInfo.adapterId;
    target.header.id = path->targetInfo.id;
    return DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS &&
        !_wcsicmp(target.monitorFriendlyDeviceName, L"AppSandboxVDD");
}

static BOOL current_metal_mode(const DISPLAYCONFIG_PATH_INFO *path,
                               const DISPLAYCONFIG_MODE_INFO *modes, UINT32 mode_count,
                               AsbGpuDisplayModeInfo *mode)
{
    UINT32 index = path->sourceInfo.modeInfoIdx;
    if (index >= mode_count || modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        return FALSE;
    const DISPLAYCONFIG_SOURCE_MODE *source = &modes[index].sourceMode;
    const DISPLAYCONFIG_PATH_TARGET_INFO *target = &path->targetInfo;
    DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {0};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    name.header.size = sizeof(name);
    name.header.adapterId = path->sourceInfo.adapterId;
    name.header.id = path->sourceInfo.id;
    DEVMODEW settings = {0};
    settings.dmSize = sizeof(settings);
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS ||
        !EnumDisplaySettingsExW(name.viewGdiDeviceName, ENUM_CURRENT_SETTINGS, &settings, 0))
        return FALSE;
    switch (source->pixelFormat) {
    case DISPLAYCONFIG_PIXELFORMAT_8BPP: mode->format = D3DDDIFMT_P8; break;
    case DISPLAYCONFIG_PIXELFORMAT_16BPP: mode->format = D3DDDIFMT_R5G6B5; break;
    case DISPLAYCONFIG_PIXELFORMAT_24BPP: mode->format = D3DDDIFMT_R8G8B8; break;
    case DISPLAYCONFIG_PIXELFORMAT_32BPP: mode->format = D3DDDIFMT_X8R8G8B8; break;
    default: return FALSE;
    }
    switch (target->rotation) {
    case DISPLAYCONFIG_ROTATION_IDENTITY: mode->rotation = D3DDDI_ROTATION_IDENTITY; break;
    case DISPLAYCONFIG_ROTATION_ROTATE90: mode->rotation = D3DDDI_ROTATION_90; break;
    case DISPLAYCONFIG_ROTATION_ROTATE180: mode->rotation = D3DDDI_ROTATION_180; break;
    case DISPLAYCONFIG_ROTATION_ROTATE270: mode->rotation = D3DDDI_ROTATION_270; break;
    default: return FALSE;
    }
    switch (target->scanLineOrdering) {
    case DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED: mode->scanline = D3DDDI_VSSLO_UNINITIALIZED; break;
    case DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE: mode->scanline = D3DDDI_VSSLO_PROGRESSIVE; break;
    case DISPLAYCONFIG_SCANLINE_ORDERING_INTERLACED_UPPERFIELDFIRST: mode->scanline = D3DDDI_VSSLO_INTERLACED_UPPERFIELDFIRST; break;
    case DISPLAYCONFIG_SCANLINE_ORDERING_INTERLACED_LOWERFIELDFIRST: mode->scanline = D3DDDI_VSSLO_INTERLACED_LOWERFIELDFIRST; break;
    default: return FALSE;
    }
    BOOL sideways = mode->rotation == D3DDDI_ROTATION_90 || mode->rotation == D3DDDI_ROTATION_270;
    mode->width = sideways ? source->height : source->width;
    mode->height = sideways ? source->width : source->height;
    mode->integer_refresh = settings.dmDisplayFrequency;
    mode->refresh_numerator = target->refreshRate.Numerator;
    mode->refresh_denominator = target->refreshRate.Denominator;
    if (settings.dmFields & DM_DISPLAYFIXEDOUTPUT)
        mode->fixed_output = settings.dmDisplayFixedOutput;
    return mode->width && mode->height && mode->integer_refresh &&
           mode->refresh_numerator && mode->refresh_denominator;
}

static void publish_metal_mode(const DISPLAYCONFIG_PATH_INFO *paths, UINT32 path_count,
                               const DISPLAYCONFIG_MODE_INFO *modes, UINT32 mode_count)
{
    AsbGpuDisplayMode message = {0};
    message.control.magic = ASB_GPU_CONTROL_MAGIC;
    message.control.version = ASB_GPU_CONTROL_VERSION;
    message.control.type = ASB_GPU_CONTROL_DISPLAY_MODE;
    for (UINT32 i = 0; i < path_count; ++i) {
        if (!(paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE) ||
            !is_appsandbox_display(&paths[i])) continue;
        if (!current_metal_mode(&paths[i], modes, mode_count, &message.mode)) return;
        break;
    }

    D3DKMT_ENUMADAPTERS2 enumeration = {0};
    if (D3DKMTEnumAdapters2(&enumeration) < 0 || !enumeration.NumAdapters) return;
    D3DKMT_ADAPTERINFO *adapters = calloc(enumeration.NumAdapters, sizeof(*adapters));
    if (!adapters) return;
    ULONG capacity = enumeration.NumAdapters;
    enumeration.pAdapters = adapters;
    if (D3DKMTEnumAdapters2(&enumeration) < 0 || enumeration.NumAdapters > capacity) {
        free(adapters);
        return;
    }
    for (ULONG i = 0; i < enumeration.NumAdapters; ++i) {
        D3DKMT_UMDFILENAMEINFO name = {0};
        name.Version = KMTUMDVERSION_DX12;
        D3DKMT_QUERYADAPTERINFO query = {0};
        query.hAdapter = adapters[i].hAdapter;
        query.Type = KMTQAITYPE_UMDRIVERNAME;
        query.pPrivateDriverData = &name;
        query.PrivateDriverDataSize = sizeof(name);
        if (D3DKMTQueryAdapterInfo(&query) >= 0) {
            const wchar_t *basename = wcsrchr(name.UmdFileName, L'\\');
            if (!_wcsicmp(basename ? basename + 1 : name.UmdFileName, L"asb_umd12.dll")) {
                D3DKMT_CREATEDEVICE create = {0};
                create.hAdapter = adapters[i].hAdapter;
                if (D3DKMTCreateDevice(&create) >= 0) {
                    D3DKMT_ESCAPE escape = {0};
                    escape.hAdapter = create.hAdapter;
                    escape.hDevice = create.hDevice;
                    escape.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
                    escape.PrivateDriverDataSize = sizeof(message);
                    AsbGpuDisplayMode request = message;
                    escape.pPrivateDriverData = &request;
                    D3DKMTEscape(&escape);
                    D3DKMT_DESTROYDEVICE destroy = {0};
                    destroy.hDevice = create.hDevice;
                    D3DKMTDestroyDevice(&destroy);
                }
            }
        }
        D3DKMT_CLOSEADAPTER close = {0};
        close.hAdapter = adapters[i].hAdapter;
        D3DKMTCloseAdapter(&close);
    }
    free(adapters);
}

static int update_hdr(const DISPLAYCONFIG_PATH_TARGET_INFO *target, int requested)
{
#if defined(NTDDI_WIN11_GA) && NTDDI_VERSION >= NTDDI_WIN11_GA
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 info = {0};
    info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2;
    info.header.size = sizeof(info);
    info.header.adapterId = target->adapterId;
    info.header.id = target->id;
    if (DisplayConfigGetDeviceInfo(&info.header) != ERROR_SUCCESS ||
        !info.highDynamicRangeSupported || info.advancedColorLimitedByPolicy) return -1;
    if (requested >= 0 && requested != (int)info.highDynamicRangeUserEnabled) {
        DISPLAYCONFIG_SET_HDR_STATE setting = {0};
        setting.header = info.header;
        setting.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_HDR_STATE;
        setting.header.size = sizeof(setting);
        setting.enableHdr = requested != 0;
        if (DisplayConfigSetDeviceInfo(&setting.header) != ERROR_SUCCESS ||
            DisplayConfigGetDeviceInfo(&info.header) != ERROR_SUCCESS) return -1;
    }
    return (int)info.highDynamicRangeUserEnabled;
#else
    UNREFERENCED_PARAMETER(target);
    UNREFERENCED_PARAMETER(requested);
    return -1;
#endif
}

static int update_displays(int requested_hdr, BOOL prune)
{
    HDESK original_desktop = GetThreadDesktop(GetCurrentThreadId());
    HDESK input_desktop = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    DISPLAYCONFIG_PATH_INFO *paths = NULL;
    DISPLAYCONFIG_MODE_INFO *modes = NULL;
    UINT32 path_count = 0, mode_count = 0;
    LONG result = ERROR_INSUFFICIENT_BUFFER;
    int hdr = -1;

    if (!input_desktop || !SetThreadDesktop(input_desktop)) {
        result = (LONG)GetLastError();
        goto done;
    }

    DWORD retry_ms = 50;
    for (int buffer_attempts = 0; buffer_attempts < 3;) {
        free(paths);
        free(modes);
        paths = NULL;
        modes = NULL;
        result = GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &path_count, &mode_count);
        if (result != ERROR_SUCCESS || !path_count) break;
        paths = calloc(path_count, sizeof(*paths));
        modes = calloc(mode_count ? mode_count : 1, sizeof(*modes));
        if (!paths || !modes) {
            result = ERROR_NOT_ENOUGH_MEMORY;
            break;
        }
        result = QueryDisplayConfig(QDC_ALL_PATHS, &path_count, paths,
                                    &mode_count, modes, NULL);
        if (result == ERROR_INSUFFICIENT_BUFFER) {
            buffer_attempts++;
            continue;
        }
        if (result != ERROR_GEN_FAILURE || retry_ms > 800) break;
        DWORD wait = WaitForSingleObject(g_display_stop, retry_ms);
        if (wait != WAIT_TIMEOUT) {
            result = wait == WAIT_OBJECT_0 ? ERROR_SUCCESS : (LONG)GetLastError();
            goto done;
        }
        retry_ms *= 2;
    }

    if (result == ERROR_SUCCESS && g_publish_metal_mode)
        publish_metal_mode(paths, path_count, modes, mode_count);

    if (result == ERROR_SUCCESS && paths && modes) {
        UINT32 kept = 0, active = 0;
        BOOL activate = FALSE;
        BOOL query_hdr = g_display_events[ASB_DISPLAY_HDR_ON] && WaitForSingleObject(g_display_stop, 0) == WAIT_TIMEOUT;
        for (UINT32 i = 0; i < path_count; i++) {
            BOOL is_active = (paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
            if (is_active) active++;
            BOOL candidate = prune && paths[i].targetInfo.targetAvailable;
            if (!candidate && !(query_hdr && is_active)) continue;
            if (!is_appsandbox_display(&paths[i])) continue;
            if (query_hdr && is_active) {
                hdr = update_hdr(&paths[i].targetInfo, requested_hdr);
                query_hdr = FALSE;
                if (!prune) break;
            }
            if (!candidate) continue;
            UINT32 j;
            for (j = 0; j < kept; j++) {
                if (paths[j].targetInfo.id == paths[i].targetInfo.id &&
                    paths[j].targetInfo.adapterId.LowPart == paths[i].targetInfo.adapterId.LowPart &&
                    paths[j].targetInfo.adapterId.HighPart == paths[i].targetInfo.adapterId.HighPart) break;
            }
            if (j < kept) continue;
            if (!is_active) {
                activate = TRUE;
                paths[i].flags |= DISPLAYCONFIG_PATH_ACTIVE;
            }
            paths[kept++] = paths[i];
        }
        if (kept && (activate || kept < active)) {
            POINTL origin = {0};
            BOOL have_origin = FALSE;
            for (UINT32 i = 0; i < kept; i++) {
                UINT32 index = paths[i].sourceInfo.modeInfoIdx;
                if (index == DISPLAYCONFIG_PATH_MODE_IDX_INVALID) continue;
                if (index >= mode_count || modes[index].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                    result = ERROR_INVALID_DATA;
                    goto done;
                }
                POINTL position = modes[index].sourceMode.position;
                if (!have_origin || (position.x == 0 && position.y == 0)) {
                    origin = position;
                    have_origin = TRUE;
                }
            }
            for (UINT32 i = 0; i < mode_count; i++) {
                if (modes[i].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                    modes[i].sourceMode.position.x -= origin.x;
                    modes[i].sourceMode.position.y -= origin.y;
                }
            }
            if (WaitForSingleObject(g_display_stop, 0) != WAIT_OBJECT_0)
                result = SetDisplayConfig(kept, paths, mode_count, modes,
                    SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE |
                    (activate ? SDC_ALLOW_CHANGES : 0));
        }
    }
done:
    if (g_display_events[ASB_DISPLAY_HDR_ON]) {
        if (hdr != 1) ResetEvent(g_display_events[ASB_DISPLAY_HDR_ON]);
        if (hdr != 0) ResetEvent(g_display_events[ASB_DISPLAY_HDR_OFF]);
        if (hdr >= 0) SetEvent(g_display_events[hdr ? ASB_DISPLAY_HDR_ON : ASB_DISPLAY_HDR_OFF]);
    }
    free(modes);
    free(paths);
    if (input_desktop) {
        SetThreadDesktop(original_desktop);
        CloseDesktop(input_desktop);
    }
    return (int)result;
}

static DWORD WINAPI display_worker(LPVOID parameter)
{
    HWND window = (HWND)parameter;
    HANDLE events[] = {g_display_stop, g_display_changed, g_display_events[ASB_DISPLAY_HDR_DISABLE],
                       g_display_events[ASB_DISPLAY_HDR_ENABLE]};
    DWORD count = events[2] ? ARRAYSIZE(events) : 2;
    DWORD result = ERROR_SUCCESS;
    DWORD timeout = INFINITE;
    for (;;) {
        DWORD wait = WaitForMultipleObjects(count, events, FALSE, timeout);
        BOOL refresh = wait == WAIT_TIMEOUT;
        if (!refresh && (wait == WAIT_OBJECT_0 || wait >= WAIT_OBJECT_0 + count)) break;
        int requested = refresh || wait == WAIT_OBJECT_0 + 1 ? -1 : wait == WAIT_OBJECT_0 + 3;
        result = (DWORD)update_displays(requested, g_prune_displays && !refresh);
        if (result != ERROR_SUCCESS) break;
        timeout = g_monitor_hdr && !refresh ? 1000 : INFINITE;
    }
    if (result != ERROR_SUCCESS) PostMessageW(window, WM_CLOSE, 0, 0);
    return result;
}

static LRESULT CALLBACK display_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_SETTINGCHANGE:
        if (g_monitor_hdr) SetEvent(g_display_changed);
        break;
    case WM_DISPLAYCHANGE:
    case WM_WTSSESSION_CHANGE:
        SetEvent(g_display_changed);
        return 0;
    case WM_DEVICECHANGE:
        if ((wparam == DBT_DEVICEARRIVAL || wparam == DBT_DEVICEREMOVECOMPLETE) &&
            lparam && ((DEV_BROADCAST_HDR *)lparam)->dbch_devicetype == DBT_DEVTYP_DEVICEINTERFACE)
            SetEvent(g_display_changed);
        return 0;
    case WM_CLOSE:
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

static int watch_hyperv_outputs(HANDLE stop_event, HANDLE parent)
{
    static const GUID monitor_interface =
        {0xe6f07b5f, 0xee97, 0x4a90, {0xb0, 0x76, 0x33, 0xf5, 0x7b, 0xf4, 0xea, 0xa7}};
    static const GUID display_adapter_interface =
        {0x5b45201d, 0xf2f2, 0x4f3b, {0x85, 0xbb, 0x30, 0xff, 0x1f, 0x95, 0x35, 0x99}};
    WNDCLASSW cls = {0};
    DEV_BROADCAST_DEVICEINTERFACE_W filter = {0};
    HWND window = NULL;
    HANDLE worker = NULL;
    HDEVNOTIFY notification = NULL, adapter_notification = NULL;
    BOOL session_notifications = FALSE;
    DWORD result = 1;
    MSG message;

    g_display_changed = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_display_stop = stop_event ? stop_event : CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_display_changed || !g_display_stop) goto done;
    cls.hInstance = GetModuleHandleW(NULL);
    cls.lpfnWndProc = display_window_proc;
    cls.lpszClassName = L"AppSandboxDisplayMonitor";
    if (!RegisterClassW(&cls)) goto done;
    window = CreateWindowExW(0, cls.lpszClassName, L"", WS_POPUP,
                            0, 0, 0, 0, NULL, NULL, cls.hInstance, NULL);
    if (!window) goto done;
    filter.dbcc_size = sizeof(filter);
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    filter.dbcc_classguid = monitor_interface;
    notification = RegisterDeviceNotificationW(window, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);
    session_notifications = WTSRegisterSessionNotification(window, NOTIFY_FOR_THIS_SESSION);
    if (!notification) goto done;
    if (g_monitor_hdr) {
        filter.dbcc_classguid = display_adapter_interface;
        adapter_notification = RegisterDeviceNotificationW(window, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);
        if (!adapter_notification) goto done;
    }
    worker = CreateThread(NULL, 0, display_worker, window, 0, NULL);
    if (!worker) goto done;
    SetEvent(g_display_changed);
    for (;;) {
        HANDLE events[] = {g_display_stop, parent};
        DWORD count = parent ? ARRAYSIZE(events) : 1;
        DWORD wait = MsgWaitForMultipleObjects(count, events, FALSE, INFINITE, QS_ALLINPUT);
        if (wait != WAIT_OBJECT_0 + count) break;
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) goto done;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
done:
    if (g_display_stop) SetEvent(g_display_stop);
    if (worker) {
        WaitForSingleObject(worker, INFINITE);
        GetExitCodeThread(worker, &result);
        CloseHandle(worker);
    }
    if (adapter_notification) UnregisterDeviceNotification(adapter_notification);
    if (notification) UnregisterDeviceNotification(notification);
    if (session_notifications) WTSUnRegisterSessionNotification(window);
    if (window && IsWindow(window)) DestroyWindow(window);
    if (g_display_stop) CloseHandle(g_display_stop);
    if (g_display_changed) CloseHandle(g_display_changed);
    return (int)result;
}

int wmain(int argc, wchar_t **argv)
{
    HANDLE stop_event = NULL;
    HANDLE parent = NULL;
    if (argc != 1) {
        if ((argc != 3 && argc != 4) || wcscmp(argv[1], L"--stop-event")) return ERROR_INVALID_PARAMETER;
        if (argc == 4) {
            if (!wcscmp(argv[3], L"--metal-display-mode") || !wcscmp(argv[3], L"--metal-display-mode-only")) {
                g_publish_metal_mode = TRUE;
                g_monitor_hdr = TRUE;
                g_prune_displays = !wcscmp(argv[3], L"--metal-display-mode");
            } else if (!wcscmp(argv[3], L"--monitor-hdr")) {
                g_monitor_hdr = TRUE;
            } else if (!wcscmp(argv[3], L"--monitor-hdr-only")) {
                g_monitor_hdr = TRUE;
                g_prune_displays = FALSE;
            } else {
                return ERROR_INVALID_PARAMETER;
            }
        }
        wchar_t *end;
        errno = 0;
        DWORD parent_id = wcstoul(argv[2], &end, 10);
        if (errno || !parent_id || end == argv[2] || *end != ':') return ERROR_INVALID_PARAMETER;
        parent = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, parent_id);
        if (!parent) return (int)GetLastError();
        UINT count = 0;
        DWORD error = ERROR_INVALID_PARAMETER;
        while (*end == ':' && count < ASB_DISPLAY_EVENT_COUNT) {
            wchar_t *start = end + 1;
            unsigned long long value = _wcstoui64(start, &end, 10);
            if (errno || !value || start == end || value != (ULONG_PTR)value) break;
            if (!DuplicateHandle(parent, (HANDLE)(ULONG_PTR)value, GetCurrentProcess(),
                                 &g_display_events[count], SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, 0)) {
                error = GetLastError();
                break;
            }
            ++count;
            if (!*end && (count == 1 || (g_monitor_hdr && count == ASB_DISPLAY_EVENT_COUNT)))
                error = ERROR_SUCCESS;
        }
        if (error != ERROR_SUCCESS) {
            for (UINT i = 0; i < count; ++i) CloseHandle(g_display_events[i]);
            CloseHandle(parent);
            return (int)error;
        }
        stop_event = g_display_events[ASB_DISPLAY_STOP];
    }
    int result = watch_hyperv_outputs(stop_event, parent);
    for (UINT i = 1; i < ASB_DISPLAY_EVENT_COUNT; ++i)
        if (g_display_events[i]) CloseHandle(g_display_events[i]);
    if (parent) CloseHandle(parent);
    return result;
}
