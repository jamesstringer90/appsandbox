#pragma once

#include "compute-pipeline.h"
#include <map>
#include <string_view>
#include <functional>
#include <set>

namespace asb {

struct RaytracingExport;
struct NativeWorkGraphQueueLayout;
struct NativeWorkGraphProgram {
    WorkGraphDefinition graph;
    std::shared_ptr<NativeWorkGraphMetadata> native;
    std::vector<std::shared_ptr<NativeRootSignature>> globalRoots,localRoots;
    std::shared_ptr<NativeRootSignature> recordRoot;
    bool recordRootAddsLock=false;
    WorkGraphMemoryRequirementsWire requirements{};
    std::shared_ptr<const NativeWorkGraphQueueLayout> queueLayout;
};
struct NativeStateObject {
    std::uint32_t type=0,configFlags=0;
    bool usesAtomic64=false,usesLocalMetadata=false;
    id<MTLComputePipelineState> state=nil;
    id<MTLVisibleFunctionTable> visibleTable=nil;
    id<MTLIntersectionFunctionTable> intersectionTable=nil;
    std::map<std::string,std::shared_ptr<RaytracingExport>,std::less<>> exports;
    std::set<std::string,std::less<>> subobjectExports;
    std::set<std::uint64_t> completeCollections;
    std::vector<std::shared_ptr<NativeWorkGraphProgram>> workGraphs;
    std::vector<WorkGraphLibraryInput> workGraphLibraries;
    std::size_t workGraphIndex(std::string_view name) const;
    ~NativeStateObject();
    std::uint64_t identifier(std::string_view,ShaderIdentifierWire &) const;
    std::uint32_t shaderStackSize(std::string_view) const;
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
