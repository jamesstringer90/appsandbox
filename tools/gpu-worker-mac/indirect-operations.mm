#include "indirect-operations.h"
#include "submission.h"
#define BOOL ASBWindowsBOOL
#include "../transport/command-stream.h"
#undef BOOL
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>
#include <algorithm>
#include <cstring>

namespace asb {
namespace {
#define ASB_METAL_STRING_IMPL(x) #x
#define ASB_METAL_STRING(x) ASB_METAL_STRING_IMPL(x)
constexpr const char *utilitySource =
#include "indirect-utility.inc"
#include "mesh-argument-utility.inc"
;
#undef ASB_METAL_STRING
#undef ASB_METAL_STRING_IMPL
constexpr const char *atomicCopySource=R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void atomic_copy_uint(coherent(device) device atomic_uint* source [[buffer(0)]],
    coherent(device) device atomic_uint* destination [[buffer(1)]],constant ulong& predicate [[buffer(2)]],
    uint index [[thread_position_in_grid]])
{
    if(!predicate)return;
    const auto visibility=mem_flags::mem_device|mem_flags::mem_texture;
    const uint value=atomic_load_explicit(source+index,memory_order_acquire,visibility);
    atomic_store_explicit(destination+index,value,memory_order_release,visibility);
}
kernel void coherent_copy_bytes(coherent(device) device const volatile uchar* source [[buffer(0)]],
    coherent(device) device uchar* destination [[buffer(1)]],constant ulong& predicate [[buffer(2)]],
    constant ulong& length [[buffer(3)]],uint index [[thread_position_in_grid]])
{
    const ulong offset=ulong(index)*4;
    if(!predicate||offset>=length)return;
    const uint count=uint(min(4ul,length-offset));
    for(uint j=0;j<count;++j)destination[offset+j]=source[offset+j];
}
)metal";
struct Patch {
    std::uint32_t inputWord, outputWord, count, kind;
};
struct PrepareArgs {
    std::uint32_t count, strideWords, actionWord, actionWords;
    std::uint32_t outputWords, patchCount, sparseRangeCount, dispatchAxisLimit;
};
static_assert(sizeof(Patch) == 16);
static_assert(sizeof(PrepareArgs)==32);
struct alignas(16) IndirectExecution {
    MTLDispatchThreadgroupsIndirectArguments arguments;
    std::uint32_t count;
};
static_assert(offsetof(IndirectExecution,count)==12&&sizeof(IndirectExecution)==16);
static_assert(sizeof(IRRuntimeVertexBuffer) == sizeof(D3D12_VERTEX_BUFFER_VIEW));
static_assert(offsetof(IRRuntimeVertexBuffer, addr) == offsetof(D3D12_VERTEX_BUFFER_VIEW, BufferLocation));
static_assert(offsetof(IRRuntimeVertexBuffer, length) == offsetof(D3D12_VERTEX_BUFFER_VIEW, SizeInBytes));
static_assert(offsetof(IRRuntimeVertexBuffer, stride) == offsetof(D3D12_VERTEX_BUFFER_VIEW, StrideInBytes));
constexpr NSUInteger align256(NSUInteger x) { return (x + 255) & ~NSUInteger(255); }

struct RetainedBuffer {
    id<MTLBuffer> buffer = nil;
    ~RetainedBuffer() { [buffer release]; }
};

struct IndirectKernelEncoding {
    id<MTLComputeCommandEncoder> classic=nil;
    NativeIndirectEncoding *native=nullptr;
    id<MTLFence> fence=nil;
    IndirectKernelEncoding(id<MTLCommandBuffer> submission,NativeIndirectEncoding *target,
        id<MTLFence> orderingFence,bool wait,id<MTLComputePipelineState> pipeline,NSString *label)
        :native(target),fence(orderingFence)
    {
        if(native){
            [native->encoder setComputePipelineState:pipeline];
            [native->encoder setArgumentTable:native->table];
        }else{
            classic=[submission computeCommandEncoder];
            classic.label=label;
            if(wait)[classic waitForFence:fence];
            [classic setComputePipelineState:pipeline];
        }
    }
    ~IndirectKernelEncoding(){if(classic)[classic endEncoding];}
    explicit operator bool() const{return native?native->encoder&&native->table:classic!=nil;}
    bool buffer(id<MTLBuffer> value,NSUInteger offset,NSUInteger index)
    {
        if(!value||offset>value.length)return false;
        if(native){
            native->resource(value);
            native->retained.push_back(value);[value retain];
            [native->table setAddress:value.gpuAddress+offset atIndex:index];
        }else [classic setBuffer:value offset:offset atIndex:index];
        return true;
    }
    bool bytes(const void *value,NSUInteger length,NSUInteger index)
    {
        if(native){
            const auto allocation=native->storage.allocate(native->device.native(),length,16);
            if(!allocation.buffer)return false;
            std::memcpy(static_cast<std::byte *>(allocation.buffer.contents)+allocation.offset,value,length);
            native->resource(allocation.buffer);
            [native->table setAddress:allocation.buffer.gpuAddress+allocation.offset atIndex:index];
        }else [classic setBytes:value length:length atIndex:index];
        return true;
    }
    void dispatch(MTLSize size,MTLSize group)
    {
        if(native){
            [native->encoder dispatchThreads:size threadsPerThreadgroup:group];
            [native->encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                visibilityOptions:native->visibility];
        }else{
            [classic dispatchThreads:size threadsPerThreadgroup:group];
            [classic updateFence:fence];[classic endEncoding];classic=nil;
        }
    }
};
}

