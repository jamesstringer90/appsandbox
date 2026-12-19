#include "video-decoder.h"
#include "../gpu-worker-mac/dxva-hevc.h"
#include "../gpu-worker-mac/h26x-rbsp.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace asb {
namespace {

struct HevcParameters {
    StdVideoH265ProfileTierLevel profile{};
    StdVideoH265DecPicBufMgr buffering{};
    StdVideoH265ScalingLists scaling{};
    StdVideoH265VideoParameterSet vps{};
    StdVideoH265SequenceParameterSet sps{};
    StdVideoH265PictureParameterSet pps{};
    VkVideoDecodeH265SessionParametersAddInfoKHR add{};
    VkVideoDecodeH265SessionParametersCreateInfoKHR create{};

    void prepare(const VideoCodecDescription &description, const DxvaHevcPicture &p, const DxvaHevcRangeExtension &range,
                 const DxvaHevcAccessUnit &unit, StdVideoH265ProfileIdc profileId)
    {
        *this = {};
        const auto chroma = hevcSurfaceChroma(description.format);
        const auto tool = [&](unsigned bit) { return (p.codingTools & (1u << bit)) != 0; };
        const auto setting = [&](unsigned bit) { return (p.pictureTools & (1u << bit)) != 0; };
        const auto extension = [&](unsigned bit) { return (range.flags & (1u << bit)) != 0; };
        profile.general_profile_idc = profileId;
        profile.general_level_idc = static_cast<StdVideoH265LevelIdc>(unit.levelIndex);
        profile.flags.general_progressive_source_flag = 1;
        profile.flags.general_frame_only_constraint_flag = 1;
        for (UINT i = 0; i < STD_VIDEO_H265_SUBLAYERS_LIST_SIZE; ++i) {
            buffering.max_dec_pic_buffering_minus1[i] = p.maxBufferMinus1;
            buffering.max_num_reorder_pics[i] = p.noReordering ? 0 : p.maxBufferMinus1;
        }
        vps.vps_max_sub_layers_minus1 = STD_VIDEO_H265_SUBLAYERS_LIST_SIZE - 1;
        vps.pDecPicBufMgr = &buffering;
        vps.pProfileTierLevel = &profile;
        sps.sps_max_sub_layers_minus1 = vps.vps_max_sub_layers_minus1;
        sps.pDecPicBufMgr = &buffering;
        sps.pProfileTierLevel = &profile;
        sps.chroma_format_idc = static_cast<StdVideoH265ChromaFormatIdc>(chroma);
        sps.pic_width_in_luma_samples = UINT(p.minBlockColumns) << (p.minBlockLog2Minus3 + 3);
        sps.pic_height_in_luma_samples = UINT(p.minBlockRows) << (p.minBlockLog2Minus3 + 3);
        sps.conf_win_right_offset = (sps.pic_width_in_luma_samples - description.width) / (chroma == 3 ? 1 : 2);
        sps.conf_win_bottom_offset = (sps.pic_height_in_luma_samples - description.height) / (chroma == 1 ? 2 : 1);
        sps.flags.conformance_window_flag = sps.conf_win_right_offset || sps.conf_win_bottom_offset;
        sps.bit_depth_luma_minus8 = sps.bit_depth_chroma_minus8 = p.depthMinus8;
        sps.log2_max_pic_order_cnt_lsb_minus4 = p.pocLsbMinus4;
        sps.log2_min_luma_coding_block_size_minus3 = p.minBlockLog2Minus3;
        sps.log2_diff_max_min_luma_coding_block_size = p.largerBlockLog2;
        sps.log2_min_luma_transform_block_size_minus2 = p.minTransformLog2Minus2;
        sps.log2_diff_max_min_luma_transform_block_size = p.largerTransformLog2;
        sps.max_transform_hierarchy_depth_inter = p.transformDepthInter;
        sps.max_transform_hierarchy_depth_intra = p.transformDepthIntra;
        sps.flags.scaling_list_enabled_flag = tool(0);
        sps.flags.sps_scaling_list_data_present_flag = tool(0);
        if (tool(0)) {
            std::memcpy(scaling.ScalingList4x4, p.scaling4x4, sizeof(p.scaling4x4));
            std::memcpy(scaling.ScalingList8x8, p.scaling8x8, sizeof(p.scaling8x8));
            std::memcpy(scaling.ScalingList16x16, p.scaling16x16, sizeof(p.scaling16x16));
            std::memcpy(scaling.ScalingList32x32, p.scaling32x32, sizeof(p.scaling32x32));
            std::memcpy(scaling.ScalingListDCCoef16x16, p.scalingDc16x16, sizeof(p.scalingDc16x16));
            std::memcpy(scaling.ScalingListDCCoef32x32, p.scalingDc32x32, sizeof(p.scalingDc32x32));
            sps.pScalingLists = &scaling;
        }
        sps.flags.amp_enabled_flag = tool(1);
        sps.flags.sample_adaptive_offset_enabled_flag = tool(2);
        sps.flags.pcm_enabled_flag = tool(3);
        if (tool(3)) {
            sps.pcm_sample_bit_depth_luma_minus1 = (p.codingTools >> 4) & 15;
            sps.pcm_sample_bit_depth_chroma_minus1 = (p.codingTools >> 8) & 15;
            sps.log2_min_pcm_luma_coding_block_size_minus3 = (p.codingTools >> 12) & 3;
            sps.log2_diff_max_min_pcm_luma_coding_block_size = (p.codingTools >> 14) & 3;
            sps.flags.pcm_loop_filter_disabled_flag = tool(16);
        }
        sps.flags.long_term_ref_pics_present_flag = tool(17);
        sps.flags.sps_temporal_mvp_enabled_flag = tool(18);
        sps.flags.strong_intra_smoothing_enabled_flag = tool(19);
        sps.flags.sps_extension_present_flag = sps.flags.sps_range_extension_flag = (range.flags & 0x1ffu) != 0;
        sps.flags.transform_skip_rotation_enabled_flag = extension(0);
        sps.flags.transform_skip_context_enabled_flag = extension(1);
        sps.flags.implicit_rdpcm_enabled_flag = extension(2);
        sps.flags.explicit_rdpcm_enabled_flag = extension(3);
        sps.flags.extended_precision_processing_flag = extension(4);
        sps.flags.intra_smoothing_disabled_flag = extension(5);
        sps.flags.high_precision_offsets_enabled_flag = extension(6);
        sps.flags.persistent_rice_adaptation_enabled_flag = extension(7);
        sps.flags.cabac_bypass_alignment_enabled_flag = extension(8);

        pps.pps_pic_parameter_set_id = unit.ppsId;
        pps.flags.dependent_slice_segments_enabled_flag = tool(20);
        pps.flags.output_flag_present_flag = tool(21);
        pps.num_extra_slice_header_bits = (p.codingTools >> 22) & 7;
        pps.flags.sign_data_hiding_enabled_flag = tool(25);
        pps.flags.cabac_init_present_flag = tool(26);
        pps.num_ref_idx_l0_default_active_minus1 = p.defaultL0Minus1;
        pps.num_ref_idx_l1_default_active_minus1 = p.defaultL1Minus1;
        pps.init_qp_minus26 = p.initialQp;
        pps.flags.constrained_intra_pred_flag = setting(0);
        pps.flags.transform_skip_enabled_flag = setting(1);
        pps.flags.cu_qp_delta_enabled_flag = setting(2);
        pps.diff_cu_qp_delta_depth = p.qpDeltaDepth;
        pps.pps_cb_qp_offset = p.cbQp;
        pps.pps_cr_qp_offset = p.crQp;
        pps.flags.pps_slice_chroma_qp_offsets_present_flag = setting(3);
        pps.flags.weighted_pred_flag = setting(4);
        pps.flags.weighted_bipred_flag = setting(5);
        pps.flags.transquant_bypass_enabled_flag = setting(6);
        pps.flags.tiles_enabled_flag = setting(7);
        pps.flags.entropy_coding_sync_enabled_flag = setting(8);
        if (setting(7)) {
            pps.num_tile_columns_minus1 = p.columnsMinus1;
            pps.num_tile_rows_minus1 = p.rowsMinus1;
            pps.flags.uniform_spacing_flag = setting(9);
            if (!setting(9)) {
                std::copy_n(p.columnWidthsMinus1, p.columnsMinus1, pps.column_width_minus1);
                std::copy_n(p.rowHeightsMinus1, p.rowsMinus1, pps.row_height_minus1);
            }
            pps.flags.loop_filter_across_tiles_enabled_flag = setting(10);
        }
        pps.flags.pps_loop_filter_across_slices_enabled_flag = setting(11);
        pps.flags.deblocking_filter_control_present_flag = 1;
        pps.flags.deblocking_filter_override_enabled_flag = setting(12);
        pps.flags.pps_deblocking_filter_disabled_flag = setting(13);
        pps.pps_beta_offset_div2 = p.beta;
        pps.pps_tc_offset_div2 = p.tc;
        pps.flags.lists_modification_present_flag = setting(14);
        pps.log2_parallel_merge_level_minus2 = p.parallelMergeMinus2;
        pps.flags.slice_segment_header_extension_present_flag = setting(15);
        pps.flags.pps_extension_present_flag = pps.flags.pps_range_extension_flag =
            extension(9) || extension(10) || range.saoLumaScale || range.saoChromaScale || (chroma != 1 && setting(1));
        if (setting(1)) pps.log2_max_transform_skip_block_size_minus2 = range.transformSkipLog2Minus2;
        pps.flags.cross_component_prediction_enabled_flag = extension(9);
        pps.flags.chroma_qp_offset_list_enabled_flag = extension(10);
        if (extension(10)) {
            pps.diff_cu_chroma_qp_offset_depth = range.chromaQpDepth;
            pps.chroma_qp_offset_list_len_minus1 = range.chromaQpListLengthMinus1;
            std::memcpy(pps.cb_qp_offset_list, range.cbQpOffset, sizeof(range.cbQpOffset));
            std::memcpy(pps.cr_qp_offset_list, range.crQpOffset, sizeof(range.crQpOffset));
        }
        pps.log2_sao_offset_scale_luma = range.saoLumaScale;
        pps.log2_sao_offset_scale_chroma = range.saoChromaScale;
        add = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr,
            1, &vps, 1, &sps, 1, &pps};
        create = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR, nullptr, 1, 1, 1, &add};
    }
};

}

