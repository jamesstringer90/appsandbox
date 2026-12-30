/*
 * ui.c - Main window + WebView2 UI bridge.
 *
 * Thin UI shell: WebView2 hosting, JSON message dispatch, display windows,
 * tray icon. All VM orchestration is in asb_core.c (the core library).
 */

#include <winsock2.h>
#include "file_transfer.h"
#include "ui.h"
#include "asb_core.h"
#include "asb_events.h"
#include "agent_version.h"
#include "api_contract.h"
#include "api_json.h"
#include "headless.h"
#include "resource.h"
#include "hcs_vm.h"
#include "usb_device.h"
#include "snapshot.h"
#include "vm_display.h"
#include "vm_display_idd.h"
#include "viewer_options.h"
#include "vm_agent.h"
#include "webview2_bridge.h"
#include "prereq.h"
#include <dwmapi.h>
#include <commdlg.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <shlobj.h>
#include "../backend_win/data_dir.h"   /* App Sandbox data folder */

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

/* ---- UI-specific globals ---- */

static HWND g_hwnd_main = NULL;
static HINSTANCE g_hInstance = NULL;

/* Minimum window size */
static int g_rows_height, g_max_rows_height, g_user_rows_height, g_dialog_height;
static SIZE g_grid_size = {1280, 800};
static int g_list_width;
static BOOL g_sizing, g_restore_size;
static int g_before_dialog_height;

/* Display windows (indexed parallel to the library's VM array) */
static VmDisplay *g_displays[ASB_MAX_VMS];
static VmDisplayIdd *g_idd_displays[ASB_MAX_VMS];
static UINT64 g_display_vm_ids[ASB_MAX_VMS];
static unsigned g_core_subscription;
static LONG g_refresh_pending;
static int g_command_depth;
static BOOL g_grid_active;
static UINT64 g_grid_focus;
static BOOL g_grid_fullscreen;
static WINDOWPLACEMENT g_main_placement;
static LONG_PTR g_main_style;
static wchar_t *g_pending_grid;
static wchar_t *g_grid_status;
static wchar_t *g_vm_menu;
static HMENU g_grid_menu;
static UINT64 g_grid_menu_vm;
#define IDT_VIEWER_GRID 1
#define IDT_GRID_MENU 2
#define WM_CORE_CHANGED (WM_APP + 32)
#define WM_VM_MENU (WM_APP + 34)

/* Custom window messages */
#define WM_VM_STATE_CHANGED    (WM_APP + 1)
#define WM_VM_AGENT_STATUS     (WM_APP + 2)
#define WM_VM_AGENT_SHUTDOWN   (WM_APP + 3)
#define WM_VM_AGENT_GPUCOPY    (WM_APP + 4)
#define WM_VM_DISPLAY_CLOSED   (WM_APP + 5)
#define WM_VM_MONITOR_DETECTED (WM_APP + 6)
#define WM_VM_IDD_READY        (WM_APP + 7)
#define WM_VM_HYPERV_VIDEO_OFF (WM_APP + 12)
#define WM_VM_REMOVED          (WM_APP + 16)
#define WM_WEBVIEW2_LOG        (WM_APP + 10)
#define WM_TRAYICON            (WM_APP + 11)
#define WM_SHOW_ALERT          (WM_APP + 15)
#define WM_VM_SHUTDOWN_TIMEOUT (WM_APP + 9)
#define WM_PREREQ_DONE        (WM_APP + 17)
#define WM_DISK_SPACE         (WM_APP + 19)

/* Tray */
#define TRAY_CMD_SHOW          1
#define TRAY_CMD_EXIT          2
#define TRAY_CMD_GRID          3
#define TRAY_CMD_START_BASE    50
#define TRAY_CMD_CONNECT_BASE  100
#define TRAY_CMD_SHUTDOWN_BASE 200
#define TRAY_CMD_STOP_BASE     300

static NOTIFYICONDATAW g_nid;

/* UI thread ID for thread-safe log dispatch */
static DWORD g_ui_thread_id;

/* TRUE on Windows Home / Home N editions (Hyper-V not supported) */
static BOOL g_is_home_edition = FALSE;
static BOOL g_prereq_ok = FALSE;
static BOOL g_prereq_reboot_pending = FALSE;

static BOOL detect_home_edition(void)
{
    DWORD product_type = 0;
    if (GetProductInfo(10, 0, 0, 0, &product_type)) {
        switch (product_type) {
        case 0x00000065: /* PRODUCT_CORE */
        case 0x00000062: /* PRODUCT_CORE_N */
        case 0x00000064: /* PRODUCT_CORE_SINGLELANGUAGE */
        case 0x00000063: /* PRODUCT_CORE_COUNTRYSPECIFIC */
            return TRUE;
        }
    }
    return FALSE;
}

/* ---- Forward declarations ---- */

static LRESULT CALLBACK main_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static void send_vm_list(void);
static void send_full_state(void);
static void send_adapters(void);
static void send_templates(void);

/* ---- Safe display teardown ---- */

static void safe_destroy_rdp(int idx)
{
    if (idx >= 0 && idx < ASB_MAX_VMS && g_displays[idx]) {
        VmDisplay *d = g_displays[idx];
        g_displays[idx] = NULL;
        vm_display_disconnect(d);
        vm_display_destroy(d);
    }
}

static void safe_destroy_idd(int idx)
{
    if (idx >= 0 && idx < ASB_MAX_VMS && g_idd_displays[idx]) {
        VmDisplayIdd *d = g_idd_displays[idx];
        g_idd_displays[idx] = NULL;
        vm_display_idd_destroy(d);
    }
}

static void reconcile_displays(void)
{
    VmDisplay *rdp[ASB_MAX_VMS] = {0};
    VmDisplayIdd *idd[ASB_MAX_VMS] = {0};
    UINT64 ids[ASB_MAX_VMS] = {0};
    int i;
    if (g_grid_focus) {
        VmInstance *target = asb_find_vm_by_id(g_grid_focus);
        if (!target || !target->running) g_grid_focus = 0;
    }
    for (i = 0; i < ASB_MAX_VMS; ++i) {
        VmInstance *vm = asb_find_vm_by_id(g_display_vm_ids[i]);
        int idx = vm ? asb_vm_index((AsbVm)vm) : -1;
        if (idx < 0 || !vm->running) {
            safe_destroy_rdp(i);
            safe_destroy_idd(i);
        } else {
            rdp[idx] = g_displays[i];
            idd[idx] = g_idd_displays[i];
            ids[idx] = vm->unique_id;
        }
    }
    memcpy(g_displays, rdp, sizeof(rdp));
    memcpy(g_idd_displays, idd, sizeof(idd));
    memcpy(g_display_vm_ids, ids, sizeof(ids));
}

BOOL ui_command_active(void) { return g_command_depth != 0; }
void ui_refresh_from_core(void)
{
    if (g_hwnd_main && InterlockedCompareExchange(&g_refresh_pending, 1, 0) == 0)
        if (!PostMessageW(g_hwnd_main, WM_CORE_CHANGED, 0, 0))
            InterlockedExchange(&g_refresh_pending, 0);
}

/* ---- JSON state builders ---- */

static int query_disk_free_gb(const wchar_t *selected)
{
    wchar_t supplied[MAX_PATH], path[MAX_PATH + 1];
    ULARGE_INTEGER available;
    ULONGLONG gb;
    DWORD length, attrs;
    size_t i, len;

    if (!selected || !selected[0]) {
        asb_default_disk_directory(supplied, MAX_PATH);
    } else {
        if (wcslen(selected) >= MAX_PATH) return -1;
        wcscpy_s(supplied, MAX_PATH, selected);
    }
    len = wcslen(supplied);
    for (i = 0; i < len; i++) {
        if (supplied[i] == L'/') supplied[i] = L'\\';
        if (supplied[i] < 32 || wcschr(L"*?\"<>|", supplied[i]) ||
            (supplied[i] == L':' && i != 1))
            return -1;
    }
    if (!((len >= 3 && ((supplied[0] >= L'A' && supplied[0] <= L'Z') ||
                        (supplied[0] >= L'a' && supplied[0] <= L'z')) &&
                        supplied[1] == L':' && supplied[2] == L'\\') ||
          (len >= 5 && supplied[0] == L'\\' && supplied[1] == L'\\')))
        return -1;
    length = GetFullPathNameW(supplied, MAX_PATH, path, NULL);
    if (!length || length >= MAX_PATH) return -1;
    attrs = GetFileAttributesW(path);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        return -1;
    /* UNC volume queries require a trailing separator. */
    if (path[length - 1] != L'\\') {
        path[length++] = L'\\';
        path[length] = 0;
    }
    if (!GetDiskFreeSpaceExW(path, &available, NULL, NULL)) return -1;
    gb = available.QuadPart / (1024ULL * 1024 * 1024);
    return gb > INT_MAX ? INT_MAX : (int)gb;
}

static void send_disk_space(const wchar_t *json, BOOL query)
{
    size_t input_len = wcslen(json);
    wchar_t *path, *response;
    JsonBuilder jb;
    int request_id = 0, free_gb = -1;

    /* Preserve the requested path in the reply even when it exceeds MAX_PATH
       and is therefore rejected by the filesystem query. */
    const size_t extra = 256 + MAX_PATH * 2;
    if (input_len > (((size_t)-1) / sizeof(wchar_t) - extra) / 2) return;
    path = (wchar_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                               (input_len + 1) * sizeof(wchar_t));
    response = (wchar_t *)HeapAlloc(GetProcessHeap(), 0,
                                   (input_len * 2 + extra) * sizeof(wchar_t));
    if (!path || !response) {
        if (path) HeapFree(GetProcessHeap(), 0, path);
        if (response) HeapFree(GetProcessHeap(), 0, response);
        return;
    }
    if (json_get_string(json, L"path", path, input_len + 1) && query)
        free_gb = query_disk_free_gb(path);
    json_get_int(json, L"requestId", &request_id);
    jb_init(&jb, response, input_len * 2 + extra);
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"diskSpace");
    jb_string(&jb, L"path", path);
    jb_int(&jb, L"requestId", request_id);
    jb_int(&jb, L"freeGb", free_gb);
    if (query) asb_api_append_cached_images(&jb);
    jb_object_end(&jb);
    /* WebView2 is apartment-bound; deliver the response on the UI thread. */
    if (!PostMessageW(g_hwnd_main, WM_DISK_SPACE, 0, (LPARAM)response))
        HeapFree(GetProcessHeap(), 0, response);
    HeapFree(GetProcessHeap(), 0, path);
}

static DWORD WINAPI disk_space_thread(LPVOID param)
{
    wchar_t *json = (wchar_t *)param;
    send_disk_space(json, TRUE);
    free(json);
    return 0;
}

static void build_host_info_json(JsonBuilder *jb)
{
    MEMORYSTATUSEX ms;
    GpuList *gpu_list = asb_gpu_list();
    DWORD host_cores, host_ram_mb;
    DWORD vm_cores = 0, vm_ram_mb = 0, vm_hdd_gb = 0;
    wchar_t base_dir[MAX_PATH];
    int free_gb;
    int i, count = asb_vm_count();

    host_cores = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    host_ram_mb = (DWORD)(ms.ullTotalPhys / (1024 * 1024));

    for (i = 0; i < count; i++) {
        VmInstance *v = asb_vm_instance(asb_vm_get(i));
        if (v && v->running) { vm_cores += v->cpu_cores; vm_ram_mb += v->ram_mb; }
        if (v) vm_hdd_gb += v->hdd_gb;
    }

    asb_default_disk_directory(base_dir, MAX_PATH);
    free_gb = query_disk_free_gb(base_dir);

    asb_api_append_mcp_info(jb);
    jb_int(jb, L"hostCores", (int)host_cores);
    jb_int(jb, L"hostRamMb", (int)host_ram_mb);
    jb_int(jb, L"vmCores", (int)vm_cores);
    jb_int(jb, L"vmRamMb", (int)vm_ram_mb);
    jb_int(jb, L"freeGb", free_gb);
    jb_int(jb, L"vmHddGb", (int)vm_hdd_gb);
    jb_string(jb, L"defaultDiskDirectory", base_dir);
    jb_array_begin(jb, L"gpus");
    for (i = 0; gpu_list && i < gpu_list->count; i++) {
        if (i > 0) jb_append(jb, L",");
        jb_object_begin(jb);
        jb_string(jb, L"id", gpu_list->gpus[i].interface_path);
        jb_string(jb, L"name", gpu_list->gpus[i].name);
        jb_string(jb, L"location", gpu_list->gpus[i].location);
        jb_object_end(jb);
    }
    jb_array_end(jb);
}

static ULONGLONG get_file_size_bytes(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    ULARGE_INTEGER sz;
    if (!path || !path[0]) return 0;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    sz.LowPart = fad.nFileSizeLow;
    sz.HighPart = fad.nFileSizeHigh;
    return sz.QuadPart;
}

static void jb_size_gb(JsonBuilder *jb, const wchar_t *key, ULONGLONG bytes)
{
    wchar_t buf[32];
    double gb = (double)bytes / (1024.0 * 1024.0 * 1024.0);
    if (gb >= 10.0)
        swprintf_s(buf, 32, L"%.0f", gb);
    else
        swprintf_s(buf, 32, L"%.1f", gb);
    jb_string(jb, key, buf);
}

