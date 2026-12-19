#pragma once

#include "video-codec.h"

namespace asb {

HRESULT videoResult(VkResult, UINT line = __builtin_LINE());

struct VideoFrame {
    bool parse(CommandOpcode, const void *, std::size_t);
    ObjectId decoder{}, bitstream{}, output{};
    UINT64 offset{}, bytes{};
    UINT outputSlice{}, codec{}, referenceCount{};
    DxvaVp9Reference references[16]{};
    const DecodeAvcCommand *avc{};
    const DecodeHevcCommand *hevc{};
    const DecodeAv1Command *av1{};
    const DecodeVp9Command *vp9{};
    const DxvaAvcReference *avcReferences{};
    const DxvaHevcReference *hevcReferences{};
    DxvaHevcRangeExtension range{};
    const DxvaSliceRange *slices{};
    const std::uint8_t *data{};
    VkImage grainY{}, grainUV{};
    UINT grainLayer{};

private:
    union {
        DecodeAvcCommand avcCommand;
        DecodeHevcCommand hevcCommand;
        DecodeVp9Command vp9Command;
        DecodeAv1Command av1Command;
    };
    std::vector<DxvaSliceRange> ranges;
    std::array<DxvaAvcReference, 16> avcRefs;
    std::array<DxvaHevcReference, DxvaHevcMaxReferences> hevcRefs;
};

}
