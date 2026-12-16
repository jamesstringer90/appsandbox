#include "native-diagnostics.h"
#include "texture-copy.h"
#include "indirect-operations.h"
#include "resolve-operations.h"
#define BOOL ASBWindowsBOOL
#include "native-format-record.h"
#undef BOOL
#include <algorithm>
#include <cstdio>
#include <mutex>


namespace asb {
namespace {
struct Selection {
    id<MTLTexture> texture = nil;
    const BufferResource *buffer = nullptr;
    std::uint64_t offset = 0, rowPitch = 0, imagePitch = 0;
    std::uint32_t format = 0, blockWidth = 1, blockHeight = 1, blockBytes = 0;
    NSUInteger level = 0, slice = 0, plane = 0;
    MTLSize size{};
    MTLBlitOption option = MTLBlitOptionNone;
    bool physical = false, videoPair = false, packed4444 = false, packedDepthStencil = false;
};

bool select(const TextureCopyLocation &loc, const BufferTable &buffers,
    const TextureTable &textures, Selection &out)
{
    if (!loc.resource || loc.format >= 192) return false;
    const NativeTextureStorage *texture=nullptr;
    if(loc.layout==0x40){ // WDK select-subresource layout.
        const auto found=textures.find(loc.resource);
        if(found==textures.end())return false;
        texture=&found->second;
    }
    out.format=texture?(texture->feedback.format?std::uint32_t(DXGI_FORMAT_R32_UINT):texture->format):loc.format;
    const auto packed = packedVideoStorageFormat(out.format);
    const auto &row = formatRecord(textureBitStorageFormat(static_cast<DXGI_FORMAT>(packed ? packed : out.format)));
    out.blockWidth = row.isBlockCompressed() || packedRgbTextureFormat(out.format) ? row.blockWidth : 1;
    out.blockHeight = row.isBlockCompressed() ? row.blockHeight : 1;
    out.blockBytes = row.isBlockCompressed() ? row.compressedBlockBytes() : row.ordinaryCastClass;
    out.videoPair = videoPixelsPerTexel(out.format) > 1;
    if (texture) {
        out.packed4444=texture->packed4444;
        if (out.videoPair != (videoPixelsPerTexel(loc.format) > 1) ||
            (out.videoPair && loc.format != texture->format)) return false;
        out.texture = texture->primary;
        const auto mipCount = out.texture.mipmapLevelCount;
        const auto slices = out.texture.arrayLength;
        if (!mipCount || !slices) return false;
        out.level = loc.offset % mipCount;
        const auto arrayPlane = loc.offset / mipCount;
        out.slice = arrayPlane % slices;
        out.plane = arrayPlane / slices;
        if(texture->chroma){
            if(out.plane>1)return false;
            out.texture=texture->plane(static_cast<std::uint32_t>(out.plane));
            if(!out.texture)return false;
            out.format=planarVideoPlaneFormat(texture->format,static_cast<std::uint32_t>(out.plane));
            const auto &physical=formatRecord(static_cast<DXGI_FORMAT>(out.format));
            out.blockWidth=out.blockHeight=1;out.blockBytes=physical.ordinaryCastClass;
            out.plane=0;
        }else if (out.texture.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
            if (out.plane > 1) return false;
            out.option = out.plane ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
            out.blockWidth = out.blockHeight = 1;
            out.blockBytes = out.plane ? 1 : 4;
        } else if (out.plane) return false;
        out.size = MTLSizeMake(std::max<NSUInteger>(1, out.texture.width >> out.level),
            std::max<NSUInteger>(1, out.texture.height >> out.level),
            std::max<NSUInteger>(1, out.texture.depth >> out.level));
        return true;
    }
    out.packedDepthStencil = loc.layout == PackedDepthStencilCopyLayout;
    if ((loc.layout != 1 && loc.layout != 2 && !out.packedDepthStencil) ||
        !out.blockWidth || !out.blockHeight || !out.blockBytes ||
        (out.packedDepthStencil && packedDepthStencilBytes(out.format) != out.blockBytes))
        return false;
    const auto b = buffers.find(loc.resource);
    if (b == buffers.end()) return false;
    out.buffer = &b->second;
    out.offset = loc.offset;
    out.rowPitch=loc.rowPitch;
    out.physical=loc.layout==1;
    std::uint64_t columns=loc.physicalWidth,rows=loc.physicalHeight;
    if(!columns||!rows||!loc.physicalDepth||!out.rowPitch)return false;
    auto fitsFootprint=[&](std::uint64_t c,std::uint64_t r){
        if(c*out.blockBytes>out.rowPitch)return false;
        return !loc.slicePitch||std::uint64_t(loc.slicePitch)>=(r-1)*out.rowPitch+c*out.blockBytes;
    };
    if (out.videoPair) {
        if (!out.physical) {
            if (!loc.width || (loc.width & 1)) return false;
            columns = loc.width / 2;
        } else if (!fitsFootprint(columns,rows) && !(columns & 1)) columns /= 2;
    }
    // WDK PhysicalWidth/Height normally count blocks. The actual Windows
    // runtime also supplies texel dimensions for a compressed readback
    // with a physical layout (Q29 BC3: 8x8, pitch 256, slice pitch 512).
    // Its explicit byte pitches disambiguate the two representations.
    if(!fitsFootprint(columns,rows)&&out.physical&&(row.isBlockCompressed()||packedRgbTextureFormat(out.format))&&loc.slicePitch){
        const auto blockColumns=(columns+out.blockWidth-1)/out.blockWidth;
        const auto blockRows=(rows+out.blockHeight-1)/out.blockHeight;
        if(fitsFootprint(blockColumns,blockRows)){columns=blockColumns;rows=blockRows;}
    }
    const auto paddedImage=out.rowPitch*rows;
    out.imagePitch=loc.slicePitch?loc.slicePitch:paddedImage;
    // Native image stride isn't used for a single slice. Canonicalize a
    // final tightly-sized DDI row without extending actual byte accesses;
    // bufferRegion verifies the last row's real native backing bounds.
    if(loc.physicalDepth==1&&out.imagePitch<paddedImage)out.imagePitch=paddedImage;
    if(!fitsFootprint(columns,rows)||out.imagePitch<paddedImage||out.offset>out.buffer->length) {
        std::fprintf(stderr,"Native invalid buffer texture layout: format=%u block=%u,%u,%u physical=%u,%u,%u row=%llu image=%llu length=%llu offset=%llu\n",
            loc.format,out.blockWidth,out.blockHeight,out.blockBytes,loc.physicalWidth,loc.physicalHeight,loc.physicalDepth,
            static_cast<unsigned long long>(out.rowPitch),static_cast<unsigned long long>(out.imagePitch),
            static_cast<unsigned long long>(out.buffer->length),static_cast<unsigned long long>(out.offset));
        return false;
    }
    out.size = out.physical ? MTLSizeMake(columns*out.blockWidth,
        rows*out.blockHeight, loc.physicalDepth) :
        MTLSizeMake(out.videoPair ? columns : loc.width, loc.height, loc.depth);
    return out.size.width && out.size.height && out.size.depth;
}

bool inside(MTLOrigin origin, MTLSize size, MTLSize limit)
{
    return origin.x <= limit.width && size.width <= limit.width - origin.x &&
        origin.y <= limit.height && size.height <= limit.height - origin.y &&
        origin.z <= limit.depth && size.depth <= limit.depth - origin.z;
}

bool bufferRegion(const Selection &s, MTLOrigin origin, MTLSize size, NSUInteger &offset)
{
    if (origin.x % s.blockWidth || origin.y % s.blockHeight) return false;
    const auto rows = (size.height + s.blockHeight - 1) / s.blockHeight;
    const auto rowBytes = ((size.width + s.blockWidth - 1) / s.blockWidth) * s.blockBytes;
    const auto x = (origin.x / s.blockWidth) * s.blockBytes;
    const auto y = origin.y / s.blockHeight;
    if (x > s.rowPitch || rowBytes > s.rowPitch - x ||
        y > s.imagePitch / s.rowPitch || rows > s.imagePitch / s.rowPitch - y)
        return false;
    // Verify complete DDI footprint bounds before passing a native offset.
    const auto available = s.buffer->length - s.offset;
    if (origin.z > available / s.imagePitch) return false;
    auto start = origin.z * s.imagePitch;
    if (y > (available - start) / s.rowPitch) return false;
    start += y * s.rowPitch;
    if (x > available - start) return false;
    start += x;
    if (size.depth - 1 > (available - start) / s.imagePitch) return false;
    auto end = start + (size.depth - 1) * s.imagePitch;
    if (rows - 1 > (available - end) / s.rowPitch) return false;
    end += (rows - 1) * s.rowPitch;
    if (rowBytes > available - end) return false;
    offset = s.buffer->baseOffset + s.offset + start;
    return true;
}

id<MTLBlitCommandEncoder> beginBlit(id<MTLCommandBuffer> submission, id<MTLFence> fence, bool wait)
{
    auto encoder = [submission blitCommandEncoder];
    if (encoder && wait) [encoder waitForFence:fence];
    return encoder;
}
void endBlit(id<MTLBlitCommandEncoder> encoder, id<MTLFence> fence)
{
    [encoder updateFence:fence];
    [encoder endEncoding];
}
bool emulatedDepth24(const Selection &s)
{
    return s.texture&&s.plane==0&&s.format>=44&&s.format<=46&&
        (s.texture.pixelFormat==MTLPixelFormatDepth32Float||
         s.texture.pixelFormat==MTLPixelFormatDepth32Float_Stencil8);
}
bool emulatedRgb96(const Selection &s)
{
    return s.texture&&rgb96TextureFormat(s.format)&&
        (s.texture.pixelFormat==MTLPixelFormatRGBA32Float||
         s.texture.pixelFormat==MTLPixelFormatRGBA32Uint||
         s.texture.pixelFormat==MTLPixelFormatRGBA32Sint);
}
std::uint32_t nativeBlockBytes(const Selection &s)
{
    if(s.texture&&packedRgbTextureFormat(s.format))return 8u;
    return emulatedRgb96(s)?16u:s.blockBytes;
}
id<MTLComputePipelineState> textureConversionPipeline(id<MTLDevice> device,bool packedDepthStencil=false)
{
    struct Pipeline { id<MTLDevice> device; bool packedDepthStencil; id<MTLComputePipelineState> native; };
    static std::mutex mutex;
    static std::vector<Pipeline> pipelines;
    std::lock_guard<std::mutex> lock(mutex);
    for(const auto &entry:pipelines)
        if(entry.device==device&&entry.packedDepthStencil==packedDepthStencil)return entry.native;
    constexpr auto source=R"metal(
#include <metal_stdlib>
using namespace metal;
struct Layout {ulong sourceRow,sourceImage,destinationRow,destinationImage;uint sourceBytes,destinationBytes,mode,alphaBits,sourceBias,destinationBias,width;};
kernel void convert_texture(device const uchar* source [[buffer(0)]],device uchar* destination [[buffer(1)]],
    constant Layout& layout [[buffer(2)]],device const ulong* predicate [[buffer(3)]],uint3 tid [[thread_position_in_grid]]) {
    if(!predicate[0])return;
    const ulong s=layout.sourceBias+ulong(tid.z)*layout.sourceImage+ulong(tid.y)*layout.sourceRow+ulong(tid.x)*layout.sourceBytes;
    const ulong d=layout.destinationBias+ulong(tid.z)*layout.destinationImage+ulong(tid.y)*layout.destinationRow+ulong(tid.x)*layout.destinationBytes;
    if(layout.mode==5||layout.mode==6){
        const bool greenFirst=layout.mode==6;
        const bool second=2*tid.x+1<layout.width;
        const auto input=reinterpret_cast<device const uchar4*>(source+s);
        const auto output=reinterpret_cast<device uchar4*>(destination+d);
        const uchar4 a=input[0];
        if(layout.sourceBytes==4){
            const uchar4 pair=greenFirst?a.yxwz:a;
            output[0]=pair;
            if(second)output[1]=pair.xwzw;
        }else{
            const uchar green=second?input[1].y:a.w;
            const uchar4 pair=uchar4(a.xyz,green);
            output[0]=greenFirst?pair.yxwz:pair;
        }
        return;
    }
    if(layout.mode==3||layout.mode==4){
        const uint value=*reinterpret_cast<device const ushort*>(source+s);
        const uint rotated=layout.mode==3?((value<<4)|(value>>12)):((value>>4)|(value<<12));
        *reinterpret_cast<device ushort*>(destination+d)=ushort(rotated);
        return;
    }
    const auto src=reinterpret_cast<device const uint*>(source+s);
    const auto dst=reinterpret_cast<device uint*>(destination+d);
    if(layout.mode==2){
        dst[0]=src[0];dst[1]=src[1];dst[2]=src[2];
        if(layout.destinationBytes==16)dst[3]=layout.alphaBits;
        return;
    }
    const uint raw=src[0];
    uint result;
    if(layout.mode){
        const float depth=as_type<float>(raw);
        result=isnan(depth)?0u:uint(rint(clamp(depth,0.0f,1.0f)*16777215.0f));
    }else result=as_type<uint>(float(raw&0x00ffffffu)/16777215.0f);
    dst[0]=result;
}
struct PackedDepthStencilLayout {ulong rawRow,depthRow,stencilRow;uint rawBytes,upload;};
kernel void convert_depth_stencil(device uchar* raw [[buffer(0)]],device uchar* depth [[buffer(1)]],
    device uchar* stencil [[buffer(2)]],constant PackedDepthStencilLayout& layout [[buffer(3)]],
    device const ulong* predicate [[buffer(4)]],uint2 tid [[thread_position_in_grid]]) {
    if(!predicate[0])return;
    auto r=reinterpret_cast<device uint*>(raw+ulong(tid.y)*layout.rawRow+ulong(tid.x)*layout.rawBytes);
    auto d=reinterpret_cast<device uint*>(depth+ulong(tid.y)*layout.depthRow+ulong(tid.x)*4);
    auto st=stencil+ulong(tid.y)*layout.stencilRow+tid.x;
    if(layout.upload){
        if(layout.rawBytes==4){*d=as_type<uint>(float(r[0]&0x00ffffffu)/16777215.0f);*st=uchar(r[0]>>24);}
        else {*d=r[0];*st=uchar(r[1]);}
    } else if(layout.rawBytes==4){
        const float z=as_type<float>(*d);
        const uint bits=isnan(z)?0u:uint(rint(clamp(z,0.0f,1.0f)*16777215.0f));
        r[0]=bits|(uint(*st)<<24);
    } else {r[0]=*d;r[1]=uint(*st);}
}
)metal";
    auto options=[MTLCompileOptions new];options.mathMode=MTLMathModeSafe;
    NSError *error=nil;auto library=[device newLibraryWithSource:[NSString stringWithUTF8String:source] options:options error:&error];
    [options release];if(!library){if(error)NSLog(@"Native texture conversion failed: %@",error);return nil;}
    auto function=[library newFunctionWithName:packedDepthStencil?@"convert_depth_stencil":@"convert_texture"];
    auto pipeline=function?[device newComputePipelineStateWithFunction:function error:&error]:nil;
    [function release];[library release];
    if(pipeline)pipelines.push_back({[device retain],packedDepthStencil,pipeline});
    else if(error)NSLog(@"Native texture conversion pipeline failed: %@",error);
    return pipeline;
}
SubmissionStatus convertTextureRegion(id<MTLCommandBuffer> submission,const Selection &src,const Selection &dst,
    MTLOrigin so,MTLOrigin dest,MTLSize size,id<MTLFence> fence,bool wait,id<MTLBuffer> predicate)
{
    const bool rgb96=emulatedRgb96(src)||emulatedRgb96(dst),packed4444=src.packed4444||dst.packed4444;
    const bool paired=packedRgbTextureFormat(src.format);
    const unsigned logicalBytes=rgb96?12u:packed4444?2u:4u,alignment=packed4444?2u:4u;
    const auto sourceBytes=nativeBlockBytes(src),destinationBytes=nativeBlockBytes(dst);
    if(paired&&(src.format!=dst.format||bool(src.texture)==bool(dst.texture)||size.width>UINT32_MAX||
        ((so.x|dest.x)&1)))return SubmissionStatus::UnsupportedCommand;
    if(src.blockBytes!=logicalBytes||dst.blockBytes!=logicalBytes||
        src.blockWidth!=(paired?2u:1u)||src.blockHeight!=1||dst.blockWidth!=src.blockWidth||dst.blockHeight!=1||
        (src.texture&&src.texture.sampleCount!=1)||(dst.texture&&dst.texture.sampleCount!=1))return SubmissionStatus::UnsupportedCommand;
    const auto device=submission.commandQueue.device;
    const auto columns=(size.width+src.blockWidth-1)/src.blockWidth;
    auto stageLayout=[&](unsigned bytes,NSUInteger &pitch,NSUInteger &image){
        if(columns>(NSUIntegerMax-255)/bytes)return false;
        pitch=(columns*bytes+255)&~NSUInteger(255);
        if(!pitch||size.height>device.maxBufferLength/pitch)return false;
        image=pitch*size.height;
        return image&&size.depth<=device.maxBufferLength/image;
    };
    NSUInteger sourcePitch=0,sourceSlice=0,destinationPitch=0,destinationSlice=0;
    if(!stageLayout(sourceBytes,sourcePitch,sourceSlice)||!stageLayout(destinationBytes,destinationPitch,destinationSlice))
        return SubmissionStatus::InvalidResource;
    struct Owned{ id<MTLBuffer> buffer=nil;~Owned(){[buffer release];} } sourceStage,destinationStage;
    id<MTLBuffer> source=nil,destination=nil;
    NSUInteger sourceOffset=0,destinationOffset=0,sourceRow=sourcePitch,sourceImage=sourceSlice,
        destinationRow=destinationPitch,destinationImage=destinationSlice;
    auto stage=[&](NSUInteger image){return [device newBufferWithLength:image*size.depth options:MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked];};
    if(src.texture){sourceStage.buffer=stage(sourceSlice);source=sourceStage.buffer;}
    else{if(!bufferRegion(src,so,size,sourceOffset))return SubmissionStatus::InvalidResource;source=src.buffer->native;sourceRow=src.rowPitch;sourceImage=src.imagePitch;}
    if(dst.texture){destinationStage.buffer=stage(destinationSlice);destination=destinationStage.buffer;}
    else{if(!bufferRegion(dst,dest,size,destinationOffset))return SubmissionStatus::InvalidResource;destination=dst.buffer->native;destinationRow=dst.rowPitch;destinationImage=dst.imagePitch;}
    if(!source||!destination||sourceOffset%alignment||destinationOffset%alignment||
        sourceRow%alignment||sourceImage%alignment||destinationRow%alignment||destinationImage%alignment)
        return SubmissionStatus::InvalidResource;
    auto converter=textureConversionPipeline(device);if(!converter)return SubmissionStatus::MetalFailure;
    if(src.texture||(dst.texture&&predicate)){
        auto blit=beginBlit(submission,fence,wait);if(!blit)return SubmissionStatus::MetalFailure;
        if(src.texture)[blit copyFromTexture:src.texture sourceSlice:src.slice sourceLevel:src.level sourceOrigin:so
            sourceSize:size toBuffer:source destinationOffset:0 destinationBytesPerRow:sourcePitch destinationBytesPerImage:sourceSlice options:src.option];
        if(dst.texture&&predicate)[blit copyFromTexture:dst.texture sourceSlice:dst.slice sourceLevel:dst.level sourceOrigin:dest
            sourceSize:size toBuffer:destination destinationOffset:0 destinationBytesPerRow:destinationPitch destinationBytesPerImage:destinationSlice options:dst.option];
        endBlit(blit,fence);wait=true;
    }
    auto encoder=[submission computeCommandEncoder];if(!encoder)return SubmissionStatus::MetalFailure;
    encoder.label=paired?@"D3D12 packed RGB pair conversion":rgb96?@"D3D12 packed RGB32 texture conversion":
        packed4444?@"D3D12 packed 4444 texture conversion":@"D3D12 packed D24 depth conversion";
    if(wait)[encoder waitForFence:fence];
    struct Layout{std::uint64_t sourceRow,sourceImage,destinationRow,destinationImage;
        std::uint32_t sourceBytes,destinationBytes,mode,alphaBits,sourceBias,destinationBias,width;} args{
        sourceRow,sourceImage,destinationRow,destinationImage,sourceBytes,destinationBytes,
        paired?(src.format==DXGI_FORMAT_R8G8_B8G8_UNORM?5u:6u):
        rgb96?2u:packed4444?(dst.packed4444?3u:4u):std::uint32_t(emulatedDepth24(src)),
        dst.texture.pixelFormat==MTLPixelFormatRGBA32Float?0x3f800000u:1u,
        std::uint32_t(sourceOffset&3u),std::uint32_t(destinationOffset&3u),std::uint32_t(size.width)};
    const std::uint64_t unpredicated=1;
    [encoder setComputePipelineState:converter];[encoder setBuffer:source offset:sourceOffset-args.sourceBias atIndex:0];
    [encoder setBuffer:destination offset:destinationOffset-args.destinationBias atIndex:1];[encoder setBytes:&args length:sizeof(args) atIndex:2];
    if(predicate)[encoder setBuffer:predicate offset:0 atIndex:3];else [encoder setBytes:&unpredicated length:sizeof(unpredicated) atIndex:3];
    [encoder dispatchThreads:MTLSizeMake(columns,size.height,size.depth)
        threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64,converter.maxTotalThreadsPerThreadgroup),1,1)];
    [encoder updateFence:fence];[encoder endEncoding];
    if(dst.texture){
        auto blit=beginBlit(submission,fence,true);if(!blit)return SubmissionStatus::MetalFailure;
        [blit copyFromBuffer:destination sourceOffset:0 sourceBytesPerRow:destinationPitch sourceBytesPerImage:destinationSlice sourceSize:size
            toTexture:dst.texture destinationSlice:dst.slice destinationLevel:dst.level destinationOrigin:dest options:dst.option];
        endBlit(blit,fence);
    }
    return SubmissionStatus::Submitted;
}
SubmissionStatus conditionalRegion(id<MTLCommandBuffer> submission, const Selection &src,
    const Selection &dst, MTLOrigin so, MTLOrigin dest, MTLSize size,
    id<MTLFence> fence, bool wait, IndirectOperations &indirect, id<MTLBuffer> predicate, MTLSize destinationSize)
{
    if ((src.texture && src.texture.sampleCount != 1) || (dst.texture && dst.texture.sampleCount != 1) ||
        !src.blockBytes || !src.blockWidth || !src.blockHeight || src.blockBytes != dst.blockBytes)
        return SubmissionStatus::UnsupportedCommand;
    auto native = src.texture ? src.texture.device : dst.texture.device;
    const auto rowBytes = ((size.width + src.blockWidth - 1)/src.blockWidth)*nativeBlockBytes(src);
    const auto rows = (size.height + src.blockHeight - 1)/src.blockHeight;
    const auto pitch = (rowBytes + 255) & ~NSUInteger(255);
    if (!pitch || !rows || rows > native.maxBufferLength / pitch) return SubmissionStatus::InvalidResource;
    const auto image = pitch * rows;
    if (size.depth > native.maxBufferLength / image) return SubmissionStatus::InvalidResource;
    const auto bytes = image*size.depth;
    struct OwnedBuffer {
        id<MTLBuffer> value = nil;
        ~OwnedBuffer() { [value release]; }
    } srcStage, dstStage;
    auto allocate = [&] {
        return [native newBufferWithLength:bytes options:MTLResourceStorageModePrivate |
            MTLResourceHazardTrackingModeTracked];
    };
    id<MTLBuffer> source = nil, destination = nil;
    NSUInteger sourceOffset = 0, destinationOffset = 0, sourceRow = pitch, sourceImage = image,
        destinationRow = pitch, destinationImage = image;
    if (src.texture) {
        srcStage.value = allocate();
        source = srcStage.value;
    } else {
        if (!bufferRegion(src, so, size, sourceOffset)) return SubmissionStatus::InvalidResource;
        source = src.buffer->native; sourceRow = src.rowPitch; sourceImage = src.imagePitch;
    }
    if (dst.texture) {
        dstStage.value = allocate();
        destination = dstStage.value;
    } else {
        if (!bufferRegion(dst, dest, destinationSize, destinationOffset)) return SubmissionStatus::InvalidResource;
        destination = dst.buffer->native; destinationRow = dst.rowPitch; destinationImage = dst.imagePitch;
    }
    if (!source || !destination) return SubmissionStatus::MetalFailure;
    auto first = beginBlit(submission, fence, wait);
    if (!first) return SubmissionStatus::MetalFailure;
    if (src.texture)
        [first copyFromTexture:src.texture sourceSlice:src.slice sourceLevel:src.level sourceOrigin:so
            sourceSize:size toBuffer:source destinationOffset:0 destinationBytesPerRow:pitch
            destinationBytesPerImage:image options:src.option];
    // Snapshot the old destination so a skipped operation retains its exact bytes.
    if (dst.texture)
        [first copyFromTexture:dst.texture sourceSlice:dst.slice sourceLevel:dst.level sourceOrigin:dest
            sourceSize:destinationSize toBuffer:destination destinationOffset:0 destinationBytesPerRow:pitch
            destinationBytesPerImage:image options:dst.option];
    endBlit(first, fence);
    if (!indirect.copyBufferPitched(submission, source, sourceOffset, sourceRow, sourceImage,
        destination,destinationOffset,destinationRow,destinationImage,rowBytes,rows,size.depth,
        predicate,fence,true))
        return SubmissionStatus::MetalFailure;
    if (dst.texture) {
        auto last = beginBlit(submission, fence, true);
        if (!last) return SubmissionStatus::MetalFailure;
        [last copyFromBuffer:destination sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:image
            sourceSize:destinationSize toTexture:dst.texture destinationSlice:dst.slice destinationLevel:dst.level
            destinationOrigin:dest options:dst.option];
        endBlit(last, fence);
    }
    return SubmissionStatus::Submitted;
}
} // namespace

