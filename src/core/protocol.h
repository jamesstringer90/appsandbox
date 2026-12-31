#ifndef ASB_PROTOCOL_H
#define ASB_PROTOCOL_H

#include <stdint.h>
#include <string.h>

#define INPUT_MAGIC           0x4E495341u /* ASIN, little-endian */
#define INPUT_READY_MAGIC     0x59445249u /* IRDY */
#define INPUT_MOUSE_MOVE      0
#define INPUT_MOUSE_BUTTON    1
#define INPUT_MOUSE_WHEEL     2
#define INPUT_KEY             3
#define INPUT_KEYBOARD_QUERY  4
#define INPUT_KEYBOARD_REPLY  5
#define INPUT_KEY_PHYSICAL    6
#define INPUT_KEYBOARD_VERSION 2
#define INPUT_MOUSE_QUERY     7
#define INPUT_MOUSE_REPLY     8
#define INPUT_MOUSE_RELATIVE  9
#define INPUT_MOUSE_POSITION_QUERY 10
#define INPUT_MOUSE_POSITION_REPLY 11
#define INPUT_UNICODE          12
#define INPUT_UNICODE_ERROR    13
#define INPUT_KEYBOARD_UNICODE_VERSION 3
#define INPUT_PAD_QUERY        26u
#define INPUT_PAD_REPLY        27u
#define INPUT_PAD_STATUS       28u
#define INPUT_PAD_MOTORS       29u
#define INPUT_PAD_REMOVE       30u
#define INPUT_PAD_STATE        0x80u
#define INPUT_PAD_VERSION      1u
#define INPUT_PAD_SLOTS        4u
#define INPUT_MOUSE_VERSION   1
#define INPUT_MOUSE_NORMALIZED_VERSION 2
#define INPUT_MOUSE_NORMALIZED 1u
#define INPUT_MOUSE_ABSOLUTE_MAX 65535u

#define INPUT_BTN_LEFT        0
#define INPUT_BTN_RIGHT       1
#define INPUT_BTN_MIDDLE      2
#define INPUT_KEY_EXTENDED    1
#define INPUT_KEY_UP          2

/* All packets are 20 little-endian bytes, following the IRDY greeting.
 * QUERY/REPLY: param1 = keyboard version, param2 = echoed request ID, param3 = 0.
 * Without a matching reply, senders retain INPUT_KEY's legacy VK semantics.
 * KEY_PHYSICAL: param2 = set-1 make byte, EXTENDED = E0, UP = release.
 * With scan zero only, param1 identifies a Windows VK non-text function key
 * (Pause/Break, Print Screen, Sleep, or browser/media/launch keys).
 * MOUSE_QUERY/REPLY: param1 = mouse version, param2 = echoed request ID, param3 = 0.
 * Without a matching mouse reply, senders retain absolute mouse movement.
 * MOUSE_RELATIVE: param1/param2 = signed int32 X/Y deltas, param3 = 0.
 * POSITION_QUERY: param1 = request ID, param2/param3 = 0.
 * POSITION_REPLY: param1/param2 = physical guest-screen X/Y, param3 = request ID.
 * Both coordinates are INT32_MIN if the cursor position cannot be read.
 */
#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t type;
    uint32_t param1;
    uint32_t param2;
    uint32_t param3;
} InputPacket;
#pragma pack(pop)

static inline uint32_t input_keyboard_version(uint32_t requested)
{
    return requested >= INPUT_KEYBOARD_UNICODE_VERSION ? INPUT_KEYBOARD_UNICODE_VERSION :
           requested >= INPUT_KEYBOARD_VERSION ? INPUT_KEYBOARD_VERSION : 1;
}

static inline InputPacket input_pad_reply(const InputPacket *query)
{
    InputPacket reply={INPUT_MAGIC,INPUT_PAD_REPLY,
        query->param1==INPUT_PAD_VERSION && !query->param3?INPUT_PAD_VERSION:0,query->param2,0};
    return reply;
}

static inline InputPacket input_pad_status(uint32_t active,uint32_t error,uint32_t slot)
{
    InputPacket reply={INPUT_MAGIC,INPUT_PAD_STATUS,active,error,slot};
    return reply;
}

static inline InputPacket input_pad_state(uint32_t slot,uint32_t buttons,uint32_t lt,uint32_t rt,
                                          int lx,int ly,int rx,int ry)
{
    InputPacket p={INPUT_MAGIC,INPUT_PAD_STATE|(slot<<8)|(lt<<10)|(rt<<20),buttons,
                   (uint16_t)lx|((uint32_t)(uint16_t)ly<<16),(uint16_t)rx|((uint32_t)(uint16_t)ry<<16)};
    return p;
}

typedef struct {
    uint16_t buttons,left_trigger,right_trigger;
    int16_t lx,ly,rx,ry;
} InputPadState;

