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
    const bool canDecode = has(VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME) && has(VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME);
    const bool canEncode = has(VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME) && has(VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME);
    if ((!canDecode && !canEncode) || queues.empty()) return;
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
        if (canDecode && decode == UINT_MAX && (family.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) &&
            (operations & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR)) decode = i;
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
    if (decode != UINT_MAX) {
        enable(VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME);
        enable(VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME);
    }
    if (encode != UINT_MAX) {
        enable(VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME);
        enable(VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME);
    }
    for (const auto family : {decode, encode}) {
        if (family == UINT_MAX || std::any_of(queues.begin(), queues.end(), [&](const auto &queue) {
            return queue.queueFamilyIndex == family;
        })) continue;
        queues.push_back({VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, queues.front().pQueuePriorities});
    }
}

HRESULT VideoCodec::configure(const VideoCodecDescription &desc, const VideoEncoderConfiguration &config)
try {
    if (session || resources) return E_UNEXPECTED;
    heapBytes = capacity = alignment = 0;
    const bool decode = desc.direction == VideoDirection::Decode;
    if ((!decode && desc.direction != VideoDirection::Encode) || desc.codec != videoFourcc('a', 'v', 'c', '1') ||
        desc.format != DXGI_FORMAT_NV12 || !desc.width || !desc.height || ((desc.width | desc.height) & 1u) ||
        desc.width > 8192 || desc.height > 8192 || !desc.frameRateNumerator || !desc.frameRateDenominator ||
        (decode ? host.decode : host.encode) == UINT_MAX)
        return DXGI_ERROR_UNSUPPORTED;
    description = desc;
    options = config;
    VkVideoDecodeH264CapabilitiesKHR avc{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
    VkVideoDecodeCapabilitiesKHR decodeCaps{VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, &avc};
    profile = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, nullptr,
        decode ? VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR : VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR,
        VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR};
    caps = {VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};
    if (decode) {
        if (desc.frameRateNumerator > 1000000 || config.customized()) return DXGI_ERROR_UNSUPPORTED;
        decodeProfile = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR, nullptr, STD_VIDEO_H264_PROFILE_IDC_HIGH,
            VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR};
        profile.pNext = &decodeProfile;
        caps.pNext = &decodeCaps;
    } else {
        encodeProfile = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR, nullptr,
            config.avcProfile == VideoAvcProfile::High ? STD_VIDEO_H264_PROFILE_IDC_HIGH : STD_VIDEO_H264_PROFILE_IDC_MAIN};
        profile.pNext = &encodeProfile;
        h264Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
        encodeCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR, &h264Caps};
        caps.pNext = &encodeCaps;
    }
    const auto result = host.capabilities(host.physical, &profile, &caps);
    caps.pNext = nullptr;
    const UINT slots = decode ? 17u : 2u;
    const auto *header = decode ? VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME :
                                  VK_STD_VULKAN_VIDEO_CODEC_H264_ENCODE_EXTENSION_NAME;
    const auto version = decode ? VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_SPEC_VERSION :
                                  VK_STD_VULKAN_VIDEO_CODEC_H264_ENCODE_SPEC_VERSION;
    if (result != VK_SUCCESS || std::strcmp(caps.stdHeaderVersion.extensionName, header) ||
        caps.stdHeaderVersion.specVersion < version || caps.maxDpbSlots < slots ||
        caps.maxActiveReferencePictures < slots - 1 || !caps.minBitstreamBufferSizeAlignment ||
        !caps.minBitstreamBufferOffsetAlignment || desc.width < caps.minCodedExtent.width ||
        desc.height < caps.minCodedExtent.height) return DXGI_ERROR_UNSUPPORTED;
    caps.stdHeaderVersion.specVersion = version;
    if (decode) {
        coincident = (decodeCaps.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR) != 0;
        if ((!coincident && !(decodeCaps.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR)) ||
            avc.maxLevelIdc > STD_VIDEO_H264_LEVEL_IDC_6_2) return DXGI_ERROR_UNSUPPORTED;
        maxDecodeLevel = avc.maxLevelIdc;
        static_assert(avcLevels[1].idc == 9 && std::size(avcLevels) == STD_VIDEO_H264_LEVEL_IDC_6_2 + 2);
        const auto &limit = avcLevels[maxDecodeLevel == STD_VIDEO_H264_LEVEL_IDC_1_0 ? 0 : UINT(maxDecodeLevel) + 1];
        if (!limit.supports(desc, (desc.width + 15) / 16, (desc.height + 15) / 16, 1)) return DXGI_ERROR_UNSUPPORTED;
    } else if (!supportsAvcEncode()) return DXGI_ERROR_UNSUPPORTED;

    const auto align = [](UINT size, UINT granularity) {
        const auto unit = std::max(16u, granularity);
        return ((size - 1) / unit + 1) * unit;
    };
    const auto granularity = decode ? caps.pictureAccessGranularity : encodeCaps.encodeInputPictureGranularity;
    extent = {align(desc.width, granularity.width), align(desc.height, granularity.height)};
    if (extent.width > caps.maxCodedExtent.width || extent.height > caps.maxCodedExtent.height)
        return DXGI_ERROR_UNSUPPORTED;

    if (!decode) {
        const auto unitX = std::max(16u, granularity.width), unitY = std::max(16u, granularity.height);
        limits = {std::uint16_t((caps.minCodedExtent.width + 1) & ~1u),
                  std::uint16_t((caps.minCodedExtent.height + 1) & ~1u),
                  std::uint16_t(std::min(4096u, caps.maxCodedExtent.width / unitX * unitX)),
                  std::uint16_t(std::min(2160u, caps.maxCodedExtent.height / unitY * unitY))};
    }

    const VkVideoProfileListInfoKHR list{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &profile};
    const auto supported = [&](VkImageUsageFlags usage, UINT layers) {
        constexpr auto nv12 = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        const VkPhysicalDeviceVideoFormatInfoKHR query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &list, usage};
        UINT count = 0;
        if (host.formats(host.physical, &query, &count, nullptr) != VK_SUCCESS || !count) return false;
        std::vector<VkVideoFormatPropertiesKHR> formats(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
        if (host.formats(host.physical, &query, &count, formats.data()) != VK_SUCCESS ||
            std::none_of(formats.begin(), formats.begin() + count, [&](const auto &format) {
                return format.format == nv12 && format.imageType == VK_IMAGE_TYPE_2D &&
                    format.imageTiling == VK_IMAGE_TILING_OPTIMAL && (format.imageUsageFlags & usage) == usage;
            })) return false;
        const VkPhysicalDeviceImageFormatInfo2 image{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &list,
            nv12, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0};
        VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        const auto &imageLimits = properties.imageFormatProperties;
        return host.imageFormats(host.physical, &image, &properties) == VK_SUCCESS && imageLimits.maxArrayLayers >= layers &&
            imageLimits.maxExtent.width >= extent.width && imageLimits.maxExtent.height >= extent.height &&
            (imageLimits.sampleCounts & VK_SAMPLE_COUNT_1_BIT);
    };
    if (coincident) {
        if (!supported(VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT, slots)) return DXGI_ERROR_UNSUPPORTED;
    } else if (!supported(decode ? VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT :
                           VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 1) ||
        !supported(decode ? VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR : VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR, slots))
        return DXGI_ERROR_UNSUPPORTED;
    alignment = caps.minBitstreamBufferSizeAlignment;
    constexpr VkDeviceSize maximum = 64ull * 1024 * 1024;
    capacity = ((maximum - 1) / alignment + 1) * alignment;
    heapBytes = capacity + VkDeviceSize(extent.width) * extent.height * 3 / 2 * (slots + !coincident);
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

}