static void build_vm_json(JsonBuilder *jb, int i)
{
    wchar_t disk_directory[MAX_PATH];
    VmInstance *v = asb_vm_instance(asb_vm_get(i));
    SnapshotTree *st_ = asb_vm_snap_tree(asb_vm_get(i));
    if (!v || !st_) return;

    jb_object_begin(jb);
    wchar_t id[ASB_TEMPLATE_ID_TEXT_SIZE];
    asb_resource_id_format_w(v->unique_id,v->is_template,id);
    jb_string(jb, L"id", id);
    jb_string(jb, L"name", v->name);
    jb_string(jb, L"osType", asb_api_guest_os_type(v->os_type));
    jb_string(jb, L"osName", asb_api_guest_os_name(v->os_type));
    asb_vm_disk_directory(asb_vm_get(i), disk_directory, MAX_PATH);
    jb_string(jb, L"diskDirectory", disk_directory);
    jb_bool(jb, L"running", v->running);
    jb_bool(jb, L"starting", v->starting);
    jb_bool(jb, L"shuttingDown", v->shutdown_requested);
    jb_bool(jb, L"agentOnline", v->agent_online);
    jb_bool(jb, L"displayReady", v->idd_ready);
    jb_bool(jb, L"displayOpen", ui_display_is_open(v->unique_id));
    char version[ASB_AGENT_VERSION_TEXT_SIZE];
    wchar_t version_w[ASB_AGENT_VERSION_TEXT_SIZE];
    asb_agent_version_format((uint32_t)v->agent_version, version);
    swprintf_s(version_w, ARRAYSIZE(version_w), L"%S", version);
    jb_string(jb, L"agentVersion", version_w);
    jb_string(jb, L"diskResizeAgentError", v->disk_resize_supported ? L"" : L"" ASB_DISK_GROW_AGENT_ERROR);
    jb_int(jb, L"ramMb", (int)v->ram_mb);
    jb_int(jb, L"hddGb", (int)v->hdd_gb);
    jb_int(jb, L"cpuCores", (int)v->cpu_cores);
    jb_int(jb, L"gpuMode", v->gpu_mode);
    jb_string(jb, L"gpuId", v->gpu_id);
    jb_string(jb, L"gpuName", v->gpu_name);
    jb_int(jb, L"networkMode", v->network_mode);
    jb_string(jb, L"netAdapter", v->net_adapter);
    jb_bool(jb, L"isTemplate", v->is_template);
    if (v->is_template) {
        wchar_t template_id[ASB_TEMPLATE_ID_TEXT_SIZE];
        asb_template_id_format_w(v->unique_id,template_id);
        jb_string(jb,L"templateId",template_id);
    }
    jb_bool(jb, L"hypervVideoOff", v->hyperv_video_off);
    jb_bool(jb, L"buildingVhdx", v->building_vhdx);
    jb_bool(jb, L"vhdxStaging", v->vhdx_staging);
    jb_int(jb, L"vhdxProgress", v->vhdx_progress);
    jb_string(jb, L"imageStage", asb_api_image_stage(v->building_vhdx, v->vhdx_step));
    jb_int(jb, L"downloadKbps", v->download_kbps);
    jb_int(jb, L"downloadEta", v->download_eta);
    jb_bool(jb, L"installComplete", v->install_complete);
    jb_bool(jb, L"sshEnabled", v->ssh_enabled);
    jb_int(jb, L"sshPort", (int)v->ssh_port);
    jb_int(jb, L"sshState", (v->ssh_key_deployed && v->ssh_state == 2) ? 4 : v->ssh_state);
    jb_bool(jb, L"sshDeployKey", v->ssh_deploy_key);
    jb_bool(jb, L"sshKeyDeployed", v->ssh_key_deployed);

    /* Snapshot tree */
    {
        int s, b;
        int cur_snap, cur_branch;
        snapshot_find_current(st_, v->vhdx_path, &cur_snap, &cur_branch);

        jb_int(jb, L"snapCurrent", cur_snap);
        jb_int(jb, L"snapCurrentBranch", cur_branch);
        jb_bool(jb, L"hasSnapshots", st_->base_vhdx[0] != L'\0');

        {
            ULONGLONG base_size = get_file_size_bytes(st_->base_vhdx);

            /* Base branches */
            jb_array_begin(jb, L"baseBranches");
            for (b = 0; b < st_->base_branch_count; b++) {
                FILETIME bft;
                if (!st_->base_branches[b].valid) continue;
                if (b > 0) jb_append(jb, L",");
                jb_object_begin(jb);
                jb_string(jb, L"name", st_->base_branches[b].friendly_name);
                if (snapshot_get_branch_time(st_, -2, b, &bft)) {
                    FILETIME lft; SYSTEMTIME st;
                    wchar_t db[64];
                    FileTimeToLocalFileTime(&bft, &lft);
                    FileTimeToSystemTime(&lft, &st);
                    swprintf_s(db, 64, L"%04d-%02d-%02d %02d:%02d",
                        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
                    jb_string(jb, L"date", db);
                }
                jb_size_gb(jb, L"sizeGb", base_size + get_file_size_bytes(st_->base_branches[b].vhdx_path));
                jb_object_end(jb);
            }
            jb_array_end(jb);

            /* Snapshots */
            jb_array_begin(jb, L"snapshots");
            for (s = 0; s < st_->count; s++) {
                FILETIME local_ft;
                SYSTEMTIME sys_t;
                wchar_t date_buf[64];
                if (!st_->nodes[s].valid) continue;
                FileTimeToLocalFileTime(&st_->nodes[s].created, &local_ft);
                FileTimeToSystemTime(&local_ft, &sys_t);
                swprintf_s(date_buf, 64, L"%04d-%02d-%02d %02d:%02d",
                    sys_t.wYear, sys_t.wMonth, sys_t.wDay, sys_t.wHour, sys_t.wMinute);
                if (s > 0) jb_append(jb, L",");
                jb_object_begin(jb);
                jb_string(jb, L"name", st_->nodes[s].name);
                jb_string(jb, L"date", date_buf);

                {
                    ULONGLONG snap_size = get_file_size_bytes(st_->nodes[s].snap_vhdx);
                    jb_array_begin(jb, L"branches");
                    for (b = 0; b < st_->nodes[s].branch_count; b++) {
                        FILETIME bft;
                        if (!st_->nodes[s].branches[b].valid) continue;
                        if (b > 0) jb_append(jb, L",");
                        jb_object_begin(jb);
                        jb_string(jb, L"name", st_->nodes[s].branches[b].friendly_name);
                        if (snapshot_get_branch_time(st_, s, b, &bft)) {
                            FILETIME lft; SYSTEMTIME bst;
                            wchar_t db[64];
                            FileTimeToLocalFileTime(&bft, &lft);
                            FileTimeToSystemTime(&lft, &bst);
                            swprintf_s(db, 64, L"%04d-%02d-%02d %02d:%02d",
                                bst.wYear, bst.wMonth, bst.wDay, bst.wHour, bst.wMinute);
                            jb_string(jb, L"date", db);
                        }
                        jb_size_gb(jb, L"sizeGb", base_size + snap_size + get_file_size_bytes(st_->nodes[s].branches[b].vhdx_path));
                        jb_object_end(jb);
                    }
                    jb_array_end(jb);
                }

                jb_object_end(jb);
            }
            jb_array_end(jb);
        }
    }

    jb_object_end(jb);
}

static void send_vm_list(void)
{
    wchar_t buf[131072];
    JsonBuilder jb;
    int i, count = asb_vm_count();

    jb_init(&jb, buf, ARRAYSIZE(buf));
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"vmListChanged");

    jb_array_begin(&jb, L"vms");
    for (i = 0; i < count; i++) {
        if (i > 0) jb_append(&jb, L",");
        build_vm_json(&jb, i);
    }
    jb_array_end(&jb);

    {
        wchar_t hi_buf[32768];
        JsonBuilder hi;
        jb_init(&hi, hi_buf, ARRAYSIZE(hi_buf));
        jb_object_begin(&hi);
        build_host_info_json(&hi);
        jb_object_end(&hi);
        if (jb.count > 0) jb_append(&jb, L",");
        jb_append(&jb, L"\"hostInfo\":");
        jb_append(&jb, hi_buf);
        jb.count++;
    }

    jb_object_end(&jb);
    webview2_post(buf);
}

static void send_host_info(void)
{
    wchar_t buf[32768];
    JsonBuilder jb;
    jb_init(&jb, buf, ARRAYSIZE(buf));
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"hostInfo");
    build_host_info_json(&jb);
    jb_object_end(&jb);
    webview2_post(buf);
}

static void send_adapters(void)
{
    wchar_t buf[32768];
    JsonBuilder jb;
    jb_init(&jb, buf, ARRAYSIZE(buf));
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"adapters");
    asb_api_append_network_choices(&jb);
    jb_object_end(&jb);
    webview2_post(buf);
}

static void send_templates(void)
{
    wchar_t buf[8192];
    JsonBuilder jb;
    int i, count = asb_template_count();

    jb_init(&jb, buf, 8192);
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"templates");
    jb_array_begin(&jb, L"templates");
    for (i = 0; i < count; i++) {
        if (i > 0) jb_append(&jb, L",");
        jb_object_begin(&jb);
        wchar_t template_id[ASB_TEMPLATE_ID_TEXT_SIZE];
        asb_template_id_format_w(asb_template_id(i),template_id);
        jb_string(&jb,L"id",template_id);
        jb_string(&jb, L"name", asb_template_name(i));
        jb_string(&jb, L"osType", asb_api_guest_os_type(asb_template_os_type(i)));
        jb_string(&jb, L"osName", asb_api_guest_os_name(asb_template_os_type(i)));
        jb_int(&jb, L"hddGb", (int)asb_template_hdd_gb(i));
        jb_object_end(&jb);
    }
    jb_array_end(&jb);
    jb_object_end(&jb);
    webview2_post(buf);
}

static int CALLBACK disk_folder_browse_callback(HWND hwnd, UINT message, LPARAM lp, LPARAM data)
{
    (void)lp;
    if (message == BFFM_INITIALIZED && data)
        SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, data);
    return 0;
}

/* ---- Named setups (data folders), see backend_win/data_dir.h ---- */

static void send_setups(const wchar_t *error)
{
    static wchar_t buf[65536];
    AsbSetup list[ASB_MAX_SETUPS];
    int count = asb_setups_list(list, ASB_MAX_SETUPS);
    int active = asb_setups_active(list, count), i;
    JsonBuilder jb;

    jb_init(&jb, buf, ARRAYSIZE(buf));
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"setups");
    if (error) jb_string(&jb, L"error", error);
    jb_array_begin(&jb, L"items");
    for (i = 0; i < count; i++) {
        int vm_count = 0, template_count = 0;
        wchar_t names[400];
        asb_setup_summary(list[i].path, &vm_count, &template_count, names, ARRAYSIZE(names));
        if (i) jb_append(&jb, L",");
        jb_object_begin(&jb);
        jb_string(&jb, L"name", list[i].name);
        jb_string(&jb, L"path", list[i].path);
        jb_int(&jb, L"vmCount", vm_count);
        jb_int(&jb, L"templateCount", template_count);
        jb_string(&jb, L"vmNames", names);
        jb_bool(&jb, L"active", i == active);
        jb_bool(&jb, L"exists", GetFileAttributesW(list[i].path) != INVALID_FILE_ATTRIBUTES);
        jb_object_end(&jb);
    }
    jb_array_end(&jb);
    jb_object_end(&jb);
    webview2_post(buf);
}

/* Switch to a setup: only with every VM stopped, then restart the app so the
   core reloads everything from the other folder. Returns an error or NULL. */
static const wchar_t *switch_setup(const wchar_t *name)
{
    AsbSetup list[ASB_MAX_SETUPS];
    int count = asb_setups_list(list, ASB_MAX_SETUPS), idx = -1, i;
    const wchar_t *error;

    for (i = 0; i < count; i++)
        if (_wcsicmp(list[i].name, name) == 0) idx = i;
    if (idx < 0) return L"That setup no longer exists.";
    if (idx == asb_setups_active(list, count)) return NULL;
    for (i = 0; i < asb_vm_count(); i++) {
        VmInstance *v = asb_vm_instance(asb_vm_get(i));
        if (v && (v->running || v->starting || v->building_vhdx))
            return L"Stop all VMs, and wait for any VM that is still being built, before switching setups.";
    }
    error = asb_data_dir_validate(list[idx].path);
    if (error) return error;
    if (asb_data_dir_store(list[idx].path) != ERROR_SUCCESS)
        return L"Could not save the setting to the registry.";
    if (!asb_relaunch_after_exit())
        ui_log(L"Switched setup to \"%s\". Start App Sandbox again to load it.", list[idx].name);
    else
        ui_log(L"Switching to setup \"%s\" - App Sandbox is restarting...", list[idx].name);
    /* Close after this message handler returns. */
    PostMessageW(g_hwnd_main, WM_CLOSE, 0, 0);
    return NULL;
}

static void send_full_state(void)
{
    wchar_t buf[131072];
    JsonBuilder jb;
    int i, count;

    jb_init(&jb, buf, ARRAYSIZE(buf));
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"fullState");

    count = asb_vm_count();
    jb_array_begin(&jb, L"vms");
    for (i = 0; i < count; i++) {
        if (i > 0) jb_append(&jb, L",");
        build_vm_json(&jb, i);
    }
    jb_array_end(&jb);

    /* Host info */
    {
        wchar_t hi[32768];
        JsonBuilder hj;
        jb_init(&hj, hi, ARRAYSIZE(hi));
        jb_object_begin(&hj);
        build_host_info_json(&hj);
        jb_object_end(&hj);
        if (jb.count > 0) jb_append(&jb, L",");
        jb_append(&jb, L"\"hostInfo\":");
        jb_append(&jb, hi);
        jb.count++;
    }

    /* Templates */
    {
        int tc = asb_template_count();
        jb_array_begin(&jb, L"templates");
        for (i = 0; i < tc; i++) {
            if (i > 0) jb_append(&jb, L",");
            jb_object_begin(&jb);
            wchar_t template_id[ASB_TEMPLATE_ID_TEXT_SIZE];
            asb_template_id_format_w(asb_template_id(i),template_id);
            jb_string(&jb,L"id",template_id);
            jb_string(&jb, L"name", asb_template_name(i));
            jb_string(&jb, L"osType", asb_api_guest_os_type(asb_template_os_type(i)));
            jb_string(&jb, L"osName", asb_api_guest_os_name(asb_template_os_type(i)));
            jb_int(&jb, L"hddGb", (int)asb_template_hdd_gb(i));
            jb_object_end(&jb);
        }
        jb_array_end(&jb);
    }

    asb_api_append_network_choices(&jb);
    jb_object_end(&jb);
    webview2_post(buf);
}

