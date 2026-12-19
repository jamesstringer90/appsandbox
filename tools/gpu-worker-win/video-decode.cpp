#include "video-decoder.h"
#include "../gpu-worker-mac/dxva-avc.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace asb {

bool VideoFrame::parse(CommandOpcode opcode, const void *packet, std::size_t length)
{
    auto *cursor = static_cast<const std::byte *>(packet);
    const auto read = [&](void *to, size_t size) {
        if (size > length) return false;
        std::memcpy(to, cursor, size);
        cursor += size;
        length -= size;
        return true;
    };
    const auto load = [&](auto &cmd, UINT fourcc) {
        if (!read(&cmd, sizeof(cmd))) return false;
        decoder = cmd.decoder;
        bitstream = cmd.bitstream;
        output = cmd.output;
        outputSlice = cmd.outputSlice;
        offset = cmd.offset;
        bytes = cmd.bytes;
        codec = fourcc;
        return bytes && bytes <= 64u * 1024 * 1024;
    };
    const auto readSlices = [&](UINT count) {
        if (!count || count > length / sizeof(DxvaSliceRange) || count > bytes || count > 512u * 512) return false;
        ranges.resize(count);
        slices = ranges.data();
        return read(ranges.data(), count * sizeof(DxvaSliceRange));
    };
    if (opcode == CommandOpcode::DecodeAvc) {
        avc = &avcCommand;
        if (!load(avcCommand, videoFourcc('a','v','c','1')) || avc->referenceCount > avcRefs.size() ||
            !readSlices(avc->sliceCount) || !read(avcRefs.data(), avc->referenceCount * sizeof(DxvaAvcReference))) return false;
        avcReferences = avcRefs.data();
        referenceCount = avc->referenceCount;
        for (UINT i = 0; i < referenceCount; ++i) references[i] = {avcRefs[i].texture, avcRefs[i].slice, 0};
    } else if (opcode == CommandOpcode::DecodeHevc) {
        hevc = &hevcCommand;
        if (!load(hevcCommand, videoFourcc('h','v','c','1')) || hevc->referenceCount > hevcRefs.size() ||
            !readSlices(hevc->sliceCount) || !read(hevcRefs.data(), hevc->referenceCount * sizeof(DxvaHevcReference))) return false;
        if (length == DxvaHevcRangeExtensionBytes) {
            if (!read(&range, sizeof(range)) || !std::all_of(cursor, cursor + length, [](std::byte b) { return b == std::byte{}; }))
                return false;
            length = 0;
        }
        hevcReferences = hevcRefs.data();
        referenceCount = hevc->referenceCount;
        for (UINT i = 0; i < referenceCount; ++i) references[i] = {hevcRefs[i].texture, hevcRefs[i].slice, 0};
    } else if (opcode == CommandOpcode::DecodeVp9) {
        vp9 = &vp9Command;
        if (!load(vp9Command, videoFourcc('v','p','0','9'))) return false;
        for (const auto &ref : vp9->references) if (ref.texture) references[referenceCount++] = ref;
    } else if (opcode == CommandOpcode::DecodeAv1) {
        av1 = &av1Command;
        if (!load(av1Command, videoFourcc('a','v','0','1')) || av1->reserved || av1->tileCount > 4096 ||
            !readSlices(av1->tileCount) || (!av1->grainOutput && av1->grainSlice) ||
            (av1->grainOutput && (!(av1->picture.grain.flags & 1u) ||
                (av1->grainOutput == output && av1->grainSlice == outputSlice)))) return false;
        for (const auto &ref : av1->references) if (ref.texture) references[referenceCount++] = ref;
    } else return false;
    return !length;
}

