/*
 * vm_gamepad.c -- Host-side Xbox controller passthrough for AppSandbox.
 *
 * Architecture (the same one Sunshine uses for its ViGEmBus gamepad
 * backend, adapted to the VM boundary):
 *   host XInput poll -> GamepadPacket over AF_HYPERV (ASB_CH_GAMEPAD)
 *                    -> guest appsandbox-gamepad.exe
 *                    -> ViGEmBus virtual Xbox 360 controller
 *                    -> games in the VM see a real XInput gamepad.
 *
 * Force feedback runs the other way over the same socket: a game in the VM
 * rumbles the virtual pad (XInputSetState), ViGEmBus notifies the guest
 * agent, which sends a GAMEPAD_RUMBLE packet back; this module applies it
 * to the physical controller with XInputSetState (and zeroes the motors on
 * disconnect/VM stop so the pad never keeps rumbling).
 *
 * HCS (the layer WSL2/Windows Sandbox also use) has no USB passthrough, so
 * the guest has no USB bus to forward a controller to; input is a
 * paravirtual channel by design. Keyboard/mouse ride ASB_CH_INPUT; this
 * module adds the gamepad equivalent on ASB_CH_GAMEPAD (service port 10).
 *
 * The pump mirrors vm_agent.c: a fixed table of per-VM connections keyed by
 * stable unique_id, one background thread per VM, and atomic socket claims
 * so stop() never double-closes a handle the thread is using.
 */

#include <winsock2.h>
#include <windows.h>
#include <xinput.h>
#include "../core/protocol.h"
#include "hcs_vm.h"
#include "asb_core.h"
#include "ui.h"
#include "vm_gamepad.h"

#pragma comment(lib, "ws2_32.lib")

/* AF_HYPERV definitions (PC backend), matching asb_display.c / asb_transport.c */
#define AF_HYPERV 34
#define HV_PROTOCOL_RAW 1
typedef struct _SOCKADDR_HV {
    ADDRESS_FAMILY Family;
    USHORT         Reserved;
    GUID           VmId;
    GUID           ServiceId;
} SOCKADDR_HV;

/* Gamepad service port = ASB_CH_GAMEPAD (tools/transport/asb_transport.h).
 * The host side uses raw AF_HYPERV like asb_display.c/vm_agent.c, so the
 * channel number is mirrored here rather than included. */
#define GAMEPAD_SERVICE_PORT 10

/* ---- Per-VM pump state ---- */

typedef struct GamepadConn {
    /* Stable VM identifier; survives g_vms[] compaction. The actual
       VmInstance* is resolved via asb_find_vm_by_id() at each use
       (same pattern as AgentConn in vm_agent.c). */
    UINT64         vm_id;
    HANDLE         thread;
    SOCKET         sock;
    volatile BOOL  stop;
} GamepadConn;

#define MAX_GAMEPAD_PUMPS 16
static GamepadConn g_gamepads[MAX_GAMEPAD_PUMPS];
static BOOL        g_wsa_init = FALSE;

static GamepadConn *find_gamepad_conn(VmInstance *vm)
{
    int i;
    if (!vm || vm->unique_id == 0) return NULL;
    for (i = 0; i < MAX_GAMEPAD_PUMPS; i++)
        if (g_gamepads[i].vm_id == vm->unique_id)
            return &g_gamepads[i];
    return NULL;
}

static GamepadConn *alloc_gamepad_conn(VmInstance *vm)
{
    int i;
    if (!vm || vm->unique_id == 0) return NULL;
    for (i = 0; i < MAX_GAMEPAD_PUMPS; i++) {
        if (g_gamepads[i].vm_id == 0) {
            memset(&g_gamepads[i], 0, sizeof(GamepadConn));
            g_gamepads[i].vm_id = vm->unique_id;
            g_gamepads[i].sock = INVALID_SOCKET;
            return &g_gamepads[i];
        }
    }
    return NULL;
}

static void free_gamepad_conn(GamepadConn *conn)
{
    if (conn->thread) CloseHandle(conn->thread);
    memset(conn, 0, sizeof(GamepadConn));
    conn->sock = INVALID_SOCKET;
}

