R"metal(
#include <metal_stdlib>
using namespace metal;
struct Patch {
    uint inputWord;
    uint outputWord;
    uint count;
    uint kind;
};
struct SparseRootRange { ulong base,end,map; };
struct PrepareArgs {
    uint count;
    uint strideWords;
    uint actionWord;
    uint actionWords;
    uint outputWords;
    uint patchCount;
    uint sparseRangeCount;
    uint dispatchAxisLimit;
};
static bool valid_compute_grid(uint x,uint y,uint z,uint limit) {
    return )metal" ASB_METAL_STRING(ASB_D3D12_VALID_COMPUTE_GRID(x,y,z,limit)) R"metal(;
}
kernel void prepare_stream_draw(device const ulong* filled [[buffer(0)]],
    device uint4* arguments [[buffer(1)]],constant ulong& limit [[buffer(2)]],
    constant uint2& layout [[buffer(3)]]) {
    const ulong end=min(filled[0],limit);
    const ulong vertices=end>layout.x&&layout.y?(end-layout.x)/layout.y:0;
    arguments[0]=uint4(uint(min(vertices,ulong(0xffffffffu))),1,0,0);
}
kernel void prepare_product_bindings(device const uint* input [[buffer(0)]],
    device const uint* countBuffer [[buffer(1)]],
    device const uint* baseline [[buffer(2)]],
    device const Patch* patches [[buffer(3)]],
    device uint* output [[buffer(4)]],
    constant PrepareArgs& args [[buffer(5)]],
    device const SparseRootRange* sparseRanges [[buffer(6)]],
    uint threadIndex [[thread_position_in_grid]]) {
    if (threadIndex >= args.count) return;
    const uint effective = countBuffer[0];
    const ulong start = ulong(threadIndex) * args.outputWords;
    device uint* dst = output + start;
    for (uint i = 0; i < args.outputWords; ++i) dst[i] = baseline[i];
    if (threadIndex >= effective) return;
    device const uint* src = input + ulong(threadIndex) * args.strideWords;
    for(uint i=0;i<args.actionWords;++i)dst[i]=src[args.actionWord+i];
    if (args.dispatchAxisLimit && !valid_compute_grid(dst[0],dst[1],dst[2],args.dispatchAxisLimit))
        dst[0] = dst[1] = dst[2] = 0;
    for (uint i = 0; i < args.patchCount; ++i) {
        const Patch patch = patches[i];
        if(patch.kind==1)dst[patch.outputWord]=threadIndex;
        else if(!patch.kind||patch.kind==4){
            for(uint j=0;j<patch.count;++j)dst[patch.outputWord+j]=src[patch.inputWord+j];
            if(patch.kind==4&&!(dst[patch.outputWord]|dst[patch.outputWord+1]))dst[patch.outputWord+2]=0;
        }else{
            const ulong address=ulong(src[patch.inputWord])|(ulong(src[patch.inputWord+1])<<32);
            uint lo=0,hi=args.sparseRangeCount;
            while(lo<hi){uint m=lo+(hi-lo)/2;if(sparseRanges[m].base<=address)lo=m+1;else hi=m;}
            const bool found=lo&&address<sparseRanges[lo-1].end;
            const ulong value=patch.kind==2?(found?sparseRanges[lo-1].map:0):
                (found?address-sparseRanges[lo-1].base:~0ul);
            dst[patch.outputWord]=uint(value);
            dst[patch.outputWord+1]=uint(value>>32);
        }
    }
}

// Snapshot exactly once at the recorded SetPredication position. A later
// write to the original predicate buffer cannot alter this value.
kernel void capture_predicate(device const uint2* source [[buffer(0)]],
    device ulong* captured [[buffer(1)]], constant uint& op [[buffer(2)]]) {
    const uint2 value = source[0];
    const bool nonzero = (value.x | value.y) != 0;
    captured[0] = ulong(op == 0 ? nonzero : !nonzero);
}
kernel void prepare_indirect_count(constant uint &count [[buffer(0)]],
    constant ulong &predicate [[buffer(1)]],constant uint &maximum [[buffer(2)]],
    device uint4 &output [[buffer(3)]])
{
    const uint effective=predicate?min(count,maximum):0;
    output=uint4(effective,1,1,effective);
}

kernel void copy_indirect_words(constant uint *source [[buffer(0)]],device uint *destination [[buffer(1)]],
    uint index [[thread_position_in_grid]])
{
    destination[index]=source[index];
}

