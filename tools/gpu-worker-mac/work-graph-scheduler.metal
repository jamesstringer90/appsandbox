#include <metal_stdlib>
#include <metal_command_buffer>
using namespace metal;

struct GraphQueue {
    device uchar *records;
    uint size,readIndex,readReservation,writeReservations,capacity,padding;
};
struct BroadcastState {
    uint grid[3],threads[3],elements,offset,elementBytes,current;
};
struct CoalescingState {uint threads[3],recordsPerGroup;};
struct NodeOutput {uint node,maxRecords;};
struct SchedulerOutputRoutes {device const NodeOutput *outputs;uint count,padding;};
static_assert(sizeof(SchedulerOutputRoutes)==16,"Output reservation layout");
struct NodeState {
    GraphQueue queue;
    compute_pipeline_state pipeline;
    device const NodeOutput *outputs;
    device const uint *nodeArrayIndices;
    BroadcastState broadcast;
    CoalescingState coalescing;
    uint outputCount;
    int remainingRecursion,nextRecursionNode;
    uint arrayCount,recordBytes;
    uchar launch;
};
struct EntryState {
    uint stride,recordBytes,readIndex,readReservation,recordCount,padding;
    device const uchar *records;
    device GraphQueue *queue;
};
struct IndirectRange {
    command_buffer commands;
    uint location,length;
};
struct BroadcastBase {uint start,width,height,depth;};
struct SchedulerArguments {
    device const uint *flattenedNodes;
    uint maxParallelism,padding;
    device const uint *dispatchIDs;
    device BroadcastBase *broadcastBases;
    device IndirectRange *icb;
    device NodeState *nodes;
    device EntryState *entries;
    device uchar *localArguments;
    ulong localStride;
    compute_pipeline_state populatePipeline;
    device const uint *dynamicNodes;
    uint dynamicCount,nodeCount,entryCount,remaining;
};
static_assert(sizeof(GraphQueue)==32,"Graph queue layout");
static_assert(sizeof(NodeState)==136,"Node layout");
static_assert(sizeof(EntryState)==40,"Entry layout");
static_assert(sizeof(IndirectRange)==16,"Command range layout");
static_assert(sizeof(SchedulerArguments)==104,"Scheduler argument layout");

struct NodeInput {
    uint entry,count;
    device const uchar *records;
    ulong stride;
};
struct MultiNodeInput {
    uint count;
    device const uchar *entries;
    ulong stride;
};
struct ParseInputArgs {
    ulong scheduler;
    device const uchar *input;
    device const uint *entryToNode;
};

static void setEntry(device EntryState &entry,device NodeState &node,device const NodeInput &input)
{
    entry.stride=uint(input.stride);
    entry.recordBytes=node.recordBytes;
    entry.readIndex=entry.readReservation=0;
    entry.recordCount=input.count;
    entry.records=input.records;
    entry.queue=&node.queue;
}

kernel void WorkGraphsGPUSchedulerParseNodeGPUInput(device const ParseInputArgs &args [[buffer(12)]])
{
    device const auto &input=*reinterpret_cast<device const NodeInput *>(args.input);
    device auto &scheduler=*reinterpret_cast<device SchedulerArguments *>(args.scheduler);
    setEntry(scheduler.entries[0],scheduler.nodes[args.entryToNode[input.entry]],input);
}

kernel void WorkGraphsGPUSchedulerParseMultiNodeGPUInput(device const ParseInputArgs &args [[buffer(12)]])
{
    device const auto &input=*reinterpret_cast<device const MultiNodeInput *>(args.input);
    device auto &scheduler=*reinterpret_cast<device SchedulerArguments *>(args.scheduler);
    scheduler.entryCount=input.count;
    for(uint i=0;i<input.count;++i){
        device const auto &record=*reinterpret_cast<device const NodeInput *>(input.entries+uint(i*input.stride));
        setEntry(scheduler.entries[i],scheduler.nodes[args.entryToNode[record.entry]],record);
    }
}

