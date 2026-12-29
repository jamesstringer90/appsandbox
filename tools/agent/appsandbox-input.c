/*
 * appsandbox-input.exe — Console-session input injector for AppSandbox.
 *
 * Runs in the interactive console session (Session 1+), spawned by the agent
 * service via CreateProcessAsUser. Receives InputPacket messages from the host
 * over the AppSandbox transport (asb_transport, ASB_CH_INPUT: AF_HYPERV on a
 * Windows host, ivshmem shared memory on a macOS host) and calls SendInput to
 * inject mouse/keyboard events into the active desktop.
 *
 * Logs to C:\Windows\AppSandbox\input.log (beside agent.log).
 */

#include "../transport/asb_transport.h"
#include "../../src/core/protocol.h"
#include <windows.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include "../gamepad/AppSandboxPad.h"
#include <stdio.h>
#include <stdarg.h>
#include "../transport/asb_gamepad_worker.h"

#pragma comment(lib, "user32.lib")

typedef struct {
    BYTE scan[2][256];
    BYTE vk[2][256];
} PhysicalKeyState;

/* ---- Logging ---- */

static void input_log(const char *fmt, ...)
{
    FILE *f;
    va_list ap;
    SYSTEMTIME st;

    if (fopen_s(&f, "C:\\Windows\\AppSandbox\\input.log", "a") != 0 || !f)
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

/* Per-monitor DPI awareness keeps GetSystemMetrics in the same physical pixel
 * space as the host framebuffer coordinates normalized for SendInput. */
static BOOL initialize_dpi_awareness(void)
{
    if (SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        return TRUE;
    /* A manifest or compatibility setting may already have set the process
     * default. Input is received/injected on this thread, so override it here. */
    if (SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        return TRUE;
    input_log("Cannot enable per-monitor DPI awareness: %lu", GetLastError());
    return FALSE;
}

/* ---- Desktop switching ---- */

/* Only the connection thread injects input. The original desktop belongs
 * to Windows. Keep at most one handle acquired by this thread, even across
 * reconnects. A desktop handle cannot be closed while the thread uses it. */
static HDESK original_desktop;
static HDESK owned_desktop;

static BOOL desktop_receives_input(HDESK desk)
{
    BOOL active = FALSE;
    return desk && GetUserObjectInformationW(desk, UOI_IO, &active, sizeof(active), NULL) && active;
}

static void switch_to_input_desktop(void)
{
    HDESK next, previous;
    if (!original_desktop)
        original_desktop = GetThreadDesktop(GetCurrentThreadId());

    /* Recheck every event so desktop changes are observed without a timeout. */
    if (desktop_receives_input(owned_desktop ? owned_desktop : original_desktop))
        return;

    if (owned_desktop && desktop_receives_input(original_desktop)) {
        if (SetThreadDesktop(original_desktop)) {
            CloseDesktop(owned_desktop);
            owned_desktop = NULL;
        }
        return;
    }

    next = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!next) return;
    if (!SetThreadDesktop(next)) {
        CloseDesktop(next);
        return;
    }
    previous = owned_desktop;
    owned_desktop = next;
    if (previous) CloseDesktop(previous);
}

/* ---- Input injection ---- */

static void inject_input(const InputPacket *pkt, UINT mouse_version)
{
    INPUT inp;
    UINT result;
    ZeroMemory(&inp, sizeof(inp));
    switch_to_input_desktop();

    switch (pkt->type) {
    case INPUT_MOUSE_MOVE: {
        inp.type = INPUT_MOUSE;
        if (pkt->param3 == INPUT_MOUSE_NORMALIZED &&
            mouse_version >= INPUT_MOUSE_NORMALIZED_VERSION) {
            if (pkt->param1 > INPUT_MOUSE_ABSOLUTE_MAX ||
                pkt->param2 > INPUT_MOUSE_ABSOLUTE_MAX) return;
            inp.mi.dx = (LONG)pkt->param1;
            inp.mi.dy = (LONG)pkt->param2;
        } else if (pkt->param3 == 0) {
            int screen_w = GetSystemMetrics(SM_CXSCREEN);
            int screen_h = GetSystemMetrics(SM_CYSCREEN);
            if (screen_w <= 1) screen_w = 1920;
            if (screen_h <= 1) screen_h = 1080;
            inp.mi.dx = (LONG)((UINT64)pkt->param1 * INPUT_MOUSE_ABSOLUTE_MAX / (UINT32)(screen_w - 1));
            inp.mi.dy = (LONG)((UINT64)pkt->param2 * INPUT_MOUSE_ABSOLUTE_MAX / (UINT32)(screen_h - 1));
        } else {
            return;
        }
        inp.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0)
            input_log("SendInput(MOUSE_MOVE) failed: %lu", GetLastError());
        break;
    }
    case INPUT_MOUSE_BUTTON: {
        inp.type = INPUT_MOUSE;
        switch (pkt->param1) {
        case INPUT_BTN_LEFT:
            inp.mi.dwFlags = pkt->param2 ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            break;
        case INPUT_BTN_RIGHT:
            inp.mi.dwFlags = pkt->param2 ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            break;
        case INPUT_BTN_MIDDLE:
            inp.mi.dwFlags = pkt->param2 ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            break;
        default:
            return;
        }
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0)
            input_log("SendInput(MOUSE_BUTTON btn=%u down=%u) failed: %lu",
                       pkt->param1, pkt->param2, GetLastError());
        break;
    }
    case INPUT_MOUSE_WHEEL: {
        inp.type = INPUT_MOUSE;
        inp.mi.dwFlags = MOUSEEVENTF_WHEEL;
        inp.mi.mouseData = (DWORD)(INT32)pkt->param1;
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0)
            input_log("SendInput(MOUSE_WHEEL delta=%d) failed: %lu",
                       (INT32)pkt->param1, GetLastError());
        break;
    }
    case INPUT_KEY: {
        inp.type = INPUT_KEYBOARD;
        inp.ki.wVk = (WORD)pkt->param1;
        inp.ki.wScan = (WORD)pkt->param2;
        inp.ki.dwFlags = 0;
        if (pkt->param3 & 1) inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        if (pkt->param3 & 2) inp.ki.dwFlags |= KEYEVENTF_KEYUP;
        result = SendInput(1, &inp, sizeof(INPUT));
        if (result == 0)
            input_log("SendInput(KEY vk=0x%X scan=0x%X flags=0x%X) failed: %lu",
                       pkt->param1, pkt->param2, pkt->param3, GetLastError());
        break;
    }
    }
}

