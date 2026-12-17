#include "vm_gamepad.h"
#include "ui.h"
#include "../core/gamepad.h"
#include <stdbool.h>
#include <GameInput.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    IGameInputDevice *device;
    IGameInputReading *previous;
    unsigned system;
    BOOL connected,sony;
    uint8_t axes[6];
    AsbGamepad pad;
    GameInputRumbleParams rumble;
} Controller;

struct VmGamepads {
    IGameInput *api;
    GameInputCallbackToken devices,buttons;
    SRWLOCK lock;
    Controller pads[16];
    UINT32 generation;
    SOCKET connection;
    BOOL exclusive;
};

static void set_exclusive(VmGamepads *g,BOOL enabled)
{
    static SRWLOCK lock=SRWLOCK_INIT;
    static unsigned users;
    if (g->exclusive==enabled) return;
    AcquireSRWLockExclusive(&lock);
    if (enabled?++users==1:--users==0)
        g->api->lpVtbl->SetFocusPolicy(g->api,enabled?
            GameInputExclusiveForegroundGuideButton|GameInputExclusiveForegroundShareButton:GameInputDefaultFocusPolicy);
    g->exclusive=enabled;
    ReleaseSRWLockExclusive(&lock);
}

static BOOL sony_axes(const GameInputDeviceInfo *info,uint8_t axes[6])
{
    if (info->vendorId!=0x054c || (info->productId!=0x05c4 && info->productId!=0x09cc &&
        info->productId!=0x0ba0 && info->productId!=0x0ce6 && info->productId!=0x0df2) ||
        info->controllerButtonCount<12 || info->controllerAxisCount<6) return FALSE;
    unsigned found=0;
    if (info->controllerAxisInfo) {
        for (unsigned i=0;i<info->controllerAxisCount && i<16;++i) {
            const GameInputRawDeviceReportItemInfo *item=info->controllerAxisInfo[i].inputReportItem;
            if (!item || !item->usageCount || !item->usages || item->usages[0].page!=1) continue;
            unsigned index=item->usages[0].id-0x30u;
            if (index<6) { axes[index]=(uint8_t)i;found|=1u<<index; }
        }
    }
    if (found) return found==63;
    if (info->controllerAxisCount!=6) return FALSE;
    for (uint8_t i=0;i<6;++i) axes[i]=i;
    return TRUE;
}

static void CALLBACK device_changed(GameInputCallbackToken token,void *context,IGameInputDevice *device,
                                     uint64_t time,GameInputDeviceStatus status,GameInputDeviceStatus previous)
{
    (void)token;(void)time;(void)previous;
    VmGamepads *g=context;
    BOOL connected=!!(status&GameInputDeviceConnected);
    BOOL sony=FALSE;
    uint8_t axes[6]={0};
    if (connected) {
        const GameInputDeviceInfo *info=device->lpVtbl->GetDeviceInfo(device);
        sony=!(info->supportedInput&GameInputKindGamepad);
        if (sony && !sony_axes(info,axes)) return;
    }
    AcquireSRWLockExclusive(&g->lock);
    Controller *empty=NULL;
    for (unsigned i=0;i<ARRAYSIZE(g->pads);++i) {
        Controller *p=&g->pads[i];
        if (!p->device && !empty) empty=p;
        if (p->device==device) {
            p->connected=connected;
            p->pad.sampled=FALSE;
            p->system=0;
            empty=p;
            break;
        }
    }
    if (empty && connected) {
        if (!empty->device) {
            device->lpVtbl->AddRef(device);
            empty->device=device;
            empty->pad.slot=INPUT_PAD_SLOTS;
        }
        empty->connected=TRUE;
        empty->sony=sony;
        memcpy(empty->axes,axes,sizeof(axes));
    }
    ReleaseSRWLockExclusive(&g->lock);
}