SubmissionStatus convertPackedDepthStencilRegion(id<MTLCommandBuffer> submission,const Selection &src,const Selection &dst,
    MTLOrigin so,MTLOrigin dest,MTLSize size,id<MTLFence> fence,bool wait,id<MTLBuffer> predicate)
{
    const bool upload=src.packedDepthStencil;
    const auto &raw=upload?src:dst;
    const auto &native=upload?dst:src;
    const auto rawOrigin=upload?so:dest;
    const auto nativeOrigin=upload?dest:so;
    const auto rawBytes=packedDepthStencilBytes(raw.format);
    if(!raw.packedDepthStencil||!raw.buffer||!native.texture||native.plane||
        native.texture.pixelFormat!=MTLPixelFormatDepth32Float_Stencil8||native.texture.sampleCount!=1||
        !rawBytes||rawBytes!=packedDepthStencilBytes(native.format)||raw.blockBytes!=rawBytes||
        size.depth!=1||rawOrigin.z||nativeOrigin.z||!size.width||!size.height)return SubmissionStatus::UnsupportedCommand;
    NSUInteger rawOffset=0;
    if(!bufferRegion(raw,rawOrigin,size,rawOffset)||rawOffset%4||raw.rowPitch%rawBytes)
        return SubmissionStatus::InvalidResource;
    const auto device=submission.commandQueue.device;
    if(size.width>(NSUIntegerMax-255)/4)return SubmissionStatus::InvalidResource;
    const auto depthPitch=(size.width*4+255)&~NSUInteger(255);
    const auto stencilPitch=(size.width+255)&~NSUInteger(255);
    if(!depthPitch||!stencilPitch||size.height>device.maxBufferLength/depthPitch||
        size.height>device.maxBufferLength/stencilPitch)return SubmissionStatus::InvalidResource;
    const auto depthBytes=depthPitch*size.height,stencilBytes=stencilPitch*size.height;
    struct Owned { id<MTLBuffer> buffer=nil;~Owned(){[buffer release];} } depth,stencil;
    const auto options=MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked;
    depth.buffer=[device newBufferWithLength:depthBytes options:options];
    stencil.buffer=[device newBufferWithLength:stencilBytes options:options];
    auto pipeline=textureConversionPipeline(device,true);
    if(!depth.buffer||!stencil.buffer||!pipeline)return SubmissionStatus::MetalFailure;
    if(!upload||predicate){
        auto blit=beginBlit(submission,fence,wait);if(!blit)return SubmissionStatus::MetalFailure;
        [blit copyFromTexture:native.texture sourceSlice:native.slice sourceLevel:native.level sourceOrigin:nativeOrigin
            sourceSize:size toBuffer:depth.buffer destinationOffset:0 destinationBytesPerRow:depthPitch
            destinationBytesPerImage:depthBytes options:MTLBlitOptionDepthFromDepthStencil];
        [blit copyFromTexture:native.texture sourceSlice:native.slice sourceLevel:native.level sourceOrigin:nativeOrigin
            sourceSize:size toBuffer:stencil.buffer destinationOffset:0 destinationBytesPerRow:stencilPitch
            destinationBytesPerImage:stencilBytes options:MTLBlitOptionStencilFromDepthStencil];
        endBlit(blit,fence);wait=true;
    }
    struct Layout {std::uint64_t rawRow,depthRow,stencilRow;std::uint32_t rawBytes,upload;} layout{
        raw.rowPitch,depthPitch,stencilPitch,rawBytes,upload?1u:0u};
    const std::uint64_t unpredicated=1;
    auto encoder=[submission computeCommandEncoder];if(!encoder)return SubmissionStatus::MetalFailure;
    if(wait)[encoder waitForFence:fence];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:raw.buffer->native offset:rawOffset atIndex:0];
    [encoder setBuffer:depth.buffer offset:0 atIndex:1];
    [encoder setBuffer:stencil.buffer offset:0 atIndex:2];
    [encoder setBytes:&layout length:sizeof(layout) atIndex:3];
    if(predicate)[encoder setBuffer:predicate offset:0 atIndex:4];
    else [encoder setBytes:&unpredicated length:sizeof(unpredicated) atIndex:4];
    [encoder dispatchThreads:size threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64,pipeline.maxTotalThreadsPerThreadgroup),1,1)];
    [encoder updateFence:fence];[encoder endEncoding];
    if(upload){
        auto blit=beginBlit(submission,fence,true);if(!blit)return SubmissionStatus::MetalFailure;
        [blit copyFromBuffer:depth.buffer sourceOffset:0 sourceBytesPerRow:depthPitch sourceBytesPerImage:depthBytes
            sourceSize:size toTexture:native.texture destinationSlice:native.slice destinationLevel:native.level
            destinationOrigin:nativeOrigin options:MTLBlitOptionDepthFromDepthStencil];
        [blit copyFromBuffer:stencil.buffer sourceOffset:0 sourceBytesPerRow:stencilPitch sourceBytesPerImage:stencilBytes
            sourceSize:size toTexture:native.texture destinationSlice:native.slice destinationLevel:native.level
            destinationOrigin:nativeOrigin options:MTLBlitOptionStencilFromDepthStencil];
        endBlit(blit,fence);
    }
    return SubmissionStatus::Submitted;
}