struct HevcDecoder {
    static constexpr UINT count = DxvaHevcMaxReferences + 1;
    HevcParameters parameters{};
    DxvaHevcPicture previous{};
    DxvaHevcRangeExtension previousRange{};
    bool initialized = false;
    DxvaHevcAccessUnit unit;
    std::vector<std::uint32_t> offsets;
    StdVideoDecodeH265PictureInfo picture{};
    VkVideoDecodeH265PictureInfoKHR info{};
    std::array<DxvaHevcReference, count> active{};
    std::array<StdVideoDecodeH265ReferenceInfo, count> references{};
    std::array<VkVideoDecodeH265DpbSlotInfoKHR, count> metadata{};
    std::array<VkVideoReferenceSlotInfoKHR, DxvaHevcMaxReferences> bindings{};

    bool readReferenceSets(const DecodeHevcCommand &cmd)
    {
        std::memset(picture.RefPicSetStCurrBefore, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(picture.RefPicSetStCurrBefore));
        std::memset(picture.RefPicSetStCurrAfter, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(picture.RefPicSetStCurrAfter));
        std::memset(picture.RefPicSetLtCurr, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(picture.RefPicSetLtCurr));
        if (picture.flags.IdrPicFlag) return !cmd.referenceCount;
        const auto end = offsets.size() > 1 ? offsets[1] : unit.sample.size();
        constexpr auto header = DxvaHevcAccessUnit::annexBPrefixBytes + 2;
        if (end <= header) return false;
        RbspReader bits(unit.sample.data() + header, end - header);
        for (auto n = unit.referenceBit; n;) {
            const auto step = static_cast<unsigned>(std::min<std::size_t>(32, n));
            bits.bits(step);
            n -= step;
        }
        if (bits.bits(1)) return false;
        const auto start = bits.position();
        const auto negatives = bits.ue(), positives = bits.ue();
        if (!bits.valid() || negatives > DxvaHevcMaxReferences || positives > DxvaHevcMaxReferences - negatives)
            return false;
        const auto width = cmd.picture.pocLsbMinus4 + 4;
        const auto mask = (1u << width) - 1u;
        UINT matched = 0, current = 0, longTerm = 0;
        const auto append = [&](std::int64_t poc, bool lsbOnly, bool used, bool isLongTerm, auto &list, UINT &usedCount) {
            UINT index = cmd.referenceCount;
            for (UINT i = 0; i < cmd.referenceCount; ++i) {
                const auto known = references[i].PicOrderCntVal;
                if (lsbOnly ? (UINT(known) & mask) != poc : known != poc) continue;
                if (index != cmd.referenceCount) return false;
                index = i;
            }
            if (index == cmd.referenceCount) return !used;
            const auto bit = 1u << index;
            if (matched & bit) return false;
            matched |= bit;
            if (isLongTerm) {
                longTerm |= bit;
                references[index].flags.used_for_long_term_reference = 1;
            }
            if (used) {
                if (usedCount >= std::size(list)) return false;
                current |= bit;
                list[usedCount++] = static_cast<std::uint8_t>(bindings[index].slotIndex);
            }
            return true;
        };
        for (unsigned side = 0; side < 2; ++side) {
            auto &list = side ? picture.RefPicSetStCurrAfter : picture.RefPicSetStCurrBefore;
            std::int64_t poc = cmd.poc;
            UINT used = 0;
            for (unsigned i = 0; i < (side ? positives : negatives); ++i) {
                const auto delta = bits.ue();
                if (delta > 32767) return false;
                poc += (side ? 1 : -1) * (std::int64_t(delta) + 1);
                if (!append(poc, false, bits.bits(1) != 0, false, list, used)) return false;
            }
        }
        if (!bits.valid()) return false;
        picture.NumBitsForSTRefPicSetInSlice = static_cast<std::uint16_t>(bits.position() - start);
        if (cmd.picture.codingTools & (1u << 17)) {
            const auto entries = bits.ue();
            if (entries > DxvaHevcMaxReferences - negatives - positives) return false;
            UINT used = 0;
            std::int64_t cycles = 0;
            for (UINT i = 0; i < entries; ++i) {
                std::int64_t poc = bits.bits(width);
                const bool use = bits.bits(1) != 0;
                const bool msbPresent = bits.bits(1) != 0;
                if (msbPresent) {
                    cycles += bits.ue();
                    poc += std::int64_t(cmd.poc) - (UINT(cmd.poc) & mask) - (cycles << width);
                }
                if (!append(poc, !msbPresent, use, true, picture.RefPicSetLtCurr, used)) return false;
            }
        }
        if (!bits.valid()) return false;
        if (cmd.picture.shortTermSets) {
            const auto used = cmd.referenceFlags & DxvaHevcReferenceMask;
            const auto expectedLong = cmd.referenceFlags >> DxvaHevcMaxReferences;
            if (current != used || (longTerm & used) != (expectedLong & used)) return false;
            for (UINT i = 0; i < cmd.referenceCount; ++i)
                references[i].flags.used_for_long_term_reference = (expectedLong >> i) & 1u;
        }
        return true;
    }
};

