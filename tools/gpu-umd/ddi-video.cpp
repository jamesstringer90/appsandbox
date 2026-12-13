#include "ddi-video.h"
#include "ddi-barriers.h"
#include "ddi-fences.h"
#include "ddi-indirect.h"
#include "ddi-queries.h"
#include "ddi-resources.h"

#pragma warning(push)
#pragma warning(disable: 4201)
#include <dxva.h>
#pragma warning(pop)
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

constexpr GUID noEncryption{0x1b81bed0, 0xa0c7, 0x11d3, {0xb9, 0x84, 0, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
constexpr UINT maxBitstreamBytes = 64u * 1024 * 1024;

struct DecodeProfile {
    GUID guid;
    std::uint32_t codec;
    DXGI_FORMAT format;
    VideoPacketMode mode;
    UINT maxPictures;
    DXGI_FORMAT alternate = DXGI_FORMAT_UNKNOWN;
};

constexpr DecodeProfile profiles[]{
    {{0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}},
        videoFourcc('a','v','c','1'), DXGI_FORMAT_NV12, VideoPacketMode::DxvaAvc, 17},
    {{0x463707f8, 0xa1d0, 0x4585, {0x87, 0x6d, 0x83, 0xaa, 0x6d, 0x60, 0xb8, 0x9e}},
        videoFourcc('v','p','0','9'), DXGI_FORMAT_NV12, VideoPacketMode::DxvaVp9, 9},
    {{0xa4c749ef, 0x6ecf, 0x48aa, {0x84, 0x48, 0x50, 0xa7, 0xa1, 0x16, 0x5f, 0xf7}},
        videoFourcc('v','p','0','9'), DXGI_FORMAT_P010, VideoPacketMode::DxvaVp9, 9},
    {{0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}},
        videoFourcc('h','v','c','1'), DXGI_FORMAT_NV12, VideoPacketMode::DxvaHevc, 17},
    {{0x107af0e0, 0xef1a, 0x4d19, {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}},
        videoFourcc('h','v','c','1'), DXGI_FORMAT_P010, VideoPacketMode::DxvaHevc, 17},
    {{0x0bac4fe5, 0x1532, 0x4429, {0xa8, 0x54, 0xf8, 0x4d, 0xe0, 0x49, 0x53, 0xdb}},
        videoFourcc('h','v','c','1'), DXGI_FORMAT_Y210, VideoPacketMode::DxvaHevc, 17, DXGI_FORMAT_YUY2},
    {{0x4008018f, 0xf537, 0x4b36, {0x98, 0xcf, 0x61, 0xaf, 0x8a, 0x2c, 0x1a, 0x33}},
        videoFourcc('h','v','c','1'), DXGI_FORMAT_AYUV, VideoPacketMode::DxvaHevc, 17},
    {{0x0dabeffa, 0x4458, 0x4602, {0xbc, 0x03, 0x07, 0x95, 0x65, 0x9d, 0x61, 0x7c}},
        videoFourcc('h','v','c','1'), DXGI_FORMAT_Y410, VideoPacketMode::DxvaHevc, 17},
    {{0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}},
        videoFourcc('a','v','0','1'), DXGI_FORMAT_NV12, VideoPacketMode::DxvaAv1, 9, DXGI_FORMAT_P010},
};

bool profileFormat(const DecodeProfile &profile, DXGI_FORMAT format)
{
    return format != DXGI_FORMAT_UNKNOWN && (profile.format == format || profile.alternate == format);
}

const DecodeProfile *enabledProfile(Device &device, const GUID &id)
{
    if (nativeVideoFeatureVersion(device)) {
        for (UINT i = 0; i != std::size(profiles); ++i)
            if ((device.nativeVideoProfiles & (1u << i)) && profiles[i].guid == id) return profiles + i;
    }
    return nullptr;
}

const DecodeProfile *decodeConfiguration(Device &device, const D3D12DDI_VIDEO_DECODE_CONFIGURATION_0020 &config)
{
    return config.BitstreamEncryption == noEncryption &&
        config.InterlaceType == D3D12DDI_VIDEO_CODED_INTERLACE_TYPE_0020_NONE ?
        enabledProfile(device, config.DecodeProfile) : nullptr;
}

VideoCodecDescription codecDescription(const DecodeProfile &profile, DXGI_FORMAT format, UINT width, UINT height,
    DXGI_RATIONAL rate, UINT bitRate)
{
    if (!rate.Numerator) rate = {30, 1};
    return {VideoDirection::Decode, profile.codec, static_cast<std::uint32_t>(format), width, height,
        rate.Numerator, rate.Denominator, bitRate};
}

bool supports(GpuPvTransport &transport, const DecodeProfile &profile, UINT width, UINT height,
    DXGI_RATIONAL rate, UINT bitRate, std::uint64_t required = 0, DXGI_FORMAT output = DXGI_FORMAT_UNKNOWN,
    std::uint64_t *available = nullptr)
{
    const auto format = output == DXGI_FORMAT_UNKNOWN ? profile.format : output;
    if (!profileFormat(profile, format)) return false;
    bool supported = false;
    const auto features = required | VideoCodecNativeDecodeStatistics |
        (profile.mode == VideoPacketMode::DxvaHevc && hevcSurfaceChroma(format) != 1 ? VideoCodecNativeHevcRangeExtensions : 0) |
        (profile.mode == VideoPacketMode::DxvaVp9 ? VideoCodecNativeVp9 :
         profile.mode == VideoPacketMode::DxvaHevc ? VideoCodecNativeHevc :
         profile.mode == VideoPacketMode::DxvaAv1 ? VideoCodecNativeAv1 : 0);
    return SUCCEEDED(transport.queryVideoCodec(codecDescription(profile, format, width, height, rate, bitRate), supported, features, available)) &&
        supported;
}

template<class T> T *capsData(const D3D12DDIARG_VIDEO_GETCAPS_0020 &args)
{
    return args.DataSize == sizeof(T) ? static_cast<T *>(args.pData) : nullptr;
}

bool sameRate(DXGI_RATIONAL a, DXGI_RATIONAL b)
{
    if (!a.Numerator || !b.Numerator)
        return !a.Numerator && !b.Numerator;
    return a.Denominator && b.Denominator &&
        std::uint64_t(a.Numerator) * b.Denominator == std::uint64_t(b.Numerator) * a.Denominator;
}

bool processDimensions(UINT width, UINT height)
{
    return width && height && width <= 8192 && height <= 8192 && !((width | height) & 1u);
}

bool processFormats(const Device &device, D3D12DDI_VIDEO_FORMAT_DESCRIPTION_0020 source, D3D12DDI_VIDEO_FORMAT_DESCRIPTION_0020 destination)
{
    if (source.ColorSpace != destination.ColorSpace ||
        (destination.Format != DXGI_FORMAT_NV12 && destination.Format != DXGI_FORMAT_P010)) return false;
    if (source.Format != destination.Format) {
        if (!(device.nativeVideoFeatures & VideoCodecYuv420Processing)) return false;
        if (destination.Format == DXGI_FORMAT_P010) {
            if (source.Format != DXGI_FORMAT_Y210 && source.Format != DXGI_FORMAT_Y410) return false;
        } else if (source.Format != DXGI_FORMAT_P010 && source.Format != DXGI_FORMAT_AYUV &&
                   source.Format != DXGI_FORMAT_YUY2) return false;
    }
    switch (source.ColorSpace) {
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601:
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601:
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709:
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709:
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020:
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020:
        return true;
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020:
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020:
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020:
    case DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020:
        return destination.Format == DXGI_FORMAT_P010;
    default: return false;
    }
}