SubmissionStatus encodeMipGeneration(id<MTLCommandBuffer> submission,const MetalDevice &device,
    id<MTLTexture> texture,std::uint32_t format,id<MTLFence> fence,bool wait,IndirectOperations &indirect,
    id<MTLBuffer> predicate,NativeMemoryLeases &memory)
{
    if(!texture||format>=192||texture.sampleCount!=1||!texture.mipmapLevelCount||!(texture.usage&MTLTextureUsageShaderRead))
        return SubmissionStatus::InvalidResource;
    id<MTLTexture> parent=nil;
    if(!(texture.usage&MTLTextureUsageRenderTarget)){
        parent=texture.parentTexture;
        if(!parent||!(parent.usage&MTLTextureUsageRenderTarget))return SubmissionStatus::InvalidResource;
    }
    if(texture.mipmapLevelCount==1)return SubmissionStatus::Submitted;
    const auto &row=formatRecord(static_cast<DXGI_FORMAT>(format));
    if((row.flags&0xc0)||(row.flags&0x1800)!=0x1800||row.isBlockCompressed()||!row.ordinaryCastClass)
        return SubmissionStatus::UnsupportedCommand;
    const auto type=texture.textureType;
    const auto slices=type==MTLTextureTypeCube||type==MTLTextureTypeCubeArray?texture.arrayLength*6:texture.arrayLength;
    if(type!=MTLTextureType2D&&type!=MTLTextureType2DArray&&type!=MTLTextureType3D&&
        type!=MTLTextureTypeCube&&type!=MTLTextureTypeCubeArray)return SubmissionStatus::UnsupportedCommand;
    struct OwnedTexture {id<MTLTexture> value=nil;~OwnedTexture(){[value release];}} storageView,scratch;
    if(parent){
        storageView.value=newNativeTextureView(parent,texture.pixelFormat,type,
            NSMakeRange(texture.parentRelativeLevel,texture.mipmapLevelCount),
            NSMakeRange(texture.parentRelativeSlice,slices),MTLTextureSwizzleChannelsDefault);
        texture=storageView.value;
        if(!texture||!(texture.usage&MTLTextureUsageRenderTarget))return SubmissionStatus::InvalidResource;
    }
    auto target=texture;
    if(predicate){
        auto *descriptor=[MTLTextureDescriptor new];
        descriptor.textureType=type;descriptor.pixelFormat=texture.pixelFormat;
        descriptor.width=texture.width;descriptor.height=texture.height;descriptor.depth=texture.depth;
        descriptor.arrayLength=texture.arrayLength;descriptor.mipmapLevelCount=texture.mipmapLevelCount;
        descriptor.resourceOptions=MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked;
        descriptor.usage=MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget;
        NativeMemoryLease lease;
        scratch.value=device.newTexture(descriptor,lease);[descriptor release];
        if(!scratch.value)return SubmissionStatus::MetalFailure;
        memory.push_back(std::move(lease));
        target=scratch.value;
    }
    auto blit=beginBlit(submission,fence,wait);
    if(!blit)return SubmissionStatus::MetalFailure;
    const auto origin=MTLOriginMake(0,0,0);
    if(predicate){
        const auto size=MTLSizeMake(texture.width,texture.height,texture.depth);
        for(NSUInteger slice=0;slice<slices;++slice)
            [blit copyFromTexture:texture sourceSlice:slice sourceLevel:0 sourceOrigin:origin sourceSize:size
                toTexture:target destinationSlice:slice destinationLevel:0 destinationOrigin:origin];
    }
    [blit generateMipmapsForTexture:target];
    endBlit(blit,fence);
    if(!predicate)return SubmissionStatus::Submitted;
    for(NSUInteger level=1;level<texture.mipmapLevelCount;++level){
        const auto extent=MTLSizeMake(std::max<NSUInteger>(1,texture.width>>level),
            std::max<NSUInteger>(1,texture.height>>level),std::max<NSUInteger>(1,texture.depth>>level));
        for(NSUInteger slice=0;slice<slices;++slice){
            Selection src{},dst{};
            src.texture=target;src.format=format;src.blockBytes=row.ordinaryCastClass;
            src.level=level;src.slice=slice;src.size=extent;
            dst=src;dst.texture=texture;
            const auto status=conditionalRegion(submission,src,dst,origin,origin,extent,fence,true,indirect,predicate,extent);
            if(status!=SubmissionStatus::Submitted)return status;
        }
    }
    return SubmissionStatus::Submitted;
}

