#pragma once

#include "metal-core.h"
#include "compute-pipeline.h"
#include "graphics-pipeline.h"
#include "raytracing-state-object.h"
#include "resource-views.h"
#include "texture-resources.h"
#include "query-heaps.h"
#include "sparse-resources.h"
#include "viewer-bridge.h"
#include <cstddef>
#include <cstdint>
#include <atomic>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <array>
#include <map>
#include <functional>
#include <memory>
#include <dispatch/dispatch.h>

namespace asb {

struct RecordingRange {
    std::shared_ptr<const std::vector<std::byte>> bytes;
    bool beginList = false;
    std::size_t offset=0,length=SIZE_MAX;
};

// Per-device resource identities are resolved before the Metal submission.
// The caller must hold the resource references for the encoding operation.
struct DescriptorViewPools {
    static constexpr NSUInteger PageSlots=65536;
    std::vector<id<MTLTextureViewPool>> pages;
    ~DescriptorViewPools(){for(auto pool:pages)[pool release];}
};
class NativeAccelerationStructureTable;
struct SparseDescriptorTable {
    id<MTLBuffer> native;
    NSUInteger offset;
    std::shared_ptr<void> slice;
    bool writable;
    SparseDescriptorTable(id<MTLBuffer> buffer,NSUInteger offset,std::shared_ptr<void> slice,bool writable)
        :native([buffer retain]),offset(offset),slice(std::move(slice)),writable(writable){}
    ~SparseDescriptorTable(){[native release];}
    const std::byte *records() const noexcept {return static_cast<const std::byte *>(native.contents)+offset;}
    std::byte *writableRecords() const noexcept {return writable?static_cast<std::byte *>(native.contents)+offset:nullptr;}
    std::uint64_t address() const noexcept {return native.gpuAddress+offset;}
};
struct BufferResource {
    id<MTLBuffer> native;
    NSUInteger baseOffset;
    NSUInteger length;
    std::uint32_t descriptorType = UINT32_MAX;
    std::uint32_t descriptorCount = 0;
    bool ownsAllocation = true;
    // A shared-arena span may be reused only after all actual native
    // submissions and aliases have retired this span's ownership token.
    std::shared_ptr<void> sliceLifetime{};
    using TransportSlices = std::vector<std::weak_ptr<void>>;
    std::shared_ptr<TransportSlices> transportAnchor{};
    std::shared_ptr<DescriptorViewPools> descriptorPools{};
    // Actual D3D12_RESOURCE_FLAGS on a logical placed/reserved buffer,
    // independent of any native parent allocation shared by other buffers.
    std::uint32_t resourceFlags = 0;
    bool queueCompletion=false;
    std::shared_ptr<NativeAccelerationStructureTable> accelerationStructures{};
    std::uint32_t descriptorMetadataStride=0;
    bool descriptorPackedBorder=false,descriptorPointReduction=false,descriptorUnclampedViews=false;
    std::shared_ptr<SparseResidencyBuffer> sparseResidency{};
    bool poolBacking = false;
    NativeMemoryLease memory{};
    std::shared_ptr<const SparseDescriptorTable> descriptorSparseTable{};
    bool descriptorCompactSparse=false;
    bool descriptorDeferredMetadata=false;
    std::uint64_t descriptorMetadataRecord[3]{};
    std::shared_ptr<std::atomic<std::uint32_t>> restartFreeVersion{};
};
using BufferTable = std::unordered_map<std::uint64_t, BufferResource>;
class BufferAddressIndex {
public:
    explicit BufferAddressIndex(const BufferTable &buffers):buffers_(buffers){}
    BufferAddressIndex(const BufferAddressIndex &)=delete;
    BufferAddressIndex &operator=(const BufferAddressIndex &)=delete;
    struct ResolvedPoint {
        std::uint64_t begin=0,end=0;
        const BufferResource *resource=nullptr;
    };
    const BufferResource *resolve(std::uint64_t address,std::uint64_t bytes,NSUInteger &offset,
        std::uint32_t requiredFlags=0,ResolvedPoint *point=nullptr);
    void invalidate() noexcept;
    void invalidateReferences() noexcept { references_.reset(); }
    void prepare();
    struct References {
        std::vector<std::shared_ptr<void>> slices;
        std::vector<std::shared_ptr<DescriptorViewPools>> pools;
        std::vector<std::shared_ptr<NativeAccelerationStructureTable>> accelerationStructures;
    };
    std::shared_ptr<const References> references();
private:
    struct Entry {
        std::uint64_t base,end,maxEnd,minLength;
        std::size_t order;
        const BufferResource *resource;
    };
    struct PointRange {
        std::uint64_t base,end;
        const Entry *entry;
    };
    const BufferTable &buffers_;
    std::vector<Entry> entries_;
    std::vector<PointRange> points_;
    bool built_=false,pointsAttempted_=false,pointsReady_=false;
    std::shared_ptr<const References> references_;
    void build();
    void buildPoints();
    const Entry *summarize(std::size_t first,std::size_t last);
    void search(std::size_t first,std::size_t last,std::uint64_t address,std::uint64_t end,
        const Entry *&found,std::uint32_t requiredFlags) const;
};
using TextureTable = std::unordered_map<std::uint64_t, NativeTextureStorage>;
class VideoCodec;
using VideoCodecTable = std::unordered_map<std::uint64_t, std::shared_ptr<VideoCodec>>;
// Some CPU-visible texture shapes cannot alias an MTLBuffer as a native
// texture (e.g. 3D). Keep the actual GPU-PV mapped rows and native texture
// alive together, and synchronize their contents using real Metal blits.
struct MappedTexture {
    NativeTextureStorage texture;
    id<MTLBuffer> buffer=nil;
    NSUInteger offset=0;
    TextureDescription description{};
    LinearTextureLayout layout{};
    std::shared_ptr<void> sliceLifetime;
    NativeMemoryLease sourceMemory;
    ~MappedTexture(){texture.release();[buffer release];}
};
using MappedTextureTable=std::unordered_map<std::uint64_t,std::shared_ptr<MappedTexture>>;
using SparseTable = std::unordered_map<std::uint64_t,SparseTileLayout>;
using SamplerTable = std::map<std::array<std::byte,52+sizeof(std::uint32_t)>,id<MTLSamplerState>>;

struct SubmissionBufferTable {
    BufferTable buffers;
    BufferAddressIndex addresses;
    explicit SubmissionBufferTable(const BufferTable &);
    ~SubmissionBufferTable();
    BufferAddressIndex &addressIndex();
private:
    std::once_flag prepared_;
};
struct SubmissionTextureTable {
    TextureTable textures;
    explicit SubmissionTextureTable(const TextureTable &);
    ~SubmissionTextureTable();
};
struct SubmissionPipelineTable {
    RootTable roots;
    ComputePipelineTable computePipelines;
    GraphicsPipelineTable graphicsPipelines;
    StateObjectTable stateObjects;
    SubmissionPipelineTable(const RootTable &r,const ComputePipelineTable &c,const GraphicsPipelineTable &g,const StateObjectTable &s)
        :roots(r),computePipelines(c),graphicsPipelines(g),stateObjects(s){}
};
struct SubmissionSparseTable {
    SparseTable sparse;
    std::unordered_map<std::uint64_t,id<MTLBuffer>> residencyAddresses;
    explicit SubmissionSparseTable(const SparseTable &);
};
struct SubmissionMemory {
    std::shared_ptr<const NativeMemoryLeases> buffers,textures,views,sparse;
};
struct SubmissionInputs {
    std::shared_ptr<MetalDevice> device;
    std::shared_ptr<SubmissionBufferTable> bufferTable;
    std::shared_ptr<const SubmissionTextureTable> textureTable;
    std::shared_ptr<const SubmissionPipelineTable> pipelineTable;
    std::shared_ptr<const SubmissionSparseTable> sparseTable;
    const BufferTable &buffers;
    const TextureTable &textures;
    SamplerTable samplers;
    const RootTable &roots;
    const ComputePipelineTable &computePipelines;
    const GraphicsPipelineTable &graphicsPipelines;
    const StateObjectTable &stateObjects;
    ViewTable views;
    QueryTable queries;
    const SparseTable &sparse;
    MappedTextureTable mappedTextures;
    SubmissionMemory memory;
    VideoCodecTable videoCodecs;
    SubmissionInputs(std::shared_ptr<MetalDevice>,std::shared_ptr<SubmissionBufferTable>,
        std::shared_ptr<const SubmissionTextureTable>,std::shared_ptr<const SubmissionPipelineTable>,const SamplerTable &,
        const ViewTable &,const QueryTable &,std::shared_ptr<const SubmissionSparseTable>,const MappedTextureTable &,
        SubmissionMemory,VideoCodecTable);
    ~SubmissionInputs();
    BufferAddressIndex &addressIndex(){return bufferTable->addressIndex();}
};

enum class SubmissionStatus {
    Submitted,
    InvalidRecording,
    UnsupportedCommand,
    InvalidResource,
    MetalFailure,
};

struct SubmissionResult {
    SubmissionStatus status;
    std::uint64_t completion;
};

struct NativeWait {
    id<MTLEvent> event;
    std::uint64_t value;
};
struct NativeBlitRegion {
    MTLOrigin source, destination;
    MTLSize size;
};

class ClearPipelines;
class IndirectOperations;
class ResolvePipelines;
struct NativeMetal4Batch;
struct NativeVideoBatch;

class SubmissionQueue {
public:
    using CompletionWake = std::shared_ptr<const std::function<void()>>;
    static SubmissionQueue *create(const MetalDevice &device);
    static SubmissionQueue *create(id<MTLDevice> device);
    ~SubmissionQueue();
    SubmissionQueue(const SubmissionQueue &) = delete;
    SubmissionQueue &operator=(const SubmissionQueue &) = delete;

