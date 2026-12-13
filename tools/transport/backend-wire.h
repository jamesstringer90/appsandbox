#pragma once
#include <stdint.h>
#include <stddef.h>
#include "gpu-rpc.h"
#include "standard-surface.h"

#define ASB_D3D_BUFFER_MAX_BITS 28u
#define ASB_D3D_BUFFER_MAX_BYTES (UINT64_C(1) << ASB_D3D_BUFFER_MAX_BITS)
#define ASB_D3D_BUFFER_CPU_READ_WRITE 4u
#define ASB_D3D_SHARED_BUFFER_ALIGNED 1u
#define ASB_D3D_SHARED_BUFFER_ALIGNMENT_ANCHOR 2u
#define ASB_D3D_SHARED_BUFFER_EXTERNAL_HEAP 3u

enum AsbD3DOp {
    ASB_D3D_RELEASE = 2,
    ASB_D3D_RELEASE_CLIENT = 8,
    ASB_D3D_OPEN_PRIMARY_SURFACE = 30,
    ASB_D3D_OPEN_SHARED_BUFFER = 34,
};

typedef struct AsbD3DRequest {
    uint64_t sequence, epoch, client;
    uint32_t opcode, dataBytes;
    uint64_t args[8];
} AsbD3DRequest;

typedef struct AsbD3DReply {
    uint32_t status, dataBytes;
    uint64_t values[8];
} AsbD3DReply;

#ifdef __cplusplus
static_assert(sizeof(AsbD3DRequest) == 96, "request ABI");
static_assert(offsetof(AsbD3DRequest, args) == 32, "request arguments ABI");
static_assert(sizeof(AsbD3DReply) == 72, "reply ABI");
#endif
