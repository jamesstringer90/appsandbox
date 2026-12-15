#pragma once
#import <Metal/Metal.h>
#include <cstdint>

namespace asb {
// Metal's classic counter sample values are in the sampled GPU time domain.
// The Apple Silicon native sample API produces normalized nanoseconds; the
// WDDM clock path publishes the actual hardware frequency and corresponding ticks.
std::uint64_t nativeClockFrequency(id<MTLDevice>);
bool sampleNativeClock(id<MTLDevice>, std::uint64_t &frequency,
    std::uint64_t &gpuTicks, std::uint64_t &hostUptimeNanos);
bool nativeClockAvailable();
}