namespace {

StdVideoH264LevelIdc decodeLevel(const VideoCodecDescription &description, const DxvaAvcPicture &picture)
{
    unsigned index = 0;
    for (const auto &level : avcLevels) {
        if (level.idc == 9) continue;
        if (level.supports(description, picture.macroblockWidth, picture.macroblockHeight, picture.referenceFrames))
            return static_cast<StdVideoH264LevelIdc>(index);
        ++index;
    }
    return STD_VIDEO_H264_LEVEL_IDC_INVALID;
}

struct DecodeSlots {
    std::array<StdVideoDecodeH264ReferenceInfo, 17> references{};
    std::array<VkVideoDecodeH264DpbSlotInfoKHR, 17> metadata{};
    std::array<VkVideoReferenceSlotInfoKHR, 17> slots{};
    std::array<DxvaAvcReference, 17> retained{};
    StdVideoDecodeH264PictureInfo picture{};
    VkVideoDecodeH264PictureInfoKHR avc{};

    void bind(UINT index, int slot, const VkVideoPictureResourceInfoKHR &resource, const DxvaAvcReference &frame)
    {
        auto &info = references[index];
        info.flags.used_for_long_term_reference = frame.longTerm;
        info.FrameNum = frame.frameNumber;
        info.PicOrderCnt[0] = frame.topOrder;
        info.PicOrderCnt[1] = frame.bottomOrder;
        metadata[index] = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR, nullptr, &info};
        slots[index] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, &metadata[index], slot, &resource};
    }
};

}

struct VideoDecoder {
    VkDevice device;
    PFN_vkCreateVideoSessionParametersKHR create;
    PFN_vkDestroyVideoSessionParametersKHR destroy;
    PFN_vkCmdBeginVideoCodingKHR begin;
    PFN_vkCmdControlVideoCodingKHR control;
    PFN_vkCmdDecodeVideoKHR decode;
    PFN_vkCmdEndVideoCodingKHR end;
    PFN_vkCmdResetQueryPool resetQuery;
    PFN_vkCmdBeginQuery beginQuery;
    PFN_vkCmdEndQuery endQuery;
    VkVideoSessionParametersKHR parameters{};
    VkVideoReferenceSlotInfoKHR setup{};
    VkVideoDecodeInfoKHR command{};
    std::array<VkVideoReferenceSlotInfoKHR, 17> slots{};
    DxvaAvcPicture previous{};
    std::uint8_t previousPps = 0;
    std::array<DxvaAvcReference, 17> active{};
    DecodeSlots bindings{};
    std::vector<std::uint32_t> offsets;

    VideoDecoder(VkDevice owner, PFN_vkGetDeviceProcAddr proc) : device(owner),
        create(reinterpret_cast<PFN_vkCreateVideoSessionParametersKHR>(proc(device, "vkCreateVideoSessionParametersKHR"))),
        destroy(reinterpret_cast<PFN_vkDestroyVideoSessionParametersKHR>(proc(device, "vkDestroyVideoSessionParametersKHR"))),
        begin(reinterpret_cast<PFN_vkCmdBeginVideoCodingKHR>(proc(device, "vkCmdBeginVideoCodingKHR"))),
        control(reinterpret_cast<PFN_vkCmdControlVideoCodingKHR>(proc(device, "vkCmdControlVideoCodingKHR"))),
        decode(reinterpret_cast<PFN_vkCmdDecodeVideoKHR>(proc(device, "vkCmdDecodeVideoKHR"))),
        end(reinterpret_cast<PFN_vkCmdEndVideoCodingKHR>(proc(device, "vkCmdEndVideoCodingKHR"))),
        resetQuery(reinterpret_cast<PFN_vkCmdResetQueryPool>(proc(device, "vkCmdResetQueryPool"))),
        beginQuery(reinterpret_cast<PFN_vkCmdBeginQuery>(proc(device, "vkCmdBeginQuery"))),
        endQuery(reinterpret_cast<PFN_vkCmdEndQuery>(proc(device, "vkCmdEndQuery"))) {}

    ~VideoDecoder()
    {
        if (parameters) destroy(device, parameters, nullptr);
    }

