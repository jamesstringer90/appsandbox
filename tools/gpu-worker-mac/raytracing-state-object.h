#pragma once

#include "compute-pipeline.h"
#include "../transport/worker-graph.h"

namespace asb {

struct NativeRayFunction;
struct NativeWorkGraphProgram : WorkerGraphProgram<NativeRootSignature> {
    std::shared_ptr<NativeWorkGraphMetadata> native;
    std::shared_ptr<NativeRootSignature> recordRoot;
    bool recordRootAddsLock=false;
};
struct NativeStateObject : WorkerStateObject<NativeRootSignature,NativeRayFunction>,
    WorkerGraphState<NativeWorkGraphProgram> {
    bool usesAtomic64=false,usesLocalMetadata=false;
    id<MTLComputePipelineState> state=nil;
    id<MTLVisibleFunctionTable> visibleTable=nil;
    id<MTLIntersectionFunctionTable> intersectionTable=nil;
    ~NativeStateObject();
    void useResources(const std::function<void(id<MTLResource>)> &) const;
    bool hasLocalArguments() const;
    struct ShaderRecordLayout {
        ShaderIdentifierWire identifier{};
        std::shared_ptr<const NativeRootSignature> original,projected;
    };
    void shaderRecordLayouts(std::vector<ShaderRecordLayout> &) const;
};
using StateObjectTable=PipelineObjectTable<NativeStateObject>;

std::shared_ptr<NativeStateObject> createNativeStateObject(const MetalDevice &,const void *,std::size_t,
    const RootTable &,const StateObjectTable &,const NativeStateObject *parent,std::uint32_t &status,std::uint32_t &converterError);

}
