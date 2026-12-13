#include "ddi-resources.h"
#include "ddi-descriptors.h"
#include "ddi-shaders.h"
#include "ddi-queries.h"
#include "ddi-fences.h"
#include "ddi-video.h"

#include <algorithm>
#include <limits>
#include <cstring>

namespace asb::ddi {
namespace {
bool opaqueTextureLayout(const TextureDescription &description)
{
    return description.dimension!=D3D12DDI_RT_BUFFER&&
        ((description.flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)||description.sampleCount>1||samplerFeedbackFormat(description.format));
}


bool project(const D3D12DDIARG_CREATERESOURCE_0088 &input, TextureDescription &output)
{
    constexpr UINT supported = D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET |
        D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL | D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE |
        D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER |
        D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS |
        D3D12DDI_RESOURCE_FLAG_0020_VIDEO_DECODE_REFERENCE_ONLY |
        D3D12DDI_RESOURCE_FLAG_0080_VIDEO_ENCODE_REFERENCE_ONLY |
        D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS |
        D3D12DDI_RESOURCE_FLAG_0041_ONLY_NON_RT_DS_TEXTURE_PLACEMENT |
        D3D12DDI_RESOURCE_FLAG_0041_ONLY_RT_DS_TEXTURE_PLACEMENT |
        D3D12DDI_RESOURCE_FLAG_0041_4MB_ALIGNED |
        D3D12DDI_RESOURCE_FLAG_0088_RAYTRACING_ACCELERATION_STRUCTURE |
#if defined(D3D12DDI_BUILD_VERSION_0111)
        D3D12DDI_RESOURCE_FLAG_0111_USE_TIGHT_ALIGNMENT |
#endif
        D3D12DDI_RESOURCE_FLAG_0073_SAMPLER_FEEDBACK;
    if (input.ResourceType < D3D12DDI_RT_BUFFER || input.ResourceType > D3D12DDI_RT_TEXTURE3D ||
        !input.Width || (UINT(input.Flags) & ~supported) ||
        (input.NumCastableFormats && !input.pCastableFormats))
        return false;
    if (input.ResourceType == D3D12DDI_RT_BUFFER) {
        if (input.Height != 1 || input.DepthOrArraySize != 1 || input.MipLevels != 1 ||
            input.Format != DXGI_FORMAT_UNKNOWN || input.SampleDesc.Count != 1 ||
            input.SampleDesc.Quality || input.Layout != D3D12DDI_TL_ROW_MAJOR)
            return false;
    } else if (input.Layout != D3D12DDI_TL_UNDEFINED &&
               input.Layout != D3D12DDI_TL_ROW_MAJOR &&
               input.Layout != D3D12DDI_TL_DEVICE_DEPENDENT_SWIZZLE_0 &&
               input.Layout != D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE &&
               input.Layout != D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE) {
        return false;
    }
    output = {input.Width, input.Height, UINT(input.ResourceType), UINT(input.Format),
              input.DepthOrArraySize, input.MipLevels, input.SampleDesc.Count,
              input.SampleDesc.Quality,
              input.Layout == D3D12DDI_TL_ROW_MAJOR ? UINT(D3D12_TEXTURE_LAYOUT_ROW_MAJOR) :
                input.Layout==D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE?UINT(D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE):
                input.Layout==D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE?UINT(D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE):
                    UINT(D3D12_TEXTURE_LAYOUT_UNKNOWN), 0};
#if defined(D3D12DDI_BUILD_VERSION_0111)
    static_assert(TightAlignmentResourceFlag==D3D12_RESOURCE_FLAG_USE_TIGHT_ALIGNMENT);
    if(input.Flags&D3D12DDI_RESOURCE_FLAG_0111_USE_TIGHT_ALIGNMENT)
        output.flags|=TightAlignmentResourceFlag;
#endif
    if(input.Flags&D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER)
        output.flags|=D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    if (input.Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET)
        output.flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (input.Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL)
        output.flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (input.Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS)
        output.flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if(input.Flags&D3D12DDI_RESOURCE_FLAG_0088_RAYTRACING_ACCELERATION_STRUCTURE){
        if(input.ResourceType!=D3D12DDI_RT_BUFFER)return false;
        output.flags|=D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE;
    }
    if (input.Flags & D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS)
        output.flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    constexpr UINT referenceFlags = D3D12DDI_RESOURCE_FLAG_0020_VIDEO_DECODE_REFERENCE_ONLY |
        D3D12DDI_RESOURCE_FLAG_0080_VIDEO_ENCODE_REFERENCE_ONLY;
    if (input.Flags & referenceFlags) {
        if ((input.Flags & referenceFlags) == referenceFlags) return false;
        if (input.ResourceType != D3D12DDI_RT_TEXTURE2D || input.MipLevels != 1 || input.SampleDesc.Count != 1 ||
            (planarVideoPlanes(output.format) == 1 && hevcSurfaceChroma(output.format) == 1) ||
            (input.Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET | D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL |
                D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE | D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS))) return false;
        output.flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    } else if (!(input.Flags & D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE))
        output.flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    if(samplerFeedbackFormat(output.format)){
        output.feedbackRegionWidth=input.SamplerFeedbackMipRegion.Width;
        output.feedbackRegionHeight=input.SamplerFeedbackMipRegion.Height;
        output.feedbackRegionDepth=input.SamplerFeedbackMipRegion.Depth;
        output.flags|=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        FeedbackMapLayout feedback{};
        if(input.NumCastableFormats||!feedbackMapLayout(output,feedback))return false;
    }else if(input.Flags&D3D12DDI_RESOURCE_FLAG_0073_SAMPLER_FEEDBACK)return false;
    bool seen[192]{};
    for (UINT i = 0; i < input.NumCastableFormats; ++i) {
        const auto format = UINT(input.pCastableFormats[i]);
        if (format >= 192) return false;
        if (!seen[format]) {
            seen[format] = true;
            output.castableFormats[output.castableCount++] = format;
        }
    }
    return true;
}

void fillAllocation(D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 &output,
    UINT64 bytes, UINT64 alignment, const TextureDescription &description)
{
    output = {};
    output.AdditionalDataHeaderAlignment = 1;
    output.AdditionalDataAlignment = 1;
    const bool validAlignment = alignment && alignment <= UINT32_MAX &&
        !(alignment & (alignment - 1));
    output.ResourceDataAlignment = validAlignment ? static_cast<UINT32>(alignment) : 65536;
    output.ResourceDataSize = validAlignment && bytes <= UINT64_MAX - (alignment - 1)
        ? (bytes + alignment - 1) & ~(alignment - 1) : UINT64_MAX;
    if(description.layout==D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)
        output.Layout=D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE;
    else output.Layout = description.dimension == D3D12DDI_RT_BUFFER ? D3D12DDI_TL_ROW_MAJOR
                                                                    : D3D12DDI_TL_DEVICE_DEPENDENT_SWIZZLE_0;
}

HRESULT queryDdiAllocation(Device &device, const TextureDescription &description,
    UINT64 restriction, UINT64 &bytes, UINT64 &alignment,
    const D3D12DDIARG_ROW_MAJOR_RESOURCE_LAYOUT *rowMajor=nullptr,LinearTextureLayout *mapped=nullptr)
{
    if(description.layout==D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE){
        StandardSwizzleLayout layout{};
        if(!device.transport.usesHdv()||!standardSwizzleLayout(description,layout))return E_NOTIMPL;
        if(restriction&&restriction!=D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)return E_INVALIDARG;
        bool unified=false,tiled=false;
        std::uint64_t maximum=0,features=0;
        auto status=device.transport.queryDeviceInfo(unified,maximum,tiled,&features);
        if(FAILED(status))return status;
        if(!(features&NativeFeatureCrossAdapterSwizzle))return E_NOTIMPL;
        status=device.transport.queryAllocation(description,restriction,bytes,alignment);
        if(FAILED(status))return status;
        return bytes==layout.bytes&&alignment==D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT?S_OK:E_UNEXPECTED;
    }
    if(description.dimension!=D3D12DDI_RT_BUFFER&&description.layout==D3D12_TEXTURE_LAYOUT_ROW_MAJOR){
        LinearTextureLayout layout{};
        const auto status=device.transport.queryLinearTextureLayout(description,layout,
            rowMajor?rowMajor->RowPitch:0,rowMajor?rowMajor->SlicePitch:0);
        if(FAILED(status))return status;
        alignment=restriction?restriction:D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        if(alignment!=D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT&&alignment!=D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT)
            return E_INVALIDARG;
        if(layout.bytes>UINT64_MAX-(alignment-1))return E_INVALIDARG;
        bytes=(layout.bytes+alignment-1)&~(alignment-1);
        if(mapped)*mapped=layout;
        return S_OK;
    }
    const bool msaaHeap = description.dimension == D3D12DDI_RT_BUFFER &&
        restriction == D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT;
    const auto status = device.transport.queryAllocation(description,
        msaaHeap ? D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT : restriction, bytes, alignment);
    if (FAILED(status) || !msaaHeap) return status;
    alignment = restriction;
    if (bytes > UINT64_MAX - (alignment - 1)) return E_INVALIDARG;
    bytes = (bytes + alignment - 1) & ~(alignment - 1);
    return S_OK;
}

} // namespace

HRESULT HeapState::ensureTextureHeap(ObjectId &out)
{
    std::lock_guard<std::mutex> lock(textureHeapMutex);
    out=textureHeap.load(std::memory_order_relaxed);
    if(out)return S_OK;
    const auto status=device->transport.createHeap(bytes,false,out);
    if(SUCCEEDED(status))textureHeap.store(out,std::memory_order_release);
    return status;
}

HeapState::~HeapState()
{
    bool systemMemoryReleased=!ownsKernel;
    const auto deallocate=[&]{
        if (ownsKernel && runtimeResource.handle && device->callbacks.pfnDeallocateCb) {
            D3D12DDICB_DEALLOCATE_0022 args{};
            args.hResource = runtimeResource.handle;
            args.Flags = D3D12DDI_DEALLOCATE_FLAGS_0022_ASSUME_NOT_IN_USE |
                D3D12DDI_DEALLOCATE_FLAGS_0022_SYNCHRONOUS_DESTROY;
            const auto status=device->callbacks.pfnDeallocateCb(device->runtime, &args);
            systemMemoryReleased=SUCCEEDED(status);
            device->error(status);
        }
    };
    const bool nativeAllocation=(surface.flags&ASB_SURFACE_NATIVE_ALLOCATION)!=0;
    if(nativeAllocation)deallocate();
    if(const auto heap=textureHeap.load(std::memory_order_acquire))
        device->error(device->transport.release(heap));
    if (mapped.object)
        device->error(device->transport.releaseMappedBuffer(mapped));
    else if (identity)
        device->error(device->transport.release(identity));
    if (runtimeLocked) {
        D3DDDICB_UNLOCK2 unlock{};
        unlock.hAllocation=kernelAllocation;
        device->error(device->kernelCallbacks->pfnUnlock2Cb(device->runtime.handle,&unlock));
    }
    if(!nativeAllocation)deallocate();
#if defined(_WIN32)
    if(systemMemory&&systemMemoryReleased)VirtualFree(systemMemory,0,MEM_RELEASE);
#endif
}

