#include "video-codec.h"
#include "../gpu-worker-mac/dxva-avc.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

namespace asb {
namespace {

StdVideoH264LevelIdc encodeLevel(const VideoCodecDescription &desc, const VideoEncoderConfiguration &config,
                                std::uint64_t *peak = nullptr)
{
    const auto width = (desc.width + 15) / 16, height = (desc.height + 15) / 16;
    const auto scale = config.avcProfile == VideoAvcProfile::High ? 1250u : 1000u;
    const auto rate = std::max(config.maxBitRate, desc.bitRate);
    const auto cpb = std::uint64_t(config.bufferBytes) * 8;
    unsigned index = 0;
    for (const auto &level : avcLevels) {
        if (level.idc == 9) continue;
        if (level.idc > 52) break;
        if (rate <= level.maxBitRate * scale && cpb <= level.maxCpb * scale && level.supports(desc, width, height, 1)) {
            if (peak) *peak = level.maxBitRate * scale;
            return static_cast<StdVideoH264LevelIdc>(index);
        }
        ++index;
    }
    return STD_VIDEO_H264_LEVEL_IDC_INVALID;
}

VkVideoEncodeRateControlModeFlagBitsKHR rateMode(VideoRateControl rate)
{
    switch (rate) {
    case VideoRateControl::Quality: return VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    case VideoRateControl::ConstantBitRate: return VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR;
    case VideoRateControl::PeakConstrainedVbr:
    case VideoRateControl::AverageBitRate: return VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
    default: return VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
    }
}

struct Nal {
    const std::uint8_t *data = nullptr;
    std::size_t bytes = 0;
};

Nal findNal(const std::uint8_t *data, std::size_t bytes, unsigned type)
{
    Nal result{};
    std::size_t start = 0, zeros = 0;
    for (std::size_t i = 0; i < bytes; ++i) {
        if (!data[i]) {
            ++zeros;
            continue;
        }
        if (data[i] == 1 && zeros >= 2) {
            if (i - zeros > start && (data[start] & 31u) == type) {
                if (result.data) return {};
                result = {data + start, i - zeros - start};
            }
            start = i + 1;
        }
        zeros = 0;
    }
    if (start < bytes && (data[start] & 31u) == type) {
        if (result.data) return {};
        result = {data + start, bytes - start};
    }
    return result;
}

}

bool VideoCodec::supportsAvcEncode() const
{
    const auto &desc = description;
    const auto &config = options;
    constexpr auto allowed = VideoEncoderCabac | VideoEncoderLowLatency | VideoEncoderBufferSize | VideoEncoderSpeed |
        VideoEncoderMaxBitRate | VideoEncoderFixedQp | VideoEncoderMinQp | VideoEncoderMaxQp;
    if (desc.direction != VideoDirection::Encode || desc.codec != videoFourcc('a', 'v', 'c', '1') ||
        desc.format != DXGI_FORMAT_NV12 || !desc.width || !desc.height || ((desc.width | desc.height) & 1) ||
        desc.width > 4096 || desc.height > 2160 || !desc.frameRateNumerator || !desc.frameRateDenominator ||
        (config.avcProfile != VideoAvcProfile::Main && config.avcProfile != VideoAvcProfile::High) ||
        (config.options & ~allowed) || config.cabac > 1 || config.lowLatency > 1 ||
        ((config.options & VideoEncoderSpeed) && (encodeCaps.maxQualityLevels < 2 ||
            (config.qualityVsSpeed != 0 && config.qualityVsSpeed != 100))) ||
        !h264Caps.maxSliceCount || !h264Caps.maxPPictureL0ReferenceCount ||
        !(encodeCaps.supportedEncodeFeedbackFlags & VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR) ||
        encodeLevel(desc, config) > h264Caps.maxLevelIdc) return false;
    const auto syntax = h264Caps.stdSyntaxFlags;
    constexpr auto required = VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_SET_BIT_KHR |
        VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_UNSET_BIT_KHR | VK_VIDEO_ENCODE_H264_STD_DEBLOCKING_FILTER_DISABLED_BIT_KHR;
    if ((syntax & required) != required ||
        (config.avcProfile == VideoAvcProfile::High && !(syntax & VK_VIDEO_ENCODE_H264_STD_TRANSFORM_8X8_MODE_FLAG_SET_BIT_KHR)))
        return false;
    const auto mode = rateMode(config.rateControl);
    if (mode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR && !(encodeCaps.rateControlModes & mode)) return false;
    const auto validQp = [&](std::uint32_t value) {
        return value <= 51 && int(value) >= h264Caps.minQp && int(value) <= h264Caps.maxQp;
    };
    if (mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR)
        return (config.options & VideoEncoderFixedQp) && validQp(config.fixedQp) &&
            (config.predictedQp == UINT32_MAX || validQp(config.predictedQp)) &&
            !(config.options & (VideoEncoderBufferSize | VideoEncoderMaxBitRate | VideoEncoderMinQp | VideoEncoderMaxQp));
    if (config.options & VideoEncoderFixedQp) return false;
    if (mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR)
        return config.rateControl == VideoRateControl::Default &&
            !(config.options & (VideoEncoderBufferSize | VideoEncoderMaxBitRate | VideoEncoderMinQp | VideoEncoderMaxQp));
    if (!desc.bitRate || desc.bitRate > encodeCaps.maxBitrate || !encodeCaps.maxRateControlLayers ||
        h264Caps.requiresGopRemainingFrames || !std::isfinite(config.initialDelayPercent) ||
        config.initialDelayPercent < 0 || config.initialDelayPercent > 100) return false;
    if (config.options & VideoEncoderBufferSize) {
        const auto duration = std::uint64_t(config.bufferBytes) * 8000 / desc.bitRate;
        if (!duration || duration > UINT32_MAX) return false;
    }
    if (config.rateControl == VideoRateControl::PeakConstrainedVbr) {
        if (!(config.options & VideoEncoderMaxBitRate) || config.maxBitRate < desc.bitRate ||
            config.maxBitRate > encodeCaps.maxBitrate) return false;
    } else if (config.options & VideoEncoderMaxBitRate) return false;
    return (!(config.options & VideoEncoderMinQp) || validQp(config.minQp)) &&
        (!(config.options & VideoEncoderMaxQp) || validQp(config.maxQp)) && config.minQp <= config.maxQp;
}

struct VideoEncoder {
    VkDevice device = VK_NULL_HANDLE;
    VkVideoSessionParametersKHR parameters = VK_NULL_HANDLE;
    VkQueryPool feedback = VK_NULL_HANDLE;
    PFN_vkCreateVideoSessionParametersKHR createParameters = nullptr;
    PFN_vkGetEncodedVideoSessionParametersKHR encodedParameters = nullptr;
    PFN_vkDestroyVideoSessionParametersKHR destroyParameters = nullptr;
    PFN_vkDestroyQueryPool destroyPool = nullptr;
    PFN_vkGetQueryPoolResults results = nullptr;
    PFN_vkCmdResetQueryPool resetQuery = nullptr;
    PFN_vkCmdBeginQuery beginQuery = nullptr;
    PFN_vkCmdEndQuery endQuery = nullptr;
    PFN_vkCmdBeginVideoCodingKHR begin = nullptr;
    PFN_vkCmdControlVideoCodingKHR control = nullptr;
    PFN_vkCmdEndVideoCodingKHR end = nullptr;
    PFN_vkCmdEncodeVideoKHR encode = nullptr;
    std::vector<std::uint8_t> parameterData, output;
    EncodeFrameCommand frame{};
    StdVideoEncodeH264ReferenceInfo reference{};
    std::int32_t slot = 0;
    bool initialized = false;

