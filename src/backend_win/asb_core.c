/*
 * asb_core.c -- App Sandbox Core Library implementation.
 *
 * VM orchestration: persistence, lifecycle (create/start/stop/delete),
 * snapshots, templates, config editing. Notifies consumers via callbacks
 * registered through asb_set_*_callback().
 */

#include <winsock2.h>
#include "asb_core.h"
#include "asb_events.h"
#include "agent_version.h"
#include "api_contract.h"
#include "api_json.h"
#include "headless_vm.h"
#include "../core/file_transfer.h"
#include "hcs_vm.h"
#include "gpu_enum.h"
#include "gpu_hdv.h"
#include "cuda_update.h"
#include "gpu_delivery.h"
#include "hcn_network.h"
#include "disk_util.h"
#include "d3dlayers.h"
#include "snapshot.h"
#include "vmms_cert.h"
#include "vm_agent.h"
#include "vm_ssh_proxy.h"
#include "prereq.h"
#include "ui.h"
#include "../core/linux_deps.h"
#include "../../tools/transport/asb_clipboard_temp.h"

#include <stdio.h>
#include <limits.h>
#include <io.h>
#include <stdlib.h>
#include <shlobj.h>
#include <aclapi.h>
#include <stdarg.h>
#include <virtdisk.h>
#pragma comment(lib, "virtdisk.lib")

/* ---- DLL module handle (for locating iso-patch.exe, resources, etc.) ---- */

static HMODULE g_dll_module = NULL;

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
    (void)lpvReserved;
    if (fdwReason == DLL_PROCESS_ATTACH)
        g_dll_module = hinstDLL;
    return TRUE;
}

/* ---- Handle conversion macros ---- */

#define vm_inst(h)    ((VmInstance *)(h))
#define vm_handle(p)  ((AsbVm)(p))

/* ---- Globals ---- */

static GpuList g_gpu_list;

static const GpuInfo *find_gpu(const wchar_t *gpu_id)
{
    int i;
    static const GpuInfo vulkan = { .name = L"App Sandbox Vulkan GPU", .interface_path = ASB_VULKAN_GPU_ID };
    if (!gpu_id || !gpu_id[0]) return NULL;
    if (!_wcsicmp(gpu_id, ASB_VULKAN_GPU_ID)) return &vulkan;
    for (i = 0; i < g_gpu_list.count; i++) {
        if (_wcsicmp(g_gpu_list.gpus[i].interface_path, gpu_id) == 0)
            return &g_gpu_list.gpus[i];
    }
    return NULL;
}

static void update_vm_gpu_name(VmInstance *vm)
{
    const GpuInfo *gpu = find_gpu(vm->gpu_id);
    wcscpy_s(vm->gpu_name, ARRAYSIZE(vm->gpu_name),
        vm->gpu_mode == GPU_DEFAULT ? (gpu ? gpu->name : L"Default GPU") : L"None");
}

static int configured_gpu_memory(const wchar_t *gpu_id, const wchar_t *os_type, BOOL is_template, int memory_mb)
{
    if (is_template || !gpu_id || _wcsicmp(gpu_id, ASB_VULKAN_GPU_ID) ||
        !os_type || _wcsicmp(os_type, L"Windows")) return 0;
    return asb_api_gpu_memory_mb(memory_mb);
}

static BOOL resolve_vm_gpu_selection(VmInstance *vm)
{
    BOOL changed = FALSE;
    if (vm->gpu_mode > GPU_DEFAULT) {
        vm->gpu_mode = GPU_DEFAULT;
        vm->gpu_id[0] = L'\0';
        changed = TRUE;
    }
    if (vm->gpu_id[0]) {
        const GpuInfo *gpu = find_gpu(vm->gpu_id);
        if (vm->gpu_mode != GPU_DEFAULT || !gpu || (_wcsicmp(vm->gpu_id, ASB_VULKAN_GPU_ID) && !gpu_is_available(vm->gpu_id))) {
            vm->gpu_id[0] = L'\0';
            vm->gpu_mode = GPU_DEFAULT;
            changed = TRUE;
        } else if (wcscmp(vm->gpu_id, gpu->interface_path) != 0) {
            wcscpy_s(vm->gpu_id, ARRAYSIZE(vm->gpu_id), gpu->interface_path);
            changed = TRUE;
        }
    }
    int memory_mb = configured_gpu_memory(vm->gpu_id, vm->os_type, vm->is_template, vm->gpu_memory_mb);
    if (memory_mb != vm->gpu_memory_mb) {
        vm->gpu_memory_mb = memory_mb;
        changed = TRUE;
    }
    update_vm_gpu_name(vm);
    return changed;
}

ASB_API const wchar_t *asb_validate_gpu_selection(int gpu_mode, const wchar_t *gpu_id)
{
    if (gpu_mode < GPU_NONE || gpu_mode > GPU_DEFAULT)
        return L"Invalid GPU mode.";
    if (!gpu_id || !gpu_id[0]) return NULL;
    if (wcslen(gpu_id) >= ARRAYSIZE(g_gpu_list.gpus[0].interface_path))
        return L"GPU identifier is too long.";
    if (gpu_mode != GPU_DEFAULT)
        return L"A specific GPU requires Default GPU mode.";
    if (!_wcsicmp(gpu_id, ASB_VULKAN_GPU_ID)) {
#if defined(ASB_VULKAN_WORKER) && defined(_M_X64)
        return NULL;
#else
        return L"This build does not include the Vulkan HDV worker.";
#endif
    }
    if (!find_gpu(gpu_id) || !gpu_is_available(gpu_id))
        return L"The selected GPU is no longer available. Choose another GPU or Default GPU.";
    return NULL;
}

/* Prepare the GL mapping-layer Plan9 share for a Windows GPU guest: ensure the
 * D3D mapping layers (OpenCL/Vulkan/dxil) are fetched/cached on the host, stage
 * Mesa's standalone OpenGL trio (opengl32/gallium_wgl/z-1) alongside them, then
 * append the "AppSandbox.GlLayers" share. The guest agent copies this share
 * AFTER the GPU driver shares and provisions it (deploys the Mesa trio + dxil.dll
 * to System32, sets the Khronos OpenCL/Vulkan ICD keys). Best-effort: if the
 * layers can't be fetched, no share is added and GL/CL/Vulkan acceleration is
 * simply unavailable.
 *
 * The Mesa trio is vendored prebuilt per-arch (tools/win-mesa-gl/prebuilt) and
 * staged into resources\win-mesa-gl by the build (only this build's arch, since
 * host arch == guest arch). We copy it flat into the share dir, matching the
 * flat layout the share already uses for the MS mapping layers. */
static void prepare_gl_layers_share(GpuDriverShareList *shares)
{
    static const wchar_t *const mesa_trio[] = {
        L"opengl32.dll", L"gallium_wgl.dll", L"z-1.dll",
#if defined(_M_ARM64)
        L"appsandbox-mesa-opengl32.dll",
#endif
    };
    wchar_t dir[MAX_PATH], exe[MAX_PATH], res[MAX_PATH];
    wchar_t src[MAX_PATH], dst[MAX_PATH], *slash;
    int i;

    if (!d3dlayers_ensure_cached(dir, MAX_PATH))
        return;

    /* Locate the staged Mesa trio (resources\win-mesa-gl beside the exe). */
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    slash = wcsrchr(exe, L'\\');
    if (slash) *slash = L'\0';
    swprintf_s(res, MAX_PATH, L"%s\\resources\\win-mesa-gl", exe);
    if (GetFileAttributesW(res) == INVALID_FILE_ATTRIBUTES)
        swprintf_s(res, MAX_PATH, L"%s\\win-mesa-gl", exe);

    /* Copy the trio flat into the share dir so it rides to the guest with the
     * other mapping layers; the agent deploys it into System32. */
    for (i = 0; i < (int)(sizeof(mesa_trio) / sizeof(mesa_trio[0])); i++) {
        swprintf_s(src, MAX_PATH, L"%s\\%s", res, mesa_trio[i]);
        swprintf_s(dst, MAX_PATH, L"%s\\%s", dir, mesa_trio[i]);
        CopyFileW(src, dst, FALSE);  /* best-effort; trio may not be staged yet */
    }

    gpu_append_gl_layers_share(shares, dir);
}

static void asb_log(const wchar_t *fmt, ...);

static BOOL vulkan_driver_share(GpuDriverShare *share)
{
#if defined(ASB_VULKAN_WORKER) && defined(_M_X64)
    wchar_t *slash;
    DWORD n = GetModuleFileNameW(g_dll_module, share->host_path, MAX_PATH);
    if (!n || n >= MAX_PATH || !(slash = wcsrchr(share->host_path, L'\\'))) return FALSE;
    *slash = 0;
    if (wcscat_s(share->host_path, MAX_PATH, L"\\drivers\\asbvulkan")) return FALSE;
    if (GetFileAttributesW(share->host_path) == INVALID_FILE_ATTRIBUTES) return FALSE;
    wcscpy_s(share->share_name, ARRAYSIZE(share->share_name), L"AppSandbox.Drv.Vulkan");
    wcscpy_s(share->guest_path, MAX_PATH,
             L"C:\\Windows\\AppSandbox\\drivers\\asbvulkan");
    share->file_filter[0] = 0;
    static const wchar_t *const files[] = { L"asbvulkan.inf", L"asbvulkan.sys", L"asbvulkan.cat",
                                           L"asb_umd12.dll", L"asb-dxcompiler-x64.dll" };
    for (size_t i = 0; i < ARRAYSIZE(files); ++i) {
        wchar_t path[MAX_PATH];
        if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\%s", share->host_path, files[i]) < 0) return FALSE;
        DWORD attributes = GetFileAttributesW(path);
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return FALSE;
        if (i) wcscat_s(share->file_filter, ARRAYSIZE(share->file_filter), L";");
        wcscat_s(share->file_filter, ARRAYSIZE(share->file_filter), files[i]);
    }
    return TRUE;
#else
    (void)share;
    return FALSE;
#endif
}

static void prepare_gpu_driver_shares(VmConfig *config, BOOL for_boot)
{
    GpuList *current = NULL, *gpus = &g_gpu_list;
    BOOL windows;
    config->gpu_shares.count = 0;
    if (config->gpu_mode != GPU_DEFAULT || config->is_template) return;
    windows = _wcsicmp(config->os_type, L"Windows") == 0;
    if (!_wcsicmp(config->gpu_id, ASB_VULKAN_GPU_ID)) {
        if (windows && !for_boot && vulkan_driver_share(&config->gpu_shares.shares[0]))
            config->gpu_shares.count = 1;
        return;
    }
#if defined(_M_X64)
    if (windows && for_boot) {
        int i;
        for (i = 0; i < g_gpu_list.count; i++) {
            const GpuInfo *gpu = &g_gpu_list.gpus[i];
            if (_wcsicmp(gpu->service, L"nvlddmkm") ||
                (config->gpu_id[0] && _wcsicmp(gpu->interface_path, config->gpu_id)))
                continue;
            current = calloc(1, sizeof(*current));
            if (current && gpu_enumerate(current)) gpus = current;
            break;
        }
    }
#endif
    gpu_get_driver_shares(gpus, &config->gpu_shares);
    if (_wcsicmp(config->os_type, L"Linux") == 0)
        gpu_append_lxsslib_share(&config->gpu_shares);
    else if (windows) {
        gpu_append_amd_gl_vk_driver_shares(gpus, &config->gpu_shares);
        if (for_boot) {
            gpu_append_nvidia_drs_share(gpus, &config->gpu_shares);
            gpu_append_nvidia_graphics_shim_share(gpus, &config->gpu_shares);
            prepare_gl_layers_share(&config->gpu_shares);
            if (gpus == current && !cuda_prepare_driver_share(gpus, config->gpu_id, &config->gpu_shares))
                asb_log(L"CUDA preparation failed (error %lu). Using the standard NVIDIA share.", GetLastError());
        }
    }
    free(current);
}

typedef struct {
    VmInstance vm;
    SnapshotTree snapshots;
} VmRecord;
static VmRecord g_vm_storage[ASB_MAX_VMS];
static VmRecord *g_vm_order[ASB_MAX_VMS];
#define VM_AT(index) (g_vm_order[(index)]->vm)
#define SNAP_AT(index) (g_vm_order[(index)]->snapshots)
static int g_vm_count = 0;
static BOOL g_config_load_failed;

/* Monotonically-increasing per-VM ID. Never reused; 0 is reserved as
   "unassigned." Used by long-lived threads (agent, IDD probe) so they
   keep working across compactions of g_vms[]. */

static void remove_vm_record(int index)
{
    VmRecord *removed = g_vm_order[index];
    int j;
    for (j = index; j < g_vm_count - 1; ++j) g_vm_order[j] = g_vm_order[j + 1];
    g_vm_order[--g_vm_count] = removed;
    if (removed->vm.start_thread) CloseHandle(removed->vm.start_thread);
    ZeroMemory(removed, sizeof(*removed));
}

typedef struct {
    wchar_t name[256];
    wchar_t os_type[32];
    wchar_t image_path[MAX_PATH];
    wchar_t vhdx_path[MAX_PATH];
    AsbTemplateId unique_id;
    DWORD hdd_gb;
} TemplateInfo;
static TemplateInfo g_templates[ASB_MAX_TEMPLATES];
static int g_template_count = 0;

typedef struct {
    HANDLE thread;
    HANDLE cancel_event;
    wchar_t source[MAX_PATH];
} TemplateCopy;
static TemplateCopy g_template_copies[ASB_MAX_VMS];

static void release_template_copy(TemplateCopy *copy)
{
    if (copy->thread) CloseHandle(copy->thread);
    if (copy->cancel_event) CloseHandle(copy->cancel_event);
    ZeroMemory(copy, sizeof(*copy));
}

static void stop_template_copies(void)
{
    int i;
    for (i = 0; i < ASB_MAX_VMS; i++)
        if (g_template_copies[i].cancel_event) SetEvent(g_template_copies[i].cancel_event);
    for (i = 0; i < ASB_MAX_VMS; i++) {
        if (g_template_copies[i].thread)
            WaitForSingleObject(g_template_copies[i].thread, INFINITE);
        release_template_copy(&g_template_copies[i]);
    }
}

static wchar_t g_last_iso_path[MAX_PATH] = { 0 };
static BOOL g_suppress_tray_warn = FALSE;
static int g_api_port = ASB_API_DEFAULT_PORT;

static CRITICAL_SECTION g_cs;
static BOOL g_initialized = FALSE;

ASB_API const GpuInfo *asb_vulkan_gpu(int *max_memory_mb)
{
    int ceiling = asb_gpu_hdv_memory_ceiling_mb();
    if (max_memory_mb) *max_memory_mb = ceiling;
    GpuDriverShare share;
    return ceiling >= ASB_API_MIN_GPU_MEMORY_MB && vulkan_driver_share(&share) ? find_gpu(ASB_VULKAN_GPU_ID) : NULL;
}

ASB_API const wchar_t *asb_validate_gpu_config(int gpu_mode, const wchar_t *gpu_id, int gpu_memory_mb,
                                               const wchar_t *os_type, BOOL is_template, DWORD ram_mb)
{
    const wchar_t *error = asb_validate_gpu_selection(gpu_mode, gpu_id);
    if (error) return error;
    if (!gpu_id || _wcsicmp(gpu_id, ASB_VULKAN_GPU_ID))
        return gpu_memory_mb ? L"Dedicated GPU memory requires App Sandbox Vulkan GPU." : NULL;
    int requested = configured_gpu_memory(gpu_id, os_type, is_template, gpu_memory_mb);
    if (!requested)
        return L"App Sandbox Vulkan GPU requires a Windows VM and cannot be used for a template build.";
    if (requested < ASB_API_MIN_GPU_MEMORY_MB)
        return L"Dedicated GPU memory must be at least 2 GB (2048 MiB).";
    MEMORYSTATUSEX memory = { sizeof(memory) };
    int ceiling = asb_gpu_hdv_memory_ceiling_mb();
    if (!ceiling || !GlobalMemoryStatusEx(&memory))
        return L"App Sandbox Vulkan GPU is unavailable on this host.";
    int64_t total = (int64_t)(memory.ullTotalPhys >> 20);
    int64_t reserved = ram_mb ? ram_mb : asb_api_default_ram_mb((uint64_t)total);
    if (g_initialized) {
        EnterCriticalSection(&g_cs);
        for (int i = 0; i < g_vm_count; ++i) {
            VmInstance *vm = &VM_AT(i);
            if (!vm->building_vhdx && !vm->starting && !vm->running) continue;
            reserved += vm->ram_mb;
            if (vm->gpu_memory_mb > 0) reserved += vm->gpu_memory_mb;
        }
        LeaveCriticalSection(&g_cs);
    }
    int available = asb_api_available_gpu_memory_mb(total, reserved, ceiling);
    if (requested > available) {
        static __declspec(thread) wchar_t message[160];
        swprintf_s(message, ARRAYSIZE(message), L"Only %d MiB of GPU memory is available. Free host memory or reduce the VM allocation.", available);
        return message;
    }
    return NULL;
}

/* ---- Callbacks ---- */

static AsbLogCallback       g_log_cb       = NULL;
static void                *g_log_ud       = NULL;
static AsbStateCallback     g_state_cb     = NULL;
static void                *g_state_ud     = NULL;
static AsbProgressCallback  g_progress_cb  = NULL;
static void                *g_progress_ud  = NULL;
static AsbAlertCallback     g_alert_cb     = NULL;
static void                *g_alert_ud     = NULL;
static AsbVmRemovedCallback g_removed_cb   = NULL;
static void                *g_removed_ud   = NULL;

static void core_event(int type, AsbVm vm, int value, const wchar_t *message, BOOL staging)
{
    CoreVmEvent event = {0};
    char text[16384];
    event.vm_id = vm ? vm_inst(vm)->unique_id : 0;
    event.is_template=vm && vm_inst(vm)->is_template;
    event.type = type; event.int_value = value; event.staging = staging;
    if (vm) WideCharToMultiByte(CP_UTF8, 0, asb_vm_name(vm), -1,
                               event.vm_name, sizeof(event.vm_name), NULL, NULL);
    if (message) {
        text[0] = 0;
        WideCharToMultiByte(CP_UTF8, 0, message, -1, text, sizeof(text), NULL, NULL);
        event.str_value = text;
    }
    asb_events_emit(&event);
}
static void notify_log(const wchar_t *s, void *ud) {
    if (g_log_cb) g_log_cb(s, ud);
    core_event(CORE_VM_EVENT_LOG, NULL, 0, s, FALSE);
}
static void notify_alert(const wchar_t *s, void *ud) {
    if (g_alert_cb) g_alert_cb(s, ud);
    core_event(CORE_VM_EVENT_ALERT, NULL, 0, s, FALSE);
}
static void notify_state(AsbVm vm, BOOL running, void *ud) {
    if (g_state_cb) g_state_cb(vm, running, ud);
    core_event(CORE_VM_EVENT_STATE_CHANGED, vm, running, NULL, FALSE);
}
static void notify_progress(AsbVm vm, int pct, BOOL staging, void *ud) {
    if (g_progress_cb) g_progress_cb(vm, pct, staging, ud);
    core_event(CORE_VM_EVENT_PROGRESS, vm, pct, NULL, staging);
}
static void notify_removed(int index, void *ud) {
    if (g_removed_cb) g_removed_cb(index, ud);
    asb_events_changed();
}

/* ---- Internal logging (writes to appsandbox.log and the registered log callback) ---- */

static void asb_log(const wchar_t *fmt, ...)
{
    wchar_t buf[4096];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buf, 4096, _TRUNCATE, fmt, args);
    va_end(args);

    /* Write to log file */
    {
        FILE *lf = NULL;
        if (_wfopen_s(&lf, L"appsandbox.log", L"a") == 0 && lf) {
            fwprintf(lf, L"%s\n", buf);
            fclose(lf);
        }
    }

    notify_log(buf, g_log_ud);
}

static void asb_alert(const wchar_t *message)
{
    notify_alert(message, g_alert_ud);
}

/* ---- Public: ui_log (called by shared modules like hcs_vm.c, etc.) ---- */

ASB_API void ui_log(const wchar_t *fmt, ...)
{
    wchar_t buf[4096];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buf, 4096, _TRUNCATE, fmt, args);
    va_end(args);

    /* Write to log file */
    {
        FILE *lf = NULL;
        if (_wfopen_s(&lf, L"appsandbox.log", L"a") == 0 && lf) {
            fwprintf(lf, L"%s\n", buf);
            fclose(lf);
        }
    }

    notify_log(buf, g_log_ud);
}

/* ---- IDD probe (detect VDD availability during install) ---- */

#define AF_HYPERV       34
#define HV_PROTOCOL_RAW 1

typedef struct _SOCKADDR_HV_PROBE {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV_PROBE;

/* Frame channel: {A5B0CAFE-0002-4000-8000-000000000001} for Windows guests.
   Linux guests resolve to the AF_VSOCK template GUID instead — see
   hcs_service_guid(os_type, 2, ...). */
static const GUID IDD_FRAME_SERVICE_GUID =
    { 0xa5b0cafe, 0x0002, 0x4000, { 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } };

#define WM_VM_IDD_READY (WM_APP + 7)

static HWND g_idd_probe_hwnd = NULL;

ASB_API void asb_idd_probe_set_hwnd(HWND hwnd)
{
    g_idd_probe_hwnd = hwnd;
}

static DWORD WINAPI idd_probe_thread_proc(LPVOID param)
{
    UINT64 vm_id = (UINT64)(ULONG_PTR)param;
    VmInstance *vm;
    SOCKET s;
    SOCKADDR_HV_PROBE addr;
    u_long nonblock;
    fd_set wfds, efds;
    struct timeval tv;

    vm = asb_find_vm_by_id(vm_id);
    if (!vm) return 0;
    asb_log(L"IDD probe: starting for \"%s\"", vm->name);

    /* Resolve VM by stable id each iteration. Returns NULL if the VM
       has been deleted, so a single shift+compaction of g_vms[] can no
       longer leave us holding a stale pointer. */
    while ((vm = asb_find_vm_by_id(vm_id)) != NULL &&
           !vm->idd_probe_stop && vm->running && !vm->install_complete) {
        /* Try to connect to VDD frame service */
        static const GUID zero_guid = {0};
        GUID runtime_id = vm->runtime_id;

        if (memcmp(&runtime_id, &zero_guid, sizeof(GUID)) == 0) {
            if (!hcs_find_runtime_id(vm->name, &runtime_id))  {
                Sleep(3000);
                continue;
            }
            vm->runtime_id = runtime_id;
        }

        s = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
        if (s == INVALID_SOCKET) {
            Sleep(3000);
            continue;
        }

        nonblock = 1;
        ioctlsocket(s, FIONBIO, &nonblock);

        memset(&addr, 0, sizeof(addr));
        addr.Family = AF_HYPERV;
        addr.VmId = runtime_id;
        hcs_service_guid(vm->os_type, 2, &addr.ServiceId);

        if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            if (WSAGetLastError() != WSAEWOULDBLOCK) {
                closesocket(s);
                Sleep(3000);
                continue;
            }

            FD_ZERO(&wfds);
            FD_ZERO(&efds);
            FD_SET(s, &wfds);
            FD_SET(s, &efds);
            tv.tv_sec = 3;
            tv.tv_usec = 0;

            if (select(0, NULL, &wfds, &efds, &tv) <= 0 || FD_ISSET(s, &efds)) {
                closesocket(s);
                continue;  /* timeout or error - VDD not ready yet */
            }
        }

        /* Connection succeeded - VDD is accepting frames.
           Re-resolve vm one last time inside this branch; vm could
           have been shifted/deleted between the loop test and now. */
        closesocket(s);

        vm = asb_find_vm_by_id(vm_id);
        if (vm && !vm->idd_probe_stop && vm->running && !vm->install_complete) {
            asb_log(L"IDD probe: VDD ready for \"%s\", opening display", vm->name);
            /* Pass the stable ID, not a VmInstance*: the UI thread looks
               it up freshly with asb_find_vm_by_id before acting. */
            if (g_idd_probe_hwnd)
                PostMessageW(g_idd_probe_hwnd, WM_VM_IDD_READY, 0, (LPARAM)vm_id);
        }
        break;
    }

    /* vm may have been deleted; re-resolve before logging the exit. */
    vm = asb_find_vm_by_id(vm_id);
    asb_log(L"IDD probe: exiting for \"%s\"", vm ? vm->name : L"(deleted)");
    return 0;
}

static void idd_probe_start(VmInstance *vm)
{
    /* The probe exists only to AUTO-OPEN the display in the GUI: it posts
       WM_VM_IDD_READY to g_idd_probe_hwnd when the VDD comes up. With no hwnd
       (the headless daemon) there is nothing to notify, and auto-opening a window
       the CLI caller didn't ask for would be wrong -- so don't run it. Headless
       opens the display only on an explicit request, gated by asb_vm_idd_ready. */
    if (!g_idd_probe_hwnd) return;
    if (vm->idd_probe_thread) return;
    if (vm->install_complete) return;
    if (vm->is_template) return;

    vm->idd_probe_stop = FALSE;
    /* Pass stable ID, not pointer -- the thread is long-lived and must
       survive g_vms[] compaction. */
    vm->idd_probe_thread = CreateThread(NULL, 0, idd_probe_thread_proc,
                                         (LPVOID)(ULONG_PTR)vm->unique_id, 0, NULL);
}

static void idd_probe_stop(VmInstance *vm)
{
    if (!vm->idd_probe_thread) return;
    vm->idd_probe_stop = TRUE;
    WaitForSingleObject(vm->idd_probe_thread, 5000);
    CloseHandle(vm->idd_probe_thread);
    vm->idd_probe_thread = NULL;
}

/* ---- Handle helpers ---- */

static int vm_index_of(AsbVm vm)
{
    int idx;
    if (!vm) return -1;
    for (idx = 0; idx < g_vm_count; ++idx)
        if (vm_inst(vm) == &VM_AT(idx)) return idx;
    return -1;
}

ASB_API VmInstance *asb_find_vm_by_id(UINT64 id)
{
    int i;
    if (id == 0) return NULL;
    for (i = 0; i < g_vm_count; i++) {
        if (VM_AT(i).unique_id == id) return &VM_AT(i);
    }
    return NULL;
}

/* ---- Per-VM state JSON (beside disk.vhdx) ---- */

static BOOL get_state_json_path(const wchar_t *vhdx_path, wchar_t *out, size_t out_len)
{
    wchar_t dir[MAX_PATH];
    return get_vm_disk_root(vhdx_path, dir) &&
        swprintf_s(out, out_len, L"%s\\vm_state.json", dir) > 0;
}

