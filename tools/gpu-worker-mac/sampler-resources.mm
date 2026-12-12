#include "sampler-resources.h"
#include "native-diagnostics.h"
#include "metal-core.h"
#include "../transport/device-protocol.h"

#define BOOL ASBWindowsBOOL
#define D3D12_IGNORE_SDK_LAYERS
#include <unknwn.h>
#include <d3d12.h>
#undef D3D12_IGNORE_SDK_LAYERS
#undef BOOL

#include <cstring>
#include <mutex>
#include <algorithm>

struct NativeSamplerDescription {
    std::uint16_t filter;
    std::uint8_t u, v, w, reserved[3];
    float lodBias;
    std::uint32_t maxAnisotropy;
    std::uint8_t comparison, borderColor, reserved2[2];
    float lodMin, lodMax;
};
static_assert(sizeof(D3D12_SAMPLER_DESC) == 52);

template<class Description>
static NativeSamplerDescription translateSamplerDescription(const Description &description,std::uint8_t border)
{
    return {static_cast<std::uint16_t>(description.Filter),
        static_cast<std::uint8_t>(description.AddressU),static_cast<std::uint8_t>(description.AddressV),
        static_cast<std::uint8_t>(description.AddressW),{},description.MipLODBias,description.MaxAnisotropy,
        static_cast<std::uint8_t>(description.ComparisonFunc),border,{},description.MinLOD,description.MaxLOD};
}

static NativeSamplerDescription translateSampler(const D3D12_SAMPLER_DESC &description)
{
    #pragma clang fp exceptions(strict)
    const auto [r,g,b,a]=description.BorderColor;
    const bool black=(r==0)&(g==0)&(b==0);
    const bool opaqueBlack=black&&a==1;
    const bool opaqueWhite=r==1&&g==1&&b==1&&a==1;
    const bool transparentBlack=black&&a==0;
    if(opaqueBlack)return translateSamplerDescription(description,1);
    if(opaqueWhite)return translateSamplerDescription(description,2);
    if(transparentBlack)return translateSamplerDescription(description,0);
    const bool aboveWhite=(1<r)&(1<g)&(1<b)&(1<a);
    return translateSamplerDescription(description,aboveWhite?2:0);
}

static NativeSamplerDescription translateSampler(const D3D12_STATIC_SAMPLER_DESC &description)
{
    static constexpr std::uint8_t colors[]={0,1,2,1,2};
    const auto index=static_cast<unsigned>(description.BorderColor);
    return translateSamplerDescription(description,index<std::size(colors)?colors[index]:0);
}

static volatile std::uint8_t family10=0;

static void reportUnsupportedFilter()
{
    static std::once_flag filterOnce;
    std::call_once(filterOnce,[]{asb_gpu_error("Unsupported sampler filter");});
}

static MTLSamplerAddressMode address(uint8_t mode) {
    constexpr MTLSamplerAddressMode map[] = {
        MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToEdge,
        MTLSamplerAddressModeClampToBorderColor, MTLSamplerAddressModeMirrorClampToEdge,
    };
    const auto i = uint8_t(mode - 2);
    return i < 4 ? map[i] : MTLSamplerAddressModeRepeat;
}

static float positiveLodOrSource(float source)
{
    #pragma clang fp exceptions(strict)
    return source<0.0f?0.0f:source;
}

static id<MTLSamplerState> CreateSamplerWithCoordinates(id<MTLDevice> device,const NativeSamplerDescription &s,bool nonNormalized) {
    MTLSamplerDescriptor *descriptor = [MTLSamplerDescriptor new];
    descriptor.supportArgumentBuffers = YES;

    const volatile NativeSamplerDescription &input = s;
    const uint32_t filter = input.filter;
    const uint8_t comparison = input.comparison;
    auto reduction = (family10 & 1) && uint16_t(filter - 0x100) < 0xd6
        ? (filter < 0x156 ? MTLSamplerReductionModeMinimum : MTLSamplerReductionModeMaximum)
        : MTLSamplerReductionModeWeightedAverage;
    const uint32_t anisotropy = input.maxAnisotropy;
    const uint32_t mode = filter & 0x7f;
    const bool anisotropic = mode == 0x55 || (mode == 0x54 && filter < 0x100);
    constexpr uint32_t validOrdinary = 0x00330033;
    const bool ordinary = mode <= 0x15 && (validOrdinary & (1u << mode));
    if (filter <= 0x1d5 && (anisotropic || ordinary)) {
        if (uint16_t(filter - 0x80) <= 0x55) {
            const auto compare = uint8_t(comparison - 1);
            descriptor.compareFunction = static_cast<MTLCompareFunction>(compare < 8 ? compare : 1);
        }
        descriptor.maxAnisotropy = anisotropic && anisotropy > 1 ? anisotropy : 1;
        descriptor.minFilter = anisotropic || (mode & 0x10) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        descriptor.magFilter = anisotropic || (mode & 0x04) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        descriptor.mipFilter = (mode & 0x01) ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
        if (family10 == 1)
            descriptor.reductionMode = reduction;
    } else {
        reportUnsupportedFilter();
    }
    descriptor.sAddressMode = address(s.u);
    descriptor.tAddressMode = address(s.v);
    descriptor.rAddressMode = address(s.w);

    const float lodMin = s.lodMin;
    descriptor.lodMinClamp = positiveLodOrSource(lodMin);
    const float lodMax = s.lodMax;
    descriptor.lodMaxClamp = positiveLodOrSource(lodMax);
    if (descriptor.sAddressMode == MTLSamplerAddressModeClampToBorderColor ||
        descriptor.tAddressMode == MTLSamplerAddressModeClampToBorderColor ||
        descriptor.rAddressMode == MTLSamplerAddressModeClampToBorderColor) {
        const auto border = s.borderColor;
        descriptor.borderColor = static_cast<MTLSamplerBorderColor>(border <= 2 ? border : 0);
    }
    if (family10 == 1)
        descriptor.lodBias = s.lodBias;
    if(nonNormalized){
        descriptor.normalizedCoordinates=NO;
        descriptor.mipFilter=MTLSamplerMipFilterNotMipmapped;
        descriptor.rAddressMode=MTLSamplerAddressModeClampToEdge;
        if(descriptor.borderColor==MTLSamplerBorderColorTransparentBlack){
            if(descriptor.sAddressMode==MTLSamplerAddressModeClampToBorderColor)
                descriptor.sAddressMode=MTLSamplerAddressModeClampToZero;
            if(descriptor.tAddressMode==MTLSamplerAddressModeClampToBorderColor)
                descriptor.tAddressMode=MTLSamplerAddressModeClampToZero;
        }
    }
    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:descriptor];
    [descriptor release];
    return sampler;
}

