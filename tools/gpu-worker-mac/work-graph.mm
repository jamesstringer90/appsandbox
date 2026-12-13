#include "work-graph.h"
#define BOOL ASBWindowsBOOL
#include "../transport/command-stream.h"
#undef BOOL
#import <objc/message.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <set>

namespace asb {

struct NativeWorkGraphQueueLayout {
    struct ScheduledNode {std::uint32_t shader,depth,next=UINT32_MAX;};
    struct Output {std::uint32_t nodeIndex,maxRecords;};
    struct QueueStorage {std::uint64_t minimum,preferred;};
    std::vector<ScheduledNode> scheduled;
    std::vector<std::uint32_t> sharedQueueSource;
    std::vector<std::vector<Output>> shaderOutputs,reservations;
    std::vector<QueueStorage> storage;
};

namespace {

struct SchedulerArguments {
    std::uint64_t flattenedNodes;
    std::uint32_t maxParallelism,padding;
    std::uint64_t dispatchIDs,broadcastBases,icb,nodes,entryStates,localAddress,localStride,populatePipeline,dynamicNodes;
    std::uint32_t dynamicCount,nodeCount,entryCount,remaining;
};
struct Queue {
    std::uint64_t records;
    std::uint32_t size,readIndex,readReservation,writeReservations,capacity,padding;
};
struct BroadcastState {
    std::uint32_t grid[3],threadgroup[3],numGridElements,gridSizeFieldOffset,gridElementSize,currentThreadgroup;
};
struct CoalescingState {
    std::uint32_t threadgroup[3],maxRecords;
};
struct NodeState {
    Queue queue;
    std::uint64_t pipeline,outputs,nodeArrayIndices;
    BroadcastState broadcast;
    CoalescingState coalescing;
    std::uint32_t numOutputs;
    std::int32_t remainingRecursion,nextRecursionNode;
    std::uint32_t numArrayIndices,inputRecordBytes;
    std::uint8_t launch,padding[3];
};
struct EntryState {
    std::uint32_t stride,recordBytes,readIndex,readReservation,recordCount,padding;
    std::uint64_t records,queue;
};
using NodeOutput=NativeWorkGraphQueueLayout::Output;
struct SchedulerOutputRoutes {std::uint64_t outputs;std::uint32_t count,padding;};
static_assert(sizeof(SchedulerOutputRoutes)==16);
struct IndirectRange { std::uint64_t commands;std::uint32_t location,length; };
struct BroadcastBase { std::uint32_t start,width,height,depth; };
struct InputParserArguments { std::uint64_t scheduler,input,entryToNode; };
struct MultiInputControl {
    std::uint64_t scheduler,input,entryToNode;
    std::uint32_t capacity,entryCount,cursor,condition;
};
static_assert(sizeof(MultiInputControl)==40&&offsetof(MultiInputControl,condition)==36);
struct SharedInputGroup {std::uint32_t source,firstTap,tapCount,ready;};
struct SharedInputProducer {std::uint32_t first,count;};
struct SharedInputControl {
    std::uint64_t scheduler,flattened,dynamic,filteredFlattened,filteredDynamic,groups,taps,groupForNode,
        producers,producerGroups,savedEntries;
    std::uint32_t groupCount,flattenedCount,dynamicCount,entryCapacity;
};
static_assert(sizeof(SharedInputGroup)==16&&sizeof(SharedInputProducer)==8&&sizeof(SharedInputControl)==104);
struct TrackedInputRecord {std::uint32_t node,counterOffset,indexOffset,originalSize,priorSize,padding;};
struct TrackedInputControl {std::uint64_t scheduler,records,backing;std::uint32_t count,padding;};
static_assert(sizeof(TrackedInputRecord)==24&&sizeof(TrackedInputControl)==32);
constexpr const char *multiInputSource=R"METAL(
#include <metal_stdlib>
using namespace metal;
struct SchedulerArguments {
    ulong flattenedNodes;
    uint maxParallelism,padding;
    ulong dispatchIDs,broadcastBases,icb,nodes,entryStates,localAddress,localStride,populatePipeline,dynamicNodes;
    uint dynamicCount,nodeCount,entryCount,remaining;
};
struct EntryState {
    uint stride,recordBytes,readIndex,readReservation,recordCount,padding;
    ulong records,queue;
};
struct MultiInputControl {
    ulong scheduler,input,entryToNode;
    uint capacity,entryCount,cursor,condition;
};
struct MultiNodeGPUInput {
    uint count,padding;
    ulong entries,stride;
};
struct NodeGPUInput {
    uint index,count;
    ulong records,stride;
};
kernel void WorkGraphPrepareMultiInput(device MultiInputControl &control [[buffer(12)]])
{
    device SchedulerArguments &args=*reinterpret_cast<device SchedulerArguments *>(control.scheduler);
    if(args.remaining)return;
    device const MultiNodeGPUInput &input=*reinterpret_cast<device const MultiNodeGPUInput *>(control.input);
    const uint count=min(control.capacity,input.count-control.cursor);
    device EntryState *entries=reinterpret_cast<device EntryState *>(args.entryStates);
    device const uint *lookup=reinterpret_cast<device const uint *>(control.entryToNode);
    uint used=0;
    for(uint i=0;i<count;++i){
        const ulong address=input.entries+ulong(control.cursor+i)*input.stride;
        device const NodeGPUInput &record=*reinterpret_cast<device const NodeGPUInput *>(address);
        if(record.index>=control.entryCount)continue;
        const uint node=lookup[record.index];
        if(node>=args.nodeCount)continue;
        const ulong state=args.nodes+ulong(node)*136;
        const uint recordBytes=*reinterpret_cast<device const uint *>(state+128);
        entries[used++]={uint(record.stride),recordBytes,0,0,record.count,0,record.records,state};
    }
    args.entryCount=used;
    control.cursor+=count;
}
kernel void WorkGraphContinueMultiInput(device MultiInputControl &control [[buffer(12)]])
{
    device const SchedulerArguments &args=*reinterpret_cast<device const SchedulerArguments *>(control.scheduler);
    device const MultiNodeGPUInput &input=*reinterpret_cast<device const MultiNodeGPUInput *>(control.input);
    control.condition=(args.remaining!=0||control.cursor<input.count);
}
struct QueueState {
    ulong records;
    uint size,readIndex,readReservation,writeReservations,capacity,padding;
};
struct SharedInputGroup {uint source,firstTap,tapCount,ready;};
struct SharedInputProducer {uint first,count;};
struct SharedInputControl {
    ulong scheduler,flattened,dynamic,filteredFlattened,filteredDynamic,groups,taps,groupForNode,
        producers,producerGroups,savedEntries;
    uint groupCount,flattenedCount,dynamicCount,entryCapacity;
};
static device QueueState &SharedQueue(device SchedulerArguments &args,uint node)
{
    return *reinterpret_cast<device QueueState *>(args.nodes+ulong(node)*136);
}
static bool SharedProducerReady(uint node,device const SharedInputProducer *producers,
    device const uint *producerGroups,device const SharedInputGroup *groups)
{
    const SharedInputProducer producer=producers[node];
    for(uint i=0;i<producer.count;++i)
        if(!groups[producerGroups[producer.first+i]].ready)return false;
    return true;
}
kernel void WorkGraphPrepareSharedInput(device SharedInputControl &control [[buffer(12)]])
{
    device SchedulerArguments &args=*reinterpret_cast<device SchedulerArguments *>(control.scheduler);
    device SharedInputGroup *groups=reinterpret_cast<device SharedInputGroup *>(control.groups);
    device const uint *taps=reinterpret_cast<device const uint *>(control.taps);
    device const SharedInputProducer *producers=reinterpret_cast<device const SharedInputProducer *>(control.producers);
    device const uint *producerGroups=reinterpret_cast<device const uint *>(control.producerGroups);
    for(uint g=0;g<control.groupCount;++g){
        device SharedInputGroup &group=groups[g];
        device const QueueState &source=SharedQueue(args,group.source);
        bool ready=source.size==source.readReservation;
        for(uint t=0;t<group.tapCount;++t){
            device const QueueState &tap=SharedQueue(args,taps[group.firstTap+t]);
            ready=ready&&(tap.size==tap.readReservation);
        }
        group.ready=ready;
    }
    device const uint *flattened=reinterpret_cast<device const uint *>(control.flattened);
    device uint *filtered=reinterpret_cast<device uint *>(control.filteredFlattened);
    uint read=0,write=0,maximum=0;
    while(read<control.flattenedCount){
        const uint count=flattened[read++];
        if(!count)break;
        const uint start=write++;
        uint used=0;
        for(uint i=0;i<count;++i){
            const uint node=flattened[read++];
            if(SharedProducerReady(node,producers,producerGroups,groups)){
                filtered[write++]=node;
                ++used;
            }
        }
        if(used){filtered[start]=used;maximum=max(maximum,used);}
        else write=start;
    }
    filtered[write]=0;
    args.flattenedNodes=control.filteredFlattened;args.maxParallelism=maximum;
    device const uint *dynamic=reinterpret_cast<device const uint *>(control.dynamic);
    device uint *filteredDynamic=reinterpret_cast<device uint *>(control.filteredDynamic);
    uint dynamicCount=0;
    for(uint i=0;i<control.dynamicCount;++i){
        const uint node=dynamic[i];
        if(SharedProducerReady(node,producers,producerGroups,groups))filteredDynamic[dynamicCount++]=node;
    }
    args.dynamicNodes=control.filteredDynamic;args.dynamicCount=dynamicCount;
    device EntryState *entries=reinterpret_cast<device EntryState *>(args.entryStates);
    device const uint *groupForNode=reinterpret_cast<device const uint *>(control.groupForNode);
    device uint *saved=reinterpret_cast<device uint *>(control.savedEntries);
    for(uint i=0;i<min(args.entryCount,control.entryCapacity);++i){
        device EntryState &entry=entries[i];
        saved[i]=0;
        const ulong ordinal=(entry.queue-args.nodes)/136;
        if(ordinal>=args.nodeCount)continue;
        const uint group=groupForNode[ordinal];
        if(group!=0xffffffffu&&!groups[group].ready){
            saved[i]=entry.recordCount-entry.readReservation;
            entry.recordCount=entry.readReservation;
        }
    }
}
kernel void WorkGraphFinishSharedInput(device SharedInputControl &control [[buffer(12)]])
{
    device SchedulerArguments &args=*reinterpret_cast<device SchedulerArguments *>(control.scheduler);
    device const SharedInputGroup *groups=reinterpret_cast<device const SharedInputGroup *>(control.groups);
    device const uint *taps=reinterpret_cast<device const uint *>(control.taps);
    bool progressed=false;
    for(uint g=0;g<control.groupCount;++g){
        device const SharedInputGroup &group=groups[g];
        device const QueueState &source=SharedQueue(args,group.source);
        progressed=progressed||(source.readReservation!=0)||(group.ready&&source.size!=0);
        for(uint t=0;t<group.tapCount;++t){
            device QueueState &tap=SharedQueue(args,taps[group.firstTap+t]);
            if(group.ready)tap.size=source.size;
            progressed=progressed||(tap.readReservation!=0);
        }
    }
    device EntryState *entries=reinterpret_cast<device EntryState *>(args.entryStates);
    device const uint *saved=reinterpret_cast<device const uint *>(control.savedEntries);
    for(uint i=0;i<min(args.entryCount,control.entryCapacity);++i)entries[i].recordCount+=saved[i];
    if(progressed)args.remaining|=1;
}
struct TrackedInputRecord {uint node,counterOffset,indexOffset,originalSize,priorSize,padding;};
struct TrackedInputControl {ulong scheduler,records,backing;uint count,padding;};
kernel void WorkGraphSnapshotTrackedInput(device TrackedInputControl &control [[buffer(12)]],
    uint3 groupPosition [[threadgroup_position_in_grid]],uint tid [[thread_index_in_threadgroup]],
    uint3 threads [[threads_per_threadgroup]])
{
    const uint group=groupPosition.x;
    if(group>=control.count)return;
    device SchedulerArguments &args=*reinterpret_cast<device SchedulerArguments *>(control.scheduler);
    device TrackedInputRecord *records=reinterpret_cast<device TrackedInputRecord *>(control.records);
    device TrackedInputRecord &record=records[group];
    device const QueueState &queue=SharedQueue(args,record.node);
    const ulong node=args.nodes+ulong(record.node)*136;
    if(tid==0){
        record.priorSize=queue.size;
        device EntryState *entries=reinterpret_cast<device EntryState *>(args.entryStates);
        for(uint i=0;i<args.entryCount;++i)
            if(entries[i].queue==node)entries[i].padding=record.originalSize;
    }
    if(!queue.capacity||queue.size>queue.capacity)return;
    const uint stride=*reinterpret_cast<device const uint *>(node+128);
    const uint count=min(queue.writeReservations,queue.capacity-queue.size);
    for(ulong index=tid;index<count;index+=threads.x){
        const ulong slot=(ulong(queue.readIndex)+queue.size+index)%queue.capacity;
        const ulong address=queue.records+slot*stride;
        *reinterpret_cast<device uint *>(address+record.indexOffset)=uint((address-control.backing)/4);
    }
}
kernel void WorkGraphInitializeTrackedInput(device TrackedInputControl &control [[buffer(12)]],
    uint3 groupPosition [[threadgroup_position_in_grid]],uint tid [[thread_index_in_threadgroup]],
    uint3 threads [[threads_per_threadgroup]])
{
    const uint group=groupPosition.x;
    if(group>=control.count)return;
    device SchedulerArguments &args=*reinterpret_cast<device SchedulerArguments *>(control.scheduler);
    device const TrackedInputRecord *records=reinterpret_cast<device const TrackedInputRecord *>(control.records);
    device const TrackedInputRecord &tracking=records[group];
    device const QueueState &queue=SharedQueue(args,tracking.node);
    if(queue.size<tracking.priorSize||queue.size>queue.capacity||!queue.capacity)return;
    const ulong node=args.nodes+ulong(tracking.node)*136;
    const uint stride=*reinterpret_cast<device const uint *>(node+128);
    device const uint *broadcast=reinterpret_cast<device const uint *>(node+56);
    const uint elements=broadcast[6],offset=broadcast[7],elementBytes=broadcast[8];
    const uint count=queue.size-tracking.priorSize;
    for(ulong index=tid;index<count;index+=threads.x){
        const ulong slot=(ulong(queue.readIndex)+tracking.priorSize+index)%queue.capacity;
        device uchar *record=reinterpret_cast<device uchar *>(queue.records+slot*stride);
        if(tracking.counterOffset!=0xffffffffu){
            uint3 grid=uint3(broadcast[0],broadcast[1],broadcast[2]);
            if(elements){
                grid=uint3(1);
                for(uint c=0;c<elements;++c){
                    uint value=0;
                    for(uint b=0;b<elementBytes;++b)value|=uint(record[offset+c*elementBytes+b])<<(8*b);
                    grid[c]=value;
                }
            }
            *reinterpret_cast<device uint *>(record+tracking.counterOffset)=grid.x*grid.y*grid.z;
        }
        *reinterpret_cast<device uint *>(record+tracking.indexOffset)=uint((ulong(record)-control.backing)/4);
    }
}
kernel void WorkGraphPopulateProjectedInput(constant EntryState &entry [[buffer(12)]],
    uint tid [[thread_position_in_grid]])
{
    device QueueState &queue=*reinterpret_cast<device QueueState *>(entry.queue);
    const uint old=atomic_fetch_add_explicit(reinterpret_cast<device atomic_uint *>(&queue.size),1u,memory_order_relaxed);
    if(!entry.recordBytes)return;
    const ulong slot=(ulong(queue.readIndex)+old)%queue.capacity;
    device uchar *destination=reinterpret_cast<device uchar *>(queue.records+slot*entry.recordBytes);
    device const uchar *source=reinterpret_cast<device const uchar *>(entry.records+
        ulong(entry.readIndex+tid)*entry.stride);
    for(uint i=0;i<entry.padding;++i)destination[i]=source[i];
}
)METAL";
static_assert(sizeof(SchedulerArguments)==104&&offsetof(SchedulerArguments,remaining)==100);
static_assert(sizeof(Queue)==32&&sizeof(NodeState)==136&&offsetof(NodeState,launch)==132);
static_assert(sizeof(BroadcastState)==40&&sizeof(CoalescingState)==16&&sizeof(EntryState)==40);
static_assert(sizeof(NodeOutput)==8&&sizeof(IndirectRange)==16&&sizeof(BroadcastBase)==16&&sizeof(InputParserArguments)==24);
constexpr std::uint32_t indirectCommands=4096;

struct GraphStorage {
    id<MTLDevice> device;
    id<MTLComputeCommandEncoder> encoder;
    NativeTransientStorage &storage;
    NativeTransientStorage::Allocation allocate(NSUInteger bytes){
        auto allocation=storage.allocate(device,std::max<NSUInteger>(bytes,8),8);
        if(allocation.buffer){
            std::memset(static_cast<std::byte *>(allocation.buffer.contents)+allocation.offset,0,std::max<NSUInteger>(bytes,8));
            [encoder useResource:allocation.buffer usage:MTLResourceUsageRead|MTLResourceUsageWrite];
        }
        return allocation;
    }
    template <typename T> NativeTransientStorage::Allocation vector(const std::vector<T> &values){
        auto result=allocate(values.size()*sizeof(T));
        if(result.buffer&&!values.empty())std::memcpy(pointer<T>(result),values.data(),values.size()*sizeof(T));
        return result;
    }
    template <typename T> static T *pointer(NativeTransientStorage::Allocation a){
        return reinterpret_cast<T *>(static_cast<std::byte *>(a.buffer.contents)+a.offset);
    }
    static std::uint64_t address(NativeTransientStorage::Allocation a){return a.buffer?a.buffer.gpuAddress+a.offset:0;}
};

}

