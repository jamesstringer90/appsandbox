#pragma once

#include "video-codec.h"
#include "../gpu-worker-mac/h26x-rbsp.h"
#include <cstring>

namespace asb {

struct HevcEncodePicture {
    StdVideoH265ProfileTierLevel profile{};
    StdVideoH265DecPicBufMgr buffering{};
    StdVideoH265VideoParameterSet vps{};
    StdVideoH265SequenceParameterSet sps{};
    StdVideoH265PictureParameterSet pps{};
    VkVideoEncodeH265SessionParametersAddInfoKHR add{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR};
    VkVideoEncodeH265SessionParametersCreateInfoKHR create{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR};
    VkVideoEncodeH265SessionParametersGetInfoKHR get{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_GET_INFO_KHR};
    StdVideoH265ShortTermRefPicSet shortTerm{};
    StdVideoEncodeH265ReferenceListsInfo lists{};
    StdVideoEncodeH265PictureInfo info{};
    StdVideoEncodeH265SliceSegmentHeader header{};
    StdVideoEncodeH265ReferenceInfo target{}, source{};
    VkVideoEncodeH265NaluSliceSegmentInfoKHR slice{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR};
    VkVideoEncodeH265PictureInfoKHR picture{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR};
    VkVideoEncodeH265DpbSlotInfoKHR current{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR};
    VkVideoEncodeH265DpbSlotInfoKHR reference{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR};
    unsigned sourcePps{}, sourcePocBits{}, sourceSets{};
    bool sourceAmp{}, sourceSao{}, longTerm{}, temporalMvp{}, cabacInit{}, chromaOffsets{}, loopFilter{}, overrideDeblock{};
    int initialQp{};

    static bool supported(const VideoHevcConfiguration &config)
    {
        return config.minCuLog2 == 3 && config.maxCuLog2 == 5 && config.minTuLog2 == 2 && config.maxTuLog2 == 5 &&
            config.interDepth <= 3 && config.intraDepth <= 3 && !(config.flags & ~(EncodeHevcSao | EncodeHevcAmp)) && !config.reserved;
    }

    static bool validOrder(const EncodeFrameCommand &cmd, std::uint32_t prior)
    {
        return cmd.ppsId <= 63 && cmd.pocBits >= 4 && cmd.pocBits <= 16 && cmd.pictureOrder <= INT32_MAX &&
            (cmd.keyFrame ? !cmd.pictureOrder :
                cmd.pictureOrder > prior && cmd.pictureOrder - prior <= (1u << (cmd.pocBits - 1)));
    }