    HRESULT replace(VkVideoSessionKHR session, const void *next)
    {
        const VkVideoSessionParametersCreateInfoKHR info{
            VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, next, 0, VK_NULL_HANDLE, session};
        VkVideoSessionParametersKHR replacement{};
        const auto result = create(device, &info, nullptr, &replacement);
        if (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY) return E_OUTOFMEMORY;
        if (result == VK_ERROR_DEVICE_LOST) return DXGI_ERROR_DEVICE_REMOVED;
        if (result != VK_SUCCESS) return E_FAIL;
        if (parameters) destroy(device, parameters, nullptr);
        parameters = replacement;
        return S_OK;
    }

    int findSlot(const DxvaAvcReference &ref) const
    {
        int match = -1;
        for (int i = 0; i < static_cast<int>(active.size()); ++i) {
            const auto &known = active[i];
            if (!known.texture || known.topOrder != ref.topOrder || known.bottomOrder != ref.bottomOrder ||
                (!ref.longTerm && known.frameNumber != ref.frameNumber)) continue;
            if (known.texture == ref.texture && known.slice == ref.slice) return i;
            match = match == -1 ? i : -2;
        }
        return match;
    }

    HRESULT configure(VkVideoSessionKHR session, const VideoCodecDescription &description,
                      const DxvaAvcPicture &picture, std::uint8_t ppsId, StdVideoH264LevelIdc maximum)
    {
        if (parameters && ppsId == previousPps && !std::memcmp(&picture, &previous, sizeof(previous))) return S_OK;
        const auto has = [&](DxvaAvcFlag flag) { return (picture.flags & flag) != 0; };
        StdVideoH264SequenceParameterSet sps{};
        sps.profile_idc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
        sps.level_idc = decodeLevel(description, picture);
        if (sps.level_idc == STD_VIDEO_H264_LEVEL_IDC_INVALID || sps.level_idc > maximum) return DXGI_ERROR_UNSUPPORTED;
        sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
        sps.log2_max_frame_num_minus4 = picture.frameNumberBits - 4;
        sps.pic_order_cnt_type = static_cast<StdVideoH264PocType>(picture.orderCountType);
        if (!picture.orderCountType) sps.log2_max_pic_order_cnt_lsb_minus4 = picture.orderCountBits - 4;
        sps.max_num_ref_frames = picture.referenceFrames;
        sps.pic_width_in_mbs_minus1 = picture.macroblockWidth - 1;
        sps.pic_height_in_map_units_minus1 = picture.macroblockHeight - 1;
        sps.flags.frame_mbs_only_flag = 1;
        sps.flags.gaps_in_frame_num_value_allowed_flag = 1;
        sps.flags.direct_8x8_inference_flag = has(DxvaAvcDirect8x8);
        sps.frame_crop_right_offset = (16u * picture.macroblockWidth - description.width) / 2;
        sps.frame_crop_bottom_offset = (16u * picture.macroblockHeight - description.height) / 2;
        sps.flags.frame_cropping_flag = sps.frame_crop_right_offset || sps.frame_crop_bottom_offset;
        StdVideoH264PictureParameterSet pps{};
        pps.pic_parameter_set_id = ppsId;
        pps.flags.entropy_coding_mode_flag = has(DxvaAvcCabac);
        pps.flags.bottom_field_pic_order_in_frame_present_flag = has(DxvaAvcBottomFieldOrder);
        pps.flags.transform_8x8_mode_flag = has(DxvaAvcTransform8x8);
        pps.flags.weighted_pred_flag = has(DxvaAvcWeightedPrediction);
        pps.flags.deblocking_filter_control_present_flag = has(DxvaAvcDeblockingControl);
        pps.flags.constrained_intra_pred_flag = has(DxvaAvcConstrainedIntra);
        pps.flags.redundant_pic_cnt_present_flag = has(DxvaAvcRedundantPicture);
        pps.num_ref_idx_l0_default_active_minus1 = picture.defaultReferencesL0 - 1;
        pps.num_ref_idx_l1_default_active_minus1 = picture.defaultReferencesL1 - 1;
        pps.weighted_bipred_idc = static_cast<StdVideoH264WeightedBipredIdc>(picture.weightedBipred);
        pps.pic_init_qp_minus26 = picture.initialQp;
        pps.pic_init_qs_minus26 = picture.initialQs;
        pps.chroma_qp_index_offset = picture.chromaQpOffset;
        pps.second_chroma_qp_index_offset = picture.secondChromaQpOffset;
        StdVideoH264ScalingLists scaling{};
        scaling.scaling_list_present_mask = has(DxvaAvcTransform8x8) ? 0xff : 0x3f;
        std::memcpy(scaling.ScalingList4x4, picture.scaling4x4, sizeof(picture.scaling4x4));
        if (has(DxvaAvcTransform8x8))
            std::memcpy(scaling.ScalingList8x8, picture.scaling8x8, sizeof(picture.scaling8x8));
        pps.flags.pic_scaling_matrix_present_flag = 1;
        pps.pScalingLists = &scaling;
        const VkVideoDecodeH264SessionParametersAddInfoKHR add{
            VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr, 1, &sps, 1, &pps};
        const VkVideoDecodeH264SessionParametersCreateInfoKHR avc{
            VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR, nullptr, 1, 1, &add};
        const auto status = replace(session, &avc);
        if (FAILED(status)) return status;
        previous = picture;
        previousPps = ppsId;
        return S_OK;
    }
};