bool encodeMappedTexture(id<MTLCommandBuffer> command,const MappedTexture &mapped,
    bool upload,id<MTLFence> fence,bool wait)
{
    if(!mapped.texture.primary||!mapped.buffer||!mapped.layout.bytes)return false;
    if(mapped.offset>mapped.buffer.length||mapped.layout.bytes>mapped.buffer.length-mapped.offset)return false;
    const bool packed4444=nativePacked4444(mapped.description)&&mapped.texture.primary.pixelFormat==MTLPixelFormatABGR4Unorm;
    const bool paired=packedRgbTextureFormat(mapped.description.format);
    const bool convert=rgb96TextureFormat(mapped.description.format)||packed4444||paired;
    BufferResource buffer{};
    buffer.native=mapped.buffer;buffer.baseOffset=mapped.offset;buffer.length=mapped.layout.bytes;
    id<MTLBlitCommandEncoder> encoder=nil;
    if(!convert){
        encoder=beginBlit(command,fence,wait);if(!encoder)return false;
        encoder.label=upload?@"D3D12 mapped texture CPU-to-native synchronization":
            @"D3D12 mapped texture native-to-CPU synchronization";
    }
    const auto mips=textureMipLevels(mapped.description);
    const auto layers=mapped.description.dimension==4?1u:std::uint32_t(mapped.description.depthOrArraySize);
    const auto count=mips*layers*planarVideoPlanes(mapped.description.format);
    for(std::uint32_t index=0;index<count;++index){
        LinearSubresourceLayout sub{};std::uint64_t bytes=0;
        if(!describeLinearTexture(mapped.description,mapped.layout,index,sub,bytes)||bytes!=mapped.layout.bytes){
            [encoder endEncoding];return false;
        }
        auto texture=mapped.texture.plane(sub.plane);
        if(!texture){[encoder endEncoding];return false;}
        const auto offset=mapped.offset+sub.offset;
        const auto extent=MTLSizeMake(sub.width,sub.height,sub.depth);
        if(convert){
            Selection raw{};raw.buffer=&buffer;raw.offset=sub.offset;
            raw.rowPitch=sub.rowPitch;raw.imagePitch=sub.imagePitch;raw.size=extent;
            raw.format=mapped.description.format;raw.blockBytes=mapped.layout.planes[sub.plane].blockBytes;
            raw.blockWidth=mapped.layout.planes[sub.plane].blockWidth;
            Selection native{};native.texture=texture;native.level=sub.mip;native.slice=sub.slice;
            native.format=raw.format;native.blockBytes=raw.blockBytes;native.size=extent;native.packed4444=packed4444;
            const auto origin=MTLOriginMake(0,0,0);
            native.blockWidth=raw.blockWidth;
            if((!paired&&!packed4444&&!emulatedRgb96(native))||convertTextureRegion(command,upload?raw:native,upload?native:raw,
                origin,origin,extent,fence,wait,nil)!=SubmissionStatus::Submitted)return false;
            wait=true;continue;
        }
        if(upload)
            [encoder copyFromBuffer:mapped.buffer sourceOffset:offset sourceBytesPerRow:sub.rowPitch
                sourceBytesPerImage:sub.imagePitch sourceSize:extent toTexture:texture
                destinationSlice:sub.slice destinationLevel:sub.mip destinationOrigin:MTLOriginMake(0,0,0)];
        else
            [encoder copyFromTexture:texture sourceSlice:sub.slice sourceLevel:sub.mip
                sourceOrigin:MTLOriginMake(0,0,0) sourceSize:extent toBuffer:mapped.buffer destinationOffset:offset
                destinationBytesPerRow:sub.rowPitch destinationBytesPerImage:sub.imagePitch];
    }
    if(encoder)endBlit(encoder,fence);return true;
}

