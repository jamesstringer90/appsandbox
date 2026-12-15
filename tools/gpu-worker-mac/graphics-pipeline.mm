#include "graphics-pipeline.h"
#define BOOL ASBWindowsBOOL
#define D3D12_IGNORE_SDK_LAYERS
#include <unknwn.h>
#include <d3d12.h>
#include "../transport/command-stream.h"
#include "native-format-record.h"
#undef D3D12_IGNORE_SDK_LAYERS
#undef BOOL
#include "metal-state-conversions.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace asb {
namespace {
unsigned depthStencilVariantIndex(DXGI_FORMAT format,std::uint16_t flags)
{
    const auto native=formatRecord(format).depthStencilPixelFormat;
    const unsigned base=native==MTLPixelFormatStencil8||native==MTLPixelFormatDepth32Float_Stencil8||
        native==MTLPixelFormatX32_Stencil8?10:native!=MTLPixelFormatInvalid?8:0;
    return base|((flags&1u)<<2)|((flags>>1)&1u);
}

D3D12_BLEND_DESC blendDescription(const BlendWire &value)
{
    D3D12_BLEND_DESC result{};
    result.AlphaToCoverageEnable = value.alphaToCoverage != 0;
    result.IndependentBlendEnable = value.independent != 0;
    for (unsigned i = 0; i < 8; ++i) {
        const auto &s = value.targets[i];
        auto &t = result.RenderTarget[i];
        t.BlendEnable = s.enabled != 0;
        t.LogicOpEnable = s.logicEnabled != 0;
        t.SrcBlend = static_cast<D3D12_BLEND>(s.src);
        t.DestBlend = static_cast<D3D12_BLEND>(s.dst);
        t.BlendOp = static_cast<D3D12_BLEND_OP>(s.operation);
        t.SrcBlendAlpha = static_cast<D3D12_BLEND>(s.srcAlpha);
        t.DestBlendAlpha = static_cast<D3D12_BLEND>(s.dstAlpha);
        t.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(s.alphaOperation);
        t.LogicOp = static_cast<D3D12_LOGIC_OP>(s.logicOp);
        t.RenderTargetWriteMask = static_cast<UINT8>(s.writeMask);
    }
    return result;
}

D3D12_DEPTH_STENCILOP_DESC1 stencilFace(const StencilFaceWire &s,bool enabled,UINT8 readMask,UINT8 writeMask)
{
    if (!enabled)
        return {D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS,readMask,writeMask};
    return {static_cast<D3D12_STENCIL_OP>(s.fail), static_cast<D3D12_STENCIL_OP>(s.depthFail),
        static_cast<D3D12_STENCIL_OP>(s.pass), static_cast<D3D12_COMPARISON_FUNC>(s.comparison),readMask,writeMask};
}

D3D12_DEPTH_STENCIL_DESC2 depthDescription(const DepthStencilWire &s)
{
    D3D12_DEPTH_STENCIL_DESC2 result{};
    result.DepthEnable = s.depthEnable != 0;
    result.DepthWriteMask = static_cast<D3D12_DEPTH_WRITE_MASK>(s.depthWrite);
    result.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(s.depthFunc);
    result.StencilEnable = s.stencilEnable != 0;
    result.FrontFace=stencilFace(s.front,s.frontEnable!=0,static_cast<UINT8>(s.readMask),static_cast<UINT8>(s.writeMask));
    result.BackFace=stencilFace(s.back,s.backEnable!=0,backStencilMask(s.readMask),backStencilMask(s.writeMask));
    result.DepthBoundsTestEnable=s.depthBounds!=0;
    return result;
}

bool dualSource(const BlendTargetWire &s)
{
    const NativeRenderTargetBlend blend{static_cast<std::uint8_t>(s.enabled),
        static_cast<std::uint8_t>(s.logicEnabled), static_cast<std::uint8_t>(s.src),
        static_cast<std::uint8_t>(s.dst), static_cast<std::uint8_t>(s.operation),
        static_cast<std::uint8_t>(s.srcAlpha), static_cast<std::uint8_t>(s.dstAlpha),
        static_cast<std::uint8_t>(s.alphaOperation), static_cast<std::uint8_t>(s.logicOp),
        static_cast<std::uint8_t>(s.writeMask)};
    return IsDualSourceBlendingEnabled(blend);
}

id<MTLFunction> shaderFunction(const NativeShader &shader)
{
    return shader.newPrimaryFunction();
}
std::uint32_t omittedFragmentAspects(std::uint32_t outputs,NSUInteger depth,NSUInteger stencil)
{
    return outputs&((depth?0u:FragmentOmitDepth)|(stencil?0u:FragmentOmitStencil));
}
id<MTLFunction> newNoColorFragment(id<MTLDevice> device,NSError **error)
{
    // Classic native render pipelines can omit a PS for depth only, but
    // Metal mesh pipelines require a fragment function when rasterization
    // is enabled. This native utility has no color or depth export; the
    // actual fixed-function depth test/write remains active.
    auto library=[device newLibraryWithSource:@"#include <metal_stdlib>\nfragment void asb_no_fragment() {}" options:nil error:error];
    auto function=[library newFunctionWithName:@"asb_no_fragment"];[library release];return function;
}

std::uint32_t tessellationMeshCost(IRTessellatorDomain domain,std::uint32_t n)
{
    static constexpr std::uint32_t counts[]={0,5,7,9,11,13,15,17,19,21,23,25,27,29,31,33,
        35,37,39,41,43,45,47,49,51,53,55,57,59,61,63,65,
        67,69,71,73,75,77,79,81,83,85,87,89,91,93,95,97,
        99,101,103,105,107,109,111,113,115,117,119,121,123,125,127,129};
    if(!n||n>std::size(counts))return 0;
    if(domain==IRTessellatorDomainIsoline)return n*(n+1);
    const bool triangle=domain==IRTessellatorDomainTri;
    if(n==1)return triangle?3u:4u;
    const bool odd=(n&1)!=0;
    const std::uint32_t k=static_cast<std::uint8_t>(((n+510)>>1)+(n&1));
    std::uint32_t cost=0;
    if(k==1)cost=triangle?(odd?3u:9u):(odd?4u:17u);
    else if(k>1){
        const auto u=k-1;
        if(triangle)cost=((12*u+(odd?26u:38u))*u>>1)+(odd?3u:9u);
        else cost=(((odd?(16*u|9u):(16*u+17u))+(odd?0u:8u)+25u)*u>>1)+(odd?4u:17u);
    }
    return static_cast<std::uint16_t>(cost+counts[n-1]*(triangle?3u:4u));
}

struct ClampedTessellationFactor {
    std::uint32_t type;
    std::uint8_t segments;
    std::uint32_t fixed;
};

void clampTessellationFactor(ClampedTessellationFactor &result,std::uint32_t type,
    IRTessellatorPartitioning partitioning,float factor)
{
    result.type=type;
    if(partitioning<IRTessellatorPartitioningInteger||partitioning>IRTessellatorPartitioningFractionalEven)return;
    if(std::isnan(factor))factor=0.0f;
    if(partitioning==IRTessellatorPartitioningInteger||partitioning==IRTessellatorPartitioningPow2){
        auto count=static_cast<std::uint32_t>(ceilf(fmaxf(1.0f,fminf(factor,64.0f))));
        if(partitioning==IRTessellatorPartitioningPow2&&count>1)count=1u<<(32-__builtin_clz(count-1));
        result.segments=static_cast<std::uint8_t>(count);
        return;
    }
    const bool odd=partitioning==IRTessellatorPartitioningFractionalOdd;
    const float clamped=fmaxf(odd?1.0f:2.0f,fminf(factor,odd?63.0f:64.0f));
    const float scaled=clamped*65536.0f;
    const float midpoint=scaled+0.5f;
    result.fixed=static_cast<std::uint32_t>(ceilf(scaled)==midpoint?scaled:midpoint);
    const auto count=(result.fixed+65535u)>>16;
    result.segments=static_cast<std::uint8_t>(odd?(count|1u):((count+1u)&~1u));
}

bool tessellationConfiguration(const NativeShader &vs,const NativeShader &hs,const NativeShader &ds,
    const NativeShader *gs,IRRuntimeTessellationPipelineConfig &config,std::uint64_t &payload,
    std::uint32_t &maxVerticesPerPatch,bool pointOutput,std::uint32_t &streamGroupStride)
{
    const auto &h=hs.hull;
    const auto output=static_cast<IRRuntimeTessellatorOutputPrimitive>(h.tessellator_output_primitive);
    const auto reflected=gs?gs->geometry.maxPrimitives:ds.domain.max_input_prims_per_mesh_threadgroup;
    const auto outputs=pointOutput?(output==IRRuntimeTessellatorOutputLine?2u:3u):1u;
    if(reflected>UINT32_MAX/outputs)return false;
    streamGroupStride=reflected*outputs;
    const auto mesh=reflected/outputs;
    const auto overlap=output==IRRuntimeTessellatorOutputPoint?0u:output==IRRuntimeTessellatorOutputLine?1u:2u;
    if(output<IRRuntimeTessellatorOutputPoint||output>IRRuntimeTessellatorOutputTriangleCCW||
        h.tessellator_domain<IRTessellatorDomainIsoline||h.tessellator_domain>IRTessellatorDomainQuad||
        h.tessellator_partitioning<IRTessellatorPartitioningInteger||h.tessellator_partitioning>IRTessellatorPartitioningFractionalEven||
        mesh<=overlap||!h.max_patches_per_object_threadgroup||!h.max_object_threads_per_patch||
        !h.input_control_point_count||!std::isfinite(h.max_tessellation_factor)||h.max_tessellation_factor<1.0f)
        return false;
    const std::uint64_t footprint=std::max<std::uint64_t>(1,std::uint64_t(vs.vertexOutputBytes)*h.input_control_point_count+h.patch_constants_size);
    const std::uint64_t meshBudget=std::uint64_t(mesh-overlap)*1024;
    float factor=h.max_tessellation_factor;
    std::uint32_t patches=0;
    for(;;){
        ClampedTessellationFactor clamped{};
        const auto partitioning=static_cast<IRTessellatorPartitioning>(h.tessellator_partitioning);
        clampTessellationFactor(clamped,0,partitioning,factor);
        const auto cost=tessellationMeshCost(h.tessellator_domain,clamped.segments);
        if(!cost)return false;
        patches=static_cast<std::uint32_t>(std::min({std::uint64_t(h.max_patches_per_object_threadgroup),
            meshBudget/cost,0x3b80/footprint,std::uint64_t(1024/h.max_object_threads_per_patch)}));
        if(patches){maxVerticesPerPatch=cost;break;}
        if(factor*0.5f<=1.0f)return false;
        factor*=0.5f;
    }
    config={output,vs.vertexOutputBytes,mesh,patches,h.input_control_point_count,
        h.max_object_threads_per_patch,factor,gs?gs->geometry.instances:1u};
    payload=std::uint64_t(h.static_payload_size)+std::uint64_t(h.payload_size_per_patch)*patches;
    return payload<=16384;
}

id<MTLRenderPipelineState> tessellationStreamOutputPipeline(id<MTLDevice> device,
    MTLMeshRenderPipelineDescriptor *descriptor,const NativeShader &vs,const NativeShader &hs,
    const NativeShader &ds,const NativeShader &gs,const NativeShader *ps,
    const IRRuntimeTessellationPipelineConfig &config,bool rasterization,NSError **error)
{
    bool tessellation=true,streamOutput=true;
    auto vc=[MTLFunctionConstantValues new];
    [vc setConstantValue:&tessellation type:MTLDataTypeBool withName:@"tessellationEnabled"];
    auto vertex=[vs.library newFunctionWithName:[NSString stringWithFormat:@"%s.dxil_irconverter_object_shader",vs.functionName.c_str()]
        constantValues:vc error:error];
    [vc release];
    auto hc=[MTLFunctionConstantValues new];
    [hc setConstantValue:&config.vsOutputSizeInBytes type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
    [hc setConstantValue:&config.hsMaxTessellationFactor type:MTLDataTypeFloat withName:@"max_tessellation_factor_fc"];
    auto hull=[hs.library newFunctionWithName:@"irconverter_hull_shader" constantValues:hc error:error];
    auto tessellator=[hs.library newFunctionWithName:@"irconverter_tessellator" constantValues:hc error:error];
    [hc release];
    auto gc=[MTLFunctionConstantValues new];
    [gc setConstantValue:&tessellation type:MTLDataTypeBool withName:@"tessellationEnabled"];
    [gc setConstantValue:&streamOutput type:MTLDataTypeBool withName:@"streamOutEnabled"];
    [gc setConstantValue:&config.vsOutputSizeInBytes type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
    auto geometry=[gs.library newFunctionWithName:[NSString stringWithUTF8String:gs.functionName.c_str()]
        constantValues:gc error:error];
    [gc release];
    auto domain=[ds.library newFunctionWithName:@"irconverter_dxil_domain_shader"];
    auto stageIn=vs.newStageInFunction();
    auto output=gs.newStreamOutFunctions();
    auto fragment=rasterization?(ps?shaderFunction(*ps):newNoColorFragment(device,error)):nil;
    id<MTLRenderPipelineState> result=nil;
    if(vertex&&hull&&tessellator&&geometry&&domain&&stageIn&&output&&(!rasterization||fragment)){
        descriptor.objectFunction=vertex;descriptor.meshFunction=geometry;descriptor.fragmentFunction=fragment;
        descriptor.rasterizationEnabled=rasterization;
        auto objectLinks=[MTLLinkedFunctions new];objectLinks.privateFunctions=@[hull,stageIn];
        auto meshLinks=[MTLLinkedFunctions new];meshLinks.privateFunctions=[@[tessellator,domain] arrayByAddingObjectsFromArray:output];
        descriptor.objectLinkedFunctions=objectLinks;descriptor.meshLinkedFunctions=meshLinks;
        result=[device newRenderPipelineStateWithMeshDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:error];
        [objectLinks release];[meshLinks release];
    }
    [fragment release];[output release];[stageIn release];[domain release];[geometry release];
    [tessellator release];[hull release];[vertex release];return result;
}
} // namespace

static bool appendInlineRayQueryFilter(MTLLinkedFunctions *links,const NativeShader *shader)
{
    if(!shader||!shader->inlineRayQueryFilterLibrary)return true;
    auto function=shader->newInlineRayQueryFilterFunction();
    if(!function)return false;
    links.privateFunctions=links.privateFunctions?[links.privateFunctions arrayByAddingObject:function]:@[function];
    [function release];return true;
}

template <typename Descriptor>
static bool setFragmentInlineRayQueryFilter(Descriptor *descriptor,const NativeShader *shader)
{
    if(!shader||!shader->inlineRayQueryFilterLibrary){descriptor.fragmentLinkedFunctions=nil;return true;}
    auto links=[MTLLinkedFunctions new];
    const auto valid=appendInlineRayQueryFilter(links,shader);
    if(valid)descriptor.fragmentLinkedFunctions=links;
    [links release];return valid;
}

bool invalidIntegerBlendTargets(const GraphicsPipelineDescription &d) noexcept
{
    if(!(d.fragmentOutputMask&0x80000000u))return false;
    for(unsigned i=0;i<d.colorCount&&i<8;++i){
        const auto format=d.colorFormats[i];
        if(format>=192)return true;
        if((d.fragmentOutputMask&(1u<<i))&&(formatRecord(static_cast<DXGI_FORMAT>(format)).flags&0xc0)&&
            d.blend.targets[d.blend.independent?i:0].enabled)return true;
    }
    return false;
}

static std::shared_ptr<NativeGraphicsPipeline> createGraphicsPipelineVariant(const MetalDevice &device,
    const GraphicsPipelineDescription &d, const GraphicsShaderSources &stages,
    std::shared_ptr<NativeRootSignature> root, std::uint32_t &error,bool forcePassthrough,bool captureStreamOutput=false)
{
    auto valid = [](const std::shared_ptr<const ShaderSource> &source, ShaderStage stage) {
        return !source || (source->stage == stage && !source->bytecode.empty());
    };
    const bool tessellated = stages.hull && stages.domain;
    const bool geometry = stages.geometry != nullptr;
    const bool mesh = stages.mesh != nullptr;
    const bool geometryPatches=geometry&&!tessellated&&d.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    const bool streamOutput = d.streamOutput.count != 0;
    const bool patchOutput=streamOutput&&!geometry&&!tessellated&&d.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH&&
        d.streamOutput.rasterizedStream==UINT32_MAX;
    const bool singleSampleOverride=singleSampleOutputlessOverride(d);
    const bool broadcast=(d.pipelineFlags&NativeSampleBroadcast)!=0;
    const bool alphaToCoverage=d.blend.alphaToCoverage&&!singleSampleOverride;
    const auto rasterSamples=nativeRasterSampleCount(d),outputSamples=nativeOutputSampleCount(d);
    if (!root || !root->compilerRoot || root->isLocal() || bool(stages.vertex) == mesh ||
        !valid(stages.vertex,ShaderStage::Vertex) || !valid(stages.fragment,ShaderStage::Fragment) ||
        !valid(stages.geometry,ShaderStage::Geometry) || !valid(stages.hull,ShaderStage::Hull) ||
        !valid(stages.domain,ShaderStage::Domain) || !valid(stages.mesh,ShaderStage::Mesh) ||
        !valid(stages.amplification,ShaderStage::Amplification) ||
        bool(stages.hull) != bool(stages.domain) || (mesh && (geometry || tessellated || streamOutput)) ||
        (streamOutput && ((tessellated&&!geometry) || !d.streamOutput.validCounts() ||
            (d.streamOutput.rasterizedStream>3 && d.streamOutput.rasterizedStream!=UINT32_MAX))) ||
        (!mesh && stages.amplification) || d.elementCount > VertexInputElements || d.colorCount > 8 ||
        !d.sampleCount || !nativeSampleQuality(device.native(),d.sampleCount,d.sampleQuality) || d.topology > 4 ||
        (!mesh && (!d.topology || ((tessellated||geometryPatches||patchOutput) != (d.topology == 4)))) ||
        (d.fragmentOutputMask&~0x800000ffu) || !validDualSourceTargets(d) || !validStencilMask(d.depth.readMask)||
        !validStencilMask(d.depth.writeMask)||d.stripCut>2 || (d.depth.depthBounds&&!nativeFamily10Features(device.native())) || (d.raster.conservative&&!(d.pipelineFlags&(NativeConservativeRaster|NativeConservativeNoRaster))) ||
        ![device.native() supportsTextureSampleCount:outputSamples]||
        (rasterSamples!=outputSamples&&![device.native() supportsTextureSampleCount:rasterSamples]))
        return nullptr;
    if(d.raster.forcedSamples&&
        ((d.sampleCount!=1&&!singleSampleOverride&&!broadcast)||d.depthFormat||d.depth.depthEnable||d.depth.frontEnable||d.depth.backEnable||
        (d.raster.forcedSamples!=1&&d.raster.forcedSamples!=4&&d.raster.forcedSamples!=8&&d.raster.forcedSamples!=16)))
        return nullptr;
    if(singleSampleOverride&&(d.sampleCount>D3D12_MAX_MULTISAMPLE_SAMPLE_COUNT||(d.sampleCount&(d.sampleCount-1))||
        d.depth.stencilEnable||d.depth.depthBounds))return nullptr;
    if(broadcast&&(!singleSampleBroadcastRaster(d)||!device.native().areProgrammableSamplePositionsSupported||
        d.sampleCount>projectedRasterSamples||d.depth.stencilEnable||d.depth.depthBounds))return nullptr;
    auto result = std::make_shared<NativeGraphicsPipeline>();
    result->requiresStreamOutputCapture=!captureStreamOutput&&(d.streamOutput.requiresCapture()||requiresPatchStreamCapture(d));
    const auto vertexBindings=stages.vertex?shaderBindings(stages.vertex->bytecode):ShaderBindings{};
    result->vertexUsesUav=vertexBindings.usesUav;
    if(vertexBindings.complete&&!geometry&&!tessellated&&!mesh&&!streamOutput&&!root->vertexFetch.original&&
        !(root->flags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)){
        const auto fragmentBindings=stages.fragment?shaderBindings(stages.fragment->bytecode):ShaderBindings{};
        if(!stages.fragment||fragmentBindings.complete){
            result->descriptorUsage.resize(root->ranges.size());
            for(std::uint32_t i=0;i<root->publicArgumentCount;++i){
                const auto &arg=root->arguments[i];
                if(arg.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)continue;
                const RootArgument *aliases=nullptr;
                for(const auto &mapping:root->metadataArguments)
                    if(mapping.unclampedView&&mapping.source==i)aliases=&root->arguments[mapping.target];
                std::uint32_t aliasIndex=0;
                for(std::uint32_t j=0;j<arg.rangeCount;++j){
                    const auto index=arg.firstRange+j;
                    const auto &range=root->ranges[index];
                    auto aliasSpace=range.registerSpace;
                    if(aliases&&range.type==D3D12_DESCRIPTOR_RANGE_TYPE_SRV&&aliasIndex<aliases->rangeCount)
                        aliasSpace=root->ranges[aliases->firstRange+aliasIndex++].registerSpace;
                    auto &usage=result->descriptorUsage[index];
                    if(range.count==UINT32_MAX){usage={range.count,UINT64_MAX};continue;}
                    auto include=[&](const ShaderBindings &bindings,std::uint32_t visibility){
                        if(arg.visibility!=D3D12_SHADER_VISIBILITY_ALL&&arg.visibility!=visibility)return;
                        for(const auto &binding:bindings.ranges){
                            if(binding.type!=range.type||(binding.space!=range.registerSpace&&binding.space!=aliasSpace)||
                                binding.last<range.shaderRegister||std::uint64_t(binding.first)>=std::uint64_t(range.shaderRegister)+range.count)continue;
                            const auto first=std::max(binding.first,range.shaderRegister)-range.shaderRegister;
                            const auto end=std::min(range.count,binding.last-range.shaderRegister+1);
                            usage.count=std::max(usage.count,end);
                            if(end>64)usage.mask=UINT64_MAX;
                            else if(first<end)usage.mask|=(UINT64_MAX<<first)&(UINT64_MAX>>(64-end));
                        }
                    };
                    include(vertexBindings,D3D12_SHADER_VISIBILITY_VERTEX);
                    include(fragmentBindings,D3D12_SHADER_VISIBILITY_PIXEL);
                }
            }
        }
    }
    for(const auto &shader:{stages.vertex,stages.fragment,stages.geometry,stages.hull,stages.domain,stages.mesh,stages.amplification}){
        if(!shader)continue;
        result->usesInlineRaytracing|=shaderUsesInlineRaytracing(shader->bytecode);
        result->usesAtomic64|=shader->usesAtomic64;
    }
    if(result->usesAtomic64&&!root->atomic64Lock)return nullptr;
    if(tessellated){
        result->tessellatorTables=[device.tessellatorTables() retain];
        if(!result->tessellatorTables)return nullptr;
    }
    result->root = std::move(root);
    result->description = d;
    for(std::uint32_t i=0;i<d.elementCount;++i){
        const auto &element=d.elements[i];
        if(element.slot>=VertexInputSlots||element.format>=192)return nullptr;
        const auto bytes=formatRecord(static_cast<DXGI_FORMAT>(element.format)).ordinaryCastClass;
        if(!bytes)return nullptr;
        result->vertexAlignmentMask[element.slot]|=bytes|(element.offset==UINT32_MAX?0u:element.offset);
    }
    for(auto &mask:result->vertexAlignmentMask)mask=mask?((mask&-mask)-1u):0u;
    auto blend = blendDescription(d.blend);
    std::uint8_t integerTargets = 0,opaqueAlphaTargets=0;
    const bool dual=dualSource(d.blend.targets[0]);
    const auto nativeColorCount=!stages.fragment?0u:dual?std::min(1u,d.colorCount):d.colorCount;
    result->description.colorCount=nativeColorCount;
    if(dual||!stages.fragment)for(unsigned i=nativeColorCount;i<8;++i)result->description.colorFormats[i]=0;
    for (unsigned i = 0; i < d.colorCount; ++i) {
        if (d.colorFormats[i] >= 192)
            return nullptr;
        const auto &r = formatRecord(static_cast<DXGI_FORMAT>(d.colorFormats[i]));
        if (!(r.flags&0x1000) || !r.primaryPixelFormat) {
            result->description.colorFormats[i]=0;
            continue;
        }
        if (i<nativeColorCount&&(r.flags & 0xc0))
            integerTargets |= static_cast<std::uint8_t>(1u << i);
        if(i<nativeColorCount&&(rgb96TextureFormat(d.colorFormats[i])||
            d.colorFormats[i]==DXGI_FORMAT_B8G8R8X8_UNORM||
            d.colorFormats[i]==DXGI_FORMAT_B8G8R8X8_UNORM_SRGB))
            opaqueAlphaTargets|=static_cast<std::uint8_t>(1u<<i);
    }
    auto depthFormat = MTLPixelFormatInvalid;
    if (d.depthFormat) {
        if (d.depthFormat >= 192)
            return nullptr;
        depthFormat = formatRecord(static_cast<DXGI_FORMAT>(d.depthFormat)).depthStencilPixelFormat;
    }
    if(result->requiresStreamOutputCapture&&d.streamOutput.rasterizedStream==UINT32_MAX&&geometry&&!tessellated){
        result->mode=GraphicsMode::Geometry;
        result->streamOutputPrimitiveVertices=geometryOutputVertices(stages.geometry->bytecode.data(),stages.geometry->bytecode.size());
        return result->streamOutputPrimitiveVertices?result:nullptr;
    }
    const auto family = static_cast<IRGPUFamily>(FindMaximumGPUFamily(device.native()));
    const auto compatibility = nativeCompilerCompatibility(device.native());
    ShaderCompileSettings settings{IRShaderStageVertex, family, result->root->compilerRoot, nullptr,
        compatibility, &result->description, integerTargets, dual, geometry || tessellated || streamOutput || forcePassthrough};
    settings.forcePassthrough=forcePassthrough;
    settings.rootKey=&result->root->cacheKey;
    StreamOutputWire nativeOutput{};
    const auto *output=&d.streamOutput;
    if(captureStreamOutput||result->requiresStreamOutputCapture)output=&nativeOutput;
    else if(patchOutput&&d.streamOutput.strideCount>1){
        const auto &so=d.streamOutput;
        StreamOutputCaptureLayout layout{};
        if(!streamOutputCaptureLayout(so,layout))return nullptr;
        unsigned buffers=0;
        for(auto bytes:layout.payloadBytes)buffers+=bytes!=0;
        if(buffers>1&&so.count>buffers){
            nativeOutput=so;
            nativeOutput.strideCount=1;
            std::fill_n(nativeOutput.strides,4,0u);
            nativeOutput.strides[0]=layout.stride-4;
            nativeOutput.count=0;
            for(unsigned slot=0;slot<4;++slot){
                for(unsigned i=0;i<so.count;++i){
                    auto entry=so.entries[i];
                    if(entry.slot!=slot)continue;
                    entry.slot=0;
                    nativeOutput.entries[nativeOutput.count++]=entry;
                }
            }
            result->packedPatchOutput=true;
            output=&nativeOutput;
        }
    }
    auto compile = [&](const std::shared_ptr<const ShaderSource> &source, IRShaderStage stage) -> std::shared_ptr<const NativeShader> {
        if (!source) return nullptr;
        settings.stage = stage;
        settings.streamOutput = streamOutput && stage==(geometry?IRShaderStageGeometry:IRShaderStageVertex) ?
            output : nullptr;
        return compileShader(device, source->bytecode.data(),
            static_cast<std::uint32_t>(source->bytecode.size()),settings,error);
    };
    const bool centerLineSamples=d.sampleCount>1&&!d.raster.forcedSamples&&!d.raster.multisample&&
        !d.raster.antialiasedLine&&!(d.pipelineFlags&(NativeLineExpansion|NativeForcedRasterCoverage|NativeSampleBroadcast|NativeConservativeRaster))&&
        device.native().areProgrammableSamplePositionsSupported;
    const auto lineOutput=[&](std::uint32_t vertices){
        return centerLineSamples&&(vertices==2||(vertices==3&&d.raster.fillMode==D3D12_FILL_MODE_WIREFRAME));
    };
    auto gs = compile(stages.geometry,IRShaderStageGeometry);
    if(d.pipelineFlags&NativeConservativeCapture)NSLog(@"ASB capture GS compile=%u primitive=%u maximum=%u SO=%u",
        unsigned(!!gs),gs?gs->geometry.outputPrimitiveVertices:0u,gs?gs->geometry.maxPrimitives:0u,unsigned(gs&&gs->streamOutLibrary));
    if(geometry&&!gs)return nullptr;
    result->trianglePassthrough=gs&&(d.pipelineFlags&NativeVertexPassthroughGeometry)&&
        gs->geometry.primitive==IRInputPrimitiveTriangle;
    if(geometryPatches){
        const auto input=std::find(geometryPatchInputPrimitives.begin(),geometryPatchInputPrimitives.end(),gs->geometry.primitive);
        if(!gs->geometry.primitive||input==geometryPatchInputPrimitives.end())return nullptr;
        result->geometryPatchWidth=static_cast<std::uint32_t>(input-geometryPatchInputPrimitives.begin());
    }
    if(gs)result->aliasedLineCoverage=lineOutput(gs->geometry.outputPrimitiveVertices);
    else if(!tessellated&&!mesh)result->aliasedLineCoverage=lineOutput(d.topology);
    const bool geometryPassthrough=gs&&gs->geometry.passthrough&&!tessellated&&!geometryPatches&&!streamOutput&&
        !(d.pipelineFlags&NativeVertexPassthroughGeometry);
    const bool emulatedGeometry=geometry&&!geometryPassthrough;

    if(gs&&!geometryPassthrough)result->geometryInstances=gs->geometry.instances;
    if(geometryPassthrough){
        settings.vertexViewportIndex=gs->geometry.viewportIndex;
        settings.vertexRenderTargetIndex=gs->geometry.renderTargetIndex;
        gs.reset();
    }
    settings.geometryEmulation=emulatedGeometry||tessellated||streamOutput||forcePassthrough;
    auto vs = compile(stages.vertex, IRShaderStageVertex);
    auto ps = compile(stages.fragment, IRShaderStageFragment);
    if ((stages.vertex && !vs) || (stages.fragment && !ps)) {
        std::fprintf(stderr,"Native graphics stage compilation rejected: vertex=%u fragment=%u\n",
            unsigned(stages.vertex&&!vs),unsigned(stages.fragment&&!ps));
        return nullptr;
    }
    if(ps){
        for(std::uint32_t mask=1;mask<=FragmentOmitMask;++mask){
            const auto &bytecode=stages.fragment->attachmentBytecode[mask];
            if(bytecode.empty())continue;
            result->fragmentOutputAspects|=mask;
            auto projected=result->description;
            if(mask&FragmentOmitDepth){projected.depth.depthEnable=0;projected.depthFormat=0;}
            auto alternateSettings=settings;
            alternateSettings.graphics=&projected;
            std::uint32_t alternateError=0;
            result->fragmentStages[mask]=compileShader(device,bytecode.data(),
                static_cast<std::uint32_t>(bytecode.size()),alternateSettings,alternateError);
        }
        if(result->fragmentOutputAspects){
            result->fragmentStages[0]=ps;
            const auto omitted=omittedFragmentAspects(result->fragmentOutputAspects,
                depthFormat==MTLPixelFormatStencil8?MTLPixelFormatInvalid:depthFormat,
                depthFormat==MTLPixelFormatDepth32Float_Stencil8||depthFormat==MTLPixelFormatStencil8?depthFormat:MTLPixelFormatInvalid);
            if(omitted){
                ps=result->fragmentStages[omitted];
                if(!ps)return nullptr;
            }
        }
    }
    const auto outputs=(d.fragmentOutputMask&0x80000000u)?d.fragmentOutputMask&0xffu:
        (ps?(ps->fragmentTargets<=8?((1u<<ps->fragmentTargets)-1u):0xffu):0u);
    for(unsigned i=0;i<nativeColorCount;++i){
        if(!(integerTargets&(1u<<i))||!blend.RenderTarget[blend.IndependentBlendEnable?i:0].BlendEnable)continue;
        if(outputs&(1u<<i))return nullptr;
        if(!blend.IndependentBlendEnable){const auto shared=blend.RenderTarget[0];for(auto &target:blend.RenderTarget)target=shared;blend.IndependentBlendEnable=TRUE;}
        blend.RenderTarget[i].BlendEnable=FALSE;blend.RenderTarget[i].RenderTargetWriteMask=0;
    }
    if (mesh || emulatedGeometry || tessellated || streamOutput || forcePassthrough) {
        auto hs = compile(stages.hull,IRShaderStageHull);
        if(hs)settings.tessellatorOutput=hs->hull.tessellator_output_primitive;
        if((d.pipelineFlags&NativeForcedRasterCoverage)&&(!stages.geometry||(d.pipelineFlags&NativeLineExpansion))&&tessellated){
            const auto output=settings.tessellatorOutput;
            if(d.raster.fillMode==D3D12_FILL_MODE_WIREFRAME){
                if(output!=IRTessellatorOutputTriangleCW&&output!=IRTessellatorOutputTriangleCCW)return nullptr;
            }else if(output!=IRTessellatorOutputLine)return nullptr;
        }
        auto ds = compile(stages.domain,IRShaderStageDomain);
        auto ms = compile(stages.mesh,IRShaderStageMesh);
        auto as = compile(stages.amplification,IRShaderStageAmplification);
        if ((emulatedGeometry && !gs) || (stages.hull && !hs) || (stages.domain && !ds) ||
            (stages.mesh && !ms) || (stages.amplification && !as)) return nullptr;
        if(ms)result->aliasedLineCoverage=lineOutput(ms->meshPrimitiveVertices);
        else if(hs&&!geometry){
            const auto output=hs->hull.tessellator_output_primitive;
            result->aliasedLineCoverage=lineOutput(output==IRTessellatorOutputPoint?1u:
                output==IRTessellatorOutputLine?2u:3u);
        }
        if(streamOutput&&gs){
            result->streamOutputPrimitiveVertices=gs->geometry.outputPrimitiveVertices;
            if(!result->streamOutputPrimitiveVertices)return nullptr;
        }
        auto descriptor = [MTLMeshRenderPipelineDescriptor new];
        if((d.pipelineFlags&NativeViewMapping)&&!(d.pipelineFlags&NativeViewShaderRouting))descriptor.maxVertexAmplificationCount=2;
        descriptor.rasterSampleCount = rasterSamples;
        if(rasterSamples!=outputSamples&&!setPipelineColorSampleCount(descriptor,outputSamples)){
            [descriptor release];return nullptr;
        }
        descriptor.alphaToCoverageEnabled=alphaToCoverage;
        for (unsigned i=0;i<nativeColorCount;++i)
            descriptor.colorAttachments[i].pixelFormat = formatRecord(static_cast<DXGI_FORMAT>(result->description.colorFormats[i])).primaryPixelFormat;
        descriptor.depthAttachmentPixelFormat = depthFormat == MTLPixelFormatStencil8 ? MTLPixelFormatInvalid : depthFormat;
        if (depthFormat == MTLPixelFormatDepth32Float_Stencil8 || depthFormat == MTLPixelFormatStencil8)
            descriptor.stencilAttachmentPixelFormat = depthFormat;
        if (!applyBlendState(descriptor,blend,nativeColorCount,result->attachmentPolicy,opaqueAlphaTargets)) { [descriptor release]; return nullptr; }
        NSError *nativeError = nil;
        if (mesh) {
            result->mode = GraphicsMode::Mesh;
            auto mf = shaderFunction(*ms);
            auto af = as ? shaderFunction(*as) : nil;
            const bool rasterization=ps||d.depth.depthEnable||d.depth.stencilEnable;
            auto pf=ps?shaderFunction(*ps):rasterization?newNoColorFragment(device.native(),&nativeError):nil;
            if (!mf || (as && !af) || (rasterization&&!pf)) {
                [mf release]; [af release]; [pf release]; [descriptor release]; return nullptr;
            }
            descriptor.meshFunction=mf; descriptor.objectFunction=af; descriptor.fragmentFunction=pf;
            if(ms->inlineRayQueryFilterLibrary||(as&&as->inlineRayQueryFilterLibrary)||(ps&&ps->inlineRayQueryFilterLibrary)){
                auto meshLinks=[MTLLinkedFunctions new];auto objectLinks=[MTLLinkedFunctions new];
                const bool linked=appendInlineRayQueryFilter(meshLinks,ms.get())&&appendInlineRayQueryFilter(objectLinks,as.get())&&
                    setFragmentInlineRayQueryFilter(descriptor,ps.get());
                if(meshLinks.privateFunctions.count)descriptor.meshLinkedFunctions=meshLinks;
                if(objectLinks.privateFunctions.count)descriptor.objectLinkedFunctions=objectLinks;
                [meshLinks release];[objectLinks release];
                if(!linked){[mf release];[af release];[pf release];[descriptor release];return nullptr;}
            }
            descriptor.rasterizationEnabled=rasterization;
            descriptor.payloadMemoryLength = as ? std::max(as->meshPayloadBytes,ms->meshPayloadBytes) : 0;
            result->meshThreads=ms->threadsPerGroup;
            result->meshMaximumVertices=ms->meshMaximumVertices;
            result->meshMaximumPrimitives=ms->meshMaximumPrimitives;
            result->meshPrimitiveVertices=ms->meshPrimitiveVertices;
            result->objectThreads=as ? as->threadsPerGroup : MTLSizeMake(1,1,1);
            result->state=[device.native() newRenderPipelineStateWithMeshDescriptor:descriptor
                options:MTLPipelineOptionNone reflection:nil error:&nativeError];
            [mf release];[af release];[pf release];
        } else if ((streamOutput || forcePassthrough)&&!tessellated) {
            const auto *source=gs?gs.get():vs.get();
            if(!source || !source->streamOutLibrary || !vs || !vs->stageInLibrary || (!gs&&!vs->vertexOutputBytes)){
                if(d.pipelineFlags&NativeConservativeCapture)NSLog(@"ASB capture native source missing source=%u SO=%u vertex=%u stageIn=%u vertexBytes=%u",
                    unsigned(source!=nullptr),unsigned(source&&source->streamOutLibrary),unsigned(!!vs),unsigned(vs&&vs->stageInLibrary),vs?vs->vertexOutputBytes:0u);
                [descriptor release];return nullptr;
            }
            const char *passthrough=d.topology==1||patchOutput?"irconverter_vertex_shader_ms_passthrough_point":
                d.topology==2?"irconverter_vertex_shader_ms_passthrough_line":"irconverter_vertex_shader_ms_passthrough_triangle";
            auto constants=[MTLFunctionConstantValues new];
            const bool noTess=false,enableStreamOutput=streamOutput;
            [constants setConstantValue:&noTess type:MTLDataTypeBool withName:@"tessellationEnabled"];
            [constants setConstantValue:&enableStreamOutput type:MTLDataTypeBool withName:@"streamOutEnabled"];
            [constants setConstantValue:&vs->vertexOutputBytes type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
            auto object=[vs->library newFunctionWithName:[NSString stringWithFormat:@"%s.dxil_irconverter_object_shader",vs->functionName.c_str()]
                constantValues:constants error:&nativeError];
            auto meshFunction=[source->library newFunctionWithName:[NSString stringWithUTF8String:gs?gs->functionName.c_str():passthrough]
                constantValues:constants error:&nativeError];
            auto stageIn=vs->newStageInFunction();
            auto streamFunction=source->newStreamOutFunctions();
            const bool rasterizationEnabled=!(d.pipelineFlags&NativeConservativeNoRaster)&&(!streamOutput||d.streamOutput.rasterizedStream!=UINT32_MAX);
            auto fragment=rasterizationEnabled?(ps?shaderFunction(*ps):newNoColorFragment(device.native(),&nativeError)):nil;
            if(d.pipelineFlags&NativeConservativeCapture)NSLog(@"ASB capture native functions object=%u mesh=%u stageIn=%u stream=%u fragment=%u raster=%u error=%@",
                unsigned(!!object),unsigned(!!meshFunction),unsigned(!!stageIn),unsigned(!!streamFunction),unsigned(!!fragment),unsigned(rasterizationEnabled),nativeError);
            if(object&&meshFunction&&stageIn&&streamFunction&&(fragment||!rasterizationEnabled)){
                result->mode=GraphicsMode::Geometry;
                result->vertexPassthrough=!gs;
                result->geometry={vs->vertexOutputBytes,gs?gs->geometry.maxPrimitives:vs->passthroughPrimitives};
                descriptor.payloadMemoryLength=gs?gs->geometry.payloadBytes:0x3f80;
                // The current genuine converter's public geometry
                // emulation ABI caps object shader groups at 256 threads
                // (IRRuntimeCalculateDrawInfoForGSEmulation). The original
                // private owner allowed its own device-policy 1024, but
                // the Apple ARM64 converter runtime isn't that owner.
                descriptor.maxTotalThreadsPerObjectThreadgroup=256;
                if(gs)descriptor.maxTotalThreadsPerMeshThreadgroup=std::min<NSUInteger>(1024,gs->geometry.maxPrimitives);
                descriptor.objectFunction=object;descriptor.meshFunction=meshFunction;descriptor.fragmentFunction=fragment;
                descriptor.rasterizationEnabled=rasterizationEnabled;
                auto objectLinks=[MTLLinkedFunctions new];objectLinks.privateFunctions=@[stageIn];
                auto meshLinks=streamFunction?[MTLLinkedFunctions new]:nil;
                if(meshLinks)meshLinks.privateFunctions=streamFunction;
                descriptor.objectLinkedFunctions=objectLinks;
                if(meshLinks)descriptor.meshLinkedFunctions=meshLinks;
                if(result->geometry.gsMaxInputPrimitivesPerMeshThreadgroup)
                    result->state=[device.native() newRenderPipelineStateWithMeshDescriptor:descriptor
                        options:MTLPipelineOptionNone reflection:nil error:&nativeError];
                [meshLinks release];[objectLinks release];
            }
            [fragment release];[streamFunction release];[stageIn release];[meshFunction release];[object release];[constants release];
        } else {
            // The public helper expects a fragment function even when the
            // D3D12 pipeline's PS is null. Native no-output fragment supplies
            // precisely the missing depth-only/no-color helper case.
            if(d.pipelineFlags&NativeConservativeNoRaster)descriptor.rasterizationEnabled=NO;
            id<MTLLibrary> noFragment = nil;
            if (!ps)
                noFragment=[device.native() newLibraryWithSource:
                    @"#include <metal_stdlib>\nfragment void asb_no_fragment() {}"
                    options:nil error:&nativeError];
            auto pixelLibrary=ps ? ps->library : noFragment;
            const char *pixelName=ps ? ps->functionName.c_str() : "asb_no_fragment";
            if (pixelLibrary && vs && vs->stageInLibrary) {
                if (tessellated) {
                    result->mode=GraphicsMode::Tessellation;
                    const auto &h=hs->hull;
                    const auto &domain=ds->domain;
                    const auto output=static_cast<IRRuntimeTessellatorOutputPrimitive>(h.tessellator_output_primitive);
                    const auto outputType=output==IRRuntimeTessellatorOutputPoint ? IRRuntimePrimitiveTypePoint :
                        output==IRRuntimeTessellatorOutputLine ? IRRuntimePrimitiveTypeLine : IRRuntimePrimitiveTypeTriangle;
                    auto gsType=outputType;
                    if (gs) {
                        if (gs->geometry.primitive==IRInputPrimitivePoint) gsType=IRRuntimePrimitiveTypePoint;
                        else if (gs->geometry.primitive==IRInputPrimitiveLine) gsType=IRRuntimePrimitiveTypeLine;
                        else if (gs->geometry.primitive==IRInputPrimitiveTriangle) gsType=IRRuntimePrimitiveTypeTriangle;
                        else { [noFragment release]; [descriptor release]; return nullptr; }
                    }
                    std::uint64_t payload=0;
                    if (IRRuntimeValidateTessellationPipeline(output,gsType,h.output_control_point_size,
                        domain.input_control_point_size,h.patch_constants_size,domain.patch_constants_size,
                        h.output_control_point_count,domain.input_control_point_count)&&
                        tessellationConfiguration(*vs,*hs,*ds,gs.get(),result->tessellation,payload,result->tessellationMaxVerticesPerPatch,
                            (d.pipelineFlags&NativeTessellationPointOutput)!=0,result->tessellationStreamGroupStride)) {
                        descriptor.payloadMemoryLength=payload;
                        const auto objectThreads=std::uint64_t(h.max_patches_per_object_threadgroup)*h.max_object_threads_per_patch;
                        descriptor.maxTotalThreadsPerObjectThreadgroup=std::min<std::uint64_t>(1024,
                            vs->vertexOutputBytes?objectThreads:std::max<std::uint64_t>(32,objectThreads));
                        descriptor.maxTotalThreadgroupsPerMeshGrid=0x400;
                        descriptor.maxTotalThreadsPerMeshThreadgroup=std::min<NSUInteger>(1024,result->tessellation.gsMaxInputPrimitivesPerMeshThreadgroup);
                        const char *passthrough=outputType==IRRuntimePrimitiveTypePoint ? kIRPointPassthroughGeometryShader :
                            outputType==IRRuntimePrimitiveTypeLine ? kIRLinePassthroughGeometryShader : kIRTrianglePassthroughGeometryShader;
                        IRGeometryTessellationEmulationPipelineDescriptor emulation{
                            vs->stageInLibrary,vs->library,vs->functionName.c_str(),
                            hs->library,hs->functionName.c_str(),ds->library,ds->functionName.c_str(),
                            gs ? gs->library : nil,gs ? gs->functionName.c_str() : passthrough,
                            pixelLibrary,pixelName,descriptor,result->tessellation};
                        if (result->tessellation.gsMaxInputPrimitivesPerMeshThreadgroup &&
                            result->tessellation.hsMaxPatchesPerObjectThreadgroup &&
                            result->tessellation.hsInputControlPointCount &&
                            result->tessellation.hsMaxObjectThreadsPerThreadgroup){
                            if(streamOutput&&gs&&gs->streamOutLibrary)
                                result->state=tessellationStreamOutputPipeline(device.native(),descriptor,*vs,*hs,*ds,*gs,ps.get(),
                                    result->tessellation,!(d.pipelineFlags&NativeConservativeNoRaster)&&d.streamOutput.rasterizedStream!=UINT32_MAX,&nativeError);
                            else result->state=[IRRuntimeNewGeometryTessellationEmulationPipeline(device.native(),&emulation,&nativeError) retain];
                        }
                    }
                } else if (gs && gs->geometry.maxPrimitives) {
                    result->mode=GraphicsMode::Geometry;
                    result->geometry={vs->vertexOutputBytes,gs->geometry.maxPrimitives};
                    descriptor.payloadMemoryLength=gs->geometry.payloadBytes;
                    descriptor.maxTotalThreadsPerObjectThreadgroup=256;
                    descriptor.maxTotalThreadsPerMeshThreadgroup=std::min<NSUInteger>(1024,gs->geometry.maxPrimitives);
                    IRGeometryEmulationPipelineDescriptor emulation{
                        vs->stageInLibrary,vs->library,vs->functionName.c_str(),gs->library,
                        gs->functionName.c_str(),pixelLibrary,pixelName,descriptor,result->geometry};
                    result->state=[IRRuntimeNewGeometryEmulationPipeline(device.native(),&emulation,&nativeError) retain];
                }
            }
            [noFragment release];
        }
        if(result->state)result->meshDescriptor=[descriptor retain];
        [descriptor release];
        if (!result->state && nativeError) NSLog(@"ASB mesh/geometry pipeline failed: %@",nativeError);
    } else {
    auto *descriptor = [MTLRenderPipelineDescriptor new];
    if((d.pipelineFlags&NativeViewMapping)&&!(d.pipelineFlags&NativeViewShaderRouting))descriptor.maxVertexAmplificationCount=2;
    result->colorMapping=setNativeColorAttachmentMapping(descriptor,true);
    descriptor.supportIndirectCommandBuffers = YES;
    descriptor.inputPrimitiveTopology = metalPrimitiveTopologyClass(
        static_cast<std::uint32_t>(d.topology));
    descriptor.rasterSampleCount = rasterSamples;
    if(rasterSamples!=outputSamples&&!setPipelineColorSampleCount(descriptor,outputSamples)){
        [descriptor release];return nullptr;
    }
    descriptor.alphaToCoverageEnabled = alphaToCoverage;
    for (unsigned i = 0; i < nativeColorCount; ++i)
        descriptor.colorAttachments[i].pixelFormat = formatRecord(static_cast<DXGI_FORMAT>(result->description.colorFormats[i])).primaryPixelFormat;
    descriptor.depthAttachmentPixelFormat = depthFormat;
    if (depthFormat == MTLPixelFormatDepth32Float_Stencil8 || depthFormat == MTLPixelFormatStencil8)
        descriptor.stencilAttachmentPixelFormat = depthFormat;
    if (depthFormat == MTLPixelFormatStencil8)
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatInvalid;
    if (!applyBlendState(descriptor, blend, nativeColorCount,result->attachmentPolicy,opaqueAlphaTargets)) {
        [descriptor release];
        return nullptr;
    }
    auto vf = shaderFunction(*vs);
    auto pf = ps ? shaderFunction(*ps) : nil;
    if (!vf || (ps && !pf)) {
        [vf release]; [pf release]; [descriptor release];
        return nullptr;
    }
    descriptor.vertexFunction = vf;
    descriptor.fragmentFunction = pf;
    if((!ps&&!vs->vertexOutputBytes)||(d.pipelineFlags&NativeConservativeNoRaster))descriptor.rasterizationEnabled=NO;
    [vf release]; [pf release];
    if(vs->stageInLibrary||vs->inlineRayQueryFilterLibrary){
        auto *linked=[MTLLinkedFunctions new];
        if(vs->stageInLibrary){
            auto function=vs->newStageInFunction();
            if(!function){[linked release];[descriptor release];return nullptr;}
            linked.functions=@[function];[function release];
        }
        if(!appendInlineRayQueryFilter(linked,vs.get())){[linked release];[descriptor release];return nullptr;}
        descriptor.vertexLinkedFunctions=linked;[linked release];
    }
    if(!setFragmentInlineRayQueryFilter(descriptor,ps.get())){[descriptor release];return nullptr;}
    if(d.pipelineFlags&NativeAsyncRenderPipeline)result->compilation=dispatch_group_create();
    if(result->compilation){
        dispatch_group_enter(result->compilation);
        [device.native() newRenderPipelineStateWithDescriptor:descriptor
            completionHandler:^(id<MTLRenderPipelineState> state,NSError *error){
                if(!state&&error)NSLog(@"ASB native render pipeline failed: %@",error);
                result->state=[state retain];
                dispatch_group_leave(result->compilation);
            }];
    }else{
        NSError *nativeError=nil;
        result->state=[device.native() newRenderPipelineStateWithDescriptor:descriptor error:&nativeError];
        if(!result->state&&nativeError)NSLog(@"ASB native render pipeline failed: %@",nativeError);
    }
    result->vertexDescriptor=descriptor;
    result->modernVertex=vs;result->modernFragment=ps;
    }
    if (!result->compilation && !result->state)
        return nullptr;
    if (!device.newDepthStencilStates(depthDescription(d.depth),result->depthStencilStates))
        return nullptr;
    result->fillMode = metalTriangleFillMode(static_cast<std::uint32_t>(d.raster.fillMode));
    result->cullMode = metalCullMode(static_cast<std::uint32_t>(d.raster.cullMode));
    result->winding = d.raster.frontCCW ? MTLWindingCounterClockwise : MTLWindingClockwise;
    const bool clippedAliasedLine=(d.pipelineFlags&NativeLineExpansion)&&!d.raster.multisample&&!d.raster.antialiasedLine;
    result->depthClip = d.raster.depthClip&&!clippedAliasedLine&&!(d.pipelineFlags&NativeConservativeRaster) ? MTLDepthClipModeClip : MTLDepthClipModeClamp;
    return result;
}

std::shared_ptr<NativeGraphicsPipeline> createConservativeReplayPipeline(const MetalDevice &device,
    const NativeGraphicsPipeline &capture,const RasterReplayWire &replay,
    std::shared_ptr<const ShaderSource> vertex,std::shared_ptr<const ShaderSource> fragment,std::uint32_t &error)
{
    if(!(capture.description.pipelineFlags&NativeConservativeReplay)||!vertex||vertex->stage!=ShaderStage::Vertex||
        !fragment||fragment->stage!=ShaderStage::Fragment||!replay.vertex||!replay.elementCount||
        replay.elementCount>VertexInputElements||replay.recordStride%4||
        (bool(replay.recordStride)!=bool(capture.description.pipelineFlags&NativeConservativeSidecar)))return nullptr;
    auto description=capture.description;
    description.vertex=replay.vertex;description.geometry=description.hull=description.domain=description.mesh=description.amplification=0;
    description.streamOutput={};description.topology=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;description.stripCut=0;
    description.elementCount=replay.elementCount;
    std::memcpy(description.elements,replay.elements,sizeof(description.elements));
    description.pipelineFlags&=~(NativeConservativeStreamOutput|NativeConservativeCapture|NativeConservativeReplay|NativeConservativeSidecar|NativeComposedGeometryRaster|DynamicIndexStripCut);
    GraphicsShaderSources sources{std::move(vertex),std::move(fragment),{},{},{},{},{},{}};
    return createGraphicsPipelineVariant(device,description,sources,capture.root,error,false);
}

id<MTLDepthStencilState> NativeGraphicsPipeline::depthStencilForView(std::uint32_t format,std::uint32_t flags,
    std::uint32_t access) const
{
    auto index=depthStencilVariantIndex(static_cast<DXGI_FORMAT>(format),static_cast<std::uint16_t>(flags));
    if(!(access&RenderDepth))index&=~12u;
    if(!(access&RenderStencil))index&=~3u;
    return depthStencilStates[index];
}

id<MTLRenderPipelineState> NativeGraphicsPipeline::stateForPass(id<MTLDevice> device,const AttachmentKey &key)
{
    auto matches=[&](auto *descriptor){
        for(unsigned i=0;i<8;++i)if(descriptor.colorAttachments[i].pixelFormat!=key[i])return false;
        return descriptor.depthAttachmentPixelFormat==key[8]&&descriptor.stencilAttachmentPixelFormat==key[9]&&
            descriptor.rasterSampleCount==key[10]&&nativeOutputSampleCount(description)==key[11];
    };
    if(key[12]&&!colorMapping)return nil;
    if(bool(key[12])==colorMapping&&((vertexDescriptor&&matches(vertexDescriptor))||(meshDescriptor&&matches(meshDescriptor)))){
        if(compilation)dispatch_group_wait(compilation,DISPATCH_TIME_FOREVER);
        return state;
    }
    std::lock_guard<std::mutex> lock(attachmentMutex);
    if(auto found=attachmentVariants.find(key);found!=attachmentVariants.end())return found->second;
    auto configure=[&](auto *descriptor){
        for(unsigned i=0;i<8;++i){
            auto *attachment=descriptor.colorAttachments[i];
            attachment.pixelFormat=static_cast<MTLPixelFormat>(key[i]);
            if(!key[i]){attachment.blendingEnabled=NO;attachment.writeMask=MTLColorWriteMaskNone;}
        }
        descriptor.depthAttachmentPixelFormat=static_cast<MTLPixelFormat>(key[8]);
        descriptor.stencilAttachmentPixelFormat=static_cast<MTLPixelFormat>(key[9]);
        descriptor.rasterSampleCount=key[10];
        if(fragmentOutputAspects&&descriptor.rasterizationEnabled){
            const auto omitted=omittedFragmentAspects(fragmentOutputAspects,key[8],key[9]);
            const auto &stage=fragmentStages[omitted];
            if(!stage)return false;
            auto function=shaderFunction(*stage);
            if(!function)return false;
            descriptor.fragmentFunction=function;[function release];
            if((vertexDescriptor||mode==GraphicsMode::Mesh)&&!setFragmentInlineRayQueryFilter(descriptor,stage.get()))return false;
        }
        const auto originalRaster=nativeRasterSampleCount(description);
        if((originalRaster!=nativeOutputSampleCount(description)||key[10]!=key[11])&&
            !setPipelineColorSampleCount(descriptor,key[11]))return false;
        return applyAttachmentPolicy(descriptor,attachmentPolicy);
    };
    NSError *error=nil;id<MTLRenderPipelineState> native=nil;
    if(vertexDescriptor){
        MTLRenderPipelineDescriptor *descriptor=[vertexDescriptor copy];
        if((bool(key[12])==colorMapping||setNativeColorAttachmentMapping(descriptor,key[12]!=0))&&configure(descriptor))
            native=[device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        [descriptor release];
    }else if(meshDescriptor){
        MTLMeshRenderPipelineDescriptor *descriptor=[meshDescriptor copy];
        if(configure(descriptor))native=[device newRenderPipelineStateWithMeshDescriptor:descriptor
            options:MTLPipelineOptionNone reflection:nil error:&error];
        [descriptor release];
    }
    if(!native){if(error)NSLog(@"ASB native attachment PSO variant failed: %@",error);return nil;}
    try{attachmentVariants.emplace(key,native);}catch(...){[native release];throw;}
    return native;
}

bool NativeGraphicsPipeline::modernSupported() const noexcept
{
    if(viewInstancing.count){
        for(std::uint32_t i=0;i<viewInstancing.count;++i)
            if(!viewPipelines[i]||!viewPipelines[i]->modernSupported())return false;
        return true;
    }
    if(mode!=GraphicsMode::Vertex||!vertexDescriptor||!modernVertex||description.streamOutput.count||
        (description.raster.forcedSamples&&description.raster.forcedSamples!=description.sampleCount&&
            !singleSampleOutputlessOverride(description)&&!(description.pipelineFlags&NativeSampleBroadcast)))return false;
    for(const auto &target:description.blend.targets)if(target.logicEnabled)return false;
    return true;
}

id<MTLRenderPipelineState> NativeGraphicsPipeline::modernStateForPass(const MetalDevice &device,const AttachmentKey &key)
{
    if(!modernSupported()||key[10]!=key[11]||(key[12]&&!colorMapping))return nil;
    std::lock_guard<std::mutex> lock(attachmentMutex);
    if(auto found=modernVariants.find(key);found!=modernVariants.end())return found->second;
    auto compiler=device.modernCompiler();if(!compiler)return nil;
    MTLRenderPipelineDescriptor *classic=[vertexDescriptor copy];
    for(unsigned i=0;i<8;++i)classic.colorAttachments[i].pixelFormat=static_cast<MTLPixelFormat>(key[i]);
    if(!applyAttachmentPolicy(classic,attachmentPolicy)){[classic release];return nil;}
    auto fragment=modernFragment;
    if(fragmentOutputAspects&&classic.rasterizationEnabled)
        fragment=fragmentStages[omittedFragmentAspects(fragmentOutputAspects,key[8],key[9])];
    if(modernFragment&&!fragment){[classic release];return nil;}
    auto makeFunction=[](id<MTLLibrary> library,NSString *name){
        auto *function=[MTL4LibraryFunctionDescriptor new];function.library=library;function.name=name;return function;
    };
    auto *descriptor=[MTL4RenderPipelineDescriptor new];
    descriptor.maxVertexAmplificationCount=classic.maxVertexAmplificationCount;
    auto *vertex=makeFunction(modernVertex->library,[NSString stringWithUTF8String:modernVertex->functionName.c_str()]);
    descriptor.vertexFunctionDescriptor=vertex;[vertex release];
    if(fragment){
        auto *function=makeFunction(fragment->library,[NSString stringWithUTF8String:fragment->functionName.c_str()]);
        descriptor.fragmentFunctionDescriptor=function;[function release];
    }
    if(modernVertex->stageInLibrary||modernVertex->inlineRayQueryFilterLibrary){
        auto *functions=[NSMutableArray array];
        if(modernVertex->stageInLibrary){
            auto *function=makeFunction(modernVertex->stageInLibrary,modernVertex->stageInLibrary.functionNames.firstObject);
            [functions addObject:function];[function release];
        }
        if(modernVertex->inlineRayQueryFilterLibrary){
            auto *filter=modernVertex->newInlineRayQueryFilterDescriptor();
            if(!filter){[descriptor release];[classic release];return nil;}
            [functions addObject:filter];[filter release];
        }
        auto *linking=[MTL4StaticLinkingDescriptor new];linking.privateFunctionDescriptors=functions;
        descriptor.vertexStaticLinkingDescriptor=linking;[linking release];
    }
    if(fragment&&fragment->inlineRayQueryFilterLibrary){
        auto *filter=fragment->newInlineRayQueryFilterDescriptor();
        if(!filter){[descriptor release];[classic release];return nil;}
        auto *linking=[MTL4StaticLinkingDescriptor new];linking.privateFunctionDescriptors=@[filter];
        descriptor.fragmentStaticLinkingDescriptor=linking;[linking release];[filter release];
    }
    descriptor.rasterizationEnabled=classic.rasterizationEnabled;
    descriptor.alphaToCoverageState=classic.alphaToCoverageEnabled?MTL4AlphaToCoverageStateEnabled:MTL4AlphaToCoverageStateDisabled;
    descriptor.rasterSampleCount=key[10];descriptor.inputPrimitiveTopology=classic.inputPrimitiveTopology;
    descriptor.supportIndirectCommandBuffers=classic.supportIndirectCommandBuffers?MTL4IndirectCommandBufferSupportStateEnabled:MTL4IndirectCommandBufferSupportStateDisabled;
    if(key[12]&&!setNativeColorAttachmentMapping(descriptor,true)){[descriptor release];[classic release];return nil;}
    for(unsigned i=0;i<8;++i){
        auto *source=classic.colorAttachments[i];auto *target=descriptor.colorAttachments[i];
        target.pixelFormat=source.pixelFormat;
        if(!source.pixelFormat)continue;
        target.blendingState=source.blendingEnabled?MTL4BlendStateEnabled:MTL4BlendStateDisabled;
        target.sourceRGBBlendFactor=source.sourceRGBBlendFactor;target.destinationRGBBlendFactor=source.destinationRGBBlendFactor;
        target.rgbBlendOperation=source.rgbBlendOperation;target.sourceAlphaBlendFactor=source.sourceAlphaBlendFactor;
        target.destinationAlphaBlendFactor=source.destinationAlphaBlendFactor;target.alphaBlendOperation=source.alphaBlendOperation;
        target.writeMask=source.writeMask;
    }
    auto *options=[MTL4PipelineOptions new];options.shaderReflection=MTL4ShaderReflectionBindingInfo;
    descriptor.options=options;[options release];
    NSError *error=nil;
    auto state=[compiler newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    [descriptor release];[classic release];
    if(!state&&error)NSLog(@"ASB native Metal4 render pipeline: %@",error);
    try{modernVariants.emplace(key,state);}catch(...){[state release];throw;}
    return state;
}

std::shared_ptr<NativeGraphicsPipeline> NativeGraphicsPipeline::companion(GraphicsCompanion kind)
{
    const auto index=static_cast<std::size_t>(kind);
    std::lock_guard<std::mutex> lock(companionMutex);
    if(index>=companions.size()||!companionFactory)return nullptr;
    if(!companionAttempted[index]){
        try{
            companions[index]=companionFactory(kind);
            companionAttempted[index]=true;
        }catch(const std::bad_alloc &){return nullptr;}
    }
    return companions[index];
}

static void createStreamOutputCapture(const MetalDevice &device,const GraphicsPipelineDescription &d,
    const GraphicsShaderSources &stages,const NativeRootSignature &root,
    const StreamOutputCaptureSources &sources,NativeGraphicsPipeline &pipeline)
{
    const bool rasterized=d.streamOutput.rasterizedStream!=UINT32_MAX;
    const bool projected=requiresPatchStreamCapture(d);
    if(!sources.geometry||sources.geometry->stage!=ShaderStage::Geometry||!d.geometry||((d.hull||d.domain)&&!projected)||
        !stages.vertex||!root.queryRoot||!pipeline.streamOutputPrimitiveVertices||
        (rasterized&&!sources.vertexId)||(sources.vertexId&&(!sources.vertex||sources.vertex->stage!=ShaderStage::Vertex||projected)))return;
    StreamOutputCaptureLayout layout{};
    if(!streamOutputCaptureLayout(d.streamOutput,layout))return;

    auto captureRoot=root.queryRoot;
    auto description=d;
    auto captureStages=stages;
    description.geometry=sources.geometryId;captureStages.geometry=sources.geometry;
    if(rasterized){
        RootParameterWire output{};output.type=D3D12_ROOT_PARAMETER_TYPE_UAV;
        output.visibility=D3D12_SHADER_VISIBILITY_GEOMETRY;
        output.shaderRegister=1;output.registerSpace=UINT32_MAX-1;
        output.flags=D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
        captureRoot=createRootCompanion(device,*captureRoot,output,D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS);
        if(!captureRoot)return;
    }
    if(sources.vertexId){
        description.vertex=sources.vertexId;captureStages.vertex=sources.vertex;
    }
    std::uint32_t error=0;
    auto capture=createGraphicsPipeline(device,description,captureStages,captureRoot,error,true);
    if(!capture||capture->mode!=(projected?GraphicsMode::Tessellation:GraphicsMode::Geometry)||!capture->meshDescriptor||
        capture->streamOutputPrimitiveVertices!=pipeline.streamOutputPrimitiveVertices||
        bool(capture->meshDescriptor.rasterizationEnabled)!=rasterized)return;
    if(pipeline.requiresStreamOutputCapture&&!rasterized){
        pipeline.geometryInstances=capture->geometryInstances;
        pipeline.geometryPatchWidth=capture->geometryPatchWidth;
        pipeline.trianglePassthrough=capture->trianglePassthrough;
    }
    pipeline.streamCaptureInstances=sources.vertexId!=0;
    pipeline.streamCaptureVertices=sources.maxVertices;
    pipeline.streamOutputCapture=std::move(capture);

    const auto &vertex=captureStages.vertex;
    if(vertex->queryBytecode.empty()||
        (rasterized&&stages.fragment&&stages.fragment->queryBytecode.empty()))return;
    const auto vertexQueryFlags=vertex->queryFlags;
    auto countedVertex=std::make_shared<ShaderSource>(*vertex);
    countedVertex->bytecode=countedVertex->queryBytecode;
    countedVertex->queryBytecode.clear();countedVertex->queryFlags=0;
    captureStages.vertex=std::move(countedVertex);
    if(rasterized&&stages.fragment){
        auto countedFragment=std::make_shared<ShaderSource>(*stages.fragment);
        countedFragment->bytecode=countedFragment->queryBytecode;
        countedFragment->attachmentBytecode=countedFragment->queryAttachmentBytecode;
        countedFragment->queryBytecode.clear();countedFragment->queryFlags=0;
        countedFragment->queryAttachmentBytecode={};
        captureStages.fragment=std::move(countedFragment);
    }
    auto counted=createGraphicsPipeline(device,description,captureStages,captureRoot,error,true);
    if(!counted)return;
    counted->queryGeometryPrimitiveVertices=pipeline.streamOutputPrimitiveVertices;
    counted->queryCapturesGeometryPrimitives=true;
    if(rasterized){
        counted->queryGeometryPositionMask=1u<<d.streamOutput.rasterizedStream;
        counted->queryGeometryMaxVertices=sources.maxVertices;
    }
    counted->queryCapturesPosition=(vertexQueryFlags&QueryVariantCapturesPosition)!=0;
    counted->queryCapturesIndexedPosition=(vertexQueryFlags&QueryVariantIndexedCapture)!=0;
    pipeline.streamOutputCaptureStatistics=std::move(counted);
}

std::shared_ptr<NativeGraphicsPipeline> createGraphicsPipeline(const MetalDevice &device,
    const GraphicsPipelineDescription &d,const GraphicsShaderSources &stages,
    std::shared_ptr<NativeRootSignature> root,std::uint32_t &error,bool captureStreamOutput,
    const StreamOutputCaptureSources &captureSources)
{
    const bool requireLogicalQuery=(d.pipelineFlags&NativeLogicalVisibility)&&stages.fragment&&
        (stages.fragment->queryFlags&QueryVariantLogicalVisibility);
    if(requireLogicalQuery&&(!root||!root->queryRoot))return nullptr;
    auto nativeRoot=root;
    if(d.pipelineFlags&(NativeLineExpansion|NativeForcedRasterCoverage|NativeConservativeRaster)){
        const bool conservative=(d.pipelineFlags&NativeConservativeRaster)!=0;
        const bool projected=(d.pipelineFlags&NativeForcedRasterCoverage)!=0;
        const bool dynamicPattern=(d.pipelineFlags&NativeRasterSamplePattern)!=0;
        const bool aliasedGeometry=(d.pipelineFlags&NativeAliasedGeometryRaster)!=0;
        const bool composedGeometry=(d.pipelineFlags&NativeComposedGeometryRaster)!=0;
        const bool nativeAliased=projected&&(!stages.geometry||aliasedGeometry);
        if(!root||(!stages.geometry&&!nativeAliased)||d.mesh||
            (d.streamOutput.count&&!(conservative&&(d.pipelineFlags&NativeConservativeStreamOutput)))||
            ((d.pipelineFlags&NativeViewMapping)&&(!conservative||!(d.pipelineFlags&NativeViewShaderRouting))))return nullptr;
        if(conservative){
            const bool direct=!d.hull&&!d.domain&&d.topology>=D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT&&
                d.topology<=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            const bool tessellated=d.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH&&stages.hull&&stages.domain;
            if(!d.raster.conservative||!stages.geometry||!stages.fragment||(!direct&&!tessellated)||
                d.raster.fillMode!=D3D12_FILL_MODE_SOLID||geometryOutputVertices(stages.geometry->bytecode.data(),
                    stages.geometry->bytecode.size())!=3)return nullptr;
        }else if(projected){
            const bool nativeWireframe=nativeAliased&&d.raster.fillMode==D3D12_FILL_MODE_WIREFRAME;
            const bool nativeLine=nativeAliased||(d.pipelineFlags&NativeLineExpansion);
            if(aliasedGeometry){
                if(!stages.geometry)return nullptr;
                const auto &bytecode=stages.geometry->bytecode;
                if(geometryOutputVertices(bytecode.data(),bytecode.size())!=(nativeWireframe?3u:2u))return nullptr;
            }
            if(composedGeometry&&(!stages.geometry||geometryOutputVertices(stages.geometry->bytecode.data(),stages.geometry->bytecode.size())!=3))return nullptr;
            const bool direct=((aliasedGeometry||composedGeometry)?d.topology>=D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT&&
                d.topology<=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE:nativeLine?
                d.topology==(nativeWireframe?D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE:D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE):
                (d.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT||d.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE||
                (d.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE&&d.raster.multisample!=0)))&&!d.hull&&!d.domain;
            const bool tessellated=d.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH&&d.hull&&d.domain&&stages.hull&&stages.domain;
            if(![device.native() supportsFamily:MTLGPUFamilyApple7]||[device.native() supportsTextureSampleCount:projectedRasterSamples]||
                !stages.fragment||(!direct&&!tessellated)||
                (nativeAliased&&(d.raster.multisample||d.raster.antialiasedLine||(d.pipelineFlags&NativeRasterSampleFrequency)))||
                (d.raster.fillMode!=D3D12_FILL_MODE_SOLID&&!nativeWireframe)||d.depthFormat||d.depth.depthEnable||d.depth.stencilEnable||
                d.depth.frontEnable||d.depth.backEnable||d.depth.depthBounds)return nullptr;
        }else{
            const bool direct=d.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE&&!d.hull&&!d.domain;
            const bool tessellated=d.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH&&d.hull&&d.domain&&stages.hull&&stages.domain;
            if(!direct&&!tessellated)return nullptr;
        }
        if(!nativeAliased||dynamicPattern){
            RootParameterWire raster{};raster.type=D3D12_ROOT_PARAMETER_TYPE_CBV;raster.registerSpace=lineRasterSpace;
            raster.visibility=nativeAliased?D3D12_SHADER_VISIBILITY_PIXEL:
                dynamicPattern?D3D12_SHADER_VISIBILITY_ALL:D3D12_SHADER_VISIBILITY_GEOMETRY;
            std::uint32_t clearFlags=0;
            if(dynamicPattern)clearFlags|=D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS;
            if(!nativeAliased)clearFlags|=D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
            nativeRoot=createRootCompanion(device,*root,raster,clearFlags);
            if(d.pipelineFlags&NativeConservativeCapture)NSLog(@"ASB capture root companion=%u",unsigned(!!nativeRoot));
            if(!nativeRoot)return nullptr;
            if(d.pipelineFlags&NativeConservativeSidecar){
                RootParameterWire records{};records.type=D3D12_ROOT_PARAMETER_TYPE_UAV;
                records.registerSpace=conservativeRecordSpace;records.visibility=D3D12_SHADER_VISIBILITY_ALL;
                records.flags=D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
                nativeRoot=createRootCompanion(device,*nativeRoot,records,
                    D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS|
                    D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS|
                    D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS);
                if(!nativeRoot)return nullptr;
            }
        }
    }
    const bool domainCapture=usesDomainStreamCapture(d);
    GraphicsPipelineDescription tokens;
    if(domainCapture){
        if(!root->queryRoot||nativeRoot!=root||captureStreamOutput||captureSources.maxVertices)return nullptr;
        tokens=d;
        tokens.streamOutput={};
        auto &so=tokens.streamOutput;
        so.rasterizedStream=UINT32_MAX;
        so.count=so.strideCount=so.signatureCount=1;
        so.strides[0]=4;
        so.entries[0]={0,0,0,1};
        so.signature[0]={0,0,1,0};
    }
    const auto &physical=domainCapture?tokens:d;
    auto pipeline=createGraphicsPipelineVariant(device,physical,stages,domainCapture?root->queryRoot:nativeRoot,error,false,captureStreamOutput);
    if(!pipeline)return nullptr;
    pipeline->queryTessellationProjection=stages.statisticsGeometry&&root->queryRoot&&
        (stages.statisticsGeometry->queryFlags&QueryVariantGeometryPositionMask)&&pipeline->mode==GraphicsMode::Tessellation;
    if(nativeRoot!=root)pipeline->applicationRoot=root;
    if(captureSources.maxVertices)createStreamOutputCapture(device,d,stages,*root,captureSources,*pipeline);
    if(pipeline->requiresStreamOutputCapture&&!pipeline->streamOutputCapture)return nullptr;
    auto logical=pipeline;
    if(domainCapture){
        if(pipeline->mode!=GraphicsMode::Tessellation||!pipeline->streamOutputPrimitiveVertices)return nullptr;
        logical=std::make_shared<NativeGraphicsPipeline>();
        logical->mode=pipeline->mode;
        logical->description=d;
        logical->root=root;
        logical->tessellation=pipeline->tessellation;
        logical->vertexAlignmentMask=pipeline->vertexAlignmentMask;
        logical->streamOutputPrimitiveVertices=pipeline->streamOutputPrimitiveVertices;
        logical->compactMarkerSlot=0;
        logical->compactStreamOutput=pipeline;
        logical->requiresStreamOutputCapture=true;
    }
    if(d.hull&&pipeline->mode==GraphicsMode::Tessellation){
        const auto *owner=&device;
        logical->patchVariantFactory=[owner,d,stages,root](std::uint64_t id,const std::shared_ptr<const ShaderSource> &hull){
            auto projected=d;auto sources=stages;projected.hull=id;sources.hull=hull;std::uint32_t error=0;
            return createGraphicsPipeline(*owner,projected,sources,root,error);
        };
    }
    const bool strip=pipeline->mode==GraphicsMode::Vertex&&(d.topology==2||d.topology==3);
    const bool listNoCut=d.stripCut&&(pipeline->vertexPassthrough||pipeline->mode==GraphicsMode::Geometry);
    const bool dynamicCut=(d.pipelineFlags&DynamicIndexStripCut)!=0;
    if(!strip&&!listNoCut&&!dynamicCut&&!root->queryRoot&&!stages.fixedDepthBiasFragment)return pipeline;
    const auto *owner=&device;
    const auto streamVertices=pipeline->streamOutputPrimitiveVertices;
    pipeline->companionFactory=[owner,d=physical,stages,root,nativeRoot,strip,listNoCut,dynamicCut,streamVertices,captureSources,captureStreamOutput,domainCapture](GraphicsCompanion kind)
        ->std::shared_ptr<NativeGraphicsPipeline>{
        std::uint32_t error=0;
        if(kind==GraphicsCompanion::FixedDepthBias){
            if(!stages.fixedDepthBiasFragment)return nullptr;
            RootParameterWire constants{};constants.type=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            constants.visibility=D3D12_SHADER_VISIBILITY_PIXEL;constants.registerSpace=fixedDepthBiasSpace;constants.constants=5;
            auto companionRoot=createRootCompanion(*owner,*root,constants,D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS);
            if(!companionRoot)return nullptr;
            auto projected=d;projected.depthFormat=DXGI_FORMAT_D24_UNORM_S8_UINT;
            auto sources=stages;sources.fragment=sources.fixedDepthBiasFragment;sources.fixedDepthBiasFragment.reset();
            return createGraphicsPipeline(*owner,projected,sources,std::move(companionRoot),error);
        }
        if(kind==GraphicsCompanion::Strip){
            auto result=strip?createGraphicsPipelineVariant(*owner,d,stages,nativeRoot,error,true):nullptr;
            if(result&&nativeRoot!=root)result->applicationRoot=root;
            return result;
        }
        if(kind==GraphicsCompanion::CutDisabled||kind==GraphicsCompanion::Cut16||kind==GraphicsCompanion::Cut32){
            const auto cut=kind==GraphicsCompanion::CutDisabled?0u:kind==GraphicsCompanion::Cut16?1u:2u;
            if(cut==d.stripCut||(!dynamicCut&&(cut||!listNoCut)))return nullptr;
            auto projected=d;projected.stripCut=cut;projected.pipelineFlags&=~DynamicIndexStripCut;
            return createGraphicsPipeline(*owner,projected,stages,root,error,captureStreamOutput,captureSources);
        }
        if(!root->queryRoot)return nullptr;
        if(kind==GraphicsCompanion::StreamStatistics||kind==GraphicsCompanion::StreamStatisticsVisibility){
            if(!d.streamOutput.count||!stages.geometry||
                !(stages.geometry->queryFlags&QueryVariantStreamPrimitiveMask)||stages.geometry->queryBytecode.empty())
                return nullptr;
            auto countedStages=stages;
            auto countedGeometry=std::make_shared<ShaderSource>(ShaderSource{
                ShaderStage::Geometry,stages.geometry->queryBytecode,{},0});
            countedGeometry->usesAtomic64=stages.geometry->usesAtomic64;
            countedStages.geometry=std::move(countedGeometry);
            auto queryRoot=root->queryRoot;
            const bool concurrentVisibility=kind==GraphicsCompanion::StreamStatisticsVisibility;
            if(concurrentVisibility&&(!(d.pipelineFlags&NativeLogicalVisibility)||!stages.fragment||
                !(stages.fragment->queryFlags&QueryVariantLogicalVisibility)||stages.fragment->queryBytecode.empty()))return nullptr;
            if(d.pipelineFlags&NativeConservativeStreamOutput){
                if(stages.fragment){
                    auto fragment=std::make_shared<ShaderSource>(*stages.fragment);
                    if(concurrentVisibility){
                        RootParameterWire visibility{};visibility.type=D3D12_ROOT_PARAMETER_TYPE_UAV;
                        visibility.visibility=D3D12_SHADER_VISIBILITY_PIXEL;visibility.registerSpace=logicalVisibilitySpace;
                        visibility.flags=D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
                        queryRoot=createRootCompanion(*owner,*queryRoot,visibility,D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS);
                        if(!queryRoot)return nullptr;
                        fragment->bytecode=fragment->queryBytecode;fragment->attachmentBytecode=fragment->queryAttachmentBytecode;
                    }
                    fragment->queryBytecode.clear();fragment->queryAttachmentBytecode={};fragment->queryFlags=0;
                    countedStages.fragment=std::move(fragment);
                }
            }else if(concurrentVisibility)return nullptr;
            auto result=(d.pipelineFlags&NativeConservativeStreamOutput)?
                createGraphicsPipeline(*owner,d,countedStages,queryRoot,error):
                createGraphicsPipelineVariant(*owner,d,countedStages,queryRoot,error,false);
            const auto countedVertices=(stages.geometry->queryFlags&
                QueryVariantStreamPrimitiveMask)>>QueryVariantStreamPrimitiveShift;
            if(result&&(countedVertices!=streamVertices||countedVertices!=result->streamOutputPrimitiveVertices))
                return nullptr;
            return result;
        }
        const bool logicalVisibility=(d.pipelineFlags&NativeLogicalVisibility)!=0;
        auto queryRoot=root->queryRoot;
        if(logicalVisibility){
            if(!stages.fragment||!(stages.fragment->queryFlags&QueryVariantLogicalVisibility)||stages.fragment->queryBytecode.empty())return nullptr;
            RootParameterWire visibility{};visibility.type=D3D12_ROOT_PARAMETER_TYPE_UAV;visibility.visibility=D3D12_SHADER_VISIBILITY_PIXEL;
            visibility.registerSpace=logicalVisibilitySpace;visibility.flags=D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
            queryRoot=createRootCompanion(*owner,*queryRoot,visibility,D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS);
            if(!queryRoot)return nullptr;
        }
        if(kind==GraphicsCompanion::LogicalVisibility){
            if(!logicalVisibility)return nullptr;
            auto sources=stages;
            auto variant=std::make_shared<ShaderSource>(ShaderSource{ShaderStage::Fragment,stages.fragment->queryBytecode,{},0});
            variant->usesAtomic64=stages.fragment->usesAtomic64;
            variant->attachmentBytecode=stages.fragment->queryAttachmentBytecode;
            sources.fragment=std::move(variant);
            return createGraphicsPipeline(*owner,d,sources,queryRoot,error);
        }
        if(stages.mesh){
            const auto flags=stages.mesh->queryFlags;
            if(!(flags&QueryVariantMeshPrimitiveCounts)||
                !(flags&(QueryVariantMeshNoCull|QueryVariantMeshCullCapture)))return nullptr;
        }
        const auto statisticsGeometry=stages.geometry?stages.geometry:stages.statisticsGeometry;
        auto projected=d;
        if(!stages.geometry&&statisticsGeometry)projected.geometry=stages.statisticsGeometryId;
        if(stages.statisticsDomain)projected.domain=stages.statisticsDomainId;
        const std::shared_ptr<const ShaderSource> originals[]={stages.vertex,stages.fragment,statisticsGeometry,stages.hull,
            stages.statisticsDomain?stages.statisticsDomain:stages.domain,stages.mesh,stages.amplification};
        std::array<std::shared_ptr<const ShaderSource>,7> selected{};
        for(unsigned i=0;i<selected.size();++i){
            if(!originals[i])continue;
            if((domainCapture&&originals[i]->stage==ShaderStage::Domain)||
                (originals[i]->stage==ShaderStage::Geometry&&usesSyntheticRasterGeometry(d))||
                ((d.pipelineFlags&NativeGeometryPatchProjection)&&(originals[i]->stage==ShaderStage::Hull||originals[i]->stage==ShaderStage::Domain))||
                (originals[i]->stage==ShaderStage::Fragment&&(d.pipelineFlags&NativeSyntheticPixel))){
                selected[i]=originals[i];continue;
            }
            if(originals[i]->queryBytecode.empty())return nullptr;
            auto variant=std::make_shared<ShaderSource>(ShaderSource{originals[i]->stage,originals[i]->queryBytecode,{},0});
            variant->usesAtomic64=originals[i]->usesAtomic64;
            if(originals[i]->stage==ShaderStage::Fragment)
                variant->attachmentBytecode=originals[i]->queryAttachmentBytecode;
            selected[i]=std::move(variant);
        }
        GraphicsShaderSources instrumented{selected[0],selected[1],selected[2],selected[3],selected[4],selected[5],selected[6],{}};
        auto result=createGraphicsPipeline(*owner,projected,instrumented,queryRoot,error);
        if(result&&stages.vertex){
            result->queryCapturesPosition=(stages.vertex->queryFlags&QueryVariantCapturesPosition)!=0;
            result->queryCapturesIndexedPosition=(stages.vertex->queryFlags&QueryVariantIndexedCapture)!=0;
        }
        if(result&&statisticsGeometry&&!usesSyntheticRasterGeometry(d)){
            const auto flags=statisticsGeometry->queryFlags;
            result->queryGeometryPrimitiveVertices=(flags&QueryVariantStreamPrimitiveMask)>>QueryVariantStreamPrimitiveShift;
            result->queryCapturesGeometryPrimitives=result->queryGeometryPrimitiveVertices!=0;
            result->queryGeometryClipCount=(flags&QueryVariantGeometryClipMask)>>QueryVariantGeometryClipShift;
            result->queryGeometryPositionMask=(flags&QueryVariantGeometryPositionMask)>>QueryVariantGeometryPositionShift;
            result->queryGeometryMaxVertices=(flags&QueryVariantGeometryMaximumMask)>>QueryVariantGeometryMaximumShift;
        }
        if(result&&stages.mesh){
            result->queryCapturesMeshOutput=(stages.mesh->queryFlags&QueryVariantMeshCapture)!=0;
            result->queryCapturesMeshCull=(stages.mesh->queryFlags&QueryVariantMeshCullCapture)!=0;
            if(stages.amplification){
                const auto flags=stages.amplification->queryFlags;
                result->meshAmplificationBound=(flags&QueryVariantAmplificationBound)?
                    flags>>QueryVariantAmplificationCountShift:MeshDispatchMaximumGroups;
            }
        }
        return result;
    };
    if(requireLogicalQuery&&!pipeline->companion(GraphicsCompanion::LogicalVisibility))return nullptr;
    return logical;
}

} // namespace asb
