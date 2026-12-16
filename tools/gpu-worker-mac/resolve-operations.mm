#include "resolve-operations.h"
#include "metal-core.h"
#include "native-utility-library.h"
#include "resource-views.h"
#include "texture-resources.h"
#define BOOL ASBWindowsBOOL
#include "../transport/command-stream.h"
#undef BOOL
#include <cstring>
#include <algorithm>
#include <cstdio>

namespace asb {
namespace {
bool mask(std::uint32_t x,std::uint32_t maximum,std::uint64_t bits)
{ return x<=maximum && ((bits>>x)&1); }
bool floatFormat(std::uint32_t x)
{ return mask(x,63,0x50800f01c2501c02ULL)||mask(x-65,60,0x1004a1003a0180e1ULL)||(x-552)<4; }
bool unsignedFormat(std::uint32_t x)
{ return mask(x,63,0x8020000200802000ULL)||mask(x-65,60,0x401004004000100ULL); }
bool depthFormat(MTLPixelFormat f)
{ return f==MTLPixelFormatDepth16Unorm || f==MTLPixelFormatDepth32Float || f==MTLPixelFormatDepth32Float_Stencil8; }
bool stencilFormat(MTLPixelFormat f)
{ return f==MTLPixelFormatStencil8 || f==MTLPixelFormatDepth32Float_Stencil8; }
struct OwnedTexture { id<MTLTexture> value=nil; ~OwnedTexture(){[value release];} };
}

ResolvePipelines::~ResolvePipelines()
{
    for(const auto &entry:pipeline_){[entry.second.pipeline release];[entry.second.arguments release];}
    for(const auto &entry:colorBlits_){[entry.second.pipeline release];[entry.second.arguments release];}
    for(const auto &entry:depth_)[entry.second release];
    [library_ release];
    [feedbackPipeline_ release];
    for(const auto &entry:multisampleUnpack_)[entry.second release];
    for(const auto &entry:multisamplePack_)[entry.second release];
    [multisampleLibrary_ release];
}

bool ResolvePipelines::syncMultisample(id<MTLCommandBuffer> submission,const TextureViewBacking &backing,
    NSUInteger firstSlice,NSUInteger sliceCount,bool toOrdinary,id<MTLFence> fence,bool wait)
{
    const auto base=backing.base,ordinary=backing.ordinary;
    const auto &layout=backing.multisample;
    if(!base||!ordinary||!sliceCount||firstSlice>=base.arrayLength||sliceCount>base.arrayLength-firstSlice||
        base.sampleCount<=1||base.sampleCount!=layout.samples()||
        ordinary.textureType!=MTLTextureType2DArray||ordinary.sampleCount!=1||
        base.pixelFormat!=ordinary.pixelFormat||ordinary.width!=(base.width<<layout.xShift)||
        ordinary.height!=(base.height<<layout.yShift)||ordinary.arrayLength!=(base.arrayLength<<layout.layerShift))return false;
    if(!multisampleLibrary_){
        constexpr auto source=R"MSL(
#include <metal_stdlib>
using namespace metal;
uint3 sample_position(uint2 coord,uint layer,uint sample,uint3 shift)
{
    uint3 mask=(uint3(1)<<shift)-1u;
    return (uint3(coord,layer)<<shift)|uint3((sample>>shift.z)&mask.x,
        sample>>(shift.z+shift.x),sample&mask.z);
}
uint sample_index(uint3 packed,uint3 shift)
{
    uint3 sub=packed&((uint3(1)<<shift)-1u);
    return sub.z|(sub.x<<shift.z)|(sub.y<<(shift.z+shift.x));
}
struct SamplePosition {
    float4 position [[position]];
    uint layer [[render_target_array_index]];
    uint layerValue [[flat]];
};
vertex SamplePosition sample_vertex(uint id [[vertex_id]],uint layer [[instance_id]])
{
    float2 xy=float2((id<<1)&2,id&2);
    return {float4(xy*2.0f-1.0f,0.0f,1.0f),layer,layer};
}
#define SAMPLE_SYNC(S,T) \
kernel void sample_unpack_##S(texture2d_ms<T,access::read> input [[texture(0)]], \
    texture2d_array<T,access::write> output [[texture(1)]],constant uint4 &params [[buffer(0)]], \
    uint3 packed [[thread_position_in_grid]]) { \
    uint3 shift=params.xyz;packed.z+=params.w<<shift.z; \
    uint3 logical=packed>>shift; \
    output.write(input.read(logical.xy,sample_index(packed,shift)),packed.xy,packed.z); \
} \
kernel void sample_unpack_array_##S(texture2d_ms_array<T,access::read> input [[texture(0)]], \
    texture2d_array<T,access::write> output [[texture(1)]],constant uint4 &params [[buffer(0)]], \
    uint3 packed [[thread_position_in_grid]]) { \
    uint3 shift=params.xyz;packed.z+=params.w<<shift.z; \
    uint3 logical=packed>>shift; \
    output.write(input.read(logical.xy,logical.z,sample_index(packed,shift)),packed.xy,packed.z); \
} \
fragment T##4 sample_pack_##S(SamplePosition in [[stage_in]],uint sample [[sample_id]], \
    texture2d_array<T,access::read> input [[texture(0)]],constant uint4 &params [[buffer(0)]]) { \
    uint3 packed=sample_position(uint2(in.position.xy),in.layerValue+params.w,sample,params.xyz); \
    return input.read(packed.xy,packed.z); \
}
SAMPLE_SYNC(f,float)
SAMPLE_SYNC(u,uint)
SAMPLE_SYNC(i,int)
)MSL";
        NSError *error=nil;
        multisampleLibrary_=[device_ newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&error];
        if(!multisampleLibrary_){
            std::fprintf(stderr,"Native multisample UAV transfer library: %s\n",error.localizedDescription.UTF8String);
            return false;
        }
    }
    const auto format=base.pixelFormat;
    const unsigned type=floatFormat(static_cast<std::uint32_t>(format))?0u:unsignedFormat(static_cast<std::uint32_t>(format))?1u:2u;
    const char scalar="fui"[type];
    const std::uint32_t shifts[4]={layout.xShift,layout.yShift,layout.layerShift,static_cast<std::uint32_t>(firstSlice)};
    NSError *error=nil;
    if(toOrdinary){
        const bool array=base.textureType==MTLTextureType2DMultisampleArray;
        const auto key=std::make_pair(type,array);
        auto found=multisampleUnpack_.find(key);
        if(found==multisampleUnpack_.end()){
            auto function=[multisampleLibrary_ newFunctionWithName:[NSString stringWithFormat:@"sample_unpack_%s%c",array?"array_":"",scalar]];
            if(!function)return false;
            auto pipeline=[device_ newComputePipelineStateWithFunction:function error:&error];
            [function release];
            if(!pipeline){
                if(error)std::fprintf(stderr,"Native multisample UAV unpack pipeline: %s\n",error.localizedDescription.UTF8String);
                return false;
            }
            found=multisampleUnpack_.emplace(key,pipeline).first;
        }
        auto encoder=[submission computeCommandEncoder];
        if(!encoder)return false;
        if(wait)[encoder waitForFence:fence];
        [encoder setComputePipelineState:found->second];
        [encoder setTexture:base atIndex:0];
        [encoder setTexture:ordinary atIndex:1];
        [encoder setBytes:shifts length:sizeof(shifts) atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(ordinary.width,ordinary.height,sliceCount<<layout.layerShift)
            threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [encoder updateFence:fence];[encoder endEncoding];
        return true;
    }
    const auto key=std::make_pair(format,base.sampleCount);
    auto found=multisamplePack_.find(key);
    if(found==multisamplePack_.end()){
        auto descriptor=[MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction=[multisampleLibrary_ newFunctionWithName:@"sample_vertex"];
        descriptor.fragmentFunction=[multisampleLibrary_ newFunctionWithName:[NSString stringWithFormat:@"sample_pack_%c",scalar]];
        descriptor.rasterSampleCount=base.sampleCount;
        descriptor.inputPrimitiveTopology=MTLPrimitiveTopologyClassTriangle;
        descriptor.colorAttachments[0].pixelFormat=format;
        auto pipeline=descriptor.vertexFunction&&descriptor.fragmentFunction?[device_ newRenderPipelineStateWithDescriptor:descriptor error:&error]:nil;
        [descriptor.vertexFunction release];[descriptor.fragmentFunction release];[descriptor release];
        if(!pipeline){
            if(error)std::fprintf(stderr,"Native multisample UAV pack pipeline: %s\n",error.localizedDescription.UTF8String);
            return false;
        }
        found=multisamplePack_.emplace(key,pipeline).first;
    }
    OwnedTexture target{firstSlice||sliceCount!=base.arrayLength?
        [base newTextureViewWithPixelFormat:format textureType:base.textureType levels:NSMakeRange(0,1)
            slices:NSMakeRange(firstSlice,sliceCount)]:[base retain]};
    if(!target.value)return false;
    auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture=target.value;
    pass.colorAttachments[0].loadAction=MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    pass.renderTargetArrayLength=sliceCount;
    auto encoder=[submission renderCommandEncoderWithDescriptor:pass];
    if(!encoder)return false;
    if(wait)[encoder waitForFence:fence beforeStages:MTLRenderStageVertex];
    [encoder setRenderPipelineState:found->second];
    [encoder setCullMode:MTLCullModeNone];
    [encoder setFragmentTexture:ordinary atIndex:0];
    [encoder setFragmentBytes:shifts length:sizeof(shifts) atIndex:0];
    [encoder setViewport:MTLViewport{0,0,double(base.width),double(base.height),0,1}];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:sliceCount];
    [encoder updateFence:fence afterStages:MTLRenderStageFragment];[encoder endEncoding];
    return true;
}

