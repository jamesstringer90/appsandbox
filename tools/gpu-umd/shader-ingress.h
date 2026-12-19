#pragma once

#include "ddi-recording.h"
#include "dxil-query-instrumentation.h"

namespace asb::ddi {

template<class Entry> bool projectStreamOutput(StreamOutputWire &so,UINT count,const Entry *entries,
    UINT strideCount,const UINT *strides,UINT rasterizedStream)
{
    if(!count||count>StreamOutputWire::maxEntries||!entries||strideCount>4||(strideCount&&!strides)||
        (rasterizedStream>3&&rasterizedStream!=UINT32_MAX))return false;
    StreamOutputWire wire{};
    wire.count=count;wire.strideCount=strideCount;wire.rasterizedStream=rasterizedStream;
    for(UINT i=0;i<strideCount;++i)wire.strides[i]=strides[i];
    for(UINT i=0;i<count;++i){
        const auto &e=entries[i];
        if(e.Stream>=4||e.OutputSlot>=4||!e.RegisterMask||(e.RegisterMask&~15u))return false;
        if(wire.wide()){
            if(e.RegisterIndex>=32&&e.RegisterIndex!=UINT32_MAX)return false;
            wire.setCaptureEntry(i,{static_cast<std::uint8_t>(e.Stream),static_cast<std::uint8_t>(e.OutputSlot),
                static_cast<std::uint8_t>(e.RegisterIndex),static_cast<std::uint8_t>(e.RegisterMask)});
        }else wire.entries[i]={e.Stream,e.OutputSlot,e.RegisterIndex,e.RegisterMask};
    }
    StreamOutputCaptureLayout layout{};
    if(wire.wide()&&!streamOutputCaptureLayout(wire,layout))return false;
    so=wire;return true;
}

class RuntimeShaderCacheScope {
public:
    RuntimeShaderCacheScope(Device *,D3D12DDI_HRTPIPELINESTATE);
    ~RuntimeShaderCacheScope();
    RuntimeShaderCacheScope(const RuntimeShaderCacheScope &)=delete;
    RuntimeShaderCacheScope &operator=(const RuntimeShaderCacheScope &)=delete;
    D3D12DDI_HRTDEVICE device{};
    D3D12DDI_HRTPIPELINESTATE pipeline{};
    D3D12DDI_SHADERCACHE_CALLBACKS_0021 callbacks{};
private:
    const RuntimeShaderCacheScope *previous=nullptr;
};

// Normalize the WDK shader argument into actual DXIL. Legacy DXBC uses
// Microsoft's system converter; no independent shader translator is used.
HRESULT shaderDxil(const D3D12DDIARG_CREATE_SHADER_0026 &description,
    ShaderStage stage, std::vector<std::uint8_t> &dxil, GpuPvTransport *transport=nullptr);
HRESULT shaderLegacyRegisterLinkage(std::vector<std::uint8_t> &dxil,ShaderStage stage,UINT &interfaceLayout,const StreamOutputWire *streams);
HRESULT shaderDisassemblyText(const std::vector<std::uint8_t> &dxil,std::wstring &output);
HRESULT shaderProgramDxil(const UINT *,ShaderStage &,std::vector<std::uint8_t> &,
    std::vector<ShaderOutputWire> &,std::string *entryName);
HRESULT shaderLibraryDxil(const UINT *,std::vector<std::uint8_t> &dxil,bool *recordProjectionNeeded=nullptr,bool *workGraphNodes=nullptr);
bool shaderLibraryExportVariant(const std::vector<std::uint8_t> &,LPCWSTR,std::vector<std::uint8_t> &);
bool shaderLibraryLinkVariant(const std::vector<const std::vector<std::uint8_t> *> &,LPCWSTR,std::vector<std::uint8_t> &);
HRESULT projectWorkGraphLibrary(std::vector<std::uint8_t> &dxil);
// Creates a distinct optional GPU statistics variant using the signed SDK
// disassembler/assembler. The original application's DXIL stays intact.
// Alternate compiler input for per-component raw buffer bounds. The
// application's shader and the native Apple converter stay unchanged.
enum NativeLegalization : UINT { NativeRawComponents=1, NativeLegacyHalf=2, NativePreservedMultiply=4, NativeInputDerivative=8, NativeIntegerDivision=16, NativeSingleView=32, NativeEmptyWaveRead=64, NativeSampleHelper=128, NativePreservedAdd=256, NativeDoubleArithmetic=512, NativeRawGather=1024, NativeRovLoop=2048, NativeIntegerIntrinsics=4096, NativePreservedDivisionMad=8192, NativeTranscendentalSpecialValues=16384, NativeTextureOffsets=32768, NativeMeshOutputRows=65536, NativeNormalClassification=131072, NativeEarlyDepthOutputs=262144, NativeDiscardedUav=524288, NativeGeometryEmissionLimit=1048576 };
bool projectRaytracingAtomic64Library(std::vector<std::uint8_t> &);
bool shaderAtomic64Variant(const void *dxil,UINT bytes,ShaderStage stage,std::vector<std::uint8_t> &variant,bool &deviceLock,bool *reusable=nullptr);
bool shaderNativeLegalizationVariant(const void *dxil,UINT bytes,ShaderStage stage,std::vector<std::uint8_t> &variant,UINT &flags,bool *reusable=nullptr);
HRESULT shaderViewInstanceVariant(const void *dxil,UINT bytes,ShaderStage stage,UINT viewId,std::vector<std::uint8_t> &variant,
    const ViewInstanceLocationWire *routing=nullptr,UINT rasterStream=0,UINT linkage=0,std::string_view semantic={},UINT *linkedIndices=nullptr,
    UINT fragmentIndices=0,std::string_view fragmentSemantic={},const StreamOutputWire *streamOutput=nullptr,
    std::vector<std::uint32_t> *signatureOrder=nullptr);
bool shaderDualSourceVariant(const void *dxil,UINT bytes,std::vector<std::uint8_t> &variant);
bool shaderPruneVertexInputsVariant(const std::vector<std::uint8_t> &vertex,std::vector<std::uint8_t> &variant);
bool shaderVertexFetchVariant(const std::vector<std::uint8_t> &vertex,GpuPvTransport &transport,
    GraphicsPipelineDescription &wire,std::vector<std::uint8_t> &variant);
bool shaderDiscardVertexOutputsVariant(const std::vector<std::uint8_t> &vertex,std::vector<std::uint8_t> &variant);
bool shaderAttachmentOutputs(const void *dxil,UINT bytes,std::uint32_t &outputs);
void shaderNullInputLayout(const std::vector<std::uint8_t> &vertex,GraphicsPipelineDescription &wire);
HRESULT shaderLegacyVertexOutputs(const std::vector<std::uint8_t> &vertex,const std::vector<std::uint8_t> &fragment,
    std::vector<std::uint8_t> &variant);
HRESULT shaderIntegerAttachmentVariant(const std::vector<std::uint8_t> &dxil,const GraphicsPipelineDescription &,std::vector<std::uint8_t> &variant,bool legacyRegisterOutput);
HRESULT shaderFramebufferLogicVariant(const std::vector<std::uint8_t> &,const GraphicsPipelineDescription &,std::vector<std::uint8_t> &);
bool shaderWritesCoverage(const std::vector<std::uint8_t> &dxil);
bool shaderWritesClipDistance(const std::vector<std::uint8_t> &dxil);
bool shaderWritesViewportIndex(const std::vector<std::uint8_t> &dxil);
bool shaderUsesWaveOps(const std::vector<std::uint8_t> &dxil);
bool shaderGuardBandVariant(const std::vector<std::uint8_t> &dxil,std::vector<std::uint8_t> &variant);
bool shaderAttachmentVariant(const void *dxil,UINT bytes,std::uint32_t omitted,std::vector<std::uint8_t> &variant,UINT &removed);
bool shaderComputeLodVariant(const void *dxil,UINT bytes,const std::vector<std::byte> &root,std::vector<std::uint8_t> &variant);
bool shaderMipMetadataVariant(const void *dxil,UINT bytes,ShaderStage stage,const std::vector<std::byte> &root,std::uint32_t metadataKinds,bool extendedMetadata,std::uint32_t viewMetadataStride,std::uint32_t companionCount,bool nativeComputeLod,std::vector<std::uint8_t> &variant,
    const std::vector<std::byte> *globalRoot=nullptr,std::uint32_t globalMetadataKinds=0,bool nativeSampling=false);
enum class LineCoverageMode : std::uint32_t { None, Native, LogicalColor, LogicalOutputless, NativeOutputless, NativeBroadcastColor, Aliased };
bool shaderGeometryPrimitiveIdLinkage(const std::vector<std::uint8_t> &geometry,const std::vector<std::uint8_t> &fragment,
    std::uint32_t rasterStream,std::vector<std::uint8_t> &projectedGeometry,std::vector<std::uint8_t> &projectedFragment);
bool shaderPassthroughGeometryVariant(const std::vector<std::uint8_t> &,const std::vector<std::uint8_t> *,
    std::uint32_t,bool adjacency,std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &projectedFragment);
bool shaderLineGeometryVariant(const std::vector<std::uint8_t> &producer,const std::vector<std::uint8_t> *fragment,
    bool depthClip,float width,LineCoverageMode coverage,bool dynamicPattern,unsigned rasterSamples,std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &projectedFragment);
bool shaderEmptyFragment(std::vector<std::uint8_t> &fragment);
bool shaderConservativeCaptureWire(const std::vector<std::uint8_t> &geometry,StreamOutputWire &wire,bool tokenOnly=false);
bool shaderConservativeReplayVertex(const std::vector<std::uint8_t> &geometry,const StreamOutputWire &wire,
    std::vector<std::uint8_t> &vertex,RasterReplayWire &replay);
bool shaderForcedRasterCoverageStages(const std::vector<std::uint8_t> &producer,const std::vector<std::uint8_t> &fragment,
    ShaderStage producerStage,std::uint32_t primitive,float lineWidth,bool depthClip,bool allowSampleFrequency,bool dynamicPattern,
    std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &projected,
    std::vector<std::uint8_t> &projectedProducer,
    bool &sampleFrequency,unsigned rasterSamples,bool conservative=false,bool frontCCW=false,
    std::vector<std::uint8_t> *visibilityQuery=nullptr,bool earlyLogicalVisibility=false,bool drawableProjection=false,StreamOutputWire *projectedStreamOutput=nullptr,bool fixedCapture=false,RasterSidecarPlan *sidecar=nullptr);
bool shaderAliasedLineCoverageVariant(const std::vector<std::uint8_t> &fragment,bool dynamicPattern,unsigned rasterSamples,bool polygonFacing,
    std::vector<std::uint8_t> &variant);
bool shaderSampleBroadcastVariant(const std::vector<std::uint8_t> &fragment,bool polygonFacing,bool suppressFragments,
    std::vector<std::uint8_t> &variant);
bool shaderEarlyTypedUavStoresVariant(const std::vector<std::uint8_t> &,std::uint64_t,std::vector<std::uint8_t> &);
bool shaderRasterSampleCountVariant(const void *dxil,UINT bytes,UINT samples,std::vector<std::uint8_t> &variant);
bool shaderQueryVariant(const void *dxil,UINT bytes,ShaderStage stage,std::vector<std::uint8_t> &variant,UINT &flags,
    bool afterCoverage=false,bool capturePosition=true,bool indexedCapture=false,bool meshCapture=false,bool geometryCapture=false,bool meshCullCapture=false,bool geometryClip=false);
// The actual Apple domain passthrough function has no stream-output
// callback. A genuine DXC-generated geometry pass-through bridges that
// missing ARM64 case, preserving the actual domain output signature.
bool meshCullDistancePipelineVariants(const std::vector<std::uint8_t> &mesh,const std::vector<std::uint8_t> *fragment,
    std::vector<std::uint8_t> &projectedMesh,std::vector<std::uint8_t> &projectedFragment);
bool geometryDistanceLinkageVariants(const std::vector<std::uint8_t> &vertex,const std::vector<std::uint8_t> &geometry,
    std::vector<std::uint8_t> &projectedVertex,std::vector<std::uint8_t> &projectedGeometry);
bool cullDistancePipelineVariants(const std::vector<std::uint8_t> &producer,ShaderStage stage,
    const std::vector<std::uint8_t> *vertex,const std::vector<std::uint8_t> *hull,const std::vector<std::uint8_t> *domain,
    const std::vector<std::uint8_t> *fragment,std::uint32_t topology,std::vector<std::uint8_t> &projectedProducer,
    std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &projectedFragment,
    std::vector<std::uint8_t> &projectedVertex,std::vector<std::uint8_t> &projectedHull,std::vector<std::uint8_t> &projectedDomain);
std::uint32_t shaderHullInputCount(const std::vector<std::uint8_t> &hull);
std::uint32_t shaderTessellationOutputPrimitive(const std::vector<std::uint8_t> &hull,std::uint32_t *domain=nullptr);
bool shaderPruneStageLinkage(ShaderStage producerStage,const std::vector<std::uint8_t> &producer,
    const std::vector<std::uint8_t> &consumer,std::vector<std::uint8_t> &projectedProducer,
    std::vector<std::uint8_t> &projectedConsumer,std::vector<std::uint8_t> *capture=nullptr);
bool shaderIsolineVariants(const std::vector<std::uint8_t> &hull,const std::vector<std::uint8_t> &domain,
    std::vector<std::uint8_t> &projectedHull,std::vector<std::uint8_t> &projectedDomain);
bool shaderTessellationPointVariants(const std::vector<std::uint8_t> &hull,const std::vector<std::uint8_t> &domain,
    const StreamOutputWire &streamOutput,std::vector<std::uint8_t> &pointHull,std::vector<std::uint8_t> &pointDomain);
bool shaderHullInputCountVariant(const std::vector<std::uint8_t> &hull,std::uint32_t count,
    std::vector<std::uint8_t> &variant);
bool shaderGeometryPatchInputVariant(const std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &variant,
    std::vector<std::uint8_t> &hull,std::vector<std::uint8_t> &domain);
bool rasterBarycentricPipelineVariants(const std::vector<std::uint8_t> &vertex,const std::vector<std::uint8_t> &fragment,
    std::uint32_t topology,std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &projectedFragment);
bool shaderFixedDepthBiasVariant(const std::vector<std::uint8_t> &fragment,std::vector<std::uint8_t> &variant);
bool shaderDomainInputRowsVariant(const std::vector<std::uint8_t> &domain,std::vector<std::uint8_t> &variant);
bool shaderStreamOutputInstanceVariant(const std::vector<std::uint8_t> &vertex,std::vector<std::uint8_t> &variant,bool forward=false);
bool shaderStreamOutputCaptureVariant(ShaderStage stage,const std::vector<std::uint8_t> &shader,const StreamOutputWire &streamOutput,
    std::vector<std::uint8_t> &variant,UINT &maxVertices,bool captureDrawInstance,bool legacyStreams=false);
bool shaderStreamOutputControlFlowVariant(const std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &variant);
bool shaderStreamOutputMarkerVariant(const std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &variant,ShaderOutputWire &marker);
bool tessellationPassthroughVariant(const std::vector<std::uint8_t> &hull,
    const std::vector<std::uint8_t> &domain,std::vector<std::uint8_t> &geometry,ShaderOutputWire *validity=nullptr,
    const std::vector<std::uint8_t> *fragment=nullptr,std::vector<std::uint8_t> *linkedDomain=nullptr,bool tessellatedPoints=false);

} // namespace asb::ddi
