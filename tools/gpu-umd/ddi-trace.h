#pragma once
#include "platform.h"
#include <cstdint>
#include "umd-timing.h"

namespace asb {
inline void traceDdi(const char *name, std::uint64_t first = 0,
                     std::uint64_t second = 0, HRESULT result = S_OK) noexcept
{
#if defined(_WIN32)
    TraceLoggingWrite(umdDiagnostics,"SplitDdi",TraceLoggingLevel(4),TraceLoggingKeyword(1),
        TraceLoggingString(name,"Call"),TraceLoggingUInt64(first,"First"),
        TraceLoggingUInt64(second,"Second"),TraceLoggingHexUInt32(static_cast<std::uint32_t>(result),"Status"));
#endif
}
} // namespace asb
