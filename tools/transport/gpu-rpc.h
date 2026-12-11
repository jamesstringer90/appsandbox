/* Per-request command storage in a normal process-owned KMT allocation.
 * The VMBus escape carries an allocation identity and bounded byte range,
 * never a guest pointer. Requests retain their own reply until completion;
 * no process-global mailbox is borrowed while another caller is waiting. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "gpu-control.h"

#define ASB_GPU_RPC_MAGIC UINT64_C(0x31435052425341)
#define ASB_GPU_RPC_VERSION 1u
#define ASB_GPU_RPC_DATA_OFFSET 4096u
#define ASB_GPU_RPC_DATA_CAP (4u * 1024u * 1024u)
#define ASB_GPU_RPC_MAX_FRAME (ASB_GPU_RPC_DATA_OFFSET + ASB_GPU_RPC_DATA_CAP)
#define ASB_GPU_RPC_MAX_CLIENTS 4096u
#define ASB_GPU_RPC_FEATURE (UINT64_C(1) << 20)
#define ASB_D3D_FEATURE_SHARED_BUFFERS 2u
#define ASB_D3D_FEATURE_QUEUE_PROGRESS 16u
#define ASB_D3D_FEATURE_SURFACE_ADMISSION 64u
#define ASB_D3D_FEATURE_SHARED_BUFFER_SLICES 512u
#define ASB_GPU_RPC_REQUIRED_FEATURES (ASB_GPU_RPC_FEATURE | ASB_D3D_FEATURE_SURFACE_ADMISSION | \
    ASB_D3D_FEATURE_SHARED_BUFFERS | ASB_D3D_FEATURE_SHARED_BUFFER_SLICES | ASB_D3D_FEATURE_QUEUE_PROGRESS)
#define ASB_GPU_CONTROL_REQUIRED_FEATURES (ASB_GPU_RPC_REQUIRED_FEATURES | ASB_GPU_CONTROL_FEATURE_BLIT | \
    ASB_GPU_CONTROL_FEATURE_MEMORY_INFO | ASB_GPU_CONTROL_FEATURE_QUEUE_FAILURE | \
    ASB_GPU_CONTROL_FEATURE_BACKING_ACCOUNTING | ASB_GPU_CONTROL_FEATURE_EXACT_RPC_PROCESS | \
    ASB_GPU_CONTROL_FEATURE_CLIENT_EXIT | ASB_GPU_CONTROL_FEATURE_DEDICATED_LIMIT)
#define ASB_GPU_RPC_NOT_ACCEPTED UINT64_C(1)

/* INFO binds client to the escape's kernel process and device. Its request
 * has epoch/sequence/object/value zero; the reply supplies epoch, this magic
 * in object, and the worker's D3D feature mask in value. CALL uses object's
 * upper/lower halves for allocation key/metadata slot and value's upper/lower
 * halves for byte offset/frame size. Its worker notification status carries
 * the kernel-supplied Windows PID; its reply status is an HRESULT. */
typedef struct AsbGpuRpcFrame {
    uint64_t magic, epoch, client, sequence, completed;
    uint32_t version, frame_bytes, input_bytes, output_capacity;
    uint32_t reserved[2];
    uint8_t request[96];
    uint8_t reply[72];
    uint8_t padding[24];
} AsbGpuRpcFrame;

static inline int asb_gpu_rpc_range_valid(uint64_t allocation_bytes, uint64_t offset,
                                          uint64_t bytes)
{
    return !(offset % 65536) && bytes >= ASB_GPU_RPC_DATA_OFFSET &&
           bytes <= ASB_GPU_RPC_MAX_FRAME && offset <= allocation_bytes &&
           bytes <= allocation_bytes - offset;
}

#ifdef __cplusplus
static_assert(sizeof(AsbGpuRpcFrame) == 256, "RPC frame ABI");
static_assert(offsetof(AsbGpuRpcFrame, request) == 64, "RPC request offset");
static_assert(offsetof(AsbGpuRpcFrame, reply) == 160, "RPC reply offset");
#else
_Static_assert(sizeof(AsbGpuRpcFrame) == 256, "RPC frame ABI");
_Static_assert(offsetof(AsbGpuRpcFrame, request) == 64, "RPC request offset");
_Static_assert(offsetof(AsbGpuRpcFrame, reply) == 160, "RPC reply offset");
#endif
