#include "ddi-descriptors.h"
#include "ddi-resources.h"
#include "gpu-rpc.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace asb::ddi {
namespace {

UINT borderRange(UINT format)
{
    switch(format){
    case DXGI_FORMAT_R16G16B16A16_SNORM:case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R16G16_SNORM:case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R16_SNORM:case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_BC4_SNORM:case DXGI_FORMAT_BC5_SNORM:
        return DescriptorViewSNorm;
    case DXGI_FORMAT_R16G16B16A16_UNORM:case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16_UNORM:case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:case DXGI_FORMAT_R16_UNORM:case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_A8_UNORM:case DXGI_FORMAT_R1_UNORM:
    case DXGI_FORMAT_R8G8_B8G8_UNORM:case DXGI_FORMAT_G8R8_G8B8_UNORM:
    case DXGI_FORMAT_BC1_UNORM:case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_UNORM:case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM:case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC4_UNORM:case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_BC7_UNORM:case DXGI_FORMAT_BC7_UNORM_SRGB:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return DescriptorViewUNorm;
    default:return 0;
    }
}

bool arbitraryBorder(UINT flags,bool split)
{
    return (flags&SamplerMetadataCustomBorder)&&(!split||!(flags&SamplerMetadataPackedOpaqueBlack));
}
bool opaqueBlackBorder(UINT flags)
{
    return (flags&SamplerMetadataPackedOpaqueBlack)!=0;
}

std::byte *lookup(Device &device, D3D12DDI_CPU_DESCRIPTOR_HANDLE handle,
                  D3D12DDI_DESCRIPTOR_HEAP_TYPE type, UINT descriptors,DescriptorHeap **owner=nullptr,UINT *index=nullptr)
{
    const auto address = handle.ptr;
    auto position = device.descriptorHeaps.upper_bound(address);
    if (position == device.descriptorHeaps.begin())
        return nullptr;
    --position;
    auto *heap = position->second;
    if (heap->type != type)
        return nullptr;
    const auto offset = address - position->first;
    if (offset % heap->stride || offset / heap->stride > heap->count ||
        descriptors > heap->count - offset / heap->stride)
        return nullptr;
    if(owner)*owner=heap;
    if(index)*index=static_cast<UINT>(offset/heap->stride);
    return heap->cpu() + offset;
}

} // namespace

UINT APIENTRY descriptorSize(D3D12DDI_HDEVICE, D3D12DDI_DESCRIPTOR_HEAP_TYPE type)
{
    const UINT bits = static_cast<UINT>(type);
    const UINT resourceOrSamplerIncrement = bits < 2u ? 24u : 0u;
    return (bits & ~1u) == 2u ? 18u : resourceOrSamplerIncrement;
}

SIZE_T APIENTRY descriptorHeapSize(D3D12DDI_HDEVICE device, const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *desc)
{
    return device.pDrvPrivate && desc ? sizeof(DescriptorHeap) : 0;
}

