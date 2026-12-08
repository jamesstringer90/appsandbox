#pragma once

#include "submission.h"
#include "compute-pipeline.h"
#include "graphics-pipeline.h"
#include "raytracing-state-object.h"
#include "sparse-resources.h"
#include "video-codec.h"
#include "../transport/device-protocol.h"

#include <memory>
#include <mach/mach.h>
#include <array>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace asb {
struct PrivateHeapArena;
struct PrivateHeapSpan;
struct ExternalHeapBacking;
struct NativeSharedHeap;

// One service owns the objects of a single bound Windows GPU-PV client.
class DeviceService {
public:
    static void useSecondaryObjectNamespace();
    DeviceService(std::shared_ptr<ViewerBridge> viewer,std::uint32_t pid,std::uint64_t key,
        std::shared_ptr<NativeMemoryAccount> account,bool videoTransportSupported)
        :viewer_(std::move(viewer)),viewerPid_(pid),viewerKey_(key),account_(std::move(account)),
          videoTransportSupported_(videoTransportSupported){}
    ~DeviceService();
    DeviceService(const DeviceService &) = delete;
    DeviceService &operator=(const DeviceService &) = delete;

    struct PipelineResult {
        std::shared_ptr<MetalDevice> owner;
        std::uint64_t deviceId=0;
        DeviceReply reply{};
        std::shared_ptr<NativeComputePipeline> compute;
        std::shared_ptr<NativeGraphicsPipeline> graphics;
        std::shared_ptr<NativeStateObject> stateObject;
    };
    using PipelineCompilation=std::function<PipelineResult()>;
    using DeferPipeline=std::function<void(PipelineCompilation)>;
    DeviceReply dispatch(const DeviceRequest &request,std::vector<std::byte> payload,const DeferPipeline &defer={});
    DeviceReply publishPipeline(PipelineResult result);
    bool supportsExternalHeap(std::uint64_t device) const;
    std::uint32_t prepareExternalHeap(std::uint64_t device, std::uint64_t bytes,
        std::shared_ptr<void> lease, std::shared_ptr<ExternalHeapBacking> &backing,
        mach_port_t &memory);
    DeviceReply adoptExternalHeap(std::uint64_t device, const std::shared_ptr<ExternalHeapBacking> &backing);
    std::shared_ptr<NativeSharedHeap> shareNativeHeap(std::uint64_t object,std::uint64_t bytes);
    void markNativeHeapShared(std::uint64_t object);
    DeviceReply importNativeHeap(const std::shared_ptr<NativeSharedHeap> &);
    bool drainBackingWork();
    void collectBackingRetirements();
    bool releasePending() const { return releasePending_; }