/* ---- Socket helpers (mirroring asb_display.c) ---- */

static BOOL recv_exact(SOCKET s, void *buf, int len)
{
    char *p = (char *)buf;
    int remaining = len;
    while (remaining > 0) {
        int n = recv(s, p, remaining, 0);
        if (n <= 0) return FALSE;
        p += n;
        remaining -= n;
    }
    return TRUE;
}

static SOCKET connect_hv_service(const GUID *vm_runtime_id, const GUID *service_guid, int timeout_ms)
{
    SOCKET s;
    SOCKADDR_HV addr;
    u_long nonblock;
    fd_set wfds, efds;
    struct timeval tv;
    DWORD sock_timeout;
    static const GUID zero_guid = {0};

    if (memcmp(vm_runtime_id, &zero_guid, sizeof(GUID)) == 0)
        return INVALID_SOCKET;

    s = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    nonblock = 1;
    ioctlsocket(s, FIONBIO, &nonblock);

    memset(&addr, 0, sizeof(addr));
    addr.Family    = AF_HYPERV;
    addr.VmId      = *vm_runtime_id;
    addr.ServiceId = *service_guid;

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            closesocket(s);
            return INVALID_SOCKET;
        }
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(s, &wfds);
        FD_SET(s, &efds);
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        if (select(0, NULL, &wfds, &efds, &tv) <= 0 || FD_ISSET(s, &efds)) {
            closesocket(s);
            return INVALID_SOCKET;
        }
    }

    nonblock = 0;
    ioctlsocket(s, FIONBIO, &nonblock);
    sock_timeout = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&sock_timeout, sizeof(sock_timeout));

    return s;
}

/* ---- XInput (dynamically loaded; no link-time dependency) ---- */

typedef DWORD (WINAPI *PF_XINPUT_GET_STATE)(DWORD dwUserIndex, XINPUT_STATE *pState);
typedef DWORD (WINAPI *PF_XINPUT_GET_CAPABILITIES)(DWORD dwUserIndex, DWORD dwFlags,
                                                   XINPUT_CAPABILITIES *pCapabilities);
typedef DWORD (WINAPI *PF_XINPUT_SET_STATE)(DWORD dwUserIndex, XINPUT_VIBRATION *pVibration);

static HMODULE                    g_xinput = NULL;
static PF_XINPUT_GET_STATE        g_xinput_get_state = NULL;
static PF_XINPUT_GET_CAPABILITIES g_xinput_get_caps = NULL;
static PF_XINPUT_SET_STATE        g_xinput_set_state = NULL;
static BOOL                       g_xinput_tried = FALSE;

static BOOL xinput_init(void)
{
    if (g_xinput_get_state) return TRUE;
    if (g_xinput_tried) return FALSE;
    g_xinput_tried = TRUE;

    /* xinput1_4.dll ships with Windows 10+ (the XInput 1.4 API set); the
       app requires Windows 11, so a missing DLL means a broken install. */
    g_xinput = LoadLibraryW(L"xinput1_4.dll");
    if (!g_xinput) {
        ui_log(L"Gamepad: xinput1_4.dll could not be loaded (error %lu); controller passthrough disabled.",
               GetLastError());
        return FALSE;
    }
    g_xinput_get_state = (PF_XINPUT_GET_STATE)GetProcAddress(g_xinput, "XInputGetState");
    g_xinput_get_caps  = (PF_XINPUT_GET_CAPABILITIES)GetProcAddress(g_xinput, "XInputGetCapabilities");
    /* Rumble (force feedback) back to the physical pad. Optional: if the
     * export is missing (it never is on Windows 10+), input passthrough
     * still works and rumble is just skipped. */
    g_xinput_set_state = (PF_XINPUT_SET_STATE)GetProcAddress(g_xinput, "XInputSetState");
    if (!g_xinput_get_state) {
        ui_log(L"Gamepad: XInputGetState not found in xinput1_4.dll; controller passthrough disabled.");
        return FALSE;
    }
    return TRUE;
}

/* ---- Pump thread ---- */

