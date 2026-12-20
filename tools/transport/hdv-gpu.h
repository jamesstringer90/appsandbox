#pragma once
#include <stddef.h>
#include "gpu-control.h"

#define ASB_HDV_GPU_VENDOR_ID 0x1234u
#define ASB_HDV_GPU_DEVICE_ID 0xf04du
#define ASB_HDV_GPU_VERSION 1u
#define ASB_HDV_GPU_COMPUTE 2u
#define ASB_HDV_GPU_CLOCK 4u
#define ASB_HDV_GPU_NATIVE_HEAP 8u
#define ASB_HDV_GPU_DISPLAY_NOTIFY 16u
#define ASB_HDV_GPU_QUEUE_NOTIFY 32u
#define ASB_HDV_GPU_NATIVE_TEXTURE 64u
#define ASB_HDV_GPU_QUEUE_PENDING 1u
#define ASB_HDV_GPU_CONTROL_BYTES 131072u
#define ASB_HDV_GPU_REPLY_BYTES 65536u
#define ASB_HDV_GPU_PUBLISH_SURFACE 0x10000u
#define ASB_HDV_GPU_OPEN_SURFACE 0x10001u
#define ASB_HDV_GPU_DROP_SURFACE 0x10002u
#define ASB_HDV_GPU_EXECUTE 0x10003u
#define ASB_HDV_GPU_PUBLISH_RPC 0x10004u
#define ASB_HDV_GPU_PUBLISH_EXISTING 0x10005u
#define ASB_HDV_GPU_BIND_EXISTING 0x10006u
#define ASB_HDV_GPU_DISPLAY_EVENT 0x10007u
#define ASB_HDV_GPU_DISPLAY 0x20000u
#define ASB_HDV_GPU_DISPLAY_RELEASE 1u
#define ASB_HDV_GPU_RPC_DISPLAY_NOTIFY (UINT32_C(1) << 26)
#define ASB_HDV_GPU_RPC_EXISTING_HEAP (UINT32_C(1) << 27)
#define ASB_HDV_GPU_RPC_STAGING (UINT32_C(1) << 28)
#define ASB_HDV_GPU_RPC_WRITE_WATCH (UINT32_C(1) << 29)
#define ASB_HDV_GPU_RPC_MAPPING (UINT32_C(1) << 30)

typedef struct AsbHdvGpuRequest {
    uint32_t process_id, process_key;
    uint64_t device;
    AsbGpuSurfaceAdmission message;
} AsbHdvGpuRequest;

typedef struct AsbHdvGpuControl {
    uint64_t epoch, completed;
    uint32_t version, status;
    uint64_t adapter_luid;
    AsbGpuSurfaceAdmission replies[ASB_GPU_CONTROL_MAX_PENDING];
    uint32_t capabilities, clock_version;
    AsbGpuControlMessage clock;
    uint64_t displayClient, displaySession;
    AsbGpuBudgetPage budget;
    uint32_t queueStatus[ASB_GPU_CONTROL_MAX_PENDING];
    uint8_t padding[ASB_HDV_GPU_REPLY_BYTES - 56 - sizeof(AsbGpuBudgetPage) - sizeof(AsbGpuControlMessage) -
                    ASB_GPU_CONTROL_MAX_PENDING * sizeof(uint32_t) -
                    ASB_GPU_CONTROL_MAX_PENDING * sizeof(AsbGpuSurfaceAdmission)];
    uint64_t submitted;
    AsbHdvGpuRequest requests[ASB_GPU_CONTROL_MAX_PENDING];
} AsbHdvGpuControl;

#ifdef __cplusplus
static_assert(offsetof(AsbHdvGpuControl, submitted) == ASB_HDV_GPU_REPLY_BYTES &&
              sizeof(AsbHdvGpuControl) <= ASB_HDV_GPU_CONTROL_BYTES);
#else
_Static_assert(offsetof(AsbHdvGpuControl, submitted) == ASB_HDV_GPU_REPLY_BYTES &&
               sizeof(AsbHdvGpuControl) <= ASB_HDV_GPU_CONTROL_BYTES, "HDV control ABI");
#endif
