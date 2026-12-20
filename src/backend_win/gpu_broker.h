#ifndef ASB_GPU_BROKER_H
#define ASB_GPU_BROKER_H

#include <windows.h>
#include "../core/protocol.h"

#if !defined(ASB_VULKAN_WORKER)
#define ASB_BROKER_API
#elif defined(ASB_BUILDING_DLL)
#define ASB_BROKER_API __declspec(dllexport)
#else
#define ASB_BROKER_API __declspec(dllimport)
#endif

typedef struct AsbGpuBroker AsbGpuBroker;

ASB_BROKER_API BOOL asb_gpu_broker_dispatch(int *result);
ASB_BROKER_API AsbGpuBroker *asb_gpu_broker_open(const GUID *vm, LUID adapter);
ASB_BROKER_API HRESULT asb_gpu_broker_import(AsbGpuBroker *broker, UINT64 handle, BOOL fence,
                             UINT width, UINT height, UINT format, HANDLE *imported);
#ifdef ASB_VULKAN_WORKER
typedef struct {
    HRESULT status;
    HANDLE handles[DISPLAY_GPU_FENCE_SLOTS];
    UINT64 guest_handles[DISPLAY_GPU_SLOTS];
} AsbGpuDisplayReply;

void asb_gpu_broker_retain(AsbGpuBroker *broker);
ASB_BROKER_API HANDLE asb_gpu_broker_display_event(AsbGpuBroker *broker);
ASB_BROKER_API HRESULT asb_gpu_broker_display(AsbGpuBroker *broker, const DisplayGpuPacket *packet,
                                             AsbGpuDisplayReply *out);
DWORD asb_gpu_broker_accepted_memory_mb(AsbGpuBroker *broker);
UINT64 asb_gpu_broker_local_memory(void);
HRESULT asb_gpu_broker_open_hdv(LUID adapter, HANDLE aperture, SIZE_T bytes, HANDLE doorbell, HANDLE interrupt,
                                UINT64 *local_bytes, AsbGpuBroker **result);
#endif
ASB_BROKER_API void asb_gpu_broker_close(AsbGpuBroker *broker);

#endif