HRESULT initializeDescriptorHeapStorage(GpuPvTransport &transport, D3D12DDI_DESCRIPTOR_HEAP_TYPE type,
    UINT count, bool shaderVisible, DescriptorHeap &heap)
{
    const UINT stride = descriptorSize({}, type);
    const bool border=transport.customBorderSupported();
    const bool feedback=transport.samplerFeedbackSupported();
    UINT metadataStride=0;
    if(type==D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        metadataStride=transport.viewMetadataStride();
    if(type==D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER&&(feedback||transport.samplerMetadataSupported()))
        metadataStride=feedback?sizeof(DescriptorFeedbackSamplerMetadata):
            border?sizeof(DescriptorBorderMetadata):sizeof(DescriptorSamplerMetadata);
    const bool companion=type==D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER&&samplerBorderMetadataStride(metadataStride);
    const bool packedBorder=companion&&transport.packedBorderSupported();
    const bool pointReduction=packedBorder&&feedback&&transport.pointMipReductionSupported();
    const bool sparseCompanion=type==D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV&&metadataStride==sizeof(DescriptorSparseViewMetadata);
    const bool unclampedViews=type==D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV&&extendedViewMetadataStride(metadataStride)&&
        transport.unclampedViewsSupported();
    const bool compactSparse=shaderVisible&&sparseCompanion&&count<=sparseCompanionRange&&
        transport.compactSparseDescriptorsSupported();
    const bool deferredMetadata=shaderVisible&&metadataStride&&type==D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    const bool metadataRecords=shaderVisible&&!deferredMetadata;
    const SIZE_T baseStride=stride+metadataStride+(metadataStride&&metadataRecords?24:0);
    const SIZE_T allocationStride=baseStride+(companion?24:0)+(packedBorder?24:0)+(unclampedViews?24:0)+
        (sparseCompanion&&!compactSparse?24:0);
    const SIZE_T extra=companion?samplerMetadataHeaderSize(pointReduction):(unclampedViews||sparseCompanion)?
        static_cast<SIZE_T>(unclampedViewOffset(count,metadataStride,metadataRecords)-
            std::uint64_t(count)*baseStride):0;
    if (!stride || count > (std::numeric_limits<SIZE_T>::max()-extra) / allocationStride)
        return E_INVALIDARG;
    try {
        const SIZE_T bytes = SIZE_T(count) * allocationStride+extra;
        std::unique_ptr<std::byte[]> storage;
        MappedBuffer mapped{};
        if (shaderVisible) {
            const auto status = transport.createMappedBuffer(bytes, mapped);
            if (FAILED(status))
                return status;
            std::memset(mapped.allocation.cpu, 0, bytes);
            const auto registered = transport.registerDescriptorHeap(mapped.object,
                static_cast<UINT>(type), count, stride,metadataStride,packedBorder,pointReduction,
                unclampedViews,compactSparse,deferredMetadata);
            if (FAILED(registered)) {
                transport.releaseMappedBuffer(mapped);
                return registered;
            }
        } else {
            storage = std::make_unique<std::byte[]>(bytes);
        }
        heap.type=type;heap.count=count;heap.stride=stride;
        heap.storage=std::move(storage);heap.mapped=mapped;heap.metadataStride=metadataStride;
        heap.packedBorder=packedBorder;heap.packedBorderGate=packedBorder&&transport.packedBorderGateSupported();
        heap.pointReduction=pointReduction;heap.unclampedViews=unclampedViews;
        heap.compactSparse=compactSparse;heap.deferredMetadata=deferredMetadata;
        return S_OK;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}

HRESULT APIENTRY createDescriptorHeap(D3D12DDI_HDEVICE handle,
    const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *desc, D3D12DDI_HDESCRIPTORHEAP heapHandle)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !desc || !heapHandle.pDrvPrivate || !desc->NumDescriptors || desc->NodeMask > 1)
        return E_INVALIDARG;
    const bool shaderVisible = (desc->Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    if (shaderVisible && desc->Type != D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        desc->Type != D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER)
        return E_INVALIDARG;
    try {
        auto *heap = ::new (heapHandle.pDrvPrivate) DescriptorHeap{};
        heap->device=device;
        const auto status=initializeDescriptorHeapStorage(device->transport,desc->Type,desc->NumDescriptors,shaderVisible,*heap);
        if(FAILED(status)){heap->~DescriptorHeap();return status;}
        const auto address = reinterpret_cast<std::uintptr_t>(heap->cpu());
        try {
            std::lock_guard guard(device->descriptorMutex);
            device->descriptorHeaps.emplace(address, heap);
        } catch (...) {
            if (shaderVisible)
                device->transport.releaseMappedBuffer(heap->mapped);
            heap->~DescriptorHeap();
            throw;
        }
        return S_OK;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}

static HRESULT ensureSparseDescriptorBacking(GpuPvTransport &transport,DescriptorHeap &heap)
{
    if(!heap.compactSparse||heap.sparseBacking.object)return S_OK;
    MappedBuffer backing{};
    const auto bytes=std::uint64_t(heap.count)*24;
    auto status=transport.createMappedBuffer(bytes,backing);
    if(FAILED(status))return status;
    std::memset(backing.allocation.cpu,0,static_cast<SIZE_T>(bytes));
    status=transport.registerDescriptorHeap(heap.mapped.object,static_cast<UINT>(heap.type),heap.count,heap.stride,
        heap.metadataStride,heap.packedBorder,heap.pointReduction,heap.unclampedViews,heap.compactSparse,
        heap.deferredMetadata,backing.object);
    if(FAILED(status)){
        transport.releaseMappedBuffer(backing);
        return status;
    }
    heap.sparseBacking=backing;
    return S_OK;
}

static std::uint32_t sparseDescriptorFlags(const DescriptorHeap &heap,UINT slot)
{
    if(heap.metadataStride!=sizeof(DescriptorSparseViewMetadata))return 0;
    std::uint32_t flags=0;
    std::memcpy(&flags,heap.metadata(slot)+offsetof(DescriptorSparseViewMetadata,flags),sizeof(flags));
    return flags;
}

void APIENTRY destroyDescriptorHeap(D3D12DDI_HDEVICE handle, D3D12DDI_HDESCRIPTORHEAP heapHandle)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    auto *heap = static_cast<DescriptorHeap *>(heapHandle.pDrvPrivate);
    if (device && heap && heap->device == device) {
        {
            std::lock_guard guard(device->descriptorMutex);
            device->descriptorHeaps.erase(reinterpret_cast<std::uintptr_t>(heap->cpu()));
        }
        if (heap->mapped.object)
            device->error(device->transport.releaseMappedBuffer(heap->mapped));
        if(heap->sparseBacking.object)
            device->error(device->transport.releaseMappedBuffer(heap->sparseBacking));
        heap->~DescriptorHeap();
    }
}

D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY cpuDescriptorStart(D3D12DDI_HDEVICE handle,
                                                           D3D12DDI_HDESCRIPTORHEAP heapHandle)
{
    auto *heap = static_cast<DescriptorHeap *>(heapHandle.pDrvPrivate);
    return {heap && heap->device == handle.pDrvPrivate ? reinterpret_cast<SIZE_T>(heap->cpu()) : 0};
}

D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY gpuDescriptorStart(D3D12DDI_HDEVICE handle,
                                                           D3D12DDI_HDESCRIPTORHEAP heapHandle)
{
    auto *heap = static_cast<DescriptorHeap *>(heapHandle.pDrvPrivate);
    return {heap && heap->device == handle.pDrvPrivate ? heap->mapped.gpuAddress : 0};
}

void clearResourceDescriptorRange(DescriptorHeap &heap, UINT first, UINT count)
{
    if(!count)return;
    std::memset(heap.cpu()+SIZE_T(first)*heap.stride,0,SIZE_T(count)*heap.stride);
    if(auto *metadata=heap.metadata(first))std::memset(metadata,0,SIZE_T(count)*heap.metadataStride);
    if(auto *alias=heap.unclampedView(first))std::memset(alias,0,SIZE_T(count)*24);
    if(auto *companion=heap.sparseCompanion(first))std::memset(companion,0,SIZE_T(count)*24);
}

void APIENTRY createCBV(D3D12DDI_HDEVICE handle, const D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *desc,
                       D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device)
        return;
    std::shared_lock registryLock(device->descriptorMutex);
    DescriptorHeap *heap=nullptr;UINT slot=0;
    auto *record = lookup(*device, destination, D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,&heap,&slot);
    if (!record) {
        device->error(E_INVALIDARG);
        return;
    }
    std::unique_lock heapLock(heap->access);
    // Read the source before writing any of the three 64-bit words.
    UINT64 address = 0, size = 0;
    if (desc) {
        address = desc->BufferLocation;
        size = desc->SizeInBytes;
    }
    if(heap->typedViews&&heap->typedViews[slot].resource){
        heap->typedViews[slot]={};
        heap->pendingTypedSlots.erase(slot);
    }
    clearResourceDescriptorRange(*heap,slot,1);
    const UINT64 zero = 0;
    std::memcpy(record, &address, sizeof(address));
    std::memcpy(record + 8, &zero, sizeof(zero));
    std::memcpy(record + 16, &size, sizeof(size));
}

HRESULT createNativeSamplerRecord(GpuPvTransport &transport, const D3D12_SAMPLER_DESC &description, UINT flags,
    bool companion, bool packed, NativeSamplerRecord &value)
{
    value={};
    value.description=description;value.flags=flags;
    const auto status=transport.createSampler(description,flags,value.words,companion?value.companion:nullptr,
        companion?&value.borderFlags:nullptr,packed?value.packedCompanion:nullptr);
    value.valid=SUCCEEDED(status);
    return status;
}