static BOOL is_function_key(UINT32 vk)
{
    return vk == VK_CANCEL || vk == VK_PAUSE || vk == VK_SNAPSHOT ||
           vk == VK_SLEEP || (vk >= VK_BROWSER_BACK && vk <= VK_LAUNCH_APP2);
}

static UINT unicode_utf16(UINT32 scalar, WORD units[2])
{
    if (!scalar || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return 0;
    if (scalar <= 0xffff) { units[0] = (WORD)scalar; return 1; }
    scalar -= 0x10000;
    units[0] = (WORD)(0xd800 + (scalar >> 10));
    units[1] = (WORD)(0xdc00 + (scalar & 0x3ff));
    return 2;
}

static BOOL inject_unicode(const InputPacket *pkt)
{
    WORD units[2];
    UINT count = unicode_utf16(pkt->param1, units);
    INPUT events[4] = {0};
    if (!count || pkt->param3) return FALSE;
    for (UINT i = 0; i < count; ++i) {
        events[i * 2].type = INPUT_KEYBOARD;
        events[i * 2].ki.wScan = units[i];
        events[i * 2].ki.dwFlags = KEYEVENTF_UNICODE;
        events[i * 2 + 1] = events[i * 2];
        events[i * 2 + 1].ki.dwFlags |= KEYEVENTF_KEYUP;
    }
    switch_to_input_desktop();
    if (SendInput(count * 2, events, sizeof(INPUT)) == count * 2) return TRUE;
    input_log("SendInput(UNICODE) failed: %lu", GetLastError());
    return FALSE;
}

static void inject_relative_mouse(const InputPacket *pkt)
{
    INPUT inp = {0};
    inp.type = INPUT_MOUSE;
    inp.mi.dx = (LONG)(INT32)pkt->param1;
    inp.mi.dy = (LONG)(INT32)pkt->param2;
    inp.mi.dwFlags = MOUSEEVENTF_MOVE;
    switch_to_input_desktop();
    SendInput(1, &inp, sizeof(inp));
}

static void inject_physical_key(const InputPacket *pkt, PhysicalKeyState *keys)
{
    INPUT inp;
    BYTE *held;
    UINT extended = (pkt->param3 & INPUT_KEY_EXTENDED) != 0;

    if (pkt->param2 > 0xFF ||
        (pkt->param3 & ~(INPUT_KEY_EXTENDED | INPUT_KEY_UP)))
        return;

    ZeroMemory(&inp, sizeof(inp));
    inp.type = INPUT_KEYBOARD;
    if (pkt->param2) {
        inp.ki.wScan = (WORD)pkt->param2;
        inp.ki.dwFlags = KEYEVENTF_SCANCODE;
        held = &keys->scan[extended][pkt->param2];
    } else {
        if (!is_function_key(pkt->param1))
            return;
        inp.ki.wVk = (WORD)pkt->param1;
        held = &keys->vk[extended][pkt->param1];
    }
    if (extended) inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (pkt->param3 & INPUT_KEY_UP) inp.ki.dwFlags |= KEYEVENTF_KEYUP;

    switch_to_input_desktop();
    if (SendInput(1, &inp, sizeof(inp)) == 1)
        *held = (pkt->param3 & INPUT_KEY_UP) == 0;
    else
        input_log("SendInput(PHYSICAL_KEY scan=0x%X flags=0x%X) failed: %lu",
                  pkt->param2, pkt->param3, GetLastError());
}

static void release_physical_keys(PhysicalKeyState *keys)
{
    UINT kind, extended, code;

    switch_to_input_desktop();
    for (kind = 0; kind < 2; kind++) {
        for (extended = 0; extended < 2; extended++) {
            for (code = 1; code < 256; code++) {
                BYTE *held = kind ? &keys->vk[extended][code] :
                                    &keys->scan[extended][code];
                INPUT inp;
                if (!*held) continue;
                ZeroMemory(&inp, sizeof(inp));
                inp.type = INPUT_KEYBOARD;
                inp.ki.dwFlags = KEYEVENTF_KEYUP;
                if (kind)
                    inp.ki.wVk = (WORD)code;
                else {
                    inp.ki.wScan = (WORD)code;
                    inp.ki.dwFlags |= KEYEVENTF_SCANCODE;
                }
                if (extended) inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
                if (SendInput(1, &inp, sizeof(inp)) == 0)
                    input_log("SendInput(key release) failed: %lu", GetLastError());
                *held = 0;
            }
        }
    }
}

/* ---- Receive exactly len bytes (transport may deliver partial reads) ---- */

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

typedef struct {
    HANDLE handle;
    DWORD attached,active,sequence[INPUT_PAD_SLOTS];
} Pads;

static BOOL poll_pads(Pads *pads,GamepadWorker *w)
{
    AsbPadFeedback state;
    DWORD bytes;
    BOOL ok=DeviceIoControl(pads->handle,ASB_PAD_POLL,NULL,0,&state,sizeof(state),&bytes,NULL);
    if (!ok || bytes!=sizeof(state) || state.version!=ASB_PAD_VERSION) {
        DWORD error=ok?ERROR_INVALID_DATA:GetLastError();
        DWORD affected=pads->attached|pads->active;
        input_log("Gamepad driver unavailable: %lu",error);
        CloseHandle(pads->handle);
        *pads=(Pads){INVALID_HANDLE_VALUE};
        if (!w) return FALSE;
        for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) {
            if (!(affected&(1u<<i))) continue;
            InputPacket reply=input_pad_status(0,error,i);
            if (!input_reply(w,&reply)) return FALSE;
        }
        return TRUE;
    }
    if (!w) return TRUE;
    if (state.active!=pads->active) {
        InputPacket reply=input_pad_status(state.active,0,0);
        if (!input_reply(w,&reply)) return FALSE;
        pads->active=state.active;
    }
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) {
        if (pads->sequence[i]==state.motors[i].sequence) continue;
        pads->sequence[i]=state.motors[i].sequence;
        InputPacket reply={INPUT_MAGIC,INPUT_PAD_MOTORS,i,0,0};
        memcpy(&reply.param2,&state.motors[i].mask,8);
        if (!input_reply(w,&reply)) return FALSE;
    }
    return TRUE;
}