bool ResolvePipelines::transcodeFeedback(id<MTLCommandBuffer> submission,id<MTLTexture> feedback,NSUInteger slice,
    id<MTLTexture> decoded,NSUInteger decodedLevel,NSUInteger decodedSlice,
    id<MTLBuffer> decodedBuffer,NSUInteger bufferOffset,NSUInteger bufferPitch,
    MTLOrigin feedbackOrigin,MTLOrigin decodedOrigin,MTLSize size,std::uint32_t mip,
    const FeedbackMapLayout &layout,bool encode,id<MTLFence> fence,bool wait,id<MTLBuffer> predicate,NativeUtilityEncoding &batch,bool clear)
{
    if(!feedback||!size.width||!size.height||size.depth!=1||mip>=32||
        (clear?(decoded||decodedBuffer||!encode):((!decoded&&!decodedBuffer)||(decoded&&decodedBuffer))))return false;
    if(!feedbackPipeline_){
        constexpr auto source=R"MSL(
#include <metal_stdlib>
using namespace metal;
struct Params {
    uint2 feedbackOrigin;
    uint2 dataOrigin;
    ulong rowPitch;
    uint mip;
    uint isMin;
    uint encode;
    uint clear;
    uint2 pairedSize;
    uint2 regionSize;
    uint mipCount;
};
kernel void feedback_transcode(texture2d<uint,access::read_write> map [[texture(0)]],
    device uchar *data [[buffer(0)]],constant Params &p [[buffer(1)]],
    device const ulong *predicate [[buffer(2)]],uint2 xy [[thread_position_in_grid]])
{
    if(!predicate[0])return;
    uint2 coord=p.feedbackOrigin+xy;
    ulong offset=ulong(p.dataOrigin.y+xy.y)*p.rowPitch+p.dataOrigin.x+xy.x;
    if(p.encode){
        uint value=p.clear?(p.isMin?255u:0u):data[offset];
        if(p.isMin)map.write(uint4((value<15u?255u-value:0u)<<16,0,0,0),coord);
        else{
            uint mask=1u<<p.mip;
            uint old=map.read(coord).x;
            map.write(uint4((old&~mask)|(value?mask:0u),0,0,0),coord);
        }
    }else{
        uint value=map.read(coord).x;
        if(p.isMin){
            uint minimum=255u-((value>>16)&255u);
            uint2 start=coord*p.regionSize;
            uint2 end=min(start+p.regionSize,p.pairedSize);
            uint2 divisor=p.pairedSize*p.regionSize;
            for(uint mip=0;mip<p.mipCount&&mip<minimum;++mip){
                uint2 extent=max(uint2(1),p.pairedSize>>mip);
                uint2 lo=start*extent/divisor;
                uint2 hi=(end*extent+divisor-1u)/divisor;
                bool used=false;
                for(uint y=lo.y;y<hi.y;++y)
                    for(uint x=lo.x;x<hi.x;++x)
                        used|=(map.read(uint2(x,y)).x&(1u<<mip))!=0;
                if(used){minimum=mip;break;}
            }
            data[offset]=uchar(minimum);
        }else data[offset]=uchar((value&(1u<<p.mip))?255u:0u);
    }
}
)MSL";
        NSError *error=nil;
        auto library=[device_ newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&error];
        auto function=[library newFunctionWithName:@"feedback_transcode"];
        if(function)feedbackPipeline_=[device_ newComputePipelineStateWithFunction:function error:&error];
        [function release];[library release];
        if(!feedbackPipeline_){NSLog(@"ASB sampler feedback transcode compilation failed: %@",error);return false;}
    }
    OwnedTexture view;
    view.value=feedback.textureType==MTLTextureType2D?[feedback retain]:
        [feedback newTextureViewWithPixelFormat:MTLPixelFormatR32Uint textureType:MTLTextureType2D
            levels:NSMakeRange(0,1) slices:NSMakeRange(slice,1)];
    if(!view.value)return false;
    struct OwnedBuffer {id<MTLBuffer> value=nil;~OwnedBuffer(){[value release];}} stage;
    auto data=decodedBuffer;
    auto dataOrigin=decodedOrigin;
    auto pitch=bufferPitch;
    if(decoded){
        pitch=(size.width+255)&~NSUInteger(255);
        stage.value=[device_ newBufferWithLength:pitch*size.height
            options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];
        data=stage.value;bufferOffset=0;dataOrigin=MTLOriginMake(0,0,0);
        if(!data)return false;
        if(encode||predicate){
            batch.finish();
            auto blit=[submission blitCommandEncoder];
            if(!blit)return false;
            if(wait)[blit waitForFence:fence];
            [blit copyFromTexture:decoded sourceSlice:decodedSlice sourceLevel:decodedLevel
                sourceOrigin:decodedOrigin sourceSize:size toBuffer:data destinationOffset:0
                destinationBytesPerRow:pitch destinationBytesPerImage:pitch*size.height];
            [blit updateFence:fence];[blit endEncoding];wait=true;
        }
    }
    auto encoder=batch.compute(submission,wait);
    if(!encoder)return false;
    struct Params {std::uint32_t feedbackOrigin[2],dataOrigin[2];std::uint64_t rowPitch;
        std::uint32_t mip,minMip,encode,clear,pairedSize[2],regionSize[2],mipCount,pad2;} p{
        {static_cast<std::uint32_t>(feedbackOrigin.x),static_cast<std::uint32_t>(feedbackOrigin.y)},
        {static_cast<std::uint32_t>(dataOrigin.x),static_cast<std::uint32_t>(dataOrigin.y)},
        pitch,mip,layout.format==189,encode,clear,{layout.width,layout.height},{layout.regionWidth,layout.regionHeight},layout.mipLevels,0};
    const std::uint64_t unpredicated=1;
    [encoder setComputePipelineState:feedbackPipeline_];
    [encoder setTexture:view.value atIndex:0];
    const std::uint32_t unused=0;
    if(clear)[encoder setBytes:&unused length:sizeof(unused) atIndex:0];
    else [encoder setBuffer:data offset:bufferOffset atIndex:0];
    [encoder setBytes:&p length:sizeof(p) atIndex:1];
    if(predicate)[encoder setBuffer:predicate offset:0 atIndex:2];
    else [encoder setBytes:&unpredicated length:sizeof(unpredicated) atIndex:2];
    const auto width=feedbackPipeline_.threadExecutionWidth;
    const auto height=std::max<NSUInteger>(1,std::min<NSUInteger>(8,feedbackPipeline_.maxTotalThreadsPerThreadgroup/width));
    [encoder dispatchThreads:size threadsPerThreadgroup:MTLSizeMake(width,height,1)];
    if(decoded&&!encode){
        batch.finish();
        auto blit=[submission blitCommandEncoder];if(!blit)return false;
        [blit waitForFence:fence];
        [blit copyFromBuffer:data sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:pitch*size.height
            sourceSize:size toTexture:decoded destinationSlice:decodedSlice destinationLevel:decodedLevel
            destinationOrigin:decodedOrigin];
        [blit updateFence:fence];[blit endEncoding];
    }
    return true;
}

