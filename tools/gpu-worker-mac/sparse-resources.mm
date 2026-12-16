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

std::uint64_t divUp(std::uint64_t n,std::uint64_t d){return n/d+(n%d!=0);}
bool addTiles(std::uint64_t &value,const MTLSize &s)
{
    if(!s.width||!s.height||!s.depth||s.width>UINT32_MAX||s.height>UINT32_MAX||s.depth>UINT32_MAX||
        s.width>UINT64_MAX/s.height||s.width*s.height>UINT64_MAX/s.depth)return false;
    const auto n=s.width*s.height*s.depth;
    if(n>UINT64_MAX-value)return false;value+=n;return true;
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

bool bufferTileLayout(std::uint64_t bytes,SparseTileLayout &layout)
{
    layout={};layout.buffer=true;layout.shape=MTLSizeMake(SparsePageBytes,1,1);
    layout.totalTiles=divUp(bytes,SparsePageBytes);
    if(!layout.totalTiles||layout.totalTiles>UINT32_MAX)return false;
    layout.levels.push_back(MTLSizeMake(layout.totalTiles,1,1));
    return true;
}

bool textureTileLayout(id<MTLTexture> texture,bool packed,SparseTileLayout &layout)
{
    if(!texture||texture.depth!=1)return false;
    layout={};layout.shape=[texture.device sparseTileSizeWithTextureType:texture.textureType pixelFormat:texture.pixelFormat
        sampleCount:texture.sampleCount sparsePageSize:MTLSparsePageSize64];
    if(!layout.shape.width||!layout.shape.height||layout.shape.depth!=1||texture.mipmapLevelCount>UINT32_MAX||
        texture.arrayLength>UINT32_MAX)return false;
    layout.mipLevels=static_cast<std::uint32_t>(texture.mipmapLevelCount);
    layout.arraySlices=static_cast<std::uint32_t>(texture.arrayLength);
    layout.firstPacked=packed?static_cast<std::uint32_t>(std::min(texture.firstMipmapInTail,texture.mipmapLevelCount)):layout.mipLevels;
    std::uint64_t perSlice=0;
    for(std::uint32_t level=0;level<layout.firstPacked;++level){
        const auto w=std::max<NSUInteger>(1,texture.width>>std::min(level,63u));
        const auto h=std::max<NSUInteger>(1,texture.height>>std::min(level,63u));
        const auto tiles=MTLSizeMake(divUp(w,layout.shape.width),divUp(h,layout.shape.height),1);
        if(!addTiles(perSlice,tiles))return false;
        layout.levels.push_back(tiles);
    }
    if(layout.firstPacked<layout.mipLevels){
        const auto pages=divUp(texture.tailSizeInBytes,SparsePageBytes);
        if(!pages||pages>UINT32_MAX||!addTiles(perSlice,MTLSizeMake(pages,1,1)))return false;
        layout.tailTiles=static_cast<std::uint32_t>(pages);layout.levels.push_back(MTLSizeMake(pages,1,1));
    }
    if(!layout.arraySlices||!perSlice||perSlice>UINT32_MAX/layout.arraySlices)return false;
    layout.totalTiles=perSlice*layout.arraySlices;return true;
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

bool expandSparseRegion(const SparseTileLayout &layout,const TileCoordinateWire &start,const TileRegionWire &size,
    std::vector<SparseTileRun> &runs)
{
    if(size.useBox>1||!layout.mipLevels||layout.levels.empty()||
        start.subresource>=std::uint64_t(layout.mipLevels)*layout.arraySlices)return false;
    const auto slice=start.subresource/layout.mipLevels;
    auto level=start.subresource%layout.mipLevels;
    if(level>=layout.firstPacked)level=layout.firstPacked;
    if(level>=layout.levels.size()||start.z!=0)return false;
    const auto initial=layout.levels[level];
    if(start.x>=initial.width||start.y>=initial.height)return false;
    if(!size.count)return true;
    if(size.useBox){
        if(layout.firstPacked<layout.mipLevels&&level==layout.firstPacked)return false;
        if(!size.width||!size.height||!size.depth||std::uint64_t(size.width)*size.height>UINT64_MAX/size.depth||
            std::uint64_t(size.width)*size.height*size.depth!=size.count||
            size.width>initial.width-start.x||size.height>initial.height-start.y||size.depth>layout.arraySlices-slice)return false;
        for(std::uint32_t z=0;z<size.depth;++z)for(std::uint32_t y=0;y<size.height;++y)
            runs.push_back({start.x,start.y+y,0,level,slice+z,size.width});
        return true;
    }
    auto x=start.x,y=start.y,currentSlice=slice;auto remaining=size.count;
    while(remaining){
        if(currentSlice>=layout.arraySlices||level>=layout.levels.size())return false;
        const auto shape=layout.levels[level];
        const auto n=static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining,shape.width-x));
        runs.push_back({x,y,0,level,currentSlice,n});remaining-=n;x+=n;
        if(x==shape.width){x=0;++y;if(y==shape.height){y=0;++level;
            if(level==layout.levels.size()){level=0;++currentSlice;}}}
    }
    return true;
}

