#pragma once
#include <stdint.h>
#define ASB_DIRECT_DISPLAY_MAGIC UINT64_C(0x31574444425341)
#define ASB_DIRECT_HELLO 1u
#define ASB_DIRECT_FRAME 2u
#define ASB_DIRECT_ACK 3u
#define ASB_DIRECT_SOURCE_LOST 4u
#define ASB_DIRECT_SOURCE_EVENTS 1u /* HELLO.sequence; legacy clients send zero. */
#define ASB_DIRECT_SLOTS 3u
#define ASB_GPU_DISPLAY_SOCKET_NAME "gpu-viewer.sock"
#define ASB_DIRECT_MAX_STORAGE_BYTES (UINT64_C(3) * 256 * 1024 * 1024)
typedef struct AsbDirectFrame {
    uint64_t magic;
    uint32_t type, slot;
    uint64_t sequence, generation;
    uint32_t width, height, format, rowPitch;
    uint32_t sourcePid, reserved;
    uint64_t offset, bytes;
    char path[512];
} AsbDirectFrame;

static inline uint32_t asb_direct_format_bytes(uint32_t format)
{
    return format == 10 ? 8 : (format == 28 || format == 87) ? 4 : 0;
}

static inline int asb_direct_ack_matches(const AsbDirectFrame *ack, uint64_t generation,
                                         uint64_t sequence, unsigned state)
{
    return ack->type == ASB_DIRECT_ACK && ack->generation == generation &&
           ack->sequence == sequence && state == 2;
}
#ifdef __cplusplus
static_assert(sizeof(AsbDirectFrame) == 584, "direct display ABI");
#else
_Static_assert(sizeof(AsbDirectFrame) == 584, "direct display ABI");
#endif
