#include <winsock2.h>
#include "vm_agent.h"
#include "usb_controller.h"
#include "agent_version.h"
#include "../core/protocol.h"
#include "asb_events.h"
#include "file_transfer.h"
#include "vm_ssh_proxy.h"
#include "asb_core.h"
#include "hcn_network.h"
#include "gpu_delivery.h"
#include "ui.h"
#include <stdio.h>

#pragma comment(lib, "ws2_32.lib")

/* ---- Hyper-V socket definitions ---- */

#define AF_HYPERV 34
#define HV_PROTOCOL_RAW 1

typedef struct _SOCKADDR_HV {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV;

/* Superseded by hcs_service_guid(vm->os_type, 1, ...) — kept for grep.
   Windows VMs end up reaching the byte-identical GUID via the helper. */
static const GUID AGENT_SERVICE_GUID =
    { 0xa5b0cafe, 0x0001, 0x4000, { 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } };

/* ---- Agent status notification ---- */

#define WM_VM_AGENT_STATUS      (WM_APP + 2)
#define WM_VM_AGENT_SHUTDOWN    (WM_APP + 3)
#define WM_VM_AGENT_GPUCOPY     (WM_APP + 4)
#define WM_VM_HYPERV_VIDEO_OFF  (WM_APP + 12)

static HWND g_agent_hwnd = NULL;

void vm_agent_set_hwnd(HWND hwnd)
{
    g_agent_hwnd = hwnd;
}

/* ---- Per-VM connection state ---- */

typedef struct AgentConn {
    /* Stable VM identifier; survives g_vms[] compaction. The actual
       VmInstance* is resolved via asb_find_vm_by_id() at each use. */
    UINT64         vm_id;
    HANDLE         thread;
    SOCKET         sock;
    volatile BOOL  stop;
    /* Command synchronization */
    SRWLOCK        cmd_lock;
    volatile LONG  cmd_pending;
    volatile LONG  shutdown_pending;
    HANDLE         cmd_done;     /* Event: signaled when response is ready */
    char           cmd[64];
    char           rsp[256];
    unsigned int   cmd_seq;      /* Monotonic sequence ID for tagged commands */
    UINT           usb_pending;
    char           usb_reports[ASB_USB_PORTS][USB_REPORT_SIZE];
    GpuShimDelivery shim_delivery;
    wchar_t        disk[MAX_PATH];
} AgentConn;

#define MAX_AGENTS 16
static AgentConn g_conns[MAX_AGENTS];
static BOOL      g_wsa_init = FALSE;

static AgentConn *find_conn(VmInstance *vm)
{
    int i;
    if (!vm || vm->unique_id == 0) return NULL;
    for (i = 0; i < MAX_AGENTS; i++)
        if (g_conns[i].vm_id == vm->unique_id)
            return &g_conns[i];
    return NULL;
}

static AgentConn *alloc_conn(VmInstance *vm)
{
    int i;
    if (!vm || vm->unique_id == 0) return NULL;
    for (i = 0; i < MAX_AGENTS; i++) {
        if (g_conns[i].vm_id == 0) {
            memset(&g_conns[i], 0, sizeof(AgentConn));
            g_conns[i].vm_id = vm->unique_id;
            wcscpy_s(g_conns[i].disk, MAX_PATH, vm->vhdx_path);
            g_conns[i].sock = INVALID_SOCKET;
            InitializeSRWLock(&g_conns[i].cmd_lock);
            g_conns[i].cmd_done = CreateEventW(NULL, FALSE, FALSE, NULL);
            return &g_conns[i];
        }
    }
    return NULL;
}

static void free_conn(AgentConn *conn)
{
    if (conn->cmd_done) CloseHandle(conn->cmd_done);
    if (conn->thread) CloseHandle(conn->thread);
    memset(conn, 0, sizeof(AgentConn));
    conn->sock = INVALID_SOCKET;
}

/* ---- Line I/O ---- */

/* Read a single line (up to \n) from socket. Returns length, 0 on close, -1 on error. */
static int recv_line(SOCKET s, char *buf, int buf_size)
{
    int pos = 0;
    while (pos < buf_size - 1) {
        char c;
        int n = recv(s, &c, 1, 0);
        if (n <= 0) return n;
        if (c == '\n') break;
        if (c != '\r') buf[pos++] = c;
    }
    buf[pos] = '\0';
    return pos;
}

static int send_line(SOCKET s, const char *msg, BOOL require_complete)
{
    int len = (int)strlen(msg);
    int n;
    n = send(s, msg, len, 0);
    if (n <= 0) return n;
    if (require_complete && n != len) return SOCKET_ERROR;
    n = send(s, "\n", 1, 0);
    return n;
}

/* ---- RuntimeId lookup ---- */

static BOOL get_vm_runtime_id(VmInstance *instance, GUID *out)
{
    static const GUID zero_guid = {0};

    if (memcmp(&instance->runtime_id, &zero_guid, sizeof(GUID)) != 0) {
        *out = instance->runtime_id;
        return TRUE;
    }

    if (hcs_find_runtime_id(instance->name, out)) {
        instance->runtime_id = *out;
        return TRUE;
    }

    return FALSE;
}

/* ---- Non-blocking connect with timeout ---- */

static SOCKET connect_to_agent(VmInstance *vm, int timeout_ms)
{
    SOCKET s;
    SOCKADDR_HV addr;
    GUID runtime_id;
    u_long nonblock;
    fd_set wfds, efds;
    struct timeval tv;
    DWORD sock_timeout;

    if (!get_vm_runtime_id(vm, &runtime_id))
        return INVALID_SOCKET;

    s = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    /* Non-blocking connect */
    nonblock = 1;
    ioctlsocket(s, FIONBIO, &nonblock);

    memset(&addr, 0, sizeof(addr));
    addr.Family = AF_HYPERV;
    addr.VmId = runtime_id;
    hcs_service_guid(vm->os_type, 1, &addr.ServiceId);

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            closesocket(s);
            return INVALID_SOCKET;
        }

        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(s, &wfds);
        FD_SET(s, &efds);
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;

        if (select(0, NULL, &wfds, &efds, &tv) <= 0 || FD_ISSET(s, &efds)) {
            closesocket(s);
            return INVALID_SOCKET;
        }
    }

    /* Back to blocking with timeouts */
    nonblock = 0;
    ioctlsocket(s, FIONBIO, &nonblock);
    sock_timeout = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&sock_timeout, sizeof(sock_timeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char *)&sock_timeout, sizeof(sock_timeout));

    return s;
}