typedef struct {
    BOOL         present;     /* controller currently connected in this slot */
    XINPUT_STATE last;        /* last state sent to the guest */
    ULONGLONG    last_sent;   /* GetTickCount64 of the last send (heartbeat) */
    UINT32       seq;         /* per-slot monotonic packet counter */
} GpSlot;

/* Atomically claim and close the current socket. Called when the connection
 * is dead (send/recv failure) or on stop, so no handle is ever double-closed
 * (a recycled value could close a live unrelated socket). Same discipline as
 * vm_agent_stop. */
static void gp_drop_socket(GamepadConn *conn)
{
    SOCKET old = (SOCKET)InterlockedExchangePointer(
        (PVOID volatile *)&conn->sock, (PVOID)INVALID_SOCKET);
    if (old != INVALID_SOCKET) closesocket(old);
}

/* Send one packet. Returns FALSE when the connection is dead; the socket is
 * atomically claimed here so stop() can never double-close it. */
static BOOL gp_send(GamepadConn *conn, const GamepadPacket *pkt)
{
    SOCKET s = conn->sock;
    if (s == INVALID_SOCKET) return FALSE;
    if (send(s, (const char *)pkt, (int)sizeof(*pkt), 0) == SOCKET_ERROR) {
        gp_drop_socket(conn);
        return FALSE;
    }
    return TRUE;
}

static void gp_fill_state(GamepadPacket *pkt, UINT32 slot, const XINPUT_STATE *st, UINT32 seq)
{
    ZeroMemory(pkt, sizeof(*pkt));
    pkt->magic         = GAMEPAD_MAGIC;
    pkt->type          = GAMEPAD_STATE;
    pkt->slot          = slot;
    pkt->buttons       = st->Gamepad.wButtons;
    pkt->trigger_left  = st->Gamepad.bLeftTrigger;
    pkt->trigger_right = st->Gamepad.bRightTrigger;
    pkt->thumb_lx      = st->Gamepad.sThumbLX;
    pkt->thumb_ly      = st->Gamepad.sThumbLY;
    pkt->thumb_rx      = st->Gamepad.sThumbRX;
    pkt->thumb_ry      = st->Gamepad.sThumbRY;
    pkt->seq           = seq;
    pkt->version       = GAMEPAD_VERSION;
}

/* Stop the physical pads' motors (connection lost, VM stopped, slot gone),
 * so a controller never keeps rumbling after its VM goes away. */
static void gp_zero_rumble(const GpSlot *slots)
{
    int slot;
    if (!g_xinput_set_state) return;
    for (slot = 0; slot < GAMEPAD_SLOTS; slot++) {
        if (slots[slot].present) {
            XINPUT_VIBRATION vib;
            ZeroMemory(&vib, sizeof(vib));
            g_xinput_set_state((DWORD)slot, &vib);
        }
    }
}