void vm_save_state_json(VmInstance *vm)
{
    wchar_t path[MAX_PATH], temporary[MAX_PATH];
    FILE *f;
    vm->state_save_pending = TRUE;
    if (!get_state_json_path(vm->vhdx_path, path, ARRAYSIZE(path)) ||
        swprintf_s(temporary, ARRAYSIZE(temporary), L"%s.tmp", path) < 0) return;

    BOOL ok = _wfopen_s(&f, temporary, L"w") == 0 && f;
    if (ok) {
        char version[ASB_AGENT_VERSION_TEXT_SIZE];
        asb_agent_version_format((uint32_t)vm->agent_version, version);
        ok = fprintf(f, "{\"installComplete\":%d,\"diskResizeSupported\":%d,\"agentVersion\":\"%s\"}\n",
                     vm->install_complete != 0, vm->disk_resize_supported != 0, version) > 0 && !ferror(f);
        if (fclose(f) != 0) ok = FALSE;
        if (ok) ok = MoveFileExW(temporary, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }
    if (ok) {
        vm->state_save_pending = FALSE;
        InterlockedExchange(&vm->legacy_disk_resize_supported, FALSE);
    } else {
        DeleteFileW(temporary);
        asb_log(L"Could not save VM state for \"%s\".", vm->name);
    }
}

static BOOL read_vm_state_json(const wchar_t *path, wchar_t *buf, size_t count)
{
    FILE *f;
    if (_wfopen_s(&f, path, L"r,ccs=UTF-8") != 0 || !f) return FALSE;
    BOOL ok = fgetws(buf, (int)count, f) != NULL;
    fclose(f);
    return ok;
}

static void load_vm_state_json(VmInstance *vm)
{
    wchar_t path[MAX_PATH], buf[256];
    int installed = 0;
    BOOL has_path = get_state_json_path(vm->vhdx_path, path, ARRAYSIZE(path));
    if (has_path && read_vm_state_json(path, buf, ARRAYSIZE(buf))) {
        api_json_get_int(buf, L"installComplete", &installed);
        wchar_t value[ASB_AGENT_VERSION_TEXT_SIZE];
        int disk_resize;
        if (api_json_get_int(buf, L"diskResizeSupported", &disk_resize)) {
            vm->disk_resize_supported = disk_resize != 0;
            vm->legacy_disk_resize_supported = FALSE;
        }
        char text[ASB_AGENT_VERSION_TEXT_SIZE];
        if (api_json_get_string(buf, L"agentVersion", value, ARRAYSIZE(value)) &&
            WideCharToMultiByte(CP_UTF8, 0, value, -1, text, sizeof(text), NULL, NULL))
            vm->agent_version = (LONG)asb_agent_version_parse(text);
    }
    if (has_path && !vm->install_complete && installed != 1) {
        const wchar_t *slash = wcsrchr(vm->vhdx_path, L'\\');
        wchar_t legacy_path[MAX_PATH];
        if (slash && swprintf_s(legacy_path, ARRAYSIZE(legacy_path), L"%.*s\\vm_state.json",
                               (int)(slash - vm->vhdx_path), vm->vhdx_path) > 0 &&
            _wcsicmp(legacy_path, path) && read_vm_state_json(legacy_path, buf, ARRAYSIZE(buf)))
            api_json_get_int(buf, L"installComplete", &installed);
    }
    if (installed == 1) vm->install_complete = TRUE;
    if (vm->legacy_disk_resize_supported) vm_save_state_json(vm);
}

/* ---- Config file path ---- */

static void get_config_path(wchar_t *out, size_t out_len)
{
    wchar_t base[MAX_PATH];
    if (!GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH))
        wcscpy_s(base, MAX_PATH, L"C:\\ProgramData");
    swprintf_s(out, out_len, L"%s\\AppSandbox\\vms.cfg", base);
}

/* Ensure the AppSandbox SSH keypair exists under %ProgramData%\AppSandbox\ssh\,
   creating an ed25519 pair (via the system ssh-keygen) if absent, and return its
   public-key line in pubkey_out (newline-trimmed). ed25519 keeps the public key
   short enough to fit the agent's command buffer. The private key stays host-side
   so clients can connect with `ssh -i id_appsandbox`. Returns TRUE on success. */
static BOOL ensure_appsandbox_ssh_key(wchar_t *pubkey_out, int cap)
{
    wchar_t base[MAX_PATH], ssh_dir[MAX_PATH], priv[MAX_PATH], pub[MAX_PATH];
    char line[1024] = {0};
    FILE *f = NULL;

    if (cap > 0) pubkey_out[0] = 0;
    if (!GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH))
        wcscpy_s(base, MAX_PATH, L"C:\\ProgramData");
    swprintf_s(ssh_dir, MAX_PATH, L"%s\\AppSandbox\\ssh", base);
    swprintf_s(priv, MAX_PATH, L"%s\\id_appsandbox", ssh_dir);
    swprintf_s(pub,  MAX_PATH, L"%s\\id_appsandbox.pub", ssh_dir);

    if (GetFileAttributesW(pub) == INVALID_FILE_ATTRIBUTES) {
        wchar_t dir1[MAX_PATH], sysdir[MAX_PATH], keygen[MAX_PATH], cmdline[1280];
        STARTUPINFOW si; PROCESS_INFORMATION pi;
        swprintf_s(dir1, MAX_PATH, L"%s\\AppSandbox", base);
        CreateDirectoryW(dir1, NULL);
        CreateDirectoryW(ssh_dir, NULL);
        DeleteFileW(priv);   /* avoid ssh-keygen's interactive overwrite prompt on a partial key */
        GetSystemDirectoryW(sysdir, MAX_PATH);
        swprintf_s(keygen, MAX_PATH, L"%s\\OpenSSH\\ssh-keygen.exe", sysdir);
        swprintf_s(cmdline, 1280, L"\"%s\" -t ed25519 -f \"%s\" -N \"\" -C appsandbox -q", keygen, priv);
        ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
        ZeroMemory(&pi, sizeof(pi));
        if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            asb_log(L"ssh key: ssh-keygen launch failed (%lu)", GetLastError());
            return FALSE;
        }
        /* Check the outcome: a timed-out or failed ssh-keygen must not leave
           partial key material behind to be trusted on the next run (the
           regen check above keys only on the .pub existing). */
        {
            DWORD wait_rc = WaitForSingleObject(pi.hProcess, 30000);
            DWORD exit_rc = 1;
            if (wait_rc == WAIT_OBJECT_0)
                GetExitCodeProcess(pi.hProcess, &exit_rc);
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
            if (wait_rc != WAIT_OBJECT_0 || exit_rc != 0) {
                asb_log(L"ssh key: ssh-keygen failed (wait=%lu exit=%lu)", wait_rc, exit_rc);
                DeleteFileW(priv);
                DeleteFileW(pub);
                return FALSE;
            }
        }
        asb_log(L"ssh key: generated AppSandbox keypair at %s", priv);
    }

    if (_wfopen_s(&f, pub, L"r") != 0 || !f) {
        asb_log(L"ssh key: cannot read public key %s", pub);
        return FALSE;
    }
    if (fgets(line, sizeof(line), f)) {
        int n = (int)strlen(line);
        while (n > 0 && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
    }
    fclose(f);
    MultiByteToWideChar(CP_UTF8, 0, line, -1, pubkey_out, cap);
    return pubkey_out[0] != 0;
}

/* ---- Persistence: save VM list ---- */

static DWORD config_allow_user_write(const wchar_t *path)
{
    HANDLE file=INVALID_HANDLE_VALUE,token=NULL;
    TOKEN_USER *user=NULL;
    PSECURITY_DESCRIPTOR descriptor=NULL;
    PACL previous=NULL,updated=NULL;
    DWORD error=ERROR_SUCCESS,size=0;
    BY_HANDLE_FILE_INFORMATION info;
    file=CreateFileW(path,READ_CONTROL|WRITE_DAC|FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,NULL,OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT,NULL);
    if (file==INVALID_HANDLE_VALUE) { error=GetLastError();goto done; }
    if (!GetFileInformationByHandle(file,&info)) { error=GetLastError();goto done; }
    if ((info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)) ||
        info.nNumberOfLinks!=1) { error=ERROR_INVALID_DATA;goto done; }
    if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token)) { error=GetLastError();goto done; }
    GetTokenInformation(token,TokenUser,NULL,0,&size);
    if (!size) { error=GetLastError();goto done; }
    user=malloc(size);
    if (!user) { error=ERROR_NOT_ENOUGH_MEMORY;goto done; }
    if (!GetTokenInformation(token,TokenUser,user,size,&size)) { error=GetLastError();goto done; }
    error=GetSecurityInfo(file,SE_FILE_OBJECT,DACL_SECURITY_INFORMATION,NULL,NULL,&previous,NULL,&descriptor);
    if (error || !previous) goto done;
    EXPLICIT_ACCESSW access={0};
    access.grfAccessPermissions=FILE_GENERIC_READ|FILE_GENERIC_WRITE|DELETE;
    access.grfAccessMode=GRANT_ACCESS;
    access.grfInheritance=NO_INHERITANCE;
    access.Trustee.TrusteeForm=TRUSTEE_IS_SID;
    access.Trustee.TrusteeType=TRUSTEE_IS_USER;
    access.Trustee.ptstrName=(LPWSTR)user->User.Sid;
    error=SetEntriesInAclW(1,&access,previous,&updated);
    if (!error) error=SetSecurityInfo(file,SE_FILE_OBJECT,DACL_SECURITY_INFORMATION,NULL,NULL,updated,NULL);
done:
    if (updated) LocalFree(updated);
    if (descriptor) LocalFree(descriptor);
    free(user);
    if (token) CloseHandle(token);
    if (file!=INVALID_HANDLE_VALUE) CloseHandle(file);
    return error;
}