/* ---- UI logging ---- */

static void ui_log_post(const wchar_t *msg)
{
    wchar_t json[8192];
    JsonBuilder jb;
    jb_init(&jb, json, 8192);
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"log");
    jb_string(&jb, L"message", msg);
    jb_object_end(&jb);
    webview2_post(json);
}

static void ui_show_alert(const wchar_t *message)
{
    if (GetCurrentThreadId() == g_ui_thread_id) {
        wchar_t buf[1024];
        swprintf_s(buf, 1024, L"{\"type\":\"alert\",\"message\":\"%s\"}", message);
        webview2_post(buf);
    } else if (g_hwnd_main) {
        size_t len = wcslen(message) + 1;
        wchar_t *copy = (wchar_t *)malloc(len * sizeof(wchar_t));
        if (copy) {
            wcscpy_s(copy, len, message);
            PostMessageW(g_hwnd_main, WM_SHOW_ALERT, 0, (LPARAM)copy);
        }
    }
}

static void send_vm_edit_result(const wchar_t *json, const wchar_t *error)
{
    int request_id = 0;
    wchar_t reply[1024];
    JsonBuilder jb;
    json_get_int(json, L"requestId", &request_id);
    jb_init(&jb, reply, ARRAYSIZE(reply));
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"vmEditResult");
    jb_int(&jb, L"requestId", request_id);
    jb_string(&jb, L"error", error ? error : L"");
    jb_object_end(&jb);
    webview2_post(reply);
}

static BOOL usb_storage(AsbVmId id)
{
    for (int i = 0; i < asb_vm_count(); ++i) {
        VmInstance *vm = asb_vm_instance(asb_vm_get(i));
        if (!vm || !vm->running || (id && vm->unique_id != id)) continue;
        BOOL storage = FALSE;
        if (hcs_get_usb(vm, NULL, &storage) == -1 || storage) return TRUE;
    }
    return FALSE;
}

static void shutdown_warning(wchar_t *warning, BOOL transfers, BOOL storage, BOOL downloading)
{
    char text[ASB_SHUTDOWN_WARNING_SIZE];
    asb_shutdown_warning(text, transfers, storage, downloading);
    MultiByteToWideChar(CP_UTF8, 0, text, -1, warning, ASB_SHUTDOWN_WARNING_SIZE);
}

static BOOL stop_confirmed(const VmInstance *vm, const wchar_t *json, BOOL force)
{
    BOOL check = FALSE, transfers_confirmed = FALSE, storage_confirmed = FALSE;
    json_get_bool(json, L"checkOnly", &check);
    json_get_bool(json, L"fileTransfersConfirmed", &transfers_confirmed);
    json_get_bool(json, L"usbStorageConfirmed", &storage_confirmed);
    BOOL transfers = asb_file_pending(vm->unique_id);
    BOOL storage = usb_storage(vm->unique_id);
    if (!check && (!transfers || transfers_confirmed) && (!storage || storage_confirmed)) return TRUE;
    wchar_t reply[640], id[ASB_TEMPLATE_ID_TEXT_SIZE], warning[ASB_SHUTDOWN_WARNING_SIZE];
    shutdown_warning(warning, transfers, storage, FALSE);
    JsonBuilder jb;
    asb_resource_id_format_w(vm->unique_id,vm->is_template,id);
    jb_init(&jb,reply,ARRAYSIZE(reply));
    jb_object_begin(&jb);
    jb_string(&jb,L"type",L"stopCheck");
    jb_string(&jb,L"vmId",id);
    jb_bool(&jb,L"force",force);
    jb_bool(&jb,L"transfersPending",transfers);
    jb_bool(&jb,L"usbStorage",storage);
    jb_string(&jb,L"warning",warning);
    jb_object_end(&jb);
    webview2_post(reply);
    return FALSE;
}

/* ---- Display connections ---- */

/* Linux / legacy display path: connects to vmwp.exe's Basic Session named
   pipe (\\.\pipe\<vm-name>.BasicSession) and renders via MsRdpClient10
   ActiveX. Reads the synthetic Hyper-V Video adapter framebuffer — works
   for any guest from BIOS / GRUB onward, no guest cooperation required.
   Used as a side-debug window during install: while cloud-init is still
   bringing up the desktop and our IDD agent isn't up yet, this is the
   only way to see what the VM is actually doing. Coexists with IDD —
   they render from independent sources so both can stay open. */
static void do_connect_rdp(int idx)
{
    VmInstance *v;
    wchar_t pipe[300];
    int tries;
    if (idx < 0 || idx >= asb_vm_count()) return;
    v = asb_vm_instance(asb_vm_get(idx));
    if (!v || !v->running) { ui_log(L"VM \"%s\" is not running.", v ? v->name : L"?"); return; }
    if (g_displays[idx] && vm_display_is_open(g_displays[idx])) {
        ui_log(L"RDP display already open."); return;
    }
    safe_destroy_rdp(idx);

    /* vmwp.exe creates the pipe a couple of seconds after the VM starts;
       poll briefly so the first Connect click doesn't race the worker. */
    swprintf_s(pipe, 300, L"\\\\.\\pipe\\%s.BasicSession", v->name);
    for (tries = 0; tries < 50; tries++) {
        if (WaitNamedPipeW(pipe, 0)) break;
        {
            DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_SEM_TIMEOUT) break;
        }
        Sleep(100);
    }

    ui_log(L"Opening RDP basic-session display for \"%s\"...", v->name);
    g_display_vm_ids[idx] = v->unique_id;
    g_displays[idx] = vm_display_create(v, g_hInstance, g_hwnd_main);
    if (!g_displays[idx]) ui_log(L"Error: Failed to create RDP display window.");
}

static void do_connect_idd(int idx, const VmDisplayGrid *grid)
{
    VmInstance *v;
    if (idx < 0 || idx >= asb_vm_count()) return;
    v = asb_vm_instance(asb_vm_get(idx));
    if (!v || !v->running) { ui_log(L"VM \"%s\" is not running.", v ? v->name : L"?"); return; }
    if (g_idd_displays[idx] && vm_display_idd_is_active(g_idd_displays[idx])) {
        if (grid) vm_display_idd_set_grid(g_idd_displays[idx],grid);
        else if (!v->shutdown_requested) vm_display_idd_focus(g_idd_displays[idx]);
        return;
    }
    if (v->shutdown_requested) return;
    safe_destroy_idd(idx);
    ui_log(L"Opening IDD display for \"%s\"...", v->name);
    g_display_vm_ids[idx] = v->unique_id;
    g_idd_displays[idx] = vm_display_idd_create(v, g_hInstance, g_hwnd_main, grid);
    if (!g_idd_displays[idx]) ui_log(L"Error: Failed to create IDD display window.");
}

/* User-initiated Connect: open BOTH the IDD display and the RDP
   basic-session display side-by-side.
     - IDD renders the in-VM agent's captured framebuffer (Windows: VDD,
       Linux: appsandbox-display via vsock :2). Empty until the agent
       comes online.
     - RDP renders the Hyper-V Video adapter framebuffer via vmwp.exe's
       BasicSession named pipe. Works from BIOS / GRUB onward, no guest
       cooperation needed. Crucial for debugging install / first boot —
       you can watch cloud-init, kernel messages, GDM coming up.
   Both windows are independent; either can be closed manually. The
   automatic RDP -> IDD switching handlers (WM_VM_AGENT_ONLINE,
   WM_VM_HYPERV_VIDEO_OFF) keep using the per-display functions so they
   can close one without re-opening the other. */
static void do_connect_vm(int idx)
{
    VmInstance *vm;
    reconcile_displays();
    if (idx < 0 || idx >= asb_vm_count()) return;
    vm = asb_vm_instance(asb_vm_get(idx));
    if (!vm || !vm->running || vm->is_template) return;
    asb_vm_set_display_suppressed((AsbVm)vm, FALSE);
    /* Direct ISO->VHDX flow boots straight into the configured rootfs with
       IDD live from the start, so the RDP fallback window is no longer
       needed. do_connect_rdp() + vm_display.c stay on disk as reference
       for the RDP-over-named-pipe pattern but are no longer invoked.
       The g_displays[]/safe_destroy_rdp cleanup paths remain inert
       because nothing populates the slots. */
    if (g_grid_active) {
        g_grid_focus=vm->unique_id;
        if (IsIconic(g_hwnd_main)) ShowWindow(g_hwnd_main,SW_RESTORE);
        SetForegroundWindow(g_hwnd_main);
        wchar_t id[ASB_VM_ID_TEXT_SIZE], message[96];
        asb_vm_id_format_w(vm->unique_id,id);
        swprintf_s(message,ARRAYSIZE(message),L"{\"type\":\"gridOpen\",\"vmId\":\"%ls\"}",id);
        webview2_post(message);
    } else do_connect_idd(idx, NULL);
}

static VmDisplayIdd *viewer_for_vm(UINT64 id)
{
    for (int i=0;i<ASB_MAX_VMS;++i)
        if (g_display_vm_ids[i]==id && g_idd_displays[i]) return g_idd_displays[i];
    return NULL;
}

BOOL ui_display_is_open(UINT64 id)
{
    return vm_display_idd_is_open(viewer_for_vm(id));
}
BOOL ui_display_open(UINT64 id)
{
    VmInstance *vm = asb_find_vm_by_id(id);
    if (!vm || !vm->running || vm->is_template) return FALSE;
    do_connect_vm(asb_vm_index((AsbVm)vm));
    return g_grid_active || vm_display_idd_is_active(viewer_for_vm(id));
}
BOOL ui_display_is_fullscreen(UINT64 id)
{
    return vm_display_idd_is_fullscreen(viewer_for_vm(id));
}
BOOL ui_display_set_fullscreen(UINT64 id,BOOL enabled)
{
    return vm_display_idd_set_fullscreen(viewer_for_vm(id),enabled);
}
void ui_display_close(UINT64 id)
{
    int i;
    asb_vm_set_display_suppressed((AsbVm)asb_find_vm_by_id(id), TRUE);
    for (i = 0; i < ASB_MAX_VMS; ++i) {
        if (g_display_vm_ids[i] != id) continue;
        safe_destroy_rdp(i);
        safe_destroy_idd(i);
        g_display_vm_ids[i] = 0;
    }
    asb_events_changed();
}

BOOL ui_make_borderless(HWND hwnd,WINDOWPLACEMENT *placement,LONG_PTR *style)
{
    placement->length=sizeof(*placement);
    if (!GetWindowPlacement(hwnd,placement)) return FALSE;
    *style=GetWindowLongPtrW(hwnd,GWL_STYLE);
    SetWindowLongPtrW(hwnd,GWL_STYLE,(*style & ~(WS_OVERLAPPEDWINDOW|WS_MAXIMIZE|WS_MINIMIZE))|WS_POPUP);
    return TRUE;
}