/* ---- Notify UI of agent status change ---- */

static void notify_agent_status(VmInstance *vm)
{
    asb_events_changed();
    if (g_agent_hwnd)
        PostMessageW(g_agent_hwnd, WM_VM_AGENT_STATUS, 0, (LPARAM)vm->unique_id);
}

/* Fire-and-forget: ask the guest agent to write the AppSandbox public key into
   authorized_keys. The guest replies async (untagged) "ssh_key_deployed" or
   "ssh_key_failed" (handled in process_async_message). Sent once SSH is ready;
   no-op if not requested, already done, or the key is missing. */
static void vm_agent_send_deploy_key(SOCKET s, VmInstance *vm)
{
    char cmd[640], pubkey_a[512];
    if (!vm->ssh_deploy_key || !vm->ssh_pubkey[0] || vm->ssh_key_deployed)
        return;
    WideCharToMultiByte(CP_UTF8, 0, vm->ssh_pubkey, -1, pubkey_a, sizeof(pubkey_a), NULL, NULL);
    sprintf_s(cmd, sizeof(cmd), "ssh_deploy_key %s", pubkey_a);
    send_line(s, cmd, FALSE);
    ui_log(L"Requested SSH key deploy for \"%s\".", vm->name);
}

static BOOL send_gpu_shares(AgentConn *conn, SOCKET s, const VmInstance *vm)
{
    char header[64];
    int i, shim_index = -1;
    if (conn->shim_delivery.requested) return TRUE;
    if (vm->gpu_mode == 0 || vm->gpu_shares.count == 0) {
        send_line(s, "gpu_none", FALSE);
        return TRUE;
    }

    for (i = 0; i < vm->gpu_shares.count; i++) {
        if (!_wcsicmp(vm->gpu_shares.shares[i].share_name, L"AppSandbox.Nvidia")) {
            shim_index = i;
            break;
        }
    }
    sprintf_s(header, sizeof(header), "gpu_query_response:%d", vm->gpu_shares.count);
    if (send_line(s, header, shim_index >= 0) <= 0 && shim_index >= 0) return FALSE;
    for (i = 0; i < vm->gpu_shares.count; i++) {
        wchar_t filter[4096];
        char line[8192], share_a[128], dest_a[512], filter_a[4096];
        const GpuDriverShare *share = &vm->gpu_shares.shares[i];
        const wchar_t *files = share->file_filter;
        if (i == shim_index)
            files = gpu_shim_delivery_filter(vm->unique_id, conn->disk, share, filter, &conn->shim_delivery);
        if (!WideCharToMultiByte(CP_UTF8, 0, share->share_name, -1, share_a, sizeof(share_a), NULL, NULL) ||
            !WideCharToMultiByte(CP_UTF8, 0, share->guest_path, -1, dest_a, sizeof(dest_a), NULL, NULL) ||
            !WideCharToMultiByte(CP_UTF8, 0, files, -1, filter_a, sizeof(filter_a), NULL, NULL) ||
            sprintf_s(line, sizeof(line), "%s|%s|%s", share_a, dest_a, filter_a) < 0)
            return FALSE;
        if (send_line(s, line, i == shim_index) <= 0 && shim_index >= 0) return FALSE;
    }
    ui_log(L"Sent %d GPU share(s) to agent for \"%s\".", vm->gpu_shares.count, vm->name);
    return TRUE;
}