    ~VideoEncoder()
    {
        if (parameters) destroyParameters(device, parameters, nullptr);
        if (feedback) destroyPool(device, feedback, nullptr);
    }

    HRESULT open(VkDevice logical, PFN_vkGetDeviceProcAddr deviceProc, const VkVideoProfileInfoKHR &profile)
    {
        device = logical;
#define ASB_ENCODE_LOAD(member, name) \
        member = reinterpret_cast<PFN_##name>(deviceProc(device, #name)); \
        if (!(member)) return DXGI_ERROR_UNSUPPORTED
        ASB_ENCODE_LOAD(createParameters, vkCreateVideoSessionParametersKHR);
        ASB_ENCODE_LOAD(encodedParameters, vkGetEncodedVideoSessionParametersKHR);
        ASB_ENCODE_LOAD(destroyParameters, vkDestroyVideoSessionParametersKHR);
        ASB_ENCODE_LOAD(destroyPool, vkDestroyQueryPool);
        ASB_ENCODE_LOAD(results, vkGetQueryPoolResults);
        ASB_ENCODE_LOAD(resetQuery, vkCmdResetQueryPool);
        ASB_ENCODE_LOAD(beginQuery, vkCmdBeginQuery);
        ASB_ENCODE_LOAD(endQuery, vkCmdEndQuery);
        ASB_ENCODE_LOAD(begin, vkCmdBeginVideoCodingKHR);
        ASB_ENCODE_LOAD(control, vkCmdControlVideoCodingKHR);
        ASB_ENCODE_LOAD(end, vkCmdEndVideoCodingKHR);
        ASB_ENCODE_LOAD(encode, vkCmdEncodeVideoKHR);
        PFN_vkCreateQueryPool createPool;
        ASB_ENCODE_LOAD(createPool, vkCreateQueryPool);
#undef ASB_ENCODE_LOAD
        VkQueryPoolVideoEncodeFeedbackCreateInfoKHR query{VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR};
        query.pNext = &profile;
        query.encodeFeedbackFlags = VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR;
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, &query};
        info.queryType = VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR;
        info.queryCount = 1;
        return createPool(device, &info, nullptr, &feedback) == VK_SUCCESS ? S_OK : E_FAIL;
    }