VideoConversion processRgb(const Device &device, D3D12DDI_VIDEO_FORMAT_DESCRIPTION_0020 source,
    D3D12DDI_VIDEO_FORMAT_DESCRIPTION_0020 destination)
{
    if (!(device.nativeVideoFeatures & VideoCodecRgbProcessing)) return VideoConversion::None;
    const bool planar = source.Format == DXGI_FORMAT_NV12 || source.Format == DXGI_FORMAT_P010;
    if (planar && destination.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
        (destination.Format == DXGI_FORMAT_B8G8R8A8_UNORM || destination.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
            destination.Format == DXGI_FORMAT_R10G10B10A2_UNORM)) {
        if (source.ColorSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709) return VideoConversion::Bt709Limited;
        if (source.ColorSpace == DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709) return VideoConversion::Bt709Full;
    }
    if (source.Format != DXGI_FORMAT_P010) return VideoConversion::None;
    const bool left = source.ColorSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
    if (!left && source.ColorSpace != DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020)
        return VideoConversion::None;
    if (destination.Format == DXGI_FORMAT_R10G10B10A2_UNORM &&
        destination.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
        return left ? VideoConversion::Pq2020Left : VideoConversion::Pq2020TopLeft;
    if (destination.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        destination.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)
        return left ? VideoConversion::PqScRgbLeft : VideoConversion::PqScRgbTopLeft;
    return VideoConversion::None;
}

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
    if (node > 1 || !input || count != 1 || protectedSession || !nativeVideoFeatureVersion(device)) return false;
    const D3D12DDI_VIDEO_FORMAT_DESCRIPTION_0020 source{input->Format, input->ColorSpace}, destination{output.Format, output.ColorSpace};
    const bool rgb = processRgb(device, source, destination) != VideoConversion::None;
    const auto &src = input->SourceSizeRange, &dst = input->DestinationSizeRange;
    const bool dimensions = rgb ? src.MinWidth && src.MinHeight && dst.MinWidth && dst.MinHeight &&
        src.MinWidth <= src.MaxWidth && src.MinHeight <= src.MaxHeight &&
        dst.MinWidth <= dst.MaxWidth && dst.MinHeight <= dst.MaxHeight &&
        src.MaxWidth <= 8192 && src.MaxHeight <= 8192 && dst.MaxWidth <= 8192 && dst.MaxHeight <= 8192 :
        processRanges(src, dst);
    return (rgb || processFormats(device, source, destination)) && dimensions && sameRate(input->FrameRate, output.FrameRate) &&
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
constexpr auto avcMain = D3D12DDI_VIDEO_ENCODER_PROFILE_H264_0080_MAIN;
constexpr auto avcHigh = D3D12DDI_VIDEO_ENCODER_PROFILE_H264_0080_HIGH;
constexpr auto avcMaxLevel = D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080_52;
static_assert(avcLevels[D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080_1b].idc == 9 && avcLevels[avcMaxLevel].idc == 52);
constexpr D3D12DDI_VIDEO_ENCODER_PICTURE_RESOLUTION_DESC_0080 encodeMin{64, 64}, encodeMax{4096, 2160};

bool supportsEncoder(Device &device, const VideoCodecDescription &description, const VideoEncoderConfiguration &options)
{
    std::lock_guard<std::mutex> lock(device.encodeCapsMutex);
    if (!std::memcmp(&device.supportedEncodeDescription, &description, sizeof(description)) &&
        !std::memcmp(&device.supportedEncodeOptions, &options, sizeof(options))) return true;
    bool supported = false;
    if (FAILED(device.transport.queryVideoCodec(description, supported, VideoCodecNativeEncode,
        nullptr, &options, static_cast<UINT>(options.wireBytes()))) || !supported) return false;
    device.supportedEncodeDescription = description;
    device.supportedEncodeOptions = options;
    return true;
}

UINT encodeProfileMask(Device &device)
{
    std::call_once(device.nativeEncodeCapsOnce, [&] {
        if (!nativeVideoFeatureVersion(device)) return;
        for (auto profile : {avcMain, avcHigh}) {
            VideoCodecDescription description{};
            VideoEncoderConfiguration options{};
            if (!encoderDescription(avcEncoder, {sizeof(profile), {&profile}}, DXGI_FORMAT_NV12, description, options) ||
                !supportsEncoder(device, description, options)) continue;
            device.nativeEncodeProfiles |= 1u << profile;
            options.options |= VideoEncoderSpeed;
            if (!supportsEncoder(device, description, options)) continue;
            options.qualityVsSpeed = 100;
            if (supportsEncoder(device, description, options)) device.encodeSpeedProfiles |= 1u << profile;
        }
    });
    return device.nativeEncodeProfiles;
}

bool supportsProfile(Device &device, D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec,
    const D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 &profile)
{
    VideoCodecDescription description{};
    VideoEncoderConfiguration options{};
    return encoderDescription(codec, profile, DXGI_FORMAT_UNKNOWN, description, options) &&
        (encodeProfileMask(device) & (1u << *profile.pH264Profile));
}

bool encoderLevel(D3D12DDI_VIDEO_ENCODER_LEVEL_SETTING_0080_2 level, D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080 value)
{
    if (level.DataSize != sizeof(*level.pH264LevelSetting) || !level.pH264LevelSetting) return false;
    *level.pH264LevelSetting = value;
    return true;
}

bool suggestEncoderLevel(const VideoCodecDescription &description, const VideoEncoderConfiguration &options,
    UINT references, D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080 &level)
{
    const auto width = (description.width + 15) / 16, height = (description.height + 15) / 16;
    const auto maxReferences = avcLevels[avcMaxLevel].dpb / (width * height);
    const auto scale = options.avcProfile == VideoAvcProfile::High ? 1250u : 1000u;
    const auto bitRate = options.maxBitRate ? options.maxBitRate : description.bitRate;
    const auto cpb = std::uint64_t(options.bufferBytes) * 8;
    for (UINT i = 0; i <= avcMaxLevel; ++i) {
        const auto &limit = avcLevels[i];
        if (bitRate <= limit.maxBitRate * scale && cpb <= limit.maxCpb * scale &&
            limit.supports(description, width, height, references < maxReferences ? references : maxReferences)) {
            level = static_cast<D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080>(i);
            return true;
        }
    }
    return false;
}

bool encoderResolution(const D3D12DDI_VIDEO_ENCODER_PICTURE_RESOLUTION_DESC_0080 &size)
{
    return size.Width >= encodeMin.Width && size.Height >= encodeMin.Height &&
        size.Width <= encodeMax.Width && size.Height <= encodeMax.Height && !((size.Width | size.Height) & 1u);
}

template<class T> HRESULT encoderSupport(Device &device, T *data)
{
    if (!data || data->NodeIndex || !data->ResolutionsListCount || !data->pResolutionList ||
        !data->pResolutionDependentSupport) return E_INVALIDARG;
    data->SupportFlags = D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_NONE;
    auto &errors = data->ValidationFlags;
    errors = D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_NONE;
    if (data->Codec != avcEncoder || !encodeProfileMask(device)) {
        errors = D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_CODEC_NOT_SUPPORTED;
        return S_OK;
    }
    auto &suggested = data->SuggestedProfile;
    const auto &gop = data->CodecGopSequence;
    if (suggested.DataSize != sizeof(*suggested.pH264Profile) || !suggested.pH264Profile ||
        gop.DataSize != sizeof(*gop.pH264GroupOfPictures) || !gop.pH264GroupOfPictures ||
        data->SuggestedLevel.DataSize != sizeof(*data->SuggestedLevel.pH264LevelSetting) ||
        !data->SuggestedLevel.pH264LevelSetting) return E_INVALIDARG;
    const auto &group = *gop.pH264GroupOfPictures;
    if (group.PPicturePeriod > 1 || data->MaxReferenceFramesInDPB > 16 ||
        (group.pic_order_cnt_type != 0 && group.pic_order_cnt_type != 2) ||
        group.log2_max_frame_num_minus4 > 12 || group.log2_max_pic_order_cnt_lsb_minus4 > 12)
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_GOP_STRUCTURE_NOT_SUPPORTED;
    if (data->IntraRefresh != D3D12DDI_VIDEO_ENCODER_INTRA_REFRESH_MODE_NONE_0080)
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_INTRA_REFRESH_MODE_NOT_SUPPORTED;
    if (data->SubregionFrameEncoding != D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_0080_FULL_FRAME)
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_SUBREGION_LAYOUT_MODE_NOT_SUPPORTED;
    if (data->ResolutionsListCount != 1 || !encoderResolution(data->pResolutionList[0]))
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_RESOLUTION_NOT_SUPPORTED_IN_LIST;
    const auto &config = data->CodecConfiguration;
    const bool high = config.DataSize == sizeof(*config.pH264Config) && config.pH264Config &&
        (config.pH264Config->ConfigurationFlags & D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_USE_ADAPTIVE_8x8_TRANSFORM_0080);
    *suggested.pH264Profile = high || !(device.nativeEncodeProfiles & (1u << avcMain)) ? avcHigh : avcMain;
    VideoCodecDescription description{};
    VideoEncoderConfiguration options{};
    if (data->InputFormat != DXGI_FORMAT_NV12 ||
        !encoderDescription(data->Codec, suggested, data->InputFormat, description, options))
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_INPUT_FORMAT_NOT_SUPPORTED;
    description.width = data->pResolutionList[0].Width;
    description.height = data->pResolutionList[0].Height;
    if (!(device.nativeEncodeProfiles & (1u << *suggested.pH264Profile)) || !encoderConfiguration(data->Codec, config, options))
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_CODEC_CONFIGURATION_NOT_SUPPORTED;
    if (data->RateControl.Mode != D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CBR &&
        data->RateControl.Mode != D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_VBR &&
        data->RateControl.Mode != D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CQP)
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_RATE_CONTROL_MODE_NOT_SUPPORTED;
    else if (!encoderRateControl(data->RateControl, description, options) ||
        (!errors && (!suggestEncoderLevel(description, options, data->MaxReferenceFramesInDPB, *data->SuggestedLevel.pH264LevelSetting) ||
            !supportsEncoder(device, description, options))))
        errors |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_RATE_CONTROL_CONFIGURATION_NOT_SUPPORTED;
    if (!errors) {
        data->SupportFlags = D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_GENERAL_SUPPORT_OK |
            D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_SEQUENCE_GOP_RECONFIGURATION_AVAILABLE;
        if constexpr (std::is_same_v<T, D3D12DDICAPS_VIDEO_ENCODER_SUPPORT1_DATA_0096>) {
            data->SupportFlags |= D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0096_RATE_CONTROL_EXTENSION1_SUPPORT;
            if (device.encodeSpeedProfiles & (1u << *suggested.pH264Profile)) {
                data->MaxQualityVsSpeed = 1;
                data->SupportFlags |= D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0096_RATE_CONTROL_QUALITY_VS_SPEED_AVAILABLE;
            }
        }
        if (options.options & VideoEncoderBufferSize)
            data->SupportFlags |= D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_RATE_CONTROL_VBV_SIZE_CONFIG_AVAILABLE;
        if (options.options & (VideoEncoderMinQp | VideoEncoderMaxQp))
            data->SupportFlags |= D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0083_0_RATE_CONTROL_ADJUSTABLE_QP_RANGE_AVAILABLE;
        data->pResolutionDependentSupport[0] = {1, 0, 16, 16};
    }
    return S_OK;
}

HRESULT encoderCaps(Device &device, const D3D12DDIARG_VIDEO_GETCAPS_0020 &args)
{
    switch (args.Type) {
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_CODEC: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_CODEC_DATA_0080>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = data->Codec == avcEncoder && encodeProfileMask(device);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_PROFILE_LEVEL: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_PROFILE_LEVEL_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = supportsProfile(device, data->Codec, data->Profile);
        if (data->IsSupported && (!encoderLevel(data->MinSupportedLevel, D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080_1) ||
            !encoderLevel(data->MaxSupportedLevel, avcMaxLevel))) return E_INVALIDARG;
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
        data->IsSupported = data->Codec == avcEncoder && encodeProfileMask(device);
        data->MinResolutionSupported = encodeMin;
        data->MaxResolutionSupported = encodeMax;
        data->ResolutionWidthMultipleRequirement = data->ResolutionHeightMultipleRequirement = 2;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_INPUT_FORMAT: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_INPUT_FORMAT_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = data->Format == DXGI_FORMAT_NV12 &&
            supportsProfile(device, data->Codec, data->Profile);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_RATE_CONTROL_MODE: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_RATE_CONTROL_MODE_DATA_0080>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = FALSE;
        if (data->Codec != avcEncoder || !encodeProfileMask(device)) return S_OK;
        auto profile = (device.nativeEncodeProfiles & (1u << avcMain)) ? avcMain : avcHigh;
        VideoCodecDescription description{};
        VideoEncoderConfiguration options{};
        if (!encoderDescription(data->Codec, {sizeof(profile), {&profile}}, DXGI_FORMAT_NV12, description, options)) return S_OK;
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
            supportsProfile(device, data->Codec, data->Profile);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_FRAME_SUBREGION_LAYOUT_MODE: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_DATA_0080_2>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = data->SubregionMode == D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_0080_FULL_FRAME &&
            supportsProfile(device, data->Codec, data->Profile);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_HEAP_SIZE: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_HEAP_SIZE_DATA_0080_2>(args);
        if (!data || data->HeapDesc.NodeMask > 1) return E_INVALIDARG;
        const auto &heap = data->HeapDesc;
        data->IsSupported = !heap.Flags && heap.ResolutionsListCount == 1 && heap.pResolutionList &&
            encoderResolution(heap.pResolutionList[0]) && supportsProfile(device, heap.EncodeCodec, heap.EncodeProfile);
        data->MemoryPoolL0Size = data->MemoryPoolL1Size = 0;
        if (!data->IsSupported) return S_OK;
        VideoCodecDescription description{};
        VideoEncoderConfiguration options{};
        if (!encoderDescription(heap.EncodeCodec, heap.EncodeProfile, DXGI_FORMAT_NV12, description, options))
            return E_INVALIDARG;
        description.width = heap.pResolutionList->Width;
        description.height = heap.pResolutionList->Height;
        std::uint64_t bytes = 0;
        bool supported = false;
        const auto status = device.transport.queryVideoCodec(description, supported, VideoCodecNativeEncode,
            nullptr, &options, static_cast<UINT>(options.wireBytes()), &bytes);
        data->IsSupported = supported && bytes;
        data->MemoryPoolL0Size = bytes;
        return status;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_CODEC_CONFIGURATION_SUPPORT: {
        auto *data = capsData<D3D12DDICAPS_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_DATA_0083_0>(args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        data->IsSupported = supportsProfile(device, data->Codec, data->Profile);
        if (!data->IsSupported) return S_OK;
        auto &limits = data->CodecSupportLimits;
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
        data->IsSupported = supportsProfile(device, data->Codec, data->Profile);
        if (!data->IsSupported) return S_OK;
        auto &limits = data->PictureSupport;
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
        data->IsSupported = encoderResolution(data->PictureTargetResolution) && data->InputFormat == DXGI_FORMAT_NV12 &&
            supportsProfile(device, data->Codec, data->Profile);
        data->CompressedBitstreamBufferAccessAlignment = 1;
        data->EncoderMetadataBufferAccessAlignment = 8;
        data->MaxEncoderOutputMetadataBufferSize = sizeof(D3D12DDI_VIDEO_ENCODER_OUTPUT_METADATA_0083_0) +
            sizeof(D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_METADATA_0083_0);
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
        data->VideoDecodeSupport = nativeVideoFeatureVersion(*device) != 0;
        data->VideoProcessSupport = data->VideoDecodeSupport;
        data->VideoEncodeSupport = encodeProfileMask(*device) != 0;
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
        if (nativeVideoFeatureVersion(*device))
            for (auto mask = device->nativeVideoProfiles; mask; mask >>= 1) data->ProfileCount += mask & 1;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_PROFILES: {
        auto *data = capsData<D3D12DDI_VIDEO_DECODE_PROFILES_DATA_0020>(*args);
        if (!data || data->NodeIndex || !data->pProfiles || !data->ProfileCount) return E_INVALIDARG;
        if (!nativeVideoFeatureVersion(*device)) return DXGI_ERROR_UNSUPPORTED;
        UINT entry = 0;
        for (UINT i = 0; i != std::size(profiles); ++i) {
            if (!(device->nativeVideoProfiles & (1u << i))) continue;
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
            (profile->mode == VideoPacketMode::DxvaHevc && device->nativeHevcExtendedReferences) ||
            profile->mode == VideoPacketMode::DxvaAv1 ? D3D12DDI_VIDEO_DECODE_TIER_0020_2 : D3D12DDI_VIDEO_DECODE_TIER_0020_1;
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
        data->MaxInputStreams = nativeVideoFeatureVersion(*device) ? 1u : 0u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_SUPPORT: {
        auto *data = capsData<D3D12DDI_VIDEO_PROCESS_SUPPORT_DATA_0032>(*args);
        if (!data || data->NodeIndex) return E_INVALIDARG;
        const auto width = data->InputSample.Width, height = data->InputSample.Height;
        const bool native = nativeVideoFeatureVersion(*device) != 0;
        const bool rgb = native && processRgb(*device, data->InputSample.Format, data->OutputFormat) != VideoConversion::None;
        const bool available = native && processDimensions(width, height) &&
            data->InputFieldType == D3D12DDI_VIDEO_FIELD_TYPE_0020_NONE &&
            data->InputStereoFormat == D3D12DDI_VIDEO_FRAME_STEREO_FORMAT_0020_MONO &&
            data->OutputStereoFormat == D3D12DDI_VIDEO_FRAME_STEREO_FORMAT_0020_MONO &&
            sameRate(data->InputFrameRate, data->OutputFrameRate) &&
            (rgb || processFormats(*device, data->InputSample.Format, data->OutputFormat));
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
    auto conversion = processRgb(*device, {in.Format, in.ColorSpace}, {out.Format, out.ColorSpace});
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
    const auto within = [](const RECT &r, const Resource &texture) {
        return r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top &&
            UINT64(r.right) <= texture.description.width && UINT(r.bottom) <= texture.description.height;
    };
    if (!within(src, *source) || !within(dst, *destination) || !within(target, *destination))
        return list->error(DXGI_ERROR_UNSUPPORTED);
    const auto inRange = [](const RECT &rect, const D3D12DDI_VIDEO_SIZE_RANGE_0032 &r) {
        const auto width = UINT(rect.right - rect.left), height = UINT(rect.bottom - rect.top);
        return width >= r.MinWidth && width <= r.MaxWidth && height >= r.MinHeight && height <= r.MaxHeight;
    };
    if (!inRange(src, processor->sourceRange) || !inRange(dst, processor->destinationRange))
        return list->error(DXGI_ERROR_UNSUPPORTED);
    if ((processor->conversion == VideoConversion::None || processor->conversion == VideoConversion::Yuv420) &&
        (((src.left | src.top | src.right | src.bottom | dst.left | dst.top | dst.right | dst.bottom) & 1) ||
        dst.left != target.left || dst.top != target.top || dst.right != target.right || dst.bottom != target.bottom ||
        src.right - src.left != dst.right - dst.left || src.bottom - src.top != dst.bottom - dst.top))
        return list->error(DXGI_ERROR_UNSUPPORTED);
    if (processor->conversion != VideoConversion::None) {
        list->record([&](CommandStream &stream) {
            auto &packet = stream.reserveCommand<ProcessVideoCommand>(CommandOpcode::ProcessVideo);
            packet.source = source->identity;
            packet.destination = destination->identity;
            packet.sourceSlice = in.Subresource;
            packet.destinationSlice = out.Subresource;
            packet.conversion = processor->conversion;
            packet.preserveAlpha = processor->preserveAlpha;
            const auto writeRect = [](const RECT &r, std::int32_t (&values)[4]) {
                values[0] = r.left; values[1] = r.top; values[2] = r.right; values[3] = r.bottom;
            };
            writeRect(src, packet.sourceRect);
            writeRect(dst, packet.destinationRect);
            writeRect(target, packet.targetRect);
            std::memcpy(packet.background, processor->background, sizeof(packet.background));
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
    if (params.bytes != sizeof(DXVA_PicParams_AV1) || !slices.bytes || slices.bytes % sizeof(DXVA_Tile_AV1))
        return list.error(E_INVALIDARG);
    DXVA_PicParams_AV1 picture{};
    std::memcpy(&picture, params.data, sizeof(picture));
    const auto count = slices.bytes / sizeof(DXVA_Tile_AV1);
    if (picture.seq_profile || picture.bitdepth != (heap->description.format == DXGI_FORMAT_P010 ? 10 : 8) ||
        !picture.format.subsampling_x || !picture.format.subsampling_y || !picture.tiles.cols || !picture.tiles.rows ||
        picture.tiles.cols > 64 || picture.tiles.rows > 64 || count != UINT(picture.tiles.cols) * picture.tiles.rows ||
        !picture.width || !picture.height || picture.width > picture.max_width || picture.height > picture.max_height ||
        picture.max_width > heap->description.width || picture.max_height > heap->description.height)
        return list.error(E_INVALIDARG);
    std::uint16_t grainFlags = 0;
    std::memcpy(&grainFlags, &picture.film_grain, sizeof(grainFlags));
    const Resource *referenceOutput = &destination;
    UINT referenceSlice = output.OutputSubresource;
    ObjectId grainOutput = 0;
    UINT grainSlice = 0;
    if (output.ConversionArguments.Enable) {
        const auto &conversion = output.ConversionArguments;
        referenceOutput = static_cast<const Resource *>(conversion.hDrvReferenceTexture2D.pDrvPrivate);
        referenceSlice = conversion.ReferenceSubresource;
        if (!validSurface(referenceOutput, *heap, referenceSlice) || !(grainFlags & 1u) ||
            (referenceOutput == &destination && referenceSlice == output.OutputSubresource) ||
            conversion.OutputWidth != picture.width || conversion.OutputHeight != picture.height ||
            conversion.OutputColorSpace != conversion.DecodeColorSpace) return list.error(DXGI_ERROR_UNSUPPORTED);
        grainOutput = destination.identity;
        grainSlice = output.OutputSubresource;
    }
    DxvaAv1Picture p{};
    p.width = picture.width; p.height = picture.height;
    p.maxWidth = picture.max_width; p.maxHeight = picture.max_height;
    p.coding = picture.coding.CodingParamToolFlags & 0x07ffffffu;
    p.superresDenominator = picture.superres_denom;
    p.bitDepth = picture.bitdepth; p.profile = picture.seq_profile;
    p.format = picture.format.FormatAndPictureInfoFlags & 0x7fu;
    p.primaryReference = picture.primary_ref_frame; p.orderHint = picture.order_hint;
    p.orderHintBits = picture.order_hint_bits; p.interpolation = picture.interp_filter;
    p.tileColumns = picture.tiles.cols; p.tileRows = picture.tiles.rows;
    p.contextUpdateTile = picture.tiles.context_update_id;
    std::memcpy(p.tileWidths, picture.tiles.widths, sizeof(p.tileWidths));
    std::memcpy(p.tileHeights, picture.tiles.heights, sizeof(p.tileHeights));
    static_assert(sizeof(p.motion) == sizeof(picture.frame_refs));
    static_assert(sizeof(p.loop) == sizeof(picture.loop_filter));
    static_assert(sizeof(p.quantization) == sizeof(picture.quantization));
    static_assert(sizeof(p.segmentation) == sizeof(picture.segmentation));
    static_assert(sizeof(p.grain) == sizeof(picture.film_grain));
    std::memcpy(p.motion, picture.frame_refs, sizeof(p.motion));
    for (auto &motion : p.motion) { motion.flags &= 7u; motion.reserved = 0; }
    std::memcpy(&p.loop, &picture.loop_filter, sizeof(p.loop));
    p.loop.flags &= 15u; p.loop.reserved = 0;
    std::memcpy(&p.quantization, &picture.quantization, sizeof(p.quantization));
    p.quantization.flags &= 7u; p.quantization.reserved = 0;
    std::uint8_t cdefFlags = 0;
    std::memcpy(&cdefFlags, &picture.cdef, sizeof(cdefFlags));
    p.cdef = cdefFlags & 15u;
    std::memcpy(p.cdefY, picture.cdef.y_strengths, sizeof(p.cdefY));
    std::memcpy(p.cdefUV, picture.cdef.uv_strengths, sizeof(p.cdefUV));
    std::memcpy(&p.segmentation, &picture.segmentation, sizeof(p.segmentation));
    p.segmentation.flags &= 15u;
    std::memset(p.segmentation.reserved, 0, sizeof(p.segmentation.reserved));
    std::memcpy(&p.grain, &picture.film_grain, sizeof(p.grain));
    p.grain.flags &= 0x1fffu; p.grain.reserved = 0;
    const auto &refs = input.ReferenceFrames;
    if (refs.NumTexture2Ds > 128) return list.error(E_INVALIDARG);
    std::array<DxvaVp9Reference, 8> references{};
    for (unsigned slot = 0; slot != references.size(); ++slot) {
        const auto index = picture.RefFrameMapTextureIndex[slot];
        if (index == 255) continue;
        if (index >= refs.NumTexture2Ds || !refs.hDrvTexture2Ds)
            return list.error(E_INVALIDARG);
        const auto *reference = static_cast<const Resource *>(refs.hDrvTexture2Ds[index].pDrvPrivate);
        const auto slice = refs.pSubresources ? refs.pSubresources[index] : 0u;
        if (!validSurface(reference, *heap, slice) ||
            (reference == referenceOutput && slice == referenceSlice) ||
            (refs.hDrvVideoDecoderHeaps && refs.hDrvVideoDecoderHeaps[index].pDrvPrivate &&
                refs.hDrvVideoDecoderHeaps[index].pDrvPrivate != input.hDrvVideoDecoderHeap.pDrvPrivate))
            return list.error(E_INVALIDARG);
        references[slot] = {reference->identity, slice, 0};
    }
    const auto &compressed = input.CompressedBitstream;
    std::vector<DxvaSliceRange> ranges(count);
    const auto *raw = static_cast<const std::byte *>(slices.data);
    for (UINT i = 0; i != count; ++i) {
        DXVA_Tile_AV1 tile{};
        std::memcpy(&tile, raw + i * sizeof(tile), sizeof(tile));
        if (tile.row >= p.tileRows || tile.column >= p.tileColumns || tile.anchor_frame != 255 ||
            !tile.DataSize || tile.DataOffset > compressed.Size || tile.DataSize > compressed.Size - tile.DataOffset)
            return list.error(E_INVALIDARG);
        auto &range = ranges[UINT(tile.row) * p.tileColumns + tile.column];
        if (range.bytes) return list.error(E_INVALIDARG);
        range = {tile.DataOffset, tile.DataSize};
    }
    list.record([&](CommandStream &stream) {
        const auto session = ensureVideoSession(list, decoder, heap, VideoPacketMode::DxvaAv1);
        if (!session) return;
        const auto tileBytes = ranges.size() * sizeof(DxvaSliceRange);
        auto &packet = stream.reserveCommand<DecodeAv1Command>(CommandOpcode::DecodeAv1, sizeof(DecodeAv1Command) + tileBytes);
        packet.decoder = session;
        packet.bitstream = source.identity;
        packet.output = referenceOutput->identity;
        packet.grainOutput = grainOutput;
        packet.offset = compressed.Offset;
        packet.bytes = compressed.Size;
        packet.outputSlice = referenceSlice;
        packet.grainSlice = grainSlice;
        packet.tileCount = static_cast<UINT>(count);
        packet.picture = p;
        std::memcpy(packet.references, references.data(), sizeof(packet.references));
        std::memcpy(reinterpret_cast<std::byte *>(&packet) + sizeof(packet), ranges.data(), tileBytes);
    });
} catch (const std::bad_alloc &) { list.error(E_OUTOFMEMORY); }

void decodeVp9(CommandList &list, const VideoDecoder &decoder, const VideoDecodeHeap &heap, const Resource &source,
    const Resource &destination, const D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 &input,
    UINT outputSubresource, const DecodeArgument &params, const DecodeArgument &slices)
{
    if (params.bytes != sizeof(DXVA_PicParams_VP9) || slices.bytes != sizeof(DXVA_Slice_VPx_Short))
        return list.error(E_INVALIDARG);
    DXVA_PicParams_VP9 picture{};
    DXVA_Slice_VPx_Short slice{};
    std::memcpy(&picture, params.data, sizeof(picture));
    std::memcpy(&slice, slices.data, sizeof(slice));
    const bool ten = heap->description.format == DXGI_FORMAT_P010;
    if (picture.profile != (ten ? 2 : 0) || picture.BitDepthMinus8Luma != (ten ? 2 : 0) ||
        picture.BitDepthMinus8Chroma != picture.BitDepthMinus8Luma || !picture.subsampling_x ||
        !picture.subsampling_y || picture.extra_plane || picture.width != heap->description.width ||
        picture.height != heap->description.height || picture.CurrPic.bPicEntry == 0xff)
        return list.error(DXGI_ERROR_UNSUPPORTED);
    const auto &compressed = input.CompressedBitstream;
    if (slice.wBadSliceChopping || slice.BSNALunitDataLocation > compressed.Size ||
        slice.SliceBytesInBuffer > compressed.Size - slice.BSNALunitDataLocation ||
        slice.SliceBytesInBuffer <= picture.uncompressed_header_size_byte_aligned ||
        picture.first_partition_size > slice.SliceBytesInBuffer - picture.uncompressed_header_size_byte_aligned)
        return list.error(E_INVALIDARG);
    const auto &refs = input.ReferenceFrames;
    if (refs.NumTexture2Ds > 128) return list.error(E_INVALIDARG);
    std::array<DxvaVp9Reference, 8> references{};
    if (picture.frame_type) {
        for (UINT slot = 0; slot < references.size(); ++slot) {
            const auto entry = picture.ref_frame_map[slot];
            if (entry.bPicEntry == 0xff) continue;
            const UINT index = entry.Index7Bits;
            if (index >= refs.NumTexture2Ds || !refs.hDrvTexture2Ds || !refs.pSubresources)
                return list.error(E_INVALIDARG);
            const auto *reference = static_cast<const Resource *>(refs.hDrvTexture2Ds[index].pDrvPrivate);
            if (!validSurface(reference, *heap, refs.pSubresources[index]) ||
                (reference == &destination && refs.pSubresources[index] == outputSubresource) ||
                (refs.hDrvVideoDecoderHeaps && refs.hDrvVideoDecoderHeaps[index].pDrvPrivate &&
                    refs.hDrvVideoDecoderHeaps[index].pDrvPrivate != input.hDrvVideoDecoderHeap.pDrvPrivate))
                return list.error(E_INVALIDARG);
            references[slot] = {reference->identity, refs.pSubresources[index], 0};
        }
    }
    list.record([&](CommandStream &stream) {
        const auto session = ensureVideoSession(list, decoder, heap, VideoPacketMode::DxvaVp9);
        if (!session) return;
        auto &packet = stream.reserveCommand<DecodeVp9Command>(CommandOpcode::DecodeVp9);
        packet.decoder = session;
        packet.bitstream = source.identity;
        packet.output = destination.identity;
        packet.offset = compressed.Offset + slice.BSNALunitDataLocation;
        packet.bytes = slice.SliceBytesInBuffer;
        packet.outputSlice = outputSubresource;
        packet.flags = static_cast<std::uint8_t>((picture.frame_type ? DxvaVp9Inter : 0) |
            (picture.show_frame ? DxvaVp9ShowFrame : 0) | (picture.intra_only ? DxvaVp9IntraOnly : 0));
        std::memcpy(packet.references, references.data(), sizeof(packet.references));
    });
}

void decodeHevc(CommandList &list, const VideoDecoder &decoder, const VideoDecodeHeap &heap, const Resource &source,
    const Resource &destination, const D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 &input,
    UINT outputSubresource, const DecodeArgument &params, const DecodeArgument &matrix, const DecodeArgument &slices)
{
    const auto expectedChroma = hevcSurfaceChroma(heap->description.format);
    const bool rext = expectedChroma != 1;
    const bool hasRange = params.bytes == sizeof(DXVA_PicParams_HEVC_RangeExt);
    if ((!hasRange && (rext || params.bytes != sizeof(DXVA_PicParams_HEVC))) || !slices.bytes ||
        slices.bytes % sizeof(DXVA_Slice_HEVC_Short) || (matrix.data && matrix.bytes != sizeof(DXVA_Qmatrix_HEVC)))
        return list.error(E_INVALIDARG);
    DXVA_PicParams_HEVC picture{};
    std::memcpy(&picture, params.data, sizeof(picture));
    DxvaHevcRangeExtension rangeExtension{};
    if (rext) {
        DXVA_PicParams_HEVC_RangeExt native{};
        std::memcpy(&native, params.data, sizeof(native));
        if (native.ReservedBits9 || (native.dwRangeExtensionFlags & ~0x7ffu)) return list.error(E_INVALIDARG);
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
        picture.bit_depth_luma_minus8 != hevcSurfaceDepth(heap->description.format) ||
        picture.bit_depth_chroma_minus8 != picture.bit_depth_luma_minus8 || picture.num_short_term_ref_pic_sets > 64 ||
        picture.num_long_term_ref_pics_sps || picture.ucNumDeltaPocsOfRefRpsIdx > 16 ||
        (picture.num_short_term_ref_pic_sets && !list.device->nativeHevcExtendedReferences))
        return list.error(DXGI_ERROR_UNSUPPORTED);
    if (picture.ReservedBits1 || picture.ReservedBits2 || picture.ReservedBits3 || picture.ReservedBits4 ||
        !picture.PicWidthInMinCbsY || !picture.PicHeightInMinCbsY || (picture.scaling_list_enabled_flag && !matrix.data) ||
        picture.sps_max_dec_pic_buffering_minus1 >= heap->maxPictures)
        return list.error(E_INVALIDARG);
    DxvaHevcPicture projected{};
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
        std::memcpy(&scaling, matrix.data, sizeof(scaling));
        std::memcpy(projected.scaling4x4, scaling.ucScalingLists0, sizeof(projected.scaling4x4));
        std::memcpy(projected.scaling8x8, scaling.ucScalingLists1, sizeof(projected.scaling8x8));
        std::memcpy(projected.scaling16x16, scaling.ucScalingLists2, sizeof(projected.scaling16x16));
        std::memcpy(projected.scaling32x32, scaling.ucScalingLists3, sizeof(projected.scaling32x32));
        std::memcpy(projected.scalingDc16x16, scaling.ucScalingListDCCoefSizeID2, sizeof(projected.scalingDc16x16));
        std::memcpy(projected.scalingDc32x32, scaling.ucScalingListDCCoefSizeID3, sizeof(projected.scalingDc32x32));
    }
    const auto count = static_cast<UINT>(slices.bytes / sizeof(DXVA_Slice_HEVC_Short));
    if (count > UINT(projected.minBlockColumns) * projected.minBlockRows) return list.error(E_INVALIDARG);
    const auto &refs = input.ReferenceFrames;
    if (refs.NumTexture2Ds > 128) return list.error(E_INVALIDARG);
    std::array<DxvaHevcReference, DxvaHevcMaxReferences> references{};
    std::array<unsigned, DxvaHevcMaxReferences> compact{};
    compact.fill(DxvaHevcMaxReferences);
    std::uint32_t current = 0, longTerm = 0;
    UINT referenceCount = 0;
    for (UINT i = 0; i != std::size(picture.RefPicList); ++i) {
        const auto entry = picture.RefPicList[i];
        if (entry.Index7Bits == 0x7f) continue;
        const auto index = entry.Index7Bits;
        if (index >= refs.NumTexture2Ds || !refs.hDrvTexture2Ds || !refs.pSubresources)
            return list.error(E_INVALIDARG);
        const auto *reference = static_cast<const Resource *>(refs.hDrvTexture2Ds[index].pDrvPrivate);
        if (!validSurface(reference, *heap, refs.pSubresources[index]) ||
            (reference == &destination && refs.pSubresources[index] == outputSubresource) ||
            (refs.hDrvVideoDecoderHeaps && refs.hDrvVideoDecoderHeaps[index].pDrvPrivate &&
                refs.hDrvVideoDecoderHeaps[index].pDrvPrivate != input.hDrvVideoDecoderHeap.pDrvPrivate))
            return list.error(E_INVALIDARG);
        compact[i] = referenceCount;
        if (entry.AssociatedFlag) longTerm |= 1u << referenceCount;
        references[referenceCount++] = {reference->identity, picture.PicOrderCntValList[i], refs.pSubresources[index]};
    }
    unsigned setIndex = 0;
    for (const auto *set : {picture.RefPicSetStCurrBefore, picture.RefPicSetStCurrAfter, picture.RefPicSetLtCurr}) {
        bool ended = false;
        std::int64_t previous = picture.CurrPicOrderCntVal;
        for (unsigned i = 0; i != 8; ++i) {
            const auto entry = set[i];
            if (entry == 0xff) { ended = true; continue; }
            if (entry >= compact.size() || compact[entry] >= referenceCount) return list.error(E_INVALIDARG);
            if (!projected.shortTermSets) continue;
            const auto bit = 1u << compact[entry];
            const auto poc = references[compact[entry]].poc;
            if (ended || (current & bit) || ((longTerm & bit) != 0) != (setIndex == 2) ||
                (setIndex == 0 && poc >= previous) || (setIndex == 1 && poc <= previous))
                return list.error(E_INVALIDARG);
            previous = poc;
            current |= bit;
        }
        ++setIndex;
    }
    const auto &compressed = input.CompressedBitstream;
    const auto *raw = static_cast<const std::byte *>(slices.data);
    std::uint64_t last = 0;
    for (UINT i = 0; i < count; ++i) {
        DXVA_Slice_HEVC_Short slice{};
        std::memcpy(&slice, raw + i * sizeof(slice), sizeof(slice));
        if (slice.wBadSliceChopping || slice.BSNALunitDataLocation < last || slice.SliceBytesInBuffer < 6 ||
            slice.BSNALunitDataLocation > compressed.Size || slice.SliceBytesInBuffer > compressed.Size - slice.BSNALunitDataLocation)
            return list.error(E_INVALIDARG);
        last = std::uint64_t(slice.BSNALunitDataLocation) + slice.SliceBytesInBuffer;
    }
    list.record([&](CommandStream &stream) {
        const auto session = ensureVideoSession(list, decoder, heap, VideoPacketMode::DxvaHevc);
        if (!session) return;
        const auto rangeBytes = std::uint64_t(count) * sizeof(DxvaSliceRange);
        const auto referenceBytes = std::uint64_t(referenceCount) * sizeof(DxvaHevcReference);
        auto &packet = stream.reserveCommand<DecodeHevcCommand>(CommandOpcode::DecodeHevc,
            sizeof(DecodeHevcCommand) + rangeBytes + referenceBytes + (rext ? DxvaHevcRangeExtensionBytes : 0));
        packet.decoder = session;
        packet.bitstream = source.identity;
        packet.output = destination.identity;
        packet.offset = compressed.Offset;
        packet.bytes = compressed.Size;
        packet.outputSlice = outputSubresource;
        packet.sliceCount = count;
        packet.picture = projected;
        packet.poc = picture.CurrPicOrderCntVal;
        packet.referenceCount = referenceCount;
        if (projected.shortTermSets) packet.referenceFlags = current | (longTerm << DxvaHevcMaxReferences);
        auto *ranges = reinterpret_cast<std::byte *>(&packet) + sizeof(packet);
        for (UINT i = 0; i < count; ++i) {
            DXVA_Slice_HEVC_Short slice{};
            std::memcpy(&slice, raw + i * sizeof(slice), sizeof(slice));
            const DxvaSliceRange range{slice.BSNALunitDataLocation, slice.SliceBytesInBuffer};
            std::memcpy(ranges + i * sizeof(range), &range, sizeof(range));
        }
        std::memcpy(ranges + rangeBytes, references.data(), static_cast<std::size_t>(referenceBytes));
        if (rext) std::memcpy(ranges + rangeBytes + referenceBytes, &rangeExtension, sizeof(rangeExtension));
    });
}

HRESULT projectPicture(const DXVA_PicParams_H264 &picture, const DXVA_Qmatrix_H264 &matrix, const VideoDecodeHeapState &heap,
    DxvaAvcPicture &projected)
{
    if (picture.field_pic_flag || picture.MbaffFrameFlag || !picture.frame_mbs_only_flag ||
        picture.residual_colour_transform_flag || picture.sp_for_switch_flag || picture.chroma_format_idc != 1 ||
        picture.bit_depth_luma_minus8 || picture.bit_depth_chroma_minus8 || picture.num_slice_groups_minus1 ||
        picture.pic_order_cnt_type == 1 || picture.NonExistingFrameFlags || (picture.Reserved16Bits & 15) > 3)
        return DXGI_ERROR_UNSUPPORTED;
    if (picture.wFrameWidthInMbsMinus1 != (heap.description.width - 1) / 16 ||
        picture.wFrameHeightInMbsMinus1 != (heap.description.height - 1) / 16 ||
        picture.log2_max_frame_num_minus4 > 12 || picture.pic_order_cnt_type > 2 ||
        (!picture.pic_order_cnt_type && picture.log2_max_pic_order_cnt_lsb_minus4 > 12) ||
        picture.num_ref_frames > 16 || picture.num_ref_idx_l0_active_minus1 >= 32 ||
        picture.num_ref_idx_l1_active_minus1 >= 32 || picture.weighted_bipred_idc > 2)
        return E_INVALIDARG;
    projected.macroblockWidth = static_cast<std::uint16_t>(picture.wFrameWidthInMbsMinus1 + 1);
    projected.macroblockHeight = static_cast<std::uint16_t>(picture.wFrameHeightInMbsMinus1 + 1);
    projected.referenceFrames = static_cast<std::uint8_t>((std::min)(UINT(picture.num_ref_frames), heap.maxPictures - 1));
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
    return S_OK;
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
    if (!avc) {
        decodeVp9(*list, decoder, heap, *source, *decodeOutput, *input, decodeSlice, params, slices);
        return copyDisplayOutput();
    }
    if (params.bytes != sizeof(DXVA_PicParams_H264) || matrix.bytes != sizeof(DXVA_Qmatrix_H264) || !slices.bytes ||
        slices.bytes % sizeof(DXVA_Slice_H264_Short)) return list->error(E_INVALIDARG);
    DXVA_PicParams_H264 picture{};
    DXVA_Qmatrix_H264 scaling{};
    std::memcpy(&picture, params.data, sizeof(picture));
    std::memcpy(&scaling, matrix.data, sizeof(scaling));
    DxvaAvcPicture projected{};
    const auto projection = projectPicture(picture, scaling, *heap, projected);
    if (FAILED(projection)) return list->error(projection);
    const auto count = static_cast<UINT>(slices.bytes / sizeof(DXVA_Slice_H264_Short));
    if (count > UINT(projected.macroblockWidth) * projected.macroblockHeight) return list->error(E_INVALIDARG);

    const auto &refs = input->ReferenceFrames;
    if (refs.NumTexture2Ds > 128 || (picture.UsedForReferenceFlags && (!refs.hDrvTexture2Ds || !refs.pSubresources)))
        return list->error(E_INVALIDARG);
    std::array<DxvaAvcReference, 16> references{};
    std::uint16_t referenceCount = 0;
    for (UINT i = 0; i < 16; ++i) {
        const auto used = (picture.UsedForReferenceFlags >> (2 * i)) & 3u;
        if (!used) continue;
        const UINT index = picture.RefFrameList[i].Index7Bits;
        if (used != 3 || index >= refs.NumTexture2Ds || referenceCount + 1u >= heap->maxPictures)
            return list->error(E_INVALIDARG);
        const auto *reference = static_cast<const Resource *>(refs.hDrvTexture2Ds[index].pDrvPrivate);
        if (!validSurface(reference, *heap, refs.pSubresources[index]) ||
            (reference == decodeOutput && refs.pSubresources[index] == decodeSlice) ||
            (refs.hDrvVideoDecoderHeaps && refs.hDrvVideoDecoderHeaps[index].pDrvPrivate &&
                refs.hDrvVideoDecoderHeaps[index].pDrvPrivate != input->hDrvVideoDecoderHeap.pDrvPrivate))
            return list->error(E_INVALIDARG);
        references[referenceCount++] = {reference->identity, picture.FieldOrderCntList[i][0],
            picture.FieldOrderCntList[i][1], refs.pSubresources[index], picture.FrameNumList[i],
            static_cast<std::uint8_t>(picture.RefFrameList[i].AssociatedFlag), 0};
    }
    const auto *raw = static_cast<const std::byte *>(slices.data);
    std::uint64_t last = 0;
    for (UINT i = 0; i < count; ++i) {
        DXVA_Slice_H264_Short slice{};
        std::memcpy(&slice, raw + i * sizeof(slice), sizeof(slice));
        if (slice.wBadSliceChopping || slice.BSNALunitDataLocation < last || slice.SliceBytesInBuffer < 5 ||
            slice.BSNALunitDataLocation > compressed.Size || slice.SliceBytesInBuffer > compressed.Size - slice.BSNALunitDataLocation)
            return list->error(E_INVALIDARG);
        last = std::uint64_t(slice.BSNALunitDataLocation) + slice.SliceBytesInBuffer;
    }
    list->record([&](CommandStream &stream) {
        const auto session = ensureVideoSession(*list, decoder, heap, VideoPacketMode::DxvaAvc);
        if (!session) return;
        const auto rangeBytes = std::uint64_t(count) * sizeof(DxvaSliceRange);
        const auto referenceBytes = std::uint64_t(referenceCount) * sizeof(DxvaAvcReference);
        auto &packet = stream.reserveCommand<DecodeAvcCommand>(CommandOpcode::DecodeAvc,
            sizeof(DecodeAvcCommand) + rangeBytes + referenceBytes);
        packet.decoder = session;
        packet.bitstream = source->identity;
        packet.output = decodeOutput->identity;
        packet.offset = compressed.Offset;
        packet.bytes = compressed.Size;
        packet.outputSlice = decodeSlice;
        packet.sliceCount = count;
        packet.picture = projected;
        packet.topOrder = picture.CurrFieldOrderCnt[0];
        packet.bottomOrder = picture.CurrFieldOrderCnt[1];
        packet.frameNumber = picture.frame_num;
        packet.referenceCount = referenceCount;
        packet.referencePicture = static_cast<std::uint8_t>(picture.RefPicFlag);
        auto *ranges = reinterpret_cast<std::byte *>(&packet) + sizeof(packet);
        for (UINT i = 0; i < count; ++i) {
            DXVA_Slice_H264_Short slice{};
            std::memcpy(&slice, raw + i * sizeof(slice), sizeof(slice));
            const DxvaSliceRange range{slice.BSNALunitDataLocation, slice.SliceBytesInBuffer};
            std::memcpy(ranges + i * sizeof(range), &range, sizeof(range));
        }
        std::memcpy(ranges + rangeBytes, references.data(), static_cast<std::size_t>(referenceBytes));
    });
    copyDisplayOutput();
}

}

UINT nativeVideoFeatureVersion(Device &device)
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
        if (device.nativeVideoProfiles)
            device.nativeVideoVersion = device.interfaceVersion >= D3D12DDI_SUPPORTED_0095 ?
                D3D12DDI_FEATURE_VERSION_VIDEO_0099_0 : D3D12DDI_FEATURE_VERSION_VIDEO_0094_0;
    });
    return device.nativeVideoVersion;
}

bool nativeEncodeFormat(Device &device, DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_NV12 && encodeProfileMask(device);
}

bool encoderDescription(D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec, const D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 &profile,
    DXGI_FORMAT format, VideoCodecDescription &description, VideoEncoderConfiguration &options)
{
    if (codec != avcEncoder || (format != DXGI_FORMAT_NV12 && format != DXGI_FORMAT_UNKNOWN) ||
        profile.DataSize != sizeof(*profile.pH264Profile) || !profile.pH264Profile ||
        (*profile.pH264Profile != avcMain && *profile.pH264Profile != avcHigh)) return false;
    description = {VideoDirection::Encode, videoFourcc('a','v','c','1'), DXGI_FORMAT_NV12, 1920, 1080, 30, 1, 4000000};
    options = {};
    options.avcProfile = *profile.pH264Profile == avcMain ? VideoAvcProfile::Main : VideoAvcProfile::High;
    options.options = VideoEncoderLowLatency;
    options.lowLatency = 1;
    return true;
}

bool encoderConfiguration(D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec,
    const D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_0082_0 &config, VideoEncoderConfiguration &options)
{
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
    if (rate.Mode == D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CQP) {
        D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_CQP_0080 qp{};
        if (flags || !read(params.pConfiguration_CQP, params.pConfiguration_CQP1, qp) ||
            qp.ConstantQP_FullIntracodedFrame > 51 || qp.ConstantQP_InterPredictedFrame_PrevRefOnly > 51) return false;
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
            if (control.MinQP > control.MaxQP || control.MaxQP > 51) return false;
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
    if (nativeVideoFeatureVersion(device))
        for (UINT i = 0; i != std::size(profiles); ++i)
            if ((device.nativeVideoProfiles & (1u << i)) && profileFormat(profiles[i], format)) return true;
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
