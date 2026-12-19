#pragma once

#include "../transport/device-protocol.h"
#include <string>
#include <string_view>
#include <vector>

namespace asb::ddi {
// Supplemental query-only instrumentation. The caller disassembles and
// reassembles with the genuine Microsoft DXC SDK; normal shader bytecode
// and the Apple shader converter remain untouched.
// D3D permits otherwise-unused extra pixel outputs with dual-source
// blending. Remove only those unbound stores and matching DXIL signature
// elements; the original shader and Apple converter stay untouched.
bool projectFixedDepthBiasModule(std::string_view original,std::string &variant);
bool projectStreamOutputInstanceModule(std::string_view original,std::string &variant);
bool forwardStreamOutputInstanceModule(std::string_view original,std::string &variant);
bool limitGeometryEmissionsModule(std::string_view original,std::string &variant);
bool markStreamOutputModule(std::string_view original,std::string &variant,std::uint32_t &marker);
bool legalizeRawGatherModule(std::string_view original,std::string &variant);
bool scalarizeRawBufferModule(std::string_view original,std::string &variant);
bool legalizeLegacyHalfModule(std::string_view original,std::string &variant);
bool legalizeAtomic64Module(std::string_view original,ShaderStage stage,std::string &variant,bool &deviceLock);
bool legalizeDoubleArithmeticModule(std::string_view original,std::string &variant);
bool legalizeWorkGraphSharingModule(std::string_view original,std::string &variant,bool &requiresInline);
bool inspectWorkGraphLibraryModule(std::string_view original,bool &nodes,bool &projection);
bool legalizePreservedArithmeticModule(std::string_view original,std::string &variant,bool &multiply,bool &add);
bool legalizePreservedDivisionMadModule(std::string_view original,std::string &variant);
bool projectMeshCullDistanceModule(std::string_view original,ShaderStage stage,std::string_view semantic,std::string &variant);
bool projectCullDistanceModule(std::string_view original,ShaderStage stage,std::string_view cull,std::string_view clip,std::string &variant,std::uint32_t linkage);
bool shaderEntryPointName(std::string_view original,std::string &name);
bool projectLegacyRegisterLinkageModule(std::string_view original,ShaderStage stage,std::string &variant,std::uint32_t &interfaceLayout);
bool shaderSignatureOrder(std::string_view original,bool output,std::vector<std::uint32_t> &order);
struct RasterInputInterpolation {
    std::string name;
    std::uint32_t index,mode;
};
struct RasterInputProjection {
    std::string sourceName,targetName;
    std::uint32_t sourceIndex=0,inputId=0,row=0,column=0,vertex=0,componentType=0,interpolation=0;
    std::uint32_t reg=UINT32_MAX,mask=0;
    bool barycentric=false;
};
bool rasterInputProjectionPlan(std::string_view original,std::vector<RasterInputProjection> &,
    std::vector<RasterInputInterpolation> &,bool interpolationOnly=false,bool acceptEither=false);
bool projectRasterInputModule(std::string_view original,std::vector<RasterInputProjection> &,std::string &variant,bool allocateInputs=false);
bool rebindRasterInputModule(std::string_view original,const std::vector<RasterInputProjection> &,std::string &variant,bool passthrough);
bool projectIsolineModule(std::string_view original,ShaderStage stage,std::uint32_t partition,
    std::string &variant,std::uint32_t &flags);
bool projectTessellationPointsModule(std::string_view original,ShaderStage stage,std::uint32_t domain,
    std::uint32_t capturedRows,std::string &variant);
bool projectHullInputCountModule(std::string_view original,std::uint32_t count,std::string &variant);
bool projectGeometryPatchInputModule(std::string_view original,std::uint32_t endpointField,std::string &variant);
bool projectDomainInputRowsModule(std::string_view original,std::string &variant);
bool projectMeshOutputRowsModule(std::string_view original,std::string &variant,bool &required);

bool legalizeComputeLodModule(std::string_view original,const std::vector<std::uint64_t> &samplers,std::string &variant);
struct MipDescriptorRange {
    std::uint32_t table,space,first,count,offset;
    bool sampler=false;
    std::uint32_t stride=sizeof(DescriptorMipMetadata);
    bool border=false;
    bool uav=false;
    bool multisample=false;
    bool packedBorder=false,pointReduction=false;
    std::uint32_t unclampedViewSpace=UINT32_MAX;
    bool structuredTriple=false;
    bool sparse=false,root=false,local=false;
    bool nativeSampling=false;
};
struct FeedbackStaticSampler {
    std::uint64_t binding;
    std::uint32_t filterAddress;
    float bias,minLOD,maxLOD;
    std::uint32_t packedStaticRegister=UINT32_MAX,aliasFlags=0;
};
bool legalizeMipMetadataModule(std::string_view original,const std::vector<MipDescriptorRange> &ranges,
    const std::vector<std::uint64_t> &unclampedSamplers,const std::vector<FeedbackStaticSampler> *feedbackSamplers,std::uint32_t companionCount,bool nativeComputeLod,std::string &variant,bool &comparisonLowered);
bool legalizeLegacyRovLoopModule(std::string_view original,std::string &variant);
bool legalizeTextureOffsetsModule(std::string_view original,std::string &variant);
bool legalizeIntegerDivisionModule(std::string_view original,std::string &variant);
bool legalizeTranscendentalSpecialValuesModule(std::string_view original,std::string &variant,bool &normalRequired);
bool legalizeIntegerIntrinsicsModule(std::string_view original,std::string &variant);
bool guardBandPositionModule(std::string_view original,std::string &variant);
bool legalizeEmptyWaveReadFirstModule(std::string_view original,std::string &variant);
bool legalizeDiscardedUavModule(std::string_view original,std::string &variant,bool &required);
bool legalizeSampleHelperModule(std::string_view original,std::string &variant);
bool projectSystemLinkageModule(std::string_view original,std::uint32_t linkage,std::string_view semantic,std::string &variant,std::uint32_t *indices=nullptr,
    const std::vector<std::uint32_t> *outputOrder=nullptr,bool primitiveId=false,std::uint32_t rasterStream=0);
bool projectViewRoutingModule(std::string_view original,ShaderStage stage,const ViewInstanceLocationWire &location,
    std::uint32_t rasterStream,std::uint32_t fragmentIndices,std::string_view fragmentSemantic,
    const StreamOutputWire *streamOutput,std::string &variant);
bool specializeViewIdModule(std::string_view original,ShaderStage stage,std::uint32_t viewId,std::string &variant);
bool hoistInputDerivativeModule(std::string_view original,std::string &variant);
bool pruneDualSourceModule(std::string_view original,std::string &variant);
bool pruneAttachmentOutputModule(std::string_view original,std::uint32_t omitted,std::string &variant,std::uint32_t &removed);
bool pruneVertexInputModule(std::string_view original,std::string &variant,bool trailingOnly);
bool projectVertexFetchModule(std::string_view original,std::uint32_t layout,std::string &variant);
bool pruneStageOutputModule(std::string_view original,ShaderStage stage,std::string &variant,std::uint32_t retainedRows,std::uint32_t stream=UINT32_MAX);
bool pruneEarlyDepthOutputModule(std::string_view original,std::string &variant,bool &required);
bool projectOutputComponentModule(std::string_view original,std::uint32_t projection,std::string_view registers,std::string &variant);
bool projectFramebufferLogicModule(std::string_view,std::uint32_t,std::string_view,std::string &);
bool projectLineCoverageModule(std::string_view original,std::string_view lineSemantic,bool maskArea,bool modulateAlpha,bool aliased,std::string &variant);
inline constexpr unsigned ForcedRasterCanonicalPlanes=6,ForcedRasterMaxApplicationPlanes=8;
struct ForcedRasterClipLayout {
    unsigned vertices,components,rows;
    constexpr ForcedRasterClipLayout(unsigned applicationPlanes,bool fourSided):
        vertices(fourSided?4u:3+ForcedRasterCanonicalPlanes+applicationPlanes),components(2*vertices+1),rows((components+3)/4){}
};
struct RasterSidecarField {
    std::string name,member;
    std::uint32_t index=0,systemValue=0,component=0,columns=0,offset=0;
    bool metadata=false;
};
struct RasterSidecarPlan {
    std::vector<RasterSidecarField> fields;
    std::vector<std::uint8_t> replayVertex;
    RasterReplayWire replay{};
    std::string keySemantic;
};
bool projectForcedTriangleCoverageModule(std::string_view original,std::string_view triangleSemantic,bool allowSampleFrequency,
    unsigned applicationClipPlanes,bool fourSided,bool dynamicPattern,bool polygonFacing,std::string &variant,bool &sampleFrequency,
    unsigned rasterSamples,bool singleSampleBroadcast=false,bool suppressFragments=false,bool conservative=false,
    bool logicalVisibility=false,bool logicalVisibilityAvailable=false,bool earlyLogicalVisibility=false,const RasterSidecarPlan *sidecar=nullptr);
bool projectEarlyTypedUavStoresModule(std::string_view original,std::uint64_t slots,std::string &variant);
bool specializeRasterSampleCountModule(std::string_view original,std::uint32_t samples,std::string &variant);
bool composeGeometryProjectionModule(std::string_view application,std::string_view projection,std::string &variant);
bool instrumentQueryModule(std::string_view original, ShaderStage stage,std::string &instrumented,
    std::uint32_t *variantFlags=nullptr,bool afterCoverage=false,bool capturePosition=true,std::string_view logicalMask={},std::string_view logicalVisibleSlot={},std::string_view logicalAliveSlot={},bool indexedCapture=false,bool meshCapture=false,bool geometryCapture=false,const StreamOutputWire *streamOutput=nullptr,bool meshCullCapture=false,bool captureDrawInstance=false,bool geometryClip=false);
}
