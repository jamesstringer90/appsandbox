#include <windows.h>
#include <sddl.h>
#include <dbt.h>
#include <wtsapi32.h>
#include <stdlib.h>
#include <errno.h>
#include <d3dkmthk.h>
#include "../transport/gpu-control.h"
#include "display_settings.h"
#include "../../src/core/protocol.h"

#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "advapi32.lib")

static HANDLE g_display_changed;
static HANDLE g_display_stop;
static BOOL g_publish_metal_mode;
static HANDLE g_display_events[ASB_DISPLAY_EVENT_COUNT];
static BOOL g_monitor_hdr;
static BOOL g_prune_displays = TRUE;

static BOOL is_appsandbox_display(const DISPLAYCONFIG_PATH_INFO *path, BOOL *native)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME target = {0};
    target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    target.header.size = sizeof(target);
    target.header.adapterId = path->targetInfo.adapterId;
    target.header.id = path->targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS ||
        _wcsicmp(target.monitorFriendlyDeviceName, L"AppSandboxVDD")) return FALSE;
    if (native) *native = target.flags.edidIdsValid && target.edidProductCodeId == DISPLAY_PV_PRODUCT_ID;
    return TRUE;
}

/* Try only an unambiguous fractional mode published for the existing
   ASB0003 source. Leave ordinary integer modes to ChangeDisplaySettingsEx. */
static DISPLAYCONFIG_RATIONAL window_timing(const DISPLAYCONFIG_PATH_INFO *path,
                                             const DEVMODEW *wanted, UINT alias)
{
    DISPLAYCONFIG_RATIONAL selected = {0};
    BOOL found = FALSE, paired = !alias;
    D3DKMT_OPENADAPTERFROMLUID open = {path->sourceInfo.adapterId};
    if (D3DKMTOpenAdapterFromLuid(&open) < 0) return selected;
    D3DKMT_GETDISPLAYMODELIST list = {open.hAdapter, path->sourceInfo.id};
    if (D3DKMTGetDisplayModeList(&list) >= 0 && list.ModeCount && list.ModeCount <= 65536) {
        UINT capacity = list.ModeCount;
        list.pModeList = calloc(capacity, sizeof(*list.pModeList));
        if (list.pModeList && D3DKMTGetDisplayModeList(&list) >= 0 && list.ModeCount <= capacity) {
            for (UINT i = 0; i < list.ModeCount; ++i) {
                const D3DKMT_DISPLAYMODE *m = &list.pModeList[i];
                UINT n = m->RefreshRate.Numerator, d = m->RefreshRate.Denominator;
                if (m->Width != wanted->dmPelsWidth || m->Height != wanted->dmPelsHeight ||
                    (m->IntegerRefreshRate != wanted->dmDisplayFrequency && m->IntegerRefreshRate != alias) ||
                    !d || !(n % d) || (UINT64)n * 1000u % d || !display_millihertz(n, d)) continue;
                if (selected.Denominator && (UINT64)selected.Numerator * d != (UINT64)n * selected.Denominator) {
                    selected.Denominator = 0;
                    break;
                }
                found |= m->IntegerRefreshRate == wanted->dmDisplayFrequency;
                paired |= m->IntegerRefreshRate == alias;
                selected.Numerator = n;
                selected.Denominator = d;
            }
        }
        free(list.pModeList);
    }
    D3DKMT_CLOSEADAPTER close = {open.hAdapter};
    D3DKMTCloseAdapter(&close);
    if (!found || !paired) selected.Denominator = 0;
    return selected;
}

typedef struct {
    DISPLAYCONFIG_PATH_INFO path;
    DISPLAYCONFIG_MODE_INFO modes[32];
    UINT32 count;
} WindowConfig;

static BOOL read_window_config(WindowConfig *cfg, const DISPLAYCONFIG_PATH_INFO *path,
                               const DEVMODEW *wanted, DISPLAYCONFIG_RATIONAL *rate)
{
    UINT32 paths = 1;
    cfg->count = ARRAYSIZE(cfg->modes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, &cfg->path, &cfg->count, cfg->modes, NULL) ||
        paths != 1) return FALSE;
    const DISPLAYCONFIG_PATH_SOURCE_INFO *src = &cfg->path.sourceInfo;
    const DISPLAYCONFIG_PATH_TARGET_INFO *dst = &cfg->path.targetInfo;
    if (src->id != path->sourceInfo.id || dst->id != path->targetInfo.id ||
        memcmp(&src->adapterId, &path->sourceInfo.adapterId, sizeof(LUID)) ||
        memcmp(&dst->adapterId, &path->targetInfo.adapterId, sizeof(LUID)) ||
        src->modeInfoIdx >= cfg->count || dst->modeInfoIdx >= cfg->count) return FALSE;
    const DISPLAYCONFIG_MODE_INFO *source = &cfg->modes[src->modeInfoIdx], *target = &cfg->modes[dst->modeInfoIdx];
    if (source->infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE || target->infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET ||
        source->sourceMode.width != wanted->dmPelsWidth || source->sourceMode.height != wanted->dmPelsHeight) return FALSE;
    *rate = target->targetMode.targetVideoSignalInfo.vSyncFreq;
    return rate->Denominator != 0;
}

