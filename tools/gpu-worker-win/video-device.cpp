#include "video-codec.h"

#include <algorithm>
#include <cstring>
#include <dxgi.h>

namespace asb {

void VideoDevice::discover(VkInstance instance, VkPhysicalDevice adapter, PFN_vkGetInstanceProcAddr proc, UINT graphicsFamily,
                           const std::vector<VkExtensionProperties> &extensions, std::vector<const char *> &enabled,
                           std::vector<VkDeviceQueueCreateInfo> &queues)
{
    *this = {};
    physical = adapter;
    graphics = graphicsFamily;
    const auto has = [&](const char *name) {
        return std::any_of(extensions.begin(), extensions.end(), [&](const auto &entry) {
            return !std::strcmp(name, entry.extensionName);
        });
    };
    if (!has(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) || !has(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) return;
    const bool canDecode = has(VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME);
    const struct {
        VkVideoCodecOperationFlagBitsKHR operation;
        const char *extension;
    } decoders[] = {
        {VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME},
        {VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME},
        {VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME},
        {VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME},
    };
    const bool canEncode = has(VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME) && has(VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME);
    const bool canEncodeHevc = has(VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME) && has(VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME);
    const bool canEncodeAv1 = has(VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME) && has(VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME);
    if ((!canDecode && !canEncode && !canEncodeHevc && !canEncodeAv1) || queues.empty()) return;
    const auto families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties2>(
        proc(instance, "vkGetPhysicalDeviceQueueFamilyProperties2"));
    const auto features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(proc(instance, "vkGetPhysicalDeviceFeatures2"));
    const auto getMemory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        proc(instance, "vkGetPhysicalDeviceMemoryProperties"));
    capabilities = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR>(
        proc(instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR"));
    formats = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR>(
        proc(instance, "vkGetPhysicalDeviceVideoFormatPropertiesKHR"));
    imageFormats = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        proc(instance, "vkGetPhysicalDeviceImageFormatProperties2"));
    if (!families || !features || !getMemory || !capabilities || !formats || !imageFormats) return;
    VkPhysicalDeviceSynchronization2Features sync{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR vp9{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR};
    if (canDecode && has(VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME)) sync.pNext = &vp9;
    VkPhysicalDeviceYcbcr2Plane444FormatsFeaturesEXT yuv444{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_YCBCR_2_PLANE_444_FORMATS_FEATURES_EXT, sync.pNext};
    if (canDecode && has(VK_EXT_YCBCR_2PLANE_444_FORMATS_EXTENSION_NAME)) sync.pNext = &yuv444;
    VkPhysicalDeviceVideoEncodeAV1FeaturesKHR av1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_AV1_FEATURES_KHR, sync.pNext};
    if (canEncodeAv1) sync.pNext = &av1;
    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &sync};
    features(physical, &supported);
    if (!sync.synchronization2) return;

    UINT count = 0;
    families(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties2> properties(count);
    std::vector<VkQueueFamilyVideoPropertiesKHR> video(count);
    std::vector<VkQueueFamilyQueryResultStatusPropertiesKHR> status(count);
    for (UINT i = 0; i < count; ++i) {
        status[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_QUERY_RESULT_STATUS_PROPERTIES_KHR;
        video[i] = {VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR, &status[i]};
        properties[i] = {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2, &video[i]};
    }
    families(physical, &count, properties.data());
    for (UINT i = 0; i < count; ++i) {
        const auto &family = properties[i].queueFamilyProperties;
        if (!family.queueCount || !status[i].queryResultStatusSupport) continue;
        const auto operations = video[i].videoCodecOperations;
        if (canDecode && (family.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR)) {
            for (const auto &codec : decoders) {
                if (!(operations & codec.operation) || !has(codec.extension) || (decodeOperations & codec.operation) ||
                    (codec.operation == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR && !vp9.videoDecodeVP9)) continue;
                decodeOperations |= codec.operation;
                decodeFamilies[codec.operation] = i;
            }
        }
        if (av1.videoEncodeAV1 && encodeAv1 == UINT_MAX && (family.queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) &&
            (operations & VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR)) encodeAv1 = i;
        if (canEncodeHevc && encodeHevc == UINT_MAX && (family.queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) &&
            (operations & VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR)) encodeHevc = i;
        if (canEncode && encode == UINT_MAX && (family.queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) &&
            (operations & VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)) encode = i;
    }
    if (!available()) return;
    getMemory(physical, &memory);
    const auto enable = [&](const char *name) {
        if (std::none_of(enabled.begin(), enabled.end(), [&](const char *entry) { return !std::strcmp(name, entry); }))
            enabled.push_back(name);
    };
    enable(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME);
    enable(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
    if (decodeOperations) {
        enable(VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME);
        for (const auto &codec : decoders) if (decodeOperations & codec.operation) enable(codec.extension);
        extendedStorage = supported.features.shaderStorageImageExtendedFormats != 0;
        packed444 = (decodeOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) && yuv444.ycbcr2plane444Formats;
        if (packed444) enable(VK_EXT_YCBCR_2PLANE_444_FORMATS_EXTENSION_NAME);
    }
    if (encode != UINT_MAX || encodeHevc != UINT_MAX || encodeAv1 != UINT_MAX) enable(VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME);
    if (encode != UINT_MAX) enable(VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME);
    if (encodeAv1 != UINT_MAX) enable(VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME);
    if (encodeHevc != UINT_MAX) enable(VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME);
    const auto requestQueue = [&](UINT family) {
        if (family == UINT_MAX || std::any_of(queues.begin(), queues.end(), [&](const auto &queue) {
            return queue.queueFamilyIndex == family;
        })) return;
        queues.push_back({VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, queues.front().pQueuePriorities});
    };
    for (const auto &codec : decoders) if (decodeOperations & codec.operation) requestQueue(decodeFamilies[codec.operation]);
    requestQueue(encode);
    requestQueue(encodeHevc);
    requestQueue(encodeAv1);
}

HRESULT VideoCodec::configure(const VideoCodecDescription &desc, const VideoEncoderConfiguration &config)
try {
    if (session || resources) return E_UNEXPECTED;
    heapBytes = capacity = alignment = 0;
    const bool decode = desc.direction == VideoDirection::Decode;
    const auto chroma = hevcSurfaceChroma(desc.format);
    const bool ten = hevcSurfaceDepth(desc.format) != 0;
    packedFormat = packedVideoFormat(desc.format);
    if (packedFormat) {
        if (!decode || desc.codec != videoFourcc('h','v','c','1') || (chroma == 3 && !host.packed444) ||
            (ten && !host.extendedStorage)) return DXGI_ERROR_UNSUPPORTED;
    } else if (desc.format != DXGI_FORMAT_NV12 && desc.format != DXGI_FORMAT_P010) return DXGI_ERROR_UNSUPPORTED;
    if ((!decode && desc.direction != VideoDirection::Encode) ||
        !desc.width || !desc.height || ((desc.width | desc.height) & 1u) || desc.width > 8192 || desc.height > 8192 ||
        !desc.frameRateNumerator || !desc.frameRateDenominator) return DXGI_ERROR_UNSUPPORTED;
    description = desc;
    options = config;
    const VkVideoComponentBitDepthFlagsKHR depth = ten ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    pictureFormat = ten ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    VkVideoDecodeH264CapabilitiesKHR avc{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
    VkVideoDecodeH265CapabilitiesKHR hevc{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR};
    VkVideoDecodeVP9CapabilitiesKHR vp9{VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR};
    VkVideoDecodeCapabilitiesKHR decodeCaps{VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR};
    profile = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, nullptr, VK_VIDEO_CODEC_OPERATION_NONE_KHR,
        VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, depth, depth};
    caps = {VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};
    const char *header = nullptr;
    UINT version = 0;
    if (decode) {
        if (desc.frameRateNumerator > 1000000 || config.customized()) return DXGI_ERROR_UNSUPPORTED;
        caps.pNext = &decodeCaps;
        switch (desc.codec) {
        case videoFourcc('a','v','c','1'):
            if (ten) return DXGI_ERROR_UNSUPPORTED;
            profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
            decodeProfile = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR, nullptr, STD_VIDEO_H264_PROFILE_IDC_HIGH,
                VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR};
            profile.pNext = &decodeProfile;
            decodeCaps.pNext = &avc;
            header = VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME;
            version = VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_SPEC_VERSION;
            slots = 17;
            break;
        case videoFourcc('h','v','c','1'):
            profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
            if (chroma == 2) {
                profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
                pictureFormat = ten ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_422_UNORM;
            } else if (chroma == 3) {
                profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
                pictureFormat = ten ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_444_UNORM;
            }
            hevcProfile = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR, nullptr,
                packedFormat ? STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS :
                ten ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10 : STD_VIDEO_H265_PROFILE_IDC_MAIN};
            profile.pNext = &hevcProfile;
            decodeCaps.pNext = &hevc;
            header = VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME;
            version = VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_SPEC_VERSION;
            slots = 16;
            break;
        case videoFourcc('v','p','0','9'):
            profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
            vp9Profile = {VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR, nullptr,
                ten ? STD_VIDEO_VP9_PROFILE_2 : STD_VIDEO_VP9_PROFILE_0};
            profile.pNext = &vp9Profile;
            decodeCaps.pNext = &vp9;
            header = VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_EXTENSION_NAME;
            version = VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_SPEC_VERSION;
            slots = 9;
            break;
        case videoFourcc('a','v','0','1'):
            profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
            av1Profile = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR, nullptr, STD_VIDEO_AV1_PROFILE_MAIN, VK_TRUE};
            av1Caps = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR};
            profile.pNext = &av1Profile;
            decodeCaps.pNext = &av1Caps;
            header = VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_EXTENSION_NAME;
            version = VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_SPEC_VERSION;
            slots = 9;
            break;
        default: return DXGI_ERROR_UNSUPPORTED;
        }
        if (!(host.decodeOperations & profile.videoCodecOperation)) return DXGI_ERROR_UNSUPPORTED;
        family = host.decodeFamilies[profile.videoCodecOperation];
    } else if (desc.codec == videoFourcc('a','v','0','1')) {
        if (host.encodeAv1 == UINT_MAX) return DXGI_ERROR_UNSUPPORTED;
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
        family = host.encodeAv1;
        slots = 2;
        header = VK_STD_VULKAN_VIDEO_CODEC_AV1_ENCODE_EXTENSION_NAME;
        version = VK_STD_VULKAN_VIDEO_CODEC_AV1_ENCODE_SPEC_VERSION;
        encodeAv1Profile = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR, nullptr, STD_VIDEO_AV1_PROFILE_MAIN};
        profile.pNext = &encodeAv1Profile;
        encodeAv1Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR};
        encodeCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR, &encodeAv1Caps};
        caps.pNext = &encodeCaps;
    } else if (desc.codec == videoFourcc('h','v','c','1')) {
        if (host.encodeHevc == UINT_MAX) return DXGI_ERROR_UNSUPPORTED;
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        family = host.encodeHevc;
        slots = 2;
        header = VK_STD_VULKAN_VIDEO_CODEC_H265_ENCODE_EXTENSION_NAME;
        version = VK_STD_VULKAN_VIDEO_CODEC_H265_ENCODE_SPEC_VERSION;
        encodeHevcProfile = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR, nullptr,
            ten ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10 : STD_VIDEO_H265_PROFILE_IDC_MAIN};
        profile.pNext = &encodeHevcProfile;
        h265Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
        encodeCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR, &h265Caps};
        caps.pNext = &encodeCaps;
    } else {
        if (host.encode == UINT_MAX || ten || desc.codec != videoFourcc('a','v','c','1')) return DXGI_ERROR_UNSUPPORTED;
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        family = host.encode;
        slots = 2;
        header = VK_STD_VULKAN_VIDEO_CODEC_H264_ENCODE_EXTENSION_NAME;
        version = VK_STD_VULKAN_VIDEO_CODEC_H264_ENCODE_SPEC_VERSION;
        encodeProfile = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR, nullptr,
            config.avcProfile == VideoAvcProfile::High ? STD_VIDEO_H264_PROFILE_IDC_HIGH : STD_VIDEO_H264_PROFILE_IDC_MAIN};
        profile.pNext = &encodeProfile;
        h264Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
        encodeCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR, &h264Caps};
        caps.pNext = &encodeCaps;
    }
    auto result = host.capabilities(host.physical, &profile, &caps);
    if (result != VK_SUCCESS && profile.pNext == &av1Profile) {
        av1Profile.filmGrainSupport = VK_FALSE;
        result = host.capabilities(host.physical, &profile, &caps);
    }
    caps.pNext = nullptr;
    activeReferences = profile.pNext == &vp9Profile ? 3u : profile.pNext == &av1Profile ? 7u : slots - 1;
    if (result != VK_SUCCESS || std::strcmp(caps.stdHeaderVersion.extensionName, header) ||
        caps.stdHeaderVersion.specVersion < version || caps.maxDpbSlots < slots ||
        caps.maxActiveReferencePictures < activeReferences || !caps.minBitstreamBufferSizeAlignment ||
        !caps.minBitstreamBufferOffsetAlignment || desc.width < caps.minCodedExtent.width ||
        desc.height < caps.minCodedExtent.height) return DXGI_ERROR_UNSUPPORTED;
    caps.stdHeaderVersion.specVersion = version;
    if (decode) {
        coincident = (decodeCaps.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR) != 0;
        if ((!coincident && !(decodeCaps.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR)) ||
            avc.maxLevelIdc > STD_VIDEO_H264_LEVEL_IDC_6_2) return DXGI_ERROR_UNSUPPORTED;
        maxDecodeLevelHevc = hevc.maxLevelIdc;
    }
    if (profile.pNext == &decodeProfile) {
        maxDecodeLevel = avc.maxLevelIdc;
        static_assert(avcLevels[1].idc == 9 && std::size(avcLevels) == STD_VIDEO_H264_LEVEL_IDC_6_2 + 2);
        const auto &limit = avcLevels[maxDecodeLevel == STD_VIDEO_H264_LEVEL_IDC_1_0 ? 0 : UINT(maxDecodeLevel) + 1];
        if (!limit.supports(desc, (desc.width + 15) / 16, (desc.height + 15) / 16, 1)) return DXGI_ERROR_UNSUPPORTED;
    } else if (!decode && !(profile.pNext == &encodeAv1Profile ? supportsAv1Encode() :
                            profile.pNext == &encodeHevcProfile ? supportsHevcEncode() : supportsAvcEncode()))
        return DXGI_ERROR_UNSUPPORTED;

    const auto align = [](UINT size, UINT granularity) {
        const auto unit = std::max(16u, granularity);
        return ((size - 1) / unit + 1) * unit;
    };
    auto granularity = decode ? caps.pictureAccessGranularity : encodeCaps.encodeInputPictureGranularity;
    if (profile.pNext == &encodeHevcProfile) {
        granularity.width = std::max(32u, granularity.width);
        granularity.height = std::max(32u, granularity.height);
    }
    extent = {align(desc.width, granularity.width), align(desc.height, granularity.height)};
    if (extent.width > caps.maxCodedExtent.width || extent.height > caps.maxCodedExtent.height)
        return DXGI_ERROR_UNSUPPORTED;

    if (!decode) {
        const auto unitX = std::max(16u, granularity.width), unitY = std::max(16u, granularity.height);
        limits = {std::uint16_t((caps.minCodedExtent.width + 1) & ~1u),
                  std::uint16_t((caps.minCodedExtent.height + 1) & ~1u),
                  std::uint16_t(std::min(4096u, caps.maxCodedExtent.width / unitX * unitX)),
                  std::uint16_t(std::min(2160u, caps.maxCodedExtent.height / unitY * unitY))};
        if (profile.pNext == &encodeAv1Profile) {
            const auto minTile = encodeAv1Caps.minTileSize, maxTile = encodeAv1Caps.maxTileSize;
            limits.minWidth = std::uint16_t((std::max<UINT>(minTile.width, limits.minWidth) + 7) & ~7u);
            limits.minHeight = std::uint16_t((std::max<UINT>(minTile.height, limits.minHeight) + 7) & ~7u);
            limits.maxWidth = std::uint16_t(std::min<UINT>(maxTile.width, limits.maxWidth) & ~7u);
            limits.maxHeight = std::uint16_t(std::min<UINT>(maxTile.height, limits.maxHeight) & ~7u);
        }
    }

    const VkVideoProfileListInfoKHR list{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &profile};
    const auto supported = [&](VkImageUsageFlags usage, UINT layers) {
        const VkImageCreateFlags flags = (usage & VK_IMAGE_USAGE_SAMPLED_BIT) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
        const VkPhysicalDeviceVideoFormatInfoKHR query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &list, usage};
        UINT count = 0;
        if (host.formats(host.physical, &query, &count, nullptr) != VK_SUCCESS || !count) return false;
        std::vector<VkVideoFormatPropertiesKHR> formats(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
        if (host.formats(host.physical, &query, &count, formats.data()) != VK_SUCCESS ||
            std::none_of(formats.begin(), formats.begin() + count, [&](const auto &format) {
                return format.format == pictureFormat && format.imageType == VK_IMAGE_TYPE_2D &&
                    format.imageTiling == VK_IMAGE_TILING_OPTIMAL && (format.imageUsageFlags & usage) == usage &&
                    (format.imageCreateFlags & flags) == flags;
            })) return false;
        const VkPhysicalDeviceImageFormatInfo2 image{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &list,
            pictureFormat, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, flags};
        VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        const auto &imageLimits = properties.imageFormatProperties;
        return host.imageFormats(host.physical, &image, &properties) == VK_SUCCESS && imageLimits.maxArrayLayers >= layers &&
            imageLimits.maxExtent.width >= extent.width && imageLimits.maxExtent.height >= extent.height &&
            (imageLimits.sampleCounts & VK_SAMPLE_COUNT_1_BIT);
    };
    if (packedFormat) {
        const VkPhysicalDeviceImageFormatInfo2 image{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            nullptr, packedFormat, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT, 0};
        VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        const auto &size = properties.imageFormatProperties.maxExtent;
        if (host.imageFormats(host.physical, &image, &properties) != VK_SUCCESS ||
            size.width < desc.width / (chroma == 2 ? 2 : 1) || size.height < desc.height) return DXGI_ERROR_UNSUPPORTED;
    }
    const auto outputUsage = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
        (packedFormat ? VK_IMAGE_USAGE_SAMPLED_BIT : VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (coincident) {
        if (!supported(VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | outputUsage, slots)) return DXGI_ERROR_UNSUPPORTED;
    } else if (!supported(decode ? outputUsage :
                           VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 1) ||
        !supported(decode ? VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR : VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR, slots))
        return DXGI_ERROR_UNSUPPORTED;
    alignment = caps.minBitstreamBufferSizeAlignment;
    const VkDeviceSize maximum = 64ull * 1024 * 1024 + (profile.pNext == &av1Profile ? 65536 : 0);
    capacity = ((maximum - 1) / alignment + 1) * alignment;
    const auto planeBytes = VkDeviceSize(extent.width) * extent.height * (ten ? 2 : 1);
    const auto pictureBytes = planeBytes + (chroma == 1 ? planeBytes / 2 : chroma == 2 ? planeBytes : 2 * planeBytes);
    heapBytes = capacity + pictureBytes * (slots + (!coincident || av1Profile.filmGrainSupport));
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

}