const ResolvePipelines::State *ResolvePipelines::pipeline(MTLPixelFormat source,
    MTLPixelFormat destination,MTLPixelFormat typedFormat,std::uint32_t sourcePlane,std::uint32_t destinationPlane,
    std::uint32_t mode,bool predicate,NSUInteger samples)
{
    const Key key{source,destination,typedFormat,sourcePlane,destinationPlane,mode,predicate,samples};
    auto found=pipeline_.find(key);
    if(found!=pipeline_.end())return &found->second;
    if(!library_)library_=newNativeUtilityLibrary(device_);
    if(!library_)return nullptr;
    const auto base=static_cast<std::uint32_t>(source);
    const BOOL isFloat=floatFormat(base);
    const BOOL isSigned=mask(base-14,60,0x1004010000100401ULL)||mask(base-104,20,0x100401ULL);
    const BOOL isUnsigned=mask(base-13,60,0x1004010000100401ULL)||mask(base-91,32,0x100401001ULL)||sourcePlane==4;
    const BOOL isDepth=sourcePlane==2;
    const BOOL predicated=predicate;
    const char *name=mode==copySamplesMode?(destinationPlane==4?"copyMultisampleStencil":"copyMultisampleDepth"):
        destinationPlane==4?"resolveTextureStencil":destinationPlane==2?"resolveTextureDepth":
        floatFormat(typedFormat)?"resolveTextureFloat":unsignedFormat(typedFormat)?
            "resolveTextureUnsignedInteger":"resolveTextureSignedInteger";
    auto constants=[MTLFunctionConstantValues new];
    [constants setConstantValue:&mode type:MTLDataTypeUInt atIndex:33];
    [constants setConstantValue:&predicated type:MTLDataTypeBool atIndex:27];
    [constants setConstantValue:&isFloat type:MTLDataTypeBool atIndex:32];
    [constants setConstantValue:&isSigned type:MTLDataTypeBool atIndex:31];
    [constants setConstantValue:&isUnsigned type:MTLDataTypeBool atIndex:30];
    [constants setConstantValue:&isDepth type:MTLDataTypeBool atIndex:29];
    NSError *error=nil;
    auto vertex=[library_ newFunctionWithName:@"fullscreenVertex"];
    auto fragment=[library_ newFunctionWithName:[NSString stringWithUTF8String:name]
        constantValues:constants error:&error];
    [constants release];
    if(!vertex||!fragment){[vertex release];[fragment release];return nullptr;}
    auto args=[fragment newArgumentEncoderWithBufferIndex:0];
    auto desc=[MTLRenderPipelineDescriptor new];
    desc.vertexFunction=vertex;desc.fragmentFunction=fragment;
    desc.inputPrimitiveTopology=MTLPrimitiveTopologyClassTriangle;
    desc.rasterSampleCount=samples;
    if(destinationPlane==1)desc.colorAttachments[0].pixelFormat=typedFormat;
    else {
        if(depthFormat(destination))desc.depthAttachmentPixelFormat=destination;
        if(stencilFormat(destination))desc.stencilAttachmentPixelFormat=destination;
    }
    auto native=[device_ newRenderPipelineStateWithDescriptor:desc error:&error];
    [desc release];[vertex release];[fragment release];
    if(!native||!args){NSLog(@"ASB resolve pipeline failed: %@",error);
        [native release];[args release];return nullptr;}
    return &pipeline_.emplace(key,State{native,args}).first->second;
}