bool createWorkGraphInputPipelines(id<MTLDevice> device,NativeWorkGraphMetadata &metadata,bool sharedInputs,bool trackedInputs,bool projectedEntries)
{
    NSError *error=nil;
    auto library=[device newLibraryWithSource:[NSString stringWithUTF8String:multiInputSource] options:nil error:&error];
    if(!library){if(error)NSLog(@"ASB work graph multi-input library: %@",error);return false;}
    NSString *names[]={@"WorkGraphPrepareMultiInput",@"WorkGraphContinueMultiInput"};
    for(unsigned i=0;i<metadata.multiInput.size();++i){
        auto function=[library newFunctionWithName:names[i]];
        if(function)metadata.multiInput[i]=[device newComputePipelineStateWithFunction:function error:&error];
        [function release];
        if(!metadata.multiInput[i]){if(error)NSLog(@"ASB work graph input pipeline: %@",error);[library release];return false;}
    }
    if(sharedInputs){
        NSString *sharedNames[]={@"WorkGraphPrepareSharedInput",@"WorkGraphFinishSharedInput"};
        for(unsigned i=0;i<metadata.sharedInput.size();++i){
            auto function=[library newFunctionWithName:sharedNames[i]];
            if(function)metadata.sharedInput[i]=[device newComputePipelineStateWithFunction:function error:&error];
            [function release];
            if(!metadata.sharedInput[i]){if(error)NSLog(@"ASB work graph shared input pipeline: %@",error);[library release];return false;}
        }
    }
    if(trackedInputs){
        NSString *trackedNames[]={@"WorkGraphSnapshotTrackedInput",@"WorkGraphInitializeTrackedInput"};
        for(unsigned i=0;i<metadata.trackedInput.size();++i){
            auto function=[library newFunctionWithName:trackedNames[i]];
            if(function)metadata.trackedInput[i]=[device newComputePipelineStateWithFunction:function error:&error];
            [function release];
            if(!metadata.trackedInput[i]){if(error)NSLog(@"ASB work graph tracking pipeline: %@",error);[library release];return false;}
        }
    }
    if(projectedEntries){
        metadata.projectedPopulator=newGraphComputePipeline(device,library,@"WorkGraphPopulateProjectedInput",true);
        if(!metadata.projectedPopulator){[library release];return false;}
    }
    [library release];return true;
}