    bool configure(const VideoCodecDescription &desc, const VideoEncoderConfiguration &options, const EncodeFrameCommand &cmd)
    {
        const auto level = hevcEncodeLevel(desc, options);
        const auto &config = options.hevc;
        if (level == UINT32_MAX || !supported(config)) return false;
        *this = {};
        profile.general_profile_idc = desc.format == DXGI_FORMAT_P010 ?
            STD_VIDEO_H265_PROFILE_IDC_MAIN_10 : STD_VIDEO_H265_PROFILE_IDC_MAIN;
        profile.general_level_idc = static_cast<StdVideoH265LevelIdc>(level);
        profile.flags.general_progressive_source_flag = 1;
        profile.flags.general_non_packed_constraint_flag = 1;
        profile.flags.general_frame_only_constraint_flag = 1;
        buffering.max_dec_pic_buffering_minus1[0] = 1;
        buffering.max_latency_increase_plus1[0] = 1;
        vps.flags.vps_temporal_id_nesting_flag = 1;
        vps.pProfileTierLevel = &profile;
        vps.pDecPicBufMgr = &buffering;
        sps.pProfileTierLevel = &profile;
        sps.pDecPicBufMgr = &buffering;
        sps.flags.sps_temporal_id_nesting_flag = 1;
        sps.chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420;
        const auto mask = (1u << config.maxCuLog2) - 1;
        sps.pic_width_in_luma_samples = (desc.width + mask) & ~mask;
        sps.pic_height_in_luma_samples = (desc.height + mask) & ~mask;
        sps.conf_win_right_offset = (sps.pic_width_in_luma_samples - desc.width) / 2;
        sps.conf_win_bottom_offset = (sps.pic_height_in_luma_samples - desc.height) / 2;
        sps.flags.conformance_window_flag = sps.conf_win_right_offset || sps.conf_win_bottom_offset;
        sps.bit_depth_luma_minus8 = sps.bit_depth_chroma_minus8 = static_cast<std::uint8_t>(hevcSurfaceDepth(desc.format));
        sps.log2_max_pic_order_cnt_lsb_minus4 = static_cast<std::uint8_t>(cmd.pocBits - 4);
        sps.log2_min_luma_coding_block_size_minus3 = static_cast<std::uint8_t>(config.minCuLog2 - 3);
        sps.log2_diff_max_min_luma_coding_block_size = static_cast<std::uint8_t>(config.maxCuLog2 - config.minCuLog2);
        sps.log2_min_luma_transform_block_size_minus2 = static_cast<std::uint8_t>(config.minTuLog2 - 2);
        sps.log2_diff_max_min_luma_transform_block_size = static_cast<std::uint8_t>(config.maxTuLog2 - config.minTuLog2);
        sps.max_transform_hierarchy_depth_inter = config.interDepth;
        sps.max_transform_hierarchy_depth_intra = config.intraDepth;
        sps.flags.amp_enabled_flag = (config.flags & EncodeHevcAmp) != 0;
        sps.flags.sample_adaptive_offset_enabled_flag = (config.flags & EncodeHevcSao) != 0;
        pps.pps_pic_parameter_set_id = static_cast<std::uint8_t>(cmd.ppsId);
        pps.flags.cabac_init_present_flag = 1;
        pps.flags.cu_qp_delta_enabled_flag = 1;
        pps.flags.pps_slice_chroma_qp_offsets_present_flag = 1;
        pps.flags.pps_loop_filter_across_slices_enabled_flag = 1;
        pps.flags.deblocking_filter_control_present_flag = 1;
        add.stdVPSCount = add.stdSPSCount = add.stdPPSCount = 1;
        add.pStdVPSs = &vps;
        add.pStdSPSs = &sps;
        add.pStdPPSs = &pps;
        create.maxStdVPSCount = create.maxStdSPSCount = create.maxStdPPSCount = 1;
        create.pParametersAddInfo = &add;
        get.writeStdVPS = get.writeStdSPS = get.writeStdPPS = VK_TRUE;
        get.stdPPSId = cmd.ppsId;
        return true;
    }