kernel void WorkGraphsGPUSchedulerPopulateEntryPointRecords(constant EntryState &entry [[buffer(12)]],
    uint index [[thread_position_in_grid]])
{
    device auto &queue=*entry.queue;
    const uint count=atomic_fetch_add_explicit(reinterpret_cast<device atomic_uint *>(&queue.size),1u,memory_order_relaxed);
    const uint write=(queue.readIndex+count)%queue.capacity;
    auto dst=queue.records+uint(write*entry.recordBytes);
    auto src=entry.records+uint((entry.readIndex+index)*entry.stride);
    for(uint i=0;i<entry.recordBytes;++i)dst[i]=src[i];
}

constant uint commandCapacity=4096;

static uint freeRecords(device const GraphQueue &queue)
{
    return queue.capacity-(queue.size+queue.writeReservations);
}

static device const SchedulerOutputRoutes &schedulerOutputs(device const SchedulerArguments &args,device const NodeState &node)
{
    return reinterpret_cast<device const SchedulerOutputRoutes *>(&args+1)[&node-args.nodes];
}

static uint capDispatch(device const SchedulerArguments &args,device const NodeState &node,uint requested)
{
    device const auto &routes=schedulerOutputs(args,node);
    for(uint i=0;i<routes.count;++i){
        const auto output=routes.outputs[i];
        requested=min(requested,freeRecords(args.nodes[output.node].queue)/output.maxRecords);
    }
    return requested;
}

static void reserveOutputs(device SchedulerArguments &args,device const NodeState &node,uint count)
{
    device const auto &routes=schedulerOutputs(args,node);
    for(uint i=0;i<routes.count;++i){
        const auto output=routes.outputs[i];
        args.nodes[output.node].queue.writeReservations+=count*output.maxRecords;
    }
}

static uint3 broadcastGrid(device const NodeState &node,uint record)
{
    if(!node.broadcast.elements)
        return uint3(node.broadcast.grid[0],node.broadcast.grid[1],node.broadcast.grid[2]);
    const uint slot=(node.queue.readIndex+record)%node.queue.capacity;
    auto bytes=node.queue.records+uint(node.recordBytes*slot)+node.broadcast.offset;
    uint3 grid(0,1,1);
    const auto width=node.broadcast.elementBytes;
    for(uint i=0;i<node.broadcast.elements;++i){
        uint value=0;
        for(uint b=0;b<width;++b)value|=uint(bytes[b])<<(8*b);
        grid[i]=value;
        bytes+=width;
    }
    return grid;
}

static void bindNode(thread compute_command &command,device SchedulerArguments &args,device NodeState &node,
    constant uchar *resources,constant uchar *samplers,device uchar *root)
{
    command.set_compute_pipeline_state(node.pipeline);
    command.set_kernel_buffer(resources,0);
    command.set_kernel_buffer(samplers,1);
    command.set_kernel_buffer(root,2);
    command.set_kernel_buffer(args.localArguments,3);
    command.set_kernel_buffer(reinterpret_cast<device uchar *>(&args),12);
    command.set_kernel_buffer(reinterpret_cast<device uchar *>(&node),15);
}

static void encodeBroadcast(device SchedulerArguments &args,device NodeState &node,uint slot,uint record,
    uint start,uint3 dimensions,uint width,uint rows,
    constant uchar *resources,constant uchar *samplers,device uchar *root,bool reset)
{
    args.broadcastBases[slot]={start,dimensions.x,dimensions.y,dimensions.z};
    compute_command command(args.icb->commands,slot);
    if(reset)command.reset();
    bindNode(command,args,node,resources,samplers,root);
    command.set_kernel_buffer(args.dispatchIDs+record,13);
    command.set_kernel_buffer(args.broadcastBases+slot,14);
    command.concurrent_dispatch_threadgroups(uint3(width,rows,1),
        uint3(node.broadcast.threads[0],node.broadcast.threads[1],node.broadcast.threads[2]));
}

