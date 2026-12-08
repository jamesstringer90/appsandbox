#include "gpu-clock.h"
#include <time.h>

namespace asb {
std::uint64_t nativeClockFrequency(id<MTLDevice> device)
{
    if (@available(macOS 26.0, *)) {
        if (device && device.hasUnifiedMemory && [device respondsToSelector:@selector(queryTimestampFrequency)])
            return [device queryTimestampFrequency];
    }
    return 0;
}

bool sampleNativeClock(id<MTLDevice> device, std::uint64_t &frequency,
    std::uint64_t &gpuTicks, std::uint64_t &hostUptimeNanos)
{
    frequency = nativeClockFrequency(device);
    if (!frequency) return false;
    // Apple documents CPU samples in nanoseconds. On the actual Apple M5
    // device both returned values use this normalized domain; the raw
    // hardware frequency is separately reported by queryTimestampFrequency.
    MTLTimestamp cpu = 0, gpu = 0;
    const auto before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    [device sampleTimestamps:&cpu gpuTimestamp:&gpu];
    const auto after = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!gpu || cpu < before || cpu > after) return false;
    const unsigned __int128 ticks = static_cast<unsigned __int128>(gpu)*frequency/1000000000u;
    if (ticks > UINT64_MAX) return false;
    gpuTicks = static_cast<std::uint64_t>(ticks);
    hostUptimeNanos = cpu;
    return true;
}
bool nativeClockAvailable()
{
    auto device = MTLCreateSystemDefaultDevice();
    std::uint64_t frequency = 0, ticks = 0, cpu = 0;
    const bool available = sampleNativeClock(device,frequency,ticks,cpu);
    [device release];
    return available;
}
}