HRESULT VideoCodec::decodeHevc(VkCommandBuffer commands, const VideoFrame &frame)
{
    if (!frame.hevc || !frame.data || !frame.slices || !mapped) return E_INVALIDARG;
    const auto &cmd = *frame.hevc;
    if (!cmd.bytes || cmd.bytes > 64u * 1024 * 1024 || cmd.bytes > capacity || !cmd.output ||
        !cmd.sliceCount || cmd.referenceCount > DxvaHevcMaxReferences || cmd.referenceCount > activeReferences ||
        cmd.referenceCount >= slots || (cmd.referenceCount && !frame.hevcReferences)) return E_INVALIDARG;
    const auto mask = (1u << cmd.referenceCount) - 1;
    const auto allowed = cmd.picture.shortTermSets ? mask | (mask << DxvaHevcMaxReferences) : 0u;
    if (cmd.referenceFlags & ~allowed) return E_INVALIDARG;
    if (!hevcDecoder) hevcDecoder = std::make_shared<HevcDecoder>();
    auto &state = *hevcDecoder;
    if (frame.data != mapped) std::memcpy(mapped, frame.data, cmd.bytes);
    if (!buildDxvaHevcAccessUnit(description, cmd.picture, frame.range, frame.slices, cmd.sliceCount,
            mapped, cmd.bytes, cmd.poc, frame.hevcReferences, cmd.referenceCount, cmd.referenceFlags,
            state.unit, &state.offsets) || (state.unit.resetReferences && cmd.referenceCount)) return E_INVALIDARG;
    if (state.unit.sample.size() > capacity) return E_OUTOFMEMORY;
    if (static_cast<StdVideoH265LevelIdc>(state.unit.levelIndex) > maxDecodeLevelHevc) return DXGI_ERROR_UNSUPPORTED;

    std::array<DxvaHevcReference, HevcDecoder::count> retained{};
    state.references = {};
    for (UINT i = 0; i < cmd.referenceCount; ++i) {
        const auto &ref = frame.hevcReferences[i];
        if (!ref.texture || (ref.texture == cmd.output && ref.slice == cmd.outputSlice)) return E_INVALIDARG;
        const auto entry = std::find_if(state.active.begin(), state.active.end(), [&](const auto &known) {
            return known.texture == ref.texture && known.slice == ref.slice && known.poc == ref.poc;
        });
        if (entry == state.active.end()) return E_INVALIDARG;
        const auto slot = static_cast<int>(entry - state.active.begin());
        if (retained[slot].texture) return E_INVALIDARG;
        retained[slot] = ref;
        state.references[i].PicOrderCntVal = ref.poc;
        state.metadata[i] = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR, nullptr, &state.references[i]};
        state.bindings[i] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, &state.metadata[i], slot, &dpb[slot]};
    }
    UINT target = 0;
    while (retained[target].texture) ++target;
    if (state.unit.reference) retained[target] = {cmd.output, cmd.poc, cmd.outputSlice};
    state.references[cmd.referenceCount].PicOrderCntVal = cmd.poc;
    state.metadata[cmd.referenceCount] = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR, nullptr,
        &state.references[cmd.referenceCount]};
    state.picture = {};
    state.picture.flags.IrapPicFlag = state.unit.irap;
    state.picture.flags.IdrPicFlag = (cmd.picture.pictureTools >> 17) & 1u;
    state.picture.flags.IsReference = state.unit.reference;
    state.picture.pps_pic_parameter_set_id = state.unit.ppsId;
    state.picture.PicOrderCntVal = cmd.poc;
    if (!state.readReferenceSets(cmd)) return E_INVALIDARG;
    state.info = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR, nullptr, &state.picture,
        cmd.sliceCount, state.offsets.data()};

    auto parameters = cmd.picture;
    parameters.pictureTools &= 0xffff;
    parameters.predictionDeltaPocs = parameters.shortTermSets = 0;
    if (!state.initialized || state.parameters.pps.pps_pic_parameter_set_id != state.unit.ppsId ||
        std::memcmp(&parameters, &state.previous, sizeof(parameters)) ||
        std::memcmp(&frame.range, &state.previousRange, sizeof(frame.range))) {
        state.parameters.prepare(description, parameters, frame.range, state.unit, hevcProfile.stdProfileIdc);
        if (state.parameters.sps.pic_width_in_luma_samples > extent.width ||
            state.parameters.sps.pic_height_in_luma_samples > extent.height) return DXGI_ERROR_UNSUPPORTED;
        const auto result = setDecodeParameters(&state.parameters.create);
        if (FAILED(result)) return result;
        state.previous = parameters;
        state.previousRange = frame.range;
    }
    dpb[target].codedExtent = {state.parameters.sps.pic_width_in_luma_samples, state.parameters.sps.pic_height_in_luma_samples};
    std::memcpy(mapped, state.unit.sample.data(), state.unit.sample.size());
    const auto result = recordDecode(commands, &state.info, state.unit.sample.size(),
        !state.initialized || state.unit.resetReferences, target, &state.metadata[cmd.referenceCount],
        cmd.referenceCount, state.bindings.data());
    if (SUCCEEDED(result)) {
        state.initialized = true;
        state.active = retained;
    }
    return result;
}

}