IndirectOperations::~IndirectOperations()
{
    [listCuts_ release];
    [stripSummary_ release];[stripPrefix_ release];[stripPropagate_ release];[stripEmit_ release];[segmentedSummary_ release];
    [pipeline_ release];
    [predicatePipeline_ release];
    for(auto pipeline:copyPipelines_)[pipeline release];
    [icbPipeline_ release];
    [library_ release];[atomicCopyLibrary_ release];
    [indirectCountPipeline_ release];[streamDrawPipeline_ release];
    [modernIndirectCountPipeline_ release];[modernPipeline_ release];
    [copyWordsPipeline_ release];
    for(auto pipeline:coherentCopyPipelines_)[pipeline release];
    [meshPipeline_ release];
}

bool IndirectOperations::ensureLibrary()
{
    NSError *error = nil;
    if (!library_) {
        library_ = [device_ newLibraryWithSource:[NSString stringWithUTF8String:utilitySource]
            options:nil error:&error];
        if (!library_) {
            NSLog(@"ASB indirect utility compilation failed: %@", error);
            return false;
        }
    }
    return true;
}

bool IndirectOperations::ensurePipeline(const char *name, id<MTLComputePipelineState> &pipeline,
    MTLFunctionConstantValues *constants)
{
    if (pipeline) return true;
    if (!ensureLibrary()) return false;
    NSError *error = nil;
    auto functionName = [NSString stringWithUTF8String:name];
    auto function = constants ? [library_ newFunctionWithName:functionName constantValues:constants error:&error]
                              : [library_ newFunctionWithName:functionName];
    if (function) pipeline = [device_ newComputePipelineStateWithFunction:function error:&error];
    [function release];
    if (!pipeline) NSLog(@"ASB indirect utility pipeline failed: %@", error);
    return pipeline != nil;
}