id<MTLDepthStencilState> ResolvePipelines::depthStencil(std::uint32_t plane)
{
    const auto found=depth_.find(plane);
    if(found!=depth_.end())return found->second;
    auto desc=[MTLDepthStencilDescriptor new];
    desc.depthCompareFunction=MTLCompareFunctionAlways;desc.depthWriteEnabled=plane==2;
    if(plane==4){
        auto stencil=[MTLStencilDescriptor new];
        stencil.stencilCompareFunction=MTLCompareFunctionAlways;
        stencil.stencilFailureOperation=MTLStencilOperationReplace;
        stencil.depthFailureOperation=MTLStencilOperationReplace;
        stencil.depthStencilPassOperation=MTLStencilOperationReplace;
        stencil.readMask=stencil.writeMask=0xff;
        desc.frontFaceStencil=desc.backFaceStencil=stencil;
        [stencil release];
    }
    auto state=[device_ newDepthStencilStateWithDescriptor:desc];
    [desc release];if(state)depth_.emplace(plane,state);return state;
}

bool ResolvePipelines::supportsColorBlit(id<MTLTexture> source,id<MTLTexture> destination)
{
    const auto supported=[](id<MTLTexture> texture) {
        return texture&&texture.sampleCount==1&&
            (texture.textureType==MTLTextureType2D||texture.textureType==MTLTextureType2DArray)&&
            !depthFormat(texture.pixelFormat)&&!stencilFormat(texture.pixelFormat)&&floatFormat(texture.pixelFormat);
    };
    return supported(source)&&supported(destination)&&source!=destination&&
        (source.usage&MTLTextureUsageShaderRead)&&(destination.usage&MTLTextureUsageRenderTarget);
}

