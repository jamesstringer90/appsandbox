#include "vm_gamepad.h"
#include "../core/gamepad.h"
#include <stdbool.h>
#include <GameInput.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    IGameInputDevice *device;
    unsigned system;
    BOOL connected,sony;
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

static void CALLBACK device_changed(GameInputCallbackToken token,void *context,IGameInputDevice *device,
                                     uint64_t time,GameInputDeviceStatus status,GameInputDeviceStatus previous)
{
    (void)token;(void)time;(void)previous;
    VmGamepads *g=context;
    const GameInputDeviceInfo *info=device->lpVtbl->GetDeviceInfo(device);
    BOOL sony=info->vendorId==0x054c && (info->productId==0x05c4 || info->productId==0x09cc ||
        info->productId==0x0ba0 || info->productId==0x0ce6 || info->productId==0x0df2);
    if (!(info->supportedInput&GameInputKindGamepad) && (!sony || info->controllerButtonCount<12)) return;
    AcquireSRWLockExclusive(&g->lock);
    Controller *empty=NULL;
    for (unsigned i=0;i<ARRAYSIZE(g->pads);++i) {
        Controller *p=&g->pads[i];
        if (!p->device && !empty) empty=p;
        if (p->device==device) {
            p->connected=!!(status&GameInputDeviceConnected);
            p->pad.sampled=FALSE;
            p->system=0;
            empty=NULL;
            break;
        }
    }
    if (empty && (status&GameInputDeviceConnected)) {
        device->lpVtbl->AddRef(device);
        empty->device=device;
        empty->connected=TRUE;
        empty->pad.slot=INPUT_PAD_SLOTS;
        empty->sony=sony && !(info->supportedInput&GameInputKindGamepad);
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
    if (FAILED(GameInputCreate(&g->api))) { free(g);return NULL; }
    if (FAILED(g->api->lpVtbl->RegisterDeviceCallback(g->api,NULL,GameInputKindGamepad|GameInputKindController,
               GameInputDeviceConnected,GameInputBlockingEnumeration,g,device_changed,&g->devices))) {
        g->api->lpVtbl->Release(g->api);free(g);return NULL;
    }
    if (FAILED(g->api->lpVtbl->RegisterSystemButtonCallback(g->api,NULL,
        GameInputSystemButtonGuide|GameInputSystemButtonShare,g,system_buttons,&g->buttons))) g->buttons=0;
    return g;
}

static BOOL sony_state(IGameInputReading *reading,IGameInputDevice *device,GameInputGamepadState *s)
{
    const GameInputDeviceInfo *info=device->lpVtbl->GetDeviceInfo(device);
    bool buttons[32]={0};
    float values[16]={0},axis[6]={0};
    GameInputSwitchPosition hat=GameInputSwitchCenter;
    if (reading->lpVtbl->GetControllerButtonState(reading,ARRAYSIZE(buttons),buttons)<12) return FALSE;
    unsigned n=reading->lpVtbl->GetControllerAxisState(reading,ARRAYSIZE(values),values);
    unsigned found=0;
    for (unsigned i=0;i<n && i<info->controllerAxisCount && i<ARRAYSIZE(values);++i) {
        const GameInputRawDeviceReportItemInfo *item=info->controllerAxisInfo[i].inputReportItem;
        if (!item || !item->usageCount || item->usages[0].page!=1) continue;
        unsigned index=item->usages[0].id-0x30u;
        if (index<6) { axis[index]=values[i];found|=1u<<index; }
    }
    if (found!=63) return FALSE;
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
    if (p->pad.slot>=INPUT_PAD_SLOTS) { p->pad.sampled=FALSE;return; }
    asb_gamepad_detach(&p->pad,send?send_pad:NULL,input);
    GameInputRumbleParams stop={0};
    p->device->lpVtbl->SetRumbleState(p->device,&stop);
    p->rumble=stop;
    p->system=0;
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
        IGameInputReading *r=NULL;
        GameInputKind kind=p->sony?GameInputKindController:GameInputKindGamepad;
        if (FAILED(g->api->lpVtbl->GetCurrentReading(g->api,kind,p->device,&r))) {
            detach(p,input,TRUE);
            continue;
        }
        GameInputGamepadState s={0};
        BOOL valid=p->sony?sony_state(r,p->device,&s):r->lpVtbl->GetGamepadState(r,&s);
        r->lpVtbl->Release(r);
        if (!valid) { detach(p,input,TRUE);continue; }
        if (asb_gamepad_update(&p->pad,&status->gamepads,&used,s.buttons|p->system,s.leftTrigger,s.rightTrigger,
            s.leftThumbstickX,s.leftThumbstickY,s.rightThumbstickX,s.rightThumbstickY,send_pad,input) &&
            (g->buttons || p->sony)) exclusive=TRUE;
        rumble(p,status);
    }
    g->generation=status->generation;
    g->connection=status->connection;
    ReleaseSRWLockExclusive(&g->lock);
    if (exclusive!=g->exclusive) {
        g->api->lpVtbl->SetFocusPolicy(g->api,exclusive?
            GameInputExclusiveForegroundGuideButton|GameInputExclusiveForegroundShareButton:GameInputDefaultFocusPolicy);
        g->exclusive=exclusive;
    }
    return reading;
}

void vm_gamepads_close(VmGamepads *g,AsbInputSession *input)
{
    if (!g) return;
    if (g->exclusive) g->api->lpVtbl->SetFocusPolicy(g->api,GameInputDefaultFocusPolicy);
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
