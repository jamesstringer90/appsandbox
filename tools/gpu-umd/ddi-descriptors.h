#pragma once

#include "ddi-recording.h"
#include <set>

namespace asb::ddi {

struct DescriptorHeap {
    Device *device;
    D3D12DDI_DESCRIPTOR_HEAP_TYPE type;
    UINT count, stride;
    std::unique_ptr<std::byte[]> storage;
    MappedBuffer mapped;
    UINT metadataStride=0;
    bool packedBorder=false,packedBorderGate=false,pointReduction=false,unclampedViews=false;
    bool compactSparse=false,deferredMetadata=false;
    MappedBuffer sparseBacking{};
    // CPU descriptor creation remains local until actual shader-visible
    // publication, preserving typed/raw/structured view descriptions through copies.
    std::unique_ptr<ViewDescription[]> typedViews{};
    std::set<UINT> pendingTypedSlots;
    std::shared_mutex access;
    std::byte *cpu() const noexcept
    {
        return storage ? storage.get() : static_cast<std::byte *>(mapped.allocation.cpu);
    }
    std::byte *metadata() const noexcept
    {
        return metadataStride?cpu()+SIZE_T(count)*stride:nullptr;
    }
    std::byte *metadata(UINT slot) const noexcept
    {
        auto *base=metadata();
        return base?base+SIZE_T(slot)*metadataStride:nullptr;
    }
    bool borderMetadata() const noexcept
    {
        return type==D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER&&samplerBorderMetadataStride(metadataStride);
    }
    std::byte *unclampedView(UINT slot) const noexcept
    {
        return unclampedViews?cpu()+unclampedViewOffset(count,metadataStride,mapped.object&&!deferredMetadata)+SIZE_T(slot)*24:nullptr;
    }
    std::byte *sparseCompanion(UINT slot) const noexcept
    {
        if(compactSparse)return sparseBacking.allocation.cpu?
            static_cast<std::byte *>(sparseBacking.allocation.cpu)+SIZE_T(slot)*24:nullptr;
        return type==D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV&&metadataStride==sizeof(DescriptorSparseViewMetadata)?
            cpu()+sparseViewCompanionOffset(count,metadataStride,mapped.object&&!deferredMetadata,unclampedViews)+SIZE_T(slot)*24:nullptr;
    }
    LONG *customBorderCount() const noexcept
    {
        return borderMetadata()?reinterpret_cast<LONG *>(metadata(count)):nullptr;
    }
    LONG *opaqueBlackCount() const noexcept
    {
        return packedBorder?customBorderCount()+1:nullptr;
    }
    LONG *pointReductionCount() const noexcept
    {
        return pointReduction?customBorderCount()+2:nullptr;
    }
    std::byte *samplerCompanions(bool packed=false) const noexcept
    {
        return borderMetadata()&&(!packed||packedBorder)?metadata(count)+samplerMetadataHeaderSize(pointReduction)+
            (mapped.object?SIZE_T(count)*24:0)+(packed?SIZE_T(count)*24:0):nullptr;
    }
};

HRESULT initializeDescriptorHeapStorage(GpuPvTransport &, D3D12DDI_DESCRIPTOR_HEAP_TYPE, UINT count, bool shaderVisible, DescriptorHeap &);
void clearResourceDescriptorRange(DescriptorHeap &, UINT first, UINT count);
HRESULT writeNativeViewRecord(GpuPvTransport &, DescriptorHeap &, UINT slot, const ViewDescription &, const NativeViewRecord &, const TextureDescription *);
struct NativeSamplerRecord {
    D3D12_SAMPLER_DESC description{};
    std::uint64_t words[3]{}, companion[3]{}, packedCompanion[3]{};
    UINT flags=0, borderFlags=0;
    bool valid=false;
};
HRESULT createNativeSamplerRecord(GpuPvTransport &, const D3D12_SAMPLER_DESC &, UINT flags,
    bool companion, bool packed, NativeSamplerRecord &);
void writeNativeSamplerRecord(DescriptorHeap &, UINT slot, const NativeSamplerRecord &);

UINT APIENTRY descriptorSize(D3D12DDI_HDEVICE, D3D12DDI_DESCRIPTOR_HEAP_TYPE);
SIZE_T APIENTRY descriptorHeapSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *);
HRESULT APIENTRY createDescriptorHeap(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *,
                                      D3D12DDI_HDESCRIPTORHEAP);
void APIENTRY destroyDescriptorHeap(D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP);
D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY cpuDescriptorStart(D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP);
D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY gpuDescriptorStart(D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP);
void APIENTRY createCBV(D3D12DDI_HDEVICE, const D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *, D3D12DDI_CPU_DESCRIPTOR_HANDLE);
void APIENTRY createSampler(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SAMPLER *, D3D12DDI_CPU_DESCRIPTOR_HANDLE);
void APIENTRY createSampler96(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SAMPLER_0096 *, D3D12DDI_CPU_DESCRIPTOR_HANDLE);
void APIENTRY createSRV(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *, D3D12DDI_CPU_DESCRIPTOR_HANDLE);
void APIENTRY createSamplerFeedbackUAV(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE, D3D12DDI_HRESOURCE, D3D12DDI_CPU_DESCRIPTOR_HANDLE);
void APIENTRY createUAV(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *, D3D12DDI_CPU_DESCRIPTOR_HANDLE);
void APIENTRY createRTV(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *, D3D12DDI_CPU_DESCRIPTOR_HANDLE);
void APIENTRY createDSV(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *, D3D12DDI_CPU_DESCRIPTOR_HANDLE);
bool readResourceDescriptor(Device &, D3D12DDI_CPU_DESCRIPTOR_HANDLE, std::uint64_t (&)[3]);
HRESULT createViewCached(GpuPvTransport &, ViewRecords &, const ViewDescription &, NativeViewRecord &);
void forgetResourceViewRecords(Device &, ObjectId);
HRESULT publishPendingTypedViews(Device &,const std::vector<ObjectId> &);
bool readAttachment(Device &device, D3D12DDI_CPU_DESCRIPTOR_HANDLE handle,
                    D3D12DDI_DESCRIPTOR_HEAP_TYPE type, AttachmentDescriptor &out);
void APIENTRY copyDescriptorsSimple(D3D12DDI_HDEVICE, UINT, D3D12DDI_CPU_DESCRIPTOR_HANDLE,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE, D3D12DDI_DESCRIPTOR_HEAP_TYPE);
void APIENTRY copyDescriptors(D3D12DDI_HDEVICE, UINT, const D3D12DDI_CPU_DESCRIPTOR_HANDLE *, const UINT *,
    UINT, const D3D12DDI_CPU_DESCRIPTOR_HANDLE *, const UINT *, D3D12DDI_DESCRIPTOR_HEAP_TYPE);

} // namespace asb::ddi
