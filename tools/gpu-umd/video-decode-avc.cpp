#include "platform.h"
#include "video-decode-avc.h"

#pragma warning(push)
#pragma warning(disable : 4201)
#include <dxva.h>
#pragma warning(pop)
#include <cstring>
#include <algorithm>

namespace asb {

HRESULT AvcDecodeFrame::prepare(const VideoCodecDescription &description, UINT maxPictures,
    const void *pictureData, UINT pictureBytes, const void *matrixData, UINT matrixBytes,
    const void *sliceData, UINT sliceBytes, UINT64 bitstreamBytes)
try {
    if (!pictureData || !matrixData || !sliceData || !maxPictures ||
        pictureBytes != sizeof(DXVA_PicParams_H264) || matrixBytes != sizeof(DXVA_Qmatrix_H264) || !sliceBytes ||
        sliceBytes % sizeof(DXVA_Slice_H264_Short)) return E_INVALIDARG;
    DXVA_PicParams_H264 picture{};
    DXVA_Qmatrix_H264 matrix{};
    std::memcpy(&picture, pictureData, sizeof(picture));
    std::memcpy(&matrix, matrixData, sizeof(matrix));
    if (picture.field_pic_flag || picture.MbaffFrameFlag || !picture.frame_mbs_only_flag ||
        picture.residual_colour_transform_flag || picture.sp_for_switch_flag || picture.chroma_format_idc != 1 ||
        picture.bit_depth_luma_minus8 || picture.bit_depth_chroma_minus8 || picture.num_slice_groups_minus1 ||
        picture.pic_order_cnt_type == 1 || picture.NonExistingFrameFlags || (picture.Reserved16Bits & 15) > 3)
        return DXGI_ERROR_UNSUPPORTED;
    if (picture.wFrameWidthInMbsMinus1 != (description.width - 1) / 16 ||
        picture.wFrameHeightInMbsMinus1 != (description.height - 1) / 16 ||
        picture.log2_max_frame_num_minus4 > 12 || picture.pic_order_cnt_type > 2 ||
        (!picture.pic_order_cnt_type && picture.log2_max_pic_order_cnt_lsb_minus4 > 12) ||
        picture.num_ref_frames > 16 || picture.num_ref_idx_l0_active_minus1 >= 32 ||
        picture.num_ref_idx_l1_active_minus1 >= 32 || picture.weighted_bipred_idc > 2)
        return E_INVALIDARG;
    projected.macroblockWidth = static_cast<std::uint16_t>(picture.wFrameWidthInMbsMinus1 + 1);
    projected.macroblockHeight = static_cast<std::uint16_t>(picture.wFrameHeightInMbsMinus1 + 1);
    projected.referenceFrames = static_cast<std::uint8_t>((std::min)(UINT(picture.num_ref_frames), maxPictures - 1));
    projected.frameNumberBits = static_cast<std::uint8_t>(picture.log2_max_frame_num_minus4 + 4);
    projected.orderCountType = picture.pic_order_cnt_type;
    projected.orderCountBits = picture.pic_order_cnt_type ? 0 : static_cast<std::uint8_t>(picture.log2_max_pic_order_cnt_lsb_minus4 + 4);
    projected.defaultReferencesL0 = static_cast<std::uint8_t>(picture.num_ref_idx_l0_active_minus1 + 1);
    projected.defaultReferencesL1 = static_cast<std::uint8_t>(picture.num_ref_idx_l1_active_minus1 + 1);
    projected.weightedBipred = static_cast<std::uint8_t>(picture.weighted_bipred_idc);
    projected.initialQp = picture.pic_init_qp_minus26;
    projected.initialQs = picture.pic_init_qs_minus26;
    projected.chromaQpOffset = picture.chroma_qp_index_offset;
    projected.secondChromaQpOffset = picture.second_chroma_qp_index_offset;
    if (picture.entropy_coding_mode_flag) projected.flags |= DxvaAvcCabac;
    if (picture.pic_order_present_flag) projected.flags |= DxvaAvcBottomFieldOrder;
    if (picture.direct_8x8_inference_flag) projected.flags |= DxvaAvcDirect8x8;
    if (picture.transform_8x8_mode_flag) projected.flags |= DxvaAvcTransform8x8;
    if (picture.weighted_pred_flag) projected.flags |= DxvaAvcWeightedPrediction;
    if (picture.deblocking_filter_control_present_flag) projected.flags |= DxvaAvcDeblockingControl;
    if (picture.constrained_intra_pred_flag) projected.flags |= DxvaAvcConstrainedIntra;
    if (picture.redundant_pic_cnt_present_flag) projected.flags |= DxvaAvcRedundantPicture;
    std::memcpy(projected.scaling4x4, matrix.bScalingLists4x4, sizeof(projected.scaling4x4));
    std::memcpy(projected.scaling8x8, matrix.bScalingLists8x8, sizeof(projected.scaling8x8));
    currentPicture = picture.CurrPic.Index7Bits;
    feedbackNumber = picture.StatusReportFeedbackNumber;
    topOrder = picture.CurrFieldOrderCnt[0];
    bottomOrder = picture.CurrFieldOrderCnt[1];
    frameNumber = picture.frame_num;
    referencePicture = picture.RefPicFlag != 0;
    for (UINT i = 0; i < references.size(); ++i) {
        const auto used = (picture.UsedForReferenceFlags >> (2 * i)) & 3u;
        if (!used) continue;
        if (used != 3 || referenceCount + 1u >= maxPictures) return E_INVALIDARG;
        referenceIndices[referenceCount] = picture.RefFrameList[i].Index7Bits;
        references[referenceCount++] = {0, picture.FieldOrderCntList[i][0], picture.FieldOrderCntList[i][1],
            0, picture.FrameNumList[i], static_cast<std::uint8_t>(picture.RefFrameList[i].AssociatedFlag), 0};
    }
    const auto count = static_cast<UINT>(sliceBytes / sizeof(DXVA_Slice_H264_Short));
    if (count > UINT(projected.macroblockWidth) * projected.macroblockHeight) return E_INVALIDARG;
    slices.reserve(count);
    const auto *raw = static_cast<const std::byte *>(sliceData);
    std::uint64_t last = 0;
    for (UINT i = 0; i < count; ++i) {
        DXVA_Slice_H264_Short slice{};
        std::memcpy(&slice, raw + i * sizeof(slice), sizeof(slice));
        if (slice.wBadSliceChopping || slice.BSNALunitDataLocation < last || slice.SliceBytesInBuffer < 5 ||
            slice.BSNALunitDataLocation > bitstreamBytes || slice.SliceBytesInBuffer > bitstreamBytes - slice.BSNALunitDataLocation)
            return E_INVALIDARG;
        slices.push_back({slice.BSNALunitDataLocation, slice.SliceBytesInBuffer});
        last = std::uint64_t(slice.BSNALunitDataLocation) + slice.SliceBytesInBuffer;
    }
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void AvcDecodeFrame::record(CommandStream &stream, ObjectId decoder, ObjectId bitstream, UINT64 offset, UINT64 bytes,
    ObjectId output, UINT outputSlice) const
{
    const auto rangeBytes = slices.size() * sizeof(DxvaSliceRange);
    const auto referenceBytes = referenceCount * sizeof(DxvaAvcReference);
    auto &packet = stream.reserveCommand<DecodeAvcCommand>(CommandOpcode::DecodeAvc,
        sizeof(DecodeAvcCommand) + rangeBytes + referenceBytes);
    packet.decoder = decoder;
    packet.bitstream = bitstream;
    packet.output = output;
    packet.offset = offset;
    packet.bytes = bytes;
    packet.outputSlice = outputSlice;
    packet.sliceCount = static_cast<UINT>(slices.size());
    packet.picture = projected;
    packet.topOrder = topOrder;
    packet.bottomOrder = bottomOrder;
    packet.frameNumber = frameNumber;
    packet.referenceCount = referenceCount;
    packet.referencePicture = static_cast<std::uint8_t>(referencePicture);
    auto *ranges = reinterpret_cast<std::byte *>(&packet) + sizeof(packet);
    std::memcpy(ranges, slices.data(), rangeBytes);
    std::memcpy(ranges + rangeBytes, references.data(), referenceBytes);
}

}