void ui_restore_window(HWND hwnd,const WINDOWPLACEMENT *placement,LONG_PTR style)
{
    SetWindowLongPtrW(hwnd,GWL_STYLE,style);
    SetWindowPlacement(hwnd,placement);
    SetWindowPos(hwnd,NULL,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
}

BOOL ui_fit_fullscreen(HWND hwnd,HMONITOR target)
{
    MONITORINFO monitor={sizeof(monitor)};
    if (!GetMonitorInfoW(target,&monitor)) return FALSE;
    return SetWindowPos(hwnd,NULL,monitor.rcMonitor.left,monitor.rcMonitor.top,
        monitor.rcMonitor.right-monitor.rcMonitor.left,monitor.rcMonitor.bottom-monitor.rcMonitor.top,
        SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
}

static void fit_main_window(void)
{
    HWND hwnd = g_hwnd_main;
    if (!hwnd || g_grid_fullscreen || g_sizing || IsIconic(hwnd) || IsZoomed(hwnd)) return;
    RECT frame, client;
    MONITORINFO info = {sizeof(info)};
    if (!GetWindowRect(hwnd, &frame) || !GetClientRect(hwnd, &client) ||
        !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) return;
    int dpi = GetDpiForWindow(hwnd);
    int border = frame.bottom - frame.top - client.bottom;
    int height = g_grid_active ? g_grid_size.cy : g_rows_height;
    if (!g_grid_active && g_max_rows_height && g_user_rows_height)
        height = min(g_user_rows_height, g_max_rows_height);
    int width = frame.right - frame.left;
    if (!height && !g_dialog_height) return;
    if (g_grid_active || g_list_width) {
        int cx = g_grid_active ? g_grid_size.cx : g_list_width;
        width = min(MulDiv(cx, dpi, 96) + width - client.right, info.rcWork.right - info.rcWork.left);
        if (!g_grid_active) g_list_width = 0;
    }
    if (g_dialog_height) {
        if (!g_before_dialog_height) g_before_dialog_height = MulDiv(client.bottom, 96, dpi);
        height = max(height, max(g_dialog_height, g_before_dialog_height));
    }
    int target = min(MulDiv(height, dpi, 96) + border, info.rcWork.bottom - info.rcWork.top);
    if (width != frame.right - frame.left || target != frame.bottom - frame.top)
        SetWindowPos(hwnd, NULL, 0, 0, width, target, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static BOOL set_grid_fullscreen(HMONITOR target)
{
    if (!target) {
        if (!g_grid_fullscreen) return TRUE;
        g_grid_fullscreen=FALSE;
        ui_restore_window(g_hwnd_main,&g_main_placement,g_main_style);
        if (g_grid_active) fit_main_window();
    } else {
        if (!g_grid_fullscreen && !ui_make_borderless(g_hwnd_main,&g_main_placement,&g_main_style)) return FALSE;
        if (!ui_fit_fullscreen(g_hwnd_main,target)) {
            if (!g_grid_fullscreen) ui_restore_window(g_hwnd_main,&g_main_placement,g_main_style);
            return FALSE;
        }
        g_grid_fullscreen=TRUE;
    }
    webview2_post(g_grid_fullscreen ? L"{\"type\":\"gridWindowState\",\"fullscreen\":true}" :
        L"{\"type\":\"gridWindowState\",\"fullscreen\":false}");
    return TRUE;
}

static void exit_viewer_grid(void)
{
    if (!g_grid_active) return;
    g_grid_active=FALSE;
    g_grid_focus=0;
    free(g_grid_status);
    g_grid_status=NULL;
    for (int i=0;i<ASB_MAX_VMS;++i)
        vm_display_idd_request_close(g_idd_displays[i]);
    for (int i=0;i<ASB_MAX_VMS;++i) {
        if (g_idd_displays[i]) ui_display_close(g_display_vm_ids[i]);
    }
    set_grid_fullscreen(NULL);
    fit_main_window();
}

BOOL ui_grid_active(void)
{
    return g_grid_active;
}

const wchar_t *ui_grid_status(void)
{
    return g_grid_status;
}

HMONITOR ui_grid_monitor(void)
{
    if (!g_grid_fullscreen || !IsWindowVisible(g_hwnd_main) || IsIconic(g_hwnd_main)) return NULL;
    return MonitorFromWindow(g_hwnd_main,MONITOR_DEFAULTTONULL);
}

BOOL ui_show_grid(HMONITOR target,UINT64 expanded)
{
    if (!webview2_is_ready() || g_pending_grid) return FALSE;
    if (IsIconic(g_hwnd_main)) ShowWindow(g_hwnd_main,SW_RESTORE);
    else if (!IsWindowVisible(g_hwnd_main)) ShowWindow(g_hwnd_main,SW_SHOW);
    RECT client;
    int list_width = !g_grid_active && !IsZoomed(g_hwnd_main) && GetClientRect(g_hwnd_main, &client)
        ? MulDiv(client.right, 96, GetDpiForWindow(g_hwnd_main)) : 0;
    if (!set_grid_fullscreen(target)) return FALSE;
    if (!g_grid_active) g_list_width = list_width;
    g_grid_active=TRUE;
    SetForegroundWindow(g_hwnd_main);
    wchar_t id[ASB_VM_ID_TEXT_SIZE]=L"all",message[96];
    if (expanded) asb_vm_id_format_w(expanded,id);
    swprintf_s(message,ARRAYSIZE(message),L"{\"type\":\"gridOpen\",\"expandedVmId\":\"%ls\"}",id);
    webview2_post(message);
    return TRUE;
}

static BOOL json_vm_index(const wchar_t *json, int *idx)
{
    wchar_t id[ASB_TEMPLATE_ID_TEXT_SIZE];
    BOOL template_resource=json_has_key(json,L"templateId");
    if (template_resource && json_has_key(json,L"vmId")) return FALSE;
    if (!json_get_string(json,template_resource?L"templateId":L"vmId",id,ARRAYSIZE(id))) return FALSE;
    VmInstance *instance=asb_find_vm_by_id(template_resource?asb_template_id_parse_w(id):asb_vm_id_parse_w(id));
    if (!instance || !!instance->is_template!=!!template_resource) return FALSE;
    *idx = asb_vm_index((AsbVm)instance);
    return *idx >= 0;
}

static void post_vm_menu_action(const wchar_t *id, const wchar_t *action)
{
    wchar_t reply[160];
    swprintf_s(reply, ARRAYSIZE(reply), L"{\"type\":\"vmContextAction\",\"vmId\":\"%ls\",\"menuAction\":\"%ls\"}", id, action);
    webview2_post(reply);
}

static void show_vm_menu(HWND hwnd,const wchar_t *message)
{
    ApiJsonToken tokens[32];
    ApiJson json;
    int x,y,width,height;
    if (!g_grid_active || g_grid_menu || !api_json_parse(&json,message,tokens,ARRAYSIZE(tokens)) ||
        !api_json_int(&json,api_json_field(&json,0,L"x"),&x) ||
        !api_json_int(&json,api_json_field(&json,0,L"y"),&y) ||
        !api_json_int(&json,api_json_field(&json,0,L"width"),&width) || width<=0 || x<0 || x>width ||
        !api_json_int(&json,api_json_field(&json,0,L"height"),&height) || height<=0 || y<0 || y>height) return;
    int idx;
    if (!json_vm_index(message,&idx)) return;
    VmInstance *vm=asb_vm_instance(asb_vm_get(idx));
    if (!vm) return;
    UINT64 identity=vm->unique_id;
    VmDisplayIdd *display=viewer_for_vm(identity);
    UINT_PTR token=vm_display_idd_token(display);
    int shortcut=0,toolbar=0;
    if (api_json_int(&json,api_json_field(&json,0,L"shortcut"),&shortcut) && shortcut && shortcut!=ASB_VIEWER_USB) {
        vm_display_idd_select_option(display,NULL,0,(UINT)shortcut);
        return;
    }
    api_json_int(&json,api_json_field(&json,0,L"toolbar"),&toolbar);
    HMENU menu=vm_display_idd_options_menu(display,(UINT)toolbar,(UINT)shortcut);
    if (!menu) return;
    RECT bounds;
    GetClientRect(hwnd,&bounds);
    POINT pt={MulDiv(x,bounds.right,width),MulDiv(y,bounds.bottom,height)};
    ClientToScreen(hwnd,&pt);
    g_grid_menu=menu;
    g_grid_menu_vm=identity;
    SetTimer(hwnd,IDT_GRID_MENU,250,NULL);
    int choice=TrackPopupMenu(menu,TPM_RETURNCMD|TPM_NONOTIFY,pt.x,pt.y,0,hwnd,NULL);
    KillTimer(hwnd,IDT_GRID_MENU);
    g_grid_menu=NULL;
    if (choice>0 && token && IsWindow(hwnd) && g_grid_active) {
        display=viewer_for_vm(identity);
        if (token==vm_display_idd_token(display)) vm_display_idd_select_option(display,menu,(UINT)choice,0);
    }
    DestroyMenu(menu);
}

static BOOL grid_screen_rect(const ApiJson *json,int item,int width,int height,const RECT *client,RECT *rect)
{
    int left,top,right,bottom;
    if (!api_json_int(json,api_json_field(json,item,L"left"),&left) ||
        !api_json_int(json,api_json_field(json,item,L"top"),&top) ||
        !api_json_int(json,api_json_field(json,item,L"right"),&right) ||
        !api_json_int(json,api_json_field(json,item,L"bottom"),&bottom) ||
        left<0 || top<0 || right>width || bottom>height || left>=right || top>=bottom) return FALSE;
    SetRect(rect,MulDiv(left,client->right,width),MulDiv(top,client->bottom,height),
        MulDiv(right,client->right,width),MulDiv(bottom,client->bottom,height));
    MapWindowPoints(g_hwnd_main,NULL,(POINT *)rect,2);
    return !IsRectEmpty(rect);
}

static void update_viewer_grid(const wchar_t *message)
{
    ApiJsonToken tokens[ASB_MAX_VMS*12+32];
    ApiJson json;
    int active,covered,width,height;
    if (!api_json_parse(&json,message,tokens,ARRAYSIZE(tokens)) ||
        !api_json_bool(&json,api_json_field(&json,0,L"active"),&active)) return;
    if (!active) {
        exit_viewer_grid();
        return;
    }
    if (!IsWindowVisible(g_hwnd_main)) return;
    int panes=api_json_field(&json,0,L"panes");
    if (panes<0 || tokens[panes].type!=API_JSON_ARRAY ||
        !api_json_int(&json,api_json_field(&json,0,L"width"),&width) || width<=0 ||
        !api_json_int(&json,api_json_field(&json,0,L"height"),&height) || height<=0 ||
        !api_json_bool(&json,api_json_field(&json,0,L"covered"),&covered)) return;
    BOOL moving=message==g_grid_status;
    if (!moving) {
        g_grid_active=TRUE;
        if (!g_grid_status) fit_main_window();
        free(g_grid_status);
        g_grid_status=_wcsdup(message);
    }
    RECT client;
    GetClientRect(g_hwnd_main,&client);
    RECT panel={0};
    BOOL hide=covered && !grid_screen_rect(&json,api_json_field(&json,0,L"panel"),width,height,&client,&panel);
    wchar_t drag[ASB_VM_ID_TEXT_SIZE]={0};
    if (!covered) api_json_string(&json,api_json_field(&json,0,L"dragVmId"),drag,ARRAYSIZE(drag));
    for (int i=panes+1;i<tokens[panes].next;i=tokens[i].next) {
        wchar_t id[ASB_VM_ID_TEXT_SIZE];
        if (!api_json_string(&json,api_json_field(&json,i,L"vmId"),id,ARRAYSIZE(id))) continue;
        VmInstance *vm=asb_find_vm_by_id(asb_vm_id_parse_w(id));
        if (!vm || !vm->running || vm->is_template) continue;
        VmDisplayGrid grid={0};
        if (!hide && grid_screen_rect(&json,i,width,height,&client,&grid.frame)) {
            grid.panel=panel;
            grid.dragging=!wcscmp(id,drag);
        }
        int idx=asb_vm_index((AsbVm)vm);
        if (idx<0 || idx>=ASB_MAX_VMS) continue;
        if (!moving && !IsRectEmpty(&grid.frame) && (vm->agent_online || vm->idd_ready))
            do_connect_idd(idx,&grid);
        else if (g_idd_displays[idx] && g_display_vm_ids[idx]==vm->unique_id)
            vm_display_idd_set_grid(g_idd_displays[idx],&grid);
        if (!moving && !covered && g_grid_focus==vm->unique_id && !IsRectEmpty(&grid.frame) &&
            vm_display_idd_is_open(g_idd_displays[idx])) {
            vm_display_idd_focus(g_idd_displays[idx]);
            g_grid_focus=0;
        }
    }
}

/* ---- System tray ---- */

static void tray_add(HWND hwnd)
{
    ZeroMemory(&g_nid, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIconW(g_hInstance, MAKEINTRESOURCEW(IDI_APPSANDBOX));
    wcscpy_s(g_nid.szTip, 128, L"App Sandbox");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

static void tray_remove(void) { Shell_NotifyIconW(NIM_DELETE, &g_nid); }

#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif

/* ---- Themed tray menu ----
 *
 * HMENU is retained for layout + input handling, but every item is MF_OWNERDRAW
 * so we can paint it in the same palette as the WebView2 front end
 * (see web/style.css). A WH_CALLWNDPROC hook paints the outer frame dark
 * via DWMWA_BORDER_COLOR (no-op on Win10 / pre-22H2). */

#define TRAY_BG_COLOR       RGB(0x1e, 0x1e, 0x1e)  /* --bg */
#define TRAY_SEL_COLOR      RGB(0x2a, 0x5a, 0x8a)  /* primary btn bg */
#define TRAY_TEXT_COLOR     RGB(0xe6, 0xe6, 0xe6)  /* --text */
#define TRAY_TEXT_DIM_COLOR RGB(0x88, 0x88, 0x88)  /* --text-dim */
#define TRAY_SEP_COLOR      RGB(0x3e, 0x3e, 0x3e)  /* --ctrl-border */

typedef struct {
    wchar_t label[288];
    BOOL is_separator;
} TrayDrawItem;

#define TRAY_GRID_DISPLAYS (TRAY_CMD_START_BASE - TRAY_CMD_GRID - 1)
static TrayDrawItem g_tray_items[7 + TRAY_GRID_DISPLAYS + 4 * ASB_MAX_VMS];
static int          g_tray_item_count;
static HBRUSH       g_tray_bg_brush;

static HFONT tray_get_font(void)
{
    static HFONT font = NULL;
    if (!font) {
        NONCLIENTMETRICSW ncm;
        ZeroMemory(&ncm, sizeof(ncm));
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
            font = CreateFontIndirectW(&ncm.lfMenuFont);
        if (!font) font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    }
    return font;
}

static BOOL tray_append(HMENU menu, UINT_PTR id, const wchar_t *label, UINT flags)
{
    if (g_tray_item_count >= (int)ARRAYSIZE(g_tray_items)) return FALSE;
    TrayDrawItem *item = &g_tray_items[g_tray_item_count];
    item->is_separator = (flags & MF_SEPARATOR) != 0;
    if (label) wcscpy_s(item->label, ARRAYSIZE(item->label), label);
    if (!AppendMenuW(menu, MF_OWNERDRAW | flags, id, (LPCWSTR)(UINT_PTR)g_tray_item_count)) return FALSE;
    ++g_tray_item_count;
    return TRUE;
}

static void tray_handle_measure(MEASUREITEMSTRUCT *mis)
{
    TrayDrawItem *it;
    HDC hdc;
    HFONT old;
    SIZE sz;

    if (!mis || mis->CtlType != ODT_MENU) return;
    if ((int)mis->itemData >= g_tray_item_count) return;

    it = &g_tray_items[mis->itemData];
    if (it->is_separator) {
        mis->itemHeight = 7;
        mis->itemWidth  = 0;
        return;
    }

    hdc = GetDC(NULL);
    old = (HFONT)SelectObject(hdc, tray_get_font());
    GetTextExtentPoint32W(hdc, it->label, (int)wcslen(it->label), &sz);
    SelectObject(hdc, old);
    ReleaseDC(NULL, hdc);

    mis->itemHeight = sz.cy + 10;
    mis->itemWidth  = sz.cx + 28;
}

static void tray_handle_draw(DRAWITEMSTRUCT *dis)
{
    TrayDrawItem *it;
    RECT rc;
    BOOL selected, grayed;
    COLORREF bg, fg;
    HBRUSH bg_brush;
    HFONT old_font;

    if (!dis || dis->CtlType != ODT_MENU) return;
    if ((int)dis->itemData >= g_tray_item_count) return;

    it = &g_tray_items[dis->itemData];
    rc = dis->rcItem;

    if (it->is_separator) {
        HPEN pen, old_pen;
        int y;
        bg_brush = CreateSolidBrush(TRAY_BG_COLOR);
        FillRect(dis->hDC, &rc, bg_brush);
        DeleteObject(bg_brush);
        pen = CreatePen(PS_SOLID, 1, TRAY_SEP_COLOR);
        old_pen = (HPEN)SelectObject(dis->hDC, pen);
        y = (rc.top + rc.bottom) / 2;
        MoveToEx(dis->hDC, rc.left + 14, y, NULL);
        LineTo(dis->hDC, rc.right - 14, y);
        SelectObject(dis->hDC, old_pen);
        DeleteObject(pen);
        return;
    }

    selected = (dis->itemState & ODS_SELECTED) && !(dis->itemState & ODS_GRAYED);
    grayed   = (dis->itemState & ODS_GRAYED) != 0;

    bg = selected ? TRAY_SEL_COLOR : TRAY_BG_COLOR;
    fg = grayed ? TRAY_TEXT_DIM_COLOR : TRAY_TEXT_COLOR;

    bg_brush = CreateSolidBrush(bg);
    FillRect(dis->hDC, &rc, bg_brush);
    DeleteObject(bg_brush);

    SetBkMode(dis->hDC, TRANSPARENT);
    SetTextColor(dis->hDC, fg);
    old_font = (HFONT)SelectObject(dis->hDC, tray_get_font());

    rc.left += 14;
    rc.right -= 14;
    DrawTextW(dis->hDC, it->label, -1, &rc,
              DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);

    SelectObject(dis->hDC, old_font);
}

/* WH_CALLWNDPROC hook: catches messages sent to the popup menu window
   (class "#32768") as TrackPopupMenu brings it up, and paints its border
   the same color as the menu background so it visually disappears. */
static LRESULT CALLBACK tray_menu_hook_proc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        CWPSTRUCT *cwp = (CWPSTRUCT *)lp;
        wchar_t cls[16];
        if (GetClassNameW(cwp->hwnd, cls, 16) > 0 && wcscmp(cls, L"#32768") == 0) {
            COLORREF border = TRAY_BG_COLOR;
            DwmSetWindowAttribute(cwp->hwnd, DWMWA_BORDER_COLOR,
                                  &border, sizeof(border));
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

static BOOL confirm_shutdown(HWND hwnd, AsbVmId id, BOOL force, BOOL viewer)
{
    BOOL transfers = asb_file_pending(id), storage = usb_storage(id);
    BOOL downloading = FALSE;
    if (!id) {
        for (int i = 0; i < asb_vm_count(); i++) {
            VmInstance *vm = asb_vm_instance(asb_vm_get(i));
            if (vm && vm->building_vhdx && !wcsncmp(vm->vhdx_step, L"Download", 8)) {
                downloading = TRUE;
                break;
            }
        }
    }
    BOOL warn_force = viewer && force;
    if (!transfers && !storage && !downloading && !warn_force) return TRUE;
    TASKDIALOG_BUTTON buttons[]={{IDOK,!id ? L"Quit" : force ? L"Force Stop" : L"Shut Down"},{IDCANCEL,L"Cancel"}};
    wchar_t warning[ASB_SHUTDOWN_WARNING_SIZE+sizeof(ASB_FORCE_STOP_WARNING)+2];
    shutdown_warning(warning, transfers, storage, downloading);
    if (warn_force) {
        if (*warning) wcscat_s(warning,ARRAYSIZE(warning),L"\n\n");
        wcscat_s(warning,ARRAYSIZE(warning),TEXT(ASB_FORCE_STOP_WARNING));
    }
    TASKDIALOGCONFIG tdc={0};
    tdc.cbSize=sizeof(tdc);
    tdc.hwndParent=hwnd;
    tdc.pszWindowTitle=L"App Sandbox";
    tdc.pszMainIcon=TD_WARNING_ICON;
    tdc.pszMainInstruction=!id ? L"Quit App Sandbox and stop all VMs?" : force ? L"Force stop this VM?" : L"Shut down this VM?";
    tdc.pszContent=warning;
    tdc.cButtons=ARRAYSIZE(buttons);
    tdc.pButtons=buttons;
    tdc.nDefaultButton=IDCANCEL;
    int button=0;
    return SUCCEEDED(TaskDialogIndirect(&tdc,&button,NULL,NULL)) && button==IDOK;
}

static void vm_power_action(HWND owner, AsbVmId id, BOOL force, UINT_PTR token)
{
    VmInstance *vm=asb_find_vm_by_id(id);
    if (!vm || (token && (vm->is_template || !vm->running || vm->starting || vm->building_vhdx))) return;
    GUID run=vm->runtime_id;
    if (!confirm_shutdown(owner,id,force,token!=0)) return;
    vm=asb_find_vm_by_id(id);
    if (!vm || !IsEqualGUID(&vm->runtime_id,&run)) return;
    if (token) {
        VmDisplayIdd *viewer=viewer_for_vm(id);
        if (g_grid_active || vm_display_idd_token(viewer)!=token || !vm_display_idd_is_open(viewer)) return;
    }
    if (force) {
        int idx=asb_vm_index((AsbVm)vm);
        if (idx<0) return;
        reconcile_displays();
        safe_destroy_rdp(idx);
        safe_destroy_idd(idx);
        asb_vm_stop((AsbVm)vm);
    } else if (!vm->shutdown_requested) asb_vm_shutdown((AsbVm)vm);
    send_vm_list();
}

typedef struct {
    HMENU menu;
    HMONITOR monitors[TRAY_GRID_DISPLAYS];
    int count;
} TrayGridMenu;

static void tray_add_monitor(void *context, HMONITOR monitor, const MONITORINFOEXW *info, const wchar_t *name)
{
    TrayGridMenu *grid = context;
    if (grid->count >= TRAY_GRID_DISPLAYS) return;
    if (!grid->count) tray_append(grid->menu, 0, NULL, MF_SEPARATOR);
    wchar_t label[128];
    const wchar_t prefix[] = L"\\\\.\\DISPLAY";
    if (!wcsncmp(info->szDevice, prefix, ARRAYSIZE(prefix) - 1)) {
        const wchar_t *number = info->szDevice + ARRAYSIZE(prefix) - 1;
        if (!wcscmp(name, info->szDevice))
            swprintf_s(label, ARRAYSIZE(label), L"Full Screen on Display %ls", number);
        else
            swprintf_s(label, ARRAYSIZE(label), L"Full Screen on %ls (Display %ls)", name, number);
    } else {
        swprintf_s(label, ARRAYSIZE(label), L"Full Screen on %ls", name);
    }
    if (tray_append(grid->menu, TRAY_CMD_GRID + grid->count + 1, label, 0))
        grid->monitors[grid->count++] = monitor;
}

static void tray_show_menu(HWND hwnd)
{
    HMENU menu = CreatePopupMenu();
    POINT pt;
    int i, cmd, count = asb_vm_count();
    UINT64 vm_ids[ASB_MAX_VMS] = {0};
    HHOOK hook;
    MENUINFO mi;
    if (!menu) return;

    if (!g_tray_bg_brush) g_tray_bg_brush = CreateSolidBrush(TRAY_BG_COLOR);
    ZeroMemory(&mi, sizeof(mi));
    mi.cbSize  = sizeof(mi);
    mi.fMask   = MIM_BACKGROUND;
    mi.hbrBack = g_tray_bg_brush;
    SetMenuInfo(menu, &mi);

    g_tray_item_count = 0;

    tray_append(menu, TRAY_CMD_SHOW, L"Show App Sandbox", 0);
    TrayGridMenu grid = {0};
    BOOL grid_ready = webview2_is_ready() && !g_pending_grid;
    grid.menu = grid_ready ? CreatePopupMenu() : NULL;
    if (grid.menu) {
        SetMenuInfo(grid.menu, &mi);
        tray_append(grid.menu, TRAY_CMD_GRID, L"Windowed", 0);
        asb_enum_host_monitors(tray_add_monitor, &grid);
        if (!tray_append(menu, (UINT_PTR)grid.menu, L"Launch Swarm Manager", MF_POPUP)) DestroyMenu(grid.menu);
    } else {
        tray_append(menu, TRAY_CMD_GRID, L"Launch Swarm Manager", grid_ready ? 0 : MF_GRAYED);
    }
    tray_append(menu, 0, NULL, MF_SEPARATOR);

    for (i = 0; i < count; i++) {
        VmInstance *v = asb_vm_instance(asb_vm_get(i));
        if (!v) continue;
        const wchar_t *state = v->building_vhdx ? L"Building" : v->starting ? L"Starting" :
            !v->running ? L"Stopped" : v->shutdown_requested ? L"Shutting down" :
            !v->install_complete ? L"Installing" : !v->agent_online ? L"Booting" : L"Running";
        wchar_t label[288];
        swprintf_s(label, ARRAYSIZE(label), L"%ls \u2014 %ls", v->name, state);
        HMENU actions = CreatePopupMenu();
        if (!actions) continue;
        SetMenuInfo(actions, &mi);
        vm_ids[i] = v->unique_id;
        if (!v->running && !v->starting) {
            tray_append(actions, TRAY_CMD_START_BASE + i, L"Start",
                        v->building_vhdx || v->is_template || v->shutdown_requested ? MF_GRAYED : 0);
        } else {
            BOOL ready = v->running && !v->starting && !v->building_vhdx;
            if (!v->is_template)
                tray_append(actions, TRAY_CMD_CONNECT_BASE + i, L"Connect",
                            ready && !v->shutdown_requested ? 0 : MF_GRAYED);
            tray_append(actions, TRAY_CMD_SHUTDOWN_BASE + i, L"Shutdown",
                        ready && !v->shutdown_requested ? 0 : MF_GRAYED);
            tray_append(actions, TRAY_CMD_STOP_BASE + i, L"Force Stop", ready ? 0 : MF_GRAYED);
        }
        if (!tray_append(menu, (UINT_PTR)actions, label, MF_POPUP)) DestroyMenu(actions);
    }
    if (!count) tray_append(menu, 0, L"No sandboxes", MF_GRAYED);
    tray_append(menu, 0, NULL, MF_SEPARATOR);
    tray_append(menu, TRAY_CMD_EXIT, L"Exit", 0);

    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);

    hook = SetWindowsHookExW(WH_CALLWNDPROC, tray_menu_hook_proc,
                             NULL, GetCurrentThreadId());
    cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, NULL);
    if (hook) UnhookWindowsHookEx(hook);
    DestroyMenu(menu);

    if (cmd == TRAY_CMD_SHOW || (cmd >= TRAY_CMD_START_BASE && cmd < TRAY_CMD_CONNECT_BASE)) {
        if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        else if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
        if (cmd == TRAY_CMD_SHOW) return;
        int slot = cmd - TRAY_CMD_START_BASE;
        VmInstance *vm = slot < count ? asb_find_vm_by_id(vm_ids[slot]) : NULL;
        if (!vm || vm->is_template || vm->running || vm->starting || vm->building_vhdx || vm->shutdown_requested) return;
        wchar_t id[ASB_VM_ID_TEXT_SIZE];
        asb_vm_id_format_w(vm->unique_id, id);
        post_vm_menu_action(id, L"start");
    } else if (cmd >= TRAY_CMD_GRID && cmd <= TRAY_CMD_GRID + grid.count) {
        ui_show_grid(cmd == TRAY_CMD_GRID ? NULL : grid.monitors[cmd - TRAY_CMD_GRID - 1],0);
    } else if (cmd == TRAY_CMD_EXIT) {
        if (confirm_shutdown(hwnd, 0, TRUE, FALSE)) DestroyWindow(hwnd);
    } else if (cmd >= TRAY_CMD_SHUTDOWN_BASE) {
        BOOL force=cmd>=TRAY_CMD_STOP_BASE;
        int slot=cmd-(force?TRAY_CMD_STOP_BASE:TRAY_CMD_SHUTDOWN_BASE);
        if (slot<ASB_MAX_VMS) vm_power_action(hwnd,vm_ids[slot],force,0);
    } else if (cmd >= TRAY_CMD_CONNECT_BASE) {
        int slot = cmd - TRAY_CMD_CONNECT_BASE;
        VmInstance *vm = slot < ASB_MAX_VMS ? asb_find_vm_by_id(vm_ids[slot]) : NULL;
        if (vm && !vm->shutdown_requested) do_connect_vm(asb_vm_index((AsbVm)vm));
    }
}

/* ---- Prerequisite feature enable (background thread) ---- */

#define WM_PREREQ_PROGRESS (WM_APP + 18)

static void prereq_progress_cb(float pct, void *user_data)
{
    (void)user_data;
    /* Send integer percentage via PostMessage (truncate to int) */
    PostMessageW(g_hwnd_main, WM_PREREQ_PROGRESS, (WPARAM)(int)(pct + 0.5f), 0);
}

static DWORD WINAPI enable_feature_thread(LPVOID param)
{
    BOOL reboot_required = FALSE;
    BOOL ok;
    (void)param;

    ok = prereq_enable_feature(L"VirtualMachinePlatform", &reboot_required,
                                prereq_progress_cb, NULL);

    /* Pack result: WPARAM = success, LPARAM = reboot_required */
    PostMessageW(g_hwnd_main, WM_PREREQ_DONE, (WPARAM)ok, (LPARAM)reboot_required);
    return 0;
}

/* ---- WebView2 message dispatch ---- */

static void handle_webview2_message(const wchar_t *json)
{
    wchar_t action[64] = { 0 };

    if (!json_get_string(json, L"action", action, 64))
        return;

    if (wcscmp(action, L"uiReady") == 0) {
        /* JS has loaded and registered its message listener; deliver any
         * messages queued before WebView2 was ready (e.g. early ui_log lines). */
        webview2_mark_ready();
        if (!prereq_check_all()) {
            webview2_post(L"{\"type\":\"prereqRequired\"}");
            return;
        }
        g_prereq_ok = TRUE;
        asb_init();
        if (!asb_api_start(g_hInstance, g_hwnd_main))
            ui_show_alert(L"The local API could not start. See headless.log for details.");
        send_full_state();
    } else if (wcscmp(action,L"vmContextMenu")==0) {
        if (!g_vm_menu) {
            g_vm_menu=_wcsdup(json);
            if (g_vm_menu && !PostMessageW(g_hwnd_main,WM_VM_MENU,0,0)) {
                free(g_vm_menu);
                g_vm_menu=NULL;
            }
        }
    } else if (wcscmp(action, L"getAdapters") == 0) {
        send_adapters();
    } else if (wcscmp(action, L"createVm") == 0) {
        if (!g_prereq_ok) {
            webview2_post(g_prereq_reboot_pending
                ? L"{\"type\":\"prereqReboot\"}"
                : L"{\"type\":\"prereqRequired\"}");
            return;
        }
        AsbVmConfig cfg;
        wchar_t name_buf[256] = {0}, os_buf[32] = {0}, img_buf[MAX_PATH] = {0};
        wchar_t tpl_buf[256] = {0}, user_buf[128] = {0}, pass_buf[256] = {0};
        wchar_t adapter_buf[256] = {0}, disk_buf[MAX_PATH + 1] = {0};
        wchar_t gpu_id[512] = {0}, unattend_buf[MAX_PATH] = {0};
        int val;
        BOOL is_tpl = FALSE;

        json_get_string(json, L"name", name_buf, 256);
        json_get_string(json, L"osType", os_buf, 32);
        const AsbApiGuestOs *guest=asb_api_guest_os(os_buf);
        if (guest) wcscpy_s(os_buf,ARRAYSIZE(os_buf),guest->backend);
        json_get_string(json, L"imagePath", img_buf, MAX_PATH);
        json_get_string(json, L"templateName", tpl_buf, 256);
        if (!json_get_string(json, L"adminUser", user_buf, ARRAYSIZE(user_buf))) {
            const wchar_t *error = !json_has_key(json, L"adminUser")
                ? L"Username is required."
                : user_buf[0]
                    ? (_wcsicmp(os_buf, L"Linux") == 0 && !tpl_buf[0]
                        ? L"Username cannot exceed 32 characters (Linux limit)."
                        : L"Username cannot exceed 20 characters.")
                    : L"adminUser must be a valid JSON string without NUL characters.";
            ui_show_alert(error);
            return;
        }
        if (!json_get_string(json, L"adminPass", pass_buf, ARRAYSIZE(pass_buf))) {
            const wchar_t *error = !json_has_key(json, L"adminPass")
                ? L"Password is required."
                : pass_buf[0]
                    ? (_wcsicmp(os_buf, L"Linux") == 0 && !tpl_buf[0]
                        ? L"Password is too long (max 255 bytes)."
                        : L"Password is too long (max 127 characters for Windows).")
                    : L"adminPass must be a valid JSON string without NUL characters.";
            SecureZeroMemory(pass_buf, sizeof(pass_buf));
            ui_show_alert(error);
            return;
        }
        if (json_has_key(json, L"netAdapter") &&
            !json_get_string(json, L"netAdapter", adapter_buf, ARRAYSIZE(adapter_buf))) {
            SecureZeroMemory(pass_buf, sizeof(pass_buf));
            ui_show_alert(L"Adapter selection is invalid or too long.");
            return;
        }
        if (!json_get_string(json, L"gpuId", gpu_id, ARRAYSIZE(gpu_id)) &&
            json_has_key(json, L"gpuId")) {
            SecureZeroMemory(pass_buf, sizeof(pass_buf));
            ui_show_alert(L"GPU selection is invalid or too long.");
            return;
        }
        if (!json_get_string(json, L"diskDirectory", disk_buf, MAX_PATH + 1) &&
            json_has_key(json, L"diskDirectory")) {
            ui_show_alert(L"Disk folder is invalid or too long.");
            return;
        }
        json_get_bool(json, L"isTemplate", &is_tpl);

        ZeroMemory(&cfg, sizeof(cfg));
        cfg.name = name_buf;
        cfg.os_type = os_buf;
        cfg.image_path = img_buf;
        cfg.template_name = tpl_buf;
        if (json_has_key(json,L"templateId")) {
            wchar_t template_id[ASB_TEMPLATE_ID_TEXT_SIZE]={0};
            if (!json_get_string(json,L"templateId",template_id,ARRAYSIZE(template_id)) ||
                !(cfg.template_id=asb_template_id_parse_w(template_id)) || tpl_buf[0]) {
                SecureZeroMemory(pass_buf,sizeof(pass_buf));ui_show_alert(L"Specify a template name or template ID.");return;
            }
            cfg.template_name=NULL;
        }
        cfg.username = user_buf;
        cfg.password = pass_buf;
        cfg.net_adapter = adapter_buf;
        cfg.is_template = is_tpl;
        cfg.disk_directory = disk_buf;
        cfg.gpu_id = gpu_id;
        json_get_string(json, L"unattendPath", unattend_buf, MAX_PATH);
        cfg.unattend_path = unattend_buf;

        if (json_get_int(json, L"hddGb", &val)) cfg.hdd_gb = (DWORD)val;
        if (json_get_int(json, L"ramMb", &val)) cfg.ram_mb = (DWORD)val;
        if (json_get_int(json, L"cpuCores", &val)) cfg.cpu_cores = (DWORD)val;
        if (json_get_int(json, L"gpuMode", &val)) cfg.gpu_mode = val;
        if (json_get_int(json, L"networkMode", &val)) cfg.network_mode = val;
        json_get_bool(json, L"testMode", &cfg.test_mode);
        json_get_bool(json, L"sshEnabled", &cfg.ssh_enabled);
        json_get_bool(json, L"sshDeployKey", &cfg.ssh_deploy_key);

        {
            const wchar_t *error = asb_validate_gpu_selection(cfg.gpu_mode, cfg.gpu_id);
            if (error) {
                SecureZeroMemory(pass_buf, sizeof(pass_buf));
                ui_show_alert(error);
                return;
            }
        }
        asb_vm_create(&cfg);
        SecureZeroMemory(pass_buf, sizeof(pass_buf));
        send_vm_list();
    } else if (wcscmp(action, L"startVm") == 0) {
        if (!g_prereq_ok) {
            webview2_post(g_prereq_reboot_pending
                ? L"{\"type\":\"prereqReboot\"}"
                : L"{\"type\":\"prereqRequired\"}");
            return;
        }
        int idx, si = -1, bi = -1;
        wchar_t bname[128] = {0};
        if (json_vm_index(json, &idx)) {
            json_get_int(json, L"snapIndex", &si);
            json_get_int(json, L"branchIndex", &bi);
            json_get_string(json, L"branchName", bname, 128);
            asb_vm_start(asb_vm_get(idx), si, bi, bname);
            send_vm_list();
        }
    } else if (wcscmp(action, L"shutdownVm") == 0 || wcscmp(action, L"stopVm") == 0) {
        int idx;
        if (json_vm_index(json, &idx)) {
            BOOL force = !wcscmp(action, L"stopVm");
            VmInstance *vm = asb_vm_instance(asb_vm_get(idx));
            if (!vm || !stop_confirmed(vm, json, force)) return;
            safe_destroy_rdp(idx);
            safe_destroy_idd(idx);
            if (force) asb_vm_stop(asb_vm_get(idx));
            else asb_vm_shutdown(asb_vm_get(idx));
            send_vm_list();
        }
    } else if (wcscmp(action, L"connectIddVm") == 0) {
        int idx; if (json_vm_index(json, &idx)) do_connect_vm(idx);
    } else if (wcscmp(action, L"sshConnect") == 0) {
        int idx;
        if (json_vm_index(json, &idx) && idx >= 0 && idx < asb_vm_count()) {
            VmInstance *inst = asb_vm_instance(asb_vm_get(idx));
            if (inst && inst->ssh_enabled && inst->ssh_port) {
                wchar_t cmd[1024], keyopt[700] = L"";
                STARTUPINFOW si_;
                PROCESS_INFORMATION pi_;
                ZeroMemory(&si_, sizeof(si_));
                si_.cb = sizeof(si_);
                ZeroMemory(&pi_, sizeof(pi_));
                /* If this VM had the AppSandbox key deployed, use it (-i) so the
                   terminal logs in with key auth instead of a password prompt.
                   IdentitiesOnly avoids offering the user's other keys, and -- since
                   these are ephemeral loopback VMs -- StrictHostKeyChecking=no +
                   a throwaway known_hosts skips the host-key fingerprint prompt and
                   keeps it out of the user's real known_hosts. Password logins (no
                   key) keep the normal fingerprint prompt. */
                if (inst->ssh_deploy_key) {
                    wchar_t base[MAX_PATH], tmp[MAX_PATH];
                    asb_data_dir(base, MAX_PATH);
                    if (!GetTempPathW(MAX_PATH, tmp))
                        wcscpy_s(tmp, MAX_PATH, L"C:\\Windows\\Temp\\");
                    _snwprintf_s(keyopt, 700, _TRUNCATE,
                        L"-i \"%s\\ssh\\id_appsandbox\" -o IdentitiesOnly=yes "
                        L"-o StrictHostKeyChecking=no -o \"UserKnownHostsFile=%sappsandbox_known_hosts\" ",
                        base, tmp);
                }
                if (inst->admin_user[0])
                    _snwprintf_s(cmd, 1024, _TRUNCATE,
                        L"cmd.exe /v:off /k ssh %s-p %lu -l \"%s\" localhost",
                        keyopt, inst->ssh_port, inst->admin_user);
                else
                    _snwprintf_s(cmd, 1024, _TRUNCATE,
                        L"cmd.exe /k ssh %s-p %lu localhost",
                        keyopt, inst->ssh_port);
                ui_log(L"SSH: %s", cmd);
                if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE,
                                    CREATE_NEW_CONSOLE, NULL, NULL, &si_, &pi_)) {
                    CloseHandle(pi_.hProcess);
                    CloseHandle(pi_.hThread);
                }
            }
        }
    } else if (wcscmp(action, L"deleteVm") == 0) {
        int idx;
        if (json_vm_index(json, &idx) && idx >= 0 && idx < asb_vm_count()) {
            HRESULT hr;
            AsbVm vm = asb_vm_get(idx);
            VmInstance *instance = asb_vm_instance(vm);
            if (instance && instance->is_template) { ui_show_alert(L"Use template deletion for templates.");return; }
            ui_log(L"Deleting VM \"%s\"...", asb_vm_name(vm));
            if (instance) ui_display_close(instance->unique_id);
            hr = asb_vm_delete(vm);
            if (FAILED(hr)) {
                ui_log(L"VM deletion failed (0x%08X). Check that its disk storage is available and writable.", hr);
                ui_show_alert(L"VM deletion failed. Check that its disk storage is available and writable.");
                send_vm_list();
                return;
            }
            reconcile_displays();
            send_vm_list();
            ui_log(L"VM deleted.");
        }
    } else if (wcscmp(action, L"deleteTemplate") == 0) {
        wchar_t tpl_name[256] = { 0 };
        wchar_t template_id_text[ASB_TEMPLATE_ID_TEXT_SIZE]={0};
        if (json_has_key(json,L"templateId")) {
            AsbTemplateId template_id=0;
            if (!json_get_string(json,L"templateId",template_id_text,ARRAYSIZE(template_id_text)) ||
                !(template_id=asb_template_id_parse_w(template_id_text)) || FAILED(asb_template_delete_by_id(template_id)))
                ui_show_alert(L"Template could not be deleted.");
            reconcile_displays();send_vm_list();send_templates();return;
        }
        json_get_string(json, L"name", tpl_name, 256);
        if (tpl_name[0] != L'\0') {
            HRESULT hr = asb_template_delete(tpl_name);
            if (hr == HRESULT_FROM_WIN32(ERROR_BUSY)) {
                ui_show_alert(L"This template is still required by an existing VM or an active disk copy.");
            } else if (FAILED(hr)) {
                ui_log(L"Template deletion failed (0x%08X). Check that its disk storage is available and writable.", hr);
                ui_show_alert(L"Template deletion failed. Check that its disk storage is available and writable.");
            }
            send_templates();
        }
    } else if (wcscmp(action, L"editVm") == 0) {
        int idx;
        wchar_t field[64], value[256];
        const wchar_t *error = L"VM configuration could not be updated.";
        if (!json_has_key(json, L"templateId") &&
            json_vm_index(json, &idx) && idx >= 0 && idx < asb_vm_count() &&
            json_get_string(json, L"field", field, ARRAYSIZE(field))) {
            BOOL disk_edit = wcscmp(field, L"hddGb") == 0;
            AsbVm vm = asb_vm_get(idx);
            if (asb_vm_is_running(vm) || asb_vm_is_building(vm)) {
                error = L"VM settings can only be changed when the VM is stopped and its disk build has finished.";
            } else if (disk_edit || json_get_string(json, L"value", value, ARRAYSIZE(value))) {
                HRESULT hr = E_INVALIDARG;
                error = NULL;
                if (disk_edit) {
                    int hdd_gb;
                    if (api_json_get_int(json, L"value", &hdd_gb))
                        hr = asb_vm_set_disk_size(vm, (DWORD)hdd_gb);
                    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED))
                        error = L"Disk growth requires a completed VM without snapshots or branches.";
                    else if (hr == HRESULT_FROM_WIN32(ERROR_NOT_CAPABLE))
                        error = L"" ASB_DISK_GROW_AGENT_ERROR;
                    else if (hr == E_INVALIDARG)
                        error = L"Enter a whole number no smaller than the current disk size.";
                    else if (hr == E_ACCESSDENIED)
                        error = L"Stop the VM before changing its disk size.";
                }
                else if (wcscmp(field, L"name") == 0) hr = asb_vm_set_name(vm, value);
                else if (wcscmp(field, L"ramMb") == 0) hr = asb_vm_set_ram(vm, (DWORD)_wtoi(value));
                else if (wcscmp(field, L"cpuCores") == 0) hr = asb_vm_set_cpu(vm, (DWORD)_wtoi(value));
                else if (wcscmp(field, L"gpuMode") == 0) {
                    wchar_t gpu_id[512] = {0};
                    int mode = _wtoi(value);
                    if (!json_get_string(json, L"gpuId", gpu_id, ARRAYSIZE(gpu_id)) &&
                        json_has_key(json, L"gpuId"))
                        error = L"GPU selection is invalid or too long.";
                    else
                        error = asb_validate_gpu_selection(mode, gpu_id);
                    if (!error) hr = asb_vm_set_gpu_selection(vm, mode, gpu_id);
                }
                else if (wcscmp(field, L"networkMode") == 0) {
                    wchar_t adapter[256];
                    BOOL has_adapter = json_has_key(json, L"netAdapter");
                    if (has_adapter && !json_get_string(json, L"netAdapter", adapter, ARRAYSIZE(adapter)))
                        error = L"The selected network adapter or switch is invalid.";
                    else {
                        hr = asb_vm_set_network_selection(vm, _wtoi(value), has_adapter ? adapter : NULL);
                        if (FAILED(hr)) error = L"Could not select the network adapter or switch.";
                    }
                }
                if (FAILED(hr) && !error) error = L"VM configuration could not be updated.";
            }
        }
        send_vm_list();
        send_vm_edit_result(json, error);
    } else if (wcscmp(action, L"getDiskSpace") == 0) {
        wchar_t *copy = _wcsdup(json);
        HANDLE thread = copy ? CreateThread(NULL, 0, disk_space_thread, copy, 0, NULL) : NULL;
        if (thread) CloseHandle(thread);
        else {
            free(copy);
            send_disk_space(json, FALSE);
        }
    } else if (wcscmp(action, L"browseDiskDirectory") == 0) {
        BROWSEINFOW browse;
        PIDLIST_ABSOLUTE selection;
        wchar_t initial[MAX_PATH] = {0}, path[MAX_PATH] = {0};
        json_get_string(json, L"path", initial, MAX_PATH);
        if (!initial[0]) asb_default_disk_directory(initial, MAX_PATH);
        ZeroMemory(&browse, sizeof(browse));
        browse.hwndOwner = g_hwnd_main;
        browse.lpszTitle = L"Choose a folder for VM disks";
        browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
        browse.lpfn = disk_folder_browse_callback;
        browse.lParam = (LPARAM)initial;
        selection = SHBrowseForFolderW(&browse);
        if (selection) {
            if (SHGetPathFromIDListW(selection, path)) {
                wchar_t json_buf[2048];
                JsonBuilder jb;
                jb_init(&jb, json_buf, 2048);
                jb_object_begin(&jb);
                jb_string(&jb, L"type", L"diskDirectoryBrowseResult");
                jb_string(&jb, L"path", path);
                jb_object_end(&jb);
                webview2_post(json_buf);
            }
            CoTaskMemFree(selection);
        }
    } else if (wcscmp(action, L"browseImage") == 0) {
        OPENFILENAMEW ofn;
        wchar_t file[MAX_PATH] = { 0 };
        ZeroMemory(&ofn, sizeof(ofn));
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_hwnd_main;
        ofn.lpstrFilter = L"Image Files (*.iso, *.esd)\0*.iso;*.esd\0All Files\0*.*\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        if (GetOpenFileNameW(&ofn)) {
            wchar_t json_buf[2048];
            JsonBuilder jb;
            asb_set_last_iso_path(file);
            jb_init(&jb, json_buf, 2048);
            jb_object_begin(&jb);
            jb_string(&jb, L"type", L"browseResult");
            jb_string(&jb, L"path", file);
            jb_object_end(&jb);
            webview2_post(json_buf);
        }
    } else if (wcscmp(action, L"getSetups") == 0) {
        send_setups(NULL);
    } else if (wcscmp(action, L"switchSetup") == 0) {
        wchar_t name[ASB_SETUP_NAME_MAX] = { 0 };
        const wchar_t *error;
        json_get_string(json, L"name", name, ARRAYSIZE(name));
        error = switch_setup(name);
        if (error) send_setups(error);
    } else if (wcscmp(action, L"addSetup") == 0) {
        wchar_t name[ASB_SETUP_NAME_MAX] = { 0 }, path[MAX_PATH] = { 0 };
        BOOL switch_now = FALSE;
        const wchar_t *error;
        json_get_string(json, L"name", name, ARRAYSIZE(name));
        json_get_string(json, L"path", path, ARRAYSIZE(path));
        json_get_bool(json, L"switchNow", &switch_now);
        error = asb_setup_add(name, path);
        if (!error && switch_now) error = switch_setup(name);
        send_setups(error);
    } else if (wcscmp(action, L"removeSetup") == 0) {
        wchar_t name[ASB_SETUP_NAME_MAX] = { 0 };
        json_get_string(json, L"name", name, ARRAYSIZE(name));
        send_setups(asb_setup_remove(name));
    } else if (wcscmp(action, L"browseSetupFolder") == 0) {
        wchar_t path[MAX_PATH] = { 0 }, json_buf[2048];
        JsonBuilder jb;
        if (asb_data_dir_pick(g_hwnd_main, NULL, path, MAX_PATH)) {
            jb_init(&jb, json_buf, ARRAYSIZE(json_buf));
            jb_object_begin(&jb);
            jb_string(&jb, L"type", L"setupFolderResult");
            jb_string(&jb, L"path", path);
            jb_object_end(&jb);
            webview2_post(json_buf);
        }
    } else if (wcscmp(action, L"browseUnattend") == 0) {
        OPENFILENAMEW ofn;
        wchar_t file[MAX_PATH] = { 0 };
        ZeroMemory(&ofn, sizeof(ofn));
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_hwnd_main;
        ofn.lpstrFilter = L"Answer Files (*.xml)\0*.xml\0All Files\0*.*\0";
        ofn.lpstrTitle = L"Select autounattend.xml";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            wchar_t json_buf[2048];
            JsonBuilder jb;
            jb_init(&jb, json_buf, 2048);
            jb_object_begin(&jb);
            jb_string(&jb, L"type", L"browseUnattendResult");
            jb_string(&jb, L"path", file);
            jb_object_end(&jb);
            webview2_post(json_buf);
        }
    } else if (wcscmp(action, L"snapTake") == 0) {
        int vi;
        wchar_t sname[128] = {0};
        if (json_vm_index(json, &vi)) {
            json_get_string(json, L"name", sname, 128);
            asb_snap_take(asb_vm_get(vi), sname);
            send_vm_list();
        }
    } else if (wcscmp(action, L"snapDelete") == 0) {
        int vi, si;
        if (json_vm_index(json, &vi) && json_get_int(json, L"snapIndex", &si)) {
            asb_snap_delete(asb_vm_get(vi), si);
            send_vm_list();
        }
    } else if (wcscmp(action, L"snapDeleteBranch") == 0) {
        int vi, si, bi;
        if (json_vm_index(json, &vi) && json_get_int(json, L"snapIndex", &si) &&
            json_get_int(json, L"branchIndex", &bi)) {
            asb_snap_delete_branch(asb_vm_get(vi), si, bi);
            send_vm_list();
        }
    } else if (wcscmp(action, L"snapRename") == 0) {
        int vi, si, bi = -1;
        wchar_t new_name[128];
        if (json_vm_index(json, &vi) && json_get_int(json, L"snapIndex", &si) &&
            json_get_string(json, L"name", new_name, 128)) {
            json_get_int(json, L"branchIndex", &bi);
            asb_snap_rename(asb_vm_get(vi), si, bi, new_name);
            send_vm_list();
        }
    } else if (wcscmp(action, L"enableFeature") == 0) {
        HANDLE h = CreateThread(NULL, 0, enable_feature_thread, NULL, 0, NULL);
        if (h) CloseHandle(h);
    } else if (wcscmp(action, L"enableFeatureReboot") == 0) {
        prereq_reboot();
    } else if (wcscmp(action, L"getState") == 0) {
        send_full_state();
    }
}