/* Process an untagged (async) message from the agent.
   Returns: 0 = handled, 1 = os_shutdown (caller should break),
            2 = service_stopping (caller should break and let the reconnect
                loop retry - SCM restarts the service on failure, so we must
                keep trying to reconnect). */
static int process_async_message(AgentConn *conn, VmInstance *vm, SOCKET s, const char *buf)
{
    int hdr;
    if (strcmp(buf, "heartbeat") == 0) {
        vm->last_heartbeat = GetTickCount64();
    } else if (!strcmp(buf, USB_EJECT_CAPABILITY)) {
        InterlockedExchange(&vm->usb_eject_supported, TRUE);
    } else if (!strncmp(buf, USB_REPORT, sizeof(USB_REPORT) - 1)) {
        if (vm->usb_eject_supported && conn->usb_pending < ASB_USB_PORTS && strlen(buf) == USB_REPORT_SIZE - 1)
            memcpy(conn->usb_reports[conn->usb_pending++], buf, USB_REPORT_SIZE);
    } else if (strcmp(buf, "os_shutdown") == 0) {
        ui_log(L"Guest OS shutting down for \"%s\".", vm->name);
        vm->agent_online = FALSE;
        vm->idd_ready = FALSE;
        vm->shutdown_requested = TRUE;
        vm->shutdown_time = GetTickCount64();
        notify_agent_status(vm);
        return 1;
    } else if (strcmp(buf, "service_stopping") == 0) {
        ui_log(L"Agent service stopped in \"%s\".", vm->name);
        return 2;
    } else if (strncmp(buf, "gpu_copy_progress:", 18) == 0) {
        ui_log(L"GPU copy progress for \"%s\": %S", vm->name, buf + 18);
    } else if (strncmp(buf, "gpu_copy_done:", 14) == 0) {
        if (conn->shim_delivery.requested) {
            DWORD copied;
            if (sscanf_s(buf + 14, "%lu", &copied) == 1)
                gpu_confirm_shim_delivery(&conn->shim_delivery, copied);
            conn->shim_delivery.requested = 0;
        }
        ui_log(L"GPU copy complete for \"%s\" (%S files).", vm->name, buf + 14);
    } else if (strncmp(buf, "gpu_copy_error:", 15) == 0) {
        conn->shim_delivery.requested = 0;
        ui_log(L"GPU copy error for \"%s\": %S", vm->name, buf + 15);
    } else if (strncmp(buf, "gpu_device_status:", 18) == 0) {
        ui_log(L"[%s] GPU: %S", vm->name, buf + 18);
    } else if (strcmp(buf, "gpu_device_ok") == 0) {
        ui_log(L"[%s] GPU device recovered successfully.", vm->name);
    } else if (strncmp(buf, "gpu_device_failed:", 18) == 0) {
        ui_log(L"[%s] GPU device still failing (problem %S).", vm->name, buf + 18);
    } else if (strncmp(buf, "sas:", 4) == 0) {
        InterlockedExchange(&vm->sas_supported, !strcmp(buf + 4, "supported"));
        asb_events_changed();
    } else if (strcmp(buf, "disk_resize:supported") == 0) {
        BOOL changed = !InterlockedExchange(&vm->disk_resize_supported, TRUE);
        if (changed || vm->state_save_pending) vm_save_state_json(vm);
        if (changed) asb_events_changed();
    } else if (strncmp(buf, "agent_version:", sizeof("agent_version:") - 1) == 0) {
        uint32_t version = asb_agent_version_parse(buf + sizeof("agent_version:") - 1);
        if (version) {
            BOOL changed = InterlockedExchange(&vm->agent_version, (LONG)version) != (LONG)version;
            if (changed || vm->state_save_pending) vm_save_state_json(vm);
            if (changed) asb_events_changed();
        }
    } else if (strcmp(buf, ASB_FILES_CAPABILITY) == 0) {
        if (asb_file_set_supported(vm->unique_id, &vm->runtime_id, TRUE)) asb_events_changed();
    } else if (display_hdr_parse(buf, &hdr)) {
        InterlockedExchange(&vm->display_hdr_state, hdr + 1);
        asb_events_changed();
    } else if (!strncmp(buf, "display_monitor:", 16)) {
        const char *value = buf + 16;
        LONG state = !strcmp(value, "enabled") ? 1 : !strcmp(value, "disabled") ? 2 : 0;
        InterlockedExchange(&vm->display_monitor_state, state);
        asb_events_changed();
    } else if (strncmp(buf, "idd_status:", 11) == 0) {
        /* Latch display readiness from the guest's own driver-state report
           ("running" via devcon). This is the non-destructive readiness
           signal -- it never touches the frame channel, so polling it can't
           steal the single consumer slot or blank the display. asb_vm_idd_ready
           gates display-open on it. */
        vm->idd_ready = (strcmp(buf + 11, "ok") == 0);
        ui_log(L"[%s] IDD driver: %S", vm->name, buf + 11);
        asb_events_changed();
    } else if (strncmp(buf, "hyperv_video:", 13) == 0) {
        ui_log(L"[%s] Hyper-V Video: %S", vm->name, buf + 13);
        /* NULL-guard like notify_agent_status: headless never sets the HWND,
           and PostMessageW(NULL, ...) would queue thread messages on this
           never-pumped agent thread. */
        vm->hyperv_video_off = strcmp(buf + 13, "disabled") == 0;
        asb_events_changed();
        if (g_agent_hwnd && vm->hyperv_video_off)
            PostMessageW(g_agent_hwnd, WM_VM_HYPERV_VIDEO_OFF, 0, (LPARAM)vm->unique_id);
    } else if (strncmp(buf, "displays:", 9) == 0) {
        ui_log(L"[%s] Displays: %S", vm->name, buf + 9);
    } else if (strncmp(buf, "log:", 4) == 0) {
        ui_log(L"[%s] %S", vm->name, buf + 4);
    } else if (strcmp(buf, "gpu_query") == 0) {
        if (!send_gpu_shares(conn, s, vm)) shutdown(s, SD_BOTH);
    } else if (strcmp(buf, "ssh_ready") == 0) {
        vm->ssh_state = 2;
        vm_ssh_proxy_start(vm);
        ui_log(L"SSH ready for \"%s\".", vm->name);
        vm_agent_send_deploy_key(s, vm);   /* deploy the AppSandbox key now SSH is up */
        notify_agent_status(vm);
    } else if (strcmp(buf, "ssh_key_deployed") == 0) {
        vm->ssh_key_deployed = TRUE;
        ui_log(L"SSH key deployed for \"%s\".", vm->name);
        notify_agent_status(vm);
    } else if (strcmp(buf, "ssh_key_failed") == 0) {
        ui_log(L"SSH key deploy FAILED for \"%s\".", vm->name);
        notify_agent_status(vm);
    } else if (strcmp(buf, "ssh_failed") == 0) {
        vm->ssh_state = 3;
        ui_log(L"SSH install failed for \"%s\".", vm->name);
        notify_agent_status(vm);
    } else if (strcmp(buf, "ssh_installing") == 0) {
        vm->ssh_state = 1;
        ui_log(L"SSH installing for \"%s\"...", vm->name);
        notify_agent_status(vm);
    }
    return 0;
}

