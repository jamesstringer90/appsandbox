#include "video-codec.h"
#include "video-encode-hevc.h"
#include "video-encode-av1.h"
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

Nal findNal(const std::uint8_t *data, std::size_t bytes, unsigned type, bool hevc = false)
{
    Nal result{};
    const auto matches = [&](std::uint8_t byte) {
        const auto id = hevc ? (byte >> 1) & 63u : byte & 31u;
        return id == type || (hevc && type == 19 && id == 20) || (hevc && type == 1 && !id);
    };
    std::size_t start = 0, zeros = 0;
    for (std::size_t i = 0; i < bytes; ++i) {
        if (!data[i]) {
            ++zeros;
            continue;
        }
        if (data[i] == 1 && zeros >= 2) {
            if (i - zeros > start && matches(data[start])) {
                if (result.data) return {};
                result = {data + start, i - zeros - start};
            }
            start = i + 1;
        }
        zeros = 0;
    }
    if (start < bytes && matches(data[start])) {
        if (result.data) return {};
        result = {data + start, bytes - start};
    }
    return result;
}

bool supportsRateControl(const VideoCodecDescription &desc, const VideoEncoderConfiguration &config,
                         const VkVideoEncodeCapabilitiesKHR &encodeCaps, int minQp, int maxQp, bool requiresRemaining)
{
    constexpr auto allowed = VideoEncoderLowLatency | VideoEncoderBufferSize | VideoEncoderSpeed |
        VideoEncoderMaxBitRate | VideoEncoderFixedQp | VideoEncoderMinQp | VideoEncoderMaxQp;
    if (desc.direction != VideoDirection::Encode || !desc.width || !desc.height || ((desc.width | desc.height) & 1) ||
        desc.width > 4096 || desc.height > 2160 || !desc.frameRateNumerator || !desc.frameRateDenominator ||
        (config.options & ~(allowed | VideoEncoderCabac)) || config.lowLatency > 1 ||
        ((config.options & VideoEncoderSpeed) && (encodeCaps.maxQualityLevels < 2 ||
            (config.qualityVsSpeed != 0 && config.qualityVsSpeed != 100))) ||
        !(encodeCaps.supportedEncodeFeedbackFlags & VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR)) return false;
    const auto mode = rateMode(config.rateControl);
    if (mode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR && !(encodeCaps.rateControlModes & mode)) return false;
    const auto validQp = [&](std::uint32_t value) {
        return value <= (config.av1.enabled ? 255u : 51u) && int(value) >= minQp && int(value) <= maxQp;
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
        requiresRemaining || !std::isfinite(config.initialDelayPercent) ||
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

}

bool VideoCodec::supportsAvcEncode() const
{
    const auto syntax = h264Caps.stdSyntaxFlags;
    constexpr auto required = VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_SET_BIT_KHR |
        VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_UNSET_BIT_KHR | VK_VIDEO_ENCODE_H264_STD_DEBLOCKING_FILTER_DISABLED_BIT_KHR;
    return description.codec == videoFourcc('a', 'v', 'c', '1') && description.format == DXGI_FORMAT_NV12 &&
        (options.avcProfile == VideoAvcProfile::Main || options.avcProfile == VideoAvcProfile::High) &&
        !options.av1.enabled && !options.hevc.minCuLog2 && options.cabac <= 1 && h264Caps.maxSliceCount &&
        h264Caps.maxPPictureL0ReferenceCount && (syntax & required) == required &&
        (options.avcProfile != VideoAvcProfile::High || (syntax & VK_VIDEO_ENCODE_H264_STD_TRANSFORM_8X8_MODE_FLAG_SET_BIT_KHR)) &&
        supportsRateControl(description, options, encodeCaps, h264Caps.minQp, h264Caps.maxQp, h264Caps.requiresGopRemainingFrames != 0) &&
        encodeLevel(description, options) <= h264Caps.maxLevelIdc;
}

bool VideoCodec::supportsHevcEncode() const
{
    constexpr auto transforms = VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_4_BIT_KHR |
        VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_8_BIT_KHR | VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_16_BIT_KHR |
        VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR;
    return description.codec == videoFourcc('h', 'v', 'c', '1') &&
        (description.format == DXGI_FORMAT_NV12 || description.format == DXGI_FORMAT_P010) &&
        options.avcProfile == VideoAvcProfile::Default && !options.cabac && !(options.options & VideoEncoderCabac) &&
        !options.av1.enabled && HevcEncodePicture::supported(options.hevc) && h265Caps.maxSliceSegmentCount &&
        h265Caps.maxSubLayerCount && h265Caps.maxPPictureL0ReferenceCount &&
        (h265Caps.ctbSizes & VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR) &&
        (h265Caps.transformBlockSizes & transforms) == transforms &&
        (h265Caps.stdSyntaxFlags & VK_VIDEO_ENCODE_H265_STD_TRANSFORM_SKIP_ENABLED_FLAG_UNSET_BIT_KHR) &&
        (!(options.hevc.flags & EncodeHevcSao) ||
            (h265Caps.stdSyntaxFlags & VK_VIDEO_ENCODE_H265_STD_SAMPLE_ADAPTIVE_OFFSET_ENABLED_FLAG_SET_BIT_KHR)) &&
        supportsRateControl(description, options, encodeCaps, h265Caps.minQp, h265Caps.maxQp, h265Caps.requiresGopRemainingFrames != 0) &&
        hevcEncodeLevel(description, options) <= static_cast<unsigned>(h265Caps.maxLevelIdc);
}

bool VideoCodec::supportsAv1Encode() const
{
    const auto &av1 = options.av1;
    const auto &codec = encodeAv1Caps;
    const auto &align = codec.codedPictureAlignment;
    return description.codec == videoFourcc('a', 'v', '0', '1') &&
        (description.format == DXGI_FORMAT_NV12 || description.format == DXGI_FORMAT_P010) &&
        options.avcProfile == VideoAvcProfile::Default && !options.hevc.minCuLog2 && !options.cabac &&
        !(options.options & VideoEncoderCabac) && av1.enabled == 1 && !av1.reserved &&
        !(av1.flags & ~EncodeAv1Supported) && (av1.flags & EncodeAv1Required) == EncodeAv1Required &&
        av1.orderHintBits && av1.orderHintBits <= 8 && codec.maxOperatingPoints && codec.maxSingleReferenceCount &&
        (codec.singleReferenceNameMask & 1) && (codec.superblockSizes & VK_VIDEO_ENCODE_AV1_SUPERBLOCK_SIZE_64_BIT_KHR) &&
        (codec.stdSyntaxFlags & VK_VIDEO_ENCODE_AV1_STD_UNIFORM_TILE_SPACING_FLAG_SET_BIT_KHR) &&
        align.width && align.height && !(description.width % align.width) && !(description.height % align.height) &&
        description.width >= codec.minTileSize.width && description.height >= codec.minTileSize.height &&
        description.width <= codec.maxTileSize.width && description.height <= codec.maxTileSize.height &&
        supportsRateControl(description, options, encodeCaps, int(codec.minQIndex), int(codec.maxQIndex), codec.requiresGopRemainingFrames != 0) &&
        av1EncodeLevel(description, options) <= static_cast<unsigned>(codec.maxLevel);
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
    EncodeFrameCommand frame{}, pending{};
    HevcEncodePicture hevc{};
    Av1EncodePicture av1{};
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
                      VkVideoEncodeQualityLevelInfoKHR &quality, std::uint32_t qualityCount)
    {
        const bool preferSpeed = (config.options & VideoEncoderSpeed) && config.qualityVsSpeed;
        quality.qualityLevel = preferSpeed ? qualityCount - 1 : 0;
        if (config.av1.enabled) {
            if (parameters) return S_OK;
            av1.configure(desc, config);
            av1.create.pNext = &quality;
            return install(session, &av1.create, nullptr, false);
        }
        if (parameters && frame.ppsId == cmd.ppsId && frame.frameBits == cmd.frameBits &&
            frame.pocType == cmd.pocType && frame.pocBits == cmd.pocBits) return S_OK;
        if (config.hevc.minCuLog2) {
            if (!hevc.configure(desc, config, cmd)) return E_INVALIDARG;
            hevc.create.pNext = &quality;
            return install(session, &hevc.create, &hevc.get, true);
        }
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
        VkVideoEncodeH264SessionParametersGetInfoKHR sets{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR};
        sets.writeStdSPS = sets.writeStdPPS = VK_TRUE;
        sets.stdPPSId = cmd.ppsId;
        return install(session, &avc, &sets, false);
    }

    HRESULT install(VkVideoSessionKHR session, const void *createInfo, const void *getInfo, bool isHevc)
    {
        VkVideoSessionParametersCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, createInfo};
        info.videoSession = session;
        VkVideoSessionParametersKHR next{};
        if (createParameters(device, &info, nullptr, &next) != VK_SUCCESS) return DXGI_ERROR_UNSUPPORTED;
        if (parameters) destroyParameters(device, parameters, nullptr);
        parameters = next;
        VkVideoEncodeSessionParametersGetInfoKHR get{VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR, getInfo};
        get.videoSessionParameters = parameters;
        std::size_t bytes = 0;
        if (encodedParameters(device, &get, nullptr, &bytes, nullptr) == VK_SUCCESS && bytes) {
            parameterData.resize(bytes);
            if (encodedParameters(device, &get, nullptr, &bytes, parameterData.data()) == VK_SUCCESS) {
                parameterData.resize(bytes);
                if (!getInfo) {
                    if (av1.readSequence(parameterData.data(), bytes)) return S_OK;
                    destroyParameters(device, parameters, nullptr);
                    parameters = VK_NULL_HANDLE;
                    return DXGI_ERROR_UNSUPPORTED;
                }
                const auto sps = findNal(parameterData.data(), bytes, isHevc ? 33 : 7, isHevc);
                const auto pps = findNal(parameterData.data(), bytes, isHevc ? 34 : 8, isHevc);
                if (sps.data && pps.data && (!isHevc || (findNal(parameterData.data(), bytes, 32, true).data &&
                    hevc.readParameters(sps.data, sps.bytes, pps.data, pps.bytes)))) return S_OK;
            }
        }
        destroyParameters(device, parameters, nullptr);
        parameters = VK_NULL_HANDLE;
        return E_FAIL;
    }
};

