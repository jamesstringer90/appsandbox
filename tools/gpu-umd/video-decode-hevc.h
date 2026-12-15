#pragma once

#include "../transport/command-stream.h"
#include <array>

namespace asb {

struct HevcDecodeFrame {
    UINT currentPicture = 0, feedbackNumber = 0, referenceCount = 0;
    std::array<std::uint8_t, DxvaHevcMaxReferences> referenceIndices{};
    std::array<DxvaHevcReference, DxvaHevcMaxReferences> references{};

    HRESULT prepare(const VideoCodecDescription &, UINT maxPictures, bool extendedReferences,
        const void *pictureData, UINT pictureBytes, const void *matrixData, UINT matrixBytes,
        const void *sliceData, UINT sliceBytes, UINT64 bitstreamBytes);
    void record(CommandStream &, ObjectId decoder, ObjectId bitstream, UINT64 offset, UINT64 bytes,
        ObjectId output, UINT outputSlice) const;

private:
    DxvaHevcPicture projected{};
    DxvaHevcRangeExtension rangeExtension{};
    std::vector<DxvaSliceRange> slices;
    std::int32_t poc = 0;
    std::uint32_t referenceFlags = 0;
    bool rext = false;
};

}