static BOOL save_vm_list(void)
{
    if (g_config_load_failed) return FALSE;
    asb_events_changed();
    wchar_t path[MAX_PATH], temporary[MAX_PATH], directory[MAX_PATH];
    FILE *f;
    int i;

    get_config_path(path, MAX_PATH);

    wcscpy_s(directory, MAX_PATH, path);
    wchar_t *slash = wcsrchr(directory, L'\\');
    if (!slash) return FALSE;
    *slash = 0;
    if (!GetTempFileNameW(directory, L"asb", 0, temporary)) {
        asb_alert(L"Cannot save VM configuration; the previous file was preserved.");
        return FALSE;
    }
    if (_wfopen_s(&f, temporary, L"w,ccs=UTF-8") != 0 || !f) {
        DeleteFileW(temporary);
        asb_alert(L"Cannot save VM configuration; the previous file was preserved.");
        return FALSE;
    }

    fwprintf(f, L"[Settings]\nApiPort=%d\n", g_api_port);
    if (g_last_iso_path[0] != L'\0')
        fwprintf(f, L"LastIsoPath=%s\n", g_last_iso_path);
    if (g_suppress_tray_warn)
        fwprintf(f, L"SuppressTrayWarn=1\n");
    fwprintf(f, L"\n");

    for (i = 0; i < g_template_count; i++) {
        fwprintf(f, L"[Template]\n");
        wchar_t template_id[ASB_TEMPLATE_ID_TEXT_SIZE];
        asb_template_id_format_w(g_templates[i].unique_id,template_id);
        fwprintf(f,L"Id=%s\n",template_id);
        fwprintf(f,L"HddGB=%lu\n",g_templates[i].hdd_gb);
        fwprintf(f, L"Name=%s\n", g_templates[i].name);
        fwprintf(f, L"OsType=%s\n", g_templates[i].os_type);
        fwprintf(f, L"ImagePath=%s\n", g_templates[i].image_path);
        fwprintf(f, L"VhdxPath=%s\n\n", g_templates[i].vhdx_path);
    }

    for (i = 0; i < g_vm_count; i++) {
        if (VM_AT(i).building_vhdx) continue;
        fwprintf(f, L"[VM]\n");
        wchar_t id[ASB_TEMPLATE_ID_TEXT_SIZE];
        asb_resource_id_format_w(VM_AT(i).unique_id,VM_AT(i).is_template,id);
        fwprintf(f, L"Id=%s\n", id);
        fwprintf(f, L"Name=%s\n", VM_AT(i).name);
        fwprintf(f, L"OsType=%s\n", VM_AT(i).os_type);
        fwprintf(f, L"ImagePath=%s\n", VM_AT(i).image_path);
        fwprintf(f, L"VhdxPath=%s\n", VM_AT(i).vhdx_path);
        fwprintf(f, L"RamMB=%lu\n", VM_AT(i).ram_mb);
        fwprintf(f, L"CpuCores=%lu\n", VM_AT(i).cpu_cores);
        fwprintf(f, L"GpuMode=%d\n", VM_AT(i).gpu_mode);
        fwprintf(f, L"GpuName=%s\n", VM_AT(i).gpu_name);
        if (VM_AT(i).gpu_id[0])
            fwprintf(f, L"GpuId=%s\n", VM_AT(i).gpu_id);
        if (VM_AT(i).gpu_memory_mb)
            fwprintf(f, L"GpuMemoryMB=%d\n", VM_AT(i).gpu_memory_mb);
        fwprintf(f, L"NetworkMode=%d\n", VM_AT(i).network_mode);
        if (VM_AT(i).net_adapter[0] != L'\0')
            fwprintf(f, L"NetAdapter=%s\n", VM_AT(i).net_adapter);
        if (VM_AT(i).mac_address[0])
            fwprintf(f, L"MacAddress=%s\n", VM_AT(i).mac_address);
        if (VM_AT(i).resources_iso_path[0] != L'\0')
            fwprintf(f, L"ResourcesIso=%s\n", VM_AT(i).resources_iso_path);
        if (VM_AT(i).nat_ip[0] != '\0')
            fwprintf(f, L"NatIp=%S\n", VM_AT(i).nat_ip);
        if (VM_AT(i).is_template)
            fwprintf(f, L"IsTemplate=1\n");
        if (VM_AT(i).test_mode)
            fwprintf(f, L"TestMode=1\n");
        if (VM_AT(i).admin_user[0])
            fwprintf(f, L"AdminUser=%s\n", VM_AT(i).admin_user);
        if (VM_AT(i).ssh_enabled)
            fwprintf(f, L"SshEnabled=1\n");
        if (VM_AT(i).ssh_port)
            fwprintf(f, L"SshPort=%lu\n", VM_AT(i).ssh_port);
        if (VM_AT(i).ssh_deploy_key)
            fwprintf(f, L"SshDeployKey=1\n");
        if (VM_AT(i).ssh_pubkey[0])
            fwprintf(f, L"SshPubKey=%s\n", VM_AT(i).ssh_pubkey);
        if (VM_AT(i).install_complete)
            fwprintf(f, L"InstallComplete=1\n");
        if (VM_AT(i).legacy_disk_resize_supported)
            fwprintf(f, L"DiskResizeSupported=1\n");
        fwprintf(f, L"\n");
    }

    BOOL ok = !ferror(f) && fflush(f) == 0 && _commit(_fileno(f)) == 0;
    if (fclose(f) != 0) ok = FALSE;
    if (ok) {
        DWORD error=config_allow_user_write(temporary);
        if (error) {
            asb_log(L"Cannot grant the current user write access to VM configuration (%lu).",error);
            ok=FALSE;
        }
    }
    if (ok && MoveFileExW(temporary, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return TRUE;
    DeleteFileW(temporary);
    asb_alert(L"Cannot save VM configuration; the previous file was preserved.");
    return FALSE;
}

/* ---- Persistence: load VM list ---- */

/* A VM named "snapshots" is a normal VM folder. Only generated branch/frozen
   filenames identify a disk in the snapshots subfolder. */
BOOL get_vm_disk_root(const wchar_t *disk_path, wchar_t *out)
{
    wchar_t *slash;
    BOOL branch;
    size_t len;
    if (!disk_path || wcslen(disk_path) >= MAX_PATH) return FALSE;
    wcscpy_s(out, MAX_PATH, disk_path);
    slash = wcsrchr(out, L'\\');
    if (!slash) return FALSE;
    branch = (_wcsnicmp(slash + 1, L"branch_", 7) == 0 ||
              _wcsnicmp(slash + 1, L"snapshot_", 9) == 0);
    *slash = 0;
    len = wcslen(out);
    if (branch && len >= 10 && _wcsicmp(out + len - 10, L"\\snapshots") == 0)
        out[len - 10] = 0;
    /* Never treat a drive root as an owned VM directory. */
    return wcslen(out) > 3;
}

static void refresh_disk_size(const wchar_t *path, DWORD *hdd_gb)
{
    ULONGLONG bytes;
    if (SUCCEEDED(vhdx_get_virtual_size(path, &bytes)))
        *hdd_gb = (DWORD)((bytes + ((1ULL << 30) - 1)) >> 30);
}

static void load_vm_list(void)
{
    wchar_t path[MAX_PATH];
    wchar_t line[1024];
    FILE *f;
    VmInstance *vm = NULL;
    TemplateInfo *tpl = NULL;
    BOOL in_settings = FALSE;
    unsigned char bom[3] = { 0 };
    BOOL unicode_config;
    BOOL gpu_changed = FALSE;
    int identities_changed=0;
    wchar_t record_ids[ASB_MAX_VMS][ASB_TEMPLATE_ID_TEXT_SIZE]={0};

    get_config_path(path, MAX_PATH);
    DWORD access_error=config_allow_user_write(path);
    if (access_error && access_error!=ERROR_FILE_NOT_FOUND && access_error!=ERROR_PATH_NOT_FOUND)
        asb_log(L"Cannot grant the current user write access to VM configuration (%lu).",access_error);
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) return;
    (void)fread(bom, 1, sizeof(bom), f);
    fclose(f);
    unicode_config = (bom[0] == 0xEF && bom[1] == 0xBB && bom[2] == 0xBF) ||
                     (bom[0] == 0xFF && bom[1] == 0xFE);
    if (_wfopen_s(&f, path, unicode_config ? L"r,ccs=UTF-8" : L"r") != 0 || !f) return;

    while (fgetws(line, 1024, f)) {
        size_t len = wcslen(line);
        while (len > 0 && (line[len-1] == L'\n' || line[len-1] == L'\r'))
            line[--len] = L'\0';

        if (wcscmp(line, L"[Settings]") == 0) {
            in_settings = TRUE;
            vm = NULL;
            tpl = NULL;
            continue;
        }

        if (wcscmp(line, L"[VM]") == 0) {
            in_settings = FALSE;
            tpl = NULL;
            if (g_vm_count >= ASB_MAX_VMS) break;
            vm = &VM_AT(g_vm_count);
            ZeroMemory(vm, sizeof(VmInstance));
            g_vm_count++;
            continue;
        }

        if (wcscmp(line, L"[Template]") == 0) {
            in_settings = FALSE;
            vm = NULL;
            tpl = NULL;
            if (g_template_count < ASB_MAX_TEMPLATES) {
                tpl = &g_templates[g_template_count++];
                ZeroMemory(tpl, sizeof(*tpl));
            }
            continue;
        }

        if (tpl) {
            if (wcsncmp(line,L"Id=",3)==0)
                tpl->unique_id=asb_resource_id_load_w(line+3,1,&identities_changed);
            else if (wcsncmp(line,L"HddGB=",6)==0)
                tpl->hdd_gb=(DWORD)_wtoi(line+6);
            else if (wcsncmp(line, L"Name=", 5) == 0)
                wcsncpy_s(tpl->name, 256, line + 5, _TRUNCATE);
            else if (wcsncmp(line, L"OsType=", 7) == 0)
                wcsncpy_s(tpl->os_type, 32, line + 7, _TRUNCATE);
            else if (wcsncmp(line, L"ImagePath=", 10) == 0)
                wcsncpy_s(tpl->image_path, MAX_PATH, line + 10, _TRUNCATE);
            else if (wcsncmp(line, L"VhdxPath=", 9) == 0)
                wcsncpy_s(tpl->vhdx_path, MAX_PATH, line + 9, _TRUNCATE);
            continue;
        }

        if (in_settings) {
            if (wcsncmp(line, L"LastIsoPath=", 12) == 0)
                wcscpy_s(g_last_iso_path, MAX_PATH, line + 12);
            else if (wcsncmp(line, L"SuppressTrayWarn=", 17) == 0)
                g_suppress_tray_warn = (_wtoi(line + 17) != 0);
            else if (wcsncmp(line, L"ApiPort=", 8) == 0)
                g_api_port = asb_api_parse_port(line + 8);
            continue;
        }

        if (!vm) continue;

        if (wcsncmp(line, L"Id=", 3) == 0) {
            record_ids[g_vm_count-1][0]=0;
            if (wcslen(line+3)<ASB_TEMPLATE_ID_TEXT_SIZE)
                wcscpy_s(record_ids[g_vm_count-1],ASB_TEMPLATE_ID_TEXT_SIZE,line+3);
        }
        else if (wcsncmp(line, L"Name=", 5) == 0)
            wcscpy_s(vm->name, 256, line + 5);
        else if (wcsncmp(line, L"OsType=", 7) == 0)
            wcscpy_s(vm->os_type, 32, line + 7);
        else if (wcsncmp(line, L"ImagePath=", 10) == 0)
            wcscpy_s(vm->image_path, MAX_PATH, line + 10);
        else if (wcsncmp(line, L"VhdxPath=", 9) == 0)
            wcscpy_s(vm->vhdx_path, MAX_PATH, line + 9);
        else if (wcsncmp(line, L"RamMB=", 6) == 0)
            vm->ram_mb = (DWORD)_wtoi(line + 6);
        else if (wcsncmp(line, L"HddGB=", 6) == 0)
            vm->hdd_gb = (DWORD)_wtoi(line + 6);
        else if (wcsncmp(line, L"CpuCores=", 9) == 0)
            vm->cpu_cores = (DWORD)_wtoi(line + 9);
        else if (wcsncmp(line, L"GpuMode=", 8) == 0)
            vm->gpu_mode = _wtoi(line + 8);
        else if (wcsncmp(line, L"GpuName=", 8) == 0)
            wcscpy_s(vm->gpu_name, 256, line + 8);
        else if (wcsncmp(line, L"GpuId=", 6) == 0)
            wcsncpy_s(vm->gpu_id, ARRAYSIZE(vm->gpu_id), line + 6, _TRUNCATE);
        else if (wcsncmp(line, L"GpuMemoryMB=", 12) == 0) {
            wchar_t *end;
            long long amount = wcstoll(line + 12, &end, 10);
            vm->gpu_memory_mb = end != line + 12 && !*end && amount >= 0 && amount <= INT_MAX ? (int)amount : -1;
        }
        else if (wcsncmp(line, L"GpuDevicePath=", 14) == 0)
            { /* ignored - backwards compat */ }
        else if (wcsncmp(line, L"NetworkMode=", 12) == 0)
            vm->network_mode = _wtoi(line + 12);
        else if (wcsncmp(line, L"NetAdapter=", 11) == 0)
            wcscpy_s(vm->net_adapter, 256, line + 11);
        else if (wcsncmp(line, L"MacAddress=", 11) == 0)
            wcsncpy_s(vm->mac_address, ARRAYSIZE(vm->mac_address), line + 11, _TRUNCATE);
        else if (wcsncmp(line, L"ResourcesIso=", 13) == 0)
            wcscpy_s(vm->resources_iso_path, MAX_PATH, line + 13);
        else if (wcsncmp(line, L"NatIp=", 6) == 0)
            WideCharToMultiByte(CP_UTF8, 0, line + 6, -1, vm->nat_ip, sizeof(vm->nat_ip), NULL, NULL);
        else if (wcsncmp(line, L"IsTemplate=", 11) == 0)
            vm->is_template = (_wtoi(line + 11) != 0);
        else if (wcsncmp(line, L"TestMode=", 9) == 0)
            vm->test_mode = (_wtoi(line + 9) != 0);
        else if (wcsncmp(line, L"AdminUser=", 10) == 0)
            wcscpy_s(vm->admin_user, 128, line + 10);
        else if (wcsncmp(line, L"SshEnabled=", 11) == 0)
            vm->ssh_enabled = (_wtoi(line + 11) != 0);
        else if (wcsncmp(line, L"SshPort=", 8) == 0)
            vm->ssh_port = (DWORD)_wtoi(line + 8);
        else if (wcsncmp(line, L"SshDeployKey=", 13) == 0)
            vm->ssh_deploy_key = (_wtoi(line + 13) != 0);
        else if (wcsncmp(line, L"SshPubKey=", 10) == 0)
            /* Truncating copy: wcscpy_s ABORTS the process on overflow, and this
               line comes from an editable config file. Generated ed25519 lines
               are ~100 chars; anything longer is corrupt -- truncate, don't die. */
            wcsncpy_s(vm->ssh_pubkey, 512, line + 10, _TRUNCATE);
        else if (wcsncmp(line, L"InstallComplete=", 16) == 0)
            vm->install_complete = (_wtoi(line + 16) != 0);
        else if (wcscmp(line, L"DiskResizeSupported=1") == 0) {
            vm->disk_resize_supported = TRUE;
            vm->legacy_disk_resize_supported = TRUE;
        }
    }

    fclose(f);

    for (int i=0;i<g_vm_count;++i)
        VM_AT(i).unique_id=asb_resource_id_load_w(record_ids[i],VM_AT(i).is_template,&identities_changed);

    /* Initialize snapshot lists, reset runtime state, load per-VM state */
    {
        int i;
        for (i = 0; i < g_vm_count; i++) {
            wchar_t snap_dir[MAX_PATH];
            VM_AT(i).handle = NULL;
            VM_AT(i).running = FALSE;
            refresh_disk_size(VM_AT(i).vhdx_path, &VM_AT(i).hdd_gb);
            if (resolve_vm_gpu_selection(&VM_AT(i))) gpu_changed = TRUE;
            load_vm_state_json(&VM_AT(i));
            if (get_vm_disk_root(VM_AT(i).vhdx_path, snap_dir) &&
                wcslen(snap_dir) + 10 < MAX_PATH) {
                wcscat_s(snap_dir, MAX_PATH, L"\\snapshots");
                snapshot_init(&SNAP_AT(i), snap_dir);
            }
        }
    }
    AsbVmId ids[ASB_MAX_VMS];
    for (int i = 0; i < g_vm_count; ++i) ids[i] = VM_AT(i).unique_id;
    int migrated = asb_vm_ids_ensure(ids, (size_t)g_vm_count);
    if (migrated < 0) {
        asb_log(L"Cannot assign persistent VM identities.");
        g_config_load_failed = TRUE;
        g_vm_count = 0;
        return;
    }
    for (int i = 0; i < g_vm_count; ++i) VM_AT(i).unique_id = ids[i];
    AsbVmId template_ids[ASB_MAX_TEMPLATES];
    for (int i=0;i<g_template_count;++i) template_ids[i]=g_templates[i].unique_id;
    int templates_migrated=asb_vm_ids_ensure(template_ids,(size_t)g_template_count);
    if (templates_migrated<0) { g_config_load_failed=TRUE;g_vm_count=0;return; }
    for (int i=0;i<g_template_count;++i) g_templates[i].unique_id=template_ids[i];
    if ((gpu_changed || migrated || templates_migrated || identities_changed) && !save_vm_list()) {
        g_config_load_failed = TRUE;
        g_vm_count = 0;
    }
}

/* ---- Template scanning ---- */

static void scan_templates(void)
{
    wchar_t tpl_base[MAX_PATH];
    wchar_t pattern[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE hFind;

    /* Retain registered templates while external storage is unavailable, and
       discover unregistered folders in the template library. */

    {
        wchar_t base_dir[MAX_PATH];
        if (!GetEnvironmentVariableW(L"ProgramData", base_dir, MAX_PATH))
            wcscpy_s(base_dir, MAX_PATH, L"C:\\ProgramData");
        swprintf_s(tpl_base, MAX_PATH, L"%s\\AppSandbox\\templates", base_dir);
    }

    swprintf_s(pattern, MAX_PATH, L"%s\\*", tpl_base);
    hFind = FindFirstFileW(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;

    do {
        wchar_t json_path[MAX_PATH];
        wchar_t vhdx_path[MAX_PATH];
        FILE *jf;
        wchar_t line[1024];
        int i;

        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == L'.') continue;
        for (i = 0; i < g_template_count; i++)
            if (_wcsicmp(g_templates[i].name, fd.cFileName) == 0) break;
        if (i < g_template_count) continue;
        if (g_template_count >= ASB_MAX_TEMPLATES) break;

        swprintf_s(json_path, MAX_PATH, L"%s\\%s\\%s.json", tpl_base, fd.cFileName, fd.cFileName);
        swprintf_s(vhdx_path, MAX_PATH, L"%s\\%s\\disk.vhdx", tpl_base, fd.cFileName);

        if (GetFileAttributesW(json_path) == INVALID_FILE_ATTRIBUTES) continue;
        if (GetFileAttributesW(vhdx_path) == INVALID_FILE_ATTRIBUTES) continue;

        {
            TemplateInfo *ti = &g_templates[g_template_count];
            ti->unique_id=asb_vm_id_new();
            if (!ti->unique_id) break;
            ULONGLONG virtual_bytes=0;
            if (SUCCEEDED(vhdx_get_virtual_size(vhdx_path,&virtual_bytes)))
                ti->hdd_gb=(DWORD)((virtual_bytes+((1ULL<<30)-1))>>30);
            wcscpy_s(ti->name, 256, fd.cFileName);
            wcscpy_s(ti->vhdx_path, MAX_PATH, vhdx_path);
            ti->os_type[0] = L'\0';
            ti->image_path[0] = L'\0';

            if (_wfopen_s(&jf, json_path, L"r") == 0 && jf) {
                while (fgetws(line, 1024, jf)) {
                    wchar_t *p;
                    if ((p = wcsstr(line, L"\"os_type\"")) != NULL) {
                        p = wcschr(p + 9, L':');
                        if (p) { p = wcschr(p, L'"'); if (p) { wchar_t *end; p++; end = wcschr(p, L'"');
                            if (end) { *end = L'\0'; wcscpy_s(ti->os_type, 32, p); }
                        }}
                    } else if ((p = wcsstr(line, L"\"image_path\"")) != NULL) {
                        p = wcschr(p + 12, L':');
                        if (p) { p = wcschr(p, L'"'); if (p) { wchar_t *end; p++; end = wcschr(p, L'"');
                            if (end) { *end = L'\0'; wcscpy_s(ti->image_path, MAX_PATH, p); }
                        }}
                    }
                }
                fclose(jf);
            }
            g_template_count++;
        }
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
    save_vm_list();
}

/* ---- Utility: recursive directory delete ---- */

static BOOL remove_dir_recursive(const wchar_t *dir)
{
    wchar_t pattern[MAX_PATH], full[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    /* A VM folder may be on user-selected storage. Never follow junctions or
       directory symlinks while removing its files. */
    DWORD attrs = GetFileAttributesW(dir);
    if (attrs == INVALID_FILE_ATTRIBUTES) return FALSE;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        return RemoveDirectoryW(dir);
    }

    swprintf_s(pattern, MAX_PATH, L"%s\\*", dir);
    h = FindFirstFileW(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == L'\0' ||
                (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0')))
                continue;
            swprintf_s(full, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_dir_recursive(full);
            else
                DeleteFileW(full);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryW(dir);
}

/* ---- HCS state callback (called from HCS worker thread) ---- */

static void asb_hcs_state_changed(VmInstance *instance, DWORD event)
{
    int i;
    UINT64 vm_id;

    if (!instance) return;
    vm_id = instance->unique_id;

    for (i = 0; i < g_vm_count; i++) {
        if (&VM_AT(i) != instance) continue;

        if (event == 0x00000001) {
            /* VM exited */
            if (!InterlockedCompareExchange((LONG *)&instance->running, FALSE, TRUE)) break;
            instance->shutdown_requested = instance->hdv_gpu != NULL;
            instance->hyperv_video_off = FALSE;
            /* Re-deploy on next boot: the guest disk may change while stopped
               (snapshot/branch revert), so "deployed" is only valid per boot.
               The guest-side write is idempotent. */
            instance->ssh_key_deployed = FALSE;
            asb_file_forget(instance->unique_id);
            asb_headless_forget(instance->unique_id);
            hcs_stop_monitor(instance);
            vm_ssh_proxy_stop(instance);
            vm_agent_stop(instance);
            idd_probe_stop(instance);
            asb_log(L"VM \"%s\" exited (event=0x%08X).", instance->name, event);

            asb_vm_cleanup_network(instance);
            hcs_close_vm(instance);
            instance->shutdown_requested = FALSE;

            /* Template finalization */
            if (instance->is_template) {
                wchar_t tpl_dir[MAX_PATH], tmp[MAX_PATH], jp[MAX_PATH];
                wchar_t *sl;
                wcscpy_s(tpl_dir, MAX_PATH, instance->vhdx_path);
                sl = wcsrchr(tpl_dir, L'\\'); if (sl) *sl = L'\0';
                swprintf_s(tmp, MAX_PATH, L"%s\\vm.vmgs", tpl_dir); DeleteFileW(tmp);
                swprintf_s(tmp, MAX_PATH, L"%s\\vm.vmrs", tpl_dir); DeleteFileW(tmp);
                swprintf_s(tmp, MAX_PATH, L"%s\\resources.iso", tpl_dir); DeleteFileW(tmp);
                swprintf_s(jp, MAX_PATH, L"%s\\%s.json", tpl_dir, instance->name);
                { FILE *jf; if (_wfopen_s(&jf, jp, L"w,ccs=UTF-8") == 0 && jf) {
                    fwprintf(jf, L"{\n  \"os_type\": \"%s\",\n  \"image_path\": \"%s\"\n}\n",
                             instance->os_type, instance->image_path);
                    fclose(jf);
                }}
                asb_log(L"Template \"%s\" created successfully.", instance->name);

                EnterCriticalSection(&g_cs);
                if (g_template_count < ASB_MAX_TEMPLATES) {
                    TemplateInfo *ti = &g_templates[g_template_count++];
                    ZeroMemory(ti, sizeof(*ti));
                    ti->unique_id=instance->unique_id;
                    ti->hdd_gb=instance->hdd_gb;
                    wcscpy_s(ti->name, 256, instance->name);
                    wcscpy_s(ti->os_type, 32, instance->os_type);
                    wcscpy_s(ti->image_path, MAX_PATH, instance->image_path);
                    wcscpy_s(ti->vhdx_path, MAX_PATH, instance->vhdx_path);
                }
                remove_vm_record(i);
                LeaveCriticalSection(&g_cs);

                scan_templates();

                /* Fire the removed callback last - WM_VM_REMOVED is async, so
                   both g_vms[] and g_templates[] must be fully updated before
                   the UI thread can pull the message and re-query them. */
                notify_removed(i, g_removed_ud);
            }

            save_vm_list();
        } else if (event == 0x01000000 || event == 0x02000000) {
            instance->callbacks_dead = TRUE;
            asb_log(L"VM \"%s\": HCS ServiceDisconnect.", instance->name);
        }
        break;
    }

    /* Notify consumer */
    if (vm_id && instance->unique_id == vm_id)
        notify_state(vm_handle(instance), instance->running, g_state_ud);
}

/* Returns TRUE if any other running VM (excluding `self`) is still attached
   to a network of the given mode. Used to decide whether it's safe to tear
   down the shared HCN network when `self` stops. */
static BOOL another_vm_uses_network_mode(const VmInstance *self, int mode)
{
    int i;
    if (mode == NET_NONE) return FALSE;
    for (i = 0; i < g_vm_count; i++) {
        const VmInstance *v = &VM_AT(i);
        if (v == self) continue;
        if (!v->running && !v->starting && !v->building_vhdx) continue;
        if (v->network_cleaned) continue;
        if (v->network_mode != mode) continue;
        if (mode == NET_EXTERNAL && hcn_is_switch_target(v->net_adapter)) continue;
        return TRUE;
    }
    return FALSE;
}

ASB_API void asb_vm_cleanup_network(VmInstance *vm)
{
    if (!vm) return;
    if (vm->network_mode == NET_NONE) return;
    if (vm->network_cleaned) return;
    hcn_delete_endpoint(&vm->endpoint_id);
    /* The HCN network is shared across all VMs of the same mode
       (fixed GUID). Only tear it down if no other running VM is
       still attached to it. */
    if (!another_vm_uses_network_mode(vm, vm->network_mode))
        hcn_delete_network(&vm->network_id);
    vm->network_cleaned = TRUE;
}

static HRESULT ensure_vm_mac_address(VmInstance *vm)
{
    HRESULT hr = S_FALSE;
    EnterCriticalSection(&g_cs);
    if (!vm->mac_address[0]) {
        for (;;) {
            GUID id;
            wchar_t address[18];
            int i;
            hr = CoCreateGuid(&id);
            if (FAILED(hr)) break;
            swprintf_s(address, ARRAYSIZE(address), L"%02X-%02X-%02X-%02X-%02X-%02X",
                (id.Data4[2] & 0xFC) | 0x02, id.Data4[3], id.Data4[4],
                id.Data4[5], id.Data4[6], id.Data4[7]);
            for (i = 0; i < g_vm_count; i++) {
                if (&VM_AT(i) != vm && _wcsicmp(address, VM_AT(i).mac_address) == 0)
                    break;
            }
            if (i == g_vm_count) {
                wcscpy_s(vm->mac_address, ARRAYSIZE(vm->mac_address), address);
                break;
            }
        }
    }
    LeaveCriticalSection(&g_cs);
    return hr;
}

/* ---- NAT IP allocation ---- */

/* Allocate the next free IP in the chosen NAT /24 (see hcn_nat_subnet_base).
   Scans g_vms[] for IPs already in use. Returns FALSE if pool exhausted. */
static BOOL allocate_nat_ip(VmInstance *vm)
{
    BOOL used[256] = { 0 };
    const char *base = hcn_nat_subnet_base();   /* e.g. "192.168.42" */
    int ba, bb, bc, a, b, c, d;
    int i, octet;

    if (sscanf_s(base, "%d.%d.%d", &ba, &bb, &bc) != 3) return FALSE;

    for (i = 0; i < g_vm_count; i++) {
        if (&VM_AT(i) == vm) continue;
        if (VM_AT(i).nat_ip[0] == '\0') continue;
        /* Only consider entries that share our current /24. Stale entries
           from a prior run with a different subnet are ignored - their
           endpoints died with the previous NAT network. */
        if (sscanf_s(VM_AT(i).nat_ip, "%d.%d.%d.%d", &a, &b, &c, &d) == 4 &&
            a == ba && b == bb && c == bc && d >= 2 && d <= 254)
            used[d] = TRUE;
    }

    if (sscanf_s(vm->nat_ip, "%d.%d.%d.%d", &a, &b, &c, &d) == 4 &&
        a == ba && b == bb && c == bc && d >= 2 && d <= 254 && !used[d])
        return TRUE;

    for (octet = 2; octet <= 254; octet++) {
        if (!used[octet]) {
            sprintf_s(vm->nat_ip, sizeof(vm->nat_ip), "%s.%d", base, octet);
            return TRUE;
        }
    }
    return FALSE;
}

/* Try hcn_create_endpoint, retrying on NAT failure by bumping the last
   octet of nat_ip up to 10 times. The buffer pointed to by nat_ip is
   mutated in place on a successful retry; the caller is responsible for
   save_vm_list() if it cares about persistence.

   Defends against HCN_E_ADDR_INVALID_OR_RESERVED (0x803B002F), which
   HNS returns when an endpoint at the chosen IP was orphaned by a
   previous run -- the IP is in our allocator's free list but HNS still
   has a phantom reservation. Bumping past it usually wins. */
static HRESULT try_endpoint_with_retry(const GUID *net_id, GUID *ep_id,
                                       wchar_t *ep_guid_str, size_t str_len,
                                       char *nat_ip, size_t nat_ip_size,
                                       BOOL is_nat, const wchar_t *mac_address)
{
    HRESULT hr;
    int retry;

    hr = hcn_create_endpoint(net_id, ep_id, ep_guid_str, str_len,
                              (is_nat && nat_ip && nat_ip[0]) ? nat_ip : NULL,
                              mac_address);
    if (SUCCEEDED(hr) || !is_nat || !nat_ip || !nat_ip[0]) return hr;

    asb_log(L"Endpoint failed for %S, trying next IP...", nat_ip);
    for (retry = 0; retry < 10; retry++) {
        int a, b, c, d;
        if (sscanf_s(nat_ip, "%d.%d.%d.%d", &a, &b, &c, &d) != 4 || d >= 254) break;
        sprintf_s(nat_ip, nat_ip_size, "%d.%d.%d.%d", a, b, c, d + 1);
        asb_log(L"Retrying with %S...", nat_ip);
        hr = hcn_create_endpoint(net_id, ep_id, ep_guid_str, str_len, nat_ip,
                                  mac_address);
        if (SUCCEEDED(hr)) return hr;
    }
    return hr;
}

static HRESULT connect_vm_network(VmInstance *vm, VmConfig *config,
                                  GUID *network_id, GUID *endpoint_id,
                                  wchar_t endpoint_guid[64], BOOL creating)
{
    int mode = config->network_mode;
    HRESULT hr;
    if (mode == NET_NONE) return S_OK;
    if (!vm) return HRESULT_FROM_WIN32(ERROR_CANCELLED);

    if (mode == NET_NAT && allocate_nat_ip(vm)) {
        asb_log(L"Allocated NAT IP %S for \"%s\".", vm->nat_ip, config->name);
        save_vm_list();
    }

    switch (mode) {
    case NET_NAT:      hr = hcn_create_nat_network(network_id); break;
    case NET_INTERNAL: hr = hcn_create_internal_network(network_id); break;
    case NET_EXTERNAL: hr = hcn_prepare_external_network(network_id, vm->net_adapter); break;
    default:           return E_INVALIDARG;
    }
    if (SUCCEEDED(hr)) {
        hr = try_endpoint_with_retry(network_id, endpoint_id, endpoint_guid, 64,
                                    vm->nat_ip, sizeof(vm->nat_ip), mode == NET_NAT,
                                    config->mac_address);
        if (SUCCEEDED(hr)) {
            if (mode == NET_NAT) save_vm_list();
            return hr;
        }
    }

    if (mode == NET_EXTERNAL) {
        EnterCriticalSection(&g_cs);
        vm->network_mode = NET_NONE;
        vm->net_adapter[0] = L'\0';
        LeaveCriticalSection(&g_cs);
        save_vm_list();
    } else if (!creating) {
        return hr;
    }
    asb_log(L"Warning: Network failed (0x%08X). Continuing without.", hr);
    config->network_mode = NET_NONE;
    ZeroMemory(network_id, sizeof(*network_id));
    ZeroMemory(endpoint_id, sizeof(*endpoint_id));
    endpoint_guid[0] = L'\0';
    return S_OK;
}

/* ---- Background VM start thread ---- */

typedef struct {
    VmInstance *vm;
    VmConfig   config;
    GUID       network_id;
    GUID       endpoint_id;
} StartVmArgs;

static DWORD WINAPI start_vm_thread(LPVOID param)
{
    StartVmArgs *args = (StartVmArgs *)param;
    VmInstance *vm = args->vm;
    HRESULT hr;
    wchar_t endpoint_guid_str[64] = { 0 };

    hr = connect_vm_network(vm, &args->config, &args->network_id, &args->endpoint_id,
                            endpoint_guid_str, FALSE);
    if (FAILED(hr)) {
        asb_log(L"Error: Network unavailable (0x%08X).", hr);
        vm->starting = FALSE;
        notify_state(vm_handle(vm), FALSE, g_state_ud);
        free(args);
        return 1;
    }
    vm->network_id = args->network_id;
    vm->endpoint_id = args->endpoint_id;

    prepare_gpu_driver_shares(&args->config, TRUE);

    asb_log(L"Re-creating HCS compute system for \"%s\"...", vm->name);
    hr = (endpoint_guid_str[0] != L'\0')
        ? hcs_create_vm_with_endpoint(&args->config, endpoint_guid_str, vm)
        : hcs_create_vm(&args->config, vm);
    if (FAILED(hr)) {
        asb_log(L"Error: Failed to create compute system (0x%08X)", hr);
        asb_alert(L"Failed to start VM, check its configuration.");
        /* HCS rejected the VM after we already created the HCN endpoint.
           Free the endpoint so its IP reservation doesn't leak into the
           next attempt as a phantom HCN_E_ADDR_INVALID_OR_RESERVED. */
        if (endpoint_guid_str[0] != L'\0') {
            hcn_delete_endpoint(&args->endpoint_id);
            endpoint_guid_str[0] = L'\0';
        }
        vm->starting = FALSE;
        notify_state(vm_handle(vm), FALSE, g_state_ud);
        free(args); return 1;
    }

    asb_log(L"Starting VM \"%s\"...", vm->name);
    hr = hcs_start_vm(vm);
    if (wcscmp(vm->gpu_id, args->config.gpu_id) != 0) save_vm_list();
    if (FAILED(hr)) {
        if (!_wcsicmp(vm->gpu_id, ASB_VULKAN_GPU_ID)) {
            hcs_close_vm(vm);
            asb_vm_cleanup_network(vm);
        }
        asb_log(L"Error: Failed to start VM (0x%08X)", hr);
        if (hr == (HRESULT)0x800705AF)
            asb_alert(L"The host doesn't have enough resources to start this VM.");
    } else {
        asb_log(L"VM \"%s\" started.", vm->name);
        /* Agent + IDD probe run for any OS: hcs_service_guid() resolves
           per-OS to the correct HV-socket service GUID, and the in-VM
           agent listens on AF_HYPERV (Windows) or AF_VSOCK (Linux). */
        vm_agent_start(vm);
        idd_probe_start(vm);
        hcs_start_monitor(vm);
    }

    vm->starting = FALSE;
    notify_state(vm_handle(vm), vm->running, g_state_ud);
    free(args);
    return 0;
}

/* ---- Background VHDX creation thread ---- */

typedef struct {
    VmConfig config;
    UINT64   vm_unique_id;
    wchar_t  vhdx_dir[MAX_PATH];
    wchar_t  endpoint_guid[64];
    GUID     network_id;
    GUID     endpoint_id;
    HRESULT  result;
    wchar_t  error_msg[512];
    VmInstance *vm_inst;
    wchar_t  language[32];
    wchar_t  input_locale[128];
    BOOL     vhdx_created;
    TemplateCopy *template_copy;
} VhdxCreateArgs;

static BOOL template_copy_cancelled(VhdxCreateArgs *args)
{
    if (!args->template_copy ||
        WaitForSingleObject(args->template_copy->cancel_event, 0) != WAIT_OBJECT_0) return FALSE;
    args->result = HRESULT_FROM_WIN32(ERROR_CANCELLED);
    wcscpy_s(args->error_msg, 512, L"Template instance creation cancelled");
    if (args->endpoint_guid[0]) {
        hcn_delete_endpoint(&args->endpoint_id);
        args->endpoint_guid[0] = L'\0';
    }
    return TRUE;
}

static void template_copy_progress(int percent, void *context)
{
    VhdxCreateArgs *args = (VhdxCreateArgs *)context;
    VmInstance *vm;
    EnterCriticalSection(&g_cs);
    vm = asb_find_vm_by_id(args->vm_unique_id);
    if (vm) vm->vhdx_progress = percent;
    LeaveCriticalSection(&g_cs);
    if (vm) notify_progress(vm_handle(vm), percent, FALSE, g_progress_ud);
}

static DWORD WINAPI vhdx_create_thread(LPVOID param)
{
    VhdxCreateArgs *args = (VhdxCreateArgs *)param;
    wchar_t staging[MAX_PATH], file_path[MAX_PATH];
    wchar_t manifest[MAX_PATH];
    wchar_t exe_dir[MAX_PATH], res_dir[MAX_PATH];
    wchar_t cmdline[2048];
    wchar_t *slash;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE hReadPipe = INVALID_HANDLE_VALUE, hWritePipe = INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES sa;
    BYTE line_buf[4096];
    int pos = 0;
    DWORD bytes_read, exit_code;
    int manifest_count;
    HRESULT hr;

    if (args->template_copy) {
        asb_log(L"Copying template to an independent VHDX for \"%s\"...", args->config.name);
        args->result = vhdx_copy(args->config.vhdx_path, args->template_copy->source,
                                 args->template_copy->cancel_event, template_copy_progress, args);
        if (template_copy_cancelled(args)) goto done;
        if (SUCCEEDED(args->result))
            args->result = vhdx_grow(args->config.vhdx_path, args->config.hdd_gb);
        if (template_copy_cancelled(args)) goto done;
        if (SUCCEEDED(args->result)) {
            VmInstance *vm;
            EnterCriticalSection(&g_cs);
            vm = asb_find_vm_by_id(args->vm_unique_id);
            if (vm) {
                vm->vhdx_staging = TRUE;
                vm->vhdx_progress = 0;
            }
            LeaveCriticalSection(&g_cs);
            if (vm) notify_progress(vm_handle(vm), 0, TRUE, g_progress_ud);
            GetModuleFileNameW(g_dll_module, exe_dir, MAX_PATH);
            slash = wcsrchr(exe_dir, L'\\'); if (slash) *slash = L'\0';
            swprintf_s(res_dir, MAX_PATH, L"%s\\resources", exe_dir);
            if (GetFileAttributesW(res_dir) == INVALID_FILE_ATTRIBUTES)
                wcscpy_s(res_dir, MAX_PATH, exe_dir);
            swprintf_s(args->config.resources_iso_path, MAX_PATH, L"%s\\resources.iso", args->vhdx_dir);
            args->result = iso_create_instance_resources(args->config.resources_iso_path,
                args->config.name, args->config.admin_user, args->config.admin_pass,
                res_dir, args->config.ssh_enabled, args->config.network_mode == NET_NAT,
                &args->config.gpu_shares, args->language);
        }
        if (FAILED(args->result)) {
            swprintf_s(args->error_msg, 512, L"Template instance preparation failed (0x%08X)", args->result);
            goto done;
        }
        vm_save_language_json(args->config.vhdx_path, args->language);
        args->vhdx_created = TRUE;
        goto disk_ready;
    }

    /* Create staging directory */
    swprintf_s(staging, MAX_PATH, L"%s\\_vhdx_staging", args->vhdx_dir);
    CreateDirectoryW(staging, NULL);

    /* Generate unattend.xml */
    swprintf_s(file_path, MAX_PATH, L"%s\\unattend.xml", staging);
    if (args->config.is_template) {
        if (!generate_unattend_vhdx_template(file_path, args->config.name, args->config.test_mode)) {
            args->result = E_FAIL;
            wcscpy_s(args->error_msg, 512, L"Failed to generate template unattend.xml");
            goto done;
        }
    } else {
        if (!generate_unattend_vhdx(file_path, args->config.name, args->config.admin_user,
                                     args->config.admin_pass, args->config.test_mode, L"en-US",
                                     args->input_locale)) {
            args->result = E_FAIL;
            wcscpy_s(args->error_msg, 512, L"Failed to generate unattend.xml");
            goto done;
        }
    }

    /* Generate setup.cmd */
    swprintf_s(file_path, MAX_PATH, L"%s\\setup.cmd", staging);
    generate_vhdx_setup_cmd(file_path, args->config.network_mode == NET_NAT);

    /* Generate SetupComplete.cmd */
    swprintf_s(file_path, MAX_PATH, L"%s\\SetupComplete.cmd", staging);
    generate_vhdx_setupcomplete(file_path, args->config.ssh_enabled);

    /* Determine res_dir */
    GetModuleFileNameW(g_dll_module, exe_dir, MAX_PATH);
    slash = wcsrchr(exe_dir, L'\\'); if (slash) *slash = L'\0';
    swprintf_s(res_dir, MAX_PATH, L"%s\\resources", exe_dir);
    if (GetFileAttributesW(res_dir) == INVALID_FILE_ATTRIBUTES)
        wcscpy_s(res_dir, MAX_PATH, exe_dir);

    /* Generate manifest */
    swprintf_s(manifest, MAX_PATH, L"%s\\manifest.txt", staging);
    manifest_count = generate_vhdx_manifest(manifest, staging, res_dir, &args->config.gpu_shares, args->config.ssh_enabled);
    if (manifest_count < 0) {
        args->result = E_FAIL;
        wcscpy_s(args->error_msg, 512, L"Failed to generate staging manifest");
        goto done;
    }

    /* Build iso-patch command line */
    swprintf_s(cmdline, 2048,
        L"\"%s\\iso-patch.exe\" --to-vhdx \"%s\" 1 %lu --output \"%s\" --stage \"%s\"",
        exe_dir, args->config.image_path, args->config.hdd_gb,
        args->config.vhdx_path, manifest);

    /* Create pipe */
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&hReadPipe, &hWritePipe, &sa, 0)) {
        args->result = HRESULT_FROM_WIN32(GetLastError());
        wcscpy_s(args->error_msg, 512, L"Failed to create pipe");
        goto done;
    }
    SetHandleInformation(hReadPipe, HANDLE_FLAG_INHERIT, 0);

    /* Launch iso-patch.exe */
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = hWritePipe;
    si.hStdError = hWritePipe;
    ZeroMemory(&pi, sizeof(pi));

    if (!CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        args->result = HRESULT_FROM_WIN32(GetLastError());
        swprintf_s(args->error_msg, 512, L"Failed to launch iso-patch.exe (error %lu)", GetLastError());
        goto done;
    }

    CloseHandle(hWritePipe);
    hWritePipe = INVALID_HANDLE_VALUE;

    /* Read pipe output line by line */
    args->result = E_FAIL;
    pos = 0;
    {
        char *cbuf = (char *)line_buf;
        int cbuf_size = (int)sizeof(line_buf);

        while (ReadFile(hReadPipe, cbuf + pos, (DWORD)(cbuf_size - pos - 1), &bytes_read, NULL) && bytes_read > 0) {
            int end = pos + (int)bytes_read;
            int start = 0;
            int ci;
            cbuf[end] = '\0';

            for (ci = start; ci < end; ci++) {
                if (cbuf[ci] == '\n' || cbuf[ci] == '\r') {
                    cbuf[ci] = '\0';
                    if (ci > start) {
                        char *line = cbuf + start;

                        if (strncmp(line, "STATUS:", 7) == 0) {
                            /* Informational */
                        } else if (strncmp(line, "PROGRESS:", 9) == 0) {
                            int pct = atoi(line + 9);
                            BOOL is_staging = (strstr(line + 9, "Staging") != NULL);
                            VmInstance *pvm;
                            EnterCriticalSection(&g_cs);
                            pvm = asb_find_vm_by_id(args->vm_unique_id);
                            if (pvm) {
                                pvm->vhdx_progress = pct;
                                pvm->vhdx_staging = is_staging;
                            }
                            LeaveCriticalSection(&g_cs);
                            if (pvm)
                                notify_progress(vm_handle(pvm), pct, is_staging, g_progress_ud);
                        } else if (strncmp(line, "ERROR:", 6) == 0) {
                            if (args->error_msg[0] == L'\0')
                                MultiByteToWideChar(CP_ACP, 0, line + 6, -1, args->error_msg, 512);
                            args->result = E_FAIL;
                        } else if (strncmp(line, "LANG:", 5) == 0) {
                            MultiByteToWideChar(CP_ACP, 0, line + 5, -1, args->language, 32);
                            asb_log(L"Detected ISO language: %s", args->language);
                            if (!args->config.is_template) {
                                wchar_t unattend_path[MAX_PATH];
                                wchar_t stg[MAX_PATH];
                                swprintf_s(stg, MAX_PATH, L"%s\\_vhdx_staging", args->vhdx_dir);
                                swprintf_s(unattend_path, MAX_PATH, L"%s\\unattend.xml", stg);
                                generate_unattend_vhdx(unattend_path, args->config.name,
                                                        args->config.admin_user, args->config.admin_pass,
                                                        args->config.test_mode, args->language,
                                                        args->input_locale);
                            }
                        } else if (strncmp(line, "DONE:", 5) == 0) {
                            args->result = S_OK;
                        }
                    }
                    start = ci + 1;
                    if (start < end && (cbuf[start] == '\n' || cbuf[start] == '\r'))
                        start++;
                }
            }

            if (start < end) {
                memmove(cbuf, cbuf + start, end - start);
                pos = end - start;
            } else {
                pos = 0;
            }
        }
    }

    SecureZeroMemory(args->config.admin_pass, sizeof(args->config.admin_pass));

    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (exit_code != 0 && args->result != S_OK) {
        if (args->error_msg[0] == L'\0')
            swprintf_s(args->error_msg, 512, L"iso-patch.exe exited with code %lu", exit_code);
        args->result = E_FAIL;
    }

    if (FAILED(args->result))
        goto done;

    args->vhdx_created = TRUE;

disk_ready:
    if (template_copy_cancelled(args)) goto done;

    hr = connect_vm_network(asb_find_vm_by_id(args->vm_unique_id), &args->config,
                            &args->network_id, &args->endpoint_id, args->endpoint_guid, TRUE);
    if (FAILED(hr)) {
        args->result = hr;
        swprintf_s(args->error_msg, 512, L"Could not connect VM networking (0x%08X)", hr);
        goto done;
    }

    args->config.image_path[0] = L'\0';
    if (!args->template_copy) args->config.resources_iso_path[0] = L'\0';
    if (template_copy_cancelled(args)) goto done;

    /* Create HCS VM */
    {
        VmInstance temp_inst;
        ZeroMemory(&temp_inst, sizeof(temp_inst));

        if (_wcsicmp(args->config.os_type, L"Windows") == 0) {
            prepare_gpu_driver_shares(&args->config, TRUE);
            if (template_copy_cancelled(args)) goto done;
        }
        hr = (args->endpoint_guid[0] != L'\0')
            ? hcs_create_vm_with_endpoint(&args->config, args->endpoint_guid, &temp_inst)
            : hcs_create_vm(&args->config, &temp_inst);
        if (FAILED(hr)) {
            args->result = hr;
            swprintf_s(args->error_msg, 512, L"Failed to create HCS VM (0x%08X)", hr);
            /* HCS rejected the VM after we already created the HCN endpoint.
               Free the endpoint so its IP reservation doesn't leak into the
               next attempt as a phantom HCN_E_ADDR_INVALID_OR_RESERVED. */
            if (args->endpoint_guid[0]) {
                hcn_delete_endpoint(&args->endpoint_id);
                args->endpoint_guid[0] = L'\0';
            }
            goto done;
        }

        if (template_copy_cancelled(args)) {
            hcs_close_vm(&temp_inst);
            goto done;
        }
        temp_inst.unique_id = args->vm_unique_id;
        hr = hcs_start_vm(&temp_inst);
        if (FAILED(hr)) {
            args->result = hr;
            swprintf_s(args->error_msg, 512, L"Failed to start VM (0x%08X)", hr);
            hcs_close_vm(&temp_inst);
            /* VM created but failed to start. Free the endpoint so its
               IP reservation doesn't leak into the next attempt. */
            if (args->endpoint_guid[0]) {
                hcn_delete_endpoint(&args->endpoint_id);
                args->endpoint_guid[0] = L'\0';
            }
            goto done;
        }

        /* Allocate heap copy to pass to completion */
        {
            VmInstance *heap_inst = (VmInstance *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(VmInstance));
            if (heap_inst) memcpy(heap_inst, &temp_inst, sizeof(VmInstance));
            args->vm_inst = heap_inst;
        }

        args->result = S_OK;

        if (args->language[0] != L'\0')
            vm_save_language_json(args->config.vhdx_path, args->language);
    }

done:
    SecureZeroMemory(args->config.admin_pass, sizeof(args->config.admin_pass));
    /* Clean up staging dir */
    {
        wchar_t staging_dir[MAX_PATH];
        swprintf_s(staging_dir, MAX_PATH, L"%s\\_vhdx_staging", args->vhdx_dir);
        remove_dir_recursive(staging_dir);
    }

    if (hReadPipe != INVALID_HANDLE_VALUE) CloseHandle(hReadPipe);
    if (hWritePipe != INVALID_HANDLE_VALUE) CloseHandle(hWritePipe);

    /* ---- Completion: update globals ---- */
    {
        VmInstance *inst;
        int idx;

        EnterCriticalSection(&g_cs);
        inst = asb_find_vm_by_id(args->vm_unique_id);
        idx = vm_index_of(vm_handle(inst));
        if (inst) {
            inst->building_vhdx = FALSE;
            wcscpy_s(inst->mac_address, ARRAYSIZE(inst->mac_address), args->config.mac_address);
            wcscpy_s(inst->resources_iso_path, MAX_PATH, args->config.resources_iso_path);

            if (SUCCEEDED(args->result)) {
                VmInstance *heap_inst = args->vm_inst;
                if (heap_inst) {
                    hcs_unregister_vm_callback(heap_inst);
                    inst->handle = heap_inst->handle;
                    inst->hdv_gpu = heap_inst->hdv_gpu;
                    inst->runtime_id = heap_inst->runtime_id;
                    inst->running = TRUE;
                    asb_file_activate(inst->unique_id,&inst->runtime_id);
                    inst->gpu_mode = heap_inst->gpu_mode;
                    inst->gpu_memory_mb = heap_inst->gpu_memory_mb;
                    wcscpy_s(inst->gpu_id, ARRAYSIZE(inst->gpu_id), heap_inst->gpu_id);
                    memcpy(&inst->gpu_shares, &heap_inst->gpu_shares, sizeof(inst->gpu_shares));
                    update_vm_gpu_name(inst);
                    inst->network_mode = heap_inst->network_mode;
                    inst->network_id = args->network_id;
                    inst->endpoint_id = args->endpoint_id;
                    HeapFree(GetProcessHeap(), 0, heap_inst);
                    args->vm_inst = NULL;
                    hcs_register_vm_callback(inst);
                }
                LeaveCriticalSection(&g_cs);

                hcs_start_monitor(inst);
                if (inst->is_template) {
                    asb_log(L"Template \"%s\" building (sysprep will shut down when ready).", inst->name);
                } else {
                    vm_agent_start(inst);
                    idd_probe_start(inst);
                    asb_log(L"VM \"%s\" created and started.", inst->name);
                }
                save_vm_list();
            } else if (args->vhdx_created) {
                LeaveCriticalSection(&g_cs);
                asb_log(L"VM \"%s\" created but failed to start: %s", inst->name, args->error_msg);
                asb_log(L"You can adjust settings and start it manually.");
                if (args->result != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                    if (args->result == (HRESULT)0x800705AF)
                        asb_alert(L"The host doesn't have enough resources to start this VM.");
                    else
                        asb_alert(L"Failed to start VM, check its configuration.");
                }
                save_vm_list();
            } else {
                /* VHDX never created - remove VM from list and clean up files */
                asb_log(L"Error creating VM \"%s\": %s", inst->name, args->error_msg);
                remove_vm_record(idx);
                inst = NULL;
                LeaveCriticalSection(&g_cs);
                /* Delete leftover directory so a retry doesn't hit FILE_EXISTS */
                remove_dir_recursive(args->vhdx_dir);
                save_vm_list();
                notify_removed(idx, g_removed_ud);
            }

            if (inst) notify_state(vm_handle(inst), inst->running, g_state_ud);
        } else {
            /* VM was deleted while building: don't leak the started HCS
               handle copy, and don't write into a stale slot. */
            LeaveCriticalSection(&g_cs);
            if (args->vm_inst) {
                hcs_unregister_vm_callback(args->vm_inst);
                hcs_close_vm(args->vm_inst);
                HeapFree(GetProcessHeap(), 0, args->vm_inst);
                args->vm_inst = NULL;
            }
        }
    }

    HeapFree(GetProcessHeap(), 0, args);
    return 0;
}

/* ---- Generate staging manifest for the Ubuntu direct-ISO->VHDX flow.
 *
 * 1. Calls stage_linux_agent_and_extras to populate <staging>/extras/
 *    with the full set of agent ELFs, kernel modules, DKMS source trees,
 *    systemd units, modprobe.d/modules-load.d, wsl-mesa, wsl-deps.
 *
 * 2. Walks <staging>/extras/ recursively and writes one tab-separated
 *    line per file to the manifest:
 *
 *        <host absolute path>\t/opt/appsandbox/<relative path>
 *
 *    iso-patch's stage_manifest_into_rootfs reads this and writes each
 *    file into the ext4 rootfs via ext4_writer_add_file.
 *
 *    Forward slashes used in the rootfs destination (Linux convention).
 *    Parent directories handled by iso-patch's ext4_mkdir_p.
 *
 * Returns the count of files staged, or -1 on error. */
static int write_manifest_walk_dir(FILE *f,
                                   const wchar_t *abs_dir,
                                   const char *rootfs_rel_prefix)
{
    WIN32_FIND_DATAW fd;
    wchar_t pattern[MAX_PATH];
    int count = 0;
    swprintf_s(pattern, MAX_PATH, L"%s\\*", abs_dir);
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == L'\0' ||
            (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) continue;
        wchar_t abs_path[MAX_PATH];
        swprintf_s(abs_path, MAX_PATH, L"%s\\%s", abs_dir, fd.cFileName);
        /* Convert wide filename -> utf8 for the rootfs-side path. */
        char fn_utf8[260];
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1,
                            fn_utf8, sizeof(fn_utf8), NULL, NULL);
        char rootfs_rel[1024];
        snprintf(rootfs_rel, sizeof(rootfs_rel), "%s/%s",
                 rootfs_rel_prefix, fn_utf8);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            count += write_manifest_walk_dir(f, abs_path, rootfs_rel);
        } else {
            /* manifest line: <host path>\t<rootfs path>\n */
            fwprintf(f, L"%s\t", abs_path);
            /* Write rootfs path as wide for utf-8-bom-safe round-trip. */
            wchar_t rootfs_wide[1024];
            MultiByteToWideChar(CP_UTF8, 0, rootfs_rel, -1,
                                rootfs_wide, 1024);
            fwprintf(f, L"%s\n", rootfs_wide);
            count++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return count;
}

/* Write a small utf-8 file at <staging>\<basename>, and append a manifest
   line mapping it into the rootfs at <rootfs_path>. Returns 1 on success,
   0 on failure (and logs). Content is written WITHOUT a trailing newline
   so the firstboot script can read it back unchanged. */
static int stage_marker_file(FILE *manifest_f, const wchar_t *staging,
                             const wchar_t *basename,
                             const char *content, size_t content_len,
                             const wchar_t *rootfs_path)
{
    wchar_t host[MAX_PATH];
    swprintf_s(host, MAX_PATH, L"%s\\%s", staging, basename);
    HANDLE h = CreateFileW(host, GENERIC_WRITE, 0, NULL,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        asb_log(L"WARN: could not create marker on host: %s", basename);
        return 0;
    }
    if (content_len > 0) {
        DWORD wr = 0;
        if (!WriteFile(h, content, (DWORD)content_len, &wr, NULL) || wr != content_len) {
            CloseHandle(h);
            asb_log(L"Error: could not write marker on host: %s", basename);
            return 0;
        }
    }
    CloseHandle(h);
    return fwprintf(manifest_f, L"%s\t%s\n", host, rootfs_path) >= 0;
}

/* ====================================================================
 * Host locale / keyboard / timezone detection + Windows->Linux mapping
 *
 * At VM-create time we read the *current user's* Windows regional
 * settings and translate them to the Ubuntu guest's equivalents, which
 * firstboot applies (replacing the old hardcoded en_US / us / New_York).
 *
 * Language is GATED: Ubuntu's ISO only ships pre-installed UI
 * translations for 8 languages (de, en, es, fr, it, pt, ru, zh). If the
 * host language isn't one of those, the locale falls back to en_US.UTF-8
 * so the guest never lands on a half-translated desktop. Keyboard and
 * timezone are NOT gated — every XKB layout and IANA zone is present in
 * the squashfs offline, so they always match the host.
 * ==================================================================== */

/* Map a BCP-47 tag (e.g. "en-GB", "zh-Hans-CN", "ja-JP") to a Linux
 * locale string ("en_GB.UTF-8"). Returns the en_US.UTF-8 fallback when
 * the primary language subtag is not one of the 8 preinstalled langs. */
static void win_locale_to_linux(const wchar_t *bcp47, char *out, size_t out_sz)
{
    static const wchar_t *supported[] = {
        L"de", L"en", L"es", L"fr", L"it", L"pt", L"ru", L"zh"
    };
    /* Default region per language when the host tag carries no region. */
    static const struct { const wchar_t *lang; const char *loc; } defloc[] = {
        { L"de", "de_DE" }, { L"en", "en_US" }, { L"es", "es_ES" },
        { L"fr", "fr_FR" }, { L"it", "it_IT" }, { L"pt", "pt_PT" },
        { L"ru", "ru_RU" }, { L"zh", "zh_CN" },
    };

    strcpy_s(out, out_sz, "en_US.UTF-8");
    if (!bcp47 || !bcp47[0]) return;

    /* Split into up to 4 subtags. */
    wchar_t buf[64];
    wcsncpy_s(buf, 64, bcp47, _TRUNCATE);
    wchar_t lang[16] = L"", script[16] = L"", region[16] = L"";
    {
        wchar_t *ctx = NULL;
        wchar_t *tok = wcstok_s(buf, L"-", &ctx);
        if (tok) { wcsncpy_s(lang, 16, tok, _TRUNCATE); _wcslwr_s(lang, 16); }
        while ((tok = wcstok_s(NULL, L"-", &ctx)) != NULL) {
            size_t l = wcslen(tok);
            if (l == 4) { wcsncpy_s(script, 16, tok, _TRUNCATE); }       /* script */
            else if (l == 2 || l == 3) { wcsncpy_s(region, 16, tok, _TRUNCATE);
                                         _wcsupr_s(region, 16); }        /* region */
        }
    }
    if (!lang[0]) return;

    /* Gate on the 8 supported languages. */
    int ok = 0;
    for (int i = 0; i < (int)(sizeof(supported)/sizeof(supported[0])); i++)
        if (_wcsicmp(lang, supported[i]) == 0) { ok = 1; break; }
    if (!ok) return;  /* keep en_US.UTF-8 fallback */

    /* Chinese needs script->region resolution (zh_CN vs zh_TW etc.). */
    if (_wcsicmp(lang, L"zh") == 0) {
        const char *loc = "zh_CN";
        if (region[0]) {
            if      (!_wcsicmp(region, L"TW")) loc = "zh_TW";
            else if (!_wcsicmp(region, L"HK")) loc = "zh_HK";
            else if (!_wcsicmp(region, L"SG")) loc = "zh_SG";
            else                               loc = "zh_CN";
        } else if (script[0]) {
            loc = (!_wcsicmp(script, L"Hant")) ? "zh_TW" : "zh_CN";
        }
        strcpy_s(out, out_sz, loc);
        strcat_s(out, out_sz, ".UTF-8");
        return;
    }

    if (region[0]) {
        char lang_a[16], region_a[16];
        WideCharToMultiByte(CP_UTF8, 0, lang, -1, lang_a, sizeof(lang_a), NULL, NULL);
        WideCharToMultiByte(CP_UTF8, 0, region, -1, region_a, sizeof(region_a), NULL, NULL);
        snprintf(out, out_sz, "%s_%s.UTF-8", lang_a, region_a);
    } else {
        for (int i = 0; i < (int)(sizeof(defloc)/sizeof(defloc[0])); i++)
            if (_wcsicmp(lang, defloc[i].lang) == 0) {
                snprintf(out, out_sz, "%s.UTF-8", defloc[i].loc);
                break;
            }
    }
}

/* Map a Windows keyboard input-language id (LOWORD of an HKL) to an XKB
 * layout. Never gated — all layouts ship in xkb-data. Fallback "us". */
static void langid_to_xkb(WORD langid, char *out, size_t out_sz)
{
    static const struct { WORD id; const char *xkb; } map[] = {
        { 0x0409, "us" }, { 0x0809, "gb" }, { 0x0c09, "us" }, /* en-AU->us */
        { 0x0407, "de" }, { 0x0c07, "at" }, { 0x0807, "ch" },
        { 0x040c, "fr" }, { 0x0c0c, "ca" }, { 0x080c, "be" }, { 0x100c, "ch" },
        { 0x0410, "it" }, { 0x0810, "ch" },
        { 0x040a, "es" }, { 0x080a, "latam" }, { 0x0c0a, "es" },
        { 0x0416, "br" }, { 0x0816, "pt" },
        { 0x0411, "jp" }, { 0x0412, "kr" },
        { 0x0804, "cn" }, { 0x0404, "tw" }, { 0x0c04, "cn" }, { 0x1404, "cn" },
        { 0x0419, "ru" }, { 0x0415, "pl" },
        { 0x0413, "nl" }, { 0x0813, "be" },
        { 0x041d, "se" }, { 0x0414, "no" }, { 0x0406, "dk" }, { 0x040b, "fi" },
        { 0x0405, "cz" }, { 0x040e, "hu" }, { 0x041f, "tr" },
        { 0x0401, "ara" }, { 0x040d, "il" }, { 0x041e, "th" },
        { 0x0422, "ua" }, { 0x0418, "ro" }, { 0x0408, "gr" },
        { 0x0402, "bg" }, { 0x041a, "hr" }, { 0x041b, "sk" }, { 0x0424, "si" },
        { 0x0425, "ee" }, { 0x0426, "lv" }, { 0x0427, "lt" },
    };
    strcpy_s(out, out_sz, "us");
    for (int i = 0; i < (int)(sizeof(map)/sizeof(map[0])); i++)
        if (map[i].id == langid) { strcpy_s(out, out_sz, map[i].xkb); return; }
    /* Fall back on the primary language id (low 10 bits) for unlisted
     * sublang variants. */
    WORD prim = (WORD)(langid & 0x3ff);
    for (int i = 0; i < (int)(sizeof(map)/sizeof(map[0])); i++)
        if ((WORD)(map[i].id & 0x3ff) == prim) { strcpy_s(out, out_sz, map[i].xkb); return; }
}

static void host_keyboard_to_linux(DWORD klid, WORD language,
                                   char *layout, size_t layout_sz,
                                   char *variant, size_t variant_sz,
                                   char *input_method, size_t input_method_sz)
{
    static const struct { DWORD klid; const char *layout, *variant; } variants[] = {
        { 0x00010409, "us", "dvorak" }, { 0x00020409, "us", "intl" },
        { 0x00000452, "gb", "extd" }, { 0x0000100c, "ch", "fr" },
        { 0x00001009, "ca", "" }, { 0x00000c0c, "ca", "fr-legacy" },
        { 0x00011009, "ca", "multix" }, { 0x0001041f, "tr", "f" },
        { 0x00010419, "ru", "typewriter" }, { 0x00010405, "cz", "qwerty" },
        { 0x00010415, "pl", "qwertz" }, { 0x00010410, "it", "ibm" },
    };
    langid_to_xkb((WORD)klid, layout, layout_sz);
    variant[0] = input_method[0] = '\0';
    for (int i = 0; i < ARRAYSIZE(variants); i++) {
        if (variants[i].klid == klid) {
            strcpy_s(layout, layout_sz, variants[i].layout);
            strcpy_s(variant, variant_sz, variants[i].variant);
            break;
        }
    }
    switch (PRIMARYLANGID(language)) {
    case LANG_CHINESE:
        strcpy_s(layout, layout_sz, "us");
        strcpy_s(input_method, input_method_sz,
                 language == 0x0804 || language == 0x1004 ? "libpinyin" : "chewing");
        break;
    case LANG_JAPANESE: {
        DWORD thread = GetWindowThreadProcessId(GetForegroundWindow(), NULL);
        HKL keyboard = GetKeyboardLayout(thread);
        /* Japanese IME supports both JIS and US physical keyboards. */
        strcpy_s(layout, layout_sz,
                 MapVirtualKeyExW(0x1a, MAPVK_VSC_TO_VK_EX, keyboard) == VK_OEM_3 ? "jp" : "us");
        strcpy_s(input_method, input_method_sz, "mozc-jp");
        break;
    }
    case LANG_KOREAN:
        strcpy_s(layout, layout_sz, "kr");
        strcpy_s(variant, variant_sz, "kr104");
        strcpy_s(input_method, input_method_sz, "hangul");
        break;
    }
}

/* Map a Windows time-zone key name to an IANA zone. Never gated — all
 * zones ship in tzdata. Fallback "Etc/UTC". Subset of CLDR windowsZones
 * covering the common zones; unknown keys fall back to UTC. */
static void win_tz_to_iana(const wchar_t *keyname, char *out, size_t out_sz)
{
    static const struct { const wchar_t *win; const char *iana; } map[] = {
        { L"Dateline Standard Time",        "Etc/GMT+12" },
        { L"Hawaiian Standard Time",        "Pacific/Honolulu" },
        { L"Alaskan Standard Time",         "America/Anchorage" },
        { L"Pacific Standard Time",         "America/Los_Angeles" },
        { L"US Mountain Standard Time",     "America/Phoenix" },
        { L"Mountain Standard Time",        "America/Denver" },
        { L"Central Standard Time",         "America/Chicago" },
        { L"Canada Central Standard Time",  "America/Regina" },
        { L"Central America Standard Time", "America/Guatemala" },
        { L"Eastern Standard Time",         "America/New_York" },
        { L"US Eastern Standard Time",      "America/Indiana/Indianapolis" },
        { L"Atlantic Standard Time",        "America/Halifax" },
        { L"SA Pacific Standard Time",      "America/Bogota" },
        { L"SA Eastern Standard Time",      "America/Cayenne" },
        { L"E. South America Standard Time","America/Sao_Paulo" },
        { L"Argentina Standard Time",       "America/Buenos_Aires" },
        { L"Greenwich Standard Time",       "Atlantic/Reykjavik" },
        { L"GMT Standard Time",             "Europe/London" },
        { L"W. Europe Standard Time",       "Europe/Berlin" },
        { L"Central Europe Standard Time",  "Europe/Budapest" },
        { L"Romance Standard Time",         "Europe/Paris" },
        { L"Central European Standard Time","Europe/Warsaw" },
        { L"W. Central Africa Standard Time","Africa/Lagos" },
        { L"FLE Standard Time",             "Europe/Kiev" },
        { L"GTB Standard Time",             "Europe/Bucharest" },
        { L"E. Europe Standard Time",       "Europe/Chisinau" },
        { L"Russian Standard Time",         "Europe/Moscow" },
        { L"Turkey Standard Time",          "Europe/Istanbul" },
        { L"Israel Standard Time",          "Asia/Jerusalem" },
        { L"Egypt Standard Time",           "Africa/Cairo" },
        { L"South Africa Standard Time",    "Africa/Johannesburg" },
        { L"Arabian Standard Time",         "Asia/Dubai" },
        { L"Arab Standard Time",            "Asia/Riyadh" },
        { L"Iran Standard Time",            "Asia/Tehran" },
        { L"Pakistan Standard Time",        "Asia/Karachi" },
        { L"India Standard Time",           "Asia/Kolkata" },
        { L"Bangladesh Standard Time",      "Asia/Dhaka" },
        { L"SE Asia Standard Time",         "Asia/Bangkok" },
        { L"China Standard Time",           "Asia/Shanghai" },
        { L"Singapore Standard Time",       "Asia/Singapore" },
        { L"Taipei Standard Time",          "Asia/Taipei" },
        { L"Tokyo Standard Time",           "Asia/Tokyo" },
        { L"Korea Standard Time",           "Asia/Seoul" },
        { L"W. Australia Standard Time",    "Australia/Perth" },
        { L"AUS Central Standard Time",     "Australia/Darwin" },
        { L"AUS Eastern Standard Time",     "Australia/Sydney" },
        { L"E. Australia Standard Time",    "Australia/Brisbane" },
        { L"New Zealand Standard Time",     "Pacific/Auckland" },
        { L"UTC",                           "Etc/UTC" },
    };
    strcpy_s(out, out_sz, "Etc/UTC");
    if (!keyname || !keyname[0]) return;
    for (int i = 0; i < (int)(sizeof(map)/sizeof(map[0])); i++)
        if (_wcsicmp(keyname, map[i].win) == 0) {
            strcpy_s(out, out_sz, map[i].iana); return;
        }
}

/* Read the current user's locale, keyboard layout, and timezone from the
 * Windows host and translate to Linux equivalents. Best-effort: any
 * failure leaves the corresponding output at its safe default. */
static void detect_host_locale_settings(char *locale, size_t locale_sz,
                                        char *xkb, size_t xkb_sz,
                                        char *variant, size_t variant_sz,
                                        char *input_method, size_t input_method_sz,
                                        char *tz, size_t tz_sz)
{
    /* Locale (gated). */
    {
        wchar_t name[LOCALE_NAME_MAX_LENGTH] = L"";
        if (GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) > 0)
            win_locale_to_linux(name, locale, locale_sz);
        else
            strcpy_s(locale, locale_sz, "en_US.UTF-8");
        asb_log(L"Host locale: %s -> %hs", name[0] ? name : L"(none)", locale);
    }
    /* Keyboard (not gated). */
    {
        DWORD klid;
        WORD langid;
        wchar_t input_locale[128];
        get_host_keyboard_settings(input_locale, ARRAYSIZE(input_locale), &klid, &langid);
        host_keyboard_to_linux(klid, langid, xkb, xkb_sz,
                                variant, variant_sz, input_method, input_method_sz);
        asb_log(L"Host keyboard: %s -> %hs %hs %hs", input_locale, xkb, variant, input_method);
    }
    /* Timezone (not gated). */
    {
        DYNAMIC_TIME_ZONE_INFORMATION dtzi;
        DWORD r = GetDynamicTimeZoneInformation(&dtzi);
        if (r != TIME_ZONE_ID_INVALID && dtzi.TimeZoneKeyName[0])
            win_tz_to_iana(dtzi.TimeZoneKeyName, tz, tz_sz);
        else
            strcpy_s(tz, tz_sz, "Etc/UTC");
        asb_log(L"Host timezone: %s -> %hs",
                (r != TIME_ZONE_ID_INVALID) ? dtzi.TimeZoneKeyName : L"(invalid)", tz);
    }
}

static int generate_vhdx_manifest_ubuntu(const wchar_t *manifest_path,
                                         const wchar_t *staging,
                                         const wchar_t *res_dir,
                                         BOOL ssh_enabled,
                                         const wchar_t *admin_user,
                                         const char *admin_pw_hash,
                                         const char *host_locale,
                                         const char *host_xkb,
                                         const char *host_variant,
                                         const char *host_input_method,
                                         const char *host_tz,
                                         const wchar_t *vm_name)
{
    wchar_t extras[MAX_PATH];
    if (!admin_user || !admin_user[0] || !admin_pw_hash || !admin_pw_hash[0]) {
        asb_log(L"Error: Linux username and password hash are required.");
        return -1;
    }
    CreateDirectoryW(staging, NULL);
    /* Populate staging\extras\ with the full agent + module + units tree. */
    stage_linux_agent_and_extras(staging, res_dir, ssh_enabled);

    swprintf_s(extras, MAX_PATH, L"%s\\extras", staging);
    if (GetFileAttributesW(extras) == INVALID_FILE_ATTRIBUTES) {
        asb_log(L"Linux extras dir was not created: %s", extras);
        return -1;
    }

    FILE *f = NULL;
    if (_wfopen_s(&f, manifest_path, L"w, ccs=UTF-8") != 0 || !f) {
        asb_log(L"Failed to open Linux manifest for write: %s", manifest_path);
        return -1;
    }
    /* Walk extras\ -> /opt/appsandbox/ */
    int n = write_manifest_walk_dir(f, extras, "/opt/appsandbox");

    /* Both account markers are required; do not build a guest that would use
       firstboot's placeholder credentials because either marker is missing. */
    {
        char user_utf8[128];
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, admin_user, -1,
                                 user_utf8, sizeof(user_utf8), NULL, NULL) ||
            !stage_marker_file(f, staging, L"admin-user.marker",
                                user_utf8, strlen(user_utf8),
                                L"/etc/appsandbox-admin-user") ||
            !stage_marker_file(f, staging, L"admin-hash.marker",
                                admin_pw_hash, strlen(admin_pw_hash),
                                L"/etc/appsandbox-admin-hash")) {
            asb_log(L"Error: failed to stage Linux account credentials.");
            fclose(f);
            return -1;
        }
        n += 2;
        asb_log(L"Linux admin: staged user=%s + $6$ hash marker", admin_user);
    }

    if (ssh_enabled) {
        /* Zero-byte marker the firstboot keys on to install + enable
         * openssh-server. */
        n += stage_marker_file(f, staging, L"ssh-enabled.marker",
                               NULL, 0, L"/etc/appsandbox-ssh-enabled");
        asb_log(L"ssh_enabled: staged /etc/appsandbox-ssh-enabled marker");
    }

    /* Host-derived locale / keyboard / timezone. firstboot STEP 3 + 4
     * read these; absent markers fall back to en_US.UTF-8 / us / Etc/UTC. */
    if (host_locale && host_locale[0])
        n += stage_marker_file(f, staging, L"locale.marker",
                               host_locale, strlen(host_locale),
                               L"/etc/appsandbox-locale");
    if (host_xkb && host_xkb[0])
        n += stage_marker_file(f, staging, L"keyboard.marker",
                               host_xkb, strlen(host_xkb),
                               L"/etc/appsandbox-keyboard");
    if (host_variant && host_variant[0])
        n += stage_marker_file(f, staging, L"keyboard-variant.marker",
                               host_variant, strlen(host_variant),
                               L"/etc/appsandbox-keyboard-variant");
    if (host_input_method && host_input_method[0])
        n += stage_marker_file(f, staging, L"input-method.marker",
                               host_input_method, strlen(host_input_method),
                               L"/etc/appsandbox-input-method");
    if (host_tz && host_tz[0])
        n += stage_marker_file(f, staging, L"timezone.marker",
                               host_tz, strlen(host_tz),
                               L"/etc/appsandbox-timezone");
    asb_log(L"Host regional markers staged: locale=%hs keyboard=%hs tz=%hs",
            host_locale ? host_locale : "(none)",
            host_xkb ? host_xkb : "(none)",
            host_tz ? host_tz : "(none)");

    /* Hostname from the AppSandbox VM name (mirrors the Windows
     * ComputerName path). The web UI already validates the name to a
     * legal lowercase RFC-1123 hostname, so we write it verbatim;
     * firstboot STEP 2 reads it and falls back to "ubuntu" if absent. */
    if (vm_name && vm_name[0]) {
        char host_utf8[256];
        WideCharToMultiByte(CP_UTF8, 0, vm_name, -1,
                            host_utf8, sizeof(host_utf8), NULL, NULL);
        n += stage_marker_file(f, staging, L"hostname.marker",
                               host_utf8, strlen(host_utf8),
                               L"/etc/appsandbox-hostname");
        asb_log(L"Linux hostname: staged /etc/appsandbox-hostname = %s", vm_name);
    }

    {
        BOOL written = !ferror(f);
        if (fclose(f) != 0) written = FALSE;
        if (!written) return -1;
    }
    asb_log(L"Linux staging manifest written: %s (%d file(s))", manifest_path, n);
    return n;
}

