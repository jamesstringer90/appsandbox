#pragma once
#import <Metal/Metal.h>
#include "../transport/device-protocol.h"
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace asb {
class MetalDevice;
class NativeMemoryCharge;
struct NativeQueryHeap {
    std::uint32_t type = 0, count = 0;
    id<MTLBuffer> visibility = nil;
    id<MTLComputePipelineState> visibilityAccumulator=nil,visibilityNormalize=nil;
    id<MTLBuffer> statistics=nil;
    id<MTLComputePipelineState> statisticsAccumulator=nil,statisticsResolver=nil;
    id<MTLComputePipelineState> statisticsClipper=nil;
    id<MTLBuffer> streamOutput=nil;
    id<MTLBuffer> videoDecode=nil;
    id<MTLComputePipelineState> streamOutputAccumulator=nil,streamOutputAssembler=nil;
    std::vector<id<MTL4CounterHeap>> timestamps;
    std::uint32_t timestampChunkEntries = 0;
    std::shared_ptr<NativeMemoryCharge> memory;
    ~NativeQueryHeap() { [visibility release];[visibilityAccumulator release];[visibilityNormalize release];
        [statistics release];[statisticsAccumulator release];[statisticsResolver release];[statisticsClipper release];
        [streamOutput release];[streamOutputAccumulator release];[streamOutputAssembler release];[videoDecode release];
        for(auto heap:timestamps)[heap release]; }
    id<MTLBuffer> allocation() const noexcept
    {
        return visibility ? visibility : statistics ? statistics : streamOutput ? streamOutput : videoDecode;
    }
    bool accepts(std::uint32_t queryType) const noexcept;
};
using QueryTable = std::unordered_map<std::uint64_t, std::shared_ptr<NativeQueryHeap>>;
std::shared_ptr<NativeQueryHeap> newQueryHeap(const MetalDevice &, std::uint32_t type, std::uint32_t count);
bool resetVisibilityCounter(id<MTLCommandBuffer>,id<MTLBuffer>,NSUInteger offset,id<MTLFence>,bool wait);
bool resetVisibility(id<MTLCommandBuffer>, const NativeQueryHeap &, std::uint32_t index,
                     id<MTLFence>, bool wait);
bool accumulateVisibility(id<MTLCommandBuffer>,const NativeQueryHeap &,std::uint32_t,id<MTLBuffer>,
    id<MTLFence>,bool wait,std::uint32_t sampleWeight);
bool resolveVisibility(id<MTLCommandBuffer>,const NativeQueryHeap &,std::uint32_t type,std::uint32_t first,
    std::uint32_t count,id<MTLBuffer> destination,NSUInteger offset,id<MTLFence>,bool wait);
bool resetStatistics(id<MTLCommandBuffer>,id<MTLBuffer>,NSUInteger offset,id<MTLFence>,bool wait);
enum class GeometryStatisticsMode : std::uint32_t { None, Emissions, Synthetic, CullDistance };
bool accumulateStatistics(id<MTLCommandBuffer>,const NativeQueryHeap &,std::uint32_t index,id<MTLBuffer>,
    id<MTLFence>,bool wait,GeometryStatisticsMode=GeometryStatisticsMode::None);
bool resolveStatistics(id<MTLCommandBuffer>,const NativeQueryHeap &,std::uint32_t type,std::uint32_t first,
    std::uint32_t count,id<MTLBuffer> destination,NSUInteger offset,id<MTLFence>,bool wait);
bool resetStreamOutput(id<MTLCommandBuffer>,const NativeQueryHeap &,std::uint32_t index,
    id<MTLFence>,bool wait);
bool resetStreamOutputScratch(id<MTLCommandBuffer>,id<MTLBuffer>,id<MTLFence>,bool wait);
struct StreamOutputArguments {
    std::uint64_t buffers[4],counters[4];
    std::uint32_t lengths[4];
};
static_assert(sizeof(StreamOutputArguments)==80);
struct StreamOutputCapacity {
    std::uint32_t stream[4],bytesPerPrimitive[4];
};
id<MTLComputePipelineState> newStreamOutputCapacityPipeline(id<MTLDevice>);
struct StreamOutputCompaction {
    StreamOutputArguments destination,source;
    std::uint32_t destinationStride[4],sourceStride[4],payloadBytes[4];
    std::uint32_t rawPrimitives,primitiveVertices,markerSlot,markerOffset;
    std::uint32_t declaredMask,boundMask,groupCount,directCapture;
    std::uint32_t sourceOffsets[4],markerValue;
    std::uint32_t skippedWords[4][4];
    std::uint64_t domainPayload;
    std::uint32_t domainStride,domainRecords,packed;
};
bool initializeStreamOutputCapture(id<MTLCommandBuffer>,id<MTLBuffer>,std::uint32_t records,std::uint32_t stride,
    std::uint32_t instances,id<MTLFence>,bool wait,id<MTLBuffer> indirect,NSUInteger offset);
id<MTLComputePipelineState> newStreamOutputCompactionPipeline(id<MTLDevice>,bool scatter);
bool compactStreamOutput(id<MTLCommandBuffer>,id<MTLComputePipelineState> scan,id<MTLComputePipelineState> scatter,
    StreamOutputCompaction,id<MTLBuffer> snapshot,const std::vector<id<MTLResource>> &,id<MTLFence>);
bool constrainStreamOutputCapacity(id<MTLCommandBuffer>,id<MTLComputePipelineState>,
    const StreamOutputArguments &,const StreamOutputCapacity &,id<MTLBuffer> snapshot,
    id<MTLBuffer> destination,id<MTLFence>);
struct StreamOutputAssembly {
    std::uint32_t topology,stripCut,indexed,indexElementBytes;
    std::uint32_t indirect,reserved;
    std::uint64_t indexOffset,indexLength;
};
// Count the actual IA vertices/indices and primitive restart segments
// only for the native vertex passthrough case (no user GS).
bool countStreamOutputAssembly(id<MTLCommandBuffer>,const NativeQueryHeap &,id<MTLBuffer> scratch,
    const StreamOutputAssembly &,id<MTLBuffer> indices,id<MTLBuffer> indirectDraw,NSUInteger indirectOffset,
    const std::uint32_t *directDraw,id<MTLFence>,bool wait);
struct StreamOutputAccounting {
    std::uint64_t counterAddresses[4];
    std::uint32_t bytesPerPrimitive[4];
    std::uint32_t declarationMask,boundMask,stream,primitiveCopies;
};
bool accumulateStreamOutput(id<MTLCommandBuffer>,const NativeQueryHeap &,std::uint32_t index,
    id<MTLBuffer> scratch,id<MTLBuffer> snapshot,const StreamOutputAccounting &,
    const std::vector<id<MTLResource>> &counters,id<MTLFence>,bool wait);
bool resolveStreamOutput(id<MTLCommandBuffer>,const NativeQueryHeap &,std::uint32_t first,
    std::uint32_t count,id<MTLBuffer> destination,NSUInteger offset,id<MTLFence>,bool wait);
struct GraphicsStatisticsDraw {
    std::uint32_t vertices,instances,vertexStart,instanceStart,topology,depthClip;
    bool indexed=false;
    std::uint32_t captureStart=0,captureVertices=0,indexedPrimitiveCount=0;
    std::vector<std::uint32_t> lookup{},primitiveIndices{};
};
bool prepareIndexedGraphicsStatistics(GraphicsStatisticsDraw &,const void *indices,std::size_t bytes,
    std::uint32_t elementBytes,std::uint32_t stripCut,bool capturePositions);
std::uint32_t graphicsInputPrimitiveCount(const GraphicsStatisticsDraw &);
bool graphicsStatisticsSize(const GraphicsStatisticsDraw &,std::uint64_t &bytes);
bool initializeGraphicsStatistics(id<MTLCommandBuffer>,id<MTLBuffer>,const GraphicsStatisticsDraw &,
    id<MTLFence>,bool wait);
bool clipGraphicsStatistics(id<MTLCommandBuffer>,const NativeQueryHeap &,id<MTLBuffer>,const GraphicsStatisticsDraw &,
    id<MTLFence>,bool wait);
struct MeshStatisticsDraw {
    std::uint32_t groups,vertices,primitives,primitiveVertices,depthClip;
    std::uint32_t geometryStream=UINT32_MAX;
    std::uint64_t iaVertices=0,iaPrimitives=0;
    bool capturesCull=false;
    std::uint32_t clipCount=0;
};
bool meshStatisticsSize(const MeshStatisticsDraw &,std::uint64_t &bytes,std::uint32_t &stride);
bool initializeMeshStatistics(id<MTLCommandBuffer>,id<MTLBuffer>,const MeshStatisticsDraw &,id<MTLFence>,bool wait);
bool clipMeshStatistics(id<MTLCommandBuffer>,const NativeQueryHeap &,id<MTLBuffer>,const MeshStatisticsDraw &,id<MTLFence>,bool wait);
} // namespace asb
