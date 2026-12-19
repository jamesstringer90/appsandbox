#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <vector>
#include <unordered_set>
#include <algorithm>
#include <cmath>
#include <array>
#include "backend-wire.h"

namespace asb {

constexpr std::size_t DeviceApplicationNameBytes = 7*sizeof(std::uint64_t);

inline constexpr bool nativeSampleQuality(std::uint32_t count,std::uint32_t quality)
{
    return quality==0||(count>1&&quality==UINT32_MAX);
}

enum class DeviceOperation : std::uint32_t {
    CreateDevice = 0x10000,
    CreateQueue,
    CreateBuffer,
    CreateRecording,
    AppendRecording,
    CloseRecording,
    ExecuteRecordings,
    QueryCompletion,
    ReleaseObject,
    CreateTexture = 0x1000a,
    CreateSampler,
    QueryAllocation,
    CreateHeap,
    CreatePlacedBuffer,
    CreatePlacedTexture,
    QueryDeviceInfo,
    QueryFormatInfo,
    CreateRootSignature,
    CreateShader,
    CreateComputePipeline,
    RegisterDescriptorHeap,
    CreateView,
    CreateGraphicsPipeline,
    SetResidency,
    CreateQueryHeap,
    OfferObject,
    ReclaimObject,
    QueryObjectResidency,
    SetObjectPriority,
    TrimOffered,
    CreateSparseResource,
    UpdateSparseMappings,
    CopySparseMappings,
    SetShaderQueryVariant,
    ReleaseMappedBuffer,
    QueryLinearTextureLayout,
    CreateLinearTexture,
    PublishTypedBufferViews,
    SetShaderAttachmentVariant,
    QueryRaytracingPrebuild,
    CreateStateObject,
    QueryStateObject,
    SetGraphicsTopologyVariant,
    QueryVideoCodec,
    OpenVideoCodec,
    SubmitVideoCodec,
    PollVideoCodec,
    DrainVideoCodec,
    ImportVideoBuffer,
    ConvertLegacyShader,
};

enum class GraphicsTopologyVariant : std::uint32_t { HullInputCount, VertexAdjacency };
constexpr std::uint32_t VertexAdjacencyVariantKey = 0;

constexpr bool isDeviceOperation(std::uint32_t opcode) noexcept
{
    return (opcode & 0xffff0000u) == static_cast<std::uint32_t>(DeviceOperation::CreateDevice);
}

enum DeviceTransportFeature : std::uint64_t {
    TransportFeatureInlineRecording = 1ull<<0,
    TransportFeatureRecordingRanges = 1ull<<1,
    TransportFeatureInlineExecuteRecordings = 1ull<<2,
    TransportFeatureSharedQueueCompletion = 1ull<<3,
    TransportFeatureTypedViewRanges = 1ull<<4,
    TransportFeatureIndependentStencil = 1ull<<5,
    TransportFeatureMappedRetirement = 1ull<<6,
    TransportFeatureTriangleFan = 1ull<<7,
    TransportFeatureIndependentDevices = 1ull<<8,
    TransportFeatureDynamicRasterState = 1ull<<9,
    TransportFeatureSamplerCoordinates = 1ull<<10,
    TransportFeatureViewInstancing = 1ull<<11,
    TransportFeatureGuardBandPipeline = 1ull<<12,
    TransportFeatureRaytracing11 = 1ull<<13,
    TransportFeatureSharedFP16 = 1ull<<14,
    TransportFeatureSharedRGB10A2 = 1ull<<15,
    TransportFeatureDescriptorMetadata = 1ull<<16,
    TransportFeatureSamplerMetadata = 1ull<<17,
    TransportFeatureCustomBorder = 1ull<<18,
    TransportFeatureTessellationSOCompaction = 1ull<<19,
    TransportFeaturePatchTopology = 1ull<<20,
    TransportFeatureSamplerFeedback = 1ull<<21,
    TransportFeatureAtomic64 = 1ull<<22,
    TransportFeatureStreamOutputInstances = 1ull<<23,
    TransportFeatureGDeflate = 1ull<<24,
    TransportFeatureFixedDepthBias = 1ull<<25,
    TransportFeatureWritableMultisample = 1ull<<26,
    TransportFeatureLineExpansion = 1ull<<27,
    TransportFeatureLargeSamplerHeaps = 1ull<<28,
    TransportFeaturePackedBorder = 1ull<<29,
    TransportFeaturePackedBorderGate = 1ull<<30,
    TransportFeaturePointMipReduction = 1ull<<31,
    TransportFeatureUnclampedViews = 1ull<<32,
    TransportFeatureInterface102 = 1ull<<33,
    TransportFeatureInterface107 = 1ull<<34,
    TransportFeatureInterface110 = 1ull<<35,
    TransportFeatureIndexedStatistics = 1ull<<36,
    TransportFeatureIndirectIncrementingConstant = 1ull<<37,
    TransportFeatureTightAlignment = 1ull<<38,
    TransportFeatureWorkGraphs = 1ull<<39,
    TransportFeatureRaytracingAtomic64 = 1ull<<40,
    TransportFeatureExternalHeap = 1ull<<40,
    TransportFeatureForcedRasterCoverage = 1ull<<41,
    TransportFeatureRasterSamplePattern = 1ull<<42,
    TransportFeatureProjectedWireframe = 1ull<<43,
    TransportFeatureSampleBroadcast = 1ull<<44,
    TransportFeatureStructuredSrvViews = 1ull<<45,
    TransportFeatureStructuredSrvTriple = 1ull<<46,
    TransportFeatureAliasedGeometryRaster = 1ull<<47,
    TransportFeatureSparseResidency = 1ull<<48,
    TransportFeatureComposedGeometryRaster = 1ull<<49,
    TransportFeatureConservativeRaster = 1ull<<50,
    TransportFeatureLogicalVisibility = 1ull<<51,
    TransportFeatureLogicalOutputlessVisibility = 1ull<<52,
    TransportFeatureConservativeBroadcast = 1ull<<53,
    TransportFeatureConservativeDrawable = 1ull<<54,
    TransportFeatureConservativeStreamOutput = 1ull<<55,
    TransportFeatureConservativeBankedStreamOutput = 1ull<<56,
    TransportFeatureConservativeCapture = 1ull<<57,
    TransportFeatureConservativeReplay = 1ull<<58,
    TransportFeatureConservativeSidecar = 1ull<<59,
    TransportFeatureSharedAlpha8 = 1ull<<60,
    TransportFeatureCompactSparseDescriptors = 1ull<<61,
    TransportFeatureDeferredDescriptorMetadata = 1ull<<62,
    TransportFeatureVideoCodec = 1ull<<63,
};
enum DeviceExtendedTransportFeature : std::uint64_t {
    ExtendedTransportFeatureRasterInputProjection=1ull<<0,
    ExtendedTransportFeatureMeshStatisticsCapture=1ull<<1,
    ExtendedTransportFeatureGeometryStatisticsCapture=1ull<<2,
    ExtendedTransportFeatureStreamOutputCapture=1ull<<3,
    ExtendedTransportFeatureWriteCombineMapping=1ull<<4,
    ExtendedTransportFeatureMeshCullStatistics=1ull<<5,
    ExtendedTransportFeatureRayLibraryLinkage=1ull<<6,
    ExtendedTransportFeatureStateObjectRanges=1ull<<7,
    ExtendedTransportFeatureSystemMemory=1ull<<8,
    ExtendedTransportFeatureTessellationStatisticsCapture=1ull<<9,
    ExtendedTransportFeatureRayLocalMetadata=1ull<<10,
    ExtendedTransportFeatureNativeAllocation=1ull<<11,
    ExtendedTransportFeatureAtomicCopy32=1ull<<12,
    ExtendedTransportFeatureTiledPlacement=1ull<<13,
    ExtendedTransportFeatureSharedVideo=1ull<<14,
    ExtendedTransportFeatureFramebufferLogic=1ull<<15,
    ExtendedTransportFeatureNativeTexture=1ull<<16,
    ExtendedTransportFeatureMaskedDepthFragment=1ull<<17,
    ExtendedTransportFeatureVertexRasterDisabled=1ull<<18,
    ExtendedTransportFeatureRasterizedStreamOutputCapture=1ull<<19,
    ExtendedTransportFeatureListPrimitiveRestart=1ull<<20,
    ExtendedTransportFeatureWideStreamOutput=1ull<<21,
    ExtendedTransportFeatureTriangleAdjacencyProjection=1ull<<22,
    ExtendedTransportFeatureGeometryPatchProjection=1ull<<23,
    ExtendedTransportFeatureVertexFetch=1ull<<24,
    ExtendedTransportFeatureInstancedStreamOutputCapture=1ull<<25,
    ExtendedTransportFeatureCullDistanceStatistics=1ull<<26,
    ExtendedTransportFeatureGeometryClipStatistics=1ull<<27,
    ExtendedTransportFeatureTessellationPointOutput=1ull<<28,
    ExtendedTransportFeatureDomainStreamCapture=1ull<<29,
    ExtendedTransportFeatureAsyncRenderPipeline=1ull<<30,
    ExtendedTransportFeatureColorBlit=1ull<<31,
    ExtendedTransportFeatureNativeSamplerFiltering=1ull<<32,
    ExtendedTransportFeatureComputeLod=1ull<<33,
};
constexpr std::uint64_t hdvWireFeatures(std::uint64_t features)
{
    constexpr auto legacy = ExtendedTransportFeatureFramebufferLogic | ExtendedTransportFeatureNativeTexture;
    constexpr auto native = ExtendedTransportFeatureNativeSamplerFiltering | ExtendedTransportFeatureComputeLod;
    static_assert((legacy << 17) == native);
    return (features & ~(legacy | native)) | ((features & legacy) << 17) | ((features & native) >> 17);
}
constexpr std::uint64_t RequiredTransportFeatures=TransportFeatureInlineRecording|TransportFeatureRecordingRanges|
    TransportFeatureInlineExecuteRecordings|TransportFeatureSharedQueueCompletion|TransportFeatureMappedRetirement|
    TransportFeatureIndependentDevices|TransportFeatureTypedViewRanges|TransportFeatureSharedFP16|TransportFeatureSharedRGB10A2;
constexpr std::uint64_t RequiredExtendedTransportFeatures=ExtendedTransportFeatureWriteCombineMapping;
constexpr std::uint64_t RequiredMetalFeatures=RequiredTransportFeatures|
    TransportFeatureIndependentStencil|TransportFeatureIndexedStatistics|
    TransportFeatureTriangleFan|TransportFeatureDynamicRasterState|
    TransportFeatureDeferredDescriptorMetadata|TransportFeatureVideoCodec|TransportFeatureTessellationSOCompaction|
    TransportFeaturePatchTopology|TransportFeatureStreamOutputInstances|TransportFeatureFixedDepthBias|
    TransportFeatureStructuredSrvViews|TransportFeatureStructuredSrvTriple;
constexpr std::uint64_t RequiredExtendedMetalFeatures=RequiredExtendedTransportFeatures|
    ExtendedTransportFeatureRasterInputProjection|ExtendedTransportFeatureStateObjectRanges;
constexpr std::size_t mappedRetirementBatch = 7 * 64;


enum DescriptorHeapBackingFlags : std::uint32_t {
    DescriptorHeapCompactSparse=1u,
    DescriptorHeapDeferredMetadata=2u,
};

struct DescriptorHeapBackingWire {
    std::uint64_t companion;
    std::uint32_t flags,reserved;
};
static_assert(sizeof(DescriptorHeapBackingWire)==16);

inline constexpr std::uint64_t ExecuteAsync = 1;
inline constexpr std::size_t NativeSubmissionWindow = 64;

struct ExecuteRecordingWire {
    std::uint64_t remote,bytes;
};
static_assert(sizeof(ExecuteRecordingWire)==16);

struct TypedViewRangeWire {
    std::uint64_t buffer;
    std::uint32_t first,count;
};
static_assert(sizeof(TypedViewRangeWire)==16);

struct alignas(8) QueueCompletionWire {
    std::uint64_t completed,failed;
};
static_assert(sizeof(QueueCompletionWire)==16);

enum class ViewKind : std::uint32_t { ShaderResource, UnorderedAccess, RenderTarget, DepthStencil };

// The runtime has already validated the DDI description. Resource identities
// and expanded subresource ranges cross the split, never guest pointers.
struct ViewDescription {
    std::uint64_t resource, counter, firstElement, counterOffset;
    ViewKind kind;
    std::uint32_t dimension, format, components, flags;
    std::uint32_t elementCount, structureStride, firstMip, mipCount;
    std::uint32_t firstSlice, sliceCount, plane;
    float minLOD;
    std::uint32_t reserved;
};
static_assert(sizeof(ViewDescription) == 88);
constexpr std::uint32_t StructuredSrvTripleProjection=1u;
inline std::uint32_t structuredSrvTexelBytes(std::uint32_t stride) noexcept
{return stride%16==0?16u:stride%12==0?12u:stride%8==0?8u:4u;}
inline bool structuredSrvTriple(const ViewDescription &d) noexcept
{return d.kind==ViewKind::ShaderResource&&d.dimension==1&&!d.format&&!d.flags&&!d.counter&&
    d.structureStride&&structuredSrvTexelBytes(d.structureStride)==12;}
inline bool validViewProjection(const ViewDescription &d) noexcept
{return !d.reserved||(d.reserved==StructuredSrvTripleProjection&&structuredSrvTriple(d));}

inline float viewMinimumLOD(const ViewDescription &view) noexcept
{
    return static_cast<float>(std::round(std::max(0.0,double(view.minLOD)-view.firstMip)*256.0)/256.0);
}

struct DescriptorMipMetadata {
    float minLOD;
    std::uint32_t mipCount;
};
static_assert(sizeof(DescriptorMipMetadata)==8);
struct DescriptorSamplerMetadata {
    std::uint32_t flags,reserved;
};
static_assert(sizeof(DescriptorSamplerMetadata)==sizeof(DescriptorMipMetadata));
constexpr std::uint32_t DescriptorViewUNorm=1u<<16,DescriptorViewSNorm=1u<<17,DescriptorViewSampleShift=18;
struct DescriptorViewMetadata {
    DescriptorMipMetadata mip;
    std::uint32_t components,format;
};
struct DescriptorSparseViewMetadata {
    DescriptorViewMetadata view;
    std::uint64_t firstByte;
    std::uint32_t elementStride,firstMip,firstSlice,flags;
};
static_assert(sizeof(DescriptorSparseViewMetadata)==40);
constexpr std::uint32_t SparseViewResidentMap=1u,SparseViewPendingMap=2u;
inline bool extendedViewMetadataStride(std::uint64_t stride)
{
    return stride==sizeof(DescriptorViewMetadata)||stride==sizeof(DescriptorSparseViewMetadata);
}
struct NativeViewRecord {
    std::uint64_t view[3],residency[3],firstByte,elementStride;
};
static_assert(sizeof(NativeViewRecord)==64);
constexpr std::uint32_t DescriptorViewStructuredTriple=UINT32_MAX;
constexpr std::uint32_t DescriptorViewTypedTriple=UINT32_MAX-1;
inline bool bufferTripleMetadata(const ViewDescription &view,const std::uint64_t *record,DescriptorViewMetadata &metadata)
{
    if(view.kind!=ViewKind::ShaderResource||view.dimension!=1||!record[1])return false;
    if(view.reserved==StructuredSrvTripleProjection)metadata.format=DescriptorViewStructuredTriple;
    else if(view.format>=6&&view.format<=8&&!view.flags)metadata.format=DescriptorViewTypedTriple;
    else return false;
    metadata.mip.mipCount=static_cast<std::uint32_t>(record[2])/12;
    return true;
}
struct DescriptorMultisampleMetadata {
    std::uint32_t width,layout,height,layers;
};
struct DescriptorBorderMetadata {
    DescriptorSamplerMetadata sampler;
    float color[4];
};
static_assert(sizeof(DescriptorViewMetadata)==16&&sizeof(DescriptorBorderMetadata)==24);
static_assert(sizeof(DescriptorMultisampleMetadata)==sizeof(DescriptorViewMetadata));
struct DescriptorFeedbackSamplerMetadata {
    DescriptorBorderMetadata border;
    std::uint32_t filterAddress;
    float lodBias,minLOD,maxLOD;
};
static_assert(sizeof(DescriptorFeedbackSamplerMetadata)==40);
inline bool samplerBorderMetadataStride(std::uint64_t stride)
{
    return stride==sizeof(DescriptorBorderMetadata)||stride==sizeof(DescriptorFeedbackSamplerMetadata);
}
inline std::uint32_t samplerFeedbackFilterAddress(std::uint32_t filter,std::uint32_t u,std::uint32_t v,std::uint32_t anisotropy,bool unnormalized)
{
    return (filter&0x1ffu)|((u&7u)<<9)|((v&7u)<<12)|((anisotropy&31u)<<15)|(unnormalized?1u<<20:0);
}
constexpr std::uint32_t DescriptorMetadataViews=1u,DescriptorMetadataSamplers=2u,DescriptorMetadataBorder=4u,DescriptorMetadataFeedback=8u,DescriptorMetadataViewRouting=32u,DescriptorMetadataAtomic64=64u,DescriptorMetadataStreamOutputInstances=128u,DescriptorMetadataWritableMultisample=256u,DescriptorMetadataPackedBorder=512u,DescriptorMetadataPackedStaticBorder=1024u,DescriptorMetadataPointMipReduction=2048u,DescriptorMetadataUnclampedViews=4096u;
constexpr std::uint32_t SamplerMetadataPointMip=1u,SamplerMetadataCustomBorder=2u,SamplerMetadataWhiteBorder=4u,SamplerMetadataUintBorder=8u,SamplerMetadataPackedOpaqueBlack=16u,SamplerMetadataPointMipReduction=32u,SamplerMetadataComparisonBorder=64u,SamplerMetadataReductionBorder=128u;
constexpr std::uint32_t SamplerMetadataEdgeReduction=1u<<12,SamplerMetadataUnclampedMip=1u<<13;
constexpr std::uint32_t SamplerMetadataComparisonShift=8u;
constexpr std::uint32_t DescriptorMetadataSparse=16u;
constexpr std::uint32_t DescriptorMetadataStructuredTriple=8192u,DescriptorMetadataRayLocal=16384u;
constexpr std::uint32_t descriptorMetadataSpace=UINT32_MAX-2,samplerCompanionSpace=UINT32_MAX-3,viewRoutingSpace=UINT32_MAX-7,atomic64LockSpace=UINT32_MAX-8,streamOutputInstanceSpace=UINT32_MAX-9,fixedDepthBiasSpace=UINT32_MAX-10,lineRasterSpace=UINT32_MAX-11;
constexpr std::uint32_t sparseCompanionSpace=UINT32_MAX-5,sparseRootSpace=UINT32_MAX-6;
constexpr std::uint32_t workGraphRecordSpace=UINT32_MAX-12;
constexpr std::uint32_t samplerCompanionRange=2048,samplerMetadataHeaderBytes=8;
constexpr std::uint32_t sparseCompanionRange=1000000;
inline constexpr std::uint32_t samplerMetadataHeaderSize(bool pointReduction)
{
    return pointReduction?16u:samplerMetadataHeaderBytes;
}
inline constexpr std::uint64_t unclampedViewOffset(std::uint64_t count,std::uint32_t stride,bool metadataRecords)
{
    const auto bytes=count*(24u+stride+(metadataRecords?24u:0u));
    return bytes+(24u-bytes%24u)%24u;
}
inline constexpr std::uint64_t sparseViewCompanionOffset(std::uint64_t count,std::uint32_t stride,bool metadataRecords,bool unclamped)
{
    return unclampedViewOffset(count,stride,metadataRecords)+(unclamped?count*24u:0u);
}
inline constexpr bool pointMipAnisotropicFilter(std::uint32_t filter)
{
    return (filter&0x7fu)==0x54u&&filter<=0x1d4u;
}
inline constexpr bool pointMipReductionFilter(std::uint32_t filter)
{
    return filter==0x154u||filter==0x1d4u;
}
constexpr std::uint32_t directViewMetadataRegister=64,directSamplerMetadataRegister=65;
constexpr std::uint32_t packedBorderCompanionRegisterBase=directSamplerMetadataRegister+1;
constexpr std::uint32_t localDescriptorMetadataRegisterBase=2*packedBorderCompanionRegisterBase;
constexpr std::uint32_t packedStaticSamplerSpace=UINT32_MAX-12,logicalVisibilitySpace=UINT32_MAX-13,conservativeRecordSpace=UINT32_MAX-14;
inline bool staticPackedOpaqueBlack(std::uint32_t filter,std::uint32_t u,std::uint32_t v,std::uint32_t w,
    std::uint32_t border,std::uint32_t flags)
{
    return (filter&0x180u)!=0x80u&&(u==4||v==4||w==4)&&border==1&&!(flags&1u);
}
constexpr std::uint32_t directViewMetadataArgument=UINT32_MAX,directSamplerMetadataArgument=UINT32_MAX-1;
constexpr std::uint32_t directDescriptorMetadataBinding=UINT32_MAX-4;

struct RaytracingGeometryWire {
    std::uint32_t type,flags;
    union {
        struct {
            std::uint64_t transform;
            std::uint32_t indexFormat,vertexFormat,indexCount,vertexCount;
            std::uint64_t indexAddress,vertexAddress,vertexStride;
        } triangles;
        struct {
            std::uint64_t count,address,stride;
        } aabbs;
    };
};
static_assert(sizeof(RaytracingGeometryWire)==56);
struct RaytracingInputsWire {
    std::uint32_t type,flags,count,reserved;
};
static_assert(sizeof(RaytracingInputsWire)==16);
struct RaytracingPrebuildWire {
    std::uint64_t resultBytes,scratchBytes,updateScratchBytes;
};
static_assert(sizeof(RaytracingPrebuildWire)==24);

struct AttachmentDescriptor {
    std::uint64_t view, resource;
    std::uint16_t flags;
};
constexpr std::size_t attachmentDescriptorBytes = 18;

struct VertexElementWire {
    std::uint32_t slot, offset, format, classification, stepRate, inputRegister;
};
struct BlendTargetWire {
    std::uint32_t enabled, logicEnabled, src, dst, operation, srcAlpha, dstAlpha,
        alphaOperation, logicOp, writeMask;
};
struct BlendWire {
    std::uint32_t alphaToCoverage, independent;
    BlendTargetWire targets[8];
};
struct StencilFaceWire {
    std::uint32_t fail, depthFail, pass, comparison;
};
struct DepthStencilWire {
    std::uint32_t depthEnable, depthWrite, depthFunc, stencilEnable, frontEnable, backEnable,
        readMask, writeMask, depthBounds;
    StencilFaceWire front, back;
};
constexpr std::uint32_t pairedStencilMask(std::uint8_t front,std::uint8_t back) noexcept
{
    return front==back?front:0x10000u|std::uint32_t(front)|(std::uint32_t(back)<<8);
}
constexpr std::uint8_t backStencilMask(std::uint32_t mask) noexcept
{
    return static_cast<std::uint8_t>(mask&0x10000u?mask>>8:mask);
}
constexpr bool validStencilMask(std::uint32_t mask) noexcept
{
    return mask<=0xffu || (mask>=0x10000u&&mask<=0x1ffffu);
}
struct RasterizerWire {
    std::uint32_t fillMode, cullMode, frontCCW;
    std::int32_t depthBias;
    float biasClamp, slopeBias;
    std::uint32_t depthClip, scissor, multisample, antialiasedLine, forcedSamples, conservative;
};
// The WDK supplies stream-output declarations as register + component masks,
// rather than the API's semantic strings. Preserve its actual output signature
// so the host can resolve the declarations against converter reflection.
struct StreamOutputEntryWire {
    std::uint32_t stream,slot,reg,mask;
};
struct ShaderOutputWire {
    std::uint32_t systemValue,reg,mask,stream;
};
constexpr std::uint32_t VertexInputSlots = 32;
constexpr std::uint32_t VertexInputElements = 32;
struct StreamOutputWire {
    static constexpr std::uint32_t nativeEntries=31,maxEntries=4*128;
    struct CaptureEntry { std::uint8_t stream,slot,reg,mask; };
    std::uint32_t count,strideCount,rasterizedStream,signatureCount;
    std::uint32_t strides[4];
    StreamOutputEntryWire entries[nativeEntries];
    ShaderOutputWire signature[128];
    static_assert(maxEntries*sizeof(CaptureEntry)==sizeof(signature));
    bool wide() const {return count>nativeEntries;}
    bool validCounts() const
    {
        return count<=maxEntries&&strideCount<=4&&signatureCount<=(wide()?0u:128u);
    }
    StreamOutputEntryWire entry(std::uint32_t i) const
    {
        if(!wide())return entries[i];
        CaptureEntry e;
        std::memcpy(&e,reinterpret_cast<const std::byte *>(signature)+i*sizeof(e),sizeof(e));
        return {e.stream,e.slot,e.reg==UINT8_MAX?UINT32_MAX:e.reg,e.mask};
    }
    void setCaptureEntry(std::uint32_t i,CaptureEntry e)
    {
        std::memcpy(reinterpret_cast<std::byte *>(signature)+i*sizeof(e),&e,sizeof(e));
    }
    bool requiresCapture() const
    {
        return wide()||std::any_of(entries,entries+count,[](const auto &e){return e.reg==UINT32_MAX;});
    }
};
static_assert(sizeof(StreamOutputWire)==2576);
struct StreamOutputCaptureLayout {
    std::uint32_t payloadBytes[4]{},payloadOffsets[4]{},slotStreams[4]{UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX};
    std::uint32_t skippedWords[4][4]{};
    std::uint32_t stride=0;
};
constexpr std::array<std::uint8_t,7> geometryPatchInputPrimitives{0,1,2,3,6,0,7};
inline bool streamOutputCaptureLayout(const StreamOutputWire &wire,StreamOutputCaptureLayout &layout)
{
    layout={};
    if(!wire.count||!wire.validCounts()||
        (wire.rasterizedStream>=4&&wire.rasterizedStream!=UINT32_MAX))return false;
    std::uint32_t streamEntries[4]{},components=0;
    for(std::uint32_t i=0;i<wire.count;++i){
        const auto entry=wire.entry(i);
        if(entry.stream>=4||entry.slot>=wire.strideCount||!entry.mask||entry.mask>15||
            ++streamEntries[entry.stream]>128||(entry.reg!=UINT32_MAX&&entry.reg>=32)||
            (entry.reg==UINT32_MAX&&(entry.mask&(entry.mask+1)))||
            (layout.slotStreams[entry.slot]!=UINT32_MAX&&layout.slotStreams[entry.slot]!=entry.stream))return false;
        layout.slotStreams[entry.slot]=entry.stream;
        for(unsigned c=0;c<4;++c)if(entry.mask&(1u<<c)){
            const auto word=layout.payloadBytes[entry.slot]/4;
            if(word>=128||(entry.reg!=UINT32_MAX&&++components>128))return false;
            if(entry.reg==UINT32_MAX)layout.skippedWords[entry.slot][word/32]|=1u<<(word%32);
            layout.payloadBytes[entry.slot]+=4;
        }
    }
    layout.stride=4;
    for(unsigned slot=0;slot<4;++slot){
        if(layout.payloadBytes[slot]>wire.strides[slot])return false;
        layout.payloadOffsets[slot]=layout.stride;
        layout.stride+=layout.payloadBytes[slot];
    }
    return true;
}
struct GraphicsPipelineDescription {
    std::uint64_t root, vertex, fragment, geometry, hull, domain, mesh, amplification;
    std::uint32_t topology, stripCut, sampleCount, sampleQuality, sampleMask, colorCount;
    std::uint32_t colorFormats[8], depthFormat, elementCount;
    BlendWire blend;
    DepthStencilWire depth;
    RasterizerWire raster;
    VertexElementWire elements[VertexInputElements];
    StreamOutputWire streamOutput;
    // Genuine WDK pixel output register mask; high bit marks a known
    // signature.
    std::uint32_t fragmentOutputMask;
    alignas(std::uint64_t) std::uint32_t pipelineFlags;
    std::uint32_t floatDepthBias;
};
struct RasterReplayWire {
    std::uint64_t vertex;
    std::uint32_t elementCount,recordStride;
    VertexElementWire elements[VertexInputElements];
};
struct RasterReplayPipelineWire { GraphicsPipelineDescription description; RasterReplayWire replay; };
struct GuardBandPipelineWire { GraphicsPipelineDescription description; std::uint64_t alternateVertex; };
static_assert(sizeof(GuardBandPipelineWire)==sizeof(GraphicsPipelineDescription)+8);
constexpr std::uint32_t MaxViewInstances=4;
struct ViewInstanceLocationWire { std::uint32_t viewport,layer; };
struct ViewInstancingWire {
    std::uint32_t count,flags;
    ViewInstanceLocationWire locations[MaxViewInstances];
};
struct ViewInstancedPipelineWire {
    ViewInstancingWire views;
    std::uint64_t pipelines[MaxViewInstances];
};
inline bool validViewInstancing(const ViewInstancingWire &v) noexcept
{
    if(v.count>MaxViewInstances||(v.flags&~1u)||(!v.count&&v.flags))return false;
    for(std::uint32_t i=v.count;i<MaxViewInstances;++i)
        if(v.locations[i].viewport||v.locations[i].layer)return false;
    return true;
}
constexpr std::uint32_t DynamicDepthBias=4u,DynamicIndexStripCut=8u,NativeLineExpansion=16u,NativeForcedRasterCoverage=32u,
    NativeRasterSampleFrequency=64u,NativeRasterSamplePattern=128u,NativeSampleBroadcast=256u,NativeAliasedGeometryRaster=512u,NativeComposedGeometryRaster=1024u,NativeConservativeRaster=2048u,NativeSyntheticPixel=4096u,NativeConservativeNoRaster=8192u,NativeLogicalVisibility=16384u,NativeConservativeDrawable=32768u,NativeConservativeStreamOutput=65536u,NativeConservativeCapture=131072u,NativeConservativeReplay=262144u,NativeConservativeSidecar=524288u,NativeRasterInputProjection=1048576u;
constexpr std::uint32_t NativeVertexPassthroughGeometry=1u<<21,NativeFramebufferLogic=1u<<22,NativeVertexRasterDisabled=1u<<23;
constexpr std::uint32_t NativeListPrimitiveRestart=1u<<24;
constexpr std::uint32_t NativeGeometryPatchProjection=1u<<25;
constexpr std::uint32_t NativeVertexFetch=1u<<26,NativeVertexFetchPair=1u<<27;
constexpr std::uint32_t NativeCullDistanceGeometry=1u<<28;
constexpr std::uint32_t NativeTessellationPointOutput=1u<<29;
constexpr std::uint32_t NativeAsyncRenderPipeline=1u<<1;
constexpr std::array<std::uint32_t,2> vertexFetchSpaces{UINT32_MAX-12,UINT32_MAX-3};
inline std::uint32_t vertexFetchCount(const GraphicsPipelineDescription &d) noexcept
{
    return (d.pipelineFlags&NativeVertexFetchPair)?2u:(d.pipelineFlags&NativeVertexFetch)?1u:0u;
}
inline bool validVertexFetch(const GraphicsPipelineDescription &d) noexcept
{
    const auto count=vertexFetchCount(d);
    if(!count)return true;
    if(!(d.pipelineFlags&NativeVertexFetch)||!d.vertex||d.mesh||d.amplification||d.elementCount!=VertexInputElements)return false;
    for(std::uint32_t i=0;i<count;++i){
        const auto &element=d.elements[VertexInputElements-1-i];
        if(element.slot>=VertexInputSlots||element.inputRegister>=VertexInputElements||element.classification>1||
            (count>1&&element.classification))return false;
    }
    return true;
}
inline bool requiresPatchStreamCapture(const GraphicsPipelineDescription &d) noexcept
{
    return (d.pipelineFlags&NativeGeometryPatchProjection)&&d.streamOutput.count&&d.streamOutput.rasterizedStream==UINT32_MAX;
}
inline bool usesDomainStreamCapture(const GraphicsPipelineDescription &d) noexcept
{
    return d.hull&&d.domain&&d.geometry&&d.topology==4&&d.streamOutput.wide()&&
        d.streamOutput.rasterizedStream==UINT32_MAX&&!(d.pipelineFlags&NativeGeometryPatchProjection);
}
constexpr std::uint32_t framebufferFetchSpace=UINT32_MAX-15;
constexpr std::uint32_t NativeViewMapping=1u<<31,NativeViewShaderRouting=1u<<30;
inline bool compatibleViewPipelines(const GraphicsPipelineDescription &first,const GraphicsPipelineDescription &next) noexcept
{
    constexpr auto offset=offsetof(GraphicsPipelineDescription,topology);
    return !std::memcmp(reinterpret_cast<const std::byte *>(&first)+offset,reinterpret_cast<const std::byte *>(&next)+offset,
                        sizeof(GraphicsPipelineDescription)-offset);
}
constexpr std::size_t compactGraphicsPipelineBytes=offsetof(GraphicsPipelineDescription,pipelineFlags);
static_assert(sizeof(GraphicsPipelineDescription)==compactGraphicsPipelineBytes+8);
constexpr std::uint32_t projectedRasterSamples=16u,projectedNativeSampleGroup=8u;
constexpr std::uint32_t rasterViewportCount=16u,projectedRasterPatternRow=2u*rasterViewportCount;
inline constexpr std::int8_t standardRasterSampleOffsets1[1][2]={{0,0}};
inline constexpr std::int8_t standardRasterSampleOffsets4[4][2]={{-2,-6},{6,-2},{-6,2},{2,6}};
inline constexpr std::int8_t standardRasterSampleOffsets8[8][2]={{1,-3},{-1,3},{5,1},{-3,-5},{-5,5},{-7,-1},{3,7},{7,-7}};
inline constexpr std::int8_t projectedRasterSampleOffsets[projectedRasterSamples][2]={
    {1,1},{-1,-3},{-3,2},{4,-1},{-5,-2},{2,5},{5,3},{3,-5},
    {-2,6},{0,-7},{-4,-6},{-6,4},{-8,0},{7,-4},{6,7},{-7,-8}
};
// Official DXIL PSVRuntimeInfo0::GSInfo::OutputTopology is the second
// DWORD after the runtime-info-size DWORD in the complete PSV0 part.
// Converter reflection exposes input topology but not output topology.
inline std::uint32_t geometryOutputVertices(const std::uint8_t *dxil,std::size_t length)
{
    auto read=[&](std::size_t at){std::uint32_t n=0;std::memcpy(&n,dxil+at,4);return n;};
    if(length<32||read(0)!=0x43425844||read(24)!=length||read(28)>(length-32)/4)return 0;
    for(std::uint32_t i=0;i<read(28);++i){
        const auto offset=read(32+4*i);
        if(offset>length-8)return 0;
        if(read(offset)!=0x30565350)continue; // PSV0
        const auto bytes=read(offset+4);
        if(bytes<16||bytes>length-offset-8||read(offset+8)<12||read(offset+8)>bytes-4)return 0;
        switch(read(offset+16)){
        case 1:return 1; // point list
        case 3:return 2; // line strip
        case 5:return 3; // triangle strip
        default:return 0;
        }
    }
    return 0;
}

inline bool maskedDepthRaster(const GraphicsPipelineDescription &d) noexcept
{
    if(!d.sampleCount||!d.depthFormat||(!d.depth.depthEnable&&!d.depth.stencilEnable))return false;
    const auto active=d.sampleCount>=32?UINT32_MAX:(1u<<d.sampleCount)-1u;
    return (d.sampleMask&active)!=active;
}
inline bool usesSyntheticRasterGeometry(const GraphicsPipelineDescription &d) noexcept
{return d.geometry&&((d.pipelineFlags&(NativeRasterInputProjection|NativeVertexPassthroughGeometry))||
    ((d.pipelineFlags&(NativeLineExpansion|NativeForcedRasterCoverage|NativeConservativeRaster))&&
    !(d.pipelineFlags&(NativeAliasedGeometryRaster|NativeComposedGeometryRaster))));}
inline bool projectedForcedRaster(const GraphicsPipelineDescription &d,bool dynamicPattern) noexcept
{return d.sampleCount==1u&&(d.raster.forcedSamples==projectedRasterSamples||
    (dynamicPattern&&d.colorCount&&(d.raster.forcedSamples==4u||d.raster.forcedSamples==8u)));}
inline bool projectedConservativeTIR(const GraphicsPipelineDescription &d) noexcept
{return d.raster.conservative&&d.sampleCount==1u&&
    (d.raster.forcedSamples==4u||d.raster.forcedSamples==8u||d.raster.forcedSamples==projectedRasterSamples)&&
    !d.depthFormat&&!d.depth.depthEnable&&!d.depth.stencilEnable&&!d.depth.frontEnable&&!d.depth.backEnable&&!d.depth.depthBounds;}
inline bool projectedOutputlessRaster(const GraphicsPipelineDescription &d) noexcept
{return !d.raster.forcedSamples&&d.sampleCount==projectedRasterSamples&&!d.colorCount&&!d.depthFormat;}
inline bool projectedConservativeOutputlessRaster(const GraphicsPipelineDescription &d) noexcept
{return d.raster.conservative&&projectedOutputlessRaster(d)&&!d.depth.depthEnable&&!d.depth.stencilEnable&&
    !d.depth.frontEnable&&!d.depth.backEnable&&!d.depth.depthBounds;}
inline bool singleSampleOutputlessOverride(const GraphicsPipelineDescription &d) noexcept
{return d.raster.forcedSamples==1u&&d.sampleCount>1u&&!d.colorCount&&!d.depthFormat;}
inline bool singleSampleBroadcastRaster(const GraphicsPipelineDescription &d) noexcept
{return d.raster.forcedSamples==1u&&d.sampleCount>1u&&d.colorCount&&!d.depthFormat;}
inline bool conservativeSampleBroadcastRaster(const GraphicsPipelineDescription &d) noexcept
{return d.raster.conservative&&singleSampleBroadcastRaster(d)&&!d.depth.depthEnable&&!d.depth.stencilEnable&&
    !d.depth.frontEnable&&!d.depth.backEnable&&!d.depth.depthBounds;}
inline bool validGraphicsPipelineFlags(const GraphicsPipelineDescription &d) noexcept
{
    const bool projected=(d.pipelineFlags&NativeForcedRasterCoverage)!=0;
    const bool conservative=(d.pipelineFlags&NativeConservativeRaster)!=0;
    const bool broadcast=(d.pipelineFlags&NativeSampleBroadcast)!=0;
    const bool conservativeBroadcast=broadcast&&conservative&&conservativeSampleBroadcastRaster(d);
    const bool aliasedGeometry=(d.pipelineFlags&NativeAliasedGeometryRaster)!=0;
    const bool composedGeometry=(d.pipelineFlags&NativeComposedGeometryRaster)!=0;
    const bool perSample=(d.pipelineFlags&NativeRasterSampleFrequency)!=0;
    const bool outputless=projectedOutputlessRaster(d);
    const bool forced=projectedForcedRaster(d,(d.pipelineFlags&NativeRasterSamplePattern)!=0)||(conservative&&projectedConservativeTIR(d));
    const bool expanded=(d.pipelineFlags&NativeLineExpansion)!=0;
    const bool projectedAlpha=expanded&&d.raster.antialiasedLine&&!d.raster.multisample&&!perSample&&d.geometry;
    constexpr std::uint32_t pipelineFlags=DynamicDepthBias|DynamicIndexStripCut|NativeLineExpansion|NativeForcedRasterCoverage|
        NativeRasterSampleFrequency|NativeRasterSamplePattern|NativeSampleBroadcast|NativeAliasedGeometryRaster|NativeComposedGeometryRaster|NativeConservativeRaster|NativeSyntheticPixel|NativeConservativeNoRaster|NativeLogicalVisibility|NativeConservativeDrawable|NativeConservativeStreamOutput|NativeConservativeCapture|NativeConservativeReplay|NativeConservativeSidecar|NativeViewMapping|NativeViewShaderRouting|NativeRasterInputProjection|NativeVertexPassthroughGeometry|NativeFramebufferLogic|NativeVertexRasterDisabled|NativeListPrimitiveRestart|NativeGeometryPatchProjection|NativeVertexFetch|NativeVertexFetchPair|NativeCullDistanceGeometry|NativeTessellationPointOutput;
    static_assert(!(pipelineFlags&NativeAsyncRenderPipeline));
    return !(d.pipelineFlags&~(pipelineFlags|NativeAsyncRenderPipeline))&&d.floatDepthBias<=1u&&
        validVertexFetch(d)&&
        (!(d.pipelineFlags&NativeTessellationPointOutput)||(d.vertex&&d.geometry&&d.domain&&d.hull&&d.topology==4&&
            d.streamOutput.count&&(d.streamOutput.count<=StreamOutputWire::nativeEntries||usesDomainStreamCapture(d))&&!d.mesh&&!d.amplification))&&
        (!(d.pipelineFlags&NativeCullDistanceGeometry)||(d.vertex&&d.geometry&&!d.mesh&&!d.amplification&&
            !d.streamOutput.count&&!usesSyntheticRasterGeometry(d)&&!(d.pipelineFlags&NativeGeometryPatchProjection)))&&
        (!(d.pipelineFlags&NativeGeometryPatchProjection)||(d.vertex&&d.geometry&&d.hull&&d.domain&&!d.mesh&&!d.amplification&&d.topology==4))&&
        (!(d.pipelineFlags&NativeListPrimitiveRestart)||(!d.mesh&&!d.hull&&!d.domain))&&
        (!(d.pipelineFlags&NativeFramebufferLogic)||(d.fragment&&d.colorCount&&d.sampleCount==1))&&
        (!(d.pipelineFlags&NativeVertexPassthroughGeometry)||(d.vertex&&d.geometry&&!d.hull&&!d.domain&&!d.mesh&&
            !d.amplification&&(d.topology==2||d.topology==3||(d.topology==1&&d.streamOutput.requiresCapture()))))&&
        (!(d.pipelineFlags&NativeRasterInputProjection)||(d.vertex&&d.geometry&&d.fragment&&!d.hull&&!d.domain&&!d.mesh&&
            !d.amplification&&!d.streamOutput.count&&(d.topology==2||d.topology==3)&&
            !(d.pipelineFlags&(NativeLineExpansion|NativeForcedRasterCoverage|NativeConservativeRaster))))&&
        (!(d.pipelineFlags&NativeViewShaderRouting)||(d.pipelineFlags&NativeViewMapping))&&
        (!perSample||(projected&&outputless))&&
        (!aliasedGeometry||(projected&&d.geometry&&!expanded&&!perSample&&!d.raster.multisample&&!d.raster.antialiasedLine))&&
        (!composedGeometry||((projected||conservative)&&d.geometry&&!expanded&&!aliasedGeometry))&&
        (!(d.pipelineFlags&NativeVertexRasterDisabled)||(d.vertex&&!d.fragment&&!d.geometry&&!d.hull&&!d.domain&&
            !d.mesh&&!d.amplification&&!d.streamOutput.count&&!d.depth.depthEnable&&!d.depth.stencilEnable))&&
        (!(d.pipelineFlags&NativeSyntheticPixel)||(d.fragment&&(conservative||maskedDepthRaster(d))))&&
        (!(d.pipelineFlags&NativeConservativeNoRaster)||(!conservative&&d.raster.conservative&&
            ((!d.fragment&&!d.depth.depthEnable&&!d.depth.stencilEnable)||
             (d.streamOutput.count&&d.streamOutput.rasterizedStream==UINT32_MAX))))&&
        (!conservative||(d.raster.conservative&&d.geometry&&(!projected||((projectedConservativeTIR(d)||projectedConservativeOutputlessRaster(d))&&(d.pipelineFlags&NativeRasterSamplePattern)))&&!expanded&&!aliasedGeometry&&
            (!broadcast||(conservativeBroadcast&&(d.pipelineFlags&NativeRasterSamplePattern)&&(d.pipelineFlags&NativeLogicalVisibility)))&&
            (!(d.pipelineFlags&NativeViewMapping)||(d.pipelineFlags&NativeViewShaderRouting))))&&
        (!(d.pipelineFlags&NativeConservativeDrawable)||conservative)&&
        (!(d.pipelineFlags&NativeConservativeStreamOutput)||(conservative&&d.streamOutput.count&&!perSample))&&
        (!(d.pipelineFlags&NativeConservativeCapture)||(conservative&&(d.pipelineFlags&NativeConservativeStreamOutput)&&
            d.streamOutput.strideCount==1&&d.streamOutput.rasterizedStream==((d.pipelineFlags&NativeConservativeReplay)?UINT32_MAX:0)&&
            !d.hull&&!d.domain&&!(d.pipelineFlags&NativeComposedGeometryRaster)))&&
        (!(d.pipelineFlags&NativeConservativeReplay)||((d.pipelineFlags&NativeConservativeCapture)&&!(d.pipelineFlags&NativeLogicalVisibility)))&&
        (!(d.pipelineFlags&NativeConservativeSidecar)||((d.pipelineFlags&NativeConservativeReplay)&&d.streamOutput.strides[0]==4))&&
        (!conservative||!d.streamOutput.count||(d.pipelineFlags&NativeConservativeStreamOutput))&&
        (!(d.pipelineFlags&NativeLogicalVisibility)||conservativeBroadcast||(projected&&conservative&&!perSample&&
            (projectedConservativeTIR(d)||projectedConservativeOutputlessRaster(d))))&&
        (!(d.pipelineFlags&NativeRasterSamplePattern)||projected||conservativeBroadcast)&&
        (!broadcast||(!projected&&singleSampleBroadcastRaster(d)))&&
        (!projected||((!(d.pipelineFlags&NativeViewMapping)||(conservative&&(d.pipelineFlags&NativeViewShaderRouting)))&&(forced||outputless)&&(!expanded||projectedAlpha)));
}
inline std::uint32_t rasterSampleCount(const GraphicsPipelineDescription &d) noexcept
{return d.raster.forcedSamples?d.raster.forcedSamples:d.sampleCount;}
inline std::uint32_t nativeRasterSampleCount(const GraphicsPipelineDescription &d,std::uint32_t attachmentSamples=0) noexcept
{
    if(attachmentSamples&&!d.raster.forcedSamples&&!(d.pipelineFlags&NativeForcedRasterCoverage))return attachmentSamples;
    if(d.pipelineFlags&NativeSampleBroadcast)return d.sampleCount;
    if(!(d.pipelineFlags&NativeForcedRasterCoverage))return rasterSampleCount(d);
    return d.pipelineFlags&NativeRasterSampleFrequency?projectedNativeSampleGroup:1u;
}
inline std::uint32_t nativeOutputSampleCount(const GraphicsPipelineDescription &d) noexcept
{
    return (singleSampleOutputlessOverride(d)||
        ((d.pipelineFlags&NativeForcedRasterCoverage)&&projectedOutputlessRaster(d)))?nativeRasterSampleCount(d):d.sampleCount;
}
inline float rasterDepthBias(const GraphicsPipelineDescription &d) noexcept
{
    if(!d.floatDepthBias)return static_cast<float>(d.raster.depthBias);
    float result;std::memcpy(&result,&d.raster.depthBias,sizeof(result));return result;
}
inline bool dualSourceBlendTarget(const BlendTargetWire &t) noexcept {
    const auto second=[](std::uint32_t f){return (f&~3u)==16u;};
    return t.enabled&&(second(t.src)||second(t.dst)||second(t.srcAlpha)||second(t.dstAlpha));
}
inline bool validDualSourceTargets(const GraphicsPipelineDescription &d) noexcept {
    const auto dual=dualSourceBlendTarget(d.blend.targets[0]);
    if(d.blend.independent){
        for(unsigned i=1;i<8;++i)
            if(dualSourceBlendTarget(d.blend.targets[i])||(dual&&d.blend.targets[i].enabled))return false;
    }
    if(!dual)return true;
    // D3D source 1 is not a second native attachment. Additional formats
    // are permitted only where the shader has no bound output register.
    const bool known=(d.fragmentOutputMask&0x80000000u)!=0;
    for(unsigned i=1;i<d.colorCount&&i<8;++i)
        if(d.colorFormats[i]&&((known&&(d.fragmentOutputMask&(1u<<i)))||(!known&&i==1)))return false;
    return true;
}

struct LegacyShaderSignatureWire {
    std::uint32_t systemValue, reg;
    std::uint8_t mask, stream;
    std::uint16_t reserved;
    std::uint32_t componentType, minPrecision;
};
static_assert(sizeof(LegacyShaderSignatureWire) == 20);

enum class ShaderStage : std::uint32_t {
    Vertex, Fragment, Compute, Geometry, Hull, Domain, Mesh, Amplification,
};
constexpr std::uint32_t PipelineStatisticsFields=14;
constexpr std::uint32_t LegacyPipelineStatisticsFields=11;
// The query-only root UAV includes four independent actual geometry
// output primitive counters, separate from the fourteen D3D12 fields.
constexpr std::uint32_t QueryStreamOutputOffset=PipelineStatisticsFields*8;
constexpr std::uint32_t QueryStreamOutputFields=4;
constexpr std::uint32_t QueryCaptureHeaderOffset=QueryStreamOutputOffset+QueryStreamOutputFields*8;
constexpr std::uint32_t QueryCaptureSinkOffset=QueryCaptureHeaderOffset+16;
constexpr std::uint32_t QueryCaptureDataOffset=QueryCaptureSinkOffset+16;
constexpr std::uint32_t FragmentOmitDepth=1;
constexpr std::uint32_t FragmentOmitStencil=2;
constexpr std::uint32_t FragmentOmitMask=FragmentOmitDepth|FragmentOmitStencil;
constexpr std::uint32_t QueryVariantCapturesPosition=1;
constexpr std::uint32_t QueryVariantStreamPrimitiveShift=1;
constexpr std::uint32_t QueryVariantStreamPrimitiveMask=3u<<QueryVariantStreamPrimitiveShift;
constexpr std::uint32_t QueryVariantMeshPrimitiveCounts=1u<<3;
constexpr std::uint32_t QueryVariantMeshNoCull=1u<<4;
constexpr std::uint32_t QueryVariantLogicalVisibility=1u<<5;
constexpr std::uint32_t QueryVariantIndexedCapture=1u<<6;
constexpr std::uint32_t QueryVariantMeshCapture=1u<<7;
constexpr std::uint32_t QueryVariantMeshCullCapture=1u<<9;
constexpr std::uint32_t QueryVariantAmplificationBound=1u<<8;
constexpr std::uint32_t QueryVariantAmplificationCountShift=9;
constexpr std::uint32_t QueryVariantAmplificationCountMask=0xfffffe00u;
constexpr std::uint32_t QueryVariantGeometryMaximumShift=9;
constexpr std::uint32_t QueryVariantGeometryMaximumMask=0x7ffu<<QueryVariantGeometryMaximumShift;
constexpr std::uint32_t QueryVariantGeometryPositionShift=20;
constexpr std::uint32_t QueryVariantGeometryPositionMask=0xfu<<QueryVariantGeometryPositionShift;
constexpr std::uint32_t QueryVariantGeometryClipShift=24;
constexpr std::uint32_t QueryVariantGeometryClipMask=0xfu<<QueryVariantGeometryClipShift;
constexpr std::uint32_t QueryGeometryMaxClipDistances=8;
constexpr std::uint32_t MeshDispatchMaximumGroups=1u<<22;
constexpr std::uint32_t QueryMeshRecordHeaderBytes=16;
constexpr std::uint32_t QueryMeshVertexBytes=16;
constexpr std::uint32_t QueryMeshPrimitiveBytes=12;
constexpr std::uint32_t QueryMeshCullPrimitiveBytes=16;
constexpr std::uint32_t QueryGeometryRecordStride=(QueryMeshRecordHeaderBytes+3*QueryMeshVertexBytes+QueryMeshPrimitiveBytes+15)&~15u;
constexpr std::uint32_t queryGeometryRecordStride(std::uint32_t clips)
{return QueryGeometryRecordStride+clips*QueryMeshVertexBytes;}

// Value-only projection of the WDK's already parsed root signature. All
// enum fields use public D3D12 values. Ranges follow the parameter array,
// followed by static sampler descriptions (52 bytes each).
struct RootSignatureHeader {
    std::uint32_t parameterCount, rangeCount, samplerCount, flags;
};
struct RootParameterWire {
    std::uint32_t type, visibility, firstRange, rangeCount;
    std::uint32_t shaderRegister, registerSpace, constants, flags;
};
struct RootRangeWire {
    std::uint32_t type, count, shaderRegister, registerSpace, flags, offset;
};
static_assert(sizeof(RootSignatureHeader) == 16);
constexpr std::uint32_t SamplerUintBorder=1u,SamplerNonNormalized=2u;
constexpr std::size_t staticSamplerWireBytes=52;
inline bool rootSamplerOffsets(const RootSignatureHeader &header,std::size_t bytes,
    std::size_t &samplerOffset,std::size_t &flagsOffset) noexcept
{
    const auto begin=sizeof(header)+std::uint64_t(header.parameterCount)*sizeof(RootParameterWire)+
        std::uint64_t(header.rangeCount)*sizeof(RootRangeWire);
    const auto end=begin+std::uint64_t(header.samplerCount)*staticSamplerWireBytes;
    if(end>bytes)return false;
    samplerOffset=static_cast<std::size_t>(begin);flagsOffset=0;
    if(end==bytes)return true;
    if(end+std::uint64_t(header.samplerCount)*sizeof(std::uint32_t)!=bytes)return false;
    flagsOffset=static_cast<std::size_t>(end);return true;
}
static_assert(sizeof(RootParameterWire) == 32);
static_assert(sizeof(RootRangeWire) == 24);
struct LocalDescriptorMetadataLayout {
    using Range=std::array<std::uint32_t,5>;
    using Table=std::vector<Range>;
    std::vector<Table> tables;
    std::vector<std::uint32_t> registers;
};
inline bool localDescriptorMetadataLayout(const void *data,std::size_t bytes,LocalDescriptorMetadataLayout &layout)
{
    RootSignatureHeader header{};
    if(!data||bytes<sizeof(header))return false;
    std::memcpy(&header,data,sizeof(header));
    std::size_t samplerOffset=0,flagsOffset=0;
    if(!rootSamplerOffsets(header,bytes,samplerOffset,flagsOffset)||header.flags!=0x80u||
        header.parameterCount>directViewMetadataRegister)return false;
    const auto *source=static_cast<const std::byte *>(data);
    const auto rangeOffset=sizeof(header)+std::size_t(header.parameterCount)*sizeof(RootParameterWire);
    std::vector<std::pair<LocalDescriptorMetadataLayout::Table,std::uint32_t>> entries;
    for(std::uint32_t i=0;i<header.parameterCount;++i){
        RootParameterWire parameter{};
        std::memcpy(&parameter,source+sizeof(header)+std::size_t(i)*sizeof(parameter),sizeof(parameter));
        if(parameter.type!=0u)continue;
        if(!parameter.rangeCount||parameter.firstRange>header.rangeCount||
            parameter.rangeCount>header.rangeCount-parameter.firstRange)return false;
        LocalDescriptorMetadataLayout::Table table;
        std::uint64_t next=0;
        for(std::uint32_t j=0;j<parameter.rangeCount;++j){
            RootRangeWire range{};
            std::memcpy(&range,source+rangeOffset+std::size_t(parameter.firstRange+j)*sizeof(range),sizeof(range));
            const auto offset=range.offset==UINT32_MAX?next:range.offset;
            if(range.type>3u||!range.count||offset>UINT32_MAX)return false;
            next=range.count==UINT32_MAX?UINT64_MAX:offset+range.count;
            if(range.type==0u||range.type==3u)
                table.push_back({range.type,range.registerSpace,range.shaderRegister,range.count,static_cast<std::uint32_t>(offset)});
        }
        if(table.empty())continue;
        std::sort(table.begin(),table.end());
        entries.emplace_back(std::move(table),i);
    }
    std::sort(entries.begin(),entries.end());
    LocalDescriptorMetadataLayout result;
    result.registers.assign(header.parameterCount,UINT32_MAX);
    for(auto &entry:entries){
        if(!result.tables.empty()&&result.tables.back()==entry.first)return false;
        result.registers[entry.second]=localDescriptorMetadataRegisterBase+static_cast<std::uint32_t>(result.tables.size());
        result.tables.push_back(std::move(entry.first));
    }
    layout=std::move(result);
    return true;
}
inline bool unclampedViewBindingSpaces(const void *data,std::size_t bytes,std::vector<std::uint32_t> &spaces)
{
    RootSignatureHeader header{};
    if(!data||bytes<sizeof(header))return false;
    std::memcpy(&header,data,sizeof(header));
    std::size_t samplerOffset=0,flagsOffset=0;
    if(!rootSamplerOffsets(header,bytes,samplerOffset,flagsOffset))return false;
    const auto *source=static_cast<const std::byte *>(data);
    const auto rangeOffset=sizeof(header)+std::size_t(header.parameterCount)*sizeof(RootParameterWire);
    std::unordered_set<std::uint32_t> used;
    for(std::uint32_t i=0;i<header.parameterCount;++i){
        RootParameterWire parameter{};
        std::memcpy(&parameter,source+sizeof(header)+std::size_t(i)*sizeof(parameter),sizeof(parameter));
        used.insert(parameter.registerSpace);
    }
    for(std::uint32_t i=0;i<header.rangeCount;++i){
        RootRangeWire range{};
        std::memcpy(&range,source+rangeOffset+std::size_t(i)*sizeof(range),sizeof(range));
        used.insert(range.registerSpace);
    }
    spaces.assign(header.rangeCount,UINT32_MAX);
    std::uint32_t candidate=UINT32_MAX-16u;
    for(std::uint32_t i=0;i<header.rangeCount;++i){
        RootRangeWire range{};
        std::memcpy(&range,source+rangeOffset+std::size_t(i)*sizeof(range),sizeof(range));
        if(range.type!=0u)continue;
        while(used.count(candidate)){if(!candidate)return false;--candidate;}
        spaces[i]=candidate;
        used.insert(candidate);
    }
    return true;
}

struct FormatInfo {
    std::uint64_t pixelFormat = 0, depthStencilFormat = 0, textureBufferFormat = 0;
    std::uint32_t properties = 0, sampleCounts = 0, tiled = 0;
    std::uint64_t vertexFormat = 0;
    std::uint32_t vertexFormatBytes = 0;
};

enum NativeDeviceFeature : std::uint64_t {
    NativeFeatureLogicOperation = 1ull<<0,
    NativeFeatureDxilShaders = 1ull<<1,
    NativeFeatureRasterOrderGroups = 1ull<<2,
    NativeFeatureBarycentrics = 1ull<<3,
    NativeFeatureMeshShaders = 1ull<<4,
    NativeFeatureTimestampQueries = 1ull<<5,
    NativeFeatureSparseResources = 1ull<<6,
    NativeFeatureDepthBounds = 1ull<<7,
    NativeFeatureSamplerReduction = 1ull<<8,
    NativeFeatureSamplePositions = 1ull<<9,
    NativeFeatureViewportLayerIndex = 1ull<<10,
    NativeFeatureInvertedViewportDepth = 1ull<<11,
    NativeFeatureInvertedViewportHeight = 1ull<<12,
    NativeFeatureRaytracing = 1ull<<13,
    NativeFeatureRaytracing11 = 1ull<<14,
    NativeFeatureSamplerFeedback = 1ull<<15,
    NativeFeatureViewInstancing = 1ull<<17,
    NativeFeatureMeshDerivatives = 1ull<<18,
    NativeFeatureDoubleArithmetic = 1ull<<19,
    NativeFeatureAtomic64Group = 1ull<<20,
    NativeFeatureAtomic64Typed = 1ull<<21,
    NativeFeatureAtomic64Heap = 1ull<<22,
    NativeFeatureAdvancedTextureOps = 1ull<<23,
    NativeFeatureGDeflate = 1ull<<24,
    NativeFeatureWritableMultisample = 1ull<<25,
    NativeFeatureUnrestrictedCopyPitch = 1ull<<26,
    NativeFeatureRaytracingSerialization = 1ull<<27,
    NativeFeatureUnrestrictedVertexAlignment = 1ull<<28,
    NativeFeatureShaderModel60 = 1ull<<29,
    NativeFeatureCrossAdapterSwizzle = 1ull<<30,
    NativeFeatureInt64Arithmetic = 1ull<<31,
    NativeFeatureShaderModel61 = 1ull<<32,
    NativeFeatureArithmetic16 = 1ull<<33,
    NativeFeatureStencilExport = 1ull<<34,
    NativeFeatureTargetIndependentRasterization = 1ull<<35,
    NativeFeatureShaderModel64 = 1ull<<36,
    NativeFeatureShaderModel65 = 1ull<<37,
    NativeFeatureShaderModel66 = 1ull<<38,
    NativeFeatureShaderModel67 = 1ull<<39,
    NativeFeatureSparseResidency = 1ull<<40,
    NativeFeaturePointMipReduction = 1ull<<41,
};

// D3D12 tile coordinates use 64 KiB tiles, not texels. All optional WDK
// pointers expand to explicit value-only region and range records.
struct SparseResidencyLevel {
    std::uint32_t firstTile,width,height,depth;
};
struct SparseResidencyHeader {
    std::uint32_t shape[3],firstPacked,mipLevels,arraySlices,tilesPerSlice,tileCount;
    std::uint32_t tailTiles,flags,levelCount,reserved;
    SparseResidencyLevel levels[15];
};
static_assert(sizeof(SparseResidencyHeader)==288);
constexpr std::uint32_t SparseResidencyIsBuffer=1;
struct TileCoordinateWire { std::uint32_t x,y,z,subresource; };
struct TileRegionWire { std::uint32_t count,useBox,width,height,depth; };
struct TileUpdateRegion { TileCoordinateWire start;TileRegionWire size; };
struct TileMappingRange { std::uint32_t flags,heapStart,count,reserved; };
struct TileMappingHeader { std::uint32_t regionCount,rangeCount,flags,reserved; };
struct TileMappingCopy { TileCoordinateWire destination,source;TileRegionWire size;std::uint32_t flags; };
static_assert(sizeof(TileCoordinateWire)==16);
static_assert(sizeof(TileRegionWire)==20);
static_assert(sizeof(TileMappingCopy)==56);

enum class BufferStorage : std::uint64_t {
    Private,
    Shared,
};

constexpr std::uint32_t TightAlignmentResourceFlag=0x400u;
struct TextureDescription {
    std::uint64_t width;
    std::uint32_t height, dimension, format;
    std::uint16_t depthOrArraySize, mipLevels;
    std::uint32_t sampleCount, sampleQuality, layout, flags;
    std::uint32_t castableCount = 0;
    std::uint32_t castableFormats[192]{};
    std::uint32_t castablePadding=0;
    std::uint32_t feedbackRegionWidth=0;
    std::uint32_t feedbackRegionHeight=0,feedbackRegionDepth=0,reserved=0;
};
static_assert(sizeof(TextureDescription) == 832);

struct StandardSwizzleLayout {
    std::uint32_t texelBytes=0,tileWidth=0,tileHeight=0,xBytesMask=0,yMask=0;
    std::uint64_t rowPitch=0,bytes=0;
};

inline bool standardSwizzleLayout(const TextureDescription &source,StandardSwizzleLayout &layout)
{
    layout={};
    if(source.layout!=3||source.dimension!=3||!source.width||source.width>16384||
        !source.height||source.height>16384||source.depthOrArraySize!=1||source.mipLevels!=1||
        source.sampleCount!=1||source.sampleQuality||!(source.flags&16u)||(source.flags&~(8u|16u|32u)))
        return false;
    const auto format=source.format;
    if(format>=1&&format<=4)layout.texelBytes=16;
    else if(format>=9&&format<=18)layout.texelBytes=8;
    else if((format>=23&&format<=43&&format!=40)||format==67||format==87||format==88||
            (format>=90&&format<=93))layout.texelBytes=4;
    else if(format>=48&&format<=59&&format!=55)layout.texelBytes=2;
    else if(format>=60&&format<=65)layout.texelBytes=1;
    else return false;
    layout.tileHeight=layout.texelBytes==1?256u:layout.texelBytes<=4?128u:64u;
    layout.tileWidth=65536u/(layout.tileHeight*layout.texelBytes);
    layout.xBytesMask=layout.texelBytes==1?0xaa0fu:layout.texelBytes<=4?0xaa8fu:0xaacfu;
    layout.yMask=0xffffu^layout.xBytesMask;
    layout.rowPitch=((source.width+layout.tileWidth-1)/layout.tileWidth)*65536;
    layout.bytes=layout.rowPitch*((source.height+layout.tileHeight-1)/layout.tileHeight);
    return true;
}

struct MultisampleViewLayout {
    std::uint32_t xShift=0,yShift=0,layerShift=0;
    std::uint32_t packed() const noexcept
    {return 0x80000000u|xShift|(yShift<<4)|(layerShift<<8);}
    std::uint32_t samples() const noexcept
    {return 1u<<(xShift+yShift+layerShift);}
};

inline bool multisampleViewLayout(const TextureDescription &source,MultisampleViewLayout &layout)
{
    layout={};
    if(source.dimension!=3||source.sampleCount<2||(source.sampleCount&(source.sampleCount-1))||
        !source.width||!source.height||!source.depthOrArraySize||
        source.width>16384||source.height>16384||source.depthOrArraySize>2048)return false;
    for(auto count=source.sampleCount;count>1;count>>=1){
        if((std::uint32_t(source.depthOrArraySize)<<layout.layerShift)<=1024)++layout.layerShift;
        else if((source.width<<layout.xShift)<=8192)++layout.xShift;
        else if((std::uint64_t(source.height)<<layout.yShift)<=8192)++layout.yShift;
        else return false;
    }
    return true;
}

constexpr std::size_t CastableTextureDescriptionBytes=offsetof(TextureDescription,feedbackRegionWidth);
static_assert(CastableTextureDescriptionBytes==816);

struct LinearPlaneLayout {
    std::uint32_t alignment=0;
    std::uint8_t blockWidth=0,blockHeight=0,blockBytes=0,subsample=0;
};
static_assert(sizeof(LinearPlaneLayout)==8);
struct LinearTextureLayout {
    std::uint64_t bytes=0;
    LinearPlaneLayout planes[2]{};
    std::uint64_t fixedRowPitch=0,fixedImagePitch=0;
};
struct LinearSubresourceLayout {
    std::uint64_t offset=0,rowPitch=0,imagePitch=0,width=0,height=0,depth=0;
    std::uint32_t mip=0,slice=0,plane=0;
};
inline std::uint32_t packedDepthStencilBytes(std::uint32_t format)
{
    if(format==19||format==20)return 8u;
    if(format==44||format==45)return 4u;
    return 0;
}
inline bool linearDepthFormat(std::uint32_t format)
{
    return format==40||format==55||packedDepthStencilBytes(format)!=0;
}
inline std::uint32_t planarVideoPlanes(std::uint32_t format)
{
    return (format>=103&&format<=105)||format==110?2u:1u;
}
inline std::uint32_t planarVideoPlaneFormat(std::uint32_t format,std::uint32_t plane)
{
    if(format==103||format==110)return plane?49u:61u;
    if(format==104||format==105)return plane?35u:56u;
    return format;
}
inline std::uint8_t planarVideoSubsample(std::uint32_t format,std::uint32_t plane)
{
    return plane&&planarVideoPlanes(format)>1?(format==110?0x20:0x11):0;
}
inline std::uint32_t textureMipLevels(const TextureDescription &source)
{
    if(source.mipLevels)return source.mipLevels;
    auto extent=source.width>source.height?source.width:source.height;
    if(source.dimension==4&&source.depthOrArraySize>extent)extent=source.depthOrArraySize;
    std::uint32_t count=0;
    do{++count;extent>>=1;}while(extent);
    return count;
}
inline bool samplerFeedbackFormat(std::uint32_t format)
{
    return format==189||format==190;
}
struct FeedbackMapLayout {
    std::uint32_t width=0,height=0,regionWidth=0,regionHeight=0,mipLevels=0,slices=0,format=0;
    std::uint32_t mapWidth() const {return (width-1)/regionWidth+1;}
    std::uint32_t mapHeight() const {return (height-1)/regionHeight+1;}
    std::uint32_t mapMipLevels() const {return format==189?1:mipLevels;}
    TextureDescription storageDescription() const
    {
        return {mapWidth(),mapHeight(),3,42,static_cast<std::uint16_t>(slices),1,1,0,0,4};
    }
    bool validView(const ViewDescription &d) const
    {
        return format&&format==d.format&&d.kind==ViewKind::UnorderedAccess&&d.dimension==3&&
            !d.firstMip&&d.mipCount==1&&!d.firstSlice&&d.sliceCount==slices&&!d.plane;
    }
};
inline bool feedbackMapLayout(const TextureDescription &source,FeedbackMapLayout &out)
{
    out={};
    const auto w=source.feedbackRegionWidth,h=source.feedbackRegionHeight;
    if(!samplerFeedbackFormat(source.format)||source.dimension!=3||source.width>16384||source.height>16384||
        !source.depthOrArraySize||source.sampleCount!=1||source.sampleQuality||source.layout||
        w<4||h<4||(w&(w-1))||(h&(h-1))||w>source.width/2||h>source.height/2||
        source.feedbackRegionDepth>1||source.reserved||source.castableCount||
        (source.flags&~(4u|8u|32u)))return false;
    const auto mips=textureMipLevels(source);
    if(!mips||mips>32)return false;
    auto extent=source.width>source.height?source.width:source.height;
    if((extent>>(mips-1))==0)return false;
    out={static_cast<std::uint32_t>(source.width),source.height,w,h,mips,source.depthOrArraySize,source.format};
    return true;
}
inline bool decodeTextureDescription(const void *input,std::size_t bytes,TextureDescription &description)
{
    if (!input || (bytes!=CastableTextureDescriptionBytes && bytes!=sizeof(description))) return false;
    description={};
    std::memcpy(&description,input,bytes);
    if(description.castableCount>sizeof(description.castableFormats)/sizeof(description.castableFormats[0])||description.reserved)return false;
    if(samplerFeedbackFormat(description.format)){
        FeedbackMapLayout layout{};
        return bytes==sizeof(description)&&feedbackMapLayout(description,layout);
    }
    return !description.feedbackRegionWidth&&!description.feedbackRegionHeight&&!description.feedbackRegionDepth;
}

inline std::uint32_t textureDescriptionWireBytes(const TextureDescription &source)
{
    return static_cast<std::uint32_t>(samplerFeedbackFormat(source.format)?sizeof(source):CastableTextureDescriptionBytes);
}
inline bool describeLinearTexture(const TextureDescription &source,const LinearTextureLayout &layout,
    std::uint32_t index,LinearSubresourceLayout &out,std::uint64_t &total)
{
    out={};total=0;
    if(!source.width||!source.height||!source.depthOrArraySize||source.sampleCount!=1)return false;
    const auto mips=textureMipLevels(source);
    const auto layers=source.dimension==4?1u:std::uint32_t(source.depthOrArraySize);
    if(!mips||mips>64)return false;
    if((layout.fixedRowPitch||layout.fixedImagePitch)&&
        (mips!=1||layout.planes[1].alignment))return false;
    const auto countPerPlane=std::uint64_t(mips)*layers;
    const bool nv11=source.format==110;
    std::uint64_t lumaPitch=0,lumaImage=0;
    if(nv11&&(source.dimension!=3||mips!=1||(source.width&3)||!layout.planes[1].alignment))return false;
    bool found=false;
    for(std::uint32_t plane=0;plane<2;++plane){
        const auto &p=layout.planes[plane];
        if(!p.alignment){
            if(!plane)return false;
            break;
        }
        if((p.alignment&(p.alignment-1))||!p.blockWidth||!p.blockHeight||!p.blockBytes)return false;
        const auto sx=p.subsample>>4,sy=p.subsample&15;
        const auto align=std::uint64_t(p.alignment);
        if(total>UINT64_MAX-(align-1))return false;
        const auto base=nv11?lumaImage:(total+align-1)&~(align-1);
        std::uint64_t chain=0;LinearSubresourceLayout selected{};
        const bool inPlane=index>=plane*countPerPlane&&index<(plane+1)*countPerPlane;
        const auto local=inPlane?index-plane*countPerPlane:0;
        for(std::uint32_t mip=0;mip<mips;++mip){
            const auto dim=[](std::uint64_t value,unsigned shift){
                const auto reduced=shift<64?value>>shift:0;return reduced?reduced:1;
            };
            const auto w=dim(source.width,sx+mip),h=dim(source.height,sy+mip);
            const auto depth=source.dimension==4?dim(source.depthOrArraySize,mip):1;
            if(w>UINT64_MAX-(p.blockWidth-1))return false;
            const auto columns=(w+p.blockWidth-1)/p.blockWidth,rows=(h+p.blockHeight-1)/p.blockHeight;
            if(columns>(UINT64_MAX-(align-1))/p.blockBytes)return false;
            const auto minimumPitch=(columns*p.blockBytes+align-1)&~(align-1);
            const auto pitch=nv11&&plane?lumaPitch/2:layout.fixedRowPitch?layout.fixedRowPitch:minimumPitch;
            if(!pitch||pitch<minimumPitch||(pitch&(align-1))||pitch>UINT64_MAX/rows)return false;
            const auto minimumImage=pitch*rows;
            const auto image=layout.fixedImagePitch?layout.fixedImagePitch:minimumImage;
            if(image<minimumImage||(image&(align-1)))return false;
            if(image>UINT64_MAX/depth||chain>UINT64_MAX-image*depth)return false;
            if(nv11&&!plane)lumaPitch=pitch;
            if(inPlane&&local%mips==mip)
                selected={chain,pitch,image,w,h,depth,mip,static_cast<std::uint32_t>(local/mips),plane};
            chain+=image*depth;
        }
        if(nv11){
            if(!plane)lumaImage=chain;
            if(lumaImage>UINT64_MAX/2/layers||chain>lumaImage)return false;
            const auto span=lumaImage*2;
            total=span*layers;
            if(inPlane){selected.offset+=base+span*selected.slice;out=selected;found=true;}
        }else{
            if(chain>(UINT64_MAX-base)/layers)return false;
            total=base+chain*layers;
            if(inPlane){selected.offset+=base+chain*selected.slice;out=selected;found=true;}
        }
    }
    return total&&(index==UINT32_MAX||found);
}

enum class StateSubobject : std::uint32_t {
    Config=0, GlobalRoot=1, LocalRoot=2, NodeMask=3, Library=5, Collection=6,
    ShaderConfig=9, PipelineConfig=10, HitGroup=11, WorkGraph=13, ExportSummary=0x100000, LinkedLibrary=0x100001,
};
constexpr std::uint32_t StateLibraryAtomic64=1u<<31,StateLibraryRayLocalMetadata=1u<<30;
struct StateObjectWire {
    std::uint32_t type,count;
};
struct StateSubobjectWire {
    StateSubobject type;
    std::uint32_t bytes;
};
struct StateAssociationWire {
    StateSubobject type;
    std::uint32_t first,second,reserved;
    std::uint64_t root;
};
struct WorkGraphWire {
    std::uint32_t version,flags,nodeCount,entryCount;
};
constexpr std::uint32_t WorkGraphProjectedRecords=2u;
constexpr std::uint32_t WorkGraphInheritedNodes=4u;
enum WorkGraphNodeFields : std::uint32_t {
    WorkGraphProgramEntry=1,WorkGraphLocalRoot=2,WorkGraphDispatchGrid=4,WorkGraphMaxDispatchGrid=8,
};
struct WorkGraphRecordGridWire {
    std::uint32_t byteOffset,componentCount,elementBytes;
};
struct WorkGraphNodeWire {
    std::uint32_t versionAdded,launch,arrayIndex,fields;
    std::uint32_t inputKind,inputFlags,inputRecordBytes,groupSharedBytes,maxRecursionDepth;
    std::uint32_t localRootIndex,sharedInputIndex,inputMaxRecords,outputCount;
    std::uint32_t dispatchGrid[3],maxDispatchGrid[3];
    WorkGraphRecordGridWire recordGrid;
};
enum WorkGraphOutputFields : std::uint32_t {
    WorkGraphSparseNodes=1,WorkGraphMaxRecords=2,WorkGraphSharedRecords=4,
};
struct WorkGraphOutputWire {
    std::uint32_t arrayIndex,outputIndex,ioKind,ioFlags,recordBytes,fields;
    std::uint32_t arraySize,maxRecords,sharedRecordsIndex;
    WorkGraphRecordGridWire recordGrid;
};
static_assert(sizeof(WorkGraphWire)==16&&sizeof(WorkGraphNodeWire)==88&&sizeof(WorkGraphOutputWire)==48);
enum class StateObjectQuery : std::uint64_t { ShaderIdentifier=0,ShaderStackSize=1,ProgramIdentifier=2,WorkGraphMemory=3 };
struct WorkGraphProgramIdentifierWire {
    std::uint64_t object,index,device,tag;
};
constexpr std::uint64_t workGraphProgramTag=UINT64_C(0x4153425747505247);
struct WorkGraphMemoryRequirementsWire {
    std::uint64_t minimum,maximum;
    std::uint32_t granularity,reserved;
};
static_assert(sizeof(WorkGraphProgramIdentifierWire)==32&&sizeof(WorkGraphMemoryRequirementsWire)==24);
struct ShaderIdentifierWire {
    std::uint64_t intersection,shader,localSamplers,reserved;
};
static_assert(sizeof(StateAssociationWire)==24&&sizeof(ShaderIdentifierWire)==32);

using DeviceRequest = AsbD3DRequest;

inline bool validTypedViewRanges(const DeviceRequest &request, const std::vector<std::byte> &payload)
{
    const auto &args = request.args;
    if (args[1] || args[2] || args[3] || args[4] != 1 || args[5] || args[6] || args[7] || payload.empty())
        return false;
    std::size_t offset = 0;
    while (offset < payload.size()) {
        TypedViewRangeWire wire{};
        if (payload.size() - offset < sizeof(wire)) return false;
        std::memcpy(&wire, payload.data() + offset, sizeof(wire));
        offset += sizeof(wire);
        if (!wire.buffer || !wire.count || wire.count > (payload.size() - offset) / sizeof(ViewDescription))
            return false;
        offset += std::size_t(wire.count) * sizeof(ViewDescription);
    }
    return true;
}
using DeviceReply = AsbD3DReply;

inline void encodeLinearTextureLayout(DeviceReply &reply,const LinearTextureLayout &layout,
    const LinearSubresourceLayout &first,std::uint64_t identity=0)
{
    reply.values[0]=identity?identity:first.rowPitch;
    reply.values[1]=identity?first.rowPitch:layout.bytes;
    reply.values[2]=first.imagePitch;
    reply.values[3]=layout.bytes;
    std::memcpy(&reply.values[4],layout.planes,sizeof(layout.planes));
    reply.values[6]=layout.fixedRowPitch;
    reply.values[7]=layout.fixedImagePitch;
}

} // namespace asb
