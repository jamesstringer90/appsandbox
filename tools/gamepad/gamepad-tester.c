#include <windows.h>
#include <xinput.h>
#include <stdbool.h>
#include <GameInput.h>
#include <stdio.h>

typedef HDC Canvas;
static HFONT normal,bold,large,mono;

static void box(HDC dc,int x,int y,int width,int height,int radius,COLORREF color)
{
    SetDCBrushColor(dc,color);
    RoundRect(dc,x,y,x+width,y+height,radius,radius);
}

static void label(HDC dc,int x,int y,HFONT font,COLORREF color,const wchar_t *str)
{
    RECT r={x-380,y-18,x+380,y+18};
    SelectObject(dc,font);
    SetTextColor(dc,color);
    DrawTextW(dc,str,-1,&r,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX);
}

#include "gamepad-panel.h"

typedef struct {
    HWND window,motors[3];
    XINPUT_STATE state;
    DWORD error;
    ULONGLONG stop_at;
    BOOL online;
} Pad;

static Pad pads[XUSER_MAX_COUNT];
static BOOL system_available;
static volatile LONG guide,share;
static LONG last_guide,last_share;

static void CALLBACK on_system(GameInputCallbackToken token,void *context,IGameInputDevice *device,
                               uint64_t timestamp,GameInputSystemButtons now,GameInputSystemButtons before)
{
    (void)token;(void)context;(void)device;(void)timestamp;
    if ((now&~before)&GameInputSystemButtonGuide) InterlockedIncrement(&guide);
    if ((now&~before)&GameInputSystemButtonShare) InterlockedIncrement(&share);
}

static void pulse(Pad *pad,int mode)
{
    XINPUT_VIBRATION v={0};
    if (mode<0 && !pad->stop_at) return;
    if (mode==0 || mode==2) v.wLeftMotorSpeed=43000;
    if (mode==1 || mode==2) v.wRightMotorSpeed=43000;
    pad->error=XInputSetState((DWORD)(pad-pads),&v);
    pad->stop_at=mode>=0 && !pad->error?GetTickCount64()+700:0;
}

static HWND open_window(DWORD slot,int show)
{
    RECT r={0,0,WIDTH,HEIGHT},work;
    DWORD style=WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_MINIMIZEBOX|WS_CLIPCHILDREN;
    AdjustWindowRect(&r,style,FALSE);
    if (!SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0)) return NULL;
    int width=r.right-r.left,height=r.bottom-r.top;
    int x=work.right-work.left-width,y=work.bottom-work.top-height;
    int col=(int)slot%2,row=(int)slot/2;
    int left=x>=width?(x-width)/2+col*width:col*max(0,x);
    int top=y>=height?(y-height)/2+row*height:row*max(0,y);
    wchar_t title[96];
    swprintf_s(title,ARRAYSIZE(title),L"App Sandbox Virtual Gamepad  -  XInput slot %lu",slot);
    HWND w=CreateWindowW(L"AppSandboxGamepadTester",title,style,work.left+left,work.top+top,
                         width,height,NULL,NULL,GetModuleHandleW(NULL),&pads[slot]);
    if (w) ShowWindow(w,show);
    return w;
}

static void refresh(void)
{
    BOOL system_changed=last_guide!=guide || last_share!=share;
    last_guide=guide;last_share=share;
    for (DWORD i=0;i<XUSER_MAX_COUNT;++i) {
        Pad *pad=&pads[i];
        XINPUT_STATE state={0};
        BOOL ok=XInputGetState(i,&state)==ERROR_SUCCESS;
        BOOL changed=ok!=pad->online || state.dwPacketNumber!=pad->state.dwPacketNumber || system_changed;
        if (pad->stop_at && (!ok || GetTickCount64()>=pad->stop_at)) { pulse(pad,-1);changed=TRUE; }
        if (ok!=pad->online) {
            pad->online=ok;
            pad->error=0;
            if (ok && !pad->window) pad->window=open_window(i,SW_SHOWNOACTIVATE);
            if (pad->window)
                for (unsigned j=0;j<ARRAYSIZE(pad->motors);++j) EnableWindow(pad->motors[j],ok);
        }
        pad->state=state;
        if (changed && pad->window) InvalidateRect(pad->window,NULL,FALSE);
    }
}

static void draw(HDC dc,const Pad *pad)
{
    static const WORD buttons[]={
        XINPUT_GAMEPAD_LEFT_SHOULDER,XINPUT_GAMEPAD_RIGHT_SHOULDER,XINPUT_GAMEPAD_DPAD_UP,
        XINPUT_GAMEPAD_DPAD_DOWN,XINPUT_GAMEPAD_DPAD_LEFT,XINPUT_GAMEPAD_DPAD_RIGHT,
        XINPUT_GAMEPAD_A,XINPUT_GAMEPAD_B,XINPUT_GAMEPAD_X,
        XINPUT_GAMEPAD_Y,XINPUT_GAMEPAD_LEFT_THUMB,XINPUT_GAMEPAD_RIGHT_THUMB,
        XINPUT_GAMEPAD_BACK,XINPUT_GAMEPAD_START
    };
    const XINPUT_GAMEPAD *p=&pad->state.Gamepad;
    PanelState state={L"XINPUT",pad->state.dwPacketNumber,pad->error,pad->online,!!pad->stop_at,
                      p->bLeftTrigger,p->bRightTrigger,255,p->sThumbLX,p->sThumbLY,p->sThumbRX,p->sThumbRY,{0}};
    for (unsigned i=0;i<ARRAYSIZE(buttons);++i) state.down[i]=!!(p->wButtons&buttons[i]);
    wchar_t system[128];
    if (system_available)
        swprintf_s(system,ARRAYSIZE(system),L"GameInput  /  All pads      Guide  %ld      Share  %ld",last_guide,last_share);
    else wcscpy_s(system,ARRAYSIZE(system),L"GameInput system buttons unavailable");
    SelectObject(dc,GetStockObject(NULL_PEN));
    SelectObject(dc,GetStockObject(DC_BRUSH));
    SetBkMode(dc,TRANSPARENT);
    draw_panel(dc,(unsigned)(pad-pads),&state,system);
}

