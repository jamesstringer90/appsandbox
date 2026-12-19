#pragma once

#include "../transport/video-protocol.h"
#include <array>
#include <vector>

namespace asb {

namespace av1 {
constexpr unsigned use128 = 0, intraEdge = 1, interIntra = 2, maskedCompound = 3, warped = 4,
    dualFilter = 5, jointCompound = 6, screenContent = 7, integerMotion = 8, cdefEnabled = 9,
    restoration = 10, grainPresent = 11, intraBc = 12, highPrecision = 13, switchableMotion = 14,
    filterIntra = 15, disableEndCdf = 16, disableCdf = 17, referenceMode = 18, skipMode = 19,
    reducedTx = 20, superres = 21, useReferenceMvs = 24, enableReferenceMvs = 25;

inline bool bit(std::uint32_t value, unsigned index) { return (value & (1u << index)) != 0; }
inline bool tool(const DxvaAv1Picture &picture, unsigned index) { return bit(picture.coding, index); }
inline bool monochrome(const DxvaAv1Picture &picture) { return bit(picture.format, 6); }
}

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
    bool uniform = false, lossless = false;
    std::uint8_t skipFrames[2]{}, signBias = 0;
    unsigned tileBytes = 0, widthBits = 0, heightBits = 0;
    std::size_t frameStart = 0, tileStart = 0;
};

bool validDxvaAv1Picture(const VideoCodecDescription &, const DxvaAv1Picture &);
bool buildDxvaAv1AccessUnit(const VideoCodecDescription &, const DxvaAv1Picture &,
    const DxvaSliceRange *, std::size_t, const std::uint8_t *, std::size_t,
    const std::array<Av1ReferenceState, 8> &, const std::array<std::uint8_t, 7> &,
    std::uint8_t refresh, bool grain, Av1AccessUnit &, std::uint8_t *destination = nullptr, std::size_t capacity = 0);
bool setAv1Refresh(Av1AccessUnit &, std::uint8_t);

}