static void select_fractional_window_mode(const DISPLAYCONFIG_PATH_INFO *path,
                                          const DEVMODEW *wanted, DISPLAYCONFIG_RATIONAL selected)
{
    WindowConfig before, after;
    DISPLAYCONFIG_RATIONAL rate;
    if (!selected.Denominator || !read_window_config(&before, path, wanted, &rate) ||
        (UINT64)rate.Numerator * selected.Denominator == (UINT64)selected.Numerator * rate.Denominator) return;
    DISPLAYCONFIG_PATH_INFO active = before.path;
    active.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    active.targetInfo.refreshRate = selected;
    active.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED;
    UINT flags = SDC_USE_SUPPLIED_DISPLAY_CONFIG;
    if (SetDisplayConfig(1, &active, before.count, before.modes, flags | SDC_VALIDATE)) return;
    if (SetDisplayConfig(1, &active, before.count, before.modes, flags | SDC_APPLY)) return;
    // A concurrent resize or display change invalidates the saved single-display layout.
    if (!read_window_config(&after, path, wanted, &rate)) return;
    if ((UINT64)rate.Numerator * selected.Denominator != (UINT64)selected.Numerator * rate.Denominator)
        SetDisplayConfig(1, &before.path, before.count, before.modes, flags | SDC_APPLY);
}

// The IDD publishes two raw timings during a custom resize. Keep 1080p
// available to Windows until the session can select the other timing.
static void select_window_mode(const DISPLAYCONFIG_PATH_INFO *path)
{
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {{DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
        sizeof(source), path->sourceInfo.adapterId, path->sourceInfo.id}};
    if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) return;

    LPCWSTR name = source.viewGdiDeviceName;
    DEVMODEW current = {.dmSize = sizeof(DEVMODEW)}, wanted = {0};
    if (!EnumDisplaySettingsExW(name, ENUM_CURRENT_SETTINGS, &current, 0)) return;
    UINT alias = 0;
    BOOL base = FALSE;
    for (DWORD i = 0; ; ++i) {
        DEVMODEW m = {.dmSize = sizeof(m)};
        if (!EnumDisplaySettingsExW(name, i, &m, EDS_RAWMODE)) break;
        if (i >= 3) return;
        if (m.dmPelsWidth == DISPLAY_PV_BASE_WIDTH && m.dmPelsHeight == DISPLAY_PV_BASE_HEIGHT &&
            m.dmDisplayFrequency == DISPLAY_PV_BASE_REFRESH) base = TRUE;
        else if (!wanted.dmSize) wanted = m;
        else {
            // Windows can expose one fractional timing as two integer rates.
            if (m.dmPelsWidth != wanted.dmPelsWidth || m.dmPelsHeight != wanted.dmPelsHeight) return;
            alias = m.dmDisplayFrequency;
        }
    }
    if (!base || !wanted.dmSize) return;

    DISPLAY_DEVICEW adapter = {sizeof(adapter)};
    for (DWORD i = 0; ; ++i) {
        if (!EnumDisplayDevicesW(NULL, i, &adapter, 0)) return;
        if (!_wcsicmp(adapter.DeviceName, name)) break;
    }
    if (_wcsicmp(adapter.DeviceString, L"App Sandbox Virtual Display Adapter")) return;
    BOOL same = wanted.dmPelsWidth == current.dmPelsWidth && wanted.dmPelsHeight == current.dmPelsHeight &&
        (wanted.dmDisplayFrequency == current.dmDisplayFrequency || alias == current.dmDisplayFrequency);
    DISPLAYCONFIG_RATIONAL timing = {0};
    if (alias || same) timing = window_timing(path, &wanted, alias);
    if (alias && !timing.Denominator) return;
    if (same) {
        select_fractional_window_mode(path, &wanted, timing);
        return;
    }
    // Permit only a timing published by this virtual adapter. Do not write
    // the registry, change another output or accept an arbitrary modeline.
    if (!(adapter.StateFlags & DISPLAY_DEVICE_UNSAFE_MODES_ON)) {
        if (ChangeDisplaySettingsExW(name, &current, NULL, CDS_ENABLE_UNSAFE_MODES, NULL)
            != DISP_CHANGE_SUCCESSFUL) return;
        SetEvent(g_display_changed);
        return;
    }
    if (ChangeDisplaySettingsExW(name, &wanted, NULL, CDS_TEST, NULL) == DISP_CHANGE_SUCCESSFUL)
        ChangeDisplaySettingsExW(name, &wanted, NULL, CDS_FULLSCREEN, NULL);
}