Resource::~Resource()
{
    forgetResourceViewRecords(*device, identity);
    if (ownsRemote && identity)
        device->error(device->transport.release(identity));
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY resourceSizes(D3D12DDI_HDEVICE handle,
    const D3D12DDIARG_CREATEHEAP_0001 *heap, const D3D12DDIARG_CREATERESOURCE_0088 *resource,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session)
{
    if (!handle.pDrvPrivate || session.pDrvPrivate)
        return {};
    return {heap ? sizeof(Heap) : 0, resource ? sizeof(Resource) : 0};
}

namespace {
// The existing GPU-PV transport defines scanout pool storage. This is an
// allocation/ownership boundary only; the new host renders in Metal.
bool standardSurface(const TextureDescription &d, bool sharedVideo)
{
    const bool color = d.format == DXGI_FORMAT_R8G8B8A8_UNORM || d.format == DXGI_FORMAT_B8G8R8A8_UNORM ||
        d.format == DXGI_FORMAT_B8G8R8X8_UNORM || d.format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
        d.format == DXGI_FORMAT_R10G10B10A2_UNORM;
    const bool rg = (d.format == DXGI_FORMAT_R8_UNORM || d.format == DXGI_FORMAT_R8G8_UNORM ||
        d.format == DXGI_FORMAT_A8_UNORM) &&
        (d.flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
    const bool video = sharedVideo && asb_surface_video_format(d.format) &&
        !((d.width | d.height) & 1) && d.layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
        !d.castableCount && (d.flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) &&
        !(d.flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    const bool renderTarget = (color || rg) && (d.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    return d.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.width && d.width <= 16384 &&
        d.height && d.height <= 16384 && (renderTarget || video) && d.depthOrArraySize == 1 && d.mipLevels == 1 &&
        d.sampleCount == 1 && !d.sampleQuality &&
        !(d.flags & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
                      D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS));
}

bool validSurface(const AsbStandardSurface &s)
{
    UINT allowed = ASB_SURFACE_EXISTING_SYSMEM | ASB_SURFACE_SIMULTANEOUS_ACCESS;
    return asb_valid_surface_layout(&s) && !(s.flags & ~allowed) &&
        s.resource_key && s.resource_key <= UINT32_MAX && s.epoch &&
        asb_surface_pool_layout(s.slot + 1, nullptr, nullptr);
}

HRESULT createSurface(Device &device, const D3D12DDIARG_CREATEHEAP_0001 &heap, D3D12DDI_HHEAP hh,
    D3D12DDI_HRTRESOURCE runtime, const TextureDescription &description, D3D12DDI_HRESOURCE rh)
{
    if (!standardSurface(description, device.transport.sharedVideoSupported()) ||
        (description.format == DXGI_FORMAT_A8_UNORM && !device.transport.sharedAlpha8Supported()) ||
        !runtime.handle || heap.CreationNodeMask > 1 || heap.VisibleNodeMask > 1 ||
        !device.callbacks.pfnAllocateCb ||
        !device.callbacks.pfnDeallocateCb || !hh.pDrvPrivate || !rh.pDrvPrivate)
        return DXGI_ERROR_UNSUPPORTED;
    auto state = std::make_shared<HeapState>(&device);
    state->kind = HeapKind::Presentation;
    auto &surface = state->surface;
    surface.magic = ASB_STANDARD_SURFACE_MAGIC;
    surface.version = ASB_STANDARD_SURFACE_VERSION;
    surface.kind = 1;
    surface.width = static_cast<UINT>(description.width);
    surface.height = description.height;
    surface.format = description.format;
    surface.row_pitch = static_cast<UINT>((description.width * asb_surface_format_bytes(description.format) + 255) & ~UINT64_C(255));
    surface.bytes = (surface.row_pitch * asb_surface_rows(surface.format, surface.height) + 65535) & ~UINT64_C(65535);
    surface.flags = description.flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS ? ASB_SURFACE_SIMULTANEOUS_ACCESS : 0;
    if (description.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
        surface.flags |= ASB_SURFACE_UNORDERED_ACCESS;
    if (surface.bytes > ASB_STANDARD_SURFACE_MAX_BYTES) return E_OUTOFMEMORY;
    auto status = device.transport.reserveSurface(surface);
    if (FAILED(status)) return status;
    const auto reservation = surface;
    D3D12DDI_ALLOCATION_INFO_0022 allocation{};
    allocation.pPrivateDriverData = &surface;
    allocation.PrivateDriverDataSize = sizeof(surface);
    allocation.Flags = heap.Flags & D3D12DDI_HEAP_FLAG_PRIMARY ? D3D12DDI_ALLOCATION_INFO_FLAGS_0022_PRIMARY
        : D3D12DDI_ALLOCATION_INFO_FLAGS_0022_NONE;
    D3D12DDICB_ALLOCATE_0022 args{};
    args.hResource = runtime.handle;
    args.pPrivateDriverData = &surface;
    args.PrivateDriverDataSize = sizeof(surface);
    args.NumAllocations = 1;
    args.pAllocationInfo = &allocation;
    status = device.callbacks.pfnAllocateCb(device.runtime, &args);
    if (FAILED(status)) { device.transport.cancelSurface(reservation); return status; }
    state->ownsKernel = true;
    state->runtimeResource = runtime;
    state->kernelAllocation = allocation.hAllocation;
    if (!state->kernelAllocation || !validSurface(surface)) return E_FAIL;
    status = device.transport.importSurface(surface, state->identity, &description);
    if (FAILED(status)) return status;
    state->bytes = surface.bytes;
    state->alignment = 65536;
    ::new (rh.pDrvPrivate) Resource{&device, state->identity, 0, 0, state->bytes, state->bytes,
        state->alignment, description, state, false};
    ::new (hh.pDrvPrivate) Heap{std::move(state)};
    return S_OK;
}

HRESULT registerNativeAllocation(HeapState &state,D3D12DDI_HRTRESOURCE runtime,const TextureDescription *resource)
{
    auto &device=*state.device;
    auto &surface=state.surface;
    if(surface.flags!=ASB_SURFACE_NATIVE_ALLOCATION)return S_OK;
    if(!runtime.handle||!device.callbacks.pfnAllocateCb||!device.callbacks.pfnDeallocateCb||
        surface.resource_key!=state.identity||surface.bytes!=state.bytes)return E_UNEXPECTED;
    AsbNativeHeapDescription description{};
    std::memcpy(&description,&surface,sizeof(description));
    if(state.alignment>UINT32_MAX||(resource&&resource->dimension!=D3D12DDI_RT_BUFFER))return E_INVALIDARG;
    description.alignment=static_cast<UINT>(state.alignment);
    if(resource){
        description.logical_bytes=resource->width;
        description.resource_flags=resource->flags;
    }
    std::memcpy(&surface,&description,sizeof(surface));
    const auto ticket=surface;
    D3D12DDI_ALLOCATION_INFO_0022 allocation{};
    allocation.pPrivateDriverData=&surface;
    allocation.PrivateDriverDataSize=sizeof(surface);
    D3D12DDICB_ALLOCATE_0022 args{};
    args.hResource=runtime.handle;
    args.pPrivateDriverData=&surface;
    args.PrivateDriverDataSize=sizeof(surface);
    args.NumAllocations=1;
    args.pAllocationInfo=&allocation;
    const auto status=device.callbacks.pfnAllocateCb(device.runtime,&args);
    if(FAILED(status)){
        const auto cancelled=device.transport.cancelSurface(ticket);
        if((status==E_INVALIDARG||status==E_NOTIMPL||status==DXGI_ERROR_UNSUPPORTED)&&
            !allocation.hAllocation&&!std::memcmp(&surface,&ticket,sizeof(surface))&&SUCCEEDED(cancelled)){
            surface={};
            return S_OK;
        }
        return status;
    }
    state.ownsKernel=true;state.runtimeResource=runtime;state.kernelAllocation=allocation.hAllocation;
    return state.kernelAllocation&&!std::memcmp(&surface,&ticket,sizeof(surface))?S_OK:E_UNEXPECTED;
}

HRESULT lockRuntimeHeap(HeapState &state, void *&address)
{
    auto &device = *state.device;
    D3DDDICB_LOCK2 lock{};
    lock.hAllocation = state.kernelAllocation;
    const auto status = device.kernelCallbacks->pfnLock2Cb(device.runtime.handle, &lock);
    if (FAILED(status)) return status;
    state.runtimeLocked = true;
    address = lock.pData;
    return address ? S_OK : E_UNEXPECTED;
}

HRESULT createRuntimeMappedHeap(HeapState &state,D3D12DDI_HRTRESOURCE runtime,bool externalHeap,bool writeCombine,
    bool optionalRuntimeAllocation)
{
    auto &device=*state.device;
    if(!runtime.handle||!device.callbacks.pfnAllocateCb||!device.callbacks.pfnDeallocateCb||
        !state.bytes||state.bytes>UINT64_MAX-131071)return E_INVALIDARG;
    auto &surface=state.surface;
    const auto allocationBytes=((state.bytes+65535)&~UINT64_C(65535))+65536;
    const bool hdv=device.transport.hdvWriteWatch();
    bool runtimeRejected=false;
    const auto allocate=[&](const void *systemMemory){
        surface={};
        surface.magic=ASB_STANDARD_SURFACE_MAGIC;
        surface.version=ASB_STANDARD_SURFACE_VERSION;
        surface.kind=ASB_SURFACE_KIND_BUFFER;
        surface.bytes=allocationBytes;
        surface.flags=systemMemory?ASB_SURFACE_SYSTEM_MEMORY:writeCombine?ASB_SURFACE_CPU_WRITE_COMBINE:0;
        HRESULT result=S_OK;
        if(hdv)surface.flags|=ASB_SURFACE_SYSTEM_MEMORY;
        else {
            result=device.transport.reserveSurface(surface);
            if(FAILED(result))return result;
        }
        const auto reservation=surface;
        D3D12DDI_ALLOCATION_INFO_0022 allocation{};
        allocation.pSystemMem=systemMemory;
        allocation.pPrivateDriverData=&surface;
        allocation.PrivateDriverDataSize=sizeof(surface);
        D3D12DDICB_ALLOCATE_0022 args{};
        args.hResource=runtime.handle;
        args.pPrivateDriverData=&surface;
        args.PrivateDriverDataSize=sizeof(surface);
        args.NumAllocations=1;
        args.pAllocationInfo=&allocation;
        result=device.callbacks.pfnAllocateCb(device.runtime,&args);
        if(FAILED(result)){
            const auto cancelled=hdv?S_OK:device.transport.cancelSurface(reservation);
            runtimeRejected=optionalRuntimeAllocation&&!systemMemory&&result==E_INVALIDARG&&
                !allocation.hAllocation&&!std::memcmp(&surface,&reservation,sizeof(surface))&&SUCCEEDED(cancelled);
            return result;
        }
        state.ownsKernel=true;state.runtimeResource=runtime;state.kernelAllocation=allocation.hAllocation;
        auto published=reservation;published.flags&=~ASB_SURFACE_RESERVED;
        auto actual=surface;actual.flags&=~(ASB_SURFACE_WRITE_WATCH|ASB_SURFACE_EXISTING_SYSMEM);
        if(!state.kernelAllocation||std::memcmp(&actual,&published,sizeof(actual))||
            bool(surface.flags&ASB_SURFACE_EXISTING_SYSMEM)!=bool(systemMemory)||
            (systemMemory&&!(surface.flags&ASB_SURFACE_WRITE_WATCH)))return E_UNEXPECTED;
        return S_OK;
    };
    auto status=allocate(nullptr);
    bool writeWatch=false;
    if(FAILED(status)){
        if(!runtimeRejected)return status;
    }else{
        if(hdv){
            void *address=nullptr;
            status=lockRuntimeHeap(state,address);
            if(FAILED(status))return status;
            void *page=nullptr;
            ULONG_PTR count=1;
            ULONG granularity=0;
            writeWatch=GetWriteWatch(0,address,1,&page,&count,&granularity)==0;
            if(writeWatch){
                status=device.transport.createMappedBuffer(state.bytes,state.mapped,true,false,writeCombine,address);
                if(FAILED(status))return status;
                const auto reset=ResetWriteWatch(address,static_cast<SIZE_T>(allocationBytes));
                return reset?E_FAIL:S_OK;
            }
            D3DDDICB_UNLOCK2 unlock{};
            unlock.hAllocation=state.kernelAllocation;
            status=device.kernelCallbacks->pfnUnlock2Cb(device.runtime.handle,&unlock);
            if(FAILED(status))return status;
            state.runtimeLocked=false;
        }else writeWatch=(surface.flags&ASB_SURFACE_WRITE_WATCH)!=0;
        D3D12DDICB_DEALLOCATE_0022 discard{};
        discard.hResource=runtime.handle;
        discard.Flags=D3D12DDI_DEALLOCATE_FLAGS_0022_ASSUME_NOT_IN_USE|D3D12DDI_DEALLOCATE_FLAGS_0022_SYNCHRONOUS_DESTROY;
        status=device.callbacks.pfnDeallocateCb(device.runtime,&discard);
        if(FAILED(status))return status;
        state.ownsKernel=false;state.kernelAllocation=0;state.runtimeResource={};
    }
    surface={};
    if(!writeWatch)return device.transport.createMappedBuffer(state.bytes,state.mapped,true,externalHeap,writeCombine);
#if defined(_WIN32)
    if(allocationBytes>SIZE_MAX)return E_OUTOFMEMORY;
    const DWORD protection=PAGE_READWRITE|(writeCombine?PAGE_WRITECOMBINE:0);
    state.systemMemory=VirtualAlloc2(GetCurrentProcess(),nullptr,static_cast<SIZE_T>(allocationBytes),
        MEM_RESERVE|MEM_COMMIT|MEM_WRITE_WATCH|MEM_64K_PAGES,protection,nullptr,0);
    if(!state.systemMemory)return HRESULT_FROM_WIN32(GetLastError());
    status=allocate(state.systemMemory);
    if(FAILED(status))return status;
    return device.transport.importRuntimeMappedBuffer(surface,state.bytes,state.systemMemory,state.mapped);
#else
    return DXGI_ERROR_UNSUPPORTED;
#endif
}

bool existingHeapDescription(const Device &device, const AsbStandardSurface &surface)
{
    return device.transport.hdvExistingHeap() && device.kernelCallbacks && device.kernelCallbacks->pfnLock2Cb &&
        device.kernelCallbacks->pfnUnlock2Cb && device.callbacks.pfnDeallocateCb &&
        surface.magic == ASB_STANDARD_SURFACE_MAGIC && surface.version == ASB_STANDARD_SURFACE_VERSION &&
        surface.kind == ASB_SURFACE_KIND_BUFFER && surface.flags == (ASB_SURFACE_SYSTEM_MEMORY | ASB_SURFACE_EXISTING_SYSMEM) &&
        surface.bytes && surface.bytes <= UINT32_MAX - 65536 && !(surface.bytes % 4096) &&
        !surface.width && !surface.height && !surface.row_pitch && !surface.format &&
        !surface.slot && !surface.resource_key && !surface.epoch;
}

bool readOpenSurface(const D3D12DDIARG_OPENHEAP_0003 *args, AsbStandardSurface &surface)
{
    if (!args || args->NumAllocations != 1 || !args->pOpenAllocationInfo ||
        !args->pOpenAllocationInfo[0].hAllocation || !args->pOpenAllocationInfo[0].pPrivateDriverData ||
        args->pOpenAllocationInfo[0].PrivateDriverDataSize != sizeof(surface)) return false;
    std::memcpy(&surface, args->pOpenAllocationInfo[0].pPrivateDriverData, sizeof(surface));
#if !defined(_WIN32)
    surface.flags &= ~ASB_SURFACE_RESERVED;
#endif
    return true;
}
bool nativeHeapDescription(const AsbStandardSurface &surface,AsbNativeHeapDescription &description)
{
    std::memcpy(&description,&surface,sizeof(description));
    return asb_valid_native_heap(&description)!=0;
}
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY openedSizes(D3D12DDI_HDEVICE h, const D3D12DDIARG_OPENHEAP_0003 *args,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session)
{
    AsbStandardSurface surface{};
    if (!h.pDrvPrivate || session.pDrvPrivate || !readOpenSurface(args, surface)) return {};
    AsbNativeHeapDescription native{};
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    if (existingHeapDescription(*device, surface))
        return {sizeof(Heap), sizeof(Resource)};
    if(device->transport.nativeAllocationSupported()&&nativeHeapDescription(surface,native))
        return {sizeof(Heap),native.logical_bytes?sizeof(Resource):0};
    return validSurface(surface)?D3D12DDI_HEAP_AND_RESOURCE_SIZES{sizeof(Heap),sizeof(Resource)}:
        D3D12DDI_HEAP_AND_RESOURCE_SIZES{};
}
HRESULT APIENTRY openHeapAndResource(D3D12DDI_HDEVICE h, const D3D12DDIARG_OPENHEAP_0003 *args,
    D3D12DDI_HHEAP hh, D3D12DDI_HRTRESOURCE runtime, D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session,
    D3D12DDI_HRESOURCE rh)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    AsbStandardSurface surface{};
    if (!device || session.pDrvPrivate || !hh.pDrvPrivate || !runtime.handle ||
        !readOpenSurface(args, surface)) return E_INVALIDARG;
    try {
        if (existingHeapDescription(*device, surface)) {
            auto state = std::make_shared<HeapState>(device);
            state->surface = surface;
            state->kind = HeapKind::Mapped;
            state->bytes = surface.bytes;
            state->alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            state->runtimeResource = runtime;
            state->kernelAllocation = args->pOpenAllocationInfo[0].hAllocation;
            void *address = nullptr;
            auto status = lockRuntimeHeap(*state, address);
            if (FAILED(status)) return status;
            status = device->transport.createMappedBuffer(state->bytes, state->mapped, true, false, false, address, true);
            if (FAILED(status)) return status;
            state->identity = state->mapped.object;
            state->gpuAddress = state->mapped.gpuAddress;
            state->gpuAddressBytes = state->bytes;
            state->ownsKernel = true;
            if (rh.pDrvPrivate) {
                TextureDescription description{state->bytes, 1, D3D12_RESOURCE_DIMENSION_BUFFER,
                    DXGI_FORMAT_UNKNOWN, 1, 1, 1, 0, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER};
                ::new(rh.pDrvPrivate) Resource{device, state->identity, state->gpuAddress, 0, state->bytes,
                    state->bytes, state->alignment, description, state, false};
            }
            ::new(hh.pDrvPrivate) Heap{std::move(state)};
            return S_OK;
        }
        AsbNativeHeapDescription native{};
        if(device->transport.nativeAllocationSupported()&&nativeHeapDescription(surface,native)){
            if(bool(native.logical_bytes)!=bool(rh.pDrvPrivate))return E_INVALIDARG;
            auto state=std::make_shared<HeapState>(device);
            state->surface=surface;state->kind=HeapKind::Placement;
            state->bytes=native.bytes;state->alignment=native.alignment;
            state->runtimeResource=runtime;state->kernelAllocation=args->pOpenAllocationInfo[0].hAllocation;
            auto status=device->transport.importNativeHeap(surface,state->identity);
            if(FAILED(status))return status;
            if(native.logical_bytes){
                ObjectId resource=0;UINT64 address=0;
                TextureDescription description{native.logical_bytes,1,D3D12_RESOURCE_DIMENSION_BUFFER,
                    DXGI_FORMAT_UNKNOWN,1,1,1,0,D3D12_TEXTURE_LAYOUT_ROW_MAJOR,native.resource_flags};
                status=device->transport.createPlacedBuffer(state->identity,0,native.logical_bytes,
                    resource,address,native.resource_flags);
                if(FAILED(status))return status;
                state->gpuAddress=address;state->gpuAddressBytes=native.logical_bytes;
                ::new(rh.pDrvPrivate) Resource{device,resource,address,0,native.logical_bytes,native.logical_bytes,
                    state->alignment,description,state,true};
            }
            state->ownsKernel=true;
            ::new(hh.pDrvPrivate) Heap{std::move(state)};
            return S_OK;
        }
        if(!rh.pDrvPrivate||!validSurface(surface)||
            (asb_surface_video_format(surface.format)&&!device->transport.sharedVideoSupported()))return E_INVALIDARG;
        auto state = std::make_shared<HeapState>(device);
        state->kind = HeapKind::Presentation;
        state->surface = surface;
        const auto result = device->transport.importSurface(surface, state->identity);
        if (FAILED(result)) return result;
        state->runtimeResource = runtime;
        state->kernelAllocation = args->pOpenAllocationInfo[0].hAllocation;
        state->ownsKernel = true;
        state->bytes = surface.bytes;
        state->alignment = surface.kind == 1 ? 65536 : 4096;
        TextureDescription d{surface.width, surface.height, D3D12_RESOURCE_DIMENSION_TEXTURE2D, surface.format,
            1, 1, 1, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        if (surface.flags & ASB_SURFACE_SIMULTANEOUS_ACCESS) d.flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        if (surface.flags & ASB_SURFACE_UNORDERED_ACCESS) d.flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ::new (rh.pDrvPrivate) Resource{device, state->identity, 0, 0, state->bytes, state->bytes,
            state->alignment, d, state, false};
        ::new (hh.pDrvPrivate) Heap{std::move(state)};
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

static HRESULT createHeapAndResourceImpl(D3D12DDI_HDEVICE handle,
    const D3D12DDIARG_CREATEHEAP_0001 *heapDescription, D3D12DDI_HHEAP heapHandle,
    D3D12DDI_HRTRESOURCE runtimeResource, const D3D12DDIARG_CREATERESOURCE_0088 *resourceDescription,
    const D3D12DDI_CLEAR_VALUES *, D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session,
    D3D12DDI_HRESOURCE resourceHandle)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || session.pDrvPrivate || (!heapDescription && !resourceDescription) ||
        (heapDescription && !heapHandle.pDrvPrivate) ||
        (!!resourceDescription != !!resourceHandle.pDrvPrivate))
        return E_INVALIDARG;
    TextureDescription description{};
    if(resourceDescription&&(!project(*resourceDescription,description)||
        ((description.flags&TightAlignmentResourceFlag)&&!device->transport.tightAlignmentSupported())))
        return E_NOTIMPL;
    const bool rowMajorTexture=resourceDescription&&description.dimension!=D3D12DDI_RT_BUFFER&&
        description.layout==D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const bool standardSwizzle=description.layout==D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
    const bool opaqueTexture=resourceDescription&&opaqueTextureLayout(description);
    const bool tiledTexture=resourceDescription&&device->transport.tiledPlacementSupported()&&
        description.layout==D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    if(rowMajorTexture&&(description.dimension!=D3D12DDI_RT_TEXTURE2D||
        description.mipLevels!=1||description.depthOrArraySize!=1||description.sampleCount!=1||
        !(description.flags&D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER)))return E_INVALIDARG;
    if(standardSwizzle&&heapDescription)return E_NOTIMPL;
    if(resourceDescription&&description.dimension!=D3D12DDI_RT_BUFFER&&!rowMajorTexture&&!standardSwizzle&&
        (description.flags&D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER))return E_NOTIMPL;
    try {
        if(!heapDescription&&!heapHandle.pDrvPrivate&&resourceDescription&&
            !resourceDescription->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate){
            // D3D12 reserved resource: no backing heap yet. The genuine
            // Metal placement-sparse object receives virtual GPU storage;
            // physical pages are bound only by queue tile operations.
            // Windows projects the reserved texture's public swizzle to
            // DDI device-dependent layout; no heap/VA parent is the actual
            // reserved-resource distinction, not the projected layout.
            if(rowMajorTexture||standardSwizzle)return E_INVALIDARG;
            if (description.dimension != D3D12DDI_RT_BUFFER)
                description.layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
            auto state=std::make_shared<HeapState>(device);state->kind=HeapKind::Reserved;
            UINT64 address=0;UINT tiles=0,packedMips=0,packedTiles=0;
            const auto status=device->transport.createSparseResource(description,state->identity,address,tiles,packedMips,packedTiles);
            if(FAILED(status))return status;
            state->bytes=std::uint64_t(tiles)*65536;state->alignment=65536;
            auto *resource=::new(resourceHandle.pDrvPrivate) Resource{device,state->identity,address,0,
                description.dimension==D3D12DDI_RT_BUFFER?description.width:state->bytes,state->bytes,65536,
                description,state,false};
            resource->sparseTotalTiles=tiles;resource->packedMips=packedMips;resource->packedTiles=packedTiles;
            return S_OK;
        }
        if (heapDescription && resourceDescription && runtimeResource.handle &&
            (heapDescription->Flags & D3D12DDI_HEAP_FLAG_PRIMARY ||
             (heapDescription->CPUPageProperty==D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
              !tiledTexture && standardSurface(description, device->transport.sharedVideoSupported()) &&
              (description.format!=DXGI_FORMAT_A8_UNORM || device->transport.sharedAlpha8Supported()) &&
              (description.format!=DXGI_FORMAT_R16G16B16A16_FLOAT ||
               (description.flags&D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)))))
            return createSurface(*device, *heapDescription, heapHandle, runtimeResource, description, resourceHandle);
        std::shared_ptr<HeapState> state;
        ObjectId resourceId = 0;
        UINT64 gpuAddress = 0, offset = 0, allocationBytes = 0, placementBytes = 0, alignment = 65536;
        LinearTextureLayout mappedLayout{};
        ObjectId reusedBuffer = 0;
        UINT64 reusedBufferOffset = 0;
        bool ownedResource = true;
        UINT packedMips=0,packedTiles=0;
        HRESULT status = S_OK;
        UINT64 availableBytes = UINT64_MAX;
        if (!heapDescription) {
            // DDI placed-resource path: the Windows heap handle or an
            // existing resource supplies the backing identity and base.
            const auto &placement = resourceDescription->ReuseBufferGPUVA.BaseAddress.UMD;
            if (placement.hResource.pDrvPrivate) {
                auto *parent = static_cast<Resource *>(placement.hResource.pDrvPrivate);
                if (parent->device != device || placement.Offset > parent->bytes ||
                    parent->offset > UINT64_MAX - placement.Offset)
                    return E_INVALIDARG;
                availableBytes = parent->bytes - placement.Offset;
                state = parent->heap;
                offset = parent->offset + placement.Offset;
                if (description.dimension == D3D12DDI_RT_BUFFER) {
                    if (parent->description.dimension != D3D12DDI_RT_BUFFER)
                        return E_INVALIDARG;
                    // ReuseBufferGPUVA is a contract to reuse the parent's
                    // actual address, not just to allocate on the same heap.
                    reusedBuffer = parent->identity;
                    reusedBufferOffset = placement.Offset;
                }
            } else if (heapHandle.pDrvPrivate) {
                auto *heap = static_cast<Heap *>(heapHandle.pDrvPrivate);
                state = heap->state;
                offset = placement.Offset;
            } else {
                return E_INVALIDARG;
            }
            if (!state || state->device != device || offset > state->bytes)
                return E_INVALIDARG;
            availableBytes = std::min(availableBytes, state->bytes - offset);
        }
        if (resourceDescription) {
            const UINT64 requested = heapDescription ? heapDescription->Alignment : 0;
            // The WDK CreateHeapAndResource argument does not carry the
            // public texture alignment. For an existing heap, use the
            // smallest genuine native placement span the allocation query
            // permits, rather than requerying the public 64-KiB default.
            // Q29 actual small placement: 8 KiB per texture in an 80 KiB
            // heap; a fresh default-size query caused device loss at 24 KiB.
            if(standardSwizzle&&offset%D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)return E_INVALIDARG;
            if(rowMajorTexture||standardSwizzle){
                status=queryDdiAllocation(*device,description,requested,placementBytes,alignment,
                    resourceDescription->pRowMajorLayout,&mappedLayout);
            }else if((description.flags&TightAlignmentResourceFlag)&&!(description.flags&D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER)){
                const auto restriction=heapDescription?(description.dimension==D3D12DDI_RT_BUFFER?
                    std::max<UINT64>(requested,4096):requested):0;
                status=queryDdiAllocation(*device,description,restriction,placementBytes,alignment);
            }else if(!heapDescription&&description.dimension!=D3D12DDI_RT_BUFFER&&!tiledTexture){
                const UINT64 smallPlacementAlignment=description.sampleCount>1?D3D12_SMALL_MSAA_RESOURCE_PLACEMENT_ALIGNMENT:
                    D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
                status=queryDdiAllocation(*device,description,smallPlacementAlignment,placementBytes,alignment);
                const UINT64 normalAlignment=description.sampleCount>1?D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT:
                    D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
                if(FAILED(status)||(placementBytes>availableBytes&&offset%normalAlignment==0))
                    status=queryDdiAllocation(*device,description,requested,placementBytes,alignment);
                if(SUCCEEDED(status)&&(!alignment||offset%alignment))return E_INVALIDARG;
                traceDdi("CreateResource.placementAllocation",placementBytes,alignment,status);
            }else status=queryDdiAllocation(*device,description,requested,placementBytes,alignment);
            if (FAILED(status))return status;
            allocationBytes=placementBytes;
            if (!rowMajorTexture&&!opaqueTexture&&heapDescription &&
                heapDescription->CPUPageProperty != D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
                description.dimension != D3D12DDI_RT_BUFFER) {
                // Genuine shared Metal buffer-backed storage has its own
                // native alignment. The Windows runtime maps those actual
                // rows through CheckSubresourceInfo.
                status=device->transport.queryLinearTextureLayout(description,mappedLayout);
                if (FAILED(status)) return status;
                if (mappedLayout.bytes > UINT64_MAX-(alignment-1)) return E_INVALIDARG;
                placementBytes=allocationBytes=std::max(placementBytes,(mappedLayout.bytes+alignment-1)&~(alignment-1));
            }
            if (description.dimension == D3D12DDI_RT_BUFFER)
                allocationBytes = description.width;
            if(allocationBytes>availableBytes)return E_INVALIDARG;
        }
        if (heapDescription) {
            // Actual Windows DDI passes UINT64_MAX for an implicit
            // committed heap; its size is determined by the conjoined
            // resource, not a request to allocate UINT64_MAX bytes.
            const UINT64 heapSpan = heapDescription->ByteSize == UINT64_MAX ?
                (resourceDescription ? placementBytes : 0) : heapDescription->ByteSize;
            if (!heapSpan || heapDescription->CreationNodeMask > 1 ||
                heapDescription->VisibleNodeMask > 1 || (heapDescription->Flags & D3D12DDI_HEAP_FLAG_PRIMARY) ||
                allocationBytes > heapSpan)
                return E_INVALIDARG;
            state = std::make_shared<HeapState>(device);
            state->bytes = availableBytes = heapSpan;
            traceDdi("CreateResource.heapSpan",heapDescription->ByteSize,heapSpan);
            state->alignment = heapDescription->Alignment;
            auto *nativeAllocation=runtimeResource.handle&&device->callbacks.pfnAllocateCb&&
                device->callbacks.pfnDeallocateCb&&device->transport.nativeAllocationSupported()?&state->surface:nullptr;
            const auto usages=heapDescription->Flags&
                (D3D12DDI_HEAP_FLAG_BUFFERS|D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES|D3D12DDI_HEAP_FLAG_RT_DS_TEXTURES);
            bool implicit=heapDescription->ByteSize==UINT64_MAX;
            bool tightImplicit=true;
#if defined(D3D12DDI_BUILD_VERSION_0118)
            if(device->interfaceVersion>=D3D12DDI_SUPPORTED_0115){
                implicit=(heapDescription->Flags&D3D12DDI_HEAP_FLAG_0115_IMPLICIT)!=0;
                tightImplicit=implicit;
            }
#endif
            if(!opaqueTexture&&(heapDescription->CPUPageProperty!=D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE||
                rowMajorTexture||(heapDescription->Flags&D3D12DDI_HEAP_FLAG_COHERENT_SYSTEMWIDE))){
                state->kind = HeapKind::Mapped;
                const bool coherentBuffer=resourceDescription&&description.dimension==D3D12DDI_RT_BUFFER&&
                    (usages&D3D12DDI_HEAP_FLAG_BUFFERS)&&
                    (heapDescription->Flags&D3D12DDI_HEAP_FLAG_COHERENT_SYSTEMWIDE);
                const bool wholeHeapBuffer=coherentBuffer&&description.width==heapSpan;
                const bool externalHeap=device->transport.externalHeapSupported()&&!implicit&&
                    heapDescription->ByteSize!=UINT64_MAX&&(usages==D3D12DDI_HEAP_FLAG_BUFFERS||wholeHeapBuffer)&&
                    (heapDescription->CPUPageProperty==D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE||
                     heapDescription->CPUPageProperty==D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK)&&
                    heapDescription->MemoryPool==D3D12DDI_MEMORY_POOL_L0&&
                    state->alignment<=D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT&&
                    (!resourceDescription||(description.dimension==D3D12DDI_RT_BUFFER&&
                     !(description.flags&D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER)));
                const bool writeCombine=heapDescription->CPUPageProperty==D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE;
                const bool implicitBuffer=implicit&&resourceDescription&&description.dimension==D3D12DDI_RT_BUFFER&&
                    !(description.flags&D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
                const bool explicitBuffer=!implicit&&
                    (heapDescription->CPUPageProperty==D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK||writeCombine)&&
                    ((coherentBuffer&&(wholeHeapBuffer||placementBytes==heapSpan)&&
                      !(description.flags&D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER))||
                     (!resourceDescription&&usages==D3D12DDI_HEAP_FLAG_BUFFERS));
                const bool hdvWriteWatch=device->transport.hdvWriteWatch()&&device->kernelCallbacks&&
                    device->kernelCallbacks->pfnLock2Cb&&device->kernelCallbacks->pfnUnlock2Cb;
                if((device->transport.systemMemorySupported()||hdvWriteWatch)&&(implicitBuffer||explicitBuffer)&&
                    heapDescription->CPUPageProperty!=D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE&&
                    runtimeResource.handle&&device->callbacks.pfnAllocateCb&&device->callbacks.pfnDeallocateCb)
                    status=createRuntimeMappedHeap(*state,runtimeResource,externalHeap,writeCombine,explicitBuffer&&writeCombine);
                else
                    status=device->transport.createMappedBuffer(state->bytes,state->mapped,true,externalHeap,writeCombine);
                state->identity = state->mapped.object;
                state->gpuAddress = state->mapped.gpuAddress;
                state->gpuAddressBytes = state->bytes;
            } else if (resourceDescription && description.dimension != D3D12DDI_RT_BUFFER&&!tiledTexture) {
                state->kind = HeapKind::Committed;
                status = device->transport.createTexture(description, state->identity);
                resourceId = state->identity;
                ownedResource = false;
            } else {
                // The Windows DDI supplies a backing buffer for a real
                // ID3D12Heap, even when that heap will host textures. It
                // uses the same resource/heap form as committed buffers.
                state->kind = HeapKind::Placement;
                // Exact WDK heap usage flags distinguish buffer-only
                // heaps from mixed/texture heaps. An implicit committed
                // buffer cannot acquire texture placements later.
                const bool bufferOnly=usages==D3D12DDI_HEAP_FLAG_BUFFERS||
                    (implicit&&resourceDescription&&description.dimension==D3D12DDI_RT_BUFFER);
                const UINT tightCommitted=tightImplicit&&bufferOnly&&resourceDescription&&description.dimension==D3D12DDI_RT_BUFFER&&
                    (description.flags&TightAlignmentResourceFlag)&&!(description.flags&D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER)?4096u:0u;
                status=device->transport.createHeap(state->bytes,bufferOnly,state->identity,tightCommitted,
                    tiledTexture?nullptr:nativeAllocation);
            }
            if (SUCCEEDED(status)&&state->surface.flags==ASB_SURFACE_NATIVE_ALLOCATION)
                status=registerNativeAllocation(*state,runtimeResource,resourceDescription?&description:nullptr);
            if (FAILED(status))
                return status;
        }
        if (resourceDescription && !resourceId) {
            if (description.dimension == D3D12DDI_RT_BUFFER) {
                status = device->transport.createPlacedBuffer(reusedBuffer ? reusedBuffer : state->identity,
                    reusedBuffer ? reusedBufferOffset : offset,
                    description.width, resourceId, gpuAddress, description.flags);
            } else {
                if(state->kind==HeapKind::Mapped&&opaqueTexture){
                    ObjectId textureHeap=0;
                    status=state->ensureTextureHeap(textureHeap);
                    if(SUCCEEDED(status))status=device->transport.createPlacedTexture(textureHeap,offset,description,resourceId,
                        &packedMips,&packedTiles);
                }else if (
                    (rowMajorTexture&&state->kind==HeapKind::Placement&&device->transport.usesHdv())||
                    (state->kind == HeapKind::Mapped&&!standardSwizzle)) {
                    if(!mappedLayout.bytes){
                        status=device->transport.queryLinearTextureLayout(description,mappedLayout);
                        if(FAILED(status))return status;
                    }
                    if(mappedLayout.bytes>availableBytes)return E_INVALIDARG;
                    status=device->transport.createLinearTexture(state->identity,offset,description,
                        resourceId,mappedLayout);
                } else if ((state->kind == HeapKind::Placement&&!rowMajorTexture)||
                           (state->kind == HeapKind::Mapped&&standardSwizzle)) {
                    status = device->transport.createPlacedTexture(state->identity, offset,
                        description, resourceId,&packedMips,&packedTiles);
                } else return E_NOTIMPL;
            }
            if (FAILED(status))
                return status;
            if (heapDescription && description.dimension == D3D12DDI_RT_BUFFER &&
                state->kind == HeapKind::Placement) {
                state->gpuAddress = gpuAddress;
                state->gpuAddressBytes = description.width;
            }
        }
        if (resourceDescription) {
            const UINT64 bytes = description.dimension == D3D12DDI_RT_BUFFER
                ? description.width : allocationBytes;
            ::new (resourceHandle.pDrvPrivate) Resource{device, resourceId, gpuAddress, offset,
                bytes, allocationBytes, alignment, description, state, ownedResource};
            auto *resource=static_cast<Resource *>(resourceHandle.pDrvPrivate);
            resource->mappedLayout=mappedLayout;
            resource->packedMips=packedMips;resource->packedTiles=packedTiles;
        }
        if (heapDescription)
            ::new (heapHandle.pDrvPrivate) Heap{std::move(state)};
        return S_OK;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}

HRESULT APIENTRY createHeapAndResource(D3D12DDI_HDEVICE handle,
    const D3D12DDIARG_CREATEHEAP_0001 *heapDescription, D3D12DDI_HHEAP heapHandle,
    D3D12DDI_HRTRESOURCE runtimeResource, const D3D12DDIARG_CREATERESOURCE_0088 *resourceDescription,
    const D3D12DDI_CLEAR_VALUES *clear, D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session,
    D3D12DDI_HRESOURCE resourceHandle)
{
    traceDdi("CreateResource.enter",resourceDescription?resourceDescription->Width:0,
        heapDescription?heapDescription->ByteSize:0);
    if(resourceDescription&&resourceDescription->Layout==D3D12DDI_TL_ROW_MAJOR&&resourceDescription->pRowMajorLayout)
        traceDdi("CreateResource.rowMajor",resourceDescription->pRowMajorLayout->RowPitch,resourceDescription->pRowMajorLayout->SlicePitch);
    if (resourceDescription) traceDdi("CreateResource.description",
        UINT64(resourceDescription->ResourceType)<<32|UINT(resourceDescription->Format),
        UINT64(resourceDescription->Layout)<<32|UINT(resourceDescription->Flags));
    if (heapDescription) traceDdi("CreateResource.heap",heapDescription->Alignment,
        UINT64(heapDescription->CPUPageProperty)<<32|UINT(heapDescription->Flags));
    const auto status=createHeapAndResourceImpl(handle,heapDescription,heapHandle,runtimeResource,
        resourceDescription,clear,session,resourceHandle);
    traceDdi("CreateResource.exit",resourceDescription?resourceDescription->Width:0,
        heapDescription?heapDescription->ByteSize:0,status);
    return status;
}

void APIENTRY destroyHeapAndResource(D3D12DDI_HDEVICE handle,
    D3D12DDI_HHEAP heapHandle, D3D12DDI_HRESOURCE resourceHandle)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (auto *resource = static_cast<Resource *>(resourceHandle.pDrvPrivate); resource && resource->device == device)
        resource->~Resource();
    if (auto *heap = static_cast<Heap *>(heapHandle.pDrvPrivate); heap && heap->state->device == device)
        heap->~Heap();
}

HRESULT APIENTRY mapHeap(D3D12DDI_HDEVICE handle, D3D12DDI_HHEAP heapHandle, void **address)
{
    auto *heap = static_cast<Heap *>(heapHandle.pDrvPrivate);
    if (!address || !heap || !heap->state || heap->state->device != handle.pDrvPrivate)
        return E_INVALIDARG;
    *address = heap->state->mapped.allocation.cpu;
    traceDdi("MapHeap",heap->state->identity,heap->state->bytes,*address?S_OK:E_INVALIDARG);
    return *address ? S_OK : E_INVALIDARG;
}

void APIENTRY unmapHeap(D3D12DDI_HDEVICE, D3D12DDI_HHEAP)
{
    // The real coherent kernel mapping belongs to the heap's shared owner.
    // The public DDI map/unmap calls do not allocate or copy its contents.
}

D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY resourceAddress(D3D12DDI_HDEVICE handle, D3D12DDI_HRESOURCE rh)
{
    auto *resource = static_cast<Resource *>(rh.pDrvPrivate);
    return resource && resource->device == handle.pDrvPrivate ? resource->gpuAddress : 0;
}

void APIENTRY resourceAllocationInfo(D3D12DDI_HDEVICE handle,
    const D3D12DDIARG_CREATERESOURCE_0088 *input, D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS optimization,
    UINT32 alignmentRestriction, UINT, D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *output)
{
    if (!output)
        return;
    *output = {};
    output->ResourceDataSize = UINT64_MAX;
    output->ResourceDataAlignment = 65536;
    output->AdditionalDataHeaderAlignment = 1;
    output->AdditionalDataAlignment = 1;
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    TextureDescription description{};
    if (!device || !input || !project(*input, description)||
        ((description.flags&TightAlignmentResourceFlag)&&!device->transport.tightAlignmentSupported())) {
        traceDdi("CheckResourceAllocationInfo.projection",input?input->Width:0,
            input?UINT64(input->Layout)<<32|UINT(input->Flags):0,E_INVALIDARG);
        return;
    }
    UINT64 bytes = 0, alignment = 0;
    if(description.dimension!=D3D12DDI_RT_BUFFER&&description.layout==D3D12_TEXTURE_LAYOUT_ROW_MAJOR)
        traceDdi("CheckResourceAllocationInfo.rowMajor",input->pRowMajorLayout?input->pRowMajorLayout->RowPitch:0,
            input->pRowMajorLayout?input->pRowMajorLayout->SlicePitch:0);
    HRESULT status;
#ifndef _WIN32
    if ((optimization & D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_DETERMINISTIC) &&
        (description.flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) &&
        standardSurface(description, device->transport.sharedVideoSupported()) &&
        description.layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR &&
        description.width * asb_surface_format_bytes(description.format) <= UINT32_MAX) {
        const auto pitch = (description.width * asb_surface_format_bytes(description.format) + 255) & ~UINT64_C(255);
        bytes = (pitch * asb_surface_rows(description.format, description.height) + 65535) & ~UINT64_C(65535);
        alignment = 65536;
        status = bytes <= ASB_STANDARD_SURFACE_MAX_BYTES ? S_OK : E_OUTOFMEMORY;
    } else
#endif
    {
        status=queryDdiAllocation(*device,description,alignmentRestriction,bytes,alignment,input->pRowMajorLayout);
    }
    if (SUCCEEDED(status)) {
        fillAllocation(*output, bytes, alignment, description);
        if(description.layout==D3D12_TEXTURE_LAYOUT_ROW_MAJOR)output->Layout=D3D12DDI_TL_ROW_MAJOR;
        else if(description.layout==D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE&&device->transport.tiledPlacementSupported())
            output->Layout=D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE;
    }
    if(description.dimension!=D3D12DDI_RT_BUFFER)
        traceDdi("CheckResourceAllocationInfo.textureLayout",UINT(input->Layout),UINT(optimization));
    traceDdi("CheckResourceAllocationInfo",description.width,output->ResourceDataSize,status);
}

namespace {
const D3D12DDIARG_CREATERESOURCE_0088 *legacyResource109(const D3D12DDIARG_CREATERESOURCE_0109 *source,
    D3D12DDIARG_CREATERESOURCE_0088 &legacy)
{
    static_assert(offsetof(D3D12DDIARG_CREATERESOURCE_0109,CreateAtVirtualAddress)==sizeof(legacy));
    static_assert(offsetof(D3D12DDIARG_CREATERESOURCE_0109,pCastableFormats)==
        offsetof(D3D12DDIARG_CREATERESOURCE_0088,pCastableFormats));
    if(!source||source->CreateAtVirtualAddress)return nullptr;
    std::memcpy(&legacy,source,sizeof(legacy));
    return &legacy;
}
}
D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY resourceSizes109(D3D12DDI_HDEVICE h,
    const D3D12DDIARG_CREATEHEAP_0001 *heap,const D3D12DDIARG_CREATERESOURCE_0109 *source,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session)
{
    D3D12DDIARG_CREATERESOURCE_0088 legacy{};
    const auto *resource=legacyResource109(source,legacy);
    return source&&!resource?D3D12DDI_HEAP_AND_RESOURCE_SIZES{}:resourceSizes(h,heap,resource,session);
}
HRESULT APIENTRY createHeapAndResource109(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATEHEAP_0001 *heap,
    D3D12DDI_HHEAP hh,D3D12DDI_HRTRESOURCE rt,const D3D12DDIARG_CREATERESOURCE_0109 *source,
    const D3D12DDI_CLEAR_VALUES *clear,D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session,D3D12DDI_HRESOURCE rh)
{
    D3D12DDIARG_CREATERESOURCE_0088 legacy{};
    const auto *resource=legacyResource109(source,legacy);
    return source&&!resource?E_NOTIMPL:createHeapAndResource(h,heap,hh,rt,resource,clear,session,rh);
}
void APIENTRY resourceAllocationInfo109(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATERESOURCE_0109 *source,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS flags,UINT32 alignment,UINT nodes,D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *out)
{
    D3D12DDIARG_CREATERESOURCE_0088 legacy{};
    resourceAllocationInfo(h,legacyResource109(source,legacy),flags,alignment,nodes,out);
}

#if defined(D3D12DDI_BUILD_VERSION_0111)
namespace {
const D3D12DDIARG_CREATERESOURCE_0109 *legacyResource111(const D3D12DDIARG_CREATERESOURCE_0111 *source,
    D3D12DDIARG_CREATERESOURCE_0109 &legacy)
{
    static_assert(offsetof(D3D12DDIARG_CREATERESOURCE_0111,LayoutGuid)==sizeof(legacy));
    static_assert(offsetof(D3D12DDIARG_CREATERESOURCE_0111,CreateAtVirtualAddress)==
        offsetof(D3D12DDIARG_CREATERESOURCE_0109,CreateAtVirtualAddress));
    if(!source||source->Layout==D3D12DDI_TL_GUID)return nullptr;
    std::memcpy(&legacy,source,sizeof(legacy));
    return &legacy;
}
}
D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY resourceSizes111(D3D12DDI_HDEVICE h,
    const D3D12DDIARG_CREATEHEAP_0001 *heap,const D3D12DDIARG_CREATERESOURCE_0111 *source,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session)
{
    D3D12DDIARG_CREATERESOURCE_0109 legacy{};
    const auto *resource=legacyResource111(source,legacy);
    return source&&!resource?D3D12DDI_HEAP_AND_RESOURCE_SIZES{}:resourceSizes109(h,heap,resource,session);
}
HRESULT APIENTRY createHeapAndResource111(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATEHEAP_0001 *heap,
    D3D12DDI_HHEAP hh,D3D12DDI_HRTRESOURCE rt,const D3D12DDIARG_CREATERESOURCE_0111 *source,
    const D3D12DDI_CLEAR_VALUES *clear,D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session,D3D12DDI_HRESOURCE rh)
{
    D3D12DDIARG_CREATERESOURCE_0109 legacy{};
    const auto *resource=legacyResource111(source,legacy);
    return source&&!resource?E_NOTIMPL:createHeapAndResource109(h,heap,hh,rt,resource,clear,session,rh);
}
void APIENTRY resourceAllocationInfo111(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATERESOURCE_0111 *source,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS flags,UINT32 alignment,UINT nodes,D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *out)
{
    D3D12DDIARG_CREATERESOURCE_0109 legacy{};
    resourceAllocationInfo109(h,legacyResource111(source,legacy),flags,alignment,nodes,out);
}
void APIENTRY textureLayouts111(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATERESOURCE_0111 *,
    D3D12DDI_BARRIER_ACCESS,D3D12DDI_BARRIER_ACCESS,UINT *count,GUID *)
{if(count)*count=0;}
#endif

void APIENTRY existingResourceAllocationInfo(D3D12DDI_HDEVICE handle, D3D12DDI_HRESOURCE rh,
    D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *output)
{
    if (!output)
        return;
    auto *resource = static_cast<Resource *>(rh.pDrvPrivate);
    if (!resource || resource->device != handle.pDrvPrivate) {
        *output = {};
        output->ResourceDataSize = UINT64_MAX;
        output->ResourceDataAlignment = 65536;
        output->AdditionalDataHeaderAlignment = 1;
        output->AdditionalDataAlignment = 1;
        return;
    }
    fillAllocation(*output, resource->allocationBytes, resource->alignment, resource->description);
    if(resource->mappedLayout.bytes)output->Layout=D3D12DDI_TL_ROW_MAJOR;
    else if(resource->description.layout==D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE&&
        resource->device->transport.tiledPlacementSupported())output->Layout=D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE;
    traceDdi("CheckExistingResourceAllocationInfo",resource->identity,UINT(output->Layout));
}

static bool projectRaytracingInputs(const D3D12DDI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_0054 &input,
    RaytracingInputsWire &header,std::vector<RaytracingGeometryWire> &geometry)
{
    if(UINT(input.Type)>1||UINT(input.DescsLayout)>1||(UINT(input.Flags)&~0x3fu))return false;
    header={UINT(input.Type),UINT(input.Flags),input.NumDescs,0};
    const auto count=header.type==1?header.count:0u;
    if(count>geometry.max_size())return false;
    geometry.resize(count);
    for(UINT i=0;i<count;++i){
        const auto *source=input.DescsLayout==D3D12DDI_ELEMENTS_LAYOUT_ARRAY?
            (input.pGeometryDescs?input.pGeometryDescs+i:nullptr):
            (input.ppGeometryDescs?input.ppGeometryDescs[i]:nullptr);
        if(!source||UINT(source->Type)>1)return false;
        auto &target=geometry[i];target={};
        target.type=UINT(source->Type);target.flags=UINT(source->Flags);
        if(target.type==0){
            const auto &t=source->Triangles;
            target.triangles={t.ColumnMajorTransform3x4,UINT(t.IndexFormat),UINT(t.VertexFormat),
                t.IndexCount,t.VertexCount,t.IndexBuffer,t.VertexBuffer.StartAddress,t.VertexBuffer.StrideInBytes};
        }else{
            const auto &a=source->AABBs;
            target.aabbs={a.AABBCount,a.AABBs.StartAddress,a.AABBs.StrideInBytes};
        }
    }
    return true;
}

D3D12DDI_DRIVER_MATCHING_IDENTIFIER_STATUS APIENTRY checkDriverMatchingIdentifier(D3D12DDI_HDEVICE handle,
    D3D12DDI_SERIALIZED_DATA_TYPE type,const D3D12DDI_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER_0054 *identifier)
{
    if(type!=D3D12DDI_SERIALIZED_DATA_RAYTRACING_ACCELERATION_STRUCTURE)
        return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
    auto *device=static_cast<Device *>(handle.pDrvPrivate);
    bool unified=false,tiled=false;std::uint64_t maximum=0,features=0;
    std::uint8_t current[32]{};
    static_assert(sizeof(*identifier)==sizeof(current));
    if(!device||!identifier||FAILED(device->transport.queryDeviceInfo(unified,maximum,tiled,&features,current))||
        !(features&NativeFeatureRaytracingSerialization)||std::memcmp(identifier,current,16))
        return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_UNRECOGNIZED;
    return std::memcmp(identifier,current,sizeof(current))?D3D12DDI_DRIVER_MATCHING_IDENTIFIER_INCOMPATIBLE_VERSION:
        D3D12DDI_DRIVER_MATCHING_IDENTIFIER_COMPATIBLE_WITH_DEVICE;
}

void APIENTRY raytracingPrebuildInfo(D3D12DDI_HDEVICE handle,
    const D3D12DDI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_0054 *input,
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO_0054 *output)
{
    if(!output)return;
    *output={};
    auto *device=static_cast<Device *>(handle.pDrvPrivate);
    if(!device||!input)return;
    try{
        RaytracingInputsWire header{};std::vector<RaytracingGeometryWire> geometry;
        if(!projectRaytracingInputs(*input,header,geometry)||
            geometry.size()>(UINT_MAX-sizeof(header))/sizeof(RaytracingGeometryWire))return;
        for(auto &entry:geometry){
            if(entry.type==0){
                entry.triangles.transform=0;
                entry.triangles.indexAddress=0;
                entry.triangles.vertexAddress=0;
            }else entry.aabbs.address=0;
        }
        std::vector<std::byte> payload(sizeof(header)+geometry.size()*sizeof(geometry[0]));
        std::memcpy(payload.data(),&header,sizeof(header));
        if(!geometry.empty())std::memcpy(payload.data()+sizeof(header),geometry.data(),geometry.size()*sizeof(geometry[0]));
        RaytracingPrebuildWire sizes{};
        const auto status=device->transport.queryRaytracingPrebuild(payload.data(),static_cast<UINT>(payload.size()),sizes);
        traceDdi("RaytracingPrebuildInfo",header.count,sizes.resultBytes,status);
        if(SUCCEEDED(status))*output={sizes.resultBytes,sizes.scratchBytes,sizes.updateScratchBytes};
    }catch(const std::bad_alloc &){traceDdi("RaytracingPrebuildInfo",input->NumDescs,0,E_OUTOFMEMORY);}
    catch(const std::length_error &){traceDdi("RaytracingPrebuildInfo",input->NumDescs,0,E_INVALIDARG);}
}

void APIENTRY buildRaytracingAccelerationStructure(D3D12DDI_HCOMMANDLIST handle,
    const D3D12DDIARG_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_0054 *input)
{
    auto *list=static_cast<CommandList *>(handle.pDrvPrivate);
    if(!list)return;
    if(!input||(input->NumPostbuildInfoDescs&&!input->pPostbuildInfoDescs)){
        list->error(E_INVALIDARG);return;
    }
    list->record([&](CommandStream &stream){
        RaytracingInputsWire header{};std::vector<RaytracingGeometryWire> geometry;
        if(!projectRaytracingInputs(input->Inputs,header,geometry))throw std::length_error("raytracing inputs");
        const auto bytes=sizeof(RaytracingBuildCommand)+std::uint64_t(geometry.size())*sizeof(RaytracingGeometryWire)+
            std::uint64_t(input->NumPostbuildInfoDescs)*sizeof(RaytracingPostbuildWire);
        auto &command=stream.reserveCommand<RaytracingBuildCommand>(CommandOpcode::BuildRaytracingAccelerationStructure,bytes);
        command.destination=input->DestAccelerationStructureData;command.source=input->SourceAccelerationStructureData;
        command.scratch=input->ScratchAccelerationStructureData;command.inputs=header;
        command.layout=header.type==0?UINT(input->Inputs.DescsLayout):0;
        command.instances=header.type==0?input->Inputs.InstanceDescs:0;
        command.postbuildCount=input->NumPostbuildInfoDescs;
        auto *tail=reinterpret_cast<std::byte *>(&command)+sizeof(command);
        const auto geometryBytes=geometry.size()*sizeof(RaytracingGeometryWire);
        if(geometryBytes)std::memcpy(tail,geometry.data(),geometryBytes);
        tail+=geometryBytes;
        for(UINT i=0;i<command.postbuildCount;++i){
            const auto &desc=input->pPostbuildInfoDescs[i];
            const RaytracingPostbuildWire wire{desc.DestBuffer,UINT(desc.InfoType),0};
            std::memcpy(tail+std::size_t(i)*sizeof(wire),&wire,sizeof(wire));
        }
    });
}

void APIENTRY emitRaytracingAccelerationStructurePostbuildInfo(D3D12DDI_HCOMMANDLIST handle,
    const D3D12DDIARG_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_0054 *input)
{
    auto *list=static_cast<CommandList *>(handle.pDrvPrivate);
    if(!list)return;
    if(!input||(input->NumSourceAccelerationStructures&&!input->pSourceAccelerationStructureData)){
        list->error(E_INVALIDARG);return;
    }
    list->record([&](CommandStream &stream){
        const auto bytes=std::uint64_t(input->NumSourceAccelerationStructures)*sizeof(std::uint64_t);
        auto &command=stream.reserveCommand<RaytracingEmitCommand>(CommandOpcode::EmitRaytracingAccelerationStructurePostbuildInfo,
            sizeof(RaytracingEmitCommand)+bytes);
        command.destination=input->Desc.DestBuffer;command.type=UINT(input->Desc.InfoType);
        command.count=input->NumSourceAccelerationStructures;
        if(bytes)std::memcpy(reinterpret_cast<std::byte *>(&command)+sizeof(command),input->pSourceAccelerationStructureData,
            static_cast<std::size_t>(bytes));
    });
}

void APIENTRY copyRaytracingAccelerationStructure(D3D12DDI_HCOMMANDLIST handle,
    const D3D12DDIARG_COPY_RAYTRACING_ACCELERATION_STRUCTURE_0054 *input)
{
    auto *list=static_cast<CommandList *>(handle.pDrvPrivate);
    if(!list)return;
    if(!input){list->error(E_INVALIDARG);return;}
    list->record([&](CommandStream &stream){
        auto &command=stream.reserveCommand<RaytracingCopyCommand>(CommandOpcode::CopyRaytracingAccelerationStructure);
        command.destination=input->DestAccelerationStructureData;
        command.source=input->SourceAccelerationStructureData;
        command.mode=UINT(input->Mode);
    });
}

void APIENTRY getMipPacking(D3D12DDI_HDEVICE h,D3D12DDI_HRESOURCE rh,UINT *mips,UINT *tiles)
{
    if(mips)*mips=0;if(tiles)*tiles=0;
    auto *device=static_cast<Device *>(h.pDrvPrivate);auto *resource=static_cast<Resource *>(rh.pDrvPrivate);
    if(!device||!resource||resource->device!=device){if(device)device->error(E_INVALIDARG);return;}
    if(mips)*mips=resource->packedMips;if(tiles)*tiles=resource->packedTiles;
}

namespace {
TileCoordinateWire tileCoordinate(const D3D12DDI_TILED_RESOURCE_COORDINATE &s)
{return {s.X,s.Y,s.Z,s.Subresource};}
TileRegionWire tileRegion(const D3D12DDI_TILE_REGION_SIZE &s)
{return {s.NumTiles,s.UseBox!=FALSE,s.Width,s.Height,s.Depth};}
}
void APIENTRY updateTileMappings(D3D12DDI_HCOMMANDQUEUE qh,D3D12DDI_HRESOURCE rh,UINT regionCount,
    const D3D12DDI_TILED_RESOURCE_COORDINATE *coordinates,const D3D12DDI_TILE_REGION_SIZE *sizes,
    D3D12DDI_HHEAP hh,UINT rangeCount,const D3D12DDI_TILE_RANGE_FLAGS *rangeFlags,
    const UINT *heapOffsets,const UINT *tileCounts,D3D12DDI_TILE_MAPPING_FLAGS flags)
{
    auto *queue=static_cast<CommandQueue *>(qh.pDrvPrivate);
    if(!queue||!queue->state)return;auto &device=*queue->state->device;
    const auto *resource=static_cast<const Resource *>(rh.pDrvPrivate);const auto *heap=static_cast<const Heap *>(hh.pDrvPrivate);
    if(!resource||resource->device!=&device||!resource->sparseTotalTiles||
        (heap&&(!heap->state||heap->state->device!=&device))||
        (!coordinates&&regionCount!=1)||!rangeCount){device.error(E_INVALIDARG);return;}
    ObjectId heapIdentity=0;
    if(heap){
        auto &state=*heap->state;
        if(state.kind==HeapKind::Placement)heapIdentity=state.identity;
        else if(state.kind==HeapKind::Mapped&&device.transport.usesHdv()){
            if(resource->description.dimension==D3D12DDI_RT_BUFFER)heapIdentity=state.identity;
            else{
                const auto status=state.ensureTextureHeap(heapIdentity);
                if(FAILED(status)){device.error(status);return;}
            }
        }else heapIdentity=state.mapped.sparseHeap;
        if(!heapIdentity){device.error(E_INVALIDARG);return;}
    }
    const auto bytes=std::uint64_t(sizeof(TileMappingHeader))+std::uint64_t(regionCount)*sizeof(TileUpdateRegion)+
        std::uint64_t(rangeCount)*sizeof(TileMappingRange);
    if(bytes>ASB_GPU_RPC_DATA_CAP){device.error(E_INVALIDARG);return;}
    try{
        std::vector<std::byte> wire(static_cast<SIZE_T>(bytes));TileMappingHeader header{regionCount,rangeCount,static_cast<UINT>(flags),0};
        std::memcpy(wire.data(),&header,sizeof(header));auto *cursor=wire.data()+sizeof(header);
        std::uint64_t total=0;
        for(UINT i=0;i<regionCount;++i){
            TileUpdateRegion region{};if(coordinates)region.start=tileCoordinate(coordinates[i]);
            if(sizes)region.size=tileRegion(sizes[i]);else region.size.count=coordinates?1u:resource->sparseTotalTiles;
            total+=region.size.count;
            std::memcpy(cursor,&region,sizeof(region));cursor+=sizeof(region);
        }
        if(!tileCounts&&rangeCount==1&&total>UINT32_MAX){device.error(E_INVALIDARG);return;}
        for(UINT i=0;i<rangeCount;++i){
            TileMappingRange range{rangeFlags?static_cast<UINT>(rangeFlags[i]):0u,heapOffsets?heapOffsets[i]:0u,
                tileCounts?tileCounts[i]:(rangeCount==1?static_cast<UINT>(total):1u),0};
            std::memcpy(cursor,&range,sizeof(range));cursor+=sizeof(range);
        }
        std::lock_guard<std::mutex> lock(queue->execution);
        auto update = [&device,id=queue->state->identity,target=resource->identity,heapIdentity,wire=std::move(wire)]{
            return device.transport.updateSparseMappings(id,target,heapIdentity,wire.data(),static_cast<UINT>(wire.size()));
        };
        device.error(queue->scheduler ? queue->schedule(std::move(update)) : update());
    }catch(const std::bad_alloc &){device.error(E_OUTOFMEMORY);}
}
void APIENTRY copyTileMappings(D3D12DDI_HCOMMANDQUEUE qh,D3D12DDI_HRESOURCE dh,const D3D12DDI_TILED_RESOURCE_COORDINATE *dstCoord,
    D3D12DDI_HRESOURCE sh,const D3D12DDI_TILED_RESOURCE_COORDINATE *srcCoord,const D3D12DDI_TILE_REGION_SIZE *size,
    D3D12DDI_TILE_MAPPING_FLAGS flags)
{
    auto *queue=static_cast<CommandQueue *>(qh.pDrvPrivate);if(!queue||!queue->state)return;
    auto &device=*queue->state->device;const auto *dst=static_cast<const Resource *>(dh.pDrvPrivate),*src=static_cast<const Resource *>(sh.pDrvPrivate);
    if(!dst||!src||dst->device!=&device||src->device!=&device||!dst->sparseTotalTiles||!src->sparseTotalTiles||
        !dstCoord||!srcCoord||!size){device.error(E_INVALIDARG);return;}
    TileMappingCopy copy{tileCoordinate(*dstCoord),tileCoordinate(*srcCoord),tileRegion(*size),static_cast<UINT>(flags)};
    std::lock_guard<std::mutex> lock(queue->execution);
    try {
        auto submit = [&device,id=queue->state->identity,target=dst->identity,source=src->identity,copy]{
            return device.transport.copySparseMappings(id,target,source,copy);
        };
        device.error(queue->scheduler ? queue->schedule(std::move(submit)) : submit());
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

static_assert(std::is_same_v<decltype(&resourceSizes), PFND3D12DDI_CALCPRIVATEHEAPANDRESOURCESIZES_0088>);
static_assert(std::is_same_v<decltype(&createHeapAndResource), PFND3D12DDI_CREATEHEAPANDRESOURCE_0088>);
static_assert(std::is_same_v<decltype(&destroyHeapAndResource), PFND3D12DDI_DESTROYHEAPANDRESOURCE>);
static_assert(std::is_same_v<decltype(&mapHeap), PFND3D12DDI_MAPHEAP>);
static_assert(std::is_same_v<decltype(&unmapHeap), PFND3D12DDI_UNMAPHEAP>);
static_assert(std::is_same_v<decltype(&resourceAddress), PFND3D12DDI_CHECKRESOURCEVIRTUALADDRESS>);
static_assert(std::is_same_v<decltype(&resourceAllocationInfo), PFND3D12DDI_CHECKRESOURCEALLOCATIONINFO_0088>);
static_assert(std::is_same_v<decltype(&existingResourceAllocationInfo), PFND3D12DDI_CHECKEXISITINGRESOURCEALLOCATIONINFO_0022>);

namespace {
HRESULT changeResidency(Device &device, bool resident, UINT count, const D3D12DDI_HANDLE_AND_TYPE *objects)
{
    if (count && !objects) return E_INVALIDARG;
    try {
        std::vector<ObjectId> identities;
        identities.reserve(count);
        auto append=[&](ObjectId id){
            if(id&&std::find(identities.begin(),identities.end(),id)==identities.end())identities.push_back(id);
        };
        for (UINT i = 0; i < count; ++i) {
            const auto &object = objects[i];
            if (!object.Handle) return E_INVALIDARG;
            ObjectId id = 0;
            switch (object.Type) {
            case D3D12DDI_HT_HEAP: {
                const auto *heap = static_cast<const Heap *>(object.Handle);
                if (!heap->state || heap->state->device != &device) return E_INVALIDARG;
                id = heap->state->identity;
                append(heap->state->textureHeap.load(std::memory_order_acquire));
                break;
            }
            case D3D12DDI_HT_0012_RESOURCE: {
                const auto *resource = static_cast<const Resource *>(object.Handle);
                if (resource->device != &device || !resource->heap) return E_INVALIDARG;
                id = resource->heap->identity;
                append(resource->heap->textureHeap.load(std::memory_order_acquire));
                break;
            }
            case D3D12DDI_HT_DESCRIPTOR_HEAP: {
                const auto *heap = static_cast<const DescriptorHeap *>(object.Handle);
                if (heap->device != &device) return E_INVALIDARG;
                // A CPU-only descriptor heap has no GPU backing allocation.
                id = heap->mapped.object;
                break;
            }
            case D3D12DDI_HT_QUERY_HEAP: {
                const auto *query = static_cast<const QueryHeap *>(object.Handle);
                if (query->device != &device || !query->identity) return E_INVALIDARG;
                // Visibility storage is a real Metal allocation; counters
                // are owned by Metal's counter-sample-buffer interface.
                if (query->type == D3D12DDI_QUERY_HEAP_TYPE_OCCLUSION) id = query->identity;
                break;
            }
            case D3D12DDI_HT_PIPELINE_STATE: {
                // Native Metal render/compute pipeline states are not
                // MTLAllocation objects. Metal owns their code storage.
                const auto *pipeline = static_cast<const Pipeline *>(object.Handle);
                if (pipeline->device != &device || !pipeline->identity) return E_INVALIDARG;
                break;
            }
            case D3D12DDI_HT_0040_COMMAND_POOL: {
                const auto *pool = static_cast<const CommandPool *>(object.Handle);
                if (!pool->state || pool->state->device != &device) return E_INVALIDARG;
                break; // The new recording storage is CPU-side.
            }
            case D3D12DDI_HT_0080_VIDEO_ENCODER:
            case D3D12DDI_HT_0080_VIDEO_ENCODER_HEAP:
                if (!ownsEncoderPageable(device, object)) return E_INVALIDARG;
                break;
            case D3D12DDI_HT_0020_VIDEO_DECODER:
            case D3D12DDI_HT_0032_VIDEO_DECODER_HEAP:
            case D3D12DDI_HT_0020_VIDEO_PROCESSOR:
                if (!ownsVideoPageable(device, object)) return E_INVALIDARG;
                break;
            default: return E_NOTIMPL;
            }
            append(id);
        }
        return device.transport.setResidency(resident, static_cast<UINT>(identities.size()), identities.data());
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}
}

HRESULT APIENTRY makeResident(D3D12DDI_HDEVICE h, D3D12DDIARG_MAKERESIDENT_0001 *args)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    if (!device || !args || args->NumAdapters > 1) return E_INVALIDARG;
    args->WaitMask = 0;
    if (args->pPagingFenceValue && args->NumAdapters) args->pPagingFenceValue[0] = 0;
    // Host residency changes are committed synchronously. The GPU-PV shared
    // pool owns and pins its KMT backing separately for the map lifetime.
    return changeResidency(*device, true, args->NumObjects, args->pObjects);
}
HRESULT APIENTRY evict(D3D12DDI_HDEVICE h, const D3D12DDIARG_EVICT *args)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    if (!device || !args) return E_INVALIDARG;
    return changeResidency(*device, false, args->NumObjects, args->pObjects);
}

namespace {
struct OfferIdentity {
    ObjectId native=0;
    D3DKMT_HANDLE kernel=0;
    ObjectId secondary=0;
};
ObjectId resourceHeapIdentity(const Resource &resource)
{
    const auto &heap=*resource.heap;
    const auto textureHeap=heap.textureHeap.load(std::memory_order_acquire);
    return textureHeap&&opaqueTextureLayout(resource.description)?textureHeap:heap.identity;
}
bool offerIdentity(Device &device,const Resource *resource,OfferIdentity &id)
{
    if(!resource||resource->device!=&device||!resource->heap)return false;
    // Offering an individual placed object must not purge other allocations
    // in its heap. The native service preserves that child's storage.
    const auto allocation=resourceHeapIdentity(*resource);
    id.native=resource->heap->kind==HeapKind::Placement||allocation!=resource->heap->identity
        ?resource->identity:allocation;
    id.kernel=resource->heap->kernelAllocation;
    return id.native||id.kernel;
}
bool offerIdentity(Device &device,const D3D12DDI_HANDLE_AND_TYPE &object,OfferIdentity &id)
{
    if(!object.Handle)return false;
    switch(object.Type){
    case D3D12DDI_HT_HEAP:{
        const auto *heap=static_cast<const Heap *>(object.Handle);
        if(!heap->state||heap->state->device!=&device)return false;
        id={heap->state->identity,heap->state->kernelAllocation,
            heap->state->textureHeap.load(std::memory_order_acquire)};return true;
    }
    case D3D12DDI_HT_0012_RESOURCE:return offerIdentity(device,static_cast<const Resource *>(object.Handle),id);
    case D3D12DDI_HT_DESCRIPTOR_HEAP:{
        const auto *heap=static_cast<const DescriptorHeap *>(object.Handle);
        if(heap->device!=&device)return false;id.native=heap->mapped.object;return true;
    }
    case D3D12DDI_HT_QUERY_HEAP:{
        const auto *heap=static_cast<const QueryHeap *>(object.Handle);
        if(heap->device!=&device||!heap->identity)return false;id.native=heap->identity;return true;
    }
    case D3D12DDI_HT_PIPELINE_STATE:{
        const auto *p=static_cast<const Pipeline *>(object.Handle);
        return p->device==&device&&p->identity; // Native pipeline code owned by Metal.
    }
    case D3D12DDI_HT_0040_COMMAND_POOL:{
        const auto *p=static_cast<const CommandPool *>(object.Handle);
        return p->state&&p->state->device==&device; // CPU recording storage.
    }
    default:return false;
    }
}
HRESULT offerOne(Device &device,const OfferIdentity &id,D3DDDI_OFFER_PRIORITY priority)
{
    auto status=id.native?device.transport.offerObject(id.native,static_cast<UINT>(priority)):S_OK;
    if(FAILED(status))return status;
    auto undo=[&](ObjectId object){if(object){bool discarded=false;device.transport.reclaimObject(object,discarded);}};
    if(id.secondary){
        status=device.transport.offerObject(id.secondary,static_cast<UINT>(priority));
        if(FAILED(status)){undo(id.native);return status;}
    }
    if(id.kernel&&device.kernelCallbacks&&device.kernelCallbacks->pfnOfferAllocationsCb){
        D3DDDICB_OFFERALLOCATIONS arguments{};arguments.NumAllocations=1;
        arguments.HandleList=&id.kernel;arguments.Priority=priority;
        status=device.kernelCallbacks->pfnOfferAllocationsCb(device.runtime.handle,&arguments);
        if(FAILED(status)){undo(id.secondary);undo(id.native);}
    }
    return status;
}
HRESULT reclaimOne(Device &device,const OfferIdentity &id,bool &discarded,
    std::map<ObjectId,bool> &nativeResults,std::map<D3DKMT_HANDLE,bool> &kernelResults)
{
    discarded=false;
    if(id.kernel&&device.kernelCallbacks&&device.kernelCallbacks->pfnReclaimAllocationsCb){
        auto prior=kernelResults.find(id.kernel);
        if(prior==kernelResults.end()){
            BOOL lost=FALSE;D3DDDICB_RECLAIMALLOCATIONS arguments{};arguments.NumAllocations=1;
            arguments.HandleList=&id.kernel;arguments.pDiscarded=&lost;
            const auto status=device.kernelCallbacks->pfnReclaimAllocationsCb(device.runtime.handle,&arguments);
            if(FAILED(status))return status;prior=kernelResults.emplace(id.kernel,lost!=FALSE).first;
        }
        discarded=prior->second;
    }
    for(const auto object:{id.native,id.secondary}){
        if(!object)continue;
        auto prior=nativeResults.find(object);
        if(prior==nativeResults.end()){
            bool lost=false;const auto status=device.transport.reclaimObject(object,lost);
            if(FAILED(status))return status;prior=nativeResults.emplace(object,lost).first;
        }
        discarded|=prior->second;
    }
    return S_OK;
}
HRESULT offerMany(Device &device,const std::vector<OfferIdentity> &objects,D3DDDI_OFFER_PRIORITY priority)
{
    for(SIZE_T i=0;i<objects.size();++i){
        auto id=objects[i];
        auto seen=[&](ObjectId object){return std::any_of(objects.begin(),objects.begin()+i,
            [object](const auto &entry){return entry.native==object||entry.secondary==object;});};
        if(id.native&&seen(id.native))id.native=0;
        if(id.secondary&&seen(id.secondary))id.secondary=0;
        if(id.kernel&&std::any_of(objects.begin(),objects.begin()+i,
            [&](const auto &entry){return entry.kernel==id.kernel;}))id.kernel=0;
        const auto status=offerOne(device,id,priority);if(FAILED(status))return status;
    }
    return S_OK;
}
HRESULT reclaimMany(Device &device,const std::vector<OfferIdentity> &objects,BOOL *discarded)
{
    std::vector<BOOL> results(objects.size(),FALSE);
    std::map<ObjectId,bool> nativeResults;
    std::map<D3DKMT_HANDLE,bool> kernelResults;
    for(SIZE_T i=0;i<objects.size();++i){
        bool lost=false;const auto status=reclaimOne(device,objects[i],lost,nativeResults,kernelResults);
        if(FAILED(status))return status;results[i]=lost;
    }
    if(discarded)std::copy(results.begin(),results.end(),discarded);return S_OK;
}
}

HRESULT APIENTRY offerResources(D3D12DDI_HDEVICE h,const D3D12DDIARG_OFFERRESOURCES *args)
{
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    if(!device||!args||(args->NumObjects&&!args->pObjects))return E_INVALIDARG;
    try{
        std::vector<OfferIdentity> objects(args->NumObjects);
        for(UINT i=0;i<args->NumObjects;++i)if(!offerIdentity(*device,args->pObjects[i],objects[i]))return E_INVALIDARG;
        return offerMany(*device,objects,args->Priority);
    }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
}
HRESULT APIENTRY reclaimResources(D3D12DDI_HDEVICE h,D3D12DDIARG_RECLAIMRESOURCES_0001 *args)
{
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    if(!device||!args||args->NumAdapters>1||(args->NumObjects&&!args->pObjects))return E_INVALIDARG;
    args->WaitMask=0;if(args->NumAdapters&&args->pPagingFenceValue)args->pPagingFenceValue[0]=0;
    try{
        std::vector<OfferIdentity> objects(args->NumObjects);
        for(UINT i=0;i<args->NumObjects;++i)if(!offerIdentity(*device,args->pObjects[i],objects[i]))return E_INVALIDARG;
        return reclaimMany(*device,objects,args->pDiscarded);
    }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
}
HRESULT APIENTRY dxgiOfferResources(DXGI_DDI_ARG_OFFERRESOURCES *args)
{
    if(!args||!args->hDevice||(args->Resources&&!args->pResources))return E_INVALIDARG;
    auto *device=reinterpret_cast<Device *>(args->hDevice);
    try{
        std::vector<OfferIdentity> objects(args->Resources);
        for(UINT i=0;i<args->Resources;++i)if(!offerIdentity(*device,reinterpret_cast<const Resource *>(args->pResources[i]),objects[i]))return E_INVALIDARG;
        return offerMany(*device,objects,args->Priority);
    }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
}
HRESULT APIENTRY dxgiReclaimResources(DXGI_DDI_ARG_RECLAIMRESOURCES *args)
{
    if(!args||!args->hDevice||(args->Resources&&!args->pResources))return E_INVALIDARG;
    auto *device=reinterpret_cast<Device *>(args->hDevice);
    try{
        std::vector<OfferIdentity> objects(args->Resources);
        for(UINT i=0;i<args->Resources;++i)if(!offerIdentity(*device,reinterpret_cast<const Resource *>(args->pResources[i]),objects[i]))return E_INVALIDARG;
        return reclaimMany(*device,objects,args->pDiscarded);
    }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
}
HRESULT APIENTRY dxgiSetResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *args)
{
    if(!args||!args->hDevice||!args->hResource)return E_INVALIDARG;
    auto *device=reinterpret_cast<Device *>(args->hDevice);auto *resource=reinterpret_cast<Resource *>(args->hResource);
    if(resource->device!=device||!resource->heap)return E_INVALIDARG;
    const auto &heap=*resource->heap;
    if(heap.kernelAllocation&&device->kernelCallbacks&&device->kernelCallbacks->pfnSetPriorityCb){
        D3DDDICB_SETPRIORITY cb{};cb.NumAllocations=1;cb.HandleList=&heap.kernelAllocation;cb.pPriorities=&args->Priority;
        const auto status=device->kernelCallbacks->pfnSetPriorityCb(device->runtime.handle,&cb);if(FAILED(status))return status;
    }
    const auto allocation=resourceHeapIdentity(*resource);
    return allocation?device->transport.setObjectPriority(allocation,args->Priority):S_OK;
}
HRESULT APIENTRY dxgiQueryResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *args)
{
    if(!args||!args->hDevice||(args->Resources&&(!args->pResources||!args->pStatus)))return E_INVALIDARG;
    auto *device=reinterpret_cast<Device *>(args->hDevice);
    for(SIZE_T i=0;i<args->Resources;++i){
        const auto *resource=reinterpret_cast<const Resource *>(args->pResources[i]);
        if(!resource||resource->device!=device||!resource->heap)return E_INVALIDARG;
        const auto &heap=*resource->heap;
        UINT value=0;
        if(heap.kernelAllocation&&device->kernelCallbacks&&device->kernelCallbacks->pfnQueryResidencyCb){
            D3DDDI_RESIDENCYSTATUS residency{};D3DDDICB_QUERYRESIDENCY cb{};cb.NumAllocations=1;
            cb.HandleList=&heap.kernelAllocation;cb.pResidencyStatus=&residency;
            const auto status=device->kernelCallbacks->pfnQueryResidencyCb(device->runtime.handle,&cb);if(FAILED(status))return status;
            value=static_cast<UINT>(residency);
        }else{
            const auto status=device->transport.queryObjectResidency(resourceHeapIdentity(*resource),value);if(FAILED(status))return status;
        }
        if(value<1||value>3)return E_UNEXPECTED;args->pStatus[i]=static_cast<DXGI_DDI_RESIDENCY>(value);
    }
    return S_OK;
}
HRESULT APIENTRY dxgiTrimResidency(DXGI_DDI_ARG_TRIMRESIDENCYSET *args)
{
    if(!args||!args->hDevice)return E_INVALIDARG;
    return reinterpret_cast<Device *>(args->hDevice)->transport.trimOffered(args->NumBytesToTrim);
}
static_assert(std::is_same_v<decltype(&makeResident), PFND3D12DDI_MAKERESIDENT_0001>);
static_assert(std::is_same_v<decltype(&evict), PFND3D12DDI_EVICT2>);

D3DKMT_HANDLE APIENTRY resourceAllocationHandle(D3D12DDI_HDEVICE h, D3D10DDI_HRESOURCE handle)
{
    const auto *resource = static_cast<const Resource *>(handle.pDrvPrivate);
    if (!resource || resource->device != h.pDrvPrivate || !resource->heap) return 0;
    return resource->heap->kernelAllocation;
}

void APIENTRY debugAllocationInfo(D3D12DDI_HDEVICE h, D3D12DDI_HANDLE_AND_TYPE object,
    UINT *numVA, D3D12DDI_DEBUG_VIRTUAL_ADDRESS_ALLOCATION_INFO_0012 *va,
    UINT *numKMT, D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 *kmt)
{
    // WDK 0014 allocation diagnostics: report actual guest-visible native
    // addresses and real KMT backing allocations, using count-only calls as
    // well as bounded output arrays. Remote-only Metal objects do not have
    // an associated guest KMT allocation or exposed GPU virtual address.
    const auto *device = static_cast<const Device *>(h.pDrvPrivate);
    D3D12DDI_DEBUG_VIRTUAL_ADDRESS_ALLOCATION_INFO_0012 addresses[2]{};
    D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 allocations[1]{};
    UINT addressCount = 0, allocationCount = 0;
    auto addAddress = [&](UINT64 start, UINT64 bytes) {
        if (start && bytes && start <= UINT64_MAX - bytes && addressCount < std::size(addresses))
            addresses[addressCount++] = {0, start, start + bytes};
    };
    auto addAllocation = [&](D3DKMT_HANDLE allocation, UINT64 offset, UINT64 bytes) {
        if (allocation && bytes && offset <= UINT64_MAX - bytes && !allocationCount)
            allocations[allocationCount++] = {0, allocation, offset, bytes};
    };
    auto mappedAllocation = [&](const MappedBuffer &mapped, UINT64 offset, UINT64 bytes) {
        const auto &a = mapped.allocation;
        const UINT64 base = UINT64(a.dataOffset) + a.arenaOffset;
        const UINT64 limit = a.arena ? a.arenaBytes : a.logicalBytes;
        if (offset <= limit && bytes <= limit - offset && base <= UINT64_MAX - offset)
            addAllocation(a.allocation, base + offset, bytes);
    };
    if (device && object.Handle) switch (object.Type) {
    case D3D12DDI_HT_0012_RESOURCE: {
        const auto *r = static_cast<const Resource *>(object.Handle);
        if (r->device != device) break;
        addAddress(r->gpuAddress, r->bytes);
        if (r->heap) {
            const auto &heap = *r->heap;
            if (r->offset <= heap.bytes && r->allocationBytes <= heap.bytes - r->offset) {
                if (heap.mapped.object) mappedAllocation(heap.mapped, r->offset, r->allocationBytes);
                else addAllocation(heap.kernelAllocation, r->offset, r->allocationBytes);
            }
        }
        break;
    }
    case D3D12DDI_HT_HEAP: {
        const auto &heap = static_cast<const Heap *>(object.Handle)->state;
        if (!heap || heap->device != device) break;
        addAddress(heap->gpuAddress, heap->gpuAddressBytes);
        if (heap->mapped.object) mappedAllocation(heap->mapped, 0, heap->bytes);
        else addAllocation(heap->kernelAllocation, 0, heap->bytes);
        break;
    }
    case D3D12DDI_HT_DESCRIPTOR_HEAP: {
        const auto *heap = static_cast<const DescriptorHeap *>(object.Handle);
        if (heap->device != device || !heap->mapped.object) break;
        const UINT64 bytes = UINT64(heap->count) * heap->stride;
        addAddress(heap->mapped.gpuAddress, bytes);
        mappedAllocation(heap->mapped, 0, bytes);
        break;
    }
    case D3D12DDI_HT_FENCE: {
        const auto *fence = static_cast<const Fence *>(object.Handle);
        if (fence->device != device) break;
        const auto value = fence->placements.FenceValue.BaseAddress;
        const auto monitored = fence->placements.FenceMonitoredValue.BaseAddress;
        addAddress(value, sizeof(UINT64));
        if (monitored != value) addAddress(monitored, sizeof(UINT64));
        break;
    }
    default: break;
    }
    if (numVA) {
        const UINT count = va ? std::min(*numVA, addressCount) : addressCount;
        if (va) std::copy_n(addresses, count, va);
        *numVA = count;
    }
    if (numKMT) {
        const UINT count = kmt ? std::min(*numKMT, allocationCount) : allocationCount;
        if (kmt) std::copy_n(allocations, count, kmt);
        *numKMT = count;
    }
    traceDdi("DebugAllocationInfo", UINT(object.Type), UINT64(addressCount) << 32 | allocationCount);
}
static_assert(std::is_same_v<decltype(&debugAllocationInfo), PFND3D12DDI_GET_DEBUG_ALLOCATION_INFO_0014>);

void APIENTRY subresourceInfo(D3D12DDI_HDEVICE h, D3D12DDI_HRESOURCE rh, UINT index, D3D12DDI_SUBRESOURCE_INFO *out)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    const auto *resource = static_cast<const Resource *>(rh.pDrvPrivate);
    if (out) *out = {};
    if (!device || !resource || resource->device != device || !out) {
        if (device) device->error(E_INVALIDARG);
        return;
    }
    if (resource->heap && resource->heap->kind == HeapKind::Presentation) {
        if (index) { device->error(E_INVALIDARG); return; }
        out->RowStride = resource->heap->surface.row_pitch;
        out->DepthStride = out->RowStride * resource->heap->surface.height;
    } else if (resource->description.dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (index) { device->error(E_INVALIDARG); return; }
        // The Windows runtime adds the resource's own placement offset
        // to MapHeap. This DDI reports the offset *within the resource*,
        // not the heap (D3D12_SUBRESOURCE_INFO::Offset).
        out->Offset = 0;
        out->RowStride = resource->bytes;
        out->DepthStride = resource->bytes;
    } else if (resource->description.layout==D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
        StandardSwizzleLayout layout{};
        if(index||!standardSwizzleLayout(resource->description,layout)||layout.bytes!=resource->allocationBytes){
            device->error(E_INVALIDARG);return;
        }
        out->RowStride=layout.rowPitch;
        out->DepthStride=layout.bytes;
    } else if (resource->mappedLayout.bytes) {
        LinearSubresourceLayout mapped{};UINT64 total=0;
        if(!describeLinearTexture(resource->description,resource->mappedLayout,index,mapped,total)||
            total!=resource->mappedLayout.bytes){device->error(E_INVALIDARG);return;}
        out->RowStride=mapped.rowPitch;
        out->DepthStride=mapped.imagePitch;
        out->Offset=mapped.offset;
    } else {
        // Private Metal texture storage is opaque. No CPU-addressable
        // stride is exported; copyable footprints use the pitched-copy DDI.
        const auto mips = resource->description.mipLevels;
        const auto slices = resource->description.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
            ? 1u : resource->description.depthOrArraySize;
        if (mips && index >= UINT(mips) * slices * planarVideoPlanes(resource->description.format)) device->error(E_INVALIDARG);
    }
    traceDdi("CheckSubresourceInfo",resource->identity,out->Offset);
    traceDdi("CheckSubresourceInfo.strides",out->RowStride,out->DepthStride);
}
UINT APIENTRY presentPrivateSize(D3D12DDI_HDEVICE, const D3D12DDIARG_PRESENT_0001 *)
{ return 0; } // Presentation requires allocation/context handles, not private kernel bytes.

namespace {
Resource *surfaceResource(Device *device, D3D12DDI_HRESOURCE handle)
{
    auto *resource = static_cast<Resource *>(handle.pDrvPrivate);
    return resource && resource->device == device && resource->description.dimension != D3D12_RESOURCE_DIMENSION_BUFFER
        ? resource : nullptr;
}
}

void recordSurfaceCopy(CommandList &list, const Resource &src, UINT sourceSubresource,
                       const Resource &dst, UINT destinationSubresource, UINT x, UINT y, const D3D12_BOX *box)
{
    list.record([&](CommandStream &s) {
        auto &c = s.reserveCommand<CopyTextureCommand>(CommandOpcode::CopyTextureRegion);
        c.source.resource = src.identity; c.source.offset = sourceSubresource; c.source.layout = 0x40;
        c.source.format = src.description.format;
        c.destination.resource = dst.identity; c.destination.offset = destinationSubresource; c.destination.layout = 0x40;
        c.destination.format = dst.description.format;
        c.x = x; c.y = y; c.hasBox = box != nullptr;
        if (box) c.box = *box;
    });
}
void APIENTRY present(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HCOMMANDQUEUE qh,
    const D3D12DDIARG_PRESENT_0001 *args, D3D12DDI_PRESENT_0051 *out,
    D3D12DDI_PRESENT_CONTEXTS_0051 *contexts, D3D12DDI_PRESENT_HWQUEUES_0051 *hardware)
{
    auto *queue = static_cast<CommandQueue *>(qh.pDrvPrivate);
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (out) *out = {};
    if (contexts) *contexts = {};
    if (hardware) *hardware = {};
    if (!queue || !queue->state) return;
    auto *device = queue->state->device;
    if (!out || !contexts || !args || !args->phSurfacesToPresent || args->SurfacesToPresent != 1 ||
        args->phSurfacesToPresent[0].SubResourceIndex || (list && list->device != device)) {
        device->error(E_INVALIDARG); return;
    }
    auto *src = surfaceResource(device, args->phSurfacesToPresent[0].hSurface);
    auto *dst = surfaceResource(device, args->hDstResource);
    if (!src || !src->heap || !src->heap->kernelAllocation ||
        (args->hDstResource.pDrvPrivate && (!dst || !dst->heap || !dst->heap->kernelAllocation))) {
        device->error(DXGI_ERROR_UNSUPPORTED); return;
    }
    if (dst && dst != src) {
        if (!list || list->closed || args->DstSubResourceIndex ||
            src->description.width != dst->description.width || src->description.height != dst->description.height ||
            src->description.format != dst->description.format || (args->DirtyRects && !args->pDirtyRects)) {
            device->error(DXGI_ERROR_UNSUPPORTED); return;
        }
        for (UINT i = 0; i < args->DirtyRects; ++i) {
            const auto &r = args->pDirtyRects[i];
            if (r.left < 0 || r.top < 0 || r.right < r.left || r.bottom < r.top ||
                UINT64(r.right) > src->description.width || UINT(r.bottom) > src->description.height) {
                device->error(E_INVALIDARG); return;
            }
        }
        if (!args->DirtyRects) {
            recordSurfaceCopy(*list, *src, 0, *dst, 0, 0, 0, nullptr);
            out->AddedGpuWork = SUCCEEDED(list->failure);
        } else {
            for (UINT i = 0; i < args->DirtyRects; ++i) {
                const auto &r = args->pDirtyRects[i];
                if (r.left == r.right || r.top == r.bottom) continue;
                D3D12_BOX box{UINT(r.left),UINT(r.top),0,UINT(r.right),UINT(r.bottom),1};
                recordSurfaceCopy(*list, *src, 0, *dst, 0, box.left, box.top, &box);
                out->AddedGpuWork = SUCCEEDED(list->failure);
            }
        }
        if (FAILED(list->failure)) return;
    }
    // The runtime submits AddedGpuWork then performs the actual kernel
    // present on the same context. No fabricated completion or frame copy.
    out->BroadcastSrcAllocation[0] = src->heap->kernelAllocation;
    out->BroadcastDstAllocation[0] = dst ? dst->heap->kernelAllocation : 0;
    out->BackBufferMultiplicity = 1;
    contexts->hContext = queue->context;
}

void APIENTRY blt(D3D12DDI_HCOMMANDLIST lh, const D3D12DDIARG_BLT *args)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list) return;
    if (!args) { list->error(E_INVALIDARG); return; }
    auto *src = surfaceResource(list->device, args->hSrcResource);
    auto *dst = surfaceResource(list->device, args->hDstResource);
    if (!src || !dst || args->SrcRight < args->SrcLeft || args->SrcBottom < args->SrcTop ||
        args->DstRight < args->DstLeft || args->DstBottom < args->DstTop) {
        list->error(E_INVALIDARG); return;
    }
    if (args->SrcRight - args->SrcLeft != args->DstRight - args->DstLeft ||
        args->SrcBottom - args->SrcTop != args->DstBottom - args->DstTop ||
        args->Rotate != DXGI_DDI_MODE_ROTATION_IDENTITY) {
        list->error(E_NOTIMPL); return;
    }
    const D3D12_BOX box{args->SrcLeft,args->SrcTop,0,args->SrcRight,args->SrcBottom,1};
    recordSurfaceCopy(*list, *src, args->SrcSubresource, *dst, args->DstSubresource, args->DstLeft, args->DstTop, &box);
}
static_assert(std::is_same_v<decltype(&present), PFND3D12DDI_PRESENT_0051>);
static_assert(std::is_same_v<decltype(&blt), PFND3D12DDI_BLT>);
static_assert(std::is_same_v<decltype(&openHeapAndResource), PFND3D12DDI_OPENHEAPANDRESOURCE_0043>);
static_assert(std::is_same_v<decltype(&openedSizes), PFND3D12DDI_CALCPRIVATEOPENEDHEAPANDRESOURCESIZES_0043>);

} // namespace asb::ddi