bool IndirectOperations::ensureModernPipeline(const MetalDevice &device,NSString *name,id<MTLComputePipelineState> &pipeline)
{
    if(pipeline)return true;
    auto compiler=device.modernCompiler();
    if(!compiler||!ensureLibrary())return false;
    auto function=[MTL4LibraryFunctionDescriptor new];function.library=library_;function.name=name;
    auto descriptor=[MTL4ComputePipelineDescriptor new];descriptor.computeFunctionDescriptor=function;
    [function release];
    NSError *error=nil;
    pipeline=[compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    [descriptor release];
    if(!pipeline&&error)NSLog(@"ASB native indirect utility pipeline: %@",error);
    return pipeline!=nil;
}

id<MTLBuffer> IndirectOperations::prepareStreamDraw(id<MTLCommandBuffer> submission,
    const BufferResource &counter,std::uint64_t limit,std::uint32_t offset,std::uint32_t stride,
    id<MTLFence> fence,bool wait)
{
    if(!counter.native||counter.length<8||(counter.baseOffset&7)||
        counter.baseOffset>counter.native.length||8>counter.native.length-counter.baseOffset||
        offset>limit||!stride||!ensurePipeline("prepare_stream_draw",streamDrawPipeline_))return nil;
    auto arguments=[device_ newBufferWithLength:sizeof(D3D12_DRAW_ARGUMENTS) options:MTLResourceStorageModePrivate];
    if(!arguments)return nil;
    IndirectKernelEncoding encoder(submission,nullptr,fence,wait,streamDrawPipeline_,@"D3D11 stream-output draw arguments");
    const std::uint32_t layout[]={offset,stride};
    if(!encoder||!encoder.buffer(counter.native,counter.baseOffset,0)||!encoder.buffer(arguments,0,1)||
        !encoder.bytes(&limit,sizeof(limit),2)||!encoder.bytes(layout,sizeof(layout),3)){
        [arguments release];return nil;
    }
    encoder.dispatch(MTLSizeMake(1,1,1),MTLSizeMake(1,1,1));
    return arguments;
}

id<MTLBuffer> IndirectOperations::capturePredicate(id<MTLCommandBuffer> submission,
    const BufferResource &resource, std::uint64_t offset, std::uint32_t operation,
    id<MTLFence> fence, bool wait)
{
    if (!resource.native || operation > 1 || offset % 8 || offset > resource.length ||
        8 > resource.length - offset || !ensurePipeline("capture_predicate", predicatePipeline_))
        return nil;
    auto capture = [device_ newBufferWithLength:8 options:MTLResourceStorageModePrivate];
    if (!capture) return nil;
    auto encoder = [submission computeCommandEncoder];
    if (!encoder) { [capture release]; return nil; }
    if (wait) [encoder waitForFence:fence];
    [encoder setComputePipelineState:predicatePipeline_];
    [encoder setBuffer:resource.native offset:resource.baseOffset + offset atIndex:0];
    [encoder setBuffer:capture offset:0 atIndex:1];
    [encoder setBytes:&operation length:4 atIndex:2];
    [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder updateFence:fence];
    [encoder endEncoding];
    return capture;
}

bool IndirectOperations::conditionalCopy(id<MTLCommandBuffer> submission, id<MTLBuffer> source,
    NSUInteger sourceOffset, id<MTLBuffer> destination, NSUInteger destinationOffset,
    NSUInteger length, id<MTLBuffer> predicate, id<MTLFence> fence, bool wait)
{
    return predicate && copyBufferPitched(submission, source, sourceOffset, length, length,
        destination, destinationOffset, length, length, length, 1, 1, predicate, fence, wait);
}

bool IndirectOperations::copyCoherentBuffer(const MetalDevice &device,id<MTL4ComputeCommandEncoder> encoder,
    id<MTL4ArgumentTable> table,id<MTLBuffer> source,NSUInteger sourceOffset,id<MTLBuffer> destination,
    NSUInteger destinationOffset,NSUInteger bytes,std::uint64_t predicateAddress,std::uint64_t bytesAddress)
{
    if(!nativeAtomicCopy32Supported(device_)||!source||!destination||!encoder||!table||
        !predicateAddress||!bytesAddress||sourceOffset>source.length||bytes>source.length-sourceOffset||
        destinationOffset>destination.length||bytes>destination.length-destinationOffset)return false;
    if(!bytes)return true;
    const auto words=(bytes-1)/4+1;
    if(words>UINT32_MAX)return false;
    const bool aligned=!((sourceOffset|destinationOffset|bytes)&3);
    auto &pipeline=coherentCopyPipelines_[aligned];
    if(!pipeline){
        auto compiler=device.modernCompiler();
        if(!compiler)return false;
        NSError *error=nil;
        if(!atomicCopyLibrary_){
            if(@available(macOS 27.0,*)){
                auto options=[MTLCompileOptions new];options.languageVersion=MTLLanguageVersion4_1;
                atomicCopyLibrary_=[device_ newLibraryWithSource:[NSString stringWithUTF8String:atomicCopySource]
                    options:options error:&error];[options release];
            }
            if(!atomicCopyLibrary_){if(error)NSLog(@"ASB coherent copy library: %@",error);return false;}
        }
        auto function=[MTL4LibraryFunctionDescriptor new];
        function.library=atomicCopyLibrary_;function.name=aligned?@"atomic_copy_uint":@"coherent_copy_bytes";
        auto descriptor=[MTL4ComputePipelineDescriptor new];descriptor.computeFunctionDescriptor=function;
        [function release];
        pipeline=[compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
        [descriptor release];
        if(!pipeline){if(error)NSLog(@"ASB native coherent copy pipeline: %@",error);return false;}
    }
    [encoder setComputePipelineState:pipeline];
    [table setAddress:source.gpuAddress+sourceOffset atIndex:0];
    [table setAddress:destination.gpuAddress+destinationOffset atIndex:1];
    [table setAddress:predicateAddress atIndex:2];
    [table setAddress:bytesAddress atIndex:3];
    [encoder setArgumentTable:table];
    const auto group=std::min<NSUInteger>(words,pipeline.threadExecutionWidth);
    if(!group)return false;
    [encoder dispatchThreads:MTLSizeMake(words,1,1) threadsPerThreadgroup:MTLSizeMake(group,1,1)];
    return true;
}

bool IndirectOperations::copyPredicatedWords(id<MTLCommandBuffer> submission,
    id<MTLBuffer> source,NSUInteger sourceOffset,id<MTLBuffer> destination,NSUInteger destinationOffset,
    NSUInteger bytes,id<MTLBuffer> predicate,id<MTLFence> fence,bool wait)
{
    if(!ensurePipeline("copy_indirect_words",copyWordsPipeline_))return false;
    const auto words=bytes/4;
    auto group=std::min<NSUInteger>(copyWordsPipeline_.threadExecutionWidth,copyWordsPipeline_.maxTotalThreadsPerThreadgroup);
    while(group>1&&words%group)group/=2;
    if(!group||words/group>UINT32_MAX)return false;
    ExecuteIndirectCommand gate{};
    gate.maxCount=static_cast<std::uint32_t>(words/group);
    RetainedBuffer count{effectiveCount(submission,gate,nullptr,predicate,fence,wait)};
    if(!count.buffer)return false;
    auto encoder=[submission computeCommandEncoder];
    if(!encoder)return false;
    [encoder waitForFence:fence];
    [encoder setComputePipelineState:copyWordsPipeline_];
    [encoder setBuffer:source offset:sourceOffset atIndex:0];
    [encoder setBuffer:destination offset:destinationOffset atIndex:1];
    [encoder dispatchThreadgroupsWithIndirectBuffer:count.buffer indirectBufferOffset:offsetof(IndirectExecution,arguments)
        threadsPerThreadgroup:MTLSizeMake(group,1,1)];
    [encoder updateFence:fence];[encoder endEncoding];
    return true;
}

bool IndirectOperations::copyBufferPitched(id<MTLCommandBuffer> submission,
    id<MTLBuffer> source, NSUInteger sourceOffset, NSUInteger sourceRowPitch, NSUInteger sourceImagePitch,
    id<MTLBuffer> destination, NSUInteger destinationOffset, NSUInteger destinationRowPitch,
    NSUInteger destinationImagePitch, NSUInteger rowBytes, NSUInteger rows, NSUInteger depth,
    id<MTLBuffer> predicate, id<MTLFence> fence, bool wait)
{
    if (!source || !destination) return false;
    if (!rowBytes || !rows || !depth) return true;
    auto fits = [&](id<MTLBuffer> b, NSUInteger offset, NSUInteger rowPitch, NSUInteger imagePitch) {
        if (offset > b.length || rowPitch < rowBytes || imagePitch / rowPitch < rows ||
            depth - 1 > (b.length - offset) / imagePitch) return false;
        const auto remaining = b.length - offset - (depth-1)*imagePitch;
        return rows - 1 <= remaining / rowPitch && rowBytes <= remaining - (rows-1)*rowPitch;
    };
    if (!fits(source,sourceOffset,sourceRowPitch,sourceImagePitch) ||
        !fits(destination,destinationOffset,destinationRowPitch,destinationImagePitch))return false;
    if(predicate && rows==1 && depth==1 && !(sourceOffset%4) && !(destinationOffset%4) &&
       !(rowBytes%4) && rowBytes/4<=UINT32_MAX)
        return copyPredicatedWords(submission,source,sourceOffset,destination,destinationOffset,rowBytes,predicate,fence,wait);
    const bool predicated=predicate!=nil;
    auto &pipeline=copyPipelines_[predicated];
    if(!pipeline){
        auto constants=[MTLFunctionConstantValues new];
        [constants setConstantValue:&predicated type:MTLDataTypeBool atIndex:0];
        const auto ready=ensurePipeline("copy_buffer_pitched",pipeline,constants);
        [constants release];
        if(!ready)return false;
    }
    struct CopyArgs {
        std::uint64_t sourceOffset, destinationOffset, rowBytes, rowCount, depth;
        std::uint64_t sourceRowPitch, sourceImagePitch, destinationRowPitch, destinationImagePitch;
        std::uint32_t threads, unused;
    } args{sourceOffset, destinationOffset, rowBytes, rows, depth,
        sourceRowPitch, sourceImagePitch, destinationRowPitch, destinationImagePitch,
        static_cast<std::uint32_t>(std::min<NSUInteger>(rowBytes*rows*depth, 65536)), 0};
    auto encoder = [submission computeCommandEncoder];
    if (!encoder) return false;
    if (wait) [encoder waitForFence:fence];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:source offset:0 atIndex:0];
    [encoder setBuffer:destination offset:0 atIndex:1];
    if(predicate)[encoder setBuffer:predicate offset:0 atIndex:2];
    [encoder setBytes:&args length:sizeof(args) atIndex:3];
    [encoder dispatchThreads:MTLSizeMake(args.threads, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(pipeline.maxTotalThreadsPerThreadgroup, 256), 1, 1)];
    [encoder updateFence:fence];
    [encoder endEncoding];
    return true;
}

id<MTLBuffer> IndirectOperations::effectiveCount(id<MTLCommandBuffer> submission,
    const ExecuteIndirectCommand &c,const BufferResource *counter,id<MTLBuffer> predicate,
    id<MTLFence> fence,bool wait,NativeIndirectEncoding *native)
{
    auto &pipeline=native?modernIndirectCountPipeline_:indirectCountPipeline_;
    if(native?!ensureModernPipeline(native->device,@"prepare_indirect_count",pipeline):
        !ensurePipeline("prepare_indirect_count",pipeline))return nil;
    RetainedBuffer output{[device_ newBufferWithLength:sizeof(IndirectExecution) options:MTLResourceStorageModePrivate]};
    if(!output.buffer)return nil;
    IndirectKernelEncoding encoder(submission,native,fence,wait,pipeline,@"D3D12 indirect command count");
    if(!encoder)return nil;
    const std::uint64_t enabled=1;
    if(!(counter?encoder.buffer(counter->native,counter->baseOffset+c.countOffset,0):
        encoder.bytes(&c.maxCount,sizeof(c.maxCount),0))||
        !(predicate?encoder.buffer(predicate,0,1):encoder.bytes(&enabled,sizeof(enabled),1))||
        !encoder.bytes(&c.maxCount,sizeof(c.maxCount),2)||!encoder.buffer(output.buffer,0,3))return nil;
    encoder.dispatch(MTLSizeMake(1,1,1),MTLSizeMake(1,1,1));
    return [output.buffer retain];
}

NSRange indirectRootBindingRange(const IndirectArgument &argument,const NativeRootSignature &root,std::size_t rootBytes)
{
    if(argument.index>=root.publicArgumentCount)return {};
    const auto &parameter=root.arguments[argument.index];
    const bool increment=argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT;
    const bool constant=increment||argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    const auto expected=constant?D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
        argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW?D3D12_ROOT_PARAMETER_TYPE_CBV:
        argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW?D3D12_ROOT_PARAMETER_TYPE_SRV:D3D12_ROOT_PARAMETER_TYPE_UAV;
    if(parameter.type!=static_cast<std::uint32_t>(expected)||parameter.offset%4||
        parameter.offset>rootBytes||parameter.bytes>rootBytes-parameter.offset)return {};
    const auto words=constant?argument.count:2u;
    if(!words||(increment&&words!=1)||argument.offset>parameter.bytes/4||words>parameter.bytes/4-argument.offset||
        (!constant&&(argument.offset||parameter.bytes!=8)))return {};
    return NSMakeRange(parameter.offset+4*argument.offset,4*words);
}

bool IndirectOperations::prepare(id<MTLCommandBuffer> submission, const ExecuteIndirectCommand &c,
    const std::vector<IndirectArgument> &arguments, const BufferResource &input,
    const BufferResource *counter, const NativeRootSignature &root,
    const std::vector<std::byte> &rootBytes, const std::vector<SparseRootRange> &sparseRanges,
    const void *vertexBytes, std::size_t vertexSize,
    id<MTLFence> fence, bool wait, id<MTLBuffer> predicate, PreparedIndirect &out,bool sharedArguments,
    NativeIndirectEncoding *native)
{
    if (!submission || !input.native || !c.maxCount || !c.stride || c.stride % 4 ||
        rootBytes.size() != root.argumentBytes || rootBytes.size() % 4 ||
        vertexSize % 4 || (vertexSize && !vertexBytes) ||
        c.argumentOffset % 4 || c.argumentOffset > input.length ||
        (counter && (!counter->native || c.countOffset % 4 || c.countOffset > counter->length ||
        4 > counter->length - c.countOffset)))
        return false;
    out.rootOffset = 256;
    out.vertexOffset = align256(out.rootOffset + rootBytes.size());
    out.stride = align256(out.vertexOffset + vertexSize);
    if (out.stride / 4 > UINT32_MAX || out.stride > device_.maxBufferLength / c.maxCount) return false;
    for(std::uint32_t i=0;i<root.vertexFetch.count;++i){
        const auto &fetch=root.vertexFetch.bindings[i];
        if(fetch.slot>=vertexSize/sizeof(IRRuntimeVertexBuffer)||fetch.classification>1||
            fetch.bufferOffset%4||fetch.bufferOffset>rootBytes.size()||24>rootBytes.size()-fetch.bufferOffset||
            fetch.constantsOffset!=fetch.bufferOffset+8)return false;
    }
    std::vector<std::byte> baseline(out.stride);
    if (!rootBytes.empty()) std::memcpy(baseline.data() + out.rootOffset, rootBytes.data(), rootBytes.size());
    if (vertexSize) std::memcpy(baseline.data() + out.vertexOffset, vertexBytes, vertexSize);
    std::vector<Patch> patches;
    std::uint32_t words = 0;
    bool incrementing=false;
    PrepareArgs args{c.maxCount, c.stride / 4, 0, 0,
        static_cast<std::uint32_t>(out.stride / 4), 0, 0, 0};
    for (const auto &a : arguments) {
        std::uint32_t consumed = 0, destination = 0;
        const bool increment=a.type==D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT;
        if(increment){if(incrementing)return false;incrementing=true;}
        switch (a.type) {
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: args.actionWords = 4; break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: args.actionWords = 5; break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
            args.dispatchAxisLimit=D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
            args.actionWords=3;break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: args.actionWords = 3; break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS:
            args.actionWords=sizeof(D3D12_DISPATCH_RAYS_DESC)/4;break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
            if (out.dynamicIndex || !vertexSize) return false;
            out.dynamicIndex = true;
            consumed = 4;
            destination = static_cast<std::uint32_t>(out.indexOffset / 4);
            break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
            consumed = 4;
            if (a.index >= vertexSize / sizeof(IRRuntimeVertexBuffer)) return false;
            destination = static_cast<std::uint32_t>(out.vertexOffset / 4 + a.index * 4);
            break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
            const auto range=indirectRootBindingRange(a,root,rootBytes.size());
            if(!range.length)return false;
            consumed=increment?0u:static_cast<std::uint32_t>(range.length/4);
            destination=static_cast<std::uint32_t>((out.rootOffset+range.location)/4);
            break;
        }
        default: return false;
        }
        if (args.actionWords) {
            args.actionWord = words;
            if (&a != &arguments.back() || args.actionWords > args.strideWords - words) return false;
            for(std::uint32_t i=0;i<root.vertexFetch.count;++i){
                const auto &fetch=root.vertexFetch.bindings[i];
                if(a.type!=D3D12_INDIRECT_ARGUMENT_TYPE_DRAW&&a.type!=D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)return false;
                patches.push_back({words+args.actionWords-2+fetch.classification,
                    static_cast<std::uint32_t>((out.rootOffset+fetch.constantsOffset)/4+2),1,0});
            }
            words += args.actionWords;
        } else {
            if (consumed > args.strideWords - words) return false;
            patches.push_back({words, destination, increment?1u:consumed, increment?1u:0u});
            if(a.type==D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW){
                for(std::uint32_t i=0;i<root.vertexFetch.count;++i){
                    const auto &fetch=root.vertexFetch.bindings[i];
                    if(a.index==fetch.slot)patches.push_back({words,static_cast<std::uint32_t>((out.rootOffset+fetch.bufferOffset)/4),4,4});
                }
            }
            if(a.type==D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW||a.type==D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW){
                for(const auto &mapping:root.metadataArguments)if(mapping.source==a.index){
                    const auto &hidden=root.arguments[mapping.target];
                    if(hidden.type!=D3D12_ROOT_PARAMETER_TYPE_SRV&&hidden.type!=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)continue;
                    if(hidden.bytes!=8||hidden.offset%4||hidden.offset>rootBytes.size()||8>rootBytes.size()-hidden.offset)return false;
                    patches.push_back({words,static_cast<std::uint32_t>(out.rootOffset/4+hidden.offset/4),
                        2,hidden.type==D3D12_ROOT_PARAMETER_TYPE_SRV?2u:3u});
                }
            }
            words += consumed;
        }
    }
    if (out.dynamicIndex && arguments.back().type != D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) return false;
    auto &pipeline=native?modernPipeline_:pipeline_;
    if (!args.actionWords || !validIndirectExtent(c.maxCount,c.stride,words*4,input.length-c.argumentOffset)||
        (native?!ensureModernPipeline(native->device,@"prepare_product_bindings",pipeline):
            !ensurePipeline("prepare_product_bindings",pipeline))) return false;
    RetainedBuffer effective{effectiveCount(submission,c,counter,predicate,fence,wait,native)};
    if(!effective.buffer)return false;
    args.patchCount = static_cast<std::uint32_t>(patches.size());
    if(std::any_of(patches.begin(),patches.end(),[](const auto &patch){return patch.kind==2||patch.kind==3;})){
        if(sparseRanges.size()>UINT32_MAX)return false;
        args.sparseRangeCount=static_cast<std::uint32_t>(sparseRanges.size());
    }
    RetainedBuffer sparseRangeBuffer{};
    if(args.sparseRangeCount){
        sparseRangeBuffer.buffer=[device_ newBufferWithBytes:sparseRanges.data() length:sparseRanges.size()*sizeof(SparseRootRange)
            options:MTLResourceStorageModeShared];
        if(!sparseRangeBuffer.buffer)return false;
    }
    if (patches.empty()) patches.push_back({});
    RetainedBuffer constants{[device_ newBufferWithBytes:baseline.data() length:baseline.size()
        options:MTLResourceStorageModeShared]};
    RetainedBuffer patchBuffer{[device_ newBufferWithBytes:patches.data() length:patches.size()*sizeof(Patch)
        options:MTLResourceStorageModeShared]};
    out.buffer = [device_ newBufferWithLength:out.stride*c.maxCount
        options:sharedArguments?MTLResourceStorageModeShared:MTLResourceStorageModePrivate];
    if (!out.buffer || !constants.buffer || !patchBuffer.buffer) return false;
    IndirectKernelEncoding encoder(submission,native,fence,true,pipeline,@"D3D12 indirect root and vertex binding preparation");
    if (!encoder) return false;
    const SparseRootRange empty{};
    if(!encoder.buffer(input.native,input.baseOffset+c.argumentOffset,0)||
        !encoder.buffer(effective.buffer,offsetof(IndirectExecution,count),1)||
        !encoder.buffer(constants.buffer,0,2)||!encoder.buffer(patchBuffer.buffer,0,3)||
        !encoder.buffer(out.buffer,0,4)||!encoder.bytes(&args,sizeof(args),5)||
        !(sparseRangeBuffer.buffer?encoder.buffer(sparseRangeBuffer.buffer,0,6):
            encoder.bytes(&empty,sizeof(empty),6)))return false;
    encoder.dispatch(MTLSizeMake(c.maxCount,1,1),
        MTLSizeMake(std::min<NSUInteger>(pipeline.maxTotalThreadsPerThreadgroup,64),1,1));
    return true;
}