void writeNativeSamplerRecord(DescriptorHeap &heap, UINT slot, const NativeSamplerRecord &value)
{
    auto *record=heap.cpu()+SIZE_T(slot)*heap.stride;
    const auto &projected=value.description;
    const auto flags=value.flags,borderFlags=value.borderFlags;
    std::memcpy(record, value.words, sizeof(value.words));
    if(auto *metadata=heap.metadata(slot)){
        const auto filter=static_cast<UINT>(projected.Filter);
        const bool point=value.valid&&!(flags&SamplerNonNormalized)&&!(filter&~0x1d4u)&&!pointMipReductionFilter(filter)&&(filter&0x180u)!=0x80u&&
            projected.MinLOD<=0&&projected.MaxLOD>=D3D12_REQ_MIP_LEVELS&&projected.MipLODBias==0;
        DescriptorSamplerMetadata sampler{(point?SamplerMetadataPointMip:0u)|borderFlags,0};
        if(value.valid&&(filter&0x180u)==D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT)
            sampler.flags|=static_cast<UINT>(projected.ComparisonFunc)<<SamplerMetadataComparisonShift;
        if(heap.borderMetadata()){
            auto *old=reinterpret_cast<DescriptorBorderMetadata *>(metadata);
            const LONG delta=LONG(arbitraryBorder(sampler.flags,heap.packedBorderGate))-LONG(arbitraryBorder(old->sampler.flags,heap.packedBorderGate));
            const LONG opaqueDelta=LONG(opaqueBlackBorder(sampler.flags))-LONG(opaqueBlackBorder(old->sampler.flags));
            const LONG reductionDelta=LONG((sampler.flags&SamplerMetadataPointMipReduction)!=0)-
                LONG((old->sampler.flags&SamplerMetadataPointMipReduction)!=0);
            DescriptorBorderMetadata border{sampler,{}};
            std::memcpy(border.color,projected.BorderColor,sizeof(border.color));
            if(heap.metadataStride==sizeof(DescriptorFeedbackSamplerMetadata)){
                const DescriptorFeedbackSamplerMetadata feedback=value.valid?DescriptorFeedbackSamplerMetadata{border,
                    samplerFeedbackFilterAddress(filter,projected.AddressU,projected.AddressV,projected.MaxAnisotropy,
                        (flags&SamplerNonNormalized)!=0),
                    projected.MipLODBias,projected.MinLOD,projected.MaxLOD}:DescriptorFeedbackSamplerMetadata{};
                std::memcpy(metadata,&feedback,sizeof(feedback));
            }else std::memcpy(metadata,&border,sizeof(border));
            std::memcpy(heap.samplerCompanions()+SIZE_T(slot)*24,value.companion,sizeof(value.companion));
            if(heap.packedBorder)std::memcpy(heap.samplerCompanions(true)+SIZE_T(slot)*24,value.packedCompanion,sizeof(value.packedCompanion));
            if(delta)InterlockedAdd(heap.customBorderCount(),delta);
            if(opaqueDelta&&heap.packedBorderGate)InterlockedAdd(heap.opaqueBlackCount(),opaqueDelta);
            if(reductionDelta&&heap.pointReduction)InterlockedAdd(heap.pointReductionCount(),reductionDelta);
        }else std::memcpy(metadata,&sampler,sizeof(sampler));
    }
}

static void createSamplerImpl(D3D12DDI_HDEVICE handle,const D3D12DDI_SAMPLER_DESC *desc,UINT flags,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device)
        return;
    std::shared_lock registryLock(device->descriptorMutex);
    DescriptorHeap *heap=nullptr;UINT slot=0;
    auto *record = lookup(*device, destination, D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,&heap,&slot);
    if (!record || !desc) {
        device->error(E_INVALIDARG);
        return;
    }
    D3D12_SAMPLER_DESC projected{};
    const auto &source = *desc;
    projected.Filter = static_cast<D3D12_FILTER>(source.Filter);
    projected.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(source.AddressU);
    projected.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(source.AddressV);
    projected.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(source.AddressW);
    projected.MipLODBias = source.MipLODBias;
    projected.MaxAnisotropy = source.MaxAnisotropy;
    projected.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(source.ComparisonFunc);
    std::memcpy(projected.BorderColor, source.BorderColor, sizeof(projected.BorderColor));
    projected.MinLOD = source.MinLOD;
    projected.MaxLOD = source.MaxLOD;
    NativeSamplerRecord value{};
    const auto status=createNativeSamplerRecord(device->transport,projected,flags,heap->borderMetadata(),heap->packedBorder,value);
    if(SUCCEEDED(status)){
        std::unique_lock heapLock(heap->access);
        writeNativeSamplerRecord(*heap,slot,value);
    }
    else device->error(status);
}

void APIENTRY createSampler(D3D12DDI_HDEVICE handle,const D3D12DDIARG_CREATE_SAMPLER *desc,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    createSamplerImpl(handle,desc?desc->pSamplerDesc:nullptr,0,destination);
}

void APIENTRY createSampler96(D3D12DDI_HDEVICE handle,const D3D12DDIARG_CREATE_SAMPLER_0096 *desc,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    auto *device=static_cast<Device *>(handle.pDrvPrivate);
    if(!device)return;
    if(!desc||!desc->pSamplerDesc){device->error(E_INVALIDARG);return;}
    static_assert(SamplerUintBorder==D3D12DDI_SAMPLER_FLAG_UINT_BORDER_COLOR);
    static_assert(SamplerNonNormalized==D3D12DDI_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES);
    static_assert(offsetof(D3D12DDI_SAMPLER_DESC_0096,Flags)==sizeof(D3D12DDI_SAMPLER_DESC));
    static_assert(offsetof(D3D12DDI_SAMPLER_DESC_0096,FloatBorderColor)==offsetof(D3D12DDI_SAMPLER_DESC,BorderColor));
    D3D12DDI_SAMPLER_DESC projected{};
    std::memcpy(&projected,desc->pSamplerDesc,sizeof(projected));
    createSamplerImpl(handle,&projected,static_cast<UINT>(desc->pSamplerDesc->Flags),destination);
}