static BOOL open_pads(Pads *pads)
{
    WCHAR path[512];
    if (CM_Get_Device_Interface_ListW((LPGUID)&ASB_PAD_INTERFACE,NULL,path,ARRAYSIZE(path),
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT)!=CR_SUCCESS || !*path) return FALSE;
    pads->handle=CreateFileW(path,GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,NULL,
                            OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
    if (pads->handle==INVALID_HANDLE_VALUE) return FALSE;
    return poll_pads(pads,NULL);
}

static BOOL update_pad(Pads *pads,GamepadWorker *w,const InputPacket *pkt)
{
    AsbPadUpdate update={0};
    update.version=ASB_PAD_VERSION;
    uint32_t slot;
    InputPadState state={0};
    if (!input_pad_decode(pkt,&slot,&state)) return TRUE;
    C_ASSERT(ASB_PAD_COUNT==INPUT_PAD_SLOTS);
    C_ASSERT(sizeof(state)==sizeof(update.state));
    memcpy(&update.state,&state,sizeof(state));
    update.slot=slot;
    update.connected=pkt->type!=INPUT_PAD_REMOVE;
    DWORD bytes,error=0;
    if (pads->handle==INVALID_HANDLE_VALUE) {
        if (!update.connected) return TRUE;
        if (!open_pads(pads)) error=ERROR_DEVICE_NOT_CONNECTED;
    }
    if (!error && !DeviceIoControl(pads->handle,ASB_PAD_UPDATE,&update,sizeof(update),NULL,0,&bytes,NULL))
        error=GetLastError();
    if (error) {
        input_log("Gamepad update failed: %lu",error);
        InputPacket reply=input_pad_status(pads->active,error,update.slot);
        return input_reply(w,&reply);
    }
    if (update.connected) pads->attached|=1u<<update.slot;
    else pads->attached&=~(1u<<update.slot);
    return update.connected || poll_pads(pads,w);
}

static int gamepad_worker(void *context)
{
    GamepadWorker *w=context;
    Pads pads={INVALID_HANDLE_VALUE};
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    LONGLONG next_poll=0;
    InputPacket pkt;
    for (;;) {
        int received=next_gamepad(w,&pkt,pads.attached!=0);
        if (received<0) break;
        if (received && pkt.type==INPUT_PAD_QUERY) {
            InputPacket reply=input_pad_reply(&pkt);
            if (reply.param1 && pads.handle==INVALID_HANDLE_VALUE && !open_pads(&pads)) reply.param1=0;
            if (!input_reply(w,&reply)) break;
        } else if (received && !update_pad(&pads,w,&pkt)) break;
        if (pads.attached) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            if (now.QuadPart>=next_poll) {
                if (!poll_pads(&pads,w)) break;
                next_poll=now.QuadPart+frequency.QuadPart/250;
            }
        }
    }
    if (pads.handle!=INVALID_HANDLE_VALUE) CloseHandle(pads.handle);
    return 0;
}

