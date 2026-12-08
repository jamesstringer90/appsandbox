/*
 * appsandbox-gamepad.exe -- Virtual gamepad applier for AppSandbox.
 *
 * Spawned by the agent service (same pattern as appsandbox-input.exe).
 * Receives GamepadPacket state from the host over ASB_CH_GAMEPAD and applies
 * it to a virtual Xbox 360 controller via ViGEmBus (the vendored ViGEmClient
 * in vendor/vigem-client/), so games inside the guest see a real XInput
 * gamepad. This is the guest half of the same architecture Sunshine uses for
 * its ViGEmBus gamepad backend: state in, virtual device out.
 *
 * Force feedback runs the other way: when a game in the VM rumbles the
 * virtual pad (XInputSetState), ViGEmBus notifies the registered callback
 * below, which forwards the motor values to the host as GAMEPAD_RUMBLE
 * packets; the host applies them to the physical controller.
 *
 * ViGEmBus is installed into the guest during provisioning (the disk builder
 * downloads the production-signed ViGEmBus setup; see ensure_vigem_setup_cached
 * in src/backend_win/disk_util.c). If the bus driver is missing, this agent
 * keeps running and retries the connection every 10 seconds, so a manual
 * install takes effect without a reboot.
 *
 * Logs to C:\Windows\AppSandbox\gamepad.log (beside agent.log).
 */

#include "../transport/asb_transport.h"
#include "../../src/core/protocol.h"
#include <winsock2.h>   /* SO_SNDTIMEO for the rumble-callback sends; before windows.h */
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include "ViGEm/Client.h"

/* ---- Logging ---- */

static void gamepad_log(const char *fmt, ...)
{
    FILE *f;
    va_list ap;
    SYSTEMTIME st;

    if (fopen_s(&f, "C:\\Windows\\AppSandbox\\gamepad.log", "a") != 0 || !f)
        return;
    GetLocalTime(&st);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] ",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

/* ---- Transport I/O (mirroring appsandbox-input.c) ---- */

static int recv_full(AsbConn *c, void *buf, int len)
{
    int got = 0;
    while (got < len) {
        int n = asb_recv(c, (char *)buf + got, len - got);
        if (n <= 0)
            return n;   /* 0 = peer closed, <0 = error */
        got += n;
    }
    return got;
}

/* ---- ViGEm virtual controllers ----
 *
 * The bus client and the per-slot targets live in one process-lifetime
 * singleton (g_vigem) and are reused across host connections: a target is
 * unplugged when the host disconnects or a controller is unplugged (freeing
 * the guest's XInput slot) and re-added on the next state packet, but its
 * struct is never freed. That is deliberate -- see vigem_release_all() for
 * the full rationale (ViGEmClient's detached notification threads keep raw
 * pointers to these structs). The cost is a fixed constant: at most one
 * client plus four targets for the lifetime of the agent process, instead
 * of a small leak growing with every host reconnect.
 */

typedef struct {
    PVIGEM_TARGET target;   /* reused for the process lifetime; NULL until first use */
    BOOL          attached; /* currently plugged into the bus */
} VigemSlot;

typedef struct {
    PVIGEM_CLIENT client;               /* NULL until the bus connects */
    VigemSlot     slots[GAMEPAD_SLOTS]; /* one virtual Xbox 360 pad per host slot */
    ULONGLONG     next_retry;           /* GetTickCount64 of the next connect retry */
    BOOL          missing_logged;
} VigemState;

static VigemState g_vigem;   /* zero-initialized singleton; see above */

/* ---- Rumble (force feedback): guest -> host ----
 * When a game in the VM rumbles the virtual pad it calls XInputSetState;
 * ViGEmBus delivers the motor state to the notification callback registered
 * in vigem_apply_state(), which forwards it to the host over the same
 * gamepad socket as a GAMEPAD_RUMBLE packet; the host applies it to the
 * physical controller (src/backend_win/vm_gamepad.c).
 *
 * The callback runs on ViGEmClient's detached notification thread, so it
 * only ever touches process-lifetime memory: the g_rumble slots below and
 * the ViGEm targets/client, which are deliberately never freed (see
 * vigem_release_all). Each slot's critical section guards the connection
 * pointer: handle_conn() clears it (under the lock) before the socket is
 * closed, so a callback can never send on a dead connection.
 */