/* ---- Detect the Ubuntu release codename + kernel version from an ISO.
 *
 * Mounts the ISO read-only via VirtDisk, reads:
 *   - the only subdir under <iso>:\dists\        -> codename (e.g. "resolute")
 *   - <iso>:\pool\main\l\linux\linux-image-*-generic_*.deb
 *     -> kernel version (e.g. "7.0.0-14-generic") parsed from filename
 *
 * Returns 0 on success and fills the two output buffers; non-zero on
 * any error (caller logs + skips the build-deps prefetch).
 *
 * Output buffers should be at least 64 wchars each. */
static int detect_iso_kernel(const wchar_t *iso_path,
                             wchar_t *codename_out, size_t codename_cap,
                             wchar_t *kver_out, size_t kver_cap,
                             HANDLE *iso_out, wchar_t *drive_out)
{
    HANDLE iso_handle = INVALID_HANDLE_VALUE;
    DWORD cdrom_before, cdrom_after, newly;
    wchar_t iso_drive = 0;
    int rc = -1;

    codename_out[0] = 0;
    kver_out[0]     = 0;
    *iso_out = INVALID_HANDLE_VALUE;
    *drive_out = 0;

    /* Snapshot current CD-ROM drive letters before mount. */
    cdrom_before = 0;
    for (int i = 0; i < 26; i++) {
        wchar_t root[4]; swprintf_s(root, 4, L"%c:\\", (wchar_t)(L'A' + i));
        if (GetDriveTypeW(root) == DRIVE_CDROM) cdrom_before |= (1u << i);
    }

    /* Mount the ISO via VirtDisk. */
    {
        VIRTUAL_STORAGE_TYPE st;
        OPEN_VIRTUAL_DISK_PARAMETERS op;
        ZeroMemory(&st, sizeof(st));
        st.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_ISO;
        ZeroMemory(&op, sizeof(op));
        op.Version = OPEN_VIRTUAL_DISK_VERSION_1;

        if (OpenVirtualDisk(&st, iso_path,
                            VIRTUAL_DISK_ACCESS_READ,
                            OPEN_VIRTUAL_DISK_FLAG_NONE,
                            &op, &iso_handle) != ERROR_SUCCESS) {
            asb_log(L"detect_iso_kernel: OpenVirtualDisk failed (%lu)",
                    GetLastError());
            return -1;
        }
        if (AttachVirtualDisk(iso_handle, NULL,
                              ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY,
                              0, NULL, NULL) != ERROR_SUCCESS) {
            asb_log(L"detect_iso_kernel: AttachVirtualDisk failed (%lu)",
                    GetLastError());
            CloseHandle(iso_handle);
            return -1;
        }
    }

    /* Wait for the drive letter (≤10 s). */
    for (int i = 0; i < 20; i++) {
        cdrom_after = 0;
        for (int b = 0; b < 26; b++) {
            wchar_t root[4]; swprintf_s(root, 4, L"%c:\\", (wchar_t)(L'A' + b));
            if (GetDriveTypeW(root) == DRIVE_CDROM) cdrom_after |= (1u << b);
        }
        newly = cdrom_after & ~cdrom_before;
        if (newly) {
            for (int b = 0; b < 26; b++) {
                if (newly & (1u << b)) { iso_drive = (wchar_t)(L'A' + b); break; }
            }
            break;
        }
        Sleep(500);
    }
    if (!iso_drive) {
        asb_log(L"detect_iso_kernel: ISO mounted but no drive letter");
        goto cleanup;
    }

    /* Wait for the filesystem to become accessible (the drive letter
     * appears before the volume's FS is ready to serve directory
     * enumeration — without this wait, FindFirstFileW on <drive>:\dists\
     * returns ERROR_PATH_NOT_FOUND even though the path exists). Same
     * pattern as ubuntu_vhdx.c's iso mount: poll GetVolumeInformationW
     * until it succeeds. Up to ~15 s. */
    {
        wchar_t root[4]; swprintf_s(root, 4, L"%c:\\", iso_drive);
        wchar_t vol_label[64];
        int ready = 0;
        for (int i = 0; i < 30; i++) {
            if (GetVolumeInformationW(root, vol_label, 64, NULL, NULL, NULL, NULL, 0)) {
                ready = 1; break;
            }
            Sleep(500);
        }
        if (!ready) {
            asb_log(L"detect_iso_kernel: %c:\\ never became accessible", iso_drive);
            goto cleanup;
        }
    }

    /* 1. Codename: first non-dotfile subdir under <iso>:\dists\ */
    {
        wchar_t spec[MAX_PATH];
        swprintf_s(spec, MAX_PATH, L"%c:\\dists\\*", iso_drive);
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(spec, &fd);
        if (fh == INVALID_HANDLE_VALUE) {
            asb_log(L"detect_iso_kernel: %c:\\dists\\ not found", iso_drive);
            goto cleanup;
        }
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (fd.cFileName[0] == L'.') continue;
            wcsncpy_s(codename_out, codename_cap, fd.cFileName, _TRUNCATE);
            break;
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
        if (!codename_out[0]) {
            asb_log(L"detect_iso_kernel: no release subdir under dists/");
            goto cleanup;
        }
    }

    /* 2. Kernel version from linux-headers-<X.Y.Z-generic>_*_amd64.deb
     *    in pool/main/l/linux/. We use linux-headers- not linux-image-
     *    because the image .deb lives under pool/main/l/linux-signed/
     *    on signed-kernel Ubuntu releases, but the headers (which we
     *    need anyway for DKMS builds) are in pool/main/l/linux/ on all
     *    release flavors. The kver substring is identical.
     *
     *    Filename pattern (literal example):
     *      linux-headers-7.0.0-14-generic_7.0.0-14.14_amd64.deb
     *
     *    FindFirstFileW doesn't reliably handle multi-`*` patterns on
     *    ISO 9660; glob with single wildcard and filter for "-generic_". */
    {
        wchar_t spec[MAX_PATH];
        swprintf_s(spec, MAX_PATH,
            L"%c:\\pool\\main\\l\\linux\\linux-headers-*.deb", iso_drive);
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(spec, &fd);
        if (fh == INVALID_HANDLE_VALUE) {
            asb_log(L"detect_iso_kernel: no linux-headers-*.deb in pool/main/l/linux");
            goto cleanup;
        }
        int found = 0;
        do {
            /* Skip the meta-package "linux-headers-X.Y.Z_<ver>_all.deb"
             * (no "-generic_"). We want the per-flavor headers. */
            if (!wcsstr(fd.cFileName, L"-generic_")) continue;
            const wchar_t *p = wcsstr(fd.cFileName, L"linux-headers-");
            if (!p) continue;
            p += wcslen(L"linux-headers-");
            const wchar_t *u = wcschr(p, L'_');
            if (!u) continue;
            size_t n = (size_t)(u - p);
            if (n == 0 || n >= kver_cap) continue;
            wcsncpy_s(kver_out, kver_cap, p, n);
            kver_out[n] = 0;
            found = 1;
            break;
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
        if (!found) {
            asb_log(L"detect_iso_kernel: no linux-headers-*-generic_*.deb found");
            goto cleanup;
        }
    }

    asb_log(L"detect_iso_kernel: codename=%s kver=%s", codename_out, kver_out);
    *iso_out = iso_handle;
    *drive_out = iso_drive;
    iso_handle = INVALID_HANDLE_VALUE;
    rc = 0;

cleanup:
    if (iso_handle != INVALID_HANDLE_VALUE) {
        DetachVirtualDisk(iso_handle, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
        CloseHandle(iso_handle);
    }
    return rc;
}

static int spawn_iso_patch_prefetch(const wchar_t *args)
{
    wchar_t exe_dir[MAX_PATH];
    GetModuleFileNameW(g_dll_module, exe_dir, MAX_PATH);
    { wchar_t *s = wcsrchr(exe_dir, L'\\'); if (s) *s = L'\0'; }

    wchar_t cmdline[2048];
    swprintf_s(cmdline, 2048,
        L"\"%s\\iso-patch.exe\" %s", exe_dir, args);

    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = { 0 };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        asb_log(L"prefetch: CreateProcess failed (%lu) for: %s",
                GetLastError(), cmdline);
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD ec = 1;
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return ec == 0 ? 0 : -1;
}

/* ---- Run iso-patch.exe --ubuntu-to-vhdx and stream its progress. ----
 *
 * Parallel helper for the Linux flow. Spawns iso-patch.exe, parses
 * STATUS:/PROGRESS:/ERROR:/DONE: stdout lines, updates the per-VM
 * progress callback. Same shape as the iso-patch invocation block
 * inside vhdx_create_thread, but for the Ubuntu mode (no LANG: handling).
 */
static HRESULT run_iso_patch_ubuntu(const wchar_t *iso_path,
                                     const wchar_t *vhdx_path,
                                     ULONG hdd_gb,
                                     const wchar_t *manifest_path,
                                     UINT64 vm_unique_id,
                                     wchar_t *error_msg, size_t error_msg_cap)
{
    wchar_t exe_dir[MAX_PATH], cmdline[2048];
    wchar_t *slash;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE hReadPipe = INVALID_HANDLE_VALUE, hWritePipe = INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES sa;
    BYTE line_buf[4096];
    int pos = 0;
    DWORD bytes_read = 0, exit_code = 0;
    HRESULT result = E_FAIL;

    GetModuleFileNameW(g_dll_module, exe_dir, MAX_PATH);
    slash = wcsrchr(exe_dir, L'\\'); if (slash) *slash = L'\0';

    if (manifest_path && manifest_path[0]) {
        swprintf_s(cmdline, 2048,
            L"\"%s\\iso-patch.exe\" --ubuntu-to-vhdx \"%s\" --output \"%s\" --size-gb %lu --stage \"%s\"",
            exe_dir, iso_path, vhdx_path, hdd_gb, manifest_path);
    } else {
        swprintf_s(cmdline, 2048,
            L"\"%s\\iso-patch.exe\" --ubuntu-to-vhdx \"%s\" --output \"%s\" --size-gb %lu",
            exe_dir, iso_path, vhdx_path, hdd_gb);
    }

    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&hReadPipe, &hWritePipe, &sa, 0)) {
        if (error_msg) swprintf_s(error_msg, error_msg_cap, L"CreatePipe failed (%lu)", GetLastError());
        return HRESULT_FROM_WIN32(GetLastError());
    }
    SetHandleInformation(hReadPipe, HANDLE_FLAG_INHERIT, 0);

    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = hWritePipe;
    si.hStdError = hWritePipe;
    ZeroMemory(&pi, sizeof(pi));

    if (!CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        DWORD err = GetLastError();
        if (error_msg) swprintf_s(error_msg, error_msg_cap, L"Failed to launch iso-patch.exe (%lu)", err);
        CloseHandle(hReadPipe);
        CloseHandle(hWritePipe);
        return HRESULT_FROM_WIN32(err);
    }
    CloseHandle(hWritePipe);
    hWritePipe = INVALID_HANDLE_VALUE;

    {
        char *cbuf = (char *)line_buf;
        int cbuf_size = (int)sizeof(line_buf);
        while (ReadFile(hReadPipe, cbuf + pos, (DWORD)(cbuf_size - pos - 1), &bytes_read, NULL) && bytes_read > 0) {
            int end = pos + (int)bytes_read;
            int start = 0;
            cbuf[end] = '\0';
            for (int ci = start; ci < end; ci++) {
                if (cbuf[ci] == '\n' || cbuf[ci] == '\r') {
                    cbuf[ci] = '\0';
                    if (ci > start) {
                        char *line = cbuf + start;
                        if (strncmp(line, "PROGRESS:", 9) == 0) {
                            int pct = atoi(line + 9);
                            /* Match the Windows path exactly: staging flag
                               flips only on the literal "Staging" substring,
                               so genuine staging phases set it (e.g.
                               "Staging grub modules") and ext4/squashfs
                               progress lines do not. */
                            BOOL is_staging = (strstr(line + 9, "Staging") != NULL);
                            VmInstance *pvm;
                            EnterCriticalSection(&g_cs);
                            pvm = asb_find_vm_by_id(vm_unique_id);
                            if (pvm) {
                                pvm->vhdx_progress = pct;
                                pvm->vhdx_staging = is_staging;
                            }
                            LeaveCriticalSection(&g_cs);
                            if (pvm)
                                notify_progress(vm_handle(pvm), pct, is_staging, g_progress_ud);
                        } else if (strncmp(line, "ERROR:", 6) == 0) {
                            if (error_msg && error_msg[0] == L'\0')
                                MultiByteToWideChar(CP_ACP, 0, line + 6, -1, error_msg, (int)error_msg_cap);
                            result = E_FAIL;
                        } else if (strncmp(line, "DONE:", 5) == 0) {
                            result = S_OK;
                        }
                    }
                    start = ci + 1;
                    if (start < end && (cbuf[start] == '\n' || cbuf[start] == '\r')) start++;
                }
            }
            if (start < end) { memmove(cbuf, cbuf + start, end - start); pos = end - start; }
            else pos = 0;
        }
    }

    CloseHandle(hReadPipe);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (exit_code != 0 && result != S_OK) {
        if (error_msg && error_msg[0] == L'\0')
            swprintf_s(error_msg, error_msg_cap, L"iso-patch.exe exited with code %lu", exit_code);
        result = E_FAIL;
    }
    return result;
}

