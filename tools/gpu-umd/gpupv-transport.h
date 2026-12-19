#pragma once

// Only this Windows integration layer imports the existing GPU-PV transport.
#include "backend.h"
#include "../transport/command-stream.h"
#include "../transport/device-protocol.h"
#include "../transport/video-protocol.h"
#include <array>
#include <list>
#include <cstring>
#include <bitset>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace asb {

struct MappedBuffer {
    AsbD3DSharedBuffer allocation{};
    std::uint64_t object = 0;
    std::uint64_t gpuAddress = 0;
    std::uint64_t sparseHeap = 0;
};

class GpuPvTransport {
public:
    HRESULT open();
#if defined(_WIN32)
    HRESULT sampleClock(std::uint64_t &frequency, std::uint64_t &ticks) { return transport_.sample_clock(frequency, ticks); }
#endif

    HRESULT createQueue(std::uint64_t &queue,MappedBuffer &completion);
    HRESULT createBuffer(std::uint64_t length, BufferStorage storage,
                         std::uint64_t &buffer, std::uint64_t &gpuAddress);
    HRESULT createMappedBuffer(std::uint64_t length, MappedBuffer &buffer,
                               bool alignGpuAddress = false, bool externalHeap = false, bool writeCombine = false,
                               void *pages = nullptr, bool existing = false);
    HRESULT importRuntimeMappedBuffer(const AsbStandardSurface &,std::uint64_t,void *,MappedBuffer &);
    HRESULT releaseMappedBuffer(MappedBuffer &buffer);
    HRESULT createTexture(const TextureDescription &description, std::uint64_t &texture, AsbStandardSurface *nativeAllocation=nullptr);
    HRESULT queryLinearTextureLayout(const TextureDescription &,LinearTextureLayout &,UINT64 rowPitch=0,UINT64 imagePitch=0);
    HRESULT createLinearTexture(ObjectId buffer,UINT64 offset,const TextureDescription &,
        ObjectId &texture,LinearTextureLayout &);
    HRESULT createSparseResource(const TextureDescription &,ObjectId &,UINT64 &,UINT &,UINT &,UINT &);
    template<class RegionAt, class RangeAt>
    static HRESULT encodeSparseMappings(UINT regionCount, RegionAt regionAt, UINT rangeCount, RangeAt rangeAt,
        UINT flags, std::vector<std::byte> &wire)
    try {
        const auto bytes=sizeof(TileMappingHeader)+UINT64(regionCount)*sizeof(TileUpdateRegion)+
            UINT64(rangeCount)*sizeof(TileMappingRange);
        if (!rangeCount || bytes>ASB_GPU_RPC_DATA_CAP) return E_INVALIDARG;
        wire.resize(static_cast<SIZE_T>(bytes));
        TileMappingHeader header{regionCount,rangeCount,flags,0};
        std::memcpy(wire.data(),&header,sizeof(header));
        auto *cursor=wire.data()+sizeof(header);
        UINT64 total=0;
        for (UINT i=0;i<regionCount;++i) {
            const TileUpdateRegion region=regionAt(i);
            total+=region.size.count;
            std::memcpy(cursor,&region,sizeof(region));
            cursor+=sizeof(region);
        }
        for (UINT i=0;i<rangeCount;++i) {
            TileMappingRange range{};
            if (!rangeAt(i,total,range)) return E_INVALIDARG;
            std::memcpy(cursor,&range,sizeof(range));
            cursor+=sizeof(range);
        }
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
    HRESULT submitSparseMappings(ObjectId,ObjectId,ObjectId,const std::vector<std::byte> &,UINT64 *completion=nullptr);
    template<class RegionAt, class RangeAt>
    HRESULT updateSparseMappings(ObjectId queue, ObjectId resource, ObjectId heap,
        UINT regionCount, RegionAt regionAt, UINT rangeCount, RangeAt rangeAt, UINT flags, UINT64 *completion=nullptr)
    {
        std::vector<std::byte> wire;
        const auto status=encodeSparseMappings(regionCount,regionAt,rangeCount,rangeAt,flags,wire);
        return FAILED(status)?status:submitSparseMappings(queue,resource,heap,wire,completion);
    }
    HRESULT copySparseMappings(ObjectId queue,ObjectId destination,ObjectId source,const TileMappingCopy &,UINT64 *completion=nullptr);
    HRESULT reserveSurface(AsbStandardSurface &surface) { return transport_.reserve_surface(&surface); }
    HRESULT cancelSurface(const AsbStandardSurface &surface) { return transport_.cancel_surface(surface); }
    HRESULT importNativeHeap(const AsbStandardSurface &surface,ObjectId &heap)
    {return nativeAllocationSupported()?transport_.import_native_heap(surface,heap):E_NOTIMPL;}
    HRESULT importSurface(const AsbStandardSurface &surface, ObjectId &texture, const TextureDescription *initial = nullptr);
    HRESULT createSampler(const D3D12_SAMPLER_DESC &description, UINT flags,std::uint64_t (&record)[3],std::uint64_t *companion=nullptr,UINT *metadata=nullptr,std::uint64_t *packedCompanion=nullptr);
    HRESULT createView(const ViewDescription &description, NativeViewRecord &record);
    HRESULT queryAllocation(const TextureDescription &description, std::uint64_t requestedAlignment,
                            std::uint64_t &bytes, std::uint64_t &alignment);
    HRESULT queryRaytracingPrebuild(const void *,UINT,RaytracingPrebuildWire &);
    HRESULT createHeap(std::uint64_t bytes, bool bufferOnly, std::uint64_t &heap,UINT committedAlignment=0,
        AsbStandardSurface *nativeAllocation=nullptr);
    HRESULT createPlacedBuffer(std::uint64_t heap, std::uint64_t offset, std::uint64_t bytes,
                              std::uint64_t &buffer, std::uint64_t &gpuAddress,
                              std::uint32_t resourceFlags);
    HRESULT createPlacedTexture(std::uint64_t heap, std::uint64_t offset,
                               const TextureDescription &description, std::uint64_t &texture,
                               UINT *packedMips=nullptr,UINT *packedTiles=nullptr);
    HRESULT queryDeviceInfo(bool &unified, std::uint64_t &maxBufferLength, bool &tileBased,std::uint64_t *features=nullptr,
        std::uint8_t *raytracingIdentifier=nullptr);
    HRESULT queryFormatInfo(std::uint32_t format, FormatInfo &info);
    HRESULT createRootSignature(const void *description, UINT bytes, ObjectId &root,std::uint32_t *descriptorMetadata=nullptr);
    HRESULT createStateObject(const void *,UINT,ObjectId &,ObjectId parent=0);
    HRESULT queryStateObject(ObjectId,const void *,UINT,StateObjectQuery,DeviceReply &);
    HRESULT createShader(ShaderStage stage, const void *dxil, UINT bytes, ObjectId &shader,
        bool afterCoverage=false,bool capturePosition=true,const std::vector<std::uint8_t> *visibilityQuery=nullptr);
    HRESULT createComputePipeline(ObjectId shader, ObjectId root, ObjectId &pipeline);
    HRESULT createGraphicsPipeline(const GraphicsPipelineDescription &, ObjectId &pipeline,ObjectId guardVertex=0,
        ObjectId compactGeometry=0,const ShaderOutputWire *marker=nullptr,ObjectId compactVertex=0,ObjectId fixedDepthBiasFragment=0,const RasterReplayWire *replay=nullptr,UINT streamCaptureVertices=0,ObjectId statisticsGeometry=0,ObjectId statisticsDomain=0);
    HRESULT setGraphicsTopologyVariant(ObjectId pipeline,ObjectId variant,GraphicsTopologyVariant,std::uint32_t inputCount=0,
        const ObjectId *viewHulls=nullptr,std::uint32_t viewCount=0);
    bool samplerFeedbackSupported() const noexcept {return (transportFeatures_&TransportFeatureSamplerFeedback)!=0;}
    bool externalHeapSupported() const noexcept {return (transportFeatures_&TransportFeatureExternalHeap)!=0;}
    bool guardBandPipelineSupported() const noexcept {return (transportFeatures_&TransportFeatureGuardBandPipeline)!=0;}
    HRESULT createViewInstancedPipeline(const ViewInstancedPipelineWire &, ObjectId &pipeline);
    HRESULT setResidency(bool resident, UINT count, const ObjectId *objects);
    HRESULT offerObject(ObjectId object,UINT priority);
    HRESULT reclaimObject(ObjectId object,bool &discarded);
    HRESULT queryObjectResidency(ObjectId object,UINT &status,bool *sparseMapped=nullptr);
    HRESULT setObjectPriority(ObjectId object,UINT priority);
    HRESULT trimOffered(UINT64 bytes);
    HRESULT createQueryHeap(UINT type, UINT count, ObjectId &heap);
    HRESULT registerDescriptorHeap(ObjectId buffer, UINT type, UINT count, UINT stride, UINT metadataStride=0,bool packedBorder=false,bool pointReduction=false,bool unclampedViews=false,
        bool compactSparse=false,bool deferredMetadata=false,ObjectId sparseCompanion=0);
    HRESULT publishTypedViewRanges(const void *bytes,UINT count);
    bool structuredSrvTripleSupported() const noexcept {
        return (descriptorMetadataSupported()||samplerFeedbackSupported())&&(customBorderSupported()||samplerFeedbackSupported());
    }
    bool samplerCoordinatesSupported() const noexcept {return (transportFeatures_&TransportFeatureSamplerCoordinates)!=0;}
    bool raytracing11Supported() const noexcept {return (transportFeatures_&TransportFeatureRaytracing11)!=0;}
    bool sharedAlpha8Supported() const noexcept {return (transportFeatures_&TransportFeatureSharedAlpha8)!=0;}
    bool descriptorMetadataSupported() const noexcept {return (transportFeatures_&TransportFeatureDescriptorMetadata)!=0;}
    bool compactSparseDescriptorsSupported() const noexcept {return (transportFeatures_&TransportFeatureCompactSparseDescriptors)!=0;}
    bool sparseResidencySupported() const noexcept {return (transportFeatures_&TransportFeatureSparseResidency)!=0;}
    bool tiledResourcesTier2(std::uint64_t features) const noexcept
    {
        return (features&NativeFeatureSparseResources)&&(sparseResidencySupported()||(features&NativeFeatureSparseResidency));
    }
    bool samplerReductionSupported(std::uint64_t features) const noexcept
    {
        return (features&NativeFeatureSamplerReduction)&&((features&NativeFeaturePointMipReduction)||pointMipReductionSupported());
    }
    bool tiledPlacementSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureTiledPlacement)!=0;}
    UINT viewMetadataStride() const noexcept {
        if(sparseResidencySupported())return sizeof(DescriptorSparseViewMetadata);
        if(samplerFeedbackSupported()||descriptorMetadataSupported())
            return sizeof(DescriptorViewMetadata);
        return 0;
    }
    bool samplerMetadataSupported() const noexcept {return (transportFeatures_&TransportFeatureSamplerMetadata)!=0;}
    bool customBorderSupported() const noexcept {return (transportFeatures_&TransportFeatureCustomBorder)!=0;}
    bool lineExpansionSupported() const noexcept {return (transportFeatures_&TransportFeatureLineExpansion)!=0;}
    bool forcedRasterCoverageSupported() const noexcept {return (transportFeatures_&TransportFeatureForcedRasterCoverage)!=0;}
    bool conservativeRasterSupported() const noexcept {return (transportFeatures_&TransportFeatureConservativeRaster)!=0;}
    bool logicalVisibilitySupported() const noexcept {return (transportFeatures_&TransportFeatureLogicalVisibility)!=0;}
    bool logicalOutputlessVisibilitySupported() const noexcept {return (transportFeatures_&TransportFeatureLogicalOutputlessVisibility)!=0;}
    bool conservativeBroadcastSupported() const noexcept {return (transportFeatures_&TransportFeatureConservativeBroadcast)!=0;}
    bool conservativeDrawableSupported() const noexcept {return (transportFeatures_&TransportFeatureConservativeDrawable)!=0;}
    bool conservativeStreamOutputSupported() const noexcept {return (transportFeatures_&TransportFeatureConservativeStreamOutput)!=0;}
    bool conservativeCaptureSupported() const noexcept {return (transportFeatures_&TransportFeatureConservativeCapture)!=0;}
    bool conservativeReplaySupported() const noexcept {return (transportFeatures_&TransportFeatureConservativeReplay)!=0;}
    bool conservativeSidecarSupported() const noexcept {return (transportFeatures_&TransportFeatureConservativeSidecar)!=0;}
    bool computeLodSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureComputeLod)!=0;}
    bool atomicCopy32Supported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureAtomicCopy32)!=0;}
    bool rasterSamplePatternSupported() const noexcept {return (transportFeatures_&TransportFeatureRasterSamplePattern)!=0;}
    bool projectedWireframeSupported() const noexcept {return (transportFeatures_&TransportFeatureProjectedWireframe)!=0;}
    bool aliasedGeometryRasterSupported() const noexcept {return (transportFeatures_&TransportFeatureAliasedGeometryRaster)!=0;}
    bool composedGeometryRasterSupported() const noexcept {return (transportFeatures_&TransportFeatureComposedGeometryRaster)!=0;}
    bool sampleBroadcastSupported() const noexcept {return (transportFeatures_&TransportFeatureSampleBroadcast)!=0;}
    bool packedBorderSupported() const noexcept {return (transportFeatures_&TransportFeaturePackedBorder)!=0;}
    bool packedBorderGateSupported() const noexcept {return (transportFeatures_&TransportFeaturePackedBorderGate)!=0;}
    bool pointMipReductionSupported() const noexcept {return (transportFeatures_&TransportFeaturePointMipReduction)!=0;}
    bool unclampedViewsSupported() const noexcept {return (transportFeatures_&TransportFeatureUnclampedViews)!=0;}
    bool projectedRasterizationSupported() const noexcept
    {
        return forcedRasterCoverageSupported()&&rasterSamplePatternSupported()&&
            projectedWireframeSupported()&&composedGeometryRasterSupported()&&
            aliasedGeometryRasterSupported()&&sampleBroadcastSupported()&&
            (noOutputSampleCounts()&0xdu)==0xdu;
    }
    bool rasterization11_1Supported(std::uint64_t features) const noexcept
    {
        constexpr auto native=NativeFeatureTargetIndependentRasterization|NativeFeatureLogicOperation;
        return projectedRasterizationSupported()||(sampleBroadcastSupported()&&(features&native)==native);
    }
    bool interface102Supported() const noexcept
    {
        return (transportFeatures_&TransportFeatureInterface102)&&
            (transportFeatures_&TransportFeatureLargeSamplerHeaps)&&lineExpansionSupported()&&
            ((extendedTransportFeatures_&ExtendedTransportFeatureNativeSamplerFiltering)||
                (packedBorderSupported()&&pointMipReductionSupported()&&unclampedViewsSupported()))&&
            noOutputSampleCounts_>=1;
    }
    bool interface107Supported() const noexcept
    {return interface102Supported()&&(transportFeatures_&TransportFeatureInterface107)!=0;}
    bool interface110Supported() const noexcept
    {return interface107Supported()&&(transportFeatures_&TransportFeatureInterface110)!=0;}
    bool indirectIncrementingConstantSupported() const noexcept
    {return interface110Supported()&&(transportFeatures_&TransportFeatureIndirectIncrementingConstant)!=0;}
    bool tightAlignmentSupported() const noexcept
    {return interface110Supported()&&(transportFeatures_&TransportFeatureTightAlignment)!=0;}
    bool workGraphsSupported() const noexcept
    {return interface110Supported()&&(transportFeatures_&TransportFeatureWorkGraphs)!=0;}
    std::uint32_t noOutputSampleCounts() const noexcept {return noOutputSampleCounts_;}
    std::uint32_t waveWidth() const noexcept { return waveWidth_; }
    std::uint32_t totalLanes() const noexcept { return totalLanes_; }
    std::uint32_t samplerHeapCapacity(bool staticSamplers=false) const noexcept
    {return staticSamplers?staticSamplerHeapCapacity_:samplerHeapCapacity_;}
    bool writableMultisampleSupported() const noexcept {return (transportFeatures_&TransportFeatureWritableMultisample)!=0;}
    bool gdeflateSupported() const noexcept {return (transportFeatures_&TransportFeatureGDeflate)!=0;}
    bool atomic64Supported() const noexcept {return (transportFeatures_&TransportFeatureAtomic64)!=0;}
    bool raytracingAtomic64Supported() const noexcept {return (transportFeatures_&TransportFeatureRaytracingAtomic64)!=0;}
    bool viewInstancingSupported() const noexcept {return (transportFeatures_&TransportFeatureViewInstancing)!=0;}
    bool meshStatisticsCaptureSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureMeshStatisticsCapture)!=0;}
    bool meshCullStatisticsCaptureSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureMeshCullStatistics)!=0;}
    bool rayLibraryLinkageSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureRayLibraryLinkage)!=0;}
    bool rayLocalMetadataSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureRayLocalMetadata)!=0;}
    bool geometryStatisticsCaptureSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureGeometryStatisticsCapture)!=0;}
    bool tessellationStatisticsCaptureSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureTessellationStatisticsCapture)!=0;}
    bool usesHdv() const noexcept { return transport_.usesHdv(); }
    bool hdvWriteWatch() const noexcept { return transport_.hdvWriteWatch(); }
    bool hdvExistingHeap() const noexcept { return transport_.hdvExistingHeap(); }
    bool instancedStreamOutputCaptureSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureInstancedStreamOutputCapture)!=0;}
    bool streamOutputCaptureSupported(bool rasterized=false) const noexcept {
        return (extendedTransportFeatures_&(rasterized?ExtendedTransportFeatureRasterizedStreamOutputCapture:
            ExtendedTransportFeatureStreamOutputCapture))!=0;
    }
    bool systemMemorySupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureSystemMemory)!=0;}
    bool nativeAllocationSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureNativeAllocation)!=0;}
    bool nativeTextureSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureNativeTexture)!=0;}
    bool colorBlitSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureColorBlit)!=0;}
    bool framebufferLogicSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureFramebufferLogic)!=0;}
    bool maskedDepthFragmentSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureMaskedDepthFragment)!=0;}
    bool domainStreamCaptureSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureDomainStreamCapture)!=0;}
    bool tessellationPointOutputSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureTessellationPointOutput)!=0;}
    bool geometryClipStatisticsSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureGeometryClipStatistics)!=0;}
    bool cullDistanceStatisticsSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureCullDistanceStatistics)!=0;}
    bool vertexRasterDisabledSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureVertexRasterDisabled)!=0;}
    bool asyncRenderPipelineSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureAsyncRenderPipeline)!=0;}
    bool listPrimitiveRestartSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureListPrimitiveRestart)!=0;}
    bool vertexFetchSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureVertexFetch)!=0;}
    bool geometryPatchProjectionSupported() const noexcept {return (extendedTransportFeatures_&ExtendedTransportFeatureGeometryPatchProjection)!=0;}
    bool passthroughUsesAdjacency(std::uint32_t topology) const noexcept {
        return topology!=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE||
            !(extendedTransportFeatures_&ExtendedTransportFeatureTriangleAdjacencyProjection);
    }
    bool sharedVideoSupported() const noexcept {return !usesHdv()&&(extendedTransportFeatures_&ExtendedTransportFeatureSharedVideo)!=0;}
    HRESULT publishRecording(const CommandStream &stream, std::uint64_t &recording);
    struct Recording { ObjectId remote; const CommandStream &stream; };
    template<class Publish>
    static HRESULT encodeRecordings(const Recording *recordings,UINT count,std::vector<std::byte> &payload,
        UINT &inlineCount,Publish publish)
    {
        if(count>ASB_GPU_RPC_DATA_CAP/sizeof(ObjectId)||(count&&!recordings))return E_INVALIDARG;
        inlineCount=count;
        const auto status=encodeInline(recordings,count,payload);
        if(status!=S_FALSE)return status;
        inlineCount=0;
        payload.resize(count*sizeof(ObjectId));
        for(UINT i=0;i<count;++i){
            ObjectId id=recordings[i].remote;
            if(!id){
                const auto result=publish(i,id);
                if(FAILED(result))return result;
            }
            std::memcpy(payload.data()+i*sizeof(ObjectId),&id,sizeof(id));
        }
        return S_OK;
    }
    HRESULT execute(ObjectId queue,const std::vector<std::byte> &payload,UINT inlineCount,std::uint64_t &completion);
    HRESULT queryCompletion(std::uint64_t queue,std::uint64_t &completion,const MappedBuffer &mapped,std::uint64_t required);
    HRESULT release(std::uint64_t object);
    HRESULT queryVideoCodec(const VideoCodecDescription &, bool &, std::uint64_t requiredFeatures = 0,
        std::uint64_t *availableFeatures = nullptr, const void *configuration = nullptr, UINT bytes = 0,
        std::uint64_t *properties = nullptr, VideoEncoderLimits *limits = nullptr);
    HRESULT importVideoBuffer(std::uint64_t gpuAddress, std::uint64_t bytes, ObjectId &);
    HRESULT openVideoCodec(const VideoCodecDescription &, const void *configuration, UINT bytes, ObjectId &,
        std::int32_t *nativeStatus = nullptr, VideoPacketMode mode = VideoPacketMode::Sample, std::uint64_t decodeOptions = 0);
    HRESULT submitVideoCodec(ObjectId stream, const VideoCodecPacket &, ObjectId &, ObjectId chroma = 0);
    HRESULT drainVideoCodec(ObjectId stream, ObjectId &);
    HRESULT pollVideoCodec(ObjectId stream, ObjectId ticket, VideoCodecReceipt &);
    HRESULT pollVideoCodec(ObjectId stream, ObjectId ticket, VideoCodecReceipt &, ObjectId *completed);
    std::uint64_t device() const noexcept { return device_; }
    bool queueBinding(std::uint64_t queue, AsbGpuQueueBinding &binding) const
    {
        return transport_.queue_binding(queue, binding);
    }