HRESULT VideoCodec::encodeFrame(VkCommandBuffer commands, const EncodeFrameCommand &cmd)
{
    const bool isAv1 = options.av1.enabled != 0;
    const bool isHevc = options.hevc.minCuLog2 != 0;
    if (!cmd.bytes || cmd.bytes > 64u * 1024 * 1024 || cmd.keyFrame > 1 ||
        (cmd.keyFrame && (cmd.reference || cmd.referenceSlice)) || (!cmd.reconstruction && cmd.reconstructionSlice) ||
        (!cmd.keyFrame && (!encoder || !cmd.reference || cmd.reference != encoder->frame.reconstruction ||
                           cmd.referenceSlice != encoder->frame.reconstructionSlice))) return E_INVALIDARG;
    if (isAv1) {
        if (!Av1EncodePicture::valid(cmd, options.av1)) return E_INVALIDARG;
    } else if (isHevc) {
        if (cmd.frameBits || cmd.frameNumber || cmd.idrId || cmd.flags || cmd.pocType ||
            !HevcEncodePicture::validOrder(cmd, encoder ? encoder->frame.pictureOrder : 0)) return E_INVALIDARG;
    } else {
        constexpr auto allowed = EncodeAvcRetirePrevious | EncodeAvcTransform8x8 | EncodeAvcCabac | EncodeAvcOverrideReferenceCount;
        if (cmd.ppsId > 255 || cmd.idrId > 65535 || cmd.frameBits < 4 || cmd.frameBits > 16 ||
            (cmd.pocType != 2 && (cmd.pocType || cmd.pocBits < 4 || cmd.pocBits > 16)) ||
            (cmd.flags & ~allowed) || bool(cmd.flags & EncodeAvcCabac) != bool(options.cabac) ||
            bool(cmd.flags & EncodeAvcTransform8x8) != (options.avcProfile == VideoAvcProfile::High) ||
            (cmd.keyFrame && (cmd.flags & (EncodeAvcRetirePrevious | EncodeAvcOverrideReferenceCount))) ||
            (!cmd.reconstruction && (cmd.flags & EncodeAvcRetirePrevious))) return E_INVALIDARG;
    }
    if (!encoder) {
        auto state = std::make_shared<VideoEncoder>();
        const auto hr = state->open(device, deviceProc, profile);
        if (FAILED(hr)) return hr;
        encoder = std::move(state);
    }
    auto &state = *encoder;
    VkVideoEncodeQualityLevelInfoKHR quality{VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR};
    const auto hr = state.configure(session, description, options, cmd, quality, encodeCaps.maxQualityLevels);
    if (FAILED(hr)) return hr;
    VkVideoEncodeRateControlInfoKHR rate{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR};
    rate.rateControlMode = rateMode(options.rateControl);
    VkVideoEncodeH264RateControlLayerInfoKHR qpRange{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeH265RateControlLayerInfoKHR hevcRange{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeAV1RateControlLayerInfoKHR av1Range{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeRateControlLayerInfoKHR layer{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_LAYER_INFO_KHR};
    if (rate.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR ||
        rate.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) {
        const auto setRange = [&](auto &range) {
            range.useMinQp = (options.options & VideoEncoderMinQp) != 0;
            range.useMaxQp = (options.options & VideoEncoderMaxQp) != 0;
            range.minQp = {int(options.minQp), int(options.minQp), int(options.minQp)};
            range.maxQp = {int(options.maxQp), int(options.maxQp), int(options.maxQp)};
            layer.pNext = &range;
        };
        if (isAv1) {
            av1Range.useMinQIndex = (options.options & VideoEncoderMinQp) != 0;
            av1Range.useMaxQIndex = (options.options & VideoEncoderMaxQp) != 0;
            av1Range.minQIndex = {options.minQp, options.minQp, options.minQp};
            av1Range.maxQIndex = {options.maxQp, options.maxQp, options.maxQp};
            layer.pNext = &av1Range;
        } else if (isHevc) setRange(hevcRange);
        else setRange(qpRange);
        layer.averageBitrate = description.bitRate;
        layer.maxBitrate = options.options & VideoEncoderMaxBitRate ? options.maxBitRate : description.bitRate;
        if (options.rateControl == VideoRateControl::AverageBitRate) {
            if (isAv1) av1EncodeLevel(description, options, &layer.maxBitrate);
            else if (isHevc) hevcEncodeLevel(description, options, &layer.maxBitrate);
            else encodeLevel(description, options, &layer.maxBitrate);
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
    const int constantQp = rate.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR ?
        static_cast<int>(cmd.keyFrame || options.predictedQp == UINT32_MAX ? options.fixedQp : options.predictedQp) : 0;
    StdVideoEncodeH264ReferenceListsInfo lists{};
    StdVideoEncodeH264ReferenceInfo current{};
    StdVideoEncodeH264PictureInfo picture{};
    StdVideoEncodeH264SliceHeader slice{};
    VkVideoEncodeH264NaluSliceInfoKHR nalu{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR};
    VkVideoEncodeH264PictureInfoKHR avc{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR};
    VkVideoEncodeH264DpbSlotInfoKHR reconstructed{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR};
    VkVideoEncodeH264DpbSlotInfoKHR previous{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR};
    VkVideoEncodeInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR};
    VkVideoReferenceSlotInfoKHR setup{VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, next, &dpb[next]};
    const void *reference;
    if (isAv1) {
        if (!state.av1.prepare(cmd, state.frame, state.slot, static_cast<unsigned>(constantQp))) return E_INVALIDARG;
        info.pNext = &state.av1.picture;
        setup.pNext = &state.av1.current;
        reference = &state.av1.reference;
    } else if (isHevc) {
        if (!state.hevc.prepare(cmd, state.frame, state.slot, constantQp)) return E_INVALIDARG;
        info.pNext = &state.hevc.picture;
        setup.pNext = &state.hevc.current;
        reference = &state.hevc.reference;
    } else {
        std::memset(lists.RefPicList0, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList0));
        std::memset(lists.RefPicList1, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList1));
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
        current.primary_pic_type = picture.primary_pic_type;
        current.FrameNum = picture.frame_num;
        current.PicOrderCnt = picture.PicOrderCnt;
        reconstructed.pStdReferenceInfo = &current;
        slice.slice_type = cmd.keyFrame ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P;
        nalu.pStdSliceHeader = &slice;
        nalu.constantQp = constantQp;
        avc.naluSliceEntryCount = 1;
        avc.pNaluSliceEntries = &nalu;
        avc.pStdPictureInfo = &picture;
        previous.pStdReferenceInfo = &state.reference;
        info.pNext = &avc;
        setup.pNext = &reconstructed;
        reference = &previous;
    }
    VkVideoReferenceSlotInfoKHR referenceSlots[] = {
        {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, -1, &dpb[next]},
        {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, reference, state.slot, &dpb[state.slot]}
    };
    VkVideoBeginCodingInfoKHR begin{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR};
    begin.videoSession = session;
    begin.videoSessionParameters = state.parameters;
    begin.referenceSlotCount = cmd.keyFrame ? 1 : 2;
    begin.pReferenceSlots = referenceSlots;
    if (state.initialized) begin.pNext = &rate;
    info.dstBuffer = bitstream;
    info.dstBufferRange = capacity;
    info.srcPictureResource = input;
    info.pSetupReferenceSlot = &setup;
    if (!cmd.keyFrame) {
        info.referenceSlotCount = 1;
        info.pReferenceSlots = referenceSlots + 1;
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
    state.pending = cmd;
    state.reference = current;
    if (!isAv1 || cmd.refreshFrameFlags) state.slot = next;
    return S_OK;
}

HRESULT VideoCodec::finishEncode(std::uint8_t *metadata, std::uint8_t *destination, std::uint64_t bytes)
{
    if (!encoder || !metadata || !destination || !mapped) return E_INVALIDARG;
    auto &state = *encoder;
    state.initialized = true;
    const bool isAv1 = options.av1.enabled != 0;
    NativeEncodeAv1Metadata extended{};
    auto &result = extended.base;
    result.errors = 1;
    struct Feedback {
        std::uint32_t written;
        std::int32_t status;
    } query{};
    const auto status = state.results(device, state.feedback, 0, 1, sizeof(query), &query, sizeof(query),
                                     VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
    if (status != VK_SUCCESS) return status == VK_ERROR_DEVICE_LOST ? DXGI_ERROR_DEVICE_REMOVED : E_FAIL;
    if (query.status > 0 && query.written && query.written <= capacity) {
        const bool isHevc = options.hevc.minCuLog2 != 0;
        bool valid;
        Av1EncodePicture::Obu tile{};
        if (isAv1) {
            valid = state.av1.extract(mapped, query.written, state.pending, extended, tile);
        } else if (isHevc) {
            const auto slice = findNal(mapped, query.written, state.pending.keyFrame ? 19 : 1, true);
            valid = state.hevc.writeSlice(state.pending, slice.data, slice.bytes, state.output, result);
        } else {
            const auto sps = findNal(state.parameterData.data(), state.parameterData.size(), 7);
            const auto pps = findNal(state.parameterData.data(), state.parameterData.size(), 8);
            auto slice = findNal(mapped, query.written, state.pending.keyFrame ? 5 : 1);
            if (!(state.pending.flags & EncodeAvcCabac))
                while (slice.bytes && !slice.data[slice.bytes - 1]) --slice.bytes;
            valid = slice.data && encodeAvcSlice(state.pending, sps.data, sps.bytes, pps.data, pps.bytes, slice.data, slice.bytes,
                                                state.output, result.headerBits, result.averageQp);
        }
        const auto size = isAv1 ? tile.bytes : state.output.size();
        if (valid && size <= std::min(bytes, state.pending.bytes)) {
            result.errors = 0;
            result.bytes = result.sliceBytes = size;
            result.subregions = 1;
            const auto block = isAv1 ? 64u : isHevc ? 1u << options.hevc.maxCuLog2 : 16u;
            if (state.pending.keyFrame)
                result.intraUnits = ((description.width + block - 1) / block) * ((description.height + block - 1) / block);
            std::memcpy(destination, isAv1 ? tile.data : state.output.data(), size);
        }
    }
    if (result.errors) {
        extended = {};
        result.errors = 1;
        state.frame.reconstruction = 0;
    } else if (!isAv1 || state.pending.refreshFrameFlags) state.frame = state.pending;
    std::memcpy(metadata, &extended, isAv1 ? sizeof(extended) : sizeof(result));
    return S_OK;
}

}