/* ---- Background Linux create thread (direct ISO -> VHDX) ----
 *
 * Spawns iso-patch.exe --ubuntu-to-vhdx, which builds a fully-installed
 * ext4 rootfs + signed shim/grub ESP directly from the user-picked
 * Ubuntu Desktop ISO. Host-side install (squashfs -> ext4), no in-guest
 * installer and no user interaction.
 *
 * First-boot configuration (hostname, user, network, OOBE skip,
 * grub-install/update-grub) runs from a one-shot systemd unit planted
 * into the rootfs at build time.
 */
typedef struct {
    VmConfig    config;
    UINT64      vm_unique_id;
    wchar_t     vhdx_dir[MAX_PATH];
    wchar_t     endpoint_guid[64];
    GUID        network_id;
    GUID        endpoint_id;
    HRESULT     result;
    wchar_t     error_msg[512];
    VmInstance *vm_inst;
    BOOL        vhdx_created;
    char        host_locale[64];
    char        host_xkb[32];
    char        host_variant[32];
    char        host_input_method[64];
    char        host_tz[64];
} LinuxCreateArgs;

static DWORD WINAPI linux_create_thread(LPVOID param)
{
    LinuxCreateArgs *args = (LinuxCreateArgs *)param;
    HRESULT hr;
    wchar_t exe_dir[MAX_PATH], res_dir[MAX_PATH];
    wchar_t staging[MAX_PATH], manifest[MAX_PATH];
    wchar_t *slash;

    /* ---- 1. Build the VHDX directly from the Ubuntu ISO via iso-patch.
       Host-side install (squashfs -> ext4), no in-guest installer. The
       first-boot service planted inside the rootfs handles per-VM
       configuration. ---- */
    asb_log(L"Building Linux VHDX from %s (size=%lu GB)...",
            args->config.image_path, args->config.hdd_gb);
    DeleteFileW(args->config.vhdx_path);
    /* resources_iso_path is unused for the direct-ISO flow but the field
       still exists in the config; clear it so hcs_vm doesn't try to attach. */
    args->config.resources_iso_path[0] = L'\0';

    /* (Detection + prefetch happen below, after we've decided on the
       staging dir, since the prefetches write directly into it.) */

    swprintf_s(staging, MAX_PATH, L"%s\\_vhdx_staging", args->vhdx_dir);
    CreateDirectoryW(staging, NULL);
    swprintf_s(manifest, MAX_PATH, L"%s\\manifest.txt", staging);

    {
        wchar_t extras[MAX_PATH], args_buf[2048];
        swprintf_s(extras, MAX_PATH, L"%s\\extras", staging);
        CreateDirectoryW(extras, NULL);

        /* Prefetch 1: Linux sources from GitHub. Writes agent-src/,
           asb_drm-src/, dxgkrnl-src/, systemd/, modprobe.d-asb_drm.conf,
           50-appsandbox-gpu, org.gnome.Shell-no-gpu.conf, appsandbox-gpu,
           wsl-mesa.tar.zst directly into <staging>/extras/. */
        asb_log(L"Prefetch 1/3: downloading Linux sources from GitHub...");
        swprintf_s(args_buf, 2048,
            L"--prefetch-repo --tag \"" ASB_LINUX_CLIENT_TAG
            L"\" --mesa-tag \"" ASB_LINUX_MESA_TAG
            L"\" --dxgkrnl-tag \"" ASB_LINUX_DXGKRNL_TAG L"\" --out-dir \"%s\"",
            extras);
        if (spawn_iso_patch_prefetch(args_buf) != 0) {
            args->result = E_FAIL;
            wcscpy_s(args->error_msg, ARRAYSIZE(args->error_msg),
                      L"Failed to download the pinned Linux guest dependencies.");
            SecureZeroMemory(args->config.admin_pass, sizeof(args->config.admin_pass));
            goto done;
        }

        /* Prefetch 2: apt build-deps closure from archive.ubuntu.com.
           Needs (codename, kernel) detected from the ISO. */
        asb_log(L"Prefetch 2/3: apt build-deps closure...");
        wchar_t codename[64] = L"", kver[64] = L"";
        HANDLE iso_handle = INVALID_HANDLE_VALUE;
        wchar_t iso_drive = 0;
        if (detect_iso_kernel(args->config.image_path,
                              codename, ARRAYSIZE(codename),
                              kver,     ARRAYSIZE(kver),
                              &iso_handle, &iso_drive) == 0) {
            wchar_t apt_out[MAX_PATH];
            swprintf_s(apt_out, MAX_PATH, L"%s\\local-apt-extras", extras);
            swprintf_s(args_buf, 2048,
                L"--prefetch-build-deps --codename \"%s\" --kernel \"%s\" "
                L"--out-dir \"%s\" --iso-root \"%c:\"",
                codename, kver, apt_out, iso_drive);
            int prefetch_result = spawn_iso_patch_prefetch(args_buf);
            DetachVirtualDisk(iso_handle, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
            CloseHandle(iso_handle);
            if (prefetch_result != 0) {
                args->result = E_FAIL;
                wcscpy_s(args->error_msg, ARRAYSIZE(args->error_msg),
                          L"Failed to download the Linux guest build packages.");
                SecureZeroMemory(args->config.admin_pass, sizeof(args->config.admin_pass));
                goto done;
            }
        } else {
            args->result = E_FAIL;
            wcscpy_s(args->error_msg, ARRAYSIZE(args->error_msg),
                      L"Failed to identify the Ubuntu release and kernel for guest dependencies.");
            SecureZeroMemory(args->config.admin_pass, sizeof(args->config.admin_pass));
            goto done;
        }

        /* Prefetch 3: wsl-deps proprietary .so libs from Microsoft NuGet. */
        asb_log(L"Prefetch 3/3: wsl-deps .so libs...");
        wchar_t wsl_out[MAX_PATH];
        swprintf_s(wsl_out, MAX_PATH, L"%s\\wsl-deps", extras);
        swprintf_s(args_buf, 2048,
            L"--prefetch-wsl-deps --out-dir \"%s\"", wsl_out);
        if (spawn_iso_patch_prefetch(args_buf) != 0)
            asb_log(L"WARN: prefetch-wsl-deps failed");
    }

    GetModuleFileNameW(g_dll_module, exe_dir, MAX_PATH);
    slash = wcsrchr(exe_dir, L'\\'); if (slash) *slash = L'\0';
    swprintf_s(res_dir, MAX_PATH, L"%s\\resources", exe_dir);
    if (GetFileAttributesW(res_dir) == INVALID_FILE_ATTRIBUTES)
        wcscpy_s(res_dir, MAX_PATH, exe_dir);

    /* Hash the modal-supplied admin password into glibc $6$ format so the
       firstboot can drop it straight into /etc/shadow via `usermod -p`.
       Plaintext is wiped immediately after — same pattern as the Windows
       autounattend path. */
    char admin_pw_hash[256] = {0};
    if (!args->config.admin_pass[0] ||
        !unix_password_hash(args->config.admin_pass, admin_pw_hash, sizeof(admin_pw_hash))) {
        SecureZeroMemory(args->config.admin_pass, sizeof(args->config.admin_pass));
        SecureZeroMemory(admin_pw_hash, sizeof(admin_pw_hash));
        args->result = E_FAIL;
        wcscpy_s(args->error_msg, ARRAYSIZE(args->error_msg),
                  L"Failed to hash the Linux password.");
        goto done;
    }
    SecureZeroMemory(args->config.admin_pass, sizeof(args->config.admin_pass));

    int n_staged = generate_vhdx_manifest_ubuntu(manifest, staging, res_dir,
                                                  args->config.ssh_enabled,
                                                  args->config.admin_user,
                                                  admin_pw_hash,
                                                  args->host_locale, args->host_xkb,
                                                  args->host_variant, args->host_input_method,
                                                  args->host_tz,
                                                  args->config.name);
    SecureZeroMemory(admin_pw_hash, sizeof(admin_pw_hash));
    if (n_staged < 0) {
        args->result = E_FAIL;
        swprintf_s(args->error_msg, 512, L"Failed to generate Linux staging manifest");
        goto done;
    }

    hr = run_iso_patch_ubuntu(args->config.image_path, args->config.vhdx_path,
                              args->config.hdd_gb,
                              n_staged > 0 ? manifest : NULL,
                              args->vm_unique_id, args->error_msg, 512);
    if (FAILED(hr)) {
        args->result = hr;
        if (args->error_msg[0] == L'\0')
            swprintf_s(args->error_msg, 512,
                       L"Failed to build Linux VHDX from ISO (0x%08X)", hr);
        goto done;
    }
    args->vhdx_created = TRUE;

    args->config.image_path[0] = L'\0';

    hr = connect_vm_network(asb_find_vm_by_id(args->vm_unique_id), &args->config,
                            &args->network_id, &args->endpoint_id, args->endpoint_guid, TRUE);
    if (FAILED(hr)) {
        args->result = hr;
        swprintf_s(args->error_msg, 512, L"Could not connect VM networking (0x%08X)", hr);
        goto done;
    }

    /* ---- 6. HCS create + start (same as vhdx_create_thread:1145). ---- */
    {
        VmInstance temp_inst;
        ZeroMemory(&temp_inst, sizeof(temp_inst));

        hr = (args->endpoint_guid[0] != L'\0')
            ? hcs_create_vm_with_endpoint(&args->config, args->endpoint_guid, &temp_inst)
            : hcs_create_vm(&args->config, &temp_inst);
        if (FAILED(hr)) {
            args->result = hr;
            swprintf_s(args->error_msg, 512, L"Failed to create HCS VM (0x%08X)", hr);
            if (args->endpoint_guid[0]) {
                hcn_delete_endpoint(&args->endpoint_id);
                args->endpoint_guid[0] = L'\0';
            }
            goto done;
        }

        hr = hcs_start_vm(&temp_inst);
        if (FAILED(hr)) {
            args->result = hr;
            swprintf_s(args->error_msg, 512, L"Failed to start VM (0x%08X)", hr);
            hcs_close_vm(&temp_inst);
            if (args->endpoint_guid[0]) {
                hcn_delete_endpoint(&args->endpoint_id);
                args->endpoint_guid[0] = L'\0';
            }
            goto done;
        }

        {
            VmInstance *heap_inst = (VmInstance *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(VmInstance));
            if (heap_inst) memcpy(heap_inst, &temp_inst, sizeof(VmInstance));
            args->vm_inst = heap_inst;
        }

        args->result = S_OK;
    }

done:
    {
        VmInstance *inst;
        int idx;

        EnterCriticalSection(&g_cs);
        inst = asb_find_vm_by_id(args->vm_unique_id);
        idx = vm_index_of(vm_handle(inst));
        if (inst) {
            inst->building_vhdx = FALSE;
            wcscpy_s(inst->mac_address, ARRAYSIZE(inst->mac_address), args->config.mac_address);

            if (SUCCEEDED(args->result)) {
                VmInstance *heap_inst = args->vm_inst;
                if (heap_inst) {
                    hcs_unregister_vm_callback(heap_inst);
                    inst->handle = heap_inst->handle;
                    inst->runtime_id = heap_inst->runtime_id;
                    inst->running = TRUE;
                    asb_file_activate(inst->unique_id,&inst->runtime_id);
                    inst->gpu_mode = heap_inst->gpu_mode;
                    wcscpy_s(inst->gpu_id, ARRAYSIZE(inst->gpu_id), heap_inst->gpu_id);
                    update_vm_gpu_name(inst);
                    inst->network_mode = heap_inst->network_mode;
                    inst->network_id = args->network_id;
                    inst->endpoint_id = args->endpoint_id;
                    HeapFree(GetProcessHeap(), 0, heap_inst);
                    args->vm_inst = NULL;
                    hcs_register_vm_callback(inst);
                }
                LeaveCriticalSection(&g_cs);

                hcs_start_monitor(inst);
                vm_agent_start(inst);
                idd_probe_start(inst);
                asb_log(L"VM \"%s\" created and started.", inst->name);
                save_vm_list();
            } else if (args->vhdx_created) {
                LeaveCriticalSection(&g_cs);
                asb_log(L"VM \"%s\" created but failed to start: %s", inst->name, args->error_msg);
                asb_log(L"You can adjust settings and start it manually.");
                if (args->result == (HRESULT)0x800705AF)
                    asb_alert(L"The host doesn't have enough resources to start this VM.");
                else
                    asb_alert(L"Failed to start VM, check its configuration.");
                save_vm_list();
            } else {
                asb_log(L"Error creating VM \"%s\": %s", inst->name, args->error_msg);
                remove_vm_record(idx);
                inst = NULL;
                LeaveCriticalSection(&g_cs);
                remove_dir_recursive(args->vhdx_dir);
                save_vm_list();
                notify_removed(idx, g_removed_ud);
            }

            if (inst) notify_state(vm_handle(inst), inst->running, g_state_ud);
        } else {
            /* VM was deleted while building: don't leak the started HCS
               handle copy, and don't write into a stale slot. */
            LeaveCriticalSection(&g_cs);
            if (args->vm_inst) {
                hcs_unregister_vm_callback(args->vm_inst);
                hcs_close_vm(args->vm_inst);
                HeapFree(GetProcessHeap(), 0, args->vm_inst);
                args->vm_inst = NULL;
            }
        }
    }

    HeapFree(GetProcessHeap(), 0, args);
    return 0;
}

/* ================================================================
 * Public API Implementation
 * ================================================================ */

/* ---- Callback setters ---- */

ASB_API void asb_set_log_callback(AsbLogCallback cb, void *user_data)
{
    g_log_cb = cb;
    g_log_ud = user_data;
}

ASB_API void asb_set_state_callback(AsbStateCallback cb, void *user_data)
{
    g_state_cb = cb;
    g_state_ud = user_data;
}

ASB_API void asb_set_progress_callback(AsbProgressCallback cb, void *user_data)
{
    g_progress_cb = cb;
    g_progress_ud = user_data;
}

ASB_API void asb_set_alert_callback(AsbAlertCallback cb, void *user_data)
{
    g_alert_cb = cb;
    g_alert_ud = user_data;
}

ASB_API void asb_set_vm_removed_callback(AsbVmRemovedCallback cb, void *user_data)
{
    g_removed_cb = cb;
    g_removed_ud = user_data;
}

/* ---- Init / Cleanup ---- */

ASB_API HRESULT asb_init(void)
{
    if (g_initialized) return S_OK;
    InitializeCriticalSection(&g_cs);
    asb_file_init();
    for (int i = 0; i < ASB_MAX_VMS; ++i) g_vm_order[i] = &g_vm_storage[i];
    g_vm_count = 0;

    if (!hcs_init())
        asb_log(L"HCS: NOT available (is Hyper-V enabled?)");
    else
        asb_log(L"HCS: Available");

    vmms_cert_ensure();

    if (!hcn_init()) {
        asb_log(L"HCN: NOT available");
    } else {
        asb_log(L"HCN: Available");
        /* Tear down any stale networks from a previous run. Must happen
           before any VM is started so we don't delete a live network. */
        hcn_cleanup_stale_networks();
    }

    gpu_enumerate(&g_gpu_list);
    {
        int gi;
        asb_log(L"GPUs: %d found, %d driver shares", g_gpu_list.count, g_gpu_list.shares.count);
        for (gi = 0; gi < g_gpu_list.count; gi++)
            asb_log(L"  [%d] %s (GPU-PV)", gi, g_gpu_list.gpus[gi].name);
    }

    hcs_set_state_callback(asb_hcs_state_changed);

    g_config_load_failed = FALSE;
    load_vm_list();
    scan_templates();

    if (g_vm_count > 0) asb_log(L"Loaded %d VM(s) from config.", g_vm_count);
    if (g_template_count > 0) asb_log(L"Found %d template(s).", g_template_count);

    g_initialized = TRUE;
    return S_OK;
}

ASB_API void asb_cleanup(void)
{
    int i;
    BOOL stopped_running_vm = FALSE;
    if (!g_initialized) return;

    asb_headless_shutdown();
    stop_template_copies();
    for (i = 0; i < g_vm_count; i++) {
        if (VM_AT(i).start_thread) {
            WaitForSingleObject(VM_AT(i).start_thread, INFINITE);
            CloseHandle(VM_AT(i).start_thread);
            VM_AT(i).start_thread = NULL;
        }
        hcs_stop_monitor(&VM_AT(i));
        vm_ssh_proxy_stop(&VM_AT(i));
        vm_agent_stop(&VM_AT(i));
        idd_probe_stop(&VM_AT(i));
        if (VM_AT(i).running) {
            hcs_terminate_vm(&VM_AT(i));
            stopped_running_vm = TRUE;
        }
        hcs_close_vm(&VM_AT(i));
    }
    if (stopped_running_vm) save_vm_list();

    hcs_cleanup();
    hcn_cleanup();
    asb_clipboard_temp_shutdown();
    DeleteCriticalSection(&g_cs);
    g_initialized = FALSE;
}

ASB_API void asb_detach(void)
{
    int i;
    if (!g_initialized) return;

    stop_template_copies();
    /* Cleanly release HCS resources WITHOUT terminating running VMs.
       Used by short-lived consumers that start a VM
       and exit - the VM keeps running after the process is gone.

       Unlike asb_cleanup(), this does NOT call hcs_terminate_vm().
       We unregister callbacks and stop threads, but do NOT close the HCS
       handle - HcsCloseComputeSystem terminates the VM when it's the last
       handle.  Instead, let the OS close it during process teardown after
       the callback is already gone. */
    for (i = 0; i < g_vm_count; i++) {
        if (VM_AT(i).start_thread) {
            WaitForSingleObject(VM_AT(i).start_thread, INFINITE);
            CloseHandle(VM_AT(i).start_thread);
            VM_AT(i).start_thread = NULL;
        }
        hcs_stop_monitor(&VM_AT(i));
        vm_ssh_proxy_stop(&VM_AT(i));
        vm_agent_stop(&VM_AT(i));
        idd_probe_stop(&VM_AT(i));
        hcs_unregister_vm_callback(&VM_AT(i));
        VM_AT(i).handle = NULL;  /* abandon handle - OS will close it */
    }

    asb_clipboard_temp_shutdown();
    g_initialized = FALSE;
}

/* ---- VM Create ---- */

ASB_API void asb_default_disk_directory(wchar_t *out, size_t out_len)
{
    wchar_t base[MAX_PATH];
    DWORD n;
    if (!out || !out_len) return;
    n = GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
    if (!n || n >= MAX_PATH)
        wcscpy_s(base, MAX_PATH, L"C:\\ProgramData");
    _snwprintf_s(out, out_len, _TRUNCATE, L"%s\\AppSandbox", base);
}

/* Each selected location receives an exclusive VM-named child, so cleanup
   never owns the selected parent. */
static const wchar_t *resolve_disk_directory(const wchar_t *name,
    const wchar_t *selected, BOOL is_template, wchar_t *parent, wchar_t *vm_dir)
{
    wchar_t supplied[MAX_PATH], default_dir[MAX_PATH], default_full[MAX_PATH];
    size_t i, len;
    DWORD n, attrs, err;
    BOOL use_default;

    if (!name || !name[0] || wcscmp(name, L".") == 0 || wcscmp(name, L"..") == 0)
        return L"VM name is required.";
    len = wcslen(name);
    if (len >= 256 || name[len - 1] == L'.' || name[len - 1] == L' ')
        return L"VM name cannot be used as a disk folder name.";
    for (i = 0; i < len; i++)
        if (name[i] < 32 || wcschr(L"\\/:*?\"<>|", name[i]))
            return L"VM name cannot be used as a disk folder name.";

    asb_default_disk_directory(default_dir, MAX_PATH);
    if (!selected || !selected[0]) selected = default_dir;
    len = wcslen(selected);
    if (len >= MAX_PATH)
        return L"Disk storage path is too long.";
    wcscpy_s(supplied, MAX_PATH, selected);
    for (i = 0; i < len; i++) {
        if (supplied[i] == L'/') supplied[i] = L'\\';
        if (supplied[i] < 32 || wcschr(L"*?\"<>|", supplied[i]) ||
            (supplied[i] == L':' && i != 1))
            return L"Disk storage location contains invalid path characters.";
    }
    if (!((len >= 3 && ((supplied[0] >= L'A' && supplied[0] <= L'Z') ||
                        (supplied[0] >= L'a' && supplied[0] <= L'z')) &&
                        supplied[1] == L':' && supplied[2] == L'\\') ||
          (len >= 5 && supplied[0] == L'\\' && supplied[1] == L'\\')))
        return L"Disk storage location must be an absolute path.";

    n = GetFullPathNameW(supplied, MAX_PATH, parent, NULL);
    if (!n || n >= MAX_PATH)
        return L"Disk storage path is too long or invalid.";
    while (n > 3 && parent[n - 1] == L'\\') parent[--n] = 0;
    n = GetFullPathNameW(default_dir, MAX_PATH, default_full, NULL);
    if (!n || n >= MAX_PATH) return L"Default disk storage location is invalid.";
    while (n > 3 && default_full[n - 1] == L'\\') default_full[--n] = 0;
    use_default = (_wcsicmp(parent, default_full) == 0);
    if (use_default && is_template) {
        if (wcslen(parent) + 10 >= MAX_PATH) return L"Disk storage path is too long.";
        wcscat_s(parent, MAX_PATH, L"\\templates");
    }

    /* Leave room for both GUID snapshot names and the installer staging tree. */
    if (wcslen(parent) + 1 + wcslen(name) + 96 >= MAX_PATH)
        return L"Disk storage path is too long for VM files and snapshots.";
    attrs = GetFileAttributesW(parent);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        err = GetLastError();
        if (!use_default || (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND))
            return L"Disk storage location must be an existing accessible folder.";
    } else if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return L"Disk storage location must be a folder.";
    }
    swprintf_s(vm_dir, MAX_PATH, L"%s%s%s", parent,
        parent[wcslen(parent) - 1] == L'\\' ? L"" : L"\\", name);
    attrs = GetFileAttributesW(vm_dir);
    if (attrs != INVALID_FILE_ATTRIBUTES)
        return L"A file or folder with this VM name already exists in the disk storage location.";
    err = GetLastError();
    if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
        return L"The VM disk folder cannot be accessed.";
    return NULL;
}