    SubmissionResult submit(std::vector<RecordingRange> recording,std::shared_ptr<SubmissionInputs> inputs);
    SubmissionResult submitWaits(const std::vector<NativeWait> &waits);
    SubmissionResult submitSurfaceBlit(id<MTLTexture> source, id<MTLTexture> destination,
        const std::vector<NativeBlitRegion> &regions, const std::vector<NativeWait> &waits,bool opaque);
    SubmissionResult submitSparseMappings(const std::function<void(id<MTL4CommandQueue>)> &encode,
        const std::vector<id<MTLAllocation>> &resources,const std::shared_ptr<MetalDevice> &,
        const std::vector<SparseResidencyOperation> &,NativeMemoryLeases);
    bool pollCompleted();
    void abort();
    bool pollAborted();
    std::uint64_t completed() const;
    std::uint64_t submitted() const noexcept { return submitted_; }
    id<MTLSharedEvent> nativeEvent() const noexcept { return completion_; }
    id<MTLDevice> nativeDevice() const noexcept { return queue_.device; }
    bool attachCompletionRecord(const BufferResource &);
    void attachCompletionWake(CompletionWake wake) { completionWake_=std::move(wake); }
    void attachResidencySet(id<MTLResidencySet> residency);
    void attachViewerBridge(std::shared_ptr<ViewerBridge> viewer,std::uint32_t pid,std::uint64_t key){
        viewer_=std::move(viewer);viewerPid_=pid;viewerKey_=key;
    }

private:
    std::shared_ptr<ViewerBridge> viewer_;
    std::uint32_t viewerPid_=0;
    std::uint64_t viewerKey_=0;
    CompletionWake completionWake_;
    SubmissionQueue(id<MTLCommandQueue> queue, id<MTLSharedEvent> completion);
    void wakeOnCompletion(id<MTLCommandBuffer>) const;
    SubmissionResult commit(id<MTLCommandBuffer> submission, std::shared_ptr<void> lifetime = {},
        std::shared_ptr<NativeMetal4Batch> timestamps = {},std::uint64_t phaseSerial=0,
        std::shared_ptr<NativeVideoBatch> video = {});
    struct PreparedRecording;
    struct PreparationContext;
    struct RecordingSequence;
    struct CommitItem;
    SubmissionResult commitItems(CommitItem *,std::size_t,std::uint64_t,std::shared_ptr<RecordingSequence>);
    SubmissionResult commitPrepared(PreparedRecording &);
    SubmissionResult prepareRecording(PreparedRecording &,PreparationContext &,bool modern,
        const std::vector<RecordingRange> &recording,
        const BufferTable &buffers, BufferAddressIndex &addresses, const TextureTable &textures, const SamplerTable &samplers,
        const RootTable &roots, const ComputePipelineTable &computePipelines,
        const GraphicsPipelineTable &graphicsPipelines, const ViewTable &views, const QueryTable &queries,
        const SparseTable &sparse,const MappedTextureTable &mappedTextures);
    SubmissionResult submitWaitsNow(const std::vector<NativeWait> &waits);
    struct RetainedSurfaces;
    SubmissionResult submitSurfaceBlitNow(const std::shared_ptr<RetainedSurfaces> &surfaces,
        const std::vector<NativeWait> &waits);
    SubmissionResult submitSparseMappingsNow(const std::function<void(id<MTL4CommandQueue>)> &encode,
        std::shared_ptr<void> lifetime,const std::shared_ptr<MetalDevice> &,
        const std::vector<SparseResidencyOperation> &);
    struct DeferredWork {
        std::uint64_t value;
        std::function<bool()> ready;
        std::function<SubmissionResult()> issue;
        std::shared_ptr<PreparedRecording> recording;
    };
    static constexpr std::size_t NativeWindow = 64;
    SubmissionResult defer(std::function<bool()> ready, std::function<SubmissionResult()> issue,
        std::shared_ptr<PreparedRecording> recording={});
    void scheduleReady();
    void issueReady();
    void prepare(const std::shared_ptr<PreparedRecording> &,const std::shared_ptr<PreparedRecording> &parent={});
    dispatch_queue_t preparation_=nullptr;
    dispatch_queue_t submission_=nullptr;
    bool preparing_=false,preparationFailed_=false;
    bool issuingControl_=false;
    std::size_t reservedPreparations_=0,activePreparations_=0;
    id<MTLCommandQueue> queue_;
    std::vector<std::unique_ptr<PreparationContext>> idleContexts_;
    std::unique_ptr<ResolvePipelines> surfaceBlitPipelines_;
    id<MTLSharedEvent> completion_;
    id<MTLSharedEvent> execution_=nil;
    MTLSharedEventListener *completionListener_=nil;
    id<MTLBuffer> completionStorage_=nil;
    std::shared_ptr<void> completionSlice_;
    NativeMemoryLease completionMemory_;
    QueueCompletionWire *completionRecord_=nullptr;
    id<MTL4CommandQueue> metal4Queue_ = nil;
    id<MTLResidencySet> residency_ = nil;
    std::mutex mutex_;
    std::uint64_t submitted_ = 0;
    std::uint64_t issued_ = 0;
    std::uint64_t completed_ = 0;
    bool aborted_ = false;
    struct Pending {
        id<MTLCommandBuffer> buffer;
        std::uint64_t value;
        std::shared_ptr<void> lifetime;
        std::shared_ptr<NativeMetal4Batch> timestamps{};
        bool intermediate=false;
        std::shared_ptr<NativeVideoBatch> video{};
        std::shared_ptr<RecordingSequence> sequence{};
        std::size_t phase=0;
    };
    std::deque<Pending> pending_;
    std::deque<DeferredWork> deferred_;
};

} // namespace asb