struct CopyArgs {
    ulong sourceOffset, destinationOffset, rowBytes, rowCount, depth;
    ulong sourceRowPitch, sourceImagePitch, destinationRowPitch, destinationImagePitch;
    uint threads, unused;
};
constant bool copy_predicated [[function_constant(0)]];
kernel void copy_buffer_pitched(device const uchar* source [[buffer(0)]],
    device uchar* destination [[buffer(1)]],
    device const uint* captured [[buffer(2), function_constant(copy_predicated)]],
    constant CopyArgs &a [[buffer(3)]], uint tid [[thread_position_in_grid]]) {
    if (copy_predicated && !captured[0]) return;
    const ulong planeBytes = a.rowBytes * a.rowCount;
    const ulong total = planeBytes * a.depth;
    for (ulong i = tid; i < total; i += a.threads) {
        const ulong z = i / planeBytes;
        const ulong k = i - z * planeBytes;
        const ulong y = k / a.rowBytes;
        const ulong x = k - y * a.rowBytes;
        destination[a.destinationOffset + z*a.destinationImagePitch + y*a.destinationRowPitch + x] =
            source[a.sourceOffset + z*a.sourceImagePitch + y*a.sourceRowPitch + x];
    }
}
struct ICBContainer { command_buffer commands [[id(0)]]; };
struct ICBInfo { ulong heap0, heap1; uint stride, root, vertices, indices, primitive, rangeCount; };
struct GPUAddressRange { ulong address, length; };
kernel void encode_indexed_icb(device ICBContainer &container [[buffer(0)]],
    device uint* data [[buffer(1)]], constant ICBInfo& i [[buffer(2)]],
    device const GPUAddressRange* ranges [[buffer(3)]], uint tid [[thread_position_in_grid]]) {
    device uint* row = data + ulong(tid) * i.stride;
    render_command cmd(container.commands, tid);
    if (row[0] == 0 || row[1] == 0) return;
    if (i.heap0) {
        device uint* heap0 = reinterpret_cast<device uint*>(i.heap0);
        cmd.set_vertex_buffer(heap0, 0);
        cmd.set_fragment_buffer(heap0, 0);
    }
    if (i.heap1) {
        device uint* heap1 = reinterpret_cast<device uint*>(i.heap1);
        cmd.set_vertex_buffer(heap1, 1);
        cmd.set_fragment_buffer(heap1, 1);
    }
    cmd.set_vertex_buffer(row+i.root, 2);
    cmd.set_fragment_buffer(row+i.root, 2);
    cmd.set_vertex_buffer(row+i.vertices, 6);
    cmd.set_vertex_buffer(row, 4);
    cmd.set_vertex_buffer(row+8, 5);
    device uint* view = row+i.indices;
    ulong address = ulong(view[1]) << 32 | ulong(view[0]);
    const uint element = view[3] == 42 ? 4 : view[3] == 57 ? 2 : 0;
    if (!element || (address % element) || ulong(row[2])*element > view[2] ||
        ulong(row[0])*element > view[2] - ulong(row[2])*element) return;
    bool resident = false;
    for (uint r = 0; r < i.rangeCount; ++r) {
        const GPUAddressRange range = ranges[r];
        if (address >= range.address && address - range.address <= range.length &&
            view[2] <= range.length - (address - range.address)) {
            resident = true;
            break;
        }
    }
    if (!resident) return;
    if (view[3] == 42) {
        row[8] = 2;
        device uint* p = reinterpret_cast<device uint*>(address);
        cmd.draw_indexed_primitives(primitive_type(i.primitive), row[0], p+row[2], row[1], as_type<int>(row[3]), row[4]);
    } else if (view[3] == 57) {
        row[8] = 1;
        device ushort* p = reinterpret_cast<device ushort*>(address);
        cmd.draw_indexed_primitives(primitive_type(i.primitive), row[0], p+row[2], row[1], as_type<int>(row[3]), row[4]);
    }
}