HRESULT VideoCodec::decodeAvc(VkCommandBuffer commands, const DecodeAvcCommand &cmd, const DxvaSliceRange *slices,
                             const DxvaAvcReference *refs, const std::uint8_t *data)
{
    if (!data || !slices || !cmd.sliceCount || !cmd.bytes || cmd.bytes > 64u * 1024 * 1024 ||
        cmd.bytes > capacity || !mapped || !alignment || cmd.referencePicture > 1 || cmd.referenceCount > 16 ||
        (cmd.referenceCount && !refs) || !cmd.output || description.format != DXGI_FORMAT_NV12 ||
        std::any_of(std::begin(cmd.reserved), std::end(cmd.reserved), [](auto byte) { return byte != 0; }) ||
        !validDxvaAvcPicture(description, cmd.picture) ||
        cmd.sliceCount > std::uint32_t(cmd.picture.macroblockWidth) * cmd.picture.macroblockHeight)
        return E_INVALIDARG;
    auto &state = *decoder;
    state.offsets.resize(cmd.sliceCount);
    if (data != mapped) std::memcpy(mapped, data, cmd.bytes);
    DxvaAvcSlices frame;
    std::size_t written = 0;
    for (UINT i = 0; i < cmd.sliceCount; ++i) {
        const auto &slice = slices[i];
        if (!frame.next(cmd.picture, slice, mapped, cmd.bytes)) return E_INVALIDARG;
        const auto prefix = frame.nal - (mapped + slice.offset) > 3 ? 4u : 3u;
        const auto *start = frame.nal - prefix;
        state.offsets[i] = static_cast<std::uint32_t>(written);
        if (mapped + written != start) std::memmove(mapped + written, start, prefix + frame.length);
        written += prefix + frame.length;
    }
    if (frame.reference != bool(cmd.referencePicture) || frame.frameNumber != cmd.frameNumber ||
        (frame.idr && cmd.referenceCount)) return E_INVALIDARG;
    auto &bindings = state.bindings;
    bindings = {};
    for (UINT i = 0; i < cmd.referenceCount; ++i) {
        const auto &ref = refs[i];
        if (!ref.texture || ref.reserved || ref.longTerm > 1 || (ref.texture == cmd.output && ref.slice == cmd.outputSlice))
            return E_INVALIDARG;
        const int slot = state.findSlot(ref);
        if (slot < 0 || bindings.retained[slot].texture) return E_INVALIDARG;
        bindings.bind(i, slot, dpb[slot], ref);
        bindings.retained[slot] = ref;
    }
    int target = 0;
    while (bindings.retained[target].texture) ++target;
    const DxvaAvcReference current{cmd.output, cmd.topOrder, cmd.bottomOrder, cmd.outputSlice, cmd.frameNumber, 0, 0};
    bindings.bind(cmd.referenceCount, -1, dpb[target], current);
    if (frame.reference) bindings.retained[target] = current;

    const bool reset = !state.parameters || frame.idr;
    const auto status = state.configure(session, description, cmd.picture, frame.pps, maxDecodeLevel);
    if (FAILED(status)) return status;
    auto &picture = bindings.picture;
    picture.flags.is_intra = frame.intra;
    picture.flags.IdrPicFlag = frame.idr;
    picture.flags.is_reference = frame.reference;
    picture.pic_parameter_set_id = frame.pps;
    picture.frame_num = cmd.frameNumber;
    picture.idr_pic_id = frame.idrPictureId;
    picture.PicOrderCnt[0] = cmd.topOrder;
    picture.PicOrderCnt[1] = cmd.bottomOrder;
    bindings.avc = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR, nullptr,
        &picture, cmd.sliceCount, state.offsets.data()};
    const auto result = recordDecode(commands, &bindings.avc, written, reset, target,
        &bindings.metadata[cmd.referenceCount], cmd.referenceCount, bindings.slots.data());
    if (SUCCEEDED(result)) state.active = bindings.retained;
    return result;
}

