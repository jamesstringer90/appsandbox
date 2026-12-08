#pragma once
#import <Metal/Metal.h>
#include <cstdint>

struct NativeRenderTargetBlend {
    std::uint8_t blendEnable, logicOpEnable, srcBlend, destBlend, blendOp,
        srcBlendAlpha, destBlendAlpha, blendOpAlpha, logicOp, renderTargetWriteMask;
};
struct NativeBlendState {
    std::uint8_t alphaToCoverage, independentBlend;
    NativeRenderTargetBlend renderTargets[8];
};
bool IsDualSourceBlendingEnabled(const NativeRenderTargetBlend &);
enum class MTLPrimitiveTypeExtended : std::uint32_t;
MTLBlendOperation metalBlendOperation(std::uint32_t);
NSUInteger metalLogicOperation(std::uint32_t);
MTLColorWriteMask metalColorWriteMask(std::uint32_t);
MTLBlendFactor metalBlendFactor(std::uint32_t, bool);
MTLCompareFunction metalCompareFunction(std::uint32_t);
MTLStencilOperation metalStencilOperation(std::uint32_t);
MTLPrimitiveTopologyClass metalPrimitiveTopologyClass(std::uint32_t);
MTLTriangleFillMode metalTriangleFillMode(std::uint32_t);
MTLCullMode metalCullMode(std::uint32_t);
std::uint32_t MTLPrimitiveTypeExtendedVertexCount(MTLPrimitiveTypeExtended);
std::uint32_t MTLPrimitiveTypeExtendedPrimitiveVertexOverlap(MTLPrimitiveTypeExtended);
std::uint32_t FindMaximumGPUFamily(id<MTLDevice>);
