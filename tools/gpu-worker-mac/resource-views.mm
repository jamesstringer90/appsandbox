#include "resource-views.h"
#include "application-profiles.h"
#include "native-diagnostics.h"
#include "metal-core.h"
#include "submission.h"
#define BOOL ASBWindowsBOOL
#include <unknwn.h>
#include "native-format-record.h"
#define D3D12_IGNORE_SDK_LAYERS
#include <d3d12.h>
#undef D3D12_IGNORE_SDK_LAYERS
#undef BOOL
#include <algorithm>
#include <objc/message.h>
#include <cstring>
#include <limits>

struct BufferViewRecord {
    id<MTLBuffer> buffer=nil;
    std::uint64_t offset=0,textureId=0;
    std::uint32_t length=0,bias=0,format=0;
    bool typed=false,rgbWorkaround=false;
};

static void encodeBufferView(std::uint64_t (&words)[3],const BufferViewRecord &view)
{
    words[0]=view.buffer.gpuAddress+view.offset;
    words[1]=view.textureId;
    words[2]=view.length|(std::uint64_t(view.bias&255u)<<32);
    if(view.typed)words[2]|=(std::uint64_t(view.format&255u)<<40)|
        (std::uint64_t(view.rgbWorkaround)<<62)|(std::uint64_t{1}<<63);
}