id<MTLBlitCommandEncoder> NativeBlitBatch::acquire(bool wait)
{
    if(!encoder_){
        encoder_=beginBlit(submission_,fence_,wait);
        waited_=wait;
    }else if(wait&&!waited_){
        [encoder_ waitForFence:fence_];
        waited_=true;
    }
    return encoder_;
}

bool NativeBlitBatch::finish()
{
    if(!encoder_)return false;
    endBlit(encoder_,fence_);encoder_=nil;
    return true;
}

SubmissionStatus encodeWholeTextureCopy(id<MTLCommandBuffer> submission,
    id<MTLTexture> source, id<MTLTexture> destination, id<MTLFence> fence, bool wait,
    id<MTL4ComputeCommandEncoder> modern)
{
    if (!source || !destination || source.width != destination.width || source.height != destination.height ||
        source.depth != destination.depth || source.arrayLength != destination.arrayLength ||
        source.mipmapLevelCount != destination.mipmapLevelCount || source.sampleCount != destination.sampleCount ||
        source.pixelFormat != destination.pixelFormat)
        return SubmissionStatus::UnsupportedCommand;
    id encoder=modern?static_cast<id>(modern):beginBlit(submission,fence,wait);
    if(!encoder)return SubmissionStatus::MetalFailure;
    [encoder copyFromTexture:source toTexture:destination];
    if(!modern)endBlit(encoder,fence);
    return SubmissionStatus::Submitted;
}