/* Send a tagged command and wait for the tagged response.
   Processes any interleaved async messages while waiting.
   Returns: response length on success, 0 on close, -1 on error. */
static int send_tagged_cmd(SOCKET s, AgentConn *conn, VmInstance *vm,
                           const char *cmd, char *rsp, int rsp_size)
{
    char tagged[512];
    char prefix[32];
    int pfx_len, n;

    conn->cmd_seq++;
    sprintf_s(tagged, sizeof(tagged), "%u:%s", conn->cmd_seq, cmd);
    sprintf_s(prefix, sizeof(prefix), "%u:", conn->cmd_seq);
    pfx_len = (int)strlen(prefix);

    if (send_line(s, tagged, FALSE) <= 0) return -1;

    for (;;) {
        n = recv_line(s, rsp, rsp_size);
        if (n <= 0) return n;

        if (strncmp(rsp, prefix, pfx_len) == 0) {
            /* Tagged response - strip prefix */
            memmove(rsp, rsp + pfx_len, strlen(rsp + pfx_len) + 1);
            return (int)strlen(rsp);
        }

        /* Untagged = async message, process inline */
        process_async_message(conn, vm, s, rsp);
    }
}

/* ---- Persistent connection thread ---- */

static DWORD WINAPI agent_thread_proc(LPVOID param)
{
    AgentConn *conn = (AgentConn *)param;
    VmInstance *vm;

    /* Resolve VM by stable ID each iteration. If asb_find_vm_by_id
       returns NULL the VM has been deleted (slot reclaimed) -- exit
       cleanly. Pointer freshness is now guaranteed for the body of
       each iteration; we never stash a stale &g_vms[idx]. */
    while (!conn->stop && (vm = asb_find_vm_by_id(conn->vm_id)) != NULL) {
        char buf[256];
        char watch[USB_WATCH_SIZE] = {0};
        int n;
        SOCKET s;

        /* Try to connect */
        s = connect_to_agent(vm, 3000);
        if (s == INVALID_SOCKET) {
            /* Retry in 3 seconds, checking stop flag each second */
            int wait;
            for (wait = 0; wait < 3000 && !conn->stop; wait += 500)
                Sleep(500);
            continue;
        }

        conn->sock = s;

        /* Wait for hello from agent */
        n = recv_line(s, buf, sizeof(buf));
        if (n <= 0 || strcmp(buf, "hello") != 0) {
            closesocket(s);
            conn->sock = INVALID_SOCKET;
            continue;
        }

        BOOL state_changed = InterlockedExchange(&vm->agent_version, 0) != 0;
        if (InterlockedExchange(&vm->disk_resize_supported, FALSE)) state_changed = TRUE;
        conn->shim_delivery.requested = 0;
        asb_file_set_supported(vm->unique_id, &vm->runtime_id, FALSE);
        InterlockedExchange(&vm->display_hdr_state, 0);
        InterlockedExchange(&vm->display_monitor_state, 0);
        InterlockedExchange(&vm->usb_eject_supported, FALSE);
        conn->usb_pending = 0;
        vm->agent_online = TRUE;
        InterlockedExchange(&vm->sas_supported, 0);
        vm->idd_ready = FALSE;   /* re-evaluated by the agent's idd_status, sent right after hello */
        vm->shutdown_requested = FALSE;
        vm->last_heartbeat = GetTickCount64();
        ui_log(L"Agent online for \"%s\".", vm->name);

        /* Mark install complete on first agent connection */
        if (!vm->install_complete && !vm->is_template) {
            vm->install_complete = TRUE;
            state_changed = TRUE;
            ui_log(L"Install complete for \"%s\".", vm->name);
        }
        if (state_changed || vm->state_save_pending) vm_save_state_json(vm);

        /* Send NAT IP to agent (only for NAT mode). Gateway is the chosen
           subnet's .1; prefix length is always /24 for our NAT. */
        if (vm->network_mode == NET_NAT && vm->nat_ip[0] != '\0') {
            char ip_cmd[64];
            sprintf_s(ip_cmd, sizeof(ip_cmd), "set_ip:%s/24:%s.1",
                       vm->nat_ip, hcn_nat_subnet_base());
            n = send_tagged_cmd(s, conn, vm, ip_cmd, buf, sizeof(buf));
            if (n <= 0) goto disconnected;
            ui_log(L"NAT IP config for \"%s\": %S", vm->name, buf);
        }

        if (!send_gpu_shares(conn, s, vm)) goto disconnected;

        /* Request SSH install/enable if configured */
        if (vm->ssh_enabled) {
            n = send_tagged_cmd(s, conn, vm, "ssh_enable", buf, sizeof(buf));
            if (n <= 0) goto disconnected;
            if (strcmp(buf, "ssh_ready") == 0) {
                vm->ssh_state = 2;
                vm_ssh_proxy_start(vm);
                ui_log(L"SSH ready for \"%s\".", vm->name);
                vm_agent_send_deploy_key(s, vm);   /* deploy the AppSandbox key now SSH is up */
            } else if (strcmp(buf, "ssh_installing") == 0) {
                vm->ssh_state = 1;
                ui_log(L"SSH installing for \"%s\"...", vm->name);
            } else if (strcmp(buf, "ssh_failed") == 0) {
                vm->ssh_state = 3;
                ui_log(L"SSH install failed for \"%s\".", vm->name);
            }
        }

        /* Notify UI - agent online + SSH state are all set now */
        notify_agent_status(vm);

        /* Connected - read loop */
        while (!conn->stop) {
            fd_set rfds;
            struct timeval tv;
            int ret;

            /* Check for pending command first */
            if (InterlockedCompareExchange(&conn->cmd_pending, FALSE, FALSE)) {
                if (send_tagged_cmd(s, conn, vm, conn->cmd, conn->rsp, sizeof(conn->rsp)) <= 0)
                    goto disconnected;
                SetEvent(conn->cmd_done);
                InterlockedExchange(&conn->cmd_pending, FALSE);
                continue;
            }
            if (InterlockedCompareExchange(&conn->shutdown_pending, FALSE, FALSE)) {
                if (send_tagged_cmd(s, conn, vm, "shutdown", buf, sizeof(buf)) <= 0)
                    goto disconnected;
                InterlockedExchange(&conn->shutdown_pending, FALSE);
                continue;
            }

            if (vm->usb_eject_supported && TryAcquireSRWLockShared(&vm->usb_lock)) {
                BOOL changed = vm->usb && !vm->shutdown_requested &&
                    usb_controller_agent(vm->usb, watch, buf, conn->usb_reports, &conn->usb_pending);
                ReleaseSRWLockShared(&vm->usb_lock);
                if (changed && send_line(s, buf, TRUE) <= 0) break;
            }

            /* Wait for data with 200ms timeout */
            FD_ZERO(&rfds);
            FD_SET(s, &rfds);
            tv.tv_sec = 0;
            tv.tv_usec = 200000;

            ret = select(0, &rfds, NULL, NULL, &tv);
            if (ret < 0) break;
            if (ret == 0) continue; /* timeout - loop back to check cmd_pending/stop */

            n = recv_line(s, buf, sizeof(buf));
            if (n <= 0) break; /* connection lost */

            { int rc = process_async_message(conn, vm, s, buf);
              if (rc == 1 || rc == 2) break;   /* os_shutdown or service_stopping - reconnect loop will retry */
            }
        }

        disconnected:
        /* Connection lost */
        vm->agent_online = FALSE;
        InterlockedExchange(&vm->usb_eject_supported, FALSE);
        InterlockedExchange(&conn->shutdown_pending, FALSE);
        asb_file_set_supported(vm->unique_id, &vm->runtime_id, FALSE);
        InterlockedExchange(&vm->display_monitor_state, 0);
        InterlockedExchange(&vm->display_hdr_state, 0);
        InterlockedExchange(&vm->sas_supported, 0);
        vm->idd_ready = FALSE;
        /* Atomically claim the socket so we never double-close a handle that
           vm_agent_stop() may have already closed (and whose value could have
           been recycled by another socket()/accept()). */
        {
            SOCKET old = (SOCKET)InterlockedExchangePointer(
                (PVOID volatile *)&conn->sock, (PVOID)INVALID_SOCKET);
            if (old != INVALID_SOCKET)
                closesocket(old);
        }
        ui_log(L"Agent offline for \"%s\".", vm->name);
        notify_agent_status(vm);

        /* Wake up any blocked command sender */
        if (InterlockedCompareExchange(&conn->cmd_pending, FALSE, FALSE)) {
            conn->rsp[0] = '\0';
            SetEvent(conn->cmd_done);
            InterlockedExchange(&conn->cmd_pending, FALSE);
        }

        /* Don't reconnect if the VM is no longer running */
        if (!vm->running)
            break;
    }

    return 0;
}