static inline int input_pad_decode(const InputPacket *p,uint32_t *slot,InputPadState *state)
{
    if (p->type==INPUT_PAD_REMOVE) {
        *slot=p->param1;
        return *slot<INPUT_PAD_SLOTS && !p->param2 && !p->param3;
    }
    if ((p->type&255)!=INPUT_PAD_STATE || (p->type>>30) || p->param1>65535) return 0;
    *slot=(p->type>>8)&3;
    state->buttons=(uint16_t)p->param1;
    state->left_trigger=(p->type>>10)&1023;
    state->right_trigger=(p->type>>20)&1023;
    state->lx=(int16_t)p->param2;
    state->ly=(int16_t)(p->param2>>16);
    state->rx=(int16_t)p->param3;
    state->ry=(int16_t)(p->param3>>16);
    return 1;
}

#define ASB_USB_PORTS 12u
#define USB_EJECT_CAPABILITY "usb_eject:supported"
#define USB_WATCH "usb_watch:"
#define USB_EJECT "usb_eject:"
#define USB_REPORT "usb_storage:"
#define USB_KEY_LENGTH 16
#define USB_WATCH_SIZE (sizeof(USB_WATCH) + ASB_USB_PORTS * USB_KEY_LENGTH)
#define USB_REPORT_SIZE (sizeof(USB_REPORT) + 1 + USB_KEY_LENGTH)

typedef enum {
    USB_STORAGE_CONNECTED = 0,
    USB_STORAGE_OFFLINE = 'o',
    USB_STORAGE_EJECTING = 'p',
    USB_STORAGE_BUSY = 'b',
    USB_STORAGE_EJECTED = 'e',
    USB_STORAGE_RELEASING = 'r',
    USB_STORAGE_MANUAL = 'm',
    USB_STORAGE_FAILED = 'f'
} UsbStorageState;

typedef struct {
    uint32_t token;
    uint16_t vendor, product;
} UsbStorageKey;

static inline int usb_key_equal(UsbStorageKey a, UsbStorageKey b)
{
    return a.token == b.token && a.vendor == b.vendor && a.product == b.product;
}

static inline void usb_key_write(char *out, UsbStorageKey key)
{
    uint64_t value = ((uint64_t)key.token << 32) | ((uint32_t)key.vendor << 16) | key.product;
    out[USB_KEY_LENGTH] = 0;
    for (int i = USB_KEY_LENGTH; i--;) {
        out[i] = "0123456789abcdef"[value & 15];
        value >>= 4;
    }
}

static inline int usb_keys_read(const char *text, UsbStorageKey *keys, unsigned capacity)
{
    size_t size = strlen(text);
    if (size % USB_KEY_LENGTH || size > capacity * USB_KEY_LENGTH) return -1;
    for (unsigned i = 0; i < size / USB_KEY_LENGTH; ++i) {
        uint64_t value = 0;
        for (int j = 0; j < USB_KEY_LENGTH; ++j) {
            unsigned c = (unsigned char)*text++;
            if (c >= '0' && c <= '9') c -= '0';
            else if (c >= 'a' && c <= 'f') c -= 'a' - 10;
            else return -1;
            value = (value << 4) | c;
        }
        keys[i].token = (uint32_t)(value >> 32);
        keys[i].vendor = (uint16_t)(value >> 16);
        keys[i].product = (uint16_t)value;
        if (!keys[i].token) return -1;
    }
    return (int)(size / USB_KEY_LENGTH);
}

#define DISPLAY_HDR_DISABLE "display_hdr:0"
#define DISPLAY_HDR_ENABLE  "display_hdr:1"

static inline int display_hdr_request(const char *command, int *enabled)
{
    if (!strcmp(command, DISPLAY_HDR_ENABLE)) *enabled = 1;
    else if (!strcmp(command, DISPLAY_HDR_DISABLE)) *enabled = 0;
    else return 0;
    return 1;
}

static inline const char *display_hdr_report(int state)
{
    return state < 0 ? "display_hdr:unsupported" :
           state ? "display_hdr:enabled" : "display_hdr:disabled";
}

static inline int display_hdr_parse(const char *line, int *state)
{
    if (strncmp(line, "display_hdr:", sizeof("display_hdr:") - 1)) return 0;
    *state = !strcmp(line, display_hdr_report(1)) ? 1 :
             !strcmp(line, display_hdr_report(0)) ? 0 : -1;
    return 1;
}

#define DISPLAY_GPU_MAGIC     0x50475341u
#define DISPLAY_GPU_VERSION   3
#define DISPLAY_GPU_QUERY     1
#define DISPLAY_GPU_CAPS      2
#define DISPLAY_GPU_OFFER     3
#define DISPLAY_GPU_READY     4
#define DISPLAY_GPU_RESIZE    5
#define DISPLAY_GPU_RESIZED   6
#define DISPLAY_GPU_SNAPSHOT  7
#define DISPLAY_GPU_PRESENTED 8
#define DISPLAY_GPU_SLOTS     3
#define DISPLAY_GPU_CAP_RESIZE 1u
#define DISPLAY_GPU_CAP_IVSHMEM 2u
#define DISPLAY_GPU_CAP_FENCE 4u
#define DISPLAY_GPU_CAP_REFRESH 8u
#define DISPLAY_GPU_CAP_SNAPSHOT 16u
#define DISPLAY_GPU_COLOR_PQ 32u
#define DISPLAY_GPU_CAP_SCRGB 64u
#define DISPLAY_GPU_CAP_PRESENTED 128u
#define DISPLAY_GPU_OUTPUT_SDR 256u
#define DISPLAY_GPU_OUTPUT_HDR 512u
#define DISPLAY_GPU_CAP_TEXTURE 1024u
#define DISPLAY_GPU_CAP_INITIAL_SIZE 2048u
#define DISPLAY_GPU_CAP_SMALL_MODES 4096u
/* For CAPS/RESIZE, handle carries rounded Hz in the low 32 bits and
   the monitor rate in mHz in the high 32 bits, including whole Hz. */
