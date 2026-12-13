#pragma once

#import <Metal/Metal.h>
#include <cstdint>

struct D3D12_SAMPLER_DESC;
struct D3D12_STATIC_SAMPLER_DESC;

namespace asb {

void initializeSamplerCapabilities(id<MTLDevice> device);
std::uint32_t nativeSamplerHeapCapacity(id<MTLDevice> device,bool staticSamplers);
bool packedBorderCompanions(const D3D12_SAMPLER_DESC &,std::uint32_t flags,D3D12_SAMPLER_DESC &,D3D12_SAMPLER_DESC &);
id<MTLSamplerState> newSampler(id<MTLDevice> device,const D3D12_SAMPLER_DESC &description,std::uint32_t flags);
bool customBorderCompanion(const D3D12_SAMPLER_DESC &,std::uint32_t flags,D3D12_SAMPLER_DESC &primary,
    D3D12_SAMPLER_DESC &companion,std::uint32_t &metadata);
void samplerRecord(id<MTLSamplerState> sampler, const D3D12_SAMPLER_DESC &description,
                   std::uint64_t (&record)[3]);
id<MTLSamplerState> newStaticSampler(id<MTLDevice> device,const D3D12_STATIC_SAMPLER_DESC &description,std::uint32_t flags);
void staticSamplerRecord(id<MTLSamplerState> sampler, const D3D12_STATIC_SAMPLER_DESC &description,
                         std::uint64_t (&record)[3]);

} // namespace asb
