#include "texture-resources.h"
#include "metal-core.h"
#include "standard-surface.h"
#import <objc/message.h>

#define BOOL ASBWindowsBOOL
#include <unknwn.h>
#include "native-format-record.h"
#define D3D12_IGNORE_SDK_LAYERS
#include <d3d12.h>
#undef D3D12_IGNORE_SDK_LAYERS
#undef BOOL

#include <mutex>
#include <algorithm>
#include <limits>
#include <cstring>

extern "C" {
DXGIFormatRecord dxgi_info[192]{};
}

extern "C" void asb_apply_format_table(void *,bool,bool);
class DXGIInfoMap {
public:
    static void init(id<MTLDevice>,bool);
};

void DXGIInfoMap::init(id<MTLDevice> device,bool)
{
    const bool apple9=[device supportsFamily:MTLGPUFamilyApple9];
    const bool bc=device.supportsBCTextureCompression;
    asb_apply_format_table(dxgi_info,apple9,bc);
    if(device.supports32BitFloatFiltering)dxgi_info[DXGI_FORMAT_R32_FLOAT].flags|=0x800u;
    for(auto &row:dxgi_info){
        if(row.primaryPixelFormat&&!(row.flags&0x0du))
            row.textureBufferAlignment=static_cast<std::uint32_t>(
                [device minimumTextureBufferAlignmentForPixelFormat:row.textureBufferPixelFormat]);
    }
}

extern "C" void asbInitializeFormats(id<MTLDevice> device)
{
    for(auto &row:dxgi_info){
        std::memset(&row,0,offsetof(DXGIFormatRecord,ordinaryCastClass));
        row.integerClearFormat=0;
        std::memset(row.clearSwizzle,0,sizeof(row.clearSwizzle));
        std::memset(row.clearWidths,0,sizeof(row.clearWidths));
        row.textureBufferAlignment=16;
    }
    DXGIInfoMap::init(device,false);
}

extern "C" MTLTextureSwizzleChannels MTLTextureSwizzleKeyToChannels(std::uint32_t);
volatile std::uint8_t support64BitAtomics=0;

namespace {
enum class NativeTextureDimension : std::uint32_t {
    Texture1D = D3D12_RESOURCE_DIMENSION_TEXTURE1D,
    Texture2D = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
    Texture3D = D3D12_RESOURCE_DIMENSION_TEXTURE3D
};
enum NativeTextureFlags : std::uint32_t {
    TextureDepthStencil = 1, TextureRenderTarget = 2, TextureUnorderedAccess = 4,
    TextureDisableCompression = 16
};
struct NativeTextureDescription {
    NativeTextureDimension dimension;
    std::uint64_t width;
    std::uint32_t height;
    struct { std::uint16_t depthOrArrayLayers, mipLevels; } subresources;
    DXGI_FORMAT format;
    DXGI_SAMPLE_DESC samples;
    std::uint32_t layout, flags;
};
}

static MTLTextureDescriptor *newResourceTextureDescriptor(
    const NativeTextureDescription &d,MTLResourceOptions options,bool sparse)
{
    auto *t=[MTLTextureDescriptor new];
    t.width=d.width;
    t.height=d.dimension==NativeTextureDimension::Texture1D?1:d.height;
    t.depth=d.dimension==NativeTextureDimension::Texture3D?d.subresources.depthOrArrayLayers:1;
    t.resourceOptions=options;
    const auto &row=formatRecord(d.format);
    t.pixelFormat=(d.flags&TextureDepthStencil)?row.depthStencilPixelFormat:row.primaryPixelFormat;
    t.sampleCount=std::max(1u,d.samples.Count);
    if(sparse)t.placementSparsePageSize=MTLSparsePageSize64;
    std::uint64_t extent=d.width;
    switch(d.dimension){
    case NativeTextureDimension::Texture1D:
    case NativeTextureDimension::Texture2D: {
        const bool multisampled=t.sampleCount>=2;
        if(d.subresources.depthOrArrayLayers<2)t.textureType=multisampled?MTLTextureType2DMultisample:MTLTextureType2D;
        else t.textureType=multisampled?MTLTextureType2DMultisampleArray:MTLTextureType2DArray;
        t.arrayLength=std::max(1u,unsigned(d.subresources.depthOrArrayLayers));
        extent=std::max(extent,std::uint64_t(d.height));
        break;
    }
    case NativeTextureDimension::Texture3D:
        t.textureType=MTLTextureType3D;t.arrayLength=1;
        extent=std::max({extent,std::uint64_t(d.height),std::uint64_t(d.subresources.depthOrArrayLayers)});
        break;
    }
    const auto maximum=extent?64u-__builtin_clzll(extent):0u;
    t.mipmapLevelCount=d.subresources.mipLevels?std::min(maximum,unsigned(d.subresources.mipLevels)):maximum;
    t.usage=MTLTextureUsageShaderRead|MTLTextureUsagePixelFormatView;
    const bool unorderedAccess=(d.flags&TextureUnorderedAccess)!=0;
    if((d.flags&(TextureDepthStencil|TextureRenderTarget))||(row.flags&5))t.usage|=MTLTextureUsageRenderTarget;
    else if(!unorderedAccess)t.swizzle=MTLTextureSwizzleKeyToChannels(row.swizzleKey);
    if(unorderedAccess){
        t.usage|=MTLTextureUsageShaderWrite|MTLTextureUsageRenderTarget;
        const auto format=static_cast<std::uint32_t>(d.format);
        if((format&~1u)==42||((format==17)&&(support64BitAtomics&1)))t.usage|=MTLTextureUsageShaderAtomic;
        (void)support64BitAtomics;
    }else if((d.layout&~2u)!=1u&&!(d.flags&TextureDisableCompression)&&!(row.flags&8)){
        reinterpret_cast<void(*)(id,SEL,NSUInteger)>(objc_msgSend)(t,sel_registerName("setCompressionMode:"),1);
    }
    return t;
}
struct NativePlanarPlacement {std::uint64_t chromaOffset,size,alignment;};
static NativePlanarPlacement placePlanarTexture(id<MTLDevice> device,const NativeTextureDescription &source,
    NSUInteger options)
{
    auto *first=newResourceTextureDescriptor(source,options,false);
    auto plane=source;
    if(source.format==DXGI_FORMAT_NV12){
        plane.width=(source.width+1)>>1;
        plane.height=(source.height+1)>>1;
        plane.format=DXGI_FORMAT_R8G8_UNORM;
    }
    plane.subresources.mipLevels=1;
    auto *second=newResourceTextureDescriptor(plane,options,false);
    const auto a=[device heapTextureSizeAndAlignWithDescriptor:first];
    const auto b=[device heapTextureSizeAndAlignWithDescriptor:second];
    [first release];[second release];
    const auto offset=(a.size+b.align-1)&-b.align;
    return {offset,offset+b.size,std::max(a.align,b.align)};
}

