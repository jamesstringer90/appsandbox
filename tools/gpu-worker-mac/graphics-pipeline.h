#pragma once

#include "compute-pipeline.h"
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>
#include <dispatch/dispatch.h>
#include <map>
#include <mutex>
#include <functional>

namespace asb {

enum class GraphicsMode { Vertex, Geometry, Tessellation, Mesh };
struct GraphicsShaderSources {
    std::shared_ptr<const ShaderSource> vertex, fragment, geometry, hull, domain, mesh, amplification,fixedDepthBiasFragment,statisticsGeometry{},statisticsDomain{};
    std::uint64_t statisticsGeometryId=0,statisticsDomainId=0;
};
struct StreamOutputCaptureSources {
    std::shared_ptr<const ShaderSource> geometry,vertex;
    std::uint64_t geometryId=0,vertexId=0;
    std::uint32_t maxVertices=0;
};
enum class GraphicsCompanion : std::uint8_t { Strip, Statistics, StreamStatistics, CutDisabled, Cut16, Cut32, FixedDepthBias, LogicalVisibility, StreamStatisticsVisibility };
struct NativeGraphicsPipeline {
    std::shared_ptr<NativeRootSignature> root,applicationRoot;
    struct DescriptorUsage {
        std::uint32_t count=0;
        std::uint64_t mask=0;
    };
    std::vector<DescriptorUsage> descriptorUsage;
    std::shared_ptr<NativeGraphicsPipeline> guardBand;
    std::shared_ptr<NativeGraphicsPipeline> compactStreamOutput,conservativeReplay;
    std::shared_ptr<NativeGraphicsPipeline> streamOutputCapture,streamOutputCaptureStatistics;
    bool requiresStreamOutputCapture=false,streamCaptureInstances=false;
    std::array<std::uint32_t,VertexInputSlots> vertexAlignmentMask{};
    std::uint32_t streamCaptureVertices=0;
    std::array<std::uint32_t,4> compactPayloadBytes{};
    std::uint32_t compactMarkerSlot=UINT32_MAX,compactMarkerOffset=0;
    bool compactInstances=false;
    std::uint32_t tessellationMaxVerticesPerPatch=0,tessellationStreamGroupStride=0;
    GraphicsPipelineDescription description{};
    ViewInstancingWire viewInstancing{};
    std::array<std::shared_ptr<NativeGraphicsPipeline>,MaxViewInstances> viewPipelines;
    GraphicsMode mode = GraphicsMode::Vertex;
    bool vertexPassthrough = false, packedPatchOutput = false;
    bool trianglePassthrough=false;
    bool queryCapturesPosition=false,queryCapturesIndexedPosition=false,queryCapturesGeometryPrimitives=false,queryCapturesMeshOutput=false,queryCapturesMeshCull=false;
    std::uint32_t queryGeometryPositionMask=0,queryGeometryMaxVertices=0,queryGeometryPrimitiveVertices=0,queryGeometryClipCount=0;
    bool queryTessellationProjection=false;
    bool colorMapping=false,aliasedLineCoverage=false;
    bool usesInlineRaytracing=false,usesAtomic64=false,vertexUsesUav=false;
    std::uint32_t fragmentOutputAspects=0;
    std::array<std::shared_ptr<const NativeShader>,FragmentOmitMask+1> fragmentStages;
    // GS output topology from its genuine DXIL GS state. Vertex-only
    // passthrough determines this from the actual IA topology per draw.
    std::uint32_t streamOutputPrimitiveVertices=0,conservativeRecordStride=0;
    std::shared_ptr<NativeGraphicsPipeline> companion(GraphicsCompanion kind);
    std::function<std::shared_ptr<NativeGraphicsPipeline>(GraphicsCompanion)> companionFactory;
    std::array<std::shared_ptr<NativeGraphicsPipeline>,9> companions;
    std::array<bool,9> companionAttempted{};
    std::mutex companionMutex;
    std::map<std::uint32_t,std::shared_ptr<NativeGraphicsPipeline>> topologyVariants;
    std::function<std::shared_ptr<NativeGraphicsPipeline>(std::uint64_t,const std::shared_ptr<const ShaderSource> &)> patchVariantFactory;
    std::shared_ptr<NativeGraphicsPipeline> topologyVariant(std::uint32_t count){
        std::lock_guard<std::mutex> lock(companionMutex);
        auto it=topologyVariants.find(count);return it==topologyVariants.end()?nullptr:it->second;
    }

    IRRuntimeGeometryPipelineConfig geometry{};
    std::uint32_t geometryInstances=1;
    std::uint32_t geometryPatchWidth=0;
    std::uint32_t meshMaximumVertices=0,meshMaximumPrimitives=0,meshPrimitiveVertices=0,meshAmplificationBound=1;
    IRRuntimeTessellationPipelineConfig tessellation{};
    id<MTLBuffer> tessellatorTables=nil;
    MTLSize objectThreads{1,1,1}, meshThreads{1,1,1};
    id<MTLRenderPipelineState> state = nil;
    dispatch_group_t compilation = nullptr;
    std::array<id<MTLDepthStencilState>,16> depthStencilStates{};
    id<MTLDepthStencilState> depthStencilForView(std::uint32_t format,std::uint32_t flags,std::uint32_t access) const;
    MTLRenderPipelineDescriptor *vertexDescriptor=nil;
    MTLMeshRenderPipelineDescriptor *meshDescriptor=nil;
    NativeAttachmentPolicy attachmentPolicy{};
    using AttachmentKey=std::array<NSUInteger,13>;
    std::map<AttachmentKey,id<MTLRenderPipelineState>> attachmentVariants;
    std::shared_ptr<const NativeShader> modernVertex,modernFragment;
    std::map<AttachmentKey,id<MTLRenderPipelineState>> modernVariants;
    std::mutex attachmentMutex;
    id<MTLRenderPipelineState> stateForPass(id<MTLDevice>,const AttachmentKey &);
    id<MTLRenderPipelineState> modernStateForPass(const MetalDevice &,const AttachmentKey &);
    bool modernSupported() const noexcept;
    MTLCullMode cullMode = MTLCullModeNone;
    MTLTriangleFillMode fillMode = MTLTriangleFillModeFill;
    MTLWinding winding = MTLWindingClockwise;
    MTLDepthClipMode depthClip = MTLDepthClipModeClip;
    ~NativeGraphicsPipeline() {
        if(compilation)dispatch_release(compilation);
        for(const auto &variant:attachmentVariants)[variant.second release];
        for(const auto &variant:modernVariants)[variant.second release];
        for(auto depthStencil:depthStencilStates)[depthStencil release];
        [tessellatorTables release];[meshDescriptor release];[vertexDescriptor release];[state release];
    }
};
using GraphicsPipelineTable = PipelineObjectTable<NativeGraphicsPipeline>;

bool invalidIntegerBlendTargets(const GraphicsPipelineDescription &) noexcept;
std::shared_ptr<NativeGraphicsPipeline> createConservativeReplayPipeline(const MetalDevice &device,
    const NativeGraphicsPipeline &capture,const RasterReplayWire &replay,
    std::shared_ptr<const ShaderSource> vertex,std::shared_ptr<const ShaderSource> fragment,std::uint32_t &error);
std::shared_ptr<NativeGraphicsPipeline> createGraphicsPipeline(const MetalDevice &device,
    const GraphicsPipelineDescription &description, const GraphicsShaderSources &sources,std::shared_ptr<NativeRootSignature> root,
    std::uint32_t &error,bool captureStreamOutput=false,const StreamOutputCaptureSources &captureSources={});

} // namespace asb