/* ---- Public API ---- */

void vm_agent_start(VmInstance *instance)
{
    AgentConn *conn;
    WSADATA wsa;

    if (!g_wsa_init) {
        WSAStartup(MAKEWORD(2, 2), &wsa);
        g_wsa_init = TRUE;
    }

    /* Already running? */
    conn = find_conn(instance);
    if (conn && conn->thread) return;

    conn = alloc_conn(instance);
    if (!conn) {
        ui_log(L"Agent: too many connections");
        return;
    }

    conn->stop = FALSE;
    conn->thread = CreateThread(NULL, 0, agent_thread_proc, conn, 0, NULL);
}

void vm_agent_stop(VmInstance *instance)
{
    AgentConn *conn = find_conn(instance);
    if (!conn) return;

    conn->stop = TRUE;

    /* Unblock recv/select by closing the socket. Atomically claim it so we
       never double-close a handle the agent thread may close concurrently at
       its disconnected: label (a recycled value could close a live unrelated
       socket). */
    {
        SOCKET old = (SOCKET)InterlockedExchangePointer(
            (PVOID volatile *)&conn->sock, (PVOID)INVALID_SOCKET);
        if (old != INVALID_SOCKET)
            closesocket(old);
    }

    if (conn->thread) {
        WaitForSingleObject(conn->thread, 5000);
    }

    instance->agent_online = FALSE;
    instance->idd_ready = FALSE;
    free_conn(conn);
    notify_agent_status(instance);
}