HRESULT writeNativeViewRecord(GpuPvTransport &transport, DescriptorHeap &heap, UINT slot,
    const ViewDescription &view, const NativeViewRecord &native, const TextureDescription *source)
{
    if(native.residency[0]){
        const auto status=ensureSparseDescriptorBacking(transport,heap);
        if(FAILED(status))return status;
    }
    auto *record=heap.cpu()+SIZE_T(slot)*heap.stride;
    const auto &words=native.view;
    const bool attachment=view.kind==ViewKind::RenderTarget||view.kind==ViewKind::DepthStencil;
    if (attachment) {
        std::memcpy(record, words, attachmentDescriptorBytes);
    } else {
        std::memcpy(record, words, sizeof(words));
    }
    if(auto *alias=heap.unclampedView(slot)){
        std::uint64_t neutral[3]{};
        if(view.kind==ViewKind::ShaderResource&&view.resource&&view.dimension>=2&&view.dimension<=5){
            neutral[0]=words[0];neutral[1]=words[1];
        }
        std::memcpy(alias,neutral,sizeof(neutral));
    }
    if(auto *metadata=heap.metadata(slot)){
        if(heap.metadataStride==sizeof(DescriptorSparseViewMetadata)){
            const DescriptorSparseViewMetadata sparse{{},native.firstByte,static_cast<UINT>(native.elementStride),
                view.firstMip,view.firstSlice,native.residency[0]?SparseViewResidentMap:0u};
            std::memcpy(metadata,&sparse,sizeof(sparse));
            if(auto *companion=heap.sparseCompanion(slot))std::memcpy(companion,native.residency,sizeof(native.residency));
        }
        DescriptorMipMetadata mip{};
        if(view.kind==ViewKind::ShaderResource&&view.resource&&source&&view.dimension>=2&&view.dimension<=5){
            const auto levels=source->mipLevels;
            if(view.firstMip<levels){
                mip.minLOD=viewMinimumLOD(view);
                mip.mipCount=std::min<std::uint32_t>(view.mipCount,levels-view.firstMip);
            }
        }
        if(view.kind==ViewKind::UnorderedAccess&&view.resource&&transport.writableMultisampleSupported()){
            MultisampleViewLayout layout{};
            if(source&&extendedViewMetadataStride(heap.metadataStride)&&
                multisampleViewLayout(*source,layout)&&view.firstSlice<source->depthOrArraySize){
                const DescriptorMultisampleMetadata multisample{static_cast<std::uint32_t>(source->width),layout.packed(),
                    source->height,std::min<std::uint32_t>(view.sliceCount,source->depthOrArraySize-view.firstSlice)};
                std::memcpy(metadata,&multisample,sizeof(multisample));
                return S_OK;
            }
        }
        if(extendedViewMetadataStride(heap.metadataStride)){
            DescriptorViewMetadata extended{mip,view.components,view.format};
            if(mip.mipCount){
                extended.components=(view.components&0xffffu)|borderRange(view.format)|(source->sampleCount<<DescriptorViewSampleShift);
                if(view.format==DXGI_FORMAT_R8G8_B8G8_UNORM||view.format==DXGI_FORMAT_G8R8_G8B8_UNORM){
                    for(UINT i=0;i<4;++i){
                        if(D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(i,view.components)!=D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3)continue;
                        const auto shift=i*D3D12_SHADER_COMPONENT_MAPPING_SHIFT;
                        extended.components=(extended.components&~(D3D12_SHADER_COMPONENT_MAPPING_MASK<<shift))|
                            (D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1<<shift);
                    }
                }
            }
            bufferTripleMetadata(view,words,extended);
            if(samplerFeedbackFormat(view.format)&&view.kind==ViewKind::UnorderedAccess){
                extended={};
                FeedbackMapLayout layout{};
                if(source&&view.counter&&feedbackMapLayout(*source,layout)){
                    extended.mip.mipCount=layout.mipLevels;
                    extended.components=layout.regionWidth|(layout.regionHeight<<16);
                    extended.format=layout.format;
                }
            }
            std::memcpy(metadata,&extended,sizeof(extended));
        }else std::memcpy(metadata,&mip,sizeof(mip));
    }
    return S_OK;
}

HRESULT createViewCached(GpuPvTransport &transport,ViewRecords &records,const ViewDescription &view,NativeViewRecord &record)
{
    ViewKey key{};
    std::memcpy(key.data(), &view, sizeof(view));
    const auto found = records.find(key);
    if(found!=records.end()){
        record=found->second;
        return S_OK;
    }
    const auto status=transport.createView(view,record);
    if(SUCCEEDED(status)){
        try{records.emplace(key,record);}
        catch(const std::bad_alloc &){}
    }
    return status;
}

namespace {

bool resourceIdentity(Device &device, D3D12DDI_HRESOURCE handle, std::uint64_t &id)
{
    const auto *resource = static_cast<const Resource *>(handle.pDrvPrivate);
    id = resource ? resource->identity : 0;
    return !resource || (resource->device == &device && id);
}

void writeView(Device &device, D3D12DDI_HRESOURCE resource, D3D12DDI_HRESOURCE counter,
               ViewDescription view, D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    const bool attachment = view.kind == ViewKind::RenderTarget || view.kind == ViewKind::DepthStencil;
    const auto type = view.kind == ViewKind::RenderTarget ? D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV
        : view.kind == ViewKind::DepthStencil ? D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV
        : D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    std::lock_guard guard(device.descriptorMutex);
    DescriptorHeap *heap=nullptr;UINT slot=0;
    auto *record = lookup(device, destination, type, 1,&heap,&slot);
    if (!record || !resourceIdentity(device, resource, view.resource) ||
        !resourceIdentity(device, counter, view.counter)) {
        device.error(E_INVALIDARG);
        return;
    }
    const bool acceleration=view.kind==ViewKind::ShaderResource&&
        view.dimension==D3D12DDI_RD_RAYTRACING_ACCELERATION_STRUCTURE_0042;
    if(acceleration&&(view.resource||view.counter||view.format!=DXGI_FORMAT_UNKNOWN||
        (view.firstElement&(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT-1)))){
        device.error(E_INVALIDARG);return;
    }
    if(view.resource&&extendedViewMetadataStride(heap->metadataStride)&&device.transport.structuredSrvTripleSupported()&&
        structuredSrvTriple(view))view.reserved=StructuredSrvTripleProjection;
    const bool pooled=!attachment&&view.resource&&!view.counter&&view.dimension==1&&
        (view.format||(view.flags&1)||view.structureStride==4||
         view.structureStride==8||view.structureStride==16||
         (view.kind==ViewKind::ShaderResource&&view.structureStride&&!(view.structureStride&3u)&&
            true));
    if(pooled){
        const auto *source=static_cast<const Resource *>(resource.pDrvPrivate);
        const bool sparse=source&&source->sparseTotalTiles&&heap->metadataStride==sizeof(DescriptorSparseViewMetadata);
        if(sparse){
            const auto status=ensureSparseDescriptorBacking(device.transport,*heap);
            if(FAILED(status)){device.error(status);return;}
        }
        try{
            if(!heap->typedViews)heap->typedViews=std::make_unique<ViewDescription[]>(heap->count);
            device.liveTypedViewResources.insert(view.resource);
            if(!std::memcmp(&heap->typedViews[slot],&view,sizeof(view)))return;
            if(heap->mapped.object)heap->pendingTypedSlots.insert(slot);
        }
        catch(const std::bad_alloc &){device.error(E_OUTOFMEMORY);return;}
        heap->typedViews[slot]=view;
        if(auto *metadata=heap->metadata(slot)){
            std::memset(metadata,0,heap->metadataStride);
            if(sparse)std::memcpy(metadata+offsetof(DescriptorSparseViewMetadata,flags),&SparseViewPendingMap,sizeof(SparseViewPendingMap));
        }
        std::memset(record,0,24);
        if(auto *alias=heap->unclampedView(slot))std::memset(alias,0,24);
        if(auto *companion=heap->sparseCompanion(slot))std::memset(companion,0,24);
        return;
    }else if(heap->typedViews){heap->typedViews[slot]={};heap->pendingTypedSlots.erase(slot);}
    NativeViewRecord native{};
    auto &words=native.view;
    if(acceleration)words[0]=view.firstElement;
    else if (view.resource) {
        const auto status = createViewCached(device.transport, device.viewRecords, view, native);
        if (FAILED(status)) {
            device.error(status);
            return;
        }
    }
    const auto *source=static_cast<const Resource *>(resource.pDrvPrivate);
    const auto status=writeNativeViewRecord(device.transport,*heap,slot,view,native,source?&source->description:nullptr);
    if(FAILED(status))device.error(status);
}

ViewDescription baseView(ViewKind kind, D3D12DDI_RESOURCE_DIMENSION dimension, DXGI_FORMAT format)
{
    ViewDescription view{};
    view.kind = kind;
    view.dimension = static_cast<UINT>(dimension);
    view.format = static_cast<UINT>(format);
    view.components = D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.mipCount = 1;
    view.sliceCount = 1;
    return view;
}

template<class T> void arrayMip(ViewDescription &view, const T &source)
{
    view.firstMip = source.MipSlice;
    view.firstSlice = source.FirstArraySlice;
    view.sliceCount = source.ArraySize;
}

template<class T> void arraySRV(ViewDescription &view, const T &source)
{
    view.firstMip = source.MostDetailedMip;
    view.mipCount = source.MipLevels;
    view.firstSlice = source.FirstArraySlice;
    view.sliceCount = source.ArraySize;
    view.minLOD = source.ResourceMinLODClamp;
}

} // namespace