/* ---- Library callbacks (bridge library events → UI thread) ---- */

static void CALLBACK ui_log_callback(const wchar_t *message, void *user_data)
{
    (void)user_data;
    if (GetCurrentThreadId() == g_ui_thread_id) {
        ui_log_post(message);
    } else if (g_hwnd_main) {
        size_t len = wcslen(message) + 1;
        wchar_t *copy = (wchar_t *)malloc(len * sizeof(wchar_t));
        if (copy) {
            wcscpy_s(copy, len, message);
            PostMessageW(g_hwnd_main, WM_WEBVIEW2_LOG, 0, (LPARAM)copy);
        }
    }
}

static void ui_core_event(const CoreVmEvent *event, void *context)
{
    (void)context;
    if (event->type == CORE_VM_EVENT_LOG || event->type == CORE_VM_EVENT_ALERT) {
        wchar_t message[16384] = {0};
        if (event->str_value)
            MultiByteToWideChar(CP_UTF8, 0, event->str_value, -1, message, ARRAYSIZE(message));
        if (event->type == CORE_VM_EVENT_LOG) ui_log_callback(message, NULL);
        else ui_show_alert(message);
    } else ui_refresh_from_core();
}

static void on_webview2_message(const wchar_t *json)
{
    wchar_t action[64]={0};
    BOOL viewer_grid = json_get_string(json,L"action",action,ARRAYSIZE(action)) && !wcscmp(action,L"viewerGrid");
    if (!wcscmp(action,L"gridMonitors")) {
        char *entries=asb_host_monitor_entries();
        ApiJsonBuffer response={0};
        api_json_text(&response,"{\"type\":\"gridMonitors\",\"monitors\":[");
        api_json_text(&response,entries ? entries : "");
        api_json_text(&response,"]}");
        free(entries);
        char *text=api_json_finish(&response);
        wchar_t *message=text ? api_json_wide(text) : NULL;
        if (message) webview2_post(message);
        free(message);
        free(text);
        return;
    }
    if (!wcscmp(action, L"setMinSize")) {
        int height;
        if (json_get_int(json, L"rowsHeight", &height) && height > 0 && height < 16384) {
            int maximum = 0;
            json_get_int(json, L"maxRowsHeight", &maximum);
            g_max_rows_height = maximum > height && maximum < 16384 ? maximum : 0;
            g_rows_height = height;
            if (!g_grid_active) fit_main_window();
        } else if (json_get_int(json, L"dialogHeight", &height) && height >= 0 && height < 16384) {
            g_dialog_height = height;
            fit_main_window();
            if (!height) g_before_dialog_height = 0;
        }
        return;
    }
    if (viewer_grid) {
        free(g_pending_grid);
        g_pending_grid=NULL;
        if (g_command_depth || asb_api_busy()) {
            g_pending_grid=_wcsdup(json);
            SetTimer(g_hwnd_main,IDT_VIEWER_GRID,50,NULL);
            return;
        }
    }
    BOOL initial_ready = !webview2_is_ready() && !wcscmp(action, L"uiReady");
    if (!initial_ready && (g_command_depth || asb_api_busy())) {
        const wchar_t *error = L"Another VM operation is in progress. Please try again when it finishes.";
        if (wcscmp(action, L"editVm") == 0)
            send_vm_edit_result(json, error);
        else
            ui_show_alert(error);
        return;
    }
    ++g_command_depth;
    reconcile_displays();
    if (viewer_grid) update_viewer_grid(json);
    else if (!wcscmp(action,L"gridLaunch")) {
        wchar_t id[CCHDEVICENAME];
        HMONITOR target=NULL;
        if (api_json_has_key(json,L"monitorId") &&
            (!api_json_get_string(json,L"monitorId",id,ARRAYSIZE(id)) || !(target=asb_find_host_monitor(id))))
            ui_show_alert(L"Display unavailable. Reopen Swarm Manager to refresh the list.");
        else if (!ui_show_grid(target,0)) ui_show_alert(L"Cannot open Swarm Manager during a window transition.");
    } else if (!wcscmp(action,L"gridFullscreen")) {
        if (g_grid_active) set_grid_fullscreen(g_grid_fullscreen ? NULL : MonitorFromWindow(g_hwnd_main,MONITOR_DEFAULTTONEAREST));
    } else handle_webview2_message(json);
    --g_command_depth;
    if (!viewer_grid || !g_grid_active) ui_refresh_from_core();
}