    HRESULT configure(VkVideoSessionKHR session, const VideoCodecDescription &desc,
                      const VideoEncoderConfiguration &config, const EncodeFrameCommand &cmd,
                      const VkVideoEncodeQualityLevelInfoKHR &quality)
    {
        if (parameters && frame.ppsId == cmd.ppsId && frame.frameBits == cmd.frameBits &&
            frame.pocType == cmd.pocType && frame.pocBits == cmd.pocBits) return S_OK;
        StdVideoH264SequenceParameterSet sps{};
        sps.profile_idc = config.avcProfile == VideoAvcProfile::High ?
            STD_VIDEO_H264_PROFILE_IDC_HIGH : STD_VIDEO_H264_PROFILE_IDC_MAIN;
        sps.level_idc = encodeLevel(desc, config);
        sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
        sps.flags.frame_mbs_only_flag = 1;
        sps.flags.direct_8x8_inference_flag = 1;
        sps.max_num_ref_frames = 1;
        sps.log2_max_frame_num_minus4 = static_cast<std::uint8_t>(cmd.frameBits - 4);
        sps.pic_order_cnt_type = static_cast<StdVideoH264PocType>(cmd.pocType);
        if (!cmd.pocType) sps.log2_max_pic_order_cnt_lsb_minus4 = static_cast<std::uint8_t>(cmd.pocBits - 4);
        sps.pic_width_in_mbs_minus1 = (desc.width - 1) / 16;
        sps.pic_height_in_map_units_minus1 = (desc.height - 1) / 16;
        sps.frame_crop_right_offset = (16 * (sps.pic_width_in_mbs_minus1 + 1) - desc.width) / 2;
        sps.frame_crop_bottom_offset = (16 * (sps.pic_height_in_map_units_minus1 + 1) - desc.height) / 2;
        sps.flags.frame_cropping_flag = sps.frame_crop_right_offset || sps.frame_crop_bottom_offset;
        StdVideoH264PictureParameterSet pps{};
        pps.pic_parameter_set_id = static_cast<std::uint8_t>(cmd.ppsId);
        pps.flags.entropy_coding_mode_flag = (cmd.flags & EncodeAvcCabac) != 0;
        pps.flags.transform_8x8_mode_flag = (cmd.flags & EncodeAvcTransform8x8) != 0;
        pps.flags.deblocking_filter_control_present_flag = 1;
        VkVideoEncodeH264SessionParametersAddInfoKHR add{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR};
        add.stdSPSCount = add.stdPPSCount = 1;
        add.pStdSPSs = &sps;
        add.pStdPPSs = &pps;
        VkVideoEncodeH264SessionParametersCreateInfoKHR avc{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR};
        avc.pNext = &quality;
        avc.maxStdSPSCount = avc.maxStdPPSCount = 1;
        avc.pParametersAddInfo = &add;
        VkVideoSessionParametersCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, &avc};
        info.videoSession = session;
        VkVideoSessionParametersKHR next{};
        if (createParameters(device, &info, nullptr, &next) != VK_SUCCESS) return DXGI_ERROR_UNSUPPORTED;
        if (parameters) destroyParameters(device, parameters, nullptr);
        parameters = next;
        VkVideoEncodeH264SessionParametersGetInfoKHR sets{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR};
        sets.writeStdSPS = sets.writeStdPPS = VK_TRUE;
        sets.stdPPSId = cmd.ppsId;
        VkVideoEncodeSessionParametersGetInfoKHR get{VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR, &sets};
        get.videoSessionParameters = parameters;
        std::size_t bytes = 0;
        if (encodedParameters(device, &get, nullptr, &bytes, nullptr) == VK_SUCCESS && bytes) {
            parameterData.resize(bytes);
            if (encodedParameters(device, &get, nullptr, &bytes, parameterData.data()) == VK_SUCCESS) {
                parameterData.resize(bytes);
                if (findNal(parameterData.data(), bytes, 7).data && findNal(parameterData.data(), bytes, 8).data)
                    return S_OK;
            }
        }
        destroyParameters(device, parameters, nullptr);
        parameters = VK_NULL_HANDLE;
        return E_FAIL;
    }
};

