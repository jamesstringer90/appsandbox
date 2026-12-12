#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "gpu-rpc.h"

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

static inline int asb_gpu_rpc_decode_request(const AsbGpuControlMessage *message,
                                             const AsbGpuRpcFrame *frame,
                                             AsbD3DRequest *request)
{
    const uint32_t bytes = (uint32_t)message->value;
    if (bytes < ASB_GPU_RPC_DATA_OFFSET || bytes > ASB_GPU_RPC_MAX_FRAME ||
        frame->magic != ASB_GPU_RPC_MAGIC || frame->version != ASB_GPU_RPC_VERSION ||
        frame->epoch != message->epoch || frame->client != message->client ||
        frame->sequence != message->sequence || frame->frame_bytes != bytes ||
        frame->input_bytes > bytes - ASB_GPU_RPC_DATA_OFFSET ||
        frame->output_capacity > bytes - ASB_GPU_RPC_DATA_OFFSET ||
        (frame->completed && frame->completed != frame->sequence) ||
        frame->reserved[0] || frame->reserved[1])
        return 0;
    for (size_t i = 0; i < sizeof(frame->padding); ++i) {
        if (frame->padding[i])
            return 0;
    }
    memcpy(request, frame->request, sizeof(*request));
    return request->client == message->client && request->epoch == message->epoch &&
           request->sequence == message->sequence && request->dataBytes == frame->input_bytes;
}

static inline AsbGpuControlMessage asb_gpu_rpc_receipt(const AsbGpuControlMessage *message,
                                                       uint32_t status, uint64_t object, uint64_t value)
{
    AsbGpuControlMessage receipt = *message;
    receipt.type = ASB_GPU_CONTROL_COMPLETE;
    receipt.status = status;
    receipt.reserved = 0;
    receipt.object = object;
    receipt.value = value;
    return receipt;
}

static inline int asb_gpu_rpc_completed(const AsbGpuRpcFrame *frame, const AsbGpuRpcFrame *completed)
{
    return completed->magic == frame->magic && completed->version == frame->version &&
           completed->epoch == frame->epoch && completed->client == frame->client &&
           completed->sequence == frame->sequence && completed->completed == frame->sequence &&
           completed->frame_bytes == frame->frame_bytes && completed->input_bytes == frame->input_bytes &&
           completed->output_capacity == frame->output_capacity;
}

#ifdef __cplusplus
static_assert(sizeof(AsbD3DRequest) == 96, "request ABI");
static_assert(offsetof(AsbD3DRequest, args) == 32, "request arguments ABI");
static_assert(sizeof(AsbD3DReply) == 72, "reply ABI");
#endif
