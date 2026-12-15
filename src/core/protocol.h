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
#define INPUT_MOUSE_VERSION   1
#define INPUT_MOUSE_NORMALIZED_VERSION 2
#define INPUT_MOUSE_NORMALIZED 1u
#define INPUT_MOUSE_ABSOLUTE_MAX 65535u

#define INPUT_BTN_LEFT        0
#define INPUT_BTN_RIGHT       1
#define INPUT_BTN_MIDDLE      2
#define INPUT_BTN_X1          3
#define INPUT_BTN_X2          4
#define INPUT_KEY_EXTENDED    1
#define INPUT_KEY_UP          2

/* All packets are 20 little-endian bytes, following the IRDY greeting.
 * QUERY/REPLY: param1 = keyboard version, param2 = echoed request ID, param3 = 0.
 * Without a matching reply, senders retain INPUT_KEY's legacy VK semantics.
 * KEY_PHYSICAL: param2 = set-1 make byte, EXTENDED = E0, UP = release.
 * With scan zero only, param1 identifies a Windows VK non-text function key
 * (Pause/Break, Print Screen, Sleep, or browser/media/launch keys).
 * MOUSE_BUTTON: param1 = INPUT_BTN_*, param2 = 1 down / 0 up. Guests that
 * predate INPUT_BTN_X1/X2 ignore those buttons.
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
#define DISPLAY_GPU_FENCE_SLOTS (DISPLAY_GPU_SLOTS * 2)
#define DISPLAY_SIZE_GUEST    0u
#define DISPLAY_SIZE_WINDOW   1u
#define DISPLAY_MIN_WIDTH     1024u
#define DISPLAY_MIN_HEIGHT    768u
#define DISPLAY_MAX_WIDTH     7680u
#define DISPLAY_MAX_HEIGHT    4320u
#define DISPLAY_MIN_REFRESH   24u
#define DISPLAY_MAX_REFRESH   120u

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
