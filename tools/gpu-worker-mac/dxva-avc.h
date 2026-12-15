#pragma once

#include "../transport/video-protocol.h"
#include <cstddef>
#include <vector>

namespace asb {

struct AvcSequence {
    unsigned profile, chroma, lumaDepth, chromaDepth, reorderDepth;
};

bool parseAvcSequence(const std::uint8_t *, std::size_t, AvcSequence &) noexcept;
bool encodeAvcSlice(const EncodeFrameCommand &, const std::uint8_t *sps, std::size_t spsSize,
    const std::uint8_t *pps, std::size_t ppsSize, const std::uint8_t *slice, std::size_t size,
    std::vector<std::uint8_t> &, std::uint64_t &headerBits, std::uint64_t &qp);
bool avcOrderedSequence(const std::uint8_t *, std::size_t, const VideoCodecDescription &,
    std::uint32_t aspectWidth, std::uint32_t aspectHeight, std::vector<std::uint8_t> &);
bool avcProbeConfiguration(const VideoCodecDescription &, std::vector<std::uint8_t> &);

struct DxvaAvcAccessUnit {
    std::vector<std::uint8_t> configuration;
    std::vector<std::uint8_t> sample;
    bool idr = false;
    bool reference = false;
    std::uint16_t frameNumber = 0;
};

bool validDxvaAvcPicture(const VideoCodecDescription &, const DxvaAvcPicture &) noexcept;
bool buildDxvaAvcAccessUnit(const VideoCodecDescription &, const DxvaAvcPicture &,
    const DxvaSliceRange *, std::size_t count, const std::uint8_t *, std::size_t bytes, DxvaAvcAccessUnit &);

}