struct CaptureLayout { uint vertices,records,stride; };
static uint4 stream_capture_header(CaptureLayout layout,uint primitives,uint instances)
{
    const uint perInstance=min(primitives,layout.records/layout.vertices)*layout.vertices;
    const uint draws=perInstance?min(instances,1u+(layout.records-1u)/perInstance):0;
    return uint4(perInstance,layout.records,layout.stride,draws);
}
struct PrimitiveAssemblyArgs {
    uint count,instances,baseVertex,baseInstance;
    uint elementBytes,stripCut;
    ushort vertices,outputVertices;
    uint meshStride;
    uint blockCount,predicated,mode,firstVertex;
    ulong sourceOffset,sourceLength;
    CaptureLayout capture;
};
enum : uint { AssemblyFan=1,AssemblyList=2 };
static bool assembly_uses_segment_prefix(constant PrimitiveAssemblyArgs& a)
{
    return a.vertices==6||(a.mode==AssemblyList&&a.vertices>1);
}
static uint assembly_index(device const uchar* source,constant PrimitiveAssemblyArgs& a,uint pos)
{
    if(!a.elementBytes)return a.firstVertex+pos;
    const ulong offset=ulong(pos)*a.elementBytes;
    if(offset>a.sourceLength||a.elementBytes>a.sourceLength-offset)return 0;
    device const uchar* p=source+a.sourceOffset+offset;
    uint v=uint(p[0])|(uint(p[1])<<8);
    if(a.elementBytes==4)v|=(uint(p[2])<<16)|(uint(p[3])<<24);
    return v;
}
static bool assembly_cut(device const uchar* source,constant PrimitiveAssemblyArgs& a,uint pos)
{
    return a.stripCut!=0&&assembly_index(source,a,pos)==(a.stripCut==1?0xffffu:0xffffffffu);
}
static uint2 assembly_cut_position(device const uchar* source,constant PrimitiveAssemblyArgs& a,
    device const uint* predicate,uint pos)
{
    if(pos>=a.count||(a.predicated&&!predicate[0]))return uint2(0);
    return uint2(0,assembly_cut(source,a,pos)?pos+1:0);
}
static uint2 assembly_candidate(device const uchar* source,constant PrimitiveAssemblyArgs& a,
    device const uint* predicate,uint pos,uint segment=0)
{
    if(pos>=a.count||(a.predicated&&!predicate[0]))return uint2(0);
    if(assembly_cut(source,a,pos))return uint2(0,pos+1);
    if(a.mode==AssemblyList)return uint2((pos-segment)%a.vertices==a.vertices-1,0);
    if(a.vertices==6)return uint2(pos>=segment&&pos-segment>=5&&((pos-segment)&1u),0);
    if(pos+1<a.vertices)return uint2(0);
    for(uint j=1;j<a.vertices;++j)
        if(assembly_cut(source,a,pos-j))return uint2(0);
    return uint2(1,0);
}
static uint2 assembly_combine(uint2 a,uint2 b)
{
    return uint2(a.x+b.x,max(a.y,b.y));
}
static uint2 assembly_scan(threadgroup uint2* scratch,uint2 value,uint lane,uint width)
{
    scratch[lane]=value;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for(uint step=1;step<width;step<<=1){
        const uint2 previous=lane>=step?scratch[lane-step]:uint2(0);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        value=assembly_combine(value,previous);
        scratch[lane]=value;
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    return value;
}
kernel void summarize_list_cuts(device const ushort* source [[buffer(0)]],device uchar* cuts [[buffer(1)]],
    constant uint2& range [[buffer(2)]],uint lane [[thread_index_in_threadgroup]],
    uint group [[threadgroup_position_in_grid]],uint width [[threads_per_threadgroup]])
{
    const uint start=group*range.y,end=min(start+range.y,range.x);
    bool found=false;
    for(uint pos=start+lane;pos<end;pos+=width)found|=source[pos]==0xffffu;
    const bool cut=simd_any(found);
    if(!lane)cuts[group]=uchar(cut);
}
kernel void summarize_strip(device const uchar* source [[buffer(0)]],device uint2* summaries [[buffer(1)]],
    constant PrimitiveAssemblyArgs& a [[buffer(2)]],device const uint* predicate [[buffer(3)]],
    uint lane [[thread_index_in_threadgroup]],uint group [[threadgroup_position_in_grid]],uint width [[threads_per_threadgroup]])
{
    threadgroup uint2 scratch[256];
    const uint pos=group*width+lane;
    const uint2 total=assembly_scan(scratch,assembly_uses_segment_prefix(a)?assembly_cut_position(source,a,predicate,pos):
        assembly_candidate(source,a,predicate,pos),lane,width);
    if(lane==width-1)summaries[group]=total;
}
kernel void summarize_segments(device const uchar* source [[buffer(0)]],device uint2* summaries [[buffer(1)]],
    constant PrimitiveAssemblyArgs& a [[buffer(2)]],device const uint* predicate [[buffer(3)]],
    device const uint2* cuts [[buffer(4)]],uint lane [[thread_index_in_threadgroup]],
    uint group [[threadgroup_position_in_grid]],uint width [[threads_per_threadgroup]])
{
    threadgroup uint2 scratch[256];
    const uint pos=group*width+lane;
    const uint2 cut=assembly_scan(scratch,assembly_cut_position(source,a,predicate,pos),lane,width);
    const uint segment=max(cut.y,group?cuts[group-1].y:0u);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint2 total=assembly_scan(scratch,assembly_candidate(source,a,predicate,pos,segment),lane,width);
    if(lane==width-1)summaries[group]=total;
}
kernel void prefix_strip(device uint2* level [[buffer(0)]],device uint2* parent [[buffer(1)]],
    constant uint2& args [[buffer(2)]],uint lane [[thread_index_in_threadgroup]],
    uint group [[threadgroup_position_in_grid]],uint width [[threads_per_threadgroup]])
{
    threadgroup uint2 scratch[256];
    const uint pos=group*width+lane;
    const uint2 total=assembly_scan(scratch,pos<args.x?level[pos]:uint2(0),lane,width);
    if(pos<args.x)level[pos]=total;
    if(args.y&&lane==width-1)parent[group]=total;
}
kernel void propagate_strip_prefix(device uint2* level [[buffer(0)]],device const uint2* parent [[buffer(1)]],
    constant uint2& args [[buffer(2)]],uint pos [[thread_position_in_grid]])
{
    if(pos>=args.x)return;
    const uint group=pos/args.y;
    if(group)level[pos]=assembly_combine(level[pos],parent[group-1]);
}
kernel void emit_strip(device const uchar* source [[buffer(0)]],device const uint2* prefixes [[buffer(1)]],
    device uint* indices [[buffer(2)]],device uint* draw [[buffer(3)]],constant PrimitiveAssemblyArgs& a [[buffer(4)]],
    device const uint* predicate [[buffer(5)]],uint lane [[thread_index_in_threadgroup]],
    uint group [[threadgroup_position_in_grid]],uint width [[threads_per_threadgroup]])
{
    threadgroup uint2 scratch[256];
    const uint pos=group*width+lane;
    uint segment=0;
    if(assembly_uses_segment_prefix(a)){
        const uint2 cut=assembly_scan(scratch,assembly_cut_position(source,a,predicate,pos),lane,width);
        segment=max(cut.y,group?prefixes[group-1].y:0u);
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    const uint2 candidate=assembly_candidate(source,a,predicate,pos,segment);
    const uint2 local=assembly_scan(scratch,candidate,lane,width);
    const uint2 prefix=assembly_combine(local,group?prefixes[group-1]:uint2(0));
    if(candidate.x){
        const ulong dst=ulong(prefix.x-1)*a.outputVertices;
        if(a.vertices!=a.outputVertices){
            const uint start=pos-5;
            const bool reverse=a.mode!=AssemblyList&&(((start-segment)/2)&1u);
            indices[dst]=assembly_index(source,a,start);
            indices[dst+1]=assembly_index(source,a,start+(reverse?4:2));
            indices[dst+2]=assembly_index(source,a,start+(reverse?2:4));
        }else if(a.mode==AssemblyList||a.vertices==4){
            const uint start=pos-(a.vertices-1);
            for(uint i=0;i<a.vertices;++i)indices[dst+i]=assembly_index(source,a,start+i);
        }else if(a.vertices==6){
            const uint start=pos-5;
            const uint previous=start==segment?start+1:start-2;
            const bool next=pos<a.count-2&&!assembly_cut(source,a,pos+1)&&!assembly_cut(source,a,pos+2);
            const uint following=next?pos+1:pos;
            const bool reverse=((start-segment)/2)&1u;
            indices[dst]=assembly_index(source,a,start);
            indices[dst+1]=assembly_index(source,a,reverse?start+3:previous);
            indices[dst+2]=assembly_index(source,a,start+(reverse?4:2));
            indices[dst+3]=assembly_index(source,a,following);
            indices[dst+4]=assembly_index(source,a,start+(reverse?2:4));
            indices[dst+5]=assembly_index(source,a,reverse?previous:start+3);
        }else if(a.vertices==2){
            indices[dst]=assembly_index(source,a,pos-1);
            indices[dst+1]=assembly_index(source,a,pos);
        }else if(a.mode==AssemblyFan){
            indices[dst]=assembly_index(source,a,pos-1);
            indices[dst+1]=assembly_index(source,a,pos);
            indices[dst+2]=assembly_index(source,a,prefix.y);
        }else{
            const bool reverse=((pos-prefix.y-2)&1u)!=0;
            indices[dst]=assembly_index(source,a,pos-2);
            indices[dst+1]=assembly_index(source,a,pos-(reverse?0u:1u));
            indices[dst+2]=assembly_index(source,a,pos-(reverse?1u:0u));
        }
    }
    if(pos==0){
        const uint count=prefixes[a.blockCount-1].x*a.outputVertices;
        draw[0]=count;draw[1]=a.instances;draw[2]=0;draw[3]=a.baseVertex;draw[4]=a.baseInstance;
        draw[8]=a.meshStride?(count/a.meshStride+uint(count%a.meshStride!=0)):0;
        draw[9]=a.instances;draw[10]=1;
        if(a.capture.vertices)reinterpret_cast<device uint4*>(draw+12)[0]=stream_capture_header(a.capture,prefixes[a.blockCount-1].x,a.instances);
    }
}
)metal"
