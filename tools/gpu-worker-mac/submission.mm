#include "submission.h"
#include "native-diagnostics.h"
#include "barrier-scope.h"
#include "texture-copy.h"
#include "clear-operations.h"
#include "indirect-operations.h"
#include "resolve-operations.h"
#include "native-utility-library.h"
#include "raytracing-resources.h"
#include "work-graph.h"
#include "video-codec.h"
#include "dxva-avc.h"
#include "dxva-hevc.h"
#define BOOL ASBWindowsBOOL
#include "native-format-record.h"
#undef BOOL
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>
#include <algorithm>
#include <optional>
#include <cfenv>
#include <cmath>
#include <objc/runtime.h>

#define BOOL ASBWindowsBOOL
#include "../transport/command-stream.h"
#undef BOOL

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <unordered_set>
#include <set>
#include <atomic>
#include <string>
#include <chrono>
#include <thread>

D3D12_RESOURCE_STATES D3D12BarrierLayoutToD3D12ResourceState(D3D12_BARRIER_LAYOUT layout)
{
    static constexpr std::uint32_t states[]={
        0xac3,0x4,0x8,0x10,0x20,0xc0,0x800,0x400,
        0x2000,0x1000,0x1000000,0x10000,0x20000,0x40000,0x80000,0x200000,
        0x800000,0,0xac3,0x8,0xc0,0x800,0x400,0,
        0xac3,0x8,0xc0,0x800,0x400};
    const auto index=static_cast<std::uint32_t>(layout)-1u;
    return index<std::size(states)?static_cast<D3D12_RESOURCE_STATES>(states[index]):D3D12_RESOURCE_STATE_COMMON;
}

extern "C" bool asbTessellationIndirectConfiguration(IRRuntimePrimitiveType,MTLIndexType,bool,
    const IRRuntimeTessellationPipelineConfig *,IRRuntimeDrawInfo *,MTLSize *,MTLSize *,
    std::uint32_t *,std::uint32_t *);

struct tagRECT { std::int32_t left, top, right, bottom; };
static_assert(sizeof(tagRECT) == sizeof(D3D12_RECT));
static MTLScissorRect clipScissorRect(const tagRECT &r,std::int32_t width,std::int32_t height)
{
    const auto endX=std::max(0,std::min(width,std::max(r.left,r.right)));
    const auto endY=std::max(0,std::min(height,std::max(r.top,r.bottom)));
    const auto x=std::max(0,std::min(r.left,endX));
    const auto y=std::max(0,std::min(r.top,endY));
    return {static_cast<NSUInteger>(x),static_cast<NSUInteger>(y),
        static_cast<NSUInteger>(endX-x),static_cast<NSUInteger>(endY-y)};
}

static std::vector<MTLScissorRect> GetScissorRects(id<MTLTexture> texture,
    const std::vector<tagRECT> &rects)
{
    if (rects.empty()) return {{0, 0, texture.width, texture.height}};
    std::vector<MTLScissorRect> result;
    result.reserve(rects.size());
    for (const auto &r : rects)
        result.push_back(clipScissorRect(r,static_cast<std::int32_t>(texture.width),static_cast<std::int32_t>(texture.height)));
    return result;
}

namespace asb {

void BufferAddressIndex::invalidate() noexcept
{
    points_.clear();entries_.clear();
    built_=pointsAttempted_=pointsReady_=false;
    invalidateReferences();
}

void BufferAddressIndex::prepare()
{
    if(!built_)build();
    if(!pointsAttempted_){
        pointsAttempted_=true;
        try{buildPoints();pointsReady_=true;}
        catch(const std::bad_alloc &){points_.clear();}
    }
    references();
}

std::shared_ptr<const BufferAddressIndex::References> BufferAddressIndex::references()
{
    if(!references_){
        auto refs=std::make_shared<References>();
        std::unordered_set<void *> retained;
        for(const auto &entry:buffers_){
            if(entry.second.descriptorPools)refs->pools.push_back(entry.second.descriptorPools);
            if(entry.second.accelerationStructures)refs->accelerationStructures.push_back(entry.second.accelerationStructures);
            const auto &slice=entry.second.sliceLifetime;
            if(slice&&retained.insert(slice.get()).second)refs->slices.push_back(slice);
            const auto &companion=entry.second.descriptorSparseTable;
            if(companion&&companion->slice&&retained.insert(companion->slice.get()).second)
                refs->slices.push_back(companion->slice);
        }
        references_=std::move(refs);
    }
    return references_;
}

const BufferResource *BufferAddressIndex::resolve(std::uint64_t address,std::uint64_t bytes,NSUInteger &offset,
    std::uint32_t requiredFlags,ResolvedPoint *point)
{
    if(point)*point={};
    if(!address||bytes>UINT64_MAX-address)return nullptr;
    if(!built_)build();
    const Entry *found=nullptr;
    if(bytes==1&&!requiredFlags){
        if(!pointsAttempted_){
            pointsAttempted_=true;
            try{buildPoints();pointsReady_=true;}
            catch(const std::bad_alloc &){points_.clear();}
        }
        if(pointsReady_){
            auto it=std::upper_bound(points_.begin(),points_.end(),address,
                [](std::uint64_t value,const PointRange &range){return value<range.base;});
            if(it!=points_.begin()){
                --it;
                if(address<it->end){
                    found=it->entry;
                    if(point)*point={it->base,it->end,found->resource};
                }
            }
        }
    }
    if(bytes!=1||!pointsReady_||requiredFlags)search(0,entries_.size(),address,address+bytes,found,requiredFlags);
    if(!found)return nullptr;
    offset=found->resource->baseOffset+address-found->base;
    return found->resource;
}

void BufferAddressIndex::buildPoints()
{
    struct Event { std::uint64_t position; const Entry *entry; bool begin; };
    std::vector<Event> events;
    if(entries_.size()<=events.max_size()/2)events.reserve(entries_.size()*2);
    for(const auto &entry:entries_)if(entry.base<entry.end){
        events.push_back({entry.base,&entry,true});events.push_back({entry.end,&entry,false});
    }
    std::sort(events.begin(),events.end(),[](const Event &a,const Event &b){return a.position<b.position;});
    const auto smaller=[](const Entry *a,const Entry *b){
        return a->resource->length<b->resource->length||
            (a->resource->length==b->resource->length&&a->order<b->order);
    };
    std::set<const Entry *,decltype(smaller)> active(smaller);
    points_.clear();
    for(std::size_t i=0;i<events.size();){
        const auto position=events[i].position;
        do {
            const auto &event=events[i++];
            if(event.begin)active.insert(event.entry);else active.erase(event.entry);
        }while(i<events.size()&&events[i].position==position);
        if(i==events.size()||active.empty())continue;
        const auto *selected=*active.begin();
        const auto end=events[i].position;
        if(!points_.empty()&&points_.back().end==position&&points_.back().entry==selected)
            points_.back().end=end;
        else points_.push_back({position,end,selected});
    }
}

void BufferAddressIndex::build()
{
    entries_.clear();entries_.reserve(buffers_.size());
    std::size_t order=0;
    for(const auto &item:buffers_){
        const auto &buffer=item.second;
        const auto ordinal=order++;
        if(!buffer.native||buffer.transportAnchor)continue;
        const auto gpu=buffer.native.gpuAddress;
        if(buffer.baseOffset>UINT64_MAX-gpu)continue;
        const auto base=gpu+buffer.baseOffset;
        if(buffer.length>UINT64_MAX-base)continue;
        const auto end=base+buffer.length;
        entries_.push_back({base,end,end,buffer.length,ordinal,&buffer});
    }
    std::sort(entries_.begin(),entries_.end(),[](const Entry &a,const Entry &b){
        return a.base<b.base||(a.base==b.base&&a.order<b.order);
    });
    summarize(0,entries_.size());
    built_=true;
}
const BufferAddressIndex::Entry *BufferAddressIndex::summarize(std::size_t first,std::size_t last)
{
    if(first==last)return nullptr;
    const auto middle=first+(last-first)/2;
    auto &entry=entries_[middle];
    const auto absorb=[&](const Entry *child){
        if(child){entry.maxEnd=std::max(entry.maxEnd,child->maxEnd);
            entry.minLength=std::min(entry.minLength,child->minLength);}
    };
    absorb(summarize(first,middle));absorb(summarize(middle+1,last));
    return &entry;
}
void BufferAddressIndex::search(std::size_t first,std::size_t last,std::uint64_t address,std::uint64_t end,
    const Entry *&found,std::uint32_t requiredFlags)const
{
    if(first==last)return;
    const auto middle=first+(last-first)/2;
    const auto &entry=entries_[middle];
    if(entry.maxEnd<end||(found&&entry.minLength>found->resource->length))return;
    if(entry.base>address){search(first,middle,address,end,found,requiredFlags);return;}
    if(entry.end>=end&&(entry.resource->resourceFlags&requiredFlags)==requiredFlags&&(!found||entry.resource->length<found->resource->length||
        (entry.resource->length==found->resource->length&&entry.order<found->order)))found=&entry;
    search(middle+1,last,address,end,found,requiredFlags);
    search(first,middle,address,end,found,requiredFlags);
}


struct NativeMetal4Operation {
    enum class Kind {Timestamp,Recording,Compute};
    id<MTL4CommandBuffer> command=nil;
    id<MTL4CommandAllocator> allocator=nil;
    std::shared_ptr<MetalDevice> pairOwner;
    id<MTLBuffer> resolved=nil;
    id<MTLResidencySet> residency=nil;
    std::shared_ptr<NativeQueryHeap> heap;
    std::shared_ptr<SubmissionInputs> inputs;
    Kind kind=Kind::Timestamp;
    bool begun=false,ended=false;
    std::vector<id<MTLBuffer>> retainedBuffers;
    std::uint32_t first=0,count=0;
    enum class Residency { Unused, Reusable, Fresh };
    bool acquire(const std::shared_ptr<MetalDevice> &device,Residency mode=Residency::Reusable){
        const auto pair=device->acquireCommandPair();
        if(!pair.command)return false;
        pairOwner=device;command=pair.command;allocator=pair.allocator;residency=pair.residency;
        if(mode==Residency::Fresh&&residency){
            auto fresh=[device->native() newCommandAllocator];
            if(!fresh)return false;
            [allocator release];allocator=fresh;
            [residency release];residency=nil;
        }
        if(mode!=Residency::Unused&&!residency){
            auto descriptor=[MTLResidencySetDescriptor new];
            descriptor.label=@"D3D12 Metal4 command residency";
            residency=[device->native() newResidencySetWithDescriptor:descriptor error:nullptr];
            [descriptor release];
        }
        return mode==Residency::Unused||residency;
    }
    ~NativeMetal4Operation(){
        if(begun&&!ended)[command endCommandBuffer];
        if(pairOwner)pairOwner->returnCommandPair({allocator,command,residency});
        [resolved release];for(auto buffer:retainedBuffers)[buffer release];
    }
};
struct NativeMetal4Batch {
    id<MTLSharedEvent> event=nil;
    std::vector<std::shared_ptr<NativeMetal4Operation>> operations;
    std::shared_ptr<void> lifetime;
    std::atomic<std::size_t> retired{0};
    std::atomic<bool> failed{false};
    bool directRecording=false;
    void cancel(){
        failed.store(true,std::memory_order_release);
        // This is only a private bridge event, never the Windows
        // completion event. Unblock native cleanup on actual device loss.
        if(event)event.signaledValue=UINT64_MAX;
    }
    ~NativeMetal4Batch(){[event release];}
};
struct SubmissionQueue::PreparationContext {
    std::unique_ptr<ClearPipelines> clears;
    std::unique_ptr<IndirectOperations> indirect;
    std::unique_ptr<ResolvePipelines> resolves;
    VideoProcessingPipelines videoProcessing;
    std::shared_ptr<NativeRaytracingKernels> raytracing;
    id<MTLComputePipelineState> streamOutputCapacity=nil,streamOutputScan=nil,streamOutputScatter=nil;
    id<MTL4ArgumentTable> vertexTable=nil,fragmentTable=nil,computeTable=nil,indirectTable=nil;
    struct ResourceAccess {
        std::uint32_t reads=0,writes=0;
    };
    struct ResourceAccessTable {
        struct Position {
            id<MTLResource> native=nil;
            std::uint64_t generation=0,rangeGeneration=0;
            std::size_t index=0,rangeIndex=0;
            ResourceAccess compute,render;
        };
        struct Entry {
            id<MTLResource> native;
            ResourceAccess access;
            Position *position;
        };
        std::unordered_map<id<MTLResource>,Position> positions;
        std::vector<Entry> entries;
        std::uint64_t generation=1;
        Position &position(id<MTLResource> resource)
        {
            auto &entry=positions[resource];
            entry.native=resource;
            return entry;
        }
        Position *resolve(id<MTLResource> resource){return resource?&position(resource):nullptr;}
        ResourceAccess &access(id<MTLResource> resource,Position &position)
        {
            if(position.generation!=generation){
                const auto index=entries.size();
                entries.push_back({resource,{},&position});
                position.generation=generation;position.index=index;
            }
            return entries[position.index].access;
        }
        ResourceAccess &operator[](id<MTLResource> resource){return access(resource,position(resource));}
        void clear()
        {
            if(entries.empty())return;
            entries.clear();
            if(++generation==0){
                for(auto &entry:positions)entry.second.generation=0;
                generation=1;
            }
        }
        auto begin() const {return entries.begin();}
        auto end() const {return entries.end();}
    };
    ResourceAccessTable activeResources;
    std::uint64_t shaderRangeGeneration=0;
    struct DescriptorBinding {
        struct View {
            const NativeView *view=nullptr;
            ResourceAccessTable::Position *texture=nullptr,*resource=nullptr,*counter=nullptr;
            bool writes=false,staged=false,bufferAlias=false;
        };
        std::uint64_t generation=0;
        std::array<std::uint64_t,3> record{};
        std::uint32_t type=0,count=0;
        std::array<View,4> views;
        ResourceAccessTable::Position *buffer=nullptr;
        bool bufferWrites=false,bufferAlias=false;
    };
    static constexpr std::size_t DescriptorCacheSlots=1024;
    std::unique_ptr<DescriptorBinding[]> descriptorBindings;
    std::weak_ptr<SubmissionInputs> descriptorOwner;
    std::uint64_t descriptorGeneration=0;
    bool descriptorCacheAttempted=false;
    void beginDescriptorBindings(const std::shared_ptr<SubmissionInputs> &inputs)
    {
        activeResources.clear();
        if(!descriptorOwner.owner_before(inputs)&&!inputs.owner_before(descriptorOwner))return;
        activeResources.positions.clear();
        descriptorOwner=inputs;
        if(++descriptorGeneration==0){
            if(descriptorBindings)for(std::size_t i=0;i<DescriptorCacheSlots;++i)descriptorBindings[i].generation=0;
            descriptorGeneration=1;
        }
    }
    DescriptorBinding *descriptorBinding(const std::uint64_t (&record)[3],std::uint32_t type)
    {
        if(!descriptorCacheAttempted){
            descriptorCacheAttempted=true;
            descriptorBindings.reset(new(std::nothrow) DescriptorBinding[DescriptorCacheSlots]);
        }
        if(!descriptorBindings)return nullptr;
        auto hash=record[0]*UINT64_C(0x9e3779b185ebca87)^record[1]*UINT64_C(0xc2b2ae3d27d4eb4f)^
            record[2]*UINT64_C(0x165667b19e3779f9)^type;
        hash^=hash>>33;hash*=UINT64_C(0xff51afd7ed558ccd);hash^=hash>>33;
        return &descriptorBindings[hash&(DescriptorCacheSlots-1)];
    }
    explicit PreparationContext(id<MTLDevice> device)
        :clears(std::make_unique<ClearPipelines>(device)),indirect(std::make_unique<IndirectOperations>(device)),
         resolves(std::make_unique<ResolvePipelines>(device)),videoProcessing(device){}
    ~PreparationContext(){[streamOutputCapacity release];[streamOutputScan release];[streamOutputScatter release];
        [vertexTable release];[fragmentTable release];[computeTable release];[indirectTable release];}
    bool prepareArgumentTable(id<MTLDevice> device,id<MTL4ArgumentTable> &table){
        if(table)return true;
        auto *descriptor=[MTL4ArgumentTableDescriptor new];
        descriptor.initializeBindings=NO;descriptor.maxBufferBindCount=31;
        descriptor.maxTextureBindCount=128;descriptor.maxSamplerStateBindCount=16;
        NSError *error=nil;
        table=[device newArgumentTableWithDescriptor:descriptor error:&error];
        [descriptor release];
        if(!table&&error)NSLog(@"ASB native Metal4 argument table: %@",error);
        return table!=nil;
    }
    bool prepareArgumentTables(id<MTLDevice> device){
        return prepareArgumentTable(device,vertexTable)&&prepareArgumentTable(device,fragmentTable);
    }
};

struct SubmissionQueue::RecordingSequence {
    id<MTLSharedEvent> event=nil;
    ~RecordingSequence(){[event release];}
};

struct SubmissionQueue::CommitItem {
    id<MTLCommandBuffer> buffer=nil;
    std::shared_ptr<void> lifetime;
    std::shared_ptr<NativeMetal4Batch> timestamps;
    std::shared_ptr<NativeVideoBatch> video;
};

struct SubmissionQueue::PreparedRecording {
    std::vector<RecordingRange> ranges;
    std::shared_ptr<SubmissionInputs> inputs;
    std::uint64_t serial=0;
    bool serialPreparation=false,scheduled=false,ready=false,boundedStatistics=false;
    bool modernCandidate=false,segmentedCandidate=false,modernFallback=false,groupFallback=false;
    std::shared_ptr<RecordingSequence> sequence;
    std::vector<std::shared_ptr<PreparedRecording>> parts;
    std::size_t phase=0,remainingParts=0;
    SubmissionResult result{SubmissionStatus::MetalFailure,0};
    id<MTLCommandBuffer> buffer=nil;
    std::shared_ptr<void> lifetime;
    std::shared_ptr<NativeMetal4Batch> timestamps;
    std::shared_ptr<NativeVideoBatch> video;
    ~PreparedRecording(){[buffer release];}
};

SubmissionQueue::SubmissionQueue(id<MTLCommandQueue> queue, id<MTLSharedEvent> completion)
    : queue_(queue),completion_(completion)
{
    preparation_=dispatch_queue_create("asb.metal.prepare",DISPATCH_QUEUE_CONCURRENT);
    submission_=dispatch_queue_create("asb.metal.submit",DISPATCH_QUEUE_SERIAL);
    execution_=[queue_.device newSharedEvent];
    if(submission_)completionListener_=[[MTLSharedEventListener alloc] initWithDispatchQueue:submission_];
}

SubmissionQueue *SubmissionQueue::create(const MetalDevice &device)
{
    return create(device.native());
}

SubmissionQueue *SubmissionQueue::create(id<MTLDevice> device)
{
    id<MTLCommandQueue> queue = [device newCommandQueueWithMaxCommandBufferCount:NativeWindow];
    id<MTLSharedEvent> completion = [device newSharedEvent];
    if (queue && completion) {
        if (auto *result = new (std::nothrow) SubmissionQueue(queue, completion)) {
            if(result->preparation_&&result->submission_&&result->execution_&&result->completionListener_)return result;
            delete result;return nullptr;
        }
    }
    [queue release];
    [completion release];
    return nullptr;
}

SubmissionQueue::~SubmissionQueue()
{
    abort();
    if(preparation_)dispatch_barrier_sync(preparation_,^{});
    if(submission_)dispatch_sync(submission_,^{});
    while(!pollAborted())std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if(preparation_)dispatch_release(preparation_);
    if(submission_)dispatch_release(submission_);
    idleContexts_.clear();
    surfaceBlitPipelines_.reset();
    [completionListener_ release];
    [execution_ release];
    [completion_ release];
    [completionStorage_ release];
    [metal4Queue_ release];[residency_ release];
    [queue_ release];
}

std::uint64_t SubmissionQueue::completed() const
{
    return completed_;
}

bool SubmissionQueue::attachCompletionRecord(const BufferResource &buffer)
{
    if(completionRecord_||!buffer.native||buffer.native.storageMode!=MTLStorageModeShared||
        !buffer.native.contents||buffer.length<sizeof(QueueCompletionWire)||buffer.transportAnchor||
        buffer.descriptorType!=UINT32_MAX||buffer.queueCompletion||
        buffer.baseOffset>buffer.native.length||sizeof(QueueCompletionWire)>buffer.native.length-buffer.baseOffset)
        return false;
    auto *address=static_cast<std::byte *>(buffer.native.contents)+buffer.baseOffset;
    if(reinterpret_cast<std::uintptr_t>(address)%alignof(QueueCompletionWire))return false;
    completionStorage_=[buffer.native retain];completionSlice_=buffer.sliceLifetime;completionMemory_=buffer.memory;
    completionRecord_=reinterpret_cast<QueueCompletionWire *>(address);
    __atomic_store_n(&completionRecord_->completed,completed_,__ATOMIC_RELEASE);
    __atomic_store_n(&completionRecord_->failed,std::uint64_t{0},__ATOMIC_RELEASE);
    return true;
}

bool SubmissionQueue::pollCompleted()
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto failed=[&]{
        if(completionRecord_)__atomic_store_n(&completionRecord_->failed,std::uint64_t{1},__ATOMIC_RELEASE);
        return false;
    };
    if (aborted_||preparationFailed_) return failed();
    const auto previous=completed_;
    while (!pending_.empty()) {
        const auto &entry = pending_.front();
        if(entry.timestamps&&entry.timestamps->failed.load(std::memory_order_acquire))return failed();
        if(entry.video&&entry.video->failed())return failed();
        if(!entry.buffer&&(!entry.timestamps||!entry.timestamps->directRecording))return failed();
        const auto status = entry.buffer.status;
        if (entry.buffer&&status == MTLCommandBufferStatusError) {
            if(entry.timestamps)entry.timestamps->cancel();
            if(entry.video)entry.video->cancel();
            std::fprintf(stderr, "Native queue command buffer failed: sequence=%llu status=%lu error=%s\n",
                static_cast<unsigned long long>(entry.value), static_cast<unsigned long>(status),
                entry.buffer.error.localizedDescription.UTF8String ?: "no Metal error description");
            NSArray<id<MTLCommandBufferEncoderInfo>> *encoders =
                entry.buffer.error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
            for (id<MTLCommandBufferEncoderInfo> encoder in encoders)
                std::fprintf(stderr,"Native encoder fault detail: label=%s state=%lu signs=%s\n",
                    encoder.label.UTF8String ?: "unlabeled",static_cast<unsigned long>(encoder.errorState),
                    encoder.debugSignposts.description.UTF8String ?: "none");
            return failed();
        }
        if (entry.buffer&&status != MTLCommandBufferStatusCompleted)
            break;
        if(entry.timestamps){
            if(entry.timestamps->retired.load(std::memory_order_acquire)!=entry.timestamps->operations.size())break;
            if(entry.timestamps->failed.load(std::memory_order_acquire))return failed();
        }
        // Both the GPU event and Metal's actual command-buffer state must
        // establish completion. An RPC receipt can never advance this value.
        if (!entry.intermediate&&completion_.signaledValue < entry.value)
            // Native command-buffer status and shared-event visibility
            // need not be observed in the same host poll. Retain the
            // submission until the real event arrives; never publish a
            // completion or disconnect the service on a transient read.
            break;
        if(entry.sequence&&entry.sequence->event.signaledValue<entry.phase)break;
        if(!entry.intermediate)completed_ = entry.value;
        [entry.buffer release];
        pending_.pop_front();
    }
    if(completionRecord_&&completed_!=previous)__atomic_store_n(&completionRecord_->completed,completed_,__ATOMIC_RELEASE);
    scheduleReady();
    return true;
}

void SubmissionQueue::abort()
{
    std::lock_guard<std::mutex> lock(mutex_);
    aborted_=true;
    if(completionRecord_)__atomic_store_n(&completionRecord_->failed,std::uint64_t{1},__ATOMIC_RELEASE);
    // No native commands were issued for these logical records. Drop
    // their ownership without advancing a completion event or serial.
    deferred_.clear();
    reservedPreparations_=0;
}

bool SubmissionQueue::pollAborted()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if(!aborted_)return false;
    while(!pending_.empty()) {
        auto &entry=pending_.front();
        const auto status=entry.buffer.status;
        const bool classicFault=entry.buffer&&status==MTLCommandBufferStatusError;
        if(entry.timestamps&&(classicFault||entry.timestamps->failed.load(std::memory_order_acquire)))entry.timestamps->cancel();
        if(classicFault&&entry.video)entry.video->cancel();
        if(entry.buffer&&status!=MTLCommandBufferStatusCompleted&&status!=MTLCommandBufferStatusError)break;
        if(entry.timestamps&&entry.timestamps->retired.load(std::memory_order_acquire)!=entry.timestamps->operations.size())break;
        if(entry.sequence&&entry.sequence->event.signaledValue<entry.phase)entry.sequence->event.signaledValue=entry.phase;
        if(!entry.intermediate&&execution_.signaledValue<entry.value)execution_.signaledValue=entry.value;
        [entry.buffer release];pending_.pop_front();
    }
    return pending_.empty()&&!preparing_&&!activePreparations_;
}

SubmissionResult SubmissionQueue::defer(std::function<bool()> ready,
    std::function<SubmissionResult()> issue,std::shared_ptr<PreparedRecording> recording)
{
    if (aborted_||preparationFailed_||submitted_ == UINT64_MAX) return {SubmissionStatus::MetalFailure, 0};
    const auto serial = submitted_ + 1;
    try {
        if(recording)recording->serial=serial;
        deferred_.push_back({serial,std::move(ready),std::move(issue),std::move(recording)});
    } catch (const std::bad_alloc &) {
        return {SubmissionStatus::MetalFailure, 0};
    }
    submitted_ = serial;
    scheduleReady();
    return {SubmissionStatus::Submitted, serial};
}

void SubmissionQueue::scheduleReady()
{
    if(aborted_||preparationFailed_||deferred_.empty())return;
    for(auto &entry:deferred_){
        auto record=entry.recording;
        if(!record)break;
        if(record->serialPreparation&&(&entry!=&deferred_.front()||reservedPreparations_||issuingControl_))break;
        if(!record->scheduled){
            const auto count=record->parts.empty()?std::size_t(1):record->parts.size();
            if(pending_.size()+reservedPreparations_+std::size_t(issuingControl_)+count>NativeWindow)break;
            record->scheduled=true;reservedPreparations_+=count;activePreparations_+=count;
            if(record->parts.empty())dispatch_async(preparation_,^{prepare(record);});
            else{
                record->remainingParts=count;
                for(const auto &part:record->parts){
                    part->serial=record->serial;
                    auto owned=part;
                    dispatch_async(preparation_,^{prepare(owned,record);});
                }
            }
        }
        if(record->serialPreparation)break;
    }
    if(!preparing_&&pending_.size()<NativeWindow&&deferred_.front().ready()){
        preparing_=true;
        dispatch_async(submission_,^{issueReady();});
    }
}

void SubmissionQueue::prepare(const std::shared_ptr<PreparedRecording> &work,const std::shared_ptr<PreparedRecording> &parent)
{
    std::unique_ptr<PreparationContext> context;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(aborted_||preparationFailed_){--activePreparations_;if(!aborted_)--reservedPreparations_;return;}
        if(!idleContexts_.empty()){
            context=std::move(idleContexts_.back());idleContexts_.pop_back();
        }
    }
    SubmissionResult result{SubmissionStatus::MetalFailure,0};
    @autoreleasepool {
        try{
            if(!context)context=std::make_unique<PreparationContext>(queue_.device);
            const auto &input=*work->inputs;
            const bool modern=(work->modernCandidate||work->segmentedCandidate)&&input.device->modernCompiler();
            result=prepareRecording(*work,*context,modern,work->ranges,input.buffers,work->inputs->addressIndex(),
                input.textures,input.samplers,input.roots,input.computePipelines,input.graphicsPipelines,
                input.views,input.queries,input.sparse,input.mappedTextures);
            if(modern&&work->modernFallback&&!work->groupFallback){
                work->modernFallback=false;
                result=prepareRecording(*work,*context,false,work->ranges,input.buffers,work->inputs->addressIndex(),
                    input.textures,input.samplers,input.roots,input.computePipelines,input.graphicsPipelines,
                    input.views,input.queries,input.sparse,input.mappedTextures);
            }
        }catch(const std::bad_alloc &){}
        work->ranges.clear();work->inputs.reset();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    --activePreparations_;
    if(aborted_||preparationFailed_){if(!aborted_)--reservedPreparations_;return;}
    if(context)try{idleContexts_.push_back(std::move(context));}catch(const std::bad_alloc &){}
    work->result=result;work->ready=true;
    if(parent&&!--parent->remainingParts){
        const bool successful=std::all_of(parent->parts.begin(),parent->parts.end(),[](const auto &part){
            return part->result.status==SubmissionStatus::Submitted&&!part->groupFallback;
        });
        if(successful){
            parent->ranges.clear();parent->inputs.reset();
            parent->result={SubmissionStatus::Submitted,parent->serial};parent->ready=true;
        }else{
            const auto count=parent->parts.size();
            for(const auto &part:parent->parts){
                [part->buffer release];part->buffer=nil;
                part->timestamps.reset();part->video.reset();part->lifetime.reset();
            }
            parent->parts.clear();parent->sequence.reset();parent->scheduled=false;
            reservedPreparations_-=count;
        }
    }
    scheduleReady();
}

void SubmissionQueue::issueReady()
{
    for(;;){
        DeferredWork work{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(aborted_||preparationFailed_||deferred_.empty()||pending_.size()>=NativeWindow||!deferred_.front().ready()){
                preparing_=false;return;
            }
            work=std::move(deferred_.front());deferred_.pop_front();
            issuingControl_=!work.recording;
        }
        SubmissionResult result{};
        @autoreleasepool {
            try{result=work.issue();}
            catch(const std::bad_alloc &){result={SubmissionStatus::MetalFailure,0};}
        }
        std::lock_guard<std::mutex> lock(mutex_);
        issuingControl_=false;
        if(aborted_){preparing_=false;return;}
        if(work.recording)reservedPreparations_-=work.recording->parts.empty()?1:work.recording->parts.size();
        if(result.status!=SubmissionStatus::Submitted||result.completion!=work.value||issued_!=work.value){
            std::fprintf(stderr,"Native deferred encoding failed: sequence=%llu status=%d issued=%llu\n",
                static_cast<unsigned long long>(work.value),static_cast<int>(result.status),static_cast<unsigned long long>(issued_));
            preparationFailed_=true;preparing_=false;
            if(completionRecord_)__atomic_store_n(&completionRecord_->failed,std::uint64_t{1},__ATOMIC_RELEASE);
            return;
        }
        scheduleReady();
    }
}

void SubmissionQueue::wakeOnCompletion(id<MTLCommandBuffer> submission) const
{
    if(const auto wake=completionWake_)
        [submission addCompletedHandler:^(id<MTLCommandBuffer>){(*wake)();}];
}

SubmissionResult SubmissionQueue::commit(id<MTLCommandBuffer> submission, std::shared_ptr<void> lifetime,
    std::shared_ptr<NativeMetal4Batch> timestamps,std::uint64_t phaseSerial,std::shared_ptr<NativeVideoBatch> video)
{
    CommitItem item{submission,std::move(lifetime),std::move(timestamps),std::move(video)};
    return commitItems(&item,1,phaseSerial,{});
}

SubmissionResult SubmissionQueue::commitPrepared(PreparedRecording &work)
{
    if(work.parts.empty())return commit(work.buffer,std::move(work.lifetime),std::move(work.timestamps),0,std::move(work.video));
    std::vector<CommitItem> items;
    items.reserve(work.parts.size());
    for(const auto &part:work.parts)items.push_back({part->buffer,std::move(part->lifetime),
        std::move(part->timestamps),std::move(part->video)});
    return commitItems(items.data(),items.size(),0,work.sequence);
}

SubmissionResult SubmissionQueue::commitItems(CommitItem *items,std::size_t count,std::uint64_t phaseSerial,
    std::shared_ptr<RecordingSequence> sequence)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if(aborted_||!count||issued_==UINT64_MAX||
        (sequence&&(!sequence->event||count<2||phaseSerial||count>NativeWindow||pending_.size()>NativeWindow-count))||
        (!sequence&&count!=1))return {SubmissionStatus::MetalFailure,0};
    const auto signal=issued_+1;
    if(phaseSerial&&(phaseSerial!=signal||deferred_.empty()||deferred_.front().value!=signal||
        !deferred_.front().recording||!deferred_.front().recording->serialPreparation||reservedPreparations_!=1||issuingControl_))
        return {SubmissionStatus::MetalFailure,0};
    std::size_t operationCount=0;
    for(std::size_t i=0;i<count;++i){
        const auto &item=items[i];
        if(!item.buffer||(sequence&&item.video))return {SubmissionStatus::MetalFailure,0};
        if(item.timestamps){
            const auto &batch=*item.timestamps;
            if(batch.directRecording&&(phaseSerial||item.video||batch.operations.size()!=1||
                batch.operations.front()->kind!=NativeMetal4Operation::Kind::Recording))return {SubmissionStatus::MetalFailure,0};
            if(batch.operations.size()>SIZE_MAX-operationCount)return {SubmissionStatus::MetalFailure,0};
            operationCount+=batch.operations.size();
        }
    }
    if(operationCount&&!metal4Queue_){
        metal4Queue_=[queue_.device newMTL4CommandQueue];
        if(!metal4Queue_)return {SubmissionStatus::MetalFailure,0};
        if(residency_)[metal4Queue_ addResidencySet:residency_];
    }
    const auto wake=completionWake_;
    struct FeedbackOptions {
        std::vector<MTL4CommitOptions *> values;
        ~FeedbackOptions(){for(auto option:values)[option release];}
    } options;
    const auto before=pending_.size();
    const auto discard=[&]{
        while(pending_.size()>before){
            [pending_.back().buffer release];pending_.pop_back();
        }
        return SubmissionResult{SubmissionStatus::MetalFailure,0};
    };
    try{
        options.values.reserve(operationCount);
        for(std::size_t i=0;i<count;++i){
            const auto timestamps=items[i].timestamps;
            if(!timestamps)continue;
            for(const auto &entry:timestamps->operations){
                const auto operation=entry;
                auto option=[MTL4CommitOptions new];
                if(!option)return discard();
                options.values.push_back(option);
                [option addFeedbackHandler:^(id<MTL4CommitFeedback> feedback){
                    NSError *error=feedback.error;
                    if(error){
                        const auto kind=operation->kind;
                        std::fprintf(stderr,"Native Metal4 %s operation failed: %s\n",kind==NativeMetal4Operation::Kind::Recording?"recording":kind==NativeMetal4Operation::Kind::Compute?"compute":"timestamp",error.localizedDescription.UTF8String ?: "no error description");
                        timestamps->failed.store(true,std::memory_order_release);
                    }
                    const auto retired=timestamps->retired.fetch_add(1,std::memory_order_acq_rel)+1;
                    if(wake&&(error||retired==timestamps->operations.size()))(*wake)();
                }];
            }
        }
        for(std::size_t i=0;i<count;++i){
            auto &item=items[i];
            const bool direct=item.timestamps&&item.timestamps->directRecording;
            const bool intermediate=phaseSerial||(sequence&&i+1<count);
            pending_.push_back({direct?nil:item.buffer,signal,std::move(item.lifetime),item.timestamps,intermediate,
                item.video,sequence,sequence?i+1:0});
            if(direct)item.timestamps->lifetime=pending_.back().lifetime;
            else [item.buffer retain];
        }
    }catch(const std::bad_alloc &){return discard();}
    std::size_t optionIndex=0;
    for(std::size_t i=0;i<count;++i){
        const auto &item=items[i];
        const auto submission=item.buffer;
        const auto &timestamps=item.timestamps;
        const auto video=item.video;
        const bool direct=timestamps&&timestamps->directRecording;
        const bool intermediate=phaseSerial||(sequence&&i+1<count);
        if(!direct){
            if(sequence)encodeSignal(submission,sequence->event,i+1);
            if(!intermediate){
                encodeSignal(submission,completion_,signal);
                encodeSignal(submission,execution_,signal);
            }
        }
        if(video){
            video->arm(wake);
            [submission addCompletedHandler:^(id<MTLCommandBuffer> completed){
                if(completed.status==MTLCommandBufferStatusError)video->cancel();
            }];
        }
        if(timestamps){
            for(std::size_t n=0;n<timestamps->operations.size();++n){
                const auto &operation=timestamps->operations[n];
                const auto ready=std::uint64_t(n)*2+1,done=ready+1;
                if(direct){
                    if(sequence&&i)encodeWait(metal4Queue_,sequence->event,i);
                    else if(issued_)encodeWait(metal4Queue_,execution_,issued_);
                }else encodeWait(metal4Queue_,timestamps->event,ready);
                const id<MTL4CommandBuffer> native=operation->command;
                [metal4Queue_ commit:&native count:1 options:options.values[optionIndex++]];
                if(!direct)[metal4Queue_ signalEvent:timestamps->event value:done];
            }
        }
        if(sequence&&wake)[sequence->event notifyListener:completionListener_ atValue:i+1
            block:^(id<MTLSharedEvent>,std::uint64_t){(*wake)();}];
        if(direct){
            if(sequence)[metal4Queue_ signalEvent:sequence->event value:i+1];
            if(!intermediate){
                if(wake)[completion_ notifyListener:completionListener_ atValue:signal block:^(id<MTLSharedEvent>,std::uint64_t){(*wake)();}];
                [metal4Queue_ signalEvent:completion_ value:signal];
                [metal4Queue_ signalEvent:execution_ value:signal];
            }
        }else{
            wakeOnCompletion(submission);
            [submission commit];
        }
    }
    if(!phaseSerial)issued_=signal;
    return {SubmissionStatus::Submitted,signal};
}

namespace {
struct RetainedWaits {
    explicit RetainedWaits(const std::vector<NativeWait> &source) : waits(source) {
        for (const auto &wait : waits) [wait.event retain];
    }
    ~RetainedWaits() { for (const auto &wait : waits) [wait.event release]; }
    bool ready() const {
        for (const auto &wait : waits)
            if ([(id<MTLSharedEvent>)wait.event signaledValue] < wait.value) return false;
        return true;
    }
    std::vector<NativeWait> waits;
};
bool validWaits(const std::vector<NativeWait> &waits)
{
    for (const auto &wait : waits)
        if (!wait.event || ![wait.event respondsToSelector:@selector(signaledValue)]) return false;
    return true;
}
struct MappingLifetime {
    std::vector<id<MTLAllocation>> resources;
    NativeMemoryLeases memory;
    ~MappingLifetime(){for(auto r:resources)[r release];}
};
}

struct SubmissionQueue::RetainedSurfaces {
    id<MTLTexture> source, destination;
    std::vector<NativeBlitRegion> regions;
    bool opaque;
    id<MTLFence> orderingFence=nil;
    NativeTransientStorage storage;
    RetainedSurfaces(id<MTLTexture> s, id<MTLTexture> d, const std::vector<NativeBlitRegion> &r,bool o)
        : source(s), destination(d), regions(r),opaque(o) { [source retain]; [destination retain]; }
    ~RetainedSurfaces() { [source release]; [destination release]; [orderingFence release]; }
};

SubmissionResult SubmissionQueue::submitWaits(const std::vector<NativeWait> &waits)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if(aborted_)return {SubmissionStatus::MetalFailure,0};
    if (!validWaits(waits)) return {SubmissionStatus::InvalidResource, 0};
    try {
        auto held = std::make_shared<RetainedWaits>(waits);
        return defer([held]{return held->ready();}, [this, held]{return submitWaitsNow(held->waits);});
    } catch (const std::bad_alloc &) { return {SubmissionStatus::MetalFailure, 0}; }
}

SubmissionResult SubmissionQueue::submitWaitsNow(const std::vector<NativeWait> &waits)
{
    auto submission = [queue_ commandBuffer];
    if (!submission)
        return {SubmissionStatus::MetalFailure, 0};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(issued_)encodeWait(submission,execution_,issued_);
    }
    for (const auto &wait : waits) {
        if (!wait.event)
            return {SubmissionStatus::InvalidResource, 0};
        encodeWait(submission, wait.event, wait.value);
    }
    return commit(submission);
}

void SubmissionQueue::attachResidencySet(id<MTLResidencySet> residency)
{
    if(!residency||residency_==residency)return;
    [residency_ release];residency_=[residency retain];[queue_ addResidencySet:residency];
    if(metal4Queue_)[metal4Queue_ addResidencySet:residency];
}

SubmissionResult SubmissionQueue::submitSparseMappings(const std::function<void(id<MTL4CommandQueue>)> &encode,
    const std::vector<id<MTLAllocation>> &resources,const std::shared_ptr<MetalDevice> &device,
    const std::vector<SparseResidencyOperation> &occupancy,NativeMemoryLeases memory)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if(aborted_)return {SubmissionStatus::MetalFailure,0};
    if (!encode) return {SubmissionStatus::InvalidRecording,0};
    try {
        auto held=std::make_shared<MappingLifetime>(); held->memory=std::move(memory);
        held->resources.reserve(resources.size());
        for (auto r : resources) {
            if (!r) return {SubmissionStatus::InvalidResource,0};
            held->resources.push_back([r retain]);
        }
        for(const auto &operation:occupancy){
            if(!operation.destination||!operation.bytes)return {SubmissionStatus::InvalidResource,0};
            for(id<MTLBuffer> buffer:{operation.destination,operation.source})if(buffer&&
                std::find(held->resources.begin(),held->resources.end(),buffer)==held->resources.end())
                held->resources.push_back([buffer retain]);
        }
        return defer([]{return true;}, [this,encode,held,device,occupancy]{
            return submitSparseMappingsNow(encode,held,device,occupancy);
        });
    } catch (const std::bad_alloc &) { return {SubmissionStatus::MetalFailure,0}; }
}

SubmissionResult SubmissionQueue::submitSparseMappingsNow(const std::function<void(id<MTL4CommandQueue>)> &encode,
    std::shared_ptr<void> lifetime,const std::shared_ptr<MetalDevice> &device,
    const std::vector<SparseResidencyOperation> &occupancy)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if(aborted_||!encode||issued_==UINT64_MAX)return {SubmissionStatus::MetalFailure,0};
    if(!metal4Queue_){
        metal4Queue_=[queue_.device newMTL4CommandQueue];
        if(metal4Queue_&&residency_)[metal4Queue_ addResidencySet:residency_];
    }
    auto completion=[queue_ commandBuffer];
    if(!metal4Queue_||!completion)return {SubmissionStatus::MetalFailure,0};
    std::shared_ptr<NativeMetal4Batch> metadata;
    if(!occupancy.empty()){
        if(!device)return {SubmissionStatus::InvalidResource,0};
        using Interval=std::pair<NSUInteger,NSUInteger>;
        std::vector<Interval> reads,writes;
        NSUInteger total=0;
        for(const auto &entry:occupancy){
            if(entry.destinationOffset>entry.destination.length||entry.bytes>entry.destination.length-entry.destinationOffset||
                (entry.source&&(entry.sourceOffset>entry.source.length||entry.bytes>entry.source.length-entry.sourceOffset)))
                return {SubmissionStatus::InvalidResource,0};
            if(entry.source==entry.destination){
                reads.emplace_back(entry.sourceOffset,entry.sourceOffset+entry.bytes);
                writes.emplace_back(entry.destinationOffset,entry.destinationOffset+entry.bytes);
            }
            if(entry.bytes>NSUIntegerMax-total)return {SubmissionStatus::InvalidResource,0};
            total+=entry.bytes;
        }
        std::sort(reads.begin(),reads.end());std::sort(writes.begin(),writes.end());
        bool overlap=false;
        for(std::size_t i=0,j=0;i<reads.size()&&j<writes.size();){
            if(reads[i].second<=writes[j].first)++i;
            else if(writes[j].second<=reads[i].first)++j;
            else{overlap=true;break;}
        }
        auto operation=std::make_shared<NativeMetal4Operation>();operation->kind=NativeMetal4Operation::Kind::Compute;
        if(!operation->acquire(device))return {SubmissionStatus::MetalFailure,0};
        for(const auto &entry:occupancy){
            [operation->residency addAllocation:entry.destination];
            if(entry.source)[operation->residency addAllocation:entry.source];
        }
        id<MTLBuffer> scratch=nil;
        if(overlap){
            scratch=[queue_.device newBufferWithLength:total options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
            if(!scratch)return {SubmissionStatus::MetalFailure,0};
            try{operation->retainedBuffers.push_back(scratch);}catch(...){[scratch release];throw;}
            [operation->residency addAllocation:scratch];
        }
        [operation->residency commit];
        [operation->command beginCommandBufferWithAllocator:operation->allocator];operation->begun=true;
        [operation->command useResidencySet:operation->residency];
        auto encoder=[operation->command computeCommandEncoder];
        if(!encoder)return {SubmissionStatus::MetalFailure,0};
        encoder.label=@"D3D12 sparse residency update";
        [encoder barrierAfterQueueStages:MTLStageResourceState beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        auto barrier=[&]{[encoder barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit
            visibilityOptions:MTL4VisibilityOptionDevice];};
        if(scratch){
            NSUInteger offset=0;
            for(const auto &entry:occupancy){
                [encoder copyFromBuffer:entry.source sourceOffset:entry.sourceOffset
                    toBuffer:scratch destinationOffset:offset size:entry.bytes];
                offset+=entry.bytes;
            }
            barrier();
        }
        NSUInteger offset=0;
        for(const auto &entry:occupancy){
            if(entry.source)[encoder copyFromBuffer:scratch?scratch:entry.source sourceOffset:scratch?offset:entry.sourceOffset
                toBuffer:entry.destination destinationOffset:entry.destinationOffset size:entry.bytes];
            else [encoder fillBuffer:entry.destination range:NSMakeRange(entry.destinationOffset,entry.bytes) value:entry.value];
            offset+=entry.bytes;barrier();
        }
        [encoder endEncoding];
        [operation->command endCommandBuffer];operation->ended=true;
        metadata=std::make_shared<NativeMetal4Batch>();metadata->operations.push_back(std::move(operation));
    }
    const auto signal=issued_+1;
    encodeWait(completion,completion_,signal);
    // Establish ownership before any sparse mapping is published to Metal.
    try{pending_.push_back({completion,signal,std::move(lifetime),metadata});}catch(...){return {SubmissionStatus::MetalFailure,0};}
    [completion retain];
    if(issued_)encodeWait(metal4Queue_,execution_,issued_);
    encode(metal4Queue_);
    if(metadata){
        const auto wake=completionWake_;
        auto options=[MTL4CommitOptions new];
        [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback){
            if(feedback.error){
                std::fprintf(stderr,"Native sparse residency operation failed: %s\n",
                    feedback.error.localizedDescription.UTF8String ?: "no error description");
                metadata->cancel();
            }
            const auto retired=metadata->retired.fetch_add(1,std::memory_order_acq_rel)+1;
            if(wake&&(feedback.error||retired==metadata->operations.size()))(*wake)();
        }];
        const id<MTL4CommandBuffer> native=metadata->operations.front()->command;
        [metal4Queue_ commit:&native count:1 options:options];[options release];
    }
    [metal4Queue_ signalEvent:completion_ value:signal];
    [metal4Queue_ signalEvent:execution_ value:signal];
    wakeOnCompletion(completion);
    [completion commit];issued_=signal;return {SubmissionStatus::Submitted,signal};
}

SubmissionResult SubmissionQueue::submitSurfaceBlit(id<MTLTexture> source, id<MTLTexture> destination,
    const std::vector<NativeBlitRegion> &regions, const std::vector<NativeWait> &waits,bool opaque)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if(aborted_)return {SubmissionStatus::MetalFailure,0};
    if (!source || !destination || (source.pixelFormat != destination.pixelFormat&&
        !ResolvePipelines::supportsColorBlit(source,destination)))
        return {SubmissionStatus::UnsupportedCommand, 0};
    if (!validWaits(waits)) return {SubmissionStatus::InvalidResource, 0};
    try {
        auto held = std::make_shared<RetainedWaits>(waits);
        auto surfaces = std::make_shared<RetainedSurfaces>(source, destination, regions,opaque);
        return defer([held]{return held->ready();}, [this, held, surfaces]{
            return submitSurfaceBlitNow(surfaces, held->waits);
        });
    } catch (const std::bad_alloc &) { return {SubmissionStatus::MetalFailure, 0}; }
}

SubmissionResult SubmissionQueue::submitSurfaceBlitNow(const std::shared_ptr<RetainedSurfaces> &surfaces,
    const std::vector<NativeWait> &waits)
{
    const auto source=surfaces->source,destination=surfaces->destination;
    const auto &regions=surfaces->regions;
    auto submission = [queue_ commandBuffer];
    if (!submission) return {SubmissionStatus::MetalFailure, 0};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(issued_)encodeWait(submission,execution_,issued_);
    }
    for (const auto &wait : waits) encodeWait(submission, wait.event, wait.value);
    if (!regions.empty()) {
        if(source.pixelFormat!=destination.pixelFormat){
            if(!surfaceBlitPipelines_)surfaceBlitPipelines_=std::make_unique<ResolvePipelines>(queue_.device);
            surfaces->orderingFence=[queue_.device newFence];
            if(!surfaces->orderingFence)return {SubmissionStatus::MetalFailure,0};
            const auto box=[](MTLOrigin origin,MTLSize size,D3D12_BOX &out){
                if(origin.z||size.depth!=1||origin.x>UINT32_MAX||origin.y>UINT32_MAX||
                    size.width>UINT32_MAX-origin.x||size.height>UINT32_MAX-origin.y)return false;
                out={static_cast<UINT>(origin.x),static_cast<UINT>(origin.y),0,
                    static_cast<UINT>(origin.x+size.width),static_cast<UINT>(origin.y+size.height),1};
                return true;
            };
            bool wait=false;
            for(const auto &r:regions){
                D3D12_BOX src{},dst{};
                if(!box(r.source,r.size,src)||!box(r.destination,r.size,dst)||
                    !surfaceBlitPipelines_->blitColor(submission,source,0,0,destination,0,0,src,dst,
                        surfaces->opaque,surfaces->orderingFence,wait,nil,surfaces->storage))
                    return {SubmissionStatus::UnsupportedCommand,0};
                wait=true;
            }
            return commit(submission,surfaces);
        }
        auto encoder = [submission blitCommandEncoder];
        if (!encoder) return {SubmissionStatus::MetalFailure, 0};
        for (const auto &r : regions)
            [encoder copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:r.source
                sourceSize:r.size toTexture:destination destinationSlice:0 destinationLevel:0 destinationOrigin:r.destination];
        [encoder endEncoding];
    }
    return commit(submission);
}

namespace {

struct RootState {
    std::shared_ptr<NativeRootSignature> signature;
    std::vector<std::byte> values;
    struct TableBinding { const BufferResource *heap=nullptr; std::uint64_t address=0; };
    std::vector<TableBinding> tableBindings;

    bool matchesPipelineLayout(const NativeRootSignature &pipelineRoot) const
    {
        if(!signature||values.size()!=pipelineRoot.argumentBytes)return false;
        if(signature.get()==&pipelineRoot)return true;
        if(signature->arguments.size()!=pipelineRoot.arguments.size()||
            signature->staticSamplerOffset!=pipelineRoot.staticSamplerOffset||
            signature->samplerStates.size()!=pipelineRoot.samplerStates.size())return false;
        for(std::size_t i=0;i<signature->arguments.size();++i){
            const auto &bound=signature->arguments[i],&expected=pipelineRoot.arguments[i];
            if(bound.type!=expected.type||bound.offset!=expected.offset||bound.bytes!=expected.bytes)
                return false;
        }
        return true;
    }

    void clearArguments()
    {
        tableBindings.clear();
        if (!signature) {
            values.clear();
            return;
        }
        values.assign(signature->argumentBytes, std::byte{});
        if (signature->staticSamplerOffset != UINT32_MAX) {
            const auto address = signature->staticSamplers.gpuAddress;
            std::memcpy(values.data() + signature->staticSamplerOffset, &address, sizeof(address));
        }
    }
    static const BufferResource *metadataHeap(const NativeRootSignature &root,const RootMetadataArgument &mapping,
        const BufferResource *const (&heaps)[2])
    {
        const bool direct=mapping.source>=root.publicArgumentCount;
        const auto type=direct?mapping.source==directSamplerMetadataArgument?1u:0u:
            root.ranges[root.arguments[mapping.source].firstRange].type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER?1u:0u;
        return heaps[type];
    }
    static std::uint64_t tableOffset(const BufferResource &heap,std::uint64_t address)
    {
        const auto base=heap.native.gpuAddress+heap.baseOffset;
        return address&&address>=base&&(address-base)%24==0&&(address-base)/24<heap.descriptorCount?
            address-base:UINT64_MAX;
    }
    std::uint64_t metadataOffset(const NativeRootSignature &root,const RootMetadataArgument &mapping,const BufferResource &heap) const
    {
        if(!heap.descriptorMetadataStride)return UINT64_MAX;
        const auto base=heap.native.gpuAddress+heap.baseOffset;
        std::uint64_t table=base;
        if(mapping.source<root.publicArgumentCount)
            std::memcpy(&table,values.data()+root.arguments[mapping.source].offset,sizeof(table));
        return tableOffset(heap,table);
    }
    static std::uint64_t metadataAddressBase(const NativeRootSignature &root,const RootMetadataArgument &mapping,
        const BufferResource &heap)
    {
        const auto base=heap.native.gpuAddress+heap.baseOffset;
        const auto count=std::uint64_t(heap.descriptorCount);
        const bool border=heap.descriptorType==1&&samplerBorderMetadataStride(heap.descriptorMetadataStride);
        const auto &range=root.ranges[root.arguments[mapping.target].firstRange];
        const bool companion=range.type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        const auto packedBase=packedBorderCompanionRegisterBase+(root.isLocal()?localDescriptorMetadataRegisterBase:0u);
        const bool packed=companion&&range.shaderRegister/range.count>=packedBase;
        if(mapping.unclampedView){
            if(heap.descriptorUnclampedViews)
                return base+unclampedViewOffset(count,heap.descriptorMetadataStride,!heap.descriptorDeferredMetadata);
        }else if(range.registerSpace==sparseCompanionSpace){
            if(heap.descriptorSparseTable)return heap.descriptorSparseTable->address();
        }else if(!heap.descriptorDeferredMetadata&&(!companion||border)&&(!packed||heap.descriptorPackedBorder))
            return base+count*(24+heap.descriptorMetadataStride)+(border?samplerMetadataHeaderSize(heap.descriptorPointReduction):0)+
                (companion?count*24:0)+(packed?count*24:0);
        return 0;
    }
    void updateDescriptorMetadata(const BufferResource *const (&heaps)[2],std::uint32_t index=UINT32_MAX)
    {
        if(!signature)return;
        for(const auto &mapping:signature->metadataArguments){
            if(index!=UINT32_MAX&&mapping.source!=index)continue;
            const bool direct=mapping.source>=signature->publicArgumentCount;
            const auto &target=signature->arguments[mapping.target];
            if(!direct&&signature->arguments[mapping.source].type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)continue;
            const auto *heap=metadataHeap(*signature,mapping,heaps);
            std::uint64_t address=0;
            if(heap){
                const auto offset=metadataOffset(*signature,mapping,*heap);
                if(offset!=UINT64_MAX){
                    const auto base=metadataAddressBase(*signature,mapping,*heap);
                    if(base)address=base+offset;
                }
            }
            std::memcpy(values.data()+target.offset,&address,sizeof(address));
        }
    }
    void setSignature(std::shared_ptr<NativeRootSignature> next,const BufferResource *const (&heaps)[2])
    {
        if(signature==next)return;
        tableBindings.clear();
        if(signature&&signature->publicArgumentCount<signature->arguments.size()){
            values.resize(signature->publicArgumentBytes);
            if(signature->publicStaticSamplerOffset!=UINT32_MAX){
                const auto address=signature->staticSamplers.gpuAddress;
                std::memcpy(values.data()+signature->publicStaticSamplerOffset,&address,sizeof(address));
            }
        }
        if(next){
            const auto address=next->publicStaticSamplerOffset!=UINT32_MAX?next->staticSamplers.gpuAddress:0ull;
            std::vector<std::byte> replacement;
            if(next->publicArgumentCount<next->arguments.size())replacement.reserve(next->argumentBytes);
            replacement.resize(next->publicArgumentBytes);
            const auto retained=std::min(replacement.size(),values.size());
            if(retained)std::memcpy(replacement.data(),values.data(),retained);
            if(next->publicStaticSamplerOffset!=UINT32_MAX)
                std::memcpy(replacement.data()+next->publicStaticSamplerOffset,&address,sizeof(address));
            if(next->publicArgumentCount<next->arguments.size()){
                replacement.resize(next->argumentBytes);
                const auto hiddenOffset=next->arguments[next->publicArgumentCount].offset;
                std::fill(replacement.begin()+hiddenOffset,replacement.end(),std::byte{});
                if(next->staticSamplerOffset!=UINT32_MAX)
                    std::memcpy(replacement.data()+next->staticSamplerOffset,&address,sizeof(address));
            }
            values.swap(replacement);
        }
        signature=std::move(next);
        if(signature){
            for(std::size_t i=0;i<signature->publicArgumentCount;++i){
                const auto &arg=signature->arguments[i];
                if(arg.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE||!arg.rangeCount)continue;
                const auto *heap=heaps[signature->ranges[arg.firstRange].type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER?1:0];
                std::uint64_t address=0;
                std::memcpy(&address,values.data()+arg.offset,sizeof(address));
                if(address&&(!heap||tableOffset(*heap,address)==UINT64_MAX))
                    std::memset(values.data()+arg.offset,0,sizeof(address));
            }
        }
        updateDescriptorMetadata(heaps);
    }
    void invalidateTables(const BufferResource *const (&next)[2])
    {
        if (signature)
            for (const auto &arg : signature->arguments)
                if (arg.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                    std::memset(values.data() + arg.offset, 0, arg.bytes);
        for(auto &binding:tableBindings)
            if(binding.heap&&(binding.heap->descriptorType>1||(!next[0]&&!next[1])||
                (next[binding.heap->descriptorType]&&next[binding.heap->descriptorType]!=binding.heap)))
                binding={};
    }
    bool rayTablesNeedRestore() const
    {
        if(!signature)return false;
        for(std::size_t i=0;i<tableBindings.size();++i){
            const auto &binding=tableBindings[i];
            if(!binding.heap)continue;
            const auto &arg=signature->arguments[i];
            std::uint64_t address=0;std::memcpy(&address,values.data()+arg.offset,sizeof(address));
            if(address!=binding.address)return true;
        }
        return false;
    }
    bool restoreRayTables(const BufferResource *(&selected)[2])
    {
        if(!signature||tableBindings.size()>signature->publicArgumentCount)return false;
        for(std::size_t i=0;i<tableBindings.size();++i){
            const auto &binding=tableBindings[i];
            const auto *heap=binding.heap;
            if(!heap)continue;
            const auto &arg=signature->arguments[i];
            if(arg.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE||!arg.rangeCount||
                arg.offset>values.size()||sizeof(binding.address)>values.size()-arg.offset)return false;
            const auto type=signature->ranges[arg.firstRange].type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER?1u:0u;
            if(heap->descriptorType!=type||(selected[type]&&selected[type]!=heap))return false;
            if(tableOffset(*heap,binding.address)==UINT64_MAX)return false;
            selected[type]=heap;
            std::memcpy(values.data()+arg.offset,&binding.address,sizeof(binding.address));
        }
        updateDescriptorMetadata(selected);
        return true;
    }
    struct CompanionArgument {std::uint32_t type;const void *data;std::size_t bytes;};
    bool companionArguments(const NativeRootSignature &queryRoot,const CompanionArgument *tools,
        std::size_t toolCount,std::vector<std::byte> &arguments) const
    {
        const auto count=signature?signature->arguments.size():0;
        if(!tools||!toolCount||queryRoot.arguments.size()!=count+toolCount)return false;
        arguments.assign(queryRoot.argumentBytes,std::byte{});
        for(std::size_t i=0;i<count;++i){
            const auto &source=signature->arguments[i],&target=queryRoot.arguments[i];
            if(source.type!=target.type||source.bytes!=target.bytes||
                source.offset>values.size()||source.bytes>values.size()-source.offset||
                target.offset>arguments.size()||target.bytes>arguments.size()-target.offset)return false;
            std::memcpy(arguments.data()+target.offset,values.data()+source.offset,source.bytes);
        }
        for(std::size_t i=0;i<toolCount;++i){
            const auto &tool=queryRoot.arguments[count+i];
            const auto &source=tools[i];
            if(!source.data||tool.type!=source.type||tool.bytes!=source.bytes||tool.offset>arguments.size()||
                tool.bytes>arguments.size()-tool.offset)return false;
            std::memcpy(arguments.data()+tool.offset,source.data,source.bytes);
        }
        if(queryRoot.staticSamplerOffset!=UINT32_MAX){
            const auto samplers=queryRoot.staticSamplers.gpuAddress;
            std::memcpy(arguments.data()+queryRoot.staticSamplerOffset,&samplers,8);
        }
        return true;
    }
    bool queryArguments(const NativeRootSignature &queryRoot,id<MTLBuffer> statistics,std::vector<std::byte> &arguments) const
    {
        if(!statistics)return false;
        const auto address=statistics.gpuAddress;
        const CompanionArgument tool{D3D12_ROOT_PARAMETER_TYPE_UAV,&address,sizeof(address)};
        return companionArguments(queryRoot,&tool,1,arguments);
    }
    bool constant(const TripleCommand &command)
    {
        if (!signature || command.first >= signature->publicArgumentCount)
            return false;
        const auto &arg = signature->arguments[command.first];
        if (arg.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || command.third >= arg.bytes / 4)
            return false;
        std::memcpy(values.data() + arg.offset + 4 * command.third, &command.second, sizeof(command.second));
        return true;
    }
    bool address(const RootAddressCommand &command,const BufferResource *tableHeap=nullptr)
    {
        if (!signature || command.index >= signature->publicArgumentCount)
            return false;
        const auto &arg = signature->arguments[command.index];
        if (arg.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || arg.bytes != sizeof(command.address))
            return false;
        std::memcpy(values.data() + arg.offset, &command.address, sizeof(command.address));
        if(arg.type==D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE){
            if(tableHeap){
                if(tableBindings.size()!=signature->publicArgumentCount)tableBindings.resize(signature->publicArgumentCount);
                tableBindings[command.index]={tableHeap,command.address};
            }else if(command.index<tableBindings.size())tableBindings[command.index]={};
        }
        return true;
    }
};

struct RenderState {
    const NativeView *colors[8]{};
    const NativeView *depth = nullptr;
    std::uint32_t depthAccess=RenderDepth|RenderStencil;
    std::uint32_t colorCount = 0;
    std::vector<D3D12_VIEWPORT> viewports;
    std::vector<tagRECT> scissors;
    D3D12_VERTEX_BUFFER_VIEW vertices[VertexInputSlots]{};
    D3D12_INDEX_BUFFER_VIEW index{0,0,DXGI_FORMAT_R32_UINT};
    std::uint32_t indexVersion=0;
    StreamOutputView streamOutput[4]{};
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    float blend[4]{1, 1, 1, 1};
    float minimumDepth=0.0f,maximumDepth=1.0f;
    std::uint32_t sampleCount=0;
    std::int8_t samplePositions[32]{};
    std::uint32_t frontStencil=0,backStencil=0;
    float depthBias=0,biasClamp=0,slopeBias=0;
    std::uint32_t stripCut=0;
    std::uint32_t viewMask=0;
};

MTLPrimitiveType nativePrimitiveType(D3D_PRIMITIVE_TOPOLOGY topology)
{
    const auto value=static_cast<unsigned>(topology);
    static constexpr std::uint8_t ordinary[]={0,1,2,3,4,0,0,0,0,5,7,6};
    constexpr std::uint64_t valid=0xffffffff00000e1f;
    if(value-1<64&&((valid>>(value-1))&1u))
        return value>32?MTLPrimitiveTypeTriangle:static_cast<MTLPrimitiveType>(ordinary[value-1]);
    static std::once_flag once;
    std::call_once(once,[]{asb_gpu_error("Unsupported primitive topology");});
    return MTLPrimitiveTypeTriangle;
}

void encodePrimitiveTopology(std::uint8_t &state,D3D_PRIMITIVE_TOPOLOGY topology)
{
    state=static_cast<std::uint8_t>(nativePrimitiveType(topology));
}

D3D_PRIMITIVE_TOPOLOGY geometryInputTopology(const NativeGraphicsPipeline &pipeline,D3D_PRIMITIVE_TOPOLOGY topology) noexcept
{
    if(!pipeline.geometryPatchWidth||static_cast<std::uint32_t>(topology)!=
        D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST+pipeline.geometryPatchWidth-1)return topology;
    constexpr D3D_PRIMITIVE_TOPOLOGY inputs[]={
        D3D_PRIMITIVE_TOPOLOGY_UNDEFINED,D3D_PRIMITIVE_TOPOLOGY_POINTLIST,D3D_PRIMITIVE_TOPOLOGY_LINELIST,
        D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ,D3D_PRIMITIVE_TOPOLOGY_UNDEFINED,
        D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ};
    return inputs[pipeline.geometryPatchWidth];
}

std::uint32_t listPrimitiveWidth(const NativeGraphicsPipeline &pipeline,D3D_PRIMITIVE_TOPOLOGY topology) noexcept
{
    if(!(pipeline.description.pipelineFlags&NativeListPrimitiveRestart))return 0;
    switch(geometryInputTopology(pipeline,topology)){
        case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:return 1;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST:return 2;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:return 3;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:return 4;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:return 6;
        default:return 0;
    }
}

bool primitiveAssemblyRequired(const NativeGraphicsPipeline &pipeline,D3D_PRIMITIVE_TOPOLOGY topology,
    bool indexed,bool dynamicIndex,std::uint32_t logicalCut,std::uint32_t nativeCut) noexcept
{
    if(topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLEFAN||
        (topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ&&pipeline.trianglePassthrough)||
        (topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ&&pipeline.mode==GraphicsMode::Geometry))return true;
    if(indexed&&logicalCut&&(listPrimitiveWidth(pipeline,topology)||
        (topology==D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ&&pipeline.mode==GraphicsMode::Geometry)))return true;
    if(!indexed||(topology!=D3D_PRIMITIVE_TOPOLOGY_LINESTRIP&&topology!=D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP))return false;
    return (pipeline.mode==GraphicsMode::Vertex&&(dynamicIndex||logicalCut!=nativeCut))||
        (pipeline.mode==GraphicsMode::Geometry&&logicalCut)||
        (pipeline.vertexPassthrough&&pipeline.description.streamOutput.count&&logicalCut);
}

struct RasterCache {
    MTLViewport viewports[16]{};
    MTLScissorRect scissors[16]{};
    std::uint32_t viewportCount=0,scissorCount=0;
    std::uint32_t width=0,height=0;
    std::uint8_t dirty=0;
};

std::int32_t truncateAttachmentlessEdge(double value)
{
    #pragma clang fp exceptions(strict)
    if(std::isnan(value)){
        std::feraiseexcept(FE_INVALID);
        return 0;
    }
    if(value>=0x1p31){
        std::feraiseexcept(FE_INVALID);
        return std::numeric_limits<std::int32_t>::max();
    }
    if(value<=-0x1p31-1){
        std::feraiseexcept(FE_INVALID);
        return std::numeric_limits<std::int32_t>::min();
    }
    return static_cast<std::int32_t>(value);
}

std::uint32_t attachmentlessExtent(double edge)
{
    #pragma clang fp exceptions(strict)
    const auto low=truncateAttachmentlessEdge(edge);
    const auto high=truncateAttachmentlessEdge(edge-0x1p31);
    const auto combined=static_cast<std::uint32_t>(low|(low<0?high:0));
    return edge>0?std::min(combined,0x4000u):1u;
}

void invalidateAttachmentlessPass(RasterCache &cache)
{
    double x=0,y=0;
    const auto count=std::min(cache.viewportCount,cache.scissorCount);
    for(std::uint32_t i=0;i<count;++i){
        const auto &v=cache.viewports[i];
        const auto &s=cache.scissors[i];
        if(v.width<=0||v.height<=0||!s.width||!s.height)continue;
        const auto vx=v.originX+v.width,vy=v.originY+v.height;
        const auto sx=double(s.x+s.width),sy=double(s.y+s.height);
        const auto right=vx>sx?sx:vx,bottom=vy>sy?sy:vy;
        if(right>x)x=right;
        if(bottom>y)y=bottom;
    }
    const auto width=attachmentlessExtent(x),height=attachmentlessExtent(y);
    if(width==cache.width&&height==cache.height)return;
    cache.width=width;
    cache.height=height;
    cache.dirty|=1;
}

void setNativeViewports(RasterCache &cache,std::uint32_t count,const MTLViewport *viewports)
{
    static constexpr MTLViewport empty{0,0,0,0,0,1};
    if(!count){count=1;viewports=&empty;}
    if(count==cache.viewportCount&&std::equal(viewports,viewports+count,cache.viewports,
        [](const auto &a,const auto &b){
            return a.originX==b.originX&&a.originY==b.originY&&a.width==b.width&&a.height==b.height&&
                a.znear==b.znear&&a.zfar==b.zfar;
        }))return;
    cache.viewportCount=count;
    std::copy_n(viewports,count,cache.viewports);
    cache.dirty|=4;
    invalidateAttachmentlessPass(cache);
}

void setNativeScissorRects(RasterCache &cache,std::uint32_t count,const MTLScissorRect *rects)
{
    static constexpr MTLScissorRect empty{};
    if(!count){count=1;rects=&empty;}
    if(count==cache.scissorCount&&std::equal(rects,rects+count,cache.scissors,
        [](const auto &a,const auto &b){
            return a.x==b.x&&a.y==b.y&&a.width==b.width&&a.height==b.height;
        }))return;
    cache.scissorCount=count;
    std::copy_n(rects,count,cache.scissors);
    cache.dirty|=4;
    invalidateAttachmentlessPass(cache);
}

void setDdiViewports(RasterCache &cache,const std::vector<D3D12_VIEWPORT> &viewports)
{
    #pragma clang fp exceptions(strict)
    MTLViewport native[16];
    for(std::size_t i=0;i<viewports.size();++i){
        const auto &v=viewports[i];
        native[i].width=v.Width;native[i].height=v.Height;
        native[i].originX=v.TopLeftX;native[i].originY=v.TopLeftY;
        native[i].znear=v.MinDepth;native[i].zfar=v.MaxDepth;
    }
    setNativeViewports(cache,static_cast<std::uint32_t>(viewports.size()),viewports.empty()?nullptr:native);
}

void setDdiScissorRects(RasterCache &cache,const std::vector<tagRECT> &scissors)
{
    MTLScissorRect native[16];
    for(std::size_t i=0;i<scissors.size();++i)
        native[i]=clipScissorRect(scissors[i],0x4000,0x4000);
    setNativeScissorRects(cache,static_cast<std::uint32_t>(scissors.size()),scissors.empty()?nullptr:native);
}

void projectRasterState(const RenderState &render,RasterCache &cache)
{
    setDdiViewports(cache,render.viewports);
    std::uint32_t invertedMask=0;
    for(std::uint32_t i=0;i<render.viewports.size();++i){
        auto &v=cache.viewports[i];
        if(!(v.height<0))continue;
        invertedMask|=1u<<i;v.originY+=v.height;v.height=-v.height;
    }
    setDdiScissorRects(cache,render.scissors);
    while(invertedMask){
        const auto i=__builtin_ctz(invertedMask);invertedMask&=invertedMask-1;
        cache.viewports[i].originY=render.viewports[i].TopLeftY;
        cache.viewports[i].height=render.viewports[i].Height;
    }
}

bool guardBandFits(const RenderState &render)
{
    if(render.viewports.empty())return false;
    for(const auto &v:render.viewports){
        if(!std::isfinite(v.TopLeftX)||!std::isfinite(v.TopLeftY)||!std::isfinite(v.Width)||!std::isfinite(v.Height))return false;
        const double x=double(v.TopLeftX)-1.5*double(v.Width), y=double(v.TopLeftY)-1.5*double(v.Height);
        const double w=4.0*double(v.Width),h=4.0*double(v.Height);
        if(std::min(x,x+w)<D3D12_VIEWPORT_BOUNDS_MIN||std::max(x,x+w)>D3D12_VIEWPORT_BOUNDS_MAX||
            std::min(y,y+h)<D3D12_VIEWPORT_BOUNDS_MIN||std::max(y,y+h)>D3D12_VIEWPORT_BOUNDS_MAX||
            std::abs(w)>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||std::abs(h)>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)return false;
    }
    return true;
}

enum class RasterViewportMode { Native, GuardBand, Conservative, ConservativeDrawable };

std::uint64_t conservativeDrawableExtent(std::uint32_t dimension)
{
    std::uint64_t extent=1;
    while(extent<dimension)extent<<=1;
    return extent;
}

MTLViewport rasterViewport(MTLViewport v,RasterViewportMode mode,std::uint32_t width=0,std::uint32_t height=0)
{
    if(mode==RasterViewportMode::Native)return v;
    if(mode==RasterViewportMode::ConservativeDrawable){
        v.originX=v.originY=0;
        v.width=2.0*conservativeDrawableExtent(width);v.height=2.0*conservativeDrawableExtent(height);
        return v;
    }
    const auto expand=[&](double &origin,double &extent){
        double expanded=extent*4.0;
        if(mode==RasterViewportMode::Conservative){
            const double magnitude=std::abs(extent),center=origin+extent*0.5;
            if(!std::isfinite(center)||!std::isfinite(magnitude)||!magnitude)return;
            const double maximum=std::min({double(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION),
                2.0*(center-D3D12_VIEWPORT_BOUNDS_MIN),2.0*(D3D12_VIEWPORT_BOUNDS_MAX-center)});
            expanded=std::copysign(std::max(magnitude,std::min(4.0*magnitude+12.0,maximum)),extent);
        }
        origin-=(expanded-extent)*0.5;
        extent=expanded;
    };
    expand(v.originX,v.width);expand(v.originY,v.height);
    return v;
}

void replayRasterState(id<MTLRenderCommandEncoder> encoder,const RasterCache &cache,
    std::uint32_t width,std::uint32_t height,RasterViewportMode mode)
{
    const auto count=std::min(cache.viewportCount,cache.scissorCount);
    MTLViewport expanded[16];
    const MTLViewport *viewports=cache.viewports;
    if(mode!=RasterViewportMode::Native){
        for(std::uint32_t i=0;i<count;++i)
            expanded[i]=rasterViewport(cache.viewports[i],mode,width,height);
        viewports=expanded;
    }
    auto truncateEdge=[](double value)->std::int64_t {
        if(!(value>=-0x1p63&&value<0x1p63))return std::numeric_limits<std::int64_t>::min();
        return static_cast<std::int64_t>(value);
    };
    auto clipAxis=[&](double origin,double extent,NSUInteger start,NSUInteger size,std::uint32_t dimension,
        NSUInteger &clippedStart,NSUInteger &clippedSize){
        const auto end=origin+extent;
        const auto lower=std::max(truncateEdge(extent<0?end:origin),static_cast<std::int64_t>(start));
        const auto upper=std::min(truncateEdge(extent<0?origin:end),static_cast<std::int64_t>(start+size));
        const auto first=std::clamp<std::int64_t>(lower,0,dimension);
        const auto last=std::min<std::int64_t>(upper,dimension);
        clippedStart=static_cast<NSUInteger>(first);
        clippedSize=last>first?static_cast<NSUInteger>(last-first):0;
    };
    std::array<MTLScissorRect,16> scissors{};
    for(std::uint32_t i=0;i<count;++i){
        const auto &v=cache.viewports[i];const auto &r=cache.scissors[i];auto &s=scissors[i];
        clipAxis(v.originX,v.width,r.x,r.width,width,s.x,s.width);
        clipAxis(v.originY,v.height,r.y,r.height,height,s.y,s.height);
    }
    const SEL viewportSelector=@selector(setViewports:count:);
    const SEL scissorSelector=@selector(setScissorRects:count:);
    const auto setViewports=reinterpret_cast<void(*)(id,SEL,const MTLViewport *,NSUInteger)>(
        [(id)encoder methodForSelector:viewportSelector]);
    const auto setScissors=reinterpret_cast<void(*)(id,SEL,const MTLScissorRect *,NSUInteger)>(
        [(id)encoder methodForSelector:scissorSelector]);
    setViewports(encoder,viewportSelector,viewports,count);
    for(std::uint32_t i=0;i<count;++i){
        auto &s=scissors[i];
        s.x=std::min(s.x,NSUInteger(width));s.y=std::min(s.y,NSUInteger(height));
        s.width=std::min(s.width,width-s.x);s.height=std::min(s.height,height-s.y);
    }
    setScissors(encoder,scissorSelector,scissors.data(),count);
}

// ExecuteIndirect resets the bindings it modifies after the execution.
bool resetIndirectBindings(const std::vector<IndirectArgument> &arguments,
    RootState &root, RenderState &render)
{
    for (const auto &a : arguments) {
        switch (a.type) {
        case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
            render.index = {0,0,DXGI_FORMAT_R32_UINT};
            render.indexVersion=0;
            break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
            if(a.index>=std::size(render.vertices))return false;
            render.vertices[a.index] = {};
            break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
            if(!root.signature)return false;
            const auto range=indirectRootBindingRange(a,*root.signature,root.values.size());
            if(!range.length)return false;
            std::memset(root.values.data()+range.location,0,range.length);
            break;
        }
        default: break;
        }
    }
    return true;
}

const NativeView *findView(const ViewTable::Index &views, ObjectId identity, ViewKind kind)
{
    if (!identity) return nullptr;
    const auto found = views.identities.find(identity);
    return found != views.identities.end() && found->second->description.kind == kind ? found->second : nullptr;
}



void bindAttachment(MTLRenderPassAttachmentDescriptor *attachment,id<MTLTexture> texture,NSUInteger depthPlane)
{
    attachment.texture = texture;
    attachment.level = 0;
    attachment.slice = 0;
    attachment.depthPlane = depthPlane;
    attachment.loadAction = MTLLoadActionLoad;
    attachment.storeAction = MTLStoreActionStore;
}

void bindAttachment(MTLRenderPassAttachmentDescriptor *attachment, const NativeView &view)
{
    bindAttachment(attachment,view.texture,view.depthPlane);
}

bool hasDepth(MTLPixelFormat format)
{
    return format == MTLPixelFormatDepth16Unorm || format == MTLPixelFormatDepth32Float ||
        format == MTLPixelFormatDepth32Float_Stencil8;
}
bool hasStencil(MTLPixelFormat format)
{
    return format == MTLPixelFormatDepth32Float_Stencil8 || format == MTLPixelFormatStencil8;
}

struct RenderAttachmentLocation {
    id<MTLTexture> texture=nil;
    std::uint32_t depthPlane=0,layers=0;
    std::uint64_t loadAction=0;
};
struct RenderDepthStencilAttachment {
    RenderAttachmentLocation location{};
    std::uint64_t clear=0;
};
struct RenderColorAttachment {
    RenderAttachmentLocation location{};
    MTLClearColor clear{};
};
struct RenderRangeProjection {
    std::uint64_t header=0;
    RenderDepthStencilAttachment depth{},stencil{};
    std::uint32_t colorCount=0,reserved=0;
    RenderColorAttachment colors[8]{};
};
static_assert(sizeof(RenderAttachmentLocation)==0x18);
static_assert(offsetof(RenderAttachmentLocation,depthPlane)==8&&offsetof(RenderAttachmentLocation,layers)==12);
static_assert(offsetof(RenderAttachmentLocation,loadAction)==16);
static_assert(sizeof(RenderDepthStencilAttachment)==0x20&&sizeof(RenderColorAttachment)==0x38);
static_assert(offsetof(RenderRangeProjection,depth)==8&&offsetof(RenderRangeProjection,stencil)==0x28);
static_assert(offsetof(RenderRangeProjection,colorCount)==0x48&&offsetof(RenderRangeProjection,colors)==0x50);
bool identicalRenderAttachment(const RenderAttachmentLocation &current,const RenderAttachmentLocation &next)
{
    return current.texture==next.texture&&current.depthPlane==next.depthPlane&&
        current.layers==next.layers&&next.loadAction!=MTLLoadActionClear;
}

bool identicalRenderTargets(const RenderRangeProjection &current,const RenderRangeProjection &next)
{
    if(current.colorCount!=next.colorCount||
        !identicalRenderAttachment(current.depth.location,next.depth.location)||
        !identicalRenderAttachment(current.stencil.location,next.stencil.location))return false;
    for(std::uint32_t i=0;i<current.colorCount;++i)
        if(!identicalRenderAttachment(current.colors[i].location,next.colors[i].location))return false;
    return true;
}

struct RenderPassProjection {
    RenderRangeProjection range{};
    id<MTLTexture> extentTexture=nil;
    NSUInteger layers=0,width=0,height=0;
    std::uint32_t rasterSamples=0,colorSamples=0,customSamples=0;
    bool colorMapping=false;
    std::array<std::int8_t,32> samplePositions{};
    bool identical(const RenderPassProjection &next) const {
        return rasterSamples==next.rasterSamples&&colorSamples==next.colorSamples&&
            colorMapping==next.colorMapping&&
            customSamples==next.customSamples&&samplePositions==next.samplePositions&&
            layers==next.layers&&width==next.width&&height==next.height&&
            identicalRenderTargets(range,next.range);
    }
};

RenderPassProjection projectRenderPass(const RenderState &render,const NativeGraphicsPipeline &pipeline,
    const RasterCache &raster,bool allBound=false)
{
    const auto &description=pipeline.description;
    RenderPassProjection result{};
    result.rasterSamples=nativeRasterSampleCount(description);
    result.colorSamples=nativeOutputSampleCount(description);
    NSUInteger layers = NSUIntegerMax;
    auto extent = [&](const NativeView &view) {
        if (!result.extentTexture) {
            result.extentTexture = view.texture;
            result.width = view.texture.width;
            result.height = view.texture.height;
        } else {
            result.width = std::min(result.width, view.texture.width);
            result.height = std::min(result.height, view.texture.height);
        }
        layers = std::min(layers, view.renderLayers);
    };
    auto location=[](const NativeView &view){return RenderAttachmentLocation{view.texture,
        static_cast<std::uint32_t>(view.depthPlane),static_cast<std::uint32_t>(view.renderLayers),MTLLoadActionLoad};};
    result.range.colorCount=allBound?render.colorCount:std::min(render.colorCount,description.colorCount);
    for (unsigned i = 0; i < result.range.colorCount; ++i) {
        if(!allBound&&!description.colorFormats[i])continue;
        const auto *view = render.colors[i];
        if (view && view->texture) {
            result.range.colors[i].location=location(*view);
            extent(*view);
        }
    }
    if (render.depth && render.depth->texture) {
        const auto &view = *render.depth;
        const auto format = view.texture.pixelFormat;
        if ((render.depthAccess&RenderDepth)&&hasDepth(format)) result.range.depth.location=location(view);
        if ((render.depthAccess&RenderStencil)&&hasStencil(format)) result.range.stencil.location=location(view);
        extent(view);
    }
    if (result.extentTexture) {
        result.layers=std::max<NSUInteger>(1,layers);
        result.colorSamples=static_cast<std::uint32_t>(result.extentTexture.sampleCount);
        if(!description.raster.forcedSamples&&!(description.pipelineFlags&NativeForcedRasterCoverage))
            result.rasterSamples=result.colorSamples;
    } else {
        result.width=raster.width;result.height=raster.height;
    }
    const bool aliasedCenter=pipeline.aliasedLineCoverage&&!render.depth&&result.rasterSamples>1&&
        result.rasterSamples==result.colorSamples;
    const bool centerPattern=description.sampleQuality==DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN;
    if(centerPattern&&!(description.pipelineFlags&NativeRasterSamplePattern)){
        result.customSamples=result.rasterSamples;
    }else if(aliasedCenter||((description.pipelineFlags&NativeSampleBroadcast)&&!(description.pipelineFlags&NativeRasterSamplePattern))){
        result.customSamples=result.rasterSamples;
        const bool programmed=!aliasedCenter&&render.sampleCount==1;
        for(unsigned i=0;i<result.customSamples;++i){
            result.samplePositions[2*i]=programmed?render.samplePositions[0]:0;
            result.samplePositions[2*i+1]=programmed?render.samplePositions[1]:0;
        }
    }else if((!(description.pipelineFlags&NativeRasterSamplePattern)||(description.pipelineFlags&NativeSampleBroadcast))&&
        render.sampleCount&&render.sampleCount==result.rasterSamples){
        result.customSamples=render.sampleCount;
        std::copy_n(render.samplePositions,result.samplePositions.size(),result.samplePositions.data());
    }
    return result;
}

NativeGraphicsPipeline::AttachmentKey logicalAttachmentKey(const RenderPassProjection &projection,bool colorMapping)
{
    NativeGraphicsPipeline::AttachmentKey key{};
    for(unsigned i=0;i<projection.range.colorCount;++i)
        key[i]=projection.range.colors[i].location.texture.pixelFormat;
    key[8]=projection.range.depth.location.texture.pixelFormat;
    key[9]=projection.range.stencil.location.texture.pixelFormat;
    key[10]=projection.rasterSamples;
    key[11]=projection.colorSamples;
    key[12]=colorMapping;
    return key;
}

unsigned colorAttachmentCost(MTLPixelFormat format)
{
    switch(static_cast<NSUInteger>(format)){
    case 1:case 10:case 11:case 12:case 13:case 14:return 1;
    case 20:case 22:case 23:case 24:case 25:case 30:case 31:case 32:
    case 33:case 34:case 40:case 41:case 42:case 43:return 2;
    case 53:case 54:case 55:case 60:case 62:case 63:case 64:case 65:
    case 70:case 71:case 72:case 73:case 74:case 80:case 81:case 90:
    case 91:case 92:case 93:case 94:case 554:case 555:return 4;
    case 103:case 104:case 105:case 110:case 112:case 113:case 114:
    case 115:case 552:case 553:return 8;
    case 123:case 124:case 125:return 16;
    default:return 0;
    }
}

bool colorAttachmentMappingFits(unsigned cost,NSUInteger samples)
{
    return cost<=64&&std::uint64_t(cost)*samples*256<=0x8000;
}

bool colorAttachmentMappingFits(const RenderPassProjection &projection)
{
    unsigned cost=0;
    for(unsigned i=0;i<projection.range.colorCount;++i){
        const auto texture=projection.range.colors[i].location.texture;
        if(!texture)continue;
        const auto bytes=colorAttachmentCost(texture.pixelFormat);
        if(!bytes)return false;
        cost+=bytes;
    }
    return colorAttachmentMappingFits(cost,projection.colorSamples);
}

using ColorAttachmentMap=std::array<std::uint8_t,8>;

bool mapBoundRenderTargets(const RenderState &render,const NativeGraphicsPipeline &pipeline,
    const RasterCache &raster,const std::unordered_set<ObjectId> &shaderViews,
    const RenderPassProjection &logical,RenderPassProjection &physical,ColorAttachmentMap &mapping)
{
    if(!logical.extentTexture)return false;
    auto candidate=projectRenderPass(render,pipeline,raster,true);
    if(!candidate.extentTexture||candidate.layers!=logical.layers||
        candidate.width!=logical.width||candidate.height!=logical.height)return false;
    const auto extent=candidate.extentTexture;
    unsigned cost=0,count=0;
    RenderColorAttachment colors[8]{};
    struct RootLocation {id<MTLTexture> root=nil;NSUInteger first=0,layers=0;};
    RootLocation roots[8]{};
    ColorAttachmentMap indices{};indices.fill(0xff);
    for(unsigned i=0;i<candidate.range.colorCount;++i){
        const auto &location=candidate.range.colors[i].location;
        const auto texture=location.texture;
        if(!texture)continue;
        if(shaderViews.count(render.colors[i]->description.resource)||
            texture.textureType==MTLTextureType3D||texture.storageMode==MTLStorageModeMemoryless||
            texture.width!=extent.width||texture.height!=extent.height||
            texture.sampleCount!=extent.sampleCount||
            std::min(texture.arrayLength,static_cast<NSUInteger>(location.layers))!=candidate.layers)return false;
        const auto pixelCost=colorAttachmentCost(texture.pixelFormat);
        if(!pixelCost)return false;
        RootLocation root{texture,0,candidate.layers};
        while(root.root.parentTexture){
            root.first+=root.root.parentRelativeSlice;
            root.root=root.root.parentTexture;
        }
        for(unsigned previous=0;previous<count;++previous)
            if(roots[previous].root==root.root&&roots[previous].first<root.first+root.layers&&
                root.first<roots[previous].first+roots[previous].layers)return false;
        cost+=pixelCost;
        roots[count]=root;colors[count]=candidate.range.colors[i];indices[i]=static_cast<std::uint8_t>(count++);
    }
    if(!colorAttachmentMappingFits(cost,extent.sampleCount))return false;
    const auto nilIndex=count;
    if(count<8)++count;
    for(unsigned i=0;i<logical.range.colorCount;++i){
        if(logical.range.colors[i].location.texture){
            if(indices[i]==0xff)return false;
            mapping[i]=indices[i];
        }else{
            if(nilIndex>=8)return false;
            mapping[i]=static_cast<std::uint8_t>(nilIndex);
        }
    }
    candidate.range.colorCount=count;
    std::copy_n(colors,8,candidate.range.colors);
    candidate.colorMapping=true;
    physical=candidate;
    return true;
}

MTLRenderPassDescriptor *makeRenderPass(const RenderPassProjection &projection)
{
    auto *pass=[MTLRenderPassDescriptor new];
    if(projection.colorMapping)pass.supportColorAttachmentMapping=YES;
    pass.defaultRasterSampleCount=projection.rasterSamples;
    if((projection.rasterSamples!=projection.colorSamples&&!setPassColorSampleCount(pass,projection.colorSamples))||
        (projection.customSamples&&!applyNativeSamplePositions(pass,projection.customSamples,1,projection.samplePositions.data()))){
        [pass release];return nil;
    }
    auto bind=[](MTLRenderPassAttachmentDescriptor *attachment,const RenderAttachmentLocation &location){
        if(location.texture)bindAttachment(attachment,location.texture,location.depthPlane);
    };
    for(unsigned i=0;i<projection.range.colorCount;++i)bind(pass.colorAttachments[i],projection.range.colors[i].location);
    bind(pass.depthAttachment,projection.range.depth.location);
    bind(pass.stencilAttachment,projection.range.stencil.location);
    if(projection.extentTexture)pass.renderTargetArrayLength=projection.layers;
    pass.renderTargetWidth=projection.width;
    pass.renderTargetHeight=projection.height;
    return pass;
}

MTL4RenderPassDescriptor *makeModernRenderPass(MTLRenderPassDescriptor *source,std::uint32_t samples)
{
    auto *pass=[MTL4RenderPassDescriptor new];
    for(unsigned i=0;i<8;++i)pass.colorAttachments[i]=source.colorAttachments[i];
    pass.depthAttachment=source.depthAttachment;pass.stencilAttachment=source.stencilAttachment;
    pass.renderTargetArrayLength=source.renderTargetArrayLength;
    pass.renderTargetWidth=source.renderTargetWidth;pass.renderTargetHeight=source.renderTargetHeight;
    pass.defaultRasterSampleCount=source.defaultRasterSampleCount;
    pass.supportColorAttachmentMapping=source.supportColorAttachmentMapping;
    pass.visibilityResultBuffer=source.visibilityResultBuffer;pass.visibilityResultType=source.visibilityResultType;
    if(samples){
        std::vector<MTLSamplePosition> positions(samples);
        if([source getSamplePositions:positions.data() count:samples]!=samples){[pass release];return nil;}
        [pass setSamplePositions:positions.data() count:samples];
    }
    return pass;
}

struct PreparedStreamOutput {
    StreamOutputArguments arguments{};
    id<MTLBuffer> snapshot=nil,sink=nil,nativeArguments=nil,nativeSnapshot=nil,scratchCounters=nil,capture=nil,captureCounter=nil;
    std::array<id<MTLBuffer>,4> scratchBuffers{};
    std::vector<id<MTLResource>> counterResources,scratchResources,compactionResources;
    StreamOutputCompaction compaction{};
    std::uint32_t boundMask=0;
    ~PreparedStreamOutput(){
        for(auto buffer:scratchBuffers)[buffer release];
        [scratchCounters release];[nativeSnapshot release];[nativeArguments release];[snapshot release];[sink release];[capture release];[captureCounter release];
    }
};

bool prepareStreamOutput(id<MTLCommandBuffer> command,id<MTLComputePipelineState> capacityPipeline,const StreamOutputWire &declaration,std::uint32_t primitiveVertices,
    const RenderState &render,BufferAddressIndex &addresses,id<MTLFence> fence,bool priorGPU,PreparedStreamOutput &out,
    const StreamOutputCompaction *compact=nullptr,std::uint64_t captureVertices=0,bool directCapture=false)
{
    if((!compact&&!capacityPipeline)||!primitiveVertices||primitiveVertices>((compact&&!compact->packed)||directCapture?3u:32u))return false;
    StreamOutputCapacity capacity{};
    for(auto &stream:capacity.stream)stream=UINT32_MAX;
    for(unsigned n=0;n<declaration.count;++n){
        const auto entry=declaration.entry(n);
        if(entry.slot>=4||entry.slot>=declaration.strideCount||entry.stream>=4||
            !declaration.strides[entry.slot]||declaration.strides[entry.slot]>UINT32_MAX/primitiveVertices||
            (capacity.stream[entry.slot]!=UINT32_MAX&&capacity.stream[entry.slot]!=entry.stream))return false;
        capacity.stream[entry.slot]=entry.stream;
        capacity.bytesPerPrimitive[entry.slot]=declaration.strides[entry.slot]*primitiveVertices;
    }
    auto device=command.commandQueue.device;
    const std::uint32_t zero[4]{};
    out.snapshot=[device newBufferWithLength:16 options:MTLResourceStorageModePrivate];
    out.sink=[device newBufferWithBytes:zero length:sizeof(zero) options:MTLResourceStorageModeShared];
    if(!compact)out.nativeArguments=[device newBufferWithLength:sizeof(out.arguments)
        options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
    if(!out.snapshot||!out.sink||(!compact&&!out.nativeArguments))return false;
    std::array<id<MTLBuffer>,4> counterSources{};
    std::array<NSUInteger,4> counterOffsets{};
    counterSources.fill(out.sink);
    for(unsigned i=0;i<4;++i){
        const auto &v=render.streamOutput[i];
        out.arguments.buffers[i]=out.arguments.counters[i]=out.sink.gpuAddress;
        if(captureVertices||!v.address||!v.length)continue;
        if(v.length>UINT32_MAX||(v.counterAddress&3))return false;
        NSUInteger offset=0,counterOffset=0;
        auto buffer=addresses.resolve(v.address,v.length,offset);
        auto counter=addresses.resolve(v.counterAddress,4,counterOffset);
        if(!buffer||!counter)return false;
        out.arguments.buffers[i]=v.address;
        out.arguments.counters[i]=v.counterAddress;
        out.arguments.lengths[i]=static_cast<std::uint32_t>(v.length);
        out.boundMask|=1u<<i;
        out.counterResources.push_back(counter->native);
        if(compact||directCapture){out.compactionResources.push_back(buffer->native);out.compactionResources.push_back(counter->native);}
        counterSources[i]=counter->native;counterOffsets[i]=counterOffset;
    }
    if(captureVertices){
        if(compact||declaration.strideCount!=1||!declaration.strides[0]||
            captureVertices>UINT32_MAX/declaration.strides[0])return false;
        const auto bytes=captureVertices*declaration.strides[0];
        if(bytes>device.maxBufferLength)return false;
        out.capture=[device newBufferWithLength:bytes options:MTLResourceStorageModeShared|MTLResourceHazardTrackingModeTracked];
        out.captureCounter=[device newBufferWithBytes:zero length:4 options:MTLResourceStorageModeShared|MTLResourceHazardTrackingModeTracked];
        if(!out.capture||!out.captureCounter)return false;
        out.arguments.buffers[0]=out.capture.gpuAddress;
        out.arguments.counters[0]=out.captureCounter.gpuAddress;
        out.arguments.lengths[0]=static_cast<std::uint32_t>(bytes);
        out.boundMask=1;counterSources[0]=out.captureCounter;
    }
    if(compact){
        out.compaction=*compact;
        out.compaction.destination=out.arguments;
        out.compaction.boundMask=out.boundMask;
        out.nativeSnapshot=[device newBufferWithLength:16 options:MTLResourceStorageModePrivate];
        out.scratchCounters=[device newBufferWithLength:16 options:MTLResourceStorageModePrivate];
        if(!out.nativeSnapshot||!out.scratchCounters)return false;
        out.scratchResources.push_back(out.scratchCounters);
        for(unsigned i=0;i<4;++i){
            out.compaction.source.buffers[i]=out.sink.gpuAddress;
            out.compaction.source.counters[i]=out.scratchCounters.gpuAddress+i*4;
            if(compact->domainStride||compact->packed?i!=compact->markerSlot:!(compact->declaredMask&(1u<<i)))continue;
            const auto bytes=std::uint64_t(compact->rawPrimitives)*primitiveVertices*compact->sourceStride[i];
            if(!bytes||bytes>UINT32_MAX||bytes>device.maxBufferLength)return false;
            auto buffer=[device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
            if(!buffer)return false;
            out.scratchBuffers[i]=buffer;
            out.scratchResources.push_back(buffer);
            out.compaction.source.buffers[i]=buffer.gpuAddress;
            out.compaction.source.lengths[i]=static_cast<std::uint32_t>(bytes);
        }
        out.compactionResources.insert(out.compactionResources.end(),out.scratchResources.begin(),out.scratchResources.end());
        out.nativeArguments=[device newBufferWithBytes:&out.compaction.source length:sizeof(out.compaction.source)
            options:MTLResourceStorageModeShared|MTLResourceHazardTrackingModeTracked];
        if(!out.nativeArguments)return false;
    }
    auto encoder=[command blitCommandEncoder];
    if(!encoder)return false;
    encoder.label=@"D3D12 stream-output counter snapshot";
    if(priorGPU)[encoder waitForFence:fence];
    if(out.capture)[encoder fillBuffer:out.capture range:NSMakeRange(0,out.capture.length) value:0];
    for(unsigned i=0;i<4;++i)
        [encoder copyFromBuffer:counterSources[i] sourceOffset:counterOffsets[i] toBuffer:out.snapshot
            destinationOffset:i*sizeof(std::uint32_t) size:sizeof(std::uint32_t)];
    if(compact){
        [encoder fillBuffer:out.nativeSnapshot range:NSMakeRange(0,16) value:0];
        [encoder fillBuffer:out.scratchCounters range:NSMakeRange(0,16) value:0];
        const auto marker=out.scratchBuffers[compact->markerSlot];
        [encoder fillBuffer:marker range:NSMakeRange(0,marker.length) value:0];
    }
    [encoder updateFence:fence];
    [encoder endEncoding];
    if(compact)return true;
    if(directCapture){
        StreamOutputArguments disabled{};
        for(unsigned i=0;i<4;++i)disabled.buffers[i]=disabled.counters[i]=out.sink.gpuAddress;
        auto source=[device newBufferWithBytes:&disabled length:sizeof(disabled) options:MTLResourceStorageModeShared];
        if(!source)return false;
        const auto ok=encodeBufferCopy(command,source,0,out.nativeArguments,0,sizeof(disabled),fence,true);
        [source release];return ok;
    }
    const auto ok=constrainStreamOutputCapacity(command,capacityPipeline,out.arguments,capacity,
        out.snapshot,out.nativeArguments,fence);
    return ok;
}

bool tessellationDrawConfiguration(const NativeGraphicsPipeline &pipeline,D3D_PRIMITIVE_TOPOLOGY topology,
    IRRuntimeTessellationPipelineConfig &tessellation)
{
    tessellation=pipeline.tessellation;
    if(topology<D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST||
        topology>D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)return false;
    if(!tessellation.vsOutputSizeInBytes){
        const auto input=static_cast<std::uint32_t>(topology-D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST+1);
        const auto threads=std::max(input,tessellation.hsMaxObjectThreadsPerThreadgroup);
        const auto limit=pipeline.meshDescriptor.maxTotalThreadsPerObjectThreadgroup;
        const auto patches=static_cast<std::uint32_t>(std::min<NSUInteger>(tessellation.hsMaxPatchesPerObjectThreadgroup,limit/threads));
        if(!patches)return false;
        tessellation.hsInputControlPointCount=input;
        tessellation.hsMaxObjectThreadsPerThreadgroup=threads;
        tessellation.hsMaxPatchesPerObjectThreadgroup=patches;
    }
    return true;
}

bool tessellationCompactionPlan(const NativeGraphicsPipeline &base,const NativeGraphicsPipeline &native,
    D3D_PRIMITIVE_TOPOLOGY topology,std::uint32_t count,std::uint32_t instances,id<MTLDevice> device,StreamOutputCompaction &plan)
{
    if(native.mode!=GraphicsMode::Tessellation||!instances||(instances>1&&!base.compactInstances)||!count||base.compactMarkerSlot>=4||
        !native.tessellationMaxVerticesPerPatch)return false;
    IRRuntimeTessellationPipelineConfig config{};
    if(!tessellationDrawConfiguration(native,topology,config)||!config.hsInputControlPointCount||
        !config.hsMaxPatchesPerObjectThreadgroup)return false;
    const auto groupStride=std::uint64_t(config.hsInputControlPointCount)*config.hsMaxPatchesPerObjectThreadgroup;
    if(count>groupStride)return false;
    const auto patches=std::min<std::uint64_t>(config.hsMaxPatchesPerObjectThreadgroup,
        (std::uint64_t(count)+config.hsInputControlPointCount-1)/config.hsInputControlPointCount);
    IRRuntimeDrawInfo info{};MTLSize objectThreads{},meshThreads{};
    std::uint32_t minimumVertices=0,overlap=0;
    if(!asbTessellationIndirectConfiguration(IRRuntimePrimitiveTypeTriangle,MTLIndexTypeUInt32,false,
        &config,&info,&objectThreads,&meshThreads,&minimumVertices,&overlap)||!info.meshThreadgroupPrimitiveStride)return false;
    const auto stride=info.meshThreadgroupPrimitiveStride;
    const auto vertices=patches*native.tessellationMaxVerticesPerPatch;
    const auto groups=(vertices+stride-1)/stride;
    const auto raw=groups*native.tessellationStreamGroupStride+patches;
    if(!raw||raw>UINT32_MAX)return false;
    const auto primitive=native.streamOutputPrimitiveVertices;
    if(!primitive||primitive>3)return false;
    plan.rawPrimitives=static_cast<std::uint32_t>(raw);plan.primitiveVertices=primitive;
    plan.markerSlot=base.compactMarkerSlot;plan.markerOffset=base.compactMarkerOffset;
    if(usesDomainStreamCapture(base.description)){
        StreamOutputCaptureLayout layout{};
        const auto &so=base.description.streamOutput;
        if(!streamOutputCaptureLayout(so,layout)||plan.markerSlot||plan.markerOffset||
            native.description.streamOutput.strides[0]!=4||raw*primitive>(UINT32_MAX-QueryCaptureDataOffset)/layout.stride)return false;
        plan.domainRecords=static_cast<std::uint32_t>(raw*primitive);
        plan.domainStride=layout.stride;
        plan.sourceStride[0]=4;
        std::memcpy(plan.skippedWords,layout.skippedWords,sizeof(plan.skippedWords));
        for(unsigned i=0;i<4;++i)if(layout.payloadBytes[i]){
            if((so.strides[i]&3)||so.strides[i]>UINT32_MAX/primitive||layout.slotStreams[i])return false;
            plan.declaredMask|=1u<<i;
            plan.destinationStride[i]=so.strides[i];
            plan.payloadBytes[i]=layout.payloadBytes[i];
            plan.sourceOffsets[i]=layout.payloadOffsets[i];
        }
        return plan.declaredMask&&QueryCaptureDataOffset+plan.domainRecords*layout.stride<=device.maxBufferLength;
    }
    for(unsigned i=0;i<4;++i){
        const auto payload=base.compactPayloadBytes[i];
        if(!payload)continue;
        const auto source=native.description.streamOutput.strides[i],dest=base.description.streamOutput.strides[i];
        if((source&3)||(dest&3)||payload>source||payload>dest||
            raw*primitive*source>UINT32_MAX||raw*primitive*source>device.maxBufferLength)return false;
        plan.declaredMask|=1u<<i;plan.payloadBytes[i]=payload;
        plan.sourceStride[i]=source;plan.destinationStride[i]=dest;
    }
    return (plan.declaredMask&(1u<<plan.markerSlot))&&
        plan.markerOffset+4<=plan.sourceStride[plan.markerSlot];
}

bool geometryConfiguration(const NativeGraphicsPipeline &pipeline,MTLPrimitiveType primitive,
    MTLIndexType indexType,bool indexed,IRRuntimeDrawInfo &uniform,MTLSize &objectThreads,MTLSize &meshThreads,
    std::uint32_t &minimumVertices,std::uint32_t &overlap)
{
    constexpr std::uint32_t vertices[]={1,2,2,3,3,4,6,4};
    if(primitive>=std::size(vertices)||(pipeline.vertexPassthrough&&!pipeline.geometry.gsVertexSizeInBytes)||
        !pipeline.geometry.gsMaxInputPrimitivesPerMeshThreadgroup)return false;
    minimumVertices=vertices[primitive];
    overlap=primitive==MTLPrimitiveTypeLineStrip?1u:primitive==MTLPrimitiveTypeTriangleStrip?2u:
        static_cast<unsigned>(primitive)==7?3u:0u;
    const auto maxThreads=std::min<NSUInteger>(1024,pipeline.state.maxTotalThreadsPerObjectThreadgroup);
    if(maxThreads<=overlap)return false;
    const auto mesh=pipeline.geometry.gsMaxInputPrimitivesPerMeshThreadgroup;
    if(mesh>pipeline.state.maxTotalThreadsPerMeshThreadgroup||mesh>UINT16_MAX)return false;
    std::uint64_t stride=0,patches=0;
    if(pipeline.vertexPassthrough){
        patches=std::min<std::uint64_t>((maxThreads-overlap)/minimumVertices,
            0x3b80ull/(std::uint64_t(pipeline.geometry.gsVertexSizeInBytes)*minimumVertices));
        stride=minimumVertices*patches;
    }else{
        const auto budget=0x3d6cu|(pipeline.description.stripCut?0u:0x200u);
        const std::uint64_t capacity=pipeline.geometry.gsVertexSizeInBytes?
            std::min<std::uint64_t>(512,budget/pipeline.geometry.gsVertexSizeInBytes):512;
        const auto aligned=capacity-capacity%minimumVertices;
        const auto meshCapacity=std::uint64_t(mesh)<<10;
        if(overlap){
            if(aligned<=overlap)return false;
            stride=std::min({meshCapacity,aligned-overlap,std::uint64_t(maxThreads-overlap)});
            patches=stride;
        }else{
            patches=std::min({meshCapacity,aligned/minimumVertices,std::uint64_t(maxThreads/minimumVertices)});
            stride=patches*minimumVertices;
        }
    }
    const auto instances=pipeline.vertexPassthrough?1u:pipeline.geometryInstances;
    if(!stride||!patches||stride>UINT16_MAX||patches>UINT16_MAX||!instances||instances>UINT16_MAX)return false;
    uniform={};uniform.indexType=indexed?static_cast<std::uint16_t>(indexType+1):kIRNonIndexedDraw;
    uniform.primitiveTopology=static_cast<std::uint8_t>(primitive);
    uniform.threadsPerPatch=pipeline.vertexPassthrough?1:0;
    uniform.maxInputPrimitivesPerMeshThreadgroup=uniform.meshThreadgroupPrimitiveStride=static_cast<std::uint16_t>(mesh);
    uniform.objectThreadgroupVertexStride=static_cast<std::uint16_t>(stride);
    uniform.gsInstanceCount=static_cast<std::uint16_t>(instances);
    uniform.patchesPerObjectThreadgroup=static_cast<std::uint16_t>(patches);
    uniform.inputControlPointsPerPatch=pipeline.vertexPassthrough?1:0;
    objectThreads=MTLSizeMake(stride+overlap,1,1);
    meshThreads=MTLSizeMake(mesh,1,1);
    return true;
}

std::vector<MTLScissorRect> clearScissors(id<MTLTexture> texture, const std::byte *rectBytes,
    std::uint32_t count)
{
    std::vector<tagRECT> rects(count);
    if (count) std::memcpy(rects.data(), rectBytes, count * sizeof(tagRECT));
    return GetScissorRects(texture, rects);
}

struct SubmissionLifetime {
    explicit SubmissionLifetime(const std::shared_ptr<MetalDevice> &device):transientStorage(device){}
    NativeTransientStorage transientStorage;
    SubmissionMemory memory;
    NativeMemoryLeases scratchMemory;
    std::vector<std::shared_ptr<NativeComputePipeline>> pipelines;
    std::vector<std::shared_ptr<NativeGraphicsPipeline>> graphicsPipelines;
    std::vector<std::shared_ptr<NativeRootSignature>> boundRoots;
    std::vector<std::shared_ptr<NativeQueryHeap>> queryHeaps;
    std::shared_ptr<NativeRaytracingKernels> raytracing;
    AccelerationVisualizations accelerationVisualizations;
    std::vector<std::shared_ptr<NativeSerializedAcceleration>> serializedAccelerations;
    std::vector<std::shared_ptr<NativeWorkGraphProgram>> workGraphs;
    std::vector<id<MTLIndirectCommandBuffer>> workGraphCommands;
    std::vector<id<MTLSamplerState>> samplers;
    std::shared_ptr<const BufferAddressIndex::References> bufferReferences;
    std::vector<std::shared_ptr<MappedTexture>> mappedTextures;
    std::vector<std::shared_ptr<TextureViewBacking>> viewBackings;
    id<MTLFence> orderingFence = nil;
    ~SubmissionLifetime() {
        for (auto sampler : samplers) [sampler release];
        for(auto commands:workGraphCommands)[commands release];
        [orderingFence release];
    }
};

} // namespace

SubmissionBufferTable::SubmissionBufferTable(const BufferTable &table)
    :buffers(table),addresses(buffers)
{
    for(const auto &entry:buffers)[entry.second.native retain];
}
SubmissionBufferTable::~SubmissionBufferTable()
{
    for(const auto &entry:buffers)[entry.second.native release];
}
BufferAddressIndex &SubmissionBufferTable::addressIndex()
{
    std::call_once(prepared_,[this]{addresses.prepare();});
    return addresses;
}
SubmissionTextureTable::SubmissionTextureTable(const TextureTable &table):textures(table)
{
    for(const auto &entry:textures)entry.second.retain();
}
SubmissionTextureTable::~SubmissionTextureTable()
{
    for(const auto &entry:textures)entry.second.release();
}
SubmissionSparseTable::SubmissionSparseTable(const SparseTable &table):sparse(table)
{
    residencyAddresses.reserve(sparse.size());
    for(const auto &entry:sparse)
        if(entry.second.residency&&entry.second.residency->native)
            residencyAddresses.emplace(entry.second.residency->native.gpuAddress,entry.second.residency->native);
}
SubmissionInputs::SubmissionInputs(std::shared_ptr<MetalDevice> owner,std::shared_ptr<SubmissionBufferTable> b,
    std::shared_ptr<const SubmissionTextureTable> t,std::shared_ptr<const SubmissionPipelineTable> p,const SamplerTable &s,
    const ViewTable &v,const QueryTable &q,std::shared_ptr<const SubmissionSparseTable> sp,const MappedTextureTable &m,
    SubmissionMemory leases,VideoCodecTable video)
    :device(std::move(owner)),bufferTable(std::move(b)),textureTable(std::move(t)),pipelineTable(std::move(p)),
      sparseTable(std::move(sp)),buffers(bufferTable->buffers),textures(textureTable->textures),samplers(s),roots(pipelineTable->roots),
      computePipelines(pipelineTable->computePipelines),graphicsPipelines(pipelineTable->graphicsPipelines),
      stateObjects(pipelineTable->stateObjects),views(v),queries(q),sparse(sparseTable->sparse),mappedTextures(m),
      memory(std::move(leases)),videoCodecs(std::move(video))
{
    for(const auto &entry:samplers)[entry.second retain];
}
SubmissionInputs::~SubmissionInputs()
{
    for(const auto &entry:samplers)[entry.second release];
}

constexpr std::uint32_t statisticsDrawsPerPhase=512;
struct RecordingPreparationPolicy { bool serial=false,modern=false,boundedStatistics=false,segmented=false,parallel=true; };
static RecordingPreparationPolicy recordingPreparationPolicy(const std::vector<RecordingRange> &recording,
    const SubmissionInputs &inputs,bool viewer,bool textureSource)
{
    RecordingPreparationPolicy policy{false,true};bool nativeWork=false,tail=false;
    const NativeGraphicsPipeline *graphics=nullptr;
    auto topology=D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    std::uint32_t stripCut=0,nativeCut=2,statisticsQueries=0;
    bool predicated=false;
    std::uint32_t statisticsDraws=0;
    const auto accountStatisticsDraws=[&](std::uint32_t count){
        if(!statisticsQueries||!count||policy.boundedStatistics)return;
        if(count>=statisticsDrawsPerPhase-statisticsDraws){
            policy.serial=policy.boundedStatistics=true;
        }else statisticsDraws+=count;
    };
    for(const auto &range:recording){
        if(range.beginList){graphics=nullptr;topology=D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;stripCut=0;nativeCut=2;statisticsQueries=0;predicated=false;}
        if(!range.bytes||range.offset>range.bytes->size()||
            (range.length!=SIZE_MAX&&range.length>range.bytes->size()-range.offset))return {true,false};
        auto *cursor=range.bytes->data()+range.offset;
        auto remaining=range.length==SIZE_MAX?range.bytes->size()-range.offset:range.length;
        while(remaining){
            if(remaining<sizeof(std::uint64_t))return {true,false};
            std::uint64_t header;std::memcpy(&header,cursor,sizeof(header));
            const auto extent=header&UINT64_C(0x00ffffffffffffff);
            if(extent<sizeof(header)||(extent&7)||extent>remaining)return {true,false};
            const auto opcode=static_cast<CommandOpcode>(header>>56);
            switch(opcode){
            case CommandOpcode::EncodeFrame:case CommandOpcode::ProcessVideo:case CommandOpcode::DecodeAvc:case CommandOpcode::DecodeHevc:case CommandOpcode::DecodeVp9:case CommandOpcode::DecodeAv1:
                policy.parallel=false;policy.modern=false;break;
            case CommandOpcode::DrawAuto:
                accountStatisticsDraws(1);
                policy.modern=false;policy.serial=true;nativeWork=true;break;
            case CommandOpcode::GenerateMips:case CommandOpcode::ColorBlit:
                policy.modern=false;policy.serial=true;nativeWork=true;break;
            case CommandOpcode::GDeflate:policy.modern=false;break;
            case CommandOpcode::AtomicCopyBufferRegion:
                if(tail)policy.modern=false;
                nativeWork=true;break;
            case CommandOpcode::SetWorkGraphProgram:
            case CommandOpcode::DispatchGraph:
            case CommandOpcode::DispatchRays:
            case CommandOpcode::BuildRaytracingAccelerationStructure:
            case CommandOpcode::CopyRaytracingAccelerationStructure:
            case CommandOpcode::EmitRaytracingAccelerationStructurePostbuildInfo:
                policy.serial=true;policy.modern=false;break;
            case CommandOpcode::CopyTextureRegion:{
                if(!nativeWork)policy.modern=false;
                else tail=true;
                if(extent!=sizeof(CopyTextureCommand))return {true,false};
                if(viewer){
                    CopyTextureCommand command{};std::memcpy(&command,cursor,sizeof(command));
                    if(command.source.layout==0x40&&command.destination.layout!=0x40&&inputs.textures.count(command.source.resource)){
                        const auto destination=inputs.buffers.find(command.destination.resource);
                        if(destination!=inputs.buffers.end()&&destination->second.native.storageMode==MTLStorageModeShared)policy.serial=true;
                    }
                }
                break;
            }
            case CommandOpcode::DrawInstanced:case CommandOpcode::DrawIndexedInstanced:case CommandOpcode::Dispatch:
                if(statisticsQueries&&(opcode==CommandOpcode::DrawIndexedInstanced||
                    (predicated&&opcode==CommandOpcode::DrawInstanced)))policy.serial=true;
                if(opcode!=CommandOpcode::Dispatch)accountStatisticsDraws(1);
                if(tail)policy.modern=false;
                nativeWork=true;break;
            case CommandOpcode::DispatchMesh:
                if(statisticsQueries&&predicated)policy.serial=true;
                accountStatisticsDraws(1);
                policy.modern=false;break;
            case CommandOpcode::SetPipelineState:case CommandOpcode::ClearState:{
                if(opcode==CommandOpcode::ClearState){topology=D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;nativeCut=2;}
                if(extent!=sizeof(ObjectCommand))return {true,false};
                ObjectCommand command{};std::memcpy(&command,cursor,sizeof(command));
                graphics=nullptr;stripCut=0;
                if(command.object){
                    const auto &pipeline=inputs.graphicsPipelines.lookup(command.object);
                    if(pipeline){
                        graphics=pipeline.get();stripCut=graphics->description.stripCut;
                        if(!graphics->modernSupported())policy.modern=false;
                        if(graphics->usesInlineRaytracing)policy.serial=true;
                    }else{
                        const auto &compute=inputs.computePipelines.lookup(command.object);
                        if(compute&&compute->usesInlineRaytracing)policy.serial=true;
                    }
                }
                break;
            }
            case CommandOpcode::PrimitiveTopology:case CommandOpcode::IndexStripCut:{
                if(extent!=sizeof(SingleCommand))return {true,false};
                SingleCommand command{};std::memcpy(&command,cursor,sizeof(command));
                if(opcode==CommandOpcode::PrimitiveTopology)topology=static_cast<D3D_PRIMITIVE_TOPOLOGY>(command.value);
                else stripCut=command.value;
                break;
            }
            case CommandOpcode::IASetIndexBuffer:{
                if(extent!=sizeof(IndexBufferCommand))return {true,false};
                IndexBufferCommand command{};std::memcpy(&command,cursor,sizeof(command));
                nativeCut=!command.present||command.view.Format==DXGI_FORMAT_R32_UINT?2u:1u;
                break;
            }
            case CommandOpcode::ExecuteIndirect:{
                ExecuteIndirectCommand command{};
                if(extent<sizeof(command))return {true,false};
                std::memcpy(&command,cursor,sizeof(command));
                if(!command.argumentCount||extent!=sizeof(command)+std::uint64_t(command.argumentCount)*sizeof(IndirectArgument))return {true,false};
                bool dynamicIndex=false;IndirectArgument argument{};
                for(std::uint32_t i=0;i<command.argumentCount;++i){
                    std::memcpy(&argument,cursor+sizeof(command)+std::size_t(i)*sizeof(argument),sizeof(argument));
                    dynamicIndex|=argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
                }
                const bool indexed=argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                if(statisticsQueries&&(indexed||argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_DRAW||
                    argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)){
                    policy.serial=true;accountStatisticsDraws(command.maxCount);
                }
                if(graphics&&(indexed||argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)){
                    const bool triangleVariant=(topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ||
                        topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ)&&
                        (!graphics->description.geometry||(graphics->description.pipelineFlags&NativeVertexPassthroughGeometry));
                    if(triangleVariant||primitiveAssemblyRequired(*graphics,topology,indexed,dynamicIndex,stripCut,nativeCut))policy.serial=true;
                }
                if(dynamicIndex)nativeCut=2;
                if(argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS)policy.serial=true;
                if(argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)nativeWork=true;
                policy.modern=false;break;
            }
            case CommandOpcode::IASetVertexBuffers:
            case CommandOpcode::BlendFactor:case CommandOpcode::OMSetRenderTargets:case CommandOpcode::StencilReference:case CommandOpcode::StencilReferences:
            case CommandOpcode::RSSetScissorRects:case CommandOpcode::RSSetViewports:
            case CommandOpcode::GraphicsRootConstant:case CommandOpcode::GraphicsRootConstantBuffer:
            case CommandOpcode::GraphicsRootDescriptorTable:case CommandOpcode::GraphicsRootShaderResource:
            case CommandOpcode::SetGraphicsRootSignature:case CommandOpcode::GraphicsRootUnorderedAccess:
            case CommandOpcode::ComputeRootConstant:case CommandOpcode::ComputeRootConstantBuffer:
            case CommandOpcode::ComputeRootDescriptorTable:case CommandOpcode::ComputeRootShaderResource:
            case CommandOpcode::SetComputeRootSignature:case CommandOpcode::ComputeRootUnorderedAccess:
            case CommandOpcode::SetDescriptorHeaps:case CommandOpcode::ClearRootArguments:
            case CommandOpcode::SetPipelineState1:
            case CommandOpcode::OMSetDepthBounds:case CommandOpcode::SetSamplePositions:case CommandOpcode::RasterDepthBias:case CommandOpcode::ViewInstanceMask:
            case CommandOpcode::ClearRenderTargetView:case CommandOpcode::ClearDepthStencilView:
            case CommandOpcode::CopyBufferRegion:case CommandOpcode::ResourceBarrier:
            case CommandOpcode::StreamOutputTargets:break;
            case CommandOpcode::CopyResource:{
                CopyResourceCommand command{};
                if(extent!=sizeof(command))return {true,false};
                std::memcpy(&command,cursor,sizeof(command));
                if(!inputs.buffers.count(command.source)||!inputs.buffers.count(command.destination))policy.modern=false;
                if(textureSource&&inputs.textures.count(command.destination))policy.serial=true;
                break;
            }
            case CommandOpcode::ResolveQueryData:{
                ResolveQueryCommand command{};
                if(extent!=sizeof(command))return {true,false};
                std::memcpy(&command,cursor,sizeof(command));
                if(command.type==VideoDecodeStatisticsQuery)policy.parallel=false;
                policy.modern=false;break;
            }
            case CommandOpcode::BeginQuery:case CommandOpcode::EndQuery:{
                QueryCommand command{};
                if(extent!=sizeof(command))return {true,false};
                std::memcpy(&command,cursor,sizeof(command));
                if(command.type==VideoDecodeStatisticsQuery)policy.parallel=false;
                if(command.type==3||command.type==10){
                    if(opcode==CommandOpcode::BeginQuery)++statisticsQueries;
                    else if(statisticsQueries)--statisticsQueries;
                }
                policy.modern=false;break;
            }
            case CommandOpcode::SetPredication:{
                PredicationCommand command{};
                if(extent!=sizeof(command))return {true,false};
                std::memcpy(&command,cursor,sizeof(command));
                predicated=command.resource!=0;
                if(predicated)policy.modern=false;
                break;
            }
            default:policy.modern=false;break;
            }
            cursor+=extent;remaining-=extent;
        }
    }
    policy.modern=policy.modern&&nativeWork;
    policy.segmented=nativeWork&&!policy.serial&&!policy.modern;return policy;
}

SubmissionResult SubmissionQueue::submit(std::vector<RecordingRange> recording,std::shared_ptr<SubmissionInputs> inputs)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if(aborted_||preparationFailed_||!inputs)return {SubmissionStatus::MetalFailure,0};
    try {
        auto work=std::make_shared<PreparedRecording>();
        const bool textureSource=viewer_&&viewer_->textureSource(viewerKey_);
        const auto policy=recordingPreparationPolicy(recording,*inputs,viewer_!=nullptr,textureSource);
        work->serialPreparation=policy.serial;work->modernCandidate=policy.modern;
        work->segmentedCandidate=policy.segmented;
        work->boundedStatistics=policy.boundedStatistics;
        work->ranges=std::move(recording);work->inputs=std::move(inputs);
        if(!policy.serial&&policy.parallel&&policy.segmented&&!work->ranges.empty()&&work->ranges.front().beginList){
            try{
                struct ListBoundary {std::size_t first,bytes;};
                std::vector<ListBoundary> lists;
                std::size_t total=0;
                bool valid=true;
                for(std::size_t i=0;i<work->ranges.size();++i){
                    const auto &range=work->ranges[i];
                    if(!range.bytes||range.offset>range.bytes->size()||
                        (range.length!=SIZE_MAX&&range.length>range.bytes->size()-range.offset)){valid=false;break;}
                    const auto bytes=range.length==SIZE_MAX?range.bytes->size()-range.offset:range.length;
                    if(bytes>SIZE_MAX-total){valid=false;break;}
                    if(range.beginList)lists.push_back({i,0});
                    lists.back().bytes+=bytes;total+=bytes;
                }
                const auto groups=std::min({std::size_t(3),std::size_t(std::thread::hardware_concurrency()),
                    lists.size()/2,total/32768});
                if(valid&&groups>1){
                    auto sequence=std::make_shared<RecordingSequence>();
                    sequence->event=[queue_.device newSharedEvent];
                    if(sequence->event){
                        std::vector<std::shared_ptr<PreparedRecording>> parts;
                        parts.reserve(groups);
                        std::size_t first=0,remaining=total;
                        for(std::size_t i=0;i<groups;++i){
                            const auto remainingGroups=groups-i;
                            const auto limit=lists.size()-(remainingGroups-1);
                            const auto target=remaining/remainingGroups;
                            std::size_t last=first,bytes=0;
                            if(remainingGroups==1){last=lists.size();bytes=remaining;}
                            else while(last<limit){
                                const auto next=lists[last].bytes;
                                if(last>first&&bytes>=target)break;
                                if(last>first&&next>target-bytes&&next-(target-bytes)>target-bytes)break;
                                bytes+=next;++last;
                            }
                            if(last==first){valid=false;break;}
                            const auto end=last==lists.size()?work->ranges.size():lists[last].first;
                            auto part=std::make_shared<PreparedRecording>();
                            part->ranges.assign(work->ranges.begin()+lists[first].first,work->ranges.begin()+end);
                            const auto partPolicy=recordingPreparationPolicy(part->ranges,*work->inputs,viewer_!=nullptr,textureSource);
                            if(partPolicy.serial||!partPolicy.parallel){valid=false;break;}
                            part->modernCandidate=partPolicy.modern;part->segmentedCandidate=partPolicy.segmented;
                            part->sequence=sequence;part->phase=i+1;part->inputs=work->inputs;
                            parts.push_back(std::move(part));first=last;remaining-=bytes;
                        }
                        if(valid&&parts.size()==groups){
                            work->sequence=std::move(sequence);work->parts=std::move(parts);
                        }
                    }
                }
            }catch(const std::bad_alloc &){}
        }
        return defer([work]{return work->ready;},[this,work]{
            if(work->result.status!=SubmissionStatus::Submitted)return work->result;
            return commitPrepared(*work);
        },work);
    }catch(const std::bad_alloc &){return {SubmissionStatus::MetalFailure,0};}
}

SubmissionResult SubmissionQueue::prepareRecording(PreparedRecording &work,PreparationContext &context,bool allowModern,
    const std::vector<RecordingRange> &recording,
    const BufferTable &buffers, BufferAddressIndex &addresses, const TextureTable &textures, const SamplerTable &samplers,
    const RootTable &roots, const ComputePipelineTable &computePipelines,
    const GraphicsPipelineTable &graphicsPipelines, const ViewTable &views, const QueryTable &queries,
    const SparseTable &sparse,const MappedTextureTable &mappedTextures)
{
    bool modern=allowModern&&work.modernCandidate;
    const bool segmented=allowModern&&work.segmentedCandidate;
    context.beginDescriptorBindings(work.inputs);
    auto &clears_=context.clears;
    auto &indirect_=context.indirect;
    auto &resolves_=context.resolves;
    auto &streamOutputCapacity_=context.streamOutputCapacity;
    struct RecordingBuffer {
        id<MTLCommandBuffer> buffer=nil;
        ~RecordingBuffer(){[buffer release];}
        bool reset(id<MTLCommandQueue> queue){
            [buffer release];buffer=nil;
            @autoreleasepool{buffer=[[queue commandBuffer] retain];}
            return buffer!=nil;
        }
    } recordingBuffer;
    auto &submission=recordingBuffer.buffer;
    if(!recordingBuffer.reset(queue_))
        return {SubmissionStatus::MetalFailure,0};
    if(work.sequence&&work.phase>1)encodeWait(submission,work.sequence->event,work.phase-1);
    else if(work.serial>1)encodeWait(submission,execution_,work.serial-1);
    submission.label=[NSString stringWithFormat:@"D3D12 logical queue submission %llu",static_cast<unsigned long long>(work.serial)];
    auto lifetime = std::make_shared<SubmissionLifetime>(work.inputs->videoCodecs.empty()?work.inputs->device:nullptr);
    lifetime->memory=work.inputs->memory;
    // Bindless tables can select mapped buffers dynamically. Retain all
    // currently live slice owners for this submission, including aliases;
    // an arena span created later is not covered by this submission.
    lifetime->bufferReferences = addresses.references();
    lifetime->orderingFence = [queue_.device newFence];
    if (!lifetime->orderingFence)
        return {SubmissionStatus::MetalFailure, 0};
    bool priorGPU = false, waitNext = false;
    NativeUtilityEncoding utilityBatch(lifetime->orderingFence);
    NativeBlitBatch directBlit(submission,lifetime->orderingFence);
    std::shared_ptr<NativeMetal4Batch> nativeTimestamps;
    std::shared_ptr<NativeVideoBatch> nativeVideo;
    bool decodedInList = false;
    std::shared_ptr<NativeMetal4Operation> modernOperation;
    bool modernWork=false;
    std::unordered_set<id<MTLAllocation>> modernAllocations;
    const auto modernStages=static_cast<MTLStages>(MTLStageVertex|MTLStageFragment);
    MTLStages modernRenderQueueStages{},modernComputeQueueStages{},modernBlitQueueStages{};
    auto updateModernStages=[&]{
        modernRenderQueueStages=static_cast<MTLStages>(modernStages|(modern?MTLStageDispatch|MTLStageBlit:0)|(sparse.empty()?0:MTLStageResourceState));
        modernComputeQueueStages=static_cast<MTLStages>(MTLStageDispatch|(modern?modernStages|MTLStageBlit:0)|(sparse.empty()?0:MTLStageResourceState));
        modernBlitQueueStages=static_cast<MTLStages>(modernRenderQueueStages|MTLStageDispatch|MTLStageBlit);
    };
    updateModernStages();
    const auto resourceVisibility=sparse.empty()?MTL4VisibilityOptionDevice:MTL4VisibilityOptionResourceAlias;
    const auto raytracingStages=static_cast<MTLStages>(MTLStageDispatch|MTLStageAccelerationStructure);
    auto fallbackModern=[&]{work.modernFallback=true;return SubmissionResult{SubmissionStatus::UnsupportedCommand,0};};
    auto modernResource=[&](id<MTLResource> resource){
        if(!resource)return;
        if([resource respondsToSelector:@selector(parentTexture)]){
            id<MTLTexture> texture=(id<MTLTexture>)resource;
            while(texture.parentTexture)texture=texture.parentTexture;
            resource=texture.buffer?static_cast<id<MTLResource>>(texture.buffer):static_cast<id<MTLResource>>(texture);
        }
        if(resource.heap)modernAllocations.insert(resource.heap);
        else modernAllocations.insert(resource);
    };
    auto ensureNativeBatch=[&]{
        if(nativeTimestamps)return true;
        nativeTimestamps=std::make_shared<NativeMetal4Batch>();
        nativeTimestamps->event=[queue_.device newSharedEvent];
        return nativeTimestamps->event!=nil;
    };
    auto beginNativeOperation=[&](NativeMetal4Operation::Kind kind)->std::shared_ptr<NativeMetal4Operation>{
        if(!ensureNativeBatch())return {};
        auto operation=std::make_shared<NativeMetal4Operation>();operation->kind=kind;
        operation->inputs=work.inputs;
        if(!operation->acquire(work.inputs->device,sparse.empty()?NativeMetal4Operation::Residency::Reusable:
            NativeMetal4Operation::Residency::Fresh))return {};
        operation->command.label=kind==NativeMetal4Operation::Kind::Recording?@"D3D12 Metal4 recording submission":@"D3D12 Metal4 compute submission";
        [operation->command beginCommandBufferWithAllocator:operation->allocator];operation->begun=true;
        return operation;
    };
    auto appendNativeOperation=[&](const std::shared_ptr<NativeMetal4Operation> &operation,bool directRecording=false){
        const auto ready=std::uint64_t(nativeTimestamps->operations.size())*2+1,done=ready+1;
        nativeTimestamps->operations.push_back(operation);
        if(directRecording)nativeTimestamps->directRecording=true;
        else{
            encodeSignal(submission,nativeTimestamps->event,ready);
            encodeWait(submission,nativeTimestamps->event,done);
        }
        waitNext=false;
    };
    auto finishNativeOperation=[&](const std::shared_ptr<NativeMetal4Operation> &operation,bool directRecording=false){
        std::vector<id<MTLAllocation>> allocations(modernAllocations.begin(),modernAllocations.end());
        if(!allocations.empty())[operation->residency addAllocations:allocations.data() count:allocations.size()];
        [operation->residency commit];
        [operation->command useResidencySet:operation->residency];
        [operation->command endCommandBuffer];operation->ended=true;
        appendNativeOperation(operation,directRecording);modernAllocations.clear();priorGPU=false;
    };
    auto storeNativeArgument=[&](const void *data,NSUInteger bytes,std::uint64_t &address,id<MTLBuffer> *backing=nullptr){
        address=0;if(backing)*backing=nil;if(!bytes)return true;
        auto allocation=lifetime->transientStorage.allocate(queue_.device,bytes,16);
        if(!allocation.buffer)return false;
        std::memcpy(static_cast<std::byte*>(allocation.buffer.contents)+allocation.offset,data,bytes);
        modernResource(allocation.buffer);address=allocation.buffer.gpuAddress+allocation.offset;
        if(backing)*backing=allocation.buffer;
        return true;
    };
    if(modern){
        if(!context.prepareArgumentTables(queue_.device))return fallbackModern();
        modernOperation=beginNativeOperation(NativeMetal4Operation::Kind::Recording);
        if(!modernOperation)return {SubmissionStatus::MetalFailure,0};
    }
    using ResourceAccess=PreparationContext::ResourceAccess;
    using ResourceAccessTable=PreparationContext::ResourceAccessTable;
    struct EncoderAccesses {
        std::vector<ResourceAccess*> registered;
        ~EncoderAccesses(){clear();}
        ResourceAccess &track(ResourceAccess &access)
        {
            if(!access.reads&&!access.writes)registered.push_back(&access);
            return access;
        }
        void clear()
        {
            for(auto *access:registered)*access={};
            registered.clear();
        }
    };
    struct DirectComputeEncoding {
        id<MTLComputeCommandEncoder> encoder=nil;
        id<MTL4ComputeCommandEncoder> modernEncoder=nil;
        std::shared_ptr<NativeMetal4Operation> operation;
        bool raytracing=false, bufferAliases=false, extendOperation=false,rootBindingValid=false;
        struct PipelineState {
            id<MTLComputePipelineState> state=nil;
            MTLSize group{};
            bool dirty=false;
            void set(id<MTLComputePipelineState> next,MTLSize size)
            {
                if(state==next&&group.width==size.width&&group.height==size.height&&group.depth==size.depth)return;
                state=next;group=size;dirty=true;
            }
        } pipeline;
        std::vector<std::byte> rootValues;
        std::array<std::uint64_t,2> heapAddresses{};
        EncoderAccesses resources;
        ~DirectComputeEncoding(){if(encoder)[encoder endEncoding];if(modernEncoder)[modernEncoder endEncoding];}
    } directCompute;
    auto closeDirectCompute=[&](bool extendOperation=false){
        if(directCompute.modernEncoder){
            const bool retain=extendOperation&&directCompute.extendOperation&&!directCompute.raytracing&&
                directCompute.operation!=modernOperation;
            if(!directCompute.raytracing)
                [directCompute.modernEncoder barrierAfterStages:MTLStageDispatch beforeQueueStages:modernComputeQueueStages
                    visibilityOptions:directCompute.bufferAliases?MTL4VisibilityOptionResourceAlias:resourceVisibility];
            [directCompute.modernEncoder endEncoding];directCompute.modernEncoder=nil;
            directCompute.raytracing=false;
            if(directCompute.operation==modernOperation||retain){priorGPU=true;waitNext=false;}
            else finishNativeOperation(directCompute.operation);
            if(!retain)directCompute.operation.reset();
        }else if(directCompute.encoder){
            [directCompute.encoder updateFence:lifetime->orderingFence];
            [directCompute.encoder endEncoding];directCompute.encoder=nil;
            priorGPU=true;waitNext=false;
        }else if(directCompute.operation){
            if(extendOperation)return;
            finishNativeOperation(directCompute.operation);directCompute.operation.reset();
        }else return;
        directCompute.resources.clear();directCompute.bufferAliases=false;directCompute.extendOperation=false;
        directCompute.rootValues.clear();directCompute.rootBindingValid=false;directCompute.pipeline={};
    };
    auto raytracingEncoder=[&](NSString *label)->id<MTL4ComputeCommandEncoder>{
        if(directCompute.raytracing){
            [directCompute.modernEncoder barrierAfterEncoderStages:raytracingStages beforeEncoderStages:raytracingStages
                visibilityOptions:MTL4VisibilityOptionResourceAlias];
            return directCompute.modernEncoder;
        }
        if(!context.prepareArgumentTable(queue_.device,context.computeTable))return nil;
        directCompute.operation=beginNativeOperation(NativeMetal4Operation::Kind::Compute);
        if(!directCompute.operation)return nil;
        directCompute.modernEncoder=[directCompute.operation->command computeCommandEncoder];
        if(!directCompute.modernEncoder)return nil;
        directCompute.modernEncoder.label=label;
        directCompute.raytracing=true;
        return directCompute.modernEncoder;
    };
    struct DirectRenderEncoding {
        id<MTLRenderCommandEncoder> encoder=nil;
        id<MTL4RenderCommandEncoder> modernEncoder=nil;
        MTLRenderPassDescriptor *pass=nil;
        RenderPassProjection projection{};
        MTLRenderStages stages=static_cast<MTLRenderStages>(0);
        EncoderAccesses resources;
        bool bufferAliases=false;
        struct PipelineState {
            std::uint32_t dirty=0;
            MTLPrimitiveType topology=MTLPrimitiveTypePoint;
            id<MTLDepthStencilState> depthStencil=nil;
            id<MTLRenderPipelineState> pipeline=nil;
            std::uint32_t samples=0;
            std::array<std::uint64_t,6> variants{};
            float blend[4]{};
            std::uint32_t frontStencil=0,backStencil=0;
            float depthBias=0,slopeScale=0,biasClamp=0;
            MTLCullMode cull=MTLCullModeNone;
            MTLDepthClipMode depthClip=MTLDepthClipModeClip;
            MTLWinding winding=MTLWindingClockwise;
            MTLTriangleFillMode fill=MTLTriangleFillModeFill;

            void setPipeline(id<MTLRenderPipelineState> state,std::uint32_t count)
            {
                if(samples!=count)dirty|=0x1fff7;
                if(pipeline!=state||std::any_of(variants.begin(),variants.end(),[](auto v){return v!=0;}))
                    dirty|=0x20;
                if(!(dirty&0x20))return;
                pipeline=state;
                samples=count;
                variants.fill(0);
            }
            void setTopology(MTLPrimitiveType value)
            {
                if(topology!=value){topology=value;dirty|=2;}
            }
            void setDepthStencil(id<MTLDepthStencilState> value)
            {
                if(depthStencil!=value){depthStencil=value;dirty|=0x10;}
            }
            void setCullMode(MTLCullMode value)
            {
                if(cull!=value){cull=value;dirty|=0x400;}
            }
            void setDepthClipMode(MTLDepthClipMode value)
            {
                if(depthClip!=value){depthClip=value;dirty|=0x800;}
            }
            void setWinding(MTLWinding value)
            {
                if(winding!=value){winding=value;dirty|=0x1000;}
            }
            void setFillMode(MTLTriangleFillMode value)
            {
                if(fill!=value){fill=value;dirty|=0x2000;}
            }
            void setBlendColors(const float *value)
            {
                if(std::equal(blend,blend+4,value))return;
                std::copy_n(value,4,blend);
                dirty|=0x40;
            }
            void setDepthBias(float bias,float scale,float clamp)
            {
                if(depthBias==bias&&slopeScale==scale&&biasClamp==clamp)return;
                depthBias=bias;slopeScale=scale;biasClamp=clamp;
                dirty|=0x200;
            }
            void setStencilRefs(std::uint32_t front,std::uint32_t back)
            {
                if(frontStencil==front&&backStencil==back)return;
                frontStencil=front;backStencil=back;
                dirty|=0x80;
            }
        } pipeline;
        MTLLogicalToPhysicalColorAttachmentMap *map=nil;
        ColorAttachmentMap mapping{};
        std::vector<std::byte> rootValues;
        IRRuntimeVertexBuffer vertexBuffers[VertexInputSlots]{};
        std::array<id<MTLBuffer>,2> heaps{};
        std::array<NSUInteger,2> heapOffsets{};
        GraphicsMode mode=GraphicsMode::Vertex;
        RasterCache raster{};
        bool rasterValid=false;
        RasterViewportMode viewportMode=RasterViewportMode::Native;
        bool viewMapped=false;
        ~DirectRenderEncoding(){if(encoder)[encoder endEncoding];if(modernEncoder)[modernEncoder endEncoding];[pass release];[map release];}
    } directRender;
    auto closeDirectRender=[&]{
        if(!directRender.encoder&&!directRender.modernEncoder)return;
        if(directRender.modernEncoder){
            [directRender.modernEncoder barrierAfterStages:modernStages beforeQueueStages:modernRenderQueueStages
                visibilityOptions:directRender.bufferAliases?MTL4VisibilityOptionResourceAlias:resourceVisibility];
            [directRender.modernEncoder endEncoding];directRender.modernEncoder=nil;
        }else{
            [directRender.encoder updateFence:lifetime->orderingFence afterStages:directRender.stages];
            [directRender.encoder endEncoding];directRender.encoder=nil;
        }
        [directRender.pass release];directRender.pass=nil;
        directRender.stages=static_cast<MTLRenderStages>(0);
        directRender.resources.clear();directRender.bufferAliases=false;
        directRender.pipeline={};
        [directRender.map release];directRender.map=nil;
        directRender.rootValues.clear();directRender.rasterValid=false;directRender.viewMapped=false;
        priorGPU=true;waitNext=false;
    };
    struct NativeBlitEncoding {
        id<MTL4ComputeCommandEncoder> receiver=nil;
        std::array<IMP,11> methods{};
        bool copied=false,textureCopy=false;

        void initialize()
        {
            const SEL selectors[]={
                @selector(copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:),
                @selector(copyFromTexture:toTexture:),
                @selector(copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:),
                @selector(copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:),
                @selector(copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:options:),
                @selector(generateMipmapsForTexture:),
                @selector(barrierAfterEncoderStages:beforeEncoderStages:visibilityOptions:),
                @selector(barrierAfterQueueStages:beforeStages:visibilityOptions:),
                @selector(barrierAfterStages:beforeQueueStages:visibilityOptions:),
                @selector(updateFence:afterEncoderStages:),
                @selector(waitForFence:beforeEncoderStages:)
            };
            const auto type=[(id)receiver class];
            for(unsigned i=0;i<methods.size();++i)
                methods[i]=class_getMethodImplementation(type,selectors[i]);
        }

        static const std::array<std::uint8_t,7> &debugOptions()
        {
            static constexpr std::array<std::uint8_t,7> options{1,1,1,0,0,0,1};
            return options;
        }

        void copy(id<MTLBuffer> source,NSUInteger sourceOffset,id<MTLBuffer> destination,NSUInteger destinationOffset,
            NSUInteger bytes)
        {
            using Copy=void(*)(id,SEL,id<MTLBuffer>,NSUInteger,id<MTLBuffer>,NSUInteger,NSUInteger);
            reinterpret_cast<Copy>(methods[0])(receiver,@selector(copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:),
                source,sourceOffset,destination,destinationOffset,bytes);
        }

        ~NativeBlitEncoding(){if(receiver)[receiver endEncoding];}
    } nativeBlit;
    auto closeModernBlit=[&]{
        auto &receiver=nativeBlit.receiver;
        if(!receiver)return;
        [receiver barrierAfterStages:MTLStageBlit beforeQueueStages:modernBlitQueueStages
            visibilityOptions:nativeBlit.textureCopy?MTL4VisibilityOptionResourceAlias:resourceVisibility];
        [receiver endEncoding];receiver=nil;nativeBlit.copied=false;nativeBlit.textureCopy=false;
        priorGPU=true;waitNext=false;
    };
    auto finishModernRecording=[&](bool directRecording=false){
        closeDirectCompute();closeDirectRender();closeModernBlit();
        if(!segmented||modernWork)finishNativeOperation(modernOperation,directRecording);
        else modernAllocations.clear();
        modernOperation.reset();modernWork=false;
        if(nativeTimestamps&&nativeTimestamps->operations.empty())nativeTimestamps.reset();
        modern=false;updateModernStages();
    };
    auto startModernRecording=[&]{
        if(modern)return true;
        if(!context.prepareArgumentTables(queue_.device))return false;
        utilityBatch.finish();closeDirectRender();closeDirectCompute();closeModernBlit();
        if(directBlit.finish())waitNext=true;
        modernOperation=beginNativeOperation(NativeMetal4Operation::Kind::Recording);
        if(!modernOperation)return false;
        modern=true;updateModernStages();
        return true;
    };
    std::unordered_set<NativeGraphicsPipeline *> retainedGraphics;
    const auto &viewIndex = views.index();
    const auto &shaderViewResources = viewIndex.shaderResources;
    auto recordNativeTimestamp=[&](const std::shared_ptr<NativeQueryHeap> &heap,
        std::uint32_t first,std::uint32_t count,id<MTLBuffer> destination,NSUInteger offset){
        if(heap->timestamps.empty()||!heap->timestampChunkEntries||!count||
            first>=heap->count||count>heap->count-first||(!destination&&count!=1))return false;
        auto device=queue_.device;
        const auto totalBytes=std::uint64_t(count)*sizeof(MTL4TimestampHeapEntry);
        if(destination&&(offset>destination.length||totalBytes>destination.length-offset))return false;
        if(!ensureNativeBatch())return false;
        while(count){
            const auto chunk=first/heap->timestampChunkEntries;
            const auto local=first%heap->timestampChunkEntries;
            if(chunk>=heap->timestamps.size())return false;
            const auto nativeHeap=heap->timestamps[chunk];
            if(local>=nativeHeap.count)return false;
            if(modern&&!destination){
                [modernOperation->command writeTimestampIntoHeap:nativeHeap atIndex:local];
                modernWork=true;return true;
            }
            const auto part=static_cast<std::uint32_t>(std::min<std::uint64_t>(count,nativeHeap.count-local));
            auto operation=std::make_shared<NativeMetal4Operation>();
            operation->heap=heap;operation->first=first;operation->count=part;
            if(!operation->acquire(work.inputs->device,destination?NativeMetal4Operation::Residency::Reusable:
                NativeMetal4Operation::Residency::Unused))return false;
            const auto bytes=std::uint64_t(part)*sizeof(MTL4TimestampHeapEntry);
            if(destination){
                if(bytes>device.maxBufferLength)return false;
                // The native counter resolve has its own GPU-address range.
                // Use a genuine aligned Metal allocation, then the ordinary
                // native buffer blit supports all D3D 8-byte destination offsets.
                operation->resolved=[device newBufferWithLength:bytes options:
                    MTLResourceStorageModePrivate];
                if(!operation->resolved)return false;
                [operation->residency addAllocation:operation->resolved];[operation->residency commit];
            }
            [operation->command beginCommandBufferWithAllocator:operation->allocator];operation->begun=true;
            if(destination){
                [operation->command useResidencySet:operation->residency];
                [operation->command resolveCounterHeap:nativeHeap withRange:NSMakeRange(local,part)
                    intoBuffer:MTL4BufferRangeMake(operation->resolved.gpuAddress,bytes) waitFence:nil updateFence:nil];
            }else [operation->command writeTimestampIntoHeap:nativeHeap atIndex:local];
            [operation->command endCommandBuffer];operation->ended=true;
            // No CPU clock or host wait. The classic queue's actual GPU work
            // before this point completes, the Metal4 GPU operation runs, then
            // the classic GPU may execute the next command in the recording.
            appendNativeOperation(operation);
            if(destination){
                if(!encodeBufferCopy(submission,operation->resolved,0,destination,offset,bytes,lifetime->orderingFence,false))return false;
                priorGPU=waitNext=true;
            }
            first+=part;count-=part;offset+=bytes;
        }
        return true;
    };
    RootState computeRoot, graphicsRoot;
    PreparedIndirect capturedPredicate;
    std::shared_ptr<NativeStateObject> raytracingPipeline;
    std::shared_ptr<NativeWorkGraphProgram> graphProgram;
    WorkGraphSetProgramCommand graphBinding{};
    std::shared_ptr<NativeComputePipeline> pipeline;
    std::shared_ptr<NativeGraphicsPipeline> graphicsPipeline;
    struct ActiveVisibility {
        std::shared_ptr<NativeQueryHeap> heap;
        std::uint32_t index,type;
    };
    std::vector<ActiveVisibility> visibility,statistics,streamQueries;
    struct VisibilityScratch {
        id<MTLBuffer> buffer=nil;
        ~VisibilityScratch(){[buffer release];}
    } visibilityScratch,statisticsScratch,streamScratch,streamCaptureScratch;
    RenderState render;
    const BufferResource *heaps[2]{};
    auto &activeResources=context.activeResources;
    bool activeBufferAliases=false,retainedSamplers=false;
    std::unordered_set<std::uint64_t> preparedMapped,dirtyMapped;
    std::unordered_set<ObjectId> pendingAtomicAcquires,atomicAcquired;
    bool pendingAtomicAll=false,atomicAcquiredAll=false;
    auto closeForTextureSync=[&]{
        utilityBatch.finish();
        closeDirectCompute();closeDirectRender();
        if(directBlit.finish())priorGPU=true;
    };
    auto prepareMapped=[&](std::uint64_t id,bool writes){
        const auto found=mappedTextures.find(id);
        if(found==mappedTextures.end())return true;
        if(work.sequence){work.groupFallback=true;return false;}
        if(modern){
            if(!segmented){work.modernFallback=true;return false;}
            finishModernRecording();
        }
        if(preparedMapped.insert(id).second){
            closeForTextureSync();
            if(!encodeMappedTexture(submission,*found->second,true,lifetime->orderingFence,priorGPU))return false;
            lifetime->mappedTextures.push_back(found->second);priorGPU=waitNext=true;
        }
        if(writes)dirtyMapped.insert(id);
        return true;
    };
    std::vector<std::shared_ptr<TextureViewBacking>> preparedCasts,dirtyCasts;
    std::unordered_map<const TextureViewBacking *,std::vector<std::uint8_t>> multisampleSlices;
    auto syncMultisampleSlices=[&](const TextureViewBacking &backing,NSUInteger first,NSUInteger count,bool toOrdinary){
        if(!resolves_->syncMultisample(submission,backing,first,count,toOrdinary,lifetime->orderingFence,priorGPU))return false;
        priorGPU=waitNext=true;return true;
    };
    auto retainViewBacking=[&](const std::shared_ptr<TextureViewBacking> &backing,bool writes){
        if(std::find(preparedCasts.begin(),preparedCasts.end(),backing)==preparedCasts.end()){
            preparedCasts.push_back(backing);
            if(std::find(lifetime->viewBackings.begin(),lifetime->viewBackings.end(),backing)==lifetime->viewBackings.end())
                lifetime->viewBackings.push_back(backing);
        }
        if(writes&&std::find(dirtyCasts.begin(),dirtyCasts.end(),backing)==dirtyCasts.end())dirtyCasts.push_back(backing);
    };
    auto prepareViewBacking=[&](const NativeView &view,bool writes,bool rasterAttachments=false){
        const auto &backing=view.backing;
        if(!backing)return true;
        if(work.sequence){work.groupFallback=true;return false;}
        if(modern){
            if(!segmented){work.modernFallback=true;return false;}
            finishModernRecording();
        }
        if(backing->base.sampleCount>1){
            auto &slices=multisampleSlices[backing.get()];
            if(slices.empty())slices.resize(backing->base.arrayLength,0);
            const auto first=std::size_t(view.description.firstSlice);
            if(first>=slices.size())return false;
            const auto end=first+std::min<std::size_t>(view.description.sliceCount,slices.size()-first);
            auto excluded=[&](std::size_t layer){
                if(!rasterAttachments||!graphicsPipeline)return false;
                for(unsigned i=0;i<std::min(render.colorCount,graphicsPipeline->description.colorCount);++i){
                    const auto *attachment=render.colors[i];
                    if(attachment&&attachment->description.resource==backing->resource&&
                        layer>=attachment->description.firstSlice&&layer-attachment->description.firstSlice<attachment->renderLayers)return true;
                }
                return false;
            };
            bool used=false;
            for(auto slice=first;slice<end;){
                if(excluded(slice)){++slice;continue;}
                used=true;
                if(slices[slice]){
                    if(writes)slices[slice]=2;
                    ++slice;continue;
                }
                auto last=slice+1;
                while(last<end&&!slices[last]&&!excluded(last))++last;
                closeForTextureSync();
                if(!syncMultisampleSlices(*backing,slice,last-slice,true))return false;
                std::fill(slices.begin()+slice,slices.begin()+last,writes?2:1);
                slice=last;
            }
            if(used)retainViewBacking(backing,writes);
            return true;
        }
        if(backing->volumeDepth)for(const auto &other:preparedCasts){
            if(other==backing||!other->volumeDepth||other->resource!=backing->resource||other->mip!=backing->mip)continue;
            if(backing->slice<other->slice+other->volumeDepth&&other->slice<backing->slice+backing->volumeDepth&&
                (writes||std::find(dirtyCasts.begin(),dirtyCasts.end(),other)!=dirtyCasts.end()))return false;
        }
        if(std::find(preparedCasts.begin(),preparedCasts.end(),backing)==preparedCasts.end()){
            closeForTextureSync();
            if(!encodeTextureViewSync(submission,*backing,true,lifetime->orderingFence,priorGPU))return false;
            priorGPU=waitNext=true;
        }
        retainViewBacking(backing,writes);
        return true;
    };
    auto flushViewBackings=[&]{
        if(!dirtyCasts.empty())closeForTextureSync();
        for(const auto &backing:dirtyCasts){
            if(backing->base.sampleCount>1){
                const auto &slices=multisampleSlices.at(backing.get());
                for(std::size_t i=0;i<slices.size();){
                    if(slices[i]!=2){++i;continue;}
                    auto end=i+1;
                    while(end<slices.size()&&slices[end]==2)++end;
                    if(!syncMultisampleSlices(*backing,i,end-i,false))return false;
                    i=end;
                }
                continue;
            }
            if(!encodeTextureViewSync(submission,*backing,false,lifetime->orderingFence,priorGPU))return false;
            priorGPU=waitNext=true;
        }
        preparedCasts.clear();dirtyCasts.clear();multisampleSlices.clear();return true;
    };
    auto addShaderAccess=[&](id<MTLResource> resource,bool writes,std::uint32_t visibility,ResourceAccessTable::Position *position=nullptr){
        if(!resource)return;
        const auto stage=1u<<(visibility<=D3D12_SHADER_VISIBILITY_MESH?visibility:D3D12_SHADER_VISIBILITY_ALL);
        auto &access=position?activeResources.access(resource,*position):activeResources[resource];
        access.reads|=stage;
        if(writes)access.writes|=stage;
    };
    const auto &trackedShaderViews = viewIndex.shaderRecords;
    const auto &sparseResidencyAddresses=work.inputs->sparseTable->residencyAddresses;
    struct ShaderRangeBinding {
        struct Resource {
            id<MTLResource> native;
            ResourceAccessTable::Position *position;
            bool writes;
        };
        std::vector<Resource> resources;
        std::vector<const NativeView*> staged;
        bool bufferAliases=false;
    };
    using ShaderViewRange=std::tuple<std::uint32_t,std::uint32_t,std::uint32_t,std::uint64_t>;
    struct BoundShaderRange {
        const BufferResource *heap=nullptr;
        ShaderViewRange key{};
        ShaderRangeBinding binding;
    };
    std::vector<BoundShaderRange> boundShaderRanges;
    std::map<const BufferResource*,std::map<ShaderViewRange,ShaderRangeBinding>> shaderViewRanges;
    std::array<BufferAddressIndex::ResolvedPoint,4> constantBufferSpans{};
    std::size_t nextConstantBufferSpan=0;
    auto &shaderRangeGeneration=context.shaderRangeGeneration;
    auto scanShaderRange=[&](const BufferResource &heap,std::uint32_t first,std::uint32_t count,
        std::uint32_t type,ShaderRangeBinding &binding,std::uint64_t mask=UINT64_MAX){
        if(!count||first>=heap.descriptorCount||count>heap.descriptorCount-first)return false;
        if(heap.native.storageMode!=MTLStorageModeShared||!heap.native.contents)return false;
        const auto *base=static_cast<const std::byte *>(heap.native.contents)+heap.baseOffset+std::uint64_t(first)*24;
        if(++shaderRangeGeneration==0){
            for(auto &entry:activeResources.positions)entry.second.rangeGeneration=0;
            shaderRangeGeneration=1;
        }
        std::unordered_set<const NativeView*> seen;
        auto add=[&](ResourceAccessTable::Position *position,bool writes){
            if(!position)return;
            if(position->rangeGeneration==shaderRangeGeneration){
                binding.resources[position->rangeIndex].writes|=writes;
            }else{
                const auto index=binding.resources.size();
                binding.resources.push_back({position->native,position,writes});
                position->rangeGeneration=shaderRangeGeneration;position->rangeIndex=index;
            }
        };
        const auto &sparseTable=heap.descriptorSparseTable;
        if(sparseTable)add(activeResources.resolve(sparseTable->native),false);
        auto nextDescriptor=[&](std::uint32_t next){
            if(mask==UINT64_MAX)return next;
            if(!mask)return count;
            const auto slot=static_cast<std::uint32_t>(__builtin_ctzll(mask));
            mask&=mask-1;
            return slot;
        };
        if(type==D3D12_DESCRIPTOR_RANGE_TYPE_CBV){
            ResourceAccessTable::Position *previous=nullptr;
            for(auto i=nextDescriptor(0);i<count;i=nextDescriptor(i+1)){
                std::uint64_t record[3]{};
                std::memcpy(record,base+std::uint64_t(i)*24,sizeof(record[0]));
                const auto address=record[0];
                if(!address)continue;
                auto *cached=context.descriptorBinding(record,type);
                if(cached&&cached->generation==context.descriptorGeneration&&cached->type==type&&
                    cached->record[0]==address){
                    if(cached->buffer!=previous)add(cached->buffer,false);
                    previous=cached->buffer;
                    continue;
                }
                const BufferResource *resource=nullptr;
                for(const auto &span:constantBufferSpans){
                    if(address>=span.begin&&address<span.end){resource=span.resource;break;}
                }
                if(!resource){
                    NSUInteger offset=0;
                    BufferAddressIndex::ResolvedPoint span{};
                    resource=addresses.resolve(address,1,offset,0,&span);
                    if(span.resource){
                        constantBufferSpans[nextConstantBufferSpan]=span;
                        nextConstantBufferSpan=(nextConstantBufferSpan+1)%constantBufferSpans.size();
                    }
                }
                if(!resource)continue;
                if(!previous||previous->native!=resource->native){
                    previous=activeResources.resolve(resource->native);
                    add(previous,false);
                }
                if(cached){
                    cached->record[0]=address;cached->type=type;cached->buffer=previous;
                    cached->generation=context.descriptorGeneration;
                }
            }
            return true;
        }
        const auto *sparseRecords=sparseTable&&sparseTable->writable?sparseTable->records():nullptr;
        std::uint64_t previous[3]{};
        bool hasPrevious=false;
        std::uint64_t previousSparseAddress=0;
        for(auto i=nextDescriptor(0);i<count;i=nextDescriptor(i+1)){
            std::uint64_t record[3];std::memcpy(record,base+std::uint64_t(i)*24,sizeof(record));
            if(sparseRecords&&!sparseResidencyAddresses.empty()){
                const auto *companion=sparseRecords+std::uint64_t(first+i)*24;
                std::uint64_t address=0;std::memcpy(&address,companion,sizeof(address));
                if(address&&address!=previousSparseAddress){
                    const auto resource=sparseResidencyAddresses.find(address);
                    if(resource!=sparseResidencyAddresses.end())add(activeResources.resolve(resource->second),false);
                }
                previousSparseAddress=address;
            }
            if(hasPrevious&&!std::memcmp(previous,record,sizeof(record)))continue;
            std::memcpy(previous,record,sizeof(record));hasPrevious=true;
            if(!record[0]&&!record[1])continue;
            auto *cached=context.descriptorBinding(record,type);
            const auto applyView=[&](const PreparationContext::DescriptorBinding::View &entry){
                if(entry.staged&&!seen.insert(entry.view).second)return;
                add(entry.texture,entry.writes);
                add(entry.resource,entry.writes);
                add(entry.counter,entry.writes);
                binding.bufferAliases|=entry.bufferAlias;
                if(entry.staged)binding.staged.push_back(entry.view);
            };
            if(cached&&cached->generation==context.descriptorGeneration&&cached->type==type&&
                !std::memcmp(cached->record.data(),record,sizeof(record))){
                for(std::uint32_t j=0;j<cached->count;++j)applyView(cached->views[j]);
                add(cached->buffer,cached->bufferWrites);
                binding.bufferAliases|=cached->bufferAlias;
                continue;
            }
            if(cached){cached->generation=0;cached->count=0;}
            bool matched=false,matchedWrites=false,cacheable=cached!=nullptr;
            if(record[1]){
                const auto candidates=trackedShaderViews.find(record[1]);
                if(candidates!=trackedShaderViews.end())for(const auto *view:candidates->second){
                    const bool writes=view->description.kind==ViewKind::UnorderedAccess;
                    if(type!=UINT32_MAX&&type!=(writes?D3D12_DESCRIPTOR_RANGE_TYPE_UAV:D3D12_DESCRIPTOR_RANGE_TYPE_SRV))continue;
                    if(std::memcmp(record,view->record,sizeof(record)))continue;
                    matched=true;matchedWrites|=writes;
                    const auto resource=buffers.find(view->description.resource);
                    const auto counter=buffers.find(view->description.counter);
                    const PreparationContext::DescriptorBinding::View entry{view,activeResources.resolve(view->texture),
                        resource==buffers.end()?nullptr:activeResources.resolve(resource->second.native),
                        counter==buffers.end()?nullptr:activeResources.resolve(counter->second.native),writes,
                        bool(view->backing)||mappedTextures.count(view->description.resource)!=0,resource!=buffers.end()};
                    applyView(entry);
                    if(cacheable){
                        if(cached->count<cached->views.size())cached->views[cached->count++]=entry;
                        else cacheable=false;
                    }
                }
            }
            ResourceAccessTable::Position *resource=nullptr;
            const bool writes=type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV||
                (type==UINT32_MAX&&(!matched||matchedWrites));
            bool alias=false;
            if(record[0]){
                NSUInteger offset=0;
                if(const auto *resolved=addresses.resolve(record[0],1,offset)){
                    resource=activeResources.resolve(resolved->native);
                    alias=record[1]!=0;
                    add(resource,writes);
                    binding.bufferAliases|=alias;
                }
            }
            if(cacheable){
                std::memcpy(cached->record.data(),record,sizeof(record));
                cached->type=type;cached->buffer=resource;cached->bufferWrites=writes;cached->bufferAlias=alias;
                cached->generation=context.descriptorGeneration;
            }
        }
        return true;
    };
    auto resolveShaderRange=[&](const BufferResource &heap,std::uint32_t first,std::uint32_t count,
        std::uint32_t type,std::uint64_t mask,std::uint32_t slot)->const ShaderRangeBinding *{
        const ShaderViewRange key{first,count,type,mask};
        if(mask!=UINT64_MAX){
            if(slot>=boundShaderRanges.size())boundShaderRanges.resize(std::size_t(slot)+1);
            auto &bound=boundShaderRanges[slot];
            if(bound.heap!=&heap||bound.key!=key){
                bound.binding.resources.clear();
                bound.binding.staged.clear();
                bound.binding.bufferAliases=false;
                if(!scanShaderRange(heap,first,count,type,bound.binding,mask))return nullptr;
                bound.heap=&heap;
                bound.key=key;
            }
            return &bound.binding;
        }
        auto &ranges=shaderViewRanges[&heap];
        auto found=ranges.find(key);
        if(found==ranges.end()){
            ShaderRangeBinding binding;
            constexpr std::uint32_t blockSize=4096;
            if(count<=blockSize){
                if(!scanShaderRange(heap,first,count,type,binding))return nullptr;
            }else{
                std::unordered_map<id<MTLResource>,std::size_t> resources;
                std::unordered_set<const NativeView*> seen;
                for(std::uint32_t offset=first,remaining=count;remaining;){
                    const auto part=std::min(remaining,blockSize-offset%blockSize);
                    const ShaderViewRange blockKey{offset,part,type,UINT64_MAX};
                    auto block=ranges.find(blockKey);
                    if(block==ranges.end()){
                        ShaderRangeBinding collected;
                        if(!scanShaderRange(heap,offset,part,type,collected))return nullptr;
                        block=ranges.emplace(blockKey,std::move(collected)).first;
                    }
                    binding.bufferAliases|=block->second.bufferAliases;
                    for(const auto &entry:block->second.resources){
                        const auto inserted=resources.emplace(entry.native,binding.resources.size());
                        if(inserted.second)binding.resources.push_back(entry);
                        else binding.resources[inserted.first->second].writes|=entry.writes;
                    }
                    for(const auto *view:block->second.staged)
                        if(seen.insert(view).second)binding.staged.push_back(view);
                    offset+=part;remaining-=part;
                }
            }
            found=ranges.emplace(key,std::move(binding)).first;
        }
        return &found->second;
    };
    auto prepareShaderRange=[&](const BufferResource &heap,std::uint32_t first,std::uint32_t count,
        std::uint32_t type,std::uint32_t visibility,bool rasterAttachments=false,std::uint64_t mask=UINT64_MAX,std::uint32_t slot=0){
        if(!count||first>=heap.descriptorCount||count>heap.descriptorCount-first)return !count;
        const auto *binding=resolveShaderRange(heap,first,count,type,mask,slot);
        if(!binding)return false;
        activeBufferAliases|=binding->bufferAliases;
        for(const auto &entry:binding->resources)addShaderAccess(entry.native,entry.writes,visibility,entry.position);
        for(const auto *view:binding->staged){
            const bool writes=view->description.kind==ViewKind::UnorderedAccess;
            if(!prepareMapped(view->description.resource,writes)||!prepareViewBacking(*view,writes,rasterAttachments))return false;
        }
        return true;
    };
    std::map<const BufferResource*,std::unordered_map<std::uint64_t,NativeTransientStorage::Allocation>> metadataRecords;
    auto prepareShaderViews=[&](RootState &root,const NativeRootSignature &signature,const BufferResource *const (&shaderHeaps)[2],
        bool atomic64=false,const NativeGraphicsPipeline *graphics=nullptr){
        activeResources.clear();activeBufferAliases=false;
        const auto *usage=graphics&&graphics->root.get()==&signature&&!graphics->descriptorUsage.empty()?
            graphics->descriptorUsage.data():nullptr;
        if(atomic64){
            const auto lock=signature.atomic64Lock;
            if(!lock||signature.atomic64LockOffset>root.values.size()||sizeof(std::uint64_t)>root.values.size()-signature.atomic64LockOffset)return false;
            const auto address=lock.gpuAddress;
            std::memcpy(root.values.data()+signature.atomic64LockOffset,&address,sizeof(address));
            addShaderAccess(lock,true,D3D12_SHADER_VISIBILITY_ALL);
        }
        if(signature.borderFlagOffset!=UINT32_MAX){
            if(signature.borderFlagOffset>root.values.size()||sizeof(std::uint32_t)>root.values.size()-signature.borderFlagOffset)return false;
            std::uint32_t active=0;
            const auto *samplers=shaderHeaps[1];
            if(samplers&&samplerBorderMetadataStride(samplers->descriptorMetadataStride)&&samplers->native.contents){
                const auto offset=std::uint64_t(samplers->descriptorCount)*(24+samplers->descriptorMetadataStride);
                const auto *header=reinterpret_cast<const std::uint32_t *>(static_cast<const std::byte *>(samplers->native.contents)+samplers->baseOffset+offset);
                active=__atomic_load_n(header,__ATOMIC_ACQUIRE)!=0;
                if((signature.descriptorMetadata&DescriptorMetadataPackedBorder)&&samplers->descriptorPackedBorder&&viewIndex.packedBorderViews)
                    active|=__atomic_load_n(header+1,__ATOMIC_ACQUIRE)!=0;
                if((signature.descriptorMetadata&DescriptorMetadataPointMipReduction)&&samplers->descriptorPointReduction&&
                    __atomic_load_n(header+2,__ATOMIC_ACQUIRE))active|=4u;
            }
            if((signature.descriptorMetadata&DescriptorMetadataPackedStaticBorder)&&viewIndex.packedBorderViews)active|=2u;
            std::memcpy(root.values.data()+signature.borderFlagOffset,&active,sizeof(active));
            if((signature.descriptorMetadata&DescriptorMetadataUnclampedViews)&&
                (signature.flags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)){
                if(2*sizeof(std::uint32_t)>root.values.size()-signature.borderFlagOffset)return false;
                std::uint32_t aliasBase=0;
                if(const auto *views=shaderHeaps[0];views&&views->descriptorUnclampedViews){
                    const auto index=unclampedViewOffset(views->descriptorCount,views->descriptorMetadataStride,!views->descriptorDeferredMetadata)/24;
                    if(index>UINT32_MAX)return false;
                    aliasBase=static_cast<std::uint32_t>(index);
                }
                std::memcpy(root.values.data()+signature.borderFlagOffset+sizeof(active),&aliasBase,sizeof(aliasBase));
            }
        }
        const auto *heap=shaderHeaps[0];
        if(heap&&(signature.flags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED))
            if(!prepareShaderRange(*heap,0,heap->descriptorCount,UINT32_MAX,D3D12_SHADER_VISIBILITY_ALL,&root==&graphicsRoot))return false;
        for(const auto &mapping:signature.metadataArguments){
            const auto &target=signature.arguments[mapping.target];
            if(mapping.source<signature.publicArgumentCount&&signature.arguments[mapping.source].type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE){
                const auto &source=signature.arguments[mapping.source];
                if(source.offset>root.values.size()||8>root.values.size()-source.offset||
                    target.offset>root.values.size()||8>root.values.size()-target.offset)return false;
                std::uint64_t address=0;std::memcpy(&address,root.values.data()+source.offset,sizeof(address));
                NSUInteger offset=0;
                const auto *buffer=addresses.resolve(address,1,offset);
                const bool hasSparse=buffer&&buffer->sparseResidency&&buffer->sparseResidency->native;
                const std::uint64_t value=target.type==D3D12_ROOT_PARAMETER_TYPE_SRV?
                    (hasSparse?buffer->sparseResidency->native.gpuAddress:0):
                    (hasSparse?offset-buffer->baseOffset:UINT64_MAX);
                std::memcpy(root.values.data()+target.offset,&value,sizeof(value));
                if(hasSparse&&target.type==D3D12_ROOT_PARAMETER_TYPE_SRV)addShaderAccess(buffer->sparseResidency->native,false,target.visibility);
                continue;
            }
            const auto *metadataHeap=RootState::metadataHeap(signature,mapping,shaderHeaps);
            if(metadataHeap&&metadataHeap->descriptorMetadataStride){
                addShaderAccess(metadataHeap->native,false,target.visibility);
                if(metadataHeap->descriptorDeferredMetadata&&!mapping.unclampedView&&
                    signature.ranges[target.firstRange].registerSpace==descriptorMetadataSpace){
                    const auto offset=root.metadataOffset(signature,mapping,*metadataHeap);
                    std::uint64_t address=0;
                    if(offset!=UINT64_MAX){
                        auto &cached=metadataRecords[metadataHeap][offset];
                        if(!cached.buffer){
                            const auto &baseRecord=metadataHeap->descriptorMetadataRecord;
                            const auto delta=offset/24*metadataHeap->descriptorMetadataStride;
                            const std::uint64_t record[]={baseRecord[0]+delta,baseRecord[1],baseRecord[2]-delta};
                            cached=lifetime->transientStorage.allocate(queue_.device,sizeof(record),16);
                            if(!cached.buffer)return false;
                            std::memcpy(static_cast<std::byte *>(cached.buffer.contents)+cached.offset,record,sizeof(record));
                        }
                        addShaderAccess(cached.buffer,false,target.visibility);
                        address=cached.buffer.gpuAddress+cached.offset;
                    }
                    std::memcpy(root.values.data()+target.offset,&address,sizeof(address));
                }
            }
        }
        for(std::size_t index=0;index<signature.publicArgumentCount;++index){
            const auto &arg=signature.arguments[index];
            if(arg.type==D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)continue;
            if(arg.offset>root.values.size()||sizeof(std::uint64_t)>root.values.size()-arg.offset)return false;
            std::uint64_t address=0;std::memcpy(&address,root.values.data()+arg.offset,sizeof(address));
            if(!address)continue;
            if(arg.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE){
                NSUInteger offset=0;
                if(const auto *resource=addresses.resolve(address,1,offset))
                    addShaderAccess(resource->native,arg.type==D3D12_ROOT_PARAMETER_TYPE_UAV,arg.visibility);
                else
                    std::memset(root.values.data()+arg.offset,0,sizeof(address));
                continue;
            }
            if(!heap||!arg.rangeCount||signature.ranges[arg.firstRange].type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)continue;
            const auto tableOffset=RootState::tableOffset(*heap,address);
            if(tableOffset==UINT64_MAX)return false;
            const auto tableStart=tableOffset/24;
            std::uint64_t next=0;
            for(std::uint32_t i=0;i<arg.rangeCount;++i){
                const auto &range=signature.ranges[arg.firstRange+i];
                const auto offset=range.offset==UINT32_MAX?next:range.offset;
                next=range.count==UINT32_MAX||offset>UINT64_MAX-range.count?UINT64_MAX:offset+range.count;
                if(range.type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)continue;
                if(offset>=heap->descriptorCount-tableStart)continue;
                const auto first=static_cast<std::uint32_t>(tableStart+offset);
                const auto active=usage?usage[arg.firstRange+i]:NativeGraphicsPipeline::DescriptorUsage{range.count,UINT64_MAX};
                const auto count=std::min(active.count,heap->descriptorCount-first);
                if(!prepareShaderRange(*heap,first,count,range.type,arg.visibility,&root==&graphicsRoot,active.mask,arg.firstRange+i))return false;
            }
        }
        for(const auto &backing:preparedCasts){
            if(!backing->volumeDepth)continue;
            id<MTLTexture> base=backing->base;
            while(base.parentTexture)base=base.parentTexture;
            const bool stagedWrites=std::find(dirtyCasts.begin(),dirtyCasts.end(),backing)!=dirtyCasts.end();
            for(const auto &entry:activeResources){
                if(![entry.native respondsToSelector:@selector(parentTexture)])continue;
                id<MTLTexture> texture=(id<MTLTexture>)entry.native;
                if(texture==backing->ordinary)continue;
                NSUInteger firstLevel=0,levelCount=texture.mipmapLevelCount;
                while(texture.parentTexture){
                    firstLevel+=texture.parentRelativeLevel;texture=texture.parentTexture;
                }
                if(texture==base&&backing->mip>=firstLevel&&backing->mip-firstLevel<levelCount&&
                    (stagedWrites||entry.access.writes))return false;
            }
        }
        return true;
    };
    std::vector<SparseRootRange> sparseRootRanges;
    if(!sparse.empty()){
        for(const auto &entry:buffers){
            const auto &resource=entry.second;
            if(!resource.sparseResidency||!resource.sparseResidency->native||!resource.length)continue;
            const auto address=resource.native.gpuAddress+resource.baseOffset;
            sparseRootRanges.push_back({address,address+resource.length,resource.sparseResidency->native.gpuAddress});
        }
        std::sort(sparseRootRanges.begin(),sparseRootRanges.end(),[](const auto &a,const auto &b){return a.base<b.base;});
    }
    auto addIndirectAddressAccesses=[&](const std::vector<IndirectArgument> &arguments,const NativeRootSignature &signature){
        std::uint32_t readStages=0,writeStages=0;
        for(const auto &argument:arguments){
            if(argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW||argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW)
                readStages|=1u<<D3D12_SHADER_VISIBILITY_VERTEX;
            else if(argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW||
                argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW||argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW){
                if(argument.index>=signature.arguments.size())continue;
                const auto visibility=signature.arguments[argument.index].visibility;
                const auto bit=1u<<(visibility<=D3D12_SHADER_VISIBILITY_MESH?visibility:D3D12_SHADER_VISIBILITY_ALL);
                readStages|=bit;
                if(argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW)writeStages|=bit;
            }
        }
        if(readStages)for(const auto &entry:buffers){
            if(!entry.second.native||entry.second.transportAnchor)continue;
            auto &access=activeResources[entry.second.native];
            access.reads|=readStages;access.writes|=writeStages;
            if((signature.descriptorMetadata&DescriptorMetadataSparse)&&entry.second.sparseResidency)
                activeResources[entry.second.sparseResidency->native].reads|=readStages;
        }
    };
    auto addAccelerationStructureAccesses=[&]{
        const auto use=[&](id<MTLResource> resource){addShaderAccess(resource,false,D3D12_SHADER_VISIBILITY_ALL);};
        for(const auto &[id,buffer]:buffers)if(buffer.accelerationStructures&&!buffer.transportAnchor){
            if(buffer.accelerationStructures->hasStructures()){
                use(buffer.native);buffer.accelerationStructures->useStructures(use);
            }
        }
        use(work.inputs->device->nullRaytracingAccelerationStructure());
    };
    auto nativeStages=[](std::uint32_t visibility,MTLRenderStages firstStages){
        if(visibility&(1u<<D3D12_SHADER_VISIBILITY_ALL))return static_cast<std::uint32_t>(firstStages|MTLRenderStageFragment);
        std::uint32_t stages=0;
        if(visibility&(1u<<D3D12_SHADER_VISIBILITY_PIXEL))stages|=MTLRenderStageFragment;
        if(visibility&~(1u<<D3D12_SHADER_VISIBILITY_PIXEL))stages|=firstStages;
        return stages;
    };
    auto registerComputeAccesses=[&](id<MTLComputeCommandEncoder> encoder,bool continuing){
        if(!continuing)directCompute.resources.clear();
        std::vector<id<MTLResource>> reads,writes;
        for(const auto &entry:activeResources){
            auto &registered=directCompute.resources.track(entry.position->compute);
            if(entry.access.writes&&!registered.writes){writes.push_back(entry.native);registered.reads=registered.writes=1;}
            else if(entry.access.reads&&!registered.reads){reads.push_back(entry.native);registered.reads=1;}
        }
        if(!reads.empty())[encoder useResources:reads.data() count:reads.size() usage:MTLResourceUsageRead];
        if(!writes.empty())[encoder useResources:writes.data() count:writes.size() usage:MTLResourceUsageRead|MTLResourceUsageWrite];
    };
    auto registerRenderAccesses=[&](id<MTLRenderCommandEncoder> encoder,MTLRenderStages firstStages){
        std::map<std::uint32_t,std::vector<id<MTLResource>>> reads,writes;
        for(const auto &entry:activeResources){
            auto &registered=directRender.resources.track(entry.position->render);
            const auto writeStages=nativeStages(entry.access.writes,firstStages)&~registered.writes;
            const auto readStages=nativeStages(entry.access.reads,firstStages)&~registered.reads&~writeStages;
            if(writeStages){writes[writeStages].push_back(entry.native);registered.writes|=writeStages;registered.reads|=writeStages;}
            if(readStages){reads[readStages].push_back(entry.native);registered.reads|=readStages;}
        }
        for(const auto &entry:reads)[encoder useResources:entry.second.data() count:entry.second.size()
            usage:MTLResourceUsageRead stages:static_cast<MTLRenderStages>(entry.first)];
        for(const auto &entry:writes)[encoder useResources:entry.second.data() count:entry.second.size()
            usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:static_cast<MTLRenderStages>(entry.first)];
    };
    auto retainSamplers=[&]{
        if(retainedSamplers)return;
        lifetime->samplers.reserve(samplers.size());
        for(const auto &entry:samplers){lifetime->samplers.push_back(entry.second);[entry.second retain];}
        retainedSamplers=true;
    };
    auto prepareRayRecordProjection=[&](const BufferResource *const (&rayHeaps)[2],
        std::vector<RayRecordLayout> &layouts,std::vector<RayRecordMetadataMapping> &mappings,
        std::uint32_t &expandedBytes,std::uint32_t &deferredCount){
        std::vector<NativeStateObject::ShaderRecordLayout> records;
        raytracingPipeline->shaderRecordLayouts(records);
        const auto key=[](const ShaderIdentifierWire &id){return std::array<std::uint64_t,4>{id.intersection,id.shader,id.localSamplers,id.reserved};};
        std::sort(records.begin(),records.end(),[&](const auto &a,const auto &b){return key(a.identifier)<key(b.identifier);});
        for(std::size_t i=0;i<records.size();){
            const auto &first=records[i];
            auto projection=first.projected;
            auto next=i+1;
            while(next<records.size()&&key(records[next].identifier)==key(first.identifier)){
                if(records[next].original!=first.original&&(!records[next].original||!first.original||
                    records[next].original->cacheKey!=first.original->cacheKey))return false;
                if(records[next].projected){
                    if(projection&&projection->cacheKey!=records[next].projected->cacheKey)return false;
                    projection=records[next].projected;
                }
                ++next;
            }
            const auto publicBytes=std::uint32_t(sizeof(ShaderIdentifierWire))+(first.original?first.original->recordArgumentBytes:0u);
            if(publicBytes>4096||mappings.size()>UINT32_MAX)return false;
            RayRecordLayout layout{first.identifier,publicBytes,static_cast<std::uint32_t>(mappings.size()),0,0};
            if(projection){
                if(!first.original||projection->publicArgumentCount!=first.original->arguments.size()||
                    projection->recordArgumentBytes>4064||projection->metadataArguments.size()>UINT32_MAX-mappings.size())return false;
                const auto nativeBytes=std::uint32_t(sizeof(ShaderIdentifierWire))+projection->recordArgumentBytes;
                expandedBytes=std::max(expandedBytes,nativeBytes);
                std::uint32_t deferred=0;
                for(const auto &mapping:projection->metadataArguments){
                    if(mapping.source>=projection->publicArgumentCount||mapping.target>=projection->arguments.size())return false;
                    const auto &source=projection->arguments[mapping.source],&target=projection->arguments[mapping.target];
                    if(source.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE||target.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE||
                        source.bytes!=8||target.bytes!=8||(source.offset&7)||(target.offset&7)||
                        source.offset>first.original->recordArgumentBytes||8>first.original->recordArgumentBytes-source.offset||
                        target.offset>projection->recordArgumentBytes||8>projection->recordArgumentBytes-target.offset||
                        target.offset<first.original->recordArgumentBytes||target.firstRange>=projection->ranges.size())return false;
                    RayRecordMetadataMapping entry{std::uint32_t(sizeof(ShaderIdentifierWire))+source.offset,
                        std::uint32_t(sizeof(ShaderIdentifierWire))+target.offset,0,0,0,0,0,UINT32_MAX,0};
                    const auto *heap=RootState::metadataHeap(*projection,mapping,rayHeaps);
                    if(heap&&heap->descriptorMetadataStride){
                        const auto base=heap->native.gpuAddress+heap->baseOffset;
                        const auto count=std::uint64_t(heap->descriptorCount);
                        if(!base||count*24>heap->length)return false;
                        entry.descriptorBase=base;entry.descriptorCount=heap->descriptorCount;
                        entry.metadataStride=heap->descriptorMetadataStride;
                        if(heap->descriptorDeferredMetadata&&projection->ranges[target.firstRange].registerSpace==descriptorMetadataSpace){
                            const auto &record=heap->descriptorMetadataRecord;
                            if(record[1]||record[0]<base||record[0]-base>heap->length||
                                record[2]>heap->length-(record[0]-base)||count*entry.metadataStride>record[2])return false;
                            entry.metadataBase=record[0];entry.metadataSize=record[2];entry.deferredIndex=deferred++;
                        }else{
                            entry.metadataBase=RootState::metadataAddressBase(*projection,mapping,*heap);
                            if(entry.metadataBase&&(entry.metadataBase<base||entry.metadataBase-base>heap->length||
                                count*24>heap->length-(entry.metadataBase-base)))return false;
                        }
                    }
                    mappings.push_back(entry);
                }
                deferredCount=std::max(deferredCount,deferred);
                layout.mappingCount=static_cast<std::uint32_t>(mappings.size())-layout.firstMapping;
            }
            layouts.push_back(layout);i=next;
        }
        return true;
    };
    std::function<bool()> finishArgumentPhase;
    auto encodeRayDispatch=[&](const RaytracingDispatchCommand *direct,const ExecuteIndirectCommand *command,
        const std::vector<IndirectArgument> *indirectArguments,const BufferResource *input,const BufferResource *counter)->SubmissionStatus {
        if(!raytracingPipeline||!raytracingPipeline->state||!raytracingPipeline->visibleTable)
            return SubmissionStatus::InvalidResource;
        if(!statistics.empty())return SubmissionStatus::UnsupportedCommand;
        if(command||capturedPredicate.buffer)closeDirectCompute();
        IRDispatchRaysArgument rays{};
        std::array<id<MTLBuffer>,4> shaderBuffers{};
        static_assert(sizeof(IRDispatchRaysDescriptor)==104&&sizeof(IRDispatchRaysArgument)==152);
        if(direct){
            if(direct->reserved)return SubmissionStatus::InvalidRecording;
            if(!direct->width||!direct->height||!direct->depth)return SubmissionStatus::Submitted;
            const auto plane=std::uint64_t(direct->width)*direct->height;
            if(plane>D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS||
                direct->depth>D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS/plane)
                return SubmissionStatus::Submitted;
            const auto range=[&](std::uint64_t address,std::uint64_t bytes,id<MTLBuffer> &native){
                if(!bytes)return true;
                NSUInteger offset=0;const auto *buffer=addresses.resolve(address,bytes,offset);
                if(!buffer)return false;
                native=buffer->native;return true;
            };
            if(direct->rayGenerationBytes<sizeof(ShaderIdentifierWire)||
                !range(direct->rayGeneration,direct->rayGenerationBytes,shaderBuffers[0])||
                !range(direct->miss.address,direct->miss.bytes,shaderBuffers[1])||
                !range(direct->hit.address,direct->hit.bytes,shaderBuffers[2])||
                !range(direct->callable.address,direct->callable.bytes,shaderBuffers[3]))return SubmissionStatus::InvalidResource;
            rays.DispatchRaysDesc.RayGenerationShaderRecord={direct->rayGeneration,direct->rayGenerationBytes};
            const auto shaderTable=[](const RaytracingShaderTableWire &table){
                return IRVirtualAddressRangeAndStride{table.address,table.bytes,table.stride};
            };
            rays.DispatchRaysDesc.MissShaderTable=shaderTable(direct->miss);
            rays.DispatchRaysDesc.HitGroupTable=shaderTable(direct->hit);
            rays.DispatchRaysDesc.CallableShaderTable=shaderTable(direct->callable);
            rays.DispatchRaysDesc.Width=direct->width;rays.DispatchRaysDesc.Height=direct->height;rays.DispatchRaysDesc.Depth=direct->depth;
        }
        const BufferResource *rayHeaps[2]={heaps[0],heaps[1]};
        std::optional<RootState> restored;
        if(computeRoot.rayTablesNeedRestore()){
            restored=computeRoot;
            if(!restored->restoreRayTables(rayHeaps))return SubmissionStatus::InvalidResource;
        }
        auto &rayRoot=restored?*restored:computeRoot;
        if(rayRoot.signature){
            if(!prepareShaderViews(rayRoot,*rayRoot.signature,rayHeaps,raytracingPipeline->usesAtomic64))
                return SubmissionStatus::MetalFailure;
        }else{
            if(raytracingPipeline->usesAtomic64)return SubmissionStatus::InvalidResource;
            activeResources.clear();
        }
        addAccelerationStructureAccesses();
        const bool localArguments=raytracingPipeline->hasLocalArguments();
        std::vector<RayRecordLayout> recordLayouts;
        std::vector<RayRecordMetadataMapping> recordMappings;
        std::uint32_t expandedRecordBytes=0,deferredRecordCount=0;
        if(raytracingPipeline->usesLocalMetadata&&!prepareRayRecordProjection(rayHeaps,recordLayouts,recordMappings,
            expandedRecordBytes,deferredRecordCount))return SubmissionStatus::InvalidResource;
        const bool projectRecords=!recordLayouts.empty();
        if(localArguments&&rayHeaps[0]&&!prepareShaderRange(*rayHeaps[0],0,rayHeaps[0]->descriptorCount,
            UINT32_MAX,D3D12_SHADER_VISIBILITY_ALL))return SubmissionStatus::MetalFailure;
        for(auto buffer:shaderBuffers)modernResource(buffer);

        ExecuteIndirectCommand predicatedCommand{};
        std::vector<IndirectArgument> predicatedArguments;
        BufferResource predicatedInput{};
        if(direct&&capturedPredicate.buffer){
            auto allocation=lifetime->transientStorage.allocate(queue_.device,sizeof(rays.DispatchRaysDesc),16);
            if(!allocation.buffer)return SubmissionStatus::MetalFailure;
            std::memcpy(static_cast<std::byte *>(allocation.buffer.contents)+allocation.offset,
                &rays.DispatchRaysDesc,sizeof(rays.DispatchRaysDesc));
            predicatedInput={allocation.buffer,allocation.offset,sizeof(rays.DispatchRaysDesc)};
            predicatedCommand.maxCount=1;predicatedCommand.stride=sizeof(rays.DispatchRaysDesc);predicatedCommand.argumentCount=1;
            predicatedArguments.push_back({D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS,0,0,0});
            command=&predicatedCommand;indirectArguments=&predicatedArguments;input=&predicatedInput;
        }

        PreparedIndirect prepared;
        std::uint64_t sourceAddress=0;std::uint32_t sourceStride=0;
        if(command){
            if(!input||!indirectArguments||indirectArguments->empty()||!command->maxCount||
                command->stride<sizeof(IRDispatchRaysDescriptor)||(command->stride&3)||
                command->argumentOffset>input->length||
                !validIndirectExtent(command->maxCount,command->stride,sizeof(IRDispatchRaysDescriptor),input->length-command->argumentOffset)||
                (counter&&(command->countOffset&3||command->countOffset>counter->length||4>counter->length-command->countOffset)))
                return SubmissionStatus::InvalidResource;
            if(command->root){
                const auto &declared=roots.lookup(command->root);
                if(!declared||declared!=computeRoot.signature)return SubmissionStatus::InvalidResource;
            }
            sourceAddress=input->native.gpuAddress+input->baseOffset+command->argumentOffset;
            sourceStride=command->stride;
            if(indirectArguments->size()!=1||counter||capturedPredicate.buffer||(sourceAddress&7)||(sourceStride&7)){
                NativeRootSignature emptyRoot;
                const auto &root=computeRoot.signature?*computeRoot.signature:emptyRoot;
                if(!indirect_->prepare(submission,*command,*indirectArguments,*input,counter,root,rayRoot.values,sparseRootRanges,
                    nullptr,0,lifetime->orderingFence,priorGPU,capturedPredicate.buffer,prepared))
                    return SubmissionStatus::UnsupportedCommand;
                if(prepared.stride>UINT32_MAX)return SubmissionStatus::UnsupportedCommand;
                sourceAddress=prepared.buffer.gpuAddress;sourceStride=static_cast<std::uint32_t>(prepared.stride);
                modernResource(prepared.buffer);
                if(computeRoot.signature)addIndirectAddressAccesses(*indirectArguments,*computeRoot.signature);
            }
            modernResource(input->native);
        }
        const auto retainRayResources=[&]{
            for(const auto &entry:activeResources)modernResource(entry.native);
            if(localArguments||command)for(const auto &entry:buffers)
                if(!entry.second.transportAnchor)modernResource(entry.second.native);
            for(auto *heap:rayHeaps)if(heap)modernResource(heap->native);
            if(computeRoot.signature)modernResource(computeRoot.signature->staticSamplers);
            raytracingPipeline->useResources(modernResource);
        };
        retainRayResources();
        if(computeRoot.signature)lifetime->boundRoots.push_back(computeRoot.signature);
        retainSamplers();
        id<MTLBuffer> rayRootBuffer=nil;
        if(!prepared.buffer&&!storeNativeArgument(rayRoot.values.data(),rayRoot.values.size(),rays.GRS,&rayRootBuffer))
            return SubmissionStatus::MetalFailure;
        rays.ResDescHeap=rayHeaps[0]?rayHeaps[0]->native.gpuAddress+rayHeaps[0]->baseOffset:0;
        rays.SmpDescHeap=rayHeaps[1]?rayHeaps[1]->native.gpuAddress+rayHeaps[1]->baseOffset:0;
        rays.VisibleFunctionTable=raytracingPipeline->visibleTable.gpuResourceID;
        if(raytracingPipeline->intersectionTable)rays.IntersectionFunctionTable=raytracingPipeline->intersectionTable.gpuResourceID;

        std::uint64_t address=0;
        struct IndirectRays {
            IRDispatchRaysArgument rays;
            std::uint32_t x,y,z,info0,info1,reserved;
            std::uint64_t infoAddress;
        };
        static_assert(sizeof(IndirectRays)==184&&offsetof(IndirectRays,x)==152);
        NativeTransientStorage::Allocation indirectRecords;
        if(command){
            if(command->maxCount>queue_.device.maxBufferLength/sizeof(IndirectRays))return SubmissionStatus::MetalFailure;
            auto &allocation=indirectRecords;
            allocation=lifetime->transientStorage.allocate(queue_.device,
                std::uint64_t(command->maxCount)*sizeof(IndirectRays),16);
            if(!allocation.buffer)return SubmissionStatus::MetalFailure;
            auto *records=static_cast<std::byte *>(allocation.buffer.contents)+allocation.offset;
            IndirectRays record{};record.rays=rays;
            for(std::uint32_t i=0;i<command->maxCount;++i){
                if(prepared.buffer&&!rayRoot.values.empty())
                    record.rays.GRS=prepared.buffer.gpuAddress+std::uint64_t(i)*prepared.stride+prepared.rootOffset;
                std::memcpy(records+std::uint64_t(i)*sizeof(record),&record,sizeof(record));
            }
            modernResource(allocation.buffer);address=allocation.buffer.gpuAddress+allocation.offset;
        }
        auto encoder=raytracingEncoder(@"D3D12 Metal4 ray dispatch");
        if(!encoder)return SubmissionStatus::MetalFailure;
        if(prepared.buffer){directCompute.operation->retainedBuffers.push_back(prepared.buffer);[prepared.buffer retain];}
        if(projectRecords||command){
            if(!context.raytracing)context.raytracing=std::make_shared<NativeRaytracingKernels>(*work.inputs->device);
            lifetime->raytracing=context.raytracing;
        }
        auto projectRays=[&](IRDispatchRaysDescriptor &descriptor){
            if(!descriptor.Width||!descriptor.Height||!descriptor.Depth)return true;
            const auto plane=std::uint64_t(descriptor.Width)*descriptor.Height;
            if(plane>D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS||
                descriptor.Depth>D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS/plane||
                descriptor.RayGenerationShaderRecord.SizeInBytes<sizeof(ShaderIdentifierWire))return false;
            auto project=[&](std::uint64_t &start,std::uint64_t &bytes,std::uint64_t &stride){
                return context.raytracing->projectShaderTable(start,bytes,stride,start,bytes,stride,expandedRecordBytes,
                    deferredRecordCount,recordLayouts,recordMappings,addresses,encoder,context.computeTable,
                    lifetime->transientStorage,modernResource);
            };
            std::uint64_t stride=0;
            if(!project(descriptor.RayGenerationShaderRecord.StartAddress,descriptor.RayGenerationShaderRecord.SizeInBytes,stride))return false;
            for(auto *table:{&descriptor.MissShaderTable,&descriptor.HitGroupTable,&descriptor.CallableShaderTable})
                if(!project(table->StartAddress,table->SizeInBytes,table->StrideInBytes))return false;
            return true;
        };
        if(command){
            if(!context.raytracing->patchDispatch(sourceAddress,sourceStride,address,command->maxCount,encoder,
                context.computeTable,lifetime->transientStorage,modernResource)){
                return SubmissionStatus::MetalFailure;
            }
            if(projectRecords){
                if(!finishArgumentPhase())return SubmissionStatus::MetalFailure;
                encoder=raytracingEncoder(@"D3D12 Metal4 ray dispatch");
                if(!encoder)return SubmissionStatus::MetalFailure;
                retainRayResources();modernResource(indirectRecords.buffer);modernResource(rayRootBuffer);
                if(prepared.buffer){
                    modernResource(prepared.buffer);
                    directCompute.operation->retainedBuffers.push_back(prepared.buffer);[prepared.buffer retain];
                }
                auto *records=static_cast<std::byte *>(indirectRecords.buffer.contents)+indirectRecords.offset;
                for(std::uint32_t i=0;i<command->maxCount;++i){
                    IRDispatchRaysDescriptor descriptor{};
                    auto *record=records+std::uint64_t(i)*sizeof(IndirectRays);
                    std::memcpy(&descriptor,record,sizeof(descriptor));
                    if(!projectRays(descriptor))return SubmissionStatus::InvalidResource;
                    std::memcpy(record,&descriptor,sizeof(descriptor));
                }
            }
            [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                visibilityOptions:MTL4VisibilityOptionResourceAlias];
        }else{
            if(projectRecords){
                if(!projectRays(rays.DispatchRaysDesc))return SubmissionStatus::InvalidResource;
                [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                    visibilityOptions:MTL4VisibilityOptionResourceAlias];
            }
            if(!storeNativeArgument(&rays,sizeof(rays),address))return SubmissionStatus::MetalFailure;
        }
        [encoder setComputePipelineState:raytracingPipeline->state];
        if(command){
            for(std::uint32_t i=0;i<command->maxCount;++i){
                const auto entry=address+std::uint64_t(i)*sizeof(IndirectRays);
                [context.computeTable setAddress:entry atIndex:kIRRayDispatchArgumentsBindPoint];
                [encoder setArgumentTable:context.computeTable];
                [encoder dispatchThreadgroupsWithIndirectBuffer:entry+offsetof(IndirectRays,x)
                    threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            }
        }else{
            [context.computeTable setAddress:address atIndex:kIRRayDispatchArgumentsBindPoint];
            [encoder setArgumentTable:context.computeTable];
            [encoder dispatchThreads:MTLSizeMake(direct->width,direct->height,direct->depth)
                threadsPerThreadgroup:MTLSizeMake(raytracingPipeline->state.threadExecutionWidth,1,1)];
        }
        if(command)closeDirectCompute();
        if(command&&!direct&&computeRoot.signature&&!resetIndirectBindings(*indirectArguments,computeRoot,render))
            return SubmissionStatus::InvalidRecording;
        return flushViewBackings()?SubmissionStatus::Submitted:SubmissionStatus::MetalFailure;
    };
    auto acquireModernBlit=[&](bool textureCopy) -> id<MTL4ComputeCommandEncoder> {
        auto &blit=nativeBlit;
        if(!blit.receiver){
            blit.receiver=[modernOperation->command computeCommandEncoder];
            if(!blit.receiver)return nil;
            blit.receiver.label=@"D3D12 Metal4 copy";
            if(!blit.methods[0])blit.initialize();
            if(!sparse.empty())[blit.receiver barrierAfterQueueStages:MTLStageResourceState beforeStages:MTLStageBlit visibilityOptions:resourceVisibility];
        }
        if(textureCopy&&!blit.textureCopy)
            [blit.receiver barrierAfterQueueStages:modernBlitQueueStages beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionResourceAlias];
        blit.textureCopy|=textureCopy;
        if(blit.copied||blit.debugOptions()[4])
            [blit.receiver barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit
                visibilityOptions:blit.textureCopy?MTL4VisibilityOptionResourceAlias:resourceVisibility];
        blit.copied=true;modernWork=true;
        return blit.receiver;
    };
    const TextureBlitEncoder textureBlit=[&](id<MTLTexture> source,id<MTLTexture> destination){
        auto encoder=acquireModernBlit(true);
        if(encoder){modernResource(source);modernResource(destination);}
        return encoder;
    };
    auto copyBytes = [&](id<MTLBuffer> source, NSUInteger sourceOffset,
        id<MTLBuffer> destination, NSUInteger destinationOffset, NSUInteger bytes, bool batchCopy=false) {
        if(modern){
            if(!source||!destination||sourceOffset>source.length||bytes>source.length-sourceOffset||
                destinationOffset>destination.length||bytes>destination.length-destinationOffset)return false;
            if(!bytes)return true;
            if(!acquireModernBlit(false))return false;
            modernResource(source);modernResource(destination);
            nativeBlit.copy(source,sourceOffset,destination,destinationOffset,bytes);
            return true;
        }
        if (capturedPredicate.buffer) {
            if(directBlit.finish())waitNext=true;
            return indirect_->conditionalCopy(submission,source,sourceOffset,destination,destinationOffset,
                bytes,capturedPredicate.buffer,lifetime->orderingFence,priorGPU);
        }
        id<MTLBlitCommandEncoder> batch=nil;
        if(batchCopy&&bytes){
            batch=directBlit.acquire(waitNext);
            if(!batch)return false;
        }
        return encodeBufferCopy(submission,source,sourceOffset,destination,destinationOffset,bytes,
            lifetime->orderingFence,waitNext,batch);
    };
    auto copyCoherent = [&](const BufferResource &source,NSUInteger sourceOffset,
        const BufferResource &destination,NSUInteger destinationOffset,NSUInteger bytes){
        if(!bytes)return true;
        if(!nativeAtomicCopy32Supported(queue_.device)||!source.native||!destination.native||
            source.baseOffset>source.native.length||sourceOffset>source.native.length-source.baseOffset||
            bytes>source.native.length-source.baseOffset-sourceOffset||
            destination.baseOffset>destination.native.length||destinationOffset>destination.native.length-destination.baseOffset||
            bytes>destination.native.length-destination.baseOffset-destinationOffset)return false;
        utilityBatch.finish();closeDirectCompute();closeDirectRender();closeModernBlit();directBlit.finish();
        if(!context.prepareArgumentTable(queue_.device,context.computeTable))return false;
        auto operation=modern?modernOperation:beginNativeOperation(NativeMetal4Operation::Kind::Compute);
        if(!operation)return false;
        auto encoder=[operation->command computeCommandEncoder];
        if(!encoder)return false;
        encoder.label=@"D3D12 coherent buffer copy";
        [encoder barrierAfterQueueStages:modernComputeQueueStages beforeStages:MTLStageDispatch
            visibilityOptions:MTL4VisibilityOptionResourceAlias];
        std::uint64_t predicateAddress=0;
        if(capturedPredicate.buffer){
            modernResource(capturedPredicate.buffer);
            if(std::find(operation->retainedBuffers.begin(),operation->retainedBuffers.end(),capturedPredicate.buffer)==operation->retainedBuffers.end()){
                operation->retainedBuffers.push_back(capturedPredicate.buffer);[capturedPredicate.buffer retain];
            }
            predicateAddress=capturedPredicate.buffer.gpuAddress;
        }else{
            const std::uint64_t enabled=1;
            if(!storeNativeArgument(&enabled,sizeof(enabled),predicateAddress)){[encoder endEncoding];return false;}
        }
        modernResource(source.native);modernResource(destination.native);
        bool done=true;
        constexpr auto maxDispatchBytes=std::uint64_t(UINT32_MAX)*4;
        for(NSUInteger offset=0;offset<bytes;){
            const std::uint64_t part=std::min<std::uint64_t>(bytes-offset,maxDispatchBytes);
            std::uint64_t bytesAddress=0;
            if(!storeNativeArgument(&part,sizeof(part),bytesAddress)||
                !indirect_->copyCoherentBuffer(*work.inputs->device,encoder,context.computeTable,
                    source.native,source.baseOffset+sourceOffset+offset,destination.native,
                    destination.baseOffset+destinationOffset+offset,part,predicateAddress,bytesAddress)){
                done=false;break;
            }
            offset+=part;
        }
        [encoder barrierAfterStages:MTLStageDispatch beforeQueueStages:modernComputeQueueStages
            visibilityOptions:MTL4VisibilityOptionResourceAlias];
        [encoder endEncoding];
        if(!done)return false;
        if(!modern)finishNativeOperation(operation);
        else {modernWork=true;priorGPU=waitNext=true;}
        return true;
    };
    auto isVideoSurface = [&](const NativeTextureStorage &texture, ObjectId identity, std::uint32_t slice,
        const VideoCodecDescription &description) {
        const auto packed = packedVideoStorageFormat(description.format) != 0;
        return texture.primary && bool(texture.chroma) != packed && texture.format == description.format &&
            texture.primary.mipmapLevelCount == 1 &&
            texture.primary.width >= description.width / videoPixelsPerTexel(description.format) &&
            texture.primary.height >= description.height && slice < texture.primary.arrayLength &&
            !mappedTextures.count(identity) && !sparse.count(identity);
    };
    auto validVideoBuffer = [](const BufferResource &buffer, std::uint64_t offset, std::uint64_t bytes) {
        return buffer.native && buffer.descriptorType == UINT32_MAX && !buffer.transportAnchor && !buffer.queueCompletion &&
            !buffer.sparseResidency && offset <= buffer.length && bytes <= buffer.length - offset &&
            buffer.baseOffset <= buffer.native.length && buffer.length <= buffer.native.length - buffer.baseOffset;
    };
    auto recordVideo = [&](const std::shared_ptr<VideoCodec> &codec, VideoCodecPacket packet,
        BufferResource buffer, const NativeTextureStorage &texture, const std::shared_ptr<const NativeVideoFrame> &frame) {
        if (!validVideoBuffer(buffer, packet.offset, packet.bytes) ||
            !isVideoSurface(texture, packet.texture, packet.slice, codec->description()))
            return SubmissionStatus::InvalidResource;
        if (buffer.native.storageMode != MTLStorageModeShared || !buffer.native.contents) {
            const auto allocation = lifetime->transientStorage.allocate(queue_.device, packet.bytes, 16);
            if (!allocation.buffer || !copyBytes(buffer.native, buffer.baseOffset + packet.offset, allocation.buffer,
                allocation.offset, packet.bytes)) return SubmissionStatus::MetalFailure;
            buffer = {allocation.buffer, allocation.offset, static_cast<NSUInteger>(packet.bytes)};
            packet.offset = 0;
        }
        BufferResource condition{};
        if (capturedPredicate.buffer) {
            const auto allocation = lifetime->transientStorage.allocate(queue_.device, 8, 8);
            if (!allocation.buffer || !encodeBufferCopy(submission, capturedPredicate.buffer, 0, allocation.buffer,
                allocation.offset, 8, lifetime->orderingFence, priorGPU || waitNext))
                return SubmissionStatus::MetalFailure;
            condition = {allocation.buffer, allocation.offset, 8};
        }
        if (!nativeVideo) nativeVideo = NativeVideoBatch::create(queue_.device);
        if (!nativeVideo || !nativeVideo->append(submission, codec, packet, buffer, texture, frame, condition))
            return SubmissionStatus::MetalFailure;
        decodedInList = codec->description().direction == VideoDirection::Decode;
        priorGPU = true;
        waitNext = false;
        return SubmissionStatus::Submitted;
    };
    std::uint32_t statisticsPhaseDraws=0;
    struct StatisticsPhasePool {
        NSAutoreleasePool *pool=nil;
        ~StatisticsPhasePool(){[pool drain];}
        void reset(){[pool drain];pool=[NSAutoreleasePool new];}
    } statisticsPool;
    if(work.boundedStatistics)statisticsPool.reset();
    finishArgumentPhase=[&]{
        if(modern||!work.serialPreparation)return false;
        utilityBatch.finish();closeDirectCompute();closeDirectRender();directBlit.finish();
        const auto completed=dispatch_semaphore_create(0);
        if(!completed)return false;
        [submission addCompletedHandler:^(id<MTLCommandBuffer>){dispatch_semaphore_signal(completed);}];
        const auto releaseSignal=[](dispatch_semaphore_t signal){dispatch_release(signal);};
        std::unique_ptr<std::remove_pointer_t<dispatch_semaphore_t>,decltype(releaseSignal)> signal(completed,releaseSignal);
        if(commit(submission,lifetime,nativeTimestamps,work.serial,nativeVideo).status!=SubmissionStatus::Submitted)return false;
        for(;;){
            {std::lock_guard<std::mutex> lock(mutex_);if(aborted_||preparationFailed_)return false;}
            if(submission.status==MTLCommandBufferStatusError||
                (nativeTimestamps&&nativeTimestamps->failed.load(std::memory_order_acquire))||
                (nativeVideo&&nativeVideo->failed()))return false;
            if(submission.status==MTLCommandBufferStatusCompleted&&(!nativeTimestamps||
                nativeTimestamps->retired.load(std::memory_order_acquire)==nativeTimestamps->operations.size()))break;
            dispatch_semaphore_wait(completed,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_MSEC));
        }
        nativeTimestamps.reset();
        nativeVideo.reset();
        decodedInList = false;
        if(!pollCompleted()||!recordingBuffer.reset(queue_))return false;
        submission.label=[NSString stringWithFormat:@"D3D12 logical queue submission %llu",static_cast<unsigned long long>(work.serial)];
        statisticsPhaseDraws=0;
        priorGPU=waitNext=false;
        return true;
    };
    auto finishStatisticsPhase=[&]{
        if(!work.boundedStatistics||statisticsPhaseDraws<statisticsDrawsPerPhase)return true;
        if(!finishArgumentPhase())return false;
        statisticsPool.reset();return true;
    };
    PreparedIndirect argumentReadback,listCuts;
    std::uint64_t cutAddress=0;
    std::uint32_t cutCount=0;
    const BufferResource *argumentSource=nullptr;
    NSUInteger argumentStart=0,argumentLength=0;
    for (const auto &range : recording) {
        if (range.beginList) {
            argumentSource=nullptr;
            decodedInList = false;
            pendingAtomicAcquires.clear();atomicAcquired.clear();
            pendingAtomicAll=atomicAcquiredAll=false;
            utilityBatch.finish();
            closeModernBlit();closeDirectCompute();
            if(directBlit.finish())waitNext=true;
            if (!visibility.empty()||!statistics.empty()||!streamQueries.empty()) return {SubmissionStatus::InvalidRecording, 0};
            computeRoot = {};
            graphicsRoot = {};
            pipeline.reset();
            graphicsPipeline.reset();
            raytracingPipeline.reset();graphProgram.reset();graphBinding={};
            render = {};
            heaps[0] = heaps[1] = nullptr;
            [capturedPredicate.buffer release];
            capturedPredicate.buffer = nil;
        }
        if (!range.bytes||range.offset>range.bytes->size()||
            (range.length!=SIZE_MAX&&range.length>range.bytes->size()-range.offset))
            return {SubmissionStatus::InvalidRecording, 0};
        const auto *cursor = range.bytes->data()+range.offset;
        std::size_t remaining = range.length==SIZE_MAX?range.bytes->size()-range.offset:range.length;
        std::shared_ptr<NativeGraphicsPipeline> viewGroup;
        RootState viewRoot;
        RenderState viewRender;
        std::uint32_t activeViewIndex=0;
        auto nextView=[&](std::uint32_t index){
            const auto &v=viewGroup->viewInstancing;
            while(index<v.count&&(v.flags&1u)&&!(viewRender.viewMask&(1u<<index)))++index;
            return index;
        };
        while (remaining) {
            if (remaining < sizeof(std::uint64_t))
                return {SubmissionStatus::InvalidRecording, 0};
            std::uint64_t header;
            std::memcpy(&header, cursor, sizeof(header));
            const auto opcode = static_cast<CommandOpcode>(header >> 56);
            const std::uint64_t extent = header & UINT64_C(0x00ffffffffffffff);
            if (extent < sizeof(header) || (extent & 7) || extent > remaining)
                return {SubmissionStatus::InvalidRecording, 0};
            if(!finishStatisticsPhase())return {SubmissionStatus::MetalFailure,0};
            std::uint32_t indirectAction=UINT32_MAX;
            if(opcode==CommandOpcode::ExecuteIndirect&&extent>=sizeof(ExecuteIndirectCommand)){
                ExecuteIndirectCommand command{};std::memcpy(&command,cursor,sizeof(command));
                if(command.argumentCount&&extent==sizeof(command)+std::uint64_t(command.argumentCount)*sizeof(IndirectArgument)){
                    IndirectArgument action{};std::memcpy(&action,cursor+extent-sizeof(action),sizeof(action));
                    indirectAction=action.type;
                }
            }
            const bool nativeIndirectDispatch=indirectAction==D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH&&
                pipeline&&!pipeline->usesInlineRaytracing&&!pipeline->usesAtomic64&&!capturedPredicate.buffer&&statistics.empty();
            if(!viewGroup&&graphicsPipeline&&graphicsPipeline->viewInstancing.count){
                bool graphicsDraw=opcode==CommandOpcode::DrawInstanced||opcode==CommandOpcode::DrawIndexedInstanced||opcode==CommandOpcode::DispatchMesh;
                if(opcode==CommandOpcode::ExecuteIndirect)graphicsDraw=indirectAction==D3D12_INDIRECT_ARGUMENT_TYPE_DRAW||
                    indirectAction==D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED||indirectAction==D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
                if(graphicsDraw){viewGroup=graphicsPipeline;viewRoot=graphicsRoot;viewRender=render;activeViewIndex=nextView(0);}
            }
            if(viewGroup&&activeViewIndex<viewGroup->viewInstancing.count)graphicsPipeline=viewGroup->viewPipelines[activeViewIndex];
            if(segmented){
                bool compatible=true;
                switch(opcode){
                case CommandOpcode::DrawInstanced:case CommandOpcode::DrawIndexedInstanced:case CommandOpcode::Dispatch:
                    break;
                case CommandOpcode::ExecuteIndirect:compatible=nativeIndirectDispatch;break;
                case CommandOpcode::CopyResource:case CommandOpcode::CopyTextureRegion:break;
                case CommandOpcode::EndQuery:{
                    QueryCommand command{};
                    if(extent!=sizeof(command))return {SubmissionStatus::InvalidRecording,0};
                    std::memcpy(&command,cursor,sizeof(command));compatible=command.type!=VideoDecodeStatisticsQuery;break;
                }
                case CommandOpcode::SetPredication:{
                    PredicationCommand command{};
                    if(extent!=sizeof(command))return {SubmissionStatus::InvalidRecording,0};
                    std::memcpy(&command,cursor,sizeof(command));compatible=!command.resource;break;
                }
                case CommandOpcode::ResolveQueryData:{
                    ResolveQueryCommand command{};
                    if(extent!=sizeof(command))return {SubmissionStatus::InvalidRecording,0};
                    std::memcpy(&command,cursor,sizeof(command));compatible=!command.count;break;
                }
                case CommandOpcode::IASetIndexBuffer:case CommandOpcode::IASetVertexBuffers:
                case CommandOpcode::PrimitiveTopology:case CommandOpcode::IndexStripCut:
                case CommandOpcode::BlendFactor:case CommandOpcode::OMSetRenderTargets:
                case CommandOpcode::StencilReference:case CommandOpcode::StencilReferences:
                case CommandOpcode::RSSetScissorRects:case CommandOpcode::RSSetViewports:
                case CommandOpcode::GraphicsRootConstant:case CommandOpcode::GraphicsRootConstantBuffer:
                case CommandOpcode::GraphicsRootDescriptorTable:case CommandOpcode::GraphicsRootShaderResource:
                case CommandOpcode::SetGraphicsRootSignature:case CommandOpcode::GraphicsRootUnorderedAccess:
                case CommandOpcode::ComputeRootConstant:case CommandOpcode::ComputeRootConstantBuffer:
                case CommandOpcode::ComputeRootDescriptorTable:case CommandOpcode::ComputeRootShaderResource:
                case CommandOpcode::SetComputeRootSignature:case CommandOpcode::ComputeRootUnorderedAccess:
                case CommandOpcode::SetDescriptorHeaps:case CommandOpcode::ClearRootArguments:
                case CommandOpcode::SetPipelineState:case CommandOpcode::ClearState:case CommandOpcode::SetPipelineState1:
                case CommandOpcode::StreamOutputTargets:case CommandOpcode::OMSetDepthBounds:
                case CommandOpcode::SetSamplePositions:case CommandOpcode::RasterDepthBias:case CommandOpcode::ViewInstanceMask:
                case CommandOpcode::ClearRenderTargetView:case CommandOpcode::ClearDepthStencilView:
                case CommandOpcode::CopyBufferRegion:case CommandOpcode::AtomicCopyBufferRegion:
                case CommandOpcode::ResourceBarrier:break;
                default:compatible=false;break;
                }
                if(modern&&!compatible)finishModernRecording();
            }
            if(opcode!=CommandOpcode::ClearUnorderedAccessViewUint&&opcode!=CommandOpcode::ClearUnorderedAccessViewFloat&&
                opcode!=CommandOpcode::ResolveSubresource&&opcode!=CommandOpcode::ResolveSubresourceRegion)
                utilityBatch.finish();
            switch(opcode){
            case CommandOpcode::Dispatch:
                if(directCompute.raytracing)closeDirectCompute();
                break;
            case CommandOpcode::ExecuteIndirect:
                if(!modern||!nativeIndirectDispatch||directCompute.raytracing)closeDirectCompute();
                break;
            case CommandOpcode::DispatchRays:case CommandOpcode::BuildRaytracingAccelerationStructure:
            case CommandOpcode::CopyRaytracingAccelerationStructure:
            case CommandOpcode::EmitRaytracingAccelerationStructurePostbuildInfo:
            case CommandOpcode::SetPipelineState1:
                if(!directCompute.raytracing)closeDirectCompute();
                break;
            case CommandOpcode::ComputeRootConstant:
            case CommandOpcode::ComputeRootConstantBuffer:case CommandOpcode::ComputeRootDescriptorTable:
            case CommandOpcode::ComputeRootShaderResource:case CommandOpcode::SetComputeRootSignature:
            case CommandOpcode::ComputeRootUnorderedAccess:case CommandOpcode::SetDescriptorHeaps:
            case CommandOpcode::SetPipelineState:case CommandOpcode::ResourceBarrier:break;
            case CommandOpcode::SetPredication:if(!modern)closeDirectCompute();break;
            default:closeDirectCompute();break;
            }
            switch(opcode){
            case CommandOpcode::DrawInstanced:case CommandOpcode::DrawIndexedInstanced:case CommandOpcode::DispatchMesh:
            case CommandOpcode::IASetIndexBuffer:case CommandOpcode::IASetVertexBuffers:case CommandOpcode::PrimitiveTopology:case CommandOpcode::IndexStripCut:
            case CommandOpcode::BlendFactor:case CommandOpcode::OMSetRenderTargets:case CommandOpcode::StencilReference:case CommandOpcode::StencilReferences:
            case CommandOpcode::RSSetScissorRects:case CommandOpcode::RSSetViewports:
            case CommandOpcode::GraphicsRootConstant:case CommandOpcode::GraphicsRootConstantBuffer:
            case CommandOpcode::GraphicsRootDescriptorTable:case CommandOpcode::GraphicsRootShaderResource:
            case CommandOpcode::SetGraphicsRootSignature:case CommandOpcode::GraphicsRootUnorderedAccess:
            case CommandOpcode::ComputeRootConstant:case CommandOpcode::ComputeRootConstantBuffer:
            case CommandOpcode::ComputeRootDescriptorTable:case CommandOpcode::ComputeRootShaderResource:
            case CommandOpcode::SetComputeRootSignature:case CommandOpcode::ComputeRootUnorderedAccess:
            case CommandOpcode::SetDescriptorHeaps:case CommandOpcode::SetPipelineState:case CommandOpcode::ClearRootArguments:
            case CommandOpcode::StreamOutputTargets:case CommandOpcode::OMSetDepthBounds:case CommandOpcode::SetSamplePositions:case CommandOpcode::RasterDepthBias:case CommandOpcode::ViewInstanceMask:
                break;
            case CommandOpcode::ExecuteIndirect:
                if(indirectAction!=D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)argumentSource=nullptr;
                if(indirectAction!=D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)closeDirectRender();
                break;
            case CommandOpcode::ResourceBarrier:case CommandOpcode::SetPredication:
                if(opcode==CommandOpcode::SetPredication)argumentSource=nullptr;
                if(!modern)closeDirectRender();
                break;
            default:argumentSource=nullptr;closeDirectRender();break;
            }
            if(opcode!=CommandOpcode::CopyBufferRegion&&opcode!=CommandOpcode::CopyResource&&
                opcode!=CommandOpcode::CopyTextureRegion)closeModernBlit();
            if(opcode!=CommandOpcode::CopyTextureRegion&&opcode!=CommandOpcode::CopyBufferRegion&&
                opcode!=CommandOpcode::CopyResource&&opcode!=CommandOpcode::ResourceBarrier&&directBlit.finish())
                waitNext=true;
            switch (opcode) {
            case CommandOpcode::ProcessVideo: {
                if(modern)return fallbackModern();
                if(extent!=sizeof(ProcessVideoCommand))return {SubmissionStatus::InvalidRecording,0};
                ProcessVideoCommand command{};
                std::memcpy(&command,cursor,sizeof(command));
                const auto source=textures.find(command.source),destination=textures.find(command.destination);
                if(source==textures.end()||destination==textures.end())
                    return {SubmissionStatus::InvalidResource,0};
                if(!prepareMapped(command.source,false)||!prepareMapped(command.destination,true)||
                    !context.videoProcessing.encode(submission,source->second,destination->second,command,
                        lifetime->orderingFence,priorGPU||waitNext,capturedPredicate.buffer))
                    return {SubmissionStatus::MetalFailure,0};
                priorGPU=true;waitNext=false;
                break;
            }
            case CommandOpcode::EncodeFrame: {
                if(modern)return fallbackModern();
                if(extent!=sizeof(EncodeFrameCommand))return {SubmissionStatus::InvalidRecording,0};
                EncodeFrameCommand command{};
                std::memcpy(&command,cursor,sizeof(command));
                if(!command.bytes||command.bytes>64u*1024*1024||command.keyFrame>1||command.ppsId>255||
                    command.idrId>65535||command.frameBits<4||command.frameBits>16||
                    (command.pocType!=2&&(command.pocType||command.pocBits<4||command.pocBits>16)))
                    return {SubmissionStatus::InvalidRecording,0};
                const auto codec=work.inputs->videoCodecs.find(command.encoder);
                const auto input=textures.find(command.input);
                const auto output=buffers.find(command.bitstream),metadata=buffers.find(command.metadata);
                constexpr auto metadataBytes=sizeof(NativeEncodeMetadata);
                if(codec==work.inputs->videoCodecs.end()||codec->second->mode()!=VideoPacketMode::NativeEncode||
                    input==textures.end()||output==buffers.end()||metadata==buffers.end()||
                    !validVideoBuffer(output->second,command.offset,command.bytes)||
                    !validVideoBuffer(metadata->second,command.metadataOffset,metadataBytes))
                    return {SubmissionStatus::InvalidResource,0};
                const auto streamOffset=output->second.baseOffset+command.offset;
                const auto infoOffset=metadata->second.baseOffset+command.metadataOffset;
                if(output->second.native==metadata->second.native&&streamOffset<infoOffset+metadataBytes&&
                    infoOffset<streamOffset+command.bytes)return {SubmissionStatus::InvalidResource,0};
                const auto allocation=lifetime->transientStorage.allocate(queue_.device,metadataBytes+command.bytes,16);
                if(!allocation.buffer)return {SubmissionStatus::MetalFailure,0};
                const auto start=allocation.offset+metadataBytes;
                if(!copyBytes(output->second.native,streamOffset,allocation.buffer,start,command.bytes))
                    return {SubmissionStatus::MetalFailure,0};
                const BufferResource staging{allocation.buffer,allocation.offset,metadataBytes+command.bytes};
                const VideoCodecPacket packet{command.bitstream,metadataBytes,command.bytes,command.input,0,0,
                    command.inputSlice,VideoAnnexB|(command.keyFrame?VideoForceKeyFrame:0u)};
                const auto status=recordVideo(codec->second,packet,staging,input->second,
                    std::make_shared<NativeVideoFrame>(command));
                if(status!=SubmissionStatus::Submitted)return {status,0};
                if(!copyBytes(allocation.buffer,start,output->second.native,streamOffset,command.bytes)||
                    !copyBytes(allocation.buffer,allocation.offset,metadata->second.native,infoOffset,metadataBytes))
                    return {SubmissionStatus::MetalFailure,0};
                break;
            }
            case CommandOpcode::DecodeAvc: {
                if(modern)return fallbackModern();
                if(extent<sizeof(DecodeAvcCommand))return {SubmissionStatus::InvalidRecording,0};
                DecodeAvcCommand command{};std::memcpy(&command,cursor,sizeof(command));
                const auto rangeBytes=std::uint64_t(command.sliceCount)*sizeof(DxvaSliceRange);
                const auto referenceBytes=std::uint64_t(command.referenceCount)*sizeof(DxvaAvcReference);
                if(!command.sliceCount||command.referenceCount>16||command.referencePicture>1||
                    std::any_of(std::begin(command.reserved),std::end(command.reserved),[](auto byte){return byte!=0;})||
                    extent!=sizeof(command)+rangeBytes+referenceBytes||
                    !command.bytes||command.bytes>64u*1024*1024)
                    return {SubmissionStatus::InvalidRecording,0};
                const auto codec=work.inputs->videoCodecs.find(command.decoder);
                const auto source=buffers.find(command.bitstream);
                const auto destination=textures.find(command.output);
                if(codec==work.inputs->videoCodecs.end()||source==buffers.end()||destination==textures.end()||
                    codec->second->mode()!=VideoPacketMode::DxvaAvc||!validDxvaAvcPicture(codec->second->description(),command.picture)||
                    command.sliceCount>std::uint32_t(command.picture.macroblockWidth)*command.picture.macroblockHeight)
                    return {SubmissionStatus::InvalidResource,0};
                const auto &texture=destination->second;
                const auto &description=codec->second->description();
                auto request=std::make_shared<NativeVideoFrame>(NativeAvcFrame{});
                auto *frame=std::get_if<NativeAvcFrame>(request.get());
                frame->picture=command.picture;
                frame->current={command.output,command.topOrder,command.bottomOrder,command.outputSlice,command.frameNumber,0,0};
                frame->referenceCount=command.referenceCount;
                frame->reference=command.referencePicture!=0;
                frame->slices.resize(command.sliceCount);
                std::memcpy(frame->slices.data(),cursor+sizeof(command),rangeBytes);
                std::memcpy(frame->references.data(),cursor+sizeof(command)+rangeBytes,referenceBytes);
                std::uint64_t end=0;
                for(const auto &slice:frame->slices){
                    if(slice.offset<end||slice.offset>command.bytes||slice.bytes>command.bytes-slice.offset||slice.bytes<5)
                        return {SubmissionStatus::InvalidRecording,0};
                    end=std::uint64_t(slice.offset)+slice.bytes;
                }
                for(std::size_t i=0;i<frame->referenceCount;++i){
                    const auto &reference=frame->references[i];
                    const auto found=textures.find(reference.texture);
                    if(reference.reserved||reference.longTerm>1||
                        (reference.texture==command.output&&reference.slice==command.outputSlice)||
                        found==textures.end()||!found->second.primary||!found->second.chroma||
                        found->second.format!=description.format||reference.slice>=found->second.primary.arrayLength||
                        found->second.primary.width<description.width||found->second.primary.height<description.height)
                        return {SubmissionStatus::InvalidResource,0};
                }
                VideoCodecPacket packet{command.bitstream,command.offset,command.bytes,command.output,0,0,command.outputSlice,0};
                const auto status=recordVideo(codec->second,packet,source->second,texture,request);
                if(status!=SubmissionStatus::Submitted)return {status,0};
                break;
            }
            case CommandOpcode::DecodeHevc: {
                if(modern)return fallbackModern();
                if(extent<sizeof(DecodeHevcCommand))return {SubmissionStatus::InvalidRecording,0};
                DecodeHevcCommand command{};std::memcpy(&command,cursor,sizeof(command));
                const auto rangeBytes=std::uint64_t(command.sliceCount)*sizeof(DxvaSliceRange);
                const auto referenceBytes=std::uint64_t(command.referenceCount)*sizeof(DxvaHevcReference);
                if(!command.sliceCount||command.referenceCount>DxvaHevcMaxReferences||
                    extent<sizeof(command)+rangeBytes+referenceBytes||!command.bytes||command.bytes>64u*1024*1024)
                    return {SubmissionStatus::InvalidRecording,0};
                const auto slots=(1u<<command.referenceCount)-1;
                const auto allowed=command.picture.shortTermSets?slots|(slots<<DxvaHevcMaxReferences):0u;
                if(command.referenceFlags&~allowed)return {SubmissionStatus::InvalidRecording,0};
                const auto codec=work.inputs->videoCodecs.find(command.decoder);
                const auto source=buffers.find(command.bitstream);
                const auto destination=textures.find(command.output);
                if(codec==work.inputs->videoCodecs.end()||source==buffers.end()||destination==textures.end()||
                    codec->second->mode()!=VideoPacketMode::DxvaHevc||
                    command.sliceCount>std::uint32_t(command.picture.minBlockColumns)*command.picture.minBlockRows)
                    return {SubmissionStatus::InvalidResource,0};
                const auto &description=codec->second->description();
                const bool extended=hevcSurfaceChroma(description.format)!=1;
                const auto baseBytes=sizeof(command)+rangeBytes+referenceBytes;
                if(extent!=baseBytes+(extended?DxvaHevcRangeExtensionBytes:0))return {SubmissionStatus::InvalidRecording,0};
                DxvaHevcRangeExtension extension{};
                if(extended){
                    if(std::any_of(cursor+baseBytes+sizeof(extension),cursor+extent,[](auto byte){return byte!=std::byte{};}))
                        return {SubmissionStatus::InvalidRecording,0};
                    std::memcpy(&extension,cursor+baseBytes,sizeof(extension));
                }
                if(!validDxvaHevcPicture(description,command.picture,extension))return {SubmissionStatus::InvalidResource,0};
                auto request=std::make_shared<NativeVideoFrame>(NativeHevcFrame{});
                auto &frame=std::get<NativeHevcFrame>(*request);
                frame.picture=command.picture;
                frame.extension=extension;
                frame.current={command.output,command.poc,command.outputSlice};
                frame.referenceCount=command.referenceCount;
                frame.referenceFlags=command.referenceFlags;
                frame.slices.resize(command.sliceCount);
                std::memcpy(frame.slices.data(),cursor+sizeof(command),rangeBytes);
                std::memcpy(frame.references.data(),cursor+sizeof(command)+rangeBytes,referenceBytes);
                std::uint64_t end=0;
                for(const auto &slice:frame.slices){
                    if(slice.offset<end||slice.offset>command.bytes||slice.bytes>command.bytes-slice.offset||slice.bytes<6)
                        return {SubmissionStatus::InvalidRecording,0};
                    end=std::uint64_t(slice.offset)+slice.bytes;
                }
                for(std::size_t i=0;i<frame.referenceCount;++i){
                    const auto &reference=frame.references[i];
                    const auto found=textures.find(reference.texture);
                    if(found==textures.end()||(reference.texture==command.output&&reference.slice==command.outputSlice)||
                        !isVideoSurface(found->second,reference.texture,reference.slice,codec->second->description()))
                        return {SubmissionStatus::InvalidResource,0};
                    for(std::size_t j=0;j<i;++j)
                        if(frame.references[j].poc==reference.poc||(frame.references[j].texture==reference.texture&&
                            frame.references[j].slice==reference.slice))return {SubmissionStatus::InvalidResource,0};
                }
                VideoCodecPacket packet{command.bitstream,command.offset,command.bytes,command.output,0,0,command.outputSlice,0};
                const auto status=recordVideo(codec->second,packet,source->second,destination->second,request);
                if(status!=SubmissionStatus::Submitted)return {status,0};
                break;
            }
            case CommandOpcode::DecodeVp9: {
                if(modern)return fallbackModern();
                if(extent!=sizeof(DecodeVp9Command))return {SubmissionStatus::InvalidRecording,0};
                DecodeVp9Command command{};std::memcpy(&command,cursor,sizeof(command));
                if(!command.bytes||command.bytes>64u*1024*1024||
                    (command.flags&~(DxvaVp9Inter|DxvaVp9ShowFrame|DxvaVp9IntraOnly))||
                    command.reserved[0]||command.reserved[1]||command.reserved[2])
                    return {SubmissionStatus::InvalidRecording,0};
                const auto codec=work.inputs->videoCodecs.find(command.decoder);
                const auto source=buffers.find(command.bitstream);
                const auto destination=textures.find(command.output);
                if(codec==work.inputs->videoCodecs.end()||source==buffers.end()||destination==textures.end()||
                    codec->second->mode()!=VideoPacketMode::DxvaVp9)return {SubmissionStatus::InvalidResource,0};
                auto request=std::make_shared<NativeVideoFrame>(NativeVp9Frame{});
                auto &frame=std::get<NativeVp9Frame>(*request);
                frame.current={command.output,command.outputSlice,0};
                frame.flags=command.flags;
                for(std::size_t i=0;i<frame.references.size();++i){
                    const auto &reference=command.references[i];
                    if(reference.reserved||(!reference.texture&&reference.slice))
                        return {SubmissionStatus::InvalidRecording,0};
                    if(!reference.texture)continue;
                    const auto found=textures.find(reference.texture);
                    if(found==textures.end()||(reference.texture==command.output&&reference.slice==command.outputSlice)||
                        !isVideoSurface(found->second,reference.texture,reference.slice,codec->second->description()))
                        return {SubmissionStatus::InvalidResource,0};
                    frame.references[i]=reference;
                }
                VideoCodecPacket packet{command.bitstream,command.offset,command.bytes,command.output,0,0,command.outputSlice,0};
                const auto status=recordVideo(codec->second,packet,source->second,destination->second,request);
                if(status!=SubmissionStatus::Submitted)return {status,0};
                break;
            }
            case CommandOpcode::DecodeAv1: {
                if(modern)return fallbackModern();
                if(extent<sizeof(DecodeAv1Command))return {SubmissionStatus::InvalidRecording,0};
                DecodeAv1Command command{};std::memcpy(&command,cursor,sizeof(command));
                const auto tileBytes=std::uint64_t(command.tileCount)*sizeof(DxvaSliceRange);
                if(command.reserved||!command.tileCount||command.tileCount!=unsigned(command.picture.tileColumns)*command.picture.tileRows||
                    extent!=sizeof(command)+tileBytes||!command.bytes||command.bytes>64u*1024u*1024u||
                    (command.grainOutput&&!(command.picture.grain.flags&1u))||(!command.grainOutput&&command.grainSlice))
                    return {SubmissionStatus::InvalidRecording,0};
                const auto codec=work.inputs->videoCodecs.find(command.decoder);
                const auto source=buffers.find(command.bitstream);
                const auto destination=textures.find(command.output);
                if(codec==work.inputs->videoCodecs.end()||source==buffers.end()||destination==textures.end()||
                    codec->second->mode()!=VideoPacketMode::DxvaAv1||
                    !validDxvaAv1Picture(codec->second->description(),command.picture))
                    return {SubmissionStatus::InvalidResource,0};
                auto request=std::make_shared<NativeVideoFrame>(NativeAv1Frame{});
                auto &frame=std::get<NativeAv1Frame>(*request);
                frame.current={command.output,command.outputSlice,0};
                frame.picture=command.picture;
                frame.tiles.resize(command.tileCount);
                std::memcpy(frame.tiles.data(),cursor+sizeof(command),tileBytes);
                if(command.grainOutput){
                    const auto found=textures.find(command.grainOutput);
                    if(found==textures.end()||(command.grainOutput==command.output&&command.grainSlice==command.outputSlice)||
                        !isVideoSurface(found->second,command.grainOutput,command.grainSlice,codec->second->description()))
                        return {SubmissionStatus::InvalidResource,0};
                    auto *grain=new NativeTextureStorage(found->second);
                    grain->retain();
                    frame.grainTexture=std::shared_ptr<const NativeTextureStorage>(grain,[](const NativeTextureStorage *storage){
                        storage->release();delete storage;
                    });
                    frame.grainSlice=command.grainSlice;
                }
                for(std::size_t i=0;i<frame.references.size();++i){
                    const auto &reference=command.references[i];
                    if(reference.reserved||(!reference.texture&&reference.slice))
                        return {SubmissionStatus::InvalidRecording,0};
                    if(!reference.texture)continue;
                    const auto found=textures.find(reference.texture);
                    if(found==textures.end()||(reference.texture==command.output&&reference.slice==command.outputSlice)||
                        (reference.texture==command.grainOutput&&reference.slice==command.grainSlice)||
                        !isVideoSurface(found->second,reference.texture,reference.slice,codec->second->description()))
                        return {SubmissionStatus::InvalidResource,0};
                    frame.references[i]=reference;
                }
                VideoCodecPacket packet{command.bitstream,command.offset,command.bytes,command.output,0,0,command.outputSlice,0};
                const auto status=recordVideo(codec->second,packet,source->second,destination->second,request);
                if(status!=SubmissionStatus::Submitted)return {status,0};
                break;
            }
            case CommandOpcode::GDeflate: {
                if(modern)return fallbackModern();
                if(extent!=sizeof(GDeflateCommand))return {SubmissionStatus::InvalidRecording,0};
                GDeflateCommand command{};std::memcpy(&command,cursor,sizeof(command));
                if(!command.streams||command.streams>UINT16_MAX||!command.inputBytes||command.inputBytes>UINT32_MAX||
                    !command.outputBytes||command.outputBytes>UINT32_MAX||
                    ((command.input|command.output|command.control|command.inputBytes|command.outputBytes)&3u))
                    return {SubmissionStatus::InvalidRecording,0};
                const auto controlBytes=gdeflateControlBytes(command.streams),scratchBytes=gdeflateScratchBytes(command.streams);
                if(command.controlBytes<controlBytes)return {SubmissionStatus::InvalidRecording,0};
                const auto &found=computePipelines.lookup(command.pipeline);
                if(!found||!found->state)return {SubmissionStatus::InvalidResource,0};
                const auto &decoder=*found;
                const auto &root=*decoder.root;
                if(decoder.threadsPerGroup.width!=32||decoder.threadsPerGroup.height!=1||decoder.threadsPerGroup.depth!=1||
                    root.arguments.size()!=1||root.arguments[0].type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE||
                    root.arguments[0].rangeCount!=2||root.arguments[0].offset>root.argumentBytes||
                    sizeof(std::uint64_t)>root.argumentBytes-root.arguments[0].offset||root.ranges.size()!=2||
                    root.ranges[0].type!=D3D12_DESCRIPTOR_RANGE_TYPE_SRV||root.ranges[0].count!=1||
                    root.ranges[0].shaderRegister||root.ranges[0].registerSpace||root.ranges[0].offset||
                    root.ranges[1].type!=D3D12_DESCRIPTOR_RANGE_TYPE_UAV||root.ranges[1].count!=3||
                    root.ranges[1].shaderRegister||root.ranges[1].registerSpace||root.ranges[1].offset!=1)
                    return {SubmissionStatus::InvalidResource,0};
                NSUInteger inputOffset=0,outputOffset=0,controlOffset=0;
                const auto *input=addresses.resolve(command.input,command.inputBytes,inputOffset);
                const auto *output=addresses.resolve(command.output,command.outputBytes,outputOffset,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                const auto *control=addresses.resolve(command.control,controlBytes,controlOffset);
                if(!input||!output||!control)return {SubmissionStatus::InvalidResource,0};
                PreparedIndirect scratchStorage;
                scratchStorage.buffer=[queue_.device newBufferWithLength:scratchBytes options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
                if(!scratchStorage.buffer)return {SubmissionStatus::MetalFailure,0};
                const BufferResource slices[]={{input->native,inputOffset,command.inputBytes},
                    {scratchStorage.buffer,0,controlBytes},{output->native,outputOffset,command.outputBytes},
                    {scratchStorage.buffer,controlBytes,4*command.streams}};
                const auto overlaps=[](const BufferResource &a,const BufferResource &b){
                    return a.native==b.native&&a.baseOffset<b.baseOffset+b.length&&b.baseOffset<a.baseOffset+a.length;
                };
                const BufferResource sourceControl{control->native,controlOffset,controlBytes};
                for(unsigned i=0;i<std::size(slices);++i){
                    for(unsigned j=i+1;j<std::size(slices);++j)
                        if(overlaps(slices[i],slices[j]))return {SubmissionStatus::InvalidResource,0};
                    if(i&&overlaps(slices[i],sourceControl))return {SubmissionStatus::InvalidResource,0};
                }
                std::array<NativeView,4> views{};
                struct GDeflateDispatchBindings {std::uint64_t records[12];std::uint32_t streams,reserved;};
                GDeflateDispatchBindings bindings{};
                bindings.streams=static_cast<std::uint32_t>(command.streams);
                for(unsigned i=0;i<views.size();++i){
                    auto &view=views[i];auto &description=view.description;
                    description.kind=i?ViewKind::UnorderedAccess:ViewKind::ShaderResource;
                    description.dimension=1;description.format=DXGI_FORMAT_R32_TYPELESS;description.flags=1;
                    description.elementCount=static_cast<std::uint32_t>(slices[i].length/4);
                    if(!makeBufferView(slices[i],nullptr,view))return {SubmissionStatus::InvalidResource,0};
                    std::memcpy(bindings.records+3*i,view.record,sizeof(view.record));
                }
                PreparedIndirect descriptorStorage;
                descriptorStorage.buffer=[queue_.device newBufferWithBytes:&bindings length:sizeof(bindings)
                    options:MTLResourceStorageModeShared|MTLResourceHazardTrackingModeTracked];
                if(!descriptorStorage.buffer)return {SubmissionStatus::MetalFailure,0};
                const auto tableAddress=descriptorStorage.buffer.gpuAddress;
                std::vector<std::byte> arguments(root.argumentBytes);
                std::memcpy(arguments.data()+root.arguments[0].offset,&tableAddress,sizeof(tableAddress));
                addShaderAccess(input->native,false,D3D12_SHADER_VISIBILITY_ALL);
                addShaderAccess(control->native,false,D3D12_SHADER_VISIBILITY_ALL);
                addShaderAccess(output->native,true,D3D12_SHADER_VISIBILITY_ALL);
                auto blit=[submission blitCommandEncoder];
                if(!blit)return {SubmissionStatus::MetalFailure,0};
                blit.label=@"D3D12 GDeflate work queues";
                if(priorGPU)[blit waitForFence:lifetime->orderingFence];
                [blit copyFromBuffer:descriptorStorage.buffer sourceOffset:offsetof(GDeflateDispatchBindings,streams)
                    toBuffer:scratchStorage.buffer destinationOffset:0 size:sizeof(bindings.streams)];
                [blit copyFromBuffer:control->native sourceOffset:controlOffset+sizeof(bindings.streams) toBuffer:scratchStorage.buffer
                    destinationOffset:sizeof(bindings.streams) size:controlBytes-sizeof(bindings.streams)];
                [blit fillBuffer:scratchStorage.buffer range:NSMakeRange(controlBytes,4*command.streams) value:0];
                [blit updateFence:lifetime->orderingFence];[blit endEncoding];
                auto encoder=[submission computeCommandEncoder];
                if(!encoder)return {SubmissionStatus::MetalFailure,0};
                encoder.label=@"D3D12 DirectStorage GDeflate";
                [encoder waitForFence:lifetime->orderingFence];
                [encoder setComputePipelineState:decoder.state];
                [encoder setBytes:arguments.data() length:arguments.size() atIndex:kIRArgumentBufferBindPoint];
                [encoder useResource:descriptorStorage.buffer usage:MTLResourceUsageRead];
                [encoder useResource:input->native usage:MTLResourceUsageRead];
                [encoder useResource:output->native usage:MTLResourceUsageRead|MTLResourceUsageWrite];
                [encoder useResource:scratchStorage.buffer usage:MTLResourceUsageRead|MTLResourceUsageWrite];
                for(unsigned i=0;i<views.size();++i)if(views[i].texture)
                    [encoder useResource:views[i].texture usage:i?MTLResourceUsageRead|MTLResourceUsageWrite:MTLResourceUsageRead];
                const auto groups=(command.outputBytes+65535)/65536+command.streams-1;
                [encoder dispatchThreadgroups:MTLSizeMake(groups,1,1) threadsPerThreadgroup:decoder.threadsPerGroup];
                [encoder updateFence:lifetime->orderingFence];[encoder endEncoding];
                priorGPU=waitNext=true;break;
            }
            case CommandOpcode::SetWorkGraphProgram: {
                if(modern)return fallbackModern();
                if(extent!=sizeof(WorkGraphSetProgramCommand))return {SubmissionStatus::InvalidRecording,0};
                std::memcpy(&graphBinding,cursor,sizeof(graphBinding));
                const auto &identifier=graphBinding.identifier;
                const auto &found=work.inputs->stateObjects.lookup(identifier.object);
                if(identifier.tag!=workGraphProgramTag||!found||
                    identifier.index>=found->workGraphs.size())return {SubmissionStatus::InvalidResource,0};
                graphProgram=found->workGraphs[identifier.index];
                lifetime->workGraphs.push_back(graphProgram);
                break;
            }
            case CommandOpcode::DispatchGraph: {
                if(modern)return fallbackModern();
                if(extent<sizeof(WorkGraphDispatchCommand)||!graphProgram)return {SubmissionStatus::InvalidRecording,0};
                if(!statistics.empty()||capturedPredicate.buffer)return {SubmissionStatus::UnsupportedCommand,0};
                WorkGraphDispatchCommand command{};std::memcpy(&command,cursor,sizeof(command));
                for(const auto &root:graphProgram->globalRoots)
                    if(root&&!computeRoot.matchesPipelineLayout(*root))return {SubmissionStatus::InvalidResource,0};
                if(computeRoot.signature){
                    if(!prepareShaderViews(computeRoot,*computeRoot.signature,heaps))return {SubmissionStatus::MetalFailure,0};
                    lifetime->boundRoots.push_back(computeRoot.signature);
                }else activeResources.clear();
                const bool localArguments=std::any_of(graphProgram->localRoots.begin(),graphProgram->localRoots.end(),
                    [](const auto &root){return bool(root);});
                if(localArguments&&heaps[0]&&!prepareShaderRange(*heaps[0],0,heaps[0]->descriptorCount,
                    UINT32_MAX,D3D12_SHADER_VISIBILITY_ALL))return {SubmissionStatus::MetalFailure,0};
                if(localArguments||command.mode==1||command.mode==3)for(const auto &entry:buffers)
                    if(!entry.second.transportAnchor)addShaderAccess(entry.second.native,localArguments,D3D12_SHADER_VISIBILITY_ALL);
                retainSamplers();
                std::vector<std::byte> graphArguments;
                if(graphProgram->recordRoot){
                    const auto hasRoot=std::any_of(graphProgram->globalRoots.begin(),graphProgram->globalRoots.end(),
                        [](const auto &root){return bool(root);});
                    const auto lockAddress=graphProgram->recordRoot->atomic64Lock.gpuAddress;
                    const RootState::CompanionArgument tools[]={
                        {D3D12_ROOT_PARAMETER_TYPE_UAV,&lockAddress,sizeof(lockAddress)},
                        {D3D12_ROOT_PARAMETER_TYPE_UAV,&graphBinding.backingAddress,sizeof(graphBinding.backingAddress)}};
                    const RootState empty;
                    const auto &source=hasRoot?computeRoot:empty;
                    const auto toolCount=graphProgram->recordRootAddsLock?2u:1u;
                    if(!lockAddress||!source.companionArguments(*graphProgram->recordRoot,tools+2-toolCount,toolCount,graphArguments))
                        return {SubmissionStatus::InvalidResource,0};
                    lifetime->boundRoots.push_back(graphProgram->recordRoot);
                }
                const auto &rootValues=graphProgram->recordRoot?graphArguments:computeRoot.values;
                const auto rootBytes=std::max<std::size_t>(rootValues.size(),8);
                auto arguments=lifetime->transientStorage.allocate(queue_.device,rootBytes,16);
                if(!arguments.buffer)return {SubmissionStatus::MetalFailure,0};
                auto *argumentData=static_cast<std::byte *>(arguments.buffer.contents)+arguments.offset;
                std::memset(argumentData,0,rootBytes);
                if(!rootValues.empty())std::memcpy(argumentData,rootValues.data(),rootValues.size());
                auto encoder=[submission computeCommandEncoder];
                if(!encoder)return {SubmissionStatus::MetalFailure,0};
                encoder.label=@"D3D12 native work graph";
                if(priorGPU)[encoder waitForFence:lifetime->orderingFence];
                registerComputeAccesses(encoder,false);
                for(unsigned i=0;i<2;++i)
                    [encoder setBuffer:heaps[i]?heaps[i]->native:nil offset:heaps[i]?heaps[i]->baseOffset:0 atIndex:i];
                if(computeRoot.signature&&computeRoot.signature->staticSamplers)
                    [encoder useResource:computeRoot.signature->staticSamplers usage:MTLResourceUsageRead];
                if(graphProgram->recordRoot&&graphProgram->recordRoot->staticSamplers)
                    [encoder useResource:graphProgram->recordRoot->staticSamplers usage:MTLResourceUsageRead];
                if(graphProgram->recordRoot&&graphProgram->recordRoot->atomic64Lock)
                    [encoder useResource:graphProgram->recordRoot->atomic64Lock usage:MTLResourceUsageRead|MTLResourceUsageWrite];
                [encoder setBuffer:arguments.buffer offset:arguments.offset atIndex:kIRArgumentBufferBindPoint];
                [encoder useResource:arguments.buffer usage:MTLResourceUsageRead];
                const auto status=encodeNativeWorkGraph(encoder,queue_.device,lifetime->transientStorage,lifetime->workGraphCommands,
                    *graphProgram,graphBinding,command,cursor+sizeof(command),extent-sizeof(command),addresses);
                if(status==SubmissionStatus::Submitted)[encoder updateFence:lifetime->orderingFence];
                [encoder endEncoding];
                if(status!=SubmissionStatus::Submitted)return {status,0};
                priorGPU=waitNext=true;
                if(!flushViewBackings())return {SubmissionStatus::MetalFailure,0};
                break;
            }
            case CommandOpcode::SetPipelineState1: {
                if(extent!=sizeof(ObjectCommand))return {SubmissionStatus::InvalidRecording,0};
                ObjectCommand command{};std::memcpy(&command,cursor,sizeof(command));
                const auto &found=work.inputs->stateObjects.lookup(command.object);
                if(!found||found->type!=D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE)
                    return {SubmissionStatus::InvalidResource,0};
                raytracingPipeline=found;break;
            }
            case CommandOpcode::DispatchRays: {
                if(modern)return fallbackModern();
                if(extent!=sizeof(RaytracingDispatchCommand))return {SubmissionStatus::InvalidRecording,0};
                RaytracingDispatchCommand command{};std::memcpy(&command,cursor,sizeof(command));
                const auto status=encodeRayDispatch(&command,nullptr,nullptr,nullptr,nullptr);
                if(status!=SubmissionStatus::Submitted)return {status,0};
                break;
            }
            case CommandOpcode::BuildRaytracingAccelerationStructure:
            case CommandOpcode::CopyRaytracingAccelerationStructure:
            case CommandOpcode::EmitRaytracingAccelerationStructurePostbuildInfo: {
                if(modern)return fallbackModern();
                RaytracingBuildCommand build{};RaytracingEmitCommand emit{};RaytracingCopyCommand copy{};
                std::vector<RaytracingGeometryWire> geometry;
                std::vector<RaytracingPostbuildWire> postbuild;
                std::vector<std::uint64_t> sources;
                if(opcode==CommandOpcode::BuildRaytracingAccelerationStructure){
                    if(extent<sizeof(build))return {SubmissionStatus::InvalidRecording,0};
                    std::memcpy(&build,cursor,sizeof(build));
                    const auto count=build.inputs.type==1?build.inputs.count:0u;
                    const auto geometryBytes=std::uint64_t(count)*sizeof(RaytracingGeometryWire);
                    const auto postbuildBytes=std::uint64_t(build.postbuildCount)*sizeof(RaytracingPostbuildWire);
                    if(extent!=sizeof(build)+geometryBytes+postbuildBytes)return {SubmissionStatus::InvalidRecording,0};
                    geometry.resize(count);postbuild.resize(build.postbuildCount);
                    if(geometryBytes)std::memcpy(geometry.data(),cursor+sizeof(build),geometryBytes);
                    if(postbuildBytes)std::memcpy(postbuild.data(),cursor+sizeof(build)+geometryBytes,postbuildBytes);
                }else if(opcode==CommandOpcode::CopyRaytracingAccelerationStructure){
                    if(extent!=sizeof(copy))return {SubmissionStatus::InvalidRecording,0};
                    std::memcpy(&copy,cursor,sizeof(copy));
                }else{
                    if(extent<sizeof(emit))return {SubmissionStatus::InvalidRecording,0};
                    std::memcpy(&emit,cursor,sizeof(emit));
                    if(extent!=sizeof(emit)+std::uint64_t(emit.count)*8)return {SubmissionStatus::InvalidRecording,0};
                    sources.resize(emit.count);
                    if(emit.count)std::memcpy(sources.data(),cursor+sizeof(emit),sources.size()*8);
                }
                if(!context.raytracing)context.raytracing=std::make_shared<NativeRaytracingKernels>(*work.inputs->device);
                lifetime->raytracing=context.raytracing;
                if(opcode==CommandOpcode::CopyRaytracingAccelerationStructure&&copy.mode==4){
                    if(copy.reserved||(copy.source&255)||(copy.destination&255)||!copy.source||!copy.destination||
                        copy.source==copy.destination)return {SubmissionStatus::InvalidResource,0};
                    closeDirectCompute();closeDirectRender();directBlit.finish();
                    auto readSource=[&](std::uint64_t bytes,id<MTLBuffer> target,NSUInteger targetOffset){
                        NSUInteger offset=0;
                        const auto *source=addresses.resolve(copy.source,bytes,offset);
                        return source&&source->descriptorType==UINT32_MAX&&!source->transportAnchor&&!source->queueCompletion&&
                            source->native&&offset<=source->native.length&&bytes<=source->native.length-offset&&
                            encodeBufferCopy(submission,source->native,offset,target,targetOffset,bytes,lifetime->orderingFence,priorGPU)&&finishArgumentPhase();
                    };
                    auto headerData=lifetime->transientStorage.allocate(queue_.device,sizeof(SerializedAccelerationHeader),16);
                    if(!headerData.buffer||!readSource(sizeof(SerializedAccelerationHeader),headerData.buffer,headerData.offset))
                        return {SubmissionStatus::InvalidResource,0};
                    SerializedAccelerationHeader header{};
                    if(!context.raytracing->serializedHeader(static_cast<const std::byte *>(headerData.buffer.contents)+headerData.offset,
                        sizeof(header),header))return {SubmissionStatus::InvalidResource,0};
                    NSUInteger sourceOffset=0;
                    const auto *source=addresses.resolve(copy.source,header.serializedBytes,sourceOffset);
                    if(!source||source->descriptorType!=UINT32_MAX||source->transportAnchor||source->queueCompletion||
                        !source->native||sourceOffset>source->native.length||header.serializedBytes>source->native.length-sourceOffset)
                        return {SubmissionStatus::InvalidResource,0};
                    auto serialized=std::make_shared<NativeSerializedAcceleration>();
                    serialized->data=work.inputs->device->newBuffer(header.serializedBytes,
                        MTLResourceStorageModeShared|MTLResourceHazardTrackingModeTracked,serialized->memory);
                    if(!serialized->data)return {SubmissionStatus::MetalFailure,0};
                    lifetime->serializedAccelerations.push_back(serialized);
                    if(!readSource(header.serializedBytes,serialized->data,0))return {SubmissionStatus::MetalFailure,0};
                    auto encoder=raytracingEncoder(@"D3D12 acceleration structure deserialization");
                    if(!encoder)return {SubmissionStatus::MetalFailure,0};
                    const auto resume=[&]()->id<MTL4ComputeCommandEncoder>{
                        if(!finishArgumentPhase())return nil;
                        return raytracingEncoder(@"D3D12 acceleration structure deserialization");
                    };
                    if(!context.raytracing->deserialize(copy,header,*serialized,addresses,encoder,context.computeTable,
                        lifetime->transientStorage,modernResource,lifetime->accelerationVisualizations,resume))
                        return {SubmissionStatus::InvalidResource,0};
                    break;
                }
                auto encoder=raytracingEncoder(@"D3D12 acceleration structure");
                if(!encoder)return {SubmissionStatus::MetalFailure,0};
                if(opcode==CommandOpcode::BuildRaytracingAccelerationStructure&&build.inputs.type==0)
                    for(const auto &item:buffers)
                        if((item.second.accelerationStructures&&item.second.accelerationStructures->hasStructures())||build.layout)modernResource(item.second.native);
                const auto success=opcode==CommandOpcode::BuildRaytracingAccelerationStructure?
                    context.raytracing->build(build,geometry.data(),postbuild.data(),addresses,encoder,context.computeTable,
                        lifetime->transientStorage,modernResource,lifetime->accelerationVisualizations):
                    opcode==CommandOpcode::CopyRaytracingAccelerationStructure?
                    context.raytracing->copy(copy,addresses,encoder,context.computeTable,lifetime->transientStorage,modernResource,lifetime->accelerationVisualizations):
                    context.raytracing->emit(emit,sources.data(),addresses,encoder,context.computeTable,
                        lifetime->transientStorage,modernResource);
                if(!success)return {SubmissionStatus::InvalidResource,0};
                break;
            }
            case CommandOpcode::BeginQuery:
            case CommandOpcode::EndQuery: {
                if (extent != sizeof(QueryCommand)) return {SubmissionStatus::InvalidRecording, 0};
                QueryCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                const auto found = queries.find(command.heap);
                if (found == queries.end() || !found->second->accepts(command.type) || command.index >= found->second->count)
                    return {SubmissionStatus::InvalidResource, 0};
                const auto &query = found->second;
                if(command.type==VideoDecodeStatisticsQuery){
                    if(modern)return fallbackModern();
                    if(opcode!=CommandOpcode::EndQuery||!decodedInList||!nativeVideo)
                        return {SubmissionStatus::InvalidRecording,0};
                    const auto result=nativeVideo->statistics(queue_.device,lifetime->transientStorage);
                    if(!result.native||!copyBytes(result.native,result.baseOffset,query->videoDecode,
                        std::uint64_t(command.index)*sizeof(VideoDecodeStatistics),sizeof(VideoDecodeStatistics)))
                        return {SubmissionStatus::MetalFailure,0};
                    lifetime->queryHeaps.push_back(query);priorGPU=waitNext=true;
                } else if (command.type == 2) {
                    if (opcode == CommandOpcode::BeginQuery) return {SubmissionStatus::InvalidRecording, 0};
                    if (!recordNativeTimestamp(query,command.index,1,nil,0))
                        return {SubmissionStatus::MetalFailure, 0};
                    lifetime->queryHeaps.push_back(query);
                } else if(query->streamOutput){
                    auto active=std::find_if(streamQueries.begin(),streamQueries.end(),[&](const auto &q){
                        return q.heap==query&&q.index==command.index;
                    });
                    if(opcode==CommandOpcode::BeginQuery){
                        if(active!=streamQueries.end())return {SubmissionStatus::InvalidRecording,0};
                        if(!resetStreamOutput(submission,*query,command.index,lifetime->orderingFence,priorGPU))
                            return {SubmissionStatus::MetalFailure,0};
                        streamQueries.push_back({query,command.index,command.type});
                        lifetime->queryHeaps.push_back(query);priorGPU=true;waitNext=true;
                    }else{
                        if(active==streamQueries.end()||active->type!=command.type)return {SubmissionStatus::InvalidRecording,0};
                        streamQueries.erase(active);
                    }
                } else if(query->statistics){
                    auto active=std::find_if(statistics.begin(),statistics.end(),[&](const auto &q){
                        return q.heap==query&&q.index==command.index;
                    });
                    if(opcode==CommandOpcode::BeginQuery){
                        if(active!=statistics.end())return {SubmissionStatus::InvalidRecording,0};
                        if(!resetStatistics(submission,query->statistics,
                            std::uint64_t(command.index)*PipelineStatisticsFields*8,lifetime->orderingFence,priorGPU))
                            return {SubmissionStatus::MetalFailure,0};
                        statistics.push_back({query,command.index,command.type});
                        lifetime->queryHeaps.push_back(query);priorGPU=true;waitNext=true;
                    }else{
                        if(active==statistics.end()||active->type!=command.type)return {SubmissionStatus::InvalidRecording,0};
                        statistics.erase(active);
                    }
                } else if (opcode == CommandOpcode::BeginQuery) {
                    if(std::any_of(visibility.begin(),visibility.end(),[&](const auto &active){
                        return active.heap==query&&active.index==command.index;
                    }))return {SubmissionStatus::InvalidRecording,0};
                    if (!resetVisibility(submission, *query, command.index, lifetime->orderingFence, priorGPU))
                        return {SubmissionStatus::MetalFailure, 0};
                    visibility.push_back({query,command.index,command.type});
                    lifetime->queryHeaps.push_back(query);
                    priorGPU = true; waitNext = true;
                } else {
                    auto active=std::find_if(visibility.begin(),visibility.end(),[&](const auto &q){
                        return q.heap==query&&q.index==command.index&&q.type==command.type;
                    });
                    if(active==visibility.end())
                        return {SubmissionStatus::InvalidRecording, 0};
                    visibility.erase(active);
                }
                break;
            }
            case CommandOpcode::ResolveQueryData: {
                if (extent != sizeof(ResolveQueryCommand)) return {SubmissionStatus::InvalidRecording, 0};
                ResolveQueryCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                const auto found = queries.find(command.heap);
                const auto dst = buffers.find(command.destination);
                const auto fields=command.type==3?LegacyPipelineStatisticsFields:command.type==10?PipelineStatisticsFields:
                    command.type==VideoDecodeStatisticsQuery?sizeof(VideoDecodeStatistics)/8:
                    command.type>=4&&command.type<=7?2u:1u;
                if (found == queries.end() || dst == buffers.end() || !found->second->accepts(command.type) ||
                    command.first > found->second->count || command.count > found->second->count-command.first ||
                    command.offset % 8 || command.offset > dst->second.length ||
                    std::uint64_t(command.count)*fields*8 > dst->second.length-command.offset)
                    return {SubmissionStatus::InvalidResource, 0};
                if (!command.count) break;
                if(std::any_of(visibility.begin(),visibility.end(),[&](const auto &active){
                    return active.heap==found->second&&active.index>=command.first&&active.index-command.first<command.count;
                }))
                    return {SubmissionStatus::InvalidRecording, 0};
                if(std::any_of(statistics.begin(),statistics.end(),[&](const auto &active){
                    return active.heap==found->second&&active.index>=command.first&&active.index-command.first<command.count;
                }))return {SubmissionStatus::InvalidRecording,0};
                if(std::any_of(streamQueries.begin(),streamQueries.end(),[&](const auto &active){
                    return active.heap==found->second&&active.index>=command.first&&active.index-command.first<command.count;
                }))return {SubmissionStatus::InvalidRecording,0};
                const auto &query = *found->second;
                const auto offset = dst->second.baseOffset + command.offset;
                if(query.videoDecode){
                    if(modern)return fallbackModern();
                    if(!copyBytes(query.videoDecode,std::uint64_t(command.first)*sizeof(VideoDecodeStatistics),
                        dst->second.native,offset,std::uint64_t(command.count)*sizeof(VideoDecodeStatistics)))
                        return {SubmissionStatus::MetalFailure,0};
                    lifetime->queryHeaps.push_back(found->second);priorGPU=waitNext=true;
                    break;
                }
                bool ok = !query.timestamps.empty() ? recordNativeTimestamp(found->second,command.first,command.count,dst->second.native,
                    offset) : query.statistics?
                    resolveStatistics(submission,query,command.type,command.first,command.count,dst->second.native,
                        offset,lifetime->orderingFence,priorGPU):query.streamOutput?
                    resolveStreamOutput(submission,query,command.first,command.count,dst->second.native,
                        offset,lifetime->orderingFence,priorGPU):
                    resolveVisibility(submission,query,command.type,command.first,command.count,dst->second.native,
                        offset,lifetime->orderingFence,priorGPU);
                if (!ok) return {SubmissionStatus::MetalFailure, 0};
                lifetime->queryHeaps.push_back(found->second);
                priorGPU = true; waitNext = !query.timestamps.empty();
                break;
            }
            case CommandOpcode::SetPredication: {
                if (extent != sizeof(PredicationCommand)) return {SubmissionStatus::InvalidRecording, 0};
                PredicationCommand c{};
                std::memcpy(&c, cursor, sizeof(c));
                [capturedPredicate.buffer release];
                capturedPredicate.buffer = nil;
                if (!c.resource) break;
                const auto source = buffers.find(c.resource);
                if (source == buffers.end()) return {SubmissionStatus::InvalidResource, 0};
                capturedPredicate.buffer = indirect_->capturePredicate(submission, source->second,
                    c.offset, c.operation, lifetime->orderingFence, priorGPU);
                if (!capturedPredicate.buffer) return {SubmissionStatus::MetalFailure, 0};
                priorGPU = true; waitNext = false;
                break;
            }
            case CommandOpcode::WriteBufferImmediate: {
                ImmediateWriteCommand c{};
                if (extent < sizeof(c)) return {SubmissionStatus::InvalidRecording,0};
                std::memcpy(&c,cursor,sizeof(c));
                if (!c.count || c.maximumMode > 2 ||
                    extent != sizeof(c) + std::uint64_t(c.count) * sizeof(ImmediateWriteEntry))
                    return {SubmissionStatus::InvalidRecording,0};
                auto *entries = reinterpret_cast<const ImmediateWriteEntry *>(cursor + sizeof(c));
                std::vector<std::pair<const BufferResource *,NSUInteger>> targets;
                std::vector<std::uint32_t> values;
                targets.reserve(c.count); values.reserve(c.count);
                std::uint32_t maxMode = 0;
                for (std::uint32_t i = 0; i < c.count; ++i) {
                    NSUInteger offset = 0;
                    if (entries[i].mode > 2 || (entries[i].address & 3))
                        return {SubmissionStatus::InvalidRecording,0};
                    auto *target = addresses.resolve(entries[i].address,4,offset);
                    if (!target) return {SubmissionStatus::InvalidResource,0};
                    targets.emplace_back(target,offset);
                    values.push_back(entries[i].value);
                    maxMode = std::max(maxMode,entries[i].mode);
                }
                if (maxMode != c.maximumMode) return {SubmissionStatus::InvalidRecording,0};
                auto data = [queue_.device newBufferWithBytes:values.data() length:values.size()*4
                    options:MTLResourceStorageModeShared];
                if (!data) return {SubmissionStatus::MetalFailure,0};
                auto encoder = [submission blitCommandEncoder];
                if (!encoder) { [data release]; return {SubmissionStatus::MetalFailure,0}; }
                if (priorGPU) [encoder waitForFence:lifetime->orderingFence];
                // WriteBufferImmediate is not predicated in D3D12. Encode in
                // input order, even when multiple entries address one DWORD.
                for (std::uint32_t i = 0; i < c.count; ++i)
                    [encoder copyFromBuffer:data sourceOffset:NSUInteger(i)*4 toBuffer:targets[i].first->native
                        destinationOffset:targets[i].second size:4];
                [encoder updateFence:lifetime->orderingFence];
                [encoder endEncoding];
                [data release];
                priorGPU = true; waitNext = true;
                break;
            }
            case CommandOpcode::AtomicCopyBufferRegion:
            case CommandOpcode::CopyBufferRegion: {
                if (extent != sizeof(CopyBufferCommand))
                    return {SubmissionStatus::InvalidRecording, 0};
                CopyBufferCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                auto source = buffers.find(command.source);
                auto destination = buffers.find(command.destination);
                if (source == buffers.end() || destination == buffers.end() ||
                    command.sourceOffset > source->second.length ||
                    command.byteCount > source->second.length - command.sourceOffset ||
                    command.destinationOffset > destination->second.length ||
                    command.byteCount > destination->second.length - command.destinationOffset)
                    return {SubmissionStatus::InvalidResource, 0};
                if(opcode==CommandOpcode::AtomicCopyBufferRegion){
                    if(command.byteCount!=4||(((source->second.baseOffset+command.sourceOffset)|
                        (destination->second.baseOffset+command.destinationOffset))&3))
                        return {SubmissionStatus::InvalidRecording,0};
                    atomicAcquired.swap(pendingAtomicAcquires);pendingAtomicAcquires.clear();
                    atomicAcquiredAll=pendingAtomicAll;pendingAtomicAll=false;
                    if(!copyCoherent(source->second,command.sourceOffset,destination->second,
                        command.destinationOffset,command.byteCount))return {SubmissionStatus::MetalFailure,0};
                    if(atomicAcquiredAll){
                        for(auto id:preparedMapped)if(!dirtyMapped.count(id))atomicAcquired.insert(id);
                    }
                    for(auto id:atomicAcquired)if(!dirtyMapped.count(id))preparedMapped.erase(id);
                }else if((atomicAcquiredAll||atomicAcquired.count(command.source))&&
                        source->second.native.storageMode==MTLStorageModeShared){
                    if(!copyCoherent(source->second,command.sourceOffset,destination->second,
                        command.destinationOffset,command.byteCount))return {SubmissionStatus::MetalFailure,0};
                }else{
                    if(!copyBytes(source->second.native,source->second.baseOffset+command.sourceOffset,
                        destination->second.native,destination->second.baseOffset+command.destinationOffset,command.byteCount,true))
                        return {SubmissionStatus::MetalFailure,0};
                    if(command.byteCount){priorGPU=true;waitNext=false;}
                }
                break;
            }
            case CommandOpcode::CopyResource: {
                if (extent != sizeof(CopyResourceCommand))
                    return {SubmissionStatus::InvalidRecording, 0};
                CopyResourceCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                const auto src = buffers.find(command.source), dst = buffers.find(command.destination);
                if (src == buffers.end() && dst == buffers.end()) {
                    if(directBlit.finish())waitNext=true;
                    const auto st = textures.find(command.source), dt = textures.find(command.destination);
                    if (st == textures.end() || dt == textures.end())
                        return {SubmissionStatus::InvalidResource, 0};
                    if(!prepareMapped(command.source,false)||!prepareMapped(command.destination,true))
                        return {SubmissionStatus::MetalFailure,0};
                    const auto source=st->second.primary,destination=dt->second.primary;
                    const bool planar=st->second.chroma||dt->second.chroma;
                    if(planar&&(!st->second.chroma||!dt->second.chroma||st->second.format!=dt->second.format))
                        break;
                    if (capturedPredicate.buffer||source.pixelFormat!=destination.pixelFormat||
                        st->second.packed4444!=dt->second.packed4444) {
                        if(modern)finishModernRecording();
                        if(command.sourceFormat>=192||command.destinationFormat>=192)
                            return {SubmissionStatus::InvalidRecording,0};
                        const auto sourceFormat=st->second.feedback.format?UINT(DXGI_FORMAT_R32_UINT):st->second.format;
                        const auto destinationFormat=dt->second.feedback.format?UINT(DXGI_FORMAT_R32_UINT):dt->second.format;
                        const auto &sf=formatRecord(textureBitStorageFormat(static_cast<DXGI_FORMAT>(planarVideoPlaneFormat(sourceFormat,0))));
                        const auto &df=formatRecord(textureBitStorageFormat(static_cast<DXGI_FORMAT>(planarVideoPlaneFormat(destinationFormat,0))));
                        const auto sw=sf.isBlockCompressed()?sf.blockWidth:1u;
                        const auto sh=sf.isBlockCompressed()?sf.blockHeight:1u;
                        const auto dw=df.isBlockCompressed()?df.blockWidth:1u;
                        const auto dh=df.isBlockCompressed()?df.blockHeight:1u;
                        const auto sb=sf.isBlockCompressed()?sf.compressedBlockBytes():sf.ordinaryCastClass;
                        const auto db=df.isBlockCompressed()?df.compressedBlockBytes():df.ordinaryCastClass;
                        if(!sw||!sh||!dw||!dh||!sb||sb!=db||
                            (source.width+sw-1)/sw!=(destination.width+dw-1)/dw||
                            (source.height+sh-1)/sh!=(destination.height+dh-1)/dh||
                            source.depth!=destination.depth||source.arrayLength!=destination.arrayLength||
                            source.mipmapLevelCount!=destination.mipmapLevelCount||
                            source.sampleCount!=destination.sampleCount)
                            break;
                        if(source.sampleCount!=1)return {SubmissionStatus::UnsupportedCommand,0};
                        const auto planes = planar||source.pixelFormat==MTLPixelFormatDepth32Float_Stencil8?2u:1u;
                        const auto subresources = source.arrayLength * source.mipmapLevelCount * planes;
                        for (NSUInteger i = 0; i < subresources; ++i) {
                            CopyTextureCommand copy{};
                            copy.source.resource = command.source;
                            copy.source.layout = 0x40;
                            copy.source.format = sourceFormat;
                            copy.source.offset = i;
                            copy.destination.resource = command.destination;
                            copy.destination.layout = 0x40;
                            copy.destination.format = destinationFormat;
                            copy.destination.offset = i;
                            const auto status = encodeTextureRegion(submission,copy,buffers,textures,
                                lifetime->orderingFence,priorGPU || i != 0,indirect_.get(),capturedPredicate.buffer);
                            if (status != SubmissionStatus::Submitted) {
                                std::fprintf(stderr,"Native CopyResource subresource rejected: status=%u src=%u dst=%u index=%lu\n",
                                    static_cast<unsigned>(status),command.sourceFormat,command.destinationFormat,i);
                                return {status,0};
                            }
                        }
                    } else {
                        const auto copyTexture=[&](id<MTLTexture> from,id<MTLTexture> to,bool wait){
                            id<MTL4ComputeCommandEncoder> encoder=nil;
                            if(modern){
                                encoder=textureBlit(from,to);
                                if(!encoder)return SubmissionStatus::MetalFailure;
                            }
                            return encodeWholeTextureCopy(submission,from,to,lifetime->orderingFence,wait,encoder);
                        };
                        if(viewer_&&!modern&&!planar&&dt->second.poolBacking&&viewer_->textureSource(viewerKey_))
                            viewer_->capture(viewerPid_,viewerKey_,submission,destination,lifetime->orderingFence,true);
                        const auto status=copyTexture(source,destination,waitNext);
                        if(status!=SubmissionStatus::Submitted)return {status,0};
                        if(planar){
                            const auto chromaStatus=copyTexture(st->second.chroma,dt->second.chroma,true);
                            if(chromaStatus!=SubmissionStatus::Submitted)return {chromaStatus,0};
                        }
                    }
                    priorGPU = true; waitNext = false;
                    break;
                }
                if (src == buffers.end() || dst == buffers.end() || src->second.length != dst->second.length)
                    return {SubmissionStatus::UnsupportedCommand, 0};
                if (!copyBytes(src->second.native, src->second.baseOffset,
                    dst->second.native, dst->second.baseOffset, src->second.length,true))
                    return {SubmissionStatus::MetalFailure, 0};
                priorGPU = true;
                waitNext = false;
                break;
            }
            case CommandOpcode::CopyTextureRegion: {
                if (extent != sizeof(CopyTextureCommand)) return {SubmissionStatus::InvalidRecording, 0};
                CopyTextureCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                auto *batch=(!capturedPredicate.buffer&&!mappedTextures.count(command.source.resource)&&
                    !mappedTextures.count(command.destination.resource))?&directBlit:nullptr;
                if(modern&&(!batch||command.source.layout!=0x40||command.destination.layout!=0x40))
                    finishModernRecording();
                if(!batch&&directBlit.finish())waitNext=true;
                if(!prepareMapped(command.source.resource,false)||!prepareMapped(command.destination.resource,true))
                    return {SubmissionStatus::MetalFailure,0};
                const bool readback=command.source.layout==0x40&&command.destination.layout!=0x40;
                const auto encodeRegion=[&]{
                    const bool wait=waitNext||(priorGPU&&(capturedPredicate.buffer||readback));
                    return encodeTextureRegion(submission,command,buffers,textures,lifetime->orderingFence,
                        wait,indirect_.get(),capturedPredicate.buffer,batch,
                        resolves_.get(),&lifetime->transientStorage,&utilityBatch,modern?&textureBlit:nullptr);
                };
                auto status=encodeRegion();
                if(modern&&status==SubmissionStatus::UnsupportedCommand){
                    finishModernRecording();
                    status=encodeRegion();
                }
                if (status != SubmissionStatus::Submitted) {
                    std::fprintf(stderr,"Native CopyTextureRegion rejected: status=%u src=%llu fmt=%u layout=%u offset=%llu dst=%llu fmt=%u layout=%u offset=%llu box=%u xyz=%u,%u,%u\n",
                        static_cast<unsigned>(status),static_cast<unsigned long long>(command.source.resource),command.source.format,command.source.layout,
                        static_cast<unsigned long long>(command.source.offset),static_cast<unsigned long long>(command.destination.resource),
                        command.destination.format,command.destination.layout,static_cast<unsigned long long>(command.destination.offset),
                        command.hasBox,command.x,command.y,command.z);
                    for(const auto *loc:{&command.source,&command.destination})
                        std::fprintf(stderr,"Native copy footprint: resource=%llu virtual=%u,%u,%u physical=%u,%u,%u row=%u image=%u\n",
                            static_cast<unsigned long long>(loc->resource),loc->width,loc->height,loc->depth,
                            loc->physicalWidth,loc->physicalHeight,loc->physicalDepth,loc->rowPitch,loc->slicePitch);
                    return {status,0};
                }
                waitNext=false;
                if(viewer_&&!capturedPredicate.buffer&&readback){
                    auto source=textures.find(command.source.resource);
                    auto destination=buffers.find(command.destination.resource);
                    if(source!=textures.end()&&destination!=buffers.end()&&destination->second.native.storageMode==MTLStorageModeShared){
                        if(directBlit.finish())waitNext=true;
                        if(viewer_->capture(viewerPid_,viewerKey_,submission,source->second.primary,lifetime->orderingFence,false))
                            waitNext=true;
                    }
                }
                priorGPU = true;
                break;
            }
            case CommandOpcode::CopyTiles: {
                if(extent!=sizeof(CopyTilesCommand))return {SubmissionStatus::InvalidRecording,0};
                CopyTilesCommand command{};std::memcpy(&command,cursor,sizeof(command));
                const auto found=sparse.find(command.resource);
                SparseTileLayout ordinary;
                const SparseTileLayout *layout=nullptr;
                if(found!=sparse.end())layout=&found->second;
                else {
                    if(const auto buffer=buffers.find(command.resource);buffer!=buffers.end()){
                        if(!bufferTileLayout(buffer->second.length,ordinary))return {SubmissionStatus::InvalidResource,0};
                    }else if(const auto image=textures.find(command.resource);image!=textures.end()){
                        if(!textureTileLayout(image->second.primary,false,ordinary))return {SubmissionStatus::InvalidResource,0};
                    }else return {SubmissionStatus::InvalidResource,0};
                    layout=&ordinary;
                }
                const auto status=encodeSparseTileCopy(submission,command,*layout,buffers,textures,
                    lifetime->orderingFence,priorGPU,indirect_.get(),capturedPredicate.buffer,lifetime->transientStorage);
                if(status!=SubmissionStatus::Submitted)return {status,0};
                priorGPU=true;waitNext=false;
                break;
            }
            case CommandOpcode::GenerateMips: {
                if(modern)return fallbackModern();
                if(extent!=sizeof(GenerateMipsCommand))return {SubmissionStatus::InvalidRecording,0};
                GenerateMipsCommand command{};std::memcpy(&command,cursor,sizeof(command));
                ViewKey key{};std::memcpy(key.data(),&command.view,sizeof(command.view));
                const auto view=views.find(key);
                const auto resource=textures.find(command.view.resource);
                if(!view||view->description.kind!=ViewKind::ShaderResource||!view->texture||view->backing||
                    resource==textures.end()||resource->second.chroma||view->texture.sampleCount!=1||
                    !prepareMapped(command.view.resource,true))return {SubmissionStatus::InvalidResource,0};
                const auto status=encodeMipGeneration(submission,*work.inputs->device,view->texture,command.view.format,
                    lifetime->orderingFence,priorGPU,*indirect_,capturedPredicate.buffer,lifetime->scratchMemory);
                if(status!=SubmissionStatus::Submitted)return {status,0};
                priorGPU=true;waitNext=false;break;
            }
            case CommandOpcode::ColorBlit: {
                if(extent!=sizeof(ColorBlitCommand))return {SubmissionStatus::InvalidRecording,0};
                ColorBlitCommand command{};std::memcpy(&command,cursor,sizeof(command));
                const auto src=textures.find(command.source),dst=textures.find(command.destination);
                if(src==textures.end()||dst==textures.end()||src->second.chroma||dst->second.chroma||
                    !src->second.primary||!dst->second.primary)return {SubmissionStatus::InvalidResource,0};
                const auto source=src->second.primary,destination=dst->second.primary;
                if(!source.mipmapLevelCount||!destination.mipmapLevelCount||
                    !prepareMapped(command.source,false)||!prepareMapped(command.destination,true))
                    return {SubmissionStatus::InvalidResource,0};
                const bool opaque=src->second.format==88||src->second.format==92||src->second.format==93;
                if(!resolves_->blitColor(submission,source,command.sourceSubresource%source.mipmapLevelCount,
                    command.sourceSubresource/source.mipmapLevelCount,destination,
                    command.destinationSubresource%destination.mipmapLevelCount,
                    command.destinationSubresource/destination.mipmapLevelCount,command.sourceBox,command.destinationBox,
                    opaque,lifetime->orderingFence,priorGPU,capturedPredicate.buffer,lifetime->transientStorage))
                    return {SubmissionStatus::UnsupportedCommand,0};
                priorGPU=true;waitNext=false;
                break;
            }
            case CommandOpcode::ResolveSubresource:
            case CommandOpcode::ResolveSubresourceRegion: {
                ResolveRegionCommand command{};
                if (opcode == CommandOpcode::ResolveSubresource) {
                    if (extent != sizeof(ResolveTextureCommand)) return {SubmissionStatus::InvalidRecording,0};
                    ResolveTextureCommand full{};
                    std::memcpy(&full,cursor,sizeof(full));
                    command.destination=full.destination; command.destinationSubresource=full.destinationSubresource;
                    command.source=full.source;command.sourceSubresource=full.sourceSubresource;
                    command.format=full.format;command.mode=3;
                } else {
                    if (extent != sizeof(ResolveRegionCommand)) return {SubmissionStatus::InvalidRecording,0};
                    std::memcpy(&command,cursor,sizeof(command));
                }
                if(!prepareMapped(command.source,false)||!prepareMapped(command.destination,true))
                    return {SubmissionStatus::MetalFailure,0};
                bool encoded=false;
                const auto status=encodeMultisampleResolve(submission,command,buffers,textures,lifetime->orderingFence,priorGPU,resolves_.get(),indirect_.get(),capturedPredicate.buffer,encoded,
                    lifetime->transientStorage,utilityBatch);
                if (status!=SubmissionStatus::Submitted) return {status,0};
                if(encoded){priorGPU=true;waitNext=false;}
                break;
            }
            case CommandOpcode::ResourceBarrier: {
                if (extent != sizeof(BarrierCommand)) return {SubmissionStatus::InvalidRecording, 0};
                BarrierCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                const bool resourceTransition=command.kind==static_cast<std::uint32_t>(BarrierKind::Transition)||
                    (command.kind==static_cast<std::uint32_t>(BarrierKind::Enhanced)&&command.resource&&!command.flags);
                if(!resourceTransition||command.flags||!command.resource)argumentSource=nullptr;
                const bool computeBarrier=!command.flags&&
                    (resourceTransition||command.kind==static_cast<std::uint32_t>(BarrierKind::UAV));
                const bool keepCompute=directCompute.modernEncoder&&sparse.empty()&&computeBarrier;
                if(!keepCompute)closeDirectCompute(!modern&&computeBarrier);
                if(!resourceTransition&&directBlit.finish())waitNext=true;
                unsigned char resourceType = 0;
                if (command.resource) {
                    if (buffers.count(command.resource)) resourceType = 2;
                    else if (textures.count(command.resource)) resourceType = 1;
                    else return {SubmissionStatus::InvalidResource, 0};
                }
                bool order = false;
                switch (static_cast<BarrierKind>(command.kind)) {
                case BarrierKind::Transition:
                case BarrierKind::UAV: {
                    const auto before = asb_barrier_scope_from_state(resourceType,command.beforeAccess);
                    const auto after = asb_barrier_scope_from_state(resourceType,command.afterAccess);
                    order = before || after || command.beforeAccess != command.afterAccess;
                    break;
                }
                case BarrierKind::Ranged:
                    if(command.cacheOperation&~(BarrierCacheAcquire|BarrierCacheRelease|BarrierCacheAtomic))
                        return {SubmissionStatus::InvalidRecording,0};
                    if(command.cacheOperation&BarrierCacheAcquire){
                        if(command.resource)pendingAtomicAcquires.insert(command.resource);
                        else pendingAtomicAll=true;
                    }
                    order = true;
                    break;
                case BarrierKind::Enhanced:
                    order = asb_barrier_stages_from_sync(resourceType,command.beforeSync) ||
                        asb_barrier_stages_from_sync(resourceType,command.afterSync) ||
                        asb_barrier_semantic_from_access(command.beforeAccess) ||
                        asb_barrier_semantic_from_access(command.afterAccess) || command.flags;
                    break;
                default: return {SubmissionStatus::InvalidRecording, 0};
                }
                if(keepCompute)break;
                if(modern&&directRender.modernEncoder){
                    const bool unorderedAccess=command.kind==static_cast<std::uint32_t>(BarrierKind::UAV)||
                        (command.kind==static_cast<std::uint32_t>(BarrierKind::Transition)&&
                            ((command.beforeAccess|command.afterAccess)&D3D12_RESOURCE_STATE_UNORDERED_ACCESS))||
                        (command.kind==static_cast<std::uint32_t>(BarrierKind::Enhanced)&&
                            ((command.beforeAccess|command.afterAccess)&D3D12_BARRIER_ACCESS_UNORDERED_ACCESS));
                    if(resourceType==2&&!command.flags&&!unorderedAccess){
                        if(order)[directRender.modernEncoder barrierAfterEncoderStages:modernStages
                            beforeEncoderStages:modernStages visibilityOptions:directRender.bufferAliases?MTL4VisibilityOptionResourceAlias:MTL4VisibilityOptionDevice];
                    }else closeDirectRender();
                    break;
                }
                waitNext |= priorGPU && order;
                break;
            }
            case CommandOpcode::SetComputeRootSignature:
            case CommandOpcode::SetGraphicsRootSignature: {
                if (extent != sizeof(ObjectCommand))
                    return {SubmissionStatus::InvalidRecording, 0};
                ObjectCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                auto &root = opcode == CommandOpcode::SetComputeRootSignature ? computeRoot : graphicsRoot;
                if (!command.object) root.setSignature({},heaps);
                else {
                    const auto &found = roots.lookup(command.object);
                    if (!found || found->isLocal())
                        return {SubmissionStatus::InvalidResource, 0};
                    root.setSignature(found,heaps);
                }
                break;
            }
            case CommandOpcode::SetPipelineState:
            case CommandOpcode::ClearState: {
                if (extent != sizeof(ObjectCommand))
                    return {SubmissionStatus::InvalidRecording, 0};
                ObjectCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                if (opcode == CommandOpcode::ClearState) {
                    computeRoot = {}; graphicsRoot = {}; heaps[0] = heaps[1] = nullptr; render = {};
                    raytracingPipeline.reset();graphProgram.reset();graphBinding={};
                }
                const auto previousGraphics=opcode==CommandOpcode::SetPipelineState?graphicsPipeline.get():nullptr;
                pipeline.reset(); graphicsPipeline.reset();
                if (command.object) {
                    const auto &compute = computePipelines.lookup(command.object);
                    const auto &graphics = graphicsPipelines.lookup(command.object);
                    if (compute) pipeline = compute;
                    else if (graphics) graphicsPipeline = graphics;
                    else return {SubmissionStatus::InvalidResource, 0};
                }
                if(graphicsPipeline){
                    const auto &description=graphicsPipeline->description;
                    if(previousGraphics!=graphicsPipeline.get()){
                        render.depthBias=rasterDepthBias(description);
                        render.biasClamp=description.raster.biasClamp;render.slopeBias=description.raster.slopeBias;
                    }
                    render.stripCut=description.stripCut;
                }else{
                    render.depthBias=render.biasClamp=render.slopeBias=0;render.stripCut=0;
                }
                break;
            }
            case CommandOpcode::ComputeRootConstant:
            case CommandOpcode::GraphicsRootConstant: {
                if (extent != sizeof(TripleCommand)) return {SubmissionStatus::InvalidRecording, 0};
                TripleCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                auto &root = opcode == CommandOpcode::ComputeRootConstant ? computeRoot : graphicsRoot;
                if (!root.constant(command)) return {SubmissionStatus::InvalidRecording, 0};
                break;
            }
            case CommandOpcode::ComputeRootConstantBuffer:
            case CommandOpcode::ComputeRootDescriptorTable:
            case CommandOpcode::ComputeRootShaderResource:
            case CommandOpcode::ComputeRootUnorderedAccess:
            case CommandOpcode::GraphicsRootConstantBuffer:
            case CommandOpcode::GraphicsRootDescriptorTable:
            case CommandOpcode::GraphicsRootShaderResource:
            case CommandOpcode::GraphicsRootUnorderedAccess: {
                if (extent != sizeof(RootAddressCommand)) return {SubmissionStatus::InvalidRecording, 0};
                RootAddressCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                auto &root = (static_cast<unsigned>(opcode) >= 100) ? graphicsRoot : computeRoot;
                const BufferResource *tableHeap=nullptr;
                if(root.signature&&command.index<root.signature->arguments.size()){
                    const auto &arg=root.signature->arguments[command.index];
                    if(arg.type==D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE&&arg.rangeCount&&command.address){
                        const auto sampler=root.signature->ranges[arg.firstRange].type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                        const auto *heap=heaps[sampler?1:0];
                        if(!heap)break;
                        if(RootState::tableOffset(*heap,command.address)==UINT64_MAX)break;
                        if(&root==&computeRoot&&work.serialPreparation)tableHeap=heap;
                    }
                }
                if (!root.address(command,tableHeap)) return {SubmissionStatus::InvalidRecording, 0};
                root.updateDescriptorMetadata(heaps,command.index);
                break;
            }
            case CommandOpcode::SetDescriptorHeaps: {
                if (extent < sizeof(SingleCommand)) return {SubmissionStatus::InvalidRecording, 0};
                SingleCommand command{};
                std::memcpy(&command, cursor, sizeof(command));
                if (command.value > 2 || extent != sizeof(command) + command.value * sizeof(ObjectId))
                    return {SubmissionStatus::InvalidRecording, 0};
                const BufferResource *next[2]{};
                for (unsigned i = 0; i < command.value; ++i) {
                    ObjectId identity;
                    std::memcpy(&identity, cursor + sizeof(command) + i * sizeof(identity), sizeof(identity));
                    auto found = buffers.find(identity);
                    if (found == buffers.end() || found->second.descriptorType > 1 || next[found->second.descriptorType])
                        return {SubmissionStatus::InvalidResource, 0};
                    next[found->second.descriptorType] = &found->second;
                }
                if (next[0] != heaps[0] || next[1] != heaps[1]) {
                    computeRoot.invalidateTables(next); graphicsRoot.invalidateTables(next);
                }
                heaps[0] = next[0]; heaps[1] = next[1];
                break;
            }
            case CommandOpcode::ClearRootArguments:
                if (extent != sizeof(SingleCommand)) return {SubmissionStatus::InvalidRecording, 0};
                computeRoot.clearArguments(); graphicsRoot.clearArguments();
                break;
            case CommandOpcode::PrimitiveTopology:
            case CommandOpcode::StencilReference: {
                if (extent != sizeof(SingleCommand)) return {SubmissionStatus::InvalidRecording, 0};
                SingleCommand c{};
                std::memcpy(&c, cursor, sizeof(c));
                if (opcode == CommandOpcode::PrimitiveTopology)
                    render.topology = static_cast<D3D_PRIMITIVE_TOPOLOGY>(c.value);
                else render.frontStencil=render.backStencil=c.value;
                break;
            }
            case CommandOpcode::StencilReferences: {
                if(extent!=sizeof(StencilReferencesCommand))return {SubmissionStatus::InvalidRecording,0};
                StencilReferencesCommand c{};std::memcpy(&c,cursor,sizeof(c));
                render.frontStencil=c.front;render.backStencil=c.back;
                break;
            }
            case CommandOpcode::BlendFactor: {
                if (extent != sizeof(BlendFactorCommand)) return {SubmissionStatus::InvalidRecording, 0};
                BlendFactorCommand c{};
                std::memcpy(&c, cursor, sizeof(c));
                std::memcpy(render.blend, c.factor, sizeof(render.blend));
                break;
            }
            case CommandOpcode::OMSetDepthBounds: {
                if(extent!=sizeof(DepthBoundsCommand))return {SubmissionStatus::InvalidRecording,0};
                DepthBoundsCommand c{};std::memcpy(&c,cursor,sizeof(c));
                render.minimumDepth=c.minimum;render.maximumDepth=c.maximum;
                break;
            }
            case CommandOpcode::RasterDepthBias: {
                if(extent!=sizeof(DepthBiasCommand)||!graphicsPipeline)return {SubmissionStatus::InvalidRecording,0};
                DepthBiasCommand c{};std::memcpy(&c,cursor,sizeof(c));
                render.depthBias=c.bias;render.biasClamp=c.clamp;render.slopeBias=c.slope;
                break;
            }
            case CommandOpcode::ViewInstanceMask: {
                if(extent!=sizeof(SingleCommand))return {SubmissionStatus::InvalidRecording,0};
                SingleCommand c{};std::memcpy(&c,cursor,sizeof(c));render.viewMask=c.value;break;
            }
            case CommandOpcode::IndexStripCut: {
                if(extent!=sizeof(SingleCommand)||!graphicsPipeline)return {SubmissionStatus::InvalidRecording,0};
                SingleCommand c{};std::memcpy(&c,cursor,sizeof(c));
                if(c.value>2||(!(graphicsPipeline->description.pipelineFlags&DynamicIndexStripCut)&&
                    c.value!=graphicsPipeline->description.stripCut))return {SubmissionStatus::InvalidRecording,0};
                render.stripCut=c.value;
                break;
            }
            case CommandOpcode::SetSamplePositions: {
                if(extent<sizeof(SamplePositionsCommand))return {SubmissionStatus::InvalidRecording,0};
                SamplePositionsCommand c{};std::memcpy(&c,cursor,sizeof(c));
                const auto count=std::uint64_t(c.samplesPerPixel)*c.pixels;
                if(extent!=((sizeof(c)+count*2+7)&~UINT64_C(7))||count>16||
                    ((c.samplesPerPixel||c.pixels)&&(c.samplesPerPixel>16||
                         !(0x10116u&(1u<<c.samplesPerPixel))||(c.pixels!=1&&c.pixels!=4))))
                    return {SubmissionStatus::InvalidRecording,0};
                if(c.pixels==4)return {SubmissionStatus::UnsupportedCommand,0};
                render.sampleCount=static_cast<std::uint32_t>(count);
                if(count)std::memcpy(render.samplePositions,cursor+sizeof(c),count*2);
                break;
            }
            case CommandOpcode::IASetIndexBuffer: {
                if (extent != sizeof(IndexBufferCommand)) return {SubmissionStatus::InvalidRecording, 0};
                IndexBufferCommand c{};
                std::memcpy(&c, cursor, sizeof(c));
                render.index = c.present ? c.view : D3D12_INDEX_BUFFER_VIEW{0,0,DXGI_FORMAT_R32_UINT};
                render.indexVersion=c.present?c.contentVersion:0;
                break;
            }
            case CommandOpcode::StreamOutputTargets: {
                StreamOutputTargetsCommand c{};
                if(extent<sizeof(c))return {SubmissionStatus::InvalidRecording,0};
                std::memcpy(&c,cursor,sizeof(c));
                if(c.first>4||c.count>4-c.first||c.present>1||
                    extent!=sizeof(c)+(c.present?c.count*sizeof(StreamOutputView):0))
                    return {SubmissionStatus::InvalidRecording,0};
                for(unsigned i=0;i<c.count;++i){
                    auto &target=render.streamOutput[c.first+i];target={};
                    if(c.present)std::memcpy(&target,cursor+sizeof(c)+i*sizeof(target),sizeof(target));
                }
                break;
            }
            case CommandOpcode::IASetVertexBuffers: {
                if (extent < sizeof(VertexBuffersCommand)) return {SubmissionStatus::InvalidRecording, 0};
                VertexBuffersCommand c{};
                std::memcpy(&c, cursor, sizeof(c));
                if (c.first > VertexInputSlots || !c.count || c.count > VertexInputSlots - c.first || c.present != 1 ||
                    extent != sizeof(c) + c.count * sizeof(D3D12_VERTEX_BUFFER_VIEW))
                    return {SubmissionStatus::InvalidRecording, 0};
                std::memcpy(render.vertices + c.first, cursor + sizeof(c), c.count * sizeof(D3D12_VERTEX_BUFFER_VIEW));
                break;
            }
            case CommandOpcode::RSSetViewports:
            case CommandOpcode::RSSetScissorRects: {
                if (extent < sizeof(RasterCountCommand)) return {SubmissionStatus::InvalidRecording, 0};
                RasterCountCommand c{};
                std::memcpy(&c, cursor, sizeof(c));
                const bool viewport = opcode == CommandOpcode::RSSetViewports;
                const auto bytes = c.count * (viewport ? sizeof(D3D12_VIEWPORT) : sizeof(tagRECT));
                if (c.count > 16 || extent != sizeof(c) + bytes)
                    return {SubmissionStatus::InvalidRecording, 0};
                if (viewport) {
                    render.viewports.resize(c.count);
                    if (bytes) std::memcpy(render.viewports.data(), cursor + RasterDataOffset, bytes);
                } else {
                    render.scissors.resize(c.count);
                    if (bytes) std::memcpy(render.scissors.data(), cursor + RasterDataOffset, bytes);
                }
                break;
            }
            case CommandOpcode::OMSetRenderTargets: {
                if (extent < sizeof(RenderTargetsCommand)) return {SubmissionStatus::InvalidRecording, 0};
                RenderTargetsCommand c{};
                std::memcpy(&c, cursor, sizeof(c));
                if (c.count > 8 || (c.depthAccess&~15u) || extent != sizeof(c) + c.count * sizeof(ObjectId))
                    return {SubmissionStatus::InvalidRecording, 0};
                render.colorCount = c.count;
                render.depth = c.hasDepth ? findView(viewIndex, c.depth, ViewKind::DepthStencil) : nullptr;
                render.depthAccess=c.depthAccess?c.depthAccess:RenderDepth|RenderStencil;
                if (c.depth && !render.depth) return {SubmissionStatus::InvalidResource, 0};
                std::fill_n(render.colors, 8, nullptr);
                for (unsigned i = 0; i < c.count; ++i) {
                    ObjectId identity;
                    std::memcpy(&identity, cursor + sizeof(c) + i * sizeof(identity), sizeof(identity));
                    render.colors[i] = findView(viewIndex, identity, ViewKind::RenderTarget);
                    if (identity && !render.colors[i]) return {SubmissionStatus::InvalidResource, 0};
                }
                break;
            }
            case CommandOpcode::ClearUnorderedAccessViewUint:
            case CommandOpcode::ClearUnorderedAccessViewFloat: {
                if (extent < sizeof(ClearUAVCommand)) return {SubmissionStatus::InvalidRecording, 0};
                ClearUAVCommand c{};
                std::memcpy(&c, cursor, sizeof(c));
                if(extent!=sizeof(c)+std::uint64_t(c.count)*sizeof(tagRECT)||!c.resource)
                    return {SubmissionStatus::InvalidRecording,0};
                if(c.reserved==ClearUAVFeedbackDiscard){
                    const auto resource=textures.find(c.resource);
                    if(opcode!=CommandOpcode::ClearUnorderedAccessViewUint||c.count||c.gpuDescriptor||
                        c.descriptor[2]||resource==textures.end()||!resource->second.feedback.format)
                        return {SubmissionStatus::InvalidRecording,0};
                    const auto &map=resource->second.feedback;
                    const auto total=map.mipLevels*map.slices;
                    const auto first=c.descriptor[0],count=c.descriptor[1];
                    if(!count||first>=total||count>total-first)return {SubmissionStatus::InvalidRecording,0};
                    const bool minMip=map.format==DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
                    const auto begin=minMip?first/map.mipLevels:first;
                    const auto end=minMip?(first+count-1)/map.mipLevels+1:first+count;
                    for(auto sub=begin;sub<end;++sub){
                        const auto mip=minMip?0u:static_cast<std::uint32_t>(sub%map.mipLevels);
                        const auto slice=minMip?sub:sub/map.mipLevels;
                        const auto width=(std::max(1u,map.width>>mip)-1)/map.regionWidth+1;
                        const auto height=(std::max(1u,map.height>>mip)-1)/map.regionHeight+1;
                        if(!resolves_->transcodeFeedback(submission,resource->second.primary,slice,nil,0,0,nil,0,0,
                            MTLOriginMake(0,0,0),MTLOriginMake(0,0,0),MTLSizeMake(width,height,1),
                            mip,map,true,lifetime->orderingFence,priorGPU,nil,utilityBatch,true))
                            return {SubmissionStatus::MetalFailure,0};
                        priorGPU=true;waitNext=false;
                    }
                    break;
                }
                if(!c.gpuDescriptor||c.reserved)return {SubmissionStatus::InvalidRecording,0};
                const auto *view = views.findClear(c.resource, c.descriptor);
                if (!view) return {SubmissionStatus::InvalidResource,0};
                const auto buffer = buffers.find(c.resource);
                const auto *nativeBuffer = buffer == buffers.end() ? nullptr : &buffer->second;
                if (!nativeBuffer && !view->texture) return {SubmissionStatus::InvalidResource, 0};
                if(!prepareMapped(c.resource,true)||!prepareViewBacking(*view,true))return {SubmissionStatus::MetalFailure,0};
                std::vector<MTLScissorRect> scissors;
                scissors.reserve(c.count);
                for (std::uint32_t i = 0; i < c.count; ++i) {
                    tagRECT r{};
                    std::memcpy(&r, cursor + sizeof(c) + i * sizeof(r), sizeof(r));
                    if (nativeBuffer) {
                        const auto x = std::max(0, r.left);
                        const auto endX = std::max(x, r.right);
                        scissors.push_back({static_cast<NSUInteger>(x), 0,
                            static_cast<NSUInteger>(endX - x), 1});
                    } else {
                        if(view->backing&&view->backing->base.sampleCount>1){
                            const auto &backing=*view->backing;
                            r.left=std::clamp<LONG>(r.left,0,static_cast<LONG>(backing.base.width))<<backing.multisample.xShift;
                            r.right=std::clamp<LONG>(r.right,0,static_cast<LONG>(backing.base.width))<<backing.multisample.xShift;
                            r.top=std::clamp<LONG>(r.top,0,static_cast<LONG>(backing.base.height))<<backing.multisample.yShift;
                            r.bottom=std::clamp<LONG>(r.bottom,0,static_cast<LONG>(backing.base.height))<<backing.multisample.yShift;
                        }
                        const std::vector<tagRECT> rect{r};
                        scissors.push_back(GetScissorRects(view->texture, rect).front());
                    }
                }
                bool encoded = false;
                const auto rootTexture=textures.find(c.resource);
                if (!clears_->encodeUAV(submission, *view, nativeBuffer, c.values,
                    opcode == CommandOpcode::ClearUnorderedAccessViewUint,
                    scissors, lifetime->orderingFence, priorGPU, capturedPredicate.buffer, lifetime->transientStorage, encoded,
                    utilityBatch,rootTexture==textures.end()?nil:rootTexture->second.chroma?rootTexture->second.plane(view->description.plane):rootTexture->second.primary))
                    return {SubmissionStatus::UnsupportedCommand, 0};
                if (encoded) { priorGPU = true; waitNext = false; }
                if(!flushViewBackings())return {SubmissionStatus::MetalFailure,0};
                break;
            }
            case CommandOpcode::ClearRenderTargetView:
            case CommandOpcode::ClearDepthStencilView: {
                const bool color = opcode == CommandOpcode::ClearRenderTargetView;
                const auto kind = color ? ViewKind::RenderTarget : ViewKind::DepthStencil;
                const auto baseBytes = color ? sizeof(ClearColorCommand) : sizeof(ClearDepthCommand);
                if (extent < baseBytes) return {SubmissionStatus::InvalidRecording, 0};
                ClearColorCommand c{};
                ClearDepthCommand d{};
                if (color) std::memcpy(&c, cursor, sizeof(c));
                else std::memcpy(&d, cursor, sizeof(d));
                const auto count = color ? c.count : d.count;
                if (extent != baseBytes + count * sizeof(tagRECT))
                    return {SubmissionStatus::InvalidRecording, 0};
                const auto *view = findView(viewIndex, color ? c.view : d.view, kind);
                if (!view || !view->texture) return {SubmissionStatus::InvalidResource, 0};
                if(!color){
                    if(!d.flags||(d.flags&~3u))return {SubmissionStatus::InvalidResource,0};
                    const auto format=view->texture.pixelFormat;
                    d.flags&=(hasDepth(format)?D3D12_CLEAR_FLAG_DEPTH:0u)|
                        (hasStencil(format)?D3D12_CLEAR_FLAG_STENCIL:0u);
                    if(!d.flags)break;
                }
                if(!prepareMapped(view->description.resource,true)||!prepareViewBacking(*view,true))
                    return {SubmissionStatus::MetalFailure,0};
                const auto scissors = clearScissors(view->texture, cursor + (color ? 36 : 32), count);
                const auto format=view->texture.pixelFormat;
                const bool drawClear=color&&view->texture.textureType==MTLTextureType2DMultisample&&
                    view->texture.sampleCount==8&&(format==MTLPixelFormatRGBA32Float||
                        format==MTLPixelFormatRGBA32Sint||format==MTLPixelFormatRGBA32Uint);
                const bool full = !drawClear && !capturedPredicate.buffer && std::any_of(scissors.begin(), scissors.end(), [&](const auto &r) {
                    return !r.x && !r.y && r.width == view->texture.width && r.height == view->texture.height;
                });
                auto *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.renderTargetArrayLength = view->renderLayers;
                std::uint32_t bits[4]{};
                if (color) {
                    auto *attachment = pass.colorAttachments[0];
                    bindAttachment(attachment, *view);
                    MTLClearColor converted{};
                    if (!clears_->renderTargetColor(*view, c.color, bits, converted))
                        return {SubmissionStatus::InvalidResource, 0};
                    if (full) {
                        attachment.loadAction = MTLLoadActionClear;
                        attachment.clearColor = converted;
                    }
                } else {
                    const auto format = view->texture.pixelFormat;
                    if ((d.flags & D3D12_CLEAR_FLAG_DEPTH) && format==MTLPixelFormatDepth16Unorm) {
                        const double clamped=std::isnan(d.depth)?0.0:std::clamp<double>(d.depth,0.0,1.0);
                        const double exact=std::floor(clamped*65535.0+0.5)/65535.0;
                        d.depth=static_cast<float>(exact);
                        if(static_cast<double>(d.depth)<exact)d.depth=std::nextafter(d.depth,1.0f);
                    }else if((d.flags&D3D12_CLEAR_FLAG_DEPTH)&&view->description.format==DXGI_FORMAT_D24_UNORM_S8_UINT&&
                        format==MTLPixelFormatDepth32Float_Stencil8){
                        const double clamped=std::isnan(d.depth)?0.0:std::clamp<double>(d.depth,0.0,1.0);
                        d.depth=static_cast<float>(std::floor(clamped*16777215.0+0.5)/16777215.0);
                    }
                    std::memcpy(bits, &d.depth, sizeof(d.depth));
                    if (hasDepth(format)) {
                        bindAttachment(pass.depthAttachment, *view);
                        if (full && (d.flags & D3D12_CLEAR_FLAG_DEPTH)) {
                            pass.depthAttachment.loadAction = MTLLoadActionClear;
                            pass.depthAttachment.clearDepth = d.depth;
                        }
                    }
                    if (hasStencil(format)) {
                        bindAttachment(pass.stencilAttachment, *view);
                        if (full && (d.flags & D3D12_CLEAR_FLAG_STENCIL)) {
                            pass.stencilAttachment.loadAction = MTLLoadActionClear;
                            pass.stencilAttachment.clearStencil = d.stencil;
                        }
                    }
                }
                if (!full) {
                    if(modern){
                        if(!segmented)return fallbackModern();
                        finishModernRecording();
                    }
                    bool encoded = false;
                    if (!clears_->encodeAttachment(submission, pass, *view, color,
                        d.flags, bits, d.stencil, scissors, lifetime->orderingFence, priorGPU, capturedPredicate.buffer, lifetime->transientStorage, encoded))
                        return {SubmissionStatus::MetalFailure, 0};
                    if (encoded) { priorGPU = true; waitNext = false; }
                    if(!flushViewBackings())return {SubmissionStatus::MetalFailure,0};
                    break;
                }
                if(modern){
                    auto *nativePass=makeModernRenderPass(pass,0);
                    if(!nativePass)return fallbackModern();
                    modernResource(view->texture);
                    auto encoder=[modernOperation->command renderCommandEncoderWithDescriptor:nativePass];[nativePass release];
                    if(!encoder)return {SubmissionStatus::MetalFailure,0};
                    encoder.label=@"D3D12 Metal4 attachment clear";
                    if(!sparse.empty())[encoder barrierAfterQueueStages:MTLStageResourceState beforeStages:modernStages visibilityOptions:resourceVisibility];
                    [encoder barrierAfterStages:modernStages beforeQueueStages:modernRenderQueueStages visibilityOptions:resourceVisibility];
                    [encoder endEncoding];modernWork=true;priorGPU=true;waitNext=false;break;
                }
                auto encoder = [submission renderCommandEncoderWithDescriptor:pass];
                if (!encoder) return {SubmissionStatus::MetalFailure, 0};
                if (waitNext) [encoder waitForFence:lifetime->orderingFence beforeStages:MTLRenderStageVertex];
                [encoder updateFence:lifetime->orderingFence afterStages:MTLRenderStageFragment];
                [encoder endEncoding];
                priorGPU = true; waitNext = false;
                if(!flushViewBackings())return {SubmissionStatus::MetalFailure,0};
                break;
            }
            case CommandOpcode::Dispatch:
            case CommandOpcode::DispatchMesh:
            case CommandOpcode::ExecuteIndirect:
            case CommandOpcode::DrawAuto:
            case CommandOpcode::DrawInstanced:
            case CommandOpcode::DrawIndexedInstanced: {
                const bool autoDraw=opcode==CommandOpcode::DrawAuto;
                bool indirectCommand=opcode==CommandOpcode::ExecuteIndirect||autoDraw;
                bool indexed = opcode == CommandOpcode::DrawIndexedInstanced;
                bool computeCommand = opcode == CommandOpcode::Dispatch;
                bool meshCommand = opcode == CommandOpcode::DispatchMesh;
                DrawIndexedCommand di{};
                DrawCommand dn{};
                TripleCommand dispatch{};
                ExecuteIndirectCommand execute{};
                std::vector<IndirectArgument> arguments;
                const BufferResource *indirectBuffer = nullptr, *countBuffer = nullptr;
                PreparedIndirect prepared, directInput;
                BufferResource directResource{};
                const bool predicatedDirect = capturedPredicate.buffer && !indirectCommand;
                bool restartFree=false,nativeIndexed=false;
                bool useIndirect = indirectCommand || predicatedDirect;
                if(autoDraw){
                    if(modern)return fallbackModern();
                    if(extent!=sizeof(DrawAutoCommand))return {SubmissionStatus::InvalidRecording,0};
                    DrawAutoCommand command{};std::memcpy(&command,cursor,sizeof(command));
                    const auto source=buffers.find(command.buffer),counter=buffers.find(command.counter);
                    if(source==buffers.end()||counter==buffers.end()||!command.stride||
                        command.offset>source->second.length||!graphicsRoot.signature)
                        return {SubmissionStatus::InvalidResource,0};
                    directInput.buffer=indirect_->prepareStreamDraw(submission,counter->second,source->second.length,
                        command.offset,command.stride,lifetime->orderingFence,priorGPU||waitNext);
                    if(!directInput.buffer)return {SubmissionStatus::MetalFailure,0};
                    directResource={directInput.buffer,0,sizeof(D3D12_DRAW_ARGUMENTS)};
                    indirectBuffer=&directResource;
                    execute.maxCount=execute.argumentCount=1;execute.stride=sizeof(D3D12_DRAW_ARGUMENTS);
                    arguments={{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW,0,0,0}};
                    priorGPU=waitNext=true;
                }else if (indirectCommand) {
                    if (extent < sizeof(execute)) return {SubmissionStatus::InvalidRecording, 0};
                    std::memcpy(&execute, cursor, sizeof(execute));
                    if (!execute.maxCount || !execute.argumentCount ||
                        extent != sizeof(execute) + std::uint64_t(execute.argumentCount)*sizeof(IndirectArgument))
                        return {SubmissionStatus::InvalidRecording, 0};
                    arguments.resize(execute.argumentCount);
                    std::memcpy(arguments.data(), cursor + sizeof(execute), arguments.size()*sizeof(IndirectArgument));
                    const auto action = arguments.back().type;
                    const bool rayCommand=action==D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
                    if (action > D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH && action != D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH&&!rayCommand)
                        return {SubmissionStatus::UnsupportedCommand, 0};
                    indexed = action == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                    computeCommand = action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                    meshCommand = action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
                    const auto input = buffers.find(execute.arguments);
                    const auto counter = buffers.find(execute.countBuffer);
                    if (input == buffers.end() || (execute.countBuffer && counter == buffers.end()))
                        return {SubmissionStatus::InvalidResource, 0};
                    indirectBuffer = &input->second;
                    if (execute.countBuffer) countBuffer = &counter->second;
                    if(rayCommand){
                        if(modern)return fallbackModern();
                        const auto status=encodeRayDispatch(nullptr,&execute,&arguments,indirectBuffer,countBuffer);
                        if(status!=SubmissionStatus::Submitted)return {status,0};
                        break;
                    }
                    const auto &root = computeCommand ? computeRoot : graphicsRoot;
                    if (!root.signature) return {SubmissionStatus::InvalidResource, 0};
                    if (execute.root) {
                        const auto &declared = roots.lookup(execute.root);
                        if (!declared || declared != root.signature)
                            return {SubmissionStatus::InvalidResource, 0};
                    }
                    const bool simpleIndexed=!modern&&indexed&&graphicsPipeline&&
                        graphicsPipeline->mode==GraphicsMode::Vertex&&!graphicsPipeline->description.streamOutput.count&&
                        !graphicsPipeline->viewInstancing.count&&
                        !capturedPredicate.buffer&&!countBuffer&&execute.maxCount==1&&arguments.size()==1&&
                        statistics.empty()&&streamQueries.empty()&&indirectBuffer->native&&!indirectBuffer->sparseResidency;
                    const bool listRestart=simpleIndexed&&work.serialPreparation&&render.stripCut&&
                        listPrimitiveWidth(*graphicsPipeline,render.topology);
                    const BufferResource *versionedIndex=nullptr;
                    if(simpleIndexed&&render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST&&
                        !(graphicsPipeline->description.pipelineFlags&NativeConservativeReplay)&&
                        render.index.BufferLocation&&render.index.SizeInBytes>=2&&render.index.Format==DXGI_FORMAT_R16_UINT&&
                        !((indirectBuffer->baseOffset|execute.argumentOffset|execute.stride|render.index.BufferLocation)&3)&&
                        execute.argumentOffset<=indirectBuffer->length&&
                        validIndirectExtent(1,execute.stride,sizeof(di.draw),indirectBuffer->length-execute.argumentOffset)){
                        NSUInteger indexOffset=0;
                        const auto source=addresses.resolve(render.index.BufferLocation,render.index.SizeInBytes,indexOffset);
                        if(source&&source->native&&!source->sparseResidency&&!(indexOffset&3)&&
                            indexOffset<=source->native.length&&render.index.SizeInBytes==source->native.length-indexOffset){
                            if(listRestart&&render.indexVersion&&source->restartFreeVersion){
                                versionedIndex=source;
                                restartFree=source->restartFreeVersion->load(std::memory_order_relaxed)==render.indexVersion;
                            }
                            nativeIndexed=(!render.stripCut||restartFree)&&visibility.empty()&&!viewGroup;
                        }
                    }
                    if(listRestart&&!nativeIndexed){
                        const auto offset=execute.argumentOffset;
                        if((offset&3)||(execute.stride&3)||offset>indirectBuffer->length||
                            !validIndirectExtent(1,execute.stride,sizeof(di.draw),indirectBuffer->length-offset))
                            return {SubmissionStatus::InvalidRecording,0};
                        if(argumentSource!=indirectBuffer||offset<argumentStart||offset-argumentStart>argumentLength-sizeof(di.draw)){
                            closeDirectRender();
                            constexpr NSUInteger capacity=2*D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
                            if(!argumentReadback.buffer)
                                argumentReadback.buffer=[queue_.device newBufferWithLength:capacity options:MTLResourceStorageModeShared];
                            const auto length=indirectBuffer->length&~NSUInteger(3);
                            argumentLength=std::min<NSUInteger>(capacity,length);
                            argumentStart=offset>capacity/2?std::min<NSUInteger>(offset-capacity/2,length-argumentLength):0;
                            if(!argumentReadback.buffer||!encodeBufferCopy(submission,indirectBuffer->native,
                                indirectBuffer->baseOffset+argumentStart,argumentReadback.buffer,0,argumentLength,
                                lifetime->orderingFence,priorGPU))
                                return {SubmissionStatus::MetalFailure,0};
                            cutCount=0;
                            if(render.index.Format==DXGI_FORMAT_R16_UINT&&render.index.SizeInBytes>=2){
                                NSUInteger indexOffset=0;
                                const auto source=addresses.resolve(render.index.BufferLocation,render.index.SizeInBytes,indexOffset);
                                if(source&&!source->sparseResidency){
                                    const auto prefix=std::min<NSUInteger>(indexOffset-source->baseOffset,
                                        UINT32_MAX-render.index.SizeInBytes)&~NSUInteger(3);
                                    const auto elements=std::uint32_t((prefix+render.index.SizeInBytes)/2);
                                    if(indirect_->summarizeListCuts(submission,source->native,indexOffset-prefix,
                                        elements,lifetime->orderingFence,listCuts)){
                                        cutAddress=render.index.BufferLocation-prefix;
                                        cutCount=elements;
                                    }
                                }
                            }
                            if(!finishArgumentPhase()||!argumentReadback.buffer.contents)
                                return {SubmissionStatus::MetalFailure,0};
                            if(versionedIndex&&cutCount&&std::uint64_t(cutCount)*2==versionedIndex->length&&
                                !std::memchr(listCuts.buffer.contents,1,(NSUInteger(cutCount)+IndirectOperations::listCutBlock-1)/
                                    IndirectOperations::listCutBlock))
                                versionedIndex->restartFreeVersion->store(render.indexVersion,std::memory_order_relaxed);
                            argumentSource=indirectBuffer;
                        }
                        std::memcpy(&di.draw,static_cast<const std::byte *>(argumentReadback.buffer.contents)+
                            (offset-argumentStart),sizeof(di.draw));
                        if(!di.draw.IndexCountPerInstance||!di.draw.InstanceCount)break;
                        const auto delta=render.index.BufferLocation-cutAddress;
                        const auto start=delta/2+di.draw.StartIndexLocation;
                        if(render.index.Format==DXGI_FORMAT_R16_UINT&&!(delta&1)&&
                            start<cutCount&&di.draw.IndexCountPerInstance<=cutCount-start){
                            const auto first=start/IndirectOperations::listCutBlock;
                            const auto last=(start+di.draw.IndexCountPerInstance-1)/IndirectOperations::listCutBlock;
                            restartFree=!std::memchr(static_cast<const std::uint8_t *>(listCuts.buffer.contents)+first,1,last-first+1);
                        }
                        indirectCommand=useIndirect=false;
                    }else if(!nativeIndexed)closeDirectRender();
                } else if (computeCommand || meshCommand) {
                    if (extent != sizeof(dispatch)) return {SubmissionStatus::InvalidRecording, 0};
                    std::memcpy(&dispatch, cursor, sizeof(dispatch));
                    if (!dispatch.first || !dispatch.second || !dispatch.third ||
                        (computeCommand&&!ASB_D3D12_VALID_COMPUTE_GRID(dispatch.first,dispatch.second,dispatch.third,
                            D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION))) break;
                } else {
                    if (extent != (indexed ? sizeof(di) : sizeof(dn)))
                        return {SubmissionStatus::InvalidRecording, 0};
                    if (indexed) std::memcpy(&di, cursor, sizeof(di));
                    else std::memcpy(&dn, cursor, sizeof(dn));
                    const auto count = indexed ? di.draw.IndexCountPerInstance : dn.draw.VertexCountPerInstance;
                    const auto instances = indexed ? di.draw.InstanceCount : dn.draw.InstanceCount;
                    if (!count || !instances) break;
                }
                if (!indirectCommand && !computeCommand && !meshCommand &&
                    (!graphicsPipeline||render.topology==D3D_PRIMITIVE_TOPOLOGY_UNDEFINED))
                    break;
                if(!indirectCommand&&computeCommand&&!pipeline)break;
                if(viewGroup&&activeViewIndex>=viewGroup->viewInstancing.count){
                    if(indirectCommand&&!resetIndirectBindings(arguments,graphicsRoot,render))return {SubmissionStatus::InvalidRecording,0};
                    break;
                }
                const auto &boundGraphicsPipeline=graphicsPipeline;
                std::shared_ptr<NativeGraphicsPipeline> adjacencyPipeline;
                if(!computeCommand&&!meshCommand&&boundGraphicsPipeline&&
                    render.topology>=D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ&&render.topology<=D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ&&
                    (!(boundGraphicsPipeline->description.pipelineFlags&NativeVertexPassthroughGeometry)||
                        boundGraphicsPipeline->requiresStreamOutputCapture))
                    adjacencyPipeline=boundGraphicsPipeline->topologyVariant(VertexAdjacencyVariantKey);
                const auto &graphicsPipeline=adjacencyPipeline?adjacencyPipeline:boundGraphicsPipeline;
                if(segmented&&(!indirectCommand||nativeIndirectDispatch)&&!meshCommand){
                    const bool compatible=computeCommand?
                        pipeline&&!pipeline->usesInlineRaytracing&&!pipeline->usesAtomic64&&!capturedPredicate.buffer&&statistics.empty():
                        graphicsPipeline&&graphicsPipeline->modernSupported()&&!viewGroup&&!capturedPredicate.buffer&&
                        statistics.empty()&&streamQueries.empty()&&visibility.size()<=1&&
                        (visibility.empty()||!(graphicsPipeline->description.pipelineFlags&(NativeLogicalVisibility|NativeForcedRasterCoverage)))&&
                        !primitiveAssemblyRequired(*graphicsPipeline,render.topology,indexed,false,render.stripCut,
                            render.index.Format==DXGI_FORMAT_R32_UINT?2u:1u);
                    if(modern&&!compatible)finishModernRecording();
                    else if(!modern&&compatible&&!startModernRecording())return fallbackModern();
                }
                if (predicatedDirect) {
                    const std::uint32_t type = meshCommand ? D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH :
                        computeCommand ? D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH :
                        indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
                    const void *data = computeCommand || meshCommand ? static_cast<const void *>(&dispatch.first) :
                        indexed ? static_cast<const void *>(&di.draw) : static_cast<const void *>(&dn.draw);
                    const std::uint32_t bytes = computeCommand || meshCommand ? 12u : indexed ? 20u : 16u;
                    directInput.buffer = [queue_.device newBufferWithBytes:data length:bytes options:MTLResourceStorageModeShared];
                    if (!directInput.buffer) return {SubmissionStatus::MetalFailure, 0};
                    directResource = {directInput.buffer, 0, bytes};
                    indirectBuffer = &directResource;
                    execute.maxCount = 1;
                    execute.stride = bytes;
                    execute.argumentCount = 1;
                    arguments = {{type, 0, 0, 0}};
                }
                if (computeCommand) {
                    if (!pipeline || !computeRoot.matchesPipelineLayout(*pipeline->root))
                        return {SubmissionStatus::InvalidResource, 0};
                    const BufferResource *dispatchHeaps[2]={heaps[0],heaps[1]};
                    std::optional<RootState> restored;
                    if(pipeline->usesInlineRaytracing&&computeRoot.rayTablesNeedRestore()){
                        restored=computeRoot;
                        if(!restored->restoreRayTables(dispatchHeaps))return {SubmissionStatus::InvalidResource,0};
                    }
                    auto &dispatchRoot=restored?*restored:computeRoot;
                    if(!prepareShaderViews(dispatchRoot,*pipeline->root,dispatchHeaps,pipeline->usesAtomic64))return {SubmissionStatus::MetalFailure,0};
                    if(pipeline->usesInlineRaytracing)addAccelerationStructureAccesses();
                    if(useIndirect)addIndirectAddressAccesses(arguments,*pipeline->root);
                    const bool nativeIndirect=modern&&nativeIndirectDispatch&&preparedCasts.empty();
                    const bool coalesce=(!useIndirect||nativeIndirect)&&statistics.empty()&&preparedCasts.empty();
                    const bool extendOperation=!modern&&coalesce&&!work.serialPreparation&&
                        !pipeline->usesAtomic64&&!pipeline->usesInlineRaytracing;
                    if(modern&&!coalesce)return fallbackModern();
                    if(!coalesce||(!extendOperation&&directCompute.operation&&!directCompute.modernEncoder))closeDirectCompute();
                    auto dispatchPipeline=pipeline;
                    const auto *boundValues=&dispatchRoot.values;
                    std::vector<std::byte> queryArguments;
                    if(!statistics.empty()){
                        dispatchPipeline=pipeline->queryCompanion(*work.inputs->device);
                        if(!dispatchPipeline)return {SubmissionStatus::UnsupportedCommand,0};
                        if(!statisticsScratch.buffer)statisticsScratch.buffer=[queue_.device
                            newBufferWithLength:PipelineStatisticsFields*8
                            options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
                        if(!statisticsScratch.buffer||!resetStatistics(submission,statisticsScratch.buffer,0,
                            lifetime->orderingFence,priorGPU)||
                            !dispatchRoot.queryArguments(*dispatchPipeline->root,statisticsScratch.buffer,queryArguments))
                            return {SubmissionStatus::MetalFailure,0};
                        boundValues=&queryArguments;priorGPU=true;waitNext=true;
                    }
                    if (useIndirect&&!nativeIndirect) {
                        if (!indirect_->prepare(submission, execute, arguments, *indirectBuffer, countBuffer,
                            *dispatchPipeline->root, *boundValues, sparseRootRanges, nullptr, 0, lifetime->orderingFence,
                            priorGPU, capturedPredicate.buffer, prepared))
                            return {SubmissionStatus::UnsupportedCommand, 0};
                    }
                    retainSamplers();
                    lifetime->pipelines.push_back(dispatchPipeline);
                    const auto &samplerRoot=boundValues==&dispatchRoot.values?dispatchRoot.signature:dispatchPipeline->root;
                    if(samplerRoot!=dispatchPipeline->root)lifetime->boundRoots.push_back(samplerRoot);
                    auto nativeState=dispatchPipeline->modernStateForDispatch(*work.inputs->device);
                    if(nativeState&&!context.prepareArgumentTable(queue_.device,context.computeTable))nativeState=nil;
                    if(nativeIndirect&&(!nativeState||!context.prepareArgumentTable(queue_.device,context.indirectTable)))
                        return fallbackModern();
                    if(modern&&!nativeState){
                        if(!segmented)return fallbackModern();
                        finishModernRecording();
                    }
                    if(nativeState){
                        if(directCompute.encoder)closeDirectCompute();
                        const bool continuing=directCompute.modernEncoder!=nil;
                        if(!continuing){
                            if(!directCompute.operation)
                                directCompute.operation=modern?modernOperation:beginNativeOperation(NativeMetal4Operation::Kind::Compute);
                            if(!directCompute.operation)return {SubmissionStatus::MetalFailure,0};
                            directCompute.extendOperation=extendOperation;
                            directCompute.modernEncoder=[directCompute.operation->command computeCommandEncoder];
                            if(!directCompute.modernEncoder)return {SubmissionStatus::MetalFailure,0};
                            directCompute.modernEncoder.label=@"D3D12 Metal4 compute";
                            [directCompute.modernEncoder setArgumentTable:context.computeTable];
                        }else directCompute.extendOperation&=extendOperation;
                        auto encoder=directCompute.modernEncoder;
                        directCompute.bufferAliases|=activeBufferAliases||nativeIndirect;
                        if(continuing)[encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                            visibilityOptions:directCompute.bufferAliases?MTL4VisibilityOptionResourceAlias:resourceVisibility];
                        else if(nativeIndirect)[encoder barrierAfterQueueStages:modernComputeQueueStages beforeStages:MTLStageDispatch
                            visibilityOptions:MTL4VisibilityOptionResourceAlias];
                        else if(!sparse.empty())[encoder barrierAfterQueueStages:MTLStageResourceState beforeStages:MTLStageDispatch visibilityOptions:resourceVisibility];
                        if(nativeIndirect){
                            NativeIndirectEncoding target{*work.inputs->device,encoder,context.indirectTable,lifetime->transientStorage,
                                modernResource,directCompute.operation->retainedBuffers,MTL4VisibilityOptionResourceAlias};
                            if(!indirect_->prepare(submission,execute,arguments,*indirectBuffer,countBuffer,*dispatchPipeline->root,
                                *boundValues,sparseRootRanges,nullptr,0,lifetime->orderingFence,priorGPU,capturedPredicate.buffer,
                                prepared,false,&target))return fallbackModern();
                            [encoder setArgumentTable:context.computeTable];
                        }
                        if(nativeIndirect||!continuing||directCompute.pipeline.state!=nativeState)[encoder setComputePipelineState:nativeState];
                        directCompute.pipeline.set(nativeState,dispatchPipeline->threadsPerGroup);
                        for(const auto &entry:activeResources)modernResource(entry.native);
                        for(unsigned i=0;i<2;++i){
                            const auto address=dispatchHeaps[i]?dispatchHeaps[i]->native.gpuAddress+dispatchHeaps[i]->baseOffset:0;
                            if(!continuing||directCompute.heapAddresses[i]!=address){
                                [context.computeTable setAddress:address atIndex:i];directCompute.heapAddresses[i]=address;
                            }
                            if(dispatchHeaps[i])modernResource(dispatchHeaps[i]->native);
                        }
                        modernResource(samplerRoot->staticSamplers);
                        if(!statistics.empty())modernResource(statisticsScratch.buffer);
                        if(useIndirect){
                            modernResource(prepared.buffer);
                            if(!nativeIndirect){directCompute.operation->retainedBuffers.push_back(prepared.buffer);[prepared.buffer retain];}
                            for(std::uint32_t i=0;i<execute.maxCount;++i){
                                const auto address=prepared.buffer.gpuAddress+prepared.stride*i;
                                [context.computeTable setAddress:address+prepared.rootOffset atIndex:kIRArgumentBufferBindPoint];
                                [encoder dispatchThreadgroupsWithIndirectBuffer:address threadsPerThreadgroup:dispatchPipeline->threadsPerGroup];
                            }
                            directCompute.rootBindingValid=false;
                            if(indirectCommand&&!resetIndirectBindings(arguments,computeRoot,render))return {SubmissionStatus::InvalidRecording,0};
                        }else{
                            if(!continuing||!directCompute.rootBindingValid||directCompute.rootValues!=*boundValues){
                                std::uint64_t address=0;
                                if(!storeNativeArgument(boundValues->data(),boundValues->size(),address))return {SubmissionStatus::MetalFailure,0};
                                [context.computeTable setAddress:address atIndex:kIRArgumentBufferBindPoint];
                                directCompute.rootValues=*boundValues;
                                directCompute.rootBindingValid=true;
                            }
                            [encoder dispatchThreadgroups:MTLSizeMake(dispatch.first,dispatch.second,dispatch.third) threadsPerThreadgroup:dispatchPipeline->threadsPerGroup];
                        }
                        if(modern)modernWork=true;
                        if(coalesce)break;
                        closeDirectCompute();
                        for(const auto &active:statistics){
                            if(!accumulateStatistics(submission,*active.heap,active.index,statisticsScratch.buffer,
                                lifetime->orderingFence,priorGPU))return {SubmissionStatus::MetalFailure,0};
                            priorGPU=waitNext=true;
                        }
                        if(!flushViewBackings())return {SubmissionStatus::MetalFailure,0};
                        break;
                    }
                    if(directCompute.operation)closeDirectCompute();
                    const bool continuing=coalesce&&directCompute.encoder;
                    auto encoder=continuing?directCompute.encoder:[submission computeCommandEncoder];
                    if (!encoder) return {SubmissionStatus::MetalFailure, 0};
                    if(coalesce)directCompute.encoder=encoder;
                    if(continuing){
                        [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers|MTLBarrierScopeTextures];
                    }else if (useIndirect || waitNext) [encoder waitForFence:lifetime->orderingFence];
                    [encoder setComputePipelineState:dispatchPipeline->state];
                    if(!statistics.empty())[encoder useResource:statisticsScratch.buffer
                        usage:MTLResourceUsageRead|MTLResourceUsageWrite];
                    registerComputeAccesses(encoder,continuing);
                    for (unsigned i = 0; i < 2; ++i)
                        [encoder setBuffer:dispatchHeaps[i]?dispatchHeaps[i]->native:nil offset:dispatchHeaps[i]?dispatchHeaps[i]->baseOffset:0 atIndex:i];
                    if (samplerRoot->staticSamplers){
                        [encoder useResource:samplerRoot->staticSamplers usage:MTLResourceUsageRead];
                    }
                    if (useIndirect) {
                        for (std::uint32_t i = 0; i < execute.maxCount; ++i) {
                            const auto offset = prepared.stride*i;
                            [encoder setBuffer:prepared.buffer offset:offset+prepared.rootOffset atIndex:kIRArgumentBufferBindPoint];
                            [encoder dispatchThreadgroupsWithIndirectBuffer:prepared.buffer indirectBufferOffset:offset
                                threadsPerThreadgroup:dispatchPipeline->threadsPerGroup];
                        }
                        if(indirectCommand&&!resetIndirectBindings(arguments,computeRoot,render))return {SubmissionStatus::InvalidRecording,0};
                    } else {
                        [encoder setBytes:boundValues->data() length:boundValues->size() atIndex:kIRArgumentBufferBindPoint];
                        [encoder dispatchThreadgroups:MTLSizeMake(dispatch.first, dispatch.second, dispatch.third)
                            threadsPerThreadgroup:dispatchPipeline->threadsPerGroup];
                    }
                    if(coalesce)break;
                    [encoder updateFence:lifetime->orderingFence];
                    [encoder endEncoding];
                    for(const auto &active:statistics)
                        if(!accumulateStatistics(submission,*active.heap,active.index,statisticsScratch.buffer,
                            lifetime->orderingFence,true))return {SubmissionStatus::MetalFailure,0};
                    priorGPU = true; waitNext = !statistics.empty();
                    if(!flushViewBackings())return {SubmissionStatus::MetalFailure,0};
                    break;
                }
                const auto instances = indexed ? di.draw.InstanceCount : dn.draw.InstanceCount;
                if(!graphicsPipeline)return {SubmissionStatus::InvalidResource,0};
                const auto &rasterDescription=graphicsPipeline->description;
                const bool patchOutput=graphicsPipeline->vertexPassthrough&&rasterDescription.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
                if(patchOutput&&(render.topology<D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST||
                    render.topology>D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST))return {SubmissionStatus::InvalidRecording,0};
                const auto patchWidth=patchOutput?static_cast<std::uint32_t>(render.topology-D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST+1):0u;
                auto count=indexed?di.draw.IndexCountPerInstance:dn.draw.VertexCountPerInstance;
                if(patchWidth&&!indirectCommand){
                    count-=count%patchWidth;
                    if(!count)break;
                }
                const bool projectedRaster=(rasterDescription.pipelineFlags&NativeForcedRasterCoverage)!=0;
                const bool singleSampleOverride=singleSampleOutputlessOverride(rasterDescription);
                if(projectedRaster||singleSampleOverride){
                    if(render.depth||(projectedRaster&&render.sampleCount&&(!(rasterDescription.pipelineFlags&NativeRasterSamplePattern)||
                        render.sampleCount!=rasterSampleCount(rasterDescription))))return {SubmissionStatus::UnsupportedCommand,0};
                    if((singleSampleOverride||projectedOutputlessRaster(rasterDescription))&&
                        std::any_of(std::begin(render.colors),std::end(render.colors),[](const auto *view){return view!=nullptr;}))
                        return {SubmissionStatus::UnsupportedCommand,0};
                }
                if(rasterDescription.pipelineFlags&NativeSampleBroadcast){
                    if(render.depth||(render.sampleCount&&render.sampleCount!=1&&render.sampleCount!=rasterDescription.sampleCount)||
                        (render.sampleCount==1&&(render.samplePositions[0]<-8||render.samplePositions[0]>7||
                            render.samplePositions[1]<-8||render.samplePositions[1]>7)))return {SubmissionStatus::UnsupportedCommand,0};
                    for(const auto *view:render.colors)
                        if(view&&view->texture&&view->texture.sampleCount!=rasterDescription.sampleCount)
                            return {SubmissionStatus::InvalidResource,0};
                }
                const auto &applicationRoot=graphicsPipeline->applicationRoot?graphicsPipeline->applicationRoot:graphicsPipeline->root;
                const auto &fetch=applicationRoot->vertexFetch;
                const auto &boundRoot=fetch.original?fetch.original:applicationRoot;
                if(!graphicsRoot.matchesPipelineLayout(*boundRoot))return {SubmissionStatus::InvalidResource,0};
                const bool strip=render.topology==D3D_PRIMITIVE_TOPOLOGY_LINESTRIP||
                    render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
                const bool fan=render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLEFAN;
                const auto logicalCut=render.stripCut;
                const auto nativeCut=render.index.Format==DXGI_FORMAT_R32_UINT?2u:1u;
                const bool dynamicIndex=indirectCommand&&std::any_of(arguments.begin(),arguments.end(),
                    [](const auto &a){return a.type==D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;});
                const bool assemblePrimitives=!meshCommand&&primitiveAssemblyRequired(*graphicsPipeline,render.topology,
                    indexed,dynamicIndex,restartFree?0u:logicalCut,nativeCut);
                const auto assembledListWidth=assemblePrimitives&&indexed&&logicalCut?
                    listPrimitiveWidth(*graphicsPipeline,render.topology):0u;
                const bool projectAdjacency=assemblePrimitives&&graphicsPipeline->trianglePassthrough&&
                    (render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ||render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ);
                const bool indirectAssembly=assemblePrimitives&&indirectCommand;
                if(assemblePrimitives){
                    if(modern)return fallbackModern();
                    if(!indirectAssembly)useIndirect=false;
                }
                RasterCache rasterProjection{};projectRasterState(render,rasterProjection);
                if(graphicsPipeline->description.pipelineFlags&NativeViewShaderRouting){
                    const auto projection=projectRenderPass(render,*graphicsPipeline,rasterProjection);
                    const auto offset=boundRoot->viewRoutingOffset;
                    const std::uint32_t routing[2]={static_cast<std::uint32_t>(std::max<NSUInteger>(1,projection.layers)),rasterProjection.viewportCount};
                    if(offset>graphicsRoot.values.size()||sizeof(routing)>graphicsRoot.values.size()-offset)return {SubmissionStatus::InvalidResource,0};
                    std::memcpy(graphicsRoot.values.data()+offset,routing,sizeof(routing));
                }
                if(!prepareShaderViews(graphicsRoot,*boundRoot,heaps,graphicsPipeline->usesAtomic64,graphicsPipeline.get()))return {SubmissionStatus::MetalFailure,0};
                if(graphicsPipeline->usesInlineRaytracing)addAccelerationStructureAccesses();
                if(useIndirect)addIndirectAddressAccesses(arguments,*boundRoot);
                if(argumentSource&&(graphicsPipeline->description.streamOutput.count||
                    std::any_of(activeResources.begin(),activeResources.end(),[](const auto &entry){return entry.access.writes!=0;})))
                    argumentSource=nullptr;
                for(const auto *view:render.colors)
                    if(view&&(!prepareMapped(view->description.resource,true)||!prepareViewBacking(*view,true)))
                        return {SubmissionStatus::MetalFailure,0};
                if(render.depth&&!prepareMapped(render.depth->description.resource,true))return {SubmissionStatus::MetalFailure,0};
                const bool coalesce=(!useIndirect||nativeIndexed)&&!assemblePrimitives&&visibility.empty()&&statistics.empty()&&streamQueries.empty()&&
                    preparedCasts.empty()&&!graphicsPipeline->description.streamOutput.count;
                if(!coalesce)closeDirectRender();
                const bool guardBand=graphicsPipeline->guardBand&&guardBandFits(render);
                auto drawPipeline=guardBand?graphicsPipeline->guardBand:graphicsPipeline;
                if(drawPipeline->mode==GraphicsMode::Tessellation&&render.topology>=D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST&&
                    render.topology<=D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST){
                    const auto count=static_cast<std::uint32_t>(render.topology-D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST+1);
                    if(count!=drawPipeline->tessellation.hsInputControlPointCount)
                        if(auto alternate=drawPipeline->topologyVariant(count))drawPipeline=std::move(alternate);
                }
                const bool disableGeometryCut=logicalCut&&
                    (drawPipeline->vertexPassthrough||drawPipeline->mode==GraphicsMode::Geometry)&&
                    (!indexed||assemblePrimitives||drawPipeline->geometryPatchWidth||render.topology==D3D_PRIMITIVE_TOPOLOGY_POINTLIST||
                     render.topology==D3D_PRIMITIVE_TOPOLOGY_LINELIST||render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                const auto compilerCut=disableGeometryCut?0u:logicalCut;
                if(compilerCut!=drawPipeline->description.stripCut){
                    drawPipeline=drawPipeline->companion(compilerCut==0?GraphicsCompanion::CutDisabled:
                        compilerCut==1?GraphicsCompanion::Cut16:GraphicsCompanion::Cut32);
                    if(!drawPipeline)return {SubmissionStatus::UnsupportedCommand,0};
                }
                bool fixedDepthBias=false;
                if((nativeIndexed||(!indirectCommand&&!useIndirect))&&!meshCommand&&!assemblePrimitives&&!viewGroup&&statistics.empty()&&streamQueries.empty()&&
                    drawPipeline->mode==GraphicsMode::Vertex&&!drawPipeline->description.streamOutput.count&&
                    (render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST||render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP)&&
                    drawPipeline->description.depth.depthEnable&&render.depth&&render.depth->description.format==DXGI_FORMAT_D24_UNORM_S8_UINT&&
                    render.depth->texture&&render.depth->texture.pixelFormat==MTLPixelFormatDepth32Float_Stencil8&&render.depth->texture.sampleCount==1&&
                    render.viewports.size()==1&&render.viewports[0].MinDepth<=render.viewports[0].MaxDepth&&
                    (render.depthBias!=0||render.slopeBias!=0)){
                    if(auto alternate=drawPipeline->companion(GraphicsCompanion::FixedDepthBias)){
                        drawPipeline=std::move(alternate);fixedDepthBias=true;
                    }
                }
                const bool vertexUavStrip=!indexed&&!meshCommand&&!assemblePrimitives&&strip&&
                    !guardBand&&!fixedDepthBias&&drawPipeline->mode==GraphicsMode::Vertex&&drawPipeline->vertexUsesUav;
                auto uncompactedPipeline=drawPipeline;
                const auto inputTopology=patchOutput?D3D_PRIMITIVE_TOPOLOGY_POINTLIST:geometryInputTopology(*drawPipeline,render.topology);
                StreamOutputCompaction compactionPlan{};
                bool compacted=false;
                if(!indirectCommand&&!useIndirect&&!meshCommand&&
                    (instances==1||(statistics.empty()&&streamQueries.empty()&&visibility.empty()))&&drawPipeline->compactStreamOutput&&
                    (statistics.empty()||drawPipeline->compactStreamOutput->companion(GraphicsCompanion::Statistics))&&
                    tessellationCompactionPlan(*drawPipeline,*drawPipeline->compactStreamOutput,render.topology,count,instances,queue_.device,compactionPlan)){
                    drawPipeline=drawPipeline->compactStreamOutput;compacted=true;
                }
                StreamOutputCaptureLayout directLayout{};
                std::uint32_t directRecords=0;
                std::uint64_t directBytes=0;
                bool directCapture=false;
                const bool rasterizedStream=uncompactedPipeline->description.streamOutput.rasterizedStream!=UINT32_MAX;
                const auto capturePrimitives=uncompactedPipeline->streamCaptureVertices?
                    graphicsInputPrimitiveCount({count,1,0,0,static_cast<std::uint32_t>(render.topology),0}):0u;
                const bool indirectCapture=useIndirect&&!rasterizedStream&&
                    uncompactedPipeline->requiresStreamOutputCapture&&uncompactedPipeline->streamCaptureInstances&&
                    (uncompactedPipeline->description.pipelineFlags&NativeVertexPassthroughGeometry)&&
                    uncompactedPipeline->geometryInstances==1&&
                    uncompactedPipeline->streamCaptureVertices==uncompactedPipeline->streamOutputPrimitiveVertices;
                const bool directInputCapture=!indirectCommand&&!useIndirect&&instances&&count&&
                    (instances==1||uncompactedPipeline->streamCaptureInstances||!capturePrimitives);
                if(!compacted&&!meshCommand&&(directInputCapture||indirectCapture)&&
                    !uncompactedPipeline->applicationRoot&&!(uncompactedPipeline->description.pipelineFlags&NativeLogicalVisibility)&&
                    uncompactedPipeline->streamCaptureVertices&&uncompactedPipeline->streamOutputCapture&&
                    (statistics.empty()||uncompactedPipeline->streamOutputCaptureStatistics)&&
                    streamOutputCaptureLayout(uncompactedPipeline->description.streamOutput,directLayout)){
                    const auto recordsPerPrimitive=std::uint64_t(uncompactedPipeline->geometryInstances)*
                        uncompactedPipeline->streamCaptureVertices;
                    const auto maxBytes=std::min<std::uint64_t>(UINT32_MAX,queue_.device.maxBufferLength);
                    std::uint64_t primitives=capturePrimitives;
                    if(indirectCapture&&recordsPerPrimitive){
                        const auto &output=uncompactedPipeline->description.streamOutput;
                        primitives=UINT64_MAX;
                        for(unsigned slot=0;slot<4;++slot){
                            if(directLayout.slotStreams[slot]==UINT32_MAX)continue;
                            const auto &target=render.streamOutput[slot];
                            const auto available=target.address?target.length/output.strides[slot]/recordsPerPrimitive:0;
                            primitives=std::min<std::uint64_t>(primitives,available);
                        }
                    }
                    const auto draws=indirectCapture?1u:instances;
                    if(recordsPerPrimitive&&maxBytes>QueryCaptureDataOffset&&
                        (primitives?recordsPerPrimitive<=(maxBytes-QueryCaptureDataOffset)/directLayout.stride/primitives/draws:
                            uncompactedPipeline->requiresStreamOutputCapture)){
                        const auto records=primitives*recordsPerPrimitive*draws;
                        directRecords=static_cast<std::uint32_t>(records);
                        directBytes=QueryCaptureDataOffset+records*directLayout.stride;
                        directCapture=true;
                        drawPipeline=statistics.empty()?uncompactedPipeline->streamOutputCapture:
                            uncompactedPipeline->streamOutputCaptureStatistics;
                    }
                }
                const bool domainCapture=compacted&&compactionPlan.domainStride;
                if(uncompactedPipeline->requiresStreamOutputCapture&&!directCapture&&!domainCapture)
                    return {SubmissionStatus::UnsupportedCommand,0};
                if(domainCapture){
                    directRecords=compactionPlan.domainRecords;
                    directLayout.stride=compactionPlan.domainStride;
                    directBytes=QueryCaptureDataOffset+std::uint64_t(directRecords)*directLayout.stride;
                }
                const bool capturePayload=directCapture||domainCapture;
                const IndirectCaptureLayout indirectLayout{indirectCapture?uncompactedPipeline->streamCaptureVertices:0u,
                    directRecords,directLayout.stride};
                const bool rasterizedCapture=directCapture&&rasterizedStream;
                if(rasterizedCapture&&(!streamCaptureScratch.buffer||streamCaptureScratch.buffer.length<directBytes)){
                    [streamCaptureScratch.buffer release];
                    streamCaptureScratch.buffer=[queue_.device newBufferWithLength:directBytes
                        options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
                    if(!streamCaptureScratch.buffer)return {SubmissionStatus::MetalFailure,0};
                }
                const auto streamCaptureAddress=rasterizedCapture?streamCaptureScratch.buffer.gpuAddress:0;
                const auto sharedCaptureBytes=rasterizedCapture?0:directBytes;
                IRRuntimeVertexBuffer vertexBuffers[VertexInputSlots]{};
                for (unsigned i = 0; !meshCommand && i < VertexInputSlots; ++i) {
                    const auto &v = render.vertices[i];
                    if (v.BufferLocation && v.SizeInBytes) {
                        NSUInteger offset = 0;
                        const auto *buffer = addresses.resolve( v.BufferLocation, v.SizeInBytes, offset);
                        if (!buffer) return {SubmissionStatus::InvalidResource, 0};
                        addShaderAccess(buffer->native,false,D3D12_SHADER_VISIBILITY_VERTEX);
                        auto length=v.SizeInBytes;
                        const auto mask=drawPipeline->vertexAlignmentMask[i];
                        if((length&mask)&&!(v.StrideInBytes&mask))length&=~mask;
                        vertexBuffers[i] = {v.BufferLocation, length, v.StrideInBytes};
                    }
                }
                std::optional<RootState> fetchRoot;
                if(fetch.original){
                    std::array<std::array<std::uint32_t,4>,vertexFetchSpaces.size()> constants{};
                    RootState::CompanionArgument tools[2*vertexFetchSpaces.size()]{};
                    for(std::uint32_t i=0;i<fetch.count;++i){
                        const auto &binding=fetch.bindings[i];
                        const auto &v=vertexBuffers[binding.slot];
                        const auto base=binding.classification?(indexed?di.draw.StartInstanceLocation:dn.draw.StartInstanceLocation):
                            (indexed?static_cast<std::uint32_t>(di.draw.BaseVertexLocation):dn.draw.StartVertexLocation);
                        constants[i]={v.length,v.stride,base,binding.stepRate};
                        tools[2*i]={D3D12_ROOT_PARAMETER_TYPE_SRV,&v.addr,sizeof(v.addr)};
                        tools[2*i+1]={D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,constants[i].data(),sizeof(constants[i])};
                    }
                    fetchRoot.emplace().signature=applicationRoot;
                    if(!graphicsRoot.companionArguments(*applicationRoot,tools,2*fetch.count,fetchRoot->values))
                        return {SubmissionStatus::InvalidResource,0};
                }
                const auto &drawRoot=fetchRoot?*fetchRoot:graphicsRoot;
                const auto *boundGraphicsValues=&drawRoot.values;
                std::vector<std::byte> companionGraphicsArguments,queryGraphicsArguments;
                decltype(graphicsRoot)::CompanionArgument companionTools[3]{};
                std::size_t companionToolCount=0;
                const bool internalCapture=(drawPipeline->description.pipelineFlags&NativeConservativeCapture)!=0;
                const bool sidecar=(drawPipeline->description.pipelineFlags&NativeConservativeSidecar)!=0;
                std::uint64_t captureVertices=0;
                if(internalCapture){
                    if(useIndirect||indexed||meshCommand||drawPipeline->mode!=GraphicsMode::Geometry||
                        (render.topology!=D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST&&render.topology!=D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP))
                        return {SubmissionStatus::UnsupportedCommand,0};
                    const auto primitives=render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST?count/3:count>2?count-2:0;
                    captureVertices=std::max<std::uint64_t>(3,std::uint64_t(primitives)*instances*3);
                }
                PreparedIndirect sidecarRecords;
                std::uint64_t sidecarAddress=0;
                if(sidecar){
                    const auto stride=drawPipeline->conservativeRecordStride;
                    if(!captureVertices||!stride||captureVertices>(UINT32_MAX-16ull)/stride)return {SubmissionStatus::UnsupportedCommand,0};
                    const auto bytes=16+captureVertices*stride;
                    if(bytes>queue_.device.maxBufferLength)return {SubmissionStatus::MetalFailure,0};
                    sidecarRecords.buffer=[queue_.device newBufferWithLength:bytes options:MTLResourceStorageModeShared|MTLResourceHazardTrackingModeTracked];
                    if(!sidecarRecords.buffer)return {SubmissionStatus::MetalFailure,0};
                    const std::uint32_t header[4]={0,static_cast<std::uint32_t>(captureVertices/3),0,0};
                    std::memcpy(sidecarRecords.buffer.contents,header,sizeof(header));
                    sidecarAddress=sidecarRecords.buffer.gpuAddress;
                }
                const float depthValues[]={render.depthBias,render.slopeBias,render.biasClamp,
                    render.viewports.empty()?0.0f:render.viewports[0].MinDepth,
                    render.viewports.empty()?1.0f:render.viewports[0].MaxDepth};
                if(fixedDepthBias)companionTools[companionToolCount++]={D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
                    depthValues,sizeof(depthValues)};
                const bool conservativeRaster=(drawPipeline->description.pipelineFlags&NativeConservativeRaster)!=0;
                const bool drawableProjection=(drawPipeline->description.pipelineFlags&NativeConservativeDrawable)!=0;
                const auto viewportMode=drawableProjection?RasterViewportMode::ConservativeDrawable:
                    conservativeRaster?RasterViewportMode::Conservative:
                    guardBand?RasterViewportMode::GuardBand:RasterViewportMode::Native;
                std::uint64_t rasterAddress=0;
                if(drawPipeline->applicationRoot){
                    static_assert(rasterViewportCount==D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
                    struct RasterArguments {
                        float area[rasterViewportCount][4];
                        float depth[rasterViewportCount][4];
                        std::uint32_t pattern[2][2];
                        float depthBias[4];
                    } raster{};
                    static_assert(offsetof(RasterArguments,pattern)==16*projectedRasterPatternRow);
                    static_assert(offsetof(RasterArguments,depthBias)==16*(projectedRasterPatternRow+1));
                    const bool forcedCoverage=(drawPipeline->description.pipelineFlags&(NativeForcedRasterCoverage|NativeConservativeRaster))!=0;
                    const bool dynamicPattern=(drawPipeline->description.pipelineFlags&NativeRasterSamplePattern)!=0;
                    const bool geometry=drawPipeline->description.geometry!=0&&
                        !(drawPipeline->description.pipelineFlags&NativeAliasedGeometryRaster);
                    const auto drawable=drawableProjection?projectRenderPass(render,*drawPipeline,rasterProjection):RenderPassProjection{};
                    for(std::size_t i=0;geometry&&i<render.viewports.size()&&i<rasterViewportCount;++i){
                        raster.area[i][0]=render.viewports[i].Width;
                        raster.area[i][1]=render.viewports[i].Height;
                        raster.area[i][2]=render.viewports[i].TopLeftX;
                        raster.area[i][3]=render.viewports[i].TopLeftY;
                        if(forcedCoverage){
                            raster.depth[i][0]=render.viewports[i].MinDepth;
                            raster.depth[i][1]=render.viewports[i].MaxDepth;
                            if(drawableProjection){
                                raster.depth[i][2]=static_cast<float>(conservativeDrawableExtent(static_cast<std::uint32_t>(drawable.width)));
                                raster.depth[i][3]=static_cast<float>(conservativeDrawableExtent(static_cast<std::uint32_t>(drawable.height)));
                            }else if(conservativeRaster){
                                const auto &v=render.viewports[i];
                                const auto expanded=rasterViewport({v.TopLeftX,v.TopLeftY,v.Width,v.Height,v.MinDepth,v.MaxDepth},viewportMode);
                                raster.depth[i][2]=expanded.width?static_cast<float>(v.Width/expanded.width):1.0f;
                                raster.depth[i][3]=expanded.height?static_cast<float>(v.Height/expanded.height):1.0f;
                            }
                        }
                    }
                    if(dynamicPattern){
                        const auto samples=rasterSampleCount(drawPipeline->description);
                        const bool programmed=render.sampleCount==samples;
                        const auto *standard=samples==1u?standardRasterSampleOffsets1:samples==4u?standardRasterSampleOffsets4:
                            samples==8u?standardRasterSampleOffsets8:samples==projectedRasterSamples?projectedRasterSampleOffsets:nullptr;
                        if(!standard)return {SubmissionStatus::InvalidRecording,0};
                        for(unsigned i=0;i<samples;++i)for(unsigned axis=0;axis<2;++axis){
                            const auto v=drawPipeline->description.sampleQuality==DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN?0:
                                programmed?render.samplePositions[2*i+axis]:standard[i][axis];
                            if(v<-8||v>7)return {SubmissionStatus::InvalidRecording,0};
                            raster.pattern[axis][i/8]|=(static_cast<std::uint32_t>(v)&15u)<<((i%8)*4);
                        }
                    }
                    if(conservativeRaster){
                        raster.depthBias[0]=render.depthBias;
                        raster.depthBias[1]=render.slopeBias;
                        raster.depthBias[2]=render.biasClamp;
                        if(render.depth){
                            switch(render.depth->description.format){
                                case DXGI_FORMAT_D16_UNORM:raster.depthBias[3]=1.0f/65535.0f;break;
                                case DXGI_FORMAT_D24_UNORM_S8_UINT:raster.depthBias[3]=1.0f/16777215.0f;break;
                                default:break;
                            }
                        }
                    }
                    const auto bytes=conservativeRaster?sizeof(raster):dynamicPattern?offsetof(RasterArguments,depthBias):
                        forcedCoverage?offsetof(RasterArguments,pattern):sizeof(raster.area);
                    const auto allocation=lifetime->transientStorage.allocate(queue_.device,bytes,256);
                    if(!allocation.buffer)return {SubmissionStatus::MetalFailure,0};
                    std::memcpy(static_cast<std::byte *>(allocation.buffer.contents)+allocation.offset,&raster,bytes);
                    rasterAddress=allocation.buffer.gpuAddress+allocation.offset;
                    if(geometry)addShaderAccess(allocation.buffer,false,D3D12_SHADER_VISIBILITY_GEOMETRY);
                    if(dynamicPattern)addShaderAccess(allocation.buffer,false,D3D12_SHADER_VISIBILITY_PIXEL);
                    companionTools[companionToolCount++]={D3D12_ROOT_PARAMETER_TYPE_CBV,&rasterAddress,sizeof(rasterAddress)};
                }
                if(sidecarAddress)companionTools[companionToolCount++]={D3D12_ROOT_PARAMETER_TYPE_UAV,&sidecarAddress,sizeof(sidecarAddress)};
                if(companionToolCount){
                    if(!drawRoot.companionArguments(*drawPipeline->root,companionTools,companionToolCount,
                        companionGraphicsArguments))return {SubmissionStatus::InvalidResource,0};
                    boundGraphicsValues=&companionGraphicsArguments;
                }
                GraphicsStatisticsDraw statisticsDraw{};
                MeshStatisticsDraw meshStatisticsDraw{};
                const auto &logicalStatistics=graphicsPipeline->description;
                const bool projectedStreamOutput=logicalStatistics.streamOutput.count&&
                    (logicalStatistics.pipelineFlags&NativeVertexPassthroughGeometry);
                const bool projectedVertex=graphicsPipeline->mode==GraphicsMode::Geometry&&usesSyntheticRasterGeometry(logicalStatistics)&&
                    !logicalStatistics.hull&&!logicalStatistics.domain&&!logicalStatistics.mesh&&!logicalStatistics.streamOutput.count;
                const bool passthroughStatistics=!statistics.empty()&&!meshCommand&&drawPipeline->mode==GraphicsMode::Geometry&&
                    (drawPipeline->vertexPassthrough||projectedStreamOutput)&&drawPipeline->meshDescriptor;
                bool noClipStatistics=(passthroughStatistics&&!drawPipeline->meshDescriptor.rasterizationEnabled)||
                    (!statistics.empty()&&drawPipeline->mode==GraphicsMode::Vertex&&
                     (logicalStatistics.pipelineFlags&NativeVertexRasterDisabled));
                const bool geometryStatistics=!statistics.empty()&&!meshCommand&&!projectedVertex&&
                    (drawPipeline->mode==GraphicsMode::Geometry||(drawPipeline->mode==GraphicsMode::Tessellation&&logicalStatistics.geometry))&&
                    !passthroughStatistics&&drawPipeline->meshDescriptor&&!drawPipeline->meshDescriptor.rasterizationEnabled;
                const bool tessellationGeometryStatistics=geometryStatistics&&drawPipeline->mode==GraphicsMode::Tessellation;
                const bool syntheticTessellationStatistics=!statistics.empty()&&!meshCommand&&drawPipeline->queryTessellationProjection&&
                    drawPipeline->meshDescriptor&&drawPipeline->meshDescriptor.rasterizationEnabled;
                const bool rasterGeometryStatistics=syntheticTessellationStatistics||(!statistics.empty()&&!meshCommand&&!projectedVertex&&logicalStatistics.geometry&&
                    !usesSyntheticRasterGeometry(logicalStatistics)&&(drawPipeline->mode==GraphicsMode::Geometry||drawPipeline->mode==GraphicsMode::Tessellation)&&
                    !drawPipeline->vertexPassthrough&&drawPipeline->meshDescriptor&&drawPipeline->meshDescriptor.rasterizationEnabled);
                const bool meshGeometryStatistics=rasterGeometryStatistics||tessellationGeometryStatistics;
                const bool iaStatistics=!statistics.empty()&&!meshCommand&&
                    ((drawPipeline->mode==GraphicsMode::Vertex&&!drawPipeline->description.streamOutput.count)||passthroughStatistics||geometryStatistics||rasterGeometryStatistics||
                     (projectedVertex&&(logicalStatistics.pipelineFlags&(NativeRasterInputProjection|NativeVertexPassthroughGeometry))));
                const bool indexedStatistics=iaStatistics&&indexed;
                const bool indirectMeshStatistics=!statistics.empty()&&meshCommand&&useIndirect&&
                    drawPipeline->mode==GraphicsMode::Mesh&&drawPipeline->meshDescriptor&&drawPipeline->meshDescriptor.rasterizationEnabled;
                const bool indirectStatistics=indirectMeshStatistics||(iaStatistics&&useIndirect&&(!assemblePrimitives||indexed||projectAdjacency));
                const bool deferredStatistics=indexedStatistics||indirectStatistics;
                auto reserveStatisticsScratch=[&](std::uint64_t bytes){
                    if(bytes>queue_.device.maxBufferLength)return false;
                    if(!statisticsScratch.buffer||statisticsScratch.buffer.length<bytes){
                        [statisticsScratch.buffer release];
                        statisticsScratch.buffer=[queue_.device newBufferWithLength:bytes
                            options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
                    }
                    return statisticsScratch.buffer!=nil;
                };
                auto meshGeometryStatisticsSize=[&](std::uint64_t &bytes){
                    const auto iaVertices=std::uint64_t(statisticsDraw.vertices)*statisticsDraw.instances;
                    const auto iaPrimitives=std::uint64_t(graphicsInputPrimitiveCount(statisticsDraw))*statisticsDraw.instances;
                    if(!drawPipeline->queryGeometryPrimitiveVertices||drawPipeline->queryGeometryPrimitiveVertices>3)return false;
                    if(tessellationGeometryStatistics){
                        meshStatisticsDraw={0,3,1,drawPipeline->queryGeometryPrimitiveVertices,statisticsDraw.depthClip,0,iaVertices,iaPrimitives};
                        meshStatisticsDraw.clipCount=drawPipeline->queryGeometryClipCount;
                        std::uint32_t stride=0;return meshStatisticsSize(meshStatisticsDraw,bytes,stride);
                    }
                    const auto stream=logicalStatistics.streamOutput.count?logicalStatistics.streamOutput.rasterizedStream:0u;
                    if(stream>=4||!(drawPipeline->queryGeometryPositionMask&(1u<<stream))||!drawPipeline->queryGeometryMaxVertices)return false;
                    std::uint64_t capacity=iaPrimitives;
                    const auto multiply=[&](std::uint32_t factor){
                        if(!factor||capacity>UINT32_MAX/factor)return false;capacity*=factor;return true;
                    };
                    if(drawPipeline->mode==GraphicsMode::Tessellation&&!multiply(drawPipeline->tessellationMaxVerticesPerPatch))return false;
                    if(!multiply(drawPipeline->geometryInstances)||!multiply(drawPipeline->queryGeometryMaxVertices))return false;
                    meshStatisticsDraw={static_cast<std::uint32_t>(capacity),3,1,drawPipeline->queryGeometryPrimitiveVertices,
                        statisticsDraw.depthClip,stream,iaVertices,iaPrimitives};
                    meshStatisticsDraw.clipCount=drawPipeline->queryGeometryClipCount;
                    std::uint32_t stride=0;return meshStatisticsSize(meshStatisticsDraw,bytes,stride);
                };
                auto meshStatisticsGroups=[&](std::uint32_t x,std::uint32_t y,std::uint32_t z){
                    if(x>=65536u||y>=65536u||z>=65536u)return false;
                    const auto groups=std::uint64_t(x)*y*z;
                    if(groups>MeshDispatchMaximumGroups)return false;
                    const auto maximum=groups*drawPipeline->meshAmplificationBound;
                    if(maximum>UINT32_MAX)return false;
                    meshStatisticsDraw.groups=static_cast<std::uint32_t>(maximum);
                    return true;
                };
                bool meshGroupStatistics=false,meshCaptureStatistics=false,meshRasterStatistics=false;
                const bool logicalVisibility=(drawPipeline->description.pipelineFlags&NativeLogicalVisibility)!=0;
                const bool logicalVisibilityQuery=logicalVisibility&&!visibility.empty();
                if(modern&&logicalVisibilityQuery){
                    if(!segmented)return fallbackModern();
                    finishModernRecording();
                }
                const bool queryShader=logicalVisibilityQuery||!statistics.empty();
                const bool countedLogicalVisibility=logicalVisibility&&queryShader;
                const bool streamQueryDraw=!internalCapture&&!streamQueries.empty()&&drawPipeline->description.streamOutput.count!=0;
                const bool concurrentStreamVisibility=countedLogicalVisibility&&streamQueryDraw&&
                    (drawPipeline->description.pipelineFlags&NativeConservativeStreamOutput);
                std::uint64_t visibilityAddress=0;
                if(queryShader){
                    std::uint64_t bytes=concurrentStreamVisibility?QueryCaptureDataOffset:PipelineStatisticsFields*8;
                    if(!statistics.empty()){
                        meshGroupStatistics=meshCommand&&drawPipeline->mode==GraphicsMode::Mesh&&drawPipeline->meshDescriptor;
                        if(!meshGroupStatistics&&((indexed&&!indexedStatistics)||(useIndirect&&!indirectStatistics)||meshCommand||
                            (graphicsPipeline->mode!=GraphicsMode::Vertex&&!projectedVertex&&!passthroughStatistics&&!geometryStatistics&&!rasterGeometryStatistics)))
                            return {SubmissionStatus::UnsupportedCommand,0};
                        if(!directCapture)drawPipeline=drawPipeline->companion(GraphicsCompanion::Statistics);
                        if(drawPipeline&&passthroughStatistics&&!drawPipeline->queryCapturesPosition&&
                            !logicalStatistics.fragment&&!logicalStatistics.colorCount&&!logicalStatistics.depthFormat)
                            noClipStatistics=true;
                        if(!drawPipeline||((geometryStatistics||rasterGeometryStatistics)?!drawPipeline->queryCapturesGeometryPrimitives:
                            !meshGroupStatistics&&!noClipStatistics&&!drawPipeline->queryCapturesPosition))
                            return {SubmissionStatus::UnsupportedCommand,0};
                        if(meshGroupStatistics){
                            meshRasterStatistics=drawPipeline->meshDescriptor.rasterizationEnabled;
                            meshCaptureStatistics=drawPipeline->queryCapturesMeshOutput;
                            if(meshRasterStatistics&&!meshCaptureStatistics)return {SubmissionStatus::UnsupportedCommand,0};
                            if(meshCaptureStatistics){
                                meshStatisticsDraw.vertices=drawPipeline->meshMaximumVertices;
                                meshStatisticsDraw.primitives=drawPipeline->meshMaximumPrimitives;
                                meshStatisticsDraw.primitiveVertices=drawPipeline->meshPrimitiveVertices;
                                meshStatisticsDraw.depthClip=drawPipeline->description.raster.depthClip;
                                meshStatisticsDraw.capturesCull=drawPipeline->queryCapturesMeshCull;
                                if(meshRasterStatistics&&!indirectMeshStatistics&&!meshStatisticsGroups(dispatch.first,dispatch.second,dispatch.third))
                                    return {SubmissionStatus::InvalidRecording,0};
                                std::uint32_t stride=0;
                                if(!meshStatisticsSize(meshStatisticsDraw,bytes,stride)||bytes>queue_.device.maxBufferLength)
                                    return {SubmissionStatus::UnsupportedCommand,0};
                            }
                        }
                        if(!meshGroupStatistics&&!deferredStatistics){
                            statisticsDraw={count,instances,dn.draw.StartVertexLocation,dn.draw.StartInstanceLocation,
                                static_cast<std::uint32_t>(inputTopology),drawPipeline->description.raster.depthClip};
                            if(!(meshGeometryStatistics?meshGeometryStatisticsSize(bytes):graphicsStatisticsSize(statisticsDraw,bytes))||
                                bytes>queue_.device.maxBufferLength)return {SubmissionStatus::UnsupportedCommand,0};
                        }
                    }else{
                        drawPipeline=drawPipeline->companion(concurrentStreamVisibility?
                            GraphicsCompanion::StreamStatisticsVisibility:GraphicsCompanion::LogicalVisibility);
                        if(!drawPipeline)return {SubmissionStatus::UnsupportedCommand,0};
                    }
                    if(!reserveStatisticsScratch(std::max(bytes,sharedCaptureBytes))||
                        (!deferredStatistics&&!((meshCaptureStatistics||meshGeometryStatistics)?initializeMeshStatistics(submission,statisticsScratch.buffer,meshStatisticsDraw,lifetime->orderingFence,priorGPU):
                        concurrentStreamVisibility?resetStreamOutputScratch(submission,statisticsScratch.buffer,lifetime->orderingFence,priorGPU):
                        (statistics.empty()||meshGroupStatistics)?resetStatistics(submission,statisticsScratch.buffer,0,lifetime->orderingFence,priorGPU):
                            initializeGraphicsStatistics(submission,statisticsScratch.buffer,statisticsDraw,lifetime->orderingFence,priorGPU))))
                        return {SubmissionStatus::MetalFailure,0};
                    const auto statisticsAddress=statisticsScratch.buffer.gpuAddress;
                    decltype(graphicsRoot)::CompanionArgument statisticsTools[3]={{D3D12_ROOT_PARAMETER_TYPE_UAV,&statisticsAddress,sizeof(statisticsAddress)}};
                    unsigned statisticsToolCount=1;
                    if(rasterizedCapture)statisticsTools[statisticsToolCount++]={D3D12_ROOT_PARAMETER_TYPE_UAV,
                        &streamCaptureAddress,sizeof(streamCaptureAddress)};
                    if(countedLogicalVisibility){
                        if(!visibilityScratch.buffer)visibilityScratch.buffer=[queue_.device newBufferWithLength:8
                            options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
                        if(!visibilityScratch.buffer||!resetVisibilityCounter(submission,visibilityScratch.buffer,0,lifetime->orderingFence,true))
                            return {SubmissionStatus::MetalFailure,0};
                        visibilityAddress=visibilityScratch.buffer.gpuAddress;
                        statisticsTools[statisticsToolCount++]={D3D12_ROOT_PARAMETER_TYPE_UAV,&visibilityAddress,sizeof(visibilityAddress)};
                    }
                    if(rasterAddress)statisticsTools[statisticsToolCount++]=companionTools[0];
                    if(!drawRoot.companionArguments(*drawPipeline->root,statisticsTools,statisticsToolCount,queryGraphicsArguments))
                        return {SubmissionStatus::MetalFailure,0};
                    boundGraphicsValues=&queryGraphicsArguments;priorGPU=true;waitNext=true;
                }
                const bool combinedStreamStatistics=streamQueryDraw&&(geometryStatistics||rasterGeometryStatistics);
                bool streamQueryShader=concurrentStreamVisibility||combinedStreamStatistics||capturePayload;
                id<MTLBuffer> streamQueryBuffer=streamQueryShader?statisticsScratch.buffer:nil;
                const auto bindStreamQueryArguments=[&](){
                    if(!drawPipeline||!streamQueryBuffer)return false;
                    const auto address=streamQueryBuffer.gpuAddress;
                    decltype(graphicsRoot)::CompanionArgument tools[3]={{D3D12_ROOT_PARAMETER_TYPE_UAV,&address,sizeof(address)}};
                    unsigned toolCount=1;
                    if(rasterizedCapture)tools[toolCount++]={D3D12_ROOT_PARAMETER_TYPE_UAV,&streamCaptureAddress,sizeof(streamCaptureAddress)};
                    if(concurrentStreamVisibility)tools[toolCount++]={D3D12_ROOT_PARAMETER_TYPE_UAV,&visibilityAddress,sizeof(visibilityAddress)};
                    if(rasterAddress)tools[toolCount++]=companionTools[0];
                    return drawRoot.companionArguments(*drawPipeline->root,tools,toolCount,queryGraphicsArguments);
                };
                if(capturePayload&&statistics.empty()){
                    if(domainCapture&&streamQueryDraw){
                        drawPipeline=drawPipeline->companion(GraphicsCompanion::StreamStatistics);
                        if(!drawPipeline)return {SubmissionStatus::UnsupportedCommand,0};
                    }
                    const auto scratchBytes=rasterizedCapture?QueryCaptureDataOffset:directBytes;
                    if(!streamScratch.buffer||streamScratch.buffer.length<scratchBytes){
                        [streamScratch.buffer release];
                        streamScratch.buffer=[queue_.device newBufferWithLength:scratchBytes
                            options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
                    }
                    streamQueryBuffer=streamScratch.buffer;
                    if(!streamQueryBuffer||!resetStreamOutputScratch(submission,streamQueryBuffer,lifetime->orderingFence,priorGPU)||
                        !bindStreamQueryArguments())return {SubmissionStatus::MetalFailure,0};
                    boundGraphicsValues=&queryGraphicsArguments;priorGPU=waitNext=true;
                }
                if(streamQueryDraw&&!capturePayload&&!concurrentStreamVisibility&&!combinedStreamStatistics){
                    if(!streamScratch.buffer)streamScratch.buffer=[queue_.device newBufferWithLength:QueryCaptureDataOffset
                        options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
                    streamQueryBuffer=streamScratch.buffer;
                    if(!streamQueryBuffer||!resetStreamOutputScratch(submission,streamQueryBuffer,
                        lifetime->orderingFence,priorGPU))return {SubmissionStatus::MetalFailure,0};
                    if(!drawPipeline->vertexPassthrough&&!projectedStreamOutput){
                        drawPipeline=drawPipeline->companion(GraphicsCompanion::StreamStatistics);
                        if(!drawPipeline)return {SubmissionStatus::UnsupportedCommand,0};
                        if(!bindStreamQueryArguments())return {SubmissionStatus::MetalFailure,0};
                        boundGraphicsValues=&queryGraphicsArguments;streamQueryShader=true;
                    }
                    priorGPU=waitNext=true;
                }
                if(indexed&&strip&&!assemblePrimitives&&drawPipeline->mode==GraphicsMode::Vertex){
                    if(drawPipeline->description.stripCut!=nativeCut){
                        drawPipeline=drawPipeline->companion(GraphicsCompanion::Strip);
                        if(!drawPipeline)return {SubmissionStatus::UnsupportedCommand,0};
                    }
                }
                if(compacted){
                    compactionPlan={};
                    if(!tessellationCompactionPlan(*uncompactedPipeline,*drawPipeline,render.topology,count,instances,queue_.device,compactionPlan)){
                        if(domainCapture)return {SubmissionStatus::UnsupportedCommand,0};
                        compacted=false;drawPipeline=uncompactedPipeline;
                        if(streamQueryShader){
                            drawPipeline=drawPipeline->companion(concurrentStreamVisibility?
                                GraphicsCompanion::StreamStatisticsVisibility:GraphicsCompanion::StreamStatistics);
                            if(!bindStreamQueryArguments())
                                return {SubmissionStatus::MetalFailure,0};
                        }
                    }
                }
                std::shared_ptr<NativeGraphicsPipeline> stripNormal,stripPipeline;
                IRRuntimeDrawInfo stripUniform{};
                MTLSize stripObjectThreads{},stripMeshThreads{};
                std::uint32_t stripMinimum=0,stripOverlap=0;
                const auto stripEligible=[&](std::uint32_t vertices,std::uint32_t instanceCount){
                    return instanceCount&&vertices>=stripMinimum&&
                        vertices<=std::uint32_t(stripUniform.objectThreadgroupVertexStride)+stripOverlap;
                };
                if(vertexUavStrip&&drawPipeline->mode==GraphicsMode::Vertex&&(useIndirect||(count&&instances))){
                    auto alternate=drawPipeline->companion(GraphicsCompanion::Strip);
                    if(alternate&&alternate->vertexPassthrough&&alternate->root==drawPipeline->root&&
                        geometryConfiguration(*alternate,nativePrimitiveType(render.topology),MTLIndexTypeUInt32,false,
                            stripUniform,stripObjectThreads,stripMeshThreads,stripMinimum,stripOverlap)){
                        if(useIndirect){
                            if(modern)return fallbackModern();
                            stripNormal=drawPipeline;
                            stripPipeline=std::move(alternate);
                        }else if(stripEligible(count,instances)){
                            if(modern)return fallbackModern();
                            closeDirectRender();
                            drawPipeline=std::move(alternate);
                        }
                    }
                }
                const bool indirectStrip=stripPipeline!=nullptr;
                if(modern&&!drawPipeline->modernSupported()){
                    if(!segmented)return fallbackModern();
                    finishModernRecording();
                }
                std::optional<RenderPassProjection> nativeProjection;
                id<MTLRenderPipelineState> nativePipeline=nil;
                if(modern&&segmented){
                    nativeProjection=projectRenderPass(render,*drawPipeline,rasterProjection);
                    const auto &logical=*nativeProjection;
                    const bool mapping=drawPipeline->colorMapping&&colorAttachmentMappingFits(logical);
                    nativePipeline=drawPipeline->modernStateForPass(*work.inputs->device,logicalAttachmentKey(logical,mapping));
                    if(!nativePipeline)finishModernRecording();
                }
                auto mode = drawPipeline->mode;
                bool emulatedMesh = mode == GraphicsMode::Geometry || mode == GraphicsMode::Tessellation;
                bool meshWork = emulatedMesh || meshCommand;
                if ((mode == GraphicsMode::Mesh) != meshCommand)
                    return {SubmissionStatus::UnsupportedCommand, 0};
                if (!meshCommand) {
                    const bool ordinary = fan||(render.topology >= D3D_PRIMITIVE_TOPOLOGY_POINTLIST &&
                        render.topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                    const bool adjacency = render.topology >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ &&
                        render.topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
                    const bool patch = render.topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
                        render.topology <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST;
                    if ((mode == GraphicsMode::Vertex && !ordinary) ||
                        (mode == GraphicsMode::Geometry && !patchOutput &&
                            (drawPipeline->geometryPatchWidth ? inputTopology==render.topology : !ordinary&&!adjacency)) ||
                        (mode == GraphicsMode::Tessellation && !patch))
                        return {SubmissionStatus::UnsupportedCommand, 0};
                }
                auto tessellation=drawPipeline->tessellation;
                if(mode==GraphicsMode::Tessellation&&!tessellationDrawConfiguration(*drawPipeline,render.topology,tessellation))
                    return {SubmissionStatus::UnsupportedCommand,0};
                const auto &logicalStreamOutput=compacted?uncompactedPipeline->description.streamOutput:drawPipeline->description.streamOutput;
                const bool streamOutput=logicalStreamOutput.count!=0;
                if(drawPipeline->packedPatchOutput){
                    StreamOutputCaptureLayout layout{};
                    if(!patchWidth||!streamOutputCaptureLayout(logicalStreamOutput,layout))
                        return {SubmissionStatus::InvalidRecording,0};
                    auto &plan=compactionPlan;
                    plan.packed=1;
                    plan.primitiveVertices=patchWidth;
                    plan.sourceStride[0]=layout.stride-4;
                    std::uint64_t patches=useIndirect?UINT32_MAX:std::uint64_t(count/patchWidth)*instances;
                    for(unsigned i=0;i<4;++i){
                        if(!layout.payloadBytes[i])continue;
                        const auto stride=logicalStreamOutput.strides[i];
                        if(stride>UINT32_MAX/patchWidth)return {SubmissionStatus::InvalidRecording,0};
                        plan.declaredMask|=1u<<i;
                        plan.destinationStride[i]=stride;
                        plan.sourceOffsets[i]=layout.payloadOffsets[i]-4;
                        plan.payloadBytes[i]=layout.payloadBytes[i];
                        patches=std::min<std::uint64_t>(patches,render.streamOutput[i].length/(stride*patchWidth));
                    }
                    if(patches>UINT32_MAX)return {SubmissionStatus::InvalidRecording,0};
                    plan.rawPrimitives=std::max(1u,static_cast<std::uint32_t>(patches));
                }
                const bool scatterOutput=compacted||drawPipeline->packedPatchOutput;
                const auto streamPrimitiveVertices=patchWidth?patchWidth:drawPipeline->streamOutputPrimitiveVertices?
                    drawPipeline->streamOutputPrimitiveVertices:
                    render.topology==D3D_PRIMITIVE_TOPOLOGY_POINTLIST?1u:
                    render.topology==D3D_PRIMITIVE_TOPOLOGY_LINELIST||
                    render.topology==D3D_PRIMITIVE_TOPOLOGY_LINESTRIP||
                    render.topology==D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ||
                    render.topology==D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ?2u:3u;
                auto assembledTopology=inputTopology;
                if(assemblePrimitives&&(!assembledListWidth||projectAdjacency)){
                    assembledTopology=render.topology==D3D_PRIMITIVE_TOPOLOGY_LINESTRIP?D3D_PRIMITIVE_TOPOLOGY_LINELIST:
                        render.topology==D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ?D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
                        render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ&&!projectAdjacency?
                            D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
                }
                std::uint8_t nativePrimitive=MTLPrimitiveTypeTriangle;
                if(!meshCommand)encodePrimitiveTopology(nativePrimitive,assembledTopology);
                const auto primitive=static_cast<MTLPrimitiveType>(nativePrimitive);
                if(dynamicIndex&&(!indexed||(strip&&!indirectAssembly&&!emulatedMesh)))
                    return {SubmissionStatus::UnsupportedCommand,0};
                const BufferResource *indexResource = nullptr;
                PreparedIndirect paddedIndex;
                BufferResource paddedIndexResource{};
                NSUInteger indexOffset = 0,modernIndexLength=0;
                MTLIndexType indexType = MTLIndexTypeUInt16;
                if (indexed && !dynamicIndex&&!indirectAssembly) {
                    if (render.index.Format == DXGI_FORMAT_R32_UINT) indexType = MTLIndexTypeUInt32;
                    const std::uint64_t elementBytes = indexType == MTLIndexTypeUInt32 ? 4 : 2;
                    const auto start = useIndirect ? 0u : std::uint64_t(di.draw.StartIndexLocation) * elementBytes;
                    const auto bytes = useIndirect ? render.index.SizeInBytes : count * elementBytes;
                    if(!render.index.BufferLocation||!render.index.SizeInBytes){
                        if(emulatedMesh){
                            indexResource=&paddedIndexResource;
                        }else if(useIndirect){
                            return {SubmissionStatus::UnsupportedCommand,0};
                        }
                    }else{
                        if(start>UINT64_MAX-render.index.BufferLocation)return {SubmissionStatus::InvalidResource,0};
                        const auto available=start<render.index.SizeInBytes ?
                            std::min<std::uint64_t>(bytes,render.index.SizeInBytes-start)/elementBytes*elementBytes:0;
                        if(available){
                            indexResource=addresses.resolve(render.index.BufferLocation+start,available,indexOffset);
                            if(!indexResource)return {SubmissionStatus::InvalidResource,0};
                        }
                        modernIndexLength=available;
                        if(!modern&&!useIndirect&&available<bytes){
                            // Classic Metal has no explicit byte-range index
                            // argument. Materialize the valid prefix and zero
                            // out-of-view elements into real GPU storage.
                            const auto length=(bytes+3)&~UINT64_C(3);
                            if(length>queue_.device.maxBufferLength)return {SubmissionStatus::InvalidResource,0};
                            closeDirectRender();
                            paddedIndex.buffer=[queue_.device newBufferWithLength:length options:MTLResourceStorageModePrivate];
                            auto encoder=[submission blitCommandEncoder];
                            if(!paddedIndex.buffer||!encoder)return {SubmissionStatus::MetalFailure,0};
                            if(priorGPU)[encoder waitForFence:lifetime->orderingFence];
                            [encoder fillBuffer:paddedIndex.buffer range:NSMakeRange(0,length) value:0];
                            if(available)[encoder copyFromBuffer:indexResource->native sourceOffset:indexOffset
                                toBuffer:paddedIndex.buffer destinationOffset:0 size:available];
                            [encoder updateFence:lifetime->orderingFence];[encoder endEncoding];
                            paddedIndexResource={paddedIndex.buffer,0,length};indexResource=&paddedIndexResource;indexOffset=0;
                            priorGPU=waitNext=true;
                        }
                    }
                    if(!indexResource){
                        if(modern)return fallbackModern();
                        // The vertex-only classic encoder requires an actual
                        // index buffer even for a null D3D12 view. Zero indices
                        // produce the D3D12 null-view vertex ID without bias.
                        if(useIndirect)return {SubmissionStatus::UnsupportedCommand,0};
                        const auto length=(bytes+3)&~UINT64_C(3);
                        if(length>queue_.device.maxBufferLength)return {SubmissionStatus::InvalidResource,0};
                        closeDirectRender();
                        paddedIndex.buffer=[queue_.device newBufferWithLength:length options:MTLResourceStorageModePrivate];
                        auto encoder=[submission blitCommandEncoder];
                        if(!paddedIndex.buffer||!encoder)return {SubmissionStatus::MetalFailure,0};
                        if(priorGPU)[encoder waitForFence:lifetime->orderingFence];
                        [encoder fillBuffer:paddedIndex.buffer range:NSMakeRange(0,length) value:0];
                        [encoder updateFence:lifetime->orderingFence];[encoder endEncoding];
                        paddedIndexResource={paddedIndex.buffer,0,length};indexResource=&paddedIndexResource;indexOffset=0;
                        di.draw.BaseVertexLocation=0;priorGPU=waitNext=true;
                    }
                    // Metal's fixed restart index must match the PSO strip-cut mode.
                    if (!emulatedMesh && !assemblePrimitives && (render.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP ||
                         render.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) &&
                        drawPipeline->description.stripCut != (indexType == MTLIndexTypeUInt32 ? 2u : 1u))
                        return {SubmissionStatus::UnsupportedCommand, 0};
                }
                struct StatisticsIndexRange {
                    id<MTLBuffer> source=nil;
                    NSUInteger offset=0,length=0;
                    std::uint32_t elementBytes=0;
                };
                auto resolveStatisticsIndices=[&](const D3D12_INDEX_BUFFER_VIEW &view,std::uint32_t startIndex,
                    std::uint32_t indexCount,StatisticsIndexRange &range){
                    range={};
                    range.elementBytes=view.Format==DXGI_FORMAT_R32_UINT?4u:2u;
                    const auto start=std::uint64_t(startIndex)*range.elementBytes;
                    if(!view.BufferLocation||start>=view.SizeInBytes)return true;
                    range.length=std::min<std::uint64_t>(std::uint64_t(indexCount)*range.elementBytes,
                        view.SizeInBytes-start)/range.elementBytes*range.elementBytes;
                    if(range.length){
                        if(start>UINT64_MAX-view.BufferLocation)return false;
                        const auto *resource=addresses.resolve(view.BufferLocation+start,range.length,range.offset);
                        if(!resource)return false;
                        range.source=resource->native;
                    }
                    return true;
                };
                auto readStatisticsIndices=[&](GraphicsStatisticsDraw &draw,const StatisticsIndexRange &range){
                    const bool strip=draw.topology==3||draw.topology==5||draw.topology==6||draw.topology==11||draw.topology==13;
                    const auto statisticsCut=(strip||assembledListWidth)?logicalCut:0u;
                    if(meshGeometryStatistics&&!statisticsCut){
                        draw.indexedPrimitiveCount=graphicsInputPrimitiveCount(draw);draw.indexed=true;return true;
                    }
                    if(range.length&&(!range.source||range.offset>range.source.length||
                        range.length>range.source.length-range.offset))return false;
                    PreparedIndirect readback;
                    const std::byte *data=nullptr;
                    if(range.length){
                        if(range.source.storageMode==MTLStorageModeShared&&range.source.contents){
                            if(priorGPU&&!finishArgumentPhase())return false;
                            data=static_cast<const std::byte *>(range.source.contents)+range.offset;
                        }else{
                            readback.buffer=[queue_.device newBufferWithLength:range.length options:MTLResourceStorageModeShared];
                            if(!readback.buffer||!encodeBufferCopy(submission,range.source,range.offset,readback.buffer,0,range.length,lifetime->orderingFence,priorGPU)||
                                !finishArgumentPhase()||!readback.buffer.contents)return false;
                            data=static_cast<const std::byte *>(readback.buffer.contents);
                        }
                    }
                    return prepareIndexedGraphicsStatistics(draw,data,range.length,range.elementBytes,statisticsCut,!meshGeometryStatistics)&&
                        (noClipStatistics||draw.lookup.empty()||drawPipeline->queryCapturesIndexedPosition);
                };
                auto initializeDeferredStatistics=[&]{
                    std::uint64_t bytes=0;
                    std::uint32_t stride=0;
                    if(!(indirectMeshStatistics?meshStatisticsSize(meshStatisticsDraw,bytes,stride):
                        meshGeometryStatistics?meshGeometryStatisticsSize(bytes):graphicsStatisticsSize(statisticsDraw,bytes))||
                        !reserveStatisticsScratch(std::max(bytes,sharedCaptureBytes))||
                        !((indirectMeshStatistics||meshGeometryStatistics)?initializeMeshStatistics(submission,statisticsScratch.buffer,meshStatisticsDraw,lifetime->orderingFence,priorGPU):
                            initializeGraphicsStatistics(submission,statisticsScratch.buffer,statisticsDraw,lifetime->orderingFence,priorGPU)))return false;
                    if(combinedStreamStatistics||capturePayload)streamQueryBuffer=statisticsScratch.buffer;
                    if(countedLogicalVisibility&&!resetVisibilityCounter(submission,visibilityScratch.buffer,0,lifetime->orderingFence,true))return false;
                    priorGPU=waitNext=true;
                    return true;
                };
                const auto patchStatisticsRoot=[&](std::byte *values,std::size_t size){
                    if(applicationRoot->arguments.size()>=drawPipeline->root->arguments.size())return false;
                    const auto &tool=drawPipeline->root->arguments[applicationRoot->arguments.size()];
                    const auto address=statisticsScratch.buffer.gpuAddress;
                    if(tool.type!=D3D12_ROOT_PARAMETER_TYPE_UAV||tool.bytes!=sizeof(address)||
                        tool.offset>size||sizeof(address)>size-tool.offset)return false;
                    std::memcpy(values+tool.offset,&address,sizeof(address));return true;
                };
                PreparedPrimitiveAssembly assembled;
                IRRuntimeDrawInfo assembledUniforms{};
                MTLSize assembledObject{},assembledMesh{};
                if(assemblePrimitives){
                    std::uint32_t minimum=0,overlap=0;
                    if(emulatedMesh&&!geometryConfiguration(*drawPipeline,primitive,MTLIndexTypeUInt32,true,
                        assembledUniforms,assembledObject,assembledMesh,minimum,overlap))
                        return {SubmissionStatus::UnsupportedCommand,0};
                }
                auto encodeAssembly=[&](PreparedPrimitiveAssembly &out,id<MTLBuffer> source,NSUInteger offset,NSUInteger length,
                    std::uint32_t elementBytes,std::uint32_t drawCount,std::uint32_t drawInstances,std::int32_t baseVertex,
                    std::uint32_t baseInstance,std::uint32_t firstVertex,id<MTLBuffer> predicate){
                    const bool projectList=projectAdjacency&&render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ;
                    const auto mode=assembledListWidth||projectList?PrimitiveAssemblyMode::List:
                        fan?PrimitiveAssemblyMode::Fan:PrimitiveAssemblyMode::Strip;
                    const auto vertices=assembledListWidth?assembledListWidth:projectList||render.topology==D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ?6u:
                        render.topology==D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ?4u:
                        render.topology==D3D_PRIMITIVE_TOPOLOGY_LINESTRIP?2u:3u;
                    const auto cut=indexed&&(!projectList||assembledListWidth)?logicalCut:0u;
                    closeDirectRender();
                    if(!indirect_->assemblePrimitives(submission,source,offset,length,elementBytes,cut,
                        vertices,drawCount,drawInstances,baseVertex,baseInstance,assembledUniforms.objectThreadgroupVertexStride,
                        mode,projectAdjacency,firstVertex,predicate,lifetime->orderingFence,priorGPU,
                        lifetime->transientStorage,out,indirectLayout))return false;
                    assembledUniforms.indexBuffer=out.indices.gpuAddress+out.indexOffset;
                    priorGPU=waitNext=true;return true;
                };
                if(assemblePrimitives&&!indirectAssembly){
                    const auto elementBytes=indexed?(indexType==MTLIndexTypeUInt32?4u:2u):0u;
                    NSUInteger length=0;
                    if(indexResource&&indexResource->native){
                        if(indexOffset<indexResource->baseOffset||indexOffset-indexResource->baseOffset>indexResource->length)
                            return {SubmissionStatus::InvalidResource,0};
                        length=std::min<std::uint64_t>(std::uint64_t(count)*elementBytes,
                            indexResource->length-(indexOffset-indexResource->baseOffset));
                    }
                    if(!encodeAssembly(assembled,indexResource?indexResource->native:nil,indexOffset,length,elementBytes,count,instances,
                        indexed?di.draw.BaseVertexLocation:emulatedMesh?static_cast<std::int32_t>(dn.draw.StartVertexLocation):0,
                        indexed?di.draw.StartInstanceLocation:dn.draw.StartInstanceLocation,
                        !indexed&&!emulatedMesh?dn.draw.StartVertexLocation:0,capturedPredicate.buffer))
                        return {SubmissionStatus::MetalFailure,0};
                    addShaderAccess(assembled.indices,false,D3D12_SHADER_VISIBILITY_VERTEX);
                    addShaderAccess(assembled.arguments,false,D3D12_SHADER_VISIBILITY_VERTEX);
                }
                if(indexResource)addShaderAccess(indexResource->native,false,D3D12_SHADER_VISIBILITY_VERTEX);
                if(iaStatistics&&!useIndirect&&capturedPredicate.buffer){
                    PreparedIndirect predicateReadback;
                    predicateReadback.buffer=[queue_.device newBufferWithLength:4 options:MTLResourceStorageModeShared];
                    if(!predicateReadback.buffer||!encodeBufferCopy(submission,capturedPredicate.buffer,0,predicateReadback.buffer,0,4,lifetime->orderingFence,priorGPU)||
                        !finishArgumentPhase())return {SubmissionStatus::MetalFailure,0};
                    std::uint32_t predicate=0;
                    std::memcpy(&predicate,predicateReadback.buffer.contents,sizeof(predicate));
                    if(!predicate)break;
                }
                if(indexedStatistics&&!useIndirect){
                    statisticsDraw={count,instances,static_cast<std::uint32_t>(di.draw.BaseVertexLocation),di.draw.StartInstanceLocation,
                        static_cast<std::uint32_t>(inputTopology),drawPipeline->description.raster.depthClip};
                    StatisticsIndexRange range;
                    if(!resolveStatisticsIndices(render.index,di.draw.StartIndexLocation,count,range)||
                        !readStatisticsIndices(statisticsDraw,range)||!initializeDeferredStatistics()||
                        !patchStatisticsRoot(queryGraphicsArguments.data(),queryGraphicsArguments.size()))
                        return {SubmissionStatus::MetalFailure,0};
                }
                if (useIndirect&&!nativeIndexed) {
                    if (!indirect_->prepare(submission, execute, arguments, *indirectBuffer, countBuffer,
                        *drawPipeline->root, *boundGraphicsValues, sparseRootRanges, meshCommand ? nullptr : &vertexBuffers,
                        meshCommand ? 0 : sizeof(vertexBuffers),
                        lifetime->orderingFence, priorGPU, capturedPredicate.buffer, prepared,indirectAssembly||indirectStatistics||indirectStrip))
                        return {SubmissionStatus::UnsupportedCommand, 0};
                    if(indirectAssembly){
                        if(!finishArgumentPhase()||!prepared.buffer.contents)return {SubmissionStatus::MetalFailure,0};
                    }else if (dynamicIndex || emulatedMesh) {
                        std::vector<std::pair<std::uint64_t,std::uint64_t>> ranges;
                        if (dynamicIndex) {
                            ranges.reserve(buffers.size());
                            for (const auto &entry : buffers)
                                if (entry.second.native && entry.second.length && !entry.second.transportAnchor)
                                    ranges.emplace_back(entry.second.native.gpuAddress + entry.second.baseOffset,
                                        entry.second.length);
                        }
                        if (emulatedMesh) {
                            IRRuntimeDrawInfo uniforms{};
                            std::uint32_t minimumVertices=0,overlap=0;
                            const bool configured=mode==GraphicsMode::Geometry ?
                                geometryConfiguration(*drawPipeline,primitive,indexType,indexed,
                                    uniforms,prepared.objectThreads,prepared.meshThreads,minimumVertices,overlap) :
                                asbTessellationIndirectConfiguration(static_cast<IRRuntimePrimitiveType>(primitive),
                                indexType,indexed,&tessellation,
                                &uniforms,&prepared.objectThreads,&prepared.meshThreads,&minimumVertices,&overlap);
                            if (!configured)
                                return {SubmissionStatus::UnsupportedCommand,0};
                            if (indexed && !dynamicIndex)
                                uniforms.indexBuffer=indexResource->native.gpuAddress+indexOffset;
                            if (!indirect_->prepareMeshCommands(submission,prepared,execute.maxCount,uniforms,
                                minimumVertices,overlap,ranges,lifetime->orderingFence,indirectLayout,patchWidth))
                                return {SubmissionStatus::UnsupportedCommand,0};
                        } else if (!indirect_->encodeIndexedCommands(submission,prepared,execute.maxCount,
                            primitive,heaps,ranges,lifetime->orderingFence))
                            return {SubmissionStatus::UnsupportedCommand,0};
                    }
                    if((indirectStatistics||indirectStrip)&&!indirectAssembly&&(!finishArgumentPhase()||!prepared.buffer.contents))
                        return {SubmissionStatus::MetalFailure,0};
                }
                std::vector<std::byte> streamInstanceArguments;
                const auto instanceOffset=drawPipeline->root->streamOutputInstanceOffset;
                if(compacted&&instances>1){
                    if(instanceOffset>boundGraphicsValues->size()||sizeof(std::uint32_t)>boundGraphicsValues->size()-instanceOffset)
                        return {SubmissionStatus::InvalidResource,0};
                    streamInstanceArguments=*boundGraphicsValues;
                    boundGraphicsValues=&streamInstanceArguments;
                }
                const auto streamDrawCount=compacted?instances:useIndirect&&(streamOutput||indirectAssembly||indirectStatistics||indirectStrip)?execute.maxCount:1u;
                for(std::uint32_t streamDraw=0;streamDraw<streamDrawCount;++streamDraw){
                if(streamDraw&&indirectStatistics&&!finishStatisticsPhase())return {SubmissionStatus::MetalFailure,0};
                if(!streamInstanceArguments.empty())std::memcpy(streamInstanceArguments.data()+instanceOffset,&streamDraw,sizeof(streamDraw));
                PreparedPrimitiveAssembly indirectAssembled;
                auto &drawAssembly=indirectAssembly?indirectAssembled:assembled;
                const auto argumentOffset=std::uint64_t(streamDraw)*prepared.stride;
                IRRuntimeDrawParams stripParams{};
                if(indirectStrip){
                    const auto *row=static_cast<const std::byte *>(prepared.buffer.contents)+argumentOffset;
                    std::memcpy(&stripParams,row,sizeof(stripParams.draw));
                    if(!stripParams.draw.vertexCountPerInstance||!stripParams.draw.instanceCount)continue;
                    drawPipeline=stripEligible(stripParams.draw.vertexCountPerInstance,stripParams.draw.instanceCount)?stripPipeline:stripNormal;
                    mode=drawPipeline->mode;
                    emulatedMesh=mode==GraphicsMode::Geometry;
                    meshWork=emulatedMesh;
                }
                if(indirectMeshStatistics){
                    auto *row=static_cast<std::byte *>(prepared.buffer.contents)+argumentOffset;
                    std::uint32_t grid[3]{};
                    std::memcpy(grid,row,sizeof(grid));
                    if(!grid[0]||!grid[1]||!grid[2])continue;
                    if(!meshStatisticsGroups(grid[0],grid[1],grid[2]))return {SubmissionStatus::InvalidRecording,0};
                    if(!initializeDeferredStatistics()||!patchStatisticsRoot(row+prepared.rootOffset,queryGraphicsArguments.size()))
                        return {SubmissionStatus::MetalFailure,0};
                }else if(indirectStatistics){
                    auto *row=static_cast<std::byte *>(prepared.buffer.contents)+argumentOffset;
                    IRRuntimeDrawParams params{};
                    std::memcpy(&params,row,indexed?sizeof(params.drawIndexed):sizeof(params.draw));
                    const auto drawCount=indexed?params.drawIndexed.indexCountPerInstance:params.draw.vertexCountPerInstance;
                    const auto drawInstances=indexed?params.drawIndexed.instanceCount:params.draw.instanceCount;
                    if(!drawCount||!drawInstances)continue;
                    if(dynamicIndex&&!indirectAssembly){
                        std::uint32_t valid=0;std::memcpy(&valid,row+8*sizeof(std::uint32_t),sizeof(valid));
                        if(!valid)continue;
                    }
                    statisticsDraw={drawCount,drawInstances,indexed?static_cast<std::uint32_t>(params.drawIndexed.baseVertexLocation):
                        params.draw.startVertexLocation,indexed?params.drawIndexed.startInstanceLocation:params.draw.startInstanceLocation,
                        static_cast<std::uint32_t>(inputTopology),drawPipeline->description.raster.depthClip};
                    if(indexed){
                        auto view=render.index;
                        if(dynamicIndex)std::memcpy(&view,row+prepared.indexOffset,sizeof(view));
                        StatisticsIndexRange range;
                        if(!resolveStatisticsIndices(view,params.drawIndexed.startIndexLocation,drawCount,range)||
                            !readStatisticsIndices(statisticsDraw,range))return {SubmissionStatus::MetalFailure,0};
                    }
                    if(!initializeDeferredStatistics()||!patchStatisticsRoot(row+prepared.rootOffset,queryGraphicsArguments.size()))
                        return {SubmissionStatus::MetalFailure,0};
                }
                if(indirectAssembly){
                    const auto *row=static_cast<const std::byte *>(prepared.buffer.contents)+argumentOffset;
                    IRRuntimeDrawParams params{};
                    std::memcpy(&params,row,indexed?sizeof(params.drawIndexed):sizeof(params.draw));
                    const auto drawCount=indexed?params.drawIndexed.indexCountPerInstance:params.draw.vertexCountPerInstance;
                    const auto drawInstances=indexed?params.drawIndexed.instanceCount:params.draw.instanceCount;
                    if(!drawCount||!drawInstances)continue;
                    id<MTLBuffer> source=nil;NSUInteger offset=0,length=0;
                    std::uint32_t elementBytes=0;
                    std::int32_t baseVertex=emulatedMesh?static_cast<std::int32_t>(params.draw.startVertexLocation):0;
                    if(indexed){
                        auto view=render.index;
                        if(dynamicIndex)std::memcpy(&view,row+prepared.indexOffset,sizeof(view));
                        StatisticsIndexRange range;
                        if(!resolveStatisticsIndices(view,params.drawIndexed.startIndexLocation,drawCount,range))
                            return {SubmissionStatus::InvalidResource,0};
                        elementBytes=range.elementBytes;source=range.source;offset=range.offset;length=range.length;
                        baseVertex=params.drawIndexed.baseVertexLocation;
                        if((!view.BufferLocation||!view.SizeInBytes)&&!emulatedMesh)baseVertex=0;
                    }
                    if(!encodeAssembly(drawAssembly,source,offset,length,elementBytes,drawCount,drawInstances,baseVertex,
                        indexed?params.drawIndexed.startInstanceLocation:params.draw.startInstanceLocation,
                        !indexed&&!emulatedMesh?params.draw.startVertexLocation:0,nil))return {SubmissionStatus::MetalFailure,0};
                }
                if(streamQueryDraw&&streamDraw&&!combinedStreamStatistics&&
                    !resetStreamOutputScratch(submission,streamQueryBuffer,lifetime->orderingFence,true))
                    return {SubmissionStatus::MetalFailure,0};
                PreparedStreamOutput streamState;
                auto captureBuffer=rasterizedCapture?streamCaptureScratch.buffer:streamQueryBuffer;
                if(domainCapture){
                    if(!captureBuffer||compactionPlan.domainRecords!=directRecords||compactionPlan.domainStride!=directLayout.stride)
                        return {SubmissionStatus::InvalidRecording,0};
                    compactionPlan.domainPayload=captureBuffer.gpuAddress+QueryCaptureDataOffset;
                    streamState.compactionResources.push_back(captureBuffer);
                }
                if(capturePayload&&!initializeStreamOutputCapture(submission,captureBuffer,directRecords,directLayout.stride,
                    uncompactedPipeline->streamCaptureInstances&&!indirectCapture?instances:0u,lifetime->orderingFence,priorGPU||indirectCapture,
                    indirectCapture?(indirectAssembly?drawAssembly.arguments:prepared.meshArguments):nil,
                    (indirectAssembly?drawAssembly.argumentOffset:std::uint64_t(streamDraw)*PreparedIndirect::meshRecordBytes)+
                    PreparedIndirect::captureHeaderOffset))return {SubmissionStatus::MetalFailure,0};
                if(capturePayload)priorGPU=waitNext=true;
                if(streamOutput){
                    if(streamQueryDraw&&!streamQueryShader){
                        StreamOutputAssembly assembly{};
                        assembly.topology=static_cast<std::uint32_t>(render.topology);
                        assembly.stripCut=logicalCut;
                        assembly.indexed=indexed||assemblePrimitives;assembly.indirect=useIndirect||assemblePrimitives;
                        if(assemblePrimitives){
                            assembly.topology=static_cast<std::uint32_t>(assembledTopology);
                            assembly.stripCut=0;
                            assembly.indexElementBytes=4;assembly.indexOffset=drawAssembly.indexOffset;
                            assembly.indexLength=drawAssembly.indexLength;
                        }else if(indexed&&indexResource&&indexResource->native){
                            assembly.indexElementBytes=indexType==MTLIndexTypeUInt32?4u:2u;
                            assembly.indexOffset=indexOffset;
                            const auto byteLength=useIndirect?std::uint64_t(render.index.SizeInBytes):
                                std::uint64_t(count)*assembly.indexElementBytes;
                            if(indexOffset<indexResource->baseOffset||
                                indexOffset-indexResource->baseOffset>indexResource->length)
                                return {SubmissionStatus::InvalidResource,0};
                            assembly.indexLength=std::min<std::uint64_t>(byteLength,
                                indexResource->length-(indexOffset-indexResource->baseOffset));
                        }
                        const std::uint32_t directDraw[5]={count,instances,0,0,0};
                        if(!countStreamOutputAssembly(submission,*streamQueries.front().heap,streamQueryBuffer,
                            assembly,assemblePrimitives?drawAssembly.indices:indexResource?indexResource->native:nil,
                            assemblePrimitives?drawAssembly.arguments:prepared.buffer,
                            assemblePrimitives?drawAssembly.argumentOffset:argumentOffset,directDraw,
                            lifetime->orderingFence,true))return {SubmissionStatus::UnsupportedCommand,0};
                    }
                    if(!streamOutputCapacity_)streamOutputCapacity_=newStreamOutputCapacityPipeline(queue_.device);
                    if(!prepareStreamOutput(submission,streamOutputCapacity_,
                        logicalStreamOutput,streamPrimitiveVertices,render,addresses,lifetime->orderingFence,
                        priorGPU||useIndirect,streamState,scatterOutput?&compactionPlan:nullptr,captureVertices,directCapture))return {SubmissionStatus::MetalFailure,0};
                    for(unsigned i=0;!internalCapture&&i<4;++i){
                        if(!(streamState.boundMask&(1u<<i)))continue;
                        NSUInteger offset=0;
                        if(const auto *target=addresses.resolve(streamState.arguments.buffers[i],streamState.arguments.lengths[i],offset))
                            addShaderAccess(target->native,true,D3D12_SHADER_VISIBILITY_VERTEX);
                        if(const auto *counter=addresses.resolve(streamState.arguments.counters[i],4,offset))
                            addShaderAccess(counter->native,true,D3D12_SHADER_VISIBILITY_VERTEX);
                    }
                    waitNext=true;
                }
                const auto logical=nativeProjection?*nativeProjection:projectRenderPass(render,*drawPipeline,rasterProjection);
                auto projection=logical;
                projection.colorMapping=drawPipeline->colorMapping&&colorAttachmentMappingFits(logical);
                ColorAttachmentMap mapping{0,1,2,3,4,5,6,7};
                if(projection.colorMapping&&coalesce){
                    if(!mapBoundRenderTargets(render,*drawPipeline,rasterProjection,
                        shaderViewResources,logical,projection,mapping))mapping={0,1,2,3,4,5,6,7};
                }
                const auto attachmentKey=logicalAttachmentKey(logical,projection.colorMapping);
                if(modern&&!nativePipeline)nativePipeline=drawPipeline->modernStateForPass(*work.inputs->device,attachmentKey);
                if(modern&&!nativePipeline)return fallbackModern();
                if(!modern)nativePipeline=drawPipeline->stateForPass(queue_.device,attachmentKey);
                if(!nativePipeline)return {SubmissionStatus::MetalFailure,0};
                const bool continuing=coalesce&&!drawPipeline->attachmentPolicy.requiresStoredAlpha&&
                    (modern?directRender.modernEncoder!=nil:directRender.encoder!=nil)&&
                    directRender.projection.identical(projection);
                if(!continuing){
                    closeDirectRender();
                    directRender.pass=makeRenderPass(projection);
                    if(!directRender.pass)return {SubmissionStatus::InvalidResource,0};
                    directRender.projection=projection;
                }
                auto *pass=directRender.pass;
                const auto visibilityWeight=(!logicalVisibilityQuery&&conservativeRaster&&(drawPipeline->description.pipelineFlags&NativeForcedRasterCoverage)&&
                    !(drawPipeline->description.pipelineFlags&NativeRasterSampleFrequency))?
                    rasterSampleCount(drawPipeline->description):1u;
                const bool splitVisibility=!logicalVisibilityQuery&&(visibility.size()>1||(!visibility.empty()&&(viewGroup||visibilityWeight>1)));
                if(modern&&splitVisibility)return fallbackModern();
                if (!visibility.empty()&&!logicalVisibilityQuery) {
                    if(!splitVisibility){
                        pass.visibilityResultBuffer=visibility.front().heap->visibility;
                        pass.visibilityResultType=MTLVisibilityResultTypeAccumulate;
                    }else{
                        if(!visibilityScratch.buffer)visibilityScratch.buffer=[queue_.device newBufferWithLength:8
                            options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
                        if(!visibilityScratch.buffer)return {SubmissionStatus::MetalFailure,0};
                        pass.visibilityResultBuffer=visibilityScratch.buffer;
                        pass.visibilityResultType=MTLVisibilityResultTypeReset;
                    }
                }
                retainSamplers();
                if(retainedGraphics.insert(drawPipeline.get()).second)lifetime->graphicsPipelines.push_back(drawPipeline);
                if(modern&&!continuing){
                    auto *nativePass=makeModernRenderPass(pass,projection.customSamples);
                    if(!nativePass)return fallbackModern();
                    for(unsigned i=0;i<8;++i)modernResource(pass.colorAttachments[i].texture);
                    modernResource(pass.depthAttachment.texture);modernResource(pass.stencilAttachment.texture);
                    modernResource(pass.visibilityResultBuffer);
                    directRender.modernEncoder=[modernOperation->command renderCommandEncoderWithDescriptor:nativePass];
                    [nativePass release];
                    if(!directRender.modernEncoder)return {SubmissionStatus::MetalFailure,0};
                    directRender.modernEncoder.label=@"D3D12 Metal4 direct render";
                    if(!sparse.empty())[directRender.modernEncoder barrierAfterQueueStages:MTLStageResourceState beforeStages:modernStages visibilityOptions:resourceVisibility];
                    [directRender.modernEncoder setArgumentTable:context.vertexTable atStages:MTLRenderStageVertex];
                    [directRender.modernEncoder setArgumentTable:context.fragmentTable atStages:MTLRenderStageFragment];
                }
                auto encoder=modern?(id<MTLRenderCommandEncoder>)directRender.modernEncoder:
                    continuing?directRender.encoder:[submission renderCommandEncoderWithDescriptor:pass];
                if(!encoder&&!modern&&!continuing&&projection.colorMapping){
                    auto ordinaryProjection=logical;
                    ordinaryProjection.colorMapping=false;
                    auto ordinaryState=drawPipeline->stateForPass(queue_.device,logicalAttachmentKey(logical,false));
                    auto *ordinaryPass=ordinaryState?makeRenderPass(ordinaryProjection):nil;
                    if(ordinaryPass){
                        ordinaryPass.visibilityResultBuffer=pass.visibilityResultBuffer;
                        ordinaryPass.visibilityResultType=pass.visibilityResultType;
                        [pass release];
                        pass=ordinaryPass;directRender.pass=ordinaryPass;
                        projection=ordinaryProjection;directRender.projection=projection;
                        mapping={0,1,2,3,4,5,6,7};nativePipeline=ordinaryState;
                        encoder=[submission renderCommandEncoderWithDescriptor:pass];
                    }
                }
                if (!encoder) return {SubmissionStatus::MetalFailure, 0};
                if(!modern)directRender.encoder=encoder;
                if(modern)directRender.bufferAliases|=activeBufferAliases;
                if(!modern&&!continuing)encoder.label=[NSString stringWithFormat:@"D3D12 %@ %@ draw%u",
                    streamOutput?@"stream-output":@"render",useIndirect?@"indirect":@"direct",streamDraw];
                const MTLRenderStages firstStages = meshWork ? MTLRenderStageObject | MTLRenderStageMesh : MTLRenderStageVertex;
                const auto stages = firstStages | MTLRenderStageFragment;
                directRender.stages=static_cast<MTLRenderStages>(directRender.stages|stages);
                if (!modern&&!continuing&&(useIndirect || waitNext)) [encoder waitForFence:lifetime->orderingFence beforeStages:firstStages];
                const bool mapChanged=projection.colorMapping&&(!continuing||directRender.mapping!=mapping);
                if(mapChanged){
                    if(!directRender.map)directRender.map=[MTLLogicalToPhysicalColorAttachmentMap new];
                    if(!directRender.map)return {SubmissionStatus::MetalFailure,0};
                    [directRender.map reset];
                    for(unsigned i=0;i<logical.range.colorCount;++i)
                        [directRender.map setPhysicalIndex:mapping[i] forLogicalIndex:i];
                    [encoder setColorAttachmentMap:directRender.map];
                    directRender.mapping=mapping;
                }
                directRender.pipeline.setPipeline(nativePipeline,projection.rasterSamples);
                if((directRender.pipeline.dirty&0x20)||mapChanged)
                    [encoder setRenderPipelineState:nativePipeline];
                if(viewGroup&&!(drawPipeline->description.pipelineFlags&NativeViewShaderRouting)){
                    const auto &location=viewGroup->viewInstancing.locations[activeViewIndex];
                    const MTLVertexAmplificationViewMapping mapping{location.viewport<rasterProjection.viewportCount?location.viewport:0u,
                        location.layer<std::max<NSUInteger>(1,logical.layers)?location.layer:0u};
                    [encoder setVertexAmplificationCount:1 viewMappings:&mapping];directRender.viewMapped=true;
                }else if(directRender.viewMapped){
                    [encoder setVertexAmplificationCount:1 viewMappings:nullptr];directRender.viewMapped=false;
                }
                if(!visibility.empty()&&!logicalVisibilityQuery)
                    [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting
                        offset:splitVisibility?0:std::uint64_t(visibility.front().index)*8];
                auto &nativeState=directRender.pipeline;
                const bool depthBounds=drawPipeline->description.depth.depthBounds!=0&&pass.depthAttachment.texture!=nil;
                const bool invertedDepthBounds=depthBounds&&render.minimumDepth>render.maximumDepth;
                auto depthStencil=invertedDepthBounds?work.inputs->device->invertedDepthBoundsState():
                    drawPipeline->depthStencilForView(
                        render.depth?render.depth->description.format:0,
                        (render.depth?render.depth->description.flags:0)|
                            ((render.depthAccess&RenderReadOnlyDepth)?D3D12_DSV_FLAG_READ_ONLY_DEPTH:0)|
                            ((render.depthAccess&RenderReadOnlyStencil)?D3D12_DSV_FLAG_READ_ONLY_STENCIL:0),render.depthAccess);
                if(invertedDepthBounds&&!depthStencil)return {SubmissionStatus::MetalFailure,0};
                nativeState.setDepthStencil(depthStencil);
                nativeState.setFillMode(drawPipeline->fillMode);
                nativeState.setCullMode(drawPipeline->cullMode);
                nativeState.setWinding(drawPipeline->winding);
                nativeState.setDepthClipMode(drawPipeline->depthClip);
                const bool projectedDepthBias=fixedDepthBias||conservativeRaster;
                nativeState.setDepthBias(projectedDepthBias?0:render.depthBias,projectedDepthBias?0:render.slopeBias,projectedDepthBias?0:render.biasClamp);
                nativeState.setStencilRefs(render.frontStencil,render.backStencil);
                nativeState.setBlendColors(render.blend);
                const auto dirty=nativeState.dirty;
                if(!continuing||(dirty&0x10))[encoder setDepthStencilState:nativeState.depthStencil];
                if(nativeFamily10Features(queue_.device)&&
                    !applyNativeDepthBounds(encoder,depthBounds&&!invertedDepthBounds,
                        render.minimumDepth,render.maximumDepth)){
                    return {SubmissionStatus::MetalFailure,0};
                }
                if(!continuing||(dirty&0x2000))[encoder setTriangleFillMode:nativeState.fill];
                if(!continuing||(dirty&0x400))[encoder setCullMode:nativeState.cull];
                if(!continuing||(dirty&0x1000))[encoder setFrontFacingWinding:nativeState.winding];
                if(!continuing||(dirty&0x800))[encoder setDepthClipMode:nativeState.depthClip];
                if(!continuing||(dirty&0x200))[encoder setDepthBias:nativeState.depthBias slopeScale:nativeState.slopeScale clamp:nativeState.biasClamp];
                if(!continuing||(dirty&0x80)){
                    if(nativeState.frontStencil==nativeState.backStencil)[encoder setStencilReferenceValue:nativeState.frontStencil];
                    else [encoder setStencilFrontReferenceValue:nativeState.frontStencil backReferenceValue:nativeState.backStencil];
                }
                if(!continuing||(dirty&0x40))[encoder setBlendColorRed:nativeState.blend[0] green:nativeState.blend[1]
                    blue:nativeState.blend[2] alpha:nativeState.blend[3]];
                nativeState.dirty=0;
                const bool sameClassicBindings=continuing&&!meshWork&&directRender.mode==GraphicsMode::Vertex;
                directRender.mode=mode;
                if(!directRender.rasterValid||directRender.viewportMode!=viewportMode||directRender.raster.viewportCount!=rasterProjection.viewportCount||
                    directRender.raster.scissorCount!=rasterProjection.scissorCount||
                    std::memcmp(directRender.raster.viewports,rasterProjection.viewports,sizeof(rasterProjection.viewports))||
                    std::memcmp(directRender.raster.scissors,rasterProjection.scissors,sizeof(rasterProjection.scissors))){
                    replayRasterState(encoder,rasterProjection,
                        static_cast<std::uint32_t>(projection.width),
                        static_cast<std::uint32_t>(projection.height),viewportMode);
                    directRender.raster=rasterProjection;directRender.rasterValid=true;directRender.viewportMode=viewportMode;
                }
                if(modern){
                    for(const auto &entry:activeResources)modernResource(entry.native);
                    for(unsigned i=0;i<2;++i){
                        auto buffer=heaps[i]?heaps[i]->native:nil;
                        auto offset=heaps[i]?heaps[i]->baseOffset:0;
                        if(!continuing||directRender.heaps[i]!=buffer||directRender.heapOffsets[i]!=offset){
                            auto address=buffer?buffer.gpuAddress+offset:0;
                            [context.vertexTable setAddress:address atIndex:i];
                            [context.fragmentTable setAddress:address atIndex:i];
                            directRender.heaps[i]=buffer;directRender.heapOffsets[i]=offset;
                        }
                        modernResource(buffer);
                    }
                    const auto &samplerRoot=boundGraphicsValues==&drawRoot.values?drawRoot.signature:drawPipeline->root;
                    modernResource(samplerRoot->staticSamplers);
                    if(samplerRoot!=drawPipeline->root)lifetime->boundRoots.push_back(samplerRoot);
                    std::uint64_t address=0;
                    if(!continuing||directRender.rootValues!=*boundGraphicsValues){
                        if(!storeNativeArgument(boundGraphicsValues->data(),boundGraphicsValues->size(),address))
                            return {SubmissionStatus::MetalFailure,0};
                        [context.vertexTable setAddress:address atIndex:kIRArgumentBufferBindPoint];
                        [context.fragmentTable setAddress:address atIndex:kIRArgumentBufferBindPoint];
                        directRender.rootValues=*boundGraphicsValues;
                    }
                    if(!continuing||std::memcmp(directRender.vertexBuffers,vertexBuffers,sizeof(vertexBuffers))){
                        if(!storeNativeArgument(vertexBuffers,sizeof(vertexBuffers),address))return {SubmissionStatus::MetalFailure,0};
                        [context.vertexTable setAddress:address atIndex:kIRVertexBufferBindPoint];
                        std::memcpy(directRender.vertexBuffers,vertexBuffers,sizeof(vertexBuffers));
                    }
                    IRRuntimeDrawParams params{};
                    const std::uint16_t indexKind=indexed?static_cast<std::uint16_t>(indexType+1):kIRNonIndexedDraw;
                    if(indexed)params.drawIndexed={count,instances,static_cast<std::uint32_t>(indexOffset),
                        di.draw.BaseVertexLocation,di.draw.StartInstanceLocation};
                    else params.draw={count,instances,dn.draw.StartVertexLocation,dn.draw.StartInstanceLocation};
                    if(!storeNativeArgument(&params,sizeof(params),address))return {SubmissionStatus::MetalFailure,0};
                    [context.vertexTable setAddress:address atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                    if(!storeNativeArgument(&indexKind,sizeof(indexKind),address))return {SubmissionStatus::MetalFailure,0};
                    [context.vertexTable setAddress:address atIndex:kIRArgumentBufferUniformsBindPoint];
                    auto native=directRender.modernEncoder;
                    if(indexed)[native drawIndexedPrimitives:primitive indexCount:count indexType:indexType
                        indexBuffer:indexResource->native.gpuAddress+indexOffset indexBufferLength:modernIndexLength
                        instanceCount:instances baseVertex:di.draw.BaseVertexLocation baseInstance:di.draw.StartInstanceLocation];
                    else [native drawPrimitives:primitive vertexStart:dn.draw.StartVertexLocation vertexCount:count
                        instanceCount:instances baseInstance:dn.draw.StartInstanceLocation];
                    modernWork=true;priorGPU=true;waitNext=false;
                    break;
                }
                registerRenderAccesses(encoder,firstStages);
                if(queryShader)
                    [encoder useResource:statisticsScratch.buffer usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:stages];
                if(countedLogicalVisibility)
                    [encoder useResource:visibilityScratch.buffer usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:MTLRenderStageFragment];
                if(streamQueryShader)
                    [encoder useResource:streamQueryBuffer usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:firstStages];
                if(rasterizedCapture)
                    [encoder useResource:captureBuffer usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:MTLRenderStageMesh];
                if(paddedIndex.buffer)[encoder useResource:paddedIndex.buffer usage:MTLResourceUsageRead stages:firstStages];
                if(streamOutput){
                    [encoder useResource:streamState.sink usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:firstStages];
                    if(streamState.capture){
                        [encoder useResource:streamState.capture usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:firstStages|MTLRenderStageVertex];
                        [encoder useResource:streamState.captureCounter usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:firstStages];
                    }
                    if(sidecarRecords.buffer)[encoder useResource:sidecarRecords.buffer usage:MTLResourceUsageRead|MTLResourceUsageWrite
                        stages:firstStages|MTLRenderStageVertex|MTLRenderStageFragment];
                    [encoder setMeshBuffer:streamState.nativeArguments offset:0 atIndex:8];
                    [encoder setObjectBuffer:streamState.nativeArguments offset:0 atIndex:8];
                    if(scatterOutput&&!streamState.scratchResources.empty())
                        [encoder useResources:streamState.scratchResources.data() count:streamState.scratchResources.size()
                            usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:firstStages];
                    [encoder setMeshBuffer:scatterOutput?streamState.nativeSnapshot:streamState.snapshot offset:0 atIndex:9];
                }
                if(mode==GraphicsMode::Tessellation){
                    if(!drawPipeline->tessellatorTables)return {SubmissionStatus::MetalFailure,0};
                    [encoder setObjectBuffer:drawPipeline->tessellatorTables offset:0 atIndex:kIRRuntimeTessellatorTablesBindPoint];
                    [encoder setMeshBuffer:drawPipeline->tessellatorTables offset:0 atIndex:kIRRuntimeTessellatorTablesBindPoint];
                }
                for (unsigned i = 0; i < 2; ++i) {
                    const auto buffer=heaps[i]?heaps[i]->native:nil;
                    const auto offset=heaps[i]?heaps[i]->baseOffset:0;
                    if((heaps[i]||continuing)&&(!sameClassicBindings||directRender.heaps[i]!=buffer||directRender.heapOffsets[i]!=offset)){
                        if (meshWork) {
                            [encoder setObjectBuffer:buffer offset:offset atIndex:i];
                            [encoder setMeshBuffer:buffer offset:offset atIndex:i];
                        } else [encoder setVertexBuffer:buffer offset:offset atIndex:i];
                        [encoder setFragmentBuffer:buffer offset:offset atIndex:i];
                    }
                    directRender.heaps[i]=buffer;directRender.heapOffsets[i]=offset;
                }
                const auto &samplerRoot=boundGraphicsValues==&drawRoot.values?drawRoot.signature:drawPipeline->root;
                if (samplerRoot->staticSamplers){
                    [encoder useResource:samplerRoot->staticSamplers usage:MTLResourceUsageRead stages:stages];
                    if(samplerRoot!=drawPipeline->root)lifetime->boundRoots.push_back(samplerRoot);
                }
                if (!useIndirect||nativeIndexed) {
                    if (meshWork) {
                        [encoder setObjectBytes:boundGraphicsValues->data() length:boundGraphicsValues->size() atIndex:kIRArgumentBufferBindPoint];
                        [encoder setMeshBytes:boundGraphicsValues->data() length:boundGraphicsValues->size() atIndex:kIRArgumentBufferBindPoint];
                        if (mode==GraphicsMode::Tessellation) {
                            [encoder setObjectBytes:boundGraphicsValues->data() length:boundGraphicsValues->size() atIndex:kIRArgumentBufferHullDomainBindPoint];
                            [encoder setMeshBytes:boundGraphicsValues->data() length:boundGraphicsValues->size() atIndex:kIRArgumentBufferHullDomainBindPoint];
                        }
                        if (emulatedMesh) [encoder setObjectBytes:&vertexBuffers length:sizeof(vertexBuffers) atIndex:kIRVertexBufferBindPoint];
                    } else {
                        if(!sameClassicBindings||directRender.rootValues!=*boundGraphicsValues)
                            [encoder setVertexBytes:boundGraphicsValues->data() length:boundGraphicsValues->size() atIndex:kIRArgumentBufferBindPoint];
                        if(!sameClassicBindings||std::memcmp(directRender.vertexBuffers,vertexBuffers,sizeof(vertexBuffers))){
                            [encoder setVertexBytes:&vertexBuffers length:sizeof(vertexBuffers) atIndex:kIRVertexBufferBindPoint];
                            std::memcpy(directRender.vertexBuffers,vertexBuffers,sizeof(vertexBuffers));
                        }
                    }
                    if(!sameClassicBindings||directRender.rootValues!=*boundGraphicsValues){
                        [encoder setFragmentBytes:boundGraphicsValues->data() length:boundGraphicsValues->size() atIndex:kIRArgumentBufferBindPoint];
                        directRender.rootValues=*boundGraphicsValues;
                    }
                }
                if (meshCommand) {
                    if (useIndirect) {
                        const auto first=indirectMeshStatistics?streamDraw:0u;
                        const auto end=indirectMeshStatistics?streamDraw+1:execute.maxCount;
                        for (std::uint32_t i=first;i<end;++i) {
                            const auto offset=prepared.stride*i;
                            [encoder setObjectBuffer:prepared.buffer offset:offset+prepared.rootOffset atIndex:kIRArgumentBufferBindPoint];
                            [encoder setMeshBuffer:prepared.buffer offset:offset+prepared.rootOffset atIndex:kIRArgumentBufferBindPoint];
                            [encoder setFragmentBuffer:prepared.buffer offset:offset+prepared.rootOffset atIndex:kIRArgumentBufferBindPoint];
                            [encoder drawMeshThreadgroupsWithIndirectBuffer:prepared.buffer indirectBufferOffset:offset
                                threadsPerObjectThreadgroup:drawPipeline->objectThreads
                                threadsPerMeshThreadgroup:drawPipeline->meshThreads];
                        }
                        if(indirectCommand&&!indirectMeshStatistics&&!resetIndirectBindings(arguments,graphicsRoot,render))
                            return {SubmissionStatus::InvalidRecording,0};
                    } else {
                        [encoder drawMeshThreadgroups:MTLSizeMake(dispatch.first,dispatch.second,dispatch.third)
                            threadsPerObjectThreadgroup:drawPipeline->objectThreads
                            threadsPerMeshThreadgroup:drawPipeline->meshThreads];
                    }
                } else if (assemblePrimitives) {
                    [encoder useResource:drawAssembly.indices usage:MTLResourceUsageRead stages:firstStages];
                    [encoder useResource:drawAssembly.arguments usage:MTLResourceUsageRead stages:firstStages];
                    if(indirectAssembly){
                        const auto rootOffset=argumentOffset+prepared.rootOffset;
                        if(emulatedMesh){
                            [encoder setObjectBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                            [encoder setMeshBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                            [encoder setObjectBuffer:prepared.buffer offset:argumentOffset+prepared.vertexOffset atIndex:kIRVertexBufferBindPoint];
                        }else{
                            [encoder setVertexBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                            [encoder setVertexBuffer:prepared.buffer offset:argumentOffset+prepared.vertexOffset atIndex:kIRVertexBufferBindPoint];
                        }
                        [encoder setFragmentBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                    }
                    if(emulatedMesh){
                        [encoder setObjectBytes:&assembledUniforms length:sizeof(assembledUniforms) atIndex:kIRArgumentBufferUniformsBindPoint];
                        [encoder setMeshBytes:&assembledUniforms length:sizeof(assembledUniforms) atIndex:kIRArgumentBufferUniformsBindPoint];
                        [encoder setObjectBuffer:drawAssembly.arguments offset:drawAssembly.argumentOffset atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                        [encoder setMeshBuffer:drawAssembly.arguments offset:drawAssembly.argumentOffset atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                        [encoder drawMeshThreadgroupsWithIndirectBuffer:drawAssembly.arguments
                            indirectBufferOffset:drawAssembly.argumentOffset+PreparedPrimitiveAssembly::meshOffset
                            threadsPerObjectThreadgroup:assembledObject threadsPerMeshThreadgroup:assembledMesh];
                    }else if(!indexed){
                        IRRuntimeDrawParams params{};params.draw={count,instances,dn.draw.StartVertexLocation,dn.draw.StartInstanceLocation};
                        if(indirectAssembly)[encoder setVertexBuffer:prepared.buffer offset:argumentOffset atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                        else [encoder setVertexBytes:&params length:sizeof(params) atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                        [encoder setVertexBytes:&kIRNonIndexedDraw length:sizeof(std::uint16_t) atIndex:kIRArgumentBufferUniformsBindPoint];
                        [encoder drawIndexedPrimitives:primitive indexType:MTLIndexTypeUInt32 indexBuffer:drawAssembly.indices
                            indexBufferOffset:drawAssembly.indexOffset indirectBuffer:drawAssembly.arguments indirectBufferOffset:drawAssembly.argumentOffset];
                    }else IRRuntimeDrawIndexedPrimitives(encoder,primitive,MTLIndexTypeUInt32,
                        drawAssembly.indices,drawAssembly.indexOffset,drawAssembly.arguments,drawAssembly.argumentOffset);
                } else if (emulatedMesh) {
                    if(indirectStrip){
                        const auto rootOffset=argumentOffset+prepared.rootOffset;
                        [encoder setObjectBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                        [encoder setMeshBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                        [encoder setFragmentBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                        [encoder setObjectBuffer:prepared.buffer offset:argumentOffset+prepared.vertexOffset atIndex:kIRVertexBufferBindPoint];
                        [encoder setObjectBuffer:prepared.buffer offset:argumentOffset atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                        [encoder setMeshBuffer:prepared.buffer offset:argumentOffset atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                        [encoder setObjectBytes:&stripUniform length:sizeof(stripUniform) atIndex:kIRArgumentBufferUniformsBindPoint];
                        [encoder setMeshBytes:&stripUniform length:sizeof(stripUniform) atIndex:kIRArgumentBufferUniformsBindPoint];
                        [encoder drawMeshThreadgroups:MTLSizeMake(1,stripParams.draw.instanceCount,1)
                            threadsPerObjectThreadgroup:stripObjectThreads threadsPerMeshThreadgroup:stripMeshThreads];
                    }else if (useIndirect) {
                        const auto first=streamOutput?streamDraw:0u;
                        const auto end=streamOutput?streamDraw+1:execute.maxCount;
                        for (std::uint32_t i=first;i<end;++i) {
                            const auto offset=prepared.stride*i;
                            const auto meshOffset=std::uint64_t(i)*PreparedIndirect::meshRecordBytes;
                            const auto rootOffset=offset+prepared.rootOffset;
                            [encoder setObjectBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                            [encoder setMeshBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                            [encoder setFragmentBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferBindPoint];
                            if(mode==GraphicsMode::Tessellation){
                                [encoder setObjectBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferHullDomainBindPoint];
                                [encoder setMeshBuffer:prepared.buffer offset:rootOffset atIndex:kIRArgumentBufferHullDomainBindPoint];
                            }
                            [encoder setObjectBuffer:prepared.buffer offset:offset+prepared.vertexOffset atIndex:kIRVertexBufferBindPoint];
                            [encoder setObjectBuffer:prepared.buffer offset:offset atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                            [encoder setMeshBuffer:prepared.buffer offset:offset atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                            [encoder setObjectBuffer:prepared.meshArguments offset:meshOffset+16 atIndex:kIRArgumentBufferUniformsBindPoint];
                            [encoder setMeshBuffer:prepared.meshArguments offset:meshOffset+16 atIndex:kIRArgumentBufferUniformsBindPoint];
                            [encoder drawMeshThreadgroupsWithIndirectBuffer:prepared.meshArguments indirectBufferOffset:meshOffset
                                threadsPerObjectThreadgroup:prepared.objectThreads threadsPerMeshThreadgroup:prepared.meshThreads];
                        }
                        if(indirectCommand&&streamDraw+1==streamDrawCount&&!resetIndirectBindings(arguments,graphicsRoot,render))
                            return {SubmissionStatus::InvalidRecording,0};
                    } else {
                        const auto topology=static_cast<IRRuntimePrimitiveType>(primitive);

                        if(mode==GraphicsMode::Geometry){
                            IRRuntimeDrawInfo info{};MTLSize objectThreads{},meshThreads{};
                            std::uint32_t minimumVertices=0,overlap=0;
                            if(!geometryConfiguration(*drawPipeline,primitive,indexType,indexed,info,
                                objectThreads,meshThreads,minimumVertices,overlap)){
                                return {SubmissionStatus::UnsupportedCommand,0};
                            }
                            IRRuntimeDrawParams drawParams{};
                            if(indexed){
                                info.indexBuffer=indexResource->native.gpuAddress+indexOffset;
                                drawParams.drawIndexed={count,instances,0,di.draw.BaseVertexLocation,di.draw.StartInstanceLocation};
                            }else drawParams.draw={count,instances,dn.draw.StartVertexLocation,dn.draw.StartInstanceLocation};
                            [encoder setObjectBytes:&info length:sizeof(info) atIndex:kIRArgumentBufferUniformsBindPoint];
                            [encoder setMeshBytes:&info length:sizeof(info) atIndex:kIRArgumentBufferUniformsBindPoint];
                            [encoder setObjectBytes:&drawParams length:sizeof(drawParams) atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                            [encoder setMeshBytes:&drawParams length:sizeof(drawParams) atIndex:kIRArgumentBufferDrawArgumentsBindPoint];
                            if(count>=minimumVertices){
                                const auto groups=(std::uint64_t(count)-overlap+info.objectThreadgroupVertexStride-1)/info.objectThreadgroupVertexStride;
                                [encoder drawMeshThreadgroups:MTLSizeMake(groups,instances,1)
                                    threadsPerObjectThreadgroup:objectThreads threadsPerMeshThreadgroup:meshThreads];
                            }
                        } else {
                            if (indexed)
                                IRRuntimeDrawIndexedPatchesTessellationEmulation(encoder,topology,indexType,indexResource->native,
                                    tessellation,compacted?1u:instances,count,di.draw.StartInstanceLocation+(compacted?streamDraw:0u),
                                    di.draw.BaseVertexLocation,static_cast<std::uint32_t>(indexOffset/(indexType==MTLIndexTypeUInt32 ? 4 : 2)));
                            else
                                IRRuntimeDrawPatchesTessellationEmulation(encoder,topology,tessellation,
                                    compacted?1u:instances,count,dn.draw.StartInstanceLocation+(compacted?streamDraw:0u),dn.draw.StartVertexLocation);
                        }
                    }
                } else if (dynamicIndex) {
                    [encoder useResource:prepared.buffer usage:MTLResourceUsageRead stages:stages];
                    [encoder useResource:prepared.commands usage:MTLResourceUsageRead stages:stages];
                    [encoder executeCommandsInBuffer:prepared.commands withRange:indirectStatistics?NSMakeRange(streamDraw,1):NSMakeRange(0,execute.maxCount)];
                    if(indirectCommand&&!indirectStatistics&&!resetIndirectBindings(arguments,graphicsRoot,render))
                        return {SubmissionStatus::InvalidRecording,0};
                } else if (nativeIndexed) {
                    IRRuntimeDrawIndexedPrimitives(encoder,primitive,indexType,indexResource->native,indexOffset,
                        indirectBuffer->native,indirectBuffer->baseOffset+execute.argumentOffset);
                } else if (useIndirect) {
                    const auto first=(indirectStatistics||indirectStrip)?streamDraw:0u;
                    const auto end=(indirectStatistics||indirectStrip)?streamDraw+1:execute.maxCount;
                    for (std::uint32_t i=first;i<end;++i) {
                        const auto offset=prepared.stride*i;
                        [encoder setVertexBuffer:prepared.buffer offset:offset+prepared.rootOffset atIndex:kIRArgumentBufferBindPoint];
                        [encoder setFragmentBuffer:prepared.buffer offset:offset+prepared.rootOffset atIndex:kIRArgumentBufferBindPoint];
                        [encoder setVertexBuffer:prepared.buffer offset:offset+prepared.vertexOffset atIndex:kIRVertexBufferBindPoint];
                        if (indexed)
                            IRRuntimeDrawIndexedPrimitives(encoder, primitive, indexType, indexResource->native,
                                indexOffset, prepared.buffer, offset);
                        else
                            IRRuntimeDrawPrimitives(encoder, primitive, prepared.buffer, offset);
                    }
                    if(indirectCommand&&!indirectStatistics&&!indirectStrip&&!resetIndirectBindings(arguments,graphicsRoot,render))
                        return {SubmissionStatus::InvalidRecording,0};
                } else if (indexed)
                    IRRuntimeDrawIndexedPrimitives(encoder, primitive, count, indexType, indexResource->native,
                        indexOffset, instances, di.draw.BaseVertexLocation, di.draw.StartInstanceLocation);
                else
                    IRRuntimeDrawPrimitives(encoder, primitive, dn.draw.StartVertexLocation, count, instances, dn.draw.StartInstanceLocation);
                if(drawPipeline->description.pipelineFlags&NativeConservativeReplay){
                    const auto &replay=drawPipeline->conservativeReplay;
                    if(!replay||!streamState.capture||!internalCapture||!logicalStreamOutput.strides[0])
                        return {SubmissionStatus::UnsupportedCommand,0};
                    auto nativeReplay=replay->stateForPass(queue_.device,attachmentKey);
                    if(!nativeReplay)return {SubmissionStatus::MetalFailure,0};
                    id<MTLResource> captured[2]={streamState.capture,sidecarRecords.buffer};
                    [encoder memoryBarrierWithResources:captured count:sidecarRecords.buffer?2:1
                        afterStages:MTLRenderStageMesh beforeStages:MTLRenderStageVertex|MTLRenderStageFragment];
                    [encoder setRenderPipelineState:nativeReplay];
                    IRRuntimeVertexBuffer replayBuffers[VertexInputSlots]{};
                    replayBuffers[0]={streamState.capture.gpuAddress,static_cast<std::uint32_t>(streamState.capture.length),logicalStreamOutput.strides[0]};
                    [encoder setVertexBytes:&replayBuffers length:sizeof(replayBuffers) atIndex:kIRVertexBufferBindPoint];
                    [encoder setVertexBytes:boundGraphicsValues->data() length:boundGraphicsValues->size() atIndex:kIRArgumentBufferBindPoint];
                    const auto vertices=static_cast<std::uint32_t>(streamState.capture.length/logicalStreamOutput.strides[0]);
                    IRRuntimeDrawPrimitives(encoder,MTLPrimitiveTypeTriangle,0,vertices,1,0);
                }
                if(!coalesce)closeDirectRender();
                if(directCapture&&directRecords){
                    if(!context.streamOutputScan)context.streamOutputScan=newStreamOutputCompactionPipeline(queue_.device,false);
                    if(!context.streamOutputScatter)context.streamOutputScatter=newStreamOutputCompactionPipeline(queue_.device,true);
                    auto &resources=streamState.compactionResources;
                    resources.push_back(captureBuffer);
                    for(unsigned stream=0;stream<4;++stream){
                        StreamOutputCompaction plan{};
                        std::memcpy(plan.skippedWords,directLayout.skippedWords,sizeof(plan.skippedWords));
                        plan.destination=streamState.arguments;plan.boundMask=streamState.boundMask;
                        plan.rawPrimitives=directRecords;plan.primitiveVertices=streamPrimitiveVertices;plan.markerValue=stream+1;plan.directCapture=1;
                        plan.markerSlot=UINT32_MAX;
                        for(unsigned slot=0;slot<4;++slot)if(directLayout.slotStreams[slot]==stream){
                            plan.declaredMask|=1u<<slot;
                            if(plan.markerSlot==UINT32_MAX)plan.markerSlot=slot;
                            plan.source.buffers[slot]=captureBuffer.gpuAddress+QueryCaptureDataOffset;
                            plan.sourceStride[slot]=directLayout.stride;
                            plan.sourceOffsets[slot]=directLayout.payloadOffsets[slot];
                            plan.payloadBytes[slot]=directLayout.payloadBytes[slot];
                            plan.destinationStride[slot]=logicalStreamOutput.strides[slot];
                        }
                        if(plan.markerSlot!=UINT32_MAX&&!compactStreamOutput(submission,context.streamOutputScan,
                            context.streamOutputScatter,plan,streamState.snapshot,resources,lifetime->orderingFence))
                            return {SubmissionStatus::MetalFailure,0};
                    }
                }
                if(scatterOutput){
                    if(!context.streamOutputScan)context.streamOutputScan=newStreamOutputCompactionPipeline(queue_.device,false);
                    if(!context.streamOutputScatter)context.streamOutputScatter=newStreamOutputCompactionPipeline(queue_.device,true);
                    if(!compactStreamOutput(submission,context.streamOutputScan,context.streamOutputScatter,streamState.compaction,
                        streamState.snapshot,streamState.compactionResources,lifetime->orderingFence))
                        return {SubmissionStatus::MetalFailure,0};
                }
                if(splitVisibility||logicalVisibilityQuery){
                    // Native Metal produces a single visibility result per
                    // pass; distribute the actual measured slice using
                    // the original GPU resolver, not duplicate draws.
                    for(const auto &active:visibility)
                        if(!accumulateVisibility(submission,*active.heap,active.index,visibilityScratch.buffer,
                            lifetime->orderingFence,true,visibilityWeight))return {SubmissionStatus::MetalFailure,0};
                }
                if(!statistics.empty()){
                    if((meshRasterStatistics||rasterGeometryStatistics)&&!clipMeshStatistics(submission,*statistics.front().heap,statisticsScratch.buffer,
                        meshStatisticsDraw,lifetime->orderingFence,true))return {SubmissionStatus::MetalFailure,0};
                    if(!meshGroupStatistics&&!noClipStatistics&&!geometryStatistics&&!rasterGeometryStatistics&&!(drawPipeline->description.pipelineFlags&NativeConservativeNoRaster)&&
                        !clipGraphicsStatistics(submission,*statistics.front().heap,statisticsScratch.buffer,
                        statisticsDraw,lifetime->orderingFence,true))return {SubmissionStatus::MetalFailure,0};
                    const auto geometryMode=(logicalStatistics.pipelineFlags&NativeCullDistanceGeometry)?GeometryStatisticsMode::CullDistance:
                        syntheticTessellationStatistics||domainCapture||(logicalStatistics.pipelineFlags&NativeTessellationPointOutput)||(directCapture&&projectedStreamOutput)?GeometryStatisticsMode::Synthetic:
                        geometryStatistics||rasterGeometryStatistics?GeometryStatisticsMode::Emissions:GeometryStatisticsMode::None;
                    for(const auto &active:statistics)
                        if(!accumulateStatistics(submission,*active.heap,active.index,statisticsScratch.buffer,
                            lifetime->orderingFence,true,geometryMode))return {SubmissionStatus::MetalFailure,0};
                }
                if(streamQueryDraw){
                    const auto &declaration=logicalStreamOutput;
                    const auto primitiveVertices=streamPrimitiveVertices;
                    if(!primitiveVertices||primitiveVertices>32)return {SubmissionStatus::InvalidRecording,0};
                    for(const auto &active:streamQueries){
                        StreamOutputAccounting accounting{};
                        accounting.stream=active.type-4;
                        accounting.primitiveCopies=(drawPipeline->description.pipelineFlags&NativeConservativeStreamOutput)&&
                            (drawPipeline->description.pipelineFlags&NativeRasterSampleFrequency)?
                            projectedRasterSamples/projectedNativeSampleGroup:1u;
                        accounting.boundMask=streamState.boundMask;
                        for(unsigned i=0;i<4;++i)accounting.counterAddresses[i]=streamState.arguments.counters[i];
                        for(unsigned n=0;n<declaration.count;++n){
                            const auto entry=declaration.entry(n);
                            if(entry.stream!=accounting.stream)continue;
                            if(entry.slot>=4||entry.slot>=declaration.strideCount||
                                declaration.strides[entry.slot]>UINT32_MAX/primitiveVertices)
                                return {SubmissionStatus::InvalidRecording,0};
                            accounting.declarationMask|=1u<<entry.slot;
                            accounting.bytesPerPrimitive[entry.slot]=declaration.strides[entry.slot]*primitiveVertices;
                        }
                        if(!accumulateStreamOutput(submission,*active.heap,active.index,streamQueryBuffer,
                            streamState.snapshot,accounting,streamState.counterResources,lifetime->orderingFence,true))
                            return {SubmissionStatus::MetalFailure,0};
                    }
                }
                priorGPU = true; waitNext = splitVisibility||!statistics.empty()||streamQueryDraw||directCapture;
                if(work.boundedStatistics&&!statistics.empty())++statisticsPhaseDraws;
                }
                if((indirectAssembly||((indirectStatistics||indirectStrip)&&indirectCommand))&&!resetIndirectBindings(arguments,graphicsRoot,render))
                    return {SubmissionStatus::InvalidRecording,0};
                if(!flushViewBackings())return {SubmissionStatus::MetalFailure,0};
                break;
            }
            default:
                return {SubmissionStatus::UnsupportedCommand, 0};
            }
            if(viewGroup){
                graphicsPipeline=viewGroup;
                activeViewIndex=nextView(std::min(activeViewIndex+1,viewGroup->viewInstancing.count));
                if(activeViewIndex<viewGroup->viewInstancing.count){graphicsRoot=viewRoot;render=viewRender;continue;}
                viewGroup.reset();
            }
            cursor += extent;
            remaining -= extent;
        }
    }
    utilityBatch.finish();
    closeModernBlit();closeDirectCompute();
    closeDirectRender();
    directBlit.finish();
    if (!visibility.empty()||!statistics.empty()||!streamQueries.empty()) return {SubmissionStatus::InvalidRecording, 0};
    // The Windows CPU map becomes coherent before the real queue-completion
    // event. Only mapped textures which the actual GPU work could have
    // written need a native-to-CPU transfer; read-only resources stay clean.
    if(modern)finishModernRecording(!segmented&&!work.serialPreparation&&!nativeVideo&&dirtyMapped.empty()&&
        nativeTimestamps&&nativeTimestamps->operations.empty());
    for(const auto id:dirtyMapped)
        if(!encodeMappedTexture(submission,*mappedTextures.at(id),false,lifetime->orderingFence,true))
            return {SubmissionStatus::MetalFailure,0};
    work.buffer=[submission retain];
    work.lifetime=std::move(lifetime);work.timestamps=std::move(nativeTimestamps);
    work.video=std::move(nativeVideo);
    return {SubmissionStatus::Submitted,work.serial};
}

} // namespace asb
