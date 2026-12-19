#include "platform.h"
#include "video-decode-hevc.h"

#pragma warning(push)
#pragma warning(disable : 4201)
#include <dxva.h>
#pragma warning(pop)
#include <cstring>
#include <iterator>

namespace asb {

HRESULT HevcDecodeFrame::prepare(const VideoCodecDescription &description, UINT maxPictures, bool extendedReferences,
    const void *pictureData, UINT pictureBytes, const void *matrixData, UINT matrixBytes,
    const void *sliceData, UINT sliceBytes, UINT64 bitstreamBytes)
try {
    if (!pictureData || !sliceData || !bitstreamBytes || (!matrixData && matrixBytes)) return E_INVALIDARG;
    const auto expectedChroma = hevcSurfaceChroma(description.format);
    rext = expectedChroma != 1;
    const bool hasRange = pictureBytes == sizeof(DXVA_PicParams_HEVC_RangeExt);
    if ((!hasRange && (rext || pictureBytes != sizeof(DXVA_PicParams_HEVC))) || !sliceBytes ||
        sliceBytes % sizeof(DXVA_Slice_HEVC_Short) || (matrixData && matrixBytes != sizeof(DXVA_Qmatrix_HEVC)))
        return E_INVALIDARG;
    DXVA_PicParams_HEVC picture{};
    std::memcpy(&picture, pictureData, sizeof(picture));
    rangeExtension = {};
    if (rext) {
        DXVA_PicParams_HEVC_RangeExt native{};
        std::memcpy(&native, pictureData, sizeof(native));
        if (native.ReservedBits9 || (native.dwRangeExtensionFlags & ~0x7ffu)) return E_INVALIDARG;
        rangeExtension.flags = native.dwRangeExtensionFlags;
        rangeExtension.chromaQpDepth = native.diff_cu_chroma_qp_offset_depth;
        rangeExtension.saoLumaScale = native.log2_sao_offset_scale_luma;
        rangeExtension.saoChromaScale = native.log2_sao_offset_scale_chroma;
        rangeExtension.transformSkipLog2Minus2 = native.log2_max_transform_skip_block_size_minus2;
        rangeExtension.chromaQpListLengthMinus1 = native.chroma_qp_offset_list_len_minus1;
        std::memcpy(rangeExtension.cbQpOffset, native.cb_qp_offset_list, sizeof(rangeExtension.cbQpOffset));
        std::memcpy(rangeExtension.crQpOffset, native.cr_qp_offset_list, sizeof(rangeExtension.crQpOffset));
    }
    if (picture.chroma_format_idc != expectedChroma || picture.separate_colour_plane_flag || picture.CurrPic.bPicEntry == 0xff ||
        picture.bit_depth_luma_minus8 != hevcSurfaceDepth(description.format) ||
        picture.bit_depth_chroma_minus8 != picture.bit_depth_luma_minus8 || picture.num_short_term_ref_pic_sets > 64 ||
        picture.num_long_term_ref_pics_sps || picture.ucNumDeltaPocsOfRefRpsIdx > 16 ||
        (picture.num_short_term_ref_pic_sets && !extendedReferences))
        return DXGI_ERROR_UNSUPPORTED;
    if (picture.ReservedBits1 || picture.ReservedBits2 || picture.ReservedBits3 || picture.ReservedBits4 ||
        !picture.PicWidthInMinCbsY || !picture.PicHeightInMinCbsY || (picture.scaling_list_enabled_flag && !matrixData) ||
        picture.sps_max_dec_pic_buffering_minus1 >= maxPictures)
        return E_INVALIDARG;
    projected = {};
    projected.codingTools = picture.dwCodingParamToolFlags;
    projected.pictureTools = picture.dwCodingSettingPicturePropertyFlags;
    projected.minBlockColumns = picture.PicWidthInMinCbsY;
    projected.minBlockRows = picture.PicHeightInMinCbsY;
    projected.depthMinus8 = static_cast<std::uint8_t>(picture.bit_depth_luma_minus8);
    projected.pocLsbMinus4 = static_cast<std::uint8_t>(picture.log2_max_pic_order_cnt_lsb_minus4);
    projected.maxBufferMinus1 = picture.sps_max_dec_pic_buffering_minus1;
    projected.minBlockLog2Minus3 = picture.log2_min_luma_coding_block_size_minus3;
    projected.largerBlockLog2 = picture.log2_diff_max_min_luma_coding_block_size;
    projected.minTransformLog2Minus2 = picture.log2_min_transform_block_size_minus2;
    projected.largerTransformLog2 = picture.log2_diff_max_min_transform_block_size;
    projected.transformDepthInter = picture.max_transform_hierarchy_depth_inter;
    projected.transformDepthIntra = picture.max_transform_hierarchy_depth_intra;
    projected.shortTermSets = picture.num_short_term_ref_pic_sets;
    projected.longTermSets = picture.num_long_term_ref_pics_sps;
    if (projected.shortTermSets) projected.predictionDeltaPocs = picture.ucNumDeltaPocsOfRefRpsIdx;
    projected.defaultL0Minus1 = picture.num_ref_idx_l0_default_active_minus1;
    projected.defaultL1Minus1 = picture.num_ref_idx_l1_default_active_minus1;
    projected.columnsMinus1 = picture.num_tile_columns_minus1;
    projected.rowsMinus1 = picture.num_tile_rows_minus1;
    projected.qpDeltaDepth = picture.diff_cu_qp_delta_depth;
    projected.parallelMergeMinus2 = picture.log2_parallel_merge_level_minus2;
    projected.noReordering = static_cast<std::uint8_t>(picture.NoPicReorderingFlag);
    projected.initialQp = picture.init_qp_minus26;
    projected.cbQp = picture.pps_cb_qp_offset;
    projected.crQp = picture.pps_cr_qp_offset;
    projected.beta = picture.pps_beta_offset_div2;
    projected.tc = picture.pps_tc_offset_div2;
    std::memcpy(projected.columnWidthsMinus1, picture.column_width_minus1, sizeof(projected.columnWidthsMinus1));
    std::memcpy(projected.rowHeightsMinus1, picture.row_height_minus1, sizeof(projected.rowHeightsMinus1));
    if (picture.scaling_list_enabled_flag) {
        DXVA_Qmatrix_HEVC scaling{};
        std::memcpy(&scaling, matrixData, sizeof(scaling));
        std::memcpy(projected.scaling4x4, scaling.ucScalingLists0, sizeof(projected.scaling4x4));
        std::memcpy(projected.scaling8x8, scaling.ucScalingLists1, sizeof(projected.scaling8x8));
        std::memcpy(projected.scaling16x16, scaling.ucScalingLists2, sizeof(projected.scaling16x16));
        std::memcpy(projected.scaling32x32, scaling.ucScalingLists3, sizeof(projected.scaling32x32));
        std::memcpy(projected.scalingDc16x16, scaling.ucScalingListDCCoefSizeID2, sizeof(projected.scalingDc16x16));
        std::memcpy(projected.scalingDc32x32, scaling.ucScalingListDCCoefSizeID3, sizeof(projected.scalingDc32x32));
    }
    const auto count = static_cast<UINT>(sliceBytes / sizeof(DXVA_Slice_HEVC_Short));
    if (count > UINT(projected.minBlockColumns) * projected.minBlockRows) return E_INVALIDARG;
    currentPicture = picture.CurrPic.Index7Bits;
    feedbackNumber = picture.StatusReportFeedbackNumber;
    poc = picture.CurrPicOrderCntVal;
    referenceCount = 0;
    static_assert(std::size(picture.RefPicList) == DxvaHevcMaxReferences);
    std::array<unsigned, DxvaHevcMaxReferences> compact{};
    compact.fill(DxvaHevcMaxReferences);
    std::uint32_t current = 0, longTerm = 0;
    for (UINT i = 0; i != std::size(picture.RefPicList); ++i) {
        const auto entry = picture.RefPicList[i];
        if (entry.Index7Bits == 0x7f) continue;
        compact[i] = referenceCount;
        if (entry.AssociatedFlag) longTerm |= 1u << referenceCount;
        referenceIndices[referenceCount] = entry.Index7Bits;
        references[referenceCount++] = {0, picture.PicOrderCntValList[i], 0};
    }
    unsigned setIndex = 0;
    for (const auto *set : {picture.RefPicSetStCurrBefore, picture.RefPicSetStCurrAfter, picture.RefPicSetLtCurr}) {
        bool ended = false;
        std::int64_t previous = picture.CurrPicOrderCntVal;
        for (unsigned i = 0; i != 8; ++i) {
            const auto entry = set[i];
            if (entry == 0xff) { ended = true; continue; }
            if (entry >= compact.size() || compact[entry] >= referenceCount) return E_INVALIDARG;
            if (!projected.shortTermSets) continue;
            const auto bit = 1u << compact[entry];
            const auto referencePoc = references[compact[entry]].poc;
            if (ended || (current & bit) || ((longTerm & bit) != 0) != (setIndex == 2) ||
                (setIndex == 0 && referencePoc >= previous) || (setIndex == 1 && referencePoc <= previous))
                return E_INVALIDARG;
            previous = referencePoc;
            current |= bit;
        }
        ++setIndex;
    }
    referenceFlags = projected.shortTermSets ? current | (longTerm << DxvaHevcMaxReferences) : 0;
    if (count > bitstreamBytes / 6) return E_INVALIDARG;
    slices.clear();
    slices.reserve(count);
    const auto *raw = static_cast<const std::byte *>(sliceData);
    std::uint64_t last = 0;
    for (UINT i = 0; i < count; ++i) {
        DXVA_Slice_HEVC_Short slice{};
        std::memcpy(&slice, raw + i * sizeof(slice), sizeof(slice));
        if (slice.wBadSliceChopping || slice.BSNALunitDataLocation < last || slice.SliceBytesInBuffer < 6 ||
            slice.BSNALunitDataLocation > bitstreamBytes || slice.SliceBytesInBuffer > bitstreamBytes - slice.BSNALunitDataLocation)
            return E_INVALIDARG;
        slices.push_back({slice.BSNALunitDataLocation, slice.SliceBytesInBuffer});
        last = std::uint64_t(slice.BSNALunitDataLocation) + slice.SliceBytesInBuffer;
    }
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void HevcDecodeFrame::record(CommandStream &stream, ObjectId decoder, ObjectId bitstream, UINT64 offset, UINT64 bytes,
    ObjectId output, UINT outputSlice) const
{
    const auto rangeBytes = slices.size() * sizeof(DxvaSliceRange);
    const auto referenceBytes = std::size_t(referenceCount) * sizeof(DxvaHevcReference);
    auto &packet = stream.reserveCommand<DecodeHevcCommand>(CommandOpcode::DecodeHevc,
        sizeof(DecodeHevcCommand) + rangeBytes + referenceBytes + (rext ? DxvaHevcRangeExtensionBytes : 0));
    packet.decoder = decoder;
    packet.bitstream = bitstream;
    packet.output = output;
    packet.offset = offset;
    packet.bytes = bytes;
    packet.outputSlice = outputSlice;
    packet.sliceCount = static_cast<UINT>(slices.size());
    packet.picture = projected;
    packet.poc = poc;
    packet.referenceCount = referenceCount;
    packet.referenceFlags = referenceFlags;
    auto *ranges = reinterpret_cast<std::byte *>(&packet) + sizeof(packet);
    std::memcpy(ranges, slices.data(), rangeBytes);
    std::memcpy(ranges + rangeBytes, references.data(), referenceBytes);
    if (rext) std::memcpy(ranges + rangeBytes + referenceBytes, &rangeExtension, sizeof(rangeExtension));
}

}