static bool scheduleStaticNode(device SchedulerArguments &args,device NodeState &node,
    threadgroup atomic_uint &commandIndex,constant uchar *resources,constant uchar *samplers,device uchar *root)
{
    const uint count=node.queue.size;
    if(!count)return false;
    if(node.launch==0){
        bool progressed=false;
        for(uint record=0;record<count&&record<commandCapacity;){
            const uint3 dimensions=broadcastGrid(node,record);
            const uint groups=dimensions.x*dimensions.y*dimensions.z;
            if(!groups){
                node.broadcast.current=0;
                ++node.queue.readReservation;
                ++record;
                progressed=true;
                continue;
            }
            const uint start=node.broadcast.current;
            const uint batch=!node.broadcast.elements&&!start?count-record:1;
            const uint requested=capDispatch(args,node,groups*batch-start);
            if(!requested)break;
            const uint slot=atomic_fetch_add_explicit(&commandIndex,1u,memory_order_relaxed);
            if(slot>=commandCapacity)break;
            uint rows=(requested+groups-1)/groups;
            const uint width=rows==1?requested:groups;
            if(rows>1&&rows*groups>requested)--rows;
            reserveOutputs(args,node,rows*width);
            encodeBroadcast(args,node,slot,record,start,dimensions,width,rows,resources,samplers,root,true);
            progressed=true;
            node.broadcast.current=start+width;
            if(node.broadcast.current!=groups)break;
            node.broadcast.current=0;
            node.queue.readReservation+=rows;
            record+=rows;
        }
        return progressed;
    }
    if(node.launch==1){
        const auto records=node.coalescing.recordsPerGroup;
        const uint groups=capDispatch(args,node,(count+records-1)/records);
        if(!groups)return false;
        const uint slot=atomic_fetch_add_explicit(&commandIndex,1u,memory_order_relaxed);
        if(slot>=commandCapacity)return false;
        reserveOutputs(args,node,groups);
        compute_command command(args.icb->commands,slot);
        bindNode(command,args,node,resources,samplers,root);
        command.concurrent_dispatch_threadgroups(uint3(groups,1,1),
            uint3(node.coalescing.threads[0],node.coalescing.threads[1],node.coalescing.threads[2]));
        node.queue.readReservation+=min(groups*records,count);
        return true;
    }
    if(node.launch==2){
        const uint threads=capDispatch(args,node,count);
        if(!threads)return false;
        const uint slot=atomic_fetch_add_explicit(&commandIndex,1u,memory_order_relaxed);
        if(slot>=commandCapacity)return false;
        reserveOutputs(args,node,threads);
        compute_command command(args.icb->commands,slot);
        bindNode(command,args,node,resources,samplers,root);
        command.concurrent_dispatch_threads(uint3(threads,1,1),uint3(128,1,1));
        node.queue.readReservation+=threads;
        return true;
    }
    return false;
}

