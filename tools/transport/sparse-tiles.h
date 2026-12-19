#pragma once
#include "command-stream.h"
#include <algorithm>
#include <cstring>
#include <tuple>
#include <vector>

namespace asb {
constexpr std::uint64_t SparsePageBytes=65536;
struct SparseTileShape {
    std::uint64_t width,height,depth;
};
struct SparseTileLayoutBase {
    bool buffer=false;
    std::uint32_t mipLevels=1,arraySlices=1,firstPacked=1,tailTiles=0;
    std::uint64_t totalTiles=0;
    SparseTileShape shape{};
    std::vector<SparseTileShape> levels;
};
struct SparseTileRun {
    std::uint32_t x,y,z,level,slice,count;
};

inline std::uint64_t sparseDivUp(std::uint64_t n,std::uint64_t d){return n/d+(n%d!=0);}
template<class Layout>
inline bool bufferTileLayout(std::uint64_t bytes,Layout &layout)
{
    layout={};layout.buffer=true;layout.shape={SparsePageBytes,1,1};
    layout.totalTiles=sparseDivUp(bytes,SparsePageBytes);
    if(!layout.totalTiles||layout.totalTiles>UINT32_MAX)return false;
    layout.levels.push_back({layout.totalTiles,1,1});
    return true;
}

inline bool buildTextureTileLayout(SparseTileLayoutBase &layout,std::uint64_t width,std::uint64_t height,
    std::uint64_t tailBytes)
{
    if(!layout.shape.width||!layout.shape.height||layout.shape.depth!=1||!layout.arraySlices||
        !layout.mipLevels||layout.firstPacked>layout.mipLevels||!layout.levels.empty())return false;
    std::uint64_t perSlice=0;
    for(std::uint32_t level=0;level<layout.firstPacked;++level){
        const auto w=sparseDivUp(std::max<std::uint64_t>(1,width>>std::min(level,63u)),layout.shape.width);
        const auto h=sparseDivUp(std::max<std::uint64_t>(1,height>>std::min(level,63u)),layout.shape.height);
        if(w>(UINT32_MAX-perSlice)/h)return false;
        perSlice+=w*h;
        layout.levels.push_back({w,h,1});
    }
    if(layout.firstPacked<layout.mipLevels){
        const auto pages=sparseDivUp(tailBytes,SparsePageBytes);
        if(!pages||pages>UINT32_MAX-perSlice)return false;
        layout.tailTiles=static_cast<std::uint32_t>(pages);layout.levels.push_back({pages,1,1});
        perSlice+=pages;
    }
    if(!perSlice||perSlice>UINT32_MAX/layout.arraySlices)return false;
    layout.totalTiles=perSlice*layout.arraySlices;return true;
}

inline bool expandSparseRegion(const SparseTileLayoutBase &layout,const TileCoordinateWire &start,const TileRegionWire &size,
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

template<class Emit>
inline bool visitTextureTileCopies(const CopyTilesCommand &c,const SparseTileLayoutBase &layout,
    const std::vector<SparseTileRun> &runs,std::uint64_t imageWidth,std::uint64_t imageHeight,
    std::uint32_t resourceFormat,std::uint32_t bw,std::uint32_t bh,std::uint32_t bb,Emit emit)
{
    if(!bw||!bh||!bb||layout.shape.width%bw||layout.shape.height%bh)return false;
    const bool toTiles=(c.flags&2u)!=0;
    auto linearOffset=c.bufferOffset;
    const auto pitch=layout.shape.width/bw*bb;
    if(pitch*(layout.shape.height/bh)!=SparsePageBytes)return false;
    for(const auto &run:runs){
        if(run.level>=layout.firstPacked)return false;
        const auto mipWidth=std::max<std::uint64_t>(1,imageWidth>>run.level);
        const auto mipHeight=std::max<std::uint64_t>(1,imageHeight>>run.level);
        const auto y=std::uint64_t(run.y)*layout.shape.height;
        for(std::uint32_t i=0;i<run.count;++i){
            const auto x=(std::uint64_t(run.x)+i)*layout.shape.width;
            if(x>=mipWidth||y>=mipHeight)return false;
            const auto width=static_cast<std::uint32_t>(std::min<std::uint64_t>(layout.shape.width,mipWidth-x));
            const auto height=static_cast<std::uint32_t>(std::min<std::uint64_t>(layout.shape.height,mipHeight-y));
            TextureCopyLocation placed{};placed.resource=c.buffer;placed.offset=linearOffset;
            placed.layout=2;placed.format=resourceFormat;placed.width=width;placed.height=height;placed.depth=1;
            placed.rowPitch=static_cast<std::uint32_t>(pitch);placed.slicePitch=SparsePageBytes;
            placed.physicalWidth=(width+bw-1)/bw;placed.physicalHeight=(height+bh-1)/bh;placed.physicalDepth=1;
            TextureCopyLocation selected{};selected.resource=c.resource;selected.layout=0x40;selected.format=resourceFormat;
            selected.offset=std::uint64_t(run.slice)*layout.mipLevels+run.level;
            CopyTextureCommand copy{};
            if(toTiles){
                copy.source=placed;copy.destination=selected;copy.x=static_cast<std::uint32_t>(x);
                copy.y=static_cast<std::uint32_t>(y);
            }else{
                copy.source=selected;copy.destination=placed;copy.hasBox=1;
                copy.box={static_cast<UINT>(x),static_cast<UINT>(y),0,static_cast<UINT>(x+width),
                    static_cast<UINT>(y+height),1};
            }
            if(!emit(copy,run,i))return false;
            linearOffset+=SparsePageBytes;
        }
    }
    return true;
}

inline bool decodeSparseUpdates(const void *input,std::size_t inputBytes,
    std::vector<TileUpdateRegion> &regions,std::vector<TileMappingRange> &ranges)
{
    if(!input||inputBytes<sizeof(TileMappingHeader))return false;
    TileMappingHeader header{};std::memcpy(&header,input,sizeof(header));
    if(header.reserved||header.flags>1||inputBytes!=sizeof(header)+std::uint64_t(header.regionCount)*sizeof(TileUpdateRegion)+
        std::uint64_t(header.rangeCount)*sizeof(TileMappingRange))return false;
    regions.resize(header.regionCount);ranges.resize(header.rangeCount);
    const auto *bytes=static_cast<const std::byte *>(input)+sizeof(header);
    if(!regions.empty())std::memcpy(regions.data(),bytes,regions.size()*sizeof(TileUpdateRegion));
    if(!ranges.empty())std::memcpy(ranges.data(),bytes+regions.size()*sizeof(TileUpdateRegion),ranges.size()*sizeof(TileMappingRange));
    return true;
}

template<class Emit>
bool visitSparseUpdates(const SparseTileLayoutBase &layout,const std::vector<TileUpdateRegion> &regions,
    const std::vector<TileMappingRange> &ranges,std::uint64_t heapTiles,Emit emit)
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
    while(regionIndex<runs.size()){
        while(rangeIndex<ranges.size()&&rangeOffset==ranges[rangeIndex].count){++rangeIndex;rangeOffset=0;}
        if(rangeIndex==ranges.size())return false;
        const auto &run=runs[regionIndex];const auto &range=ranges[rangeIndex];
        const auto count=std::min(run.count-runOffset,range.count-rangeOffset);
        if(range.flags==4){
            for(std::uint32_t i=0;i<count;++i)emit(run,runOffset+i,1,true,range.heapStart);
        }else if(range.flags!=2){
            emit(run,runOffset,count,range.flags!=1,
                range.flags==1?0:std::uint64_t(range.heapStart)+rangeOffset);
        }
        rangeOffset+=count;runOffset+=count;
        if(runOffset==run.count){++regionIndex;runOffset=0;}
    }
    return true;
}

template<class Emit>
bool visitSparseCopies(const SparseTileLayoutBase &destination,const SparseTileLayoutBase &source,
    const TileMappingCopy &copy,Emit emit)
{
    if(destination.buffer!=source.buffer)return false;
    std::vector<SparseTileRun> src,dst;
    if(!expandSparseRegion(source,copy.source,copy.size,src)||!expandSparseRegion(destination,copy.destination,copy.size,dst))return false;
    if(src.empty()||dst.empty())return src.empty()&&dst.empty();
    const bool same=&destination==&source;
    const auto position=[](const SparseTileRun &run){return std::tie(run.slice,run.level,run.z,run.y,run.x);};
    if(same&&position(src.front())==position(dst.front()))return true;
    const bool reverse=same&&position(src.front())<position(dst.front());
    std::size_t s=0,d=0;std::uint32_t so=0,doff=0;
    while(s<src.size()&&d<dst.size()){
        const auto &a=src[reverse?src.size()-1-s:s],&b=dst[reverse?dst.size()-1-d:d];
        auto count=std::min(a.count-so,b.count-doff);
        if(same&&a.slice==b.slice&&a.level==b.level&&a.z==b.z&&a.y==b.y){
            const auto x=a.x+(reverse?a.count-so:so),y=b.x+(reverse?b.count-doff:doff);
            if(x!=y)count=std::min(count,x<y?y-x:x-y);
        }
        if((source.firstPacked<source.mipLevels&&a.level==source.firstPacked)!=
            (destination.firstPacked<destination.mipLevels&&b.level==destination.firstPacked))return false;
        emit(a,reverse?a.count-so-count:so,b,reverse?b.count-doff-count:doff,count);
        so+=count;doff+=count;
        if(so==a.count){++s;so=0;}if(doff==b.count){++d;doff=0;}
    }
    return s==src.size()&&d==dst.size();
}

template<class Origin>
bool flatTile(const SparseTileLayoutBase &layout,std::uint64_t level,std::uint64_t slice,Origin origin,
    std::uint64_t count,std::uint64_t &index)
{
    if(level>=layout.levels.size()||slice>=layout.arraySlices||!count)return false;
    const auto shape=layout.levels[level];
    if(origin.x>=shape.width||count>shape.width-origin.x||origin.y>=shape.height||origin.z>=shape.depth)
        return false;
    index=std::uint64_t(slice)*(layout.totalTiles/layout.arraySlices);
    for(std::uint64_t i=0;i<level;++i){const auto s=layout.levels[i];index+=std::uint64_t(s.width)*s.height*s.depth;}
    index+=(std::uint64_t(origin.z)*shape.height+origin.y)*shape.width+origin.x;
    return index<layout.totalTiles&&count<=layout.totalTiles-index;
}

}