ASB_API const wchar_t *asb_validate_disk_directory(const wchar_t *name,
    const wchar_t *disk_directory, BOOL is_template)
{
    wchar_t parent[MAX_PATH], vm_dir[MAX_PATH];
    return resolve_disk_directory(name, disk_directory, is_template, parent, vm_dir);
}

static const wchar_t *validate_template_capacity(int index,DWORD hdd_gb)
{
    ULONGLONG parent_bytes;
    HRESULT hr;
    if (index>=0 && index<g_template_count) {
        hr = vhdx_get_virtual_size(g_templates[index].vhdx_path, &parent_bytes);
        if (FAILED(hr)) {
            asb_log(L"Cannot read template VHDX capacity (0x%08X): %s",
                    hr, g_templates[index].vhdx_path);
            return L"Cannot read the selected template's virtual disk size.";
        }
        if (hdd_gb && (ULONGLONG)hdd_gb * 1024ULL * 1024ULL * 1024ULL < parent_bytes) {
            static __declspec(thread) wchar_t error[128];
            ULONGLONG required_gb=(parent_bytes+((1ULL<<30)-1))>>30;
            swprintf_s(error,ARRAYSIZE(error),L"This template requires a disk size of at least %llu GB.",required_gb);
            return error;
        }
        return NULL;
    }
    return L"The selected template was not found.";
}

ASB_API const wchar_t *asb_validate_template_disk_size(const wchar_t *template_name,DWORD hdd_gb)
{
    if (!template_name || !template_name[0]) return NULL;
    return validate_template_capacity(asb_template_index_by_id(asb_template_id_by_name(template_name)),hdd_gb);
}

/* ECMAScript String.trim whitespace, matching the creation form. */
static BOOL username_is_space(wchar_t ch)
{
    return (ch >= 0x0009 && ch <= 0x000D) || ch == 0x0020 ||
           ch == 0x00A0 || ch == 0x1680 || (ch >= 0x2000 && ch <= 0x200A) ||
           ch == 0x2028 || ch == 0x2029 || ch == 0x202F || ch == 0x205F ||
           ch == 0x3000 || ch == 0xFEFF;
}

static const wchar_t *trimmed_username(const wchar_t *username, size_t *length)
{
    if (!username) username = L"";
    while (username_is_space(*username)) username++;
    *length = wcslen(username);
    while (*length && username_is_space(username[*length - 1])) (*length)--;
    return username;
}

ASB_API const wchar_t *asb_validate_username(const wchar_t *os_type,
    const wchar_t *username, const wchar_t *vm_name, BOOL is_template)
{
    size_t length, i;
    BOOL is_linux = os_type && _wcsicmp(os_type, L"Linux") == 0;
    BOOL only_dots_spaces = TRUE;

    username = trimmed_username(username, &length);
    if (!length) return L"Username is required.";
    for (i = 0; i < length; i++) {
        unsigned ch = username[i];
        if (ch >= 0xD800 && ch <= 0xDBFF) {
            if (++i >= length || username[i] < 0xDC00 || username[i] > 0xDFFF)
                return L"Username contains invalid Unicode.";
        } else if (ch >= 0xDC00 && ch <= 0xDFFF) {
            return L"Username contains invalid Unicode.";
        }
    }
    if (is_linux) {
        /* Canonical Subiquity 26.04 reserved-usernames. */
        static const wchar_t *reserved[] = {
            L"root", L"daemon", L"bin", L"sys", L"sync", L"games", L"man", L"lp",
            L"mail", L"news", L"uucp", L"proxy", L"www-data", L"backup", L"list",
            L"irc", L"gnats", L"nobody", L"adm", L"tty", L"disk", L"kmem", L"dialout",
            L"fax", L"voice", L"cdrom", L"floppy", L"tape", L"sudo", L"audio", L"dip",
            L"operator", L"src", L"shadow", L"utmp", L"video", L"sasl", L"plugdev",
            L"staff", L"users", L"nogroup", L"netplan", L"ftn", L"mysql", L"tac-plus",
            L"alias", L"qmail", L"qmaild", L"qmails", L"qmailr", L"qmailq", L"qmaill",
            L"qmailp", L"asterisk", L"vpopmail", L"vchkpw", L"slurm", L"hacluster",
            L"haclient", L"grsec-tpe", L"grsec-sock-all", L"grsec-sock-clt",
            L"grsec-sock-srv", L"grsec-proc", L"ceph", L"opensrf", L"libvirt-qemu",
            L"admin", L"Debian-exim", L"bind", L"crontab", L"cupsys", L"dcc", L"dhcp",
            L"dictd", L"dnsmasq", L"dovecot", L"fetchmail", L"firebird", L"ftp", L"fuse",
            L"gdm", L"haldaemon", L"hplilp", L"identd", L"input", L"jwhois", L"klog",
            L"kvm", L"lpadmin", L"maas", L"messagebus", L"mythtv", L"netdev", L"powerdev",
            L"radvd", L"render", L"saned", L"sbuild", L"scanner", L"sgx", L"slocate",
            L"ssh", L"sshd", L"ssl-cert", L"sslwrap", L"statd", L"syslog", L"telnetd", L"tftpd"
        };
        if (length > 32) return L"Username cannot exceed 32 characters (Linux limit).";
        for (i = 0; i < length; i++) {
            wchar_t ch = username[i];
            if (!((ch >= L'a' && ch <= L'z') || ch == L'_' ||
                  (i && ((ch >= L'0' && ch <= L'9') || ch == L'-'))))
                return L"Linux username: lowercase letters, digits, _ and - only; start with a letter or _.";
        }
        for (i = 0; i < ARRAYSIZE(reserved); i++)
            if (wcslen(reserved[i]) == length && wcsncmp(username, reserved[i], length) == 0)
                return L"Username is a reserved name.";
        return NULL;
    }
    if (length > 20) return L"Username cannot exceed 20 characters.";
    for (i = 0; i < length; i++) {
        wchar_t ch = username[i];
        if (ch < 32 || ch == 0xFFFE || ch == 0xFFFF || wcschr(L"\"\\/[]:;|=,+*?<>%@", ch))
            return L"Username contains invalid characters.";
        if (ch != L'.' && !username_is_space(ch)) only_dots_spaces = FALSE;
    }
    if (only_dots_spaces) return L"Username cannot be only dots or spaces.";
    if (username[length - 1] == L'.') return L"Username cannot end with a period.";
    {
        static const wchar_t *reserved[] = {
            L"NONE", L"CON", L"PRN", L"AUX", L"NUL",
            L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7", L"COM8", L"COM9",
            L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9"
        };
        for (i = 0; i < ARRAYSIZE(reserved); i++)
            if (wcslen(reserved[i]) == length && _wcsnicmp(username, reserved[i], length) == 0)
                return L"Username is a reserved name.";
    }
    if (!is_template && vm_name && wcslen(vm_name) == length &&
        _wcsnicmp(username, vm_name, length) == 0)
        return L"Username cannot match the VM name (Windows computer name).";
    return NULL;
}

ASB_API const wchar_t *asb_validate_password(const wchar_t *os_type,
    const wchar_t *password)
{
    size_t units = 0, code_points = 0, utf8_bytes = 0;
    BOOL is_linux = os_type && _wcsicmp(os_type, L"Linux") == 0;

    if (!password || !password[0]) return L"Password is required.";
    while (password[units]) {
        unsigned ch = password[units++];
        if (ch >= 0xD800 && ch <= 0xDBFF) {
            unsigned low = password[units];
            if (low < 0xDC00 || low > 0xDFFF)
                return L"Password contains invalid Unicode.";
            units++;
            utf8_bytes += 4;
        } else if (ch >= 0xDC00 && ch <= 0xDFFF) {
            return L"Password contains invalid Unicode.";
        } else {
            utf8_bytes += ch < 0x80 ? 1 : ch < 0x800 ? 2 : 3;
        }
        code_points++;
    }
    if (is_linux) {
        if (code_points < 6)
            return L"Password must be at least 6 characters (Ubuntu minimum).";
        if (utf8_bytes > 255)
            return L"Password is too long (max 255 bytes).";
    } else if (units > 127) {
        return L"Password is too long (max 127 characters for Windows).";
    }
    return NULL;
}

static HRESULT validate_network_selection(const wchar_t *adapter)
{
    if (!adapter) return S_OK;
    if (wcslen(adapter) >= ARRAYSIZE(VM_AT(0).net_adapter) || wcspbrk(adapter, L"\r\n"))
        return E_INVALIDARG;
    return S_OK;
}

ASB_API HRESULT asb_vm_create(const AsbVmConfig *config)
{
    return asb_vm_create_with_id(config, NULL);
}

ASB_API HRESULT asb_vm_create_with_id(const AsbVmConfig *config, AsbVmId *created_id)
{
    return asb_vm_create_with_gpu_memory(config, 0, created_id);
}