HRESULT VideoCodec::encodeAvc(VkCommandBuffer commands, const EncodeFrameCommand &cmd)
{
    constexpr auto allowed = EncodeAvcRetirePrevious | EncodeAvcTransform8x8 | EncodeAvcCabac | EncodeAvcOverrideReferenceCount;
    if (!cmd.bytes || cmd.bytes > 64u * 1024 * 1024 || cmd.keyFrame > 1 || cmd.ppsId > 255 || cmd.idrId > 65535 ||
        cmd.frameBits < 4 || cmd.frameBits > 16 || (cmd.pocType != 2 && (cmd.pocType || cmd.pocBits < 4 || cmd.pocBits > 16)) ||
        (cmd.flags & ~allowed) || bool(cmd.flags & EncodeAvcCabac) != bool(options.cabac) ||
        bool(cmd.flags & EncodeAvcTransform8x8) != (options.avcProfile == VideoAvcProfile::High) ||
        (cmd.keyFrame && (cmd.reference || cmd.referenceSlice || (cmd.flags & (EncodeAvcRetirePrevious | EncodeAvcOverrideReferenceCount)))) ||
        (!cmd.reconstruction && (cmd.reconstructionSlice || (cmd.flags & EncodeAvcRetirePrevious))) ||
        (!cmd.keyFrame && (!encoder || !cmd.reference || cmd.reference != encoder->frame.reconstruction ||
                           cmd.referenceSlice != encoder->frame.reconstructionSlice))) return E_INVALIDARG;
    if (!encoder) {
        auto state = std::make_shared<VideoEncoder>();
        const auto hr = state->open(device, deviceProc, profile);
        if (FAILED(hr)) return hr;
        encoder = std::move(state);
    }
    auto &state = *encoder;
    VkVideoEncodeQualityLevelInfoKHR quality{VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR};
    if ((options.options & VideoEncoderSpeed) && options.qualityVsSpeed)
        quality.qualityLevel = encodeCaps.maxQualityLevels - 1;
    const auto hr = state.configure(session, description, options, cmd, quality);
    if (FAILED(hr)) return hr;
    VkVideoEncodeRateControlInfoKHR rate{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR};
    rate.rateControlMode = rateMode(options.rateControl);
    VkVideoEncodeH264RateControlLayerInfoKHR qpRange{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeRateControlLayerInfoKHR layer{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_LAYER_INFO_KHR};
    if (rate.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR ||
        rate.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) {
        qpRange.useMinQp = (options.options & VideoEncoderMinQp) != 0;
        qpRange.useMaxQp = (options.options & VideoEncoderMaxQp) != 0;
        qpRange.minQp = {int(options.minQp), int(options.minQp), int(options.minQp)};
        qpRange.maxQp = {int(options.maxQp), int(options.maxQp), int(options.maxQp)};
        if (qpRange.useMinQp || qpRange.useMaxQp) layer.pNext = &qpRange;
        layer.averageBitrate = description.bitRate;
        layer.maxBitrate = options.options & VideoEncoderMaxBitRate ? options.maxBitRate : description.bitRate;
        if (options.rateControl == VideoRateControl::AverageBitRate) {
            encodeLevel(description, options, &layer.maxBitrate);
            layer.maxBitrate = std::min(encodeCaps.maxBitrate, layer.maxBitrate);
        }
        layer.frameRateNumerator = description.frameRateNumerator;
        layer.frameRateDenominator = description.frameRateDenominator;
        rate.layerCount = 1;
        rate.pLayers = &layer;
        rate.virtualBufferSizeInMs = options.options & VideoEncoderBufferSize ?
            static_cast<UINT>(std::uint64_t(options.bufferBytes) * 8000 / description.bitRate) : 1000;
        rate.initialVirtualBufferSizeInMs = static_cast<UINT>(rate.virtualBufferSizeInMs * double(options.initialDelayPercent) / 100.0);
    }
    const auto next = cmd.keyFrame ? 0 : 1 - state.slot;
    StdVideoEncodeH264ReferenceListsInfo lists{};
    std::memset(lists.RefPicList0, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList0));
    std::memset(lists.RefPicList1, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList1));
    StdVideoEncodeH264PictureInfo picture{};
    picture.flags.IdrPicFlag = cmd.keyFrame != 0;
    picture.flags.is_reference = cmd.keyFrame || cmd.reconstruction;
    picture.primary_pic_type = cmd.keyFrame ? STD_VIDEO_H264_PICTURE_TYPE_IDR : STD_VIDEO_H264_PICTURE_TYPE_P;
    picture.pic_parameter_set_id = static_cast<std::uint8_t>(cmd.ppsId);
    picture.idr_pic_id = static_cast<std::uint16_t>(cmd.idrId);
    picture.frame_num = cmd.keyFrame ? 0 : cmd.frameNumber & ((1u << cmd.frameBits) - 1);
    picture.PicOrderCnt = static_cast<std::int32_t>(cmd.pictureOrder);
    if (!cmd.keyFrame) {
        lists.RefPicList0[0] = static_cast<std::uint8_t>(state.slot);
        picture.pRefLists = &lists;
    }
    StdVideoEncodeH264ReferenceInfo current{};
    current.primary_pic_type = picture.primary_pic_type;
    current.FrameNum = picture.frame_num;
    current.PicOrderCnt = picture.PicOrderCnt;
    VkVideoEncodeH264DpbSlotInfoKHR reconstructed{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR};
    reconstructed.pStdReferenceInfo = &current;
    VkVideoReferenceSlotInfoKHR setup{VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, &reconstructed, next, &dpb[next]};
    VkVideoEncodeH264DpbSlotInfoKHR previous{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR};
    previous.pStdReferenceInfo = &state.reference;
    VkVideoReferenceSlotInfoKHR slots[] = {
        {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, -1, &dpb[next]},
        {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, &previous, state.slot, &dpb[state.slot]}
    };
    VkVideoBeginCodingInfoKHR begin{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR};
    begin.videoSession = session;
    begin.videoSessionParameters = state.parameters;
    begin.referenceSlotCount = cmd.keyFrame ? 1 : 2;
    begin.pReferenceSlots = slots;
    if (state.initialized) begin.pNext = &rate;
    StdVideoEncodeH264SliceHeader slice{};
    slice.slice_type = cmd.keyFrame ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P;
    VkVideoEncodeH264NaluSliceInfoKHR nalu{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR};
    nalu.pStdSliceHeader = &slice;
    if (rate.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR)
        nalu.constantQp = static_cast<int>(cmd.keyFrame || options.predictedQp == UINT32_MAX ? options.fixedQp : options.predictedQp);
    VkVideoEncodeH264PictureInfoKHR avc{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR};
    avc.naluSliceEntryCount = 1;
    avc.pNaluSliceEntries = &nalu;
    avc.pStdPictureInfo = &picture;
    VkVideoEncodeInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR, &avc};
    info.dstBuffer = bitstream;
    info.dstBufferRange = capacity;
    info.srcPictureResource = input;
    info.pSetupReferenceSlot = &setup;
    if (!cmd.keyFrame) {
        info.referenceSlotCount = 1;
        info.pReferenceSlots = slots + 1;
    }
    state.resetQuery(commands, state.feedback, 0, 1);
    state.begin(commands, &begin);
    if (!state.initialized) {
        VkVideoCodingControlInfoKHR control{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR};
        control.flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR;
        if (rate.rateControlMode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR) {
            control.flags |= VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;
            control.pNext = &rate;
        }
        if (quality.qualityLevel) {
            control.flags |= VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR;
            quality.pNext = control.pNext;
            control.pNext = &quality;
        }
        state.control(commands, &control);
    }
    state.beginQuery(commands, state.feedback, 0, 0);
    state.encode(commands, &info);
    state.endQuery(commands, state.feedback, 0);
    VkVideoEndCodingInfoKHR end{VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR};
    state.end(commands, &end);
    state.frame = cmd;
    state.reference = current;
    state.slot = next;
    return S_OK;
}