typedef struct {
    CRITICAL_SECTION lock;
    AsbConn         *conn;   /* NULL when no host connection; callback skips */
    UINT32           slot;
    UINT32           seq;    /* per-slot monotonic counter (diagnostics) */
} RumbleSlot;

static RumbleSlot g_rumble[GAMEPAD_SLOTS];
static BOOL       g_rumble_ready = FALSE;

static void rumble_init(void)
{
    int i;
    if (g_rumble_ready) return;
    for (i = 0; i < GAMEPAD_SLOTS; i++) {
        InitializeCriticalSection(&g_rumble[i].lock);
        g_rumble[i].slot = (UINT32)i;
    }
    g_rumble_ready = TRUE;
}

/* ViGEm notification callback: fires when a game changes the virtual pad's
 * motor state via XInputSetState. Runs on ViGEmClient's detached
 * notification thread; LED changes are ignored (XInput has no LED control).
 */
static void CALLBACK x360_rumble_notification(PVIGEM_CLIENT client, PVIGEM_TARGET target,
                                              UCHAR large_motor, UCHAR small_motor,
                                              UCHAR led_number, LPVOID user_data)
{
    RumbleSlot *rs = (RumbleSlot *)user_data;
    GamepadPacket pkt;

    (void)client; (void)target; (void)led_number;

    /* ViGEm reports 8-bit motors; XInput uses 16-bit speeds (0-65535).
     * 0-255 * 257 maps onto 0-65535 exactly. */
    EnterCriticalSection(&rs->lock);
    if (rs->conn) {
        UINT32 left  = (UINT32)large_motor * 257u;
        UINT32 right = (UINT32)small_motor * 257u;
        ZeroMemory(&pkt, sizeof(pkt));
        pkt.magic   = GAMEPAD_MAGIC;
        pkt.type    = GAMEPAD_RUMBLE;
        pkt.slot    = rs->slot;
        pkt.buttons = left | (right << 16);   /* packed motors; see protocol.h */
        pkt.seq     = ++rs->seq;
        pkt.version = GAMEPAD_VERSION;
        asb_send(rs->conn, &pkt, (int)sizeof(pkt));
    }
    LeaveCriticalSection(&rs->lock);
}

/* Point every slot's rumble context at the live connection, or NULL to
 * silence the callbacks. Takes each slot's lock so a callback that is
 * mid-send finishes before the connection is torn down. */
static void rumble_set_conn(AsbConn *c)
{
    int i;
    for (i = 0; i < GAMEPAD_SLOTS; i++) {
        EnterCriticalSection(&g_rumble[i].lock);
        g_rumble[i].conn = c;
        LeaveCriticalSection(&g_rumble[i].lock);
    }
}

/* Connect (or reconnect) to the ViGEmBus driver. Retries every 10 s so a
 * manually installed ViGEmBus takes effect without restarting the agent. */
static void vigem_connect_retry(VigemState *vs)
{
    ULONGLONG now = GetTickCount64();
    if (vs->client || now < vs->next_retry) return;
    vs->next_retry = now + 10000;
    {
        PVIGEM_CLIENT c = vigem_alloc();
        VIGEM_ERROR e;
        if (!c) return;
        e = vigem_connect(c);
        if (VIGEM_SUCCESS(e)) {
            vs->client = c;
            vs->missing_logged = FALSE;
            gamepad_log("ViGEmBus connected; virtual gamepads available.");
        } else {
            vigem_free(c);
            if (!vs->missing_logged) {
                vs->missing_logged = TRUE;
                gamepad_log("ViGEmBus not available (0x%08X); virtual gamepads disabled "
                            "until it is installed. Retrying every 10 s.", (unsigned)e);
            }
        }
    }
}

/* Unplug every virtual device so the guest's XInput slots free up when the
 * host stops streaming (VM stopped/restarted). The structs are kept -- not
 * freed -- and the bus client stays connected: both live on in the g_vigem
 * singleton and are reused by the next host connection.
 *
 * Why nothing is ever freed: ViGEmClient's X360 notification threads are
 * detached std::threads holding raw pointers to the target and client
 * structs. vigem_target_x360_unregister_notification only disarms the
 * callback and closes the cancel event -- it does not join the thread --
 * and vigem_target_remove does not stop it either (the unplug merely fails
 * the thread's pending IOCTL, which the thread notices asynchronously).
 * Freeing the structs here would be a use-after-free whenever such a
 * thread is still winding down. Reusing them instead keeps every reference
 * those threads can hold valid for the whole process lifetime, at a fixed
 * memory cost (see the g_vigem comment). */