namespace asb {

namespace {
bool castableFormats(const TextureDescription &source, bool &disableCompression)
{
    if (source.castableCount > std::size(source.castableFormats)) return false;
    for (std::uint32_t i = 0; i < source.castableCount; ++i)
        if (source.castableFormats[i] >= std::size(dxgi_info)) return false;
    disableCompression=false;
    bool mixedWidths=false;
    const auto &base=formatRecord(source.castableCount?textureBitStorageFormat(static_cast<DXGI_FORMAT>(source.format)):
        static_cast<DXGI_FORMAT>(source.format));
    for(std::uint32_t i=0;i<source.castableCount;++i){
        const auto &target=formatRecord(static_cast<DXGI_FORMAT>(source.castableFormats[i]));
        if(base.isBlockCompressed()){
            const auto targetClass=target.isBlockCompressed()?target.flaggedCastClass:target.ordinaryCastClass;
            if(base.flaggedCastClass!=targetClass)return false;
        }else{
            if(target.isBlockCompressed()||base.ordinaryCastClass!=target.ordinaryCastClass)return false;
            mixedWidths|=std::memcmp(base.clearWidths,target.clearWidths,sizeof(base.clearWidths))!=0;
        }
    }
    disableCompression=mixedWidths;
    return true;
}
bool supportsRasterSampleCount(id<MTLDevice> device,std::uint32_t count)
{
    static const bool supportsEight=[device supportsTextureSampleCount:8];
    return count<3||count==4||(count==8&&supportsEight);
}
std::uint32_t nativeRasterSampleCounts(id<MTLDevice> device)
{
    return (1u<<1)|(1u<<2)|(1u<<4)|(supportsRasterSampleCount(device,8)?1u<<8:0);
}
}

bool nativeSamplerFeedbackSupported(id<MTLDevice> device)
{
    return [device supportsFamily:MTLGPUFamilyApple6]&&device.readWriteTextureSupport>=MTLReadWriteTextureTier1;
}

bool nativeWritableMultisampleSupported(id<MTLDevice> device)
{
    return nativeFamily10Features(device)&&nativeSamplerFeedbackSupported(device);
}

void initializeTextureFormats(id<MTLDevice> device)
{
    static std::once_flag once;
    std::call_once(once, [device] {
        SEL query = @selector(supportsAtomicUlongVoidMinMax);
        if ([device respondsToSelector:query])
            support64BitAtomics = reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(device, query);
        asbInitializeFormats(device);
        for(const auto format:{DXGI_FORMAT_R8G8_B8G8_UNORM,DXGI_FORMAT_G8R8_G8B8_UNORM}){
            auto &row=dxgi_info[format];
            row.primaryPixelFormat=MTLPixelFormatRGBA8Unorm;
            row.swizzleKey=formatRecord(DXGI_FORMAT_R32G32B32_FLOAT).swizzleKey;
            row.blockWidth=2;row.blockHeight=1;
            row.ordinaryCastClass=4;row.flaggedCastClass=2;
            row.flags=0x820u;
        }
        const auto &packed=formatRecord(DXGI_FORMAT_B4G4R4A4_UNORM);
        if(packed.primaryPixelFormat==MTLPixelFormatABGR4Unorm){
            auto &rgba=dxgi_info[DXGI_FORMAT_A4B4G4R4_UNORM];
            rgba=packed;
            rgba.swizzleKey=formatRecord(DXGI_FORMAT_R8G8B8A8_UNORM).swizzleKey;
            rgba.textureBufferPixelFormat=MTLPixelFormatInvalid;
            rgba.vertexFormat=0;
            const std::uint32_t format=DXGI_FORMAT_A4B4G4R4_UNORM;
            std::memcpy(rgba.opaque2c,&format,sizeof(format));
        }
    });
}

bool palettizedVideoFormat(std::uint32_t format)
{
    return format>=DXGI_FORMAT_AI44&&format<=DXGI_FORMAT_A8P8;
}

std::uint32_t packedVideoStorageFormat(std::uint32_t format)
{
    if(palettizedVideoFormat(format))return format==DXGI_FORMAT_A8P8?DXGI_FORMAT_R8G8_UINT:DXGI_FORMAT_R8_UINT;
    switch(format){
    case DXGI_FORMAT_AYUV:
    case DXGI_FORMAT_YUY2:return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_Y410:return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_Y416:
    case DXGI_FORMAT_Y210:
    case DXGI_FORMAT_Y216:return DXGI_FORMAT_R16G16B16A16_UNORM;
    default:return DXGI_FORMAT_UNKNOWN;
    }
}

unsigned videoPixelsPerTexel(std::uint32_t format)
{
    return format == DXGI_FORMAT_YUY2 || format == DXGI_FORMAT_Y210 || format == DXGI_FORMAT_Y216 ? 2u : 1u;
}

bool nativePacked4444(const TextureDescription &source)
{
    return source.format==DXGI_FORMAT_B4G4R4A4_UNORM&&
        formatRecord(DXGI_FORMAT_B4G4R4A4_UNORM).primaryPixelFormat==MTLPixelFormatABGR4Unorm&&
        source.castableCount<=std::size(source.castableFormats)&&
        std::all_of(source.castableFormats,source.castableFormats+source.castableCount,
            [](std::uint32_t format){return format==DXGI_FORMAT_B4G4R4A4_UNORM;});
}

FormatInfo queryFormatInfo(id<MTLDevice> device, std::uint32_t format)
{
    FormatInfo result{};
    if(format==DXGI_FORMAT_UNKNOWN){
        result.sampleCounts=nativeRasterSampleCounts(device)&(1u<<1);
        return result;
    }
    if (format >= std::size(dxgi_info))
        return result;
    const auto &row = formatRecord(static_cast<DXGI_FORMAT>(format));
    if(format==DXGI_FORMAT_P010||format==DXGI_FORMAT_P016||format==DXGI_FORMAT_NV11){
        const auto &luma=formatRecord(static_cast<DXGI_FORMAT>(planarVideoPlaneFormat(format,0)));
        const auto &chroma=formatRecord(static_cast<DXGI_FORMAT>(planarVideoPlaneFormat(format,1)));
        if(luma.primaryPixelFormat&&chroma.primaryPixelFormat){
            result.pixelFormat=luma.primaryPixelFormat;
            result.properties=(luma.flags&chroma.flags)&~0x8000u;
            result.sampleCounts=1u<<1;
        }
        return result;
    }
    if(const auto packed=packedVideoStorageFormat(format)){
        const auto &physical=formatRecord(static_cast<DXGI_FORMAT>(packed));
        result.pixelFormat=physical.primaryPixelFormat;
        if(!palettizedVideoFormat(format))
            result.properties=0x800u|(format==DXGI_FORMAT_AYUV?(physical.flags&0x3000u):0u);
        result.sampleCounts=1u<<1;
        return result;
    }
    result.pixelFormat = row.primaryPixelFormat;
    result.depthStencilFormat = row.depthStencilPixelFormat;
    result.textureBufferFormat = row.textureBufferPixelFormat;
    result.vertexFormat = row.vertexFormat;
    if (row.vertexFormat && !row.isBlockCompressed() && row.blockWidth == 1 && row.blockHeight == 1)
        result.vertexFormatBytes = row.ordinaryCastClass;
    result.properties = row.flags;
    if (result.pixelFormat || result.depthStencilFormat) {
        result.sampleCounts=(row.flags&0x8000u)?nativeRasterSampleCounts(device):(1u<<1);
        if(!packedRgbTextureFormat(format)&&[device supportsFamily:MTLGPUFamilyMetal4]&&
            [device sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize64]==65536&&
            ((row.flags>>9)&3)<=1){
            const auto pixel=static_cast<MTLPixelFormat>(result.pixelFormat?result.pixelFormat:result.depthStencilFormat);
            const auto tile=[device sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:pixel
                sampleCount:1 sparsePageSize:MTLSparsePageSize64];
            result.tiled=tile.width&&tile.height&&tile.depth;
        }
    }
    return result;
}

bool planarTextureDescription(const TextureDescription &source,std::uint32_t plane,TextureDescription &out)
{
    if(planarVideoPlanes(source.format)!=2||plane>1||source.dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||
        !source.width||!source.height||!source.depthOrArraySize||
        (source.format==DXGI_FORMAT_NV11?(source.width&3):((source.width|source.height)&1))||
        source.mipLevels!=1||source.sampleCount!=1||source.sampleQuality||source.layout!=D3D12_TEXTURE_LAYOUT_UNKNOWN||
        (source.flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)||source.castableCount)return false;
    out=source;
    out.format=planarVideoPlaneFormat(source.format,plane);
    const auto subsample=planarVideoSubsample(source.format,plane);
    out.width>>=subsample>>4;out.height>>=subsample&15;
    out.flags|=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return true;
}

static bool projectTexture(const TextureDescription &source,bool linearBacking,NativeTextureDescription &projected)
{
    projected={};
    projected.dimension = static_cast<NativeTextureDimension>(source.dimension);
    projected.width = source.width;
    projected.height = source.height;
    projected.subresources = {source.depthOrArraySize, source.mipLevels};
    projected.format = source.castableCount?textureBitStorageFormat(static_cast<DXGI_FORMAT>(source.format)):
        static_cast<DXGI_FORMAT>(source.format);
    projected.samples = {source.sampleCount, source.sampleQuality};
    projected.layout = linearBacking ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : source.layout;
    if (source.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        projected.flags |= TextureRenderTarget;
    if (source.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL){
        projected.flags |= TextureDepthStencil;
        if(projected.format==DXGI_FORMAT_R16_UINT||projected.format==DXGI_FORMAT_R16_SINT)
            projected.format=DXGI_FORMAT_R16_TYPELESS;
    }
    if (source.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
        projected.flags |= TextureUnorderedAccess;
    bool disableCompression = false;
    if (!castableFormats(source,disableCompression)) return false;
    if (disableCompression) projected.flags |= TextureDisableCompression;

    return true;
}

static MTLTextureDescriptor *newTextureDescriptorImpl(id<MTLDevice> device,
    const TextureDescription &source, MTLResourceOptions options,bool sparse,bool linearBacking,bool disableCompression)
{
    if(packedRgbTextureFormat(source.format)&&(sparse||linearBacking||source.sampleCount!=1||
        (source.flags&(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET|D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL|
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))))return nil;
    if(const auto packed=packedVideoStorageFormat(source.format)){
        const auto pixels=videoPixelsPerTexel(source.format);
        const auto allowedFlags=D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE|D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS|
            (source.format==DXGI_FORMAT_AYUV?D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET:0);
        if(sparse||source.dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||!source.width||(source.width%pixels)||
            !source.mipLevels||(source.mipLevels!=1&&source.format!=DXGI_FORMAT_AYUV)||
            source.sampleCount!=1||source.sampleQuality||source.castableCount||(source.flags&~allowedFlags))return nil;
        auto physical=source;
        physical.width/=pixels;
        physical.format=packed;
        if(!linearBacking)physical.flags|=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        auto *descriptor=newTextureDescriptorImpl(device,physical,options,false,linearBacking,disableCompression||!linearBacking);
        if(descriptor)descriptor.usage|=MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite|MTLTextureUsagePixelFormatView;
        return descriptor;
    }
    if(samplerFeedbackFormat(source.format)){
        FeedbackMapLayout feedback{};
        if(sparse||linearBacking||!feedbackMapLayout(source,feedback)||
            !nativeSamplerFeedbackSupported(device))return nil;
        TextureDescription physical{feedback.mapWidth(),feedback.mapHeight(),3,DXGI_FORMAT_R32_UINT,
            static_cast<std::uint16_t>(feedback.slices),1,1,0,0,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        auto *descriptor=newTextureDescriptor(device,physical,options);
        if(descriptor)descriptor.usage|=MTLTextureUsageShaderAtomic|MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite|MTLTextureUsageRenderTarget;
        return descriptor;
    }
    constexpr std::uint32_t supportedFlags =
        D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER |
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
        D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
        D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    if (!source.width || !source.height || !source.depthOrArraySize ||
        !source.sampleCount || !nativeSampleQuality(device,source.sampleCount,source.sampleQuality) || (source.flags & ~supportedFlags) ||
        (source.layout != (sparse?D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE:D3D12_TEXTURE_LAYOUT_UNKNOWN) &&
            !(linearBacking&&source.layout==D3D12_TEXTURE_LAYOUT_ROW_MAJOR)) ||
        source.dimension < D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
        source.dimension > D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
        source.format >= 192 ||
        (source.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && source.height != 1) ||
        (source.sampleCount > 1 && (source.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                                   source.mipLevels != 1)) ||
        ![device supportsTextureSampleCount:source.sampleCount])
        return nil;

    NativeTextureDescription projected{};
    if(!projectTexture(source,linearBacking,projected))return nil;
    if(sparse||disableCompression)projected.flags|=TextureDisableCompression;
    const auto &format = formatRecord(projected.format);
    if (format.isBlockCompressed() && source.castableCount) {
        const auto *end=source.castableFormats+source.castableCount;
        const bool ordinaryCast=std::any_of(source.castableFormats,end,[&](std::uint32_t f){
            const auto &r=formatRecord(static_cast<DXGI_FORMAT>(f));
            return !r.isBlockCompressed()&&r.primaryPixelFormat&&
                r.ordinaryCastClass==format.compressedBlockBytes();
        });
        if(ordinaryCast)projected.flags&=~(TextureRenderTarget|TextureUnorderedAccess);
    }
    if ((source.format >= 104 && source.format <= 106) || source.format == 110 || (sparse&&source.format==DXGI_FORMAT_NV12))
        return nil;
    const auto pixelFormat = projected.flags & TextureDepthStencil
        ? format.depthStencilPixelFormat : format.primaryPixelFormat;
    if (pixelFormat == MTLPixelFormatInvalid)
        return nil;

    auto *descriptor=newResourceTextureDescriptor(projected, options, sparse);
    if(descriptor&&!linearBacking&&nativePacked4444(source))
        descriptor.swizzle=MTLTextureSwizzleChannelsDefault;
    return descriptor;
}

MTLTextureDescriptor *newTextureDescriptor(id<MTLDevice> device,
    const TextureDescription &source, MTLResourceOptions options,bool sparse,bool linearBacking)
{
    return newTextureDescriptorImpl(device,source,options,sparse,linearBacking,false);
}

static void alignTextureBlockExtents(MTLTextureDescriptor *descriptor)
{
    constexpr std::uint64_t blockAlignment[] = {
        4,4,4,4,4,4,1,1,1,1,4,4,4,4,1,1,1,1,1,1,4,4,4,4
    };
    const auto format=std::uint64_t(descriptor.pixelFormat);
    const auto block=format-130<std::size(blockAlignment)?blockAlignment[format-130]:1;
    descriptor.width=(descriptor.width+block-1)&-block;
    descriptor.height=(descriptor.height+block-1)&-block;
}

struct PlacedTextureLayout {
    MTLSizeAndAlign tiled{},linear{};
    NSUInteger length=0,rowBytes=0,imageBytes=0;
    MTLSizeAndAlign allocation() const {return linear.size?linear:tiled;}
};

static void placedLinearArrayLayout(id<MTLDevice> device,MTLTextureDescriptor *descriptor,
    const DXGIFormatRecord &format,MTLResourceOptions options,PlacedTextureLayout &layout)
{
    if(descriptor.textureType!=MTLTextureType2DArray||descriptor.mipmapLevelCount!=1||
        descriptor.storageMode!=MTLStorageModePrivate||!format.ordinaryCastClass||
        !descriptor.width||!descriptor.height||!descriptor.arrayLength||
        (descriptor.width==descriptor.height&&descriptor.arrayLength>=6))return;
    constexpr auto legacyX24Stencil=static_cast<MTLPixelFormat>(262);
    const auto pixel=descriptor.pixelFormat;
    if((format.depthStencilPixelFormat!=MTLPixelFormatInvalid&&pixel==format.depthStencilPixelFormat)||
        pixel==legacyX24Stencil||pixel==MTLPixelFormatX32_Stencil8||
        pixel==MTLPixelFormatGBGR422||pixel==MTLPixelFormatBGRG422)return;
    static const auto support=sel_registerName("supports2DLinearTexArraySPI");
    static const auto rowAlignment=sel_registerName("linearTextureArrayAlignmentBytes");
    static const auto imageAlignment=sel_registerName("linearTextureArrayAlignmentSlice");
    if(![device respondsToSelector:support]||![device respondsToSelector:rowAlignment]||
        ![device respondsToSelector:imageAlignment]||
        !reinterpret_cast<bool (*)(id,SEL)>(objc_msgSend)(device,support))return;
    const auto query=reinterpret_cast<NSUInteger (*)(id,SEL)>(objc_msgSend);
    const auto rowAlign=query(device,rowAlignment),imageAlign=query(device,imageAlignment);
    const auto formatAlign=[device minimumLinearTextureAlignmentForPixelFormat:descriptor.pixelFormat];
    if(!rowAlign||(rowAlign&(rowAlign-1))||!imageAlign||(imageAlign&(imageAlign-1))||
        !formatAlign||(formatAlign&(formatAlign-1)))return;
    const auto pitchAlign=std::max(rowAlign,formatAlign);
    const auto physicalBytes=format.ordinaryCastClass==12?16u:format.ordinaryCastClass;
    if(descriptor.width>(NSUIntegerMax-(pitchAlign-1))/physicalBytes)return;
    const auto rowBytes=(descriptor.width*physicalBytes+pitchAlign-1)&-pitchAlign;
    if(descriptor.height>NSUIntegerMax/rowBytes)return;
    const auto imageBytes=rowBytes*descriptor.height;
    if(imageBytes%imageAlign||descriptor.arrayLength>device.maxBufferLength/imageBytes)return;
    const auto length=imageBytes*descriptor.arrayLength;
    const auto linear=[device heapBufferSizeAndAlignWithLength:length options:options];
    if(!linear.size||linear.size<length||!linear.align||(linear.align&(linear.align-1))||
        D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT%linear.align||linear.size>layout.tiled.size||
        (linear.size==layout.tiled.size&&layout.tiled.align<=D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT))return;
    layout.linear=linear;layout.length=length;layout.rowBytes=rowBytes;layout.imageBytes=imageBytes;
}

static MTLTextureDescriptor *newPlacedTextureDescriptor(id<MTLDevice> device,const TextureDescription &source,
    MTLResourceOptions options,bool allocationQuery,bool allowCompact,PlacedTextureLayout &layout)
{
    layout={};
    const auto &format=formatRecord(static_cast<DXGI_FORMAT>(source.format));
    const auto texelBytes=format.ordinaryCastClass;
    const bool compact=allowCompact&&source.dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D&&
        source.layout==D3D12_TEXTURE_LAYOUT_UNKNOWN&&source.sampleCount==1&&!source.flags&&!source.castableCount&&
        !format.isBlockCompressed()&&texelBytes&&source.height&&
        source.width<=D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT/(std::uint64_t(source.height)*texelBytes);
    if(compact&&allocationQuery)options=MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked;
    auto *descriptor=newTextureDescriptor(device,source,options);
    if(!descriptor)return nil;
    if(allocationQuery)alignTextureBlockExtents(descriptor);
    layout.tiled=[device heapTextureSizeAndAlignWithDescriptor:descriptor];
    if(!compact||!layout.tiled.size||!layout.tiled.align)return descriptor;
    auto *candidate=newTextureDescriptorImpl(device,source,options,false,false,true);
    if(!candidate)return descriptor;
    if(allocationQuery)alignTextureBlockExtents(candidate);
    const auto alternate=[device heapTextureSizeAndAlignWithDescriptor:candidate];
    if(alternate.size&&alternate.align&&layout.tiled.align%alternate.align==0&&alternate.size<layout.tiled.size){
        [descriptor release];
        layout.tiled=alternate;
        descriptor=candidate;
    }else [candidate release];
    placedLinearArrayLayout(device,descriptor,format,options,layout);
    return descriptor;
}

static PlacedTextureStatus newBufferBackedArrayTexture(id<MTLBuffer> buffer,MTLTextureDescriptor *descriptor,
    NSUInteger offset,NSUInteger rowBytes,NSUInteger imageBytes,id<MTLTexture> &texture)
{
    texture=nil;
    if(!buffer)return PlacedTextureStatus::OutOfMemory;
    if(descriptor.textureType!=MTLTextureType2DArray||descriptor.mipmapLevelCount!=1||
        !rowBytes||!imageBytes||!descriptor.arrayLength||offset>buffer.length||
        descriptor.arrayLength>(buffer.length-offset)/imageBytes)return PlacedTextureStatus::InvalidArgument;
    const auto alignment=[buffer.device minimumLinearTextureAlignmentForPixelFormat:descriptor.pixelFormat];
    if(!alignment||offset%alignment||rowBytes%alignment)return PlacedTextureStatus::Unsupported;
    static const auto create=sel_registerName("newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:");
    if(![buffer respondsToSelector:create])return PlacedTextureStatus::Unsupported;
    descriptor.allowGPUOptimizedContents=NO;
    texture=reinterpret_cast<id<MTLTexture> (*)(id,SEL,MTLTextureDescriptor *,NSUInteger,NSUInteger,NSUInteger)>(
        objc_msgSend)(buffer,create,descriptor,offset,rowBytes,imageBytes);
    if(!texture)return PlacedTextureStatus::OutOfMemory;
    const auto expected=descriptor.swizzle,actual=texture.swizzle;
    if(texture.buffer==buffer&&texture.bufferOffset==offset&&texture.bufferBytesPerRow==rowBytes&&
        texture.textureType==descriptor.textureType&&texture.arrayLength==descriptor.arrayLength&&
        texture.width==descriptor.width&&texture.height==descriptor.height&&texture.mipmapLevelCount==1&&
        texture.pixelFormat==descriptor.pixelFormat&&texture.allocatedSize<=buffer.allocatedSize&&
        expected.red==actual.red&&expected.green==actual.green&&expected.blue==actual.blue&&expected.alpha==actual.alpha)
        return PlacedTextureStatus::Success;
    [texture release];texture=nil;
    return PlacedTextureStatus::Unsupported;
}

id<MTLTexture> newNativeTextureView(id<MTLTexture> texture,MTLPixelFormat format,MTLTextureType type,
    NSRange levels,NSRange slices,MTLTextureSwizzleChannels swizzle)
{
    auto buffer=texture.textureType==MTLTextureType2DArray?texture.buffer:nil;
    if(!buffer)return [texture newTextureViewWithPixelFormat:format textureType:type levels:levels slices:slices swizzle:swizzle];
    if(type!=MTLTextureType2DArray||levels.location||levels.length!=1||!slices.length||
        slices.location>=texture.arrayLength||slices.length>texture.arrayLength-slices.location)return nil;
    const auto rowBytes=texture.bufferBytesPerRow,height=texture.height;
    if(!rowBytes||!height||height>NSUIntegerMax/rowBytes)return nil;
    const auto imageBytes=rowBytes*height;
    if(slices.location>(NSUIntegerMax-texture.bufferOffset)/imageBytes)return nil;
    const auto offset=texture.bufferOffset+slices.location*imageBytes;
    auto *descriptor=[MTLTextureDescriptor new];
    descriptor.pixelFormat=format;descriptor.textureType=type;descriptor.width=texture.width;
    descriptor.height=height;descriptor.arrayLength=slices.length;
    descriptor.resourceOptions=buffer.resourceOptions;
    descriptor.usage=texture.usage;
    descriptor.swizzle=swizzle;
    id<MTLTexture> view=nil;
    newBufferBackedArrayTexture(buffer,descriptor,offset,rowBytes,imageBytes,view);
    [descriptor release];
    return view;
}

PlacedTextureStatus newPlacedTexture(id<MTLHeap> heap,const TextureDescription &source,NSUInteger offset,
    id<MTLTexture> &texture)
{
    texture=nil;
    PlacedTextureLayout layout{};
    auto *descriptor=newPlacedTextureDescriptor(heap.device,source,heap.resourceOptions,false,true,layout);
    if(!descriptor)return PlacedTextureStatus::Unsupported;
    auto status=PlacedTextureStatus::InvalidArgument;
    if(layout.tiled.align&&offset<=NSUIntegerMax-(layout.tiled.align-1)&&offset<=heap.size){
        const auto tiledOffset=(offset+layout.tiled.align-1)&-layout.tiled.align;
        const auto displacement=tiledOffset-offset;
        const auto small=NSUInteger(D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT);
        const bool haveLinearSpan=layout.linear.size&&layout.linear.size<=NSUIntegerMax-(small-1);
        const auto linearSpan=haveLinearSpan?(layout.linear.size+small-1)&-small:0;
        if(!haveLinearSpan||(displacement<=linearSpan&&layout.tiled.size<=linearSpan-displacement)){
            if(tiledOffset<=heap.size&&layout.tiled.size<=heap.size-tiledOffset){
                texture=[heap newTextureWithDescriptor:descriptor offset:tiledOffset];
                status=texture?PlacedTextureStatus::Success:PlacedTextureStatus::OutOfMemory;
            }
        }else if(offset%layout.linear.align==0&&layout.linear.size<=heap.size-offset){
            auto buffer=[heap newBufferWithLength:layout.length options:heap.resourceOptions offset:offset];
            if(!buffer)status=PlacedTextureStatus::OutOfMemory;
            else if(buffer.heap==heap&&buffer.heapOffset==offset&&buffer.length==layout.length&&
                buffer.allocatedSize<=layout.linear.size)
                status=newBufferBackedArrayTexture(buffer,descriptor,0,layout.rowBytes,layout.imageBytes,texture);
            else status=PlacedTextureStatus::Unsupported;
            [buffer release];
        }
    }
    [descriptor release];
    return status;
}

static bool planarPlacement(id<MTLDevice> device,const TextureDescription &source,
    MTLResourceOptions options,NativePlanarPlacement &placement)
{
    TextureDescription luma{},chroma{};
    if(!planarTextureDescription(source,0,luma)||!planarTextureDescription(source,1,chroma))return false;
    if(source.format==DXGI_FORMAT_NV12){
        NativeTextureDescription native{};
        if(!projectTexture(source,false,native))return false;
        if(formatRecord(DXGI_FORMAT_NV12).primaryPixelFormat!=formatRecord(DXGI_FORMAT_R8_UNORM).primaryPixelFormat)
            return false;
        native.flags|=TextureUnorderedAccess;
        placement=placePlanarTexture(device,native,options);
        return placement.size&&placement.alignment&&placement.chromaOffset<placement.size;
    }
    auto *a=newTextureDescriptor(device,luma,options),*b=newTextureDescriptor(device,chroma,options);
    if(!a||!b){[a release];[b release];return false;}
    const auto first=[device heapTextureSizeAndAlignWithDescriptor:a],second=[device heapTextureSizeAndAlignWithDescriptor:b];
    [a release];[b release];
    if(!first.size||!first.align||!second.size||!second.align||first.size>UINT64_MAX-(second.align-1))return false;
    const auto offset=(first.size+second.align-1)&-second.align;
    if(second.size>UINT64_MAX-offset)return false;
    placement={offset,offset+second.size,std::max(first.align,second.align)};return true;
}

NativeTextureStorage newPlanarTextureStorage(const MetalDevice &owner,const TextureDescription &source,
    id<MTLHeap> heap,std::uint64_t offset)
{
    auto device=owner.native();
    NativeTextureStorage storage;
    TextureDescription luma{},chroma{};
    const auto options=heap?heap.resourceOptions:MTLResourceOptions(MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked);
    NativePlanarPlacement placement{};
    if(!planarTextureDescription(source,0,luma)||!planarTextureDescription(source,1,chroma)||
        !planarPlacement(device,source,options,placement)||offset>UINT64_MAX-(placement.alignment-1))return storage;
    if(source.format==DXGI_FORMAT_NV12)luma.format=source.format;
    auto *a=newTextureDescriptor(device,luma,options),*b=newTextureDescriptor(device,chroma,options);
    if(!a||!b){[a release];[b release];return storage;}
    if(!heap){
        if(placement.size>UINT64_MAX-(placement.alignment-1)){[a release];[b release];return storage;}
        auto *desc=[MTLHeapDescriptor new];desc.type=MTLHeapTypePlacement;desc.resourceOptions=options;
        desc.size=(placement.size+placement.alignment-1)&-placement.alignment;
        heap=owner.newHeap(desc,storage.memory);[desc release];storage.ownedHeap=heap;
    }
    const auto aligned=(offset+placement.alignment-1)&-placement.alignment;
    if(heap&&aligned<=heap.size&&placement.size<=heap.size-aligned){
        storage.primary=[heap newTextureWithDescriptor:a offset:aligned];
        storage.chroma=[heap newTextureWithDescriptor:b offset:aligned+placement.chromaOffset];
    }
    [a release];[b release];
    if(!storage.primary||!storage.chroma){storage.release();return {};}
    storage.format=source.format;return storage;
}

bool linearTextureLayout(id<MTLDevice> device,const TextureDescription &source,LinearTextureLayout &layout,
    std::uint64_t rowPitch,std::uint64_t imagePitch)
{
    layout={};
    const bool rowMajor=source.layout==D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if(!rowMajor&&(rowPitch||imagePitch))return false;
    layout.fixedRowPitch=rowPitch;layout.fixedImagePitch=imagePitch;
    if(source.dimension<D3D12_RESOURCE_DIMENSION_TEXTURE1D||source.dimension>D3D12_RESOURCE_DIMENSION_TEXTURE3D||
        !source.depthOrArraySize||source.sampleCount!=1||source.format>=std::size(dxgi_info)||
        (source.flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)||source.format==106)return false;
    const auto count=planarVideoPlanes(source.format);
    for(unsigned plane=0;plane<count;++plane){
        TextureDescription physical=source;
        if(count>1&&!planarTextureDescription(source,plane,physical))return false;
        const auto pixels=videoPixelsPerTexel(physical.format);
        if(pixels>1){
            if(!source.width||(source.width&1)||source.dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||source.mipLevels!=1)
                return false;
        }
        if(const auto packed=packedVideoStorageFormat(physical.format))physical.format=packed;
        const auto &row=formatRecord(physical.castableCount?textureBitStorageFormat(static_cast<DXGI_FORMAT>(physical.format)):
            static_cast<DXGI_FORMAT>(physical.format));
        if(!row.primaryPixelFormat)return false;
        const bool compressed=row.isBlockCompressed();
        const bool depth=row.primaryPixelFormat==row.depthStencilPixelFormat;
        if(depth&&!linearDepthFormat(physical.format))return false;
        const auto native=depth?NSUInteger(256):compressed?row.compressedBlockBytes():
            [device minimumLinearTextureAlignmentForPixelFormat:row.primaryPixelFormat];
        if(!native||native>UINT32_MAX)return false;
        auto &p=layout.planes[plane];
        p.alignment=rowMajor?256u:static_cast<std::uint32_t>(compressed?native:std::max<NSUInteger>(256,native));
        p.blockWidth=pixels>1?pixels:(compressed||packedRgbTextureFormat(physical.format))?row.blockWidth:1;
        p.blockHeight=compressed?row.blockHeight:1;
        p.blockBytes=compressed?row.compressedBlockBytes():row.ordinaryCastClass;
        if(rowMajor){
            if(!p.blockBytes||rowPitch%p.blockBytes||imagePitch%p.blockBytes)return false;
            if(rowPitch)p.alignment=static_cast<std::uint32_t>(std::min<std::uint64_t>(p.alignment,rowPitch&-rowPitch));
            if(imagePitch)p.alignment=static_cast<std::uint32_t>(std::min<std::uint64_t>(p.alignment,imagePitch&-imagePitch));
        }
        p.subsample=planarVideoSubsample(source.format,plane);
    }
    if(source.format==DXGI_FORMAT_NV11){
        if(layout.planes[1].alignment>UINT32_MAX/2)return false;
        layout.planes[0].alignment=std::max(layout.planes[0].alignment,layout.planes[1].alignment*2);
    }
    LinearSubresourceLayout subresource{};
    return describeLinearTexture(source,layout,0,subresource,layout.bytes)&&layout.bytes<=device.maxBufferLength;
}

NativeTextureStorage newLinearTexture(id<MTLBuffer> buffer,NSUInteger offset,const TextureDescription &source,
    const LinearTextureLayout &layout)
{
    NativeTextureStorage storage;
    if(!buffer||buffer.storageMode!=MTLStorageModeShared||rgb96TextureFormat(source.format)||nativePacked4444(source)||
        packedRgbTextureFormat(source.format)||source.dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D||
        source.depthOrArraySize!=1||textureMipLevels(source)!=1||offset>buffer.length||layout.bytes>buffer.length-offset)
        return storage;
    for(unsigned plane=0;plane<planarVideoPlanes(source.format);++plane){
        TextureDescription physical=source;
        if(planarVideoPlanes(source.format)>1&&!planarTextureDescription(source,plane,physical)){storage.release();return {};}
        const auto &row=formatRecord(static_cast<DXGI_FORMAT>(physical.format));
        if(row.isBlockCompressed()||!row.primaryPixelFormat||row.primaryPixelFormat==row.depthStencilPixelFormat){
            storage.release();return {};
        }
        LinearSubresourceLayout subresource{};std::uint64_t bytes=0;
        if(!describeLinearTexture(source,layout,plane,subresource,bytes)||bytes!=layout.bytes){storage.release();return {};}
        auto *descriptor=newTextureDescriptor(buffer.device,physical,
            MTLResourceStorageModeShared|MTLResourceHazardTrackingModeTracked,false,true);
        if(!descriptor){storage.release();return {};}
        const auto align=[buffer.device minimumLinearTextureAlignmentForPixelFormat:descriptor.pixelFormat];
        auto texture=align&&!((offset+subresource.offset)%align)?
            [buffer newTextureWithDescriptor:descriptor offset:offset+subresource.offset bytesPerRow:subresource.rowPitch]:nil;
        [descriptor release];
        if(!texture){storage.release();return {};}
        if(!plane)storage.primary=texture;else storage.chroma=texture;
    }
    storage.format=source.format;return storage;
}

NativeTextureStorage newSharedSurfaceStorage(id<MTLDevice> device, void *storage, NSUInteger length,
    std::uint32_t width, std::uint32_t height, std::uint32_t format, std::uint32_t rowPitch,
    std::shared_ptr<void> lease)
{
    if (!device || !storage || !lease || !width || !height || !rowPitch || !length || (length & 65535) ||
        (reinterpret_cast<std::uintptr_t>(storage) & 16383) || rowPitch * asb_surface_rows(format, height) > length)
        return {};
    initializeTextureFormats(device);
    TextureDescription description{width, height, 3, format, 1, 1, 1, 0, 0, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    auto buffer = [device newBufferWithBytesNoCopy:storage length:length
        options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked
        deallocator:^(void *, NSUInteger) { (void)lease; }];
    if (!buffer) return {};
    NativeTextureStorage texture;
    if (asb_surface_video_format(format)) {
        description.flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        LinearTextureLayout layout{};
        LinearSubresourceLayout luma{}, chroma{};
        std::uint64_t bytes = 0;
        if (linearTextureLayout(device, description, layout) &&
            describeLinearTexture(description, layout, 0, luma, bytes) &&
            describeLinearTexture(description, layout, 1, chroma, bytes) &&
            luma.rowPitch == rowPitch && chroma.rowPitch == rowPitch &&
            chroma.offset == std::uint64_t(rowPitch) * height)
            texture = newLinearTexture(buffer, 0, description, layout);
    } else {
        auto *descriptor = newTextureDescriptor(device, description,
            MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked);
        if (descriptor) {
            const auto alignment = [device minimumLinearTextureAlignmentForPixelFormat:descriptor.pixelFormat];
            if (alignment && !(rowPitch % alignment))
                texture = NativeTextureStorage([buffer newTextureWithDescriptor:descriptor offset:0 bytesPerRow:rowPitch], format);
            [descriptor release];
        }
    }
    [buffer release];
    return texture;
}

id<MTLTexture> newSharedSurfaceTexture(id<MTLDevice> device, void *storage, NSUInteger length,
    std::uint32_t width, std::uint32_t height, std::uint32_t format, std::uint32_t rowPitch,
    std::shared_ptr<void> lease)
{
    if (asb_surface_video_format(format)) return nil;
    return newSharedSurfaceStorage(device, storage, length, width, height, format, rowPitch, std::move(lease)).primary;
}

bool resourceAllocation(id<MTLDevice> device, const TextureDescription &source,
    std::uint64_t requestedAlignment, std::uint64_t &bytes, std::uint64_t &alignment)
{
    bytes = UINT64_MAX;
    alignment = 65536;
    std::uint64_t nativeSize = 0, selected = 65536;
    const bool tight=(source.flags&TightAlignmentResourceFlag)&&!(source.flags&D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
    if(tight&&requestedAlignment&&(requestedAlignment&(requestedAlignment-1)))return false;
    if(samplerFeedbackFormat(source.format)){
        auto *descriptor=newTextureDescriptor(device,source,0);
        if(!descriptor)return false;
        const auto native=[device heapTextureSizeAndAlignWithDescriptor:descriptor];
        [descriptor release];
        const std::uint64_t selected=tight?(requestedAlignment>4096?65536:4096):
            (requestedAlignment?requestedAlignment:65536);
        if((selected!=65536&&selected!=4096)||!native.size||!native.align||
            (tight&&requestedAlignment>selected))return false;
        const auto padding=native.align>selected?native.align-selected:0;
        if(native.size>UINT64_MAX-padding||native.size+padding>UINT64_MAX-(selected-1))return false;
        bytes=(native.size+padding+selected-1)&-selected;
        alignment=selected;
        return true;
    }
    bool disableCompression = false;
    if (!castableFormats(source,disableCompression)) return false;
    if (source.dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (!source.width || source.width > device.maxBufferLength)
            return false;
        if(tight){
            if(requestedAlignment>4096)return false;
            const auto native=[device heapBufferSizeAndAlignWithLength:source.width
                options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
            selected=requestedAlignment>256?4096u:256u;
            if(!native.align||native.align>256||selected%native.align||!native.size||
                source.width>UINT64_MAX-(selected-1)||native.size>((source.width+selected-1)&-selected))return false;
            nativeSize=source.width;
        }else{
            if(requestedAlignment&&requestedAlignment!=65536)return false;
            nativeSize=[device heapBufferSizeAndAlignWithLength:source.width options:0].size;
        }
    } else {
        auto allocationDescription=source;
        if(allocationDescription.layout==D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)
            allocationDescription.layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
        MTLSizeAndAlign native{};
        if(planarVideoPlanes(source.format)>1){
            if(source.layout!=D3D12_TEXTURE_LAYOUT_UNKNOWN)return false;
            NativePlanarPlacement placement{};
            if(!planarPlacement(device,allocationDescription,0,placement))return false;
            native={placement.size,placement.alignment};
        }else{
            PlacedTextureLayout placement{};
            auto *descriptor=newPlacedTextureDescriptor(device,allocationDescription,0,true,
                source.layout==D3D12_TEXTURE_LAYOUT_UNKNOWN,placement);
            if(!descriptor)return false;
            native=placement.allocation();
            [descriptor release];
        }
        nativeSize = native.size;
        const std::uint64_t normal = source.sampleCount >= 2 ? 0x400000 : 0x10000;
        const std::uint64_t small = source.sampleCount >= 2 ? 0x10000 : 0x1000;
        const bool isSmall = requestedAlignment == small;
        if(!tight&&requestedAlignment&&requestedAlignment!=normal&&!isSmall)return false;
        selected=isSmall?small:normal;
        const auto &row = formatRecord(textureBitStorageFormat(static_cast<DXGI_FORMAT>(source.format)));
        auto width = static_cast<std::uint32_t>(source.width);
        auto height = source.height;
        if (row.isBlockCompressed()) {
            if (!row.blockWidth || !row.blockHeight)
                return false;
            width = std::max(1u, width / row.blockWidth);
            height = std::max(1u, height / row.blockHeight);
        }
        const std::uint32_t depth = source.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
            ? source.depthOrArraySize : 1;
        std::uint64_t score=std::uint32_t(width*height*depth*row.flaggedCastClass);
        if(const auto packed=packedVideoStorageFormat(source.format))
            score=std::uint64_t(width)*height*formatRecord(static_cast<DXGI_FORMAT>(packed)).ordinaryCastClass/
                videoPixelsPerTexel(source.format);
        if(source.format==DXGI_FORMAT_P010||source.format==DXGI_FORMAT_P016||source.format==DXGI_FORMAT_NV11){
            const auto &luma=formatRecord(static_cast<DXGI_FORMAT>(planarVideoPlaneFormat(source.format,0)));
            const auto &chroma=formatRecord(static_cast<DXGI_FORMAT>(planarVideoPlaneFormat(source.format,1)));
            const auto subsample=planarVideoSubsample(source.format,1);
            score=std::uint64_t(width)*height*luma.flaggedCastClass+
                std::uint64_t(width>>(subsample>>4))*(height>>(subsample&15))*chroma.flaggedCastClass;
        }
        if(tight){
            if(!native.align||!native.size)return false;
            const bool eligible=source.layout==D3D12_TEXTURE_LAYOUT_UNKNOWN&&score<=normal&&
                !(source.flags&(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET|D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
            selected=eligible?small:normal;
            if(requestedAlignment>selected)return false;
            if(native.align>selected){
                if(nativeSize>UINT64_MAX-(native.align-selected))return false;
                nativeSize+=native.align-selected;
            }
        }else if (score > normal) {
            if (isSmall)
                return false;
        } else if (source.sampleCount == 1 && native.align > selected) {
            if (nativeSize > UINT64_MAX - (native.align-selected))return false;
            nativeSize += native.align-selected;
        }
    }
    if (!nativeSize || nativeSize > UINT64_MAX - (selected - 1))
        return false;
    bytes = (nativeSize + selected - 1) & -selected;
    alignment = selected;
    return true;
}

} // namespace asb
