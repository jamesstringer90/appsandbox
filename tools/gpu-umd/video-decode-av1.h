#pragma once

#include "../transport/command-stream.h"
#include <array>

namespace asb {

struct Av1DecodeFrame {
    DxvaAv1Picture picture{};
    std::array<std::uint8_t, 8> referenceIndices{};
    std::uint8_t currentPicture = 0;
    bool applyGrain = false;
    std::vector<DxvaSliceRange> tiles;

    HRESULT prepare(const VideoCodecDescription &, const void *pictureData, UINT pictureBytes,
        const void *tileData, UINT tileBytes, UINT64 bitstreamBytes);
    void record(CommandStream &, ObjectId decoder, ObjectId bitstream, UINT64 offset, UINT64 bytes,
        ObjectId output, UINT outputSlice, ObjectId grainOutput, UINT grainSlice,
        const std::array<DxvaVp9Reference, 8> &references) const;
};

}