static void CALLBACK system_buttons(GameInputCallbackToken token,void *context,IGameInputDevice *device,
                                     uint64_t time,GameInputSystemButtons now,GameInputSystemButtons before)
{
    (void)token;(void)time;(void)before;
    VmGamepads *g=context;
    AcquireSRWLockExclusive(&g->lock);
    for (unsigned i=0;i<ARRAYSIZE(g->pads);++i)
        if (g->pads[i].device==device && !g->pads[i].sony && g->pads[i].pad.slot<INPUT_PAD_SLOTS)
            g->pads[i].system=(now&3u)<<14;
    ReleaseSRWLockExclusive(&g->lock);
}

VmGamepads *vm_gamepads_open(void)
{
    VmGamepads *g=calloc(1,sizeof(*g));
    if (!g) return NULL;
    InitializeSRWLock(&g->lock);
    HRESULT hr=GameInputCreate(&g->api);
    if (SUCCEEDED(hr))
        hr=g->api->lpVtbl->RegisterDeviceCallback(g->api,NULL,GameInputKindGamepad|GameInputKindController,
               GameInputDeviceConnected,GameInputBlockingEnumeration,g,device_changed,&g->devices);
    if (FAILED(hr)) {
        ui_log(L"GameInput initialization failed (0x%08X).",(UINT)hr);
        if (g->api) g->api->lpVtbl->Release(g->api);
        free(g);return NULL;
    }
    if (FAILED(g->api->lpVtbl->RegisterSystemButtonCallback(g->api,NULL,
        GameInputSystemButtonGuide|GameInputSystemButtonShare,g,system_buttons,&g->buttons))) g->buttons=0;
    return g;
}

static BOOL sony_state(IGameInputReading *reading,const uint8_t axes[6],GameInputGamepadState *s)
{
    bool buttons[32]={0};
    float values[16],axis[6];
    GameInputSwitchPosition hat=GameInputSwitchCenter;
    if (reading->lpVtbl->GetControllerButtonState(reading,ARRAYSIZE(buttons),buttons)<12) return FALSE;
    unsigned n=reading->lpVtbl->GetControllerAxisState(reading,ARRAYSIZE(values),values);
    for (unsigned i=0;i<ARRAYSIZE(axis);++i) {
        if (axes[i]>=n) return FALSE;
        axis[i]=values[axes[i]];
    }
    s->leftThumbstickX=axis[0]*2-1;
    s->leftThumbstickY=1-axis[1]*2;
    s->rightThumbstickX=axis[2]*2-1;
    s->rightThumbstickY=1-axis[5]*2;
    s->leftTrigger=axis[3];
    s->rightTrigger=axis[4];
    static const unsigned bits[]={16,4,8,32,1024,2048,0,0,2,1,4096,8192,16384,32768};
    for (unsigned i=0;i<ARRAYSIZE(bits);++i) if (buttons[i]) s->buttons|=bits[i];
    static const unsigned directions[]={0,64,576,512,640,128,384,256,320};
    if (reading->lpVtbl->GetControllerSwitchState(reading,1,&hat) && (unsigned)hat<ARRAYSIZE(directions))
        s->buttons|=directions[hat];
    return TRUE;
}

static int send_pad(void *input,const InputPacket *packet)
{
    return !asb_input_send(input,FALSE,0,packet);
}

static void rumble(Controller *p,const AsbInputStatus *status)
{
    AsbRumble effect=asb_gamepad_rumble(&p->pad,&status->gamepads,GetTickCount64());
    GameInputRumbleParams state={effect.low,effect.high,effect.left,effect.right};
    if (memcmp(&state,&p->rumble,sizeof(state))) {
        p->device->lpVtbl->SetRumbleState(p->device,&state);
        p->rumble=state;
    }
}