bool readResourceDescriptor(Device &device, D3D12DDI_CPU_DESCRIPTOR_HANDLE handle,
                            std::uint64_t (&out)[3])
{
    std::lock_guard guard(device.descriptorMutex);
    DescriptorHeap *heap=nullptr;UINT slot=0;
    const auto *record = lookup(device, handle, D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,&heap,&slot);
    if (!record) return false;
    // ClearUAV requires the genuine standalone native view identity, not
    // a lightweight slot owned by another descriptor heap.
    if(heap->typedViews&&heap->typedViews[slot].resource){
        NativeViewRecord native{};
        if(FAILED(createViewCached(device.transport,device.viewRecords,heap->typedViews[slot],native)))return false;
        std::memcpy(out,native.view,sizeof(out));return true;
    }
    std::memcpy(out, record, sizeof(out));
    return true;
}

void forgetResourceViewRecords(Device &device, ObjectId resource)
{
    if (!resource) return;
    std::lock_guard guard(device.descriptorMutex);
    device.liveTypedViewResources.erase(resource);
    for (auto it = device.viewRecords.begin(); it != device.viewRecords.end();) {
        ViewDescription view{};
        std::memcpy(&view, it->first.data(), sizeof(view));
        if (view.resource == resource || view.counter == resource)
            it = device.viewRecords.erase(it);
        else
            ++it;
    }
}

HRESULT publishPendingTypedViews(Device &device,const std::vector<ObjectId> &identities)
{
    if(identities.empty())return S_OK;
    std::shared_lock registryLock(device.descriptorMutex);
    std::vector<std::unique_lock<std::shared_mutex>> heapLocks;
    std::vector<std::byte> payload;
    struct PendingRange {
        DescriptorHeap *heap;
        std::set<UINT>::iterator first,last;
    };
    std::vector<PendingRange> ranges;
    auto flush=[&]()->HRESULT {
        if(payload.empty())return S_OK;
        const auto status=device.transport.publishTypedViewRanges(payload.data(),static_cast<UINT>(payload.size()));
        if(FAILED(status))return status;
        for(const auto &range:ranges)range.heap->pendingTypedSlots.erase(range.first,range.last);
        payload.clear();ranges.clear();return S_OK;
    };
    for(const auto &entry:device.descriptorHeaps){
        auto &heap=*entry.second;
        if(!heap.mapped.object||heap.type!=D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV||
           !std::binary_search(identities.begin(),identities.end(),heap.mapped.object))continue;
        std::unique_lock heapLock(heap.access);
        if(heap.pendingTypedSlots.empty())continue;
        heapLocks.push_back(std::move(heapLock));
        auto &pending=heap.pendingTypedSlots;
        for(auto it=pending.begin();it!=pending.end();){
            const auto slot=*it;
            if(device.liveTypedViewResources.count(heap.typedViews[slot].resource)){++it;continue;}
            heap.typedViews[slot]={};
            std::memset(heap.cpu()+SIZE_T(slot)*heap.stride,0,heap.stride);
            if(auto *metadata=heap.metadata(slot))std::memset(metadata,0,heap.metadataStride);
            if(auto *alias=heap.unclampedView(slot))std::memset(alias,0,24);
            if(auto *companion=heap.sparseCompanion(slot))std::memset(companion,0,24);
            it=pending.erase(it);
        }
        auto first=pending.begin();
        while(first!=pending.end()){
            constexpr std::size_t minimum=sizeof(TypedViewRangeWire)+sizeof(ViewDescription);
            if(payload.size()>ASB_GPU_RPC_DATA_CAP-minimum){
                const auto status=flush();if(FAILED(status))return status;
            }
            const auto available=ASB_GPU_RPC_DATA_CAP-payload.size()-sizeof(TypedViewRangeWire);
            const auto batchLimit=available/sizeof(ViewDescription);
            auto last=std::next(first);UINT count=1;
            while(last!=pending.end()&&count<batchLimit&&*last==*first+count){++count;++last;}
            const TypedViewRangeWire wire{heap.mapped.object,*first,count};
            const auto offset=payload.size();const auto bytes=std::size_t(count)*sizeof(ViewDescription);
            payload.resize(offset+sizeof(wire)+bytes);
            std::memcpy(payload.data()+offset,&wire,sizeof(wire));
            std::memcpy(payload.data()+offset+sizeof(wire),heap.typedViews.get()+*first,bytes);
            ranges.push_back({&heap,first,last});
            first=last;
        }
    }
    return flush();
}

bool readAttachment(Device &device, D3D12DDI_CPU_DESCRIPTOR_HANDLE handle,
                    D3D12DDI_DESCRIPTOR_HEAP_TYPE type, AttachmentDescriptor &out)
{
    std::shared_lock registryLock(device.descriptorMutex);
    DescriptorHeap *heap=nullptr;
    const auto *record = lookup(device, handle, type, 1,&heap);
    if (!record || (type != D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV))
        return false;
    std::shared_lock heapLock(heap->access);
    out = {};
    std::memcpy(&out.view, record, sizeof(out.view));
    std::memcpy(&out.resource, record + 8, sizeof(out.resource));
    std::memcpy(&out.flags, record + 16, sizeof(out.flags));
    return true;
}

