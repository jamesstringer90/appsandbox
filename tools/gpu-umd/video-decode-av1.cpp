#include "platform.h"
#include "video-decode-av1.h"

#pragma warning(push)
#pragma warning(disable : 4201)
#include <dxva.h>
#pragma warning(pop)
#include <cstring>
#include <utility>

namespace asb {

HRESULT Av1DecodeFrame::prepare(const VideoCodecDescription &description, const void *pictureData,
    UINT pictureBytes, const void *tileData, UINT tileBytes, UINT64 bitstreamBytes)
try {
    if (!pictureData || !tileData || !bitstreamBytes) return E_INVALIDARG;
    if (pictureBytes != sizeof(DXVA_PicParams_AV1) || !tileBytes || tileBytes % sizeof(DXVA_Tile_AV1))
        return E_INVALIDARG;
    DXVA_PicParams_AV1 dxvaPicture{};
    std::memcpy(&dxvaPicture, pictureData, sizeof(dxvaPicture));
    const auto count = tileBytes / sizeof(DXVA_Tile_AV1);
    if (dxvaPicture.seq_profile || dxvaPicture.bitdepth != (description.format == DXGI_FORMAT_P010 ? 10 : 8) ||
        !dxvaPicture.format.subsampling_x || !dxvaPicture.format.subsampling_y || !dxvaPicture.tiles.cols || !dxvaPicture.tiles.rows ||
        dxvaPicture.tiles.cols > 64 || dxvaPicture.tiles.rows > 64 || count != UINT(dxvaPicture.tiles.cols) * dxvaPicture.tiles.rows ||
        !dxvaPicture.width || !dxvaPicture.height || dxvaPicture.width > dxvaPicture.max_width || dxvaPicture.height > dxvaPicture.max_height ||
        dxvaPicture.max_width > description.width || dxvaPicture.max_height > description.height)
        return E_INVALIDARG;
    DxvaAv1Picture p{};
    p.width = dxvaPicture.width; p.height = dxvaPicture.height;
    p.maxWidth = dxvaPicture.max_width; p.maxHeight = dxvaPicture.max_height;
    p.coding = dxvaPicture.coding.CodingParamToolFlags & 0x07ffffffu;
    p.superresDenominator = dxvaPicture.superres_denom;
    p.bitDepth = dxvaPicture.bitdepth; p.profile = dxvaPicture.seq_profile;
    p.format = dxvaPicture.format.FormatAndPictureInfoFlags & 0x7fu;
    p.primaryReference = dxvaPicture.primary_ref_frame; p.orderHint = dxvaPicture.order_hint;
    p.orderHintBits = dxvaPicture.order_hint_bits; p.interpolation = dxvaPicture.interp_filter;
    p.tileColumns = dxvaPicture.tiles.cols; p.tileRows = dxvaPicture.tiles.rows;
    p.contextUpdateTile = dxvaPicture.tiles.context_update_id;
    std::memcpy(p.tileWidths, dxvaPicture.tiles.widths, sizeof(p.tileWidths));
    std::memcpy(p.tileHeights, dxvaPicture.tiles.heights, sizeof(p.tileHeights));
    static_assert(sizeof(p.motion) == sizeof(dxvaPicture.frame_refs));
    static_assert(sizeof(p.loop) == sizeof(dxvaPicture.loop_filter));
    static_assert(sizeof(p.quantization) == sizeof(dxvaPicture.quantization));
    static_assert(sizeof(p.segmentation) == sizeof(dxvaPicture.segmentation));
    static_assert(sizeof(p.grain) == sizeof(dxvaPicture.film_grain));
    std::memcpy(p.motion, dxvaPicture.frame_refs, sizeof(p.motion));
    for (auto &motion : p.motion) { motion.flags &= 7u; motion.reserved = 0; }
    std::memcpy(&p.loop, &dxvaPicture.loop_filter, sizeof(p.loop));
    p.loop.flags &= 15u; p.loop.reserved = 0;
    std::memcpy(&p.quantization, &dxvaPicture.quantization, sizeof(p.quantization));
    p.quantization.flags &= 7u; p.quantization.reserved = 0;
    std::memcpy(&p.cdef, &dxvaPicture.cdef, sizeof(p.cdef));
    p.cdef &= 15u;
    std::memcpy(p.cdefY, dxvaPicture.cdef.y_strengths, sizeof(p.cdefY));
    std::memcpy(p.cdefUV, dxvaPicture.cdef.uv_strengths, sizeof(p.cdefUV));
    std::memcpy(&p.segmentation, &dxvaPicture.segmentation, sizeof(p.segmentation));
    p.segmentation.flags &= 15u;
    std::memset(p.segmentation.reserved, 0, sizeof(p.segmentation.reserved));
    std::memcpy(&p.grain, &dxvaPicture.film_grain, sizeof(p.grain));
    p.grain.flags &= 0x1fffu; p.grain.reserved = 0;
    std::vector<DxvaSliceRange> ranges(count);
    const auto *raw = static_cast<const std::byte *>(tileData);
    for (UINT i = 0; i != count; ++i) {
        DXVA_Tile_AV1 tile{};
        std::memcpy(&tile, raw + i * sizeof(tile), sizeof(tile));
        if (tile.row >= p.tileRows || tile.column >= p.tileColumns || tile.anchor_frame != 255 ||
            !tile.DataSize || tile.DataOffset > bitstreamBytes || tile.DataSize > bitstreamBytes - tile.DataOffset)
            return E_INVALIDARG;
        auto &range = ranges[UINT(tile.row) * p.tileColumns + tile.column];
        if (range.bytes) return E_INVALIDARG;
        range = {tile.DataOffset, tile.DataSize};
    }
    this->picture = p;
    std::memcpy(referenceIndices.data(), dxvaPicture.RefFrameMapTextureIndex, referenceIndices.size());
    currentPicture = dxvaPicture.CurrPicTextureIndex;
    applyGrain = (p.grain.flags & 1u) != 0;
    tiles = std::move(ranges);
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void Av1DecodeFrame::record(CommandStream &stream, ObjectId decoder, ObjectId bitstream, UINT64 offset, UINT64 bytes,
    ObjectId output, UINT outputSlice, ObjectId grainOutput, UINT grainSlice,
    const std::array<DxvaVp9Reference, 8> &references) const
{
    const auto tileBytes = tiles.size() * sizeof(DxvaSliceRange);
    auto &packet = stream.reserveCommand<DecodeAv1Command>(CommandOpcode::DecodeAv1, sizeof(DecodeAv1Command) + tileBytes);
    packet.decoder = decoder;
    packet.bitstream = bitstream;
    packet.output = output;
    packet.grainOutput = grainOutput;
    packet.offset = offset;
    packet.bytes = bytes;
    packet.outputSlice = outputSlice;
    packet.grainSlice = grainSlice;
    packet.tileCount = static_cast<UINT>(tiles.size());
    packet.picture = picture;
    std::memcpy(packet.references, references.data(), sizeof(packet.references));
    std::memcpy(reinterpret_cast<std::byte *>(&packet) + sizeof(packet), tiles.data(), tileBytes);
}

}
