#pragma once

#include "../transport/video-protocol.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace asb {

struct DxvaHevcAccessUnit {
    std::vector<std::uint8_t> configuration, sample;
    bool irap = false, resetReferences = false, reference = false;
};

bool validDxvaHevcPicture(const VideoCodecDescription &, const DxvaHevcPicture &, const DxvaHevcRangeExtension &) noexcept;
bool buildDxvaHevcAccessUnit(const VideoCodecDescription &, const DxvaHevcPicture &,
    const DxvaHevcRangeExtension &, const DxvaSliceRange *, std::size_t,
    const std::uint8_t *, std::size_t, std::int32_t poc, const DxvaHevcReference *, std::size_t,
    std::uint32_t referenceFlags, DxvaHevcAccessUnit &);

}
