#pragma once

#import <Metal/Metal.h>
#include "../transport/device-protocol.h"
#include <memory>

namespace asb {
class MetalDevice;
class NativeMemoryCharge;

struct NativeTextureStorage {
    id<MTLTexture> primary=nil,chroma=nil;
    id<MTLHeap> ownedHeap=nil;
    std::uint32_t format=0;
    FeedbackMapLayout feedback;
    std::shared_ptr<void> sliceLifetime;
    bool poolBacking=false;
    bool packed4444=false;
    std::shared_ptr<NativeMemoryCharge> memory;
    NativeTextureStorage(id<MTLTexture> texture=nil,std::uint32_t format=0):primary(texture),format(format){}
    id<MTLTexture> plane(std::uint32_t index) const {return index==0?primary:index==1?chroma:nil;}
    void retain() const {[primary retain];[chroma retain];[ownedHeap retain];}
    void release() const {[primary release];[chroma release];[ownedHeap release];}
};
bool palettizedVideoFormat(std::uint32_t format);
std::uint32_t packedVideoStorageFormat(std::uint32_t format);
unsigned videoPixelsPerTexel(std::uint32_t format);
bool nativePacked4444(const TextureDescription &);
bool planarTextureDescription(const TextureDescription &,std::uint32_t,TextureDescription &);
NativeTextureStorage newPlanarTextureStorage(const MetalDevice &,const TextureDescription &,id<MTLHeap> heap=nil,
    std::uint64_t offset=0);

bool nativeSamplerFeedbackSupported(id<MTLDevice> device);
bool nativeWritableMultisampleSupported(id<MTLDevice> device);
void initializeTextureFormats(id<MTLDevice> device);
FormatInfo queryFormatInfo(id<MTLDevice> device, std::uint32_t format);
MTLTextureDescriptor *newTextureDescriptor(id<MTLDevice> device,
    const TextureDescription &description, MTLResourceOptions options =
        MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeTracked,bool sparse=false,
        bool linearBacking=false);
enum class PlacedTextureStatus {Success,InvalidArgument,Unsupported,OutOfMemory};
PlacedTextureStatus newPlacedTexture(id<MTLHeap>,const TextureDescription &,NSUInteger offset,id<MTLTexture> &);
id<MTLTexture> newNativeTextureView(id<MTLTexture>,MTLPixelFormat,MTLTextureType,
    NSRange levels,NSRange slices,MTLTextureSwizzleChannels);

bool resourceAllocation(id<MTLDevice> device, const TextureDescription &description,
    std::uint64_t requestedAlignment, std::uint64_t &bytes, std::uint64_t &alignment);

// Windows maps the actual GPU-PV allocation. A native buffer-backed
// texture makes these rows the same storage Metal uses, not a CPU shadow.
bool linearTextureLayout(id<MTLDevice> device,const TextureDescription &,LinearTextureLayout &,
    std::uint64_t rowPitch=0,std::uint64_t imagePitch=0);
NativeTextureStorage newLinearTexture(id<MTLBuffer>,NSUInteger,const TextureDescription &,const LinearTextureLayout &);
NativeTextureStorage newSharedSurfaceStorage(id<MTLDevice>, void *, NSUInteger,
    std::uint32_t width, std::uint32_t height, std::uint32_t format, std::uint32_t rowPitch,
    std::shared_ptr<void> lease);

// The native texture retains a no-copy Metal buffer backed by an actual
// GPU-PV surface lease. Ownership survives any in-flight native work.
id<MTLTexture> newSharedSurfaceTexture(id<MTLDevice> device, void *storage, NSUInteger length,
    std::uint32_t width, std::uint32_t height, std::uint32_t format, std::uint32_t rowPitch,
    std::shared_ptr<void> lease);

} // namespace asb
