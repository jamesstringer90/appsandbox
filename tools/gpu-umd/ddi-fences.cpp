#include "ddi-fences.h"

namespace asb::ddi {

SIZE_T APIENTRY fenceSize(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_FENCE *args)
{
    return handle.pDrvPrivate && args && args->FenceCount == 1 ? sizeof(Fence) : 0;
}

HRESULT APIENTRY createFence(D3D12DDI_HDEVICE handle, D3D12DDI_HFENCE fence,
                              const D3D12DDIARG_CREATE_FENCE *args)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !fence.pDrvPrivate || !args || args->FenceCount != 1 || !args->Fences ||
        (UINT(args->Fences[0].Flags) & ~UINT(D3D12DDI_FENCE_FLAG_BOTTOM_OF_PIPE)))
        return E_INVALIDARG;
    // The Windows runtime and KMT own monitored fence storage. Keep its
    // placements, rather than creating a second emulated fence value.
    ::new (fence.pDrvPrivate) Fence{device, args->Fences[0]};
    return S_OK;
}

#if defined(D3D12DDI_BUILD_VERSION_0118)
namespace {
template<class Desc> SIZE_T monitoredFenceSize(D3D12DDI_HDEVICE h,const Desc *args)
{
    return h.pDrvPrivate&&args&&args->FenceType==D3D12DDI_FENCE_TYPE_MONITORED?sizeof(Fence):0;
}
template<class Desc> HRESULT createMonitoredFence(D3D12DDI_HDEVICE h,D3D12DDI_HFENCE fh,const Desc *args)
{
    if(!args)return E_INVALIDARG;
    if(args->FenceType!=D3D12DDI_FENCE_TYPE_MONITORED)return E_NOTIMPL;
    auto placements=args->MonitoredFenceArgs;
    D3D12DDIARG_CREATE_FENCE legacy{1,&placements};
    return createFence(h,fh,&legacy);
}
}
SIZE_T APIENTRY fenceSize112(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_FENCE_0112 *args)
{return monitoredFenceSize(h,args);}
HRESULT APIENTRY createFence112(D3D12DDI_HDEVICE h,D3D12DDI_HFENCE fh,D3D12DDI_HRTFENCE,
    const D3D12DDIARG_CREATE_FENCE_0112 *args)
{return createMonitoredFence(h,fh,args);}
SIZE_T APIENTRY fenceSize116(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_FENCE_0116 *args)
{return monitoredFenceSize(h,args);}
HRESULT APIENTRY createFence116(D3D12DDI_HDEVICE h,D3D12DDI_HFENCE fh,D3D12DDI_HRTFENCE,
    const D3D12DDIARG_CREATE_FENCE_0116 *args)
{return createMonitoredFence(h,fh,args);}
#endif

void APIENTRY destroyFence(D3D12DDI_HDEVICE handle, D3D12DDI_HFENCE fh)
{
    auto *fence = static_cast<Fence *>(fh.pDrvPrivate);
    if (fence && fence->device == handle.pDrvPrivate)
        fence->~Fence();
}

static void broadcastFence(D3D12DDI_HCOMMANDQUEUE qh, D3D12DDIARG_FENCE_OPERATION *args)
{
    auto *queue = static_cast<CommandQueue *>(qh.pDrvPrivate);
    if (!queue || !queue->state || !args)
        return;
    auto *fence = static_cast<Fence *>(args->Fence.pDrvPrivate);
    if (!fence || fence->device != queue->state->device) {
        queue->state->device->error(E_INVALIDARG);
        return;
    }
    std::lock_guard<std::mutex> guard(queue->execution);
    args->PhysicalAdapterMask = 1;
}

void APIENTRY signalFence(D3D12DDI_HCOMMANDQUEUE queue, D3D12DDIARG_FENCE_OPERATION *args)
{
    broadcastFence(queue, args);
}

void APIENTRY waitFence(D3D12DDI_HCOMMANDQUEUE queue, D3D12DDIARG_FENCE_OPERATION *args)
{
    broadcastFence(queue, args);
}

static_assert(std::is_same_v<decltype(&fenceSize), PFND3D12DDI_CALCPRIVATEFENCESIZE>);
static_assert(std::is_same_v<decltype(&createFence), PFND3D12DDI_CREATEFENCE>);
static_assert(std::is_same_v<decltype(&destroyFence), PFND3D12DDI_DESTROYFENCE>);
static_assert(std::is_same_v<decltype(&signalFence), PFND3D12DDI_SIGNAL_FENCE>);
static_assert(std::is_same_v<decltype(&waitFence), PFND3D12DDI_WAIT_FOR_FENCE>);

} // namespace asb::ddi
