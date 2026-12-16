/* GPU control notifications. Payloads remain in the shared GPU aperture;
 * this bounded, versioned stream carries only ownership/completion tickets.
 * All fields are little endian; neither endpoint transmits a pointer. */
#pragma once
#include <stdint.h>
#include "standard-surface.h"
#define ASB_GPU_CONTROL_MAGIC UINT64_C(0x314c5443425341)
#define ASB_GPU_CONTROL_VERSION 7u
#define ASB_GPU_CONTROL_HELLO 1u
#define ASB_GPU_CONTROL_COMPLETE 3u
#define ASB_GPU_CONTROL_PROCESS_EXIT 4u
#define ASB_GPU_CONTROL_QUEUE_CREATE 5u
#define ASB_GPU_CONTROL_QUEUE_SUBMITTED 6u
#define ASB_GPU_CONTROL_QUEUE_COMPLETED 7u
#define ASB_GPU_CONTROL_QUEUE_RELEASE 8u
#define ASB_GPU_CONTROL_NATIVE_WAIT 9u
#define ASB_GPU_CONTROL_NATIVE_WAIT_ACCEPTED 10u
#define ASB_GPU_CONTROL_RELEASE_ACK 11u
#define ASB_GPU_CONTROL_CREATE_SYNC_QUEUE 12u
#define ASB_GPU_CONTROL_DROP_SYNC_QUEUE 13u
#define ASB_GPU_CONTROL_FUTURE_WAIT 14u
#define ASB_GPU_CONTROL_FENCE_WAKE 15u
#define ASB_GPU_CONTROL_DROP_FENCE_WAIT 16u
#define ASB_GPU_CONTROL_RESERVE_SURFACE 17u
#define ASB_GPU_CONTROL_CANCEL_SURFACE 18u
#define ASB_GPU_CONTROL_SURFACE_RETIRED 19u
#define ASB_GPU_CONTROL_RPC_INFO 20u
#define ASB_GPU_CONTROL_RPC_CALL 21u
#define ASB_GPU_CONTROL_QUERY_MEMORY 22u
#define ASB_GPU_CONTROL_MEMORY_INFO 23u
#define ASB_GPU_CONTROL_BLIT 24u
#define ASB_GPU_CONTROL_BLIT_ACCEPTED 25u
#define ASB_GPU_CONTROL_SURFACE_CLOSED 26u
#define ASB_GPU_CONTROL_CLOCK_ANCHOR 27u
#define ASB_GPU_CONTROL_QUERY_CLOCK 28u
#define ASB_GPU_CONTROL_CLOCK_SAMPLE 29u
#define ASB_GPU_CONTROL_QUEUE_FAILED 31u
#define ASB_GPU_CONTROL_PREPARE_EXTERNAL_HEAP 32u
#define ASB_GPU_CONTROL_EXTERNAL_HEAP_RESULT 33u
#define ASB_GPU_CONTROL_CLIENT_EXIT 34u
#define ASB_GPU_CONTROL_PREPARE_SYSTEM_HEAP 35u
#define ASB_GPU_CONTROL_SYSTEM_HEAP_RELEASED 36u
#define ASB_GPU_CONTROL_NATIVE_SHARE_PUBLISHED 37u
#define ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED 38u
#define ASB_GPU_CONTROL_NATIVE_SHARE_OPEN 39u
#define ASB_GPU_CONTROL_NATIVE_SHARE_RESULT 40u
#define ASB_GPU_CONTROL_NATIVE_SHARE_DROP_VIEW 41u
#define ASB_GPU_CONTROL_DISPLAY_MODE 42u
#define ASB_GPU_CONTROL_FEATURE_MEMORY_INFO (UINT64_C(1) << 21)
#define ASB_GPU_CONTROL_FEATURE_BLIT (UINT64_C(1) << 25)
#define ASB_GPU_CONTROL_FEATURE_CLOCK (UINT64_C(1) << 32)
#define ASB_GPU_CONTROL_FEATURE_QUEUE_FAILURE (UINT64_C(1) << 34)
#define ASB_GPU_CONTROL_FEATURE_EXTERNAL_HEAP (UINT64_C(1) << 35)
#define ASB_GPU_CONTROL_FEATURE_BACKING_ACCOUNTING (UINT64_C(1) << 36)
#define ASB_GPU_CONTROL_FEATURE_DEDICATED_LIMIT (UINT64_C(1) << 37)
#define ASB_GPU_CONTROL_FEATURE_EXACT_RPC_PROCESS (UINT64_C(1) << 38)
#define ASB_GPU_CONTROL_FEATURE_CLIENT_EXIT (UINT64_C(1) << 39)
#define ASB_GPU_CONTROL_FEATURE_SYSTEM_MEMORY (UINT64_C(1) << 40)
#define ASB_GPU_CONTROL_FEATURE_NATIVE_ALLOCATION (UINT64_C(1) << 41)
#define ASB_GPU_CONTROL_FEATURE_SHARED_BUDGET (UINT64_C(1) << 42)
#define ASB_GPU_BLIT_MAX_RECTS 8192u
typedef struct AsbGpuSystemMemoryRange {
    uint64_t offset, bytes;
} AsbGpuSystemMemoryRange;
typedef struct AsbGpuRect {
    int32_t left, top, right, bottom;
} AsbGpuRect;
typedef struct AsbGpuBlit {
    AsbStandardSurface source, destination;
    AsbGpuRect source_rect, destination_rect;
    uint32_t rect_count, reserved;
    struct {
        uint64_t queue, value;
    } dependencies[2];
} AsbGpuBlit;
/* SURFACE_RETIRED: client=slot+1, sequence=allocation key, object=pool epoch.
 * The shared lease word already has CLOSED set and a zero native refcount.
 * This event only lets QEMU reclaim storage; it never signals guest work. */