/* ---- Window creation ---- */

HWND ui_create_main_window(HINSTANCE hInstance, int nCmdShow)
{
    WNDCLASSEXW wc;
    HWND hwnd;
    BOOL dark = TRUE;

    g_ui_thread_id = GetCurrentThreadId();
    g_hInstance = hInstance;
    g_is_home_edition = detect_home_edition();
    asb_set_hinstance(hInstance);

    g_core_subscription = asb_events_subscribe(ui_core_event, NULL);

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc   = main_wnd_proc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(30, 30, 30));
    wc.lpszClassName = L"AppSandbox_Main";
    wc.hIcon         = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APPSANDBOX));

    if (!RegisterClassExW(&wc))
        return NULL;

    hwnd = CreateWindowExW(
        0, L"AppSandbox_Main", L"App Sandbox",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 1575, 900,
        NULL, NULL, hInstance, NULL);

    if (!hwnd)
        return NULL;

    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));

    g_hwnd_main = hwnd;
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    return hwnd;
}

/* ---- Window procedure ---- */

static LRESULT CALLBACK main_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (webview2_handle_input(hwnd,msg,wp,lp))
        return msg==WM_SETCURSOR || msg==WM_XBUTTONDOWN || msg==WM_XBUTTONUP || msg==WM_XBUTTONDBLCLK;
    switch (msg) {
    case WM_TIMER:
        if (wp==IDT_GRID_MENU) {
            if (g_grid_menu) vm_display_idd_refresh_usb(g_grid_menu,g_grid_menu_vm);
            return 0;
        }
        if (wp!=IDT_VIEWER_GRID) break;
        if (g_command_depth || asb_api_busy()) return 0;
        KillTimer(hwnd,IDT_VIEWER_GRID);
        if (g_pending_grid) {
            wchar_t *pending=g_pending_grid;
            g_pending_grid=NULL;
            on_webview2_message(pending);
            free(pending);
        }
        return 0;

    case WM_VIEWER_POWER:
        if (g_grid_active || !(wp>>1) || !IsWindow((HWND)lp)) return 0;
        for (int i=0;i<ASB_MAX_VMS;++i) {
            if (vm_display_idd_token(g_idd_displays[i])!=(wp>>1)) continue;
            vm_power_action((HWND)lp,g_display_vm_ids[i],wp&1,wp>>1);
            break;
        }
        return 0;

    case WM_GRID_OPTIONS:
        if (!g_grid_active || !wp) return 0;
        for (int i=0;i<ASB_MAX_VMS;++i) {
            if (vm_display_idd_token(g_idd_displays[i])!=wp) continue;
            wchar_t id[ASB_VM_ID_TEXT_SIZE],message[144];
            asb_vm_id_format_w(g_display_vm_ids[i],id);
            swprintf_s(message,ARRAYSIZE(message),L"{\"type\":\"gridOptions\",\"vmId\":\"%ls\",\"enabled\":%u,\"checked\":%u}",
                id,(UINT)LOWORD(lp),(UINT)HIWORD(lp));
            webview2_post(message);
            break;
        }
        return 0;

    case WM_VM_MENU:
        if (g_vm_menu) {
            wchar_t *menu=g_vm_menu;
            g_vm_menu=NULL;
            show_vm_menu(hwnd,menu);
            free(menu);
        }
        return 0;

    case WM_EXIT_VIEWER_GRID:
        if (g_grid_active) webview2_post(L"{\"type\":\"gridClose\"}");
        return 0;

    case WM_MOVE:
        if (g_grid_status && !IsIconic(hwnd)) update_viewer_grid(g_grid_status);
        break;

    case WM_DISPLAYCHANGE:
        if (g_grid_fullscreen) ui_fit_fullscreen(hwnd,MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST));
        break;

    case WM_CREATE:
        hcs_set_monitor_hwnd(hwnd);
        vm_agent_set_hwnd(hwnd);
        asb_idd_probe_set_hwnd(hwnd);
        webview2_set_message_callback(on_webview2_message);
        if (!webview2_init(hwnd, g_hInstance)) {
            MessageBoxW(hwnd, L"WebView2 initialization failed.\nPlease install Microsoft Edge WebView2 Runtime.",
                        L"App Sandbox", MB_ICONERROR);
        }
        tray_add(hwnd);
        return 0;

    case WM_ENTERSIZEMOVE:
        g_sizing = TRUE;
        break;

    case WM_SIZING:
        if (!g_grid_active && !g_dialog_height && g_rows_height && !g_max_rows_height) {
            RECT frame, *next = (RECT *)lp;
            if (!GetWindowRect(hwnd, &frame)) break;
            next->top = frame.top;
            next->bottom = frame.bottom;
            return TRUE;
        }
        break;

    case WM_EXITSIZEMOVE:
        g_sizing = FALSE;
        if ((g_grid_active || g_max_rows_height) && !g_grid_fullscreen && !g_dialog_height && !IsZoomed(hwnd) && !IsIconic(hwnd)) {
            RECT client;
            GetClientRect(hwnd, &client);
            int dpi = GetDpiForWindow(hwnd);
            if (g_grid_active) {
                g_grid_size.cx = MulDiv(client.right, 96, dpi);
                g_grid_size.cy = MulDiv(client.bottom, 96, dpi);
            } else {
                g_user_rows_height = MulDiv(client.bottom, 96, dpi);
            }
        }
        fit_main_window();
        break;

    case WM_SIZE:
        webview2_resize(hwnd);
        if (wp == SIZE_MINIMIZED || wp == SIZE_MAXIMIZED) g_restore_size = TRUE;
        else if (wp == SIZE_RESTORED && g_restore_size) {
            g_restore_size = FALSE;
            fit_main_window();
        }
        return 0;

    case WM_MEASUREITEM:
        if (((MEASUREITEMSTRUCT *)lp)->CtlType == ODT_MENU) {
            tray_handle_measure((MEASUREITEMSTRUCT *)lp);
            return TRUE;
        }
        break;

    case WM_DRAWITEM:
        if (((DRAWITEMSTRUCT *)lp)->CtlType == ODT_MENU) {
            tray_handle_draw((DRAWITEMSTRUCT *)lp);
            return TRUE;
        }
        break;

    case WM_GETMINMAXINFO:
    {
        MINMAXINFO *mmi = (MINMAXINFO *)lp;
        UINT dpi = GetDpiForWindow(hwnd);
        BOOL resizable_list = !g_grid_active && !g_dialog_height && g_max_rows_height;
        int min_height = g_grid_active ? 460 : resizable_list ? 240 : 80;
        RECT rc = {0, 0, MulDiv(640, dpi, 96), MulDiv(min_height, dpi, 96)};
        AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
        mmi->ptMinTrackSize.x = rc.right - rc.left;
        mmi->ptMinTrackSize.y = rc.bottom - rc.top;
        if (resizable_list) {
            int border = rc.bottom - rc.top - MulDiv(min_height, dpi, 96);
            mmi->ptMaxTrackSize.y = min(mmi->ptMaxTrackSize.y, MulDiv(g_max_rows_height, dpi, 96) + border);
        }
        return 0;
    }

    case WM_ASB_API_REQUEST:
        return asb_api_dispatch((void *)lp);

    case WM_ASB_API_SHUTDOWN:
        DestroyWindow(hwnd);
        return 0;

    case WM_CORE_CHANGED:
        InterlockedExchange(&g_refresh_pending, 0);
        if (g_command_depth || asb_api_busy()) return 0;
        reconcile_displays();
        send_vm_list();
        send_templates();
        return 0;

    case WM_VM_AGENT_STATUS:
    {
        reconcile_displays();
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (!g_grid_active && inst && inst->running && inst->agent_online && !inst->display_suppressed && !inst->shutdown_requested) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (g_displays[i] && vm_display_is_open(g_displays[i])) {
                    ui_log(L"Agent online - switching \"%s\" from RDP to IDD.", inst->name);
                    safe_destroy_rdp(i);
                    do_connect_idd(i, NULL);
                } else if (!g_idd_displays[i] && !inst->shutdown_requested) {
                    do_connect_idd(i, NULL);
                }
                break;
            }
        }
        send_vm_list();
        return 0;
    }

    case WM_VM_IDD_READY:
    {
        reconcile_displays();
        /* lp is a stable per-VM id (UINT64), not a VmInstance*. Resolve
           fresh; returns NULL if the VM was deleted between PostMessage
           and our processing. */
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst && inst->running && !inst->install_complete && !inst->shutdown_requested &&
            (g_grid_active || !inst->display_suppressed)) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (!g_idd_displays[i]) {
                    VmDisplayGrid hidden = {0};
                    ui_log(L"VDD ready - opening IDD display for \"%s\".", inst->name);
                    do_connect_idd(i, g_grid_active ? &hidden : NULL);
                }
                break;
            }
        }
        return 0;
    }

    case WM_VM_HYPERV_VIDEO_OFF:
    {
        reconcile_displays();
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst && inst->running && !inst->display_suppressed) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (g_displays[i] && vm_display_is_open(g_displays[i])) {
                    ui_log(L"Hyper-V Video disabled - switching to IDD.");
                    safe_destroy_rdp(i);
                    if (!g_grid_active) do_connect_idd(i, NULL);
                }
                break;
            }
        }
        send_vm_list();
        return 0;
    }

    case WM_VM_DISPLAY_CLOSED:
    {
        reconcile_displays();
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (wp && wp == vm_display_token(g_displays[i])) safe_destroy_rdp(i);
                else if (wp && wp == vm_display_idd_token(g_idd_displays[i])) safe_destroy_idd(i);
                else break;
                asb_vm_set_display_suppressed((AsbVm)inst, TRUE);
                asb_events_changed();
                break;
            }
        }
        return 0;
    }

    case WM_VM_SHUTDOWN_TIMEOUT:
    {
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        ULONGLONG elapsed = (ULONGLONG)wp;
        if (inst && inst->running && elapsed % 30 < 3)
            ui_log(L"WARNING: VM \"%s\" still shutting down (%llu seconds).", inst->name, elapsed);
        return 0;
    }

    case WM_VM_AGENT_GPUCOPY:
    {
        reconcile_displays();
        VmInstance *inst = asb_find_vm_by_id((UINT64)lp);
        if (inst) {
            int i, count = asb_vm_count();
            for (i = 0; i < count; i++) {
                if (asb_vm_instance(asb_vm_get(i)) != inst) continue;
                if (g_displays[i]) {
                    safe_destroy_rdp(i);
                    ui_log(L"RDP display torn down for \"%s\" (GPU driver activation).", inst->name);
                }
                break;
            }
        }
        return 0;
    }

    case WM_WEBVIEW2_LOG:
    {
        wchar_t *log_text = (wchar_t *)lp;
        if (log_text) { ui_log_post(log_text); free(log_text); }
        return 0;
    }

    case WM_DISK_SPACE:
    {
        wchar_t *response = (wchar_t *)lp;
        if (response) {
            webview2_post(response);
            HeapFree(GetProcessHeap(), 0, response);
        }
        return 0;
    }

    case WM_PREREQ_PROGRESS:
    {
        wchar_t buf[128];
        _snwprintf_s(buf, 128, _TRUNCATE,
            L"{\"type\":\"prereqProgress\",\"pct\":%d}", (int)wp);
        webview2_post(buf);
        return 0;
    }

    case WM_PREREQ_DONE:
    {
        BOOL ok = (BOOL)wp;
        BOOL reboot_required = (BOOL)lp;
        if (ok && !reboot_required) {
            /* Feature enabled, no reboot needed - initialize now */
            g_prereq_ok = TRUE;
            webview2_post(L"{\"type\":\"prereqResult\",\"ok\":true,\"reboot\":false}");
            asb_init();
            if (!asb_api_start(g_hInstance, g_hwnd_main))
                ui_show_alert(L"The local API could not start. See headless.log for details.");
            send_full_state();
        } else if (ok && reboot_required) {
            g_prereq_reboot_pending = TRUE;
            webview2_post(L"{\"type\":\"prereqResult\",\"ok\":true,\"reboot\":true}");
        } else {
            webview2_post(L"{\"type\":\"prereqResult\",\"ok\":false,\"reboot\":false}");
        }
        return 0;
    }

    case WM_SHOW_ALERT:
    {
        wchar_t *msg_text = (wchar_t *)lp;
        if (msg_text) { ui_show_alert(msg_text); free(msg_text); }
        return 0;
    }

    case WM_TRAYICON:
        if (g_command_depth || asb_api_busy()) return 0;
        if (lp == WM_LBUTTONDBLCLK) {
            ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
        } else if (lp == WM_LBUTTONUP || lp == WM_RBUTTONUP) {
            ++g_command_depth;
            tray_show_menu(hwnd);
            --g_command_depth;
            ui_refresh_from_core();
        }
        return 0;

    case WM_CLOSE:
    {
        if (g_command_depth || asb_api_busy()) return 0;
        int i, count = asb_vm_count();
        BOOL has_running = FALSE;
        for (i = 0; i < count; i++) {
            if (asb_vm_is_running(asb_vm_get(i))) { has_running = TRUE; break; }
        }
        if (has_running) {
            if (!asb_get_suppress_tray_warn()) {
                int btn = 0;
                BOOL checked = FALSE;
                TASKDIALOGCONFIG tdc;
                TASKDIALOG_BUTTON buttons[2];

                buttons[0].nButtonID = IDOK;
                buttons[0].pszButtonText = L"Minimize to Tray";
                buttons[1].nButtonID = IDCANCEL;
                buttons[1].pszButtonText = L"Cancel";

                ZeroMemory(&tdc, sizeof(tdc));
                tdc.cbSize = sizeof(tdc);
                tdc.hwndParent = hwnd;
                tdc.pszWindowTitle = L"App Sandbox";
                tdc.pszMainIcon = TD_INFORMATION_ICON;
                tdc.pszMainInstruction = L"VMs are still running";
                tdc.pszContent = L"App Sandbox will minimize to the system tray.\n"
                                 L"Your VMs will continue running in the background.\n\n"
                                 L"Click the tray icon to manage VMs or exit.";
                tdc.pszVerificationText = L"Don't show this again";
                tdc.cButtons = 2;
                tdc.pButtons = buttons;
                tdc.nDefaultButton = IDOK;

                if (FAILED(TaskDialogIndirect(&tdc, &btn, NULL, &checked)) || btn != IDOK)
                    return 0;

                if (checked) {
                    asb_set_suppress_tray_warn(TRUE);
                    asb_save();
                }
            }
            KillTimer(hwnd,IDT_VIEWER_GRID);
            free(g_pending_grid);
            g_pending_grid=NULL;
            exit_viewer_grid();
            ShowWindow(hwnd, SW_HIDE);
            webview2_post(L"{\"type\":\"gridClosed\"}");
            return 0;
        }
        if (confirm_shutdown(hwnd, 0, TRUE, FALSE)) DestroyWindow(hwnd);
        return 0;
    }

    case WM_DESTROY:
    {
        int i;
        free(g_pending_grid);
        g_pending_grid=NULL;
        free(g_grid_status);
        g_grid_status=NULL;
        free(g_vm_menu);
        g_vm_menu=NULL;
        asb_file_forget(0);
        asb_api_stop();
        asb_events_unsubscribe(g_core_subscription);
        g_core_subscription = 0;
        tray_remove();
        webview2_cleanup();
        for (i = 0; i < ASB_MAX_VMS; i++) {
            safe_destroy_rdp(i);
            safe_destroy_idd(i);
        }
        asb_cleanup();
        g_hwnd_main = NULL;
        PostQuitMessage(0);
        return 0;
    }
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}
