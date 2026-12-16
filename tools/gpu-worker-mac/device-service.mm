#include "device-service.h"
#include "texture-resources.h"
#include "sampler-resources.h"
#include "raytracing-resources.h"
#include "gpu-control.h"
#include "standard-surface.h"

#define BOOL ASBWindowsBOOL
#define D3D12_IGNORE_SDK_LAYERS
#include <unknwn.h>
#include <d3d12.h>
#include "native-format-record.h"
#undef D3D12_IGNORE_SDK_LAYERS
#undef BOOL

#include <atomic>
#include <mach/mach_vm.h>
#include <cstring>
#include <limits>
#include <new>
#include <algorithm>
#include <cstdio>

namespace asb {
// A real native placement heap and a single buffer view of its physical
// pages back many D3D12 buffer-only heaps. This avoids one IOGPU shmem
// allocation per tiny placed resource. Logical spans never overlap except
// when the D3D12 application intentionally aliases inside one heap.
struct PrivateHeapArena {
    id<MTLHeap> heap=nil;
    NativeMemoryLease memory;
    id<MTLBuffer> buffer=nil;
    std::uint64_t capacity=0,cursor=0;
    std::size_t live=0;
    mutable std::mutex mutex;
    std::map<std::uint64_t,std::uint64_t> freeRanges;
    ~PrivateHeapArena(){[buffer release];[heap release];}
    bool claim(std::uint64_t bytes,std::uint64_t alignment,std::uint64_t &offset,bool &reused){
        std::lock_guard<std::mutex> lock(mutex);
        for(auto it=freeRanges.begin();it!=freeRanges.end();++it){
            const auto begin=it->first;
            if(begin>UINT64_MAX-(alignment-1))continue;
            const auto aligned=(begin+alignment-1)&-alignment;
            const auto prefix=aligned-begin;
            if(prefix>it->second||bytes>it->second-prefix)continue;
            const auto suffix=it->second-prefix-bytes;
            if(suffix)freeRanges.emplace(aligned+bytes,suffix);
            if(prefix)it->second=prefix;
            else freeRanges.erase(it);
            offset=aligned;++live;reused=true;return true;
        }
        if(cursor>UINT64_MAX-(alignment-1))return false;
        const auto aligned=(cursor+alignment-1)&-alignment;
        if(aligned>capacity||bytes>capacity-aligned)return false;
        if(aligned!=cursor)freeRanges.emplace(cursor,aligned-cursor);
        offset=aligned;cursor=aligned+bytes;++live;reused=false;return true;
    }
    void releaseSpan(std::uint64_t offset,std::uint64_t bytes) noexcept{
        std::lock_guard<std::mutex> lock(mutex);
        --live;
        try{
            auto it=freeRanges.lower_bound(offset);
            if(it!=freeRanges.begin()){
                auto previous=std::prev(it);
                if(previous->first+previous->second==offset){offset=previous->first;bytes+=previous->second;freeRanges.erase(previous);}
            }
            if(it!=freeRanges.end()&&offset+bytes==it->first){bytes+=it->second;freeRanges.erase(it);}
            freeRanges.emplace(offset,bytes);
        }catch(...){/* Reclaim the entire actual native arena when its last span retires. */}
    }
    bool empty() const {std::lock_guard<std::mutex> lock(mutex);return live==0;}
};
struct PrivateHeapSpan {
    std::shared_ptr<PrivateHeapArena> arena;
    std::uint64_t offset=0,bytes=0,reserved=0;
    bool everSparse=false;
    ~PrivateHeapSpan(){if(arena&&reserved)arena->releaseSpan(offset,reserved);}
};
struct NativeSharedAllocation {
    std::shared_ptr<PrivateHeapSpan> span;
    id<MTLHeap> heap = nil;
    NativeMemoryLease memory;
    NativeTextureStorage texture;
    TextureDescription description{};
    ~NativeSharedAllocation(){texture.release();[heap release];}
};
struct ExternalHeapBacking {
    std::shared_ptr<void> lease;
    id<MTLHeap> heap = nil;
    id<MTLBuffer> buffer = nil;
    ~ExternalHeapBacking(){[buffer release];[heap release];}
};
namespace {

bool nativeRaytracingSupported(const MetalDevice &device)
{
    auto native=device.native();
    return native.supportsRaytracing&&[native supportsFamily:MTLGPUFamilyApple10]&&
        [native supportsFamily:MTLGPUFamilyMetal4]&&device.modernCompiler();
}
constexpr std::uint32_t invalidArgument = 0x80070057;
constexpr std::uint32_t outOfMemory = 0x8007000e;
constexpr std::uint32_t notImplemented = 0x80004001;
constexpr std::uint32_t deviceRemoved = 0x887a0005;

// Queue identities cross the per-client service boundary at GPU-PV context
// binding. Allocate all remote identities from one host-wide namespace.
std::atomic<std::uint64_t> nextObjectId{1};

std::uint64_t allocateObjectId()
{
    auto id = nextObjectId.load(std::memory_order_relaxed);
    do {
        if (id == std::numeric_limits<std::uint64_t>::max())
            throw std::bad_alloc();
    } while (!nextObjectId.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
    return id;
}

DeviceReply failure(std::uint32_t status)
{
    DeviceReply reply{};
    reply.status = status;
    return reply;
}

bool decodeTextureDescription(const void *input,std::size_t bytes,TextureDescription &description)
{
    if (!input || (bytes!=CastableTextureDescriptionBytes && bytes!=sizeof(description))) return false;
    description={};
    std::memcpy(&description,input,bytes);
    if(description.castableCount>std::size(description.castableFormats)||description.reserved)return false;
    if(samplerFeedbackFormat(description.format)){
        FeedbackMapLayout layout{};
        return bytes==sizeof(description)&&feedbackMapLayout(description,layout);
    }
    return !description.feedbackRegionWidth&&!description.feedbackRegionHeight&&!description.feedbackRegionDepth;
}

// Metal owns real resource/heap purgeability. Imported guest mappings are
// shared storage; they remain pinned and retain contents when merely offered.
bool canPurge(id<MTLAllocation> allocation)
{
    return allocation&&[allocation respondsToSelector:@selector(setPurgeableState:)]&&
        [allocation respondsToSelector:@selector(storageMode)]&&
        [(id<MTLResource>)allocation storageMode]==MTLStorageModePrivate;
}
MTLPurgeableState setAllocationPurgeable(id<MTLAllocation> allocation,MTLPurgeableState state)
{return [(id<MTLResource>)allocation setPurgeableState:state];}
}

void DeviceService::useSecondaryObjectNamespace()
{
    // Called before the worker connects, before any device or queue exists.
    nextObjectId.store(UINT64_C(0x0001000000000000), std::memory_order_relaxed);
}

DeviceService::~DeviceService()
{
    releaseAll();
}

std::shared_ptr<SubmissionQueue> DeviceService::queue(std::uint64_t id) const
{
    const auto found = queues_.find(id);
    return found == queues_.end() ? nullptr : found->second;
}

bool DeviceService::supportsExternalHeap(std::uint64_t device) const
{
    if (!device_ || device != deviceId_)
        return false;
    const auto native = device_->native();
    if (@available(macOS 26.4, *)) {
        if (!native.supportsPlacementSparse)
            return false;
    } else {
        return false;
    }
    return native.hasUnifiedMemory && [native supportsFamily:MTLGPUFamilyMetal4] &&
        [native sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize64] == SparsePageBytes;
}

std::uint32_t DeviceService::prepareExternalHeap(std::uint64_t device, std::uint64_t bytes,
    std::shared_ptr<void> lease, std::shared_ptr<ExternalHeapBacking> &backing, mach_port_t &memory)
{
    if (!supportsExternalHeap(device))
        return notImplemented;
    const auto native = device_->native();
    if (!lease || !bytes || (bytes & (SparsePageBytes - 1)) || bytes > native.maxBufferLength)
        return invalidArgument;
    if (!vm_page_size || bytes % vm_page_size)
        return notImplemented;

    auto owner = std::make_shared<ExternalHeapBacking>();
    owner->lease = std::move(lease);
    auto *descriptor = [MTLHeapDescriptor new];
    if (!descriptor)
        return outOfMemory;
    descriptor.type = MTLHeapTypePlacement;
    descriptor.resourceOptions = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
    descriptor.size = bytes;
    descriptor.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64;
    owner->heap = [native newHeapWithDescriptor:descriptor];
    [descriptor release];
    if (!owner->heap)
        return outOfMemory;
    owner->buffer = [owner->heap newBufferWithLength:bytes options:owner->heap.resourceOptions offset:0];
    if (!owner->buffer)
        return outOfMemory;
    auto buffer = owner->buffer;
    void *const contents = buffer.contents;
    const auto address = reinterpret_cast<mach_vm_address_t>(contents);
    if (!address || address % vm_page_size || !buffer.gpuAddress ||
        (buffer.gpuAddress & (SparsePageBytes - 1)) || buffer.length != bytes ||
        buffer.storageMode != MTLStorageModeShared || buffer.heap != owner->heap || buffer.heapOffset)
        return notImplemented;

    memory_object_size_t entryBytes = bytes;
    const auto result = mach_make_memory_entry_64(mach_task_self(), &entryBytes, address,
        VM_PROT_READ | VM_PROT_WRITE | MAP_MEM_VM_SHARE, &memory, MACH_PORT_NULL);
    if (result != KERN_SUCCESS || !MACH_PORT_VALID(memory) || entryBytes != bytes)
        return result == KERN_RESOURCE_SHORTAGE || result == KERN_NO_SPACE ? outOfMemory : notImplemented;
    std::memset(contents, 0, bytes);
    backing = std::move(owner);
    return 0;
}

DeviceReply DeviceService::adoptExternalHeap(std::uint64_t device, const std::shared_ptr<ExternalHeapBacking> &backing)
{
    if (!supportsExternalHeap(device) || !backing)
        return failure(invalidArgument);
    const auto heap = allocateObjectId();
    const auto buffer = allocateObjectId();
    BufferResource resource{backing->buffer, 0, backing->buffer.length};
    resource.ownsAllocation = false;
    resource.poolBacking = true;
    resource.sliceLifetime = backing;
    externalHeaps_.emplace(heap, backing);
    try {
        heaps_.emplace(heap, HeapResource{backing->heap,{}});
        buffers_.emplace(buffer, resource);
    } catch (...) {
        heaps_.erase(heap);
        externalHeaps_.erase(heap);
        throw;
    }
    [backing->heap retain];
    [backing->buffer retain];
    updateResidency(backing->heap, true);
    invalidateSubmissionInputs(SubmissionChange::Buffers);
    DeviceReply reply{};
    reply.values[0] = buffer;
    reply.values[1] = backing->buffer.gpuAddress;
    reply.values[2] = heap;
    return reply;
}

bool DeviceService::drainBackingWork()
{
    if (!account_ && externalHeaps_.empty())
        return true;
    const auto drained = [](const auto &queue) {
        return (queue->pollCompleted() && queue->completed() == queue->submitted()) ||
            queue->pollAborted();
    };
    return (!tiledPlacementQueue_||drained(tiledPlacementQueue_))&&
        std::all_of(queues_.begin(), queues_.end(), [&](const auto &entry) { return drained(entry.second); }) &&
        std::all_of(retiredQueues_.begin(), retiredQueues_.end(), drained);
}

void DeviceService::collectBackingRetirements()
{
    if ((account_ && !retiredQueues_.empty()) ||
        ((account_ || !externalHeaps_.empty()) && (!retiredSparseHeaps_.empty() || !retiredPrivateHeaps_.empty())))
        collectRetiredSparseHeaps();
    if (account_ && !privateArenas_.empty()) collectPrivateArenas();
}

NativeMemoryLease DeviceService::heapMemory(std::uint64_t identity) const
{
    if (const auto it=heaps_.find(identity);it!=heaps_.end()) return it->second.memory;
    if (const auto it=retiredSparseHeaps_.find(identity);it!=retiredSparseHeaps_.end()) return it->second.backing.memory;
    if (const auto it=privateHeaps_.find(identity);it!=privateHeaps_.end()) return it->second->arena->memory;
    if (const auto it=retiredPrivateHeaps_.find(identity);it!=retiredPrivateHeaps_.end()) return it->second.backing->arena->memory;
    return {};
}

std::shared_ptr<const SparseBacking> DeviceService::makeSparseBacking(SparseBackingMap spans) const
{
    if(spans.empty())return {};
    auto backing=std::make_shared<SparseBacking>();
    backing->spans=std::move(spans);
    if(account_){
        std::unordered_set<std::uint64_t> seen;
        for(const auto &span:backing->spans)
            if(seen.insert(span.second.heap).second)
                if(auto memory=heapMemory(span.second.heap))backing->memory.push_back(std::move(memory));
    }
    return backing;
}

void DeviceService::appendSparseMemory(const SparseTileLayout &layout,NativeMemoryLeases &leases) const
{
    if(layout.residency&&layout.residency->memory)leases.push_back(layout.residency->memory);
    if(layout.backing)leases.insert(leases.end(),layout.backing->memory.begin(),layout.backing->memory.end());
}

SubmissionMemory DeviceService::captureMemory()
{
    if(!account_)return {};
    const auto capture=[](std::shared_ptr<const NativeMemoryLeases> &group,auto visit){
        if(group)return;
        auto leases=std::make_shared<NativeMemoryLeases>();
        std::unordered_set<NativeMemoryCharge *> seen;
        const auto add=[&](const NativeMemoryLease &memory){
            if(memory&&seen.insert(memory.get()).second)leases->push_back(memory);
        };
        visit(add);
        group=std::move(leases);
    };
    capture(submissionMemory_.buffers,[&](const auto &add){
        for(const auto &entry:buffers_)add(entry.second.memory);
    });
    capture(submissionMemory_.textures,[&](const auto &add){
        for(const auto &entry:textures_)add(entry.second.memory);
        for(const auto &entry:mappedTextures_)add(entry.second->sourceMemory);
    });
    capture(submissionMemory_.views,[&](const auto &add){
        for(const auto &entry:viewBackings_)add(entry.second->memory);
    });
    capture(submissionMemory_.sparse,[&](const auto &add){
        for(const auto &entry:sparseResources_){
            const auto &layout=entry.second;
            if(layout.residency)add(layout.residency->memory);
            if(layout.backing)for(const auto &memory:layout.backing->memory)add(memory);
        }
    });
    return submissionMemory_;
}

void DeviceService::invalidateSubmissionInputs(SubmissionChange change)
{
    submissionInputs_.reset();
    if(change==SubmissionChange::Buffers||change==SubmissionChange::All){
        submissionBuffers_.reset();submissionMemory_.buffers.reset();
    }
    if(change==SubmissionChange::Textures||change==SubmissionChange::All){
        submissionTextures_.reset();submissionMemory_.textures.reset();
    }
    if(change==SubmissionChange::Pipelines||change==SubmissionChange::All)submissionPipelines_.reset();
    if(change==SubmissionChange::Sparse||change==SubmissionChange::All){
        submissionSparse_.reset();submissionMemory_.sparse.reset();
    }
    if(change==SubmissionChange::All)submissionMemory_.views.reset();
}

void DeviceService::releaseAll()
{
    for (const auto &entry : videoStreams_)
        if (!nativeVideoPacket(entry.second.codec->mode())) entry.second.codec->close();
    videoStreams_.clear();
    invalidateSubmissionInputs();
    offered_.clear();priorities_.clear();
    recordings_.clear();
    for(auto &entry:retiredSparseHeaps_)entry.second.point.reset();
    for(auto &entry:retiredPrivateHeaps_)entry.second.point.reset();
    queues_.clear();
    tiledPlacementQueue_.reset();
    retiredQueues_.clear();
    computePipelines_.clear();
    graphicsPipelines_.clear();
    stateObjects_.clear();
    shaders_.clear();
    roots_.clear();
    views_.clear();
    pooledViewSlots_.clear();pooledViewSources_.clear();
    viewBackings_.clear();
    compressedCastDescriptions_.clear();
    if (residency_) {
        [residency_ endResidency];
        [residency_ removeAllAllocations];
        [residency_ commit];
        [residency_ release];
        residency_ = nil;
    }
    sparseResources_.clear();
    queries_.clear();
    mappedTextures_.clear();
    privateHeaps_.clear();retiredPrivateHeaps_.clear();
    for (auto &entry : buffers_)
        [entry.second.native release];
    buffers_.clear();
    retiredMapped_.clear();
    privateArenas_.clear();[privateZeroQueue_ release];privateZeroQueue_=nil;
    for (auto &entry : textures_)
        entry.second.release();
    textures_.clear();
    for (auto &entry : heaps_)
        [entry.second.native release];
    heaps_.clear();sharedNativeAllocations_.clear();
    for(auto &entry:retiredSparseHeaps_)[entry.second.backing.native release];
    retiredSparseHeaps_.clear();
    externalHeaps_.clear();
    releasePending_ = false;
    for (auto &entry : samplers_)
        [entry.second release];
    samplers_.clear();
    device_.reset();
    deviceId_ = 0;
}

id<MTLAllocation> DeviceService::backingAllocation(std::uint64_t resource,NativeMemoryLease *memory) const
{
    if(memory)memory->reset();
    auto buffer = buffers_.find(resource);
    if (buffer != buffers_.end() && (buffer->second.ownsAllocation || buffer->second.sliceLifetime)) {
        if(memory)*memory=buffer->second.memory;
        return buffer->second.native.heap?static_cast<id<MTLAllocation>>(buffer->second.native.heap):
            static_cast<id<MTLAllocation>>(buffer->second.native);
    }
    auto texture = textures_.find(resource);
    if(texture!=textures_.end()){
        const auto &storage=texture->second;
        if(storage.ownedHeap){
            if(memory)*memory=storage.memory;
            return storage.ownedHeap;
        }
        if(!storage.primary.heap){
            auto buffer=storage.primary.buffer;
            if(buffer.heap)return nil;
            if(memory)*memory=storage.memory;
            return buffer?static_cast<id<MTLAllocation>>(buffer):static_cast<id<MTLAllocation>>(storage.primary);
        }
    }
    auto heap = heaps_.find(resource);
    if(heap!=heaps_.end()){
        if(memory)*memory=heap->second.memory;
        return heap->second.native;
    }
    auto privateHeap=privateHeaps_.find(resource);
    if(privateHeap!=privateHeaps_.end()){
        if(memory)*memory=privateHeap->second->arena->memory;
        return privateHeap->second->arena->heap;
    }
    const auto query = queries_.find(resource);
    if(query==queries_.end())return nil;
    if(memory)*memory=query->second->memory;
    return query->second->allocation();
}

std::shared_ptr<NativeSharedAllocation> DeviceService::shareNativeAllocation(std::uint64_t object,std::uint64_t bytes,
    const void *input,std::size_t inputBytes)
{
    if(!device_||!object||!bytes)return {};
    auto result=std::make_shared<NativeSharedAllocation>();
    if(inputBytes){
        const auto found=textures_.find(object);
        if(found==textures_.end()||!decodeTextureDescription(input,inputBytes,result->description))return {};
        result->texture=found->second;
        result->texture.retain();
    }else if(const auto found=privateHeaps_.find(object);found!=privateHeaps_.end()){
        if(found->second->bytes!=bytes)return {};
        result->span=found->second;
    }else if(const auto found=heaps_.find(object);found!=heaps_.end()){
        if(externalHeaps_.count(object)||found->second.native.size<bytes)return {};
        result->heap=[found->second.native retain];
        result->memory=found->second.memory;
    }else return {};
    sharedNativeAllocations_.emplace(object,false);
    return result;
}

void DeviceService::markNativeAllocationShared(std::uint64_t object)
{
    const auto found=sharedNativeAllocations_.find(object);
    if(found!=sharedNativeAllocations_.end())found->second=true;
}

DeviceReply DeviceService::importNativeAllocation(const std::shared_ptr<NativeSharedAllocation> &backing)
{
    if(!device_||!backing)return failure(invalidArgument);
    if(backing->texture.primary){
        if(backing->texture.primary.device!=device_->native())return failure(invalidArgument);
        const auto identity=allocateObjectId();
        sharedNativeAllocations_.emplace(identity,true);
        backing->texture.retain();
        try{registerTexture(identity,backing->texture,backing->description);}
        catch(...){backing->texture.release();sharedNativeAllocations_.erase(identity);throw;}
        updateResidency(backingAllocation(identity),true);
        invalidateSubmissionInputs(SubmissionChange::Textures);
        DeviceReply reply{};reply.values[0]=identity;return reply;
    }
    const auto native=backing->span?backing->span->arena->heap:backing->heap;
    if(!native||native.device!=device_->native())return failure(invalidArgument);
    const auto identity=allocateObjectId();
    sharedNativeAllocations_.emplace(identity,true);
    try {
        if(backing->span)privateHeaps_.emplace(identity,backing->span);
        else{
            auto heap=[backing->heap retain];
            try{heaps_.emplace(identity,HeapResource{heap,backing->memory});}
            catch(...){[heap release];throw;}
        }
    }catch(...){sharedNativeAllocations_.erase(identity);throw;}
    updateResidency(native,true);
    DeviceReply reply{};reply.values[0]=identity;return reply;
}

void DeviceService::updateResidency(id<MTLAllocation> allocation, bool resident)
{
    if (!residency_ || !allocation) return;
    if (resident) [residency_ addAllocation:allocation];
    else [residency_ removeAllocation:allocation];
    [residency_ commit];
}

bool DeviceService::sharedHeapSlice(std::uint64_t id) const
{
    if(privateHeaps_.count(id))return true;
    const auto shared=sharedNativeAllocations_.find(id);
    if(shared!=sharedNativeAllocations_.end()&&shared->second)return true;
    const auto buffer=buffers_.find(id);
    return buffer!=buffers_.end()&&buffer->second.sliceLifetime&&!buffer->second.ownsAllocation;
}

bool DeviceService::zeroPrivateRange(id<MTLBuffer> buffer,std::uint64_t offset,std::uint64_t bytes)
{
    if(!privateZeroQueue_){
        privateZeroQueue_=[device_->native() newCommandQueue];
        if(privateZeroQueue_&&residency_)[privateZeroQueue_ addResidencySet:residency_];
    }
    if(!privateZeroQueue_)return false;
    auto command=[privateZeroQueue_ commandBuffer];
    auto encoder=[command blitCommandEncoder];
    if(!encoder)return false;
    [encoder fillBuffer:buffer range:NSMakeRange(offset,bytes) value:0];[encoder endEncoding];
    [command commit];[command waitUntilCompleted];
    return command.status==MTLCommandBufferStatusCompleted;
}

DeviceReply DeviceService::createPlacedTiledTexture(std::uint64_t heapId,
    const TextureDescription &description,std::uint64_t offset)
{
    const auto found=heaps_.find(heapId);
    if(found==heaps_.end()||offset%SparsePageBytes||offset/SparsePageBytes>UINT32_MAX||
        ![device_->native() supportsFamily:MTLGPUFamilyMetal4])return failure(invalidArgument);
    const auto heap=found->second.native;
    if(offset>heap.size)return failure(invalidArgument);
    SparseTileLayout layout{};
    auto texture=newSparseTexture(device_->native(),description,layout);
    if(!texture)return failure(invalidArgument);
    std::shared_ptr<SparseResidencyBuffer> metadata;
    bool resident=false;
    std::uint64_t identity=0;
    const auto cleanup=[&]{
        if(identity){
            textures_.erase(identity);sparseResources_.erase(identity);compressedCastDescriptions_.erase(identity);
        }
        if(resident){updateResidency(texture,false);updateResidency(metadata->native,false);}
        [texture release];
    };
    try{
        if(layout.totalTiles>(heap.size-offset)/SparsePageBytes){
            cleanup();return failure(invalidArgument);
        }
        if(!initializeSparseResidency(*device_,layout)){
            cleanup();return failure(outOfMemory);
        }
        metadata=layout.residency;
        const auto count=static_cast<std::uint32_t>(layout.totalTiles);
        const std::vector<TileUpdateRegion> regions{{{0,0,0,0},{count,0,0,0,0}}};
        const std::vector<TileMappingRange> ranges{{0,static_cast<std::uint32_t>(offset/SparsePageBytes),count,0}};
        std::vector<MTL4UpdateSparseBufferMappingOperation> bufferOps;
        std::vector<MTL4UpdateSparseTextureMappingOperation> textureOps;
        SparseBackingMap backing;
        std::vector<SparseResidencyOperation> occupancy;
        if(!buildSparseUpdates(layout,regions,ranges,heap.size/SparsePageBytes,bufferOps,textureOps)||
            !stageSparseBackingUpdate(layout,heapId,bufferOps,textureOps,backing,occupancy)){
            cleanup();return failure(invalidArgument);
        }
        layout.backing=makeSparseBacking(std::move(backing));
        if(!tiledPlacementQueue_){
            tiledPlacementQueue_.reset(SubmissionQueue::create(*device_));
            if(!tiledPlacementQueue_){cleanup();return failure(outOfMemory);}
            tiledPlacementQueue_->attachResidencySet(residency_);
        }
        updateResidency(texture,true);updateResidency(metadata->native,true);resident=true;
        NativeMemoryLeases memory;
        appendSparseMemory(layout,memory);
        found->second.everSparse=true;
        const auto result=tiledPlacementQueue_->submitSparseMappings([texture,heap,textureOps](id<MTL4CommandQueue> queue){
            if(!textureOps.empty())[queue updateTextureMappings:texture heap:heap operations:textureOps.data() count:textureOps.size()];
        },{texture,heap},device_,occupancy,std::move(memory));
        bool completed=result.status==SubmissionStatus::Submitted;
        while(completed&&tiledPlacementQueue_->completed()<result.completion){
            [tiledPlacementQueue_->nativeEvent() waitUntilSignaledValue:result.completion timeoutMS:10];
            completed=tiledPlacementQueue_->pollCompleted();
        }
        if(!completed){
            tiledPlacementQueue_->abort();retiredQueues_.push_back(std::move(tiledPlacementQueue_));
            cleanup();return failure(deviceRemoved);
        }
        identity=allocateObjectId();
        NativeTextureStorage storage(texture);
        storage.memory=found->second.memory;
        registerTexture(identity,storage,description);
        DeviceReply reply{};
        reply.values[0]=identity;reply.values[1]=layout.mipLevels-layout.firstPacked;reply.values[2]=layout.tailTiles;
        sparseResources_.emplace(identity,std::move(layout));
        invalidateSubmissionInputs(SubmissionChange::Sparse);
        return reply;
    }catch(...){cleanup();throw;}
}

void DeviceService::collectPrivateArenas()
{
    for(auto it=privateArenas_.begin();it!=privateArenas_.end();){
        if(!(*it)->empty()){++it;continue;}
        updateResidency((*it)->heap,false);it=privateArenas_.erase(it);
    }
}

std::shared_ptr<PrivateHeapSpan> DeviceService::allocatePrivateHeap(std::uint64_t bytes,std::uint64_t alignment)
{
    if(!bytes||!alignment||(alignment&(alignment-1))||bytes>UINT64_MAX-(alignment-1))return {};
    const auto reserved=(bytes+alignment-1)&-alignment;
    auto span=std::make_shared<PrivateHeapSpan>();span->bytes=bytes;
    // Native buffer/heap spans are not reused until every actual command
    // buffer, deferred input snapshot and sparse map has released its lease.
    collectPrivateArenas();
    for(const auto &arena:privateArenas_){
        bool reused=false;std::uint64_t offset=0;
        if(!arena->claim(reserved,alignment,offset,reused))continue;
        span->arena=arena;span->offset=offset;span->reserved=reserved;
        if(reused&&!zeroPrivateRange(arena->buffer,offset,reserved))return {};
        return span;
    }
    auto arena=std::make_shared<PrivateHeapArena>();
    arena->capacity=std::max<std::uint64_t>(reserved,UINT64_C(16)*1024*1024<<std::min<std::size_t>(privateArenas_.size(),2));
    auto device=device_->native();
    if(arena->capacity>device.maxBufferLength)return {};
    constexpr auto options=MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked;
    const auto size=[device heapBufferSizeAndAlignWithLength:arena->capacity options:options];
    if(!size.size||!size.align)return {};
    auto descriptor=[MTLHeapDescriptor new];
    descriptor.type=MTLHeapTypePlacement;descriptor.resourceOptions=options;descriptor.size=size.size;
    if([device supportsFamily:MTLGPUFamilyMetal4])descriptor.maxCompatiblePlacementSparsePageSize=MTLSparsePageSize64;
    arena->heap=device_->newHeap(descriptor,arena->memory);
    if (!arena->heap && account_ && reserved<arena->capacity) {
        arena->capacity=reserved;
        const auto minimum=[device heapBufferSizeAndAlignWithLength:reserved options:options];
        if (minimum.size && minimum.align) {
            descriptor.size=minimum.size;
            arena->heap=device_->newHeap(descriptor,arena->memory);
        }
    }
    [descriptor release];
    if(!arena->heap)return {};
    arena->buffer=[arena->heap newBufferWithLength:arena->capacity options:options offset:0];
    if(!arena->buffer)return {};
    if(arena->buffer.gpuAddress&(SparsePageBytes-1)){
        std::fprintf(stderr,"Native buffer-only heap arena VA is not 64 KiB aligned\n");return {};
    }
    updateResidency(arena->heap,true);
    if(!zeroPrivateRange(arena->buffer,0,arena->capacity)){updateResidency(arena->heap,false);return {};}
    bool reused=false;std::uint64_t offset=0;
    if(!arena->claim(reserved,alignment,offset,reused)){updateResidency(arena->heap,false);return {};}
    span->arena=arena;span->offset=offset;span->reserved=reserved;
    try{privateArenas_.push_back(arena);}catch(...){updateResidency(arena->heap,false);throw;}
    return span;
}

bool DeviceService::sparseHeapUsed(std::uint64_t heap) const
{
    for(const auto &resource:sparseResources_)
        for(const auto &span:resource.second.backingSpans())if(span.second.heap==heap)return true;
    return false;
}

void DeviceService::collectRetiredSparseHeaps()
{
    // A released guest heap can still back a live reserved resource.
    // Keep its actual native allocation resident until every mapping
    // reference is gone and prior native queue work has completed.
    for(auto it=retiredQueues_.begin();it!=retiredQueues_.end();){
        if (((*it)->pollCompleted() && (*it)->completed()==(*it)->submitted()) ||
            (account_ && (*it)->pollAborted())) it=retiredQueues_.erase(it);
        else ++it;
    }
    if(retiredSparseHeaps_.empty()&&retiredPrivateHeaps_.empty())return;
    for(const auto &queue:queues_)queue.second->pollCompleted();
    if(tiledPlacementQueue_)tiledPlacementQueue_->pollCompleted();
    std::shared_ptr<const HeapRetirementPoint> point;
    const auto ready=[&](auto &entry){
        auto &retirement=entry.second.point;
        if(!retirement){
            if(sparseHeapUsed(entry.first))return false;
            if(!point){
                try{
                    auto pending=std::make_shared<HeapRetirementPoint>();
                    const auto append=[&](const std::shared_ptr<SubmissionQueue> &queue){
                        const auto value=queue->submitted();
                        if(queue->completed()<value)pending->emplace_back(queue,value);
                    };
                    for(const auto &queue:queues_)append(queue.second);
                    for(const auto &queue:retiredQueues_)append(queue);
                    if(tiledPlacementQueue_)append(tiledPlacementQueue_);
                    point=std::move(pending);
                }catch(const std::bad_alloc &){return false;}
            }
            retirement=point;
        }
        for(const auto &[queue,value]:*retirement)
            if(queue->completed()<value&&!(account_&&queue->pollAborted()))return false;
        return true;
    };
    for(auto it=retiredSparseHeaps_.begin();it!=retiredSparseHeaps_.end();){
        const auto external=externalHeaps_.find(it->first);
        if((external!=externalHeaps_.end()&&external->second.use_count()!=1)||!ready(*it)){
            ++it;continue;
        }
        updateResidency(it->second.backing.native,false);
        [it->second.backing.native release];
        if(external!=externalHeaps_.end())externalHeaps_.erase(external);
        it=retiredSparseHeaps_.erase(it);
    }
    for(auto it=retiredPrivateHeaps_.begin();it!=retiredPrivateHeaps_.end();){
        if(!ready(*it)){++it;continue;}
        it=retiredPrivateHeaps_.erase(it);
    }
    collectPrivateArenas();
}

DeviceService::PooledViewTable::iterator DeviceService::erasePooledViewSource(PooledViewTable::iterator source)
{
    pooledViewSlots_.erase({source->second.heap,source->second.slot});
    return pooledViewSources_.erase(source);
}

void DeviceService::erasePooledViewSlot(std::uint64_t heap,std::uint32_t slot)
{
    const auto found=pooledViewSlots_.find({heap,slot});
    if(found==pooledViewSlots_.end())return;
    pooledViewSources_.erase(found->second);
    pooledViewSlots_.erase(found);
}

void DeviceService::releasePooledViews(std::uint64_t resource)
{
    ViewKey key{};std::memcpy(key.data(),&resource,sizeof(resource));
    for(auto it=pooledViewSources_.lower_bound(key);it!=pooledViewSources_.end()&&
        !std::memcmp(it->first.data(),&resource,sizeof(resource));)it=erasePooledViewSource(it);
    for(auto it=pooledViewSlots_.lower_bound({resource,0});it!=pooledViewSlots_.end()&&it->first.first==resource;){
        const auto source=it->second;++it;erasePooledViewSource(source);
    }
}

void DeviceService::rememberPooledView(const ViewKey &key,std::uint64_t heap,std::uint32_t slot,
    const std::uint64_t (&record)[3])
{
    try {
        auto inserted=pooledViewSources_.emplace(key,PooledViewSource{heap,slot,{record[0],record[1],record[2]}});
        if(!inserted.second)return;
        try {
            if(!pooledViewSlots_.emplace(std::make_pair(heap,slot),inserted.first).second)
                pooledViewSources_.erase(inserted.first);
        }catch(...){pooledViewSources_.erase(inserted.first);throw;}
    }catch(const std::bad_alloc &){}
}

void DeviceService::releaseViews(std::uint64_t resource)
{
    views_.eraseResource(resource);
    releasePooledViews(resource);
    for(auto it=viewBackings_.lower_bound({resource,0,0,0,0});
        it!=viewBackings_.end()&&std::get<0>(it->first)==resource;){
        updateResidency(it->second->ordinary,false);
        submissionMemory_.views.reset();
        it=viewBackings_.erase(it);
    }
    compressedCastDescriptions_.erase(resource);
}

void DeviceService::registerTexture(std::uint64_t identity,const NativeTextureStorage &texture,const TextureDescription &description)
{
    auto storage=texture;
    storage.format=description.format;
    storage.packed4444=nativePacked4444(description)&&storage.primary.pixelFormat==MTLPixelFormatABGR4Unorm;
    if(samplerFeedbackFormat(description.format))feedbackMapLayout(description,storage.feedback);
    textures_.emplace(identity,std::move(storage));
    if(description.castableCount&&formatRecord(static_cast<DXGI_FORMAT>(description.format)).isBlockCompressed()){
        try{compressedCastDescriptions_.emplace(identity,description);}
        catch(...){textures_.erase(identity);throw;}
    }
}

bool DeviceService::makeResourceBufferView(const BufferResource &buffer,const BufferResource *counter,NativeView &view)
{
    const auto &d=view.description;
    if(d.kind!=ViewKind::RenderTarget)return makeBufferView(buffer,counter,view);
    if(counter||d.flags||!d.elementCount||!(buffer.resourceFlags&D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return false;
    const auto &row=formatRecord(static_cast<DXGI_FORMAT>(d.format));
    const auto stride=row.ordinaryCastClass;
    if(!stride||!row.primaryPixelFormat||!(row.flags&0x1000u)||d.firstElement>UINT64_MAX/stride)
        return false;
    const auto first=d.firstElement*stride,bytes=std::uint64_t(d.elementCount)*stride;
    if(first>buffer.length||bytes>buffer.length-first||first>UINT64_MAX-buffer.baseOffset)
        return false;
    const auto offset=buffer.baseOffset+first;
    if(!buffer.native||offset>buffer.native.length||bytes>buffer.native.length-offset)
        return false;
    const bool rgb96=rgb96TextureFormat(d.format);
    if(rgb96&&stride!=12)return false;
    TextureDescription ordinary{};
    ordinary.format=d.format;
    const bool packed4444=nativePacked4444(ordinary);
    if(!rgb96&&!packed4444&&buffer.native.sparseBufferTier==MTLBufferSparseTierNone){
        const auto alignment=[buffer.native.device minimumLinearTextureAlignmentForPixelFormat:row.primaryPixelFormat];
        if(!alignment||(alignment&(alignment-1))||bytes>UINT64_MAX-(alignment-1))return false;
        const auto pitch=(bytes+alignment-1)&-std::uint64_t(alignment);
        if(!(offset%alignment)&&pitch<=buffer.native.length-offset){
            auto descriptor=[MTLTextureDescriptor new];
            descriptor.textureType=MTLTextureType2D;descriptor.pixelFormat=row.primaryPixelFormat;
            descriptor.width=d.elementCount;descriptor.height=1;descriptor.resourceOptions=buffer.native.resourceOptions;
            descriptor.usage=MTLTextureUsageRenderTarget;descriptor.allowGPUOptimizedContents=NO;
            view.texture=[buffer.native newTextureWithDescriptor:descriptor offset:offset bytesPerRow:pitch];
            [descriptor release];
            if(!view.texture)return false;
            view.record[0]=view.identity;view.record[1]=d.resource;view.record[2]=d.flags;
            return true;
        }
    }
    if(bytes>UINT32_MAX)return false;
    const auto key=std::make_tuple(d.resource,static_cast<std::uint32_t>(d.firstElement),
        static_cast<std::uint32_t>(d.firstElement>>32),d.elementCount,d.format);
    auto found=viewBackings_.find(key);
    if(found==viewBackings_.end()){
        auto backing=std::make_shared<TextureViewBacking>();
        backing->baseBuffer=[buffer.native retain];
        backing->bufferOffset=offset;
        backing->bufferBytes=bytes;
        backing->bufferSlice=buffer.sliceLifetime;
        backing->bufferMemory=buffer.memory;
        backing->packed4444=packed4444;
        backing->baseFormat=backing->ordinaryFormat=d.format;
        backing->resource=d.resource;
        ordinary.width=d.elementCount;
        ordinary.height=1;
        ordinary.dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        ordinary.depthOrArraySize=ordinary.mipLevels=1;
        ordinary.sampleCount=1;
        ordinary.flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        auto *descriptor=newTextureDescriptor(device_->native(),ordinary);
        if(!descriptor)return false;
        backing->ordinary=device_->newTexture(descriptor,backing->memory);
        [descriptor release];
        if(!backing->ordinary)return false;
        found=viewBackings_.emplace(key,std::move(backing)).first;
        submissionMemory_.views.reset();
        updateResidency(found->second->ordinary,true);
    }
    view.backing=found->second;
    view.texture=[view.backing->ordinary retain];
    view.record[0]=view.identity;
    view.record[1]=d.resource;
    view.record[2]=d.flags;
    return true;
}

bool DeviceService::makeResourceTextureView(id<MTLTexture> texture,NativeView &view)
{
    const auto original=view.description;
    const auto resource=textures_.find(original.resource);
    if(resource!=textures_.end()&&packedVideoStorageFormat(resource->second.format)){
        const auto format=resource->second.format;
        if(palettizedVideoFormat(format))return false;
        const auto typed=packedVideoStorageFormat(format);
        const auto integer=format==DXGI_FORMAT_AYUV||format==DXGI_FORMAT_YUY2?DXGI_FORMAT_R8G8B8A8_UINT:
            format==DXGI_FORMAT_Y410?DXGI_FORMAT_R10G10B10A2_UINT:DXGI_FORMAT_R16G16B16A16_UINT;
        const bool renderTarget=format==DXGI_FORMAT_AYUV&&original.kind==ViewKind::RenderTarget;
        if((original.kind!=ViewKind::ShaderResource&&!renderTarget)||original.plane||
            (original.format!=typed&&original.format!=integer))return false;
        return makeTextureView(texture,view);
    }
    if(original.kind==ViewKind::UnorderedAccess&&texture.sampleCount>1&&nativeWritableMultisampleSupported(device_->native())){
        if(original.dimension!=3||original.firstMip||original.plane||!original.sliceCount||
            original.firstSlice>=texture.arrayLength)return false;
        TextureDescription description{texture.width,static_cast<std::uint32_t>(texture.height),3,original.format,
            static_cast<std::uint16_t>(texture.arrayLength),1,static_cast<std::uint32_t>(texture.sampleCount),0,0,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        MultisampleViewLayout layout{};
        if(!multisampleViewLayout(description,layout))return false;
        const auto key=std::make_tuple(original.resource,0u,0u,0u,UINT32_MAX);
        auto found=viewBackings_.find(key);
        if(found==viewBackings_.end()){
            auto backing=std::make_shared<TextureViewBacking>();
            backing->base=[texture retain];backing->baseFormat=original.format;backing->ordinaryFormat=original.format;
            backing->resource=original.resource;backing->multisample=layout;
            auto *descriptor=[MTLTextureDescriptor new];
            descriptor.textureType=MTLTextureType2DArray;
            descriptor.pixelFormat=texture.pixelFormat;
            descriptor.width=texture.width<<layout.xShift;
            descriptor.height=texture.height<<layout.yShift;
            descriptor.arrayLength=texture.arrayLength<<layout.layerShift;
            descriptor.storageMode=MTLStorageModePrivate;
            descriptor.usage=MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite|MTLTextureUsagePixelFormatView|MTLTextureUsageRenderTarget;
            backing->ordinary=device_->newTexture(descriptor,backing->memory);[descriptor release];
            if(!backing->ordinary)return false;
            found=viewBackings_.emplace(key,std::move(backing)).first;
            submissionMemory_.views.reset();
            updateResidency(found->second->ordinary,true);
        }
        const auto count=std::min<NSUInteger>(original.sliceCount,texture.arrayLength-original.firstSlice);
        view.description.firstSlice=original.firstSlice<<layout.layerShift;
        view.description.sliceCount=static_cast<std::uint32_t>(count)<<layout.layerShift;
        const auto ok=makeTextureView(found->second->ordinary,view);
        view.description=original;
        if(ok)view.backing=found->second;
        return ok;
    }
    if(texture.textureType==MTLTextureType3D&&original.dimension==4&&
        original.kind==ViewKind::UnorderedAccess&&original.firstMip<texture.mipmapLevelCount){
        const auto depth=std::max<NSUInteger>(1,texture.depth>>original.firstMip);
        if(original.firstSlice>=depth||!original.sliceCount)return false;
        const auto count=std::min<NSUInteger>(original.sliceCount,depth-original.firstSlice);
        if(original.firstSlice||count!=depth){
            const auto key=std::make_tuple(original.resource,original.firstMip,original.firstSlice,
                static_cast<std::uint32_t>(count),original.format);
            auto found=viewBackings_.find(key);
            if(found==viewBackings_.end()){
                NativeView baseView;
                baseView.description=original;baseView.description.firstSlice=0;
                baseView.description.sliceCount=static_cast<std::uint32_t>(depth);
                if(!makeTextureView(texture,baseView))return false;
                auto backing=std::make_shared<TextureViewBacking>();
                backing->base=[baseView.texture retain];backing->baseFormat=original.format;
                backing->ordinaryFormat=original.format;backing->mip=original.firstMip;
                backing->slice=original.firstSlice;backing->volumeDepth=static_cast<std::uint32_t>(count);
                backing->resource=original.resource;
                TextureDescription ordinary{};
                ordinary.width=baseView.texture.width;ordinary.height=static_cast<std::uint32_t>(baseView.texture.height);
                ordinary.dimension=4;ordinary.depthOrArraySize=static_cast<std::uint16_t>(count);
                ordinary.mipLevels=1;ordinary.sampleCount=1;ordinary.format=original.format;
                ordinary.flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                auto *descriptor=newTextureDescriptor(device_->native(),ordinary);
                if(!descriptor)return false;
                backing->ordinary=device_->newTexture(descriptor,backing->memory);[descriptor release];
                if(!backing->ordinary)return false;
                found=viewBackings_.emplace(key,std::move(backing)).first;
                submissionMemory_.views.reset();
                updateResidency(found->second->ordinary,true);
            }
            view.description.firstMip=view.description.firstSlice=0;view.description.mipCount=1;
            view.description.sliceCount=static_cast<std::uint32_t>(count);
            const auto ok=makeTextureView(found->second->ordinary,view);
            view.description=original;
            if(ok)view.backing=found->second;
            return ok;
        }
    }
    if(texture.pixelFormat==MTLPixelFormatDepth16Unorm&&original.kind==ViewKind::ShaderResource&&
        (original.format==DXGI_FORMAT_R16_UINT||original.format==DXGI_FORMAT_R16_SINT)){
        if(original.plane||texture.sampleCount!=1||!original.mipCount||!original.sliceCount||
            original.firstMip>=texture.mipmapLevelCount||original.firstSlice>=texture.arrayLength||
            (original.dimension!=2&&original.dimension!=3&&original.dimension!=5))return false;
        const auto mips=std::min<NSUInteger>(original.mipCount,texture.mipmapLevelCount-original.firstMip);
        const auto slices=original.dimension==5?std::uint64_t(original.sliceCount)*6:
            std::min<NSUInteger>(original.sliceCount,texture.arrayLength-original.firstSlice);
        if(!slices||slices>texture.arrayLength-original.firstSlice||slices>UINT16_MAX||
            (original.dimension==5&&original.firstSlice%6))return false;
        const auto key=std::make_tuple(original.resource,original.firstMip,original.firstSlice,
            static_cast<std::uint32_t>(mips),static_cast<std::uint32_t>(slices));
        auto found=viewBackings_.find(key);
        if(found==viewBackings_.end()){
            auto backing=std::make_shared<TextureViewBacking>();
            backing->base=[texture retain];backing->baseFormat=DXGI_FORMAT_D16_UNORM;
            backing->ordinaryFormat=DXGI_FORMAT_R16_UINT;backing->resource=original.resource;
            backing->mip=original.firstMip;backing->slice=original.firstSlice;
            backing->mipCount=static_cast<std::uint32_t>(mips);backing->sliceCount=static_cast<std::uint32_t>(slices);
            TextureDescription ordinary{};
            ordinary.width=std::max<NSUInteger>(1,texture.width>>original.firstMip);
            ordinary.height=static_cast<std::uint32_t>(std::max<NSUInteger>(1,texture.height>>original.firstMip));
            ordinary.dimension=3;ordinary.depthOrArraySize=static_cast<std::uint16_t>(slices);
            ordinary.mipLevels=static_cast<std::uint16_t>(mips);ordinary.sampleCount=1;ordinary.format=DXGI_FORMAT_R16_UINT;
            auto *descriptor=newTextureDescriptor(device_->native(),ordinary);
            if(!descriptor)return false;
            backing->ordinary=device_->newTexture(descriptor,backing->memory);[descriptor release];
            if(!backing->ordinary)return false;
            found=viewBackings_.emplace(key,std::move(backing)).first;
            submissionMemory_.views.reset();
            updateResidency(found->second->ordinary,true);
        }
        view.description.firstMip=view.description.firstSlice=0;
        const auto ok=makeTextureView(found->second->ordinary,view);
        view.description=original;
        if(ok)view.backing=found->second;
        return ok;
    }
    auto source=compressedCastDescriptions_.find(original.resource);
    if(source==compressedCastDescriptions_.end())
        return makeTextureView(texture,view,resource!=textures_.end()&&resource->second.packed4444);
    const auto &target=formatRecord(static_cast<DXGI_FORMAT>(original.format));
    if(target.isBlockCompressed())return makeTextureView(texture,view);
    const auto &desc=source->second;
    const auto &base=formatRecord(static_cast<DXGI_FORMAT>(desc.format));
    const auto *end=desc.castableFormats+desc.castableCount;
    if(std::find(desc.castableFormats,end,original.format)==end||
        !target.primaryPixelFormat||!base.compressedBlockBytes()||
        target.ordinaryCastClass!=base.compressedBlockBytes()||
        !base.blockWidth||!base.blockHeight||original.plane||
        original.kind==ViewKind::DepthStencil||original.dimension!=3||
        !original.mipCount||!original.sliceCount||
        original.firstMip>=texture.mipmapLevelCount||original.firstSlice>=texture.arrayLength||
        std::min<NSUInteger>(original.mipCount,texture.mipmapLevelCount-original.firstMip)!=1||
        std::min<NSUInteger>(original.sliceCount,texture.arrayLength-original.firstSlice)!=1||texture.sampleCount!=1)
        return false;
    const auto key=std::make_tuple(original.resource,original.firstMip,original.firstSlice,0u,0u);
    auto found=viewBackings_.find(key);
    if(found==viewBackings_.end()){
        auto backing=std::make_shared<TextureViewBacking>();
        backing->base=[texture retain];backing->baseFormat=desc.format;
        backing->ordinaryFormat=original.format;backing->mip=original.firstMip;backing->slice=original.firstSlice;
        TextureDescription ordinary{};
        const auto width=std::max<NSUInteger>(1,texture.width>>original.firstMip);
        const auto height=std::max<NSUInteger>(1,texture.height>>original.firstMip);
        ordinary.width=(width+base.blockWidth-1)/base.blockWidth;
        ordinary.height=(height+base.blockHeight-1)/base.blockHeight;
        ordinary.dimension=3;ordinary.depthOrArraySize=ordinary.mipLevels=1;
        ordinary.sampleCount=1;ordinary.format=original.format;ordinary.flags=desc.flags;
        auto *descriptor=newTextureDescriptor(device_->native(),ordinary);
        if(!descriptor)return false;
        // All ordinary views of this selected block subresource share one
        // native image. The base texture remains the authoritative copy.
        if(texture.textureType==MTLTextureType2DArray)descriptor.textureType=MTLTextureType2DArray;
        backing->ordinary=device_->newTexture(descriptor,backing->memory);[descriptor release];
        if(!backing->ordinary)return false;
        found=viewBackings_.emplace(key,std::move(backing)).first;
        submissionMemory_.views.reset();
        updateResidency(found->second->ordinary,true);
    }
    view.description.firstMip=view.description.firstSlice=0;
    view.description.mipCount=view.description.sliceCount=1;
    const auto ok=makeTextureView(found->second->ordinary,view);
    view.description=original;
    if(ok)view.backing=found->second;
    return ok;
}

DeviceReply DeviceService::importSharedBuffer(std::uint64_t device, void *storage,
    NSUInteger mappedLength, NSUInteger logicalLength, bool alignGpuAddress,
    std::shared_ptr<void> storageLease, bool alignmentAnchor)
{
    if (!device_ || device != deviceId_ || !storage || !storageLease ||
        !logicalLength || logicalLength > mappedLength ||
        (mappedLength & 65535) || (reinterpret_cast<std::uintptr_t>(storage) & 16383))
        return failure(invalidArgument);
    const auto identity = allocateObjectId();
    id<MTLBuffer> buffer = [device_->native() newBufferWithBytesNoCopy:storage
        length:mappedLength options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked
        deallocator:^(void *, NSUInteger) { (void)storageLease; }];
    if (!buffer)
        return failure(outOfMemory);
    const auto offset = alignGpuAddress ? ((-buffer.gpuAddress) & UINT64_C(65535)) : 0;
    if (offset > mappedLength - logicalLength) {
        [buffer release];
        return failure(outOfMemory);
    }
    try {
        BufferResource resource{buffer, offset, logicalLength};
        resource.poolBacking = true;
        if (alignmentAnchor)
            resource.transportAnchor = std::make_shared<BufferResource::TransportSlices>(logicalLength / 65536);
        else resource.sliceLifetime = std::make_shared<std::uint8_t>(0);
        buffers_.emplace(identity, std::move(resource));
    } catch (...) {
        [buffer release];
        throw;
    }
    updateResidency(buffer, true);
    invalidateSubmissionInputs(SubmissionChange::Buffers);
    DeviceReply result{};
    result.values[0] = identity;
    result.values[1] = buffer.gpuAddress + offset;
    result.values[2] = offset;
    return result;
}

DeviceReply DeviceService::importSharedBufferSlice(std::uint64_t device, std::uint64_t parent,
    void *storage, NSUInteger length)
{
    const auto found = buffers_.find(parent);
    if (!device_ || device != deviceId_ || found == buffers_.end() ||
        !found->second.transportAnchor || !storage || !length || (length & 65535))
        return failure(invalidArgument);
    const auto &base = found->second;
    const auto begin = reinterpret_cast<std::uintptr_t>(base.native.contents);
    const auto address = reinterpret_cast<std::uintptr_t>(storage);
    if (address < begin) return failure(invalidArgument);
    const auto offset = address - begin;
    if (offset < base.baseOffset || offset - base.baseOffset > base.length ||
        length > base.length - (offset - base.baseOffset) ||
        ((offset - base.baseOffset) & 65535) ||
        ((base.native.gpuAddress + offset) & 65535))
        return failure(invalidArgument);
    auto &slices = *base.transportAnchor;
    const auto first = (offset - base.baseOffset) / 65536;
    const auto count = length / 65536;
    if (first > slices.size() || count > slices.size() - first)
        return failure(invalidArgument);
    for (NSUInteger i = first; i < first + count; ++i)
        if (!slices[i].expired()) return failure(invalidArgument);
    const auto identity = allocateObjectId();
    BufferResource slice{[base.native retain], offset, length};
    slice.ownsAllocation = false;
    slice.poolBacking = true;
    try {
        slice.sliceLifetime = std::make_shared<std::uint8_t>(0);
        const auto inserted = buffers_.emplace(identity, std::move(slice));
        std::fill_n(slices.begin() + first, count, inserted.first->second.sliceLifetime);
    } catch (...) { [slice.native release]; throw; }
    invalidateSubmissionInputs(SubmissionChange::Buffers);
    DeviceReply result{};
    result.values[0] = identity;
    result.values[1] = base.native.gpuAddress + offset;
    return result;
}

DeviceReply DeviceService::releaseTransportAnchor(std::uint64_t parent)
{
    const auto found = buffers_.find(parent);
    if (found == buffers_.end() || !found->second.transportAnchor)
        return failure(invalidArgument);
    for (const auto &entry : buffers_)
        if (entry.first != parent && entry.second.native == found->second.native)
            return failure(invalidArgument);
    updateResidency(found->second.native, false);
    [found->second.native release];
    invalidateSubmissionInputs(SubmissionChange::Buffers);buffers_.erase(found);
    return {};
}

DeviceReply DeviceService::importVideoBuffer(std::uint64_t device, std::uint64_t address, std::uint64_t length,
    const DeviceService &source)
{
    if (!device_ || device != deviceId_ || !address || !length)
        return failure(invalidArgument);
    if (!viewerKey_ || source.viewerKey_ != viewerKey_ || source.viewerPid_ != viewerPid_)
        return failure(ASB_GPU_CONTROL_ACCESS_DENIED);
    if (!source.device_ || source.device_->native().registryID != device_->native().registryID)
        return failure(notImplemented);
    constexpr std::uint32_t transferFlags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
        D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
        D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | TightAlignmentResourceFlag;
    constexpr std::uint32_t unsuitableBuffer = 0x887a0004;
    bool exact = false;
    const auto found = std::find_if(source.buffers_.begin(), source.buffers_.end(), [&](const auto &entry) {
        const auto &value = entry.second;
        if (!value.native || value.native.gpuAddress > UINT64_MAX - value.baseOffset ||
            value.native.gpuAddress + value.baseOffset != address || value.length != length ||
            value.ownsAllocation || value.transportAnchor) return false;
        exact = true;
        return value.sliceLifetime && !value.queueCompletion && value.descriptorType == UINT32_MAX &&
            !(value.resourceFlags & ~transferFlags) && !value.sparseResidency &&
            value.native.storageMode == MTLStorageModeShared && value.native.contents &&
            value.baseOffset <= value.native.length && value.length <= value.native.length - value.baseOffset;
    });
    if (found == source.buffers_.end()) return failure(exact ? unsuitableBuffer : notImplemented);
    const auto &original = found->second;
    BufferResource buffer{original.native, original.baseOffset, original.length};
    buffer.ownsAllocation = false;
    buffer.sliceLifetime = original.sliceLifetime;
    buffer.memory=original.memory;
    buffer.poolBacking=original.poolBacking;
    buffer.resourceFlags=original.resourceFlags;
    const auto identity = allocateObjectId();
    buffers_.emplace(identity, std::move(buffer));
    [original.native retain];
    invalidateSubmissionInputs(SubmissionChange::Buffers);
    DeviceReply reply{};
    reply.values[0] = identity;
    return reply;
}

DeviceReply DeviceService::importSurface(std::uint64_t device, void *storage, NSUInteger length,
    std::uint32_t width, std::uint32_t height, std::uint32_t format, std::uint32_t rowPitch,
    std::shared_ptr<void> storageLease)
{
    if (!device_ || device != deviceId_ || !storage || !storageLease || !width || !height ||
        !rowPitch || !length || (length & 65535) || (reinterpret_cast<std::uintptr_t>(storage) & 16383) ||
        rowPitch * asb_surface_rows(format, height) > length)
        return failure(invalidArgument);
    auto texture = newSharedSurfaceStorage(device_->native(), storage, length, width, height, format, rowPitch,
        std::move(storageLease));
    if (!texture.primary) return failure(notImplemented);
    const auto identity = allocateObjectId();
    texture.poolBacking = true;
    try { textures_.emplace(identity, texture); }
    catch (...) { texture.release(); throw; }
    updateResidency(texture.primary.buffer, true);
    invalidateSubmissionInputs(SubmissionChange::Textures);
    DeviceReply reply{};
    reply.values[0] = identity;
    reply.values[1] = length;
    return reply;
}

bool DeviceService::mappedPayload(const std::uint64_t (&args)[8],std::vector<std::byte> &payload,std::size_t alignment) const
{
    if(args[7])return false;
    if(!args[2])return !args[3]&&!args[4];
    if(!payload.empty()||!args[4]||args[3]%alignment||args[4]%alignment||args[4]>payload.max_size())return false;
    const auto found=buffers_.find(args[2]);
    if(found==buffers_.end())return false;
    const auto &source=found->second;
    if(!source.sliceLifetime||source.transportAnchor||source.descriptorType!=UINT32_MAX||
        source.native.storageMode!=MTLStorageModeShared||!source.native.contents||
        source.baseOffset>source.native.length||source.length>source.native.length-source.baseOffset||
        args[3]>source.length||args[4]>source.length-args[3])return false;
    const auto *begin=static_cast<const std::byte *>(source.native.contents)+source.baseOffset+args[3];
    payload=std::vector<std::byte>(begin,begin+args[4]);
    return true;
}

bool DeviceService::Recording::append(std::vector<std::byte> payload,std::uint64_t extent,std::uint64_t offset)
{
    if(payload.size()&7)return false;
    if(!extent){
        if(offset||partialExtent)return false;
        if(!payload.empty())ranges.emplace_back(std::make_shared<const std::vector<std::byte>>(std::move(payload)));
        return true;
    }
    if(payload.empty()||(extent&7)||(offset&7)||extent>partial.max_size()||
        offset>extent||payload.size()>extent-offset||offset!=partial.size()||
        (partialExtent&&partialExtent!=extent))return false;
    if(!partialExtent){
        if(offset||extent<=payload.size())return false;
        partialExtent=static_cast<std::size_t>(extent);
    }
    partial.insert(partial.end(),payload.begin(),payload.end());
    if(partial.size()==partialExtent){
        ranges.emplace_back(std::make_shared<const std::vector<std::byte>>(std::move(partial)));
        partial.clear();partialExtent=0;
    }
    return true;
}

static bool sparseViewRecord(const SparseTileLayout &layout,const ViewDescription &view,NativeViewRecord &record)
{
    if(!layout.residency||!layout.residency->native)return false;
    const auto native=layout.residency->native;
    if(native.length%4||native.length>UINT32_MAX)return false;
    BufferResource occupancy{native,0,native.length};
    NativeView descriptor;
    descriptor.description.kind=ViewKind::ShaderResource;descriptor.description.dimension=1;
    descriptor.description.flags=1;descriptor.description.format=DXGI_FORMAT_R32_TYPELESS;
    descriptor.description.elementCount=static_cast<std::uint32_t>(native.length/4);
    if(!makeBufferView(occupancy,nullptr,descriptor))return false;
    std::memcpy(record.residency,descriptor.record,sizeof(record.residency));
    if(view.dimension==1){
        const auto stride=bufferViewLogicalStride(view);
        if(!stride||view.firstElement>UINT64_MAX/stride)return false;
        record.elementStride=stride;record.firstByte=view.firstElement*stride;
    }
    return true;
}

std::uint32_t DeviceService::publishTypedBufferViews(std::uint64_t buffer,std::uint64_t first,std::uint64_t count,
    const void *input,std::size_t inputBytes)
{
    auto found=buffers_.find(buffer);
    if(!device_||found==buffers_.end()||!count||count>UINT32_MAX||
        inputBytes!=count*sizeof(ViewDescription))return invalidArgument;
    auto &heap=found->second;
    if(heap.descriptorType!=0||first>heap.descriptorCount||count>heap.descriptorCount-first||
        heap.native.storageMode!=MTLStorageModeShared||!heap.native.contents)return invalidArgument;
    auto *destination=static_cast<std::byte *>(heap.native.contents)+heap.baseOffset+first*24;
    const auto *source=static_cast<const std::byte *>(input);
    for(std::uint64_t i=0;i<count;++i){
        ViewDescription view{};std::memcpy(&view,source+i*sizeof(view),sizeof(view));
        const auto resource=buffers_.find(view.resource);
        if(resource==buffers_.end()||!validViewProjection(view)||(view.reserved&&!extendedViewMetadataStride(heap.descriptorMetadataStride))||
            view.counter||view.dimension!=1||
            view.format>=192||(view.kind!=ViewKind::ShaderResource&&view.kind!=ViewKind::UnorderedAccess))
            return invalidArgument;
        const bool sparseHeap=heap.descriptorMetadataStride==sizeof(DescriptorSparseViewMetadata);
        NativeViewRecord sparseRecord{};
        if(sparseHeap){
            const auto layout=sparseResources_.find(view.resource);
            if(layout!=sparseResources_.end()&&!sparseViewRecord(layout->second,view,sparseRecord))return invalidArgument;
        }
        auto *sparseTable=heap.descriptorSparseTable?heap.descriptorSparseTable->writableRecords():nullptr;
        if(sparseRecord.residency[0]&&!sparseTable)return invalidArgument;
        const auto publishRecord=[&](const std::uint64_t *record){
            std::memcpy(destination+i*24,record,24);
            DescriptorViewMetadata metadata{};
            const bool triple=extendedViewMetadataStride(heap.descriptorMetadataStride)&&bufferTripleMetadata(view,record,metadata);
            auto *storage=static_cast<std::byte *>(heap.native.contents)+heap.baseOffset;
            const auto slot=first+i,heapCount=std::uint64_t(heap.descriptorCount);
            if(sparseHeap){
                const DescriptorSparseViewMetadata sparse{metadata,sparseRecord.firstByte,
                    static_cast<std::uint32_t>(sparseRecord.elementStride),view.firstMip,view.firstSlice,
                    sparseRecord.residency[0]?SparseViewResidentMap:0u};
                std::memcpy(storage+heapCount*24+slot*sizeof(sparse),&sparse,sizeof(sparse));
                if(sparseTable)std::memcpy(sparseTable+slot*24,sparseRecord.residency,sizeof(sparseRecord.residency));
            }else if(triple||view.reserved==StructuredSrvTripleProjection)
                std::memcpy(storage+heapCount*24+slot*sizeof(metadata),&metadata,sizeof(metadata));
        };
        ViewKey key{};std::memcpy(key.data(),&view,sizeof(view));
        if((view.kind==ViewKind::UnorderedAccess&&!view.format&&!(view.flags&1))||
            !nativeBufferViewPoolsEnabled(resource->second.native)){
            auto cached=views_.find(key);
            if(!cached){
                auto native=std::make_shared<NativeView>();
                native->description=view;native->identity=allocateObjectId();
                if(!makeBufferView(resource->second,nullptr,*native))return notImplemented;
                invalidateSubmissionInputs(SubmissionChange::None);cached=views_.insert(key,std::move(native));
            }
            publishRecord(cached->record);
            continue;
        }
        if(!heap.descriptorPools){
            auto pools=std::make_shared<DescriptorViewPools>();
            pools->pages.resize((std::uint64_t(heap.descriptorCount)+DescriptorViewPools::PageSlots-1)/DescriptorViewPools::PageSlots,nil);
            heap.descriptorPools=std::move(pools);
            invalidateSubmissionInputs(SubmissionChange::Buffers);
        }
        const auto slot=first+i,page=slot/DescriptorViewPools::PageSlots,index=slot%DescriptorViewPools::PageSlots;
        if(page>=heap.descriptorPools->pages.size())return invalidArgument;
        auto &pool=heap.descriptorPools->pages[page];
        if(!pool){
            auto descriptor=[MTLResourceViewPoolDescriptor new];
            descriptor.resourceViewCount=std::min<std::uint64_t>(DescriptorViewPools::PageSlots,
                heap.descriptorCount-page*DescriptorViewPools::PageSlots);
            NSError *poolError=nil;pool=[device_->native() newTextureViewPoolWithDescriptor:descriptor error:&poolError];[descriptor release];
            if(!pool){if(poolError)NSLog(@"Native descriptor view pool creation failed: %@",poolError);return outOfMemory;}
        }
        std::uint64_t record[3]{};
        auto cached=pooledViewSources_.find(key);
        if(cached!=pooledViewSources_.end()&&cached->second.heap==buffer&&cached->second.slot==slot){
            publishRecord(cached->second.record.data());
            continue;
        }
        erasePooledViewSlot(buffer,static_cast<std::uint32_t>(slot));
        if(cached!=pooledViewSources_.end()){
            const auto &source=cached->second;
            const auto origin=buffers_.find(source.heap);
            const auto sourcePage=source.slot/DescriptorViewPools::PageSlots;
            const auto sourceIndex=source.slot%DescriptorViewPools::PageSlots;
            if(origin!=buffers_.end()&&origin->second.descriptorPools&&sourcePage<origin->second.descriptorPools->pages.size()){
                const auto sourcePool=origin->second.descriptorPools->pages[sourcePage];
                if(sourcePool&&sourceIndex<sourcePool.resourceViewCount){
                    const auto sourceBase=sourcePool.baseResourceID._impl;
                    if(source.record[1]>=sourceBase&&source.record[1]-sourceBase==sourceIndex){
                        const auto copied=[pool copyResourceViewsFromPool:sourcePool sourceRange:NSMakeRange(sourceIndex,1)
                            destinationIndex:index]._impl;
                        const auto base=pool.baseResourceID._impl;
                        if(copied&&copied>=base&&copied-base==index){
                            std::memcpy(record,source.record.data(),sizeof(record));
                            record[1]=copied;
                            publishRecord(record);
                            continue;
                        }
                    }
                }
            }
            erasePooledViewSource(cached);
        }
        if(!makePooledBufferView(resource->second,view,pool,index,record)){
            std::fprintf(stderr,"Native pooled buffer view failed: format=%u flags=%u stride=%u resourceFlags=%u sparseTier=%ld first=%llu count=%u slot=%llu\n",
                view.format,view.flags,view.structureStride,resource->second.resourceFlags,
                static_cast<long>(resource->second.native.sparseBufferTier),static_cast<unsigned long long>(view.firstElement),
                view.elementCount,static_cast<unsigned long long>(slot));
            return notImplemented;
        }
        const auto base=pool.baseResourceID._impl;
        if(record[1]&&record[1]>=base&&record[1]-base==index)
            rememberPooledView(key,buffer,static_cast<std::uint32_t>(slot),record);
        publishRecord(record);
    }
    return 0;
}

DeviceReply DeviceService::publishPipeline(PipelineResult result)
{
    if(result.reply.status)return result.reply;
    if(!device_||device_!=result.owner||deviceId_!=result.deviceId)return failure(deviceRemoved);
    if(!result.compute&&!result.graphics&&!result.stateObject)return failure(notImplemented);
    try {
        const auto identity=allocateObjectId();
        invalidateSubmissionInputs(SubmissionChange::Pipelines);
        if(result.compute)computePipelines_.emplace(identity,std::move(result.compute));
        else if(result.graphics)graphicsPipelines_.emplace(identity,std::move(result.graphics));
        else stateObjects_.emplace(identity,std::move(result.stateObject));
        result.reply.values[0]=identity;
        return result.reply;
    } catch(const std::bad_alloc &) {return failure(outOfMemory);}
}

static id<MTLBuffer> zeroSparseDescriptorTable(id<MTLDevice> device)
{
    static std::mutex mutex;
    static id<MTLBuffer> table=nil;
    std::lock_guard<std::mutex> lock(mutex);
    if(!table){
        auto buffer=[device newBufferWithLength:std::uint64_t(sparseCompanionRange)*24
            options:MTLResourceStorageModeShared];
        if(!buffer)return nil;
        std::memset(buffer.contents,0,buffer.length);
        table=buffer;
    }
    return table.device==device?table:nil;
}

DeviceReply DeviceService::dispatch(const DeviceRequest &request,std::vector<std::byte> payload,const DeferPipeline &defer)
{
    const void *input=payload.data();
    const auto inputBytes=payload.size();
    if (inputBytes != request.dataBytes || (inputBytes && !input))
        return failure(invalidArgument);
    const auto operation = static_cast<DeviceOperation>(request.opcode);
    const auto &args = request.args;
    DeviceReply reply{};
    // Recording storage and immutable queue receipts do not change the
    // resource namespace. Reuse one retained snapshot across such work.
    switch (operation) {
    case DeviceOperation::CreateRecording:
    case DeviceOperation::AppendRecording:
    case DeviceOperation::CloseRecording:
    case DeviceOperation::ExecuteRecordings:
    case DeviceOperation::QueryCompletion:
    case DeviceOperation::QueryAllocation:
    case DeviceOperation::QueryRaytracingPrebuild:
    case DeviceOperation::QueryStateObject:
    case DeviceOperation::QueryLinearTextureLayout:
    case DeviceOperation::QueryFormatInfo:
    case DeviceOperation::QueryDeviceInfo:
    case DeviceOperation::QueryVideoCodec:
    case DeviceOperation::OpenVideoCodec:
    case DeviceOperation::SubmitVideoCodec:
    case DeviceOperation::PollVideoCodec:
    case DeviceOperation::DrainVideoCodec:
    case DeviceOperation::SetResidency:
    case DeviceOperation::OfferObject:
    case DeviceOperation::ReclaimObject:
    case DeviceOperation::QueryObjectResidency:
    case DeviceOperation::SetObjectPriority:
    case DeviceOperation::TrimOffered:
    case DeviceOperation::CreateView:
    case DeviceOperation::CreateSampler:
    case DeviceOperation::PublishTypedBufferViews:
    case DeviceOperation::CreateShader:
    case DeviceOperation::SetShaderQueryVariant:
    case DeviceOperation::SetShaderAttachmentVariant:
    case DeviceOperation::CreateHeap:
        break;
    case DeviceOperation::CreateQueue:
    case DeviceOperation::CreateBuffer:
    case DeviceOperation::CreatePlacedBuffer:
    case DeviceOperation::RegisterDescriptorHeap:
    case DeviceOperation::ReleaseMappedBuffer:
        invalidateSubmissionInputs(SubmissionChange::Buffers);
        break;
    case DeviceOperation::CreateTexture:
    case DeviceOperation::CreatePlacedTexture:
    case DeviceOperation::CreateLinearTexture:
        invalidateSubmissionInputs(SubmissionChange::Textures);
        break;
    case DeviceOperation::CreateRootSignature:
    case DeviceOperation::CreateStateObject:
    case DeviceOperation::CreateComputePipeline:
    case DeviceOperation::CreateGraphicsPipeline:
    case DeviceOperation::SetGraphicsTopologyVariant:
        invalidateSubmissionInputs(SubmissionChange::Pipelines);
        break;
    case DeviceOperation::CreateQueryHeap:
        invalidateSubmissionInputs(SubmissionChange::None);
        break;
    case DeviceOperation::UpdateSparseMappings:
    case DeviceOperation::CopySparseMappings:
        invalidateSubmissionInputs(SubmissionChange::Sparse);
        break;
    case DeviceOperation::ReleaseObject:
        if(buffers_.count(args[0]))invalidateSubmissionInputs(SubmissionChange::Buffers);
        else if(textures_.count(args[0]))invalidateSubmissionInputs(SubmissionChange::Textures);
        else if(roots_.lookup(args[0])||computePipelines_.lookup(args[0])||graphicsPipelines_.lookup(args[0])||stateObjects_.lookup(args[0]))
            invalidateSubmissionInputs(SubmissionChange::Pipelines);
        else if(!recordings_.count(args[0])&&!videoStreams_.count(args[0])&&!shaders_.count(args[0]))
            invalidateSubmissionInputs(SubmissionChange::None);
        break;
    default:
        invalidateSubmissionInputs();
        break;
    }
    try {
        switch (operation) {
        case DeviceOperation::CreateDevice: {
            if (inputBytes || device_)
                return failure(invalidArgument);
            {
                const auto *name=reinterpret_cast<const char *>(args+1);
                const auto *end=static_cast<const char *>(std::memchr(name,0,DeviceApplicationNameBytes));
                device_.reset(MetalDevice::create(end?std::string_view(name,end-name):std::string_view{},account_));
            }
            if (!device_)
                return failure(deviceRemoved);
            {
                auto *descriptor = [MTLResidencySetDescriptor new];
                NSError *nativeError = nil;
                residency_ = [device_->native() newResidencySetWithDescriptor:descriptor error:&nativeError];
                [descriptor release];
                if (residency_) [residency_ requestResidency];
            }
            deviceId_ = allocateObjectId();
            reply.values[0] = deviceId_;
            reply.values[1] = RequiredTransportFeatures&~(TransportFeatureSharedFP16|TransportFeatureSharedRGB10A2);
            reply.values[5]|=ExtendedTransportFeatureColorBlit|ExtendedTransportFeatureFramebufferLogic|
                ExtendedTransportFeatureMaskedDepthFragment|ExtendedTransportFeatureVertexRasterDisabled|ExtendedTransportFeatureAsyncRenderPipeline;
            if(nativeAtomicCopy32Supported(device_->native()))reply.values[5]|=ExtendedTransportFeatureAtomicCopy32;
            const auto alpha=queryFormatInfo(device_->native(),DXGI_FORMAT_A8_UNORM);
            if(alpha.pixelFormat==MTLPixelFormatA8Unorm&&[device_->native() supportsFamily:MTLGPUFamilyApple7]){
                const auto alignment=[device_->native() minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatA8Unorm];
                if(alignment&&!(256%alignment))reply.values[1]|=TransportFeatureSharedAlpha8;
            }
            if([device_->native() supportsFamily:MTLGPUFamilyApple10])reply.values[1]|=TransportFeatureGuardBandPipeline;
            if(nativeFamily10Features(device_->native()))reply.values[1]|=TransportFeatureSamplerCoordinates;
            if(![device_->native() supportsFamily:MTLGPUFamilyApple11]||nativeFamily10Features(device_->native()))
                reply.values[1]|=TransportFeatureDescriptorMetadata|TransportFeatureSamplerMetadata|TransportFeatureCustomBorder|TransportFeaturePackedBorder|TransportFeaturePackedBorderGate;
            if([device_->native() supportsFamily:MTLGPUFamilyMetal4]&&
                [device_->native() sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize64]==SparsePageBytes){
                reply.values[1]|=TransportFeatureSparseResidency|TransportFeatureCompactSparseDescriptors;
                reply.values[5]|=ExtendedTransportFeatureTiledPlacement;
            }
            if([device_->native() supportsFamily:MTLGPUFamilyApple7])reply.values[1]|=TransportFeatureGDeflate;
            if(nativeSamplerFeedbackSupported(device_->native())){
                reply.values[1]|=TransportFeatureSamplerFeedback;
                if(nativeFamily10Features(device_->native()))reply.values[1]|=TransportFeaturePointMipReduction|TransportFeatureUnclampedViews;
            }
            if([device_->native() supportsFamily:MTLGPUFamilyApple7]){
                reply.values[1]|=TransportFeatureLineExpansion|TransportFeatureConservativeRaster|TransportFeatureLogicalVisibility|TransportFeatureLogicalOutputlessVisibility|
                    TransportFeatureConservativeDrawable|TransportFeatureConservativeStreamOutput|TransportFeatureConservativeCapture|TransportFeatureConservativeReplay|TransportFeatureConservativeSidecar;
                if(![device_->native() supportsTextureSampleCount:projectedRasterSamples]&&
                    [device_->native() supportsTextureSampleCount:projectedNativeSampleGroup])
                    reply.values[1]|=TransportFeatureForcedRasterCoverage|TransportFeatureRasterSamplePattern|
                        TransportFeatureProjectedWireframe|TransportFeatureAliasedGeometryRaster|TransportFeatureComposedGeometryRaster;
            }
            if(device_->native().areProgrammableSamplePositionsSupported){
                reply.values[1]|=TransportFeatureSampleBroadcast;
                if(reply.values[1]&TransportFeatureConservativeRaster)
                    reply.values[1]|=TransportFeatureConservativeBroadcast;
            }
            const auto samplerCapacity=nativeSamplerHeapCapacity(device_->native(),false);
            const auto staticSamplerCapacity=nativeSamplerHeapCapacity(device_->native(),true);
            if(samplerCapacity>=4000&&staticSamplerCapacity>=2048){
                reply.values[1]|=TransportFeatureLargeSamplerHeaps;
                reply.values[2]=samplerCapacity;
                reply.values[3]=staticSamplerCapacity;
            }
            if((reply.values[1]&TransportFeatureLineExpansion)&&(reply.values[1]&TransportFeaturePointMipReduction)&&
                (reply.values[1]&TransportFeatureUnclampedViews)&&(reply.values[1]&TransportFeatureLargeSamplerHeaps)){
                for(NSUInteger samples=1;samples<=32;samples*=2)
                    if([device_->native() supportsTextureSampleCount:samples])reply.values[4]|=samples;
                if(reply.values[4]&1u){
                    reply.values[1]|=TransportFeatureInterface102;
                    const auto rgb=queryFormatInfo(device_->native(),DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
                    if([device_->native() supportsFamily:MTLGPUFamilyMetal4]&&
                        rgb.pixelFormat==MTLPixelFormatRGB9E5Float&&(rgb.properties&0x1b800u)==0x1b800u&&
                        (rgb.sampleCounts&~3u)){
                        reply.values[1]|=TransportFeatureInterface107|TransportFeatureInterface110|TransportFeatureIndirectIncrementingConstant;
                        const auto native=[device_->native() heapBufferSizeAndAlignWithLength:1
                            options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
                        if(native.align&&native.align<=256&&!(native.align&(native.align-1))&&native.size&&native.size<=256)
                            reply.values[1]|=TransportFeatureTightAlignment;
                    }
                }
            }
            if(nativeWritableMultisampleSupported(device_->native()))
                reply.values[1]|=TransportFeatureWritableMultisample;
            if(nativeRaytracingSupported(*device_)){
                reply.values[1]|=TransportFeatureRaytracing11;
                constexpr auto metadata=TransportFeatureDescriptorMetadata|TransportFeatureSamplerMetadata|TransportFeatureCustomBorder;
                if((reply.values[1]&metadata)==metadata)reply.values[5]|=ExtendedTransportFeatureRayLocalMetadata;
            }
            if([device_->native() supportsVertexAmplificationCount:2])reply.values[1]|=TransportFeatureViewInstancing;
            if([device_->native() supportsFamily:MTLGPUFamilyApple7]&&device_->atomic64Lock()){
                reply.values[1]|=TransportFeatureAtomic64;
                if(reply.values[1]&TransportFeatureRaytracing11)reply.values[1]|=TransportFeatureRaytracingAtomic64;
                if(reply.values[1]&TransportFeatureRaytracing11)reply.values[5]|=ExtendedTransportFeatureRayLibraryLinkage;
            }
            if((reply.values[1]&TransportFeatureInterface110)&&device_->workGraphsSupported())
                reply.values[1]|=TransportFeatureWorkGraphs;
            reply.values[5]|=(RequiredExtendedTransportFeatures&~ExtendedTransportFeatureWriteCombineMapping)|ExtendedTransportFeatureVertexFetch;
            if([device_->native() supportsFamily:MTLGPUFamilyApple7])reply.values[5]|=ExtendedTransportFeatureMeshStatisticsCapture|ExtendedTransportFeatureGeometryStatisticsCapture|ExtendedTransportFeatureCullDistanceStatistics|ExtendedTransportFeatureGeometryClipStatistics|ExtendedTransportFeatureTessellationPointOutput|ExtendedTransportFeatureDomainStreamCapture|ExtendedTransportFeatureStreamOutputCapture|ExtendedTransportFeatureMeshCullStatistics|ExtendedTransportFeatureTessellationStatisticsCapture|ExtendedTransportFeatureRasterizedStreamOutputCapture|ExtendedTransportFeatureListPrimitiveRestart|ExtendedTransportFeatureWideStreamOutput|ExtendedTransportFeatureTriangleAdjacencyProjection|ExtendedTransportFeatureGeometryPatchProjection|ExtendedTransportFeatureInstancedStreamOutputCapture;
            break;
        }
        case DeviceOperation::CreateQueue: {
            if (inputBytes || !device_ || args[0] != deviceId_)
                return failure(invalidArgument);
            std::shared_ptr<SubmissionQueue> queue(SubmissionQueue::create(*device_));
            if (!queue)
                return failure(outOfMemory);
            if(args[1]){
                const auto mapped=buffers_.find(args[1]);
                if(mapped==buffers_.end()||!queue->attachCompletionRecord(mapped->second))return failure(invalidArgument);
                mapped->second.queueCompletion=true;
            }
            queue->attachResidencySet(residency_);
            queue->attachViewerBridge(viewer_,viewerPid_,viewerKey_);
            const auto id = allocateObjectId();
            queues_.emplace(id, std::move(queue));
            reply.values[0] = id;
            break;
        }
        case DeviceOperation::CreateBuffer: {
            if (inputBytes || !device_ || args[0] != deviceId_ || !args[1] ||
                args[2] > static_cast<std::uint64_t>(BufferStorage::Shared))
                return failure(invalidArgument);
            const auto storage = static_cast<BufferStorage>(args[2]);
            const MTLResourceOptions options = (storage == BufferStorage::Shared
                ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate) | MTLResourceHazardTrackingModeTracked;
            const auto identity = allocateObjectId();
            NativeMemoryLease memory;
            id<MTLBuffer> buffer = device_->newBuffer(args[1],options,memory);
            if (!buffer)
                return failure(outOfMemory);
            try {
                BufferResource resource{buffer,0,buffer.length};
                resource.memory=memory;
                buffers_.emplace(identity,std::move(resource));
            } catch (...) {
                [buffer release];
                throw;
            }
            updateResidency(buffer, true);
            reply.values[0] = identity;
            reply.values[1] = buffer.gpuAddress;
            break;
        }
        case DeviceOperation::CreateTexture: {
            TextureDescription description{};
            if (!device_ || args[0] != deviceId_ || args[7]>1 || !decodeTextureDescription(input,inputBytes,description))
                return failure(invalidArgument);
            std::uint64_t registeredBytes=0,alignment=0;
            if(args[7]&&(description.dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||description.width>UINT32_MAX||
                description.sampleCount!=1||description.sampleQuality||description.layout!=D3D12_TEXTURE_LAYOUT_UNKNOWN||
                description.castableCount||samplerFeedbackFormat(description.format)||
                !asb_native_texture_shape(static_cast<std::uint32_t>(description.width),description.height,description.format,
                    std::uint32_t(description.depthOrArraySize)<<16|description.mipLevels,description.flags)||
                !resourceAllocation(device_->native(),description,0,registeredBytes,alignment)))
                return failure(invalidArgument);
            const auto identity = allocateObjectId();
            NativeTextureStorage texture;
            if(planarVideoPlanes(description.format)>1)texture=newPlanarTextureStorage(*device_,description);
            else{
                auto *descriptor=newTextureDescriptor(device_->native(),description);
                if(!descriptor)return failure(notImplemented);
                texture.primary=device_->newTexture(descriptor,texture.memory);[descriptor release];
            }
            if(!texture.primary)return failure(outOfMemory);
            try{registerTexture(identity,texture,description);}
            catch(...){texture.release();throw;}
            updateResidency(backingAllocation(identity),true);
            reply.values[0] = identity;
            reply.values[1] = registeredBytes;
            break;
        }
        case DeviceOperation::QueryLinearTextureLayout: {
            TextureDescription description{};
            if(!device_||args[0]!=deviceId_||!decodeTextureDescription(input,inputBytes,description))
                return failure(invalidArgument);
            LinearTextureLayout layout{};LinearSubresourceLayout first{};std::uint64_t bytes=0;
            if(!linearTextureLayout(device_->native(),description,layout,args[1],args[2])||
                !describeLinearTexture(description,layout,0,first,bytes))return failure(notImplemented);
            reply.values[0]=first.rowPitch;reply.values[1]=bytes;reply.values[2]=first.imagePitch;
            reply.values[3]=bytes;std::memcpy(&reply.values[4],layout.planes,sizeof(layout.planes));
            reply.values[6]=layout.fixedRowPitch;reply.values[7]=layout.fixedImagePitch;
            break;
        }
        case DeviceOperation::CreateLinearTexture: {
            const auto parent=buffers_.find(args[0]);
            TextureDescription description{};
            if(!device_||parent==buffers_.end()||!decodeTextureDescription(input,inputBytes,description)||
                linearDepthFormat(description.format))
                return failure(invalidArgument);
            const auto &base=parent->second;
            LinearTextureLayout layout{};LinearSubresourceLayout first{};std::uint64_t bytes=0;
            if(!linearTextureLayout(device_->native(),description,layout,args[2],args[3])||
                !describeLinearTexture(description,layout,0,first,bytes)||
                args[1]>base.length||bytes>base.length-args[1])return failure(invalidArgument);
            auto nativeDescription=description;
            if(nativeDescription.layout==D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)
                nativeDescription.layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
            auto texture=newLinearTexture(base.native,base.baseOffset+args[1],nativeDescription,layout);
            texture.poolBacking=texture.primary && base.poolBacking;
            if (texture.primary) texture.memory=base.memory;
            std::shared_ptr<MappedTexture> staged;
            if(!texture.primary){
                if(planarVideoPlanes(description.format)>1)texture=newPlanarTextureStorage(*device_,nativeDescription);
                else{
                    if(nativeDescription.layout==D3D12_TEXTURE_LAYOUT_ROW_MAJOR)
                        nativeDescription.layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
                    auto *descriptor=newTextureDescriptor(device_->native(),nativeDescription);
                    if(!descriptor)return failure(notImplemented);
                    texture.primary=device_->newTexture(descriptor,texture.memory);[descriptor release];
                }
                if(!texture.primary)return failure(outOfMemory);
                try{staged=std::make_shared<MappedTexture>();}
                catch(...){texture.release();throw;}
                texture.retain();staged->texture=texture;staged->buffer=[base.native retain];
                staged->sourceMemory=base.memory;
                staged->offset=base.baseOffset+args[1];staged->description=description;
                staged->layout=layout;staged->sliceLifetime=base.sliceLifetime;
            }
            texture.sliceLifetime=base.sliceLifetime;
            const auto identity=allocateObjectId();
            try{registerTexture(identity,texture,description);if(staged)mappedTextures_.emplace(identity,staged);}
            catch(...){textures_.erase(identity);compressedCastDescriptions_.erase(identity);texture.release();throw;}
            if(staged)updateResidency(backingAllocation(identity),true);
            reply.values[0]=identity;reply.values[1]=first.rowPitch;reply.values[2]=first.imagePitch;
            reply.values[3]=bytes;std::memcpy(&reply.values[4],layout.planes,sizeof(layout.planes));
            reply.values[6]=layout.fixedRowPitch;reply.values[7]=layout.fixedImagePitch;
            break;
        }
        case DeviceOperation::CreateSampler: {
            if (!device_ || args[0] != deviceId_ || inputBytes != sizeof(D3D12_SAMPLER_DESC)||
                (args[1]&~std::uint64_t(SamplerUintBorder|SamplerNonNormalized))||args[2]>3)
                return failure(invalidArgument);
            D3D12_SAMPLER_DESC description{};
            std::memcpy(&description, input, sizeof(description));
            const auto flags=static_cast<std::uint32_t>(args[1]);
            auto getSampler=[&](const D3D12_SAMPLER_DESC &desc)->id<MTLSamplerState>{
                SamplerTable::key_type key{};
                static_assert(sizeof(key)==sizeof(desc)+sizeof(flags));
                std::memcpy(key.data(),&desc,sizeof(desc));
                std::memcpy(key.data()+sizeof(desc),&flags,sizeof(flags));
                auto found=samplers_.find(key);
                if(found==samplers_.end()){
                    id<MTLSamplerState> sampler=newSampler(device_->native(),desc,flags);
                    if(!sampler)return nil;
                    try{invalidateSubmissionInputs(SubmissionChange::None);found=samplers_.emplace(key,sampler).first;}
                    catch(...){[sampler release];throw;}
                }
                return found->second;
            };
            D3D12_SAMPLER_DESC primary=description,companion{},packedTransparent{};
            std::uint32_t metadata=0;
            const bool reduction=pointMipReductionFilter(description.Filter);
            if(reduction&&(args[2]!=3||flags||!nativeFamily10Features(device_->native())))return failure(notImplemented);
            bool packed=false,custom=false;
            if(reduction){
                primary.Filter=static_cast<D3D12_FILTER>(std::uint32_t(description.Filter)|1u);
                companion=primary;
                companion.Filter=static_cast<D3D12_FILTER>(std::uint32_t(primary.Filter)&~0x40u);
                companion.MipLODBias=0;companion.MinLOD=0;companion.MaxLOD=std::numeric_limits<float>::max();companion.MaxAnisotropy=1;
                metadata=SamplerMetadataPointMipReduction;
                const bool border=description.AddressU==D3D12_TEXTURE_ADDRESS_MODE_BORDER||
                    description.AddressV==D3D12_TEXTURE_ADDRESS_MODE_BORDER||description.AddressW==D3D12_TEXTURE_ADDRESS_MODE_BORDER;
                if(border){
                    const auto &color=description.BorderColor;
                    const bool black=color[0]==0&&color[1]==0&&color[2]==0&&(color[3]==0||color[3]==1);
                    const bool white=color[0]==1&&color[1]==1&&color[2]==1&&color[3]==1;
                    if(!black&&!white){
                        if(!std::all_of(color,color+4,[](float value){return value>=0.0f&&value<=1.0f;}))
                            return failure(invalidArgument);
                        packed=true;
                        packedTransparent=companion;
                        for(unsigned i=0;i<4;++i){
                            primary.BorderColor[i]=0.0f;packedTransparent.BorderColor[i]=0.0f;companion.BorderColor[i]=1.0f;
                        }
                        metadata|=SamplerMetadataCustomBorder;
                    }else{
                        auto neutral=companion;
                        packed=packedBorderCompanions(neutral,flags,packedTransparent,companion);
                        if(packed)metadata|=SamplerMetadataCustomBorder|SamplerMetadataPackedOpaqueBlack;
                    }
                }
                custom=true;
            }else{
                packed=args[2]>=2&&packedBorderCompanions(description,flags,packedTransparent,companion);
                custom=packed||(args[2]&&customBorderCompanion(description,flags,primary,companion,metadata));
                if(packed)metadata=SamplerMetadataCustomBorder|SamplerMetadataPackedOpaqueBlack;
                if(!custom&&args[2]==3&&!flags&&(std::uint32_t(description.Filter)&~0x15u)==0x80u){
                    companion.Filter=D3D12_FILTER_MIN_MAG_MIP_POINT;
                    companion.AddressU=companion.AddressV=companion.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    companion.MaxAnisotropy=1;companion.ComparisonFunc=D3D12_COMPARISON_FUNC_NEVER;
                    companion.MaxLOD=std::numeric_limits<float>::max();
                    metadata|=SamplerMetadataUnclampedMip;
                    custom=true;
                }else if(!custom&&args[2]==3&&!flags&&((std::uint32_t(description.Filter)&~0x14u)==0||
                    description.Filter==D3D12_FILTER_MINIMUM_MIN_MAG_MIP_POINT||description.Filter==D3D12_FILTER_MAXIMUM_MIN_MAG_MIP_POINT||
                    description.Filter==D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR||description.Filter==D3D12_FILTER_MIN_MAG_MIP_LINEAR)){
                    metadata=SamplerMetadataUnclampedMip;
                    if(description.MipLODBias!=0||description.MinLOD>0||description.MaxLOD<D3D12_REQ_MIP_LEVELS){
                        companion=description;
                        companion.MipLODBias=0;companion.MinLOD=0;companion.MaxLOD=std::numeric_limits<float>::max();
                        custom=true;
                    }
                }
            }
            const auto sampler=getSampler(primary);
            if(!sampler)return failure(notImplemented);
            std::uint64_t record[3]{};
            samplerRecord(sampler,description,record);
            std::memcpy(reply.values,record,sizeof(record));
            if(args[2]){
                if(custom){
                    const auto alternate=getSampler(companion);
                    if(!alternate)return failure(notImplemented);
                    samplerRecord(alternate,companion,record);
                }
                std::memcpy(reply.values+3,record,sizeof(record));
                reply.values[6]=metadata;
                if(packed){
                    const auto transparent=getSampler(packedTransparent);
                    if(!transparent)return failure(notImplemented);
                    samplerRecord(transparent,packedTransparent,record);
                    reply.values[7]=record[0];
                }
            }
            break;
        }
        case DeviceOperation::CreateView: {
            if (!device_ || args[0] != deviceId_ || args[1]>1 || inputBytes != sizeof(ViewDescription))
                return failure(invalidArgument);
            ViewDescription d{};
            std::memcpy(&d, input, sizeof(d));
            if (!d.resource || !validViewProjection(d) || d.format >= 192 ||
                d.kind > ViewKind::DepthStencil || d.dimension < 1 || d.dimension > 5)
                return failure(invalidArgument);
            ViewKey key{};
            std::memcpy(key.data(), &d, sizeof(d));
            auto found = views_.find(key);
            if (!found) {
                auto view = std::make_shared<NativeView>();
                view->description = d;
                view->identity = allocateObjectId();
                if (d.dimension == 1) {
                    auto buffer = buffers_.find(d.resource);
                    auto counter = buffers_.find(d.counter);
                    if (buffer == buffers_.end() || (d.counter && counter == buffers_.end()))
                        return failure(invalidArgument);
                    if (!makeResourceBufferView(buffer->second, d.counter ? &counter->second : nullptr, *view)) {
                        const auto &base=buffer->second;
                        std::fprintf(stderr,"Native buffer view failed: kind=%u format=%u flags=%u resourceFlags=%u resource=%llu first=%llu count=%u stride=%u counter=%llu counterOffset=%llu length=%llu nativeLength=%llu sparseTier=%ld\n",
                            static_cast<unsigned>(d.kind),d.format,d.flags,base.resourceFlags,
                            static_cast<unsigned long long>(d.resource),static_cast<unsigned long long>(d.firstElement),
                            d.elementCount,d.structureStride,static_cast<unsigned long long>(d.counter),
                            static_cast<unsigned long long>(d.counterOffset),static_cast<unsigned long long>(base.length),
                            static_cast<unsigned long long>(base.native.length),static_cast<long>(base.native.sparseBufferTier));
                        return failure(notImplemented);
                    }
                } else {
                    auto texture = textures_.find(d.resource);
                    if(texture==textures_.end())return failure(invalidArgument);
                    const auto &feedback=texture->second.feedback;
                    const bool feedbackView=samplerFeedbackFormat(d.format);
                    if(feedbackView){
                        const auto paired=textures_.find(d.counter);
                        if(feedback.format!=d.format||d.kind!=ViewKind::UnorderedAccess||d.dimension!=3||
                            d.firstMip||d.mipCount!=1||d.firstSlice||d.sliceCount!=feedback.slices||d.plane)
                            return failure(invalidArgument);
                        if(d.counter&&(paired==textures_.end()||paired->second.feedback.format||
                            paired->second.primary.width!=feedback.width||
                            paired->second.primary.height!=feedback.height||
                            paired->second.primary.arrayLength!=feedback.slices||
                            paired->second.primary.mipmapLevelCount!=feedback.mipLevels||
                            paired->second.primary.sampleCount!=1))return failure(invalidArgument);
                    }else if(d.counter||feedback.format)return failure(invalidArgument);
                    auto native=texture->second.chroma?texture->second.plane(d.plane):texture->second.primary;
                    if(!native)return failure(invalidArgument);
                    const auto originalPlane=view->description.plane;
                    if(texture->second.chroma)view->description.plane=0;
                    if(feedbackView)view->description.format=DXGI_FORMAT_R32_UINT;
                    const bool created=makeResourceTextureView(native,*view);
                    view->description.format=d.format;
                    view->description.plane=originalPlane;
                    if (!created) {
                        std::fprintf(stderr,"Native texture view failed: kind=%u dimension=%u format=%u flags=%u resource=%llu mip=%u+%u slice=%u+%u plane=%u nativeFormat=%lu nativeType=%lu nativeUsage=%lu nativeMips=%lu nativeSlices=%lu nativeSparseTier=%ld\n",
                            static_cast<unsigned>(d.kind),d.dimension,d.format,d.flags,static_cast<unsigned long long>(d.resource),
                            d.firstMip,d.mipCount,d.firstSlice,d.sliceCount,d.plane,
                            static_cast<unsigned long>(native.pixelFormat),static_cast<unsigned long>(native.textureType),
                            static_cast<unsigned long>(native.usage),static_cast<unsigned long>(native.mipmapLevelCount),
                            static_cast<unsigned long>(native.arrayLength),static_cast<long>(native.sparseTextureTier));
                        return failure(notImplemented);
                    }
                }
                invalidateSubmissionInputs(SubmissionChange::None);found = views_.insert(key, std::move(view));
            }
            NativeViewRecord record{};
            std::memcpy(record.view,found->record,sizeof(record.view));
            if(args[1]&&(d.kind==ViewKind::ShaderResource||d.kind==ViewKind::UnorderedAccess)){
                const auto sparse=sparseResources_.find(d.resource);
                if(sparse!=sparseResources_.end()&&!sparseViewRecord(sparse->second,d,record))return failure(invalidArgument);
            }
            std::memcpy(reply.values,&record,args[1]?sizeof(record):sizeof(record.view));
            break;
        }
        case DeviceOperation::QueryAllocation: {
            TextureDescription description{};
            if (!device_ || args[0] != deviceId_ || !decodeTextureDescription(input,inputBytes,description))
                return failure(invalidArgument);
            if(args[2]){
                if(args[2]!=1||description.layout!=D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE||
                    (args[1]&&args[1]!=SparsePageBytes)||
                    ![device_->native() supportsFamily:MTLGPUFamilyMetal4])return failure(invalidArgument);
                SparseTileLayout layout{};
                auto texture=newSparseTexture(device_->native(),description,layout);
                if(!texture)return failure(invalidArgument);
                [texture release];
                reply.values[0]=layout.totalTiles*SparsePageBytes;reply.values[1]=SparsePageBytes;
            }else if (!resourceAllocation(device_->native(), description, args[1], reply.values[0], reply.values[1]))
                return failure(invalidArgument);
            break;
        }
        case DeviceOperation::QueryRaytracingPrebuild: {
            RaytracingPrebuildWire sizes{};
            if(!device_||args[0]!=deviceId_||!raytracingPrebuildInfo(*device_,input,inputBytes,sizes))
                return failure(invalidArgument);
            reply.values[0]=sizes.resultBytes;
            reply.values[1]=sizes.scratchBytes;
            reply.values[2]=sizes.updateScratchBytes;
            break;
        }
        case DeviceOperation::QueryVideoCodec:
        case DeviceOperation::OpenVideoCodec: {
            const bool query = operation == DeviceOperation::QueryVideoCodec;
            const auto mode = static_cast<VideoPacketMode>(args[1]);
            if (!device_ || args[0] != deviceId_ || args[1] > static_cast<std::uint64_t>(VideoPacketMode::NativeEncode) ||
                (query && mode != VideoPacketMode::Sample && mode != VideoPacketMode::NativeEncode) ||
                args[2] > (query ? 1u : VideoDecodeRealtimeSpecified | VideoDecodeRealtime) || std::any_of(args + 3, args + 8, [](auto value){ return value != 0; }) ||
                inputBytes < sizeof(VideoCodecDescription) ||
                inputBytes > sizeof(VideoCodecDescription) + 65536) return failure(invalidArgument);
            VideoCodecDescription description{};
            std::memcpy(&description, input, sizeof(description));
            const bool nativeEncode = mode == VideoPacketMode::NativeEncode;
            if (nativeEncode && ((!query && args[2]) || inputBytes == sizeof(description) || description.direction != VideoDirection::Encode ||
                description.codec != videoFourcc('a', 'v', 'c', '1') || description.format != DXGI_FORMAT_NV12))
                return failure(invalidArgument);
            if (query) {
                const auto bytes = inputBytes - sizeof(VideoCodecDescription);
                if (args[2] && !nativeEncode) {
                    reply.values[0] = VideoCodec::codecProperties(description,
                        static_cast<const std::byte *>(input) + sizeof(description), bytes, reply.values[2]);
                } else {
                    reply.values[0] = bytes ? VideoCodec::supportsConfiguration(description,
                        static_cast<const std::byte *>(input) + sizeof(description), bytes, nativeEncode,
                        args[2] ? &reply.values[2] : nullptr) : VideoCodec::supports(description);
                }
                reply.values[1] = VideoCodecNativeDecodeStatistics | VideoCodecNativeVp9 | VideoCodecRgbProcessing |
                    VideoCodecPresentationOrder | VideoCodecMftEncode | VideoCodecAvcPresentationOrder | VideoCodecConfigurationQuery |
                    VideoCodecMftEncodeConfiguration | VideoCodecMftProperties | VideoCodecYuv420Processing;
                if (nativeEncode && reply.values[0]) reply.values[1] |= VideoCodecNativeEncode;
                if (reply.values[0] && description.direction == VideoDirection::Decode &&
                    description.codec == videoFourcc('a', 'v', '0', '1'))
                    reply.values[1] |= VideoCodecNativeAv1;
                if (description.direction == VideoDirection::Decode && description.codec == videoFourcc('h', 'v', 'c', '1') &&
                    std::uint64_t(description.width) * description.height <= 35651584u) {
                    if (description.format == DXGI_FORMAT_NV12 || description.format == DXGI_FORMAT_P010)
                        reply.values[1] |= VideoCodecNativeHevc | VideoCodecNativeHevcExtendedReferences;
                    else if (hevcSurfaceChroma(description.format) != 1)
                        reply.values[1] |= VideoCodecNativeHevc | VideoCodecNativeHevcExtendedReferences |
                            VideoCodecNativeHevcRangeExtensions;
                }
                break;
            }
            OSStatus native = 0;
            auto codec = VideoCodec::open(device_, description,
                static_cast<const std::byte *>(input) + sizeof(description), inputBytes - sizeof(description), native, mode, args[2]);
            if (!codec) {
                reply.status = notImplemented;
                reply.values[0] = static_cast<std::uint32_t>(native);
                break;
            }
            const auto identity = allocateObjectId();
            videoStreams_.emplace(identity, VideoStream{std::move(codec), {}});
            if (nativeVideoPacket(mode)) invalidateSubmissionInputs(SubmissionChange::None);
            reply.values[0] = identity;
            break;
        }
        case DeviceOperation::SubmitVideoCodec:
        case DeviceOperation::DrainVideoCodec: {
            const bool drain = operation == DeviceOperation::DrainVideoCodec;
            const auto stream = videoStreams_.find(args[0]);
            if (stream == videoStreams_.end() || nativeVideoPacket(stream->second.codec->mode()) ||
                stream->second.drainTicket || (drain && args[1]) ||
                std::any_of(args + 2, args + 8, [](auto value){ return value != 0; }) ||
                inputBytes != (drain ? 0 : sizeof(VideoCodecPacket))) return failure(invalidArgument);
            const auto capacity = stream->second.codec->mode() == VideoPacketMode::SamplePresentation ?
                VideoPresentationCapacity : VideoSampleCapacity;
            if (stream->second.pending.size() >= capacity + (drain ? 1u : 0u)) return failure(outOfMemory);
            VideoCodecPacket packet{};
            auto buffer = buffers_.end();
            auto texture = textures_.end();
            const NativeTextureStorage *chroma = nullptr;
            if (!drain) {
                std::memcpy(&packet, input, sizeof(packet));
                buffer = buffers_.find(packet.buffer);
                texture = textures_.find(packet.texture);
                if (buffer == buffers_.end() || texture == textures_.end() ||
                    !buffer->second.sliceLifetime || buffer->second.transportAnchor || buffer->second.queueCompletion ||
                    buffer->second.descriptorType != UINT32_MAX || mappedTextures_.count(packet.texture) ||
                    buffer->second.sliceLifetime == texture->second.sliceLifetime)
                    return failure(invalidArgument);
                if (args[1]) {
                    const auto plane = textures_.find(args[1]);
                    if (plane == textures_.end() || plane == texture || mappedTextures_.count(args[1]) ||
                        buffer->second.sliceLifetime == plane->second.sliceLifetime) return failure(invalidArgument);
                    chroma = &plane->second;
                }
            }
            const auto identity = allocateObjectId();
            auto ticket = std::make_shared<VideoCodecResult>();
            stream->second.pending.emplace(identity, ticket);
            try {
                if (drain) {
                    stream->second.codec->drain(ticket);
                    stream->second.drainTicket = identity;
                } else if (!stream->second.codec->submit(packet, buffer->second, texture->second, chroma, ticket)) {
                    stream->second.pending.erase(identity);
                    return failure(invalidArgument);
                }
            } catch (...) {
                stream->second.pending.erase(identity);
                throw;
            }
            reply.values[0] = identity;
            break;
        }
        case DeviceOperation::PollVideoCodec: {
            const auto stream = videoStreams_.find(args[0]);
            if (inputBytes || stream == videoStreams_.end() ||
                std::any_of(args + 2, args + 8, [](auto value){ return value != 0; })) return failure(invalidArgument);
            auto &video = stream->second;
            const bool ordered = video.codec->mode() == VideoPacketMode::SamplePresentation;
            auto ticket = video.pending.end();
            if (args[1]) {
                if (ordered && args[1] != video.drainTicket) return failure(invalidArgument);
                ticket = video.pending.find(args[1]);
                if (ticket == video.pending.end()) return failure(invalidArgument);
            } else {
                if (!ordered) return failure(invalidArgument);
                const unsigned depth = video.codec->reorderDepth();
                unsigned ready = 0;
                for (auto next = video.pending.begin(); next != video.pending.end() && next->first != video.drainTicket; ++next) {
                    if (!next->second->done.load(std::memory_order_acquire)) break;
                    if (next->second->status) { ticket = next; break; }
                    if (ticket == video.pending.end() || next->second->time < ticket->second->time) ticket = next;
                    if (++ready > depth && !video.presentationFlushed) break;
                }
                if (ticket == video.pending.end() ||
                    (!ticket->second->status && !video.presentationFlushed && ready <= depth)) break;
            }
            const auto &value = *ticket->second;
            if (!value.done.load(std::memory_order_acquire)) break;
            reply.values[0] = 1;
            reply.values[1] = (std::uint64_t(static_cast<std::uint32_t>(value.nativeStatus)) << 32) | value.status;
            reply.values[2] = value.bytes;
            reply.values[3] = value.configurationBytes;
            reply.values[4] = static_cast<std::uint64_t>(value.time);
            reply.values[5] = static_cast<std::uint64_t>(value.duration);
            reply.values[6] = value.flags;
            if (!args[1]) reply.values[7] = ticket->first;
            else if (ordered && !value.status) video.presentationFlushed = true;
            video.pending.erase(ticket);
            break;
        }
        case DeviceOperation::QueryDeviceInfo: {
            if (!device_ || args[0] != deviceId_ || inputBytes)
                return failure(invalidArgument);
            reply.values[0] = device_->native().hasUnifiedMemory;
            reply.values[1] = device_->native().maxBufferLength;
            reply.values[2] = [device_->native() supportsFamily:MTLGPUFamilyApple1];
            auto native=device_->native();
            if(nativeLogicOperations())reply.values[3]|=NativeFeatureLogicOperation;
            if(nativeSamplerFeedbackSupported(native))reply.values[3]|=NativeFeatureSamplerFeedback;
            if([native supportsFamily:MTLGPUFamilyApple7])reply.values[3]|=NativeFeatureGDeflate;
            if(nativeFamily10Features(native))reply.values[3]|=NativeFeatureDepthBounds|NativeFeatureSamplerReduction|NativeFeatureAdvancedTextureOps;
            if(nativeWritableMultisampleSupported(native))reply.values[3]|=NativeFeatureWritableMultisample;
            if(native.areProgrammableSamplePositionsSupported)reply.values[3]|=NativeFeatureSamplePositions;
            if([native supportsFamily:MTLGPUFamilyApple1])reply.values[3]|=NativeFeatureDxilShaders|NativeFeatureUnrestrictedCopyPitch|NativeFeatureUnrestrictedVertexAlignment;
            if(native.areRasterOrderGroupsSupported)reply.values[3]|=NativeFeatureRasterOrderGroups;
            if(native.supportsShaderBarycentricCoordinates)reply.values[3]|=NativeFeatureBarycentrics;
            if([native supportsFamily:MTLGPUFamilyApple5])reply.values[3]|=NativeFeatureViewportLayerIndex;
            if([native supportsVertexAmplificationCount:2])reply.values[3]|=NativeFeatureViewInstancing;
            reply.values[3]|=NativeFeatureInvertedViewportDepth;
            if([native supportsFamily:MTLGPUFamilyApple10])reply.values[3]|=NativeFeatureInvertedViewportHeight;
            if([native supportsFamily:MTLGPUFamilyApple7]){
                reply.values[3]|=NativeFeatureMeshShaders|NativeFeatureMeshDerivatives|NativeFeatureDoubleArithmetic;
                if(device_->atomic64Lock()){
                    reply.values[3]|=NativeFeatureAtomic64Group;
                    if(native.readWriteTextureSupport>=MTLReadWriteTextureTier2)reply.values[3]|=NativeFeatureAtomic64Typed;
                    if(@available(macOS 14.4,*))if([native supportsFamily:MTLGPUFamilyApple8])reply.values[3]|=NativeFeatureAtomic64Heap;
                }
            }
            if(nativeRaytracingSupported(*device_)){
                reply.values[3]|=NativeFeatureRaytracing|NativeFeatureRaytracing11|NativeFeatureRaytracingSerialization;
                std::uint8_t identifier[32];raytracingSerializationIdentifier(*device_,identifier);
                std::memcpy(reply.values+4,identifier,sizeof(identifier));
            }
            if([native supportsFamily:MTLGPUFamilyMetal4]&&[native sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize64]==SparsePageBytes)
                reply.values[3]|=NativeFeatureSparseResources;
            if([native supportsFamily:MTLGPUFamilyMetal4]&&
                [native sizeOfCounterHeapEntry:MTL4CounterHeapTypeTimestamp]==sizeof(MTL4TimestampHeapEntry)&&
                [native queryTimestampFrequency])reply.values[3]|=NativeFeatureTimestampQueries;
            break;
        }
        case DeviceOperation::QueryFormatInfo: {
            if (!device_ || args[0] != deviceId_ || inputBytes || args[1] > UINT32_MAX)
                return failure(invalidArgument);
            auto info = queryFormatInfo(device_->native(), static_cast<std::uint32_t>(args[1]));
            reply.values[0] = info.pixelFormat;
            reply.values[1] = info.depthStencilFormat;
            reply.values[2] = info.textureBufferFormat;
            reply.values[3] = info.properties;
            reply.values[4] = info.sampleCounts;
            reply.values[5] = info.tiled;
            reply.values[6] = info.vertexFormat;
            reply.values[7] = info.vertexFormatBytes;
            break;
        }
        case DeviceOperation::CreateRootSignature: {
            if (!device_ || args[0] != deviceId_ || !inputBytes || (args[1]&~std::uint64_t(DescriptorMetadataViews|DescriptorMetadataSamplers|DescriptorMetadataBorder|DescriptorMetadataFeedback|DescriptorMetadataViewRouting|DescriptorMetadataAtomic64|DescriptorMetadataStreamOutputInstances|DescriptorMetadataWritableMultisample|DescriptorMetadataPackedBorder|DescriptorMetadataPackedStaticBorder|DescriptorMetadataPointMipReduction|DescriptorMetadataUnclampedViews|DescriptorMetadataStructuredTriple|DescriptorMetadataSparse|DescriptorMetadataRayLocal)))
                return failure(invalidArgument);
            std::uint32_t error = 0;
            const auto companionCount=args[2]?args[2]:samplerCompanionRange;
            if(companionCount<samplerCompanionRange||(companionCount>samplerCompanionRange&&
                companionCount>nativeSamplerHeapCapacity(device_->native(),false)))return failure(invalidArgument);
            auto root = createRootSignature(*device_, input, inputBytes, error,static_cast<std::uint32_t>(args[1]),
                static_cast<std::uint32_t>(companionCount));
            if (!root) {
                reply = failure(invalidArgument);
                reply.values[0] = error;
                return reply;
            }
            const auto identity = allocateObjectId();
            reply.values[1]=root->descriptorMetadata;
            roots_.emplace(identity, std::move(root));
            reply.values[0] = identity;
            break;
        }
        case DeviceOperation::CreateStateObject: {
            if(!device_||args[0]!=deviceId_||args[5]||args[6]||args[4]>UINT32_MAX||
                !mappedPayload(args,payload,1)||payload.empty())return failure(invalidArgument);
            std::shared_ptr<const NativeStateObject> parent;
            if(args[1]){
                const auto &found=stateObjects_.lookup(args[1]);
                if(!found)return failure(invalidArgument);
                parent=found;
            }
            auto compile=[owner=device_,deviceId=deviceId_,parent=std::move(parent)](const RootTable &roots,
                const StateObjectTable &collections,const std::vector<std::byte> &description){
                PipelineResult result{owner,deviceId,{},{},{},{}};
                std::uint32_t status=0,error=0;
                result.stateObject=createNativeStateObject(*owner,description.data(),description.size(),roots,
                    collections,parent.get(),status,error);
                if(!result.stateObject){result.reply=failure(status);result.reply.values[0]=error;}
                return result;
            };
            StateObjectWire description{};
            if(payload.size()<sizeof(description))return failure(invalidArgument);
            std::memcpy(&description,payload.data(),sizeof(description));
            if(defer&&(description.type==D3D12_STATE_OBJECT_TYPE_COLLECTION||
                description.type==D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE)){
                defer([compile=std::move(compile),roots=roots_,collections=stateObjects_,description=std::move(payload)]{
                    return compile(roots,collections,description);
                });
                return {};
            }
            return publishPipeline(compile(roots_,stateObjects_,payload));
        }
        case DeviceOperation::QueryStateObject: {
            const auto &object=stateObjects_.lookup(args[1]);
            if(!device_||args[0]!=deviceId_||!object||args[2]>3||!inputBytes||
                std::memchr(input,0,inputBytes))return failure(invalidArgument);
            const auto name=std::string_view(static_cast<const char *>(input),inputBytes);
            const auto query=static_cast<StateObjectQuery>(args[2]);
            if(query==StateObjectQuery::ProgramIdentifier||query==StateObjectQuery::WorkGraphMemory){
                const auto index=object->workGraphIndex(name);
                if(index==SIZE_MAX)return failure(invalidArgument);
                if(query==StateObjectQuery::ProgramIdentifier){
                    const auto &program=object->workGraphs[index];
                    const WorkGraphProgramIdentifierWire identifier=program->graph.nodes.empty()?WorkGraphProgramIdentifierWire{}:
                        WorkGraphProgramIdentifierWire{args[1],index,deviceId_,workGraphProgramTag};
                    std::memcpy(reply.values,&identifier,sizeof(identifier));
                }else{
                    const auto &requirements=object->workGraphs[index]->requirements;
                    std::memcpy(reply.values,&requirements,sizeof(requirements));
                }
            }else if(query==StateObjectQuery::ShaderStackSize)reply.values[0]=object->shaderStackSize(name);
            else{
                ShaderIdentifierWire identifier{};
                if(const auto serial=object->identifier(name,identifier)){
                    std::memcpy(reply.values,&identifier,sizeof(identifier));reply.values[4]=1;reply.values[5]=serial;
                }
            }
            break;
        }
        case DeviceOperation::CreateShader: {
            if (!device_ || args[0] != deviceId_ || args[1] > static_cast<unsigned>(ShaderStage::Amplification) || args[2]>1 ||
                (args[2]&&!device_->atomic64Lock()) || !inputBytes)
                return failure(invalidArgument);
            auto *bytecode = static_cast<const std::uint8_t *>(input);
            ShaderSource shader{static_cast<ShaderStage>(args[1]),
                std::vector<std::uint8_t>(bytecode, bytecode + inputBytes),{},0};
            shader.usesAtomic64=args[2]!=0;
            const auto identity = allocateObjectId();
            shaders_.emplace(identity, std::make_shared<ShaderSource>(std::move(shader)));
            reply.values[0] = identity;
            break;
        }
        case DeviceOperation::SetShaderQueryVariant: {
            if(!device_||args[0]!=deviceId_||inputBytes<32||(args[2]&~std::uint64_t(
                QueryVariantCapturesPosition|QueryVariantStreamPrimitiveMask|QueryVariantMeshPrimitiveCounts|QueryVariantMeshNoCull|QueryVariantLogicalVisibility|QueryVariantIndexedCapture|QueryVariantMeshCapture|
                QueryVariantAmplificationBound|QueryVariantAmplificationCountMask)))return failure(invalidArgument);
            const auto shader=shaders_.find(args[1]);
            if(shader==shaders_.end()||!shader->second->queryBytecode.empty())return failure(invalidArgument);
            const auto stage=shader->second->stage;
            const auto flags=static_cast<std::uint32_t>(args[2]);
            const bool meshCull=stage==ShaderStage::Mesh&&(flags&QueryVariantMeshCullCapture);
            if((flags&QueryVariantMeshCapture)&&(stage!=ShaderStage::Mesh||
                bool(flags&QueryVariantMeshNoCull)==meshCull||!(flags&QueryVariantMeshPrimitiveCounts)))return failure(invalidArgument);
            if(meshCull&&!(flags&QueryVariantMeshCapture))return failure(invalidArgument);
            if(stage==ShaderStage::Geometry){
                constexpr auto geometryFlags=QueryVariantGeometryMaximumMask|QueryVariantGeometryPositionMask|QueryVariantGeometryClipMask;
                const auto clips=(flags&QueryVariantGeometryClipMask)>>QueryVariantGeometryClipShift;
                const auto maximum=(flags&QueryVariantGeometryMaximumMask)>>QueryVariantGeometryMaximumShift;
                const auto positions=(flags&QueryVariantGeometryPositionMask)>>QueryVariantGeometryPositionShift;
                if((flags&(QueryVariantAmplificationBound|QueryVariantAmplificationCountMask)&~geometryFlags)||
                    clips>QueryGeometryMaxClipDistances||(clips&&!positions)||bool(maximum)!=bool(positions)||maximum>1024||(positions&&!(flags&QueryVariantStreamPrimitiveMask)))return failure(invalidArgument);
            }else if(stage==ShaderStage::Mesh){
                if(flags&(QueryVariantAmplificationBound|QueryVariantAmplificationCountMask)&~QueryVariantMeshCullCapture)
                    return failure(invalidArgument);
            }else if((flags&(QueryVariantAmplificationBound|QueryVariantAmplificationCountMask))&&
                (stage!=ShaderStage::Amplification||!(flags&QueryVariantAmplificationBound)||
                 (flags>>QueryVariantAmplificationCountShift)>MeshDispatchMaximumGroups))return failure(invalidArgument);
            if(((args[2]&QueryVariantLogicalVisibility)&&stage!=ShaderStage::Fragment)||
                ((args[2]&QueryVariantIndexedCapture)&&(stage!=ShaderStage::Vertex||!(args[2]&QueryVariantCapturesPosition)))||
                ((args[2]&QueryVariantMeshPrimitiveCounts)&&stage!=ShaderStage::Mesh)||
                ((args[2]&QueryVariantMeshNoCull)&&(stage!=ShaderStage::Mesh||!(args[2]&QueryVariantMeshPrimitiveCounts))))
                return failure(invalidArgument);
            const auto *bytes=static_cast<const std::uint8_t *>(input);
            std::uint32_t magic=0,length=0;std::memcpy(&magic,bytes,4);std::memcpy(&length,bytes+24,4);
            if(magic!=0x43425844||length!=inputBytes)return failure(invalidArgument);
            if(shader->second.use_count()!=1)shader->second=std::make_shared<ShaderSource>(*shader->second);
            shader->second->queryBytecode.assign(bytes,bytes+inputBytes);
            shader->second->queryFlags=static_cast<std::uint32_t>(args[2]);
            break;
        }
        case DeviceOperation::SetShaderAttachmentVariant: {
            if(!device_||args[0]!=deviceId_||inputBytes<32||!args[2]||
                (args[2]&~std::uint64_t(FragmentOmitMask))||args[3]>1)return failure(invalidArgument);
            const auto shader=shaders_.find(args[1]);
            if(shader==shaders_.end()||shader->second->stage!=ShaderStage::Fragment||
                (args[3]&&shader->second->queryBytecode.empty()))return failure(invalidArgument);
            const auto index=static_cast<std::size_t>(args[2]);
            const auto &oldVariants=args[3]?shader->second->queryAttachmentBytecode:shader->second->attachmentBytecode;
            if(!oldVariants[index].empty())return failure(invalidArgument);
            const auto *bytes=static_cast<const std::uint8_t *>(input);
            std::uint32_t magic=0,length=0;std::memcpy(&magic,bytes,4);std::memcpy(&length,bytes+24,4);
            if(magic!=0x43425844||length!=inputBytes)return failure(invalidArgument);
            if(shader->second.use_count()!=1)shader->second=std::make_shared<ShaderSource>(*shader->second);
            auto &variants=args[3]?shader->second->queryAttachmentBytecode:shader->second->attachmentBytecode;
            variants[index].assign(bytes,bytes+inputBytes);
            break;
        }
        case DeviceOperation::CreateComputePipeline: {
            const auto shader = shaders_.find(args[1]);
            const auto &root = roots_.lookup(args[2]);
            if (!device_ || args[0] != deviceId_ || inputBytes || shader == shaders_.end() || !root)
                return failure(invalidArgument);
            auto work=[owner=device_,deviceId=deviceId_,source=std::shared_ptr<const ShaderSource>(shader->second),rootObject=root]{
                PipelineResult result{owner,deviceId,{},{},{},{}};
                std::uint32_t error=0;
                result.compute=createComputePipeline(*owner,source,rootObject,error);
                if(!result.compute){result.reply=failure(notImplemented);result.reply.values[0]=error;}
                return result;
            };
            if(defer){defer(std::move(work));return {};}
            return publishPipeline(work());
        }
        case DeviceOperation::CreateGraphicsPipeline: {
            if(device_&&args[0]==deviceId_&&inputBytes==sizeof(ViewInstancedPipelineWire)){
                ViewInstancedPipelineWire request{};std::memcpy(&request,input,sizeof(request));
                if(!request.views.count||!validViewInstancing(request.views)||![device_->native() supportsVertexAmplificationCount:2])
                    return failure(invalidArgument);
                auto group=std::make_shared<NativeGraphicsPipeline>();group->viewInstancing=request.views;
                for(std::uint32_t i=0;i<MaxViewInstances;++i){
                    if(i>=request.views.count){if(request.pipelines[i])return failure(invalidArgument);continue;}
                    const auto &child=graphicsPipelines_.lookup(request.pipelines[i]);
                    if(!child||child->viewInstancing.count||
                        !(child->description.pipelineFlags&NativeViewMapping))return failure(invalidArgument);
                    const auto &layout=child->root->vertexFetch.original?child->root->vertexFetch.original:child->root;
                    if(!i){group->root=layout;group->description=child->description;group->mode=child->mode;
                        group->vertexPassthrough=child->vertexPassthrough;}
                    else if(group->root!=layout||group->mode!=child->mode||group->vertexPassthrough!=child->vertexPassthrough||
                        std::memcmp(reinterpret_cast<const std::byte *>(&group->description)+offsetof(GraphicsPipelineDescription,topology),
                            reinterpret_cast<const std::byte *>(&child->description)+offsetof(GraphicsPipelineDescription,topology),
                            sizeof(GraphicsPipelineDescription)-offsetof(GraphicsPipelineDescription,topology)))return failure(invalidArgument);
                    group->viewPipelines[i]=child;
                }
                const auto identity=allocateObjectId();graphicsPipelines_.emplace(identity,std::move(group));reply.values[0]=identity;break;
            }
            if (!device_ || args[0] != deviceId_ ||
                (inputBytes != sizeof(GraphicsPipelineDescription)&&inputBytes!=compactGraphicsPipelineBytes&&inputBytes!=sizeof(GuardBandPipelineWire)&&inputBytes!=sizeof(RasterReplayPipelineWire)))
                return failure(invalidArgument);
            GraphicsPipelineDescription d{};
            std::memcpy(&d, input, std::min(inputBytes,sizeof(d)));
            if(d.streamOutput.wide()){
                StreamOutputCaptureLayout layout{};
                if(!streamOutputCaptureLayout(d.streamOutput,layout))return failure(invalidArgument);
                if(usesDomainStreamCapture(d)){
                    if(args[1]||args[2]||args[3]||args[5])return failure(invalidArgument);
                    for(auto stream:layout.slotStreams)if(stream&&stream!=UINT32_MAX)return failure(invalidArgument);
                }else if(!args[1]||args[2]||!args[5]||args[5]>1024||!d.geometry||((d.hull||d.domain)&&!requiresPatchStreamCapture(d)))
                    return failure(invalidArgument);
            }
            if(!validGraphicsPipelineFlags(d)||!validDualSourceTargets(d)||invalidIntegerBlendTargets(d)||
                ((d.pipelineFlags&NativeViewMapping)&&!(d.pipelineFlags&NativeViewShaderRouting)&&![device_->native() supportsVertexAmplificationCount:2]))return failure(invalidArgument);
            const auto &root = roots_.lookup(d.root);
            if((d.pipelineFlags&NativeViewShaderRouting)&&(!root||root->viewRoutingOffset==UINT32_MAX))return failure(invalidArgument);
            auto findShader = [&](std::uint64_t id) -> std::shared_ptr<const ShaderSource> {
                if (!id) return nullptr;
                const auto found = shaders_.find(id);
                return found == shaders_.end() ? nullptr : found->second;
            };
            GraphicsShaderSources stages{findShader(d.vertex),findShader(d.fragment),
                findShader(d.geometry),findShader(d.hull),findShader(d.domain),
                findShader(d.mesh),findShader(d.amplification),findShader(args[4]),findShader(args[6]),findShader(args[7]),args[6],args[7]};
            if((d.pipelineFlags&NativeLogicalVisibility)&&(!stages.fragment||!(stages.fragment->queryFlags&QueryVariantLogicalVisibility)))return failure(invalidArgument);
            if (!root || (d.vertex && !stages.vertex) || (d.fragment && !stages.fragment) ||
                (d.geometry && !stages.geometry) || (d.hull && !stages.hull) || (d.domain && !stages.domain) ||
                (d.mesh && !stages.mesh) || (d.amplification && !stages.amplification)||
                (args[4]&&(!stages.fixedDepthBiasFragment||stages.fixedDepthBiasFragment->stage!=ShaderStage::Fragment)))
                return failure(invalidArgument);
            if(args[6]&&(!d.hull||!d.domain||d.geometry||d.mesh||d.streamOutput.count||!stages.statisticsGeometry||
                stages.statisticsGeometry->stage!=ShaderStage::Geometry))return failure(invalidArgument);
            if(args[7]&&(!args[6]||!stages.statisticsDomain||stages.statisticsDomain->stage!=ShaderStage::Domain))return failure(invalidArgument);
            const auto marked=findShader(args[1]),instanceVertex=findShader(args[3]);
            GuardBandPipelineWire guard{};
            const bool hasGuard=inputBytes==sizeof(guard);
            if(hasGuard)std::memcpy(&guard,input,sizeof(guard));
            const auto alternate=findShader(guard.alternateVertex);
            RasterReplayWire replay{};
            const bool hasReplay=inputBytes==sizeof(RasterReplayPipelineWire);
            if(hasReplay){
                RasterReplayPipelineWire request{};std::memcpy(&request,input,sizeof(request));replay=request.replay;
            }
            const auto replayVertex=findShader(replay.vertex);
            if(hasReplay!=bool(d.pipelineFlags&NativeConservativeReplay)||
                (hasReplay&&(!replayVertex||replayVertex->stage!=ShaderStage::Vertex||
                    !replay.elementCount||replay.elementCount>VertexInputElements||replay.recordStride%4||
                    (bool(replay.recordStride)!=bool(d.pipelineFlags&NativeConservativeSidecar)))))return failure(invalidArgument);
            auto work=[owner=device_,deviceId=deviceId_,d,stages,baseRoot=root,marked,instanceVertex,
                markedId=args[1],packedMarker=args[2],instanceVertexId=args[3],streamCaptureVertices=args[5],guard,alternate,hasGuard,replay,replayVertex,hasReplay]{
                PipelineResult result{owner,deviceId,{},{},{},{}};
                std::uint32_t error = 0;
                const auto captureSources=!packedMarker&&streamCaptureVertices<=1024?
                    StreamOutputCaptureSources{marked,instanceVertex,markedId,instanceVertexId,static_cast<std::uint32_t>(streamCaptureVertices)}:
                    StreamOutputCaptureSources{};
                const auto rootObject=(d.pipelineFlags&NativeVertexFetch)?
                    createVertexFetchRoot(*owner,baseRoot,d):baseRoot;
                if(!rootObject){result.reply=failure(notImplemented);return result;}
                auto pipeline = createGraphicsPipeline(*owner, d, stages, rootObject, error,false,captureSources);
                if (!pipeline) {
                    std::fprintf(stderr,"Native graphics PSO failed: converter=0x%x topology=%u strip=%u samples=%u quality=%u forced=%u colorCount=%u color0=%u depthFormat=%u elements=%u conservative=%u depthBounds=%u\n",
                        error,d.topology,d.stripCut,d.sampleCount,d.sampleQuality,d.raster.forcedSamples,
                        d.colorCount,d.colorFormats[0],d.depthFormat,d.elementCount,d.raster.conservative,d.depth.depthBounds);
                    result.reply = failure(notImplemented);
                    result.reply.values[0] = error;
                    return result;
                }
                if(hasReplay){
                    pipeline->conservativeRecordStride=replay.recordStride;
                    pipeline->conservativeReplay=createConservativeReplayPipeline(*owner,*pipeline,replay,replayVertex,stages.fragment,error);
                    if(!pipeline->conservativeReplay){result.reply=failure(notImplemented);result.reply.values[0]=error;return result;}
                }
                if(markedId&&!streamCaptureVertices&&d.hull&&d.domain&&d.geometry&&d.streamOutput.count&&d.streamOutput.count<31&&
                    d.streamOutput.signatureCount<128&&d.streamOutput.strideCount<=4){
                    const auto reg=static_cast<std::uint32_t>(packedMarker>>32),mask=static_cast<std::uint32_t>(packedMarker);
                    std::array<std::uint32_t,4> payload{};
                    std::uint32_t slot=UINT32_MAX;
                    bool valid=marked&&marked->stage==ShaderStage::Geometry&&reg<32&&mask&&mask<=15&&!(mask&(mask-1));
                    for(std::uint32_t i=0;valid&&i<d.streamOutput.count;++i){
                        const auto &entry=d.streamOutput.entries[i];
                        if(entry.stream||entry.slot>=d.streamOutput.strideCount||!entry.mask||entry.mask>15){valid=false;break;}
                        if(slot==UINT32_MAX)slot=entry.slot;
                        payload[entry.slot]+=static_cast<std::uint32_t>(__builtin_popcount(entry.mask))*4;
                    }
                    for(unsigned i=0;i<4;++i)if(payload[i]>d.streamOutput.strides[i])valid=false;
                    if(valid&&slot!=UINT32_MAX){
                        auto variantDescription=d;
                        auto &so=variantDescription.streamOutput;
                        so.entries[so.count++]={0,slot,reg,mask};
                        so.signature[so.signatureCount++]={0,reg,mask,0};
                        so.strides[slot]=std::max(so.strides[slot],payload[slot]+4);
                        variantDescription.geometry=markedId;
                        auto variantStages=stages;variantStages.geometry=marked;
                        bool instanceCompaction=instanceVertex&&instanceVertex->stage==ShaderStage::Vertex&&
                            rootObject->streamOutputInstanceOffset!=UINT32_MAX;
                        if(instanceCompaction){variantDescription.vertex=instanceVertexId;variantStages.vertex=instanceVertex;}
                        std::uint32_t variantError=0;
                        auto compact=createGraphicsPipeline(*owner,variantDescription,variantStages,rootObject,variantError);
                        if(!compact&&instanceCompaction){
                            instanceCompaction=false;
                            variantDescription.vertex=d.vertex;variantStages.vertex=stages.vertex;
                            compact=createGraphicsPipeline(*owner,variantDescription,variantStages,rootObject,variantError);
                        }
                        if(compact){
                            pipeline->compactStreamOutput=std::move(compact);
                            pipeline->compactPayloadBytes=payload;
                            pipeline->compactMarkerSlot=slot;
                            pipeline->compactMarkerOffset=payload[slot];
                            pipeline->compactInstances=instanceCompaction;
                        }
                    }
                }
                if(hasGuard){
                    if(!alternate||alternate->stage!=ShaderStage::Vertex||!d.vertex||!d.fragment||d.geometry||d.hull||d.domain||d.mesh||
                        d.streamOutput.count||d.topology!=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE||d.raster.fillMode!=D3D12_FILL_MODE_SOLID)
                        {result.reply=failure(invalidArgument);return result;}
                    auto variantDescription=d;variantDescription.vertex=guard.alternateVertex;
                    auto variantStages=stages;variantStages.vertex=alternate;
                    std::uint32_t variantError=0;
                    if(!d.depth.depthEnable&&!d.depth.stencilEnable&&!d.depth.frontEnable&&!d.depth.backEnable)
                        pipeline->guardBand=createGraphicsPipeline(*owner,variantDescription,variantStages,rootObject,variantError);

                }
                result.graphics=std::move(pipeline);
                return result;
            };
            if(defer){defer(std::move(work));return {};}
            return publishPipeline(work());
        }
        case DeviceOperation::SetGraphicsTopologyVariant: {
            const auto &p=graphicsPipelines_.lookup(args[1]);
            if(!device_||args[0]!=deviceId_||!p)return failure(invalidArgument);
            auto base=p;
            const auto views=base->viewInstancing.count;
            const auto childCount=views?views:1u;
            const auto kind=static_cast<GraphicsTopologyVariant>(args[4]);
            if(kind==GraphicsTopologyVariant::VertexAdjacency){
                const auto &variant=graphicsPipelines_.lookup(args[2]);
                if(!variant||variant==base||inputBytes||args[3]||
                    std::memcmp(&variant->viewInstancing,&base->viewInstancing,sizeof(base->viewInstancing)))
                    return failure(invalidArgument);
                for(std::uint32_t i=0;i<childCount;++i){
                    const auto &original=views?base->viewPipelines[i]:base;
                    const auto &projected=views?variant->viewPipelines[i]:variant;
                    if(!original||!projected||original==projected||projected->mode!=GraphicsMode::Geometry||
                        !(projected->description.pipelineFlags&NativeVertexPassthroughGeometry)||
                        ((original->description.pipelineFlags&NativeVertexPassthroughGeometry)&&
                            !(original->requiresStreamOutputCapture&&projected->requiresStreamOutputCapture))||
                        original->description.topology!=projected->description.topology)
                        return failure(invalidArgument);
                }
                for(std::uint32_t i=0;i<childCount;++i){
                    const auto &original=views?base->viewPipelines[i]:base;
                    const auto &projected=views?variant->viewPipelines[i]:variant;
                    std::lock_guard<std::mutex> lock(original->companionMutex);
                    original->topologyVariants.emplace(VertexAdjacencyVariantKey,projected);
                }
                break;
            }
            if(kind!=GraphicsTopologyVariant::HullInputCount||!args[3]||args[3]>32)return failure(invalidArgument);
            const auto count=static_cast<std::uint32_t>(args[3]);
            std::array<std::uint64_t,MaxViewInstances> hulls{};
            if(views){
                if(args[2]||inputBytes!=views*sizeof(hulls[0]))return failure(invalidArgument);
                std::memcpy(hulls.data(),input,inputBytes);
            }else{
                if(inputBytes)return failure(invalidArgument);
                hulls[0]=args[2];
            }
            std::array<std::shared_ptr<NativeGraphicsPipeline>,MaxViewInstances> bases,variants;
            for(std::uint32_t i=0;i<childCount;++i){
                bases[i]=views?base->viewPipelines[i]:base;
                const auto h=shaders_.find(hulls[i]);
                if(!bases[i]||!bases[i]->patchVariantFactory||h==shaders_.end()||h->second->stage!=ShaderStage::Hull)
                    return failure(invalidArgument);
                auto &child=bases[i];
                if((variants[i]=child->topologyVariant(count)))continue;
                auto variant=child->patchVariantFactory(hulls[i],h->second);
                if(!variant||variant->mode!=GraphicsMode::Tessellation||variant->tessellation.hsInputControlPointCount!=count)
                    return failure(notImplemented);
                if(child->compactStreamOutput&&child->compactStreamOutput->patchVariantFactory){
                    auto compact=child->compactStreamOutput->patchVariantFactory(hulls[i],h->second);
                    if(compact&&compact->tessellation.hsInputControlPointCount==count){
                        variant->compactStreamOutput=std::move(compact);
                        variant->compactPayloadBytes=child->compactPayloadBytes;
                        variant->compactMarkerSlot=child->compactMarkerSlot;
                        variant->compactMarkerOffset=child->compactMarkerOffset;
                        variant->compactInstances=child->compactInstances;
                    }
                }
                variants[i]=std::move(variant);
            }
            for(std::uint32_t i=0;i<childCount;++i){
                std::lock_guard<std::mutex> lock(bases[i]->companionMutex);
                bases[i]->topologyVariants.emplace(count,std::move(variants[i]));
            }
            break;
        }
        case DeviceOperation::CreateQueryHeap: {
            if (!device_ || args[0] != deviceId_ || inputBytes || args[1] > UINT32_MAX || !args[2] || args[2] > UINT32_MAX)
                return failure(invalidArgument);
            auto heap = newQueryHeap(*device_, static_cast<std::uint32_t>(args[1]), static_cast<std::uint32_t>(args[2]));
            if (!heap) return failure(notImplemented);
            const auto id = allocateObjectId();
            auto allocation = heap->allocation();
            queries_.emplace(id, std::move(heap));
            updateResidency(allocation, true);
            reply.values[0] = id;
            break;
        }
        case DeviceOperation::CreateSparseResource: {
            TextureDescription description{};
            if(!device_||args[0]!=deviceId_||!decodeTextureDescription(input,inputBytes,description)||
                ![device_->native() supportsFamily:MTLGPUFamilyMetal4])return failure(invalidArgument);
            SparseTileLayout layout{};const auto id=allocateObjectId();
            if(description.dimension==1){
                auto buffer=newSparseBuffer(device_->native(),description,layout);
                if(!buffer)return failure(invalidArgument);
                BufferResource resource{buffer,0,description.width};
                resource.resourceFlags=description.flags;
                try{
                    if(!initializeSparseResidency(*device_,layout)){[buffer release];return failure(outOfMemory);}
                    resource.sparseResidency=layout.residency;
                    buffers_.emplace(id,std::move(resource));
                    sparseResources_.emplace(id,std::move(layout));}
                catch(...){buffers_.erase(id);[buffer release];throw;}
                updateResidency(buffer,true);reply.values[1]=buffer.gpuAddress;
            }else{
                auto texture=newSparseTexture(device_->native(),description,layout);
                if(!texture)return failure(invalidArgument);
                try{
                    if(!initializeSparseResidency(*device_,layout)){[texture release];return failure(outOfMemory);}
                    registerTexture(id,texture,description);sparseResources_.emplace(id,std::move(layout));}
                catch(...){textures_.erase(id);compressedCastDescriptions_.erase(id);[texture release];throw;}
                updateResidency(texture,true);
            }
            const auto &stored=sparseResources_.at(id);
            updateResidency(stored.residency->native,true);
            reply.values[0]=id;reply.values[2]=stored.totalTiles;reply.values[3]=stored.mipLevels-stored.firstPacked;
            reply.values[4]=stored.tailTiles;
            reply.values[5]=stored.shape.width|(std::uint64_t(stored.shape.height)<<32);
            reply.values[6]=stored.shape.depth;reply.values[7]=stored.arraySlices;
            break;
        }
        case DeviceOperation::UpdateSparseMappings: {
            auto queue=queues_.find(args[0]);auto sparse=sparseResources_.find(args[1]);
            if(queue==queues_.end()||sparse==sparseResources_.end()||inputBytes<sizeof(TileMappingHeader))return failure(invalidArgument);
            TileMappingHeader header{};std::memcpy(&header,input,sizeof(header));
            if(header.reserved||header.flags>1||inputBytes!=sizeof(header)+std::uint64_t(header.regionCount)*sizeof(TileUpdateRegion)+
                std::uint64_t(header.rangeCount)*sizeof(TileMappingRange))return failure(invalidArgument);
            std::vector<TileUpdateRegion> regions(header.regionCount);std::vector<TileMappingRange> ranges(header.rangeCount);
            const auto *bytes=static_cast<const std::byte *>(input)+sizeof(header);
            if(!regions.empty())std::memcpy(regions.data(),bytes,regions.size()*sizeof(TileUpdateRegion));
            if(!ranges.empty())std::memcpy(ranges.data(),bytes+regions.size()*sizeof(TileUpdateRegion),ranges.size()*sizeof(TileMappingRange));
            id<MTLHeap> heap=nil;std::uint64_t heapTiles=0,heapTileBase=0;
            std::shared_ptr<PrivateHeapSpan> privateSpan;
            if(args[2]){
                const auto found=heaps_.find(args[2]);const auto arena=privateHeaps_.find(args[2]);
                if(found!=heaps_.end()){
                    const auto external=externalHeaps_.find(args[2]);
                    const bool shared=external!=externalHeaps_.end();
                    if(shared&&!sparse->second.buffer)return failure(invalidArgument);
                    heap=found->second.native;heapTiles=(shared?external->second->buffer.length:heap.size)/SparsePageBytes;
                }
                else if(arena!=privateHeaps_.end()){
                    if(!sparse->second.buffer)return failure(invalidArgument);
                    privateSpan=arena->second;heap=privateSpan->arena->heap;
                    heapTiles=privateSpan->bytes/SparsePageBytes;heapTileBase=privateSpan->offset/SparsePageBytes;
                }else return failure(invalidArgument);
            }
            std::vector<MTL4UpdateSparseBufferMappingOperation> bufferOps;std::vector<MTL4UpdateSparseTextureMappingOperation> textureOps;
            if(!buildSparseUpdates(sparse->second,regions,ranges,heapTiles,bufferOps,textureOps))return failure(invalidArgument);
            SparseBackingMap backing;std::vector<SparseResidencyOperation> occupancy;
            if(!stageSparseBackingUpdate(sparse->second,args[2],bufferOps,textureOps,backing,occupancy))return failure(invalidArgument);
            auto newBacking=makeSparseBacking(std::move(backing));
            // The guest's page offset is relative to its logical heap;
            // an arena span aliases the same real native physical pages.
            if(privateSpan){
                for(auto &op:bufferOps)if(op.mode==MTLSparseTextureMappingModeMap){op.heapOffset+=heapTileBase;privateSpan->everSparse=true;}
            }else if(args[2]){
                const auto found=heaps_.find(args[2]);
                if(found!=heaps_.end()&&
                    (std::any_of(bufferOps.begin(),bufferOps.end(),[](const auto &op){return op.mode==MTLSparseTextureMappingModeMap;})||
                     std::any_of(textureOps.begin(),textureOps.end(),[](const auto &op){return op.mode==MTLSparseTextureMappingModeMap;})))
                    found->second.everSparse=true;
            }
            std::vector<id<MTLAllocation>> resources;if(heap)resources.push_back(heap);
            NativeMemoryLeases memory;
            if (account_) {
                appendSparseMemory(sparse->second,memory);
                if (auto lease=heapMemory(args[2])) memory.push_back(std::move(lease));
            }
            SubmissionResult result{};
            if(sparse->second.buffer){
                auto buffer=buffers_.at(args[1]).native;resources.push_back(buffer);
                result=queue->second->submitSparseMappings([buffer,heap,bufferOps](id<MTL4CommandQueue> native){
                    if(!bufferOps.empty())[native updateBufferMappings:buffer heap:heap operations:bufferOps.data() count:bufferOps.size()];
                },resources,device_,occupancy,std::move(memory));
            }else{
                auto texture=textures_.at(args[1]).primary;resources.push_back(texture);
                result=queue->second->submitSparseMappings([texture,heap,textureOps](id<MTL4CommandQueue> native){
                    if(!textureOps.empty())[native updateTextureMappings:texture heap:heap operations:textureOps.data() count:textureOps.size()];
                },resources,device_,occupancy,std::move(memory));
            }
            if(result.status!=SubmissionStatus::Submitted)return failure(deviceRemoved);
            sparse->second.backing=std::move(newBacking);
            reply.values[0]=result.completion;break;
        }
        case DeviceOperation::CopySparseMappings: {
            auto queue=queues_.find(args[0]);auto destination=sparseResources_.find(args[1]);auto source=sparseResources_.find(args[2]);
            if(queue==queues_.end()||destination==sparseResources_.end()||source==sparseResources_.end()||inputBytes!=sizeof(TileMappingCopy))
                return failure(invalidArgument);
            TileMappingCopy copy{};std::memcpy(&copy,input,sizeof(copy));
            if(copy.flags>1)return failure(invalidArgument);
            std::vector<MTL4CopySparseBufferMappingOperation> bufferOps;std::vector<MTL4CopySparseTextureMappingOperation> textureOps;
            if(!buildSparseCopies(destination->second,source->second,copy,bufferOps,textureOps))return failure(invalidArgument);
            SparseBackingMap backing;std::vector<SparseResidencyOperation> occupancy;
            if(!stageSparseBackingCopy(destination->second,source->second,bufferOps,textureOps,backing,occupancy))return failure(invalidArgument);
            auto newBacking=makeSparseBacking(std::move(backing));
            NativeMemoryLeases memory;
            if (account_) {
                appendSparseMemory(source->second,memory);
                appendSparseMemory(destination->second,memory);
            }
            SubmissionResult result{};
            if(destination->second.buffer){
                auto src=buffers_.at(args[2]).native,dst=buffers_.at(args[1]).native;
                result=queue->second->submitSparseMappings([src,dst,bufferOps](id<MTL4CommandQueue> native){
                    if(!bufferOps.empty())[native copyBufferMappingsFromBuffer:src toBuffer:dst operations:bufferOps.data() count:bufferOps.size()];
                },{src,dst},device_,occupancy,std::move(memory));
            }else{
                auto src=textures_.at(args[2]).primary,dst=textures_.at(args[1]).primary;
                result=queue->second->submitSparseMappings([src,dst,textureOps](id<MTL4CommandQueue> native){
                    if(!textureOps.empty())[native copyTextureMappingsFromTexture:src toTexture:dst operations:textureOps.data() count:textureOps.size()];
                },{src,dst},device_,occupancy,std::move(memory));
            }
            if(result.status!=SubmissionStatus::Submitted)return failure(deviceRemoved);
            destination->second.backing=std::move(newBacking);
            reply.values[0]=result.completion;break;
        }
        case DeviceOperation::SetResidency: {
            if (!device_ || args[0] != deviceId_ || args[1] > 1 || inputBytes % sizeof(std::uint64_t))
                return failure(invalidArgument);
            if (!residency_)
                return failure(notImplemented);
            std::vector<id<MTLAllocation>> allocations;
            NativeMemoryLeases memory;
            const auto *bytes = static_cast<const std::byte *>(input);
            for (std::size_t offset = 0; offset < inputBytes; offset += sizeof(std::uint64_t)) {
                std::uint64_t id;
                std::memcpy(&id, bytes + offset, sizeof(id));
                NativeMemoryLease lease;
                auto allocation = backingAllocation(id,&lease);
                if (!allocation) {
                    // Native Metal owns timestamp sample storage when no
                    // separate marker MTLBuffer is needed.
                    if(queries_.find(id)!=queries_.end())continue;
                    return failure(invalidArgument);
                }
                if(args[1]&&offered_.find(id)!=offered_.end())return failure(invalidArgument);
                // A real transport arena remains pinned while any of its
                // GPU-visible spans exist. Logical per-span residency must
                // not evict the shared native allocation of other spans.
                if(sharedHeapSlice(id))continue;
                allocations.push_back(allocation);
                memory.push_back(std::move(lease));
            }
            if (!allocations.empty()) {
                if (args[1]) [residency_ addAllocations:allocations.data() count:allocations.size()];
                else [residency_ removeAllocations:allocations.data() count:allocations.size()];
                [residency_ commit];
                if (args[1]) [residency_ requestResidency];
                for(std::size_t i=0;i<allocations.size();++i)
                    if(memory[i])memory[i]->setResident([residency_ containsAllocation:allocations[i]]);
            }
            break;
        }
        case DeviceOperation::OfferObject: {
            if(!device_||args[0]!=deviceId_||inputBytes||args[2]>UINT32_MAX||!residency_||offered_.count(args[1]))
                return failure(invalidArgument);
            NativeMemoryLease memory;
            auto allocation=backingAllocation(args[1],&memory);
            // An individual placed child cannot purge its entire shared
            // placement heap. Offering that valid child retains contents.
            if(!allocation&&queries_.find(args[1])==queries_.end()&&buffers_.find(args[1])==buffers_.end()&&
                textures_.find(args[1])==textures_.end())return failure(invalidArgument);
            const bool shared=sharedHeapSlice(args[1]);
            const bool purgeable=!shared&&canPurge(allocation);
            // Register the offer before mutating the native owner, so an
            // allocation failure cannot lose the driver's discard tracking.
            offered_.emplace(args[1],OfferedAllocation{static_cast<std::uint32_t>(args[2]),purgeable});
            if(purgeable)setAllocationPurgeable(allocation,MTLPurgeableStateVolatile);
            if(!shared){
                updateResidency(allocation,false);
                if(memory&&allocation)memory->setResident([residency_ containsAllocation:allocation]);
            }
            break;
        }
        case DeviceOperation::ReclaimObject: {
            if(!device_||args[0]!=deviceId_||inputBytes||!residency_)return failure(invalidArgument);
            auto offer=offered_.find(args[1]);if(offer==offered_.end())return failure(invalidArgument);
            NativeMemoryLease memory;
            auto allocation=backingAllocation(args[1],&memory);
            if(offer->second.purgeable){
                if(!allocation)return failure(invalidArgument);
                reply.values[0]=setAllocationPurgeable(allocation,MTLPurgeableStateNonVolatile)==MTLPurgeableStateEmpty;
            }
            updateResidency(allocation,true);[residency_ requestResidency];
            if(memory&&allocation)memory->setResident([residency_ containsAllocation:allocation]);
            offered_.erase(offer);
            break;
        }
        case DeviceOperation::QueryObjectResidency: {
            if(!device_||args[0]!=deviceId_||inputBytes||!residency_)return failure(invalidArgument);
            auto allocation=backingAllocation(args[1]);if(!allocation)return failure(invalidArgument);
            // This reports the actual committed native residency-set
            // membership (the D3D12 logical-residency contract), not a
            // fabricated physical VRAM measurement.
            reply.values[0]=[residency_ containsAllocation:allocation]?1u:3u;
            if(args[2] && heaps_.count(args[1]))reply.values[1]=sparseHeapUsed(args[1])?1u:2u;
            break;
        }
        case DeviceOperation::SetObjectPriority: {
            if(!device_||args[0]!=deviceId_||inputBytes||args[2]>UINT32_MAX||!backingAllocation(args[1]))
                return failure(invalidArgument);
            priorities_[args[1]]=static_cast<std::uint32_t>(args[2]);break;
        }
        case DeviceOperation::TrimOffered: {
            if(!device_||args[0]!=deviceId_||inputBytes)return failure(invalidArgument);
            std::vector<std::uint64_t> candidates;
            candidates.reserve(offered_.size());
            for(const auto &entry:offered_)if(entry.second.purgeable)candidates.push_back(entry.first);
            auto priority=[&](std::uint64_t id){auto it=priorities_.find(id);return std::make_pair(offered_.at(id).priority,
                it==priorities_.end()?0u:it->second);};
            std::sort(candidates.begin(),candidates.end(),[&](auto a,auto b){return priority(a)<priority(b);});
            for(auto id:candidates){
                if(args[1]&&reply.values[0]>=args[1])break;
                auto allocation=backingAllocation(id);if(!allocation)continue;
                const auto previous=setAllocationPurgeable(allocation,MTLPurgeableStateEmpty);
                if(previous!=MTLPurgeableStateEmpty){
                    const auto size=allocation.allocatedSize;
                    reply.values[0]=size>UINT64_MAX-reply.values[0]?UINT64_MAX:reply.values[0]+size;
                }
            }
            break;
        }
        case DeviceOperation::RegisterDescriptorHeap: {
            auto found = buffers_.find(args[0]);
            DescriptorHeapBackingWire backing{};
            if(inputBytes==sizeof(backing)){
                std::memcpy(&backing,input,sizeof(backing));
                if(backing.reserved||!(backing.flags&DescriptorHeapDeferredMetadata)||
                    (backing.flags&~(DescriptorHeapCompactSparse|DescriptorHeapDeferredMetadata)))return failure(invalidArgument);
            }else if(inputBytes)return failure(invalidArgument);
            const bool compact=(backing.flags&DescriptorHeapCompactSparse)!=0;
            const bool deferred=(backing.flags&DescriptorHeapDeferredMetadata)!=0;
            if (found == buffers_.end() || args[1] > 1 || !args[2] || args[2] > UINT32_MAX || args[5]>1 || args[6]>1 || args[7]>1 ||
                (deferred!=(args[1]==0&&args[4]!=0))||(!compact&&backing.companion)||
                (compact&&(!deferred||args[1]!=0||args[4]!=sizeof(DescriptorSparseViewMetadata)||args[2]>sparseCompanionRange))||
                (args[7]&&(args[1]!=0||!extendedViewMetadataStride(args[4])))||
                (args[6]&&(!args[5]||args[4]!=sizeof(DescriptorFeedbackSamplerMetadata)))||
                (args[5]&&(args[1]!=1||!samplerBorderMetadataStride(args[4])))||
                args[3] != 24 || args[2] > found->second.length / args[3])
                return failure(invalidArgument);
            auto &heap=found->second;
            if(heap.descriptorCount&&
                (heap.descriptorCount!=args[2]||heap.descriptorType!=args[1]||heap.descriptorMetadataStride!=args[4]||
                heap.descriptorPackedBorder!=(args[5]!=0)||heap.descriptorPointReduction!=(args[6]!=0)||
                heap.descriptorUnclampedViews!=(args[7]!=0)||heap.descriptorCompactSparse!=compact||
                heap.descriptorDeferredMetadata!=deferred))return failure(invalidArgument);
            if(backing.companion){
                const auto it=buffers_.find(backing.companion);
                if(!heap.descriptorCount||!heap.descriptorSparseTable||heap.descriptorSparseTable->writable||
                    it==buffers_.end()||it==found||it->second.descriptorCount||!it->second.poolBacking||
                    !it->second.sliceLifetime||!it->second.native.contents||it->second.length<args[2]*24)
                    return failure(invalidArgument);
                const auto &buffer=it->second;
                heap.descriptorSparseTable=std::make_shared<SparseDescriptorTable>(
                    buffer.native,buffer.baseOffset,buffer.sliceLifetime,true);
                break;
            }
            if(heap.descriptorCount&&(compact||deferred))return failure(invalidArgument);
            if(args[4]){
                const bool companion=args[1]==1&&samplerBorderMetadataStride(args[4]);
                const bool sparse=args[1]==0&&args[4]==sizeof(DescriptorSparseViewMetadata);
                if((!(args[1]==0&&extendedViewMetadataStride(args[4]))&&!companion)||
                    heap.native.storageMode!=MTLStorageModeShared||!heap.native.contents)
                    return failure(invalidArgument);
                const auto metaOffset=args[2]*24,metaBytes=args[2]*args[4]+(companion?samplerMetadataHeaderSize(args[6]!=0):0);
                const auto sparseOffset=sparseViewCompanionOffset(args[2],static_cast<std::uint32_t>(args[4]),!deferred,args[7]!=0);
                const auto required=sparse?sparseOffset+(compact?0:args[2]*24):
                    args[7]?unclampedViewOffset(args[2],static_cast<std::uint32_t>(args[4]),!deferred)+args[2]*24:
                    metaOffset+metaBytes+args[2]*(companion?(args[5]?72:48):deferred?0:24);
                if(metaBytes>UINT32_MAX||required>heap.length)
                    return failure(invalidArgument);
                NativeView metadataView;
                auto &d=metadataView.description;
                d.kind=ViewKind::ShaderResource;d.dimension=1;d.flags=1;
                d.format=DXGI_FORMAT_R32_TYPELESS;
                d.firstElement=metaOffset/4;d.elementCount=static_cast<std::uint32_t>(metaBytes/4);
                if(!makeBufferView(heap,nullptr,metadataView)||metadataView.record[1]||
                    metadataView.record[2]!=metaBytes)return failure(invalidArgument);
                if(sparse){
                    auto table=compact?zeroSparseDescriptorTable(device_->native()):heap.native;
                    if(!table)return failure(outOfMemory);
                    heap.descriptorSparseTable=std::make_shared<SparseDescriptorTable>(table,
                        compact?0:heap.baseOffset+sparseOffset,nullptr,!compact);
                    if(compact)updateResidency(table,true);
                }
                if(deferred)std::memcpy(heap.descriptorMetadataRecord,metadataView.record,sizeof(heap.descriptorMetadataRecord));
                else{
                    auto *records=static_cast<std::byte *>(heap.native.contents)+heap.baseOffset+metaOffset+metaBytes;
                    for(std::uint64_t i=0;i<args[2];++i){
                        const std::uint64_t delta=i*args[4];
                        const std::uint64_t record[]={metadataView.record[0]+delta,0,metadataView.record[2]-delta};
                        std::memcpy(records+i*24,record,sizeof(record));
                    }
                }
            }
            found->second.descriptorType = static_cast<std::uint32_t>(args[1]);
            found->second.descriptorCount = static_cast<std::uint32_t>(args[2]);
            found->second.descriptorMetadataStride=static_cast<std::uint32_t>(args[4]);
            found->second.descriptorPackedBorder=args[5]!=0;
            found->second.descriptorPointReduction=args[6]!=0;
            found->second.descriptorUnclampedViews=args[7]!=0;
            found->second.descriptorCompactSparse=compact;
            found->second.descriptorDeferredMetadata=deferred;
            break;
        }
        case DeviceOperation::PublishTypedBufferViews: {
            if(!device_||args[0]!=deviceId_||args[4]!=1)return failure(invalidArgument);
            if(args[1]||args[2]||args[3]||args[5]||args[6]||args[7]||!inputBytes)return failure(invalidArgument);
            auto *bytes=static_cast<const std::byte *>(input);
            std::size_t offset=0;
            while(offset<inputBytes){
                if(inputBytes-offset<sizeof(TypedViewRangeWire))return failure(invalidArgument);
                TypedViewRangeWire wire{};std::memcpy(&wire,bytes+offset,sizeof(wire));offset+=sizeof(wire);
                if(!wire.buffer||!wire.count||wire.count>(inputBytes-offset)/sizeof(ViewDescription))return failure(invalidArgument);
                offset+=std::size_t(wire.count)*sizeof(ViewDescription);
            }
            offset=0;
            while(offset<inputBytes){
                TypedViewRangeWire wire{};std::memcpy(&wire,bytes+offset,sizeof(wire));offset+=sizeof(wire);
                const auto extent=std::size_t(wire.count)*sizeof(ViewDescription);
                const auto status=publishTypedBufferViews(wire.buffer,wire.first,wire.count,bytes+offset,extent);
                if(status)return failure(status);
                offset+=extent;
            }
            break;
        }
        case DeviceOperation::CreateHeap: {
            if (!device_ || args[0] != deviceId_ || !args[1] || args[2]>1 || inputBytes||
                (args[3]&&(!args[2]||args[3]!=4096)))
                return failure(invalidArgument);
            const auto identity = allocateObjectId();
            if(args[2]&&args[1]<=UINT64_C(64)*1024*1024){
                auto span=allocatePrivateHeap(args[1],args[3]?args[3]:SparsePageBytes);
                if(!span)return failure(outOfMemory);
                privateHeaps_.emplace(identity,std::move(span));reply.values[0]=identity;
                if(args[7]==args[1])reply.values[1]=args[1];
                break;
            }
            auto *descriptor = [MTLHeapDescriptor new];
            if([device_->native() supportsFamily:MTLGPUFamilyMetal4])
                descriptor.maxCompatiblePlacementSparsePageSize=MTLSparsePageSize64;
            descriptor.size = args[1];
            descriptor.resourceOptions = MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeTracked;
            descriptor.type = MTLHeapTypePlacement;
            NativeMemoryLease memory;
            id<MTLHeap> heap = device_->newHeap(descriptor,memory);
            [descriptor release];
            if (!heap)
                return failure(outOfMemory);
            try {
                heaps_.emplace(identity,HeapResource{heap,memory});
            } catch (...) {
                [heap release];
                throw;
            }
            updateResidency(heap, true);
            reply.values[0] = identity;
            if(args[7]==args[1])reply.values[1]=args[1];
            break;
        }
        case DeviceOperation::CreatePlacedBuffer: {
            if (inputBytes || !device_ || !args[2] || args[3]>UINT32_MAX)
                return failure(invalidArgument);
            const auto identity = allocateObjectId();
            BufferResource resource{};
            auto heap = heaps_.find(args[0]);
            auto parent = buffers_.find(args[0]);
            auto privateHeap=privateHeaps_.find(args[0]);
            if(privateHeap!=privateHeaps_.end()){
                const auto &span=privateHeap->second;
                if(args[1]>span->bytes||args[2]>span->bytes-args[1])return failure(invalidArgument);
                resource={[span->arena->buffer retain],span->offset+args[1],args[2]};
                resource.sliceLifetime=span;
                resource.memory=span->arena->memory;
            }else if (heap != heaps_.end()) {
                if (externalHeaps_.count(args[0]))
                    return failure(invalidArgument);
                auto native = [device_->native() heapBufferSizeAndAlignWithLength:args[2]
                    options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeTracked];
                if (!native.align || args[1] % native.align || args[1] > heap->second.native.size ||
                    native.size > heap->second.native.size - args[1])
                    return failure(invalidArgument);
                auto buffer = [heap->second.native newBufferWithLength:args[2]
                    options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeTracked offset:args[1]];
                if (!buffer)
                    return failure(outOfMemory);
                resource = {buffer, 0, args[2]};
                resource.memory=heap->second.memory;
            } else if (parent != buffers_.end()) {
                // Shared heap placement is a view into the one imported
                // native buffer, so CPU and GPU see identical storage.
                const auto &base = parent->second;
                if (args[1] > base.length || args[2] > base.length - args[1])
                    return failure(invalidArgument);
                resource = {[base.native retain], base.baseOffset + args[1], args[2]};
                resource.sliceLifetime = base.sliceLifetime;
                resource.poolBacking = base.poolBacking;
                resource.memory=base.memory;
            } else {
                return failure(invalidArgument);
            }
            resource.ownsAllocation = false;
            resource.resourceFlags = static_cast<std::uint32_t>(args[3]);
            try {
                const bool explicitAS=(resource.resourceFlags&D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE)!=0;
                const bool nativePlacement=resource.native.heap&&resource.native.storageMode==MTLStorageModePrivate;
                if(nativePlacement&&(resource.resourceFlags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                    resource.restartFreeVersion=std::make_shared<std::atomic<std::uint32_t>>(0);
                if(explicitAS&&!nativePlacement){
                    [resource.native release];return failure(notImplemented);
                }
                if(nativePlacement&&(explicitAS||(resource.resourceFlags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
                    resource.accelerationStructures=std::make_shared<NativeAccelerationStructureTable>();
                buffers_.emplace(identity, resource);
            } catch (...) {
                [resource.native release];
                throw;
            }
            reply.values[0] = identity;
            reply.values[1] = resource.native.gpuAddress + resource.baseOffset;
            break;
        }
        case DeviceOperation::CreatePlacedTexture: {
            auto heap = heaps_.find(args[0]);
            TextureDescription description{};
            if (heap == heaps_.end() || externalHeaps_.count(args[0]) ||
                !decodeTextureDescription(input,inputBytes,description))
                return failure(invalidArgument);
            if(description.layout==D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)
                return createPlacedTiledTexture(args[0],description,args[1]);
            if(planarVideoPlanes(description.format)>1){
                auto texture=newPlanarTextureStorage(*device_,description,heap->second.native,args[1]);
                if(!texture.primary)return failure(invalidArgument);
                texture.memory=heap->second.memory;
                const auto identity=allocateObjectId();
                try{registerTexture(identity,texture,description);}
                catch(...){texture.release();throw;}
                reply.values[0]=identity;break;
            }
            id<MTLTexture> texture=nil;
            switch(newPlacedTexture(heap->second.native,description,args[1],texture)){
            case PlacedTextureStatus::InvalidArgument:return failure(invalidArgument);
            case PlacedTextureStatus::Unsupported:return failure(notImplemented);
            case PlacedTextureStatus::OutOfMemory:return failure(outOfMemory);
            case PlacedTextureStatus::Success:break;
            }
            const auto identity=allocateObjectId();
            try {
                NativeTextureStorage storage(texture);
                storage.memory=heap->second.memory;
                registerTexture(identity,storage,description);
            } catch (...) {
                [texture release];
                throw;
            }
            reply.values[0] = identity;
            break;
        }
        case DeviceOperation::CreateRecording: {
            if (!device_ || args[0] != deviceId_ || args[1]>1 || args[5]||args[6]||
                !mappedPayload(args,payload,8))
                return failure(invalidArgument);
            const auto id = allocateObjectId();
            Recording recording{};recording.closed=args[1]!=0;
            if(!recording.append(std::move(payload)))return failure(invalidArgument);
            recordings_.emplace(id,std::move(recording));
            reply.values[0] = id;
            break;
        }
        case DeviceOperation::AppendRecording: {
            auto recording = recordings_.find(args[0]);
            if (recording == recordings_.end() || recording->second.closed || args[1]||
                !mappedPayload(args,payload,8)||payload.empty()||
                !recording->second.append(std::move(payload),args[5],args[6]))
                return failure(invalidArgument);
            break;
        }
        case DeviceOperation::CloseRecording: {
            auto recording = recordings_.find(args[0]);
            if (recording == recordings_.end() || recording->second.closed || args[1]||args[5]||args[6]||
                !mappedPayload(args,payload,8)||!recording->second.append(std::move(payload)))
                return failure(invalidArgument);
            recording->second.closed = true;
            break;
        }
        case DeviceOperation::ExecuteRecordings: {
            auto queue = queues_.find(args[0]);
            if (queue == queues_.end() || args[2]>1)
                return failure(invalidArgument);
            std::vector<RecordingRange> ranges;
            auto appendRemote=[&](std::uint64_t id){
                const auto recording = recordings_.find(id);
                if (recording == recordings_.end() || !recording->second.closed)
                    return false;
                bool begin = true;
                for (const auto &range : recording->second.ranges) {
                    ranges.push_back({range, begin});
                    begin = false;
                }
                return true;
            };
            if(args[2]){
                if(args[1]>inputBytes/sizeof(ExecuteRecordingWire))return failure(invalidArgument);
                auto backing=std::make_shared<const std::vector<std::byte>>(std::move(payload));
                std::size_t offset=0;
                for(std::uint64_t i=0;i<args[1];++i){
                    if(sizeof(ExecuteRecordingWire)>backing->size()-offset)return failure(invalidArgument);
                    ExecuteRecordingWire wire{};
                    std::memcpy(&wire,backing->data()+offset,sizeof(wire));offset+=sizeof(wire);
                    if(wire.remote){
                        if(wire.bytes||!appendRemote(wire.remote))return failure(invalidArgument);
                    }else{
                        if((wire.bytes&7)||wire.bytes>backing->size()-offset)return failure(invalidArgument);
                        ranges.push_back({backing,true,offset,static_cast<std::size_t>(wire.bytes)});
                        offset+=static_cast<std::size_t>(wire.bytes);
                    }
                }
                if(offset!=backing->size())return failure(invalidArgument);
            }else{
                if(inputBytes%sizeof(std::uint64_t))return failure(invalidArgument);
                auto *bytes=static_cast<const std::byte *>(input);
                for(std::size_t offset=0;offset<inputBytes;offset+=sizeof(std::uint64_t)){
                    std::uint64_t id;
                    std::memcpy(&id,bytes+offset,sizeof(id));
                    if(!appendRemote(id))return failure(invalidArgument);
                }
            }
            if(!submissionInputs_){
                VideoCodecTable codecs;
                for(const auto &entry:videoStreams_)
                    if(nativeVideoPacket(entry.second.codec->mode()))codecs.emplace(entry.first,entry.second.codec);
                if(!submissionBuffers_)submissionBuffers_=std::make_shared<SubmissionBufferTable>(buffers_);
                if(!submissionTextures_)submissionTextures_=std::make_shared<SubmissionTextureTable>(textures_);
                if(!submissionPipelines_)submissionPipelines_=std::make_shared<SubmissionPipelineTable>(roots_,computePipelines_,graphicsPipelines_,stateObjects_);
                if(!submissionSparse_)submissionSparse_=std::make_shared<SubmissionSparseTable>(sparseResources_);
                submissionInputs_=std::make_shared<SubmissionInputs>(device_,submissionBuffers_,submissionTextures_,submissionPipelines_,
                    samplers_,views_,queries_,submissionSparse_,mappedTextures_,captureMemory(),std::move(codecs));
            }
            auto result = queue->second->submit(std::move(ranges),submissionInputs_);
            if (result.status != SubmissionStatus::Submitted)
                return failure(result.status == SubmissionStatus::UnsupportedCommand
                    ? notImplemented : result.status == SubmissionStatus::MetalFailure
                    ? deviceRemoved : invalidArgument);
            reply.values[0] = result.completion;
            break;
        }
        case DeviceOperation::QueryCompletion: {
            auto queue = queues_.find(args[0]);
            if (inputBytes || queue == queues_.end())
                return failure(invalidArgument);
            if (!queue->second->pollCompleted())
                return failure(deviceRemoved);
            reply.values[0] = queue->second->completed();
            collectRetiredSparseHeaps();
            break;
        }
        case DeviceOperation::ReleaseMappedBuffer: {
            const bool track=args[1]==1;
            if(args[1]>1||args[2]||args[3]||args[4]||args[5]||args[6]||args[7]||
                (!track&&inputBytes)||inputBytes%sizeof(std::uint64_t)||
                inputBytes/sizeof(std::uint64_t)>mappedRetirementBatch||(!args[0]&&(!track||!inputBytes)))
                return failure(invalidArgument);
            std::array<std::uint64_t,mappedRetirementBatch> pending{};
            const auto count=inputBytes/sizeof(std::uint64_t);
            if(count)std::memcpy(pending.data(),input,inputBytes);
            for(std::size_t i=0;i<count;++i)
                if(!retiredMapped_.count(pending[i]))return failure(invalidArgument);
            if(args[0]){
                const auto buffer=buffers_.find(args[0]);
                if(buffer==buffers_.end()||!buffer->second.sliceLifetime||buffer->second.transportAnchor)
                    return failure(invalidArgument);
                offered_.erase(args[0]);priorities_.erase(args[0]);
                releaseViews(args[0]);
                invalidateSubmissionInputs(SubmissionChange::Buffers);
                reply.values[0]=buffer->second.sliceLifetime.use_count()==1;
                if(track&&!reply.values[0])
                    retiredMapped_.emplace(args[0],buffer->second.sliceLifetime);
                if(buffer->second.ownsAllocation)updateResidency(buffer->second.native,false);
                [buffer->second.native release];buffers_.erase(buffer);
            }
            for(std::size_t i=0;i<count;++i){
                const auto retired=retiredMapped_.find(pending[i]);
                if(retired==retiredMapped_.end()||retired->second.expired()){
                    reply.values[1+i/64]|=UINT64_C(1)<<(i%64);
                    if(retired!=retiredMapped_.end())retiredMapped_.erase(retired);
                }
            }
            break;
        }
        case DeviceOperation::ReleaseObject: {
            const auto video = videoStreams_.find(args[0]);
            if (video != videoStreams_.end()) {
                if (inputBytes || std::any_of(args + 1, args + 8, [](auto value){ return value != 0; }))
                    return failure(invalidArgument);
                if (nativeVideoPacket(video->second.codec->mode())) invalidateSubmissionInputs(SubmissionChange::None);
                else video->second.codec->close();
                videoStreams_.erase(video);
                break;
            }
            if (inputBytes)
                return failure(invalidArgument);
            offered_.erase(args[0]);priorities_.erase(args[0]);
            auto queue=queues_.find(args[0]);
            if(queue!=queues_.end()){
                if(!queue->second->pollCompleted()||queue->second->completed()!=queue->second->submitted())
                    retiredQueues_.push_back(queue->second);
                queues_.erase(queue);collectRetiredSparseHeaps();break;
            }
            if (recordings_.erase(args[0]))
                break;
            if (roots_.erase(args[0]) || shaders_.erase(args[0]) || computePipelines_.erase(args[0]) || graphicsPipelines_.erase(args[0]) || stateObjects_.erase(args[0]))
                break;
            const auto query = queries_.find(args[0]);
            if (query != queries_.end()) {
                updateResidency(backingAllocation(args[0]), false);
                queries_.erase(query);
                break;
            }
            auto buffer = buffers_.find(args[0]);
            if (buffer != buffers_.end()) {
                releaseViews(args[0]);
                if (buffer->second.ownsAllocation) updateResidency(buffer->second.native, false);
                [buffer->second.native release];
                buffers_.erase(buffer);
                if(auto sparse=sparseResources_.find(args[0]);sparse!=sparseResources_.end()){
                    updateResidency(sparse->second.residency->native,false);
                    invalidateSubmissionInputs(SubmissionChange::Sparse);
                    sparseResources_.erase(sparse);collectRetiredSparseHeaps();
                }
                if(!privateArenas_.empty())collectPrivateArenas();
                break;
            }
            auto texture = textures_.find(args[0]);
            if (texture != textures_.end()) {
                releaseViews(args[0]);
                mappedTextures_.erase(args[0]);
                // A linear texture can alias a still-live imported buffer.
                // The buffer's owner, not each view, owns its residency.
                auto nativeBuffer=texture->second.primary.buffer;
                const bool borrowedBuffer=nativeBuffer&&std::any_of(buffers_.begin(),buffers_.end(),
                    [nativeBuffer](const auto &entry){return entry.second.native==nativeBuffer;});
                const bool shared=sharedNativeAllocations_.erase(args[0])!=0;
                const auto native=backingAllocation(args[0]);
                const bool otherView=shared&&std::any_of(textures_.begin(),textures_.end(),
                    [&](const auto &entry){return entry.first!=args[0]&&entry.second.primary==texture->second.primary;});
                if ((texture->second.ownedHeap||!texture->second.primary.heap)&&!borrowedBuffer&&!otherView)
                    updateResidency(native,false);
                texture->second.release();
                textures_.erase(texture);
                if(auto sparse=sparseResources_.find(args[0]);sparse!=sparseResources_.end()){
                    updateResidency(sparse->second.residency->native,false);
                    invalidateSubmissionInputs(SubmissionChange::Sparse);
                    sparseResources_.erase(sparse);collectRetiredSparseHeaps();
                }
                break;
            }
            auto heap = heaps_.find(args[0]);
            if (heap != heaps_.end()) {
                if(heap->second.everSparse||externalHeaps_.count(args[0])){
                    retiredSparseHeaps_.emplace(args[0],RetiredHeap<HeapResource>{heap->second,{}});
                    heaps_.erase(heap);sharedNativeAllocations_.erase(args[0]);
                    collectRetiredSparseHeaps();
                }else{
                    updateResidency(heap->second.native,false);
                    [heap->second.native release];
                    heaps_.erase(heap);sharedNativeAllocations_.erase(args[0]);
                }
                break;
            }
            auto privateHeap=privateHeaps_.find(args[0]);
            if(privateHeap!=privateHeaps_.end()){
                if(privateHeap->second->everSparse)retiredPrivateHeaps_.emplace(args[0],
                    RetiredHeap<std::shared_ptr<PrivateHeapSpan>>{privateHeap->second,{}});
                privateHeaps_.erase(privateHeap);sharedNativeAllocations_.erase(args[0]);collectRetiredSparseHeaps();collectPrivateArenas();break;
            }
            if (args[0] == deviceId_ && device_) {
                if (!recordings_.empty() || !queues_.empty() || !buffers_.empty() || !textures_.empty() || !heaps_.empty() ||
                    !privateHeaps_.empty()||!roots_.empty() || !shaders_.empty() || !computePipelines_.empty() || !graphicsPipelines_.empty() || !stateObjects_.empty() || !queries_.empty())
                    return failure(invalidArgument);
                releasePending_ = !drainBackingWork();
                if (!releasePending_)
                    releaseAll();
                break;
            }
            return failure(invalidArgument);
        }
        default:
            return failure(notImplemented);
        }
    } catch (const std::bad_alloc &) {
        return failure(outOfMemory);
    }
    return reply;
}

} // namespace asb
