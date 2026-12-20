#ifndef ASB_GPU_HDV_H
#define ASB_GPU_HDV_H

#include "hcs_vm.h"
#include "gpu_broker.h"
#include <hypervdevicevirtualization.h>

typedef struct AsbGpuHdv AsbGpuHdv;

#ifdef __cplusplus
extern "C" {
#endif

HRESULT asb_gpu_hdv_worker(LUID adapter, HANDLE aperture, SIZE_T bytes, HANDLE doorbell, HANDLE interrupt, HANDLE stop,
                           HANDLE ready, HANDLE parent, HANDLE pipe);
#ifdef ASB_VULKAN_WORKER
UINT64 asb_gpu_hdv_local_memory(UINT64 minimum);
typedef struct {
    DisplayGpuPacket packet;
    HANDLE handles[DISPLAY_GPU_FENCE_SLOTS];
} AsbGpuDisplayRequest;

ASB_BROKER_API AsbGpuBroker *asb_gpu_hdv_display(VmInstance *vm, LUID *adapter);
#endif
int asb_gpu_hdv_memory_ceiling_mb(UINT64 *local_mb);
HRESULT asb_gpu_hdv_open(HCS_SYSTEM vm, UINT64 id, DWORD ram_mb, DWORD gpu_memory_mb, AsbGpuHdv **result);
HRESULT asb_gpu_hdv_attach(AsbGpuHdv *gpu);
HRESULT asb_gpu_hdv_close(AsbGpuHdv **gpu);

#ifdef __cplusplus
}
#endif

#endif
