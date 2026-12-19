#include "sparse-resources.h"
#include "metal-core.h"
#include "texture-resources.h"
#include <algorithm>
#include <cstddef>
#include <tuple>

namespace asb {
namespace {
id<MTLBuffer> createPlacementSparseBuffer(id<MTLDevice> device,std::uint64_t bytes)
{
    const auto aligned=(bytes+0xffffu)&~std::uint64_t{0xffffu};
    return [device newBufferWithLength:aligned options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeUntracked
        placementSparsePageSize:MTLSparsePageSize64];
}
}

bool initializeSparseResidency(const MetalDevice &owner,SparseTileLayout &layout)
{
    auto device=owner.native();
    if(!device||!layout.totalTiles||layout.totalTiles>UINT32_MAX||!layout.arraySlices||
        layout.levels.empty()||layout.levels.size()>15)return false;
    SparseResidencyHeader header{};
    header.shape[0]=static_cast<std::uint32_t>(layout.shape.width);
    header.shape[1]=static_cast<std::uint32_t>(layout.shape.height);
    header.shape[2]=static_cast<std::uint32_t>(layout.shape.depth);
    header.firstPacked=layout.firstPacked;header.mipLevels=layout.mipLevels;header.arraySlices=layout.arraySlices;
    header.tilesPerSlice=static_cast<std::uint32_t>(layout.totalTiles/layout.arraySlices);
    header.tileCount=static_cast<std::uint32_t>(layout.totalTiles);header.tailTiles=layout.tailTiles;
    header.flags=layout.buffer?SparseResidencyIsBuffer:0;
    header.levelCount=static_cast<std::uint32_t>(layout.levels.size());
    std::uint64_t first=0;
    for(std::size_t i=0;i<layout.levels.size();++i){
        const auto level=layout.levels[i];
        if(first>UINT32_MAX)return false;
        header.levels[i]={static_cast<std::uint32_t>(first),static_cast<std::uint32_t>(level.width),
            static_cast<std::uint32_t>(level.height),static_cast<std::uint32_t>(level.depth)};
        first+=std::uint64_t(level.width)*level.height*level.depth;
    }
    if(first!=header.tilesPerSlice)return false;
    const auto bytes=sizeof(header)+((layout.totalTiles+3)&~std::uint64_t(3));
    if(bytes>device.maxBufferLength)return false;
    auto storage=std::make_shared<SparseResidencyBuffer>();
    storage->native=owner.newBuffer(bytes,MTLResourceStorageModeShared|MTLResourceHazardTrackingModeTracked,storage->memory);
    if(!storage->native||!storage->native.contents)return false;
    std::memset(storage->native.contents,0,bytes);
    std::memcpy(storage->native.contents,&header,sizeof(header));
    layout.residency=std::move(storage);
    return true;
}

bool textureTileLayout(id<MTLTexture> texture,bool packed,SparseTileLayout &layout)
{
    if(!texture||texture.depth!=1)return false;
    layout={};const auto shape=[texture.device sparseTileSizeWithTextureType:texture.textureType pixelFormat:texture.pixelFormat
        sampleCount:texture.sampleCount sparsePageSize:MTLSparsePageSize64];
    layout.shape={shape.width,shape.height,shape.depth};
    if(!layout.shape.width||!layout.shape.height||layout.shape.depth!=1||texture.mipmapLevelCount>UINT32_MAX||
        texture.arrayLength>UINT32_MAX)return false;
    layout.mipLevels=static_cast<std::uint32_t>(texture.mipmapLevelCount);
    layout.arraySlices=static_cast<std::uint32_t>(texture.arrayLength);
    layout.firstPacked=packed?static_cast<std::uint32_t>(std::min(texture.firstMipmapInTail,texture.mipmapLevelCount)):layout.mipLevels;
    return buildTextureTileLayout(layout,texture.width,texture.height,
        layout.firstPacked<layout.mipLevels?texture.tailSizeInBytes:0);
}

id<MTLBuffer> newSparseBuffer(id<MTLDevice> device,const TextureDescription &description,SparseTileLayout &layout)
{
    if(!device||description.dimension!=1||description.layout!=1||!description.width||
        description.width>UINT64_MAX-(SparsePageBytes-1)||description.width>device.maxBufferLength)return nil;
    auto buffer=createPlacementSparseBuffer(device,description.width);
    if(!buffer||!buffer.sparseBufferTier){[buffer release];return nil;}
    try{if(!bufferTileLayout(description.width,layout)){[buffer release];return nil;}}
    catch(...){[buffer release];throw;}
    return buffer;
}

id<MTLTexture> newSparseTexture(id<MTLDevice> device,const TextureDescription &description,SparseTileLayout &layout)
{
    if(!device||description.dimension!=3||description.layout!=2)return nil;
    auto descriptor=newTextureDescriptor(device,description,
        MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeUntracked,true);
    if(!descriptor)return nil;
    auto texture=[device newTextureWithDescriptor:descriptor];[descriptor release];
    if(!texture||!texture.sparseTextureTier){[texture release];return nil;}
    try{if(!textureTileLayout(texture,true,layout)){[texture release];return nil;}}
    catch(...){[texture release];throw;}
    return texture;
}

bool buildSparseUpdates(const SparseTileLayout &layout,const std::vector<TileUpdateRegion> &regions,
    const std::vector<TileMappingRange> &ranges,std::uint64_t heapTiles,
    std::vector<MTL4UpdateSparseBufferMappingOperation> &buffer,
    std::vector<MTL4UpdateSparseTextureMappingOperation> &texture)
{
    auto emit=[&](const SparseTileRun &run,std::uint32_t offset,std::uint32_t count,
        bool map,std::uint64_t heapOffset){
        const auto mode=map?MTLSparseTextureMappingModeMap:MTLSparseTextureMappingModeUnmap;
        if(layout.buffer)buffer.push_back({mode,NSMakeRange(std::uint64_t(run.x)+offset,count),heapOffset});
        else texture.push_back({mode,MTLRegionMake3D(std::uint64_t(run.x)+offset,run.y,run.z,count,1,1),
            run.level,run.slice,heapOffset});
    };
    return visitSparseUpdates(layout,regions,ranges,heapTiles,emit);
}

bool buildSparseCopies(const SparseTileLayout &destination,const SparseTileLayout &source,const TileMappingCopy &copy,
    std::vector<MTL4CopySparseBufferMappingOperation> &buffer,
    std::vector<MTL4CopySparseTextureMappingOperation> &texture)
{
    return visitSparseCopies(destination,source,copy,[&](const SparseTileRun &a,std::uint32_t so,
        const SparseTileRun &b,std::uint32_t doff,std::uint32_t count){
        if(destination.buffer)buffer.push_back({NSMakeRange(std::uint64_t(a.x)+so,count),std::uint64_t(b.x)+doff});
        else{
            texture.push_back({MTLRegionMake3D(std::uint64_t(a.x)+so,a.y,a.z,count,1,1),a.level,a.slice,
                MTLOriginMake(std::uint64_t(b.x)+doff,b.y,b.z),b.level,b.slice});
        }
    });
}

namespace {
void replaceBacking(SparseBackingMap &map,std::uint64_t first,std::uint64_t count,std::uint64_t heap)
{
    if(!count)return;
    const auto end=first+count;
    auto it=map.upper_bound(first);
    if(it!=map.begin()){
        auto previous=std::prev(it);
        if(previous->second.end>first)it=previous;
    }
    while(it!=map.end()&&it->first<end){
        const auto start=it->first;const auto span=it->second;
        it=map.erase(it);
        if(start<first)map.emplace(start,SparseBackingSpan{first,span.heap});
        if(span.end>end)map.emplace(end,SparseBackingSpan{span.end,span.heap});
    }
    if(!heap)return;
    auto inserted=map.emplace(first,SparseBackingSpan{end,heap}).first;
    if(inserted!=map.begin()){
        auto previous=std::prev(inserted);
        if(previous->second.end==inserted->first&&previous->second.heap==heap){
            previous->second.end=inserted->second.end;map.erase(inserted);inserted=previous;
        }
    }
    auto next=std::next(inserted);
    if(next!=map.end()&&inserted->second.end==next->first&&next->second.heap==heap){
        inserted->second.end=next->second.end;map.erase(next);
    }
}

void copyBacking(SparseBackingMap &destination,const SparseBackingMap &source,
    std::uint64_t dst,std::uint64_t src,std::uint64_t count)
{
    replaceBacking(destination,dst,count,0);
    const auto end=src+count;
    auto it=source.upper_bound(src);
    if(it!=source.begin()){auto previous=std::prev(it);if(previous->second.end>src)it=previous;}
    for(;it!=source.end()&&it->first<end;++it){
        const auto first=std::max(src,it->first),last=std::min(end,it->second.end);
        if(first<last)replaceBacking(destination,dst+first-src,last-first,it->second.heap);
    }
}
}

bool unmappedSparseTile(const SparseTileLayout &layout,const SparseTileRun &run,std::uint32_t offset)
{
    std::uint64_t first=0;
    if(!layout.residency||offset>=run.count||
        !flatTile(layout,run.level,run.slice,MTLOriginMake(run.x,run.y,run.z),run.count,first))return false;
    const auto &spans=layout.backingSpans();
    const auto next=spans.upper_bound(first+offset);
    return next==spans.begin()||std::prev(next)->second.end<=first+offset;
}

bool stageSparseBackingUpdate(const SparseTileLayout &layout,std::uint64_t heap,
    const std::vector<MTL4UpdateSparseBufferMappingOperation> &buffer,
    const std::vector<MTL4UpdateSparseTextureMappingOperation> &texture,SparseBackingMap &output,std::vector<SparseResidencyOperation> &residency)
{
    output=layout.backingSpans();residency.clear();
    if(!layout.residency)return false;
    auto record=[&](std::uint64_t first,std::uint64_t count,MTLSparseTextureMappingMode mode){
        if(count)residency.push_back({layout.residency->native,nil,sizeof(SparseResidencyHeader)+first,0,
            static_cast<NSUInteger>(count),static_cast<std::uint8_t>(mode==MTLSparseTextureMappingModeMap)});
    };
    for(const auto &op:buffer){
        if(op.bufferRange.location>layout.totalTiles||op.bufferRange.length>layout.totalTiles-op.bufferRange.location)
            return false;
        replaceBacking(output,op.bufferRange.location,op.bufferRange.length,
            op.mode==MTLSparseTextureMappingModeMap?heap:0);
        record(op.bufferRange.location,op.bufferRange.length,op.mode);
    }
    for(const auto &op:texture){
        std::uint64_t first=0;
        if(op.textureRegion.size.height!=1||op.textureRegion.size.depth!=1||
            !flatTile(layout,op.textureLevel,op.textureSlice,op.textureRegion.origin,op.textureRegion.size.width,first))
            return false;
        replaceBacking(output,first,op.textureRegion.size.width,op.mode==MTLSparseTextureMappingModeMap?heap:0);
        record(first,op.textureRegion.size.width,op.mode);
    }
    return true;
}

bool stageSparseBackingCopy(const SparseTileLayout &destination,const SparseTileLayout &source,
    const std::vector<MTL4CopySparseBufferMappingOperation> &buffer,
    const std::vector<MTL4CopySparseTextureMappingOperation> &texture,SparseBackingMap &output,std::vector<SparseResidencyOperation> &residency)
{
    output=destination.backingSpans();residency.clear();
    if(!destination.residency||!source.residency)return false;
    auto record=[&](std::uint64_t dst,std::uint64_t src,std::uint64_t count){
        if(count)residency.push_back({destination.residency->native,source.residency->native,
            sizeof(SparseResidencyHeader)+dst,sizeof(SparseResidencyHeader)+src,static_cast<NSUInteger>(count),0});
    };
    for(const auto &op:buffer){
        if(op.sourceRange.location>source.totalTiles||op.sourceRange.length>source.totalTiles-op.sourceRange.location||
            op.destinationOffset>destination.totalTiles||op.sourceRange.length>destination.totalTiles-op.destinationOffset)
            return false;
        copyBacking(output,source.backingSpans(),op.destinationOffset,op.sourceRange.location,op.sourceRange.length);
        record(op.destinationOffset,op.sourceRange.location,op.sourceRange.length);
    }
    for(const auto &op:texture){
        std::uint64_t src=0,dst=0;
        if(op.sourceRegion.size.height!=1||op.sourceRegion.size.depth!=1||
            !flatTile(source,op.sourceLevel,op.sourceSlice,op.sourceRegion.origin,op.sourceRegion.size.width,src)||
            !flatTile(destination,op.destinationLevel,op.destinationSlice,op.destinationOrigin,op.sourceRegion.size.width,dst))
            return false;
        copyBacking(output,source.backingSpans(),dst,src,op.sourceRegion.size.width);
        record(dst,src,op.sourceRegion.size.width);
    }
    return true;
}
} // namespace asb
