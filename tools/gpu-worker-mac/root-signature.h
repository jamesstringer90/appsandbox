#pragma once

#include "metal-core.h"
#include "../transport/device-protocol.h"
#include <metal_irconverter/metal_irconverter.h>
#include <memory>
#include <vector>
#include <cstddef>

namespace asb {

struct RootArgument {
    std::uint32_t type, offset, bytes;
    std::uint32_t firstRange=0,rangeCount=0,visibility=0;
};

struct RootMetadataArgument {
    std::uint32_t source,target;
    bool unclampedView=false;
};

struct NativeRootSignature {
    IRRootSignature *compilerRoot = nullptr;
    std::vector<std::byte> cacheKey;
    std::vector<RootArgument> arguments;
    std::vector<RootRangeWire> ranges;
    std::vector<RootMetadataArgument> metadataArguments;
    struct VertexFetch {
        std::shared_ptr<NativeRootSignature> original;
        struct Binding {
            std::uint32_t slot,classification,stepRate;
            std::uint32_t bufferOffset,constantsOffset;
        };
        std::array<Binding,vertexFetchSpaces.size()> bindings{};
        std::uint32_t count=0;
    } vertexFetch;
    std::uint32_t descriptorMetadata=0;
    std::uint32_t borderFlagOffset=UINT32_MAX,viewRoutingOffset=UINT32_MAX,atomic64LockOffset=UINT32_MAX,streamOutputInstanceOffset=UINT32_MAX;
    std::uint32_t publicArgumentCount=0;
    std::uint32_t publicArgumentBytes=0;
    std::uint32_t publicStaticSamplerOffset=UINT32_MAX;
    std::uint32_t flags=0;
    bool isLocal() const { return (flags&IRRootSignatureFlagLocalRootSignature)!=0; }
    std::uint32_t argumentBytes = 0,recordArgumentBytes=0;
    std::uint32_t staticSamplerOffset = UINT32_MAX;
    id<MTLBuffer> staticSamplers = nil,atomic64Lock = nil;
    NativeMemoryLease memory;
    std::vector<id<MTLSamplerState>> samplerStates;
    // Only the alternate statistics pipeline uses this companion.
    std::shared_ptr<NativeRootSignature> queryRoot,rayMetadataRoot;
    ~NativeRootSignature();
};

std::shared_ptr<NativeRootSignature> createRootCompanion(const MetalDevice &,const NativeRootSignature &,
    const RootParameterWire &,std::uint32_t clearFlags);

std::shared_ptr<NativeRootSignature> createVertexFetchRoot(const MetalDevice &,
    const std::shared_ptr<NativeRootSignature> &,const GraphicsPipelineDescription &);

std::shared_ptr<NativeRootSignature> createRootSignature(const MetalDevice &device,
    const void *data, std::size_t bytes, std::uint32_t &converterError,std::uint32_t descriptorMetadata=0,
    std::uint32_t companionCount=samplerCompanionRange);

} // namespace asb