static DWORD WINAPI gamepad_thread_proc(LPVOID param)
{
    GamepadConn *conn = (GamepadConn *)param;
    VmInstance  *vm0  = asb_find_vm_by_id(conn->vm_id);
    GpSlot       slots[GAMEPAD_SLOTS];
    char         rxbuf[512];   /* guest->host packet accumulator */
    int          rxlen = 0;

    if (!vm0) return 0;

    ZeroMemory(slots, sizeof(slots));
    if (!xinput_init()) {
        /* No XInput on this host: nothing to stream. Exit quietly; a later
           start() retries the load. */
        ui_log(L"Gamepad: XInput unavailable for \"%s\"; passthrough idle.", vm0->name);
        return 0;
    }

    while (!conn->stop) {
        VmInstance *vm = asb_find_vm_by_id(conn->vm_id);
        int slot;
        BOOL dead = FALSE;

        if (!vm || !vm->running) break;

        /* (Re)connect to the guest gamepad agent. */
        if (conn->sock == INVALID_SOCKET) {
            GUID svc, rid;
            SOCKET s;
            UINT32 ready = 0;
            static const GUID zero_guid = {0};

            if (memcmp(&vm->runtime_id, &zero_guid, sizeof(GUID)) != 0) {
                rid = vm->runtime_id;
            } else if (hcs_find_runtime_id(vm->name, &rid)) {
                vm->runtime_id = rid;
            } else {
                Sleep(1000);
                continue;
            }

            hcs_service_guid(vm->os_type, GAMEPAD_SERVICE_PORT, &svc);
            s = connect_hv_service(&rid, &svc, 1000);
            if (s == INVALID_SOCKET) { Sleep(1000); continue; }

            /* Wait for the guest's GRDY greeting (mirrors the input channel). */
            if (!recv_exact(s, &ready, sizeof(ready)) || ready != GAMEPAD_READY_MAGIC) {
                closesocket(s);
                Sleep(1000);
                continue;
            }
            {
                DWORD timeout = 5000;
                setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char *)&timeout, sizeof(timeout));
            }
            conn->sock = s;
            ZeroMemory(slots, sizeof(slots));   /* fresh guest session: resend full state */
            rxlen = 0;                          /* fresh receive accumulator */
            ui_log(L"Gamepad: connected to the guest gamepad agent for \"%s\".", vm->name);
        }

        /* Drain guest->host packets (rumble). The socket stays blocking for
         * sends (SO_SNDTIMEO bounds them); a zero-timeout select() makes
         * this drain per-call non-blocking so the ~125 Hz poll loop is
         * never stalled. (Windows sockets have no MSG_DONTWAIT.) */
        {
            for (;;) {
                fd_set rfds;
                struct timeval tv;
                int n;

                FD_ZERO(&rfds);
                FD_SET(conn->sock, &rfds);
                tv.tv_sec  = 0;
                tv.tv_usec = 0;
                if (select(0, &rfds, NULL, NULL, &tv) <= 0) break;  /* idle or error */

                n = recv(conn->sock, rxbuf + rxlen, (int)sizeof(rxbuf) - rxlen, 0);
                if (n == SOCKET_ERROR) {
                    if (WSAGetLastError() == WSAEWOULDBLOCK) break;  /* raced; idle */
                    dead = TRUE;
                    break;
                }
                if (n == 0) { dead = TRUE; break; }  /* guest closed */
                rxlen += n;
                while (rxlen >= (int)sizeof(GamepadPacket)) {
                    GamepadPacket gp;
                    memcpy(&gp, rxbuf, sizeof(gp));
                    memmove(rxbuf, rxbuf + sizeof(gp), rxlen - (int)sizeof(gp));
                    rxlen -= (int)sizeof(gp);
                    if (gp.magic != GAMEPAD_MAGIC || gp.version != GAMEPAD_VERSION)
                        continue;
                    if (gp.type != GAMEPAD_RUMBLE || gp.slot >= GAMEPAD_SLOTS)
                        continue;
                    if (!g_xinput_set_state || !slots[gp.slot].present)
                        continue;   /* no XInputSetState, or no physical pad in this slot */
                    {
                        /* buttons carries the packed 0-65535 motor speeds
                         * (see protocol.h); XInputSetState drives the pad. */
                        XINPUT_VIBRATION vib;
                        vib.wLeftMotorSpeed  = (WORD)(gp.buttons & 0xFFFFu);
                        vib.wRightMotorSpeed = (WORD)(gp.buttons >> 16);
                        g_xinput_set_state(gp.slot, &vib);
                    }
                }
            }
            if (dead) gp_drop_socket(conn);   /* claim/close so the next tick reconnects */
        }

        /* Poll XInput and stream state changes (+ a 250 ms heartbeat so a
           lost guest-side update self-heals). */
        {
            ULONGLONG now = GetTickCount64();
            for (slot = 0; slot < GAMEPAD_SLOTS && !dead; slot++) {
                XINPUT_STATE st;
                DWORD rc;

                ZeroMemory(&st, sizeof(st));
                rc = g_xinput_get_state((DWORD)slot, &st);

                if (rc == ERROR_DEVICE_NOT_CONNECTED) {
                    if (slots[slot].present) {
                        GamepadPacket pkt;
                        slots[slot].present = FALSE;
                        ZeroMemory(&pkt, sizeof(pkt));
                        pkt.magic   = GAMEPAD_MAGIC;
                        pkt.type    = GAMEPAD_UNPLUG;
                        pkt.slot    = (UINT32)slot;
                        pkt.seq     = ++slots[slot].seq;
                        pkt.version = GAMEPAD_VERSION;
                        if (!gp_send(conn, &pkt)) { dead = TRUE; break; }
                        ui_log(L"Gamepad: controller in slot %d unplugged.", slot);
                    }
                    continue;
                }
                if (rc != ERROR_SUCCESS) continue;

                if (!slots[slot].present) {
                    XINPUT_CAPABILITIES caps;
                    ZeroMemory(&caps, sizeof(caps));
                    /* Filter out XInput devices that are not gamepads (some
                       headsets/peripherals register XInput endpoints). If the
                       caps query fails for any other reason, stream anyway. */
                    if (g_xinput_get_caps &&
                        g_xinput_get_caps((DWORD)slot, XINPUT_FLAG_GAMEPAD, &caps) == ERROR_SUCCESS &&
                        caps.Type != XINPUT_DEVTYPE_GAMEPAD)
                        continue;
                    slots[slot].present = TRUE;
                    slots[slot].last    = st;
                    ui_log(L"Gamepad: controller in slot %d connected.", slot);
                } else if (memcmp(&st.Gamepad, &slots[slot].last.Gamepad, sizeof(XINPUT_GAMEPAD)) == 0 &&
                           now - slots[slot].last_sent < 250) {
                    continue;   /* unchanged; heartbeat not due yet */
                }

                slots[slot].last      = st;
                slots[slot].last_sent = now;
                {
                    GamepadPacket pkt;
                    gp_fill_state(&pkt, (UINT32)slot, &st, ++slots[slot].seq);
                    if (!gp_send(conn, &pkt)) { dead = TRUE; break; }
                }
            }
        }

        if (dead) {
            /* Socket already claimed/closed by gp_send or the drain path;
             * reconnect next tick. Stop the pads first: the guest drops its
             * virtual devices when this connection dies, so nothing will
             * command rumble anymore. */
            gp_zero_rumble(slots);
            ZeroMemory(slots, sizeof(slots));
            rxlen = 0;
            continue;
        }
        Sleep(8);   /* ~125 Hz poll */
    }

    gp_zero_rumble(slots);
    gp_drop_socket(conn);
    return 0;
}