static id<MTLSamplerState> CreateSampler(id<MTLDevice> device,const NativeSamplerDescription &s) {
    return CreateSamplerWithCoordinates(device,s,false);
}

static void encodeSampler(std::uint64_t (&record)[3],id<MTLSamplerState> sampler,std::uint32_t metadata)
{
    record[0]=sampler.gpuResourceID._impl;
    record[1]=0;
    record[2]=metadata;
}

namespace asb {

void initializeSamplerCapabilities(id<MTLDevice> device)
{
    static std::once_flag once;
    std::call_once(once,[&]{family10=nativeFamily10Features(device);});
}

std::uint32_t nativeSamplerHeapCapacity(id<MTLDevice> device,bool staticSamplers)
{
    const auto native=device.maxArgumentBufferSamplerCount;
    const auto reserved=staticSamplers?3u*D3D12_MAX_LIVE_STATIC_SAMPLERS:0u;
    if(native<=reserved)return 0;
    const auto span=std::min<std::uint64_t>((native-reserved)/3,UINT32_MAX/(packedBorderCompanionRegisterBase*2));
    return static_cast<std::uint32_t>(span);
}

template<class Desc>
static id<MTLSamplerState> createNativeSampler(id<MTLDevice> device,const Desc &description,std::uint32_t flags)
{
    // Reduction modes need the family10/compiler route. Reject rather
    // than silently substituting ordinary weighted filtering.
    const auto filter=static_cast<unsigned int>(description.Filter);
    if(filter>=0x100&&(!family10||(filter&0x7fu)==0x54))return nil;
    if(!(flags&SamplerNonNormalized))return CreateSampler(device,translateSampler(description));
    const auto ordinary=filter&~0x180u;
    const auto validAddress=[](auto address){return address==D3D12_TEXTURE_ADDRESS_MODE_CLAMP||address==D3D12_TEXTURE_ADDRESS_MODE_BORDER;};
    if(!family10||(ordinary!=0&&ordinary!=0x14)||(filter&0x180u)==0x80u||
        description.MinLOD!=0||description.MaxLOD!=0||!validAddress(description.AddressU)||!validAddress(description.AddressV))return nil;
    return CreateSamplerWithCoordinates(device,translateSampler(description),true);
}

id<MTLSamplerState> newSampler(id<MTLDevice> device,const D3D12_SAMPLER_DESC &description,std::uint32_t flags)
{
    if(flags&~(SamplerUintBorder|SamplerNonNormalized))return nil;
    if(!(flags&SamplerUintBorder))return createNativeSampler(device,description,flags);
    auto projected=description;
    std::uint32_t rgba[4];std::memcpy(rgba,description.BorderColor,sizeof(rgba));
    const bool border=description.AddressU==D3D12_TEXTURE_ADDRESS_MODE_BORDER||
        description.AddressV==D3D12_TEXTURE_ADDRESS_MODE_BORDER||description.AddressW==D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    if(border&&(!((rgba[0]==0&&rgba[1]==0&&rgba[2]==0&&rgba[3]<=1)||
        (rgba[0]==1&&rgba[1]==1&&rgba[2]==1&&rgba[3]==1))))return nil;
    for(unsigned i=0;i<4;++i)projected.BorderColor[i]=static_cast<float>(rgba[i]);
    return createNativeSampler(device,projected,flags);
}

bool packedBorderCompanions(const D3D12_SAMPLER_DESC &description,std::uint32_t flags,
    D3D12_SAMPLER_DESC &transparent,D3D12_SAMPLER_DESC &white)
{
    if((flags&SamplerUintBorder)||(static_cast<std::uint32_t>(description.Filter)&0x180u)==0x80u||
        (description.AddressU!=D3D12_TEXTURE_ADDRESS_MODE_BORDER&&description.AddressV!=D3D12_TEXTURE_ADDRESS_MODE_BORDER&&
            description.AddressW!=D3D12_TEXTURE_ADDRESS_MODE_BORDER))return false;
    const auto &color=description.BorderColor;
    if(color[0]!=0||color[1]!=0||color[2]!=0||color[3]!=1)return false;
    transparent=white=description;
    for(auto &component:transparent.BorderColor)component=0.0f;
    for(auto &component:white.BorderColor)component=1.0f;
    return true;
}

bool customBorderCompanion(const D3D12_SAMPLER_DESC &description,std::uint32_t flags,
    D3D12_SAMPLER_DESC &primary,D3D12_SAMPLER_DESC &companion,std::uint32_t &metadata)
{
    primary=description;
    const auto filter=static_cast<std::uint32_t>(description.Filter);
    if(description.AddressU!=D3D12_TEXTURE_ADDRESS_MODE_BORDER&&
        description.AddressV!=D3D12_TEXTURE_ADDRESS_MODE_BORDER&&
        description.AddressW!=D3D12_TEXTURE_ADDRESS_MODE_BORDER)return false;
    if(flags&SamplerUintBorder){
        if(flags&~(SamplerUintBorder|SamplerNonNormalized))return false;
        std::uint32_t color[4];std::memcpy(color,description.BorderColor,sizeof(color));
        if((color[0]==0&&color[1]==0&&color[2]==0&&color[3]<=1)||
            (color[0]==1&&color[1]==1&&color[2]==1&&color[3]==1))return false;
        std::memset(primary.BorderColor,0,sizeof(primary.BorderColor));
        companion=primary;
        const std::uint32_t white[4]={1,1,1,1};
        std::memcpy(companion.BorderColor,white,sizeof(white));
        metadata=SamplerMetadataCustomBorder|SamplerMetadataUintBorder;
        return true;
    }
    if(flags)return false;
    const bool comparison=(filter&0x180u)==0x80u;
    const bool reduction=(filter&0x100u)!=0;
    const auto mode=filter&0x7fu;
    if(!comparison&&(mode&~0x15u)&&mode!=0x54&&mode!=0x55)return false;
    const auto &color=description.BorderColor;
    if(reduction&&mode&&!std::all_of(color,color+4,[](float value){return value>=0.0f&&value<=1.0f;})){
        if(mode&0x41u)return false;
        companion=description;
        for(auto *address:{&companion.AddressU,&companion.AddressV,&companion.AddressW})
            if(*address==D3D12_TEXTURE_ADDRESS_MODE_BORDER)*address=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        metadata=SamplerMetadataCustomBorder|SamplerMetadataEdgeReduction;
        return true;
    }
    const bool black=color[0]==0&&color[1]==0&&color[2]==0;
    const bool white=color[0]==1&&color[1]==1&&color[2]==1&&color[3]==1;
    if(white||(black&&(color[3]==0||color[3]==1)))return false;
    const auto projected=translateSampler(description);
    if(projected.borderColor!=0&&projected.borderColor!=2)return false;
    const bool primaryWhite=projected.borderColor==2;
    if(comparison){
        const auto function=static_cast<std::uint32_t>(description.ComparisonFunc);
        if(function<1||function>8)return false;
        metadata=SamplerMetadataComparisonBorder|(primaryWhite?SamplerMetadataWhiteBorder:0u)|
            (function<<SamplerMetadataComparisonShift);
        return false;
    }
    companion=description;
    for(auto &component:companion.BorderColor)component=primaryWhite?0.0f:1.0f;
    metadata=SamplerMetadataCustomBorder|(primaryWhite?SamplerMetadataWhiteBorder:0u);
    if(reduction&&mode)metadata|=SamplerMetadataReductionBorder;
    return true;
}

void samplerRecord(id<MTLSamplerState> sampler, const D3D12_SAMPLER_DESC &description,
                   std::uint64_t (&record)[3])
{
    std::uint32_t metadata;
    std::memcpy(&metadata, &description.MipLODBias, sizeof(metadata));
    encodeSampler(record,sampler,metadata);
}

id<MTLSamplerState> newStaticSampler(id<MTLDevice> device,const D3D12_STATIC_SAMPLER_DESC &description,std::uint32_t flags)
{
    if(flags&~(SamplerUintBorder|SamplerNonNormalized))return nil;
    return createNativeSampler(device,description,flags);
}

void staticSamplerRecord(id<MTLSamplerState> sampler, const D3D12_STATIC_SAMPLER_DESC &description,
                         std::uint64_t (&record)[3])
{
    std::uint32_t metadata;
    std::memcpy(&metadata, &description.MipLODBias, sizeof(metadata));
    encodeSampler(record,sampler,metadata);
}

} // namespace asb
