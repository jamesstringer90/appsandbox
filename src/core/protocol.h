#ifndef ASB_PROTOCOL_H
#define ASB_PROTOCOL_H

#include <stdint.h>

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

#define DISPLAY_GPU_MAGIC     0x50475341u
#define DISPLAY_GPU_VERSION   3
#define DISPLAY_GPU_QUERY     1
#define DISPLAY_GPU_CAPS      2
#define DISPLAY_GPU_OFFER     3
#define DISPLAY_GPU_READY     4
#define DISPLAY_GPU_RESIZE    5
#define DISPLAY_GPU_RESIZED   6
#define DISPLAY_GPU_SNAPSHOT  7
#define DISPLAY_GPU_SLOTS     3
#define DISPLAY_GPU_CAP_RESIZE 1u
#define DISPLAY_GPU_CAP_IVSHMEM 2u
#define DISPLAY_GPU_CAP_FENCE 4u
#define DISPLAY_GPU_CAP_REFRESH 8u
#define DISPLAY_GPU_CAP_SNAPSHOT 16u
#define DISPLAY_GPU_COLOR_PQ 32u
#define DISPLAY_GPU_FENCE_SLOTS (DISPLAY_GPU_SLOTS * 2)
#define DISPLAY_SIZE_GUEST    0u
#define DISPLAY_SIZE_WINDOW   1u
#define DISPLAY_MIN_WIDTH     1024u
#define DISPLAY_MIN_HEIGHT    768u
#define DISPLAY_MAX_WIDTH     7680u
#define DISPLAY_MAX_HEIGHT    4320u
#define DISPLAY_MIN_REFRESH   24u
#define DISPLAY_MAX_REFRESH   120u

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

/* ---- Gamepad passthrough (ASB_CH_GAMEPAD, service port 10) ----
 * The host polls physical XInput controllers and streams their state to the
 * guest; the guest agent (appsandbox-gamepad.exe) applies it to a virtual
 * Xbox 360 controller (ViGEmBus) so games in the VM see a real gamepad.
 * HCS has no USB passthrough (same layer as WSL2/Windows Sandbox), so this
 * is a paravirtual channel, not device forwarding.
 * After the GRDY greeting both sides exchange fixed 36-byte GamepadPackets.
 * STATE carries the full state of one controller; UNPLUG tells the guest to
 * drop the virtual device for that slot. buttons uses the XUSB_GAMEPAD_*
 * flags (numerically identical to XInput's wButtons); triggers are 0-255;
 * sticks are signed 16-bit. seq is a per-slot monotonic counter used only
 * for diagnostics.
 * RUMBLE travels guest->host over the same socket: when a game in the VM
 * rumbles the virtual pad (XInputSetState), ViGEmBus notifies the guest
 * agent, which forwards the motor values back; the host applies them to the
 * physical controller with XInputSetState. For RUMBLE packets the buttons
 * field is reinterpreted as the left motor in the low 16 bits and the right
 * motor in the high 16 bits (0-65535, XInput's native range). The struct
 * size is deliberately fixed at 36 bytes so old and new peers stay
 * wire-compatible: older guests ignore unknown packet types, and older
 * hosts never send RUMBLE.
 */
#define GAMEPAD_MAGIC        0x58504741u /* AGPX, little-endian */
#define GAMEPAD_READY_MAGIC  0x59445247u /* GRDY */
#define GAMEPAD_VERSION      1
#define GAMEPAD_SLOTS        4
#define GAMEPAD_STATE        1
#define GAMEPAD_UNPLUG       2
#define GAMEPAD_RUMBLE       3

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;          /* GAMEPAD_MAGIC */
    uint32_t type;           /* GAMEPAD_STATE | GAMEPAD_UNPLUG | GAMEPAD_RUMBLE */
    uint32_t slot;           /* XInput user index, 0..GAMEPAD_SLOTS-1 */
    uint32_t buttons;        /* XUSB_GAMEPAD_* flags (STATE); packed L/R motors 0-65535 (RUMBLE) */
    uint16_t trigger_left;   /* 0-255 */
    uint16_t trigger_right;  /* 0-255 */
    int16_t  thumb_lx;       /* -32768..32767 */
    int16_t  thumb_ly;
    int16_t  thumb_rx;
    int16_t  thumb_ry;
    uint32_t seq;            /* per-slot monotonic counter (diagnostics) */
    uint32_t version;        /* GAMEPAD_VERSION */
} GamepadPacket;             /* 36 bytes */
#pragma pack(pop)

#endif
