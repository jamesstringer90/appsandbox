#pragma once
#import <Metal/Metal.h>
#include <cstdint>
#include <map>
#include <tuple>
#include "../transport/device-protocol.h"

struct D3D12_BOX;

namespace asb {
class NativeTransientStorage;
class NativeUtilityEncoding;
struct TextureViewBacking;
class ResolvePipelines {
public:
    explicit ResolvePipelines(id<MTLDevice> device):device_(device){}
    static constexpr std::uint32_t copySamplesMode=3;
    ~ResolvePipelines();
    bool syncMultisample(id<MTLCommandBuffer>,const TextureViewBacking &,NSUInteger firstSlice,NSUInteger sliceCount,
        bool toOrdinary,id<MTLFence>,bool wait);
    bool transcodeFeedback(id<MTLCommandBuffer>,id<MTLTexture> feedback,NSUInteger slice,
        id<MTLTexture> decoded,NSUInteger decodedLevel,NSUInteger decodedSlice,
        id<MTLBuffer> decodedBuffer,NSUInteger bufferOffset,NSUInteger bufferPitch,
        MTLOrigin feedbackOrigin,MTLOrigin decodedOrigin,MTLSize size,std::uint32_t mip,
        const FeedbackMapLayout &,bool encode,id<MTLFence>,bool wait,id<MTLBuffer> predicate,NativeUtilityEncoding &,bool clear=false);
    static bool supportsColorBlit(id<MTLTexture> source,id<MTLTexture> destination);
    bool blitColor(id<MTLCommandBuffer>,id<MTLTexture> source,NSUInteger sourceLevel,NSUInteger sourceSlice,
        id<MTLTexture> destination,NSUInteger destinationLevel,NSUInteger destinationSlice,
        const D3D12_BOX &sourceBox,const D3D12_BOX &destinationBox,bool opaque,
        id<MTLFence>,bool wait,id<MTLBuffer> predicate,NativeTransientStorage &);
    bool encode(id<MTLCommandBuffer>, id<MTLTexture> source, NSUInteger sourceLevel, NSUInteger sourceSlice,
        id<MTLTexture> destination, NSUInteger destinationLevel, NSUInteger destinationSlice,
        MTLPixelFormat typedFormat, std::uint32_t sourcePlane, std::uint32_t destinationPlane, std::uint32_t mode,
        MTLOrigin sourceOrigin, MTLOrigin destinationOrigin, MTLSize size,
        id<MTLFence>, bool wait, id<MTLBuffer> predicate,NativeTransientStorage &,NativeUtilityEncoding &);
private:
    using Key = std::tuple<NSUInteger,NSUInteger,NSUInteger,std::uint32_t,std::uint32_t,std::uint32_t,bool,NSUInteger>;
    struct State { id<MTLRenderPipelineState> pipeline; id<MTLArgumentEncoder> arguments; };
    const State *pipeline(MTLPixelFormat source, MTLPixelFormat destination,
        MTLPixelFormat typedFormat, std::uint32_t sourcePlane, std::uint32_t destinationPlane, std::uint32_t mode, bool predicate, NSUInteger samples);
    id<MTLDepthStencilState> depthStencil(std::uint32_t plane);
    id<MTLDevice> device_;
    id<MTLLibrary> library_=nil;
    id<MTLComputePipelineState> feedbackPipeline_=nil;
    id<MTLLibrary> multisampleLibrary_=nil;
    std::map<std::pair<unsigned,bool>,id<MTLComputePipelineState>> multisampleUnpack_;
    std::map<std::pair<MTLPixelFormat,NSUInteger>,id<MTLRenderPipelineState>> multisamplePack_;
    std::map<Key,State> pipeline_;
    std::map<std::pair<MTLPixelFormat,bool>,State> colorBlits_;
    std::map<std::uint32_t,id<MTLDepthStencilState>> depth_;
};
}