bool configureNativeWorkGraphBacking(NativeWorkGraphProgram &program)
{
    if(!program.native)return false;
    const auto &graph=program.graph;
    const auto &native=*program.native;
    const auto originalCount=graph.nodes.size();
    if(!originalCount||originalCount!=native.properties.size()||originalCount!=native.pipelines.size()||originalCount>UINT32_MAX)
        return false;
    auto layout=std::make_shared<NativeWorkGraphQueueLayout>();
    auto &scheduled=layout->scheduled;
    scheduled.resize(originalCount,{UINT32_MAX,0});
    for(std::uint32_t i=0;i<originalCount;++i){
        const auto ordinal=native.properties[i].ordinal;
        if(ordinal>=originalCount||scheduled[ordinal].shader!=UINT32_MAX)return false;
        scheduled[ordinal]={i,0};
    }
    for(std::uint32_t i=0;i<originalCount;++i){
        const auto &properties=native.properties[i];
        if(!properties.recursive)continue;
        if(properties.recursionOutput>=properties.outputs.size()||properties.recursionDepth>UINT32_MAX-scheduled.size())
            return false;
        auto parent=properties.ordinal;
        for(std::uint64_t depth=1;depth<=properties.recursionDepth;++depth){
            const auto ordinal=static_cast<std::uint32_t>(scheduled.size());
            scheduled[parent].next=ordinal;
            scheduled.push_back({i,static_cast<std::uint32_t>(depth)});
            parent=ordinal;
        }
    }
    const auto count=scheduled.size();
    auto &sharedQueueSource=layout->sharedQueueSource;
    sharedQueueSource.resize(count,UINT32_MAX);
    for(std::uint32_t i=0;i<originalCount;++i){
        auto source=graph.nodes[i].wire.sharedInputIndex;
        if(source==UINT32_MAX)continue;
        if(native.properties[i].recursive||std::find(graph.entries.begin(),graph.entries.end(),i)!=graph.entries.end())
            return false;
        std::size_t depth=0;
        for(;;){
            if(source>=originalCount||source==i||depth++>=originalCount)return false;
            const auto next=graph.nodes[source].wire.sharedInputIndex;
            if(next==UINT32_MAX)break;
            source=next;
        }
        if(native.properties[source].recursive||native.properties[source].recordBytes!=native.properties[i].recordBytes||
            native.properties[source].trackingCounterOffset!=UINT32_MAX||native.properties[i].trackingCounterOffset!=UINT32_MAX)
            return false;
        const auto ordinal=native.properties[i].ordinal,sourceOrdinal=native.properties[source].ordinal;
        sharedQueueSource[ordinal]=sourceOrdinal;
    }
    const auto outputTargets=[&](std::uint32_t state,std::size_t output){
        const auto &instance=scheduled[state];
        const auto &properties=native.properties[instance.shader];
        if(properties.recursive&&output==properties.recursionOutput){
            if(instance.next!=UINT32_MAX)return std::vector<std::uint32_t>{instance.next};
            return std::vector<std::uint32_t>{};
        }
        std::vector<std::uint32_t> targets;
        targets.reserve(properties.outputs[output].targets.size());
        for(const auto node:properties.outputs[output].targets)
            targets.push_back(node<originalCount?native.properties[node].ordinal:UINT32_MAX);
        return targets;
    };
    layout->shaderOutputs.resize(count);
    layout->reservations.resize(count);
    layout->storage.resize(count);
    std::vector<std::uint64_t> minimumRecords(count,1);
    for(std::uint32_t i=0;i<count;++i){
        const auto &instance=scheduled[i];
        const auto &properties=native.properties[instance.shader];
        if(graph.nodes[instance.shader].wire.launch==2)
            minimumRecords[i]=std::max<std::uint64_t>(minimumRecords[i],properties.maxRecords);
        std::uint32_t sharedRecordLimit=0;
        for(const auto &output:properties.outputs)
            sharedRecordLimit=std::max(sharedRecordLimit,output.maxRecords);
        std::map<std::uint32_t,std::uint64_t> reservations;
        for(std::size_t slot=0;slot<properties.outputs.size();++slot){
            auto targets=outputTargets(i,slot);
            if(targets.empty()&&(!properties.recursive||slot!=properties.recursionOutput||instance.next!=UINT32_MAX))
                return false;
            for(const auto target:targets)
                if(target>=count||sharedQueueSource[target]!=UINT32_MAX)return false;
            const auto target=std::min_element(targets.begin(),targets.end(),[&](auto a,auto b){
                return graph.nodes[scheduled[a].shader].wire.arrayIndex<graph.nodes[scheduled[b].shader].wire.arrayIndex;
            });
            layout->shaderOutputs[i].push_back(target==targets.end()?NodeOutput{UINT32_MAX,0}
                :NodeOutput{*target,properties.outputs[slot].maxRecords});
            std::sort(targets.begin(),targets.end());
            targets.erase(std::unique(targets.begin(),targets.end()),targets.end());
            const auto recordLimit=properties.outputs[slot].maxRecords
                ?properties.outputs[slot].maxRecords:sharedRecordLimit;
            for(const auto target:targets){
                auto &records=reservations[target];
                records+=recordLimit;
                if(records>UINT32_MAX)return false;
            }
        }
        for(const auto &[target,records]:reservations){
            if(!records)continue;
            layout->reservations[i].push_back({target,static_cast<std::uint32_t>(records)});
            minimumRecords[target]=std::max(minimumRecords[target],records);
        }
    }
    std::uint64_t minimum=0,preferred=0;
    for(std::size_t i=0;i<count;++i){
        const auto source=sharedQueueSource[i];
        if(source!=UINT32_MAX)minimumRecords[source]=std::max(minimumRecords[source],minimumRecords[i]);
    }
    for(std::size_t i=0;i<count;++i){
        if(sharedQueueSource[i]!=UINT32_MAX)continue;
        const auto recordBytes=std::uint64_t(native.properties[scheduled[i].shader].recordBytes);
        const auto bytes=(recordBytes+7)&~UINT64_C(7);
        if(!bytes)continue;
        const auto maxBytes=std::min(UINT64_C(1)<<32,recordBytes*UINT32_MAX);
        const auto maxRecords=maxBytes/bytes;
        if(minimumRecords[i]>maxRecords)return false;
        auto &queue=layout->storage[i];
        queue.minimum=bytes*minimumRecords[i];
        queue.preferred=bytes*std::min(maxRecords,minimumRecords[i]*indirectCommands);
        if(queue.minimum>UINT64_MAX-minimum||queue.preferred>UINT64_MAX-preferred)return false;
        minimum+=queue.minimum;
        preferred+=queue.preferred;
    }
    program.requirements={minimum,preferred,preferred>minimum?8u:0u,0};
    program.queueLayout=std::move(layout);
    return true;
}