/* ---- Public API ---- */

void vm_gamepad_start(VmInstance *instance)
{
    GamepadConn *conn;
    WSADATA wsa;

    if (!instance || instance->is_template) return;

    /* Windows guests only. appsandbox-gamepad.exe is a Windows agent, so
     * nothing listens on the gamepad channel in Linux guests; running the
     * pump there would retry a connect that can never succeed once per
     * second for the whole life of the VM. (Same Windows-only scoping as
     * the SSH port skip in hcs_build_vm_json.) */
    if (_wcsicmp(instance->os_type, L"Windows") != 0) return;

    if (!g_wsa_init) {
        WSAStartup(MAKEWORD(2, 2), &wsa);
        g_wsa_init = TRUE;
    }

    conn = find_gamepad_conn(instance);
    if (conn) {
        if (conn->thread && WaitForSingleObject(conn->thread, 0) != WAIT_OBJECT_0)
            return;                      /* pump already running */
        free_gamepad_conn(conn);         /* stale slot from a self-exited pump */
    }

    conn = alloc_gamepad_conn(instance);
    if (!conn) {
        ui_log(L"Gamepad: too many pumps");
        return;
    }

    conn->stop = FALSE;
    conn->sock = INVALID_SOCKET;
    conn->thread = CreateThread(NULL, 0, gamepad_thread_proc, conn, 0, NULL);
    if (!conn->thread)
        free_gamepad_conn(conn);
}

void vm_gamepad_stop(VmInstance *instance)
{
    GamepadConn *conn = find_gamepad_conn(instance);
    if (!conn) return;

    conn->stop = TRUE;

    /* Unblock a blocking send/recv by closing the socket. Atomically claim
       it so we never double-close a handle the pump thread may claim
       concurrently at its gp_send failure path (a recycled value could close
       a live unrelated socket). Same discipline as vm_agent_stop. */
    gp_drop_socket(conn);

    if (conn->thread) {
        WaitForSingleObject(conn->thread, 5000);
    }
    free_gamepad_conn(conn);
}