bool ResolvePipelines::blitColor(id<MTLCommandBuffer> submission,id<MTLTexture> source,NSUInteger sourceLevel,
    NSUInteger sourceSlice,id<MTLTexture> destination,NSUInteger destinationLevel,NSUInteger destinationSlice,
    const D3D12_BOX &sourceBox,const D3D12_BOX &destinationBox,bool opaque,
    id<MTLFence> fence,bool wait,id<MTLBuffer> predicate,NativeTransientStorage &storage)
{
    if(!supportsColorBlit(source,destination)||sourceLevel>=source.mipmapLevelCount||sourceSlice>=source.arrayLength||
        destinationLevel>=destination.mipmapLevelCount||destinationSlice>=destination.arrayLength)return false;
    auto extent=[](NSUInteger value,NSUInteger mip){return std::max<NSUInteger>(1,value>>mip);};
    const auto valid=[&](const D3D12_BOX &box,id<MTLTexture> texture,NSUInteger level){
        return box.front==0&&box.back==1&&box.left<box.right&&box.top<box.bottom&&
            box.right<=extent(texture.width,level)&&box.bottom<=extent(texture.height,level);
    };
    if(!valid(sourceBox,source,sourceLevel)||!valid(destinationBox,destination,destinationLevel))return false;
    OwnedTexture src{source.textureType==MTLTextureType2D&&source.mipmapLevelCount==1?
        [source retain]:newNativeTextureView(source,source.pixelFormat,MTLTextureType2D,
            NSMakeRange(sourceLevel,1),NSMakeRange(sourceSlice,1),MTLTextureSwizzleChannelsDefault)};
    if(!src.value)return false;
    const auto key=std::make_pair(destination.pixelFormat,predicate!=nil);
    auto found=colorBlits_.find(key);
    if(found==colorBlits_.end()){
        if(!library_)library_=newNativeUtilityLibrary(device_);
        if(!library_)return false;
        const BOOL predicated=predicate!=nil;
        auto constants=[MTLFunctionConstantValues new];
        [constants setConstantValue:&predicated type:MTLDataTypeBool atIndex:27];
        NSError *error=nil;
        auto vertex=[library_ newFunctionWithName:@"fullscreenVertex"];
        auto fragment=[library_ newFunctionWithName:@"blitColor" constantValues:constants error:&error];
        [constants release];
        auto desc=[MTLRenderPipelineDescriptor new];
        desc.vertexFunction=vertex;desc.fragmentFunction=fragment;
        desc.colorAttachments[0].pixelFormat=destination.pixelFormat;
        desc.inputPrimitiveTopology=MTLPrimitiveTopologyClassTriangle;
        auto pipeline=vertex&&fragment?[device_ newRenderPipelineStateWithDescriptor:desc error:&error]:nil;
        auto arguments=[fragment newArgumentEncoderWithBufferIndex:0];
        [vertex release];[fragment release];[desc release];
        if(!pipeline||!arguments){
            [pipeline release];[arguments release];
            if(error)NSLog(@"ASB color blit pipeline: %@",error);
            return false;
        }
        found=colorBlits_.emplace(key,State{pipeline,arguments}).first;
    }
    const auto &state=found->second;
    const auto params=storage.allocate(device_,state.arguments.encodedLength,state.arguments.alignment);
    if(!params.buffer)return false;
    [state.arguments setArgumentBuffer:params.buffer offset:params.offset];
    const float sx=float(sourceBox.right-sourceBox.left)/float(destinationBox.right-destinationBox.left);
    const float sy=float(sourceBox.bottom-sourceBox.top)/float(destinationBox.bottom-destinationBox.top);
    const float mapping[4]={sx/float(src.value.width),sy/float(src.value.height),
        (float(sourceBox.left)-float(destinationBox.left)*sx)/float(src.value.width),
        (float(sourceBox.top)-float(destinationBox.top)*sy)/float(src.value.height)};
    const std::uint32_t alpha=opaque;
    std::memcpy([state.arguments constantDataAtIndex:0],mapping,sizeof(mapping));
    std::memcpy([state.arguments constantDataAtIndex:1],&alpha,sizeof(alpha));
    if(predicate)[state.arguments setBuffer:predicate offset:0 atIndex:2];
    auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
    auto attachment=pass.colorAttachments[0];
    attachment.texture=destination;attachment.level=destinationLevel;attachment.slice=destinationSlice;
    attachment.loadAction=MTLLoadActionLoad;attachment.storeAction=MTLStoreActionStore;
    auto encoder=[submission renderCommandEncoderWithDescriptor:pass];
    if(!encoder)return false;
    if(wait)[encoder waitForFence:fence beforeStages:MTLRenderStageVertex];
    [encoder setRenderPipelineState:state.pipeline];
    [encoder setCullMode:MTLCullModeNone];
    [encoder setFragmentTexture:src.value atIndex:0];
    [encoder setFragmentBuffer:params.buffer offset:params.offset atIndex:0];
    if(predicate)[encoder useResource:predicate usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    const auto w=destinationBox.right-destinationBox.left,h=destinationBox.bottom-destinationBox.top;
    [encoder setViewport:MTLViewport{double(destinationBox.left),double(destinationBox.top),double(w),double(h),0,1}];
    [encoder setScissorRect:MTLScissorRect{destinationBox.left,destinationBox.top,w,h}];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [encoder updateFence:fence afterStages:MTLRenderStageFragment];[encoder endEncoding];
    return true;
}

bool ResolvePipelines::encode(id<MTLCommandBuffer> submission,id<MTLTexture> source,
    NSUInteger sourceLevel,NSUInteger sourceSlice,id<MTLTexture> destination,
    NSUInteger destinationLevel,NSUInteger destinationSlice,MTLPixelFormat typedFormat,
    std::uint32_t sourcePlane,std::uint32_t destinationPlane,std::uint32_t mode,MTLOrigin sourceOrigin,MTLOrigin destinationOrigin,
    MTLSize size,id<MTLFence> fence,bool wait,id<MTLBuffer> predicate,NativeTransientStorage &storage,
    NativeUtilityEncoding &batch)
{
    const bool copySamples=mode==copySamplesMode;
    if(!source||!destination||source.sampleCount<=1||
       (copySamples?destination.sampleCount!=source.sampleCount||sourcePlane!=destinationPlane||sourcePlane==1:
           destination.sampleCount!=1||mode>2)||
       (sourcePlane!=1&&sourcePlane!=2&&sourcePlane!=4)||
       (destinationPlane!=1&&destinationPlane!=2&&destinationPlane!=4)||size.depth!=1||!size.width||!size.height)
        return false;
    MTLPixelFormat sourceFormat=source.pixelFormat;
    if(sourcePlane==1&&destinationPlane==1)sourceFormat=typedFormat;
    if(sourcePlane==4&&sourceFormat==MTLPixelFormatDepth32Float_Stencil8)sourceFormat=MTLPixelFormatX32_Stencil8;
    const auto src=batch.multisampleView(source,sourceLevel,sourceSlice,sourceFormat);
    const bool layered=destinationPlane==1&&destinationSlice<destination.arrayLength&&
        batch.prepareColorArray(destination,destinationLevel,typedFormat);
    if(!layered)batch.finish();
    OwnedTexture dst{layered?[batch.attachment retain]:destinationPlane==1 && destination.pixelFormat!=typedFormat?
        newNativeTextureView(destination,typedFormat,destination.textureType,NSMakeRange(0,destination.mipmapLevelCount),
            NSMakeRange(0,destination.arrayLength),MTLTextureSwizzleChannelsDefault):[destination retain]};
    if(!src||!dst.value)return false;
    const auto *state=pipeline(src.pixelFormat,dst.value.pixelFormat,typedFormat,sourcePlane,destinationPlane,mode,predicate!=nil,dst.value.sampleCount);
    const auto ds=destinationPlane==1?nil:depthStencil(destinationPlane);
    if(!state||(destinationPlane!=1&&!ds))return false;
    const auto params=storage.allocate(device_,state->arguments.encodedLength,state->arguments.alignment);
    if(!params.buffer)return false;
    [state->arguments setArgumentBuffer:params.buffer offset:params.offset];
    const std::uint32_t delta[2]={std::uint32_t(sourceOrigin.x)-std::uint32_t(destinationOrigin.x),
        std::uint32_t(sourceOrigin.y)-std::uint32_t(destinationOrigin.y)}, op=0;
    std::memcpy([state->arguments constantDataAtIndex:0],delta,sizeof(delta));
    std::memcpy([state->arguments constantDataAtIndex:1],&op,sizeof(op));
    if(predicate)[state->arguments setBuffer:predicate offset:0 atIndex:2];
    auto pass=layered?batch.pass:[MTLRenderPassDescriptor renderPassDescriptor];
    auto bind=[&](MTLRenderPassAttachmentDescriptor *a){
        a.texture=dst.value;a.level=destinationLevel;a.slice=destinationSlice;
        a.loadAction=MTLLoadActionLoad;a.storeAction=MTLStoreActionStore;
    };
    if(destinationPlane==1){if(!layered)bind(pass.colorAttachments[0]);}
    else {
        if(depthFormat(dst.value.pixelFormat))bind(pass.depthAttachment);
        if(stencilFormat(dst.value.pixelFormat))bind(pass.stencilAttachment);
    }
    const bool continuing=layered&&batch.renderEncoder;
    auto encoder=continuing?batch.renderEncoder:[submission renderCommandEncoderWithDescriptor:pass];
    if(!encoder)return false;
    if(layered)batch.renderEncoder=encoder;
    if(wait&&!continuing)[encoder waitForFence:fence beforeStages:MTLRenderStageVertex];
    [encoder setRenderPipelineState:state->pipeline];
    if(ds)[encoder setDepthStencilState:ds];
    [encoder setCullMode:MTLCullModeNone];
    [encoder setFragmentTexture:src atIndex:0];
    [encoder setFragmentBuffer:params.buffer offset:params.offset atIndex:0];
    if(predicate)[encoder useResource:predicate usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [encoder setViewport:MTLViewport{0,0,double(std::max<NSUInteger>(1,dst.value.width>>destinationLevel)),
        double(std::max<NSUInteger>(1,dst.value.height>>destinationLevel)),0,1}];
    [encoder setScissorRect:MTLScissorRect{destinationOrigin.x,destinationOrigin.y,size.width,size.height}];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:layered?6*destinationSlice:0 vertexCount:6];
    if(!layered){[encoder updateFence:fence afterStages:MTLRenderStageFragment];[encoder endEncoding];}
    return true;
}
}