/* ---- Handle one host connection ---- */

static void handle_conn(AsbConn *c)
{
    InputPacket pkt;
    PhysicalKeyState keys = {0};
    GamepadWorker worker={.client=c};
    asb_set_timeout(c,0,2000);
    UINT keyboard_version = 1;
    UINT mouse_version = 0;
    UINT pkt_count = 0;
    UINT32 ready = INPUT_READY_MAGIC;

    /* Tell the host we're ready to receive input. */
    if (asb_send(c, &ready, sizeof(ready)) != (int)sizeof(ready)) {
        input_log("Failed to send ready signal.");
        return;
    }
    input_log("Sent ready signal to host. Entering recv loop.");

    for (;;) {
        int n = recv_full(c, &pkt, (int)sizeof(pkt));
        if (n <= 0) {
            input_log("%s after %u packets.",
                       n == 0 ? "Host disconnected" : "recv error", pkt_count);
            break;
        }
        if (pkt.magic != INPUT_MAGIC) {
            input_log("Bad magic 0x%08X, skipping.", pkt.magic);
            continue;
        }
        pkt_count++;
        if (pkt_count == 1)
            input_log("First packet: type=%u p1=%u p2=%u p3=%u",
                       pkt.type, pkt.param1, pkt.param2, pkt.param3);
        if (pkt.type==INPUT_PAD_QUERY || pkt.type==INPUT_PAD_REMOVE || (pkt.type&255)==INPUT_PAD_STATE) {
            if (!queue_gamepad(&worker,&pkt)) break;
        } else if (pkt.type == INPUT_MOUSE_QUERY) {
            InputPacket reply = {INPUT_MAGIC, INPUT_MOUSE_REPLY, 0, pkt.param2, 0};
            if (pkt.param3 != 0) continue;
            if (pkt.param1 >= INPUT_MOUSE_NORMALIZED_VERSION)
                reply.param1 = INPUT_MOUSE_NORMALIZED_VERSION;
            else if (pkt.param1 >= INPUT_MOUSE_VERSION)
                reply.param1 = INPUT_MOUSE_VERSION;
            if (!input_reply(&worker, &reply))
                break;
            mouse_version = reply.param1;
        } else if (pkt.type == INPUT_MOUSE_RELATIVE) {
            if (mouse_version >= INPUT_MOUSE_VERSION && pkt.param3 == 0)
                inject_relative_mouse(&pkt);
        } else if (pkt.type == INPUT_MOUSE_POSITION_QUERY) {
            POINT point;
            InputPacket reply = {INPUT_MAGIC, INPUT_MOUSE_POSITION_REPLY,
                                 (UINT32)INT32_MIN, (UINT32)INT32_MIN, pkt.param1};
            if (mouse_version < INPUT_MOUSE_VERSION || pkt.param2 || pkt.param3) continue;
            switch_to_input_desktop();
            if (GetPhysicalCursorPos(&point)) {
                reply.param1 = (UINT32)point.x;
                reply.param2 = (UINT32)point.y;
            }
            if (!input_reply(&worker, &reply))
                break;
        } else if (pkt.type == INPUT_KEYBOARD_QUERY) {
            InputPacket reply = {INPUT_MAGIC, INPUT_KEYBOARD_REPLY, 1, pkt.param2, 0};
            if (pkt.param3 != 0) continue;
            reply.param1 = input_keyboard_version(pkt.param1);
            if (reply.param1 != keyboard_version)
                release_physical_keys(&keys);
            if (!input_reply(&worker, &reply)) {
                input_log("Failed to send keyboard reply.");
                break;
            }
            keyboard_version = reply.param1;
        } else if (pkt.type == INPUT_KEY_PHYSICAL) {
            if (keyboard_version >= INPUT_KEYBOARD_VERSION)
                inject_physical_key(&pkt, &keys);
        } else if (pkt.type == INPUT_UNICODE) {
            if (pkt.param2 && keyboard_version < INPUT_KEYBOARD_UNICODE_VERSION) continue;
            if (!inject_unicode(&pkt) && keyboard_version >= INPUT_KEYBOARD_UNICODE_VERSION) {
                InputPacket error = {INPUT_MAGIC, INPUT_UNICODE_ERROR, 0, pkt.param2, 0};
                if (!input_reply(&worker, &error)) break;
            }
        } else {
            inject_input(&pkt, mouse_version);
        }
    }
    release_physical_keys(&keys);
    stop_gamepads(&worker);
}

/* ---- Main: listen on the input channel, accept connections ---- */

int main(void)
{
    AsbListener *l;

    if (!initialize_dpi_awareness()) return 1;

    input_log("Starting (PID=%lu, session=%lu).",
              GetCurrentProcessId(),
              WTSGetActiveConsoleSessionId());

    if (asb_transport_init() != 0) {
        input_log("asb_transport_init failed.");
        return 1;
    }

    l = asb_listen(ASB_CH_INPUT);
    if (!l) {
        input_log("asb_listen(ASB_CH_INPUT) failed.");
        return 1;
    }
    input_log("Listening on input channel (transport=%s).",
              asb_transport_is_ivshmem() ? "ivshmem" : "hyperv");

    /* Accept loop — one host connection at a time. */
    for (;;) {
        AsbConn *c = asb_accept(l, -1);
        if (!c) {
            Sleep(100);
            continue;
        }
        input_log("Host connected.");
        handle_conn(c);
        asb_close(c);
    }
}