    // Transport-provided pool storage remains pinned until Metal releases
    // its buffer, including command buffers that retain it during execution.
    DeviceReply importSharedBuffer(std::uint64_t device, void *storage,
        NSUInteger mappedLength, NSUInteger logicalLength, bool alignGpuAddress,
        std::shared_ptr<void> storageLease, bool alignmentAnchor = false);
    DeviceReply importSharedBufferSlice(std::uint64_t device, std::uint64_t parent,
        void *storage, NSUInteger length);
    DeviceReply importVideoBuffer(std::uint64_t device, std::uint64_t address, std::uint64_t length,
        const DeviceService &source);
    DeviceReply releaseTransportAnchor(std::uint64_t parent);
    DeviceReply importSurface(std::uint64_t device, void *storage, NSUInteger length,
        std::uint32_t width, std::uint32_t height, std::uint32_t format, std::uint32_t rowPitch,
        std::shared_ptr<void> storageLease);
    std::shared_ptr<SubmissionQueue> queue(std::uint64_t id) const;
    std::uint64_t allocatedBytes(std::unordered_set<const void *> &seen, bool backingAccounting) const;

private:
    std::shared_ptr<ViewerBridge> viewer_;
    std::uint32_t viewerPid_=0;
    std::uint64_t viewerKey_=0;
    std::shared_ptr<NativeMemoryAccount> account_;
    bool videoTransportSupported_=false;
    struct Recording {
        std::vector<std::shared_ptr<const std::vector<std::byte>>> ranges;
        std::vector<std::byte> partial;
        std::size_t partialExtent=0;
        bool closed = false;
        bool append(std::vector<std::byte> payload,std::uint64_t extent=0,std::uint64_t offset=0);
    };
    std::uint64_t deviceId_ = 0;
    std::shared_ptr<MetalDevice> device_;
    std::shared_ptr<SubmissionInputs> submissionInputs_;
    std::shared_ptr<SubmissionBufferTable> submissionBuffers_;
    std::shared_ptr<const SubmissionTextureTable> submissionTextures_;
    std::shared_ptr<const SubmissionPipelineTable> submissionPipelines_;
    std::shared_ptr<const SubmissionSparseTable> submissionSparse_;
    SubmissionMemory submissionMemory_;
    enum class SubmissionChange { None, Buffers, Textures, Pipelines, Sparse, All };
    void invalidateSubmissionInputs(SubmissionChange change=SubmissionChange::All);
    id<MTLResidencySet> residency_ = nil;
    std::unordered_map<std::uint64_t, std::shared_ptr<SubmissionQueue>> queues_;
    BufferTable buffers_;
    struct VideoStream {
        std::shared_ptr<VideoCodec> codec;
        std::map<std::uint64_t, std::shared_ptr<VideoCodecResult>> pending;
        std::uint64_t drainTicket = 0;
        bool presentationFlushed = false;
    };
    std::unordered_map<std::uint64_t, VideoStream> videoStreams_;
    std::unordered_map<std::uint64_t,std::weak_ptr<void>> retiredMapped_;
    struct HeapResource { id<MTLHeap> native; NativeMemoryLease memory; bool everSparse=false; };
    std::unordered_map<std::uint64_t,HeapResource> heaps_;
    std::unordered_map<std::uint64_t,bool> sharedNativeHeaps_;
    using ExternalHeaps = std::unordered_map<std::uint64_t, std::shared_ptr<ExternalHeapBacking>>;
    ExternalHeaps externalHeaps_;
    bool releasePending_ = false;
    using HeapRetirementPoint=std::vector<std::pair<std::shared_ptr<SubmissionQueue>,std::uint64_t>>;
    template<class T> struct RetiredHeap {
        T backing;
        std::shared_ptr<const HeapRetirementPoint> point;
    };
    std::unordered_map<std::uint64_t,std::shared_ptr<PrivateHeapSpan>> privateHeaps_;
    std::unordered_map<std::uint64_t,RetiredHeap<std::shared_ptr<PrivateHeapSpan>>> retiredPrivateHeaps_;
    std::vector<std::shared_ptr<PrivateHeapArena>> privateArenas_;
    id<MTLCommandQueue> privateZeroQueue_=nil;
    std::shared_ptr<SubmissionQueue> tiledPlacementQueue_;
    std::unordered_map<std::uint64_t,RetiredHeap<HeapResource>> retiredSparseHeaps_;
    std::vector<std::shared_ptr<SubmissionQueue>> retiredQueues_;
    RootTable roots_;
    std::unordered_map<std::uint64_t, std::shared_ptr<ShaderSource>> shaders_;
    ComputePipelineTable computePipelines_;
    GraphicsPipelineTable graphicsPipelines_;
    StateObjectTable stateObjects_;
    TextureTable textures_;
    std::unordered_map<std::uint64_t,TextureDescription> compressedCastDescriptions_;
    std::map<std::tuple<std::uint64_t,std::uint32_t,std::uint32_t,std::uint32_t,std::uint32_t>,
        std::shared_ptr<TextureViewBacking>> viewBackings_;
    MappedTextureTable mappedTextures_;
    std::unordered_map<std::uint64_t,SparseTileLayout> sparseResources_;
    ViewTable views_;
    struct PooledViewSource {
        std::uint64_t heap;
        std::uint32_t slot;
        std::array<std::uint64_t,3> record;
    };
    using PooledViewTable = std::map<ViewKey,PooledViewSource>;
    PooledViewTable pooledViewSources_;
    std::map<std::pair<std::uint64_t,std::uint32_t>,PooledViewTable::iterator> pooledViewSlots_;
    QueryTable queries_;
    // Descriptors can be copied as plain records in the guest. Retain the
    // actual sampler states for the lifetime of the device.
    SamplerTable samplers_;
    std::unordered_map<std::uint64_t, Recording> recordings_;
    struct OfferedAllocation { std::uint32_t priority; bool purgeable; };
    std::unordered_map<std::uint64_t,OfferedAllocation> offered_;
    std::unordered_map<std::uint64_t,std::uint32_t> priorities_;

    void releaseAll();
    NativeMemoryLease heapMemory(std::uint64_t) const;
    DeviceReply createPlacedTiledTexture(std::uint64_t,const TextureDescription &,std::uint64_t);
    void appendSparseMemory(const SparseTileLayout &,NativeMemoryLeases &) const;
    std::shared_ptr<const SparseBacking> makeSparseBacking(SparseBackingMap) const;
    SubmissionMemory captureMemory();
    bool mappedPayload(const std::uint64_t (&args)[8],std::vector<std::byte> &payload,std::size_t alignment) const;
    void releaseViews(std::uint64_t resource);
    PooledViewTable::iterator erasePooledViewSource(PooledViewTable::iterator);
    void erasePooledViewSlot(std::uint64_t heap,std::uint32_t slot);
    void releasePooledViews(std::uint64_t resource);
    void rememberPooledView(const ViewKey &,std::uint64_t heap,std::uint32_t slot,
        const std::uint64_t (&record)[3]);
    std::uint32_t publishTypedBufferViews(std::uint64_t buffer,std::uint64_t first,std::uint64_t count,
        const void *input,std::size_t inputBytes);
    void registerTexture(std::uint64_t identity,const NativeTextureStorage &texture,const TextureDescription &description);
    bool makeResourceTextureView(id<MTLTexture> texture,NativeView &view);
    id<MTLAllocation> backingAllocation(std::uint64_t resource,NativeMemoryLease *memory=nullptr) const;
    void updateResidency(id<MTLAllocation> allocation, bool resident);
    bool sparseHeapUsed(std::uint64_t heap) const;
    void collectRetiredSparseHeaps();
    bool sharedHeapSlice(std::uint64_t) const;
    std::shared_ptr<PrivateHeapSpan> allocatePrivateHeap(std::uint64_t,std::uint64_t);
    bool zeroPrivateRange(id<MTLBuffer>,std::uint64_t,std::uint64_t);
    void collectPrivateArenas();
};

} // namespace asb
