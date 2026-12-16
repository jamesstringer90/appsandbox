#pragma once
#include "input_router.h"
#include <string.h>

typedef struct {
    unsigned faces,slot,sequence,sampled;
    InputPacket last;
    uint64_t start;
    uint8_t effect[8];
} AsbGamepad;

typedef struct {
    float low,high,left,right;
} AsbRumble;

static inline int asb_gamepad_axis(float v)
{
    if (v>=1) return 32767;
    if (v<=-1) return -32768;
    return v<0?(int)(v*32768-0.5f):v>0?(int)(v*32767+0.5f):0;
}

static inline unsigned asb_gamepad_trigger(float v)
{
    return v>=1?1023:v>0?(unsigned)(v*1023+0.5f):0;
}

static inline void asb_gamepad_detach(AsbGamepad *p,AsbInputEmit send,void *context)
{
    if (p->slot<INPUT_PAD_SLOTS && send) {
        InputPacket packet={INPUT_MAGIC,INPUT_PAD_REMOVE,p->slot,0,0};
        send(context,&packet);
    }
    memset(p,0,sizeof(*p));
    p->slot=INPUT_PAD_SLOTS;
}

static inline int asb_gamepad_update(AsbGamepad *p,const AsbGamepadStatus *status,unsigned *used,
    unsigned buttons,float lt,float rt,float lx,float ly,float rx,float ry,AsbInputEmit send,void *context)
{
    unsigned faces=buttons&0x3c;
    int claim=(faces&~p->faces) && p->sampled;
    p->faces=faces;p->sampled=1;
    if (p->slot>=INPUT_PAD_SLOTS) {
        if (!claim) return 0;
        unsigned slot=0;
        while (slot<INPUT_PAD_SLOTS && (*used&(1u<<slot))) ++slot;
        if (slot==INPUT_PAD_SLOTS) return 0;
        p->slot=slot;
        p->sequence=status->motor_sequence[slot];
    }
    *used|=1u<<p->slot;
    InputPacket packet=input_pad_state(p->slot,buttons,asb_gamepad_trigger(lt),asb_gamepad_trigger(rt),
        asb_gamepad_axis(lx),asb_gamepad_axis(ly),asb_gamepad_axis(rx),asb_gamepad_axis(ry));
    if (memcmp(&packet,&p->last,sizeof(packet)) && send(context,&packet)) p->last=packet;
    return p->last.magic!=0;
}

static inline AsbRumble asb_gamepad_rumble(AsbGamepad *p,const AsbGamepadStatus *status,uint64_t now)
{
    AsbRumble state={0};
    if (p->slot>=INPUT_PAD_SLOTS) return state;
    if (p->sequence!=status->motor_sequence[p->slot]) {
        p->sequence=status->motor_sequence[p->slot];
        memcpy(p->effect,status->motors[p->slot],sizeof(p->effect));
        p->start=now;
    }
    const uint8_t *m=p->effect;
    unsigned duration=m[5]*10u,period=duration+m[6]*10u;
    uint64_t elapsed=now-p->start;
    if (duration && elapsed/period<=m[7] && elapsed%period<duration) {
        if (m[0]&2) state.low=(m[3]>100?100:m[3])/100.f;
        if (m[0]&1) state.high=(m[4]>100?100:m[4])/100.f;
        if (m[0]&8) state.left=(m[1]>100?100:m[1])/100.f;
        if (m[0]&4) state.right=(m[2]>100?100:m[2])/100.f;
    }
    return state;
}