    bool prepare(const EncodeFrameCommand &cmd, const EncodeFrameCommand &previous, int slot, int constantQp)
    {
        info = {};
        info.flags.is_reference = cmd.keyFrame || cmd.reconstruction;
        info.flags.IrapPicFlag = cmd.keyFrame != 0;
        info.flags.pic_output_flag = 1;
        info.pic_type = cmd.keyFrame ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
        info.pps_pic_parameter_set_id = pps.pps_pic_parameter_set_id;
        info.PicOrderCntVal = static_cast<std::int32_t>(cmd.pictureOrder);
        if (!cmd.keyFrame) {
            if (slot < 0 || slot > 1 || previous.pocBits != cmd.pocBits || sourceAmp != bool(sps.flags.amp_enabled_flag))
                return false;
            shortTerm.num_negative_pics = 1;
            shortTerm.used_by_curr_pic_s0_flag = 1;
            shortTerm.delta_poc_s0_minus1[0] = static_cast<std::uint16_t>(cmd.pictureOrder - previous.pictureOrder - 1);
            info.pShortTermRefPicSet = &shortTerm;
            std::memset(lists.RefPicList0, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList0));
            std::memset(lists.RefPicList1, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList1));
            lists.RefPicList0[0] = static_cast<std::uint8_t>(slot);
            info.pRefLists = &lists;
            source.pic_type = previous.keyFrame ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
            source.PicOrderCntVal = static_cast<std::int32_t>(previous.pictureOrder);
        }
        target.pic_type = info.pic_type;
        target.PicOrderCntVal = info.PicOrderCntVal;
        current.pStdReferenceInfo = &target;
        reference.pStdReferenceInfo = &source;
        header.flags.first_slice_segment_in_pic_flag = 1;
        header.flags.slice_sao_luma_flag = sps.flags.sample_adaptive_offset_enabled_flag;
        header.flags.slice_sao_chroma_flag = sps.flags.sample_adaptive_offset_enabled_flag;
        header.flags.slice_loop_filter_across_slices_enabled_flag = 1;
        header.slice_type = cmd.keyFrame ? STD_VIDEO_H265_SLICE_TYPE_I : STD_VIDEO_H265_SLICE_TYPE_P;
        header.MaxNumMergeCand = 5;
        slice.constantQp = constantQp;
        slice.pStdSliceSegmentHeader = &header;
        picture.naluSliceSegmentEntryCount = 1;
        picture.pNaluSliceSegmentEntries = &slice;
        picture.pStdPictureInfo = &info;
        return true;
    }

    static bool readReference(RbspReader &bits)
    {
        if (bits.ue() != 1 || bits.ue()) return false;
        return bits.ue() <= UINT16_MAX && bits.bits(1) && bits.valid();
    }

    static int signedCode(RbspReader &bits)
    {
        const auto value = bits.ue();
        return value & 1u ? static_cast<int>((value >> 1) + 1) : -static_cast<int>(value >> 1);
    }

    bool readParameters(const std::uint8_t *sequence, std::size_t sequenceBytes, const std::uint8_t *params, std::size_t paramBytes)
    {
        if (sequenceBytes < 3 || paramBytes < 3) return false;
        RbspReader seq(sequence + 2, sequenceBytes - 2);
        seq.bits(4);
        if (seq.bits(3)) return false;
        seq.bits(1);
        seq.bits(32);
        seq.bits(32);
        seq.bits(32);
        const auto sequenceId = seq.ue();
        if (seq.ue() != 1 || seq.ue() != sps.pic_width_in_luma_samples || seq.ue() != sps.pic_height_in_luma_samples) return false;
        if (seq.bits(1)) for (unsigned i = 0; i < 4; ++i) seq.ue();
        if (seq.ue() != sps.bit_depth_luma_minus8 || seq.ue() != sps.bit_depth_chroma_minus8) return false;
        sourcePocBits = seq.ue() + 4;
        if (sourcePocBits < 4 || sourcePocBits > 16) return false;
        seq.bits(1);
        seq.ue();
        seq.ue();
        seq.ue();
        if (seq.ue() != sps.log2_min_luma_coding_block_size_minus3 ||
            seq.ue() != sps.log2_diff_max_min_luma_coding_block_size ||
            seq.ue() != sps.log2_min_luma_transform_block_size_minus2 ||
            seq.ue() != sps.log2_diff_max_min_luma_transform_block_size ||
            seq.ue() != sps.max_transform_hierarchy_depth_inter || seq.ue() != sps.max_transform_hierarchy_depth_intra ||
            seq.bits(1)) return false;
        sourceAmp = seq.bits(1) != 0;
        sourceSao = seq.bits(1) != 0;
        if (seq.bits(1)) return false;
        sourceSets = seq.ue();
        if (sourceSets > 1 || (sourceSets && !readReference(seq))) return false;
        longTerm = seq.bits(1) != 0;
        if (longTerm && seq.ue()) return false;
        temporalMvp = seq.bits(1) != 0;
        if (seq.bits(1) || !seq.valid()) return false;

        RbspReader pic(params + 2, paramBytes - 2);
        sourcePps = pic.ue();
        if (sourcePps > 63 || pic.ue() != sequenceId || pic.bits(6)) return false;
        cabacInit = pic.bits(1) != 0;
        if (pic.ue() || pic.ue()) return false;
        const auto initialDelta = signedCode(pic);
        if (initialDelta < -26 || initialDelta > 25) return false;
        initialQp = 26 + initialDelta;
        if (pic.bits(2) || !pic.bits(1) || pic.ue() || pic.ue() || pic.ue()) return false;
        chromaOffsets = pic.bits(1) != 0;
        if (pic.bits(5)) return false;
        loopFilter = pic.bits(1) != 0;
        if (pic.bits(1)) {
            overrideDeblock = pic.bits(1) != 0;
            if (pic.bits(1) || pic.ue() || pic.ue()) return false;
        }
        if (pic.bits(1)) return false;
        pic.bits(1);
        return !pic.ue() && !pic.bits(2) && pic.valid();
    }

    bool writeSlice(const EncodeFrameCommand &cmd, const std::uint8_t *data, std::size_t bytes,
                    std::vector<std::uint8_t> &output, NativeEncodeMetadata &metadata) const
    {
        if (!data || bytes < 4 || (data[0] & 0x81u) || data[1] != 1) return false;
        const auto type = data[0] >> 1;
        if (cmd.keyFrame ? (type != 19 && type != 20) : (type > 1 || (cmd.reconstruction && !type))) return false;
        RbspReader bits(data + 2, bytes - 2);
        RbspWriter out;
        if (!bits.bits(1)) return false;
        out.flag(true);
        if (cmd.keyFrame) out.flag(bits.bits(1) != 0);
        if (bits.ue() != sourcePps || bits.ue() != (cmd.keyFrame ? 2u : 1u)) return false;
        out.ue(cmd.ppsId);
        out.ue(cmd.keyFrame ? 2u : 1u);
        if (!cmd.keyFrame) {
            bits.bits(sourcePocBits);
            if (bits.bits(1)) {
                if (!sourceSets) return false;
            } else if ((sourceSets && bits.bits(1)) || !readReference(bits)) return false;
            if ((longTerm && bits.ue()) || (temporalMvp && bits.bits(1))) return false;
            out.bits(cmd.pictureOrder, cmd.pocBits);
            out.flag(false);
            out.ue(1);
            out.ue(0);
            out.ue(shortTerm.delta_poc_s0_minus1[0]);
            out.flag(true);
        }
        const auto sao = sourceSao ? bits.bits(2) : 0;
        if (sps.flags.sample_adaptive_offset_enabled_flag) out.bits(sao, 2);
        else if (sao) return false;
        if (!cmd.keyFrame) {
            if (bits.bits(1) && bits.ue()) return false;
            out.flag(false);
            out.flag(cabacInit && bits.bits(1));
            const auto merge = bits.ue();
            if (merge > 4) return false;
            out.ue(merge);
        }
        const auto qpDelta = signedCode(bits);
        if (qpDelta < -initialQp || qpDelta > 51 - initialQp) return false;
        metadata.averageQp = static_cast<std::uint64_t>(initialQp + qpDelta);
        out.se(initialQp + qpDelta - 26);
        for (unsigned i = 0; i < 2; ++i) {
            const auto offset = chromaOffsets ? signedCode(bits) : 0;
            if (offset < -12 || offset > 12) return false;
            out.se(offset);
        }
        if (overrideDeblock && bits.bits(1) && (bits.bits(1) || bits.ue() || bits.ue())) return false;
        out.flag(loopFilter && bits.bits(1));
        if (!bits.bits(1)) return false;
        while (bits.position() & 7u) if (bits.bits(1) || !bits.valid()) return false;
        const auto *payload = bits.alignedTail();
        if (!payload || payload >= data + bytes) return false;
        const auto nal = static_cast<std::uint8_t>(cmd.keyFrame || cmd.reconstruction ? data[0] : 0);
        output.assign({0, 0, 0, 1, nal, 1});
        out.appendAligned(output);
        metadata.headerBits = output.size() * 8;
        output.insert(output.end(), payload, data + bytes);
        return true;
    }
};

}