SubmissionStatus encodeTextureRegion(id<MTLCommandBuffer> submission,
    const CopyTextureCommand &command, const BufferTable &buffers, const TextureTable &textures,
    id<MTLFence> fence, bool wait, IndirectOperations *indirect, id<MTLBuffer> predicate,NativeBlitBatch *batch,
    ResolvePipelines *resolver,NativeTransientStorage *storage,NativeUtilityEncoding *utility,const TextureBlitEncoder *native)
{
    Selection src, dst;
    if (!select(command.source, buffers, textures, src) || !select(command.destination, buffers, textures, dst))
        return SubmissionStatus::InvalidResource;
    if(src.format!=dst.format&&(packedRgbTextureFormat(src.format)||packedRgbTextureFormat(dst.format)))
        return SubmissionStatus::UnsupportedCommand;
    if(native&&(predicate||!src.texture||!dst.texture||src.option!=MTLBlitOptionNone||dst.option!=MTLBlitOptionNone||
        src.texture.pixelFormat!=dst.texture.pixelFormat||emulatedDepth24(src)!=emulatedDepth24(dst)||
        emulatedRgb96(src)!=emulatedRgb96(dst)||src.packed4444!=dst.packed4444))
        return SubmissionStatus::UnsupportedCommand;
    MTLOrigin so = MTLOriginMake(0,0,0), dest = MTLOriginMake(command.x, command.y, command.z);
    MTLSize size = src.size;
    if (dst.videoPair) {
        if (dest.x & 1) return SubmissionStatus::InvalidRecording;
        dest.x /= 2;
    }
    if (command.hasBox) {
        const auto &b = command.box;
        if (b.right < b.left || b.bottom < b.top || b.back < b.front) return SubmissionStatus::InvalidRecording;
        so = MTLOriginMake(b.left, b.top, b.front);
        size = MTLSizeMake(b.right - b.left, b.bottom - b.top, b.back - b.front);
        if (src.videoPair) {
            if ((so.x | size.width) & 1) return SubmissionStatus::InvalidRecording;
            so.x /= 2;
            size.width /= 2;
        }
    }
    if (!size.width || !size.height || !size.depth) return SubmissionStatus::Submitted;
    // Physical BC footprints include a padded last block. A native copy
    // of the selected edge consumes only the remaining logical texels.
    if (src.physical && !dst.physical && src.blockWidth==dst.blockWidth && src.blockHeight==dst.blockHeight &&
        dest.x <= dst.size.width && dest.y <= dst.size.height) {
        if (size.width > dst.size.width - dest.x && size.width - (dst.size.width - dest.x) < src.blockWidth)
            size.width = dst.size.width - dest.x;
        if (size.height > dst.size.height - dest.y && size.height - (dst.size.height - dest.y) < src.blockHeight)
            size.height = dst.size.height - dest.y;
    }
    if (!size.width || !size.height || !size.depth) return SubmissionStatus::Submitted;
    auto destinationSize=size;
    const bool blockReinterpret=src.blockWidth!=dst.blockWidth||src.blockHeight!=dst.blockHeight;
    if(blockReinterpret){
        if(!src.blockBytes||src.blockBytes!=dst.blockBytes||!src.blockWidth||!src.blockHeight||
            !dst.blockWidth||!dst.blockHeight||so.x%src.blockWidth||so.y%src.blockHeight||
            dest.x%dst.blockWidth||dest.y%dst.blockHeight)return SubmissionStatus::UnsupportedCommand;
        const auto columns=(size.width+src.blockWidth-1)/src.blockWidth;
        const auto rows=(size.height+src.blockHeight-1)/src.blockHeight;
        destinationSize.width=columns*dst.blockWidth;
        destinationSize.height=rows*dst.blockHeight;
        if(dest.x<=dst.size.width&&dest.y<=dst.size.height){
            if(destinationSize.width>dst.size.width-dest.x&&
                destinationSize.width-(dst.size.width-dest.x)<dst.blockWidth)
                destinationSize.width=dst.size.width-dest.x;
            if(destinationSize.height>dst.size.height-dest.y&&
                destinationSize.height-(dst.size.height-dest.y)<dst.blockHeight)
                destinationSize.height=dst.size.height-dest.y;
        }
    }
    if (!inside(so, size, src.size) || !inside(dest, destinationSize, dst.size)) {
        std::fprintf(stderr,"Native texture copy outside footprint: src fmt=%u layout=%u origin=%lu,%lu,%lu extent=%lu,%lu,%lu shape=%lu,%lu,%lu; dst fmt=%u layout=%u origin=%lu,%lu,%lu extent=%lu,%lu,%lu shape=%lu,%lu,%lu\n",
            src.format,command.source.layout,so.x,so.y,so.z,size.width,size.height,size.depth,src.size.width,src.size.height,src.size.depth,
            dst.format,command.destination.layout,dest.x,dest.y,dest.z,destinationSize.width,destinationSize.height,destinationSize.depth,
            dst.size.width,dst.size.height,dst.size.depth);
        return SubmissionStatus::InvalidResource;
    }
    if(src.buffer && dst.buffer) {
        const auto columns=(size.width+src.blockWidth-1)/src.blockWidth;
        const auto rows=(size.height+src.blockHeight-1)/src.blockHeight;
        if(src.blockBytes!=dst.blockBytes ||
           columns!=(destinationSize.width+dst.blockWidth-1)/dst.blockWidth ||
           rows!=(destinationSize.height+dst.blockHeight-1)/dst.blockHeight)
            return SubmissionStatus::UnsupportedCommand;
        NSUInteger sourceOffset, destinationOffset;
        if(!bufferRegion(src,so,size,sourceOffset) ||
           !bufferRegion(dst,dest,destinationSize,destinationOffset))
            return SubmissionStatus::InvalidResource;
        auto source=src.buffer->native, destination=dst.buffer->native;
        const auto rowBytes=columns*src.blockBytes;
        const auto alignment=sourceOffset | destinationOffset | rowBytes |
            (rows>1 ? src.rowPitch | dst.rowPitch : 0) |
            (size.depth>1 ? src.imagePitch | dst.imagePitch : 0);
        if(predicate || alignment%4) {
            if(batch&&batch->finish())wait=true;
            if(!indirect)return SubmissionStatus::InvalidRecording;
            return indirect->copyBufferPitched(submission,source,sourceOffset,src.rowPitch,src.imagePitch,
                destination,destinationOffset,dst.rowPitch,dst.imagePitch,rowBytes,rows,size.depth,
                predicate,fence,wait) ? SubmissionStatus::Submitted : SubmissionStatus::MetalFailure;
        }
        auto encoder=batch?batch->acquire(wait):beginBlit(submission,fence,wait);
        if(!encoder)return SubmissionStatus::MetalFailure;
        for(NSUInteger z=0;z<size.depth;++z)
            for(NSUInteger y=0;y<rows;++y)
                [encoder copyFromBuffer:source sourceOffset:sourceOffset+z*src.imagePitch+y*src.rowPitch
                    toBuffer:destination destinationOffset:destinationOffset+z*dst.imagePitch+y*dst.rowPitch
                    size:rowBytes];
        if(!batch)endBlit(encoder,fence);
        return SubmissionStatus::Submitted;
    }
    if(src.packedDepthStencil||dst.packedDepthStencil){
        if(batch&&batch->finish())wait=true;
        return convertPackedDepthStencilRegion(submission,src,dst,so,dest,size,fence,wait,predicate);
    }
    if((packedRgbTextureFormat(src.format)&&(!src.texture||!dst.texture))||
        emulatedDepth24(src)!=emulatedDepth24(dst)||emulatedRgb96(src)!=emulatedRgb96(dst)||src.packed4444!=dst.packed4444){
        if(batch&&batch->finish())wait=true;
        return convertTextureRegion(submission,src,dst,so,dest,size,fence,wait,predicate);
    }
    if(src.texture&&dst.texture&&src.texture.sampleCount>1&&
       src.texture.sampleCount==dst.texture.sampleCount&&
       (src.option!=MTLBlitOptionNone||dst.option!=MTLBlitOptionNone)){
        if(!resolver||!storage||!utility||src.texture.pixelFormat!=dst.texture.pixelFormat||
           src.plane!=dst.plane||(src.texture==dst.texture&&src.level==dst.level&&src.slice==dst.slice))
            return SubmissionStatus::UnsupportedCommand;
        if(batch&&batch->finish())wait=true;
        const auto plane=src.plane?4u:2u;
        return resolver->encode(submission,src.texture,src.level,src.slice,dst.texture,dst.level,dst.slice,
            dst.texture.pixelFormat,plane,plane,ResolvePipelines::copySamplesMode,so,dest,size,fence,wait,
            predicate,*storage,*utility)?SubmissionStatus::Submitted:SubmissionStatus::UnsupportedCommand;
    }
    if (predicate){
        if(batch&&batch->finish())wait=true;
        return indirect ? conditionalRegion(submission,src,dst,so,dest,size,fence,wait,*indirect,predicate,destinationSize)
                        : SubmissionStatus::InvalidRecording;
    }
    if (src.texture && dst.texture) {
        if (src.texture.sampleCount != dst.texture.sampleCount) return SubmissionStatus::UnsupportedCommand;
        if (src.option != MTLBlitOptionNone || dst.option != MTLBlitOptionNone ||
            src.texture.pixelFormat!=dst.texture.pixelFormat) {
            if (src.texture.sampleCount != 1 || src.blockBytes != dst.blockBytes ||
                !src.blockBytes)
                return SubmissionStatus::UnsupportedCommand;
            const auto rowBytes=((size.width+src.blockWidth-1)/src.blockWidth)*nativeBlockBytes(src);
            const auto rows=(size.height+src.blockHeight-1)/src.blockHeight;
            const auto pitch = (rowBytes + 255) & ~NSUInteger(255);
            if(!pitch||rows>src.texture.device.maxBufferLength/pitch)return SubmissionStatus::InvalidResource;
            const auto image = pitch * rows;
            if(!image||size.depth>src.texture.device.maxBufferLength/image)return SubmissionStatus::InvalidResource;
            auto temporary = [src.texture.device newBufferWithLength:image * size.depth
                options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeTracked];
            if (!temporary) return SubmissionStatus::MetalFailure;
            if(batch&&batch->finish())wait=true;
            auto first = beginBlit(submission, fence, wait);
            if (!first) { [temporary release]; return SubmissionStatus::MetalFailure; }
            [first copyFromTexture:src.texture sourceSlice:src.slice sourceLevel:src.level sourceOrigin:so
                sourceSize:size toBuffer:temporary destinationOffset:0 destinationBytesPerRow:pitch
                destinationBytesPerImage:image options:src.option];
            endBlit(first, fence);
            auto second = beginBlit(submission, fence, true);
            if (!second) { [temporary release]; return SubmissionStatus::MetalFailure; }
            [second copyFromBuffer:temporary sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:image
                sourceSize:destinationSize toTexture:dst.texture destinationSlice:dst.slice destinationLevel:dst.level
                destinationOrigin:dest options:dst.option];
            endBlit(second, fence);
            [temporary release];
            return SubmissionStatus::Submitted;
        }
        id encoder = native?static_cast<id>((*native)(src.texture,dst.texture)):batch?batch->acquire(wait):beginBlit(submission, fence, wait);
        if (!encoder) return SubmissionStatus::MetalFailure;
        [encoder copyFromTexture:src.texture sourceSlice:src.slice sourceLevel:src.level sourceOrigin:so
            sourceSize:size toTexture:dst.texture destinationSlice:dst.slice destinationLevel:dst.level destinationOrigin:dest];
        if(!batch&&!native)endBlit(encoder, fence);
        return SubmissionStatus::Submitted;
    }
    const auto &buffer = src.buffer ? src : dst;
    const auto &texture = src.texture ? src : dst;
    if (texture.texture.sampleCount != 1 || buffer.blockBytes != texture.blockBytes)
        return SubmissionStatus::UnsupportedCommand;
    NSUInteger offset;
    if (!bufferRegion(buffer, src.buffer ? so : dest, src.buffer ? size : destinationSize, offset))
        return SubmissionStatus::InvalidResource;
    auto encoder = batch?batch->acquire(wait):beginBlit(submission, fence, wait);
    if (!encoder) return SubmissionStatus::MetalFailure;
    if (src.buffer) {
        [encoder copyFromBuffer:src.buffer->native sourceOffset:offset sourceBytesPerRow:src.rowPitch
            sourceBytesPerImage:src.imagePitch sourceSize:destinationSize toTexture:dst.texture destinationSlice:dst.slice
            destinationLevel:dst.level destinationOrigin:dest options:dst.option];
    } else {
        [encoder copyFromTexture:src.texture sourceSlice:src.slice sourceLevel:src.level sourceOrigin:so
            sourceSize:size toBuffer:dst.buffer->native destinationOffset:offset destinationBytesPerRow:dst.rowPitch
            destinationBytesPerImage:dst.imagePitch options:src.option];
    }
    if(!batch)endBlit(encoder, fence);
    return SubmissionStatus::Submitted;
}
bool encodeTextureViewSync(id<MTLCommandBuffer> submission,const TextureViewBacking &backing,
    bool toOrdinary,id<MTLFence> fence,bool wait)
{
    if(backing.baseBuffer){
        if(!backing.ordinary||!backing.bufferBytes||backing.bufferBytes>UINT32_MAX||
            backing.ordinary.width>UINT32_MAX)return false;
        BufferTable buffers{{1,{backing.baseBuffer,static_cast<NSUInteger>(backing.bufferOffset),
            static_cast<NSUInteger>(backing.bufferBytes)}}};
        NativeTextureStorage texture{backing.ordinary,backing.ordinaryFormat};
        texture.packed4444=backing.packed4444;
        TextureTable textures{{2,texture}};
        TextureCopyLocation base{},ordinary{};
        base.resource=1;base.layout=1;base.format=backing.baseFormat;
        base.width=base.physicalWidth=static_cast<std::uint32_t>(backing.ordinary.width);
        base.height=base.depth=base.physicalHeight=base.physicalDepth=1;
        base.rowPitch=base.slicePitch=static_cast<std::uint32_t>(backing.bufferBytes);
        ordinary.resource=2;ordinary.layout=0x40;ordinary.format=backing.ordinaryFormat;
        CopyTextureCommand command{};
        command.source=toOrdinary?base:ordinary;
        command.destination=toOrdinary?ordinary:base;
        return encodeTextureRegion(submission,command,buffers,textures,fence,wait)==SubmissionStatus::Submitted;
    }
    TextureTable textures{{1,{backing.base,backing.baseFormat}},{2,{backing.ordinary,backing.ordinaryFormat}}};
    TextureCopyLocation base{},ordinary{};
    base.resource=1;base.layout=0x40;base.format=backing.baseFormat;
    base.offset=backing.volumeDepth?0:backing.mip+std::uint64_t(backing.slice)*backing.base.mipmapLevelCount;
    ordinary.resource=2;ordinary.layout=0x40;ordinary.format=backing.ordinaryFormat;
    CopyTextureCommand command{};
    command.source=toOrdinary?base:ordinary;command.destination=toOrdinary?ordinary:base;
    if(backing.volumeDepth){
        if(toOrdinary){
            command.hasBox=1;
            command.box={0,0,backing.slice,static_cast<std::uint32_t>(backing.ordinary.width),
                static_cast<std::uint32_t>(backing.ordinary.height),backing.slice+backing.volumeDepth};
        }else command.z=backing.slice;
        return encodeTextureRegion(submission,command,{},textures,fence,wait)==SubmissionStatus::Submitted;
    }
    for(std::uint32_t slice=0;slice<backing.sliceCount;++slice)for(std::uint32_t mip=0;mip<backing.mipCount;++mip){
        base.offset=std::uint64_t(backing.slice+slice)*backing.base.mipmapLevelCount+backing.mip+mip;
        ordinary.offset=std::uint64_t(slice)*backing.ordinary.mipmapLevelCount+mip;
        command.source=toOrdinary?base:ordinary;command.destination=toOrdinary?ordinary:base;
        if(encodeTextureRegion(submission,command,{},textures,fence,wait)!=SubmissionStatus::Submitted)return false;
        wait=true;
    }
    return true;
}
SubmissionStatus encodeSparseTileCopy(id<MTLCommandBuffer> submission,const CopyTilesCommand &c,
    const SparseTileLayout &layout,const BufferTable &buffers,const TextureTable &textures,
    id<MTLFence> fence,bool wait,IndirectOperations *indirect,id<MTLBuffer> predicate,NativeTransientStorage &storage)
{
    if(c.reserved||(c.flags&~7u)||(c.flags&6u)==6u||c.format>=192)
        return SubmissionStatus::InvalidRecording;
    const auto linear=buffers.find(c.buffer);
    const auto countBytes=std::uint64_t(c.size.count)*SparsePageBytes;
    if(linear==buffers.end()||c.bufferOffset>linear->second.length||
        countBytes>linear->second.length-c.bufferOffset)return SubmissionStatus::InvalidResource;
    std::vector<SparseTileRun> runs;
    if(!expandSparseRegion(layout,c.start,c.size,runs))return SubmissionStatus::InvalidResource;
    const bool toTiles=(c.flags&2u)!=0;
    auto linearOffset=c.bufferOffset;
    if(layout.buffer){
        const auto tiled=buffers.find(c.resource);
        if(tiled==buffers.end())return SubmissionStatus::InvalidResource;
        for(const auto &run:runs){
            const auto offset=std::uint64_t(run.x)*SparsePageBytes,span=std::uint64_t(run.count)*SparsePageBytes;
            const auto &tile=tiled->second;
            if(offset>=tile.length)return SubmissionStatus::InvalidResource;
            const auto bytes=std::min(span,tile.length-offset);
            if(tile.baseOffset>tile.native.length||offset>tile.native.length-tile.baseOffset||
                bytes>tile.native.length-tile.baseOffset-offset)
                return SubmissionStatus::InvalidResource;
            const auto &source=toTiles?linear->second:tile;
            const auto &destination=toTiles?tile:linear->second;
            const auto sourceOffset=source.baseOffset+(toTiles?linearOffset:offset);
            const auto destinationOffset=destination.baseOffset+(toTiles?offset:linearOffset);
            const bool ok=predicate?indirect&&indirect->conditionalCopy(submission,source.native,sourceOffset,
                destination.native,destinationOffset,bytes,predicate,fence,wait):
                encodeBufferCopy(submission,source.native,sourceOffset,destination.native,destinationOffset,bytes,fence,wait);
            if(!ok)return SubmissionStatus::MetalFailure;
            linearOffset+=span;wait=true;
        }
        return SubmissionStatus::Submitted;
    }
    const auto image=textures.find(c.resource);
    if(image==textures.end())return SubmissionStatus::InvalidResource;
    const auto native=image->second.primary;
    if(native.sampleCount!=1)return SubmissionStatus::UnsupportedCommand;
    const auto resourceFormat=image->second.format;
    const auto &format=formatRecord(static_cast<DXGI_FORMAT>(resourceFormat));
    const auto bw=format.isBlockCompressed()?format.blockWidth:1u;
    const auto bh=format.isBlockCompressed()?format.blockHeight:1u;
    const auto bb=format.isBlockCompressed()?format.compressedBlockBytes():format.ordinaryCastClass;
    if(!bw||!bh||!bb||layout.shape.width%bw||layout.shape.height%bh)
        return SubmissionStatus::UnsupportedCommand;
    const auto pitch=layout.shape.width/bw*bb;
    if(pitch*(layout.shape.height/bh)!=SparsePageBytes)return SubmissionStatus::UnsupportedCommand;
    NativeTransientStorage::Allocation zeroPage;
    for(const auto &run:runs){
        // Microsoft defines CopyTiles on packed mipmaps as undefined;
        // the ordinary texture-copy path accesses them without this layout.
        if(run.level>=layout.firstPacked)return SubmissionStatus::InvalidResource;
        const auto mipWidth=std::max<NSUInteger>(1,native.width>>run.level);
        const auto mipHeight=std::max<NSUInteger>(1,native.height>>run.level);
        const auto y=std::uint64_t(run.y)*layout.shape.height;
        for(std::uint32_t i=0;i<run.count;++i){
            const auto x=(std::uint64_t(run.x)+i)*layout.shape.width;
            if(x>=mipWidth||y>=mipHeight)return SubmissionStatus::InvalidResource;
            const auto width=static_cast<std::uint32_t>(std::min<std::uint64_t>(layout.shape.width,mipWidth-x));
            const auto height=static_cast<std::uint32_t>(std::min<std::uint64_t>(layout.shape.height,mipHeight-y));
            if(!toTiles&&(width<layout.shape.width||height<layout.shape.height)&&unmappedSparseTile(layout,run,i)){
                const auto &dst=linear->second;
                if(dst.baseOffset>dst.native.length||dst.length>dst.native.length-dst.baseOffset)
                    return SubmissionStatus::InvalidResource;
                const auto offset=dst.baseOffset+linearOffset;
                if(predicate){
                    if(!zeroPage.buffer){
                        zeroPage=storage.allocate(native.device,SparsePageBytes,16);
                        if(!zeroPage.buffer)return SubmissionStatus::MetalFailure;
                        std::memset(static_cast<std::byte *>(zeroPage.buffer.contents)+zeroPage.offset,0,SparsePageBytes);
                    }
                    if(!indirect||!indirect->conditionalCopy(submission,zeroPage.buffer,zeroPage.offset,dst.native,
                        offset,SparsePageBytes,predicate,fence,wait))return SubmissionStatus::MetalFailure;
                }else{
                    auto encoder=beginBlit(submission,fence,wait);
                    if(!encoder)return SubmissionStatus::MetalFailure;
                    [encoder fillBuffer:dst.native range:NSMakeRange(offset,SparsePageBytes) value:0];
                    endBlit(encoder,fence);
                }
                linearOffset+=SparsePageBytes;wait=true;
                continue;
            }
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
            const auto status=encodeTextureRegion(submission,copy,buffers,textures,fence,wait,indirect,predicate);
            if(status!=SubmissionStatus::Submitted)return status;
            linearOffset+=SparsePageBytes;wait=true;
        }
    }
    return SubmissionStatus::Submitted;
}
static SubmissionStatus encodeFeedbackResolve(id<MTLCommandBuffer> submission,
    const ResolveRegionCommand &c,const BufferTable &buffers,const TextureTable &textures,
    id<MTLFence> fence,bool wait,ResolvePipelines *resolver,id<MTLBuffer> predicate,bool &encoded,
    NativeUtilityEncoding &batch)
{
    if(!resolver||c.format!=DXGI_FORMAT_R8_UINT)return SubmissionStatus::UnsupportedCommand;
    const bool encode=c.mode==4;
    const auto opaqueId=encode?c.destination:c.source;
    const auto decodedId=encode?c.source:c.destination;
    const auto opaque=textures.find(opaqueId);
    const auto ordinary=textures.find(decodedId);
    const auto buffer=buffers.find(decodedId);
    if(opaque==textures.end()||!opaque->second.feedback.format||
        (ordinary==textures.end()&&buffer==buffers.end()))return SubmissionStatus::InvalidResource;
    const auto &map=opaque->second.feedback;
    const bool minMip=map.format==DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
    const auto opaqueMips=map.mapMipLevels();
    const auto opaqueSub=encode?c.destinationSubresource:c.sourceSubresource;
    const auto dataSub=encode?c.sourceSubresource:c.destinationSubresource;
    auto tex=ordinary!=textures.end()?ordinary->second.primary:nil;
    const auto dataMips=tex?tex.mipmapLevelCount:1;
    if(tex&&(ordinary->second.feedback.format||tex.pixelFormat!=MTLPixelFormatR8Uint||
        tex.sampleCount!=1||tex.arrayLength!=map.slices||dataMips!=opaqueMips))
        return SubmissionStatus::InvalidResource;
    if(!tex&&(!minMip||map.slices!=1||buffer==buffers.end()||
        buffer->second.length<std::uint64_t(map.mapWidth())*map.mapHeight()))
        return SubmissionStatus::InvalidResource;
    const bool all=opaqueSub==UINT32_MAX&&dataSub==UINT32_MAX;
    const auto subresources=opaqueMips*map.slices;
    if(!all&&((dataSub!=UINT32_MAX&&dataSub>=subresources)||
        (opaqueSub!=UINT32_MAX&&opaqueSub>=subresources)||
        (!minMip&&(dataSub==UINT32_MAX||opaqueSub==UINT32_MAX))))return SubmissionStatus::InvalidResource;
    for(std::uint32_t i=0;i<(all?subresources:1u);++i){
        const auto fb=all?i:opaqueSub==UINT32_MAX?dataSub:opaqueSub;
        const auto ds=all?i:dataSub==UINT32_MAX?fb:dataSub;
        const auto mip=fb%opaqueMips,slice=fb/opaqueMips;
        const auto dataMip=ds%dataMips,dataSlice=ds/dataMips;
        const auto pairedWidth=std::max(1u,map.width>>mip),pairedHeight=std::max(1u,map.height>>mip);
        const auto mapWidth=(pairedWidth-1)/map.regionWidth+1,mapHeight=(pairedHeight-1)/map.regionHeight+1;
        const auto dataWidth=tex?std::max<NSUInteger>(1,tex.width>>dataMip):mapWidth;
        const auto dataHeight=tex?std::max<NSUInteger>(1,tex.height>>dataMip):mapHeight;
        const auto sw=encode?dataWidth:mapWidth,sh=encode?dataHeight:mapHeight;
        const auto dw=encode?mapWidth:dataWidth,dh=encode?mapHeight:dataHeight;
        std::uint64_t sx=0,sy=0,dx=c.x,dy=c.y;
        auto w=std::uint64_t(sw),h=std::uint64_t(sh);
        if(c.hasRect&&minMip){dx=dy=0;}
        else if(c.hasRect){
            if(c.rect[0]<0||c.rect[1]<0||c.rect[2]<c.rect[0]||c.rect[3]<c.rect[1])
                return SubmissionStatus::InvalidRecording;
            sx=static_cast<std::uint64_t>(c.rect[0]);sy=static_cast<std::uint64_t>(c.rect[1]);
            w=static_cast<std::uint64_t>(c.rect[2]-c.rect[0]);h=static_cast<std::uint64_t>(c.rect[3]-c.rect[1]);
        }
        if(!tex){if(encode){sx=sy=0;}else{dx=dy=0;}}
        if(sx>=sw||sy>=sh||dx>=dw||dy>=dh)continue;
        w=std::min<std::uint64_t>(w,std::min<std::uint64_t>(sw-sx,dw-dx));
        h=std::min<std::uint64_t>(h,std::min<std::uint64_t>(sh-sy,dh-dy));
        if(!w||!h)continue;
        const auto so=MTLOriginMake(sx,sy,0),dso=MTLOriginMake(dx,dy,0);
        if(!resolver->transcodeFeedback(submission,opaque->second.primary,slice,tex,dataMip,dataSlice,
            tex?nil:buffer->second.native,tex?0:buffer->second.baseOffset,mapWidth,
            encode?dso:so,encode?so:dso,MTLSizeMake(w,h,1),mip,map,encode,fence,wait,predicate,batch))
            return SubmissionStatus::MetalFailure;
        encoded=true;wait=true;
    }
    return SubmissionStatus::Submitted;
}

