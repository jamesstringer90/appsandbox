#pragma once
#import <Metal/Metal.h>
#include "../transport/device-protocol.h"
#include <vector>
#include <map>
#include <memory>

namespace asb {
class MetalDevice;
class NativeMemoryCharge;
constexpr std::uint64_t SparsePageBytes=65536;
// Metadata only for retaining the native heap while virtual pages point
// to it. Actual page-table changes are always made by Metal4.
struct SparseBackingSpan { std::uint64_t end,heap; };
using SparseBackingMap=std::map<std::uint64_t,SparseBackingSpan>;
struct SparseBacking {
    SparseBackingMap spans;
    std::vector<std::shared_ptr<NativeMemoryCharge>> memory;
};
struct SparseResidencyBuffer {
    id<MTLBuffer> native=nil;
    std::shared_ptr<NativeMemoryCharge> memory;
    ~SparseResidencyBuffer(){[native release];}
};
struct SparseResidencyOperation {
    id<MTLBuffer> destination=nil,source=nil;
    NSUInteger destinationOffset=0,sourceOffset=0,bytes=0;
    std::uint8_t value=0;
};
struct SparseTileLayout {
    bool buffer=false;
    std::uint32_t mipLevels=1,arraySlices=1,firstPacked=1,tailTiles=0;
    std::uint64_t totalTiles=0;
    MTLSize shape{};
    // Standard mip tile dimensions, followed by exactly one physical
    // tail level when the native texture has packed mips.
    std::vector<MTLSize> levels;
    std::shared_ptr<const SparseBacking> backing;
    std::shared_ptr<SparseResidencyBuffer> residency;
    const SparseBackingMap &backingSpans() const {
        static const SparseBackingMap empty;
        return backing?backing->spans:empty;
    }
};
struct SparseTileRun {
    std::uint32_t x,y,z,level,slice,count;
};

bool bufferTileLayout(std::uint64_t bytes,SparseTileLayout &);
bool textureTileLayout(id<MTLTexture>,bool packed,SparseTileLayout &);
bool initializeSparseResidency(const MetalDevice &,SparseTileLayout &);
id<MTLBuffer> newSparseBuffer(id<MTLDevice>,const TextureDescription &,SparseTileLayout &);
id<MTLTexture> newSparseTexture(id<MTLDevice>,const TextureDescription &,SparseTileLayout &);
bool expandSparseRegion(const SparseTileLayout &,const TileCoordinateWire &,const TileRegionWire &,
    std::vector<SparseTileRun> &);
bool unmappedSparseTile(const SparseTileLayout &,const SparseTileRun &,std::uint32_t);
bool buildSparseUpdates(const SparseTileLayout &,const std::vector<TileUpdateRegion> &,
    const std::vector<TileMappingRange> &,std::uint64_t heapTiles,
    std::vector<MTL4UpdateSparseBufferMappingOperation> &,
    std::vector<MTL4UpdateSparseTextureMappingOperation> &);
bool buildSparseCopies(const SparseTileLayout &,const SparseTileLayout &,const TileMappingCopy &,
    std::vector<MTL4CopySparseBufferMappingOperation> &,
    std::vector<MTL4CopySparseTextureMappingOperation> &);
bool stageSparseBackingUpdate(const SparseTileLayout &,std::uint64_t heap,
    const std::vector<MTL4UpdateSparseBufferMappingOperation> &,
    const std::vector<MTL4UpdateSparseTextureMappingOperation> &,SparseBackingMap &,std::vector<SparseResidencyOperation> &);
bool stageSparseBackingCopy(const SparseTileLayout &,const SparseTileLayout &,
    const std::vector<MTL4CopySparseBufferMappingOperation> &,
    const std::vector<MTL4CopySparseTextureMappingOperation> &,SparseBackingMap &,std::vector<SparseResidencyOperation> &);
} // namespace asb
