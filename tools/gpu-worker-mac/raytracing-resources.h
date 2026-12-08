#pragma once

#include "metal-core.h"
#include "../transport/device-protocol.h"
#include <functional>

namespace asb {

bool raytracingPrebuildInfo(const MetalDevice &,const void *,std::size_t,RaytracingPrebuildWire &);
void raytracingSerializationIdentifier(const MetalDevice &,std::uint8_t (&identifier)[32]);

struct BufferResource;
class BufferAddressIndex;
struct RaytracingBuildCommand;
struct RaytracingPostbuildWire;
struct RaytracingEmitCommand;
struct RaytracingCopyCommand;

struct SerializedAccelerationHeader {
    std::uint8_t identifier[32];
    std::uint64_t serializedBytes,deserializedBytes,pointerCount;
};
static_assert(sizeof(SerializedAccelerationHeader)==56);
struct NativeSerializedAcceleration {
    id<MTLBuffer> data=nil,scratch=nil;
    id<MTLAccelerationStructure> temporary=nil;
    NativeMemoryLease memory,scratchMemory,temporaryMemory;
    std::uint64_t identities=0,payloadOffset=0;
    ~NativeSerializedAcceleration();
};

struct NativeAccelerationVisualization {
    struct Range {std::uint64_t offset,bytes;};
    std::uint32_t type=0,count=0,flags=0;
    std::uint64_t bytes=0,decodedBytes=0,serializedBytes=0,serializedPayload=0;
    std::vector<RaytracingGeometryWire> geometry,decodedGeometry;
    std::vector<Range> ranges;
    id<MTLBuffer> data=nil;
    std::uint64_t dataOffset=0;
    std::uint64_t dataAddress() const noexcept {return data?data.gpuAddress+dataOffset:0;}
    NativeMemoryLease memory;
    ~NativeAccelerationVisualization();
};
using AccelerationVisualization=std::shared_ptr<const NativeAccelerationVisualization>;
using AccelerationVisualizations=std::vector<AccelerationVisualization>;

struct NativeAccelerationStructure {
    id<MTLAccelerationStructure> native=nil;
    std::uint64_t address=0,capacity=0,alignment=0;
    ~NativeAccelerationStructure();
    AccelerationVisualization visualization() const;
    void setVisualization(AccelerationVisualization) const;
private:
    mutable std::mutex visualizationMutex_;
    mutable AccelerationVisualization visualization_;

};

class NativeAccelerationStructureTable {
public:
    bool hasStructures();
    void useStructures(const std::function<void(id<MTLResource>)> &);
    std::shared_ptr<const NativeAccelerationStructure> resolve(const BufferResource &,
        std::uint64_t address,std::uint64_t requiredBytes);
private:
    std::mutex mutex_;
    std::map<std::uint64_t,std::shared_ptr<const NativeAccelerationStructure>> structures_;
};

struct RayRecordLayout {
    ShaderIdentifierWire identifier{};
    std::uint32_t publicBytes,firstMapping,mappingCount,reserved;
};
struct RayRecordMetadataMapping {
    std::uint32_t source,target,descriptorCount,metadataStride;
    std::uint64_t descriptorBase,metadataBase,metadataSize;
    std::uint32_t deferredIndex,reserved;
};
static_assert(sizeof(RayRecordLayout)==48&&sizeof(RayRecordMetadataMapping)==48);

class NativeRaytracingKernels {
public:
    explicit NativeRaytracingKernels(const MetalDevice &device):device_(device){}
    ~NativeRaytracingKernels();
    using ResourceUse=std::function<void(id<MTLResource>)>;
    using ResumeEncoder=std::function<id<MTL4ComputeCommandEncoder>()>;
    bool build(const RaytracingBuildCommand &,const RaytracingGeometryWire *,const RaytracingPostbuildWire *,
        BufferAddressIndex &,id<MTL4ComputeCommandEncoder>,id<MTL4ArgumentTable>,NativeTransientStorage &,const ResourceUse &,AccelerationVisualizations &,
        NativeSerializedAcceleration *serialized=nullptr,const ResumeEncoder &resume={});
    bool serializedHeader(const void *,std::size_t,SerializedAccelerationHeader &) const;
    bool deserialize(const RaytracingCopyCommand &,const SerializedAccelerationHeader &,NativeSerializedAcceleration &,
        BufferAddressIndex &,id<MTL4ComputeCommandEncoder>,id<MTL4ArgumentTable>,NativeTransientStorage &,const ResourceUse &,AccelerationVisualizations &,const ResumeEncoder &);
    bool emit(const RaytracingEmitCommand &,const std::uint64_t *,BufferAddressIndex &,
        id<MTL4ComputeCommandEncoder>,id<MTL4ArgumentTable>,NativeTransientStorage &,const ResourceUse &);
    bool copy(const RaytracingCopyCommand &,BufferAddressIndex &,
        id<MTL4ComputeCommandEncoder>,id<MTL4ArgumentTable>,NativeTransientStorage &,const ResourceUse &,AccelerationVisualizations &);
    bool patchDispatch(std::uint64_t source,std::uint32_t stride,std::uint64_t destination,std::uint32_t count,
        id<MTL4ComputeCommandEncoder>,id<MTL4ArgumentTable>,NativeTransientStorage &,const ResourceUse &);
    bool projectShaderTable(std::uint64_t source,std::uint64_t bytes,std::uint64_t stride,
        std::uint64_t &destination,std::uint64_t &destinationBytes,std::uint64_t &destinationStride,
        std::uint32_t expandedBytes,std::uint32_t deferredCount,const std::vector<RayRecordLayout> &,
        const std::vector<RayRecordMetadataMapping> &,BufferAddressIndex &,
        id<MTL4ComputeCommandEncoder>,id<MTL4ArgumentTable>,NativeTransientStorage &,const ResourceUse &);
private:
    enum Kernel : unsigned { Initialise,InstanceContributions,InstanceDescriptors,WriteSizes,CopyHeader,CopyContributions,PatchDispatch,CaptureTrianglePositions,CopyVisualizationBytes,SerializeHeader,ProjectShaderTable,KernelCount };
    id<MTLComputePipelineState> pipeline(Kernel);
    bool copyVisualizationBytes(std::uint64_t source,std::uint64_t destination,std::uint64_t bytes,
        id<MTL4ComputeCommandEncoder>,id<MTL4ArgumentTable>,NativeTransientStorage &,const ResourceUse &);
    bool dispatch(Kernel,const void *,std::size_t,std::uint32_t,id<MTL4ComputeCommandEncoder>,
        id<MTL4ArgumentTable>,NativeTransientStorage &,const ResourceUse &);
    const MetalDevice &device_;
    id<MTLLibrary> library_=nil;
    std::array<id<MTLComputePipelineState>,KernelCount> pipelines_{};
};

}