bool IndirectOperations::summarizeListCuts(id<MTLCommandBuffer> submission,id<MTLBuffer> source,
    NSUInteger offset,std::uint32_t count,id<MTLFence> fence,PreparedIndirect &summary)
{
    if(!count||!source||(offset&3)||offset>source.length||count>(source.length-offset)/2||
        !ensurePipeline("summarize_list_cuts",listCuts_))return false;
    const auto blocks=(NSUInteger(count)+listCutBlock-1)/listCutBlock;
    if(summary.buffer.length<blocks){
        [summary.buffer release];
        summary.buffer=[device_ newBufferWithLength:blocks options:MTLResourceStorageModeShared];
    }
    if(!summary.buffer.contents)return false;
    auto encoder=[submission computeCommandEncoder];
    if(!encoder)return false;
    const std::uint32_t range[]={count,listCutBlock};
    [encoder waitForFence:fence];
    [encoder setComputePipelineState:listCuts_];
    [encoder setBuffer:source offset:offset atIndex:0];
    [encoder setBuffer:summary.buffer offset:0 atIndex:1];
    [encoder setBytes:range length:sizeof(range) atIndex:2];
    [encoder dispatchThreadgroups:MTLSizeMake(blocks,1,1) threadsPerThreadgroup:MTLSizeMake(listCuts_.threadExecutionWidth,1,1)];
    [encoder updateFence:fence];
    [encoder endEncoding];
    return true;
}

