#include "ddi-video.h"
#include "video-decode-av1.h"
#include "video-decode-avc.h"
#include "video-decode-hevc.h"
#include "video-decode-vp9.h"
#include "video-decode-profiles.h"
#include "video-process.h"
#include "ddi-barriers.h"
#include "ddi-fences.h"
#include "ddi-indirect.h"
#include "ddi-queries.h"
#include "ddi-resources.h"

#include <cstring>
#include <iterator>
#include <type_traits>

namespace asb::ddi {
struct VideoDecoderState { Device *device; GUID profile; };
using VideoDecoder = std::shared_ptr<VideoDecoderState>;

struct VideoDecodeHeapState : VideoHeapState {
    VideoDecodeHeapState(Device *device, VideoCodecDescription description, UINT maxPictures)
        : VideoHeapState(device, description), maxPictures(maxPictures) {}
    const UINT maxPictures;
    VideoDecoder decoder;
};
using VideoDecodeHeap = std::shared_ptr<VideoDecodeHeapState>;

namespace {

struct VideoProcessor {
    Device *device;
    DXGI_FORMAT source, destination;
    D3D12DDI_VIDEO_SIZE_RANGE_0032 sourceRange, destinationRange;
    VideoConversion conversion;
    bool preserveAlpha;
    float background[4];
};

const DecodeProfile *enabledProfile(Device &device, const GUID &id)
{
    const auto mask = decodeProfileMask(device);
    for (UINT i = 0; i != std::size(profiles); ++i)
        if ((mask & (1u << i)) && profiles[i].guid == id) return profiles + i;
    return nullptr;
}

const DecodeProfile *decodeConfiguration(Device &device, const D3D12DDI_VIDEO_DECODE_CONFIGURATION_0020 &config)
{
    return config.BitstreamEncryption == noEncryption &&
        config.InterlaceType == D3D12DDI_VIDEO_CODED_INTERLACE_TYPE_0020_NONE ?
        enabledProfile(device, config.DecodeProfile) : nullptr;
}

template<class T> T *capsData(const D3D12DDIARG_VIDEO_GETCAPS_0020 &args)
{
    return args.DataSize == sizeof(T) ? static_cast<T *>(args.pData) : nullptr;
}

using video::sameRate;
using video::processDimensions;
using video::processFormats;
using video::processRgb;

bool processRanges(const D3D12DDI_VIDEO_SIZE_RANGE_0032 &source, const D3D12DDI_VIDEO_SIZE_RANGE_0032 &destination)
{
    return processDimensions(source.MinWidth, source.MinHeight) && processDimensions(source.MaxWidth, source.MaxHeight) &&
        processDimensions(destination.MinWidth, destination.MinHeight) && processDimensions(destination.MaxWidth, destination.MaxHeight) &&
        source.MinWidth <= source.MaxWidth && source.MinHeight <= source.MaxHeight &&
        destination.MinWidth <= destination.MaxWidth && destination.MinHeight <= destination.MaxHeight &&
        source.MinWidth <= destination.MaxWidth && source.MinHeight <= destination.MaxHeight &&
        destination.MinWidth <= source.MaxWidth && destination.MinHeight <= source.MaxHeight;
}

bool supportedProcessor(Device &device, UINT node, const D3D12DDI_VIDEO_PROCESS_OUTPUT_STREAM_DESC_0032 &output,
    const D3D12DDI_VIDEO_PROCESSOR_INPUT_STREAM_DESC_0043 *input, UINT count, bool protectedSession)
{
    if (node > 1 || !input || count != 1 || protectedSession || !decodeProfileMask(device)) return false;
    const video::VideoFormat source{input->Format, input->ColorSpace}, destination{output.Format, output.ColorSpace};
    const bool rgb = processRgb(device.nativeVideoFeatures & VideoCodecRgbProcessing, source, destination) != VideoConversion::None;
    const auto &src = input->SourceSizeRange, &dst = input->DestinationSizeRange;
    const bool dimensions = rgb ? src.MinWidth && src.MinHeight && dst.MinWidth && dst.MinHeight &&
        src.MinWidth <= src.MaxWidth && src.MinHeight <= src.MaxHeight &&
        dst.MinWidth <= dst.MaxWidth && dst.MinHeight <= dst.MaxHeight &&
        src.MaxWidth <= 8192 && src.MaxHeight <= 8192 && dst.MaxWidth <= 8192 && dst.MaxHeight <= 8192 :
        processRanges(src, dst);
    return (rgb || processFormats(source, destination, device.nativeVideoFeatures & VideoCodecYuv420Processing)) && dimensions && sameRate(input->FrameRate, output.FrameRate) &&
        input->StereoFormat == D3D12DDI_VIDEO_FRAME_STEREO_FORMAT_0020_MONO && !output.EnableStereo &&
        input->DeinterlaceMode == D3D12DDI_VIDEO_PROCESS_DEINTERLACE_FLAG_0020_NONE && !input->EnableOrientation &&
        !input->EnableAutoProcessing && !input->FilterFlags && !input->EnableAlphaBlending && !input->LumaKey.Enable &&
        !input->NumPastFrames && !input->NumFutureFrames &&
        (output.AlphaFillMode == D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_OPAQUE || (rgb &&
            (output.AlphaFillMode == D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_BACKGROUND ||
             output.AlphaFillMode == D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_DESTINATION ||
             (output.AlphaFillMode == D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_SOURCE_STREAM &&
                !output.AlphaFillModeSourceStreamIndex))));
}

constexpr auto avcEncoder = D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264;
constexpr auto hevcEncoder = D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC;
constexpr auto hevcMain = D3D12DDI_VIDEO_ENCODER_PROFILE_HEVC_0080_MAIN;
constexpr auto hevcMain10 = D3D12DDI_VIDEO_ENCODER_PROFILE_HEVC_0080_MAIN10;
constexpr auto hevcMaxLevel = D3D12DDI_VIDEO_ENCODER_LEVELS_HEVC_0080_52;
constexpr auto av1Encoder = D3D12DDI_VIDEO_ENCODER_CODEC_0095_AV1;
constexpr auto av1Main = D3D12DDI_VIDEO_ENCODER_AV1_PROFILE_0095_MAIN;
constexpr auto av1MaxLevel = D3D12DDI_VIDEO_ENCODER_AV1_LEVELS_0095_5_2;
constexpr auto av1Layout = D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_0095_UNIFORM_GRID_PARTITION;
static_assert(avcEncoder == 0 && hevcEncoder == 1 && av1Encoder == 2);
constexpr auto avcMain = D3D12DDI_VIDEO_ENCODER_PROFILE_H264_0080_MAIN;
constexpr auto avcHigh = D3D12DDI_VIDEO_ENCODER_PROFILE_H264_0080_HIGH;
constexpr auto avcMaxLevel = D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080_52;
static_assert(avcLevels[D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080_1b].idc == 9 && avcLevels[avcMaxLevel].idc == 52);

bool supportsEncoder(Device &device, const VideoCodecDescription &description, const VideoEncoderConfiguration &options,
    VideoEncoderLimits *limits = nullptr)
{
    std::lock_guard<std::mutex> lock(device.encodeCapsMutex);
    if (!limits && !std::memcmp(&device.supportedEncodeDescription, &description, sizeof(description)) &&
        !std::memcmp(&device.supportedEncodeOptions, &options, sizeof(options))) return true;
    bool supported = false;
    if (FAILED(device.transport.queryVideoCodec(description, supported, encoderFeatures(description),
        nullptr, &options, static_cast<UINT>(options.wireBytes()), nullptr, limits)) || !supported) return false;
    device.supportedEncodeDescription = description;
    device.supportedEncodeOptions = options;
    return true;
}

UINT encodeProfileMask(Device &device, D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec)
{
    if (codec != avcEncoder && codec != hevcEncoder && codec != av1Encoder) return 0;
    if (codec == av1Encoder && device.interfaceVersion < D3D12DDI_SUPPORTED_0095) return 0;
    auto &caps = device.encoders[codec];
    std::call_once(caps.once, [&] {
        if (device.interfaceVersion < D3D12DDI_SUPPORTED_0094) return;
        const auto probe = [&](D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 profile, UINT index, DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN) {
            VideoCodecDescription description{};
            VideoEncoderConfiguration options{};
            auto limits = caps.limits;
            if (!encoderDescription(codec, profile, format, description, options)) return;
            if (codec == hevcEncoder) {
                if (supportsEncoder(device, description, options, &limits)) caps.saoProfiles |= 1u << index;
                options.hevc.flags = EncodeHevcAmp;
                if (supportsEncoder(device, description, options, &limits)) caps.noSaoProfiles |= 1u << index;
                if (caps.saoProfiles & (1u << index)) options.hevc.flags |= EncodeHevcSao;
                else if (!(caps.noSaoProfiles & (1u << index))) return;
            } else if (!supportsEncoder(device, description, options, &limits)) return;
            auto &range = caps.limits;
            range.minWidth = std::max(range.minWidth, limits.minWidth);
            range.minHeight = std::max(range.minHeight, limits.minHeight);
            range.maxWidth = std::min(range.maxWidth, limits.maxWidth);
            range.maxHeight = std::min(range.maxHeight, limits.maxHeight);
            caps.profiles |= 1u << index;
            options.options |= VideoEncoderSpeed;
            if (!supportsEncoder(device, description, options)) return;
            options.qualityVsSpeed = 100;
            if (supportsEncoder(device, description, options)) caps.speedProfiles |= 1u << index;
        };
        if (codec == av1Encoder) {
            auto profile = av1Main;
            D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 desc{};
            desc.DataSize = sizeof(profile);
            desc.pAV1Profile = &profile;
            probe(desc, 0, DXGI_FORMAT_NV12);
            probe(desc, 1, DXGI_FORMAT_P010);
        } else if (codec == hevcEncoder) {
            for (auto profile : {hevcMain, hevcMain10}) {
                D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 desc{};
                desc.DataSize = sizeof(profile);
                desc.pHEVCProfile = &profile;
                probe(desc, profile);
            }
        } else {
            for (auto profile : {avcMain, avcHigh}) probe({sizeof(profile), {&profile}}, profile);
        }
    });
    return caps.profiles;
}

bool anyEncoder(Device &device)
{
    return encodeProfileMask(device, avcEncoder) || encodeProfileMask(device, hevcEncoder) || encodeProfileMask(device, av1Encoder);
}

UINT profileBit(D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec, const D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 &profile,
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN)
{
    if (codec == av1Encoder) return format == DXGI_FORMAT_P010 ? 2u : format == DXGI_FORMAT_NV12 ? 1u : 3u;
    return 1u << (codec == hevcEncoder ? UINT(*profile.pHEVCProfile) : UINT(*profile.pH264Profile));
}

bool encoderLevel(D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec, D3D12DDI_VIDEO_ENCODER_LEVEL_SETTING_0080_2 level, UINT value)
{
    if (codec == av1Encoder) {
        if (level.DataSize != sizeof(*level.pAV1LevelSetting) || !level.pAV1LevelSetting) return false;
        *level.pAV1LevelSetting = {static_cast<D3D12DDI_VIDEO_ENCODER_AV1_LEVELS_0095>(value),
            D3D12DDI_VIDEO_ENCODER_AV1_TIER_0095_MAIN};
    } else if (codec == hevcEncoder) {
        if (level.DataSize != sizeof(*level.pHEVCLevelSetting) || !level.pHEVCLevelSetting) return false;
        *level.pHEVCLevelSetting = {static_cast<D3D12DDI_VIDEO_ENCODER_LEVELS_HEVC_0080>(value),
            D3D12DDI_VIDEO_ENCODER_TIER_HEVC_0080_MAIN};
    } else {
        if (level.DataSize != sizeof(*level.pH264LevelSetting) || !level.pH264LevelSetting) return false;
        *level.pH264LevelSetting = static_cast<D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080>(value);
    }
    return true;
}

bool suggestEncoderLevel(const VideoCodecDescription &description, const VideoEncoderConfiguration &options,
    UINT references, D3D12DDI_VIDEO_ENCODER_LEVEL_SETTING_0080_2 level)
{
    if (options.av1.enabled) {
        const auto index = av1EncodeLevel(description, options);
        return index <= av1MaxLevel && encoderLevel(av1Encoder, level, index);
    }
    if (options.hevc.minCuLog2) {
        const auto index = hevcEncodeLevel(description, options);
        return index <= hevcMaxLevel && encoderLevel(hevcEncoder, level, index);
    }
    const auto width = (description.width + 15) / 16, height = (description.height + 15) / 16;
    const auto maxReferences = avcLevels[avcMaxLevel].dpb / (width * height);
    const auto scale = options.avcProfile == VideoAvcProfile::High ? 1250u : 1000u;
    const auto bitRate = options.maxBitRate ? options.maxBitRate : description.bitRate;
    const auto cpb = std::uint64_t(options.bufferBytes) * 8;
    for (UINT i = 0; i <= avcMaxLevel; ++i) {
        const auto &limit = avcLevels[i];
        if (bitRate <= limit.maxBitRate * scale && cpb <= limit.maxCpb * scale &&
            limit.supports(description, width, height, references < maxReferences ? references : maxReferences)) {
            return encoderLevel(avcEncoder, level, i);
        }
    }
    return false;
}

bool encoderResolution(Device &device, D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec,
    const D3D12DDI_VIDEO_ENCODER_PICTURE_RESOLUTION_DESC_0080 &size)
{
    if (!encodeProfileMask(device, codec)) return false;
    const auto &range = device.encoders[codec].limits;
    return size.Width >= range.minWidth && size.Height >= range.minHeight &&
        size.Width <= range.maxWidth && size.Height <= range.maxHeight && !((size.Width | size.Height) & (codec == av1Encoder ? 7u : 1u));
}

template<class T> HRESULT encoderSupport(Device &device, T *data)
{
    if (!data || data->NodeIndex || !data->ResolutionsListCount || !data->pResolutionList ||
        !data->pResolutionDependentSupport) return E_INVALIDARG;
    data->SupportFlags = D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_NONE;
    auto &errors = data->ValidationFlags;
    errors = D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_NONE;
    if (!encodeProfileMask(device, data->Codec)) {
        errors = D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_CODEC_NOT_SUPPORTED;
        return S_OK;
    }
    auto &suggested = data->SuggestedProfile;
    const auto &gop = data->CodecGopSequence;
    const bool hevc = data->Codec == hevcEncoder;
    const bool av1 = data->Codec == av1Encoder;
    auto &caps = device.encoders[data->Codec];
    if (!encoderLevel(data->Codec, data->SuggestedLevel, 0)) return E_INVALIDARG;
    bool validGop;
    if (av1) {
        const auto *group = gop.pAV1SequenceStructure;
        if (suggested.DataSize != sizeof(*suggested.pAV1Profile) || !suggested.pAV1Profile ||
            !group || gop.DataSize != sizeof(*group)) return E_INVALIDARG;
        validGop = group->InterFramePeriod <= 1 && data->MaxReferenceFramesInDPB <= 8;
    } else if (hevc) {
        const auto *group = gop.pHEVCGroupOfPictures;
        if (suggested.DataSize != sizeof(*suggested.pHEVCProfile) || !suggested.pHEVCProfile ||
            !group || gop.DataSize != sizeof(*group)) return E_INVALIDARG;
        validGop = group->PPicturePeriod <= 1 && group->log2_max_pic_order_cnt_lsb_minus4 <= 12 &&
            data->MaxReferenceFramesInDPB <= 15;
    } else {
        const auto *group = gop.pH264GroupOfPictures;
        if (suggested.DataSize != sizeof(*suggested.pH264Profile) || !suggested.pH264Profile ||
            !group || gop.DataSize != sizeof(*group)) return E_INVALIDARG;
        validGop = group->PPicturePeriod <= 1 && data->MaxReferenceFramesInDPB <= 16 &&
            (group->pic_order_cnt_type == 0 || group->pic_order_cnt_type == 2) &&
            group->log2_max_frame_num_minus4 <= 12 && group->log2_max_pic_order_cnt_lsb_minus4 <= 12;
    }
    if (!validGop)
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_GOP_STRUCTURE_NOT_SUPPORTED;
    if (data->IntraRefresh != D3D12DDI_VIDEO_ENCODER_INTRA_REFRESH_MODE_NONE_0080)
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_INTRA_REFRESH_MODE_NOT_SUPPORTED;
    bool validLayout = data->SubregionFrameEncoding == D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_0080_FULL_FRAME;
    if (av1 && data->SubregionFrameEncoding == av1Layout) {
        validLayout = true;
        if constexpr (std::is_same_v<T, D3D12DDICAPS_VIDEO_ENCODER_SUPPORT1_DATA_0096>)
            validLayout = singleAv1Tile(data->SubregionFrameEncodingData);
    }
    if (!validLayout) errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_SUBREGION_LAYOUT_MODE_NOT_SUPPORTED;
    if (data->ResolutionsListCount != 1 || !encoderResolution(device, data->Codec, data->pResolutionList[0]))
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_RESOLUTION_NOT_SUPPORTED_IN_LIST;
    const auto &config = data->CodecConfiguration;
    if (av1) {
        *suggested.pAV1Profile = av1Main;
    } else if (hevc) {
        *suggested.pHEVCProfile = data->InputFormat == DXGI_FORMAT_P010 ? hevcMain10 : hevcMain;
    } else {
        const bool high = config.DataSize == sizeof(*config.pH264Config) && config.pH264Config &&
            (config.pH264Config->ConfigurationFlags & D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_USE_ADAPTIVE_8x8_TRANSFORM_0080);
        *suggested.pH264Profile = high || !(caps.profiles & (1u << avcMain)) ? avcHigh : avcMain;
    }
    const auto bit = profileBit(data->Codec, suggested, data->InputFormat);
    VideoCodecDescription description{};
    VideoEncoderConfiguration options{};
    if (data->InputFormat == DXGI_FORMAT_UNKNOWN ||
        !encoderDescription(data->Codec, suggested, data->InputFormat, description, options))
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_INPUT_FORMAT_NOT_SUPPORTED;
    description.width = data->pResolutionList[0].Width;
    description.height = data->pResolutionList[0].Height;
    if (!(caps.profiles & bit) || !encoderConfiguration(data->Codec, config, options) ||
        (hevc && !((options.hevc.flags & EncodeHevcSao ? caps.saoProfiles : caps.noSaoProfiles) & bit)))
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_CODEC_CONFIGURATION_NOT_SUPPORTED;
    if (data->RateControl.Mode != D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CBR &&
        data->RateControl.Mode != D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_VBR &&
        data->RateControl.Mode != D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CQP)
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_RATE_CONTROL_MODE_NOT_SUPPORTED;
    else if (!encoderRateControl(data->RateControl, description, options) ||
        (!errors && (!suggestEncoderLevel(description, options, data->MaxReferenceFramesInDPB, data->SuggestedLevel) ||
            !supportsEncoder(device, description, options))))
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_RATE_CONTROL_CONFIGURATION_NOT_SUPPORTED;
    if (!errors) {
        data->SupportFlags = D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_GENERAL_SUPPORT_OK |
            D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_SEQUENCE_GOP_RECONFIGURATION_AVAILABLE;
        if constexpr (std::is_same_v<T, D3D12DDICAPS_VIDEO_ENCODER_SUPPORT1_DATA_0096>) {
            data->SupportFlags |= D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0096_RATE_CONTROL_EXTENSION1_SUPPORT;
            if (caps.speedProfiles & bit) {
                data->MaxQualityVsSpeed = 1;
                data->SupportFlags |= D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0096_RATE_CONTROL_QUALITY_VS_SPEED_AVAILABLE;
            }
        }
        if (options.options & VideoEncoderBufferSize)
            data->SupportFlags |= D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_RATE_CONTROL_VBV_SIZE_CONFIG_AVAILABLE;
        if (options.options & (VideoEncoderMinQp | VideoEncoderMaxQp))
            data->SupportFlags |= D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_RATE_CONTROL_ADJUSTABLE_QP_RANGE_AVAILABLE;
        const UINT block = av1 ? 64u : hevc ? 1u << options.hevc.maxCuLog2 : 16u;
        data->pResolutionDependentSupport[0] = {1, 0, block, block};
    }
    return S_OK;
}

HRESULT encoderCaps(Device &device, const D3D12DDIARG_VIDEO_GETCAPS_0020 &args)
{
    switch (args.Type) {
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_CODEC: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_CODEC_DATA_0080>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = encodeProfileMask(device, data->Codec) != 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_PROFILE_LEVEL: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_PROFILE_LEVEL_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = supportsEncoderProfile(device, data->Codec, data->Profile);
        const UINT maximum = data->Codec == av1Encoder ? UINT(av1MaxLevel) : data->Codec == hevcEncoder ? UINT(hevcMaxLevel) : UINT(avcMaxLevel);
        if (data->IsSupported && (!encoderLevel(data->Codec, data->MinSupportedLevel, 0) ||
            !encoderLevel(data->Codec, data->MaxSupportedLevel, maximum))) return E_INVALIDARG;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_OUTPUT_RESOLUTION_RATIOS_COUNT: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_OUTPUT_RESOLUTION_RATIOS_COUNT_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->ResolutionRatiosCount = 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_OUTPUT_RESOLUTION: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_OUTPUT_RESOLUTION_DATA_0080_2>(args);
        if (!data || data->NodeIndex || data->ResolutionRatiosCount) return E_INVALIDARG;
        data->IsSupported = encodeProfileMask(device, data->Codec) != 0;
        if (!data->IsSupported) return S_OK;
        const auto &range = device.encoders[data->Codec].limits;
        data->MinResolutionSupported = {range.minWidth, range.minHeight};
        data->MaxResolutionSupported = {range.maxWidth, range.maxHeight};
        data->ResolutionWidthMultipleRequirement = data->ResolutionHeightMultipleRequirement = data->Codec == av1Encoder ? 8 : 2;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_INPUT_FORMAT: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_INPUT_FORMAT_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = data->Format != DXGI_FORMAT_UNKNOWN &&
            supportsEncoderProfile(device, data->Codec, data->Profile, data->Format);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_RATE_CONTROL_MODE: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_RATE_CONTROL_MODE_DATA_0080>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = FALSE;
        const auto mask = encodeProfileMask(device, data->Codec);
        if (!mask) return S_OK;
        auto avc = (mask & (1u << avcMain)) ? avcMain : avcHigh;
        auto hevc = (mask & (1u << hevcMain)) ? hevcMain : hevcMain10;
        auto av1 = av1Main;
        D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 profile{sizeof(avc), {&avc}};
        if (data->Codec == hevcEncoder) profile.pHEVCProfile = &hevc;
        if (data->Codec == av1Encoder) profile.pAV1Profile = &av1;
        VideoCodecDescription description{};
        VideoEncoderConfiguration options{};
        const auto format = data->Codec == av1Encoder && !(mask & 1u) ? DXGI_FORMAT_P010 : DXGI_FORMAT_UNKNOWN;
        if (!encoderDescription(data->Codec, profile, format, description, options)) return S_OK;
        if (data->Codec == hevcEncoder && !(device.encoders[hevcEncoder].saoProfiles & profileBit(hevcEncoder, profile)))
            options.hevc.flags = EncodeHevcAmp;
        switch (data->RateControlMode) {
        case D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CBR:
            options.rateControl = VideoRateControl::ConstantBitRate;
            break;
        case D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_VBR:
            options.rateControl = VideoRateControl::PeakConstrainedVbr;
            options.options |= VideoEncoderMaxBitRate;
            options.maxBitRate = description.bitRate * 2;
            break;
        case D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CQP:
            description.bitRate = 0;
            options.rateControl = VideoRateControl::Quality;
            options.options |= VideoEncoderFixedQp;
            options.fixedQp = 25;
            break;
        default: return S_OK;
        }
        data->IsSupported = supportsEncoder(device, description, options);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_INTRA_REFRESH_MODE: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_INTRA_REFRESH_MODE_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = data->IntraRefreshMode == D3D12DDI_VIDEO_ENCODER_INTRA_REFRESH_MODE_NONE_0080 &&
            supportsEncoderProfile(device, data->Codec, data->Profile);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_FRAME_SUBREGION_LAYOUT_MODE: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = (data->SubregionMode == D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_0080_FULL_FRAME ||
            (data->Codec == av1Encoder && data->SubregionMode == av1Layout)) &&
            supportsEncoderProfile(device, data->Codec, data->Profile);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0095_ENCODER_FRAME_SUBREGION_LAYOUT_CONFIG: {
        auto *data = capsData<D3D12DDI_FEATURE_DATA_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_CONFIG_0095>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = FALSE;
        if (data->Codec != av1Encoder || !supportsEncoderProfile(device, data->Codec, data->Profile)) return S_OK;
        const auto *level = data->Level.pAV1LevelSetting;
        auto *layout = data->CodecSupport.pAV1Support;
        if (!layout || data->CodecSupport.DataSize != sizeof(*layout) || !level || data->Level.DataSize != sizeof(*level))
            return E_INVALIDARG;
        auto &flags = layout->ValidationFlags;
        flags = D3D12DDI_VIDEO_ENCODER_AV1_FRAME_SUBREGION_LAYOUT_CONFIG_VALIDATION_0095_FLAG_NONE;
        layout->MinTileRows = layout->MaxTileRows = layout->MinTileCols = layout->MaxTileCols = 1;
        layout->MinTileWidth = layout->MinTileArea = 1;
        layout->MaxTileWidth = 4096 / 64;
        layout->MaxTileArea = layout->MaxTileWidth * (2304 / 64);
        layout->TileSizeBytesMinus1 = 3;
        if (layout->Use128SuperBlocks || data->SubregionMode != av1Layout ||
            !encoderResolution(device, data->Codec, data->FrameResolution))
            flags |= D3D12DDI_VIDEO_ENCODER_AV1_FRAME_SUBREGION_LAYOUT_CONFIG_VALIDATION_0095_FLAG_HARDWARE_CONSTRAINT;
        if (layout->TilesConfiguration.ContextUpdateTileId || level->Tier || UINT(level->Level) > av1MaxLevel)
            flags |= D3D12DDI_VIDEO_ENCODER_AV1_FRAME_SUBREGION_LAYOUT_CONFIG_VALIDATION_0095_FLAG_CODEC_CONSTRAINT;
        if (layout->TilesConfiguration.RowCount != 1)
            flags |= D3D12DDI_VIDEO_ENCODER_AV1_FRAME_SUBREGION_LAYOUT_CONFIG_VALIDATION_0095_FLAG_ROWS_COUNT;
        if (layout->TilesConfiguration.ColCount != 1)
            flags |= D3D12DDI_VIDEO_ENCODER_AV1_FRAME_SUBREGION_LAYOUT_CONFIG_VALIDATION_0095_FLAG_COLS_COUNT;
        data->IsSupported = !flags;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_HEAP_SIZE: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_HEAP_SIZE_DATA_0080_2>(args);
        if (!data || data->HeapDesc.NodeMask > 1) return E_INVALIDARG;
        VideoCodecDescription description{};
        VideoEncoderConfiguration options{};
        std::uint64_t bytes = 0;
        bool supported = false;
        const auto status = queryEncoderHeap(device, data->HeapDesc, description, options, supported, &bytes);
        data->IsSupported = supported && bytes;
        data->MemoryPoolL0Size = bytes;
        data->MemoryPoolL1Size = 0;
        return status;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_CODEC_CONFIGURATION_SUPPORT: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_DATA_0083_0>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = supportsEncoderProfile(device, data->Codec, data->Profile);
        if (!data->IsSupported) return S_OK;
        auto &limits = data->CodecSupportLimits;
        if (data->Codec == av1Encoder) {
            if (limits.DataSize != sizeof(*limits.pAV1Support) || !limits.pAV1Support) return E_INVALIDARG;
            auto &support = *limits.pAV1Support;
            support = {};
            support.SupportedFeatureFlags = static_cast<D3D12DDI_VIDEO_ENCODER_AV1_FEATURE_0095_FLAGS>(EncodeAv1Supported);
            support.RequiredFeatureFlags = static_cast<D3D12DDI_VIDEO_ENCODER_AV1_FEATURE_0095_FLAGS>(EncodeAv1Required);
            support.SupportedInterpolationFilters = D3D12DDI_VIDEO_ENCODER_AV1_INTERPOLATION_FILTERS_0095_FLAG_SWITCHABLE;
            support.SupportedSegmentationModes = D3D12DDI_VIDEO_ENCODER_AV1_SEGMENTATION_MODE_0095_FLAG_DISABLED;
            for (auto &modes : support.SupportedTxModes)
                modes = D3D12DDI_VIDEO_ENCODER_AV1_TX_MODE_0095_FLAG_SELECT;
            support.PostEncodeValuesFlags = static_cast<D3D12DDI_VIDEO_ENCODER_AV1_POST_ENCODE_VALUES_0095_FLAGS>(
                D3D12DDI_VIDEO_ENCODER_AV1_POST_ENCODE_VALUES_0095_FLAG_QUANTIZATION |
                D3D12DDI_VIDEO_ENCODER_AV1_POST_ENCODE_VALUES_0095_FLAG_QUANTIZATION_DELTA |
                D3D12DDI_VIDEO_ENCODER_AV1_POST_ENCODE_VALUES_0095_FLAG_LOOP_FILTER |
                D3D12DDI_VIDEO_ENCODER_AV1_POST_ENCODE_VALUES_0095_FLAG_LOOP_FILTER_DELTA |
                D3D12DDI_VIDEO_ENCODER_AV1_POST_ENCODE_VALUES_0095_FLAG_CDEF_DATA |
                D3D12DDI_VIDEO_ENCODER_AV1_POST_ENCODE_VALUES_0095_FLAG_PRIMARY_REF_FRAME |
                D3D12DDI_VIDEO_ENCODER_AV1_POST_ENCODE_VALUES_0095_FLAG_REFERENCE_INDICES);
            support.MaxTemporalLayers = support.MaxSpatialLayers = 1;
            return S_OK;
        }
        if (data->Codec == hevcEncoder) {
            if (limits.DataSize != sizeof(*limits.pHEVCSupport) || !limits.pHEVCSupport) return E_INVALIDARG;
            auto &support = *limits.pHEVCSupport;
            support = {};
            support.SupportFlags = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_0083_0_ASYMETRIC_MOTION_PARTITION_SUPPORT |
                D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_0083_0_ASYMETRIC_MOTION_PARTITION_REQUIRED;
            if (device.encoders[hevcEncoder].saoProfiles & profileBit(data->Codec, data->Profile))
                support.SupportFlags |= D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_0083_0_SAO_FILTER_SUPPORT;
            support.MinLumaCodingUnitSize = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_8x8;
            support.MaxLumaCodingUnitSize = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_32x32;
            support.MinLumaTransformUnitSize = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_0082_0_4x4;
            support.MaxLumaTransformUnitSize = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_0082_0_32x32;
            support.max_transform_hierarchy_depth_inter = support.max_transform_hierarchy_depth_intra = 3;
            return S_OK;
        }
        if (limits.DataSize != sizeof(*limits.pH264Support) || !limits.pH264Support) return E_INVALIDARG;
        *limits.pH264Support = {D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_H264_FLAG_0080_CABAC_ENCODING_SUPPORT,
            D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_SLICES_DEBLOCKING_MODE_0082_0_FLAG_0_ALL_LUMA_CHROMA_SLICE_BLOCK_EDGES_ALWAYS_FILTERED};
        if (*data->Profile.pH264Profile == avcHigh)
            limits.pH264Support->SupportFlags |= D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_H264_FLAG_0080_ADAPTIVE_8x8_TRANSFORM_ENCODING_SUPPORT;
        if (device.enabledVideoVersion >= D3D12DDI_FEATURE_VERSION_VIDEO_0099_0)
            limits.pH264Support->SupportFlags |= D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_H264_FLAG_0099_0_NUM_REF_IDX_ACTIVE_OVERRIDE_FLAG_SLICE_SUPPORT;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_CODEC_PICTURE_CONTROL_SUPPORT: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_CODEC_PICTURE_CONTROL_SUPPORT_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = supportsEncoderProfile(device, data->Codec, data->Profile);
        if (!data->IsSupported) return S_OK;
        auto &limits = data->PictureSupport;
        if (data->Codec == av1Encoder) {
            if (limits.DataSize != sizeof(*limits.pAV1Support) || !limits.pAV1Support) return E_INVALIDARG;
            auto &support = *limits.pAV1Support;
            if (support.PredictionMode != D3D12DDI_VIDEO_ENCODER_AV1_COMP_PREDICTION_TYPE_0095_SINGLE_REFERENCE) {
                data->IsSupported = FALSE;
                return S_OK;
            }
            support = {};
            support.MaxUniqueReferencesPerFrame = 1;
            support.SupportedFrameTypes = static_cast<D3D12DDI_VIDEO_ENCODER_AV1_FRAME_TYPE_0095_FLAGS>(
                D3D12DDI_VIDEO_ENCODER_AV1_FRAME_TYPE_0095_FLAG_KEY_FRAME |
                D3D12DDI_VIDEO_ENCODER_AV1_FRAME_TYPE_0095_FLAG_INTER_FRAME);
            return S_OK;
        }
        if (data->Codec == hevcEncoder) {
            if (limits.DataSize != sizeof(*limits.pHEVCSupport) || !limits.pHEVCSupport) return E_INVALIDARG;
            *limits.pHEVCSupport = {1, 0, 0, 0, 1};
            return S_OK;
        }
        if (limits.DataSize != sizeof(*limits.pH264Support) || !limits.pH264Support) return E_INVALIDARG;
        *limits.pH264Support = {1, 0, 0, 0, 1};
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_SUPPORT:
        return encoderSupport(device, capsData<D3D12DDICAPS_VIDEO_ENCODER_SUPPORT_DATA_0083_0>(args));
    case D3D12DDICAPS_TYPE_VIDEO_0096_ENCODER_SUPPORT1: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_SUPPORT1_DATA_0096>(args);
        if (!data) return E_INVALIDARG;
        data->MaxQualityVsSpeed = 0;
        return encoderSupport(device, data);
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_RESOURCE_REQUIREMENTS: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_RESOURCE_REQUIREMENTS_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = encoderResolution(device, data->Codec, data->PictureTargetResolution) &&
            data->InputFormat != DXGI_FORMAT_UNKNOWN && supportsEncoderProfile(device, data->Codec, data->Profile, data->InputFormat);
        data->CompressedBitstreamBufferAccessAlignment = 1;
        data->EncoderMetadataBufferAccessAlignment = 8;
        data->MaxEncoderOutputMetadataBufferSize = encoderMetadataBytes(data->Codec == av1Encoder);
        return S_OK;
    }
    default: return E_NOTIMPL;
    }
}

HRESULT APIENTRY getVideoCaps(D3D12DDI_HDEVICE handle, const D3D12DDIARG_VIDEO_GETCAPS_0020 *args)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !args || !args->pData) return E_INVALIDARG;
    traceDdi("GetVideoCaps", args->Type, args->DataSize);
    switch (args->Type) {
    case D3D12DDICAPS_TYPE_VIDEO_0053_FEATURE_AREA_SUPPORT: {
        auto *data = capsData<D3D12DDI_VIDEO_FEATURE_AREA_SUPPORT_DATA_0053>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->VideoDecodeSupport = decodeProfileMask(*device) != 0;
        data->VideoProcessSupport = data->VideoDecodeSupport;
        data->VideoEncodeSupport = anyEncoder(*device);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0098_ARCHITECTURE: {
        auto *data = capsData<D3D12DDICAPS_TYPE_VIDEO_ARCHITECTURE_DATA_0098>(*args);
        if (!data) return E_INVALIDARG;
        data->IOCoherent = TRUE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_PROFILE_COUNT: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_PROFILE_COUNT_DATA_0032>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->ProfileCount = 0;
        for (auto mask = decodeProfileMask(*device); mask; mask >>= 1) data->ProfileCount += mask & 1;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_PROFILES: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_PROFILES_DATA_0020>(*args);
        if (!data || data->NodeIndex || !data->pProfiles || !data->ProfileCount) return E_INVALIDARG;
        const auto mask = decodeProfileMask(*device);
        if (!mask) return DXGI_ERROR_UNSUPPORTED;
        UINT entry = 0;
        for (UINT i = 0; i != std::size(profiles); ++i) {
            if (!(mask & (1u << i))) continue;
            if (entry == data->ProfileCount) return E_INVALIDARG;
            data->pProfiles[entry++] = profiles[i].guid;
        }
        return entry == data->ProfileCount ? S_OK : E_INVALIDARG;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_FORMAT_COUNT: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_FORMAT_COUNT_DATA_0032>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        const auto *profile = decodeConfiguration(*device, data->Configuration);
        data->FormatCount = !profile ? 0u : profile->alternate == DXGI_FORMAT_UNKNOWN ? 1u : 2u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_FORMATS: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_FORMATS_DATA_0020>(*args);
        if (!data || data->NodeIndex || !data->pOutputFormats) return E_INVALIDARG;
        const auto *profile = decodeConfiguration(*device, data->Configuration);
        if (!profile) return DXGI_ERROR_UNSUPPORTED;
        const bool alternate = profile->alternate != DXGI_FORMAT_UNKNOWN;
        if (data->FormatCount != (alternate ? 2u : 1u)) return E_INVALIDARG;
        data->pOutputFormats[0] = profile->format;
        if (alternate) data->pOutputFormats[1] = profile->alternate;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_SUPPORT: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_SUPPORT_DATA_0020>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        const auto *profile = decodeConfiguration(*device, data->Configuration);
        const bool available = profile && profileFormat(*profile, data->DecodeFormat) &&
            supports(device->transport, *profile, data->Width, data->Height, data->FrameRate, data->BitRate, 0, data->DecodeFormat);
        data->SupportFlags = available ? D3D12DDI_VIDEO_DECODE_SUPPORT_FLAG_0020_SUPPORTED : D3D12DDI_VIDEO_DECODE_SUPPORT_FLAG_0020_NONE;
        data->ConfigurationFlags = D3D12DDI_VIDEO_DECODE_CONFIGURATION_FLAG_0020_NONE;
        if (available && profile->mode == VideoPacketMode::DxvaAv1)
            data->ConfigurationFlags = D3D12DDI_VIDEO_DECODE_CONFIGURATION_FLAG_0020_POST_PROCESSING_SUPPORTED;
        data->DecodeTier = !available ? D3D12DDI_VIDEO_DECODE_TIER_0020_NOT_SUPPORTED :
            profile->mode == VideoPacketMode::DxvaAvc || profile->mode == VideoPacketMode::DxvaVp9 ||
            profile->mode == VideoPacketMode::DxvaAv1 ||
            (profile->mode == VideoPacketMode::DxvaHevc && device->nativeHevcExtendedReferences) ?
                D3D12DDI_VIDEO_DECODE_TIER_0020_2 : D3D12DDI_VIDEO_DECODE_TIER_0020_1;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_BITSTREAM_ENCRYPTION_SCHEME_COUNT: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_SCHEME_COUNT_DATA_0032>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->BitstreamEncryptionSchemeCount = enabledProfile(*device, data->DecodeProfile) ? 1u : 0u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_BITSTREAM_ENCRYPTION_SCHEMES: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_SCHEMES_DATA_0020>(*args);
        if (!data || data->NodeIndex || !data->pEncryptionSchemes || data->EncryptionSchemeCount != 1) return E_INVALIDARG;
        if (!enabledProfile(*device, data->DecodeProfile)) return DXGI_ERROR_UNSUPPORTED;
        data->pEncryptionSchemes[0] = noEncryption;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_CONVERSION_SUPPORT: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_CONVERSION_SUPPORT_DATA_0032>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->SupportFlags = D3D12DDI_VIDEO_DECODE_CONVERSION_SUPPORT_FLAG_0020_NONE;
        data->ScaleSupport = {};
        const auto *profile = decodeConfiguration(*device, data->Configuration);
        const auto &sample = data->DecodeSample;
        if (profile &&
            sample.Format.Format == data->OutputFormat.Format && sample.Format.ColorSpace == data->OutputFormat.ColorSpace &&
            supports(device->transport, *profile, sample.Width, sample.Height, data->FrameRate, data->BitRate, 0, sample.Format.Format)) {
            data->SupportFlags = D3D12DDI_VIDEO_DECODE_CONVERSION_SUPPORT_FLAG_0020_SUPPORTED;
            data->ScaleSupport.OutputSizeRange = {sample.Width, sample.Height, sample.Width, sample.Height};
        }
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0072_DECODE_PROTECTED_RESOURCES: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_PROTECTED_RESOURCES_DATA_0072>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->SupportFlags = D3D12DDI_VIDEO_PROTECTED_RESOURCE_SUPPORT_FLAG_0072_NONE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0072_PROCESS_PROTECTED_RESOURCES: {
        auto *data = capsData<D3D12DDI_VIDEO_PROCESS_PROTECTED_RESOURCES_DATA_0072>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->SupportFlags = D3D12DDI_VIDEO_PROTECTED_RESOURCE_SUPPORT_FLAG_0072_NONE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0072_MOTION_ESTIMATOR_PROTECTED_RESOURCES: {
        auto *data = capsData<D3D12DDI_VIDEO_MOTION_ESTIMATOR_PROTECTED_RESOURCES_DATA_0072>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->SupportFlags = D3D12DDI_VIDEO_PROTECTED_RESOURCE_SUPPORT_FLAG_0072_NONE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_MAX_INPUT_STREAMS: {
        auto *data = capsData<D3D12DDI_VIDEO_PROCESS_MAX_INPUT_STREAMS_DATA_0020>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->MaxInputStreams = decodeProfileMask(*device) ? 1u : 0u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_SUPPORT: {
        auto *data = capsData<D3D12DDI_VIDEO_PROCESS_SUPPORT_DATA_0032>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        const auto width = data->InputSample.Width, height = data->InputSample.Height;
        const bool native = decodeProfileMask(*device) != 0;
        const bool rgb = native && processRgb(device->nativeVideoFeatures & VideoCodecRgbProcessing, {data->InputSample.Format.Format, data->InputSample.Format.ColorSpace},
            {data->OutputFormat.Format, data->OutputFormat.ColorSpace}) != VideoConversion::None;
        const bool available = native && processDimensions(width, height) &&
            data->InputFieldType == D3D12DDI_VIDEO_FIELD_TYPE_0020_NONE &&
            data->InputStereoFormat == D3D12DDI_VIDEO_FRAME_STEREO_FORMAT_0020_MONO &&
            data->OutputStereoFormat == D3D12DDI_VIDEO_FRAME_STEREO_FORMAT_0020_MONO &&
            sameRate(data->InputFrameRate, data->OutputFrameRate) &&
            (rgb || processFormats({data->InputSample.Format.Format, data->InputSample.Format.ColorSpace},
                {data->OutputFormat.Format, data->OutputFormat.ColorSpace}, device->nativeVideoFeatures & VideoCodecYuv420Processing));
        data->SupportFlags = available ? D3D12DDI_VIDEO_PROCESS_SUPPORT_FLAG_0022_SUPPORTED :
            D3D12DDI_VIDEO_PROCESS_SUPPORT_FLAG_0022_NONE;
        data->ScaleSupport = {};
        if (available) {
            data->ScaleSupport.OutputSizeRange = rgb ? D3D12DDI_VIDEO_SIZE_RANGE_0032{8192, 8192, 1, 1} :
                D3D12DDI_VIDEO_SIZE_RANGE_0032{width, height, width, height};
            if (!rgb) data->ScaleSupport.Flags = D3D12DDI_VIDEO_SCALE_SUPPORT_FLAG_0022_EVEN_DIMENSIONS_ONLY;
        }
        data->FeatureSupport = rgb && available ? D3D12DDI_VIDEO_PROCESS_FEATURE_SUPPORT_FLAG_0020_ALPHA_FILL :
            D3D12DDI_VIDEO_PROCESS_FEATURE_SUPPORT_FLAG_0022_NONE;
        data->DeinterlaceSupport = D3D12DDI_VIDEO_PROCESS_DEINTERLACE_FLAG_0020_NONE;
        data->AutoProcessingSupport = {};
        data->FilterSupport = D3D12DDI_VIDEO_PROCESS_FILTER_FLAG_0020_NONE;
        std::memset(data->FilterRangeSupport, 0, sizeof data->FilterRangeSupport);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_REFERENCE_INFO: {
        auto *data = capsData<D3D12DDI_VIDEO_PROCESS_REFERENCE_INFO_DATA_0020>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->PastFrames = data->FutureFrames = 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_PROCESSOR_SIZE: {
        auto *data = capsData<D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0072>(*args);
        if (!data) return E_INVALIDARG;
        if (!supportedProcessor(*device, data->NodeMask, data->OutputStream, data->pInputStreams,
            data->NumInputStreams, data->Protected != FALSE)) return DXGI_ERROR_UNSUPPORTED;
        data->MemoryPoolL0Size = data->MemoryPoolL1Size = 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0040_DECODE_HISTOGRAM: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_HISTOGRAM_DATA_0041>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->Components = D3D12DDI_VIDEO_DECODE_HISTOGRAM_COMPONENT_FLAG_0041_NONE;
        data->BinCount = data->CounterBitDepth = 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0063_EXTENSION_COMMAND_COUNT: {
        auto *data = capsData<D3D12DDI_VIDEO_EXTENSION_COMMAND_COUNT_DATA_0063>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->CommandCount = 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0063_EXTENSION_COMMANDS: {
        const auto *data = capsData<D3D12DDI_VIDEO_EXTENSION_COMMANDS_DATA_0063>(*args);
        return data && !data->NodeIndex && !data->CommandCount ? S_OK : E_INVALIDARG;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODER_HEAP_SIZE: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0072>(*args);
        if (!data || data->NodeMask > 1) return E_INVALIDARG;
        const auto *profile = decodeConfiguration(*device, data->Configuration);
        if (data->Protected || !profile || !profileFormat(*profile, data->Format) ||
            !supports(device->transport, *profile, data->DecodeWidth, data->DecodeHeight, data->FrameRate, data->BitRate, 0, data->Format))
            return DXGI_ERROR_UNSUPPORTED;
        data->MemoryPoolL0Size = 0;
        data->MemoryPoolL1Size = 0;
        return S_OK;
    }
    default:
        return encoderCaps(*device, *args);
    }
}

SIZE_T APIENTRY decoderSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_VIDEO_DECODER_0072 *)
{
    return sizeof(VideoDecoder);
}

HRESULT APIENTRY createDecoder(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_VIDEO_DECODER_0072 *args,
    D3D12DDI_HVIDEODECODER_0020 output)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!output.pDrvPrivate || !device || !args || args->NodeMask > 1) return E_INVALIDARG;
    const auto *profile = decodeConfiguration(*device, args->Configuration);
    if (!profile || args->hDrvProtectedResourceSession.pDrvPrivate) return DXGI_ERROR_UNSUPPORTED;
    try {
        ::new (output.pDrvPrivate) VideoDecoder(std::make_shared<VideoDecoderState>(VideoDecoderState{device, profile->guid}));
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

void APIENTRY destroyDecoder(D3D12DDI_HDEVICE, D3D12DDI_HVIDEODECODER_0020 handle)
{
    if (handle.pDrvPrivate) static_cast<VideoDecoder *>(handle.pDrvPrivate)->~VideoDecoder();
}

SIZE_T APIENTRY decoderHeapSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_VIDEO_DECODER_HEAP_0072 *)
{
    return sizeof(VideoDecodeHeap);
}

HRESULT APIENTRY createDecoderHeap(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_VIDEO_DECODER_HEAP_0072 *args,
    D3D12DDI_HVIDEODECODERHEAP_0032 output)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!output.pDrvPrivate || !device || !args || args->NodeMask > 1) return E_INVALIDARG;
    const auto *profile = decodeConfiguration(*device, args->Configuration);
    if (!profile || args->hDrvProtectedResourceSession.pDrvPrivate || !profileFormat(*profile, args->Format) ||
        !supports(device->transport, *profile, args->DecodeWidth, args->DecodeHeight, args->FrameRate, args->BitRate, 0, args->Format))
        return DXGI_ERROR_UNSUPPORTED;
    const auto codec = codecDescription(*profile, args->Format, args->DecodeWidth, args->DecodeHeight, args->FrameRate, args->BitRate);
    const auto maxPictures = args->MaxDecodePictureBufferCount ? (std::min)(args->MaxDecodePictureBufferCount, profile->maxPictures) : profile->maxPictures;
    try {
        ::new (output.pDrvPrivate) VideoDecodeHeap(std::make_shared<VideoDecodeHeapState>(device, codec, maxPictures));
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

void APIENTRY destroyDecoderHeap(D3D12DDI_HDEVICE, D3D12DDI_HVIDEODECODERHEAP_0032 handle)
{
    if (handle.pDrvPrivate) static_cast<VideoDecodeHeap *>(handle.pDrvPrivate)->~VideoDecodeHeap();
}

SIZE_T APIENTRY processorSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0072 *)
{
    return sizeof(VideoProcessor);
}

HRESULT APIENTRY createProcessor(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0072 *args,
    D3D12DDI_HVIDEOPROCESSOR_0020 output)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !args || !output.pDrvPrivate) return E_INVALIDARG;
    if (!supportedProcessor(*device, args->NodeMask, args->OutputStream, args->pInputStreams, args->NumInputStreams,
        args->hDrvProtectedResourceSession.pDrvPrivate != nullptr)) return DXGI_ERROR_UNSUPPORTED;
    const auto &in = *args->pInputStreams;
    const auto &out = args->OutputStream;
    auto conversion = processRgb(device->nativeVideoFeatures & VideoCodecRgbProcessing, {in.Format, in.ColorSpace}, {out.Format, out.ColorSpace});
    if (conversion == VideoConversion::None && in.Format != out.Format)
        conversion = VideoConversion::Yuv420;
    ::new (output.pDrvPrivate) VideoProcessor{device, in.Format, out.Format, in.SourceSizeRange, in.DestinationSizeRange,
        conversion, out.AlphaFillMode == D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_DESTINATION,
        {out.BackgroundColor[0], out.BackgroundColor[1], out.BackgroundColor[2],
            out.AlphaFillMode == D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_BACKGROUND ? out.BackgroundColor[3] : 1.0f}};
    return S_OK;
}

void APIENTRY destroyProcessor(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOPROCESSOR_0020 handle)
{
    if (auto *processor = static_cast<VideoProcessor *>(handle.pDrvPrivate)) processor->~VideoProcessor();
}

void APIENTRY processFrame(D3D12DDI_HCOMMANDLIST handle, D3D12DDI_HVIDEOPROCESSOR_0020 processorHandle,
    const D3D12DDIARG_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS_0032 *output,
    const D3D12DDIARG_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS_0043 *input, UINT count)
{
    auto *list = static_cast<CommandList *>(handle.pDrvPrivate);
    if (!list) return;
    const auto *processor = static_cast<const VideoProcessor *>(processorHandle.pDrvPrivate);
    if (!processor || processor->device != list->device || !output || !input || count != 1)
        return list->error(E_INVALIDARG);
    const auto &in = input->InputStream[0];
    const auto &out = output->OutputStream[0];
    const auto *source = static_cast<const Resource *>(in.hDrvInputTexture.pDrvPrivate);
    const auto *destination = static_cast<const Resource *>(out.hDrvTexture2D.pDrvPrivate);
    auto valid = [&](const Resource *resource, UINT subresource, DXGI_FORMAT format) {
        return resource && resource->device == list->device && resource->identity && !resource->sparseTotalTiles &&
            resource->description.dimension == D3D12DDI_RT_TEXTURE2D && resource->description.format == UINT(format) &&
            resource->description.sampleCount == 1 && resource->description.mipLevels == 1 &&
            subresource < resource->description.depthOrArraySize;
    };
    if (!valid(source, in.Subresource, processor->source) || !valid(destination, out.Subresource, processor->destination) ||
        (source == destination && in.Subresource == out.Subresource) ||
        in.ReferenceInfo.NumPastFrames || in.ReferenceInfo.NumFutureFrames || input->InputStream[1].hDrvInputTexture.pDrvPrivate ||
        output->OutputStream[1].hDrvTexture2D.pDrvPrivate || input->AlphaBlending.Enable ||
        input->FieldType != D3D12DDI_VIDEO_FIELD_TYPE_0020_NONE ||
        input->Transform.Orientation != D3D12DDI_VIDEO_PROCESS_ORIENTATION_0020_DEFAULT)
        return list->error(DXGI_ERROR_UNSUPPORTED);
    const auto &src = input->Transform.SourceRectangle;
    const auto &dst = input->Transform.DestinationRectangle;
    const auto &target = output->TargetRectangle;
    if (!video::validProcessRects(source->description, destination->description, src, dst, target))
        return list->error(DXGI_ERROR_UNSUPPORTED);
    const auto inRange = [](const RECT &rect, const D3D12DDI_VIDEO_SIZE_RANGE_0032 &r) {
        const auto width = UINT(rect.right - rect.left), height = UINT(rect.bottom - rect.top);
        return width >= r.MinWidth && width <= r.MaxWidth && height >= r.MinHeight && height <= r.MaxHeight;
    };
    if (!inRange(src, processor->sourceRange) || !inRange(dst, processor->destinationRange))
        return list->error(DXGI_ERROR_UNSUPPORTED);
    if ((processor->conversion == VideoConversion::None || processor->conversion == VideoConversion::Yuv420) &&
        (((src.left | src.top | src.right | src.bottom | dst.left | dst.top | dst.right | dst.bottom) & 1) ||
        !video::processCopyFits(src, dst, target)))
        return list->error(DXGI_ERROR_UNSUPPORTED);
    if (processor->conversion != VideoConversion::None) {
        list->record([&](CommandStream &stream) {
            video::recordProcess(stream, source->identity, destination->identity, in.Subresource, out.Subresource,
                processor->conversion, processor->preserveAlpha, src, dst, target, processor->background);
        });
        return;
    }
    for (UINT plane = 0; plane < 2; ++plane) {
        const D3D12_BOX box{UINT(src.left) >> plane, UINT(src.top) >> plane, 0, UINT(src.right) >> plane,
            UINT(src.bottom) >> plane, 1};
        recordSurfaceCopy(*list, *source, in.Subresource + plane * source->description.depthOrArraySize,
            *destination, out.Subresource + plane * destination->description.depthOrArraySize,
            UINT(dst.left) >> plane, UINT(dst.top) >> plane, &box);
    }
}

void APIENTRY setProtectedSession(D3D12DDI_HCOMMANDLIST handle, D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session)
{
    if (session.pDrvPrivate)
        if (auto *list = static_cast<CommandList *>(handle.pDrvPrivate)) list->error(DXGI_ERROR_UNSUPPORTED);
}

bool validSurface(const Resource *resource, const VideoDecodeHeapState &heap, UINT subresource)
{
    return resource && resource->device == heap.device && resource->identity && resource->description.dimension == D3D12DDI_RT_TEXTURE2D &&
        resource->description.format == heap.description.format &&
        resource->description.width >= heap.description.width && resource->description.height >= heap.description.height &&
        resource->description.mipLevels == 1 && resource->description.sampleCount == 1 &&
        subresource < resource->description.depthOrArraySize && !resource->sparseTotalTiles;
}

template<class Reference, std::size_t N>
bool resolveDecodeReferences(const D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 &input,
    const VideoDecodeHeapState &heap, const Resource &output, UINT outputSlice,
    const std::array<std::uint8_t, N> &indices, std::array<Reference, N> &references, std::size_t count = N)
{
    const auto &refs = input.ReferenceFrames;
    if (refs.NumTexture2Ds > 128 || count > N) return false;
    for (std::size_t i = 0; i < count; ++i) {
        const auto index = indices[i];
        if (index == 0xff) continue;
        if (index >= refs.NumTexture2Ds || !refs.hDrvTexture2Ds) return false;
        const auto *reference = static_cast<const Resource *>(refs.hDrvTexture2Ds[index].pDrvPrivate);
        const auto slice = refs.pSubresources ? refs.pSubresources[index] : 0u;
        if (!validSurface(reference, heap, slice) ||
            (reference == &output && slice == outputSlice) ||
            (refs.hDrvVideoDecoderHeaps && refs.hDrvVideoDecoderHeaps[index].pDrvPrivate &&
                refs.hDrvVideoDecoderHeaps[index].pDrvPrivate != input.hDrvVideoDecoderHeap.pDrvPrivate))
            return false;
        references[i].texture = reference->identity;
        references[i].slice = slice;
    }
    return true;
}

ObjectId ensureVideoSession(CommandList &list, const VideoDecoder &decoder, const VideoDecodeHeap &heap, VideoPacketMode mode)
{
    std::lock_guard<std::mutex> lock(heap->mutex);
    if (heap->decoder && heap->decoder != decoder) {
        list.error(DXGI_ERROR_UNSUPPORTED);
        return 0;
    }
    if (!heap->session) {
        const auto opened = list.device->transport.openVideoCodec(heap->description, nullptr, 0, heap->session, nullptr, mode);
        if (FAILED(opened)) {
            list.error(opened);
            return 0;
        }
        heap->decoder = decoder;
    }
    if (list.videoHeaps.empty() || list.videoHeaps.back() != heap) list.videoHeaps.push_back(heap);
    return heap->session;
}

struct DecodeArgument { const void *data; UINT bytes; };

void decodeAv1(CommandList &list, const VideoDecoder &decoder, const VideoDecodeHeap &heap, const Resource &source,
    const Resource &destination, const D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 &input,
    const D3D12DDI_VIDEO_DECODE_OUTPUT_STREAM_ARGUMENTS_0041_1 &output, const DecodeArgument &params, const DecodeArgument &slices)
try {
    const auto &compressed = input.CompressedBitstream;
    Av1DecodeFrame frame;
    const auto status = frame.prepare(heap->description, params.data, params.bytes, slices.data, slices.bytes, compressed.Size);
    if (FAILED(status)) return list.error(status);
    const Resource *referenceOutput = &destination;
    UINT referenceSlice = output.OutputSubresource;
    ObjectId grainOutput = 0;
    UINT grainSlice = 0;
    if (output.ConversionArguments.Enable) {
        const auto &conversion = output.ConversionArguments;
        referenceOutput = static_cast<const Resource *>(conversion.hDrvReferenceTexture2D.pDrvPrivate);
        referenceSlice = conversion.ReferenceSubresource;
        if (!validSurface(referenceOutput, *heap, referenceSlice) || !frame.applyGrain ||
            (referenceOutput == &destination && referenceSlice == output.OutputSubresource) ||
            conversion.OutputWidth != frame.picture.width || conversion.OutputHeight != frame.picture.height ||
            conversion.OutputColorSpace != conversion.DecodeColorSpace) return list.error(DXGI_ERROR_UNSUPPORTED);
        grainOutput = destination.identity;
        grainSlice = output.OutputSubresource;
    }
    std::array<DxvaVp9Reference, 8> references{};
    if (!resolveDecodeReferences(input, *heap, *referenceOutput, referenceSlice, frame.referenceIndices, references))
        return list.error(E_INVALIDARG);
    list.record([&](CommandStream &stream) {
        const auto session = ensureVideoSession(list, decoder, heap, VideoPacketMode::DxvaAv1);
        if (!session) return;
        frame.record(stream, session, source.identity, compressed.Offset, compressed.Size, referenceOutput->identity,
            referenceSlice, grainOutput, grainSlice, references);
    });
} catch (const std::bad_alloc &) { list.error(E_OUTOFMEMORY); }

void decodeHevc(CommandList &list, const VideoDecoder &decoder, const VideoDecodeHeap &heap, const Resource &source,
    const Resource &destination, const D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 &input,
    UINT outputSubresource, const DecodeArgument &params, const DecodeArgument &matrix, const DecodeArgument &slices)
{
    const auto &compressed = input.CompressedBitstream;
    HevcDecodeFrame frame;
    const auto status = frame.prepare(heap->description, heap->maxPictures, list.device->nativeHevcExtendedReferences,
        params.data, params.bytes, matrix.data, matrix.bytes, slices.data, slices.bytes, compressed.Size);
    if (FAILED(status)) return list.error(status);
    if (!resolveDecodeReferences(input, *heap, destination, outputSubresource,
            frame.referenceIndices, frame.references, frame.referenceCount))
        return list.error(E_INVALIDARG);
    list.record([&](CommandStream &stream) {
        const auto session = ensureVideoSession(list, decoder, heap, VideoPacketMode::DxvaHevc);
        if (session) frame.record(stream, session, source.identity, compressed.Offset, compressed.Size,
            destination.identity, outputSubresource);
    });
}

void APIENTRY decodeFrame(D3D12DDI_HCOMMANDLIST handle, D3D12DDI_HVIDEODECODER_0020 decoderHandle,
    const D3D12DDI_VIDEO_DECODE_OUTPUT_STREAM_ARGUMENTS_0041_1 *output,
    const D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 *input)
{
    auto *list = static_cast<CommandList *>(handle.pDrvPrivate);
    if (!list) return;
    if (!decoderHandle.pDrvPrivate || !input || !output || !input->hDrvVideoDecoderHeap.pDrvPrivate)
        return list->error(E_INVALIDARG);
    const auto &decoder = *static_cast<const VideoDecoder *>(decoderHandle.pDrvPrivate);
    const auto &heap = *static_cast<const VideoDecodeHeap *>(input->hDrvVideoDecoderHeap.pDrvPrivate);
    if (!decoder || !heap || decoder->device != list->device || heap->device != list->device)
        return list->error(E_INVALIDARG);
    const auto *profile = enabledProfile(*list->device, decoder->profile);
    if (!profile || profile->codec != heap->description.codec || !profileFormat(*profile, static_cast<DXGI_FORMAT>(heap->description.format)))
        return list->error(E_INVALIDARG);
    const bool avc = profile->mode == VideoPacketMode::DxvaAvc;
    const bool hevc = profile->mode == VideoPacketMode::DxvaHevc;
    const bool av1 = profile->mode == VideoPacketMode::DxvaAv1;
    if (hevc ? (input->NumFrameArguments < 2 || input->NumFrameArguments > 3) :
        input->NumFrameArguments != (avc ? 3u : 2u)) return list->error(E_INVALIDARG);
    if (input->DecryptionParameters.hDrvCryptoSessionPolicy.pDrvPrivate ||
        input->DecryptionParameters.IVSize || input->DecryptionParameters.SubSampleMappingCount)
        return list->error(DXGI_ERROR_UNSUPPORTED);
    for (const auto &histogram : output->Histograms)
        if (histogram.hDrvBuffer.pDrvPrivate) return list->error(DXGI_ERROR_UNSUPPORTED);

    const auto &compressed = input->CompressedBitstream;
    const auto *source = static_cast<const Resource *>(compressed.hDrvBuffer.pDrvPrivate);
    const auto *destination = static_cast<const Resource *>(output->hDrvOutputTexture2D.pDrvPrivate);
    if (!source || source->device != list->device || !source->identity || source->description.dimension != D3D12DDI_RT_BUFFER ||
        !compressed.Size || compressed.Size > maxBitstreamBytes || compressed.Offset > source->bytes ||
        compressed.Size > source->bytes - compressed.Offset || !validSurface(destination, *heap, output->OutputSubresource))
        return list->error(E_INVALIDARG);

    DecodeArgument arguments[3]{};
    for (UINT i = 0; i < input->NumFrameArguments; ++i) {
        const auto &arg = input->FrameArguments[i];
        const auto type = static_cast<UINT>(arg.Type);
        if (type >= std::size(arguments) || arguments[type].data || !arg.pData) return list->error(E_INVALIDARG);
        arguments[type] = {arg.pData, arg.Size};
    }
    const auto &params = arguments[D3D12DDI_VIDEO_DECODE_PARAMETER_TYPE_0020_PICTURE_PARAMETERS];
    const auto &matrix = arguments[D3D12DDI_VIDEO_DECODE_PARAMETER_TYPE_0020_INVERSE_QUANTIZATION_MATRIX];
    const auto &slices = arguments[D3D12DDI_VIDEO_DECODE_PARAMETER_TYPE_0020_SLICE_CONTROL];
    if (av1)
        return decodeAv1(*list, decoder, heap, *source, *destination, *input, *output, params, slices);

    const Resource *decodeOutput = destination;
    UINT decodeSlice = output->OutputSubresource;
    const auto &conversion = output->ConversionArguments;
    if (conversion.Enable) {
        if (conversion.DecodeColorSpace != conversion.OutputColorSpace ||
            (conversion.OutputWidth && conversion.OutputWidth != heap->description.width) ||
            (conversion.OutputHeight && conversion.OutputHeight != heap->description.height))
            return list->error(DXGI_ERROR_UNSUPPORTED);
        if (conversion.hDrvReferenceTexture2D.pDrvPrivate) {
            decodeOutput = static_cast<const Resource *>(conversion.hDrvReferenceTexture2D.pDrvPrivate);
            decodeSlice = conversion.ReferenceSubresource;
            if (!validSurface(decodeOutput, *heap, decodeSlice) ||
                (decodeOutput == destination && decodeSlice == output->OutputSubresource))
                return list->error(E_INVALIDARG);
        }
    }
    const auto copyDisplayOutput = [&] {
        if (decodeOutput == destination && decodeSlice == output->OutputSubresource) return;
        list->record([&](CommandStream &stream) {
            const auto format = heap->description.format;
            const auto planes = planarVideoPlanes(format);
            for (UINT plane = 0; plane < planes; ++plane) {
                auto &packet = stream.reserveCommand<CopyTextureCommand>(CommandOpcode::CopyTextureRegion);
                packet.source = {decodeOutput->identity, UINT64(decodeSlice) + UINT64(plane) * decodeOutput->description.depthOrArraySize,
                    D3D12DDI_RL_SELECT_SUBRESOURCE, format};
                packet.destination = {destination->identity, UINT64(output->OutputSubresource) + UINT64(plane) * destination->description.depthOrArraySize,
                    D3D12DDI_RL_SELECT_SUBRESOURCE, format};
                const UINT divisor = plane ? 2u : 1u;
                packet.hasBox = TRUE;
                packet.box = {0, 0, 0, heap->description.width / divisor, heap->description.height / divisor, 1};
            }
        });
    };
    if (hevc) {
        decodeHevc(*list, decoder, heap, *source, *decodeOutput, *input, decodeSlice, params, matrix, slices);
        return copyDisplayOutput();
    }
    if (avc) {
        AvcDecodeFrame frame;
        const auto status = frame.prepare(heap->description, heap->maxPictures, params.data, params.bytes,
            matrix.data, matrix.bytes, slices.data, slices.bytes, compressed.Size);
        if (FAILED(status)) return list->error(status);
        if (!resolveDecodeReferences(*input, *heap, *decodeOutput, decodeSlice,
                frame.referenceIndices, frame.references, frame.referenceCount))
            return list->error(E_INVALIDARG);
        list->record([&](CommandStream &stream) {
            const auto session = ensureVideoSession(*list, decoder, heap, VideoPacketMode::DxvaAvc);
            if (session) frame.record(stream, session, source->identity, compressed.Offset, compressed.Size,
                decodeOutput->identity, decodeSlice);
        });
    } else {
        Vp9DecodeFrame frame;
        const auto status = frame.prepare(heap->description, params.data, params.bytes, slices.data, slices.bytes, compressed.Size);
        if (FAILED(status)) return list->error(status);
        if (!resolveDecodeReferences(*input, *heap, *decodeOutput, decodeSlice, frame.referenceIndices, frame.references))
            return list->error(E_INVALIDARG);
        list->record([&](CommandStream &stream) {
            const auto session = ensureVideoSession(*list, decoder, heap, VideoPacketMode::DxvaVp9);
            if (session) frame.record(stream, session, source->identity, compressed.Offset, decodeOutput->identity, decodeSlice);
        });
    }
    copyDisplayOutput();
}

}

UINT decodeProfileMask(Device &device)
{
    std::call_once(device.nativeVideoCapsOnce, [&] {
        if (device.interfaceVersion < D3D12DDI_SUPPORTED_0094) return;
        std::uint64_t features = 0;
        for (UINT i = 0; i != std::size(profiles); ++i)
            if (supports(device.transport, profiles[i], 1920, 1080, {30, 1}, 0, 0, DXGI_FORMAT_UNKNOWN, &features) &&
                (profiles[i].alternate == DXGI_FORMAT_UNKNOWN ||
                    supports(device.transport, profiles[i], 1920, 1080, {30, 1}, 0, 0, profiles[i].alternate))) {
                device.nativeVideoProfiles |= 1u << i;
                device.nativeVideoFeatures |= features;
                if (profiles[i].mode == VideoPacketMode::DxvaHevc && (features & VideoCodecNativeHevcExtendedReferences))
                    device.nativeHevcExtendedReferences = true;
            }
    });
    return device.nativeVideoProfiles;
}

UINT nativeVideoFeatureVersion(Device &device)
{
    if (!decodeProfileMask(device) && !anyEncoder(device)) return 0;
    return device.interfaceVersion >= D3D12DDI_SUPPORTED_0095 ?
        D3D12DDI_FEATURE_VERSION_VIDEO_0099_0 : D3D12DDI_FEATURE_VERSION_VIDEO_0094_0;
}

bool nativeEncodeFormat(Device &device, DXGI_FORMAT format)
{
    if (format == DXGI_FORMAT_P010) return (encodeProfileMask(device, hevcEncoder) & (1u << hevcMain10)) ||
        (encodeProfileMask(device, av1Encoder) & 2u);
    return format == DXGI_FORMAT_NV12 && (encodeProfileMask(device, avcEncoder) ||
        (encodeProfileMask(device, hevcEncoder) & (1u << hevcMain)) || (encodeProfileMask(device, av1Encoder) & 1u));
}

bool supportsEncoderProfile(Device &device, D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec,
    const D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 &profile, DXGI_FORMAT format)
{
    VideoCodecDescription description{};
    VideoEncoderConfiguration options{};
    return encoderDescription(codec, profile, format, description, options) &&
        (encodeProfileMask(device, codec) & profileBit(codec, profile, format));
}

bool encoderDescription(D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec, const D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 &profile,
    DXGI_FORMAT format, VideoCodecDescription &description, VideoEncoderConfiguration &options)
{
    if (codec == av1Encoder) {
        if (profile.DataSize != sizeof(*profile.pAV1Profile) || !profile.pAV1Profile || *profile.pAV1Profile != av1Main ||
            (format != DXGI_FORMAT_UNKNOWN && format != DXGI_FORMAT_NV12 && format != DXGI_FORMAT_P010)) return false;
        const auto input = format == DXGI_FORMAT_P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        description = {VideoDirection::Encode, videoFourcc('a','v','0','1'), UINT(input), 1920, 1080, 30, 1, 4000000};
        options = {};
        options.av1 = {1, EncodeAv1Required, 8, 0};
    } else if (codec == hevcEncoder) {
        if (profile.DataSize != sizeof(*profile.pHEVCProfile) || !profile.pHEVCProfile ||
            (*profile.pHEVCProfile != hevcMain && *profile.pHEVCProfile != hevcMain10)) return false;
        const auto input = *profile.pHEVCProfile == hevcMain10 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        if (format != DXGI_FORMAT_UNKNOWN && format != input) return false;
        description = {VideoDirection::Encode, videoFourcc('h','v','c','1'), UINT(input), 1920, 1080, 30, 1, 4000000};
        options = {};
        options.hevc = {3, 5, 2, 5, 3, 3, EncodeHevcAmp | EncodeHevcSao, 0};
    } else {
        if (codec != avcEncoder || (format != DXGI_FORMAT_NV12 && format != DXGI_FORMAT_UNKNOWN) ||
            profile.DataSize != sizeof(*profile.pH264Profile) || !profile.pH264Profile ||
            (*profile.pH264Profile != avcMain && *profile.pH264Profile != avcHigh)) return false;
        description = {VideoDirection::Encode, videoFourcc('a','v','c','1'), DXGI_FORMAT_NV12, 1920, 1080, 30, 1, 4000000};
        options = {};
        options.avcProfile = *profile.pH264Profile == avcMain ? VideoAvcProfile::Main : VideoAvcProfile::High;
    }
    options.options = VideoEncoderLowLatency;
    options.lowLatency = 1;
    return true;
}

HRESULT queryEncoderHeap(Device &device, const D3D12DDIARG_CREATE_VIDEO_ENCODER_HEAP_0080_2 &heap,
    VideoCodecDescription &description, VideoEncoderConfiguration &options, bool &supported, std::uint64_t *bytes)
{
    supported = false;
    if (heap.Flags || heap.ResolutionsListCount != 1 || !heap.pResolutionList ||
        !encoderResolution(device, heap.EncodeCodec, heap.pResolutionList[0]) ||
        !supportsEncoderProfile(device, heap.EncodeCodec, heap.EncodeProfile)) return S_OK;
    auto format = DXGI_FORMAT_UNKNOWN;
    if (heap.EncodeCodec == av1Encoder) {
        const auto *level = heap.EncodeLevel.pAV1LevelSetting;
        if (!level || heap.EncodeLevel.DataSize != sizeof(*level)) return E_INVALIDARG;
        if (level->Tier || UINT(level->Level) > av1MaxLevel) return S_OK;
        format = (device.encoders[av1Encoder].profiles & 2u) ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    }
    if (!encoderDescription(heap.EncodeCodec, heap.EncodeProfile, format, description, options)) return E_INVALIDARG;
    if (heap.EncodeCodec == hevcEncoder && !(device.encoders[hevcEncoder].saoProfiles & profileBit(hevcEncoder, heap.EncodeProfile)))
        options.hevc.flags = EncodeHevcAmp;
    description.width = heap.pResolutionList->Width;
    description.height = heap.pResolutionList->Height;
    return device.transport.queryVideoCodec(description, supported, encoderFeatures(description),
        nullptr, &options, static_cast<UINT>(options.wireBytes()), bytes);
}

bool encoderConfiguration(D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec,
    const D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_0082_0 &config, VideoEncoderConfiguration &options)
{
    if (codec == av1Encoder) {
        const auto *av1 = config.pAV1Config;
        if (!av1 || config.DataSize != sizeof(*av1) || av1->OrderHintBitsMinus1 > 7 ||
            (UINT(av1->FeatureFlags) & EncodeAv1Required) != EncodeAv1Required ||
            (UINT(av1->FeatureFlags) & ~EncodeAv1Supported)) return false;
        options.av1 = {1, UINT(av1->FeatureFlags), av1->OrderHintBitsMinus1 + 1, 0};
        return true;
    }
    if (codec == hevcEncoder) {
        const auto *hevc = config.pHEVCConfig;
        const UINT sao = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_0082_0_ENABLE_SAO_FILTER;
        const UINT amp = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_FLAG_0082_0_USE_ASYMETRIC_MOTION_PARTITION;
        if (!hevc || config.DataSize != sizeof(*hevc) ||
            (UINT(hevc->ConfigurationFlags) & ~sao) != amp ||
            hevc->MinLumaCodingUnitSize != D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_8x8 ||
            hevc->MaxLumaCodingUnitSize != D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_32x32 ||
            hevc->MinLumaTransformUnitSize != D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_0082_0_4x4 ||
            hevc->MaxLumaTransformUnitSize != D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_0082_0_32x32 ||
            hevc->max_transform_hierarchy_depth_inter > 3 || hevc->max_transform_hierarchy_depth_intra > 3) return false;
        options.hevc.interDepth = hevc->max_transform_hierarchy_depth_inter;
        options.hevc.intraDepth = hevc->max_transform_hierarchy_depth_intra;
        options.hevc.flags = static_cast<std::uint8_t>(EncodeHevcAmp | (hevc->ConfigurationFlags & sao ? EncodeHevcSao : 0));
        return true;
    }
    const auto *avc = config.pH264Config;
    if (codec != avcEncoder || !avc || config.DataSize != sizeof(*avc) || avc->DirectModeConfig ||
        avc->DisableDeblockingFilterConfig) return false;
    UINT supported = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_ENABLE_CABAC_ENCODING_0080;
    if (options.avcProfile == VideoAvcProfile::High)
        supported |= D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_USE_ADAPTIVE_8x8_TRANSFORM_0080;
    if (UINT(avc->ConfigurationFlags) & ~supported) return false;
    options.options |= VideoEncoderCabac;
    options.cabac = (avc->ConfigurationFlags & D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_ENABLE_CABAC_ENCODING_0080) != 0;
    return true;
}

bool encoderRateControl(const D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_0080_2 &rate, VideoCodecDescription &description,
    VideoEncoderConfiguration &options)
{
    if (!rate.TargetFrameRate.Numerator || !rate.TargetFrameRate.Denominator) return false;
    description.frameRateNumerator = rate.TargetFrameRate.Numerator;
    description.frameRateDenominator = rate.TargetFrameRate.Denominator;
    const auto &params = rate.ConfigParams;
    const bool extended = (rate.Flags & D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_FLAG_0096_ENABLE_EXTENSION1_SUPPORT) != 0;
    const bool speed = (rate.Flags & D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_FLAG_0096_ENABLE_QUALITY_VS_SPEED) != 0;
    const auto flags = UINT(rate.Flags) & ~(D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_FLAG_0096_ENABLE_EXTENSION1_SUPPORT |
        D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_FLAG_0096_ENABLE_QUALITY_VS_SPEED);
    const auto read = [&](const auto *base, const auto *extension, auto &control) {
        if (!extended) {
            if (speed || !base || params.DataSize != sizeof(*base)) return false;
            control = *base;
        } else {
            if (!extension || params.DataSize != sizeof(*extension)) return false;
            std::memcpy(&control, extension, sizeof(control));
            if (speed) {
                if (extension->QualityVsSpeed > 1) return false;
                options.options |= VideoEncoderSpeed;
                options.qualityVsSpeed = extension->QualityVsSpeed * 100;
            }
        }
        return true;
    };
    const UINT minQp = options.av1.enabled ? 1 : 0;
    const UINT maxQp = options.av1.enabled ? 255 : 51;
    if (rate.Mode == D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CQP) {
        D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_CQP_0080 qp{};
        if (flags || !read(params.pConfiguration_CQP, params.pConfiguration_CQP1, qp) ||
            qp.ConstantQP_FullIntracodedFrame < minQp || qp.ConstantQP_FullIntracodedFrame > maxQp ||
            qp.ConstantQP_InterPredictedFrame_PrevRefOnly < minQp || qp.ConstantQP_InterPredictedFrame_PrevRefOnly > maxQp) return false;
        description.bitRate = 0;
        options.rateControl = VideoRateControl::Quality;
        options.options |= VideoEncoderFixedQp;
        options.fixedQp = qp.ConstantQP_FullIntracodedFrame;
        if (qp.ConstantQP_InterPredictedFrame_PrevRefOnly != options.fixedQp)
            options.predictedQp = qp.ConstantQP_InterPredictedFrame_PrevRefOnly;
        return true;
    }
    const UINT allowed = D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_FLAG_0080_1_ENABLE_VBV_SIZES |
        D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_FLAG_0080_ENABLE_QP_RANGE;
    if (flags & ~allowed) return false;
    const auto configure = [&](const auto &control, UINT64 target, UINT64 peak) {
        if (!target || target > UINT32_MAX || (peak && peak < target) || peak > UINT32_MAX) return false;
        description.bitRate = static_cast<UINT>(target);
        options.rateControl = rate.Mode == D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CBR ?
            VideoRateControl::ConstantBitRate : peak ? VideoRateControl::PeakConstrainedVbr : VideoRateControl::AverageBitRate;
        if (peak) {
            options.options |= VideoEncoderMaxBitRate;
            options.maxBitRate = static_cast<UINT>(peak);
        }
        if (rate.Flags & D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_FLAG_0080_1_ENABLE_VBV_SIZES) {
            if (!control.VBVCapacity || control.VBVCapacity > UINT64(UINT32_MAX) * 8 ||
                control.InitialVBVFullness > control.VBVCapacity) return false;
            options.options |= VideoEncoderBufferSize;
            options.bufferBytes = static_cast<UINT>((control.VBVCapacity + 7) / 8);
            options.initialDelayPercent = static_cast<float>(100.0 * static_cast<double>(control.InitialVBVFullness) /
                static_cast<double>(control.VBVCapacity));
        }
        if (rate.Flags & D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_FLAG_0080_ENABLE_QP_RANGE) {
            if (control.MinQP < minQp || control.MinQP > control.MaxQP || control.MaxQP > maxQp) return false;
            options.options |= VideoEncoderMinQp | VideoEncoderMaxQp;
            options.minQp = control.MinQP;
            options.maxQp = control.MaxQP;
        }
        return true;
    };
    if (rate.Mode == D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CBR) {
        D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_CBR_0080 control{};
        return read(params.pConfiguration_CBR, params.pConfiguration_CBR1, control) && configure(control, control.TargetBitRate, 0);
    }
    if (rate.Mode == D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_VBR) {
        D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_VBR_0080 control{};
        return read(params.pConfiguration_VBR, params.pConfiguration_VBR1, control) &&
            configure(control, control.TargetAvgBitRate, control.PeakBitRate);
    }
    return false;
}

bool nativeDecodeFormat(Device &device, DXGI_FORMAT format)
{
    const auto mask = decodeProfileMask(device);
    for (UINT i = 0; i != std::size(profiles); ++i)
        if ((mask & (1u << i)) && profileFormat(profiles[i], format)) return true;
    return false;
}

bool ownsVideoPageable(const Device &device, const D3D12DDI_HANDLE_AND_TYPE &object)
{
    if (!object.Handle) return false;
    if (object.Type == D3D12DDI_HT_0020_VIDEO_DECODER) {
        const auto &decoder = *static_cast<const VideoDecoder *>(object.Handle);
        return decoder && decoder->device == &device;
    }
    if (object.Type == D3D12DDI_HT_0032_VIDEO_DECODER_HEAP) {
        const auto &heap = *static_cast<const VideoDecodeHeap *>(object.Handle);
        return heap && heap->device == &device;
    }
    if (object.Type == D3D12DDI_HT_0020_VIDEO_PROCESSOR)
        return static_cast<const VideoProcessor *>(object.Handle)->device == &device;
    return false;
}

D3D12DDI_DEVICE_FUNCS_VIDEO_0082_0 videoDeviceTable()
{
    D3D12DDI_DEVICE_FUNCS_VIDEO_0082_0 table{};
    table.pfnGetCaps = &getVideoCaps;
    table.pfnCalcPrivateVideoDecoderSize = &decoderSize;
    table.pfnCreateVideoDecoder = &createDecoder;
    table.pfnDestroyVideoDecoder = &destroyDecoder;
    table.pfnCalcPrivateVideoDecoderHeapSize = &decoderHeapSize;
    table.pfnCreateVideoDecoderHeap = &createDecoderHeap;
    table.pfnDestroyVideoDecoderHeap = &destroyDecoderHeap;
    table.pfnCalcPrivateVideoProcessorSize = &processorSize;
    table.pfnCreateVideoProcessor = &createProcessor;
    table.pfnDestroyVideoProcessor = &destroyProcessor;
    return table;
}

D3D12DDI_COMMAND_QUEUE_FUNCS_VIDEO_0020 videoQueueTable()
{
    return {&executeLists, &updateTileMappings, &copyTileMappings, &signalFence, &waitFence};
}

template<class Table> Table baseVideoList()
{
    Table table{};
    table.pfnCloseCommandList = &closeCommandList;
    table.pfnResetCommandList = &resetCommandList;
    table.pfnDiscardResource = &discardResource;
    table.pfnSetMarker = &setMarker;
    table.pfnSetPredication = &setPredication;
    table.pfnBeginQuery = &beginQuery;
    table.pfnEndQuery = &endQuery;
    table.pfnResolveQueryData = &resolveQuery;
    table.pfnResourceBarrier = &resourceBarriers;
    table.pfnSetProtectedResourceSession = &setProtectedSession;
    table.pfnWriteBufferImmediate = &writeBufferImmediate;
    table.pfnBarrier = &enhancedBarriers94;
    return table;
}

D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0094 videoDecodeTable()
{
    auto table = baseVideoList<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0094>();
    table.pfnDecodeFrame = &decodeFrame;
    return table;
}

D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0094 videoProcessTable()
{
    auto table = baseVideoList<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0094>();
    table.pfnProcessFrame = &processFrame;
    return table;
}

D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0094 videoEncodeTable()
{
    return baseVideoList<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0094>();
}

}