HRESULT VideoCodec::decodeFrame(VkCommandBuffer commands, const VideoFrame &frame)
{
    if (!decoder) decoder = std::make_shared<VideoDecoder>(device, deviceProc);
    auto &state = *decoder;
    if (!state.create || !state.destroy || !state.begin || !state.control || !state.decode || !state.end ||
        !decodeQuery || !state.resetQuery || !state.beginQuery || !state.endQuery)
        return DXGI_ERROR_UNSUPPORTED;
    if (frame.avc) return decodeAvc(commands, *frame.avc, frame.slices, frame.avcReferences, frame.data);
    if (frame.hevc) return decodeHevc(commands, frame);
    if (frame.vp9) return decodeVp9(commands, frame);
    if (frame.av1) return decodeAv1(commands, frame);
    return E_INVALIDARG;
}

HRESULT VideoCodec::setDecodeParameters(const void *next)
{
    return decoder->replace(session, next);
}

HRESULT VideoCodec::recordDecode(VkCommandBuffer commands, const void *pictureNext, VkDeviceSize written, bool reset,
                                 UINT target, const void *targetSlotNext, UINT refCount, const VkVideoReferenceSlotInfoKHR *refs)
{
    if (!written || written > capacity || target >= slots || refCount > activeReferences ||
        (refCount && (!refs || reset))) return E_INVALIDARG;
    const auto padding = (alignment - written % alignment) % alignment;
    if (padding > capacity - written) return E_INVALIDARG;
    std::memset(mapped + written, 0, padding);

    auto &state = *decoder;
    decodedSlot = target;
    if (refCount) std::copy_n(refs, refCount, state.slots.begin());
    state.slots[refCount] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, -1, &dpb[target]};
    state.setup = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, targetSlotNext, int(target), &dpb[target]};
    output = coincident && !applyGrain ? dpb[target] : distinctOutput;
    output.codedExtent = dpb[target].codedExtent;
    state.command = {VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, pictureNext, 0, bitstream, 0,
        written + padding, output, &state.setup, refCount, refCount ? state.slots.data() : nullptr};
    const VkVideoBeginCodingInfoKHR begin{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR, nullptr, 0,
        session, state.parameters, refCount + 1, state.slots.data()};
    state.resetQuery(commands, decodeQuery, 0, 1);
    state.begin(commands, &begin);
    if (reset) {
        const VkVideoCodingControlInfoKHR control{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, nullptr,
            VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR};
        state.control(commands, &control);
    }
    state.beginQuery(commands, decodeQuery, 0, 0);
    state.decode(commands, &state.command);
    state.endQuery(commands, decodeQuery, 0);
    const VkVideoEndCodingInfoKHR end{VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR, nullptr, 0};
    state.end(commands, &end);
    return S_OK;
}

}