ASB_API HRESULT asb_vm_create_with_gpu_memory(const AsbVmConfig *config, int gpu_memory_mb, AsbVmId *created_id)
{
    if (created_id) *created_id = 0;
    if (g_config_load_failed) return E_FAIL;
    VmConfig cfg;
    VmInstance *inst;
    wchar_t vhdx_dir[MAX_PATH];
    wchar_t endpoint_guid_str[64] = { 0 };
    wchar_t ssh_pubkey[512] = { 0 };
    HRESULT hr;
    int existing_idx;
    BOOL is_template_create;
    int template_idx = -1;
    BOOL from_template = FALSE;
    const wchar_t *effective_os;

    if (!config || !config->name || config->name[0] == L'\0') {
        asb_log(L"Error: VM name is required.");
        return E_INVALIDARG;
    }

    AsbVmConfig selected=*config;
    const AsbApiGuestOs *guest=asb_api_guest_os(selected.os_type);
    if (!guest) return E_INVALIDARG;
    if (!wcscmp(guest->backend,L"macOS")) return E_NOTIMPL;
    selected.os_type=guest->backend;
    config=&selected;
    if (!selected.template_id && selected.template_name && selected.template_name[0]) {
        selected.template_id=asb_template_id_by_name(selected.template_name);
        if (!selected.template_id) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        selected.template_name=NULL;
    }
    if (selected.template_id) {
        if (selected.template_name && selected.template_name[0]) return E_INVALIDARG;
        int index=asb_template_index_by_id(selected.template_id);
        if (index<0) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        selected.template_name=g_templates[index].name;
    }

    hr = validate_network_selection(config->net_adapter);
    if (FAILED(hr)) {
        asb_log(L"Could not select the network adapter or switch (0x%08X).", hr);
        asb_alert(L"Could not select the network adapter or switch.");
        return hr;
    }

    effective_os = config->os_type;
    if (config->template_name && config->template_name[0] != L'\0') {
        int i;
        for (i = 0; i < g_template_count; i++) {
            if (g_templates[i].unique_id==config->template_id) {
                template_idx = i;
                from_template = TRUE;
                effective_os = g_templates[i].os_type;
                break;
            }
        }
        if (!from_template) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        if (config->is_template || !config->os_type || _wcsicmp(config->os_type,effective_os)) return E_INVALIDARG;
    }
    {
        const wchar_t *error = asb_validate_username(effective_os, config->username,
                                                    config->name, config->is_template);
        if (!error) error = asb_validate_password(effective_os, config->password);
        if (!error) error = asb_validate_gpu_config(config->gpu_mode, config->gpu_id, gpu_memory_mb,
                                                    effective_os, config->is_template, config->ram_mb);
        if (error) {
            asb_log(L"Error: %s", error);
            asb_alert(error);
            return E_INVALIDARG;
        }
    }

    ZeroMemory(&cfg, sizeof(cfg));

    /* Copy config strings into local VmConfig */
    wcscpy_s(cfg.name, 256, config->name);
    if (effective_os) wcscpy_s(cfg.os_type, 32, effective_os);
    if (config->image_path) wcscpy_s(cfg.image_path, MAX_PATH, config->image_path);
    {
        size_t user_length;
        const wchar_t *user = trimmed_username(config->username, &user_length);
        wcsncpy_s(cfg.admin_user, ARRAYSIZE(cfg.admin_user), user, user_length);
    }
    wcscpy_s(cfg.admin_pass, ARRAYSIZE(cfg.admin_pass), config->password);
    cfg.ram_mb = config->ram_mb;
    cfg.hdd_gb = config->hdd_gb;
    cfg.cpu_cores = config->cpu_cores;
    cfg.gpu_mode = config->gpu_mode;
    cfg.gpu_memory_mb = configured_gpu_memory(config->gpu_id, effective_os, config->is_template, gpu_memory_mb);
    if (config->gpu_id && config->gpu_id[0])
        wcscpy_s(cfg.gpu_id, ARRAYSIZE(cfg.gpu_id), find_gpu(config->gpu_id)->interface_path);
    cfg.network_mode = config->network_mode;
    cfg.test_mode = config->test_mode;
    cfg.ssh_enabled = config->ssh_enabled;
    /* Key deploy needs SSH; prepare the AppSandbox keypair now so the build path
       stores the public key on the instance (the agent deploys it at runtime). */
    cfg.ssh_deploy_key = config->ssh_deploy_key && config->ssh_enabled;
    if (cfg.ssh_deploy_key && !ensure_appsandbox_ssh_key(ssh_pubkey, 512)) {
        asb_log(L"ssh key: could not prepare AppSandbox key; creating without key deploy.");
        cfg.ssh_deploy_key = FALSE;
    }
    is_template_create = config->is_template;
    cfg.is_template = is_template_create;

    /* Defaults */
    DWORD minimum_hdd=_wcsicmp(cfg.os_type,L"Linux")==0?ASB_API_MIN_LINUX_HDD_GB:ASB_API_MIN_HDD_GB;
    if (cfg.hdd_gb == 0) cfg.hdd_gb = from_template?asb_template_hdd_gb(template_idx):minimum_hdd;
    if (!cfg.hdd_gb) return E_FAIL;
    if (!config->hdd_gb && cfg.hdd_gb<minimum_hdd) cfg.hdd_gb=minimum_hdd;
    if (cfg.ram_mb == 0) {
        MEMORYSTATUSEX memory={0};memory.dwLength=sizeof(memory);
        if (!GlobalMemoryStatusEx(&memory)) return HRESULT_FROM_WIN32(GetLastError());
        cfg.ram_mb=asb_api_default_ram_mb(memory.ullTotalPhys/(1024ULL*1024ULL));
    }
    const char *resource_error=asb_api_validate_ram_mb((int)cfg.ram_mb);
    if (!resource_error) resource_error=asb_api_validate_hdd_gb((int)cfg.hdd_gb,_wcsicmp(cfg.os_type,L"Linux")==0);
    if (resource_error) {
        wchar_t message[128];
        swprintf_s(message,ARRAYSIZE(message),L"%S",resource_error);
        asb_log(L"Error: %S",resource_error);
        asb_alert(message);
        return E_INVALIDARG;
    }
    if (cfg.cpu_cores == 0) cfg.cpu_cores = ASB_API_DEFAULT_CPU_CORES;

    /* Linux defaults: respect the UI's gpu_mode (GPU-PV works via
       DKMS-built dxgkrnl + asb_drm). Force test_mode=TRUE so the
       unsigned out-of-tree .ko's load — Secure Boot would otherwise
       reject them, and we don't ship a MOK enrollment flow. */
    if (_wcsicmp(cfg.os_type, L"Linux") == 0) {
        cfg.test_mode = TRUE;
    }

    if (is_template_create && from_template) {
        asb_log(L"Error: Cannot create a template from another template.");
        return E_INVALIDARG;
    }

    {
        const wchar_t *error = from_template ? validate_template_capacity(template_idx,cfg.hdd_gb) : NULL;
        if (error) {
            asb_log(L"Error: %s", error);
            asb_alert(error);
            return E_INVALIDARG;
        }
    }

    /* Linux v1: require an ISO. Templates aren't supported for Linux yet. */
    if (_wcsicmp(cfg.os_type, L"Linux") == 0) {
        if (is_template_create) {
            asb_log(L"Error: Linux templates are not supported.");
            return E_INVALIDARG;
        }
        if (from_template) {
            asb_log(L"Error: Linux cannot be created from a template.");
            return E_INVALIDARG;
        }
        if (cfg.image_path[0] == L'\0') {
            asb_log(L"Error: Linux requires an ISO path.");
            return E_INVALIDARG;
        }
    }

    if (cfg.image_path[0] != L'\0')
        wcscpy_s(g_last_iso_path, MAX_PATH, cfg.image_path);

    /* Check duplicate name */
    existing_idx = -1;
    {
        int i;
        for (i = 0; i < g_vm_count; i++) {
            if (_wcsicmp(VM_AT(i).name, cfg.name) == 0) { existing_idx = i; break; }
        }
    }
    if (existing_idx >= 0) {
        asb_log(L"Error: A VM named \"%s\" already exists.", cfg.name);
        return E_INVALIDARG;
    }

    /* Check duplicate template name */
    {
        int i;
        for (i = 0; i < g_template_count; i++) {
            if (_wcsicmp(g_templates[i].name, cfg.name) == 0) {
                asb_log(L"Error: A template named \"%s\" already exists.", cfg.name);
                return E_INVALIDARG;
            }
        }
    }

    if (g_vm_count >= ASB_MAX_VMS) {
        asb_log(L"Maximum VM count reached (%d)", ASB_MAX_VMS);
        return E_OUTOFMEMORY;
    }
    if (is_template_create) {
        int pending = 0, i;
        for (i = 0; i < g_vm_count; i++)
            if (VM_AT(i).is_template) pending++;
        if (g_template_count + pending >= ASB_MAX_TEMPLATES) {
            asb_log(L"Maximum template count reached (%d)", ASB_MAX_TEMPLATES);
            return E_OUTOFMEMORY;
        }
    }

    inst = &VM_AT(g_vm_count);
    ZeroMemory(inst, sizeof(VmInstance));
    do { inst->unique_id = asb_vm_id_new(); }
    while (inst->unique_id && asb_find_vm_by_id(inst->unique_id));
    if (!inst->unique_id) return E_FAIL;
    if (created_id) *created_id = inst->unique_id;

    /* Net adapter */
    if (config->net_adapter && config->net_adapter[0] != L'\0' &&
        wcscmp(config->net_adapter, L"(Auto)") != 0)
        wcscpy_s(inst->net_adapter, 256, config->net_adapter);

    /* Template flag */
    if (is_template_create) {
        cfg.gpu_mode = GPU_NONE;
        cfg.gpu_id[0] = L'\0';
        cfg.network_mode = NET_NONE;
    }

    if (cfg.network_mode != NET_NONE) {
        hr = ensure_vm_mac_address(inst);
        if (FAILED(hr)) return hr;
        wcscpy_s(cfg.mac_address, ARRAYSIZE(cfg.mac_address), inst->mac_address);
    }

    prepare_gpu_driver_shares(&cfg, FALSE);
    if (cfg.gpu_mode == GPU_DEFAULT && !_wcsicmp(cfg.gpu_id, ASB_VULKAN_GPU_ID) &&
        !_wcsicmp(cfg.os_type, L"Windows") && !cfg.gpu_shares.count) {
        asb_alert(L"The Windows Vulkan driver package is missing or incomplete.");
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }

    {
        wchar_t parent[MAX_PATH], default_dir[MAX_PATH];
        const wchar_t *error = resolve_disk_directory(cfg.name, config->disk_directory,
            is_template_create, parent, vhdx_dir);
        if (error) {
            asb_log(L"Error: %s", error);
            asb_alert(error);
            return E_INVALIDARG;
        }
        asb_default_disk_directory(default_dir, MAX_PATH);
        CreateDirectoryW(default_dir, NULL);
        if (GetFileAttributesW(parent) == INVALID_FILE_ATTRIBUTES &&
            !CreateDirectoryW(parent, NULL)) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            asb_log(L"Error: Cannot create disk storage folder %s (0x%08X).", parent, hr);
            asb_alert(L"Cannot create the disk storage folder.");
            return hr;
        }
        if (!CreateDirectoryW(vhdx_dir, NULL)) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            asb_log(L"Error: Cannot create VM disk folder %s (0x%08X).", vhdx_dir, hr);
            asb_alert(L"Cannot create the VM disk folder. Check the location and permissions.");
            return hr;
        }
    }
    swprintf_s(cfg.vhdx_path, MAX_PATH, L"%s\\disk.vhdx", vhdx_dir);

    /* ---- VHDX-first path (Windows, from ISO) ---- */
    {
        BOOL use_vhdx_first = (!from_template &&
                                _wcsicmp(cfg.os_type, L"Windows") == 0 &&
                                cfg.image_path[0] != L'\0' &&
                                (is_template_create || cfg.admin_pass[0] != L'\0'));

        if (use_vhdx_first || from_template) {
            VhdxCreateArgs *args = NULL;
            HANDLE thread;

            wcscpy_s(inst->name, 256, cfg.name);
            wcscpy_s(inst->os_type, 32, cfg.os_type);
            wcscpy_s(inst->vhdx_path, MAX_PATH, cfg.vhdx_path);
            wcscpy_s(inst->image_path, MAX_PATH, cfg.image_path);
            inst->ram_mb = cfg.ram_mb;
            inst->hdd_gb = cfg.hdd_gb;
            inst->cpu_cores = cfg.cpu_cores;
            inst->gpu_mode = cfg.gpu_mode;
            inst->gpu_memory_mb = cfg.gpu_memory_mb;
            wcscpy_s(inst->gpu_id, ARRAYSIZE(inst->gpu_id), cfg.gpu_id);
            update_vm_gpu_name(inst);
            inst->network_mode = cfg.network_mode;
            inst->is_template = is_template_create;
            inst->test_mode = cfg.test_mode;
            wcscpy_s(inst->admin_user, 128, cfg.admin_user);
            inst->ssh_enabled = cfg.ssh_enabled;
            inst->ssh_deploy_key = cfg.ssh_deploy_key;
            if (cfg.ssh_deploy_key) wcscpy_s(inst->ssh_pubkey, 512, ssh_pubkey);
            inst->building_vhdx = TRUE;
            inst->vhdx_progress = 0;
            memcpy(&inst->gpu_shares, &cfg.gpu_shares, sizeof(GpuDriverShareList));

            { wchar_t sd[MAX_PATH]; swprintf_s(sd, MAX_PATH, L"%s\\snapshots", vhdx_dir);
              snapshot_init(&SNAP_AT(g_vm_count), sd); }
            g_vm_count++;

            if (!is_template_create)
                vm_save_state_json(inst);

            save_vm_list();

            args = (VhdxCreateArgs *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(VhdxCreateArgs));
            if (!args) {
                asb_log(L"Error: Out of memory for VHDX create args.");
                hr = E_OUTOFMEMORY;
                goto build_failed;
            }
            memcpy(&args->config, &cfg, sizeof(VmConfig));
            SecureZeroMemory(cfg.admin_pass, sizeof(cfg.admin_pass));
            args->vm_unique_id = inst->unique_id;
            wcscpy_s(args->vhdx_dir, MAX_PATH, vhdx_dir);

            get_host_keyboard_settings(args->input_locale, ARRAYSIZE(args->input_locale), NULL, NULL);

            if (from_template) {
                int i;
                for (i = 0; i < ASB_MAX_VMS; i++) {
                    TemplateCopy *copy = &g_template_copies[i];
                    if (copy->thread && WaitForSingleObject(copy->thread, 0) == WAIT_OBJECT_0)
                        release_template_copy(copy);
                    if (!copy->thread) {
                        args->template_copy = copy;
                        break;
                    }
                }
                hr = HRESULT_FROM_WIN32(ERROR_BUSY);
                if (args->template_copy) {
                    args->template_copy->cancel_event = CreateEventW(NULL, TRUE, FALSE, NULL);
                    hr = args->template_copy->cancel_event ? S_OK : HRESULT_FROM_WIN32(GetLastError());
                }
                if (FAILED(hr)) goto build_failed;
                wcscpy_s(args->template_copy->source, MAX_PATH, g_templates[template_idx].vhdx_path);
                wcscpy_s(args->language, ARRAYSIZE(args->language), L"en-US");
                vm_load_language_json(args->template_copy->source, args->language, ARRAYSIZE(args->language));
                inst->image_path[0] = L'\0';
                args->config.image_path[0] = L'\0';
            }
            asb_log(L"Building VHDX for \"%s\" (this may take several minutes)...", cfg.name);
            thread = CreateThread(NULL, 0, vhdx_create_thread, args, CREATE_SUSPENDED, NULL);
            if (!thread) {
                hr = HRESULT_FROM_WIN32(GetLastError());
                goto build_failed;
            }
            if (args->template_copy) args->template_copy->thread = thread;
            notify_state(vm_handle(inst), FALSE, g_state_ud);
            ResumeThread(thread);
            if (!from_template) CloseHandle(thread);
            return S_OK;

build_failed:
            SecureZeroMemory(cfg.admin_pass, sizeof(cfg.admin_pass));
            if (args) {
                if (args->template_copy) release_template_copy(args->template_copy);
                SecureZeroMemory(args->config.admin_pass, sizeof(args->config.admin_pass));
                HeapFree(GetProcessHeap(), 0, args);
            }
            EnterCriticalSection(&g_cs);
            remove_vm_record(vm_index_of(vm_handle(inst)));
            LeaveCriticalSection(&g_cs);
            if (created_id) *created_id = 0;
            remove_dir_recursive(vhdx_dir);
            save_vm_list();
            return hr;
        }
    }

    /* ---- Linux creation path (parallel to use_vhdx_first) ----
     *
     * Linux VMs build a bootable VHDX directly from the user-picked Ubuntu
     * Desktop ISO. The build (squashfs -> ext4 + host-side prefetches) is
     * slow, so the whole flow runs on a worker thread (linux_create_thread);
     * the UI thread returns immediately. */
    {
        /* image_path is the Ubuntu Desktop installer ISO the user picked;
           the VHDX is built from it on the host. admin_pass flows through
           to the guest's firstboot as a $6$ hash (see linux_create_thread). */
        BOOL use_linux_cloud = (!from_template && !is_template_create &&
                                _wcsicmp(cfg.os_type, L"Linux") == 0 &&
                                cfg.image_path[0] != L'\0');

        if (use_linux_cloud) {
            LinuxCreateArgs *args;

            wcscpy_s(inst->name, 256, cfg.name);
            wcscpy_s(inst->os_type, 32, cfg.os_type);
            wcscpy_s(inst->vhdx_path, MAX_PATH, cfg.vhdx_path);
            /* image_path isn't used by Linux but copy it through anyway so
               vms.cfg round-trips cleanly (UI sends it as the version tag). */
            wcscpy_s(inst->image_path, MAX_PATH, cfg.image_path);
            inst->ram_mb = cfg.ram_mb;
            inst->hdd_gb = cfg.hdd_gb;
            inst->cpu_cores = cfg.cpu_cores;
            inst->gpu_mode = cfg.gpu_mode;
            wcscpy_s(inst->gpu_id, ARRAYSIZE(inst->gpu_id), cfg.gpu_id);
            update_vm_gpu_name(inst);
            inst->network_mode = cfg.network_mode;
            inst->is_template = FALSE;
            inst->test_mode = cfg.test_mode;
            wcscpy_s(inst->admin_user, 128, cfg.admin_user);
            inst->ssh_enabled = cfg.ssh_enabled;
            inst->ssh_deploy_key = cfg.ssh_deploy_key;
            if (cfg.ssh_deploy_key) wcscpy_s(inst->ssh_pubkey, 512, ssh_pubkey);
            inst->building_vhdx = TRUE;
            inst->vhdx_progress = 0;
            memcpy(&inst->gpu_shares, &cfg.gpu_shares, sizeof(GpuDriverShareList));

            { wchar_t sd[MAX_PATH]; swprintf_s(sd, MAX_PATH, L"%s\\snapshots", vhdx_dir);
              snapshot_init(&SNAP_AT(g_vm_count), sd); }
            g_vm_count++;

            vm_save_state_json(inst);
            save_vm_list();

            args = (LinuxCreateArgs *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(LinuxCreateArgs));
            if (!args) {
                asb_log(L"Error: Out of memory for Linux create args.");
                g_vm_count--;
                return E_OUTOFMEMORY;
            }
            memcpy(&args->config, &cfg, sizeof(VmConfig));
            args->vm_unique_id = inst->unique_id;
            wcscpy_s(args->vhdx_dir, MAX_PATH, vhdx_dir);

            detect_host_locale_settings(args->host_locale, sizeof(args->host_locale),
                                        args->host_xkb, sizeof(args->host_xkb),
                                        args->host_variant, sizeof(args->host_variant),
                                        args->host_input_method, sizeof(args->host_input_method),
                                        args->host_tz, sizeof(args->host_tz));

            asb_log(L"Building Linux VM \"%s\" (direct ISO->VHDX, ~3 minutes)...", cfg.name);
            CloseHandle(CreateThread(NULL, 0, linux_create_thread, args, 0, NULL));

            SecureZeroMemory(cfg.admin_pass, sizeof(cfg.admin_pass));

            notify_state(vm_handle(inst), FALSE, g_state_ud);
            return S_OK;
        }
    }

    /* Populate name early so log lines (e.g. NAT IP allocation) identify the VM. */
    wcscpy_s(inst->name, 256, cfg.name);

    asb_log(L"Creating VHDX: %s (%lu GB)...", cfg.vhdx_path, cfg.hdd_gb);
    hr = vhdx_create(cfg.vhdx_path, (ULONGLONG)cfg.hdd_gb);
    if (FAILED(hr)) {
        asb_log(L"Error: Failed to create VHDX (0x%08X)", hr);
        remove_dir_recursive(vhdx_dir);
        return hr;
    }
    asb_log(L"VHDX created successfully.");

    /* Resources ISO */
    {
        wchar_t res_iso[MAX_PATH], exe_dir[MAX_PATH], res_dir_buf[MAX_PATH];
        wchar_t *sl;
        swprintf_s(res_iso, MAX_PATH, L"%s\\resources.iso", vhdx_dir);
        GetModuleFileNameW(g_dll_module, exe_dir, MAX_PATH);
        sl = wcsrchr(exe_dir, L'\\'); if (sl) *sl = L'\0';
        swprintf_s(res_dir_buf, MAX_PATH, L"%s\\resources", exe_dir);
        if (GetFileAttributesW(res_dir_buf) == INVALID_FILE_ATTRIBUTES)
            wcscpy_s(res_dir_buf, MAX_PATH, exe_dir);

        if (is_template_create) {
            if (_wcsicmp(cfg.os_type, L"Windows") == 0 && cfg.image_path[0] != L'\0') {
                hr = iso_create_resources(res_iso, cfg.name, cfg.admin_user, cfg.admin_pass,
                                           res_dir_buf, TRUE, cfg.test_mode, cfg.ssh_enabled,
                                           cfg.network_mode == NET_NAT, L"en-US");
                if (SUCCEEDED(hr)) wcscpy_s(cfg.resources_iso_path, MAX_PATH, res_iso);
                else asb_log(L"Warning: Failed to create template resources ISO (0x%08X).", hr);
            }
        } else {
            if (_wcsicmp(cfg.os_type, L"Windows") == 0 && cfg.image_path[0] != L'\0' &&
                cfg.admin_pass[0] != L'\0') {
                hr = iso_create_resources(res_iso, cfg.name, cfg.admin_user, cfg.admin_pass,
                                           res_dir_buf, FALSE, cfg.test_mode, cfg.ssh_enabled,
                                           cfg.network_mode == NET_NAT, L"en-US");
                if (SUCCEEDED(hr)) wcscpy_s(cfg.resources_iso_path, MAX_PATH, res_iso);
                else asb_log(L"Warning: Failed to create resources ISO (0x%08X).", hr);
            }
            /* Linux: handled entirely in linux_create_thread via the
               use_linux_cloud branch above. No synchronous Linux path
               here. */
        }
    }
    SecureZeroMemory(cfg.admin_pass, sizeof(cfg.admin_pass));

    inst->network_cleaned = FALSE;

    if (cfg.network_mode != NET_NAT) inst->nat_ip[0] = '\0';
    hr = connect_vm_network(inst, &cfg, &inst->network_id, &inst->endpoint_id,
                            endpoint_guid_str, TRUE);
    if (FAILED(hr)) {
        asb_log(L"Could not connect VM networking (0x%08X).", hr);
        asb_alert(L"Could not connect VM networking.");
        remove_dir_recursive(vhdx_dir);
        return hr;
    }

    /* Create HCS VM */
    asb_log(L"Creating %sVM \"%s\"...", is_template_create ? L"template " : L"", cfg.name);
    if (_wcsicmp(cfg.os_type, L"Windows") == 0) prepare_gpu_driver_shares(&cfg, TRUE);
    hr = (endpoint_guid_str[0] != L'\0')
        ? hcs_create_vm_with_endpoint(&cfg, endpoint_guid_str, inst)
        : hcs_create_vm(&cfg, inst);
    if (FAILED(hr)) {
        asb_log(L"Error: Failed to create compute system (0x%08X)", hr);
        asb_alert(L"Failed to start VM, check its configuration.");
        /* HCS rejected the VM after we already created the HCN endpoint.
           Free the endpoint so its IP reservation doesn't leak. */
        if (endpoint_guid_str[0] != L'\0') {
            hcn_delete_endpoint(&inst->endpoint_id);
            endpoint_guid_str[0] = L'\0';
        }
        remove_dir_recursive(vhdx_dir);
        return hr;
    }

    update_vm_gpu_name(inst);
    wcscpy_s(inst->resources_iso_path, MAX_PATH, cfg.resources_iso_path);
    /* hcs_create_vm copies ssh_enabled onto the instance but not the deploy
       fields, so the from-template path sets them here (the ISO and Linux
       paths set them inline on their own instance copies). */
    inst->ssh_deploy_key = cfg.ssh_deploy_key;
    if (cfg.ssh_deploy_key) wcscpy_s(inst->ssh_pubkey, 512, ssh_pubkey);

    { wchar_t sd[MAX_PATH]; swprintf_s(sd, MAX_PATH, L"%s\\snapshots", vhdx_dir);
      snapshot_init(&SNAP_AT(g_vm_count), sd); }
    g_vm_count++;

    if (!is_template_create)
        vm_save_state_json(inst);

    /* Auto-start */
    asb_log(L"Starting VM \"%s\"...", cfg.name);
    hr = hcs_start_vm(inst);
    if (SUCCEEDED(hr)) {
        hcs_start_monitor(inst);
        vm_agent_start(inst);
        idd_probe_start(inst);
        asb_log(L"VM \"%s\" %s.", cfg.name, is_template_create ? L"started (template)" : L"created and started");
    } else {
        asb_log(L"VM \"%s\" created but failed to start (0x%08X).", cfg.name, hr);
        if (hr == (HRESULT)0x800705AF)
            asb_alert(L"The host doesn't have enough resources to start this VM.");
        else
            asb_alert(L"Failed to start VM, check its configuration.");
    }

    save_vm_list();

    notify_state(vm_handle(inst), inst->running, g_state_ud);
    return S_OK;
}

/* ---- VM Start ---- */

ASB_API HRESULT asb_vm_start(AsbVm vm, int snap_idx, int branch_idx,
                              const wchar_t *branch_name)
{
    VmInstance *inst;
    int idx;

    idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    inst = &VM_AT(idx);
    if (inst->starting || inst->building_vhdx) return E_ACCESSDENIED;
    SnapshotTree *tree = &SNAP_AT(idx);

    if (inst->running) { asb_log(L"VM \"%s\" is already running.", inst->name); return S_FALSE; }
    if (inst->shutdown_requested || inst->hdv_gpu) return E_ACCESSDENIED;
    inst->display_suppressed = FALSE;
    if (resolve_vm_gpu_selection(inst)) save_vm_list();
    if (!_wcsicmp(inst->gpu_id, ASB_VULKAN_GPU_ID)) {
        const wchar_t *error = asb_validate_gpu_config(inst->gpu_mode, inst->gpu_id, inst->gpu_memory_mb,
                                                       inst->os_type, inst->is_template, inst->ram_mb);
        if (error) {
            asb_log(L"Error: %s", error);
            asb_alert(error);
            return E_INVALIDARG;
        }
    }
    if (inst->network_mode != NET_NONE) {
        HRESULT hr = ensure_vm_mac_address(inst);
        if (FAILED(hr)) return hr;
        if (hr == S_OK) save_vm_list();
    }

    /* Switch to snapshot/base branch before booting */
    if (snap_idx >= 0 || snap_idx == -2) {
        HRESULT hr;
        if (branch_idx >= 0) {
            hr = snapshot_select_branch(tree, inst, snap_idx, branch_idx);
        } else {
            hr = snapshot_new_branch(tree, inst, snap_idx);
            if (SUCCEEDED(hr) && branch_name && branch_name[0] != L'\0') {
                int new_bi;
                if (snap_idx == -2)
                    new_bi = tree->base_branch_count - 1;
                else
                    new_bi = tree->nodes[snap_idx].branch_count - 1;
                if (new_bi >= 0)
                    snapshot_rename(tree, snap_idx, new_bi, branch_name);
            }
        }
        if (FAILED(hr)) {
            asb_log(L"Error: Failed to select branch (0x%08X)", hr);
            notify_state(vm, FALSE, g_state_ud);
            return hr;
        }
        gpu_forget_delivery(inst->vhdx_path);
        if (snap_idx == -2) asb_log(L"Switching to base branch...");
        else asb_log(L"Switching to \"%s\" branch...", tree->nodes[snap_idx].name);
        save_vm_list();
    }

    {
        HRESULT hr = snapshot_ensure_writable(tree, inst);
        if (FAILED(hr)) {
            asb_log(L"Error: Failed to create working branch (0x%08X)", hr);
            notify_state(vm, FALSE, g_state_ud);
            return hr;
        }
        if (hr == S_OK) {
            if (inst->handle) hcs_close_vm(inst);
            save_vm_list();
        }
    }

    refresh_disk_size(inst->vhdx_path, &inst->hdd_gb);
    if (!inst->handle) {
        /* Need to re-create HCS system - do it in a background thread */
        StartVmArgs *args = (StartVmArgs *)calloc(1, sizeof(StartVmArgs));
        if (!args) return E_OUTOFMEMORY;
        args->vm = inst;
        wcscpy_s(args->config.name, 256, inst->name);
        wcscpy_s(args->config.os_type, 32, inst->os_type);
        wcscpy_s(args->config.image_path, MAX_PATH, inst->image_path);
        wcscpy_s(args->config.vhdx_path, MAX_PATH, inst->vhdx_path);
        args->config.ram_mb = inst->ram_mb;
        args->config.hdd_gb = inst->hdd_gb;
        args->config.cpu_cores = inst->cpu_cores;
        args->config.gpu_mode = inst->gpu_mode;
        args->config.gpu_memory_mb = inst->gpu_memory_mb;
        wcscpy_s(args->config.gpu_id, ARRAYSIZE(args->config.gpu_id), inst->gpu_id);
        args->config.network_mode = inst->network_mode;
        wcscpy_s(args->config.mac_address, ARRAYSIZE(args->config.mac_address), inst->mac_address);
        args->config.test_mode = inst->test_mode;
        wcscpy_s(args->config.admin_user, 128, inst->admin_user);
        args->config.ssh_enabled = inst->ssh_enabled;
        wcscpy_s(args->config.resources_iso_path, MAX_PATH, inst->resources_iso_path);
        inst->network_cleaned = FALSE;
        asb_log(L"Starting VM \"%s\" (background)...", inst->name);
        if (inst->start_thread) CloseHandle(inst->start_thread);
        inst->starting = TRUE;
        inst->start_thread = CreateThread(NULL, 0, start_vm_thread, args, CREATE_SUSPENDED, NULL);
        if (!inst->start_thread) {
            inst->starting = FALSE;
            free(args);
            return HRESULT_FROM_WIN32(GetLastError());
        }
        ResumeThread(inst->start_thread);
        asb_events_changed();
    } else {
        BOOL selected_gpu = inst->gpu_id[0] != L'\0';
        HRESULT hr = hcs_start_vm(inst);
        if (selected_gpu && !inst->gpu_id[0]) save_vm_list();
        if (hr == (HRESULT)0x80370110L && inst->handle) {
            hcs_terminate_vm(inst);
            hcs_close_vm(inst);
            return asb_vm_start(vm, -1, -1, NULL);
        }
        if (FAILED(hr)) {
            asb_log(L"Error: Failed to start VM (0x%08X)", hr);
            if (hr == (HRESULT)0x800705AF)
                asb_alert(L"The host doesn't have enough resources to start this VM.");
            return hr;
        }
        asb_log(L"VM \"%s\" started.", inst->name);
        vm_agent_start(inst);
        idd_probe_start(inst);
        hcs_start_monitor(inst);
        notify_state(vm, TRUE, g_state_ud);
    }

    return S_OK;
}

/* ---- VM Shutdown (graceful) ---- */

ASB_API HRESULT asb_vm_shutdown(AsbVm vm)
{
    VmInstance *inst;
    HRESULT hr;
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (VM_AT(idx).starting || VM_AT(idx).building_vhdx) return E_ACCESSDENIED;
    inst = &VM_AT(idx);

    if (!inst->running) { asb_log(L"VM \"%s\" is not running.", inst->name); return S_FALSE; }

    asb_log(L"Sending shutdown signal to \"%s\"...", inst->name);
    /* hcs_stop_vm fire-and-forgets the agent "shutdown" command (it does NOT wait
       for the reply -- see vm_agent_send), so this returns promptly and never
       blocks the single-threaded HTTP request loop / the GUI thread. The guest
       acks then powers off; the HCS SystemExited monitor flips it to stopped. */
    hr = hcs_stop_vm(inst);
    if (FAILED(hr)) {
        asb_log(L"Shutdown failed (0x%08X). Use Force Stop.", hr);
        return hr;
    }

    inst->shutdown_requested = TRUE;
    asb_file_forget(inst->unique_id);
    inst->shutdown_time = GetTickCount64();
    asb_log(L"Shutdown signal sent to \"%s\".", inst->name);

    notify_state(vm, TRUE, g_state_ud);
    return S_OK;
}

/* ---- VM Stop (force terminate) ---- */

ASB_API HRESULT asb_vm_stop(AsbVm vm)
{
    VmInstance *inst;
    HRESULT hr;
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (VM_AT(idx).starting || VM_AT(idx).building_vhdx) return E_ACCESSDENIED;
    inst = &VM_AT(idx);

    if (!inst->running) { asb_log(L"VM \"%s\" is not running.", inst->name); return S_FALSE; }

    inst->running = FALSE;
    inst->shutdown_requested = FALSE;
    asb_file_forget(inst->unique_id);
    asb_headless_forget(inst->unique_id);
    inst->hyperv_video_off = FALSE;
    inst->ssh_key_deployed = FALSE;   /* disk may change while stopped (revert) -- re-deploy next boot */
    hcs_stop_monitor(inst);
    vm_ssh_proxy_stop(inst);
    vm_agent_stop(inst);
    idd_probe_stop(inst);

    asb_log(L"Force stopping VM \"%s\"...", inst->name);
    hr = hcs_terminate_vm(inst);
    if (FAILED(hr))
        asb_log(L"Error: Terminate failed (0x%08X)", hr);

    hcs_close_vm(inst);

    asb_vm_cleanup_network(inst);

    asb_log(L"VM \"%s\" terminated.", inst->name);
    save_vm_list();

    notify_state(vm, FALSE, g_state_ud);
    return S_OK;
}

/* ---- VM Delete ---- */

static HRESULT delete_instance(AsbVm vm,BOOL template_resource)
{
    int idx;
    wchar_t dir[MAX_PATH];
    VmInstance *inst;
    DWORD attrs;
    HRESULT hr;

    idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    inst = &VM_AT(idx);
    if (!!inst->is_template!=!!template_resource) return E_INVALIDARG;
    if (inst->building_vhdx || inst->starting) return E_ACCESSDENIED;
    if (inst->start_thread) WaitForSingleObject(inst->start_thread, INFINITE);
    if (!get_vm_disk_root(inst->vhdx_path, dir)) return E_INVALIDARG;
    attrs = GetFileAttributesW(dir);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            wchar_t parent[MAX_PATH];
            DWORD parent_attrs;
            asb_vm_disk_directory(vm, parent, MAX_PATH);
            parent_attrs = GetFileAttributesW(parent);
            if (parent_attrs == INVALID_FILE_ATTRIBUTES)
                err = GetLastError();
            else if (!(parent_attrs & FILE_ATTRIBUTE_DIRECTORY))
                err = ERROR_DIRECTORY;
            else
                err = ERROR_SUCCESS;
        }
        if (err != ERROR_SUCCESS) {
            hr = HRESULT_FROM_WIN32(err);
            asb_log(L"Error: VM disk folder is unavailable: %s (0x%08X).", dir, hr);
            return hr;
        }
    } else if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) return HRESULT_FROM_WIN32(ERROR_DIRECTORY);

    asb_file_forget(inst->unique_id);
    asb_headless_forget(inst->unique_id);
    hcs_stop_monitor(inst);
    vm_ssh_proxy_stop(inst);
    vm_agent_stop(inst);
    idd_probe_stop(inst);

    if (inst->running)
        hcs_terminate_vm(inst);

    asb_vm_cleanup_network(inst);

    hcs_close_vm(inst);
    hcs_destroy_stale(inst->name);

    /* Recursively remove the whole VM folder, including subdirectories
       (snapshots\ and the build's _vhdx_staging\); a file-only delete would
       leave those and orphan the dir. */
    if (attrs != INVALID_FILE_ATTRIBUTES && !remove_dir_recursive(dir)) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        asb_log(L"Error: Cannot remove VM disk folder: %s (0x%08X).", dir, hr);
        save_vm_list();
        return hr;
    }

    /* Compact arrays */
    EnterCriticalSection(&g_cs);
    idx = vm_index_of(vm);
    if (idx >= 0) remove_vm_record(idx);
    LeaveCriticalSection(&g_cs);

    save_vm_list();
    return S_OK;
}