// Only ASB0003 uses in-place target mode changes. Windows can otherwise
// keep a smaller desktop and stretch it to the new signal resolution.
static void use_native_resolution(const DISPLAYCONFIG_PATH_INFO *paths, UINT32 count,
                                  const DISPLAYCONFIG_PATH_INFO *path)
{
    for (UINT32 i = 0; i < count; ++i)
        if (&paths[i] != path && (paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE)) return;

    DISPLAYCONFIG_SUPPORT_VIRTUAL_RESOLUTION setting = {{DISPLAYCONFIG_DEVICE_INFO_GET_SUPPORT_VIRTUAL_RESOLUTION,
        sizeof(setting), path->targetInfo.adapterId, path->targetInfo.id}};
    if (DisplayConfigGetDeviceInfo(&setting.header) != ERROR_SUCCESS) return;
    if (!setting.disableMonitorVirtualResolution) {
        setting.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_SUPPORT_VIRTUAL_RESOLUTION;
        setting.disableMonitorVirtualResolution = 1;
        if (DisplayConfigSetDeviceInfo(&setting.header) == ERROR_SUCCESS)
            SetEvent(g_display_changed);
        return;
    }
    select_window_mode(path);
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
            !is_appsandbox_display(&paths[i], NULL)) continue;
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
            BOOL native = FALSE;
            if (!is_appsandbox_display(&paths[i], &native)) continue;
            if (query_hdr && is_active) {
                hdr = update_hdr(&paths[i].targetInfo, requested_hdr);
                query_hdr = FALSE;
                if (native && !g_publish_metal_mode && requested_hdr < 0)
                    use_native_resolution(paths, path_count, &paths[i]);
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

// A session helper running as SYSTEM publishes its lifetime to the UMDF host.
// The read-only marker carries no data and is never persisted.
static HANDLE window_modes_ready(void)
{
    SECURITY_ATTRIBUTES sa = {sizeof(sa)};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;;GA;;;SY)(A;;GR;;;LS)(A;;GR;;;UD)(A;;GR;;;RC)", SDDL_REVISION_1,
        &sa.lpSecurityDescriptor, NULL)) return NULL;
    HANDLE marker = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READONLY, 0, 1, ASB_WINDOW_MODES_READY);
    LocalFree(sa.lpSecurityDescriptor);
    return marker;
}

static DWORD WINAPI display_worker(LPVOID parameter)
{
    HWND window = (HWND)parameter;
    HANDLE events[] = {g_display_stop, g_display_changed, g_display_events[ASB_DISPLAY_HDR_DISABLE],
                       g_display_events[ASB_DISPLAY_HDR_ENABLE]};
    DWORD count = events[2] ? ARRAYSIZE(events) : 2;
    DWORD result = ERROR_SUCCESS;
    DWORD timeout = INFINITE;
    HANDLE marker = NULL;
    for (;;) {
        DWORD wait = WaitForMultipleObjects(count, events, FALSE, timeout);
        BOOL refresh = wait == WAIT_TIMEOUT;
        if (!refresh && (wait == WAIT_OBJECT_0 || wait >= WAIT_OBJECT_0 + count)) break;
        int requested = refresh || wait == WAIT_OBJECT_0 + 1 ? -1 : wait == WAIT_OBJECT_0 + 3;
        result = (DWORD)update_displays(requested, g_prune_displays && !refresh);
        if (result != ERROR_SUCCESS) break;
        if (!marker && g_display_events[ASB_DISPLAY_HDR_ON] && !g_publish_metal_mode)
            marker = window_modes_ready();
        timeout = g_monitor_hdr && !refresh ? 1000 : INFINITE;
    }
    if (marker) CloseHandle(marker);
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
