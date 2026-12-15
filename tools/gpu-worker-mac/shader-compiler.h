#pragma once

#include "metal-core.h"
#include "../transport/device-protocol.h"
#include <metal_irconverter/metal_irconverter.h>
#include <memory>
#include <string>

class NodeShaderDescriptor;

namespace asb {

IRCompatibilityFlags nativeCompilerCompatibility(id<MTLDevice> device);
struct ShaderBindings {
    struct Range { std::uint32_t type,space,first,last; };
    std::vector<Range> ranges;
    bool complete=false,usesUav=false;
};
ShaderBindings shaderBindings(const std::vector<std::uint8_t> &);
bool shaderUsesInlineRaytracing(const std::vector<std::uint8_t> &);

struct ShaderCompileSettings {
    IRShaderStage stage;
    IRGPUFamily minimumFamily;
    IRRootSignature *rootSignature;
    const char *entryPoint;
    IRCompatibilityFlags compatibility;
    const GraphicsPipelineDescription *graphics = nullptr;
    std::uint8_t integerTargets = 0;
    bool dualSource = false;
    bool geometryEmulation = false;
    const StreamOutputWire *streamOutput = nullptr;
    IRTessellatorOutputPrimitive tessellatorOutput = IRTessellatorOutputUndefined;
    bool forcePassthrough = false;
    const std::vector<std::byte> *rootKey=nullptr;
    std::int32_t vertexViewportIndex=-1,vertexRenderTargetIndex=-1;
};

struct NativeShader {
    id<MTLLibrary> library = nil;
    id<MTLLibrary> inlineRayQueryFilterLibrary=nil;
    id<MTLLibrary> stageInLibrary = nil;
    id<MTLLibrary> streamOutLibrary = nil;
    std::uint64_t digestLow = 0;
    std::uint64_t digestHigh = 0;
    std::uint32_t bytecodeLength = 0;
    std::string functionName;
    MTLSize threadsPerGroup{1,1,1};
    std::uint32_t vertexOutputBytes = 0;
    std::uint32_t fragmentTargets = UINT32_MAX;
    std::uint32_t passthroughPrimitives = 0;
    struct {
        IRInputPrimitive primitive = IRInputPrimitiveUndefined;
        std::uint32_t maxPrimitives, payloadBytes, instances, outputPrimitiveVertices;
        bool passthrough=false;
        std::int32_t viewportIndex=-1,renderTargetIndex=-1;
    } geometry{};
    IRHSInfo_1_0 hull{};
    IRDSInfo_1_0 domain{};
    std::uint32_t meshPayloadBytes = 0,meshMaximumVertices=0,meshMaximumPrimitives=0,meshPrimitiveVertices=0;
    mutable std::mutex functionMutex;
    mutable id<MTLFunction> primaryFunction=nil,stageInFunction=nil;
    id<MTLFunction> newPrimaryFunction() const;
    id<MTLFunction> newInlineRayQueryFilterFunction() const;
    MTL4LibraryFunctionDescriptor *newInlineRayQueryFilterDescriptor() const;
    id<MTLFunction> newStageInFunction() const;
    NSArray<id<MTLFunction>> *newStreamOutFunctions() const;
    NativeShader() = default;
    ~NativeShader() { [primaryFunction release];[stageInFunction release];[streamOutLibrary release]; [stageInLibrary release]; [inlineRayQueryFilterLibrary release]; [library release]; }
    NativeShader(const NativeShader &) = delete;
    NativeShader &operator=(const NativeShader &) = delete;
};

// Compile one DXIL stage into an actual native Metal library. DXBC is
// converted at a separate bytecode boundary before reaching this function.
std::shared_ptr<const NativeShader> compileShader(const MetalDevice &device,
    const std::uint8_t *dxil, std::uint32_t length,
    const ShaderCompileSettings &settings, std::uint32_t &converterError);

struct RaytracingShaderInput {
    const std::uint8_t *bytecode;
    std::size_t bytes;
    const char *entry;
};
struct RaytracingCompileSettings {
    IRShaderStage stage;
    IRRootSignature *globalRoot,*localRoot;
    std::uint32_t attributes,flags;
    int recursion;
    bool procedural,binaryLink;
    std::string shaderId;
};
id<MTLFunction> compileRaytracingFunction(const MetalDevice &,const RaytracingCompileSettings &,
    const RaytracingShaderInput &,const RaytracingShaderInput *,std::uint32_t &);
bool useRaytracingEdgeFilter(const MetalDevice &);
id<MTLFunction> synthesizeIndirectRayFunction(const MetalDevice &,IRShaderStage,bool,std::uint32_t);

struct WorkGraphOutputDefinition {
    WorkGraphOutputWire wire{};
    std::string name;
    std::vector<std::uint32_t> targets;
};
struct WorkGraphNodeDefinition {
    WorkGraphNodeWire wire{};
    std::string name,shader;
    std::vector<std::uint32_t> inputs,sharedInputs;
    std::vector<WorkGraphOutputDefinition> outputs;
};
struct WorkGraphDefinition {
    WorkGraphWire wire{};
    std::string name;
    std::vector<std::uint32_t> entries;
    std::vector<WorkGraphNodeDefinition> nodes;
};
struct WorkGraphLibraryInput {
    const std::uint8_t *bytecode=nullptr;
    std::size_t bytes=0;
    std::vector<std::pair<std::string,std::string>> exports;
    std::shared_ptr<const std::vector<std::uint8_t>> storage;
};
struct WorkGraphNodeBindings {
    IRRootSignature *globalRoot=nullptr,*localRoot=nullptr;
};
struct NativeWorkGraphNode {
    std::uint32_t threadgroup[3]{},grid[3]{};
    std::uint32_t ordinal=0,arrayBase=0,gridElements=0,gridOffset=0,gridElementSize=0,recordBytes=0,maxRecords=0;
    bool dynamicGrid=false,recursive=false;
    std::uint32_t recordIndexOffset=UINT32_MAX,trackingCounterOffset=UINT32_MAX;
    std::uint32_t recursionDepth=0;
    std::uint64_t recursionOutput=0;
    struct Output {std::uint32_t maxRecords;std::vector<std::uint32_t> targets;};
    std::vector<Output> outputs;
};
struct NativeWorkGraphMetadata {
    std::vector<std::shared_ptr<NodeShaderDescriptor>> descriptors;
    std::vector<std::vector<std::shared_ptr<NodeShaderDescriptor>>> libraries;
    std::vector<std::shared_ptr<NodeShaderDescriptor>> nodes;
    std::vector<id<MTLComputePipelineState>> pipelines;
    std::vector<NativeWorkGraphNode> properties;
    std::array<id<MTLComputePipelineState>,4> scheduler{};
    std::array<id<MTLComputePipelineState>,2> multiInput{},sharedInput{},trackedInput{};
    id<MTLComputePipelineState> projectedPopulator=nil;
    ~NativeWorkGraphMetadata();
};
id<MTLComputePipelineState> newGraphComputePipeline(id<MTLDevice>,id<MTLLibrary>,NSString *,bool indirect);
bool createWorkGraphInputPipelines(id<MTLDevice>,NativeWorkGraphMetadata &,bool sharedInputs,bool trackedInputs,bool projectedEntries);
std::shared_ptr<NativeWorkGraphMetadata> compileWorkGraph(const MetalDevice &,const WorkGraphDefinition &,
    const std::vector<WorkGraphLibraryInput> &,const std::vector<WorkGraphNodeBindings> &,std::uint32_t &);

} // namespace asb