SubmissionStatus encodeNativeWorkGraph(id<MTLComputeCommandEncoder> encoder,id<MTLDevice> device,NativeTransientStorage &storage,
    std::vector<id<MTLIndirectCommandBuffer>> &retained,const NativeWorkGraphProgram &program,const WorkGraphSetProgramCommand &binding,
    const WorkGraphDispatchCommand &command,const std::byte *payload,std::size_t payloadBytes,BufferAddressIndex &addresses)
{
    const auto &graph=program.graph;
    const auto &native=*program.native;
    if(!program.queueLayout)return SubmissionStatus::InvalidResource;
    const auto &layout=*program.queueLayout;
    const auto &scheduled=layout.scheduled;
    const auto &sharedQueueSource=layout.sharedQueueSource;
    const auto originalCount=graph.nodes.size(),count=scheduled.size();
    std::vector<std::vector<std::uint32_t>> tapsBySource(originalCount);
    std::vector<std::uint32_t> groupForNode(count,UINT32_MAX);
    std::vector<SharedInputGroup> sharedGroups;
    std::vector<std::uint32_t> sharedTaps;
    for(std::uint32_t i=0;i<originalCount;++i){
        const auto ordinal=native.properties[i].ordinal;
        const auto source=sharedQueueSource[ordinal];
        if(source!=UINT32_MAX)tapsBySource[source].push_back(ordinal);
    }
    for(std::uint32_t source=0;source<originalCount;++source){
        if(tapsBySource[source].empty())continue;
        const auto group=static_cast<std::uint32_t>(sharedGroups.size());
        groupForNode[source]=group;
        sharedGroups.push_back({source,static_cast<std::uint32_t>(sharedTaps.size()),
            static_cast<std::uint32_t>(tapsBySource[source].size()),0});
        for(auto tap:tapsBySource[source]){
            groupForNode[tap]=group;sharedTaps.push_back(tap);
        }
    }
    const auto &requirements=program.requirements;
    if(command.mode>3||binding.reserved||(binding.flags&~1u)||binding.backingBytes<requirements.minimum)
        return SubmissionStatus::InvalidRecording;
    auto backingBytes=std::min(binding.backingBytes,requirements.maximum);
    if(requirements.granularity)
        backingBytes=requirements.minimum+(backingBytes-requirements.minimum)/requirements.granularity*requirements.granularity;
    if(backingBytes&&binding.backingAddress%8)return SubmissionStatus::InvalidRecording;
    NSUInteger backingOffset=0;
    const auto *backing=backingBytes?addresses.resolve(binding.backingAddress,backingBytes,backingOffset):nullptr;
    if(backingBytes&&!backing)return SubmissionStatus::InvalidResource;
    if(binding.localBytes){
        NSUInteger offset=0;
        const auto *local=addresses.resolve(binding.localAddress,binding.localBytes,offset);
        if(!local)return SubmissionStatus::InvalidResource;
        [encoder useResource:local->native usage:MTLResourceUsageRead];
    }
    const auto startLoop=sel_registerName("encodeStartDoWhile");
    const auto endLoop=sel_registerName("encodeEndDoWhile:offset:comparison:referenceValue:");
    if(![encoder respondsToSelector:startLoop]||![encoder respondsToSelector:endLoop])
        return SubmissionStatus::UnsupportedCommand;

    GraphStorage memory{device,encoder,storage};
    auto schedulerStorage=memory.allocate(sizeof(SchedulerArguments)+count*sizeof(SchedulerOutputRoutes));
    auto nodeStorage=memory.allocate(count*sizeof(NodeState));
    auto commandStorage=memory.allocate(sizeof(IndirectRange));
    auto dispatchStorage=memory.allocate(indirectCommands*sizeof(std::uint32_t));
    auto broadcastStorage=memory.allocate(indirectCommands*sizeof(BroadcastBase));
    if(!schedulerStorage.buffer||!nodeStorage.buffer||!commandStorage.buffer||!dispatchStorage.buffer||!broadcastStorage.buffer)
        return SubmissionStatus::MetalFailure;
    auto *args=memory.pointer<SchedulerArguments>(schedulerStorage);
    auto *outputRoutes=reinterpret_cast<SchedulerOutputRoutes *>(args+1);
    auto *states=memory.pointer<NodeState>(nodeStorage);
    auto *range=memory.pointer<IndirectRange>(commandStorage);
    auto *dispatchIDs=memory.pointer<std::uint32_t>(dispatchStorage);
    for(std::uint32_t i=0;i<indirectCommands;++i)dispatchIDs[i]=i;
    auto description=[MTLIndirectCommandBufferDescriptor new];
    description.commandTypes=MTLIndirectCommandTypeConcurrentDispatch|MTLIndirectCommandTypeConcurrentDispatchThreads;
    description.inheritBuffers=NO;description.inheritPipelineState=NO;description.maxKernelBufferBindCount=16;
    auto icb=[device newIndirectCommandBufferWithDescriptor:description maxCommandCount:indirectCommands
        options:MTLResourceStorageModePrivate];
    [description release];
    if(!icb)return SubmissionStatus::MetalFailure;
    try{retained.push_back(icb);}catch(...){[icb release];throw;}
    [encoder useResource:icb usage:MTLResourceUsageRead|MTLResourceUsageWrite];
    range->commands=icb.gpuResourceID._impl;
    args->dispatchIDs=memory.address(dispatchStorage);args->broadcastBases=memory.address(broadcastStorage);
    args->icb=memory.address(commandStorage);args->nodes=memory.address(nodeStorage);
    args->localAddress=binding.localAddress;args->localStride=binding.localStride;
    const auto populator=native.projectedPopulator?native.projectedPopulator:native.scheduler[1];
    args->populatePipeline=populator.gpuResourceID._impl;
    args->nodeCount=static_cast<std::uint32_t>(count);

    std::map<std::string,std::vector<std::uint32_t>,std::less<>> arrays;
    std::vector<std::vector<std::uint32_t>> islands;
    std::vector<std::set<std::uint32_t>> islandOutputs;
    std::vector<std::uint32_t> dynamic,producerGroups;
    std::vector<SharedInputProducer> sharedProducers(count);
    for(std::uint32_t i=0;i<originalCount;++i){
        const auto &node=graph.nodes[i];
        auto &array=arrays[node.name];
        const auto index=std::uint64_t(node.wire.arrayIndex);
        if(index>=device.maxBufferLength/sizeof(std::uint32_t))return SubmissionStatus::MetalFailure;
        if(array.size()<=index)array.resize(index+1,UINT32_MAX);
        array[index]=native.properties[i].ordinal;
    }
    for(std::uint32_t i=0;i<count;++i){
        const auto &properties=native.properties[scheduled[i].shader];
        std::set<std::uint32_t> outputs,groups;
        for(const auto &output:layout.reservations[i]){
            outputs.insert(output.nodeIndex);
            if(groupForNode[output.nodeIndex]!=UINT32_MAX)groups.insert(groupForNode[output.nodeIndex]);
        }
        if(producerGroups.size()>UINT32_MAX-groups.size())return SubmissionStatus::InvalidResource;
        sharedProducers[i]={static_cast<std::uint32_t>(producerGroups.size()),static_cast<std::uint32_t>(groups.size())};
        producerGroups.insert(producerGroups.end(),groups.begin(),groups.end());
        if(properties.dynamicGrid){dynamic.push_back(i);continue;}
        std::size_t island=0;
        for(;island<islands.size();++island){
            const auto &used=islandOutputs[island];
            if(std::none_of(outputs.begin(),outputs.end(),[&](auto value){return used.count(value)!=0;}))break;
        }
        if(island==islands.size()){islands.emplace_back();islandOutputs.emplace_back();}
        islands[island].push_back(i);islandOutputs[island].insert(outputs.begin(),outputs.end());
    }
    std::vector<std::uint32_t> flattened;
    for(const auto &island:islands){
        args->maxParallelism=std::max(args->maxParallelism,static_cast<std::uint32_t>(island.size()));
        flattened.push_back(static_cast<std::uint32_t>(island.size()));
        flattened.insert(flattened.end(),island.begin(),island.end());
    }
    flattened.push_back(0);
    auto flattenedStorage=memory.vector(flattened);
    if(!flattenedStorage.buffer)return SubmissionStatus::MetalFailure;
    args->flattenedNodes=memory.address(flattenedStorage);
    NativeTransientStorage::Allocation dynamicStorage{};
    if(!dynamic.empty()){
        dynamicStorage=memory.vector(dynamic);
        if(!dynamicStorage.buffer)return SubmissionStatus::MetalFailure;
        args->dynamicNodes=memory.address(dynamicStorage);
        args->dynamicCount=static_cast<std::uint32_t>(dynamic.size());
    }
    std::map<std::string,std::uint64_t,std::less<>> arrayAddresses;
    for(const auto &[name,array]:arrays){
        auto allocation=memory.vector(array);
        if(!allocation.buffer)return SubmissionStatus::MetalFailure;
        arrayAddresses.emplace(name,memory.address(allocation));
    }
    auto available=backingBytes-requirements.minimum;
    auto remainingPreferred=requirements.maximum-requirements.minimum;
    auto cursor=binding.backingAddress;
    for(std::uint32_t i=0;i<count;++i){
        const auto &instance=scheduled[i];
        const auto &node=graph.nodes[instance.shader];
        const auto &properties=native.properties[instance.shader];
        auto &state=states[i];
        state.pipeline=native.pipelines[instance.shader].gpuResourceID._impl;
        state.inputRecordBytes=properties.recordBytes;
        state.remainingRecursion=static_cast<std::int32_t>(properties.recursionDepth-instance.depth);
        state.nextRecursionNode=static_cast<std::int32_t>(instance.next);
        if(!instance.depth)state.nodeArrayIndices=arrayAddresses.at(node.name)+std::uint64_t(properties.arrayBase)*4;
        state.numArrayIndices=static_cast<std::uint32_t>(arrays.at(node.name).size()-properties.arrayBase);
        state.queue.capacity=UINT32_MAX;
        if(properties.recordBytes&&sharedQueueSource[i]==UINT32_MAX){
            const auto &storage=layout.storage[i];
            const auto desired=storage.preferred-storage.minimum;
            const auto extra=remainingPreferred
                ?static_cast<std::uint64_t>(static_cast<unsigned __int128>(available)*desired/remainingPreferred)&~UINT64_C(7)
                :0;
            const auto bytes=storage.minimum+extra;
            remainingPreferred-=desired;available-=extra;
            if(cursor-binding.backingAddress>backingBytes||bytes>backingBytes-(cursor-binding.backingAddress)||
                bytes/properties.recordBytes>UINT32_MAX)return SubmissionStatus::InvalidResource;
            state.queue.records=cursor;
            state.queue.capacity=static_cast<std::uint32_t>(bytes/properties.recordBytes);
            cursor+=bytes;
        }
        const auto &shaderOutputs=layout.shaderOutputs[i];
        if(!shaderOutputs.empty()){
            auto allocation=memory.vector(shaderOutputs);
            if(!allocation.buffer)return SubmissionStatus::MetalFailure;
            state.outputs=memory.address(allocation);state.numOutputs=static_cast<std::uint32_t>(shaderOutputs.size());
        }
        const auto &reservations=layout.reservations[i];
        if(!reservations.empty()){
            const bool same=reservations.size()==shaderOutputs.size()&&
                std::equal(reservations.begin(),reservations.end(),shaderOutputs.begin(),[](const auto &a,const auto &b){
                    return a.nodeIndex==b.nodeIndex&&a.maxRecords==b.maxRecords;
                });
            auto address=state.outputs;
            if(!same){
                auto allocation=memory.vector(reservations);
                if(!allocation.buffer)return SubmissionStatus::MetalFailure;
                address=memory.address(allocation);
            }
            outputRoutes[i]={address,static_cast<std::uint32_t>(reservations.size()),0};
        }
        state.launch=static_cast<std::uint8_t>(node.wire.launch-1);
        if(state.launch==0){
            std::copy_n(properties.grid,3,state.broadcast.grid);
            std::copy_n(properties.threadgroup,3,state.broadcast.threadgroup);
            state.broadcast.numGridElements=properties.gridElements;
            state.broadcast.gridSizeFieldOffset=properties.gridOffset;
            state.broadcast.gridElementSize=properties.gridElementSize;
        }else if(state.launch==1){
            std::copy_n(properties.threadgroup,3,state.coalescing.threadgroup);
            state.coalescing.maxRecords=properties.maxRecords;
        }
    }
    for(auto tap:sharedTaps){
        auto &queue=states[tap].queue;
        const auto &source=states[sharedQueueSource[tap]].queue;
        queue.records=source.records;queue.capacity=source.capacity;
    }
    if(backing)[encoder useResource:backing->native usage:MTLResourceUsageRead|MTLResourceUsageWrite];
    const bool multiGPUInput=command.mode==3;
    const bool gpuInput=command.mode==1||multiGPUInput;
    NativeTransientStorage::Allocation parserStorage{},multiControl{};
    std::uint32_t entryCapacity=0;
    if(gpuInput){
        if(payloadBytes||command.inputCount)return SubmissionStatus::InvalidRecording;
        NSUInteger offset=0;
        const auto *input=addresses.resolve(command.gpuAddress,24,offset);
        if(!input)return SubmissionStatus::InvalidResource;
        [encoder useResource:input->native usage:MTLResourceUsageRead];
        const auto capacity=multiGPUInput?graph.entries.size():1;
        if(!capacity||capacity>UINT32_MAX)return SubmissionStatus::InvalidResource;
        entryCapacity=static_cast<std::uint32_t>(capacity);
        auto entries=memory.allocate(capacity*sizeof(EntryState));
        std::vector<std::uint32_t> ordinals;
        ordinals.reserve(graph.entries.size());
        for(auto node:graph.entries)ordinals.push_back(native.properties[node].ordinal);
        auto lut=memory.vector(ordinals);
        if(!entries.buffer||!lut.buffer)return SubmissionStatus::MetalFailure;
        args->entryStates=memory.address(entries);
        if(multiGPUInput){
            multiControl=memory.allocate(sizeof(MultiInputControl));
            if(!multiControl.buffer||!native.multiInput[0]||!native.multiInput[1])return SubmissionStatus::MetalFailure;
            *memory.pointer<MultiInputControl>(multiControl)={memory.address(schedulerStorage),command.gpuAddress,
                memory.address(lut),static_cast<std::uint32_t>(capacity),static_cast<std::uint32_t>(graph.entries.size()),0,0};
        }else{
            parserStorage=memory.allocate(sizeof(InputParserArguments));
            if(!parserStorage.buffer)return SubmissionStatus::MetalFailure;
            args->entryCount=1;
            *memory.pointer<InputParserArguments>(parserStorage)={memory.address(schedulerStorage),command.gpuAddress,memory.address(lut)};
        }
    }else{
        if(command.gpuAddress||(command.mode==0&&command.inputCount!=1)||
            command.inputCount>payloadBytes/sizeof(WorkGraphCpuInputWire))return SubmissionStatus::InvalidRecording;
        if(!command.inputCount)return payloadBytes?SubmissionStatus::InvalidRecording:SubmissionStatus::Submitted;
        entryCapacity=command.inputCount;
        auto entries=memory.allocate(command.inputCount*sizeof(EntryState));
        if(!entries.buffer)return SubmissionStatus::MetalFailure;
        args->entryStates=memory.address(entries);args->entryCount=command.inputCount;
        auto *entry=memory.pointer<EntryState>(entries);
        const auto *record=payload+command.inputCount*sizeof(WorkGraphCpuInputWire);
        auto remaining=payloadBytes-command.inputCount*sizeof(WorkGraphCpuInputWire);
        for(std::uint32_t i=0;i<command.inputCount;++i){
            WorkGraphCpuInputWire input{};std::memcpy(&input,payload+i*sizeof(input),sizeof(input));
            if(input.entryIndex>=graph.entries.size()||input.stride>UINT32_MAX)return SubmissionStatus::InvalidRecording;
            const auto node=graph.entries[input.entryIndex],size=graph.nodes[node].wire.inputRecordBytes;
            const auto records=input.recordCount?(input.stride?input.recordCount:1u):0u;
            if((input.stride&&input.stride!=size)||input.bytes!=std::uint64_t(records)*size||
                input.bytes>remaining||input.bytes>UINT64_MAX-7)return SubmissionStatus::InvalidRecording;
            const auto extent=(input.bytes+7)&~UINT64_C(7);
            if(extent>remaining)return SubmissionStatus::InvalidRecording;
            entry[i].stride=static_cast<std::uint32_t>(input.stride);
            entry[i].recordBytes=native.properties[node].recordBytes;entry[i].recordCount=input.recordCount;
            entry[i].padding=size;
            entry[i].queue=args->nodes+std::uint64_t(native.properties[node].ordinal)*sizeof(NodeState);
            if(input.bytes){
                auto allocation=memory.allocate(input.bytes);
                if(!allocation.buffer)return SubmissionStatus::MetalFailure;
                std::memcpy(memory.pointer<std::byte>(allocation),record,input.bytes);
                entry[i].records=memory.address(allocation);
            }
            remaining-=extent;record+=extent;
        }
        if(remaining)return SubmissionStatus::InvalidRecording;
    }
    NativeTransientStorage::Allocation trackedControl{};
    std::vector<TrackedInputRecord> trackedRecords;
    for(std::uint32_t i=0;i<count;++i){
        const auto &properties=native.properties[scheduled[i].shader];
        if(properties.recordIndexOffset!=UINT32_MAX&&sharedQueueSource[i]==UINT32_MAX)
            trackedRecords.push_back({i,properties.trackingCounterOffset,properties.recordIndexOffset,
                graph.nodes[scheduled[i].shader].wire.inputRecordBytes,0,0});
    }
    if(!trackedRecords.empty()){
        if(!native.trackedInput[0]||!native.trackedInput[1])return SubmissionStatus::MetalFailure;
        trackedControl=memory.allocate(sizeof(TrackedInputControl));
        auto records=memory.vector(trackedRecords);
        if(!trackedControl.buffer||!records.buffer)return SubmissionStatus::MetalFailure;
        *memory.pointer<TrackedInputControl>(trackedControl)={memory.address(schedulerStorage),memory.address(records),binding.backingAddress,
            static_cast<std::uint32_t>(trackedRecords.size()),0};
    }
    NativeTransientStorage::Allocation sharedControl{};
    if(!sharedGroups.empty()){
        if(!native.sharedInput[0]||!native.sharedInput[1]||flattened.size()>UINT32_MAX)return SubmissionStatus::MetalFailure;
        sharedControl=memory.allocate(sizeof(SharedInputControl));
        auto filtered=memory.allocate(flattened.size()*sizeof(std::uint32_t));
        auto filteredDynamic=memory.allocate(dynamic.size()*sizeof(std::uint32_t));
        auto groups=memory.vector(sharedGroups),taps=memory.vector(sharedTaps),mapping=memory.vector(groupForNode);
        auto producers=memory.vector(sharedProducers),producerTargets=memory.vector(producerGroups);
        auto saved=memory.allocate(std::uint64_t(entryCapacity)*sizeof(std::uint32_t));
        if(!sharedControl.buffer||!filtered.buffer||!filteredDynamic.buffer||!groups.buffer||!taps.buffer||
            !mapping.buffer||!producers.buffer||!producerTargets.buffer||!saved.buffer)return SubmissionStatus::MetalFailure;
        *memory.pointer<SharedInputControl>(sharedControl)={memory.address(schedulerStorage),memory.address(flattenedStorage),
            memory.address(dynamicStorage),memory.address(filtered),memory.address(filteredDynamic),memory.address(groups),
            memory.address(taps),memory.address(mapping),memory.address(producers),memory.address(producerTargets),memory.address(saved),
            static_cast<std::uint32_t>(sharedGroups.size()),static_cast<std::uint32_t>(flattened.size()),
            static_cast<std::uint32_t>(dynamic.size()),entryCapacity};
    }
    if(gpuInput&&!multiGPUInput){
        [encoder setComputePipelineState:native.scheduler[2]];
        [encoder setBuffer:parserStorage.buffer offset:parserStorage.offset atIndex:12];
        [encoder dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
    }
    reinterpret_cast<void (*)(id,SEL)>(objc_msgSend)(encoder,startLoop);
    const auto encodeMultiInput=[&](unsigned index){
        [encoder setComputePipelineState:native.multiInput[index]];
        [encoder setBuffer:multiControl.buffer offset:multiControl.offset atIndex:12];
        [encoder dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
    };
    const auto encodeSharedInput=[&](unsigned index){
        [encoder setComputePipelineState:native.sharedInput[index]];
        [encoder setBuffer:sharedControl.buffer offset:sharedControl.offset atIndex:12];
        [encoder dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
    };
    const auto encodeTrackedInput=[&](unsigned index){
        const auto state=native.trackedInput[index];
        const auto threads=std::min<NSUInteger>(256,state.maxTotalThreadsPerThreadgroup);
        [encoder setComputePipelineState:state];
        [encoder setBuffer:trackedControl.buffer offset:trackedControl.offset atIndex:12];
        [encoder dispatchThreadgroups:MTLSizeMake(trackedRecords.size(),1,1) threadsPerThreadgroup:MTLSizeMake(threads,1,1)];
        [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
    };
    if(multiGPUInput)encodeMultiInput(0);
    if(sharedControl.buffer)encodeSharedInput(0);
    [encoder setComputePipelineState:native.scheduler[0]];
    [encoder setBuffer:schedulerStorage.buffer offset:schedulerStorage.offset atIndex:12];
    [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(native.scheduler[0].maxTotalThreadsPerThreadgroup,1,1)];
    [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
    if(trackedControl.buffer)encodeTrackedInput(0);
    [encoder executeCommandsInBuffer:icb indirectBuffer:commandStorage.buffer indirectBufferOffset:commandStorage.offset+offsetof(IndirectRange,location)];
    [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
    if(trackedControl.buffer)encodeTrackedInput(1);
    if(sharedControl.buffer)encodeSharedInput(1);
    if(multiGPUInput)encodeMultiInput(1);
    const auto condition=multiGPUInput?multiControl:schedulerStorage;
    const auto conditionOffset=multiGPUInput?offsetof(MultiInputControl,condition):offsetof(SchedulerArguments,remaining);
    reinterpret_cast<void (*)(id,SEL,id<MTLBuffer>,NSUInteger,NSUInteger,std::uint32_t)>(objc_msgSend)(
        encoder,endLoop,condition.buffer,condition.offset+conditionOffset,1,0);
    return SubmissionStatus::Submitted;
}
}