static LRESULT CALLBACK window_proc(HWND w,UINT msg,WPARAM wp,LPARAM lp)
{
    Pad *pad=(Pad *)GetWindowLongPtrW(w,GWLP_USERDATA);
    if (msg==WM_NCCREATE) {
        pad=((CREATESTRUCTW *)lp)->lpCreateParams;
        SetWindowLongPtrW(w,GWLP_USERDATA,(LONG_PTR)pad);
    }
    if (!pad) return DefWindowProcW(w,msg,wp,lp);
    switch (msg) {
    case WM_CREATE:
        for (int i=0;i<3;++i) {
            HWND b=CreateWindowW(L"BUTTON",motor_names[i],WS_VISIBLE|WS_CHILD|WS_TABSTOP|BS_OWNERDRAW|WS_DISABLED,
                371+i*132,395,121,36,w,(HMENU)(INT_PTR)(MOTOR+i),GetModuleHandleW(NULL),NULL);
            if (!b) return -1;
            pad->motors[i]=b;
        }
        return 0;
    case WM_DRAWITEM: {
        DRAWITEMSTRUCT *d=(DRAWITEMSTRUCT *)lp;
        wchar_t name[16];
        GetWindowTextW(d->hwndItem,name,ARRAYSIZE(name));
        int saved=SaveDC(d->hDC);
        SelectObject(d->hDC,GetStockObject(NULL_PEN));
        SelectObject(d->hDC,GetStockObject(DC_BRUSH));
        SetBkMode(d->hDC,TRANSPARENT);
        box(d->hDC,0,0,122,37,0,BG);
        box(d->hDC,0,0,121,36,12,d->itemState&ODS_SELECTED?MINT:pad->online?LINE:PANEL);
        label(d->hDC,60,18,bold,d->itemState&ODS_SELECTED?BG:pad->online?INK:DIM,name);
        if (d->itemState&ODS_FOCUS) DrawFocusRect(d->hDC,&d->rcItem);
        RestoreDC(d->hDC,saved);
        return TRUE;
    }
    case WM_COMMAND: {
        int id=LOWORD(wp);
        if (id>=MOTOR && id<MOTOR+3 && pad->online) {
            pulse(pad,id-MOTOR);
            InvalidateRect(w,NULL,FALSE);
        }
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc=BeginPaint(w,&paint),mem=CreateCompatibleDC(dc);
        HBITMAP pixels=CreateCompatibleBitmap(dc,WIDTH,HEIGHT);
        HGDIOBJ old=SelectObject(mem,pixels);
        draw(mem,pad);
        BitBlt(dc,0,0,WIDTH,HEIGHT,mem,0,0,SRCCOPY);
        SelectObject(mem,old);
        DeleteObject(pixels);
        DeleteDC(mem);
        EndPaint(w,&paint);
        return 0;
    }
    case WM_DESTROY:
        pulse(pad,-1);
        pad->window=NULL;
        for (unsigned i=0;i<ARRAYSIZE(pads);++i) if (pads[i].window) return 0;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w,msg,wp,lp);
}

static HFONT font(int height,int weight,const wchar_t *face)
{
    return CreateFontW(-height,0,0,0,weight,0,0,0,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH,face);
}

int WINAPI wWinMain(HINSTANCE instance,HINSTANCE previous,PWSTR line,int show)
{
    (void)previous;(void)line;
    WNDCLASSW wc={0};
    wc.hInstance=instance;
    wc.lpfnWndProc=window_proc;
    wc.lpszClassName=L"AppSandboxGamepadTester";
    wc.hCursor=LoadCursorW(NULL,IDC_ARROW);
    if (!RegisterClassW(&wc)) return 1;
    IGameInput *api=NULL;
    GameInputCallbackToken token=0;
    if (SUCCEEDED(GameInputCreate(&api)))
        system_available=SUCCEEDED(api->lpVtbl->RegisterSystemButtonCallback(api,NULL,
            GameInputSystemButtonGuide|GameInputSystemButtonShare,NULL,on_system,&token));
    normal=font(16,400,L"Segoe UI");
    bold=font(16,600,L"Segoe UI");
    large=font(27,700,L"Segoe UI");
    mono=font(16,500,L"Consolas");
    UINT_PTR timer=SetTimer(NULL,0,16,NULL);
    BOOL started=timer && (pads[0].window=open_window(0,show))!=NULL;
    if (started) {
        refresh();
        MSG msg;
        while (GetMessageW(&msg,NULL,0,0)>0) {
            if (msg.message==WM_TIMER && !msg.hwnd && msg.wParam==timer) { refresh();continue; }
            HWND root=GetAncestor(msg.hwnd,GA_ROOT);
            if (root && IsDialogMessageW(root,&msg)) continue;
            TranslateMessage(&msg);DispatchMessageW(&msg);
        }
    }
    if (timer) KillTimer(NULL,timer);
    if (system_available) api->lpVtbl->UnregisterCallback(api,token,UINT64_MAX);
    if (api) api->lpVtbl->Release(api);
    DeleteObject(normal);DeleteObject(bold);DeleteObject(large);DeleteObject(mono);
    return started?0:1;
}