bool buildSparseUpdates(const SparseTileLayout &layout,const std::vector<TileUpdateRegion> &regions,
    const std::vector<TileMappingRange> &ranges,std::uint64_t heapTiles,
    std::vector<MTL4UpdateSparseBufferMappingOperation> &buffer,
    std::vector<MTL4UpdateSparseTextureMappingOperation> &texture)
{
    std::vector<SparseTileRun> runs;std::uint64_t total=0,rangeTotal=0;
    for(const auto &region:regions){
        if(!expandSparseRegion(layout,region.start,region.size,runs)||region.size.count>UINT64_MAX-total)return false;
        total+=region.size.count;
    }
    for(const auto &range:ranges){
        if(range.reserved||(range.flags!=0&&range.flags!=1&&range.flags!=2&&range.flags!=4)||
            range.count>UINT64_MAX-rangeTotal)return false;
        const auto consumed=rangeTotal<total?std::min<std::uint64_t>(range.count,total-rangeTotal):0;
        rangeTotal+=range.count;
        if((range.flags==0||range.flags==4)&&consumed){
            const auto used=range.flags==4?1u:consumed;
            if(range.heapStart>=heapTiles||used>heapTiles-range.heapStart)return false;
        }
    }
    if(total>rangeTotal)return false;
    std::size_t regionIndex=0,rangeIndex=0;std::uint32_t runOffset=0,rangeOffset=0;
    auto emit=[&](const SparseTileRun &run,std::uint32_t offset,std::uint32_t count,
        MTLSparseTextureMappingMode mode,std::uint64_t heapOffset){
        if(layout.buffer)buffer.push_back({mode,NSMakeRange(std::uint64_t(run.x)+offset,count),heapOffset});
        else texture.push_back({mode,MTLRegionMake3D(std::uint64_t(run.x)+offset,run.y,run.z,count,1,1),
            run.level,run.slice,heapOffset});
    };
    while(regionIndex<runs.size()){
        while(rangeIndex<ranges.size()&&rangeOffset==ranges[rangeIndex].count){++rangeIndex;rangeOffset=0;}
        if(rangeIndex==ranges.size())return false;
        const auto &run=runs[regionIndex];const auto &range=ranges[rangeIndex];
        const auto count=std::min(run.count-runOffset,range.count-rangeOffset);
        if(range.flags==4){
            // REUSE_SINGLE_TILE intentionally points each virtual tile to
            // the same physical page. A native linear range would advance.
            for(std::uint32_t i=0;i<count;++i)emit(run,runOffset+i,1,MTLSparseTextureMappingModeMap,range.heapStart);
        }else if(range.flags!=2){
            emit(run,runOffset,count,range.flags==1?MTLSparseTextureMappingModeUnmap:MTLSparseTextureMappingModeMap,
                range.flags==1?0:std::uint64_t(range.heapStart)+rangeOffset);
        }
        rangeOffset+=count;runOffset+=count;
        if(runOffset==run.count){++regionIndex;runOffset=0;}
    }
    return true;
}

bool buildSparseCopies(const SparseTileLayout &destination,const SparseTileLayout &source,const TileMappingCopy &copy,
    std::vector<MTL4CopySparseBufferMappingOperation> &buffer,
    std::vector<MTL4CopySparseTextureMappingOperation> &texture)
{
    if(destination.buffer!=source.buffer)return false;
    std::vector<SparseTileRun> src,dst;
    if(!expandSparseRegion(source,copy.source,copy.size,src)||!expandSparseRegion(destination,copy.destination,copy.size,dst))return false;
    const bool same=&destination==&source;
    const auto position=[](const SparseTileRun &run){return std::tie(run.slice,run.level,run.z,run.y,run.x);};
    if(same&&!src.empty()&&!dst.empty()&&position(src.front())==position(dst.front()))return true;
    std::size_t s=0,d=0;std::uint32_t so=0,doff=0;
    while(s<src.size()&&d<dst.size()){
        const auto &a=src[s],&b=dst[d];auto count=std::min(a.count-so,b.count-doff);
        if(same&&a.slice==b.slice&&a.level==b.level&&a.z==b.z&&a.y==b.y){
            const auto x=a.x+so,y=b.x+doff;
            if(x!=y)count=std::min(count,x<y?y-x:x-y);
        }
        if(destination.buffer)buffer.push_back({NSMakeRange(std::uint64_t(a.x)+so,count),std::uint64_t(b.x)+doff});
        else{
            const bool aTail=source.firstPacked<source.mipLevels&&a.level==source.firstPacked;
            const bool bTail=destination.firstPacked<destination.mipLevels&&b.level==destination.firstPacked;
            if(aTail!=bTail)return false;
            texture.push_back({MTLRegionMake3D(std::uint64_t(a.x)+so,a.y,a.z,count,1,1),a.level,a.slice,
                MTLOriginMake(std::uint64_t(b.x)+doff,b.y,b.z),b.level,b.slice});
        }
        so+=count;doff+=count;
        if(so==a.count){++s;so=0;}if(doff==b.count){++d;doff=0;}
    }
    if(s!=src.size()||d!=dst.size())return false;
    if(same&&!src.empty()&&position(src.front())<position(dst.front())){
        std::reverse(buffer.begin(),buffer.end());
        std::reverse(texture.begin(),texture.end());
    }
    return true;
}

namespace {
bool flatTile(const SparseTileLayout &layout,NSUInteger level,NSUInteger slice,MTLOrigin origin,
    NSUInteger count,std::uint64_t &index)
{
    if(level>=layout.levels.size()||slice>=layout.arraySlices||!count)return false;
    const auto shape=layout.levels[level];
    if(origin.x>=shape.width||count>shape.width-origin.x||origin.y>=shape.height||origin.z>=shape.depth)
        return false;
    index=std::uint64_t(slice)*(layout.totalTiles/layout.arraySlices);
    for(NSUInteger i=0;i<level;++i){const auto s=layout.levels[i];index+=std::uint64_t(s.width)*s.height*s.depth;}
    index+=(std::uint64_t(origin.z)*shape.height+origin.y)*shape.width+origin.x;
    return index<layout.totalTiles&&count<=layout.totalTiles-index;
}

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