bool IndirectOperations::assemblePrimitives(id<MTLCommandBuffer> submission,id<MTLBuffer> source,NSUInteger offset,NSUInteger length,
    std::uint32_t elementBytes,std::uint32_t cut,std::uint32_t vertices,std::uint32_t count,
    std::uint32_t instances,std::int32_t baseVertex,std::uint32_t baseInstance,std::uint32_t meshStride,
    PrimitiveAssemblyMode mode,bool projectAdjacency,std::uint32_t firstVertex,
    id<MTLBuffer> predicate,id<MTLFence> fence,bool wait,NativeTransientStorage &storage,
    PreparedPrimitiveAssembly &out,IndirectCaptureLayout capture)
{
    const bool list=mode==PrimitiveAssemblyMode::List,fan=mode==PrimitiveAssemblyMode::Fan;
    const bool adjacency=vertices==6&&!list;
    const bool segmentPrefix=adjacency||(list&&vertices>1);
    const bool validVertices=list?(vertices>=1&&vertices<=4)||vertices==6:
        fan?vertices==3:(vertices>=2&&vertices<=4)||adjacency;
    if(!count||!instances||!validVertices||(projectAdjacency&&vertices!=6)||(list&&!cut&&!projectAdjacency)||
        (elementBytes!=2&&elementBytes!=4&&((!fan&&!adjacency&&!projectAdjacency)||elementBytes!=0||cut))||cut>2||
        (length&&(!source||offset>source.length||length>source.length-offset)))return false;
    const auto outputVertices=projectAdjacency?3u:vertices;
    const auto maxPrimitives=list?count/vertices:adjacency?(count/2>=3?count/2-2:0):
        (count>=vertices?count-vertices+1:0);
    const auto maxIndices=std::uint64_t(maxPrimitives)*outputVertices;
    if(maxIndices>UINT32_MAX||maxIndices>device_.maxBufferLength/sizeof(std::uint32_t))return false;
    if(!ensurePipeline("summarize_strip",stripSummary_)||!ensurePipeline("prefix_strip",stripPrefix_)||
        !ensurePipeline("propagate_strip_prefix",stripPropagate_)||!ensurePipeline("emit_strip",stripEmit_)||
        (segmentPrefix&&!ensurePipeline("summarize_segments",segmentedSummary_)))return false;
    const auto width=std::min<NSUInteger>({256,stripSummary_.maxTotalThreadsPerThreadgroup,
        stripPrefix_.maxTotalThreadsPerThreadgroup,stripPropagate_.maxTotalThreadsPerThreadgroup,stripEmit_.maxTotalThreadsPerThreadgroup,
        segmentPrefix?segmentedSummary_.maxTotalThreadsPerThreadgroup:256});
    if(width<2)return false;
    const auto groups=(std::uint64_t(count)+width-1)/width;
    const auto allocate=[&](NSUInteger bytes){return storage.allocate(device_,bytes,16,MTLStorageModePrivate);};
    out.indexLength=std::max<std::uint64_t>(4,maxIndices*4);
    const auto indices=allocate(out.indexLength),arguments=allocate(PreparedIndirect::meshRecordBytes);
    if(!indices.buffer||!arguments.buffer)return false;
    out.indices=indices.buffer;out.indexOffset=indices.offset;
    out.arguments=arguments.buffer;out.argumentOffset=arguments.offset;
    struct Level { NativeTransientStorage::Allocation data; NSUInteger count; };
    std::vector<Level> levels;
    for(NSUInteger n=groups;;n=(n+width-1)/width){
        if(n>device_.maxBufferLength/8)return false;
        const auto data=allocate(n*8);
        if(!data.buffer)return false;
        levels.push_back({data,n});
        if(n<=width)break;
    }
    NativeTransientStorage::Allocation segmentCuts;
    if(segmentPrefix){
        segmentCuts=allocate(groups*8);
        if(!segmentCuts.buffer)return false;
    }
    struct Args {
        std::uint32_t count,instances,baseVertex,baseInstance,elementBytes,stripCut;
        std::uint16_t vertices,outputVertices;
        std::uint32_t meshStride,blockCount,predicated;
        std::uint32_t mode,firstVertex;
        std::uint64_t sourceOffset,sourceLength;
        IndirectCaptureLayout capture;
    } args{count,instances,static_cast<std::uint32_t>(baseVertex),baseInstance,elementBytes,cut,
        static_cast<std::uint16_t>(vertices),static_cast<std::uint16_t>(outputVertices),meshStride,
        static_cast<std::uint32_t>(groups),predicate?1u:0u,static_cast<std::uint32_t>(mode),firstVertex,offset,length,capture};
    static_assert(sizeof(Args)==80);
    auto encoder=[submission computeCommandEncoder];if(!encoder)return false;
    encoder.label=@"D3D12 native primitive assembly";
    if(wait)[encoder waitForFence:fence];
    auto dispatch=[&](NSUInteger n){
        [encoder dispatchThreadgroups:MTLSizeMake((n+width-1)/width,1,1) threadsPerThreadgroup:MTLSizeMake(width,1,1)];
    };
    auto barrier=[&]{[encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];};
    [encoder setComputePipelineState:stripSummary_];
    [encoder setBuffer:source?source:out.indices offset:source?0:out.indexOffset atIndex:0];
    [encoder setBuffer:levels[0].data.buffer offset:levels[0].data.offset atIndex:1];
    [encoder setBytes:&args length:sizeof(args) atIndex:2];
    [encoder setBuffer:predicate?predicate:out.arguments offset:predicate?0:out.argumentOffset atIndex:3];
    dispatch(count);barrier();
    const auto scanGroups=[&]{
        for(std::size_t i=0;i<levels.size();++i){
            const auto &level=levels[i];
            const bool parent=i+1<levels.size();
            const std::uint32_t layout[2]={static_cast<std::uint32_t>(level.count),parent?1u:0u};
            [encoder setComputePipelineState:stripPrefix_];
            [encoder setBuffer:level.data.buffer offset:level.data.offset atIndex:0];
            const auto &next=parent?levels[i+1].data:level.data;
            [encoder setBuffer:next.buffer offset:next.offset atIndex:1];
            [encoder setBytes:layout length:sizeof(layout) atIndex:2];
            dispatch(level.count);barrier();
        }
        for(std::size_t i=levels.size()-1;i>0;--i){
            const auto &level=levels[i-1];
            const std::uint32_t layout[2]={static_cast<std::uint32_t>(level.count),static_cast<std::uint32_t>(width)};
            [encoder setComputePipelineState:stripPropagate_];
            [encoder setBuffer:level.data.buffer offset:level.data.offset atIndex:0];
            [encoder setBuffer:levels[i].data.buffer offset:levels[i].data.offset atIndex:1];
            [encoder setBytes:layout length:sizeof(layout) atIndex:2];
            dispatch(level.count);barrier();
        }
    };
    scanGroups();
    if(segmentPrefix){
        std::swap(segmentCuts,levels[0].data);
        [encoder setComputePipelineState:segmentedSummary_];
        [encoder setBuffer:source?source:out.indices offset:source?0:out.indexOffset atIndex:0];
        [encoder setBuffer:levels[0].data.buffer offset:levels[0].data.offset atIndex:1];
        [encoder setBytes:&args length:sizeof(args) atIndex:2];
        [encoder setBuffer:predicate?predicate:out.arguments offset:predicate?0:out.argumentOffset atIndex:3];
        [encoder setBuffer:segmentCuts.buffer offset:segmentCuts.offset atIndex:4];
        dispatch(count);barrier();
        scanGroups();
    }
    [encoder setComputePipelineState:stripEmit_];
    [encoder setBuffer:source?source:out.indices offset:source?0:out.indexOffset atIndex:0];
    [encoder setBuffer:levels[0].data.buffer offset:levels[0].data.offset atIndex:1];
    [encoder setBuffer:out.indices offset:out.indexOffset atIndex:2];
    [encoder setBuffer:out.arguments offset:out.argumentOffset atIndex:3];
    [encoder setBytes:&args length:sizeof(args) atIndex:4];
    [encoder setBuffer:predicate?predicate:out.arguments offset:predicate?0:out.argumentOffset atIndex:5];
    dispatch(count);
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool IndirectOperations::prepareMeshCommands(id<MTLCommandBuffer> submission,PreparedIndirect &prepared,
    std::uint32_t count,const IRRuntimeDrawInfo &uniforms,std::uint32_t minimumVertices,
    std::uint32_t overlap,const std::vector<std::pair<std::uint64_t,std::uint64_t>> &ranges,id<MTLFence> fence,
    IndirectCaptureLayout capture,std::uint32_t patchWidth)
{
    static_assert(sizeof(IRRuntimeDrawInfo)==24);
    static_assert(offsetof(IRRuntimeDrawInfo,gsInstanceCount)==10);
    static_assert(offsetof(IRRuntimeDrawInfo,indexBuffer)==16);
    constexpr auto meshRecordBytes=PreparedIndirect::meshRecordBytes;
    if(!prepared.buffer||!count||!uniforms.objectThreadgroupVertexStride||!minimumVertices||
       ranges.size()>UINT32_MAX||count>device_.maxBufferLength/meshRecordBytes||
       !ensurePipeline("convert_mesh_arguments",meshPipeline_))return false;
    prepared.meshArguments=[device_ newBufferWithLength:meshRecordBytes*count
        options:MTLResourceStorageModePrivate];
    RetainedBuffer uniformBuffer{[device_ newBufferWithBytes:&uniforms length:sizeof(uniforms)
        options:MTLResourceStorageModeShared]};
    struct Range{std::uint64_t address,length;};
    std::vector<Range> addresses;
    for(const auto &r:ranges)addresses.push_back({r.first,r.second});
    if(addresses.empty())addresses.push_back({});
    RetainedBuffer rangeBuffer{[device_ newBufferWithBytes:addresses.data() length:addresses.size()*sizeof(Range)
        options:MTLResourceStorageModeShared]};
    if(!prepared.meshArguments||!uniformBuffer.buffer||!rangeBuffer.buffer)return false;
    const std::uint32_t layout[]={static_cast<std::uint32_t>(prepared.stride/4),
        prepared.dynamicIndex?1u:0u,static_cast<std::uint32_t>(prepared.indexOffset/4),
        static_cast<std::uint32_t>(ranges.size()),minimumVertices,overlap,capture.vertices,capture.records,capture.stride,patchWidth};
    auto encoder=[submission computeCommandEncoder];
    if(!encoder)return false;
    encoder.label=@"D3D12 indirect mesh dispatch argument conversion";
    [encoder waitForFence:fence];[encoder setComputePipelineState:meshPipeline_];
    [encoder setBuffer:prepared.buffer offset:0 atIndex:0];
    [encoder setBuffer:uniformBuffer.buffer offset:0 atIndex:1];
    [encoder setBuffer:prepared.meshArguments offset:0 atIndex:2];
    [encoder setBytes:layout length:sizeof(layout) atIndex:3];
    [encoder setBuffer:rangeBuffer.buffer offset:0 atIndex:6];
    [encoder dispatchThreads:MTLSizeMake(count,1,1) threadsPerThreadgroup:
        MTLSizeMake(std::min<NSUInteger>(meshPipeline_.maxTotalThreadsPerThreadgroup,64),1,1)];
    [encoder updateFence:fence];[encoder endEncoding];return true;
}

bool IndirectOperations::encodeIndexedCommands(id<MTLCommandBuffer> submission,
    PreparedIndirect &prepared, std::uint32_t count, MTLPrimitiveType primitive,
    const BufferResource * const heaps[2],
    const std::vector<std::pair<std::uint64_t,std::uint64_t>> &ranges, id<MTLFence> fence)
{
    if (!prepared.dynamicIndex || !prepared.buffer || !count || count > UINT32_MAX - 63 ||
        ranges.empty() || ranges.size() > UINT32_MAX ||
        !ensurePipeline("encode_indexed_icb", icbPipeline_)) return false;
    auto descriptor = [MTLIndirectCommandBufferDescriptor new];
    descriptor.commandTypes = MTLIndirectCommandTypeDrawIndexed;
    descriptor.inheritPipelineState = YES;
    descriptor.inheritBuffers = NO;
    descriptor.maxVertexBufferBindCount = kIRVertexBufferBindPoint + 1;
    descriptor.maxFragmentBufferBindCount = kIRArgumentBufferBindPoint + 1;
    const auto capacity = (count + 63u) & ~63u;
    prepared.commands = [device_ newIndirectCommandBufferWithDescriptor:descriptor
        maxCommandCount:capacity options:MTLResourceStorageModePrivate];
    [descriptor release];
    if (!prepared.commands) return false;
    auto function = [library_ newFunctionWithName:@"encode_indexed_icb"];
    auto arguments = [function newArgumentEncoderWithBufferIndex:0];
    [function release];
    if (!arguments) return false;
    RetainedBuffer container{[device_ newBufferWithLength:arguments.encodedLength options:MTLResourceStorageModeShared]};
    if (!container.buffer) { [arguments release]; return false; }
    [arguments setArgumentBuffer:container.buffer offset:0];
    [arguments setIndirectCommandBuffer:prepared.commands atIndex:0];
    [arguments release];
    struct Range { std::uint64_t address, length; };
    std::vector<Range> addresses;
    addresses.reserve(ranges.size());
    for (const auto &range : ranges) addresses.push_back({range.first,range.second});
    RetainedBuffer addressBuffer{[device_ newBufferWithBytes:addresses.data() length:addresses.size()*sizeof(Range)
        options:MTLResourceStorageModeShared]};
    if (!addressBuffer.buffer) return false;
    struct ICBInfo {
        std::uint64_t heap0, heap1;
        std::uint32_t stride, root, vertices, indices, primitive, rangeCount;
    } info{heaps[0] ? heaps[0]->native.gpuAddress+heaps[0]->baseOffset : 0,
        heaps[1] ? heaps[1]->native.gpuAddress+heaps[1]->baseOffset : 0,
        static_cast<std::uint32_t>(prepared.stride/4),
        static_cast<std::uint32_t>(prepared.rootOffset/4),
        static_cast<std::uint32_t>(prepared.vertexOffset/4),
        static_cast<std::uint32_t>(prepared.indexOffset/4), static_cast<std::uint32_t>(primitive),
        static_cast<std::uint32_t>(ranges.size())};
    auto reset = [submission blitCommandEncoder];
    if (!reset) return false;
    [reset waitForFence:fence];
    [reset resetCommandsInBuffer:prepared.commands withRange:NSMakeRange(0,capacity)];
    [reset updateFence:fence];
    [reset endEncoding];
    auto encoder = [submission computeCommandEncoder];
    if (!encoder) return false;
    [encoder waitForFence:fence];
    [encoder setComputePipelineState:icbPipeline_];
    [encoder setBuffer:container.buffer offset:0 atIndex:0];
    [encoder setBuffer:prepared.buffer offset:0 atIndex:1];
    [encoder setBytes:&info length:sizeof(info) atIndex:2];
    [encoder setBuffer:addressBuffer.buffer offset:0 atIndex:3];
    [encoder useResource:prepared.commands usage:MTLResourceUsageWrite];
    [encoder dispatchThreads:MTLSizeMake(count,1,1) threadsPerThreadgroup:
        MTLSizeMake(std::min<NSUInteger>(icbPipeline_.maxTotalThreadsPerThreadgroup,64),1,1)];
    [encoder updateFence:fence];
    [encoder endEncoding];
    return true;
}

}
