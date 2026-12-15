#pragma once

#include "../transport/command-stream.h"
#include <array>

namespace asb {

struct AvcDecodeFrame {
    UINT currentPicture = 0, feedbackNumber = 0;
    std::uint16_t referenceCount = 0;
    std::array<std::uint8_t, 16> referenceIndices{};
    std::array<DxvaAvcReference, 16> references{};

    HRESULT prepare(const VideoCodecDescription &, UINT maxPictures,
        const void *pictureData, UINT pictureBytes, const void *matrixData, UINT matrixBytes,
        const void *sliceData, UINT sliceBytes, UINT64 bitstreamBytes);
    void record(CommandStream &, ObjectId decoder, ObjectId bitstream, UINT64 offset, UINT64 bytes,
        ObjectId output, UINT outputSlice) const;

private:
    DxvaAvcPicture projected{};
    std::vector<DxvaSliceRange> slices;
    std::int32_t topOrder = 0, bottomOrder = 0;
    std::uint16_t frameNumber = 0;
    bool referencePicture = false;
};

}