#define ASB_GPU_CONTROL_SYNC_QUEUE_TAG UINT64_C(0x8000000000000000)
#define ASB_GPU_CONTROL_DEVICE_REMOVED UINT32_C(0x887a0005)
#define ASB_GPU_CONTROL_ACCESS_DENIED UINT32_C(0x80070005)
#define ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED UINT32_C(0xc00002b6)
#define ASB_GPU_CONTROL_MAX_PENDING 64u
typedef struct AsbGpuControlMessage {
    uint64_t magic;
    uint32_t version, type;
    uint64_t epoch, client, sequence;
    uint32_t status, reserved;
    uint64_t object, value;
} AsbGpuControlMessage;
typedef struct AsbGpuDisplayModeInfo {
    uint32_t source, width, height, format;
    uint32_t integer_refresh, refresh_numerator, refresh_denominator;
    uint32_t scanline, rotation, fixed_output, flags[2];
} AsbGpuDisplayModeInfo;
typedef struct AsbGpuDisplayMode {
    AsbGpuControlMessage control;
    AsbGpuDisplayModeInfo mode;
} AsbGpuDisplayMode;
typedef struct AsbGpuClockAnchor {
    AsbGpuControlMessage control;
    uint64_t qpc, counter;
    uint32_t qpc_frequency, counter_frequency, bracket_ticks, reserved;
} AsbGpuClockAnchor;
/* These private escapes are handled by QEMU, without a worker round trip.
 * Admission holds real pool storage and a metadata slot before Windows enters
 * CreateAllocation, whose native completion has no recoverable failure field.
 * An unconsumed ticket belongs to its requesting KMT device/process and is
 * canceled explicitly or on device/process teardown. */
typedef struct AsbGpuSurfaceAdmission {
    AsbGpuControlMessage control;
    AsbStandardSurface surface;
} AsbGpuSurfaceAdmission;
/* QUEUE_CREATE uses client/sequence/status for client ID/queue ID/kernel process lease.
 * Queue IDs are unique across all clients in one worker epoch. Other QUEUE_*
 * messages use client/sequence for queue ID/native fence value, with status=0.
 * SUBMITTED precedes the RPC receipt; COMPLETED follows real native completion.
 * RELEASE is sent only after every submitted fence on that queue completes. */
#define ASB_GPU_QUEUE_BINDING_MAGIC UINT64_C(0x3151455542515341)
#define ASB_GPU_QUEUE_BINDING_VERSION 1u
#define ASB_GPU_QUEUE_BINDING_ACCEPTED 1u
typedef struct AsbGpuQueueBinding {
    uint64_t magic, epoch, client, queue;
    uint32_t version, flags;
} AsbGpuQueueBinding;
#ifdef __cplusplus
static_assert(sizeof(AsbGpuControlMessage) == 64, "GPU control ABI");
static_assert(sizeof(AsbGpuDisplayModeInfo) == 48 && sizeof(AsbGpuDisplayMode) == 112, "GPU display mode ABI");
static_assert(sizeof(AsbGpuClockAnchor) == 96, "GPU clock anchor ABI");
static_assert(sizeof(AsbGpuBlit) == 200 && sizeof(AsbGpuRect) == 16, "GPU blit ABI");
static_assert(sizeof(AsbGpuSurfaceAdmission) == 128, "GPU admission ABI");
static_assert(sizeof(AsbGpuQueueBinding) == 40, "GPU queue binding ABI");
#else
_Static_assert(sizeof(AsbGpuControlMessage) == 64, "GPU control ABI");
_Static_assert(sizeof(AsbGpuDisplayModeInfo) == 48 && sizeof(AsbGpuDisplayMode) == 112, "GPU display mode ABI");
_Static_assert(sizeof(AsbGpuClockAnchor) == 96, "GPU clock anchor ABI");
_Static_assert(sizeof(AsbGpuBlit) == 200 && sizeof(AsbGpuRect) == 16, "GPU blit ABI");
_Static_assert(sizeof(AsbGpuSurfaceAdmission) == 128, "GPU admission ABI");
_Static_assert(sizeof(AsbGpuQueueBinding) == 40, "GPU queue binding ABI");
#endif