HRESULT VideoCodec::finishEncode(std::uint8_t *metadata, std::uint8_t *destination, std::uint64_t bytes)
{
    if (!encoder || !metadata || !destination || !mapped) return E_INVALIDARG;
    auto &state = *encoder;
    state.initialized = true;
    NativeEncodeMetadata result{};
    result.errors = 1;
    struct Feedback {
        std::uint32_t written;
        std::int32_t status;
    } query{};
    const auto status = state.results(device, state.feedback, 0, 1, sizeof(query), &query, sizeof(query),
                                     VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
    if (status != VK_SUCCESS) return status == VK_ERROR_DEVICE_LOST ? DXGI_ERROR_DEVICE_REMOVED : E_FAIL;
    if (query.status > 0 && query.written && query.written <= capacity) {
        const auto sps = findNal(state.parameterData.data(), state.parameterData.size(), 7);
        const auto pps = findNal(state.parameterData.data(), state.parameterData.size(), 8);
        auto slice = findNal(mapped, query.written, state.frame.keyFrame ? 5 : 1);
        if (!(state.frame.flags & EncodeAvcCabac))
            while (slice.bytes && !slice.data[slice.bytes - 1]) --slice.bytes;
        if (slice.data && encodeAvcSlice(state.frame, sps.data, sps.bytes, pps.data, pps.bytes, slice.data, slice.bytes,
                state.output, result.headerBits, result.averageQp) && state.output.size() <= std::min(bytes, state.frame.bytes)) {
            result.errors = 0;
            result.bytes = result.sliceBytes = state.output.size();
            result.subregions = 1;
            if (state.frame.keyFrame) result.intraUnits = ((description.width + 15) / 16) * ((description.height + 15) / 16);
            std::memcpy(destination, state.output.data(), state.output.size());
        }
    }
    if (result.errors) {
        result = {};
        result.errors = 1;
        state.frame.reconstruction = 0;
    }
    std::memcpy(metadata, &result, sizeof(result));
    return S_OK;
}

}
