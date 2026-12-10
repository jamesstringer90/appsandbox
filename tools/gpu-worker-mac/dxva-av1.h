#pragma once

#include "../transport/video-protocol.h"
#include <array>
#include <vector>

namespace asb {

struct Av1ReferenceState {
    DxvaVp9Reference surface{};
    std::uint8_t orderHint = 0;
    std::array<std::array<std::int32_t, 6>, 7> motion{};
};

struct Av1AccessUnit {
    std::vector<std::uint8_t> configuration, sample;
    std::size_t refreshBit = SIZE_MAX;
    Av1ReferenceState reference{};
    bool randomAccess = false, refreshAll = false;
};

bool validDxvaAv1Picture(const VideoCodecDescription &, const DxvaAv1Picture &);
bool buildDxvaAv1AccessUnit(const VideoCodecDescription &, const DxvaAv1Picture &,
    const DxvaSliceRange *, std::size_t, const std::uint8_t *, std::size_t,
    const std::array<Av1ReferenceState, 8> &, const std::array<std::uint8_t, 7> &,
    std::uint8_t refresh, bool grain, Av1AccessUnit &);
bool setAv1Refresh(Av1AccessUnit &, std::uint8_t);

}