void APIENTRY createSRV(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *desc,
                       D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device) return;
    if (!desc) { device->error(E_INVALIDARG); return; }
    auto view = baseView(ViewKind::ShaderResource, desc->ResourceDimension, desc->Format);
    view.components = desc->Shader4ComponentMapping;
    switch (desc->ResourceDimension) {
    case D3D12DDI_RD_RAYTRACING_ACCELERATION_STRUCTURE_0042:
        view.firstElement=desc->RaytracingAccelerationStructure.Location;
        break;
    case D3D12DDI_RD_BUFFER:
        view.firstElement = desc->Buffer.FirstElement;
        view.elementCount = desc->Buffer.NumElements;
        view.structureStride = desc->Buffer.StructureByteStride;
        view.flags = static_cast<UINT>(desc->Buffer.Flags);
        break;
    case D3D12DDI_RD_TEXTURE1D: arraySRV(view, desc->Tex1D); break;
    case D3D12DDI_RD_TEXTURE2D: arraySRV(view, desc->Tex2D); view.plane = desc->Tex2D.PlaneSlice; break;
    case D3D12DDI_RD_TEXTURE3D:
        view.firstMip = desc->Tex3D.MostDetailedMip;
        view.mipCount = desc->Tex3D.MipLevels;
        view.minLOD = desc->Tex3D.ResourceMinLODClamp;
        break;
    case D3D12DDI_RD_TEXTURECUBE:
        view.firstMip = desc->TexCube.MostDetailedMip;
        view.mipCount = desc->TexCube.MipLevels;
        view.firstSlice = desc->TexCube.First2DArrayFace;
        view.sliceCount = desc->TexCube.NumCubes;
        view.minLOD = desc->TexCube.ResourceMinLODClamp;
        break;
    default: device->error(E_NOTIMPL); return;
    }
    writeView(*device, desc->hDrvResource, {}, view, destination);
}

void APIENTRY createUAV(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *desc,
                       D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device) return;
    if (!desc) { device->error(E_INVALIDARG); return; }
    auto view = baseView(ViewKind::UnorderedAccess, desc->ResourceDimension, desc->Format);
    D3D12DDI_HRESOURCE counter{};
    switch (desc->ResourceDimension) {
    case D3D12DDI_RD_BUFFER:
        view.firstElement = desc->Buffer.FirstElement;
        view.elementCount = desc->Buffer.NumElements;
        view.structureStride = desc->Buffer.StructureByteStride;
        view.flags = static_cast<UINT>(desc->Buffer.Flags);
        view.counterOffset = desc->Buffer.CounterOffsetInBytes;
        counter = desc->Buffer.hDrvCounterResource;
        break;
    case D3D12DDI_RD_TEXTURE1D: arrayMip(view, desc->Tex1D); break;
    case D3D12DDI_RD_TEXTURE2D: arrayMip(view, desc->Tex2D); view.plane = desc->Tex2D.PlaneSlice; break;
    case D3D12DDI_RD_TEXTURE3D:
        view.firstMip = desc->Tex3D.MipSlice;
        view.firstSlice = desc->Tex3D.FirstW;
        view.sliceCount = desc->Tex3D.WSize;
        break;
    default: device->error(E_NOTIMPL); return;
    }
    writeView(*device, desc->hDrvResource, counter, view, destination);
}

void APIENTRY createSamplerFeedbackUAV(D3D12DDI_HDEVICE handle,D3D12DDI_HRESOURCE targeted,
    D3D12DDI_HRESOURCE feedback,D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    auto *device=static_cast<Device *>(handle.pDrvPrivate);
    if(!device)return;
    if(!device->transport.samplerFeedbackSupported()){device->error(DXGI_ERROR_UNSUPPORTED);return;}
    const auto *source=static_cast<const Resource *>(feedback.pDrvPrivate);
    const auto *paired=static_cast<const Resource *>(targeted.pDrvPrivate);
    auto view=baseView(ViewKind::UnorderedAccess,D3D12DDI_RD_TEXTURE2D,DXGI_FORMAT_UNKNOWN);
    if(source){
        FeedbackMapLayout layout{};
        if(source->device!=device||!feedbackMapLayout(source->description,layout)){
            device->error(E_INVALIDARG);return;
        }
        if(paired&&(paired->device!=device||paired->description.dimension!=3||
            paired->description.width!=layout.width||paired->description.height!=layout.height||
            paired->description.depthOrArraySize!=layout.slices||
            textureMipLevels(paired->description)!=layout.mipLevels||
            paired->description.sampleCount!=1||samplerFeedbackFormat(paired->description.format))){
            device->error(E_INVALIDARG);return;
        }
        view.format=layout.format;view.sliceCount=layout.slices;
    }
    writeView(*device,feedback,source?targeted:D3D12DDI_HRESOURCE{},view,destination);
}

void APIENTRY createRTV(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *desc,
                       D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device) return;
    if (!desc) { device->error(E_INVALIDARG); return; }
    auto view = baseView(ViewKind::RenderTarget, desc->ResourceDimension, desc->Format);
    switch (desc->ResourceDimension) {
    case D3D12DDI_RD_BUFFER:
        view.firstElement = desc->Buffer.FirstElement;
        view.elementCount = desc->Buffer.NumElements;
        break;
    case D3D12DDI_RD_TEXTURE1D: arrayMip(view, desc->Tex1D); break;
    case D3D12DDI_RD_TEXTURE2D: arrayMip(view, desc->Tex2D); view.plane = desc->Tex2D.PlaneSlice; break;
    case D3D12DDI_RD_TEXTURE3D:
        view.firstMip = desc->Tex3D.MipSlice;
        view.firstSlice = desc->Tex3D.FirstW;
        view.sliceCount = desc->Tex3D.WSize;
        break;
    case D3D12DDI_RD_TEXTURECUBE: arrayMip(view, desc->TexCube); break;
    default: device->error(E_NOTIMPL); return;
    }
    writeView(*device, desc->hDrvResource, {}, view, destination);
}

void APIENTRY createDSV(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *desc,
                       D3D12DDI_CPU_DESCRIPTOR_HANDLE destination)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device) return;
    if (!desc) { device->error(E_INVALIDARG); return; }
    auto view = baseView(ViewKind::DepthStencil, desc->ResourceDimension, desc->Format);
    view.flags = static_cast<UINT>(desc->Flags);
    switch (desc->ResourceDimension) {
    case D3D12DDI_RD_TEXTURE1D: arrayMip(view, desc->Tex1D); break;
    case D3D12DDI_RD_TEXTURE2D: arrayMip(view, desc->Tex2D); break;
    case D3D12DDI_RD_TEXTURECUBE: arrayMip(view, desc->TexCube); break;
    default: device->error(E_NOTIMPL); return;
    }
    writeView(*device, desc->hDrvResource, {}, view, destination);
}