private:
    static HRESULT encodeInline(const Recording *,UINT count,std::vector<std::byte> &payload);
    HRESULT call(DeviceOperation operation, const std::uint64_t (&args)[8],
                 const void *input, UINT bytes, DeviceReply &reply, void *output = nullptr, UINT capacity = 0);
    struct ShaderObject {
        std::condition_variable ready;
        ObjectId identity=0;
        std::size_t cost=0;
        std::uint64_t users=0,waiters=0,age=0;
        bool complete=false,reusable=false;
    };
    HRESULT publishShaderObject(ShaderStage,const void *,UINT,bool,bool,bool,ObjectId &,bool &,std::size_t &,
        const std::vector<std::uint8_t> *);
    HRESULT trimShaderObjects(std::unique_lock<std::mutex> &);
    std::mutex shaderObjectMutex_;
    std::unordered_map<std::string,std::shared_ptr<ShaderObject>> shaderObjects_;
    std::unordered_map<ObjectId,std::shared_ptr<ShaderObject>> shaderObjectIds_;
    std::size_t shaderObjectBytes_=0,shaderObjectBudget_=0;
    std::uint64_t shaderObjectAge_=0;
    using QuerySizes = std::array<std::uint64_t, 3>;
    HRESULT querySizes(DeviceOperation, const void *, UINT, QuerySizes &, std::uint64_t alignment = 0, bool tiled = false);
    std::mutex sizeQueryMutex_;
    std::unordered_map<std::string, QuerySizes> sizeQueries_;
    std::size_t sizeQueryBytes_ = 0;
    HRESULT retireMappedBatch(MappedBuffer *,std::size_t &,bool &,std::uint64_t *releasedArenaBytes=nullptr);
    HRESULT collectMappedRetirements(bool &,std::uint64_t *releasedArenaBytes=nullptr);
    std::mutex formatMutex_;
    std::array<FormatInfo,192> formatCache_{};
    std::array<LinearTextureLayout,DXGI_FORMAT_AYUV> linearLayouts_{};
    std::bitset<192> cachedFormats_{};
    AsbD3DBackend transport_;
    SRWLOCK mappedRetirementLock_=SRWLOCK_INIT;
    std::list<MappedBuffer> mappedRetirements_;
    std::uint64_t device_ = 0;
    HRESULT negotiation_ = S_OK;
    std::uint64_t transportFeatures_ = 0,extendedTransportFeatures_ = 0;
    std::uint32_t samplerHeapCapacity_=samplerCompanionRange,staticSamplerHeapCapacity_=samplerCompanionRange;
    std::uint32_t noOutputSampleCounts_=1;
    std::uint32_t waveWidth_=0,totalLanes_=0;
};

} // namespace asb
