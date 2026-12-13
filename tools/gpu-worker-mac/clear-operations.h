#pragma once
#import <Metal/Metal.h>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include <tuple>

namespace asb {
struct BufferResource;
struct NativeView;
class NativeTransientStorage;
class NativeUtilityEncoding;

class ClearPipelines {
public:
    explicit ClearPipelines(id<MTLDevice> device) : device_(device) {}
    ~ClearPipelines();
    // Compute the original RTV payload once for both full and scissored clears.
    bool renderTargetColor(const NativeView &, const float (&color)[4], std::uint32_t (&bits)[4],
        MTLClearColor &native);
    bool encodeAttachment(id<MTLCommandBuffer> submission, MTLRenderPassDescriptor *pass,
        const NativeView &view, bool color, std::uint32_t flags, const std::uint32_t (&bits)[4],
        std::uint32_t stencil, const std::vector<MTLScissorRect> &scissors,
        id<MTLFence> fence, bool wait, id<MTLBuffer> predicate, NativeTransientStorage &, bool &encoded,
        NativeUtilityEncoding *batch=nullptr,NSUInteger firstLayer=0);
    bool encodeUAV(id<MTLCommandBuffer> submission, const NativeView &view,
        const BufferResource *buffer, const std::uint32_t (&values)[4], bool uintEntry,
        const std::vector<MTLScissorRect> &scissors, id<MTLFence> fence, bool wait, id<MTLBuffer> predicate,
        NativeTransientStorage &, bool &encoded,NativeUtilityEncoding &,id<MTLTexture> root);
private:
    bool loadLibrary();
    struct ComputeState { id<MTLComputePipelineState> pipeline; id<MTLArgumentEncoder> arguments; };
    struct RenderState { id<MTLRenderPipelineState> pipeline; id<MTLArgumentEncoder> arguments; };
    const ComputeState *compute(const char *name, bool predicated);
    const RenderState *render(const NativeView &, MTLRenderPassDescriptor *, bool color,
        std::uint32_t flags, bool predicated);
    id<MTLDepthStencilState> depthStencil(std::uint32_t flags);
    id<MTLDevice> device_;
    id<MTLLibrary> library_ = nil;
    std::map<std::pair<std::string,bool>, ComputeState> compute_;
    using RenderKey = std::tuple<NSUInteger, NSUInteger, NSUInteger, NSUInteger, bool, bool, std::uint32_t>;
    std::map<RenderKey, RenderState> render_;
    std::map<std::uint32_t, id<MTLDepthStencilState>> depthStencil_;
};
}
