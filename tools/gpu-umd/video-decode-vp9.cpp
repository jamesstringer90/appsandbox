#include "platform.h"
#include "video-decode-vp9.h"

#pragma warning(push)
#pragma warning(disable : 4201)
#include <dxva.h>
#pragma warning(pop)
#include <cstring>
#include <iterator>

namespace asb {

HRESULT Vp9DecodeFrame::prepare(const VideoCodecDescription &description, const void *pictureData, UINT pictureBytes,
    const void *sliceData, UINT sliceBytes, UINT64 bitstreamBytes)
{
    if (!pictureData || !sliceData || pictureBytes != sizeof(DXVA_PicParams_VP9) || sliceBytes != sizeof(DXVA_Slice_VPx_Short))
        return E_INVALIDARG;
    DXVA_PicParams_VP9 picture{};
    DXVA_Slice_VPx_Short slice{};
    std::memcpy(&picture, pictureData, sizeof(picture));
    std::memcpy(&slice, sliceData, sizeof(slice));
    const bool ten = description.format == DXGI_FORMAT_P010;
    if (picture.profile != (ten ? 2 : 0) || picture.BitDepthMinus8Luma != (ten ? 2 : 0) ||
        picture.BitDepthMinus8Chroma != picture.BitDepthMinus8Luma || !picture.subsampling_x ||
        !picture.subsampling_y || picture.extra_plane || picture.width != description.width ||
        picture.height != description.height || picture.CurrPic.bPicEntry == 0xff)
        return DXGI_ERROR_UNSUPPORTED;
    if (slice.wBadSliceChopping || slice.BSNALunitDataLocation > bitstreamBytes ||
        slice.SliceBytesInBuffer > bitstreamBytes - slice.BSNALunitDataLocation ||
        slice.SliceBytesInBuffer <= picture.uncompressed_header_size_byte_aligned ||
        picture.first_partition_size > slice.SliceBytesInBuffer - picture.uncompressed_header_size_byte_aligned)
        return E_INVALIDARG;
    currentPicture = picture.CurrPic.Index7Bits;
    feedbackNumber = picture.StatusReportFeedbackNumber;
    referenceIndices.fill(0xff);
    if (picture.frame_type) {
        for (UINT slot = 0; slot < references.size(); ++slot) {
            const auto entry = picture.ref_frame_map[slot];
            if (entry.bPicEntry != 0xff) referenceIndices[slot] = entry.Index7Bits;
        }
    }
    range = {slice.BSNALunitDataLocation, slice.SliceBytesInBuffer};
    flags = static_cast<std::uint8_t>((picture.frame_type ? DxvaVp9Inter : 0) |
        (picture.show_frame ? DxvaVp9ShowFrame : 0) | (picture.intra_only ? DxvaVp9IntraOnly : 0));
    return S_OK;
}

void Vp9DecodeFrame::record(CommandStream &stream, ObjectId decoder, ObjectId bitstream, UINT64 offset,
    ObjectId output, UINT outputSlice) const
{
    auto &packet = stream.reserveCommand<DecodeVp9Command>(CommandOpcode::DecodeVp9);
    packet.decoder = decoder;
    packet.bitstream = bitstream;
    packet.output = output;
    packet.offset = offset + range.offset;
    packet.bytes = range.bytes;
    packet.outputSlice = outputSlice;
    packet.flags = flags;
    std::memcpy(packet.references, references.data(), sizeof(packet.references));
}

}