namespace {
struct DescriptorCopy {
    std::unique_lock<std::shared_mutex> destinationLock;
    std::shared_lock<std::shared_mutex> sourceLock;
    HRESULT copyDescriptorRange(Device &,D3D12DDI_CPU_DESCRIPTOR_HANDLE,D3D12DDI_CPU_DESCRIPTOR_HANDLE,
                                D3D12DDI_DESCRIPTOR_HEAP_TYPE,UINT);
};

HRESULT DescriptorCopy::copyDescriptorRange(Device &device,D3D12DDI_CPU_DESCRIPTOR_HANDLE destination,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE source,D3D12DDI_DESCRIPTOR_HEAP_TYPE type,UINT count)
{
    DescriptorHeap *dstHeap=nullptr,*srcHeap=nullptr;UINT dstSlot=0,srcSlot=0;
    auto *dst=lookup(device,destination,type,count,&dstHeap,&dstSlot);
    const auto *src=lookup(device,source,type,count,&srcHeap,&srcSlot);
    if(!dst||!src)return E_INVALIDARG;
    if(dst==src)return S_OK;
    if(destinationLock.mutex()!=&dstHeap->access||sourceLock.mutex()!=&srcHeap->access){
        destinationLock=std::unique_lock(dstHeap->access,std::defer_lock);
        sourceLock=std::shared_lock(srcHeap->access,std::defer_lock);
        if(dstHeap==srcHeap){
            destinationLock.lock();
        }else if(reinterpret_cast<std::uintptr_t>(srcHeap->cpu())<reinterpret_cast<std::uintptr_t>(dstHeap->cpu())){
            sourceLock.lock();
            destinationLock.lock();
        }else{
            destinationLock.lock();
            sourceLock.lock();
        }
    }
    if(dstHeap->compactSparse&&!dstHeap->sparseBacking.object&&srcHeap->metadataStride==sizeof(DescriptorSparseViewMetadata)){
        for(UINT i=0;i<count;++i){
            if(!(sparseDescriptorFlags(*srcHeap,srcSlot+i)&(SparseViewResidentMap|SparseViewPendingMap)))continue;
            const auto status=ensureSparseDescriptorBacking(device.transport,*dstHeap);
            if(FAILED(status))return status;
            break;
        }
    }
    const bool typedCopy=srcHeap->typedViews&&std::any_of(srcHeap->typedViews.get()+srcSlot,
        srcHeap->typedViews.get()+srcSlot+count,[](const ViewDescription &view){return view.resource!=0;});
    if(typedCopy){
        try{
            if(!dstHeap->typedViews)dstHeap->typedViews=std::make_unique<ViewDescription[]>(dstHeap->count);
            const bool reverse=srcHeap==dstHeap&&dstSlot>srcSlot&&dstSlot-srcSlot<count;
            for(UINT n=0;n<count;++n){
                const auto i=reverse?count-1-n:n;
                const auto &view=srcHeap->typedViews[srcSlot+i];
                auto &destinationView=dstHeap->typedViews[dstSlot+i];
                auto *destinationRecord=dst+SIZE_T(i)*dstHeap->stride;
                if(view.resource){
                    if(!std::memcmp(&destinationView,&view,sizeof(view)))continue;
                    if(dstHeap->mapped.object)dstHeap->pendingTypedSlots.insert(dstSlot+i);
                    destinationView=view;
                    std::memset(destinationRecord,0,dstHeap->stride);
                    if(auto *metadata=dstHeap->metadata(dstSlot+i)){
                        const auto sparse=sparseDescriptorFlags(*srcHeap,srcSlot+i)&(SparseViewResidentMap|SparseViewPendingMap);
                        std::memset(metadata,0,dstHeap->metadataStride);
                        if(sparse&&dstHeap->metadataStride==sizeof(DescriptorSparseViewMetadata))
                            std::memcpy(metadata+offsetof(DescriptorSparseViewMetadata,flags),&SparseViewPendingMap,sizeof(SparseViewPendingMap));
                    }
                    if(auto *companion=dstHeap->sparseCompanion(dstSlot+i))std::memset(companion,0,24);
                }else{
                    if(destinationView.resource){
                        destinationView={};
                        dstHeap->pendingTypedSlots.erase(dstSlot+i);
                    }
                    std::memmove(destinationRecord,src+SIZE_T(i)*srcHeap->stride,srcHeap->stride);
                    if(auto *metadata=dstHeap->metadata(dstSlot+i)){
                        const auto *sourceMetadata=srcHeap->metadata(srcSlot+i);
                        if(sourceMetadata&&srcHeap->metadataStride==dstHeap->metadataStride)
                            std::memmove(metadata,sourceMetadata,dstHeap->metadataStride);
                        else std::memset(metadata,0,dstHeap->metadataStride);
                    }
                    if(auto *companion=dstHeap->sparseCompanion(dstSlot+i)){
                        if(auto *sourceCompanion=srcHeap->sparseCompanion(srcSlot+i))std::memmove(companion,sourceCompanion,24);
                        else std::memset(companion,0,24);
                    }
                }
            }
        }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
    }else{
        if(dstHeap->typedViews&&(count!=1||dstHeap->typedViews[dstSlot].resource)){
            std::fill_n(dstHeap->typedViews.get()+dstSlot,count,ViewDescription{});
            auto &pending=dstHeap->pendingTypedSlots;
            if(!pending.empty())pending.erase(pending.lower_bound(dstSlot),pending.lower_bound(dstSlot+count));
        }
        std::memmove(dst,src,SIZE_T(count)*dstHeap->stride);
    }
    if(auto *metadata=typedCopy?nullptr:dstHeap->metadata(dstSlot)){
        const auto stride=dstHeap->metadataStride;
        const auto *sourceMetadata=srcHeap->metadata(srcSlot);
        LONG delta=0,opaqueDelta=0,reductionDelta=0;
        if(dstHeap->borderMetadata()){
            for(UINT i=0;i<count;++i){
                const auto *old=reinterpret_cast<const DescriptorBorderMetadata *>(metadata+SIZE_T(i)*stride);
                const auto *next=sourceMetadata&&srcHeap->borderMetadata()
                    ?reinterpret_cast<const DescriptorBorderMetadata *>(sourceMetadata+SIZE_T(i)*stride):nullptr;
                const auto newFlags=next?next->sampler.flags:0u;
                delta+=LONG(arbitraryBorder(newFlags,dstHeap->packedBorderGate))-LONG(arbitraryBorder(old->sampler.flags,dstHeap->packedBorderGate));
                opaqueDelta+=LONG(opaqueBlackBorder(newFlags))-LONG(opaqueBlackBorder(old->sampler.flags));
                reductionDelta+=LONG((newFlags&SamplerMetadataPointMipReduction)!=0)-
                    LONG((old->sampler.flags&SamplerMetadataPointMipReduction)!=0);
            }
            for(const auto packed:{false,true})if(auto *base=dstHeap->samplerCompanions(packed)){
                auto *dest=base+SIZE_T(dstSlot)*24;
                if(auto *sourceCompanions=srcHeap->samplerCompanions(packed))
                    std::memmove(dest,sourceCompanions+SIZE_T(srcSlot)*24,SIZE_T(count)*24);
                else std::memmove(dest,dst,SIZE_T(count)*24);
            }
        }
        if(sourceMetadata&&srcHeap->metadataStride==stride)
            std::memmove(metadata,sourceMetadata,SIZE_T(count)*stride);
        else std::memset(metadata,0,SIZE_T(count)*stride);
        if(delta)InterlockedAdd(dstHeap->customBorderCount(),delta);
        if(opaqueDelta&&dstHeap->packedBorderGate)InterlockedAdd(dstHeap->opaqueBlackCount(),opaqueDelta);
        if(reductionDelta&&dstHeap->pointReduction)InterlockedAdd(dstHeap->pointReductionCount(),reductionDelta);
    }
    if(auto *companion=typedCopy?nullptr:dstHeap->sparseCompanion(dstSlot)){
        if(auto *sourceCompanion=srcHeap->sparseCompanion(srcSlot))std::memmove(companion,sourceCompanion,SIZE_T(count)*24);
        else std::memset(companion,0,SIZE_T(count)*24);
    }
    if(auto *dstAlias=dstHeap->unclampedView(dstSlot)){
        if(auto *srcAlias=srcHeap->unclampedView(srcSlot))
            std::memmove(dstAlias,srcAlias,SIZE_T(count)*24);
        else std::memset(dstAlias,0,SIZE_T(count)*24);
    }
    return S_OK;
}
}

