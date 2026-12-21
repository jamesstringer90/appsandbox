#pragma once

static const GUID ASB_PAD_INTERFACE={0x59d0333f,0x7f3a,0x402d,{0xac,0x07,0x13,0x32,0x10,0x82,0x2b,0x6e}};
#define ASB_PAD_COUNT 4
#define ASB_PAD_UPDATE CTL_CODE(FILE_DEVICE_UNKNOWN,0x901,METHOD_BUFFERED,FILE_WRITE_DATA|FILE_READ_DATA)
#define ASB_PAD_POLL CTL_CODE(FILE_DEVICE_UNKNOWN,0x902,METHOD_BUFFERED,FILE_WRITE_DATA|FILE_READ_DATA)
#define ASB_PAD_VERSION 1

typedef struct {
    USHORT buttons,left_trigger,right_trigger;
    SHORT lx,ly,rx,ry;
} AsbPadState;

typedef struct {
    ULONG version,slot,connected;
    AsbPadState state;
} AsbPadUpdate;

typedef struct {
    ULONG version,active;
    struct {
        ULONG sequence;
        UCHAR mask,left_trigger,right_trigger,low,high,duration,delay,repeat;
    } motors[ASB_PAD_COUNT];
} AsbPadFeedback;
