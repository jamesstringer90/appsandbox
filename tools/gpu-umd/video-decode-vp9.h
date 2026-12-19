#pragma once

#include "../transport/command-stream.h"
#include <array>

namespace asb {

struct Vp9DecodeFrame {
    UINT currentPicture = 0, feedbackNumber = 0;
    std::array<std::uint8_t, 8> referenceIndices{};
    std::array<DxvaVp9Reference, 8> references{};

    HRESULT prepare(const VideoCodecDescription &, const void *pictureData, UINT pictureBytes,
        const void *sliceData, UINT sliceBytes, UINT64 bitstreamBytes);
    void record(CommandStream &, ObjectId decoder, ObjectId bitstream, UINT64 offset, ObjectId output, UINT outputSlice) const;

private:
    DxvaSliceRange range{};
    std::uint8_t flags = 0;
};

}