SubmissionStatus encodeMultisampleResolve(id<MTLCommandBuffer> submission,
    const ResolveRegionCommand &c, const BufferTable &buffers,const TextureTable &textures, id<MTLFence> fence, bool wait,
    ResolvePipelines *resolver, IndirectOperations *indirect, id<MTLBuffer> predicate, bool &encoded,
    NativeTransientStorage &storage,NativeUtilityEncoding &batch)
{
    encoded=false;
    if(c.mode==4||c.mode==5)
        return encodeFeedbackResolve(submission,c,buffers,textures,fence,wait,resolver,predicate,encoded,batch);
    if(c.format>=192||c.mode>3)return SubmissionStatus::UnsupportedCommand;
    TextureCopyLocation source{},destination{};
    source.resource=c.source;source.offset=c.sourceSubresource;source.format=c.format;source.layout=0x40;
    destination.resource=c.destination;destination.offset=c.destinationSubresource;destination.format=c.format;destination.layout=0x40;
    BufferTable noBuffers;
    Selection src,dst;
    if(!select(source,noBuffers,textures,src)||!select(destination,noBuffers,textures,dst)||
       !src.texture||!dst.texture||
       src.size.depth!=1||dst.size.depth!=1)return SubmissionStatus::InvalidResource;
    auto origin=MTLOriginMake(0,0,0);auto size=src.size;
    if(c.hasRect){
        const auto left=std::clamp<std::int64_t>(c.rect[0],0,src.size.width);
        const auto top=std::clamp<std::int64_t>(c.rect[1],0,src.size.height);
        const auto right=std::clamp<std::int64_t>(c.rect[2],left,src.size.width);
        const auto bottom=std::clamp<std::int64_t>(c.rect[3],top,src.size.height);
        origin=MTLOriginMake(left,top,0);
        size=MTLSizeMake(right-left,bottom-top,1);
    }
    if(!size.width||!size.height)return SubmissionStatus::Submitted;
    const auto dest=MTLOriginMake(c.x,c.y,0);
    if(!inside(origin,size,src.size)||!inside(dest,size,dst.size))return SubmissionStatus::InvalidResource;
    if(c.mode==D3D12_RESOLVE_MODE_DECOMPRESS){
        batch.finish();
        if(src.texture.sampleCount!=dst.texture.sampleCount)return SubmissionStatus::InvalidResource;
        if(c.source==c.destination&&c.sourceSubresource==c.destinationSubresource&&
            origin.x<dest.x+size.width&&dest.x<origin.x+size.width&&
            origin.y<dest.y+size.height&&dest.y<origin.y+size.height)
            return SubmissionStatus::Submitted;
        CopyTextureCommand copy{};
        copy.source=source;copy.destination=destination;
        copy.x=c.x;copy.y=c.y;copy.hasBox=1;
        copy.box={static_cast<UINT>(origin.x),static_cast<UINT>(origin.y),0,
            static_cast<UINT>(origin.x+size.width),static_cast<UINT>(origin.y+size.height),1};
        const auto status=encodeTextureRegion(submission,copy,noBuffers,textures,fence,wait,indirect,predicate,
            nullptr,resolver,&storage,&batch);
        encoded=status==SubmissionStatus::Submitted;
        return status;
    }
    if(src.texture.sampleCount<=1||dst.texture.sampleCount!=1)return SubmissionStatus::InvalidResource;
    auto resolvePlane=[](const Selection &subresource){
        const auto format=subresource.texture.pixelFormat;
        if(subresource.plane||format==MTLPixelFormatStencil8)return 4u;
        if(format==MTLPixelFormatDepth16Unorm||format==MTLPixelFormatDepth32Float||
            format==MTLPixelFormatDepth32Float_Stencil8)return 2u;
        return 1u;
    };
    const auto sourcePlane=resolvePlane(src),destinationPlane=resolvePlane(dst);
    const auto typed=destinationPlane==1?formatRecord(static_cast<DXGI_FORMAT>(c.format)).primaryPixelFormat:dst.texture.pixelFormat;
    if(!typed)return SubmissionStatus::UnsupportedCommand;
    const auto filter=asb_resolve_mode_to_metal(c.mode);
    const bool full=!origin.x&&!origin.y&&!dest.x&&!dest.y&&size.width==src.size.width&&
        size.height==src.size.height&&size.width==dst.size.width&&size.height==dst.size.height;
    const auto &row=formatRecord(static_cast<DXGI_FORMAT>(c.format));
    const bool nativeColor=sourcePlane==1&&destinationPlane==1&&c.mode==3&&!(row.flags&0xc0)&&
        src.texture.pixelFormat==typed&&dst.texture.pixelFormat==typed;
    const bool nativeDepth=sourcePlane==2&&destinationPlane==2&&c.mode!=3&&src.texture.pixelFormat==dst.texture.pixelFormat;
    const bool layeredColor=destinationPlane==1&&resolver&&dst.slice<dst.texture.arrayLength&&
        batch.prepareColorArray(dst.texture,dst.level,typed);
    if(!predicate&&full&&(nativeDepth||(nativeColor&&!layeredColor))){
        batch.finish();
        auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
        MTLRenderPassAttachmentDescriptor *a;
        if(nativeDepth){
            pass.depthAttachment.depthResolveFilter=static_cast<MTLMultisampleDepthResolveFilter>(filter);
            a=pass.depthAttachment;
        }else a=pass.colorAttachments[0];
        a.texture=src.texture;a.level=src.level;a.slice=src.slice;
        a.resolveTexture=dst.texture;a.resolveLevel=dst.level;a.resolveSlice=dst.slice;
        a.loadAction=MTLLoadActionLoad;a.storeAction=MTLStoreActionStoreAndMultisampleResolve;
        auto encoder=[submission renderCommandEncoderWithDescriptor:pass];
        if(!encoder)return SubmissionStatus::MetalFailure;
        if(wait)[encoder waitForFence:fence beforeStages:MTLRenderStageVertex];
        [encoder updateFence:fence afterStages:MTLRenderStageFragment];[encoder endEncoding];
        encoded=true;
        return SubmissionStatus::Submitted;
    }
    if(!resolver)return SubmissionStatus::UnsupportedCommand;
    encoded=resolver->encode(submission,src.texture,src.level,src.slice,dst.texture,dst.level,dst.slice,
        typed,sourcePlane,destinationPlane,filter,origin,dest,size,fence,wait,predicate,storage,batch);
    return encoded?SubmissionStatus::Submitted:SubmissionStatus::UnsupportedCommand;
}
} // namespace asb