BOOL vm_agent_send(VmInstance *instance, const char *command,
                   char *response, int response_max, DWORD timeout_ms)
{
    AgentConn *conn = find_conn(instance);
    BOOL ok;

    if (!conn || !instance->agent_online) {
        ui_log(L"Agent: not connected to \"%s\"", instance->name);
        return FALSE;
    }

    if (!timeout_ms && !strcmp(command, "shutdown")) {
        InterlockedExchange(&conn->shutdown_pending, TRUE);
        return TRUE;
    }
    if (!TryAcquireSRWLockExclusive(&conn->cmd_lock)) return FALSE;
    if (InterlockedCompareExchange(&conn->cmd_pending, FALSE, FALSE) ||
        InterlockedCompareExchange(&conn->shutdown_pending, FALSE, FALSE)) {
        ReleaseSRWLockExclusive(&conn->cmd_lock);
        return FALSE;
    }
    ResetEvent(conn->cmd_done);
    strcpy_s(conn->cmd, sizeof(conn->cmd), command);
    InterlockedExchange(&conn->cmd_pending, TRUE);

    /* timeout_ms == 0  =>  FIRE-AND-FORGET. Used for shutdown/restart, which ride
       the guest powering off: the agent replies "ok" then kills itself, so there
       is no reliable synchronous reply to wait for. The connection thread sends
       the queued command and consumes the (ignored) reply on its OWN read loop;
       we return immediately, so we never block the single-threaded HTTP request
       loop / the GUI thread. Delivery is confirmed by the HCS SystemExited
       monitor, not by this reply. */
    if (timeout_ms == 0) {
        ReleaseSRWLockExclusive(&conn->cmd_lock);
        return TRUE;
    }

    /* Otherwise wait up to timeout_ms for the agent's tagged reply (idd_connect
       expects a prompt "ok"). A real disconnect unblocks us: agent_thread_proc
       SetEvent()s cmd_done with an empty rsp on recv<=0, so we return FALSE. */
    if (WaitForSingleObject(conn->cmd_done, timeout_ms) != WAIT_OBJECT_0) {
        ui_log(L"Agent: command \"%S\" timed out", command);
        ReleaseSRWLockExclusive(&conn->cmd_lock);
        return FALSE;
    }

    if (response && response_max > 0)
        strncpy_s(response, response_max, conn->rsp, _TRUNCATE);

    ok = (strcmp(conn->rsp, "ok") == 0);
    ui_log(L"Agent: %S -> %S", command, conn->rsp);
    ReleaseSRWLockExclusive(&conn->cmd_lock);
    return ok;
}

BOOL vm_agent_shutdown(VmInstance *instance)
{
    return vm_agent_send(instance, "shutdown", NULL, 0, 0);   /* 0 = fire-and-forget */
}

BOOL vm_agent_restart(VmInstance *instance)
{
    return vm_agent_send(instance, "restart", NULL, 0, 0);   /* 0 = fire-and-forget */
}

BOOL vm_agent_ping(VmInstance *instance)
{
    return vm_agent_send(instance, "ping", NULL, 0, 5000);
}