extern volatile std::uint8_t support64BitAtomics;
extern "C" MTLTextureSwizzleChannels MTLTextureSwizzleKeyToChannels(std::uint32_t);
namespace asb {

ViewTable::State &ViewTable::write()
{
    if (!state_) state_ = std::make_shared<State>();
    else if (state_.use_count() != 1) {
        auto next = std::make_shared<State>();
        next->entries = state_->entries;
        state_ = std::move(next);
    }
    state_->lookup.reset();
    state_->clearRecords.reset();
    return *state_;
}

const NativeView *ViewTable::find(const ViewKey &key) const
{
    if (!state_) return nullptr;
    const auto found = state_->entries.find(key);
    return found == state_->entries.end() ? nullptr : found->second.get();
}

const NativeView *ViewTable::insert(const ViewKey &key, std::shared_ptr<NativeView> view)
{
    return write().entries.emplace(key, std::move(view)).first->second.get();
}

void ViewTable::eraseResource(std::uint64_t resource)
{
    auto matches = [resource](const auto &entry) {
        const auto &view = entry.second->description;
        return view.resource == resource || view.counter == resource;
    };
    if (!state_) return;
    const auto first = std::find_if(state_->entries.begin(), state_->entries.end(), matches);
    if (first == state_->entries.end()) return;
    const auto key = first->first;
    auto &entries = write().entries;
    for (auto it = entries.lower_bound(key); it != entries.end();) {
        if (matches(*it)) it = entries.erase(it);
        else ++it;
    }
}

const ViewTable::Index &ViewTable::index() const
{
    static const Index empty;
    if (!state_) return empty;
    std::lock_guard<std::mutex> lock(state_->lookupMutex);
    if (!state_->lookup) {
        auto lookup = std::make_unique<Index>();
        lookup->identities.reserve(state_->entries.size());
        for (const auto &entry : state_->entries) {
            const auto &view = *entry.second;
            lookup->identities.emplace(view.identity, &view);
            const auto kind = view.description.kind;
            if(kind==ViewKind::ShaderResource&&view.texture){
                const auto pixel=view.texture.pixelFormat;
                lookup->packedBorderViews|=pixel==MTLPixelFormatABGR4Unorm||pixel==MTLPixelFormatA1BGR5Unorm;
            }
            if (kind == ViewKind::ShaderResource || kind == ViewKind::UnorderedAccess) {
                lookup->shaderResources.insert(view.description.resource);
                if (view.record[1]) lookup->shaderRecords[view.record[1]].push_back(&view);
            }
        }
        state_->lookup = std::move(lookup);
    }
    return *state_->lookup;
}

const NativeView *ViewTable::findClear(std::uint64_t resource, const std::uint64_t (&record)[3]) const
{
    if (!state_) return nullptr;
    std::lock_guard<std::mutex> lock(state_->lookupMutex);
    if (!state_->clearRecords) {
        auto lookup = std::make_unique<std::map<std::array<std::uint64_t, 4>, const NativeView *>>();
        for (const auto &entry : state_->entries) {
            const auto &view = *entry.second;
            if (view.description.kind == ViewKind::UnorderedAccess)
                lookup->try_emplace({view.description.resource, view.record[0], view.record[1], view.record[2]}, &view);
        }
        state_->clearRecords = std::move(lookup);
    }
    const auto found = state_->clearRecords->find({resource, record[0], record[1], record[2]});
    return found == state_->clearRecords->end() ? nullptr : found->second;
}

namespace {
MTLTextureDescriptor *newBufferTextureDescriptor(const BufferResource &resource,
    std::uint32_t format,std::uint32_t width,ViewKind kind)
{
    const auto &row=formatRecord(static_cast<DXGI_FORMAT>(format));
    if(!row.textureBufferPixelFormat||!width)return nil;
    const bool packedRead=kind==ViewKind::ShaderResource&&format==DXGI_FORMAT_B4G4R4A4_UNORM&&
        row.textureBufferPixelFormat==MTLPixelFormatABGR4Unorm;
    MTLTextureUsage usage=MTLTextureUsageShaderRead;
    if(resource.resourceFlags&4){
        usage|=MTLTextureUsagePixelFormatView;
        if(!packedRead){
            if(format-5>=4)usage|=MTLTextureUsageShaderWrite;
            if((format&~1u)==42||(support64BitAtomics&&format==17))usage|=MTLTextureUsageShaderAtomic;
        }
    }
    auto *descriptor=[MTLTextureDescriptor new];
    descriptor.pixelFormat=row.textureBufferPixelFormat;
    if(packedRead)descriptor.swizzle=MTLTextureSwizzleKeyToChannels(row.swizzleKey);
    descriptor.width=width;
    descriptor.resourceOptions=resource.native.resourceOptions;
    descriptor.usage=usage;
    descriptor.textureType=MTLTextureTypeTextureBuffer;
    if(resource.native.sparseBufferTier!=MTLBufferSparseTierNone)
        descriptor.placementSparsePageSize=MTLSparsePageSize64;
    return descriptor;
}

bool typedTexture(const BufferResource &resource, std::uint32_t format,
    std::uint64_t firstByte, std::uint64_t elements, std::uint32_t stride,
    NativeView &view, BufferViewRecord &carrier,id<MTLTextureViewPool> pool=nil,NSUInteger index=0)
{
    const auto &row = formatRecord(static_cast<DXGI_FORMAT>(format));
    if (!stride || !row.textureBufferPixelFormat || !row.textureBufferAlignment || !elements)
        return false;
    const auto offset = resource.baseOffset + firstByte;
    const auto remainder = (resource.native.gpuAddress + offset) % row.textureBufferAlignment;
    if (remainder % stride || remainder > offset || remainder / stride > UINT8_MAX)
        return false;
    const auto bias = remainder / stride;
    const auto base = offset - remainder;
    const auto capacity = (resource.native.length - base) / stride;
    static const auto limit=static_cast<std::uint32_t>(reinterpret_cast<NSUInteger(*)(id,SEL)>(objc_msgSend)(
        resource.native.device,sel_registerName("maxTextureBufferWidth")));
    const auto width = std::min({elements + bias, capacity, std::uint64_t(limit)});
    if (width <= bias || width > UINT32_MAX)
        return false;
    auto *descriptor = newBufferTextureDescriptor(resource, format, static_cast<std::uint32_t>(width),view.description.kind);
    if (!descriptor)
        return false;
    if(pool){
        carrier.textureId=[pool setTextureViewFromBuffer:resource.native descriptor:descriptor
            offset:base bytesPerRow:width*stride atIndex:index]._impl;
    }else{
        view.texture=[resource.native newTextureWithDescriptor:descriptor offset:base bytesPerRow:width*stride];
        if(view.texture)carrier.textureId=view.texture.gpuResourceID._impl;
    }
    [descriptor release];
    if(!carrier.textureId)return false;
    carrier.bias = static_cast<std::uint32_t>(bias);
    return true;
}

struct Rgb32Projection {
    std::uint64_t first,count;
    std::uint32_t stride,format;
};

[[maybe_unused]] void reportBufferViewOverrun()
{
    static std::once_flag once;
    std::call_once(once,[]{asb_gpu_error("Texture buffer size exceeds the device limit; limiting size");});
}

Rgb32Projection projectRgb32View(std::uint32_t format,std::uint64_t first,std::uint64_t count,std::uint8_t policy)
{
    const bool scalar=policy==1;
    if(scalar){
        static std::once_flag once;
        std::call_once(once,[]{asb_gpu_error("Three-component typed buffer emulation with scalar texture storage may reduce performance");});
        return {3*first,3*count,4,format-6<3?format+35:0};
    }
    static std::once_flag once;
    std::call_once(once,[]{asb_gpu_error("Using paired texture storage for a three-component buffer view");});
    return {first,count,8,format-6<3?format+10:0};
}

bool typedNativeView(const BufferResource &resource,const ViewDescription &description,
    std::uint32_t nativeFormat,std::uint32_t logicalStride,std::uint64_t logicalCount,NativeView &view,
    BufferViewRecord &carrier,id<MTLTextureViewPool> pool=nil,NSUInteger index=0)
{
    auto format=nativeFormat;
    auto stride=logicalStride;
    auto first=description.firstElement;
    auto count=logicalCount;
    if(format>=5&&format<=8){
        carrier.rgbWorkaround=1;
        const auto projection=projectRgb32View(format,first,count,ordinaryRgb32TypedBuffersPolicy());
        first=projection.first;count=projection.count;stride=projection.stride;format=projection.format;
        if(!format)return true;
    }
    if(!count||first>UINT64_MAX/stride)return false;
    return typedTexture(resource,format,first*stride,count,stride,view,carrier,pool,index);
}

struct BufferFormatProjection {std::uint32_t stride,format;};

BufferFormatProjection projectBufferFormat(const ViewDescription &description,bool pooled)
{
    if(description.flags&1)return {4,pooled?DXGI_FORMAT_R32_UINT:DXGI_FORMAT_UNKNOWN};
    if(description.format)return {formatRecord(static_cast<DXGI_FORMAT>(description.format)).ordinaryCastClass,description.format};
    auto format=DXGI_FORMAT_UNKNOWN;
    const auto stride=description.structureStride;
    if(description.kind==ViewKind::ShaderResource&&
        (pooled||asb_application_profile_byte(&asb_default_application_profile,0x1a))){
        if(stride==4)format=DXGI_FORMAT_R32_UINT;
        else if(stride==8)format=DXGI_FORMAT_R32G32_UINT;
        else if(stride==16)format=DXGI_FORMAT_R32G32B32A32_UINT;
    }
    return {stride,format};
}

MTLTextureSwizzleChannels shaderSwizzle(const DXGIFormatRecord &row, std::uint32_t mapping)
{
    const auto base = MTLTextureSwizzleKeyToChannels(row.swizzleKey);
    const MTLTextureSwizzle components[] = {base.red, base.green, base.blue, base.alpha,
        MTLTextureSwizzleZero, MTLTextureSwizzleOne, MTLTextureSwizzleZero, MTLTextureSwizzleZero};
    return MTLTextureSwizzleChannelsMake(components[mapping & 7], components[(mapping >> 3) & 7],
        components[(mapping >> 6) & 7], components[(mapping >> 9) & 7]);
}

bool sameSwizzle(MTLTextureSwizzleChannels a, MTLTextureSwizzleChannels b)
{
    return a.red == b.red && a.green == b.green && a.blue == b.blue && a.alpha == b.alpha;
}
} // namespace

std::uint32_t bufferViewLogicalStride(const ViewDescription &d)
{
    return projectBufferFormat(d,false).stride;
}

static bool makeBufferRenderTarget(const BufferResource &resource,NativeView &view)
{
    const auto &d=view.description;
    if(d.flags||!d.elementCount||rgb96TextureFormat(d.format)||
        !(resource.resourceFlags&D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))return false;
    const auto &row=formatRecord(static_cast<DXGI_FORMAT>(d.format));
    const auto stride=row.ordinaryCastClass;
    if(!stride||!row.primaryPixelFormat||!(row.flags&0x1000u)||d.firstElement>UINT64_MAX/stride)return false;
    const auto first=d.firstElement*stride,bytes=std::uint64_t(d.elementCount)*stride;
    if(first>resource.length||bytes>resource.length-first||first>UINT64_MAX-resource.baseOffset)return false;
    const auto offset=resource.baseOffset+first;
    const auto alignment=[resource.native.device minimumLinearTextureAlignmentForPixelFormat:row.primaryPixelFormat];
    if(!alignment||(alignment&(alignment-1))||offset%alignment||bytes>UINT64_MAX-(alignment-1))return false;
    const auto pitch=(bytes+alignment-1)&-std::uint64_t(alignment);
    if(offset>resource.native.length||pitch>resource.native.length-offset)return false;
    auto descriptor=[MTLTextureDescriptor new];
    descriptor.textureType=MTLTextureType2D;descriptor.pixelFormat=row.primaryPixelFormat;
    descriptor.width=d.elementCount;descriptor.height=1;descriptor.resourceOptions=resource.native.resourceOptions;
    descriptor.usage=MTLTextureUsageRenderTarget;descriptor.allowGPUOptimizedContents=NO;
    view.texture=[resource.native newTextureWithDescriptor:descriptor offset:offset bytesPerRow:pitch];
    [descriptor release];
    if(!view.texture)return false;
    view.record[0]=view.identity;view.record[1]=d.resource;view.record[2]=d.flags;
    return true;
}

static bool makeBufferViewInternal(const BufferResource &resource, const BufferResource *counter, NativeView &view,
    id<MTLTextureViewPool> pool,NSUInteger index)
{
    const auto &d = view.description;
    if (d.kind == ViewKind::DepthStencil || d.dimension != 1)return false;
    if(d.kind==ViewKind::RenderTarget)return !counter&&!pool&&makeBufferRenderTarget(resource,view);
    const bool raw = (d.flags & 1) != 0;
    const bool typed = d.format && !raw;
    const auto [stride,nativeFormat]=projectBufferFormat(d,pool!=nil);
    if (!stride || d.firstElement > UINT64_MAX / stride)
        return false;
    const auto first = d.firstElement * stride;
    const auto length = first < resource.length ? std::min<std::uint64_t>(resource.length - first,
        std::uint64_t(d.elementCount) * stride) : 0;
    if (length > UINT32_MAX || first > UINT64_MAX - resource.baseOffset)
        return false;
    if (!d.elementCount)
        return true;
    BufferViewRecord carrier{};
    carrier.buffer = resource.native;
    carrier.offset = resource.baseOffset + first;
    carrier.length = static_cast<std::uint32_t>(length);
    carrier.typed = typed;
    carrier.format = d.format;
    if (counter) {
        if (typed || !d.structureStride || d.counterOffset > counter->length ||
            4 > counter->length - d.counterOffset || d.counterOffset % 4 ||
            !typedTexture(*counter, DXGI_FORMAT_R32_UINT, d.counterOffset, 1, 4, view, carrier))
            return false;
    } else if(d.reserved==StructuredSrvTripleProjection&&structuredSrvTriple(d)&&length){
        auto projected=carrier;
        if(length/12&&typedTexture(resource,DXGI_FORMAT_R32_UINT,first,(length/12)*3,4,view,projected,pool,index)&&projected.textureId)
            carrier=projected;
    } else if (nativeFormat && length) {
        if (!typedNativeView(resource,d,nativeFormat,stride,length/stride,view,carrier,pool,index))
            return false;
    } else if(pool&&!typed&&!raw&&d.kind==ViewKind::ShaderResource&&length&&!(stride&3u)){
        const auto group=(stride%16==0)?16u:(stride%12==0)?12u:(stride%8==0)?8u:4u;
        const auto format=group==16?DXGI_FORMAT_R32G32B32A32_UINT:group==12?DXGI_FORMAT_R32G32B32_UINT:
            group==8?DXGI_FORMAT_R32G32_UINT:DXGI_FORMAT_R32_UINT;
        auto compatible=d;compatible.firstElement=first/group;
        auto projected=carrier;
        if(group==12){projected.typed=true;projected.format=format;}
        if(length/group&&typedNativeView(resource,compatible,format,group,length/group,view,projected,pool,index)&&projected.textureId)
            carrier=projected;
    }
    encodeBufferView(view.record,carrier);
    return true;
}

bool makeBufferView(const BufferResource &resource,const BufferResource *counter,NativeView &view)
{
    return makeBufferViewInternal(resource,counter,view,nil,0);
}

bool makePooledBufferView(const BufferResource &resource,const ViewDescription &d,id<MTLTextureViewPool> pool,
    NSUInteger index,std::uint64_t (&record)[3])
{
    if(!pool||index>=pool.resourceViewCount||d.dimension!=1||d.counter||
        (d.kind!=ViewKind::ShaderResource&&d.kind!=ViewKind::UnorderedAccess)||d.format>=192)return false;
    NativeView temporary;
    temporary.description=d;
    if(!makeBufferViewInternal(resource,nullptr,temporary,pool,index))return false;
    std::memcpy(record,temporary.record,sizeof(record));return true;
}

bool makeTextureView(id<MTLTexture> texture, NativeView &view,bool packed4444)
{
    const auto &d = view.description;
    const bool shaderRead = d.kind == ViewKind::ShaderResource;
    const bool attachment = d.kind == ViewKind::RenderTarget || d.kind == ViewKind::DepthStencil;
    // Plane resource creation is not connected yet. Stencil aspects use
    // the actual format-table mapping rather than a synthetic plane.
    if (d.plane && d.format != DXGI_FORMAT_X24_TYPELESS_G8_UINT &&
        d.format != DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)
        return false;
    const auto &row = formatRecord(static_cast<DXGI_FORMAT>(d.format));
    const auto sourceFormat = texture.pixelFormat;
    const bool depthStorage = sourceFormat == MTLPixelFormatDepth16Unorm ||
        sourceFormat == MTLPixelFormatDepth32Float ||
        sourceFormat == MTLPixelFormatDepth32Float_Stencil8 ||
        sourceFormat == MTLPixelFormatStencil8;
    if (depthStorage && !shaderRead && d.kind != ViewKind::DepthStencil)
        return false;
    auto format = depthStorage || d.kind == ViewKind::DepthStencil ? row.depthStencilPixelFormat : row.primaryPixelFormat;
    const bool stencilAspect = shaderRead && d.plane == 1 &&
        sourceFormat == MTLPixelFormatDepth32Float_Stencil8;
    if (stencilAspect) format = MTLPixelFormatX32_Stencil8;
    if (depthStorage && format != sourceFormat &&
        !(sourceFormat == MTLPixelFormatDepth32Float_Stencil8 && format == MTLPixelFormatX32_Stencil8))
        return false;
    if (!format || !texture.mipmapLevelCount || d.firstMip >= texture.mipmapLevelCount)
        return false;
    const auto levels = NSMakeRange(d.firstMip,
        std::min<NSUInteger>(d.mipCount, texture.mipmapLevelCount - d.firstMip));
    if (!levels.length)
        return false;
    MTLTextureType type = texture.textureType;
    NSRange slices = NSMakeRange(d.firstSlice, d.sliceCount);
    if (d.dimension == 4) {
        if (type != MTLTextureType3D)
            return false;
        const auto depth = std::max<NSUInteger>(1, texture.depth >> d.firstMip);
        if (!shaderRead) {
            if (d.firstSlice >= depth)
                return false;
            const auto count = std::min<NSUInteger>(d.sliceCount, depth - d.firstSlice);
            if (!count || (!attachment && (d.firstSlice || count != depth)))
                return false;
            view.depthPlane = d.firstSlice;
            view.renderLayers = count;
        }
        slices = NSMakeRange(0, 1);
    } else if (d.dimension == 5 && shaderRead) {
        if (texture.textureType != MTLTextureType2DArray || !d.sliceCount)
            return false;
        type = d.sliceCount == 1 ? MTLTextureTypeCube : MTLTextureTypeCubeArray;
        slices.length = std::uint64_t(d.sliceCount) * 6;
    } else if (d.dimension == 2 || d.dimension == 3 || d.dimension == 5) {
        if (type != MTLTextureType2D && type != MTLTextureType2DArray &&
            type != MTLTextureType2DMultisample && type != MTLTextureType2DMultisampleArray)
            return false;
        if (d.firstSlice >= texture.arrayLength)
            return false;
        slices.length = std::min<NSUInteger>(slices.length, texture.arrayLength - d.firstSlice);
        view.renderLayers = slices.length;
    } else {
        return false;
    }
    if (!slices.length || slices.location > texture.arrayLength ||
        slices.length > texture.arrayLength - slices.location)
        return false;
    const auto &swizzleRow=packed4444&&d.format==DXGI_FORMAT_B4G4R4A4_UNORM?
        formatRecord(DXGI_FORMAT_R8G8B8A8_UNORM):row;
    auto swizzle = shaderRead ? shaderSwizzle(swizzleRow, d.components) : MTLTextureSwizzleChannelsDefault;
    const auto minimumLOD = shaderRead ? viewMinimumLOD(d) : 0.0f;
    if (minimumLOD > levels.length - 1) {
        const auto missing = [](MTLTextureSwizzle channel) {
            return channel == MTLTextureSwizzleOne ? MTLTextureSwizzleOne : MTLTextureSwizzleZero;
        };
        swizzle = MTLTextureSwizzleChannelsMake(missing(swizzle.red), missing(swizzle.green),
            missing(swizzle.blue), missing(swizzle.alpha));
    }
    if(!nativeFamily10Features(texture.device)){
        switch(type){
        case MTLTextureType1D:case MTLTextureType1DArray:case MTLTextureType2D:
            type=MTLTextureType2DArray;break;
        case MTLTextureType2DMultisample:
            type=MTLTextureType2DMultisampleArray;break;
        case MTLTextureTypeCube:
            type=MTLTextureTypeCubeArray;break;
        default:break;
        }
    }
    if (format == texture.pixelFormat && type == texture.textureType &&
        !levels.location && levels.length == texture.mipmapLevelCount && !slices.location &&
        slices.length == texture.arrayLength && sameSwizzle(swizzle, texture.swizzle)) {
        view.texture = [texture retain];
    } else {
        view.texture=newNativeTextureView(texture,format,type,levels,slices,swizzle);
    }
    if (!view.texture)
        return false;
    if (attachment) {
        view.record[0] = view.identity;
        view.record[1] = d.resource;
        view.record[2] = d.flags;
    } else {
        // Apple Metal Shader Converter's native 24-byte resource entry.
        view.record[1] = view.texture.gpuResourceID._impl;
        if (shaderRead) {
            std::uint32_t minLOD;
            std::memcpy(&minLOD, &minimumLOD, sizeof(minLOD));
            view.record[2] = minLOD;
        }
    }
    return true;
}
} // namespace asb