static void vigem_release_all(VigemState *vs)
{
    int i;
    for (i = 0; i < GAMEPAD_SLOTS; i++) {
        VigemSlot *s = &vs->slots[i];
        if (!s->target || !s->attached) continue;
        vigem_target_x360_unregister_notification(s->target);
        if (vs->client &&
            VIGEM_SUCCESS(vigem_target_remove(vs->client, s->target))) {
            s->attached = FALSE;   /* struct kept for reuse */
        } else {
            /* Removal failed (or no bus): the device stays plugged in with
             * its rumble callback disarmed; the next connection's state
             * packets keep updating it. */
            gamepad_log("Slot %d: virtual device could not be removed.", i);
        }
    }
}

static void vigem_remove_slot(VigemState *vs, UINT32 slot)
{
    VigemSlot *s;
    if (slot >= GAMEPAD_SLOTS) return;
    s = &vs->slots[slot];
    if (!s->target || !s->attached) return;
    vigem_target_x360_unregister_notification(s->target);
    if (vs->client &&
        VIGEM_SUCCESS(vigem_target_remove(vs->client, s->target))) {
        s->attached = FALSE;   /* struct kept for reuse; see vigem_release_all */
        gamepad_log("Controller slot %u unplugged; virtual device removed.", slot);
    } else {
        gamepad_log("Controller slot %u unplugged; virtual device could not be removed.", slot);
    }
}

/* Apply one host controller state to the slot's virtual Xbox 360 pad.
 * The virtual device is created lazily on the first state packet; after an
 * unplug/disconnect the same target struct is re-added rather than replaced
 * (see the g_vigem comment). */
static void vigem_apply_state(VigemState *vs, const GamepadPacket *pkt)
{
    XUSB_REPORT r;
    VigemSlot *slot;
    PVIGEM_TARGET t;

    if (pkt->slot >= GAMEPAD_SLOTS) return;
    vigem_connect_retry(vs);
    if (!vs->client) return;   /* bus missing; the host keeps streaming, we drop */

    slot = &vs->slots[pkt->slot];
    t = slot->target;
    if (!t) {
        t = vigem_target_x360_alloc();
        if (!t) {
            gamepad_log("vigem_target_x360_alloc failed.");
            return;
        }
        slot->target = t;
    }
    if (!slot->attached) {
        VIGEM_ERROR e = vigem_target_add(vs->client, t);
        if (!VIGEM_SUCCESS(e)) {
            gamepad_log("vigem_target_add(slot=%u) failed: 0x%08X.",
                        pkt->slot, (unsigned)e);
            /* Never attached: no notification thread references it, so
             * freeing it here is safe (and required -- otherwise the slot
             * would hold a dangling pointer). */
            vigem_target_free(t);
            slot->target = NULL;
            return;
        }
        slot->attached = TRUE;
        /* Register the rumble notification so XInputSetState calls from
         * games in the VM reach the host (x360_rumble_notification). If
         * registration fails the pad still works, just without rumble. */
        e = vigem_target_x360_register_notification(
            vs->client, t, x360_rumble_notification, &g_rumble[pkt->slot]);
        if (!VIGEM_SUCCESS(e))
            gamepad_log("vigem_target_x360_register_notification(slot=%u) failed: 0x%08X; rumble disabled for this slot.",
                        pkt->slot, (unsigned)e);
        gamepad_log("Virtual Xbox 360 controller attached to slot %u.", pkt->slot);
    }

    /* XInput's wButtons flags are numerically identical to XUSB_GAMEPAD_*,
     * and the stick/trigger ranges match, so the state maps 1:1. */
    ZeroMemory(&r, sizeof(r));
    r.wButtons      = (USHORT)pkt->buttons;
    r.bLeftTrigger  = (BYTE)pkt->trigger_left;
    r.bRightTrigger = (BYTE)pkt->trigger_right;
    r.sThumbLX      = (SHORT)pkt->thumb_lx;
    r.sThumbLY      = (SHORT)pkt->thumb_ly;
    r.sThumbRX      = (SHORT)pkt->thumb_rx;
    r.sThumbRY      = (SHORT)pkt->thumb_ry;
    {
        VIGEM_ERROR e = vigem_target_x360_update(vs->client, t, r);
        if (!VIGEM_SUCCESS(e))
            gamepad_log("vigem_target_x360_update(slot=%u) failed: 0x%08X.",
                        pkt->slot, (unsigned)e);
    }
}