kernel void WorkGraphGPUScheduler(constant uchar *resources [[buffer(0)]],constant uchar *samplers [[buffer(1)]],
    device uchar *root [[buffer(2)]],device uchar *context [[buffer(12)]],
    uint tid [[thread_index_in_threadgroup]],uint threadCount [[threads_per_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],uint simd [[simdgroup_index_in_threadgroup]],
    uint simds [[simdgroups_per_threadgroup]])
{
    device auto &args=*reinterpret_cast<device SchedulerArguments *>(context);
    threadgroup atomic_uint commandIndex,progress;
    threadgroup uint totals[32],allowed;
    for(uint i=tid;i<args.nodeCount;i+=threadCount){
        device auto &queue=args.nodes[i].queue;
        queue.readIndex=(queue.readIndex+queue.readReservation)%queue.capacity;
        queue.size-=queue.readReservation;
        queue.readReservation=queue.writeReservations=0;
    }
    for(uint i=tid;i<args.entryCount;i+=threadCount){
        device auto &entry=args.entries[i];
        entry.readIndex+=entry.readReservation;
        entry.recordCount-=entry.readReservation;
        entry.readReservation=0;
    }
    threadgroup_barrier(mem_flags::mem_device|mem_flags::mem_threadgroup);
    if(!tid){
        uint slot=0;
        for(uint i=0;i<args.entryCount&&slot<commandCapacity;++i){
            device auto &entry=args.entries[i];
            const uint count=min(entry.recordCount,freeRecords(*entry.queue));
            if(!count)continue;
            entry.queue->writeReservations+=count;
            entry.readReservation=count;
            compute_command command(args.icb->commands,slot++);
            command.set_compute_pipeline_state(args.populatePipeline);
            command.set_kernel_buffer(reinterpret_cast<device uchar *>(&entry),12);
            command.concurrent_dispatch_threads(uint3(count,1,1),uint3(128,1,1));
        }
        atomic_store_explicit(&commandIndex,slot,memory_order_relaxed);
        atomic_store_explicit(&progress,slot,memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_device|mem_flags::mem_threadgroup);
    for(uint n=0;n<args.dynamicCount;++n){
        device auto &node=args.nodes[args.dynamicNodes[n]];
        const uint records=min(node.queue.size,commandCapacity);
        for(uint base=0;base<records;base+=threadCount){
            const uint firstCommand=atomic_load_explicit(&commandIndex,memory_order_relaxed);
            if(firstCommand>=commandCapacity)break;
            const uint record=base+tid;
            const bool active=record<records&&firstCommand+tid<commandCapacity;
            const auto dimensions=active?broadcastGrid(node,record):uint3(0);
            const uint groups=dimensions.x*dimensions.y*dimensions.z;
            const uint start=!record?node.broadcast.current:0;
            const uint remaining=active?groups-start:0;
            const uint intra=simd_prefix_exclusive_sum(remaining);
            if(lane==31)totals[simd]=intra+remaining;
            threadgroup_barrier(mem_flags::mem_threadgroup);
            const uint prefix=intra+simd_broadcast(simd_prefix_exclusive_sum(lane<simds?totals[lane]:0),ushort(simd));
            if(tid+1==threadCount)allowed=prefix+remaining;
            threadgroup_barrier(mem_flags::mem_threadgroup);
            if(!tid){
                allowed=capDispatch(args,node,allowed);
                if(allowed)reserveOutputs(args,node,allowed);
            }
            threadgroup_barrier(mem_flags::mem_device|mem_flags::mem_threadgroup);
            bool complete=false;
            uint partialProgress=0;
            if(active&&prefix<allowed){
                const uint partial=min(remaining,allowed-prefix);
                const uint slot=firstCommand+tid;
                atomic_fetch_add_explicit(&commandIndex,1u,memory_order_relaxed);
                if(groups)encodeBroadcast(args,node,slot,record,start,dimensions,partial,1,resources,samplers,root,false);
                else{
                    compute_command command(args.icb->commands,slot);
                    command.reset();
                }
                complete=!groups||start+partial==groups;
                partialProgress=complete?0:start+partial;
                if(!record)node.broadcast.current=partialProgress;
            }
            threadgroup_barrier(mem_flags::mem_device|mem_flags::mem_threadgroup);
            if(record&&partialProgress)node.broadcast.current=partialProgress;
            const uint finished=simd_sum(uint(complete));
            if(!lane)totals[simd]=finished;
            threadgroup_barrier(mem_flags::mem_threadgroup);
            const uint batch=simd_sum(lane<simds?totals[lane]:0);
            if(!tid){
                node.queue.readReservation+=batch;
                if(atomic_load_explicit(&commandIndex,memory_order_relaxed)!=firstCommand)
                    atomic_fetch_add_explicit(&progress,1u,memory_order_relaxed);
            }
            threadgroup_barrier(mem_flags::mem_device|mem_flags::mem_threadgroup);
        }
    }
    for(uint offset=0;args.flattenedNodes[offset];){
        const uint count=args.flattenedNodes[offset++];
        if(!tid)allowed=atomic_load_explicit(&commandIndex,memory_order_relaxed)<commandCapacity;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if(!allowed)break;
        uint scheduled=0;
        for(uint i=tid;i<count;i+=threadCount){
            device auto &node=args.nodes[args.flattenedNodes[offset+i]];
            scheduled+=scheduleStaticNode(args,node,commandIndex,resources,samplers,root);
        }
        if(scheduled)atomic_fetch_add_explicit(&progress,scheduled,memory_order_relaxed);
        threadgroup_barrier(mem_flags::mem_device|mem_flags::mem_threadgroup);
        offset+=count;
    }
    if(!tid){
        args.remaining=atomic_load_explicit(&progress,memory_order_relaxed);
        args.icb->length=min(commandCapacity,atomic_load_explicit(&commandIndex,memory_order_relaxed));
    }
}