#define DISPLAY_GPU_CAP_MONITOR_RATE 32768u
#define DISPLAY_GPU_FENCE_SLOTS (DISPLAY_GPU_SLOTS * 2)
#define DISPLAY_SIZE_GUEST    0u
#define DISPLAY_SIZE_WINDOW   1u
#define DISPLAY_MIN_DIMENSION 64u
#define DISPLAY_MIN_WINDOWS_WIDTH 480u
#define DISPLAY_MIN_WINDOWS_HEIGHT 360u
#define DISPLAY_LEGACY_MIN_WIDTH 1024u
#define DISPLAY_LEGACY_MIN_HEIGHT 768u
#define DISPLAY_MAX_WIDTH     7680u
#define DISPLAY_MAX_HEIGHT    4320u
#define DISPLAY_MIN_REFRESH   24u
#define DISPLAY_MAX_REFRESH   120u
#define DISPLAY_MAX_WINDOWS_REFRESH 240u

/* Shared by the Windows IDD and its session helper. The second raw
   timing keeps a valid path until the requested mode is selected. */
#define DISPLAY_PV_PRODUCT_ID 3u
#define DISPLAY_PV_BASE_WIDTH 1920u
#define DISPLAY_PV_BASE_HEIGHT 1080u
#define DISPLAY_PV_BASE_REFRESH DISPLAY_MAX_WINDOWS_REFRESH

static inline uint32_t display_millihertz(uint32_t numerator, uint32_t denominator)
{
    if (!denominator) return 0;
    uint64_t rate = ((uint64_t)numerator * 1000 + denominator / 2) / denominator;
    return rate >= DISPLAY_MIN_REFRESH * 1000u && rate <= UINT32_MAX ? (uint32_t)rate : 0;
}

static inline uint32_t display_round_hz(uint32_t millihertz)
{
    return (uint32_t)(((uint64_t)millihertz + 500) / 1000);
}

typedef struct {
    uint32_t width, height;
} DisplayWindowSize;

static inline DisplayWindowSize display_window_minimum(int windows_guest, int small_modes)
{
    DisplayWindowSize size;
    size.width = !small_modes ? DISPLAY_LEGACY_MIN_WIDTH : windows_guest ? DISPLAY_MIN_WINDOWS_WIDTH : DISPLAY_MIN_DIMENSION;
    size.height = !small_modes ? DISPLAY_LEGACY_MIN_HEIGHT : windows_guest ? DISPLAY_MIN_WINDOWS_HEIGHT : DISPLAY_MIN_DIMENSION;
    return size;
}

static inline DisplayWindowSize display_window_size(uint32_t width, uint32_t height, DisplayWindowSize minimum, int fit)
{
    if (width > DISPLAY_MAX_WIDTH) width = DISPLAY_MAX_WIDTH;
    if (height > DISPLAY_MAX_HEIGHT) height = DISPLAY_MAX_HEIGHT;
    if (fit && width && height && (width < minimum.width || height < minimum.height)) {
        if (width * minimum.height < height * minimum.width)
            height = (height * minimum.width + width / 2) / width;
        else
            width = (width * minimum.height + height / 2) / height;
    }
    DisplayWindowSize size;
    size.width = width < minimum.width ? minimum.width : width > DISPLAY_MAX_WIDTH ? DISPLAY_MAX_WIDTH : width;
    size.height = height < minimum.height ? minimum.height : height > DISPLAY_MAX_HEIGHT ? DISPLAY_MAX_HEIGHT : height;
    return size;
}

static inline int display_frame_is_hdr(int state, int fp16, int pq, uint64_t flags)
{
    uint64_t range = flags & (DISPLAY_GPU_OUTPUT_HDR | DISPLAY_GPU_OUTPUT_SDR);
    return pq || (fp16 && (range == DISPLAY_GPU_OUTPUT_HDR || (!range && state > 0)));
}

static inline int display_hdr_frame_state(int state, int fp16, int pq, uint64_t flags)
{
    int hdr = display_frame_is_hdr(state, fp16, pq, flags);
    return state == hdr ? state : -1;
}

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t type;
    uint64_t session;
    uint64_t handle;
    uint64_t reserved;
    uint32_t process_id;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t status;
    uint32_t version;
    uint32_t slot;
} DisplayGpuPacket;
#pragma pack(pop)

#endif