/* ---- Handle one host connection ---- */

static void handle_conn(AsbConn *c)
{
    GamepadPacket pkt;
    UINT32 ready = GAMEPAD_READY_MAGIC;
    UINT32 pkt_count = 0;

    rumble_init();

    /* Bound the rumble-callback sends: they run on ViGEmClient's detached
     * notification thread and must never block indefinitely on a stalled
     * connection. Recv stays blocking -- the loop below relies on it to
     * detect host death -- so only SO_SNDTIMEO is touched. */
    {
        unsigned long long s = asb_conn_socket_u64(c);
        DWORD snd_timeout = 1000;
        if (s != ~0ull)
            setsockopt((SOCKET)s, SOL_SOCKET, SO_SNDTIMEO,
                       (const char *)&snd_timeout, sizeof(snd_timeout));
    }

    /* Tell the host we're ready to receive gamepad state. */
    if (asb_send(c, &ready, sizeof(ready)) != (int)sizeof(ready)) {
        gamepad_log("Failed to send ready signal.");
        return;
    }
    /* Rumble callbacks may now send on this connection. */
    rumble_set_conn(c);
    gamepad_log("Sent ready signal to host. Entering recv loop.");

    for (;;) {
        int n = recv_full(c, &pkt, (int)sizeof(pkt));
        if (n <= 0) {
            gamepad_log("%s after %u packets.",
                        n == 0 ? "Host disconnected" : "recv error", pkt_count);
            break;
        }
        if (pkt.magic != GAMEPAD_MAGIC) {
            gamepad_log("Bad magic 0x%08X, skipping.", pkt.magic);
            continue;
        }
        if (pkt.version != GAMEPAD_VERSION) {
            gamepad_log("Unsupported gamepad protocol version %u (expected %u), skipping.",
                        pkt.version, (unsigned)GAMEPAD_VERSION);
            continue;
        }
        pkt_count++;
        if (pkt.type == GAMEPAD_STATE) {
            vigem_apply_state(&g_vigem, &pkt);
        } else if (pkt.type == GAMEPAD_UNPLUG) {
            vigem_remove_slot(&g_vigem, pkt.slot);
        }
    }

    /* Host went away (VM stopped/restarted): silence the rumble callbacks
     * first (one may be mid-send on this connection), then unplug the
     * virtual devices so their XInput slots free up. The ViGEm structs
     * themselves live on in g_vigem for the next connection -- they are
     * never freed (see vigem_release_all). */
    rumble_set_conn(NULL);
    vigem_release_all(&g_vigem);
}

/* ---- Main: listen on the gamepad channel, accept connections ---- */

int main(void)
{
    AsbListener *l;

    gamepad_log("Starting (PID=%lu, session=%lu).",
                GetCurrentProcessId(),
                WTSGetActiveConsoleSessionId());

    if (asb_transport_init() != 0) {
        gamepad_log("asb_transport_init failed.");
        return 1;
    }

    /* The gamepad channel exists only on the PC (AF_HYPERV) transport; the
     * macOS (ivshmem) host does not publish a gamepad region yet, so
     * asb_listen() returns NULL there. Retry quietly instead of exiting so
     * the agent's monitor does not hot-loop on macOS hosts. */
    for (;;) {
        l = asb_listen(ASB_CH_GAMEPAD);
        if (l) break;
        gamepad_log("asb_listen(ASB_CH_GAMEPAD) failed; retrying in 30 s.");
        Sleep(30000);
    }
    gamepad_log("Listening on gamepad channel (transport=%s).",
                asb_transport_is_ivshmem() ? "ivshmem" : "hyperv");

    /* Accept loop -- one host connection at a time. */
    for (;;) {
        AsbConn *c = asb_accept(l, -1);
        if (!c) {
            Sleep(100);
            continue;
        }
        gamepad_log("Host connected.");
        handle_conn(c);
        asb_close(c);
    }
}