ASB_API HRESULT asb_vm_delete(AsbVm vm)
{
    return delete_instance(vm,FALSE);
}

/* ---- VM Queries ---- */

ASB_API int asb_vm_count(void) { return g_vm_count; }

ASB_API void asb_vm_disk_directory(AsbVm vm, wchar_t *out, size_t out_len)
{
    VmInstance *inst = vm_inst(vm);
    wchar_t dir[MAX_PATH], *slash;
    if (!out || !out_len) return;
    out[0] = 0;
    if (!inst || !get_vm_disk_root(inst->vhdx_path, dir)) return;
    slash = wcsrchr(dir, L'\\');
    if (!slash) return;
    if (slash == dir + 2 && dir[1] == L':') slash[1] = 0;
    else *slash = 0;
    wcsncpy_s(out, out_len, dir, _TRUNCATE);
}

ASB_API AsbVm asb_vm_get(int index)
{
    if (index < 0 || index >= g_vm_count) return NULL;
    return vm_handle(&VM_AT(index));
}

ASB_API AsbVm asb_vm_find(const wchar_t *name)
{
    int i;
    AsbVm found=NULL;
    if (!name) return NULL;
    for (i = 0; i < g_vm_count; i++) {
        if (_wcsicmp(VM_AT(i).name, name) == 0) {
            if (found) return NULL;
            found=vm_handle(&VM_AT(i));
        }
    }
    return found;
}

ASB_API const wchar_t *asb_vm_name(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->name : L"";
}

ASB_API const wchar_t *asb_vm_os_type(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->os_type : L"";
}

ASB_API BOOL asb_vm_is_running(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->running : FALSE;
}

ASB_API BOOL asb_vm_agent_online(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->agent_online : FALSE;
}

ASB_API BOOL asb_vm_idd_ready(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    if (!inst || !inst->running) return FALSE;
    /* Both inputs come from the guest agent, never from a frame-channel probe:
       agent_online means the guest is up, and idd_ready is latched from the
       agent's idd_status report (the display driver is "running"). Connecting to
       the frame service to "check" would itself become the single consumer and
       blank the display, so readiness is a passive read of these latched flags. */
    return inst->agent_online && inst->idd_ready;
}

ASB_API int asb_vm_display_monitor_state(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    if (!inst || !inst->agent_online || _wcsicmp(inst->os_type, L"Windows")) return -1;
    LONG state = InterlockedCompareExchange(&inst->display_monitor_state, 0, 0);
    return state ? state == 1 : -1;
}

ASB_API HRESULT asb_vm_set_display_monitor_enabled(AsbVm vm, BOOL enabled)
{
    if (asb_vm_display_monitor_state(vm) < 0) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    return vm_agent_send(vm_inst(vm), enabled ? "display_monitor:1" : "display_monitor:0",
                         NULL, 0, 0) ? S_OK : HRESULT_FROM_WIN32(ERROR_BUSY);
}

ASB_API BOOL asb_vm_sas_supported(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst && inst->agent_online && !_wcsicmp(inst->os_type, L"Windows") &&
        InterlockedCompareExchange(&inst->sas_supported, 0, 0) != 0;
}

ASB_API HRESULT asb_vm_send_sas(AsbVm vm)
{
    if (!asb_vm_sas_supported(vm)) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    return vm_agent_send(vm_inst(vm), "sas", NULL, 0, 0) ? S_OK : HRESULT_FROM_WIN32(ERROR_BUSY);
}

ASB_API void asb_vm_set_display_suppressed(AsbVm vm, BOOL suppressed)
{
    VmInstance *inst = vm_inst(vm);
    if (!inst || inst->display_suppressed == suppressed) return;
    inst->display_suppressed = suppressed;
    asb_events_changed();
}

ASB_API BOOL asb_vm_is_building(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->building_vhdx : FALSE;
}

ASB_API DWORD asb_vm_ram_mb(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->ram_mb : 0;
}

ASB_API DWORD asb_vm_hdd_gb(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->hdd_gb : 0;
}

ASB_API DWORD asb_vm_cpu_cores(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->cpu_cores : 0;
}

ASB_API int asb_vm_gpu_mode(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->gpu_mode : 0;
}

ASB_API int asb_vm_network_mode(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->network_mode : 0;
}

ASB_API BOOL asb_vm_ssh_enabled(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->ssh_enabled : FALSE;
}

ASB_API DWORD asb_vm_ssh_port(AsbVm vm)
{
    VmInstance *inst = vm_inst(vm);
    return inst ? inst->ssh_port : 0;
}

/* ---- VM Config Editing ---- */

static BOOL vm_config_editable(const VmInstance *vm)
{
    return vm->install_complete && !vm->running && !vm->starting && !vm->building_vhdx;
}

ASB_API HRESULT asb_vm_set_name(AsbVm vm, const wchar_t *name)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (!vm_config_editable(&VM_AT(idx))) return E_ACCESSDENIED;
    return name && !wcscmp(VM_AT(idx).name,name)?S_FALSE:E_INVALIDARG;
}

ASB_API HRESULT asb_vm_set_ram(AsbVm vm, DWORD ram_mb)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (!vm_config_editable(&VM_AT(idx))) return E_ACCESSDENIED;
    if (asb_api_validate_ram_mb((int)ram_mb)) return E_INVALIDARG;
    DWORD previous = VM_AT(idx).ram_mb;
    VM_AT(idx).ram_mb = ram_mb;
    if (!save_vm_list()) {
        VM_AT(idx).ram_mb = previous;
        return E_FAIL;
    }
    notify_state(vm, VM_AT(idx).running, g_state_ud);
    return S_OK;
}

ASB_API HRESULT asb_vm_set_cpu(AsbVm vm, DWORD cores)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (!vm_config_editable(&VM_AT(idx))) return E_ACCESSDENIED;
    if (cores < 1) return E_INVALIDARG;
    DWORD previous = VM_AT(idx).cpu_cores;
    VM_AT(idx).cpu_cores = cores;
    if (!save_vm_list()) {
        VM_AT(idx).cpu_cores = previous;
        return E_FAIL;
    }
    notify_state(vm, VM_AT(idx).running, g_state_ud);
    return S_OK;
}

ASB_API HRESULT asb_vm_set_disk_size(AsbVm vm, DWORD hdd_gb)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    VmInstance *inst = &VM_AT(idx);
    if (!vm_config_editable(inst)) return E_ACCESSDENIED;
    refresh_disk_size(inst->vhdx_path, &inst->hdd_gb);
    if (!hdd_gb || hdd_gb > INT_MAX || hdd_gb < inst->hdd_gb) return E_INVALIDARG;
    if (hdd_gb == inst->hdd_gb) return S_FALSE;
    if (SNAP_AT(idx).count || SNAP_AT(idx).base_branch_count)
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    if (!inst->disk_resize_supported)
        return HRESULT_FROM_WIN32(ERROR_NOT_CAPABLE);

    HRESULT hr = vhdx_grow(inst->vhdx_path, hdd_gb);
    if (FAILED(hr)) return hr;
    inst->hdd_gb = hdd_gb;
    asb_events_changed();
    notify_state(vm, FALSE, g_state_ud);
    return S_OK;
}

ASB_API HRESULT asb_vm_set_gpu(AsbVm vm, int gpu_mode)
{
    return asb_vm_set_gpu_selection(vm, gpu_mode, NULL);
}

ASB_API HRESULT asb_vm_set_gpu_selection(AsbVm vm, int gpu_mode, const wchar_t *gpu_id)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (!gpu_id && gpu_mode == GPU_DEFAULT && !_wcsicmp(VM_AT(idx).gpu_id, ASB_VULKAN_GPU_ID))
        gpu_id = ASB_VULKAN_GPU_ID;
    int memory_mb = gpu_id && !_wcsicmp(gpu_id, VM_AT(idx).gpu_id) ? VM_AT(idx).gpu_memory_mb : 0;
    return asb_vm_set_gpu_config(vm, gpu_mode, gpu_id, memory_mb);
}

ASB_API HRESULT asb_vm_set_gpu_config(AsbVm vm, int gpu_mode, const wchar_t *gpu_id, int gpu_memory_mb)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (!vm_config_editable(&VM_AT(idx))) return E_ACCESSDENIED;
    VmInstance *inst = &VM_AT(idx);
    if (asb_validate_gpu_config(gpu_mode, gpu_id, gpu_memory_mb, inst->os_type, inst->is_template, inst->ram_mb))
        return E_INVALIDARG;
    int previous_mode = inst->gpu_mode;
    int previous_memory = inst->gpu_memory_mb;
    wchar_t previous_id[ARRAYSIZE(inst->gpu_id)];
    wcscpy_s(previous_id, ARRAYSIZE(previous_id), inst->gpu_id);
    inst->gpu_mode = gpu_mode;
    inst->gpu_memory_mb = configured_gpu_memory(gpu_id, inst->os_type, inst->is_template, gpu_memory_mb);
    wcscpy_s(inst->gpu_id, ARRAYSIZE(inst->gpu_id),
        gpu_id && gpu_id[0] ? find_gpu(gpu_id)->interface_path : L"");
    update_vm_gpu_name(inst);
    if (!save_vm_list()) {
        inst->gpu_mode = previous_mode;
        inst->gpu_memory_mb = previous_memory;
        wcscpy_s(inst->gpu_id, ARRAYSIZE(inst->gpu_id), previous_id);
        update_vm_gpu_name(inst);
        return E_FAIL;
    }
    notify_state(vm, inst->running, g_state_ud);
    return S_OK;
}

ASB_API HRESULT asb_vm_set_network(AsbVm vm, int mode)
{
    return asb_vm_set_network_selection(vm, mode, NULL);
}

ASB_API HRESULT asb_vm_set_network_selection(AsbVm vm, int mode, const wchar_t *adapter)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    VmInstance *inst = &VM_AT(idx);
    if (!vm_config_editable(inst)) return E_ACCESSDENIED;
    if (mode < NET_NONE || mode > NET_INTERNAL || (adapter && mode != NET_EXTERNAL)) return E_INVALIDARG;
    int previous_mode = inst->network_mode;
    wchar_t previous_adapter[ARRAYSIZE(inst->net_adapter)];
    if (adapter) {
        wcscpy_s(previous_adapter, ARRAYSIZE(previous_adapter), inst->net_adapter);
        HRESULT hr = validate_network_selection(adapter);
        if (FAILED(hr)) return hr;
        wcscpy_s(inst->net_adapter, ARRAYSIZE(inst->net_adapter),
                 wcscmp(adapter, L"(Auto)") ? adapter : L"");
    }
    inst->network_mode = mode;
    if (!save_vm_list()) {
        inst->network_mode = previous_mode;
        if (adapter) wcscpy_s(inst->net_adapter, ARRAYSIZE(inst->net_adapter), previous_adapter);
        return E_FAIL;
    }
    notify_state(vm, inst->running, g_state_ud);
    return S_OK;
}

/* ---- Snapshots ---- */

ASB_API HRESULT asb_snap_take(AsbVm vm, const wchar_t *name)
{
    HRESULT hr;
    int idx = vm_index_of(vm);
    wchar_t snap_name[128];
    if (idx < 0) return E_INVALIDARG;
    if (VM_AT(idx).starting || VM_AT(idx).building_vhdx) return E_ACCESSDENIED;
    if (VM_AT(idx).running) { asb_log(L"VM must be stopped to take a snapshot."); return E_ACCESSDENIED; }

    if (name && name[0] != L'\0')
        wcscpy_s(snap_name, 128, name);
    else
        swprintf_s(snap_name, 128, L"Snapshot %d", SNAP_AT(idx).count + 1);

    asb_log(L"Taking snapshot \"%s\" of VM \"%s\"...", snap_name, VM_AT(idx).name);
    hr = snapshot_take(&SNAP_AT(idx), &VM_AT(idx), snap_name);
    if (FAILED(hr))
        asb_log(L"Error: Snapshot failed (0x%08X)", hr);
    else
        asb_log(L"Snapshot \"%s\" created.", snap_name);

    save_vm_list();
    notify_state(vm, FALSE, g_state_ud);
    return hr;
}

ASB_API HRESULT asb_snap_delete(AsbVm vm, int snap_idx)
{
    HRESULT hr;
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (VM_AT(idx).starting || VM_AT(idx).building_vhdx) return E_ACCESSDENIED;
    if (snap_idx < 0) { asb_log(L"Select a snapshot to delete."); return E_INVALIDARG; }

    asb_log(L"Deleting snapshot %d...", snap_idx);
    hr = snapshot_delete(&SNAP_AT(idx), &VM_AT(idx), snap_idx);
    if (FAILED(hr)) asb_log(L"Error: Failed to delete snapshot (0x%08X)", hr);
    else asb_log(L"Snapshot deleted.");

    save_vm_list();
    notify_state(vm, VM_AT(idx).running, g_state_ud);
    return hr;
}

ASB_API HRESULT asb_snap_new_branch(AsbVm vm, int snap_idx)
{
    HRESULT hr;
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (VM_AT(idx).starting || VM_AT(idx).building_vhdx) return E_ACCESSDENIED;

    hr = snapshot_new_branch(&SNAP_AT(idx), &VM_AT(idx), snap_idx);
    if (FAILED(hr)) asb_log(L"Error: Failed to create branch (0x%08X)", hr);

    save_vm_list();
    notify_state(vm, VM_AT(idx).running, g_state_ud);
    return hr;
}

ASB_API HRESULT asb_snap_delete_branch(AsbVm vm, int snap_idx, int branch_idx)
{
    HRESULT hr;
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (VM_AT(idx).starting || VM_AT(idx).building_vhdx) return E_ACCESSDENIED;

    asb_log(L"Deleting branch %d of %s...", branch_idx,
            snap_idx == -2 ? L"base"
              : (snap_idx >= 0 && snap_idx < SNAP_AT(idx).count
                   ? SNAP_AT(idx).nodes[snap_idx].name : L"?"));
    hr = snapshot_delete_branch(&SNAP_AT(idx), &VM_AT(idx), snap_idx, branch_idx);
    if (FAILED(hr)) asb_log(L"Error: Failed to delete branch (0x%08X)", hr);
    else asb_log(L"Branch deleted.");

    save_vm_list();
    notify_state(vm, VM_AT(idx).running, g_state_ud);
    return hr;
}

ASB_API HRESULT asb_snap_rename(AsbVm vm, int snap_idx, int branch_idx,
                                 const wchar_t *new_name)
{
    HRESULT hr;
    int idx = vm_index_of(vm);
    if (idx < 0) return E_INVALIDARG;
    if (VM_AT(idx).starting || VM_AT(idx).building_vhdx) return E_ACCESSDENIED;

    hr = snapshot_rename(&SNAP_AT(idx), snap_idx, branch_idx, new_name);
    notify_state(vm, VM_AT(idx).running, g_state_ud);
    return hr;
}

ASB_API int asb_snap_count(AsbVm vm)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return 0;
    return SNAP_AT(idx).count;
}

ASB_API int asb_snap_base_branch_count(AsbVm vm)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return 0;
    return SNAP_AT(idx).base_branch_count;
}

ASB_API BOOL asb_snap_get_info(AsbVm vm, int snap_idx, AsbSnapshotInfo *out)
{
    int idx = vm_index_of(vm);
    if (idx < 0 || !out) return FALSE;
    if (snap_idx < 0 || snap_idx >= SNAP_AT(idx).count) return FALSE;
    if (!SNAP_AT(idx).nodes[snap_idx].valid) return FALSE;

    out->index = snap_idx;
    wcscpy_s(out->name, 128, SNAP_AT(idx).nodes[snap_idx].name);
    wcscpy_s(out->guid, 64, SNAP_AT(idx).nodes[snap_idx].guid);
    out->branch_count = SNAP_AT(idx).nodes[snap_idx].branch_count;
    return TRUE;
}

ASB_API BOOL asb_snap_get_branch_info(AsbVm vm, int snap_idx, int branch_idx,
                                       AsbBranchInfo *out)
{
    int idx = vm_index_of(vm);
    BranchEntry *br;
    if (idx < 0 || !out) return FALSE;

    if (snap_idx == -2) {
        if (branch_idx < 0 || branch_idx >= SNAP_AT(idx).base_branch_count) return FALSE;
        br = &SNAP_AT(idx).base_branches[branch_idx];
    } else {
        if (snap_idx < 0 || snap_idx >= SNAP_AT(idx).count) return FALSE;
        if (branch_idx < 0 || branch_idx >= SNAP_AT(idx).nodes[snap_idx].branch_count) return FALSE;
        br = &SNAP_AT(idx).nodes[snap_idx].branches[branch_idx];
    }

    if (!br->valid) return FALSE;
    out->index = branch_idx;
    wcscpy_s(out->name, 128, br->friendly_name);
    wcscpy_s(out->guid, 64, br->guid);
    return TRUE;
}

ASB_API void asb_snap_get_current(AsbVm vm, int *snap_idx, int *branch_idx)
{
    int idx = vm_index_of(vm);
    if (idx < 0 || !snap_idx || !branch_idx) {
        if (snap_idx) *snap_idx = -1;
        if (branch_idx) *branch_idx = -1;
        return;
    }
    snapshot_find_current(&SNAP_AT(idx), VM_AT(idx).vhdx_path, snap_idx, branch_idx);
}

/* ---- Templates ---- */

ASB_API int asb_template_count(void) { return g_template_count; }

ASB_API AsbTemplateId asb_template_id(int index)
{
    return index>=0 && index<g_template_count?g_templates[index].unique_id:0;
}

ASB_API DWORD asb_template_hdd_gb(int index)
{
    if (index<0 || index>=g_template_count) return 0;
    if (!g_templates[index].hdd_gb) {
        ULONGLONG size=0;
        if (SUCCEEDED(vhdx_get_virtual_size(g_templates[index].vhdx_path,&size))) {
            g_templates[index].hdd_gb=(DWORD)((size+((1ULL<<30)-1))>>30);
            save_vm_list();
        }
    }
    return g_templates[index].hdd_gb;
}

ASB_API AsbTemplateId asb_template_id_by_name(const wchar_t *name)
{
    if (!name || !name[0]) return 0;
    AsbTemplateId found=0;
    for (int i=0;i<g_template_count;++i) if (!_wcsicmp(name,g_templates[i].name)) {
        if (found) return 0;
        found=g_templates[i].unique_id;
    }
    AsbVm vm=asb_vm_find(name);
    VmInstance *instance=asb_vm_instance(vm);
    if (instance && instance->is_template) return found?0:instance->unique_id;
    return found;
}

ASB_API int asb_template_index_by_id(AsbTemplateId id)
{
    if (id) for (int i=0;i<g_template_count;++i) if (g_templates[i].unique_id==id) return i;
    return -1;
}

static HRESULT delete_template_index(int index);

ASB_API HRESULT asb_template_delete_by_id(AsbTemplateId id)
{
    int index=asb_template_index_by_id(id);
    if (index>=0) return delete_template_index(index);
    for (int i=0;id && i<g_vm_count;++i) if (VM_AT(i).unique_id==id && VM_AT(i).is_template) {
        AsbVm vm=asb_vm_get(i);
        if (VM_AT(i).running) {
            HRESULT hr=asb_vm_stop(vm);
            if (FAILED(hr)) return hr;
        }
        return delete_instance(vm,TRUE);
    }
    return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

ASB_API const wchar_t *asb_template_name(int index)
{
    if (index < 0 || index >= g_template_count) return L"";
    return g_templates[index].name;
}

ASB_API const wchar_t *asb_template_os_type(int index)
{
    if (index < 0 || index >= g_template_count) return L"";
    return g_templates[index].os_type;
}

ASB_API HRESULT asb_template_delete(const wchar_t *name)
{
    if (!name || !name[0]) return E_INVALIDARG;
    AsbTemplateId id=asb_template_id_by_name(name);
    return id?asb_template_delete_by_id(id):HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

static HRESULT delete_template_index(int index)
{
    wchar_t tpl_dir[MAX_PATH];
    GUID template_id, template_parent;
    DWORD attrs;
    HRESULT hr;
    int i;

    if (g_config_load_failed) return E_FAIL;
    if (index<0 || index>=g_template_count) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    const wchar_t *name=g_templates[index].name;
    for (i = 0; i < ASB_MAX_VMS; i++) {
        TemplateCopy *copy = &g_template_copies[i];
        if (copy->thread && _wcsicmp(copy->source, g_templates[index].vhdx_path) == 0 &&
            WaitForSingleObject(copy->thread, 0) != WAIT_OBJECT_0) {
            asb_log(L"Template \"%s\" is still being copied.", name);
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        }
    }
    hr = vhdx_get_identifiers(g_templates[index].vhdx_path, &template_id, &template_parent);
    if (FAILED(hr)) return hr;
    EnterCriticalSection(&g_cs);
    for (i = 0; i < g_vm_count; i++) {
        GUID disk_id, parent_id;
        wchar_t base_path[MAX_PATH], root[MAX_PATH];
        const wchar_t *base;
        if (VM_AT(i).building_vhdx) continue;
        base = SNAP_AT(i).base_vhdx;
        if (!base[0]) {
            if (!get_vm_disk_root(VM_AT(i).vhdx_path, root) ||
                swprintf_s(base_path, MAX_PATH, L"%s\\disk.vhdx", root) < 0) {
                hr = E_INVALIDARG;
                break;
            }
            base = base_path;
        }
        hr = vhdx_get_identifiers(base, &disk_id, &parent_id);
        if (FAILED(hr)) {
            asb_log(L"Cannot verify disk dependencies for \"%s\" (0x%08X). Template was retained.",
                    VM_AT(i).name, hr);
            break;
        }
        if (IsEqualGUID(&parent_id, &template_id) || IsEqualGUID(&disk_id, &template_id)) {
            asb_log(L"Template \"%s\" is required by existing VM \"%s\".", name, VM_AT(i).name);
            hr = HRESULT_FROM_WIN32(ERROR_BUSY);
            break;
        }
    }
    LeaveCriticalSection(&g_cs);
    if (FAILED(hr)) return hr;
    if (!get_vm_disk_root(g_templates[index].vhdx_path, tpl_dir)) return E_INVALIDARG;
    attrs = GetFileAttributesW(tpl_dir);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        asb_log(L"Error: Template disk folder is unavailable: %s (0x%08X).", tpl_dir, hr);
        return hr;
    }
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
    if (!remove_dir_recursive(tpl_dir)) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        asb_log(L"Error: Cannot remove template disk folder: %s (0x%08X).", tpl_dir, hr);
        return hr;
    }

    asb_log(L"Template \"%s\" deleted.", name);
    for (i = index; i < g_template_count - 1; i++)
        g_templates[i] = g_templates[i + 1];
    ZeroMemory(&g_templates[--g_template_count], sizeof(TemplateInfo));
    scan_templates();
    save_vm_list();
    return S_OK;
}

ASB_API void asb_template_rescan(void)
{
    scan_templates();
    asb_events_changed();
}

/* ---- Wait helpers ---- */

ASB_API HRESULT asb_vm_wait_running(AsbVm vm, DWORD timeout_ms)
{
    VmInstance *inst = vm_inst(vm);
    ULONGLONG start;
    if (!inst) return E_INVALIDARG;
    start = GetTickCount64();
    while (!inst->running && !inst->building_vhdx) {
        if (GetTickCount64() - start > timeout_ms) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        Sleep(200);
        /* Check if VM was removed from list */
        if (vm_index_of(vm) < 0) return E_HANDLE;
    }
    /* If still building, wait until building finishes */
    while (inst->building_vhdx) {
        if (GetTickCount64() - start > timeout_ms) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        Sleep(500);
        if (vm_index_of(vm) < 0) return E_HANDLE;
    }
    return inst->running ? S_OK : E_FAIL;
}

ASB_API HRESULT asb_vm_wait_agent(AsbVm vm, DWORD timeout_ms)
{
    VmInstance *inst = vm_inst(vm);
    ULONGLONG start;
    if (!inst) return E_INVALIDARG;
    start = GetTickCount64();
    while (!inst->agent_online) {
        if (!inst->running) return E_FAIL;
        if (GetTickCount64() - start > timeout_ms) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        Sleep(500);
        if (vm_index_of(vm) < 0) return E_HANDLE;
    }
    return S_OK;
}

ASB_API HRESULT asb_vm_wait_stopped(AsbVm vm, DWORD timeout_ms)
{
    VmInstance *inst = vm_inst(vm);
    ULONGLONG start;
    if (!inst) return E_INVALIDARG;
    start = GetTickCount64();
    while (inst->running || inst->shutdown_requested) {
        if (GetTickCount64() - start > timeout_ms) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        Sleep(200);
        if (vm_index_of(vm) < 0) return S_OK; /* VM deleted = stopped */
    }
    return S_OK;
}

/* ---- Reconnect to running VMs ---- */

ASB_API void asb_reconnect_running(void)
{
    int i;
    for (i = 0; i < g_vm_count; i++) {
        if (VM_AT(i).running) continue;  /* already tracked */
        if (hcs_try_open_vm(&VM_AT(i))) {
            asb_file_activate(VM_AT(i).unique_id,&VM_AT(i).runtime_id);
            /* Full reconnect: we have a handle, so register callback + monitor */
            hcs_register_vm_callback(&VM_AT(i));
            hcs_start_monitor(&VM_AT(i));
            vm_agent_start(&VM_AT(i));
            idd_probe_start(&VM_AT(i));
        } else if (hcs_is_running_by_enum(VM_AT(i).name)) {
            /* HCS open failed (stale handle from dead process) but enumeration
               confirms the VM is running.  Mark it so queries return the right
               state.  We don't have a handle so we can't register callbacks
               or monitor - the start path will destroy the stale system and
               recreate it when needed. */
            VM_AT(i).running = TRUE;
            asb_log(L"Reconnect: \"%s\" is running (via enumeration, no handle).",
                    VM_AT(i).name);
        }
    }
}

/* ---- Persistence ---- */

ASB_API void asb_save(void) { save_vm_list(); }

/* ---- Settings accessors ---- */

ASB_API void asb_set_last_iso_path(const wchar_t *path)
{
    if (path) wcscpy_s(g_last_iso_path, MAX_PATH, path);
}

ASB_API const wchar_t *asb_get_last_iso_path(void)
{
    return g_last_iso_path;
}

ASB_API void asb_set_suppress_tray_warn(BOOL suppress)
{
    g_suppress_tray_warn = suppress;
}

ASB_API BOOL asb_get_suppress_tray_warn(void)
{
    return g_suppress_tray_warn;
}

ASB_API int asb_get_api_port(void)
{
    return g_api_port;
}

/* ---- Internal access (for UI layer) ---- */

ASB_API VmInstance *asb_vm_instance(AsbVm vm) { return vm_inst(vm); }

ASB_API SnapshotTree *asb_vm_snap_tree(AsbVm vm)
{
    int idx = vm_index_of(vm);
    if (idx < 0) return NULL;
    return &SNAP_AT(idx);
}

ASB_API GpuList *asb_gpu_list(void) { return &g_gpu_list; }

ASB_API int asb_vm_index(AsbVm vm) { return vm_index_of(vm); }

/* ---- HINSTANCE accessor (UI compatibility) ---- */

static HINSTANCE g_hInstance_core = NULL;

ASB_API HINSTANCE ui_get_instance(void) { return g_hInstance_core; }

ASB_API void asb_set_hinstance(HINSTANCE hInst) { g_hInstance_core = hInst; }