void APIENTRY copyDescriptorsSimple(D3D12DDI_HDEVICE handle, UINT count,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE destination, D3D12DDI_CPU_DESCRIPTOR_HANDLE source,
    D3D12DDI_DESCRIPTOR_HEAP_TYPE type)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !count)
        return;
    std::shared_lock registryLock(device->descriptorMutex);
    const auto status=DescriptorCopy{}.copyDescriptorRange(*device,destination,source,type,count);
    if(FAILED(status))device->error(status);
}

void APIENTRY copyDescriptors(D3D12DDI_HDEVICE handle, UINT dstRanges,
    const D3D12DDI_CPU_DESCRIPTOR_HANDLE *destinations, const UINT *dstSizes,
    UINT srcRanges, const D3D12DDI_CPU_DESCRIPTOR_HANDLE *sources, const UINT *srcSizes,
    D3D12DDI_DESCRIPTOR_HEAP_TYPE type)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device)
        return;
    if ((dstRanges && !destinations) || (srcRanges && !sources)) {
        device->error(E_INVALIDARG);
        return;
    }
    const UINT stride = descriptorSize(handle, type);
    if (!stride) {
        device->error(E_INVALIDARG);
        return;
    }
    std::shared_lock registryLock(device->descriptorMutex);
    for (UINT i = 0; i < dstRanges; ++i) {
        const UINT count = dstSizes ? dstSizes[i] : 1;
        if (count && !lookup(*device, destinations[i], type, count)) {
            device->error(E_INVALIDARG);
            return;
        }
    }
    for (UINT i = 0; i < srcRanges; ++i) {
        const UINT count = srcSizes ? srcSizes[i] : 1;
        if (count && !lookup(*device, sources[i], type, count)) {
            device->error(E_INVALIDARG);
            return;
        }
    }
    UINT di = 0, si = 0, doff = 0, soff = 0;
    DescriptorCopy copy;
    while (di < dstRanges && si < srcRanges) {
        const UINT dn = dstSizes ? dstSizes[di] : 1, sn = srcSizes ? srcSizes[si] : 1;
        if (doff == dn) { ++di; doff = 0; continue; }
        if (soff == sn) { ++si; soff = 0; continue; }
        const UINT count = std::min(dn - doff, sn - soff);
        const D3D12DDI_CPU_DESCRIPTOR_HANDLE dst{destinations[di].ptr+SIZE_T(doff)*stride};
        const D3D12DDI_CPU_DESCRIPTOR_HANDLE src{sources[si].ptr+SIZE_T(soff)*stride};
        const auto status=copy.copyDescriptorRange(*device,dst,src,type,count);
        if(FAILED(status)){copy={};device->error(status);return;}
        doff += count;
        soff += count;
    }
}

static_assert(std::is_same_v<decltype(&descriptorSize), PFND3D12DDI_GET_DESCRIPTOR_SIZE_IN_BYTES>);
static_assert(std::is_same_v<decltype(&descriptorHeapSize), PFND3D12DDI_CALC_PRIVATE_DESCRIPTOR_HEAP_SIZE_0001>);
static_assert(std::is_same_v<decltype(&createDescriptorHeap), PFND3D12DDI_CREATE_DESCRIPTOR_HEAP_0001>);
static_assert(std::is_same_v<decltype(&destroyDescriptorHeap), PFND3D12DDI_DESTROY_DESCRIPTOR_HEAP>);
static_assert(std::is_same_v<decltype(&cpuDescriptorStart), PFND3D12DDI_GET_CPU_DESCRIPTOR_HANDLE_FOR_HEAP_START>);
static_assert(std::is_same_v<decltype(&gpuDescriptorStart), PFND3D12DDI_GET_GPU_DESCRIPTOR_HANDLE_FOR_HEAP_START>);
static_assert(std::is_same_v<decltype(&createCBV), PFND3D12DDI_CREATE_CONSTANT_BUFFER_VIEW>);
static_assert(std::is_same_v<decltype(&createSampler), PFND3D12DDI_CREATE_SAMPLER>);
static_assert(std::is_same_v<decltype(&createSRV), PFND3D12DDI_CREATE_SHADER_RESOURCE_VIEW_0002>);
static_assert(std::is_same_v<decltype(&createUAV), PFND3D12DDI_CREATE_UNORDERED_ACCESS_VIEW_0002>);
static_assert(std::is_same_v<decltype(&createRTV), PFND3D12DDI_CREATE_RENDER_TARGET_VIEW_0002>);
static_assert(std::is_same_v<decltype(&createDSV), PFND3D12DDI_CREATE_DEPTH_STENCIL_VIEW>);
static_assert(std::is_same_v<decltype(&copyDescriptorsSimple), PFND3D12DDI_COPY_DESCRIPTORS_SIMPLE_0003>);
static_assert(std::is_same_v<decltype(&copyDescriptors), PFND3D12DDI_COPY_DESCRIPTORS_0003>);

} // namespace asb::ddi
