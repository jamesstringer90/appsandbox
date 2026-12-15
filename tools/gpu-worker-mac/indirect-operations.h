#pragma once
#import <Metal/Metal.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>
#include <utility>
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>
#define ASB_D3D12_VALID_COMPUTE_GRID(x,y,z,limit) \
    ((y)<=(limit)&&(z)<=(limit)&&((x)<=(limit)||((y)==1&&(z)==1)))
namespace asb {
struct BufferResource;
struct NativeRootSignature;
struct ExecuteIndirectCommand;
struct IndirectArgument;
class MetalDevice;
class NativeTransientStorage;

struct NativeIndirectEncoding {
    const MetalDevice &device;
    id<MTL4ComputeCommandEncoder> encoder;
    id<MTL4ArgumentTable> table;
    NativeTransientStorage &storage;
    std::function<void(id<MTLResource>)> resource;
    std::vector<id<MTLBuffer>> &retained;
    MTL4VisibilityOptions visibility;
};

struct SparseRootRange {std::uint64_t base,end,map;};
static_assert(sizeof(SparseRootRange)==24);

NSRange indirectRootBindingRange(const IndirectArgument &,const NativeRootSignature &,std::size_t rootBytes);

struct IndirectCaptureLayout {
    std::uint32_t vertices,records,stride;
};

struct PreparedIndirect {
    static constexpr NSUInteger meshRecordBytes=64,captureHeaderOffset=48;
    id<MTLBuffer> buffer = nil;
    id<MTLIndirectCommandBuffer> commands = nil;
    id<MTLBuffer> meshArguments = nil;
    NSUInteger stride = 0, rootOffset = 0, vertexOffset = 0, indexOffset = 64;
    bool dynamicIndex = false;
    MTLSize objectThreads{1,1,1}, meshThreads{1,1,1};
    ~PreparedIndirect() { [meshArguments release]; [commands release]; [buffer release]; }
};

struct PreparedPrimitiveAssembly {
    id<MTLBuffer> indices=nil,arguments=nil;
    NSUInteger indexOffset=0,indexLength=0,argumentOffset=0;
    static constexpr NSUInteger meshOffset=32;
};
enum class PrimitiveAssemblyMode : std::uint32_t { Strip, Fan, List };

class IndirectOperations {
public:
    explicit IndirectOperations(id<MTLDevice> device) : device_(device) {}
    ~IndirectOperations();
    bool prepare(id<MTLCommandBuffer> submission, const ExecuteIndirectCommand &command,
        const std::vector<IndirectArgument> &arguments, const BufferResource &input,
        const BufferResource *count, const NativeRootSignature &root,
        const std::vector<std::byte> &rootBytes, const std::vector<SparseRootRange> &sparseRanges,
        const void *vertexBytes, std::size_t vertexSize,
        id<MTLFence> fence, bool wait, id<MTLBuffer> predicate, PreparedIndirect &output,bool sharedArguments=false,
        NativeIndirectEncoding *native=nullptr);
    bool prepareMeshCommands(id<MTLCommandBuffer>, PreparedIndirect &, std::uint32_t count,
        const IRRuntimeDrawInfo &, std::uint32_t minimumVertices,
        std::uint32_t overlap,const std::vector<std::pair<std::uint64_t,std::uint64_t>> &,id<MTLFence>,
        IndirectCaptureLayout capture,std::uint32_t patchWidth);
    bool encodeIndexedCommands(id<MTLCommandBuffer>, PreparedIndirect &, std::uint32_t count,
        MTLPrimitiveType, const BufferResource * const heaps[2],
        const std::vector<std::pair<std::uint64_t,std::uint64_t>> &ranges,
        id<MTLFence>);
    static constexpr std::uint32_t listCutBlock=512;
    bool summarizeListCuts(id<MTLCommandBuffer>,id<MTLBuffer> source,NSUInteger offset,std::uint32_t count,
        id<MTLFence>,PreparedIndirect &summary);
    bool assemblePrimitives(id<MTLCommandBuffer>,id<MTLBuffer> source,NSUInteger offset,NSUInteger length,
        std::uint32_t elementBytes,std::uint32_t cut,std::uint32_t vertices,std::uint32_t count,
        std::uint32_t instances,std::int32_t baseVertex,std::uint32_t baseInstance,std::uint32_t meshStride,
        PrimitiveAssemblyMode mode,bool projectAdjacency,std::uint32_t firstVertex,
        id<MTLBuffer> predicate,id<MTLFence>,bool wait,NativeTransientStorage &,PreparedPrimitiveAssembly &,IndirectCaptureLayout capture);
    id<MTLBuffer> prepareStreamDraw(id<MTLCommandBuffer>,const BufferResource &,std::uint64_t,
        std::uint32_t,std::uint32_t,id<MTLFence>,bool);
    id<MTLBuffer> capturePredicate(id<MTLCommandBuffer>, const BufferResource &, std::uint64_t offset,
        std::uint32_t operation, id<MTLFence>, bool wait);
    bool copyCoherentBuffer(const MetalDevice &,id<MTL4ComputeCommandEncoder>,id<MTL4ArgumentTable>,
        id<MTLBuffer> source,NSUInteger sourceOffset,id<MTLBuffer> destination,NSUInteger destinationOffset,
        NSUInteger bytes,std::uint64_t predicateAddress,std::uint64_t bytesAddress);
    bool conditionalCopy(id<MTLCommandBuffer>, id<MTLBuffer> source, NSUInteger sourceOffset,
        id<MTLBuffer> destination, NSUInteger destinationOffset, NSUInteger length,
        id<MTLBuffer> predicate, id<MTLFence>, bool wait);
    bool copyBufferPitched(id<MTLCommandBuffer>, id<MTLBuffer> source, NSUInteger sourceOffset,
        NSUInteger sourceRowPitch, NSUInteger sourceImagePitch,
        id<MTLBuffer> destination, NSUInteger destinationOffset, NSUInteger destinationRowPitch,
        NSUInteger destinationImagePitch, NSUInteger rowBytes, NSUInteger rows, NSUInteger depth,
        id<MTLBuffer> predicate, id<MTLFence>, bool wait);
private:
    bool ensureLibrary();
    bool ensurePipeline(const char *name, id<MTLComputePipelineState> &pipeline,
        MTLFunctionConstantValues *constants = nil);
    bool ensureModernPipeline(const MetalDevice &,NSString *,id<MTLComputePipelineState> &);
    id<MTLBuffer> effectiveCount(id<MTLCommandBuffer>, const ExecuteIndirectCommand &,
        const BufferResource *counter, id<MTLBuffer> predicate, id<MTLFence>, bool wait,NativeIndirectEncoding *native=nullptr);
    bool copyPredicatedWords(id<MTLCommandBuffer>,id<MTLBuffer>,NSUInteger,id<MTLBuffer>,NSUInteger,
        NSUInteger,id<MTLBuffer> predicate,id<MTLFence>,bool wait);
    id<MTLDevice> device_;
    id<MTLLibrary> library_=nil,atomicCopyLibrary_=nil;
    id<MTLComputePipelineState> indirectCountPipeline_=nil,copyWordsPipeline_=nil,streamDrawPipeline_=nil;
    id<MTLComputePipelineState> modernIndirectCountPipeline_=nil,modernPipeline_=nil;
    id<MTLComputePipelineState> coherentCopyPipelines_[2]{};
    id<MTLComputePipelineState> meshPipeline_=nil;
    id<MTLComputePipelineState> pipeline_ = nil, predicatePipeline_ = nil, icbPipeline_ = nil;
    id<MTLComputePipelineState> copyPipelines_[2]{};
    id<MTLComputePipelineState> listCuts_=nil,stripSummary_=nil,stripPrefix_=nil,stripPropagate_=nil,stripEmit_=nil,segmentedSummary_=nil;
};
}