static void detach(Controller *p,AsbInputSession *input,BOOL send)
{
    if (p->previous) {
        p->previous->lpVtbl->Release(p->previous);
        p->previous=NULL;
    }
    if (p->pad.slot>=INPUT_PAD_SLOTS) { p->pad.sampled=FALSE;return; }
    asb_gamepad_detach(&p->pad,send?send_pad:NULL,input);
    GameInputRumbleParams stop={0};
    p->device->lpVtbl->SetRumbleState(p->device,&stop);
    p->rumble=stop;
    p->system=0;
}

static BOOL sample(Controller *p,IGameInput *api,AsbInputSession *input,const AsbGamepadStatus *status,unsigned *used)
{
    GameInputKind kind=p->sony?GameInputKindController:GameInputKindGamepad;
    IGameInputReading *current=NULL;
    if (FAILED(api->lpVtbl->GetCurrentReading(api,kind,p->device,&current))) return FALSE;
    BOOL valid=TRUE;
    for (unsigned count=0;;++count) {
        IGameInputReading *r=NULL;
        if (p->previous && p->previous!=current && p->pad.sampled && count<32) {
            if (FAILED(api->lpVtbl->GetNextReading(api,p->previous,kind,p->device,&r))) r=NULL;
        }
        if (p->previous) p->previous->lpVtbl->Release(p->previous);
        if (!r) { r=current;current=NULL; }
        p->previous=r;
        GameInputGamepadState s={0};
        valid=p->sony?sony_state(r,p->axes,&s):r->lpVtbl->GetGamepadState(r,&s);
        if (!valid) break;
        asb_gamepad_update(&p->pad,status,used,s.buttons|p->system,s.leftTrigger,s.rightTrigger,
            s.leftThumbstickX,s.leftThumbstickY,s.rightThumbstickX,s.rightThumbstickY,send_pad,input);
        if (!current || r==current) break;
    }
    if (current) current->lpVtbl->Release(current);
    return valid;
}

BOOL vm_gamepads_poll(VmGamepads *g,AsbInputSession *input,const AsbInputStatus *status,BOOL focused)
{
    if (!g) return FALSE;
    BOOL active=focused && status->gamepads.version && (status->flags&ASB_STATUS_USER_HAS_CONTROL);
    BOOL changed=g->connection!=status->connection || g->generation!=status->generation;
    unsigned used=status->gamepads.attached;
    BOOL reading=FALSE,exclusive=FALSE;
    AcquireSRWLockExclusive(&g->lock);
    for (unsigned i=0;i<ARRAYSIZE(g->pads);++i) {
        Controller *p=&g->pads[i];
        if (!p->device) continue;
        if (!active || changed || !p->connected) {
            detach(p,input,g->connection==status->connection && (status->flags&ASB_STATUS_USER_HAS_CONTROL));
            if (!p->connected) {
                p->device->lpVtbl->Release(p->device);
                memset(p,0,sizeof(*p));
            }
            if (!p->device || !active) continue;
        }
        reading=TRUE;
        if (!sample(p,g->api,input,&status->gamepads,&used)) {
            detach(p,input,TRUE);
            continue;
        }
        if (p->pad.last.magic && (g->buttons || p->sony)) exclusive=TRUE;
        rumble(p,status);
    }
    g->generation=status->generation;
    g->connection=status->connection;
    ReleaseSRWLockExclusive(&g->lock);
    set_exclusive(g,exclusive);
    return reading;
}

void vm_gamepads_close(VmGamepads *g,AsbInputSession *input)
{
    if (!g) return;
    set_exclusive(g,FALSE);
    if (g->buttons) g->api->lpVtbl->UnregisterCallback(g->api,g->buttons,UINT64_MAX);
    g->api->lpVtbl->UnregisterCallback(g->api,g->devices,UINT64_MAX);
    for (unsigned i=0;i<ARRAYSIZE(g->pads);++i) {
        Controller *p=&g->pads[i];
        if (!p->device) continue;
        detach(p,input,TRUE);
        p->device->lpVtbl->Release(p->device);
    }
    g->api->lpVtbl->Release(g->api);
    free(g);
}
