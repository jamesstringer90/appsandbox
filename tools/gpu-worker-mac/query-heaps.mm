#include "query-heaps.h"
#include "gpu-clock.h"
#include "metal-core.h"
#include "native-utility-library.h"
#include "../transport/video-protocol.h"
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace {
constexpr const char *clockSource = R"metal(
#include <metal_stdlib>
using namespace metal;
// D3D12 binary occlusion results are exactly zero or one, including
// when the native sample counts span multiple overlapping render passes.
kernel void normalize_binary_visibility(device const ulong* source [[buffer(0)]],
    device ulong* destination [[buffer(1)]],uint tid [[thread_position_in_grid]]) {
    destination[tid]=source[tid]!=0 ? 1ul : 0ul;
}
// Statistics are 14 actual 64-bit D3D12 counters, including the three
// mesh/amplification fields of PIPELINE_STATISTICS1. Legacy resolves
// compact the first eleven fields into their specified 88-byte stride.
kernel void accumulate_pipeline_statistics(device const ulong* source [[buffer(0)]],
    device ulong* destination [[buffer(1)]],constant uint& geometryMode [[buffer(2)]],uint tid [[thread_position_in_grid]]) {
    ulong value=source[tid];
    if(geometryMode>=2&&(tid==3||tid==4))return;
    if(geometryMode==3&&tid==5)value=source[3];
    if(tid==4&&geometryMode==1)for(uint stream=0;stream<4;++stream)value+=source[14+stream];
    destination[tid]+=value;
}
kernel void resolve_pipeline_statistics(device const ulong* source [[buffer(0)]],
    device ulong* destination [[buffer(1)]],constant uint& fields [[buffer(2)]],
    uint tid [[thread_position_in_grid]]) {
    destination[tid]=source[(tid/fields)*14+tid%fields];
}
// Clip actual homogeneous D3D vertex-shader positions, captured while the
// application's original vertex output was being produced. The host does
// not derive a primitive count from viewport dimensions or visibility.
struct ClipStatisticsArgs {uint vertices,primitives,instances,topology,depthClip,indexed,meshStride,clipCount;};
static float distance_to_clip_plane(float4 p,uint plane) {
    switch(plane){
    case 0:return p.x+p.w;case 1:return p.w-p.x;
    case 2:return p.y+p.w;case 3:return p.w-p.y;
    case 4:return p.z;default:return p.w-p.z;
    }
}
static void add_statistic_u64(device atomic_uint* counters,uint field,uint count) {
    if(count==0)return;
    const uint old=atomic_fetch_add_explicit(counters+field*2,count,memory_order_relaxed);
    if(old>0xffffffffu-count)atomic_fetch_add_explicit(counters+field*2+1,1u,memory_order_relaxed);
}
struct SOAccounting {
    ulong counterAddresses[4];uint bytesPerPrimitive[4];
    uint declarationMask,boundMask,stream,primitiveCopies;
};
struct SOArguments {ulong buffers[4],counters[4];uint lengths[4];};
struct SOCapacity {uint stream[4],bytesPerPrimitive[4];};
kernel void constrain_stream_output_capacity(constant SOArguments& input [[buffer(0)]],
    constant SOCapacity& layout [[buffer(1)]],device const uint* snapshot [[buffer(2)]],
    device SOArguments& output [[buffer(3)]],uint tid [[thread_position_in_grid]]) {
    if(tid)return;
    uint available[4]={0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu};
    for(uint i=0;i<4;++i){
        const uint stream=layout.stream[i],bytes=layout.bytesPerPrimitive[i];
        if(stream>=4||!bytes)continue;
        const uint before=snapshot[i];
        const uint count=input.lengths[i]>=before?(input.lengths[i]-before)/bytes:0;
        available[stream]=min(available[stream],count);
    }
    for(uint i=0;i<4;++i){
        output.buffers[i]=input.buffers[i];
        output.counters[i]=input.counters[i];
        output.lengths[i]=input.lengths[i];
        const uint stream=layout.stream[i],bytes=layout.bytesPerPrimitive[i];
        if(stream>=4||!bytes)continue;
        const uint before=snapshot[i];
        // The genuine converter performs independent per-slot checks.
        // Restrict the actual native argument lengths to the complete
        // primitives that fit in every declared slot of this stream,
        // preserving original counter values and actual shader writes.
        if(before<=input.lengths[i])output.lengths[i]=before+available[stream]*bytes;
    }
}
kernel void accumulate_stream_output(device const ulong* needed [[buffer(0)]],
    device const uint* snapshot [[buffer(1)]],device ulong* result [[buffer(2)]],
    constant SOAccounting& a [[buffer(3)]],uint tid [[thread_position_in_grid]]) {
    if(tid||!a.declarationMask)return;
    const ulong primitives=needed[a.stream]/max(1u,a.primitiveCopies);
    ulong written=primitives;
    for(uint slot=0;slot<4;++slot)if(a.declarationMask&(1u<<slot)){
        if(!(a.boundMask&(1u<<slot))||!a.bytesPerPrimitive[slot]){written=0;break;}
        device const uint* counter=(device const uint*)a.counterAddresses[slot];
        const uint after=*counter,before=snapshot[slot];
        const ulong completed=after>=before?(after-before)/a.bytesPerPrimitive[slot]:0;
        written=min(written,completed);
    }
    result[0]+=written;result[1]+=primitives;
}
struct SOCompaction {
    SOArguments destination,source;
    uint destinationStride[4],sourceStride[4],payloadBytes[4];
    uint rawPrimitives,primitiveVertices,markerSlot,markerOffset;
    uint declaredMask,boundMask,groupCount,directCapture;
    uint sourceOffsets[4],markerValue;
    uint skippedWords[4][4];
    ulong domainPayload;
    uint domainStride,domainRecords,packed;
};
kernel void scan_stream_output(constant SOCompaction& a [[buffer(0)]],
    device uint* ranks [[buffer(1)]],device uint* counts [[buffer(2)]],
    uint id [[thread_position_in_grid]],uint lid [[thread_index_in_threadgroup]],
    uint group [[threadgroup_position_in_grid]],uint width [[threads_per_threadgroup]]){
    threadgroup uint prefix[256];
    const uint slot=a.markerSlot,primitiveBytes=a.sourceStride[slot]*a.primitiveVertices;
    bool valid=id<a.rawPrimitives;
    if(!a.directCapture){
        const uint rawBytes=min(*(device const uint*)a.source.counters[slot],a.source.lengths[slot]);
        valid=valid&&id<rawBytes/primitiveBytes;
    }
    if(valid&&a.directCapture&&a.primitiveVertices>1){
        const auto marker=*(device const uint*)(a.source.buffers[slot]+ulong(id)*a.sourceStride[slot]+a.markerOffset);
        valid=(marker&7u)==a.markerValue&&(marker>>3)>=a.primitiveVertices&&id+1>=a.primitiveVertices;
    }else if(valid){
        for(uint v=0;v<a.primitiveVertices;++v){
            const ulong offset=(ulong(id)*a.primitiveVertices+v)*a.sourceStride[slot]+a.markerOffset;
            const uint marker=*(device const uint*)(a.source.buffers[slot]+offset);
            if(a.domainStride?(marker==0||marker>a.domainRecords):marker!=(a.markerValue?a.markerValue:1u)){valid=false;break;}
        }
    }
    prefix[lid]=valid?1u:0u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for(uint step=1;step<width;step*=2){
        const uint add=lid>=step?prefix[lid-step]:0;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        prefix[lid]+=add;
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if(id<a.rawPrimitives)ranks[id]=valid?prefix[lid]-1:0xffffffffu;
    if(lid+1==width)counts[group]=prefix[lid];
}
kernel void scatter_stream_output(constant SOCompaction& a [[buffer(0)]],
    device const uint* ranks [[buffer(1)]],device const uint* counts [[buffer(2)]],
    device const uint* snapshot [[buffer(3)]],
    uint id [[thread_position_in_grid]],uint lid [[thread_index_in_threadgroup]],
    uint group [[threadgroup_position_in_grid]]){
    threadgroup uint prefix,capacity;
    if(lid==0){
        uint base=0,limit=0xffffffffu;
        if(a.packed){
            const uint raw=min(*(device const uint*)a.source.counters[0],a.source.lengths[0]);
            limit=raw/(a.sourceStride[0]*a.primitiveVertices);
        }else for(uint g=0;g<group;++g)base+=counts[g];
        for(uint s=0;s<4;++s)if(a.declaredMask&(1u<<s)){
            const uint bytes=a.destinationStride[s]*a.primitiveVertices,before=snapshot[s];
            if(!(a.boundMask&(1u<<s))||before>a.destination.lengths[s]||!bytes){limit=0;break;}
            limit=min(limit,(a.destination.lengths[s]-before)/bytes);
        }
        prefix=base;capacity=limit;
        if(group+1==a.groupCount){
            const uint written=a.packed?limit:min(base+counts[group],limit);
            for(uint s=0;s<4;++s)if((a.declaredMask&a.boundMask)&(1u<<s))
                *(device uint*)a.destination.counters[s]=snapshot[s]+written*a.primitiveVertices*a.destinationStride[s];
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if(id>=a.rawPrimitives)return;
    const uint rank=a.packed?id:ranks[id];
    if(rank==0xffffffffu||prefix+rank>=capacity)return;
    const uint target=prefix+rank;
    const bool strip=a.directCapture&&a.primitiveVertices>1;
    uint firstVertex=id*a.primitiveVertices;
    bool swapWinding=false;
    if(strip){
        firstVertex=id+1-a.primitiveVertices;
        const uint slot=a.markerSlot;
        const uint marker=*(device const uint*)(a.source.buffers[slot]+ulong(id)*a.sourceStride[slot]+a.markerOffset);
        swapWinding=a.primitiveVertices==3&&(((marker>>3)-3)&1u);
    }
    for(uint s=0;s<4;++s)if((a.declaredMask&a.boundMask)&(1u<<s)){
        for(uint v=0;v<a.primitiveVertices;++v){
            const uint sourceVertex=swapWinding&&v?3-v:v;
            const ulong sourceIndex=ulong(firstVertex)+sourceVertex;
            const uint slot=a.packed?0:s;
            ulong from=a.source.buffers[slot]+sourceIndex*a.sourceStride[slot]+a.sourceOffsets[s];
            if(a.domainStride){
                const uint marker=((device const uint*)a.source.buffers[a.markerSlot])[sourceIndex];
                if(!marker||marker>a.domainRecords)continue;
                from=a.domainPayload+ulong(marker-1)*a.domainStride+a.sourceOffsets[s];
            }
            const ulong to=ulong(snapshot[s])+(ulong(target)*a.primitiveVertices+v)*a.destinationStride[s];
            device const uint* source=(device const uint*)from;
            device uint* dest=(device uint*)(a.destination.buffers[s]+to);
            for(uint k=0;k<a.payloadBytes[s]/4;++k){
                if((a.directCapture||a.domainStride)&&(a.skippedWords[s][k/32]&(1u<<(k%32))))continue;
                dest[k]=source[k];
            }
        }
    }
}
struct SOAssembly {
    uint topology,stripCut,indexed,indexElementBytes;
    uint indirect,reserved;ulong indexOffset,indexLength;
};
static uint read_so_index(device const uchar* indices,constant SOAssembly& a,ulong index) {
    const ulong offset=index*a.indexElementBytes;
    if(!a.indexElementBytes||offset>a.indexLength||a.indexElementBytes>a.indexLength-offset)return 0;
    device const uchar* value=indices+a.indexOffset+offset;
    uint result=uint(value[0])|(uint(value[1])<<8);
    if(a.indexElementBytes==4)result|=(uint(value[2])<<16)|(uint(value[3])<<24);
    return result;
}
static void add_so_needed(device atomic_uint* counters,ulong count) {
    const uint low=uint(count),high=uint(count>>32);
    const uint previous=atomic_fetch_add_explicit(counters,low,memory_order_relaxed);
    atomic_fetch_add_explicit(counters+1,high+uint(previous>0xffffffffu-low),memory_order_relaxed);
}
kernel void count_stream_output_assembly(device atomic_uint* counters [[buffer(0)]],
    device const uchar* indices [[buffer(1)]],device const uint* draw [[buffer(2)]],
    constant SOAssembly& a [[buffer(3)]],uint tid [[thread_position_in_grid]],
    uint width [[threads_per_grid]]) {
    const uint count=draw[0],instances=draw[1];
    const uint v=a.topology==1?1u:a.topology<=3?2u:a.topology<=5?3u:
        a.topology<=11?4u:a.topology<=13?6u:a.topology-32u;
    const bool strip=a.topology==3||a.topology==5||a.topology==11||a.topology==13;
    const uint step=a.topology==13?2u:1u;
    if(!count||!instances)return;
    if(!strip||!a.indexed||!a.stripCut){
        if(tid==0){
            const uint primitives=strip?(count>=v?(count-v)/step+1:0):count/v;
            add_so_needed(counters,ulong(primitives)*instances);
        }
        return;
    }
    const uint restart=a.stripCut==1?0xffffu:0xffffffffu;
    const ulong start=a.indirect!=0?draw[2]:0;
    ulong primitives=0;
    if(step==2){
        // Triangle adjacency strips advance by two vertices. Restart
        // markers reset the parity, so use the exact segment lengths.
        if(tid!=0)return;
        uint segment=0;
        for(ulong pos=0;pos<count;++pos){
            if(read_so_index(indices,a,start+pos)==restart){
                segment=0;continue;
            }
            ++segment;
            if(segment>=v&&((segment-v)&1u)==0)++primitives;
        }
        add_so_needed(counters,primitives*instances);return;
    }
    // Every complete strip primitive ends on a vertex whose preceding
    // v-1 actual index values and own value are not a restart marker.
    for(ulong pos=ulong(tid)+v-1;pos<count;pos+=width){
        bool complete=true;
        for(uint n=0;n<v;++n)
            if(read_so_index(indices,a,start+pos-n)==restart){complete=false;break;}
        if(complete)++primitives;
    }
    add_so_needed(counters,primitives*instances);
}
constant uint maxClipVertices=3+6+8;
static uint clip_statistics_primitive(thread float4* poly,uint vertices,uint planes,
    device const float4* clipDistances,uint clipCount) {
    float4 original[3];
    for(uint v=0;v<vertices;++v){
        if(!all(isfinite(poly[v])))return 0;
        if(clipCount){
            original[v]=poly[v];
            poly[v]=float4(0.0f,0.0f,0.0f,original[v].w);
            poly[v][v]=1.0f;
        }
    }
    uint count=vertices;float4 next[maxClipVertices];
    for(uint p=0;p<planes+clipCount;++p){
        float3 distances=0.0f;
        if(clipCount){
            if(p<planes){
                for(uint v=0;v<vertices;++v)distances[v]=distance_to_clip_plane(original[v],p);
            }else{
                distances=clipDistances[p-planes].xyz;
                if(any((as_type<uint3>(distances)&0x7fffffffu)>0x7f800000u))return 0;
            }
        }
        if(vertices<=2){
            const float da=clipCount?dot(poly[0].xyz,distances):distance_to_clip_plane(poly[0],p);
            if(vertices==1){
                if(da<0.0f)return 0;
                continue;
            }
            const float db=clipCount?dot(poly[1].xyz,distances):distance_to_clip_plane(poly[1],p);
            if(da<0.0f&&db<0.0f)return 0;
            if((da<0.0f)!=(db<0.0f))
                poly[da<0.0f?0:1]=poly[0]+(poly[1]-poly[0])*(da/(da-db));
            continue;
        }
        uint output=0;
        for(uint i=0;i<count;++i){
            const float4 a=poly[(i+count-1)%count],b=poly[i];
            const float da=clipCount?dot(a.xyz,distances):distance_to_clip_plane(a,p);
            const float db=clipCount?dot(b.xyz,distances):distance_to_clip_plane(b,p);
            const bool ia=da>=0.0f,ib=db>=0.0f;
            if(ia!=ib&&da!=0.0f&&db!=0.0f){
                if(output>=maxClipVertices)return 0;
                next[output++]=a+(b-a)*(da/(da-db));
            }
            if(ib){
                if(output>=maxClipVertices)return 0;
                next[output++]=b;
            }
        }
        if(output<3)return 0;
        count=output;
        for(uint i=0;i<count;++i)poly[i]=next[i];
    }
    if(vertices==1)return poly[0].w>0.0f?1u:0u;
    if(vertices==2)return poly[0].w>0.0f||poly[1].w>0.0f?1u:0u;
    return count-2;
}
kernel void clip_pipeline_statistics(device atomic_uint* counters [[buffer(0)]],
    device const float4* positions [[buffer(1)]],constant ClipStatisticsArgs& args [[buffer(2)]],
    device const uint* indices [[buffer(3)]],uint2 id [[thread_position_in_grid]]) {
    if(id.x>=args.primitives||id.y>=args.instances)return;
    const uint primitive=id.x;
    const uint planes=args.depthClip!=0?6u:4u;
    uint vertices=0,first=0;
    float4 poly[maxClipVertices];
    device const float4* clipDistances=positions;
    if(args.indexed==2||args.indexed==3){
        if(id.y>=indices[0]||!args.meshStride)return;
        device const uchar* record=(device const uchar*)positions+ulong(id.y)*args.meshStride;
        if(args.clipCount)clipDistances=(device const float4*)(record+args.meshStride)-args.clipCount;
        device const uint* header=(device const uint*)record;
        const uint vertexCount=header[0],primitiveCount=header[1];
        if(vertexCount>args.vertices||primitiveCount>args.primitives||primitive>=primitiveCount)return;
        vertices=args.topology;
        if(!vertices||vertices>3)return;
        device const float4* meshPositions=(device const float4*)(record+16);
        device const uint* meshIndices=(device const uint*)(meshPositions+args.vertices);
        const uint primitiveWords=args.indexed==3?4u:3u;
        device const uint* primitiveData=meshIndices+ulong(primitive)*primitiveWords;
        if(args.indexed==3&&primitiveData[3])return;
        add_statistic_u64(counters,5,1);
        for(uint v=0;v<vertices;++v){
            const uint local=primitiveData[v];
            if(local>=vertexCount)return;
            poly[v]=meshPositions[local];
        }
    }else{
        const uint base=id.y*args.vertices;
        uint step=1;
        switch(args.topology){
        case 1:vertices=1;first=primitive;break;
        case 2:vertices=2;first=primitive*2;break;
        case 3:vertices=2;first=primitive;break;
        case 4:vertices=3;first=primitive*3;break;
        case 5:vertices=3;first=primitive;break;
        case 6:vertices=3;first=primitive+1;break;
        case 10:vertices=2;first=primitive*4+1;break;
        case 11:vertices=2;first=primitive+1;break;
        case 12:vertices=3;first=primitive*6;step=2;break;
        case 13:vertices=3;first=primitive*2;step=2;break;
        default:return;
        }
        add_statistic_u64(counters,5,1);
        for(uint v=0;v<vertices;++v){
            const uint local=args.indexed?indices[ulong(primitive)*3+v]:(args.topology==6&&v==2?0:first+v*step);
            if(local>=args.vertices)return;
            poly[v]=positions[base+local];
        }
    }
    add_statistic_u64(counters,6,clip_statistics_primitive(poly,vertices,planes,clipDistances,args.clipCount));
}
)metal";
id<MTLComputePipelineState> newQueryUtility(id<MTLDevice> device,NSString *name)
{
    NSError *error = nil;
    auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:clockSource]
        options:nil error:&error];
    if (!library) return nil;
    auto function = [library newFunctionWithName:name];
    auto pipeline = function ? [device newComputePipelineStateWithFunction:function error:&error] : nil;
    [function release];
    [library release];
    return pipeline;
}
id<MTLComputePipelineState> newVisibilityAccumulator(id<MTLDevice> device)
{
    auto library=asb::newNativeUtilityLibrary(device);
    if(!library)return nil;
    auto function=[library newFunctionWithName:@"resolveVisibilityQuery"];
    NSError *error=nil;
    auto pipeline=function?[device newComputePipelineStateWithFunction:function error:&error]:nil;
    [function release];[library release];return pipeline;
}
}
namespace asb {
bool NativeQueryHeap::accepts(std::uint32_t queryType) const noexcept
{
    return (type == 0 && queryType <= 1) || ((type == 1 || type == 5) && queryType == 2) ||
        (type==2&&queryType==3)||(type==7&&queryType==10)||
        (type==3&&queryType>=4&&queryType<=7) ||
        (type==VideoDecodeStatisticsHeap&&queryType==VideoDecodeStatisticsQuery);
}

std::shared_ptr<NativeQueryHeap> newQueryHeap(const MetalDevice &owner, std::uint32_t type, std::uint32_t count)
{
    auto device=owner.native();
    if (!device || !count) return nullptr;
    auto heap = std::make_shared<NativeQueryHeap>();
    heap->type = type; heap->count = count;
    if (type == 0) {
        const auto bytes = std::uint64_t(count) * sizeof(std::uint64_t);
        if (bytes > device.maxBufferLength) return nullptr;
        heap->visibility = owner.newBuffer(bytes,MTLResourceStorageModePrivate |
            MTLResourceHazardTrackingModeTracked,heap->memory);
        heap->visibilityAccumulator=newVisibilityAccumulator(device);
        heap->visibilityNormalize=newQueryUtility(device,@"normalize_binary_visibility");
        if (!heap->visibility||!heap->visibilityAccumulator||!heap->visibilityNormalize) return nullptr;
    } else if (type == 1 || type == 5) {
        if(![device supportsFamily:MTLGPUFamilyMetal4]||!nativeClockFrequency(device)||
            [device sizeOfCounterHeapEntry:MTL4CounterHeapTypeTimestamp]!=sizeof(MTL4TimestampHeapEntry))return nullptr;
        if(!owner.reserveMemory(std::uint64_t(count)*sizeof(MTL4TimestampHeapEntry),heap->memory))return nullptr;
        auto createNativeHeap=[&](std::uint32_t entries){
            auto descriptor=[MTL4CounterHeapDescriptor new];
            descriptor.type=MTL4CounterHeapTypeTimestamp;descriptor.count=entries;
            NSError *error=nil;
            auto native=[device newCounterHeapWithDescriptor:descriptor error:&error];
            [descriptor release];
            if(native&&native.count!=entries){[native release];return (id<MTL4CounterHeap>)nil;}
            return native;
        };
        auto entries=count;
        id<MTL4CounterHeap> native=nil;
        while(entries&&!(native=createNativeHeap(entries)))entries/=2;
        if(!native)return nullptr;
        heap->timestampChunkEntries=entries;
        for(std::uint32_t remaining=count;;){
            const auto used=std::min(remaining,entries);
            if(!native)return nullptr;
            [native invalidateCounterRange:NSMakeRange(0,used)];
            try{heap->timestamps.push_back(native);}
            catch(...){[native release];throw;}
            remaining-=used;
            if(!remaining)break;
            native=createNativeHeap(std::min(remaining,entries));
        }
    } else if(type==2||type==7){
        const auto bytes=std::uint64_t(count)*PipelineStatisticsFields*8;
        if(bytes>device.maxBufferLength)return nullptr;
        heap->statistics=owner.newBuffer(bytes,MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked,heap->memory);
        heap->statisticsAccumulator=newQueryUtility(device,@"accumulate_pipeline_statistics");
        heap->statisticsResolver=newQueryUtility(device,@"resolve_pipeline_statistics");
        heap->statisticsClipper=newQueryUtility(device,@"clip_pipeline_statistics");
        if(!heap->statistics||!heap->statisticsAccumulator||!heap->statisticsResolver||!heap->statisticsClipper)return nullptr;
    } else if(type==3){
        const auto bytes=std::uint64_t(count)*16;
        if(bytes>device.maxBufferLength)return nullptr;
        heap->streamOutput=owner.newBuffer(bytes,MTLResourceStorageModePrivate|
            MTLResourceHazardTrackingModeTracked,heap->memory);
        heap->streamOutputAccumulator=newQueryUtility(device,@"accumulate_stream_output");
        heap->streamOutputAssembler=newQueryUtility(device,@"count_stream_output_assembly");
        if(!heap->streamOutput||!heap->streamOutputAccumulator||!heap->streamOutputAssembler)return nullptr;
    } else if(type==VideoDecodeStatisticsHeap){
        const auto bytes=std::uint64_t(count)*sizeof(VideoDecodeStatistics);
        if(bytes>device.maxBufferLength)return nullptr;
        heap->videoDecode=owner.newBuffer(bytes,MTLResourceStorageModePrivate|
            MTLResourceHazardTrackingModeTracked,heap->memory);
        if(!heap->videoDecode)return nullptr;
    } else {
        return nullptr;
    }
    return heap;
}

bool resetVisibilityCounter(id<MTLCommandBuffer> submission,id<MTLBuffer> buffer,NSUInteger offset,id<MTLFence> fence,bool wait)
{
    if(!buffer||offset>buffer.length||8u>buffer.length-offset)return false;
    auto encoder = [submission blitCommandEncoder];
    if (!encoder) return false;
    if (wait) [encoder waitForFence:fence];
    [encoder fillBuffer:buffer range:NSMakeRange(offset,8) value:0];
    [encoder updateFence:fence];
    [encoder endEncoding];
    return true;
}

bool resetVisibility(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,std::uint32_t index,
    id<MTLFence> fence,bool wait)
{
    return index<heap.count&&resetVisibilityCounter(submission,heap.visibility,std::uint64_t(index)*8,fence,wait);
}

bool accumulateVisibility(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,std::uint32_t index,
    id<MTLBuffer> samples,id<MTLFence> fence,bool wait,std::uint32_t sampleWeight)
{
    if(!heap.visibility||!heap.visibilityAccumulator||!samples||index>=heap.count||!sampleWeight||sampleWeight>projectedRasterSamples)return false;
    const std::uint64_t address=heap.visibility.gpuAddress+std::uint64_t(index)*8;
    std::uint64_t slices[2+projectedRasterSamples]={address,address};
    std::fill_n(slices+2,sampleWeight,samples.gpuAddress);
    const std::uint16_t range[2]={1,static_cast<std::uint16_t>(2+sampleWeight)};
    const std::uint32_t one=1;
    auto encoder=[submission computeCommandEncoder];
    if(!encoder)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder setComputePipelineState:heap.visibilityAccumulator];
    [encoder useResource:heap.visibility usage:MTLResourceUsageRead|MTLResourceUsageWrite];
    [encoder useResource:samples usage:MTLResourceUsageRead];
    [encoder setBytes:&one length:sizeof(one) atIndex:3];
    [encoder setBytes:slices length:(2+sampleWeight)*sizeof(slices[0]) atIndex:4];
    [encoder setBytes:range length:sizeof(range) atIndex:5];
    [encoder dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool resolveVisibility(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,std::uint32_t type,
    std::uint32_t first,std::uint32_t count,id<MTLBuffer> destination,NSUInteger offset,id<MTLFence> fence,bool wait)
{
    if(!heap.visibility||!destination||type>1||first>heap.count||count>heap.count-first||
        offset>destination.length||std::uint64_t(count)*8>destination.length-offset)return false;
    if(!count)return true;
    if(type==0)return encodeBufferCopy(submission,heap.visibility,std::uint64_t(first)*8,
        destination,offset,std::uint64_t(count)*8,fence,wait);
    auto encoder=[submission computeCommandEncoder];
    if(!encoder||!heap.visibilityNormalize)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder setComputePipelineState:heap.visibilityNormalize];
    [encoder setBuffer:heap.visibility offset:std::uint64_t(first)*8 atIndex:0];
    [encoder setBuffer:destination offset:offset atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(count,1,1) threadsPerThreadgroup:
        MTLSizeMake(std::min<NSUInteger>(64,heap.visibilityNormalize.maxTotalThreadsPerThreadgroup),1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool resetStatistics(id<MTLCommandBuffer> submission,id<MTLBuffer> buffer,NSUInteger offset,id<MTLFence> fence,bool wait)
{
    constexpr auto bytes=PipelineStatisticsFields*8u;
    if(!buffer||offset>buffer.length||bytes>buffer.length-offset)return false;
    auto encoder=[submission blitCommandEncoder];if(!encoder)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder fillBuffer:buffer range:NSMakeRange(offset,bytes) value:0];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool accumulateStatistics(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,std::uint32_t index,
    id<MTLBuffer> sample,id<MTLFence> fence,bool wait,GeometryStatisticsMode geometry)
{
    if(!heap.statistics||!heap.statisticsAccumulator||index>=heap.count||!sample||
        sample.length<(geometry!=GeometryStatisticsMode::None?QueryCaptureHeaderOffset:PipelineStatisticsFields*8))return false;
    auto encoder=[submission computeCommandEncoder];if(!encoder)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder setComputePipelineState:heap.statisticsAccumulator];
    [encoder setBuffer:sample offset:0 atIndex:0];
    [encoder setBuffer:heap.statistics offset:std::uint64_t(index)*PipelineStatisticsFields*8 atIndex:1];
    [encoder setBytes:&geometry length:sizeof(geometry) atIndex:2];
    [encoder dispatchThreads:MTLSizeMake(PipelineStatisticsFields,1,1)
        threadsPerThreadgroup:MTLSizeMake(PipelineStatisticsFields,1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool resolveStatistics(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,std::uint32_t type,
    std::uint32_t first,std::uint32_t count,id<MTLBuffer> destination,NSUInteger offset,id<MTLFence> fence,bool wait)
{
    const std::uint32_t fields=type==10?PipelineStatisticsFields:LegacyPipelineStatisticsFields;
    const auto entries=std::uint64_t(fields)*count;
    if(!heap.statistics||!heap.statisticsResolver||!destination||!heap.accepts(type)||
        first>heap.count||count>heap.count-first||offset>destination.length||entries*8>destination.length-offset)return false;
    if(!count)return true;
    auto encoder=[submission computeCommandEncoder];if(!encoder)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder setComputePipelineState:heap.statisticsResolver];
    [encoder setBuffer:heap.statistics offset:std::uint64_t(first)*PipelineStatisticsFields*8 atIndex:0];
    [encoder setBuffer:destination offset:offset atIndex:1];
    [encoder setBytes:&fields length:sizeof(fields) atIndex:2];
    [encoder dispatchThreads:MTLSizeMake(entries,1,1)
        threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64,heap.statisticsResolver.maxTotalThreadsPerThreadgroup),1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool resetStreamOutput(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,std::uint32_t index,
    id<MTLFence> fence,bool wait)
{
    if(!heap.streamOutput||index>=heap.count)return false;
    auto encoder=[submission blitCommandEncoder];if(!encoder)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder fillBuffer:heap.streamOutput range:NSMakeRange(std::uint64_t(index)*16,16) value:0];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool resetStreamOutputScratch(id<MTLCommandBuffer> submission,id<MTLBuffer> scratch,id<MTLFence> fence,bool wait)
{
    // Includes the GS invocation counter and all four native emission
    // counters. No application-visible query memory is used as scratch.
    if(!scratch||scratch.length<QueryCaptureHeaderOffset)return false;
    auto encoder=[submission blitCommandEncoder];if(!encoder)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder fillBuffer:scratch range:NSMakeRange(0,std::min<std::uint64_t>(scratch.length,QueryCaptureDataOffset)) value:0];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

id<MTLComputePipelineState> newStreamOutputCapacityPipeline(id<MTLDevice> device)
{
    return newQueryUtility(device,@"constrain_stream_output_capacity");
}
bool initializeStreamOutputCapture(id<MTLCommandBuffer> submission,id<MTLBuffer> scratch,std::uint32_t records,
    std::uint32_t stride,std::uint32_t instances,id<MTLFence> fence,bool wait,id<MTLBuffer> indirect,NSUInteger offset)
{
    const auto bytes=std::uint64_t(records)*stride;
    if(!scratch||stride<4||(stride&3)||bytes>UINT32_MAX-QueryCaptureDataOffset||
        QueryCaptureDataOffset+bytes>scratch.length||(instances&&records%instances))return false;
    const std::uint32_t header[4]={instances?records/instances:0,records,stride,instances};
    if(indirect&&(offset>indirect.length||sizeof(header)>indirect.length-offset))return false;
    auto buffer=indirect?[indirect retain]:[scratch.device newBufferWithBytes:header length:sizeof(header) options:MTLResourceStorageModeShared];
    if(!buffer)return false;
    auto encoder=[submission blitCommandEncoder];
    if(!encoder){[buffer release];return false;}
    if(wait)[encoder waitForFence:fence];
    [encoder copyFromBuffer:buffer sourceOffset:indirect?offset:0 toBuffer:scratch destinationOffset:QueryCaptureHeaderOffset size:sizeof(header)];
    if(bytes)[encoder fillBuffer:scratch range:NSMakeRange(QueryCaptureDataOffset,bytes) value:0];
    [encoder updateFence:fence];[encoder endEncoding];[buffer release];
    return true;
}

id<MTLComputePipelineState> newStreamOutputCompactionPipeline(id<MTLDevice> device,bool scatter)
{
    return newQueryUtility(device,scatter?@"scatter_stream_output":@"scan_stream_output");
}
bool compactStreamOutput(id<MTLCommandBuffer> submission,id<MTLComputePipelineState> scan,id<MTLComputePipelineState> scatter,
    StreamOutputCompaction args,id<MTLBuffer> snapshot,const std::vector<id<MTLResource>> &resources,id<MTLFence> fence)
{
    static_assert(sizeof(StreamOutputCompaction)==352);
    if(!scan||!scatter||!snapshot||snapshot.length<16||!args.rawPrimitives||!args.primitiveVertices||args.markerSlot>=4)return false;
    auto device=submission.commandQueue.device;
    const auto available=std::min<NSUInteger>({256,scan.maxTotalThreadsPerThreadgroup,scatter.maxTotalThreadsPerThreadgroup});
    NSUInteger width=1;
    while(width*2<=available)width*=2;
    args.groupCount=static_cast<std::uint32_t>((std::uint64_t(args.rawPrimitives)+width-1)/width);
    if(!args.packed&&std::uint64_t(args.rawPrimitives)*4>device.maxBufferLength)return false;
    auto ranks=args.packed?[snapshot retain]:[device newBufferWithLength:std::uint64_t(args.rawPrimitives)*4 options:MTLResourceStorageModePrivate];
    auto counts=args.packed?[snapshot retain]:[device newBufferWithLength:std::uint64_t(args.groupCount)*4 options:MTLResourceStorageModePrivate];
    if(!ranks||!counts){[ranks release];[counts release];return false;}
    bool ok=true;
    for(bool copy:{false,true}){
        if(args.packed&&!copy)continue;
        auto encoder=[submission computeCommandEncoder];
        if(!encoder){ok=false;break;}
        [encoder waitForFence:fence];
        encoder.label=copy?@"D3D12 stream-output compact scatter":@"D3D12 stream-output prefix scan";
        [encoder setComputePipelineState:copy?scatter:scan];
        if(!resources.empty())[encoder useResources:resources.data() count:resources.size()
            usage:copy?MTLResourceUsageRead|MTLResourceUsageWrite:MTLResourceUsageRead];
        [encoder setBytes:&args length:sizeof(args) atIndex:0];
        [encoder setBuffer:ranks offset:0 atIndex:1];
        [encoder setBuffer:counts offset:0 atIndex:2];
        if(copy)[encoder setBuffer:snapshot offset:0 atIndex:3];
        [encoder dispatchThreadgroups:MTLSizeMake(args.groupCount,1,1) threadsPerThreadgroup:MTLSizeMake(width,1,1)];
        [encoder updateFence:fence];[encoder endEncoding];
    }
    [ranks release];[counts release];return ok;
}

bool constrainStreamOutputCapacity(id<MTLCommandBuffer> submission,id<MTLComputePipelineState> pipeline,
    const StreamOutputArguments &arguments,const StreamOutputCapacity &layout,id<MTLBuffer> snapshot,
    id<MTLBuffer> destination,id<MTLFence> fence)
{
    if(!pipeline||!snapshot||snapshot.length<16||!destination||destination.length<sizeof(arguments))return false;
    auto encoder=[submission computeCommandEncoder];if(!encoder)return false;
    encoder.label=@"D3D12 stream-output capacity calculation";
    [encoder waitForFence:fence];
    [encoder setComputePipelineState:pipeline];
    [encoder setBytes:&arguments length:sizeof(arguments) atIndex:0];
    [encoder setBytes:&layout length:sizeof(layout) atIndex:1];
    [encoder setBuffer:snapshot offset:0 atIndex:2];
    [encoder setBuffer:destination offset:0 atIndex:3];
    [encoder dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool countStreamOutputAssembly(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,id<MTLBuffer> scratch,
    const StreamOutputAssembly &args,id<MTLBuffer> indices,id<MTLBuffer> indirectDraw,NSUInteger indirectOffset,
    const std::uint32_t *directDraw,id<MTLFence> fence,bool wait)
{
    static_assert(sizeof(StreamOutputAssembly)==40);
    if(!heap.streamOutputAssembler||!scratch||scratch.length<QueryCaptureHeaderOffset||
        !((args.topology>=1&&args.topology<=5)||(args.topology>=10&&args.topology<=13)||(args.topology>=33&&args.topology<=64))||
        args.stripCut>2||args.indexed>1||args.indirect>1||
        (args.indexElementBytes&&args.indexElementBytes!=2&&args.indexElementBytes!=4)||
        (args.indexLength&&(!indices||args.indexOffset>indices.length||args.indexLength>indices.length-args.indexOffset))||
        (args.indirect?(!indirectDraw||indirectOffset>indirectDraw.length||
            20>indirectDraw.length-indirectOffset):!directDraw))return false;
    auto encoder=[submission computeCommandEncoder];if(!encoder)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder setComputePipelineState:heap.streamOutputAssembler];
    [encoder setBuffer:scratch offset:QueryStreamOutputOffset atIndex:0];
    [encoder setBuffer:indices?indices:scratch offset:0 atIndex:1];
    if(args.indirect)[encoder setBuffer:indirectDraw offset:indirectOffset atIndex:2];
    else [encoder setBytes:directDraw length:5*sizeof(std::uint32_t) atIndex:2];
    [encoder setBytes:&args length:sizeof(args) atIndex:3];
    const auto threads=std::min<NSUInteger>(64,heap.streamOutputAssembler.maxTotalThreadsPerThreadgroup);
    [encoder dispatchThreads:MTLSizeMake(threads,1,1) threadsPerThreadgroup:MTLSizeMake(threads,1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool accumulateStreamOutput(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,std::uint32_t index,
    id<MTLBuffer> scratch,id<MTLBuffer> snapshot,const StreamOutputAccounting &args,
    const std::vector<id<MTLResource>> &counters,id<MTLFence> fence,bool wait)
{
    static_assert(sizeof(StreamOutputAccounting)==64);
    if(!heap.streamOutput||!heap.streamOutputAccumulator||index>=heap.count||!scratch||
        scratch.length<QueryCaptureHeaderOffset||!snapshot||snapshot.length<16||args.stream>3||!args.primitiveCopies)return false;
    if(!args.declarationMask)return true;
    auto encoder=[submission computeCommandEncoder];if(!encoder)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder setComputePipelineState:heap.streamOutputAccumulator];
    if(!counters.empty())[encoder useResources:counters.data() count:counters.size() usage:MTLResourceUsageRead];
    [encoder setBuffer:scratch offset:QueryStreamOutputOffset atIndex:0];
    [encoder setBuffer:snapshot offset:0 atIndex:1];
    [encoder setBuffer:heap.streamOutput offset:std::uint64_t(index)*16 atIndex:2];
    [encoder setBytes:&args length:sizeof(args) atIndex:3];
    [encoder dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool resolveStreamOutput(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,std::uint32_t first,
    std::uint32_t count,id<MTLBuffer> destination,NSUInteger offset,id<MTLFence> fence,bool wait)
{
    if(!heap.streamOutput||!destination||first>heap.count||count>heap.count-first||offset>destination.length||
        std::uint64_t(count)*16>destination.length-offset)return false;
    return !count||encodeBufferCopy(submission,heap.streamOutput,std::uint64_t(first)*16,
        destination,offset,std::uint64_t(count)*16,fence,wait);
}

namespace {
std::uint32_t graphicsPrimitives(std::uint32_t topology,std::uint32_t count)
{
    switch(topology){
    case 1:return count;
    case 2:return count/2;
    case 3:return count>1?count-1:0;
    case 4:return count/3;
    case 5:case 6:return count>2?count-2:0;
    case 10:return count/4;
    case 11:return count>=4?count-3:0;
    case 12:return count/6;
    case 13:return count>=6?(count-4)/2:0;
    default:return topology>=33&&topology<=64?count/(topology-32):0;
    }
}
}

std::uint32_t graphicsInputPrimitiveCount(const GraphicsStatisticsDraw &draw)
{
    return draw.indexed?draw.indexedPrimitiveCount:graphicsPrimitives(draw.topology,draw.vertices);
}

bool prepareIndexedGraphicsStatistics(GraphicsStatisticsDraw &draw,const void *data,std::size_t bytes,
    std::uint32_t elementBytes,std::uint32_t stripCut,bool capturePositions)
{
    const bool ordinary=draw.topology>=1&&draw.topology<=6;
    const bool adjacency=draw.topology>=10&&draw.topology<=13;
    const bool patches=draw.topology>=33&&draw.topology<=64;
    if(!draw.vertices||!draw.instances||(!ordinary&&!adjacency&&!patches)||
        (elementBytes!=2&&elementBytes!=4)||(bytes&&!data)||bytes%elementBytes||stripCut>2)return false;
    const auto count=draw.vertices;
    const auto *source=static_cast<const std::byte *>(data);
    const bool strip=draw.topology==3||draw.topology==5||draw.topology==6||draw.topology==11||draw.topology==13;
    const auto cut=stripCut==1?0xffffu:0xffffffffu;
    const auto read=[&](std::uint32_t index){
        std::uint32_t value=0;
        if(index<bytes/elementBytes)std::memcpy(&value,source+std::size_t(index)*elementBytes,elementBytes);
        return value;
    };
    if(!capturePositions||patches){
        draw.indexed=true;draw.indexedPrimitiveCount=0;draw.vertices=count;
        if(!stripCut){draw.indexedPrimitiveCount=graphicsPrimitives(draw.topology,count);return true;}
        std::uint32_t segment=0;
        for(std::uint32_t i=0;i<count;++i){
            if(read(i)==cut){draw.indexedPrimitiveCount+=graphicsPrimitives(draw.topology,segment);segment=0;--draw.vertices;}
            else ++segment;
        }
        draw.indexedPrimitiveCount+=graphicsPrimitives(draw.topology,segment);return true;
    }
    std::vector<std::uint32_t> keys;
    keys.reserve(count);
    for(std::uint32_t i=0;i<count;++i){
        const auto value=read(i);
        if(stripCut&&value==cut)continue;
        keys.push_back(value);
    }
    draw.vertices=static_cast<std::uint32_t>(keys.size());
    std::sort(keys.begin(),keys.end());
    keys.erase(std::unique(keys.begin(),keys.end()),keys.end());
    draw.indexed=true;
    draw.captureVertices=static_cast<std::uint32_t>(keys.size());
    draw.captureStart=keys.empty()?0:keys.front();
    const bool contiguous=keys.empty()||(keys.front()!=UINT32_MAX&&
        std::uint64_t(keys.back())-keys.front()+1==keys.size());
    if(!contiguous)draw.captureStart=UINT32_MAX;
    const auto ordinal=[&](std::uint32_t value){
        return contiguous?value-draw.captureStart:
            static_cast<std::uint32_t>(std::lower_bound(keys.begin(),keys.end(),value)-keys.begin());
    };
    const auto vertices=draw.topology==1?1u:draw.topology<=3?2u:3u;
    const bool lineAdjacency=adjacency&&draw.topology<=11;
    const auto assemblyVertices=adjacency?(lineAdjacency?4u:6u):vertices;
    const auto primitiveStep=strip?(draw.topology==13?2u:1u):assemblyVertices;
    std::uint32_t segment=0,first=0,previous=0,older=0;
    for(std::uint32_t i=0;i<count;++i){
        const auto value=read(i);
        if(stripCut&&value==cut){segment=0;continue;}
        const auto index=ordinal(value);
        if(!segment)first=index;
        ++segment;
        if(segment>=assemblyVertices&&(segment-assemblyVertices)%primitiveStep==0){
            if(adjacency){
                const auto start=i-(assemblyVertices-1);
                const auto last=ordinal(read(start+(lineAdjacency?2u:4u)));
                draw.primitiveIndices.insert(draw.primitiveIndices.end(),{
                    ordinal(read(start+(lineAdjacency?1u:0u))),ordinal(read(start+2)),last});
            }else if(draw.topology==1)draw.primitiveIndices.insert(draw.primitiveIndices.end(),{index,index,index});
            else if(vertices==2)draw.primitiveIndices.insert(draw.primitiveIndices.end(),{previous,index,index});
            else draw.primitiveIndices.insert(draw.primitiveIndices.end(),{draw.topology==6?first:older,previous,index});
        }
        older=previous;previous=index;
    }
    if(!contiguous)draw.lookup=std::move(keys);
    draw.indexedPrimitiveCount=static_cast<std::uint32_t>(draw.primitiveIndices.size()/3);
    return true;
}

bool graphicsStatisticsSize(const GraphicsStatisticsDraw &draw,std::uint64_t &bytes)
{
    bytes=0;
    const bool supported=(draw.topology>=1&&draw.topology<=6)||(draw.topology>=10&&draw.topology<=13);
    if(!supported||(!draw.indexed&&!draw.vertices)||!draw.instances)return false;
    const auto entries=std::uint64_t(draw.indexed?draw.captureVertices:draw.vertices)*draw.instances;
    if(entries>(UINT32_MAX-QueryCaptureDataOffset)/16)return false;
    bytes=QueryCaptureDataOffset+entries*16;
    if(!draw.lookup.empty()){
        const auto lookupBytes=(std::uint64_t(draw.lookup.size())+3)*4;
        if(lookupBytes>UINT32_MAX-bytes)return false;
        bytes+=lookupBytes;
    }
    return true;
}

bool initializeGraphicsStatistics(id<MTLCommandBuffer> submission,id<MTLBuffer> scratch,
    const GraphicsStatisticsDraw &draw,id<MTLFence> fence,bool wait)
{
    std::uint64_t bytes=0;if(!scratch||!graphicsStatisticsSize(draw,bytes)||scratch.length<bytes)return false;
    struct Initial {
        std::uint64_t counters[PipelineStatisticsFields];
        std::uint64_t streamPrimitives[QueryStreamOutputFields];
        std::uint32_t vertexStart,vertexCount,instanceStart,instanceCount;
        std::uint32_t sink[4];
    } initial{};
    static_assert(sizeof(Initial)==QueryCaptureDataOffset);
    initial.counters[0]=std::uint64_t(draw.vertices)*draw.instances;
    initial.counters[1]=std::uint64_t(graphicsInputPrimitiveCount(draw))*draw.instances;
    // HLSL SV_VertexID and SV_InstanceID exclude the API's start/base
    // locations (Microsoft Extended Command Information specification).
    // For non-indexed draws their local range begins at zero even when
    // input assembly fetches from a nonzero start.
    initial.vertexStart=draw.indexed?draw.captureStart:0;
    initial.vertexCount=draw.indexed?draw.captureVertices:draw.vertices;
    initial.instanceStart=0;initial.instanceCount=draw.instances;
    auto source=[scratch.device newBufferWithBytes:&initial length:sizeof(initial) options:MTLResourceStorageModeShared];
    if(!source)return false;
    const auto ok=encodeBufferCopy(submission,source,0,scratch,0,sizeof(initial),fence,wait);
    [source release];
    if(!ok||!draw.indexed)return ok;
    const auto positionBytes=std::uint64_t(draw.captureVertices)*draw.instances*16;
    if(!positionBytes)return true;
    auto encoder=[submission blitCommandEncoder];
    if(!encoder)return false;
    [encoder waitForFence:fence];
    [encoder fillBuffer:scratch range:NSMakeRange(QueryCaptureDataOffset,positionBytes) value:0xff];
    if(!draw.lookup.empty()){
        const auto keyBytes=draw.lookup.size()*sizeof(std::uint32_t);
        auto keys=[scratch.device newBufferWithBytes:draw.lookup.data() length:keyBytes options:MTLResourceStorageModeShared];
        if(!keys){[encoder endEncoding];return false;}
        [encoder copyFromBuffer:keys sourceOffset:0 toBuffer:scratch destinationOffset:QueryCaptureDataOffset+positionBytes size:keyBytes];
        [keys release];
    }
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool clipGraphicsStatistics(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,id<MTLBuffer> scratch,
    const GraphicsStatisticsDraw &draw,id<MTLFence> fence,bool wait)
{
    std::uint64_t bytes=0;
    if(!scratch||!heap.statisticsClipper||!graphicsStatisticsSize(draw,bytes)||scratch.length<bytes)return false;
    const auto primitives=graphicsInputPrimitiveCount(draw);
    if(!primitives)return true;
    const std::uint32_t args[]={draw.indexed?draw.captureVertices:draw.vertices,primitives,draw.instances,
        draw.topology,draw.depthClip,draw.indexed?1u:0u,0u,0u};
    id<MTLBuffer> indices=nil;
    if(draw.indexed){
        const auto indexBytes=std::uint64_t(draw.primitiveIndices.size())*sizeof(std::uint32_t);
        if(indexBytes>scratch.device.maxBufferLength)return false;
        indices=[scratch.device newBufferWithBytes:draw.primitiveIndices.data() length:indexBytes options:MTLResourceStorageModeShared];
        if(!indices)return false;
    }
    auto encoder=[submission computeCommandEncoder];if(!encoder){[indices release];return false;}
    if(wait)[encoder waitForFence:fence];
    [encoder setComputePipelineState:heap.statisticsClipper];
    [encoder setBuffer:scratch offset:0 atIndex:0];
    [encoder setBuffer:scratch offset:QueryCaptureDataOffset atIndex:1];
    [encoder setBytes:args length:sizeof(args) atIndex:2];
    if(indices)[encoder setBuffer:indices offset:0 atIndex:3];
    else{const std::uint32_t empty=0;[encoder setBytes:&empty length:sizeof(empty) atIndex:3];}
    [indices release];
    [encoder dispatchThreads:MTLSizeMake(primitives,draw.instances,1)
        threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64,heap.statisticsClipper.maxTotalThreadsPerThreadgroup),1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}


bool meshStatisticsSize(const MeshStatisticsDraw &draw,std::uint64_t &bytes,std::uint32_t &stride)
{
    bytes=0;stride=0;
    if(draw.vertices>256u||draw.primitives>256u||!draw.primitiveVertices||draw.primitiveVertices>3u)return false;
    const bool geometry=draw.geometryStream!=UINT32_MAX;
    if(geometry){
        if(draw.geometryStream>=4||draw.vertices!=3||draw.primitives!=1||draw.capturesCull||
            draw.clipCount>QueryGeometryMaxClipDistances)return false;
    }else if(draw.clipCount)return false;
    const auto row=geometry?queryGeometryRecordStride(draw.clipCount):(std::uint64_t(QueryMeshRecordHeaderBytes)+
        std::uint64_t(draw.vertices)*QueryMeshVertexBytes+std::uint64_t(draw.primitives)*
        (draw.capturesCull?QueryMeshCullPrimitiveBytes:QueryMeshPrimitiveBytes)+15)&~UINT64_C(15);
    if(!row||row>UINT32_MAX||draw.groups>(UINT32_MAX-QueryCaptureDataOffset)/row)return false;
    stride=static_cast<std::uint32_t>(row);
    bytes=QueryCaptureDataOffset+std::uint64_t(draw.groups)*row;
    return true;
}

bool initializeMeshStatistics(id<MTLCommandBuffer> submission,id<MTLBuffer> scratch,
    const MeshStatisticsDraw &draw,id<MTLFence> fence,bool wait)
{
    std::uint64_t bytes=0;std::uint32_t stride=0;
    if(!scratch||!meshStatisticsSize(draw,bytes,stride)||bytes>scratch.length)return false;
    struct Initial {
        std::uint64_t counters[PipelineStatisticsFields+QueryStreamOutputFields];
        std::uint32_t groupCount,capacity,vertices,primitives,sink[4];
    } initial{};
    static_assert(sizeof(Initial)==QueryCaptureDataOffset);
    initial.capacity=draw.groups;
    if(draw.geometryStream!=UINT32_MAX){
        initial.vertices=draw.geometryStream;initial.primitives=0;
        initial.counters[0]=draw.iaVertices;initial.counters[1]=draw.iaPrimitives;
    }else{initial.vertices=draw.vertices;initial.primitives=draw.primitives;}
    auto source=[scratch.device newBufferWithBytes:&initial length:sizeof(initial) options:MTLResourceStorageModeShared];
    if(!source)return false;
    if(draw.capturesCull&&bytes>QueryCaptureDataOffset){
        auto encoder=[submission blitCommandEncoder];
        if(!encoder){[source release];return false;}
        if(wait)[encoder waitForFence:fence];
        [encoder copyFromBuffer:source sourceOffset:0 toBuffer:scratch destinationOffset:0 size:sizeof(initial)];
        [encoder fillBuffer:scratch range:NSMakeRange(QueryCaptureDataOffset,bytes-QueryCaptureDataOffset) value:0];
        [encoder updateFence:fence];[encoder endEncoding];[source release];return true;
    }
    const auto ok=encodeBufferCopy(submission,source,0,scratch,0,sizeof(initial),fence,wait);
    [source release];return ok;
}

bool clipMeshStatistics(id<MTLCommandBuffer> submission,const NativeQueryHeap &heap,id<MTLBuffer> scratch,
    const MeshStatisticsDraw &draw,id<MTLFence> fence,bool wait)
{
    std::uint64_t bytes=0;std::uint32_t stride=0;
    if(!scratch||!heap.statisticsClipper||!meshStatisticsSize(draw,bytes,stride)||bytes>scratch.length)return false;
    if(!draw.groups||!draw.primitives)return true;
    const std::uint32_t args[]={draw.vertices,draw.primitives,draw.groups,draw.primitiveVertices,draw.depthClip,draw.capturesCull?3u:2u,stride,draw.clipCount};
    auto encoder=[submission computeCommandEncoder];if(!encoder)return false;
    if(wait)[encoder waitForFence:fence];
    [encoder setComputePipelineState:heap.statisticsClipper];
    [encoder setBuffer:scratch offset:0 atIndex:0];
    [encoder setBuffer:scratch offset:QueryCaptureDataOffset atIndex:1];
    [encoder setBytes:args length:sizeof(args) atIndex:2];
    [encoder setBuffer:scratch offset:QueryCaptureHeaderOffset atIndex:3];
    [encoder dispatchThreads:MTLSizeMake(draw.primitives,draw.groups,1)
        threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64,heap.statisticsClipper.maxTotalThreadsPerThreadgroup),1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

} // namespace asb
