#include "vulkan-device.h"
#include "../transport/hdv-gpu.h"
#include "../transport/command-stream.h"
#include "../transport/dxbc-converter.h"
#include "../transport/sparse-tiles.h"
#include "../transport/worker-graph.h"
#include "spirv.h"
#include <dxgi.h>
#include "../transport/asb_gpu_display.h"
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_win32.h>
#include "raytracing-geometry.h"
#include "video-decoder.h"
#include <DirectXPackedVector.h>
#include <chrono>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <tuple>
#include <utility>
#include <unordered_set>

namespace asb {
namespace {

DeviceReply failure(HRESULT status, UINT line = __builtin_LINE(), const char *call = __builtin_FUNCTION())
{
    TraceLoggingWrite(vulkanDiagnostics, "CallFailure", TraceLoggingLevel(2),
        TraceLoggingString(call, "Call"), TraceLoggingUInt32(line, "Line"),
        TraceLoggingHexUInt32(static_cast<UINT>(status), "Status"));
    DeviceReply reply{};
    reply.status = static_cast<std::uint32_t>(status);
    return reply;
}

DeviceReply result(VkResult status, UINT line = __builtin_LINE(), const char *call = __builtin_FUNCTION())
{
    if (status != VK_SUCCESS)
        TraceLoggingWrite(vulkanDiagnostics, "VulkanFailure", TraceLoggingLevel(2),
            TraceLoggingString(call, "Call"), TraceLoggingUInt32(line, "Line"),
            TraceLoggingInt32(static_cast<int>(status), "Result"));
    switch (status) {
    case VK_SUCCESS:
        return {};
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
    case VK_ERROR_TOO_MANY_OBJECTS:
        return failure(E_OUTOFMEMORY);
    case VK_ERROR_DEVICE_LOST:
        return failure(DXGI_ERROR_DEVICE_REMOVED);
    case VK_ERROR_INVALID_EXTERNAL_HANDLE:
    case VK_ERROR_INCOMPATIBLE_DRIVER:
    case VK_ERROR_EXTENSION_NOT_PRESENT:
    case VK_ERROR_FEATURE_NOT_PRESENT:
        return failure(DXGI_ERROR_UNSUPPORTED);
    default:
        return failure(E_FAIL);
    }
}

constexpr VkBufferCreateFlags sparseBufferFlags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT |
    VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT | VK_BUFFER_CREATE_SPARSE_ALIASED_BIT;
constexpr VkImageCreateFlags sparseImageFlags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT |
    VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT;

struct ImageFormat {
    VkFormat native = VK_FORMAT_UNDEFINED;
    UINT bytes = 0;
    VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    UINT block = 1;

    UINT blocks(UINT extent) const { return extent / block + (extent % block != 0); }
};

struct FormatFamily {
    UINT parent, first, last;
};

constexpr FormatFamily formatFamilies[] = {
    {DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_SINT},
    {DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32_SINT},
    {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_SINT},
    {DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_SINT},
    {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT},
    {DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UINT},
    {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_SINT},
    {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_SINT},
    {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_SINT},
    {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_X24_TYPELESS_G8_UINT},
    {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_SINT},
    {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_SINT},
    {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_SINT},
    {DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB},
    {DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB},
    {DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB},
    {DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM},
    {DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_SNORM},
    {DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_SF16},
    {DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB},
    {DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB},
    {DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB}
};

FormatFamily formatFamily(UINT format)
{
    for (const auto &family : formatFamilies) {
        if (format == family.parent || format == family.first || format == family.last ||
            (family.parent < family.first && format > family.first && format < family.last))
            return family;
    }
    return {format, format, format};
}

ImageFormat imageFormat(UINT format, bool depth = false)
{
    const auto family = formatFamily(format);
    if (depth && format == DXGI_FORMAT_R32_FLOAT) format = DXGI_FORMAT_D32_FLOAT;
    if (depth && format == DXGI_FORMAT_R16_UNORM) format = DXGI_FORMAT_D16_UNORM;
    if (format == family.parent) {
        if (format == DXGI_FORMAT_R32_TYPELESS) format = depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT;
        else if (format == DXGI_FORMAT_R16_TYPELESS && depth) format = DXGI_FORMAT_D16_UNORM;
        else format = family.first;
    }
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return {VK_FORMAT_R32G32B32A32_SFLOAT, 16};
    case DXGI_FORMAT_R32G32B32A32_UINT: return {VK_FORMAT_R32G32B32A32_UINT, 16};
    case DXGI_FORMAT_R32G32B32A32_SINT: return {VK_FORMAT_R32G32B32A32_SINT, 16};
    case DXGI_FORMAT_R32G32B32_FLOAT: return {VK_FORMAT_R32G32B32_SFLOAT, 12};
    case DXGI_FORMAT_R32G32B32_UINT: return {VK_FORMAT_R32G32B32_UINT, 12};
    case DXGI_FORMAT_R32G32B32_SINT: return {VK_FORMAT_R32G32B32_SINT, 12};
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return {VK_FORMAT_R16G16B16A16_SFLOAT, 8};
    case DXGI_FORMAT_R16G16B16A16_UNORM: return {VK_FORMAT_R16G16B16A16_UNORM, 8};
    case DXGI_FORMAT_R16G16B16A16_SNORM: return {VK_FORMAT_R16G16B16A16_SNORM, 8};
    case DXGI_FORMAT_R16G16B16A16_UINT: return {VK_FORMAT_R16G16B16A16_UINT, 8};
    case DXGI_FORMAT_R16G16B16A16_SINT: return {VK_FORMAT_R16G16B16A16_SINT, 8};
    case DXGI_FORMAT_R32G32_FLOAT: return {VK_FORMAT_R32G32_SFLOAT, 8};
    case DXGI_FORMAT_R32G32_UINT: return {VK_FORMAT_R32G32_UINT, 8};
    case DXGI_FORMAT_R32G32_SINT: return {VK_FORMAT_R32G32_SINT, 8};
    case DXGI_FORMAT_R8G8B8A8_UNORM: return {VK_FORMAT_R8G8B8A8_UNORM, 4};
    case DXGI_FORMAT_R8G8B8A8_SNORM: return {VK_FORMAT_R8G8B8A8_SNORM, 4};
    case DXGI_FORMAT_R8G8B8A8_UINT: return {VK_FORMAT_R8G8B8A8_UINT, 4};
    case DXGI_FORMAT_R8G8B8A8_SINT: return {VK_FORMAT_R8G8B8A8_SINT, 4};
    case DXGI_FORMAT_R16G16_FLOAT: return {VK_FORMAT_R16G16_SFLOAT, 4};
    case DXGI_FORMAT_R16G16_UNORM: return {VK_FORMAT_R16G16_UNORM, 4};
    case DXGI_FORMAT_R16G16_SNORM: return {VK_FORMAT_R16G16_SNORM, 4};
    case DXGI_FORMAT_R16G16_UINT: return {VK_FORMAT_R16G16_UINT, 4};
    case DXGI_FORMAT_R16G16_SINT: return {VK_FORMAT_R16G16_SINT, 4};
    case DXGI_FORMAT_R32_FLOAT: return {VK_FORMAT_R32_SFLOAT, 4};
    case DXGI_FORMAT_R32_UINT: return {VK_FORMAT_R32_UINT, 4};
    case DXGI_FORMAT_R32_SINT: return {VK_FORMAT_R32_SINT, 4};
    case DXGI_FORMAT_R8G8_UNORM: return {VK_FORMAT_R8G8_UNORM, 2};
    case DXGI_FORMAT_R8G8_SNORM: return {VK_FORMAT_R8G8_SNORM, 2};
    case DXGI_FORMAT_R8G8_UINT: return {VK_FORMAT_R8G8_UINT, 2};
    case DXGI_FORMAT_R8G8_SINT: return {VK_FORMAT_R8G8_SINT, 2};
    case DXGI_FORMAT_R16_FLOAT: return {VK_FORMAT_R16_SFLOAT, 2};
    case DXGI_FORMAT_R16_UNORM: return {VK_FORMAT_R16_UNORM, 2};
    case DXGI_FORMAT_R16_SNORM: return {VK_FORMAT_R16_SNORM, 2};
    case DXGI_FORMAT_R16_UINT: return {VK_FORMAT_R16_UINT, 2};
    case DXGI_FORMAT_R16_SINT: return {VK_FORMAT_R16_SINT, 2};
    case DXGI_FORMAT_A8_UNORM: return {VK_FORMAT_A8_UNORM_KHR, 1};
    case DXGI_FORMAT_R8_UNORM: return {VK_FORMAT_R8_UNORM, 1};
    case DXGI_FORMAT_R8_SNORM: return {VK_FORMAT_R8_SNORM, 1};
    case DXGI_FORMAT_R8_UINT: return {VK_FORMAT_R8_UINT, 1};
    case DXGI_FORMAT_R8_SINT: return {VK_FORMAT_R8_SINT, 1};
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return {VK_FORMAT_R8G8B8A8_SRGB, 4};
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM: return {VK_FORMAT_B8G8R8A8_UNORM, 4};
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return {VK_FORMAT_B8G8R8A8_SRGB, 4};
    case DXGI_FORMAT_B5G6R5_UNORM: return {VK_FORMAT_R5G6B5_UNORM_PACK16, 2};
    case DXGI_FORMAT_B5G5R5A1_UNORM: return {VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2};
    case DXGI_FORMAT_B4G4R4A4_UNORM: return {VK_FORMAT_A4R4G4B4_UNORM_PACK16, 2};
    case DXGI_FORMAT_A4B4G4R4_UNORM: return {VK_FORMAT_R4G4B4A4_UNORM_PACK16, 2};
    case DXGI_FORMAT_R10G10B10A2_UNORM: return {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4};
    case DXGI_FORMAT_R10G10B10A2_UINT: return {VK_FORMAT_A2B10G10R10_UINT_PACK32, 4};
    case DXGI_FORMAT_R11G11B10_FLOAT: return {VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4};
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: return {VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, 4};
    case DXGI_FORMAT_BC1_UNORM: return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 8, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC1_UNORM_SRGB: return {VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC2_UNORM: return {VK_FORMAT_BC2_UNORM_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC2_UNORM_SRGB: return {VK_FORMAT_BC2_SRGB_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC3_UNORM: return {VK_FORMAT_BC3_UNORM_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC3_UNORM_SRGB: return {VK_FORMAT_BC3_SRGB_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC4_UNORM: return {VK_FORMAT_BC4_UNORM_BLOCK, 8, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC4_SNORM: return {VK_FORMAT_BC4_SNORM_BLOCK, 8, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC5_UNORM: return {VK_FORMAT_BC5_UNORM_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC5_SNORM: return {VK_FORMAT_BC5_SNORM_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC6H_UF16: return {VK_FORMAT_BC6H_UFLOAT_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC6H_SF16: return {VK_FORMAT_BC6H_SFLOAT_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC7_UNORM: return {VK_FORMAT_BC7_UNORM_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_BC7_UNORM_SRGB: return {VK_FORMAT_BC7_SRGB_BLOCK, 16, VK_IMAGE_ASPECT_COLOR_BIT, 4};
    case DXGI_FORMAT_D16_UNORM: return {VK_FORMAT_D16_UNORM, 2, VK_IMAGE_ASPECT_DEPTH_BIT};
    case DXGI_FORMAT_D32_FLOAT: return {VK_FORMAT_D32_SFLOAT, 4, VK_IMAGE_ASPECT_DEPTH_BIT};
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return {VK_FORMAT_D24_UNORM_S8_UINT, 4, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT};
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return {VK_FORMAT_D32_SFLOAT_S8_UINT, 8, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT};
    case DXGI_FORMAT_Y210: return {packedVideoFormat(format), 8};
    case DXGI_FORMAT_YUY2:
    case DXGI_FORMAT_AYUV:
    case DXGI_FORMAT_Y410: return {packedVideoFormat(format), 4};
    default: return {};
    }
}

bool copyCompatible(UINT source, UINT destination)
{
    const auto srcFamily = formatFamily(source).parent, dstFamily = formatFamily(destination).parent;
    if (srcFamily == dstFamily) return true;
    const auto src = imageFormat(source), dst = imageFormat(destination);
    if (src.block == dst.block || src.bytes != dst.bytes) return false;
    const auto plain = src.block == 1 ? srcFamily : dstFamily;
    return plain == UINT(src.bytes == 8 ? DXGI_FORMAT_R32G32_TYPELESS : DXGI_FORMAT_R32G32B32A32_TYPELESS);
}

UINT copyPlaneFormat(UINT format, VkImageAspectFlags aspect)
{
    if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) return DXGI_FORMAT_R8_TYPELESS;
    if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT)
        return formatFamily(format).parent == DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_R16_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
    return format;
}

template<class T> T vkInfo(VkStructureType type)
{
    T info{};
    info.sType = type;
    return info;
}

}

struct VulkanContext {
    VideoDevice videoDevice;
    LUID luid{};
    HMODULE loader = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue nativeQueue = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    VkDeviceSize maximumAllocation = 0;
    bool nullDescriptor = false, nullIndexBuffer = false, unrestrictedDepth = false, separateDepthClip = false;
    VkPhysicalDeviceVulkan12Features features12 = vkInfo<VkPhysicalDeviceVulkan12Features>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    bool unified = false, maintenance5 = false, maintenance8 = false, sliced3D = false, imageViewMinLod = false;
    bool packed4444 = false;
    UINT customBorderLimit = 0;
    bool computeFullSubgroups = false, maximalReconvergence = false, quadControl = false, stencilExport = false, pixelInterlock = false;
    bool barycentrics = false, unusedAttachments = false, storage16 = false, demoteToHelper = false;
    bool imageInt64Atomics = false, sparseImageInt64Atomics = false;
    VkPhysicalDeviceLimits physicalLimits{};
    UINT timestampBits = 0;
    PFN_vkGetCalibratedTimestampsKHR calibratedTimestamps = nullptr;
    UINT waveWidth = 0, totalLanes = 0;
    VkPhysicalDeviceFeatures deviceFeatures{};
    PFN_vkGetPhysicalDeviceFormatProperties formatProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties2 extendedFormatProperties = nullptr;
    std::uint32_t queueFamily = 0;
    std::shared_ptr<void> poolOwner;
    std::size_t poolBytes = 0;
    std::uint64_t epoch = 0;
    PoolNotify notify;
    static constexpr std::size_t sliceAlignment = 4096;
    VkDeviceSize importAlignment = 0;
    bool sparseHostBuffers = false, samplerReduction = false;
    bool pageableLocal = false;
    UINT sparseBufferMemoryTypes = UINT32_MAX;
    static constexpr auto hostHandle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkPhysicalDeviceMeshShaderPropertiesEXT meshProperties{};
    bool meshShaders = false, meshDerivatives = false;
    VkDriverId driverId{};
    VkPhysicalDeviceTransformFeedbackPropertiesEXT feedbackLimits{};
    bool transformFeedback = false, geometryStreams = false, sampleLocations = false, smoothLines = false;
    bool mixedSamples = false, computeDerivatives = false;
    bool supportsColorBlit(VkFormat source, VkFormat destination) const
    {
        if (!source || !destination) return false;
        VkFormatProperties properties{};
        formatProperties(physical, source, &properties);
        constexpr auto required = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if ((properties.optimalTilingFeatures & required) != required) return false;
        if (source != destination) formatProperties(physical, destination, &properties);
        return (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
    }
    bool supportsSamplerFeedback() const
    {
        if (!deviceFeatures.shaderStorageImageExtendedFormats || !deviceFeatures.fragmentStoresAndAtomics ||
            !deviceFeatures.shaderStorageImageReadWithoutFormat || !deviceFeatures.shaderStorageImageWriteWithoutFormat)
            return false;
        VkFormatProperties map{}, data{};
        formatProperties(physical, VK_FORMAT_R32_UINT, &map);
        formatProperties(physical, VK_FORMAT_R8_UINT, &data);
        constexpr auto required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT;
        return (map.optimalTilingFeatures & required) == required &&
               (data.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT);
    }
    VkPhysicalDeviceTexelBufferAlignmentProperties texelLimits{};
    UINT indexedTexelLimit() const
    {
        return nullDescriptor && features12.shaderUniformTexelBufferArrayNonUniformIndexing &&
            features12.shaderStorageTexelBufferArrayNonUniformIndexing ? physicalLimits.maxTexelBufferElements : 0;
    }
    VkDeviceSize texelAlignment(VkDeviceSize bytes) const
    {
        if (!texelLimits.sType) return physicalLimits.minTexelBufferOffsetAlignment;
        const auto unit = bytes % 3 ? bytes : bytes / 3;
        const auto alignment = [unit](VkDeviceSize limit, VkBool32 single) {
            return single ? std::min(limit, unit) : limit;
        };
        return std::max(alignment(texelLimits.storageTexelBufferOffsetAlignmentBytes, texelLimits.storageTexelBufferOffsetSingleTexelAlignment),
                        alignment(texelLimits.uniformTexelBufferOffsetAlignmentBytes, texelLimits.uniformTexelBufferOffsetSingleTexelAlignment));
    }
    UINT maxVertexDivisor = 1;
    bool zeroVertexDivisor = false, nonzeroFirstInstance = false;
    bool exactDepthBias = false, unormDepthBias = false, shaderDrawParameters = false;
    VkShaderStageFlags subgroupStages = 0;
    VkSubgroupFeatureFlags subgroupOperations = 0;
    bool supportsGDeflate() const
    {
        return deviceFeatures.shaderInt64 && waveWidth == 32 && computeFullSubgroups && maximalReconvergence &&
            supportsSubgroup(VK_SHADER_STAGE_COMPUTE_BIT,
            VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT |
            VK_SUBGROUP_FEATURE_BALLOT_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_BIT);
    }
    bool supportsSubgroup(VkShaderStageFlags stages, VkSubgroupFeatureFlags operations) const
    {
        return !operations || (!(stages & ~subgroupStages) && !(operations & ~subgroupOperations));
    }
    bool supportsRaytracing() const
    {
        return raytracing && nullDescriptor && features12.shaderStorageBufferArrayNonUniformIndexing &&
            features12.shaderSampledImageArrayNonUniformIndexing && features12.shaderStorageImageArrayNonUniformIndexing &&
            features12.shaderUniformTexelBufferArrayNonUniformIndexing && features12.shaderStorageTexelBufferArrayNonUniformIndexing &&
            deviceFeatures.shaderInt64 && features12.shaderBufferInt64Atomics && computeDerivatives && demoteToHelper;
    }
    bool supportsViewRouting() const
    {
        return features12.shaderOutputLayer && features12.shaderOutputViewportIndex && deviceFeatures.multiViewport &&
            physicalLimits.maxViewports >= D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    }
    bool supportsShaderFeatures(const SpirvShader &shader) const
    {
        return (!shader.barycentrics || barycentrics) &&
            (!shader.int16 || deviceFeatures.shaderInt16) &&
            (!shader.float16 || features12.shaderFloat16) &&
            (!shader.storage16 || storage16) &&
            (!shader.demoteToHelper || demoteToHelper) &&
            (!shader.computeDerivatives || computeDerivatives) &&
            (!shader.quadControl || quadControl) &&
            (!shader.bufferInt64Atomics || features12.shaderBufferInt64Atomics) &&
            (!shader.sharedInt64Atomics || features12.shaderSharedInt64Atomics) &&
            (!shader.imageInt64Atomics || imageInt64Atomics) &&
            (!shader.stencilExport || stencilExport) &&
            (!shader.pixelInterlock || pixelInterlock) &&
            (!shader.int64 || deviceFeatures.shaderInt64) &&
            (!shader.float64 || deviceFeatures.shaderFloat64) &&
            (!shader.subgroupExtendedTypes || features12.shaderSubgroupExtendedTypes) &&
            (!shader.standardSamplePositions || physicalLimits.standardSampleLocations) &&
            (!shader.interpolationFunction || deviceFeatures.sampleRateShading) &&
            (!shader.gatherExtended || deviceFeatures.shaderImageGatherExtended) &&
            (!shader.programmableOffset || maintenance8) &&
            (!shader.rayQuery || raytracing) &&
            (!shader.sparseResidency || deviceFeatures.shaderResourceResidency) &&
            (!shader.minLod || deviceFeatures.shaderResourceMinLod);
    }
    static constexpr VkBufferUsageFlags feedbackUsage = VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT |
        VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT;
    VkBufferUsageFlags bufferUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    VkPhysicalDeviceAccelerationStructurePropertiesKHR accelerationLimits{};
    VkPhysicalDeviceRayTracingPipelinePropertiesKHR rayLimits{};
    std::uint8_t raytracingIdentifier[32] = {
        0x76, 0x85, 0x13, 0x29, 0xb8, 0xf4, 0x12, 0x48, 0x8e, 0xc8, 0xb7, 0xad, 0x9f, 0x68, 0x4f, 0x6a};
    bool raytracing = false;
    PFN_vkCreateAccelerationStructureKHR createAccelerationStructure = nullptr;
    PFN_vkDestroyAccelerationStructureKHR destroyAccelerationStructure = nullptr;
    PFN_vkGetAccelerationStructureBuildSizesKHR getAccelerationStructureBuildSizes = nullptr;
    PFN_vkGetAccelerationStructureDeviceAddressKHR getAccelerationStructureDeviceAddress = nullptr;
    PFN_vkCmdBuildAccelerationStructuresKHR cmdBuildAccelerationStructures = nullptr;
    PFN_vkCmdCopyAccelerationStructureKHR cmdCopyAccelerationStructure = nullptr;
    PFN_vkCmdWriteAccelerationStructuresPropertiesKHR cmdWriteAccelerationStructuresProperties = nullptr;
    PFN_vkCreateRayTracingPipelinesKHR createRayTracingPipelines = nullptr;
    PFN_vkGetRayTracingShaderGroupHandlesKHR getRayTracingShaderGroupHandles = nullptr;
    PFN_vkGetRayTracingShaderGroupStackSizeKHR getRayTracingShaderGroupStackSize = nullptr;
    PFN_vkCmdTraceRaysKHR cmdTraceRays = nullptr;
    PFN_vkGetMemoryHostPointerPropertiesEXT hostProperties = nullptr;

    PFN_vkDestroyInstance destroyInstance = nullptr;
    PFN_vkDestroyDevice destroyDevice = nullptr;
    PFN_vkDeviceWaitIdle deviceWaitIdle = nullptr;
    PFN_vkCreateBuffer createBuffer = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements bufferRequirements = nullptr;
    PFN_vkAllocateMemory allocateMemory = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkBindBufferMemory bindBuffer = nullptr;
    PFN_vkGetBufferDeviceAddress bufferAddress = nullptr;
    PFN_vkCreateSemaphore createSemaphore = nullptr;
    PFN_vkDestroySemaphore destroySemaphore = nullptr;
    PFN_vkGetSemaphoreCounterValue semaphoreValue = nullptr;
    PFN_vkWaitSemaphores waitSemaphores = nullptr;
    PFN_vkCreateQueryPool createQueryPool = nullptr;
    PFN_vkDestroyQueryPool destroyQueryPool = nullptr;
    PFN_vkCmdResetQueryPool cmdResetQueryPool = nullptr;
    PFN_vkCmdBeginQuery cmdBeginQuery = nullptr;
    PFN_vkCmdEndQuery cmdEndQuery = nullptr;
    PFN_vkCmdWriteTimestamp cmdWriteTimestamp = nullptr;
    PFN_vkGetQueryPoolResults getQueryPoolResults = nullptr;
    PFN_vkCmdCopyQueryPoolResults cmdCopyQueryPoolResults = nullptr;
    PFN_vkCreateCommandPool createPool = nullptr;
    PFN_vkDestroyCommandPool destroyPool = nullptr;
    PFN_vkAllocateCommandBuffers allocateCommands = nullptr;
    PFN_vkFreeCommandBuffers freeCommands = nullptr;
    PFN_vkBeginCommandBuffer beginCommands = nullptr;
    PFN_vkEndCommandBuffer endCommands = nullptr;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 imageProperties = nullptr;
    PFN_vkGetMemoryWin32HandlePropertiesKHR win32Properties = nullptr;
    PFN_vkImportSemaphoreWin32HandleKHR importSemaphore = nullptr;
    PFN_vkCreateSampler createSampler = nullptr;
    PFN_vkDestroySampler destroySampler = nullptr;
    PFN_vkCreateBufferView createBufferView = nullptr;
    PFN_vkDestroyBufferView destroyBufferView = nullptr;
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkDestroyImageView destroyImageView = nullptr;
    PFN_vkCreateImage createImage = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements2 imageRequirements = nullptr;
    PFN_vkBindImageMemory bindImage = nullptr;
    PFN_vkCmdCopyImage copyImage = nullptr;
    PFN_vkCmdBlitImage blitImage = nullptr;
    PFN_vkCmdResolveImage resolveImage = nullptr;
    PFN_vkCmdClearColorImage clearColor = nullptr;
    PFN_vkCmdClearDepthStencilImage clearDepthStencil = nullptr;
    PFN_vkCmdClearAttachments clearAttachments = nullptr;
    PFN_vkCmdCopyBufferToImage upload = nullptr;
    PFN_vkCmdCopyImageToBuffer readback = nullptr;
    PFN_vkCmdFillBuffer fillBuffer = nullptr;
    PFN_vkCmdUpdateBuffer updateBuffer = nullptr;
    PFN_vkCmdCopyBuffer copyBuffer = nullptr;
    PFN_vkCmdPipelineBarrier barrier = nullptr;
    PFN_vkCreateShaderModule createShaderModule = nullptr;
    PFN_vkDestroyShaderModule destroyShaderModule = nullptr;
    PFN_vkCreatePipelineLayout createPipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout destroyPipelineLayout = nullptr;
    PFN_vkCreateDescriptorSetLayout createDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroyDescriptorSetLayout = nullptr;
    PFN_vkCreateDescriptorPool createDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool destroyDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets allocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets updateDescriptorSets = nullptr;
    PFN_vkCreateComputePipelines createComputePipelines = nullptr;
    PFN_vkDestroyPipeline destroyPipeline = nullptr;
    PFN_vkCmdBindPipeline cmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets cmdBindDescriptorSets = nullptr;
    PFN_vkCmdPushDescriptorSetKHR cmdPushDescriptorSet = nullptr;
    UINT maxPushDescriptors = 0;
    PFN_vkCmdPushConstants cmdPushConstants = nullptr;
    PFN_vkCreateGraphicsPipelines createGraphicsPipelines = nullptr;
    PFN_vkCmdBeginRenderingKHR cmdBeginRenderingKHR = nullptr;
    PFN_vkCmdEndRenderingKHR cmdEndRenderingKHR = nullptr;
    PFN_vkCmdSetViewport cmdSetViewport = nullptr;
    PFN_vkCmdSetScissor cmdSetScissor = nullptr;
    PFN_vkCmdSetBlendConstants cmdSetBlendConstants = nullptr;
    PFN_vkCmdSetDepthBounds cmdSetDepthBounds = nullptr;
    PFN_vkCmdSetDepthBias cmdSetDepthBias = nullptr;
    PFN_vkCmdSetDepthBias2EXT cmdSetDepthBias2 = nullptr;
    PFN_vkCmdSetStencilReference cmdSetStencilReference = nullptr;
    PFN_vkCmdSetVertexInputEXT cmdSetVertexInput = nullptr;
    PFN_vkCmdBindVertexBuffers cmdBindVertexBuffers = nullptr;
    PFN_vkCmdBindVertexBuffers2EXT cmdBindVertexBuffers2 = nullptr;
    PFN_vkCmdBindIndexBuffer cmdBindIndexBuffer = nullptr;
    PFN_vkCmdBindTransformFeedbackBuffersEXT bindFeedback = nullptr;
    PFN_vkCmdBeginTransformFeedbackEXT beginFeedback = nullptr;
    PFN_vkCmdEndTransformFeedbackEXT endFeedback = nullptr;
    PFN_vkCmdDrawIndirectByteCountEXT drawIndirectByteCount = nullptr;
    PFN_vkCmdBeginQueryIndexedEXT beginIndexedQuery = nullptr;
    PFN_vkCmdEndQueryIndexedEXT endIndexedQuery = nullptr;
    PFN_vkCmdDraw cmdDraw = nullptr;
    PFN_vkCmdDrawIndexed cmdDrawIndexed = nullptr;
    PFN_vkCmdDispatch cmdDispatch = nullptr;
    PFN_vkCmdDispatchBase cmdDispatchBase = nullptr;
    PFN_vkCmdDrawMeshTasksEXT cmdDrawMeshTasks = nullptr;
    PFN_vkCmdDrawMeshTasksIndirectEXT cmdDrawMeshTasksIndirect = nullptr;
    PFN_vkCmdDrawMeshTasksIndirectCountEXT cmdDrawMeshTasksIndirectCount = nullptr;
    PFN_vkCmdDrawIndirect cmdDrawIndirect = nullptr;
    PFN_vkCmdDrawIndirectCount cmdDrawIndirectCount = nullptr;
    PFN_vkCmdDrawIndexedIndirect cmdDrawIndexedIndirect = nullptr;
    PFN_vkCmdDrawIndexedIndirectCount cmdDrawIndexedIndirectCount = nullptr;
    PFN_vkCmdDispatchIndirect cmdDispatchIndirect = nullptr;
    PFN_vkQueueSubmit submitQueue = nullptr;
    PFN_vkQueueBindSparse bindSparse = nullptr;
    PFN_vkGetImageSparseMemoryRequirements sparseRequirements = nullptr;

};

struct VulkanDeviceService::State : VulkanContext {
    State *adapterState = nullptr;
    PTP_POOL compilerPool = nullptr;
    UINT lastDepthFormat = DXGI_FORMAT_UNKNOWN;
    std::shared_ptr<NativeMemoryAccount> account;
    ObjectId deviceId = 0;

    State() = default;
    explicit State(State &adapter) : VulkanContext(adapter), adapterState(&adapter) {}

    struct Buffer;
    struct SparsePage {
        std::shared_ptr<Buffer> heap;
        VkDeviceSize offset = 0;
    };
    struct SparseResource : SparseTileLayoutBase {
        VkSparseImageMemoryRequirements imageLayout{};
        UINT memoryTypes = 0;
        bool hostPages = false, pagesReady = false;
        std::unordered_map<UINT, SparsePage> pages;
    };

    struct PrivateHeapArena : PrivateHeapRanges {
        State &owner;
        NativeMemoryLease charge;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        UINT type = 0;

        explicit PrivateHeapArena(State &state) : owner(state) {}
        ~PrivateHeapArena() { if (memory) owner.freeMemory(owner.device, memory, nullptr); }
    };
    std::vector<std::weak_ptr<PrivateHeapArena>> privateArenas;

    struct NativeQueryPool;
    struct AccelerationVisualization : RaytracingVisualizationPlan {
        std::shared_ptr<Buffer> data;
    };
    struct Acceleration {
        State &owner;
        VkAccelerationStructureKHR native = VK_NULL_HANDLE;
        VkAccelerationStructureTypeKHR type{};
        VkBuildAccelerationStructureFlagsKHR flags = 0;
        VkDeviceSize size = 0;
        VkDeviceAddress address = 0;
        std::vector<std::uint64_t> references;
        std::shared_ptr<NativeQueryPool> compactSize;
        std::shared_ptr<AccelerationVisualization> visualization;
        explicit Acceleration(State &state) : owner(state) {}
        ~Acceleration() { if (native) owner.destroyAccelerationStructure(owner.device, native, nullptr); }
    };
    using StructureMap = std::map<VkDeviceSize, std::shared_ptr<Acceleration>>;

    struct Allocation {
        StructureMap structures;
        std::unique_ptr<SparseResource> sparse;
        std::shared_ptr<PrivateHeapArena> arena;
        VkDeviceSize memoryOffset = 0, reserved = 0;
        State &owner;
        VkBuffer native = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceAddress address = 0;
        VkDeviceSize bytes = 0;
        UINT type = 0;
        bool needsZero = false;
        std::byte *storage = nullptr;
        std::shared_ptr<void> pin;
        NativeMemoryLease charge;

        explicit Allocation(State &state) : owner(state) {}
        ~Allocation()
        {
            structures.clear();
            if (native) owner.destroyBuffer(owner.device, native, nullptr);
            if (arena) arena->releaseSpan(memoryOffset, reserved);
            else if (memory) owner.freeMemory(owner.device, memory, nullptr);
        }
    };

    struct Residency {
        NativeMemoryLease charge;
        Residency *chroma = nullptr;
        void setResident(bool value)
        {
            resident = value;
            if (charge) charge->setResident(value);
            if (chroma) chroma->setResident(value);
        }
        bool resident = true, offered = false;
        UINT priority = 0, offerPriority = 0;
        bool available() const { return resident && !offered; }
    };

    struct Buffer {
        Residency residency;
        bool available() const { return residency.available() && (!parent || parent->residency.available()); }
        std::shared_ptr<Allocation> backing, sparseStorage;
        VkDeviceSize offset = 0, bytes = 0;
        UINT flags = 0, descriptorType = UINT32_MAX, descriptorCount = 0, descriptorMetadataStride = 0;
        bool anchor = false, completion = false, heap = false, bufferOnly = false, shareable = false;
        std::shared_ptr<Buffer> parent;
    };

    struct DescriptorPool;
    struct SwizzledTexture {
        StandardSwizzleLayout layout{};
        std::shared_ptr<Buffer> staging;
        std::shared_ptr<DescriptorPool> pool;
        std::vector<VkDescriptorSet> rows;
    };

    struct Texture {
        std::unique_ptr<SwizzledTexture> swizzle;
        std::vector<VkBufferImageCopy> linear;
        std::shared_ptr<Texture> stagingSource, chroma;
        UINT sourceMip = 0, sourceLayer = 0;
        UINT planarFormat = 0;
        bool staged() const { return swizzle || !linear.empty() || stagingSource; }
        std::unique_ptr<SparseResource> sparse;
        FeedbackMapLayout feedback{};
        std::vector<UINT> castable;
        ImageFormat storageFormat(UINT dxgi, bool depthStencil = false) const
        {
            if (dxgi == DXGI_FORMAT_A8_UNORM && !castable.empty()) dxgi = DXGI_FORMAT_R8_UNORM;
            return imageFormat(dxgi, depthStencil);
        }
        Residency residency;
        bool available() const { return residency.available() && (!heap || heap->available()); }
        State &owner;
        struct Views {
            VkImageView primary = VK_NULL_HANDLE, storage = VK_NULL_HANDLE;
            VkImageView variants[7]{};
        };
        std::unordered_map<ObjectId, Views> views;
        std::map<std::tuple<VkFormat, VkImageAspectFlags, UINT, bool>, VkImageView> resolveViews;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageType type = VK_IMAGE_TYPE_2D;
        UINT width, height, format, depth = 1;
        UINT levels = 1, layers = 1, flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
        std::shared_ptr<Buffer> heap;
        std::shared_ptr<PoolPin> lease;
        std::unique_ptr<AsbNativeTextureDescription> pendingShare;
        VkDeviceSize offset = 0;
        bool initialized = false, imported = false;
        bool needsZero() const { return !initialized && memory && !imported && !heap && !sparse && !stagingSource; }

        Texture(State &state, UINT w, UINT h, UINT fmt) : owner(state), width(w), height(h), format(fmt) {}
        bool splitPlanes(const TextureDescription &description)
        {
            TextureDescription luma{}, uv{};
            if (!planarTextureDescription(description, 0, luma) || !planarTextureDescription(description, 1, uv))
                return false;
            planarFormat = description.format;
            format = luma.format;
            chroma = std::make_shared<Texture>(owner, static_cast<UINT>(uv.width), uv.height, uv.format);
            chroma->layers = layers;
            chroma->flags = flags;
            residency.chroma = &chroma->residency;
            return true;
        }
        bool cubeCompatible() const
        {
            return type == VK_IMAGE_TYPE_2D && width == height && layers >= 6 &&
                   samples == VK_SAMPLE_COUNT_1_BIT && !(flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
        }
        ~Texture()
        {
            for (const auto &[id, view] : views) {
                owner.destroyImageView(owner.device, view.primary, nullptr);
                if (view.storage) owner.destroyImageView(owner.device, view.storage, nullptr);
                for (auto variant : view.variants)
                    if (variant) owner.destroyImageView(owner.device, variant, nullptr);
            }
            for (const auto &view : resolveViews) owner.destroyImageView(owner.device, view.second, nullptr);
            if (image) owner.destroyImage(owner.device, image, nullptr);
            if (memory) owner.freeMemory(owner.device, memory, nullptr);
        }
    };

    struct DisplaySlot {
        std::shared_ptr<Texture> texture;
        VkSemaphore ready = VK_NULL_HANDLE;
        std::uint64_t available = 0;
        std::shared_ptr<Texture> sharedTarget;
        ~DisplaySlot()
        {
            if (ready) texture->owner.destroySemaphore(texture->owner.device, ready, nullptr);
        }
    };

    std::array<std::shared_ptr<DisplaySlot>, DISPLAY_GPU_SLOTS> displaySlots{};
    std::size_t nextSlot = 0;

    struct NativeSampler {
        State &owner;
        VkSampler native = VK_NULL_HANDLE;
        bool custom = false;
        explicit NativeSampler(State &state) : owner(state) {}
        ~NativeSampler() { if (native) owner.destroySampler(owner.device, native, nullptr); }
    };

    struct Sampler;
    struct RootSignature : RootSignatureLayout {
        std::vector<std::byte> cacheKey;
        bool isLocal() const { return (header.flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) != 0; }
        std::vector<const Sampler *> immutable;

        bool accepts(const RootSignature *bound) const
        {
            if (this == bound || !argumentBytes) return true;
            if (!bound || argumentBytes != bound->argumentBytes || arguments.size() != bound->arguments.size()) return false;
            return std::equal(arguments.begin(), arguments.end(), bound->arguments.begin(), [](const auto &a, const auto &b) {
                return a.type == b.type && a.offset == b.offset && a.bytes == b.bytes;
            });
        }
    };

    struct Pipeline;
    struct RayFunction {
        State &owner;
        VkShaderModule module = VK_NULL_HANDLE;
        VkShaderStageFlagBits stage{};
        explicit RayFunction(State &state) : owner(state) {}
        ~RayFunction() { if (module) owner.destroyShaderModule(owner.device, module, nullptr); }
    };
    struct GraphProgram : WorkerGraphProgram<const RootSignature> {
        struct Queue {
            std::vector<UINT> consumers, targets;
            UINT height = 0;
        };
        std::vector<NativeWorkGraphNode> properties;
        std::vector<std::shared_ptr<Pipeline>> pipelines;
        std::vector<std::vector<UINT>> routes;
        std::vector<Queue> queues;
    };
    struct StateObject : WorkerStateObject<const RootSignature, RayFunction>, WorkerGraphState<GraphProgram> {
        std::map<UINT64, std::shared_ptr<Pipeline>> programs;
    };
    struct RayProgram {
        std::vector<std::shared_ptr<RayFunction>> functions;
        std::vector<VkRayTracingShaderGroupCreateInfoKHR> groups;
        std::vector<std::shared_ptr<const RootSignature>> localRoots;
        std::map<UINT64, UINT> indices;
        std::vector<UINT> bindingGroups;
        std::vector<UINT> kinds;
        UINT depth = 0, flags = 0;
    };
    struct GraphicsState {
        GraphicsPipelineDescription description{};
        GraphicsShaderSources stages;
        struct InputSlot {
            UINT element, bytes;
        };
        std::vector<InputSlot> inputSlots;
        std::vector<VkVertexInputAttributeDescription2EXT> attributes;
        VkShaderModule vertex = VK_NULL_HANDLE, geometry = VK_NULL_HANDLE, fragment = VK_NULL_HANDLE;
        VkShaderModule hull = VK_NULL_HANDLE, domain = VK_NULL_HANDLE;
        VkShaderModule mesh = VK_NULL_HANDLE, amplification = VK_NULL_HANDLE;
        UINT viewportCount = 1, feedbackSlots = 0, rasterVertices = 0;
        bool sampleRateShading = false, replaySamples = false, readsFragmentDepth = false, writesStorage = false;
        UINT geometryInput = 0, patchInput = 0, patchOutput = 0, domainType = 0, patchPrimitive = 0;
        struct Key {
            D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
            UINT samples = 0, colors = 0, depthFormat = 0, depthAccess = 0;
            bool restart = false, remapped = false, bias = false, broadcast = false, locations = false;
            std::array<std::int8_t, 16> positions{};
            std::array<UINT, VertexInputSlots> strides{};
            auto fields() const
            {
                return std::tie(topology, samples, colors, depthFormat, depthAccess, restart, remapped, bias,
                                broadcast, locations, positions, strides);
            }
            bool operator<(const Key &other) const { return fields() < other.fields(); }
        };
        UINT pipelineDepthAccess(UINT access) const
        {
            const auto &depth = description.depth;
            return access & ((depth.depthEnable || depth.depthBounds ? RenderDepth : 0u) |
                (depth.depthEnable && depth.depthWrite ? RenderReadOnlyDepth : 0u) |
                (depth.stencilEnable ? RenderStencil | RenderReadOnlyStencil : 0u));
        }
        VkFormat colorFormat(UINT index) const
        {
            return linearTarget(index) ? VK_FORMAT_R32G32B32A32_SFLOAT :
                description.colorFormats[index] == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ? VK_FORMAT_R32_UINT :
                imageFormat(description.colorFormats[index]).native;
        }
        std::map<UINT, std::shared_ptr<Pipeline>> topologyVariants, feedbackVariants;
        bool linearTarget(UINT index) const
        {
            return description.colorFormats[index] == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
                   (description.blend.targets[description.blend.independent ? index : 0].enabled ||
                    (!index && description.blend.alphaToCoverage));
        }
        bool multipleFeedbackSlots() const { return (feedbackSlots & (feedbackSlots - 1)) != 0; }
    };

    struct DrawPipeline {
        VkPipeline native = VK_NULL_HANDLE;
        PTP_WORK compilation = nullptr;
        Pipeline *pipeline = nullptr;
        const GraphicsState::Key *key = nullptr;
        UINT status = 0;

        void finishCompilation()
        {
            if (!compilation) return;
            WaitForThreadpoolWorkCallbacks(compilation, TRUE);
            CloseThreadpoolWork(compilation);
            compilation = nullptr;
        }
    };

    struct PipelineInstance {
        State &owner;
        VkPipeline native = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout descriptors = VK_NULL_HANDLE;
        bool pushDescriptors = false;
        std::vector<StorageBinding> storageParameters;
        std::vector<VkDescriptorPoolSize> descriptorSizes;
        std::size_t headerWords = 0, tableCount = 0, structureWrites = 0, writeCount = 0;
        std::vector<const Sampler *> staticSamplers;
        std::map<GraphicsState::Key, DrawPipeline> draws;
        std::vector<ShaderIdentifierWire> groupHandles;
        std::vector<VkSpecializationMapEntry> constants;
        std::vector<UINT> counts;

        VkSpecializationInfo specialization() const
        {
            return {static_cast<UINT>(constants.size()), constants.data(), counts.size() * sizeof(UINT), counts.data()};
        }

        explicit PipelineInstance(State &state) : owner(state) {}
        ~PipelineInstance()
        {
            for (auto &entry : draws) owner.destroyPipeline(owner.device, entry.second.native, nullptr);
            if (native) owner.destroyPipeline(owner.device, native, nullptr);
            if (layout) owner.destroyPipelineLayout(owner.device, layout, nullptr);
            if (descriptors) owner.destroyDescriptorSetLayout(owner.device, descriptors, nullptr);
        }
    };

    struct Pipeline : PipelineInstance {
        std::unique_ptr<GraphicsState> graphics;
        std::unique_ptr<RayProgram> rays;
        ViewInstancingWire views{};
        std::array<std::shared_ptr<Pipeline>, MaxViewInstances> children;
        std::shared_ptr<const RootSignature> root;
        VkShaderModule compute = VK_NULL_HANDLE;
        std::shared_ptr<PipelineInstance> specialized;
        UINT pushBytes = 0;
        std::array<UINT, 3> groupSize{};
        bool fullSubgroups = false, dispatchBase = false, usesInlineRaytracing = false;
        WordTransform transform = WordTransform::Count;
        VkShaderStageFlags stages = 0;

        explicit Pipeline(State &state) : PipelineInstance(state) {}
        ~Pipeline()
        {
            if (compute) owner.destroyShaderModule(owner.device, compute, nullptr);
            if (graphics) {
                for (auto &entry : draws) entry.second.finishCompilation();
                if (graphics->vertex) owner.destroyShaderModule(owner.device, graphics->vertex, nullptr);
                if (graphics->hull) owner.destroyShaderModule(owner.device, graphics->hull, nullptr);
                if (graphics->domain) owner.destroyShaderModule(owner.device, graphics->domain, nullptr);
                if (graphics->geometry) owner.destroyShaderModule(owner.device, graphics->geometry, nullptr);
                if (graphics->mesh) owner.destroyShaderModule(owner.device, graphics->mesh, nullptr);
                if (graphics->amplification) owner.destroyShaderModule(owner.device, graphics->amplification, nullptr);
                if (graphics->fragment) owner.destroyShaderModule(owner.device, graphics->fragment, nullptr);
            }
        }
    };

    struct DescriptorPool {
        State &owner;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        explicit DescriptorPool(State &state) : owner(state) {}
        std::map<std::tuple<VkBuffer, VkFormat, VkDeviceSize, VkDeviceSize>, VkBufferView> views;
        VkResult bindView(const VkBufferViewCreateInfo &info, VkWriteDescriptorSet &write)
        {
            auto [it, inserted] = views.try_emplace(std::make_tuple(info.buffer, info.format, info.offset, info.range));
            if (inserted) {
                const auto result = owner.createBufferView(owner.device, &info, nullptr, &it->second);
                if (result != VK_SUCCESS) {
                    views.erase(it);
                    return result;
                }
            }
            write.pTexelBufferView = &it->second;
            return VK_SUCCESS;
        }
        ~DescriptorPool()
        {
            if (pool) owner.destroyDescriptorPool(owner.device, pool, nullptr);
            for (const auto &view : views) owner.destroyBufferView(owner.device, view.second, nullptr);
        }
    };

    struct Draw {
        VkPipeline native = VK_NULL_HANDLE;
        VkViewport viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        VkRect2D scissors[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        VkExtent2D size{};
        UINT layers = 0, depthFormat = DXGI_FORMAT_UNKNOWN, depthAccess = 0;
        VkRenderingAttachmentInfo colors[8]{}, depth{};
        std::vector<std::size_t> blendTransfers;
        std::array<VkBuffer, VertexInputSlots> vertices{};
        std::vector<VkVertexInputBindingDescription2EXT> bindings;
        std::array<VkDeviceSize, VertexInputSlots> offsets{}, sizes{};
        VkBuffer feedback[4]{}, counters[4]{};
        VkDeviceSize feedbackOffsets[4]{}, feedbackSizes[4]{}, counterOffsets[4]{};
        UINT feedbackCount = 0;
        VkBuffer index = VK_NULL_HANDLE;
        VkDeviceSize indexOffset = 0;
        VkIndexType indexType{};
        UINT stripCut = 0;
        bool remappedIndices = false;
        float depthBias = 0, biasClamp = 0, slopeBias = 0;
        UINT frontStencil = 0, backStencil = 0;
        float minimumDepth = 0, maximumDepth = 1;
        float blend[4]{};
        D3D12_DRAW_ARGUMENTS direct{};
        D3D12_DRAW_INDEXED_ARGUMENTS indexed{};
        UINT vertexMask = 0;
        bool indexedDraw = false, coalesce = false;

        void reset()
        {
            native = VK_NULL_HANDLE;
            size = {};
            layers = depthAccess = vertexMask = 0;
            depthFormat = DXGI_FORMAT_UNKNOWN;
            depth.imageView = VK_NULL_HANDLE;
            blendTransfers.clear();
            bindings.clear();
            for (UINT i = 0; i < feedbackCount; ++i) {
                feedback[i] = counters[i] = VK_NULL_HANDLE;
                counterOffsets[i] = 0;
            }
            feedbackCount = 0;
            index = VK_NULL_HANDLE;
            indexOffset = 0;
            direct = {};
            indexed = {};
        }
    };

    struct Indirect {
        VkBuffer arguments = VK_NULL_HANDLE, count = VK_NULL_HANDLE;
        VkDeviceSize offset = 0, countOffset = 0;
        UINT maximum = 0, stride = 0;
        bool byteCount = false;
    };

    struct DescriptorEntry {
        std::array<UINT64, 3> record{};
        VkDescriptorBufferInfo buffer{};
        UINT format = 0;
    };

    struct CompactRange {
        std::vector<DescriptorEntry> entries;
        std::map<std::array<UINT64, 3>, UINT> indices;
        std::vector<std::array<UINT, 3>> words;
        std::vector<UINT> slots;
        UINT first = UINT32_MAX, end = 0;
    };

    struct CompactSlice {
        CompactRange *range;
        UINT count;
    };

    struct RayDispatch {
        std::array<VkStridedDeviceAddressRegionKHR, 4> regions{};
        std::vector<std::vector<std::byte *>> records;
        std::map<UINT, CompactRange> ranges;
        std::array<UINT, 3> tile{};
        std::vector<VkDeviceSize> launchOffsets;
    };

    struct GraphDispatch {
        VkDescriptorBufferInfo backing{}, counters{};
        std::array<UINT, 3> origin{};
        VkDeviceSize offset = 0;
        std::vector<UINT> upload;
        std::vector<std::pair<UINT, UINT>> patches;
        std::vector<UINT> control;
    };

    struct Dispatch {
        std::shared_ptr<Pipeline> pipeline;
        TripleCommand dimensions{};
        std::vector<std::byte> arguments;
        std::array<std::shared_ptr<Buffer>, 2> heaps;
        VkDescriptorSet descriptors = VK_NULL_HANDLE;
        std::unique_ptr<Draw> draw;
        Indirect indirect;
        std::vector<std::pair<Texture *, bool>> staged;
        VkImageView resolveSource = VK_NULL_HANDLE, resolveImage = VK_NULL_HANDLE;
        ImageFormat resolveTarget{};
        VkDescriptorBufferInfo resolveBuffer{};
        std::shared_ptr<PipelineInstance> specialized;
        std::vector<CompactSlice> compact;
        std::unique_ptr<RayDispatch> rays;
        std::unique_ptr<GraphDispatch> graph;
        std::unique_ptr<std::array<VkDescriptorBufferInfo, 4>> metaBuffers;
        UINT pushOffset = UINT32_MAX;
        PipelineInstance &instance() const { return specialized ? *specialized : *pipeline; }
        const std::shared_ptr<Buffer> &descriptorHeap(const StorageBinding &binding) const
        {
            if (binding.metadataRegister < directViewMetadataRegister) {
                const auto &argument = pipeline->root->arguments[binding.parameter];
                return heaps[pipeline->root->ranges[argument.firstRange].type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER];
            }
            return heaps[binding.kind == StorageBinding::Kind::Sampler || binding.metadataRegister == directSamplerMetadataRegister];
        }
        HRESULT descriptorSource(const StorageBinding &binding, UINT64 &baseAddress, UINT64 &firstSlot) const;
        bool sameBindings(const Dispatch &other) const;
        void stage(Texture *texture, bool writable)
        {
            if (!texture->staged()) return;
            for (auto &entry : staged) {
                if (entry.first == texture) {
                    entry.second |= writable;
                    return;
                }
            }
            staged.emplace_back(texture, writable);
        }
    };

    struct NativeQueryPool {
        State &owner;
        VkQueryPool pool = VK_NULL_HANDLE, primitives = VK_NULL_HANDLE;
        explicit NativeQueryPool(State &state) : owner(state) {}
        ~NativeQueryPool()
        {
            if (pool) owner.destroyQueryPool(owner.device, pool, nullptr);
            if (primitives) owner.destroyQueryPool(owner.device, primitives, nullptr);
        }
    };
    struct QueryRange {
        struct Span {
            std::shared_ptr<NativeQueryPool> samples;
            UINT first, count;
        };
        std::vector<Span> spans;
        UINT count = 0, meshCount = 0;
    };
    struct QueryHeap : NativeQueryPool {
        std::vector<QueryRange> queryRange;
        std::vector<VideoDecodeStatistics> statistics;
        Residency residency;
        VkQueryType type;
        UINT stride = sizeof(UINT64);
        std::vector<bool> written;

        using NativeQueryPool::NativeQueryPool;
        bool accepts(UINT query) const
        {
            if (type == VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR) return residency.available() && query == VideoDecodeStatisticsQuery;
            return residency.available() && (type == VK_QUERY_TYPE_OCCLUSION ?
                query <= D3D12_QUERY_TYPE_BINARY_OCCLUSION : type == VK_QUERY_TYPE_TIMESTAMP ?
                query == D3D12_QUERY_TYPE_TIMESTAMP : type == VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT ?
                (query >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 && query <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3) :
                query == UINT(stride == PipelineStatisticsFields * sizeof(UINT64) ?
                    D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 : D3D12_QUERY_TYPE_PIPELINE_STATISTICS));
        }
    };
    std::unordered_map<ObjectId, std::shared_ptr<QueryHeap>> queryHeaps;
    struct CodecSession {
        std::unique_ptr<VideoCodec> codec;
        NativeMemoryLease charge;
    };
    std::unordered_map<ObjectId, CodecSession> codecs;

    struct Submission {
        std::map<Allocation *, StructureMap> builds;
        std::vector<std::shared_ptr<Acceleration>> structures;
        std::vector<std::shared_ptr<NativeQueryPool>> queries;
        std::shared_ptr<Buffer> computeScratch, descriptorOffsets;
        VkDeviceSize zeroInputBytes = 0;
        std::uint64_t value = 0;
        std::uint64_t traceSequence = 0, traceClient = 0;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        std::vector<std::shared_ptr<Buffer>> buffers;
        std::array<const Buffer *, 64> retained{};
        void retainBuffer(const std::shared_ptr<Buffer> &buffer)
        {
            auto &entry = retained[(reinterpret_cast<UINT_PTR>(buffer.get()) >> 4) % retained.size()];
            if (entry == buffer.get()) return;
            buffers.push_back(buffer);
            entry = buffer.get();
        }
        std::vector<std::shared_ptr<Texture>> textures;
        std::array<const Texture *, 9> attachments{};
        std::shared_ptr<DisplaySlot> display;
        std::vector<Dispatch> dispatches;
        std::vector<std::pair<DrawPipeline *, Draw *>> compiling;
        std::map<ObjectId, std::pair<VkImageView, std::size_t>> blendTargets;
        std::map<ObjectId, std::shared_ptr<Texture>> depthTargets;
        std::map<std::tuple<const Buffer *, UINT, UINT, StorageBinding::Kind, bool, bool, UINT, UINT, bool, bool, bool>,
            CompactRange> compactRanges;
        std::vector<std::shared_ptr<NativeSampler>> samplerLeases;
        std::unique_ptr<DescriptorPool> descriptorPool;
    };

    struct Queue {
        State &owner;
        VkSemaphore timeline = VK_NULL_HANDLE;
        VkCommandPool pool = VK_NULL_HANDLE;
        std::uint64_t submitted = 0;
        std::deque<Submission> pending;
        std::shared_ptr<Buffer> completionBuffer;
        QueueCompletionWire *record = nullptr;

        NativeQueryPool timestamps;
        std::uint64_t traceSequence = 0, traceClient = 0;
        PTP_WORK completionWork = nullptr;
        std::uint64_t completionValue = 0;
        volatile LONG *completionStatus = nullptr;
        HANDLE completionInterrupt = nullptr;

        VkResult wait(std::uint64_t required)
        {
            auto info = vkInfo<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
            info.semaphoreCount = 1;
            info.pSemaphores = &timeline;
            info.pValues = &required;
            return owner.waitSemaphores(owner.device, &info, UINT64_MAX);
        }

        void publish(VkResult status, std::uint64_t completed)
        {
            if (!record) return;
            if (status != VK_SUCCESS) {
                InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&record->failed), 1);
                return;
            }
            auto *value = reinterpret_cast<volatile LONG64 *>(&record->completed);
            auto previous = InterlockedCompareExchange64(value, 0, 0);
            while (static_cast<std::uint64_t>(previous) < completed) {
                const auto observed = InterlockedCompareExchange64(value, completed, previous);
                if (observed == previous) break;
                previous = observed;
            }
        }

        static void CALLBACK complete(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK)
        {
            auto &queue = *static_cast<Queue *>(context);
            CallbackMayRunLong(instance);
            const auto status = queue.wait(queue.completionValue);
            queue.publish(status, queue.completionValue);
            InterlockedExchange(queue.completionStatus, status == VK_SUCCESS ? 0 : ASB_GPU_CONTROL_DEVICE_REMOVED);
            SetEvent(queue.completionInterrupt);
        }

        explicit Queue(State &state) : owner(state), timestamps(state) {}
        ~Queue()
        {
            if (completionWork) {
                WaitForThreadpoolWorkCallbacks(completionWork, FALSE);
                CloseThreadpoolWork(completionWork);
            }
            if (pool) owner.destroyPool(owner.device, pool, nullptr);
            if (timeline) owner.destroySemaphore(owner.device, timeline, nullptr);
        }
    };

    struct ImageView : ViewDescription {
        static constexpr UINT cubeDimension = 5;
        std::shared_ptr<Texture> texture, comparison;
        Texture::Views *native = nullptr;
        std::shared_ptr<Buffer> buffer;
        VkDeviceSize bufferOffset = 0;
        VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
        VkFormat nativeFormat = VK_FORMAT_UNDEFINED;
        VkExtent2D extent() const
        {
            const auto formatInfo = imageFormat(texture->format);
            return {formatInfo.blocks(std::max(1u, texture->width >> firstMip)),
                    formatInfo.blocks(std::max(1u, texture->height >> firstMip))};
        }
        bool available() const { return texture->available() && (!buffer || buffer->available()); }
        UINT comparisonFormat() const
        {
            if (!texture->owner.maintenance8 || texture->sparse || plane || texture->type == VK_IMAGE_TYPE_3D ||
                texture->samples != VK_SAMPLE_COUNT_1_BIT || texture->aspects != VK_IMAGE_ASPECT_COLOR_BIT)
                return DXGI_FORMAT_UNKNOWN;
            if (nativeFormat == VK_FORMAT_R32_SFLOAT) return DXGI_FORMAT_D32_FLOAT;
            if (nativeFormat == VK_FORMAT_R16_UNORM) return DXGI_FORMAT_D16_UNORM;
            return DXGI_FORMAT_UNKNOWN;
        }
        bool supportsComparison() const
        {
            if (plane) return false;
            if (texture->aspects & VK_IMAGE_ASPECT_DEPTH_BIT) return true;
            const auto &owner = texture->owner;
            if (!owner.extendedFormatProperties) return false;
            auto support = vkInfo<VkFormatProperties3>(VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3);
            auto properties = vkInfo<VkFormatProperties2>(VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2);
            properties.pNext = &support;
            owner.extendedFormatProperties(owner.physical, nativeFormat, &properties);
            return (support.optimalTilingFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT) != 0;
        }
        HRESULT create(VkImageViewType nativeType, VkImageView &out) const;
    };
    std::shared_ptr<Buffer> descriptorScratch;
    std::unordered_map<ObjectId, ImageView> imageViews;
    std::unordered_set<ObjectId> readOnly;
    std::unordered_map<ObjectId, std::shared_ptr<Texture>> textures, sharedTextures;
    std::unordered_map<ObjectId, std::shared_ptr<Buffer>> buffers;
    UINT64 residencyVersion = 0;
    mutable UINT64 addressResidency = 0;
    mutable std::size_t addressBufferCount = SIZE_MAX;
    using AddressRanges = BufferAddressRanges<std::shared_ptr<Buffer>>;
    mutable AddressRanges addressRanges;
    struct AddressLookup {
        const std::shared_ptr<Buffer> *resource;
        VkBuffer native;
        UINT64 backing, base, end, address, bytes;
        bool isolated;
        bool covers(UINT64 start, UINT64 length) const
        {
            if (!resource) return false;
            if (start == address && length == bytes) return true;
            return isolated && start >= base && start < end && length <= end - start;
        }
    };
    mutable std::array<AddressLookup, 512> addressCache{};
    void invalidateAddresses() const
    {
        if (addressBufferCount != SIZE_MAX) addressCache.fill({});
        addressRanges.clear();
        addressBufferCount = SIZE_MAX;
    }
    std::unordered_map<ObjectId, std::unique_ptr<Queue>> queues;
    using SamplerKey = std::array<std::byte, sizeof(D3D12_SAMPLER_DESC) + sizeof(UINT)>;
    struct Sampler {
        const SamplerKey *key = nullptr;
        VkSamplerCreateInfo info = vkInfo<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        VkSamplerReductionModeCreateInfo reduction = vkInfo<VkSamplerReductionModeCreateInfo>(
            VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO);
        VkSamplerCustomBorderColorCreateInfoEXT border = vkInfo<VkSamplerCustomBorderColorCreateInfoEXT>(
            VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT);
        ObjectId id = 0;
    };

    std::map<SamplerKey, std::unique_ptr<Sampler>> samplers;
    std::unordered_map<ObjectId, const Sampler *> samplerIds;
    std::map<SamplerKey, std::shared_ptr<NativeSampler>> nativeSamplers;
    UINT customBorderCount = 0;
    static constexpr UINT fallbackSamplerCount = 2;
    UINT samplerLimit() const
    {
        return customBorderLimit ? std::min(physicalLimits.maxSamplerAllocationCount, customBorderLimit) :
            physicalLimits.maxSamplerAllocationCount;
    }
    ShaderTable shaders;
    std::unordered_map<ObjectId, std::shared_ptr<Pipeline>> pipelines;
    std::unordered_map<ObjectId, std::shared_ptr<StateObject>> stateObjects;
    std::shared_ptr<Pipeline> queryReduction, swizzleCopy, atomicCopy;
    std::array<std::shared_ptr<Pipeline>, static_cast<size_t>(WordTransform::Count)> wordTransforms;
    std::map<std::array<UINT, 3>, std::shared_ptr<Pipeline>> resolvePipelines, blendPipelines;
    std::map<std::pair<VkFormat, bool>, std::shared_ptr<Pipeline>> videoPipelines;
    std::shared_ptr<Pipeline> feedbackPipelines[2][3];
    std::unordered_map<ObjectId, std::shared_ptr<const RootSignature>> roots;
    CommandRecordings recordings;
    RetiredMappings retired;
    std::map<std::uintptr_t, std::weak_ptr<Buffer>> mappings;

    ~State()
    {
        if (device && deviceWaitIdle) deviceWaitIdle(device);
        queues.clear();
        queryHeaps.clear();
        codecs.clear();
        stateObjects.clear();
        pipelines.clear();
        queryReduction.reset();
        wordTransforms = {};
        swizzleCopy.reset();
        atomicCopy.reset();
        resolvePipelines.clear();
        blendPipelines.clear();
        videoPipelines.clear();
        for (auto &kind : feedbackPipelines)
            for (auto &pipeline : kind) pipeline.reset();
        roots.clear();
        samplers.clear();
        nativeSamplers.clear();
        imageViews.clear();
        invalidateAddresses();
        descriptorScratch.reset();
        buffers.clear();
        textures.clear();
        sharedTextures.clear();
        displaySlots = {};
        if (compilerPool) CloseThreadpool(compilerPool);
        if (adapterState) return;
        if (device && destroyDevice) destroyDevice(device, nullptr);
        if (instance && destroyInstance) destroyInstance(instance, nullptr);
        if (loader) FreeLibrary(loader);
    }

    DeviceReply initialize(const LUID &adapter, AsbGpuBudgetPage &budget, UINT64 &localBytes, bool queryOnly = false);
    HRESULT allocatePrivateHeap(Allocation &allocation, const VkMemoryRequirements &requirements, VkDeviceSize alignment,
                                VkMemoryAllocateInfo &memory);
    DeviceReply newBuffer(VkDeviceSize size, BufferStorage storage, VkDeviceSize heapAlignment = 0,
                          UINT memoryTypes = UINT32_MAX, std::byte *host = nullptr,
                          VkDeviceSize length = 0, bool aligned = false, std::shared_ptr<void> pin = {}, bool anchor = false);
    DeviceReply publishBuffer(std::shared_ptr<Buffer> buffer);
    HRESULT stagingBuffer(UINT64 bytes, std::shared_ptr<Buffer> &staging);
    DeviceReply importSharedBuffer(ObjectId id, void *storage, std::uint64_t mappedLength,
        std::uint64_t length, bool aligned, std::shared_ptr<void> pin, bool anchor);
    DeviceReply importSharedBufferSlice(ObjectId id, ObjectId parent, void *storage, std::uint64_t length);
    HRESULT makeImage(Texture &texture, HANDLE handle, VkMemoryRequirements *measured = nullptr, bool queryOnly = false);
    HRESULT bindPlacedImage(Texture &texture, const VkMemoryRequirements &requirements);
    HRESULT allocateNative(VkMemoryAllocateInfo &info, UINT mask, VkMemoryPropertyFlags required,
                           const NativeMemoryLease &charge, VkDeviceMemory &out);
    DeviceReply queryFormat(UINT format);
    const std::shared_ptr<Buffer> &resolveAddress(UINT64 address, UINT64 bytes, VkDescriptorBufferInfo &info) const;
    HRESULT bufferView(const ViewDescription &view, UINT64 *record);
    HRESULT sampler(const D3D12_SAMPLER_DESC &desc, UINT flags, const Sampler *&out);
    HRESULT linearSampler(bool comparison, const Sampler *&out)
    {
        D3D12_SAMPLER_DESC desc{};
        desc.Filter = comparison ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        desc.AddressU = desc.AddressV = desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        desc.MaxLOD = D3D12_FLOAT32_MAX;
        return sampler(desc, 0, out);
    }
    HRESULT staticSampler(const RootSignature &root, std::size_t i, bool gather, const Sampler *&entry);
    HRESULT leaseSampler(const Sampler &entry, std::shared_ptr<NativeSampler> &lease);
    HRESULT makeBuffer(Allocation &allocation, VkDeviceSize size, VkMemoryRequirements &requirements);
    HRESULT display(const DisplayGpuPacket &packet, AsbGpuDisplayReply &reply);
    DeviceReply newQueue(ObjectId completion);
    DeviceReply sparseMappings(Queue &queue, ObjectId id, ObjectId other, const std::vector<std::byte> &payload, bool copy);
    DeviceReply buildCompute(Pipeline &pipeline, SpirvShader &shader);
    DeviceReply placeSwizzled(Texture &texture, const StandardSwizzleLayout &layout, ObjectId heap, UINT64 offset);
    DeviceReply computePipeline(const ShaderSource &source, const std::shared_ptr<const RootSignature> &root);
    HRESULT compactDescriptors(Submission &submission, const StorageBinding &binding, const std::byte *source, UINT end,
        UINT64 slot, CompactRange &range);
    DeviceReply specializeDispatch(Submission &submission, Dispatch &dispatch);
    DeviceReply createLayout(const Pipeline &pipeline, PipelineInstance &variant);
    DeviceReply createCompute(const Pipeline &pipeline, PipelineInstance &variant);
    DeviceReply buildGraph(const StateObject &object, GraphProgram &program);
    DeviceReply buildRays(StateObject &object);
    DeviceReply createRays(const Pipeline &pipeline, PipelineInstance &variant);
    DeviceReply buildLayout(Pipeline &pipeline, SpirvShader &shader, VkShaderStageFlags stages);
    DeviceReply graphicsPipeline(Pipeline &pipeline);
    void prepareInitialPipeline(Pipeline &pipeline);
    void scheduleDrawPipeline(Pipeline &pipeline, const GraphicsState::Key &key, DrawPipeline &draw);
    DeviceReply createDrawPipeline(const GraphicsState &graphics, const PipelineInstance &variant,
        const GraphicsState::Key &key, const VkPipelineVertexInputStateCreateInfo *input, VkPipeline &native);
    DeviceReply prepareBlend(Submission &pending, ObjectId id, Draw &draw, UINT index);
    struct RenderTargets {
        struct Slot {
            ObjectId id;
            const ImageView *view;
            VkExtent2D extent;
        };
        Slot colors[8], depth;
        UINT depthAccess;
    };
    DeviceReply prepareDraw(Pipeline &pipeline, PipelineInstance &variant, const RasterState &raster,
        const RenderTargets &targets, Draw &draw, Submission &pending, std::vector<const ImageView *> &bufferTargets);
    void encodeDraw(VkCommandBuffer commands, const Dispatch &dispatch, VkBuffer zeroInput, const Draw *previous, bool end);
    void transition(VkCommandBuffer commands, VkImage image, VkImageLayout before, VkImageLayout after,
                    VkAccessFlags source, VkAccessFlags target,
                    UINT from = VK_QUEUE_FAMILY_IGNORED, UINT to = VK_QUEUE_FAMILY_IGNORED,
                    VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT);
    enum : UINT { Occlusion, PipelineStats, MeshStats, StreamBase, CounterCount = StreamBase + 4 };
    std::shared_ptr<Acceleration> structureAt(Submission &pending, UINT64 address,
        VkAccelerationStructureTypeKHR type = VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR) const;
    struct AccelerationCommand {
        std::unique_ptr<VulkanRaytracingGeometry> geometry;
        VkAccelerationStructureKHR source = VK_NULL_HANDLE, destination = VK_NULL_HANDLE;
        VkCopyAccelerationStructureModeKHR mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR;
        struct Property {
            VkQueryType type;
            VkQueryPool pool;
            VkAccelerationStructureKHR source;
            VkBuffer destination;
            VkDeviceSize offset;
            UINT64 values[2]{};
            UINT bytes = 0;
        };
        std::vector<Property> properties;
    };
    struct VideoDraw {
        const Pipeline *pipeline = nullptr;
        VkDescriptorImageInfo inputs[2]{};
        VkRect2D target{};
        struct {
            float source[4], destination[4], background[4];
            UINT conversion, tenBit, slice, pad;
        } parameters{};
    };
    struct Copy {
        std::shared_ptr<VideoDraw> video;
        std::shared_ptr<AccelerationCommand> acceleration;
        static constexpr UINT seedBytes = 768;
        std::shared_ptr<Buffer> source, destination;
        std::shared_ptr<Texture> from, to;
        VkBufferCopy region{};
        VkBuffer indexSource = VK_NULL_HANDLE;
        VkBufferImageCopy footprint{};
        VkDeviceSize separateSlicePitch = 0;
        VkDeviceSize planeRowBytes = 0;
        UINT packedDepthBytes = 0;
        VkImageCopy image{};
        VkExtent3D blitExtent{};
        VkImageSubresourceRange clear{};
        VkClearValue value{};
        UINT patternBytes = 0;
        bool prepareImageTransfer()
        {
            const auto src = image.srcSubresource.aspectMask, dst = image.dstSubresource.aspectMask;
            if (src == dst) return copyCompatible(from->format, to->format);
            if (resolve || image.extent.depth != 1 || from->samples != VK_SAMPLE_COUNT_1_BIT || to->samples != VK_SAMPLE_COUNT_1_BIT ||
                (src != VK_IMAGE_ASPECT_COLOR_BIT && dst != VK_IMAGE_ASPECT_COLOR_BIT)) return false;
            const auto aspect = src == VK_IMAGE_ASPECT_COLOR_BIT ? dst : src;
            if (aspect != VK_IMAGE_ASPECT_DEPTH_BIT && aspect != VK_IMAGE_ASPECT_STENCIL_BIT) return false;
            const auto format = copyPlaneFormat(from->format, src);
            if (!copyCompatible(format, copyPlaneFormat(to->format, dst))) return false;
            planeRowBytes = VkDeviceSize(image.extent.width) * imageFormat(format).bytes;
            return planeRowBytes != 0;
        }
        VkDeviceSize transferScratchBytes() const
        {
            if (planeRowBytes)
                return std::min(planeRowBytes * image.extent.height, std::max<VkDeviceSize>(4 * 1024 * 1024, planeRowBytes));
            if (!patternBytes || (!to && region.size <= seedBytes && !((region.size | region.dstOffset) & 3)))
                return 0;
            const auto row = to ? region.size / footprint.imageExtent.height / footprint.imageExtent.depth /
                footprint.imageSubresource.layerCount : 0;
            const auto bytes = std::min(region.size, std::max<VkDeviceSize>(seedBytes * 1024, row));
            return (bytes + 3) & ~VkDeviceSize(3);
        }
        VkImageView attachment = VK_NULL_HANDLE;
        VkExtent2D size{};
        std::vector<VkClearRect> rectangles;
        std::size_t dispatch = SIZE_MAX;
        QueryHeap *query = nullptr;
        UINT first = 0, count = 0;
        bool resolve = false;
        QueryRange queryRange;
        UINT counters[CounterCount]{};
    };
    struct Counter {
        std::shared_ptr<NativeQueryPool> pool;
        UINT active = 0, count = 0;
    };
    using QueryKey = std::pair<ObjectId, UINT>;
    struct DescriptorUpdates {
        std::vector<VkDescriptorPoolSize> sizes;
        std::vector<std::pair<Dispatch *, const Dispatch *>> sets;
        std::vector<VkDescriptorSetLayout> layouts;
        std::vector<VkWriteDescriptorSet> writes, pushes;
        std::vector<VkDescriptorBufferInfo> buffers;
        std::vector<VkDescriptorImageInfo> images;
        std::vector<VkBufferView> views;
        std::vector<VkAccelerationStructureKHR> structures;
        std::vector<VkWriteDescriptorSetAccelerationStructureKHR> structureInfos;
        void clear()
        {
            sizes.clear();
            sets.clear();
            layouts.clear();
            writes.clear();
            pushes.clear();
            buffers.clear();
            images.clear();
            views.clear();
            structures.clear();
            structureInfos.clear();
        }
    };

    struct DrawStorage {
        std::unique_ptr<Draw> draw;
        std::vector<std::byte> arguments;
    };

    struct Batch {
        Submission pending;
        DescriptorUpdates updates;
        std::vector<Copy> copies;
        Counter counters[CounterCount]{};
        std::map<QueryKey, QueryRange> resolvedQueries;
        std::map<QueryHeap *, std::vector<bool>> writes;
        UINT scratchCount = 0;
        std::size_t capture = SIZE_MAX;
        std::vector<UINT> offsets;
        std::size_t offsetTables = 0;
        VkBuffer zeroInput = VK_NULL_HANDLE, transferScratch = VK_NULL_HANDLE;
        VkDeviceSize transferBytes = 0;
        bool timing = false;
        LARGE_INTEGER start{}, preparedAt{};
    };
    DeviceReply prepareDispatches(Batch &batch);
    DeviceReply applyDescriptors(Batch &batch);
    struct Encoder;
    DeviceReply prepareBatch(Queue &queue, Batch &batch, Encoder &encoder);
    DeviceReply encodeBatch(Queue &queue, Batch &batch, std::vector<DrawStorage> *recycle = nullptr);
    using ReadArguments = std::function<DeviceReply(const std::shared_ptr<Buffer> &, UINT64, UINT64, const std::byte *&)>;
    DeviceReply recordGraph(Batch &batch, const GraphProgram &program, const WorkGraphSetProgramCommand &binding,
        const std::byte *data, std::size_t extent, const ReadArguments &read, const std::function<DeviceReply()> &flush,
        const std::vector<std::byte> &arguments,
        const std::array<std::shared_ptr<Buffer>, 2> &heaps);
    DeviceReply recordAcceleration(Batch &batch, CommandOpcode opcode, const std::byte *data, std::size_t extent,
        const std::function<DeviceReply(const std::shared_ptr<Buffer> &, UINT64, UINT64, const std::byte *&)> &read,
        const std::function<DeviceReply()> &flush);
    DeviceReply resolveView(Texture &texture, VkFormat format, VkImageAspectFlags aspect, VkImageView &view,
                            UINT slice = UINT_MAX, bool target = false);
    DeviceReply prepareVideo(Submission &pending, Copy &copy, const ProcessVideoCommand &command);
    DeviceReply prepareFeedback(Batch &batch, const std::shared_ptr<Texture> &opaque, const std::shared_ptr<Texture> &texture,
                                const std::shared_ptr<Buffer> &buffer, const ResolveRegionCommand *resolve, const ClearUAVCommand *clear);
    DeviceReply prepareResolve(Batch &batch, Copy &copy, const ResolveRegionCommand &region);
    struct Encoder {
        std::optional<Batch> recording;
        std::vector<DrawStorage> recycled;
        DescriptorUpdates updates;
        std::vector<UINT> offsets;
        std::vector<Copy> copies;
        std::future<DeviceReply> encoded;
        DeviceReply finish()
        {
            if (!encoded.valid()) return {};
            try {
                auto reply = encoded.get();
                updates = std::move(recording->updates);
                updates.clear();
                offsets.swap(recording->offsets);
                offsets.clear();
                copies.swap(recording->copies);
                copies.clear();
                recording.reset();
                return reply;
            } catch (const std::bad_alloc &) {
                return failure(E_OUTOFMEMORY);
            }
        }
    };
    DeviceReply executeLists(Queue &queue, const std::vector<RecordingRange> &ranges, Encoder &encoder);
    DeviceReply execute(Queue &queue, const std::vector<RecordingRange> &ranges, bool asynchronous);
    VkResult collect(Queue &queue, std::uint64_t &completed, std::uint64_t required = 0);
    DeviceReply release(ObjectId id);
    DeviceReply dispatch(const DeviceRequest &request, std::vector<std::byte> payload, std::vector<std::uint8_t> &output);
};

DeviceReply VulkanDeviceService::State::initialize(const LUID &adapter, AsbGpuBudgetPage &budget, UINT64 &localBytes, bool queryOnly)
{
    loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loader)
        return failure(DXGI_ERROR_UNSUPPORTED);
    const auto instanceProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(loader, "vkGetInstanceProcAddr"));
    if (!instanceProc)
        return failure(DXGI_ERROR_UNSUPPORTED);
    const auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(instanceProc(nullptr, "vkCreateInstance"));
    if (!createInstance)
        return failure(DXGI_ERROR_UNSUPPORTED);
    auto app = vkInfo<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.pApplicationName = "App Sandbox GPU";
    app.apiVersion = VK_API_VERSION_1_2;
    auto instanceInfo = vkInfo<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    instanceInfo.pApplicationInfo = &app;
    auto status = createInstance(&instanceInfo, nullptr, &instance);
    if (status != VK_SUCCESS)
        return result(status);

    destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(instanceProc(instance, "vkDestroyInstance"));
    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(instanceProc(instance, "vkEnumeratePhysicalDevices"));
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(instanceProc(instance, "vkGetPhysicalDeviceProperties2"));
    const auto features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(instanceProc(instance, "vkGetPhysicalDeviceFeatures2"));
    const auto families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        instanceProc(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    const auto memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        instanceProc(instance, "vkGetPhysicalDeviceMemoryProperties"));
    const auto extensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        instanceProc(instance, "vkEnumerateDeviceExtensionProperties"));
    const auto external = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalBufferProperties>(
        instanceProc(instance, "vkGetPhysicalDeviceExternalBufferProperties"));
    const auto logical = reinterpret_cast<PFN_vkCreateDevice>(instanceProc(instance, "vkCreateDevice"));
    const auto deviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(instanceProc(instance, "vkGetDeviceProcAddr"));
    imageProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        instanceProc(instance, "vkGetPhysicalDeviceImageFormatProperties2"));
    const auto semaphoreProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(
        instanceProc(instance, "vkGetPhysicalDeviceExternalSemaphoreProperties"));
    formatProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(
        instanceProc(instance, "vkGetPhysicalDeviceFormatProperties"));
    if (!formatProperties || !imageProperties || !semaphoreProperties || !destroyInstance || !enumerate || !properties || !features || !families || !memory || !extensions || !external || !logical || !deviceProc)
        return failure(DXGI_ERROR_UNSUPPORTED);

    std::uint32_t count = 0;
    status = enumerate(instance, &count, nullptr);
    if (status != VK_SUCCESS)
        return result(status);
    std::vector<VkPhysicalDevice> adapters(count);
    if (count && (status = enumerate(instance, &count, adapters.data())) != VK_SUCCESS)
        return result(status);
    adapters.resize(count);
    const bool specified = adapter.LowPart || adapter.HighPart;
    static_assert(sizeof(LUID) == VK_LUID_SIZE);
    std::vector<const char *> extensionsRequired = {VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
        VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME};
    const char *clockProc = nullptr;
    const char *divisorExtension = nullptr;
    bool robustImages = false, robustImages2 = false, robustBuffers2 = false, vertexRanges = false;
    bool insufficientMemory = false, unalignedVertices = false;
    UINT64 sharedBytes = 0;
    std::vector<VkExtensionProperties> available;
    for (std::size_t index = 0; index < adapters.size(); ++index) {
        const auto candidate = adapters[index];
        auto identity = vkInfo<VkPhysicalDeviceIDProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES);
        auto properties2 = vkInfo<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
        properties2.pNext = &identity;
        properties(candidate, &properties2);
        if (properties2.properties.apiVersion < VK_API_VERSION_1_2 ||
            properties2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ||
            !identity.deviceLUIDValid || (specified && std::memcmp(identity.deviceLUID, &adapter, sizeof(adapter))))
            continue;
        memory(candidate, &memoryProperties);
        localBytes = sharedBytes = 0;
        for (UINT i = 0; i < memoryProperties.memoryHeapCount; ++i) {
            const auto &heap = memoryProperties.memoryHeaps[i];
            auto &capacity = heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? localBytes : sharedBytes;
            capacity = std::max<UINT64>(capacity, heap.size);
        }
        if (budget.capacity > localBytes) {
            insufficientMemory = true;
            continue;
        }
        std::uint32_t extensionCount = 0;
        status = extensions(candidate, nullptr, &extensionCount, nullptr);
        if (status != VK_SUCCESS)
            return result(status);
        available.resize(extensionCount);
        if (!extensionCount || extensions(candidate, nullptr, &extensionCount, available.data()) != VK_SUCCESS ||
            !std::all_of(extensionsRequired.begin(), extensionsRequired.end(), [&](const char *name) {
                return std::any_of(available.begin(), available.end(), [&](const auto &item) {
                    return std::strcmp(item.extensionName, name) == 0;
                });
            }))
            continue;
        auto timeline = vkInfo<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        auto fence = vkInfo<VkPhysicalDeviceExternalSemaphoreInfo>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO);
        fence.pNext = &timeline;
        fence.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        auto supportedFence = vkInfo<VkExternalSemaphoreProperties>(VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES);
        semaphoreProperties(candidate, &fence, &supportedFence);
        if (!(supportedFence.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT))
            continue;
        auto host = vkInfo<VkPhysicalDeviceExternalMemoryHostPropertiesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT);
        auto limits = vkInfo<VkPhysicalDeviceMaintenance3Properties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES);
        auto subgroup = vkInfo<VkPhysicalDeviceSubgroupProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES);
        auto sm = vkInfo<VkPhysicalDeviceShaderSMBuiltinsPropertiesNV>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_PROPERTIES_NV);
        auto core = vkInfo<VkPhysicalDeviceShaderCorePropertiesAMD>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_AMD);
        auto active = vkInfo<VkPhysicalDeviceShaderCoreProperties2AMD>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_2_AMD);
        const auto has = [&](const char *name, UINT minimum = 1) {
            return std::any_of(available.begin(), available.end(), [&](const auto &entry) {
                return entry.specVersion >= minimum && std::strcmp(entry.extensionName, name) == 0;
            });
        };
        if (has(VK_NV_SHADER_SM_BUILTINS_EXTENSION_NAME)) subgroup.pNext = &sm;
        else if (has(VK_AMD_SHADER_CORE_PROPERTIES_EXTENSION_NAME)) {
            subgroup.pNext = &core;
            if (has(VK_AMD_SHADER_CORE_PROPERTIES_2_EXTENSION_NAME)) core.pNext = &active;
        }
        auto borderProperties = vkInfo<VkPhysicalDeviceCustomBorderColorPropertiesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT);
        if (has(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) {
            borderProperties.pNext = subgroup.pNext;
            subgroup.pNext = &borderProperties;
        }
        auto driver = vkInfo<VkPhysicalDeviceDriverProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES);
        const bool hasMesh = has(VK_EXT_MESH_SHADER_EXTENSION_NAME);
        auto meshLimits = vkInfo<VkPhysicalDeviceMeshShaderPropertiesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT);
        auto derivativeLimits = vkInfo<VkPhysicalDeviceComputeShaderDerivativesPropertiesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_PROPERTIES_KHR);
        driver.pNext = subgroup.pNext;
        subgroup.pNext = &driver;
        if (hasMesh) {
            meshLimits.pNext = subgroup.pNext;
            subgroup.pNext = &meshLimits;
            if (has(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) {
                derivativeLimits.pNext = subgroup.pNext;
                subgroup.pNext = &derivativeLimits;
            }
        }
        const bool hasRaytracing = has(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
            has(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) && has(VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
            has(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) && has(VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME);
        auto acceleration = vkInfo<VkPhysicalDeviceAccelerationStructurePropertiesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR);
        auto rays = vkInfo<VkPhysicalDeviceRayTracingPipelinePropertiesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR);
        if (hasRaytracing) {
            rays.pNext = subgroup.pNext;
            acceleration.pNext = &rays;
            subgroup.pNext = &acceleration;
        }
        const bool hasFeedback = has(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME);
        auto feedbackProperties = vkInfo<VkPhysicalDeviceTransformFeedbackPropertiesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT);
        if (hasFeedback) {
            feedbackProperties.pNext = subgroup.pNext;
            subgroup.pNext = &feedbackProperties;
        }
        const bool divisorKHR = has(VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
        const bool divisorEXT = !divisorKHR && has(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME, 3);
        auto divisors = vkInfo<VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR);
        auto extDivisors = vkInfo<VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT);
        if (divisorKHR) {
            divisors.pNext = subgroup.pNext;
            subgroup.pNext = &divisors;
        } else if (divisorEXT) {
            extDivisors.pNext = subgroup.pNext;
            subgroup.pNext = &extDivisors;
        }
        auto texels = vkInfo<VkPhysicalDeviceTexelBufferAlignmentProperties>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_PROPERTIES);
        auto alignment = vkInfo<VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_FEATURES_EXT);
        if (has(VK_EXT_TEXEL_BUFFER_ALIGNMENT_EXTENSION_NAME)) {
            texels.pNext = subgroup.pNext;
            subgroup.pNext = &texels;
        }
        auto locations = vkInfo<VkPhysicalDeviceSampleLocationsPropertiesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT);
        if (has(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME)) {
            locations.pNext = subgroup.pNext;
            subgroup.pNext = &locations;
        }
        auto reduction = vkInfo<VkPhysicalDeviceSamplerFilterMinmaxProperties>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_FILTER_MINMAX_PROPERTIES);
        reduction.pNext = &subgroup;
        limits.pNext = &reduction;
        host.pNext = &limits;
        properties2.pNext = &host;
        properties(candidate, &properties2);
        const auto width = subgroup.subgroupSize;
        if (width < 4 || width > 128 || (width & (width - 1))) continue;
        UINT64 lanes = properties2.properties.limits.maxComputeWorkGroupInvocations / width * width;
        if (sm.shaderSMCount && sm.shaderWarpsPerSM)
            lanes = UINT64(sm.shaderSMCount) * sm.shaderWarpsPerSM * width;
        else if (active.activeComputeUnitCount && core.simdPerComputeUnit && core.wavefrontsPerSimd && core.wavefrontSize)
            lanes = UINT64(active.activeComputeUnitCount) * core.simdPerComputeUnit * core.wavefrontsPerSimd * core.wavefrontSize;
        if (!lanes || lanes > UINT32_MAX || lanes % width) continue;
        if (!host.minImportedHostPointerAlignment || 65536 % host.minImportedHostPointerAlignment)
            continue;
        auto query = vkInfo<VkPhysicalDeviceExternalBufferInfo>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO);
        query.usage = bufferUsage;
        query.handleType = hostHandle;
        auto support = vkInfo<VkExternalBufferProperties>(VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES);
        external(candidate, &query, &support);
        const auto flags = support.externalMemoryProperties.externalMemoryFeatures;
        if (!(flags & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) || (flags & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT))
            continue;
        auto feedback = vkInfo<VkPhysicalDeviceTransformFeedbackFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT);
        auto enabled = vkInfo<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
        auto supported = vkInfo<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        auto rendering = vkInfo<VkPhysicalDeviceDynamicRenderingFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES);
        auto maintenance = vkInfo<VkPhysicalDeviceMaintenance5FeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR);
        auto maintenance6 = vkInfo<VkPhysicalDeviceMaintenance6FeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR);
        auto border = vkInfo<VkPhysicalDeviceCustomBorderColorFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT);
        auto unused = vkInfo<VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT);
        auto barycentric = vkInfo<VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR);
        auto sliced = vkInfo<VkPhysicalDeviceImageSlicedViewOf3DFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_SLICED_VIEW_OF_3D_FEATURES_EXT);
        auto viewLod = vkInfo<VkPhysicalDeviceImageViewMinLodFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_VIEW_MIN_LOD_FEATURES_EXT);
        auto robustness = vkInfo<VkPhysicalDeviceImageRobustnessFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES_EXT);
        auto robustness2 = vkInfo<VkPhysicalDeviceRobustness2FeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT);
        auto divisor = vkInfo<VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR);
        auto clip = vkInfo<VkPhysicalDeviceDepthClipEnableFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT);
        auto bias = vkInfo<VkPhysicalDeviceDepthBiasControlFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT);
        auto interlock = vkInfo<VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT);
        auto reconvergence = vkInfo<VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR);
        auto demote = vkInfo<VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES);
        auto imageAtomic = vkInfo<VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT);
        auto narrow = vkInfo<VkPhysicalDevice16BitStorageFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES);
        auto drawParameters = vkInfo<VkPhysicalDeviceShaderDrawParametersFeatures>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES);
        auto full = vkInfo<VkPhysicalDeviceSubgroupSizeControlFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES);
        enabled.pNext = &rendering;
        if (has(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)) {
            full.pNext = enabled.pNext;
            enabled.pNext = &full;
        }
        if (has(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) rendering.pNext = &maintenance;
        auto offsets = vkInfo<VkPhysicalDeviceMaintenance8FeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_8_FEATURES_KHR);
        auto packed = vkInfo<VkPhysicalDevice4444FormatsFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT);
        if (has(VK_EXT_4444_FORMATS_EXTENSION_NAME)) {
            packed.pNext = rendering.pNext;
            rendering.pNext = &packed;
        }
        if (has(VK_KHR_MAINTENANCE_8_EXTENSION_NAME)) {
            offsets.pNext = rendering.pNext;
            rendering.pNext = &offsets;
        }
        if (has(VK_KHR_MAINTENANCE_6_EXTENSION_NAME)) {
            maintenance6.pNext = rendering.pNext;
            rendering.pNext = &maintenance6;
        }
        if (has(VK_EXT_TEXEL_BUFFER_ALIGNMENT_EXTENSION_NAME)) {
            alignment.pNext = rendering.pNext;
            rendering.pNext = &alignment;
        }
        if (has(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME)) {
            interlock.pNext = rendering.pNext;
            rendering.pNext = &interlock;
        }
        auto quads = vkInfo<VkPhysicalDeviceShaderQuadControlFeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR);
        if (has(VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME)) {
            quads.pNext = rendering.pNext;
            rendering.pNext = &quads;
        }
        if (has(VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME)) {
            reconvergence.pNext = rendering.pNext;
            rendering.pNext = &reconvergence;
        }
        if (has(VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME)) {
            demote.pNext = rendering.pNext;
            rendering.pNext = &demote;
        }
        if (has(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME)) {
            imageAtomic.pNext = rendering.pNext;
            rendering.pNext = &imageAtomic;
        }
        narrow.pNext = rendering.pNext;
        rendering.pNext = &narrow;
        drawParameters.pNext = rendering.pNext;
        rendering.pNext = &drawParameters;
        if (divisorKHR || divisorEXT) {
            divisor.pNext = rendering.pNext;
            rendering.pNext = &divisor;
        }
        auto lines = vkInfo<VkPhysicalDeviceLineRasterizationFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT);
        if (has(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME)) {
            lines.pNext = rendering.pNext;
            rendering.pNext = &lines;
        }
        if (has(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME)) {
            clip.pNext = rendering.pNext;
            rendering.pNext = &clip;
        }
        if (has(VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME)) {
            bias.pNext = rendering.pNext;
            rendering.pNext = &bias;
        }
        auto mesh = vkInfo<VkPhysicalDeviceMeshShaderFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT);
        auto accelerationFeatures = vkInfo<VkPhysicalDeviceAccelerationStructureFeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR);
        auto rayPipeline = vkInfo<VkPhysicalDeviceRayTracingPipelineFeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR);
        auto rayQuery = vkInfo<VkPhysicalDeviceRayQueryFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR);
        auto rayMaintenance = vkInfo<VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR);
        if (hasRaytracing) {
            rayMaintenance.pNext = rendering.pNext;
            rayQuery.pNext = &rayMaintenance;
            rayPipeline.pNext = &rayQuery;
            accelerationFeatures.pNext = &rayPipeline;
            rendering.pNext = &accelerationFeatures;
        }
        if (hasMesh) {
            mesh.pNext = rendering.pNext;
            rendering.pNext = &mesh;
        }
        if (hasFeedback) {
            feedback.pNext = rendering.pNext;
            rendering.pNext = &feedback;
        }
        if (has(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) {
            border.pNext = rendering.pNext;
            rendering.pNext = &border;
        }
        if (has(VK_EXT_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_EXTENSION_NAME)) {
            unused.pNext = rendering.pNext;
            rendering.pNext = &unused;
        }
        auto derivatives = vkInfo<VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR);
        if (has(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) {
            derivatives.pNext = rendering.pNext;
            rendering.pNext = &derivatives;
        }
        if (has(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME)) {
            barycentric.pNext = rendering.pNext;
            rendering.pNext = &barycentric;
        }
        if (has(VK_EXT_IMAGE_SLICED_VIEW_OF_3D_EXTENSION_NAME)) {
            sliced.pNext = rendering.pNext;
            rendering.pNext = &sliced;
        }
        if (has(VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME)) {
            viewLod.pNext = rendering.pNext;
            rendering.pNext = &viewLod;
        }
        if (has(VK_EXT_IMAGE_ROBUSTNESS_EXTENSION_NAME)) {
            robustness.pNext = rendering.pNext;
            rendering.pNext = &robustness;
        }
        if (has(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME)) {
            robustness2.pNext = rendering.pNext;
            rendering.pNext = &robustness2;
        }
        auto vertexState = vkInfo<VkPhysicalDeviceExtendedDynamicStateFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT);
        if (has(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) {
            vertexState.pNext = rendering.pNext;
            rendering.pNext = &vertexState;
        }
        auto vertexInput = vkInfo<VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT);
        auto legacyAttributes = vkInfo<VkPhysicalDeviceLegacyVertexAttributesFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LEGACY_VERTEX_ATTRIBUTES_FEATURES_EXT);
        if (has(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME) && has(VK_EXT_LEGACY_VERTEX_ATTRIBUTES_EXTENSION_NAME)) {
            vertexInput.pNext = rendering.pNext;
            legacyAttributes.pNext = &vertexInput;
            rendering.pNext = &legacyAttributes;
        }
        auto pageable = vkInfo<VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT);
        auto priorityFeatures = vkInfo<VkPhysicalDeviceMemoryPriorityFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT);
        if (has(VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME) && has(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME)) {
            pageable.pNext = rendering.pNext;
            priorityFeatures.pNext = &pageable;
            rendering.pNext = &priorityFeatures;
        }
        supported.pNext = &enabled;
        features(candidate, &supported);
        if (!enabled.timelineSemaphore || !enabled.bufferDeviceAddress || !rendering.dynamicRendering)
            continue;
        std::uint32_t familyCount = 0;
        families(candidate, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> queuesAvailable(familyCount);
        families(candidate, &familyCount, queuesAvailable.data());
        for (std::uint32_t i = 0; i < familyCount; ++i) {
            constexpr VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if (!queuesAvailable[i].queueCount || (queuesAvailable[i].queueFlags & required) != required)
                continue;
            constexpr auto programmable = VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT;
            const bool programmableDepthCopies = locations.variableSampleLocations && locations.sampleLocationSubPixelBits >= 4 &&
                locations.sampleLocationCoordinateRange[0] <= 0 && locations.sampleLocationCoordinateRange[1] >= 15.0f / 16 &&
                (locations.sampleLocationSampleCounts & programmable) == programmable;
            if (!specified && !programmableDepthCopies && index + 1 < adapters.size()) {
                if (adapters.size() == count) adapters.push_back(candidate);
                break;
            }
            queueFamily = i;
            timestampBits = queuesAvailable[i].timestampValidBits;
            if (timestampBits && properties2.properties.limits.timestampPeriod > 0) {
                const bool khr = has(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
                if (khr || has(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) {
                    const auto domains = reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR>(
                        instanceProc(instance, khr ? "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR" :
                            "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT"));
                    VkTimeDomainKHR clocks[8]{};
                    UINT n = ARRAYSIZE(clocks);
                    if (domains && domains(candidate, &n, clocks) == VK_SUCCESS &&
                        std::find(clocks, clocks + n, VK_TIME_DOMAIN_DEVICE_KHR) != clocks + n &&
                        std::find(clocks, clocks + n, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR) != clocks + n) {
                        extensionsRequired.push_back(khr ? VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME :
                            VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
                        clockProc = khr ? "vkGetCalibratedTimestampsKHR" : "vkGetCalibratedTimestampsEXT";
                    }
                }
            }
            physical = candidate;
            driverId = driver.driverID;
            maximumAllocation = limits.maxMemoryAllocationSize;
            physicalLimits = properties2.properties.limits;
            if (alignment.texelBufferAlignment) {
                texelLimits = texels;
                texelLimits.pNext = nullptr;
            }
            subgroupStages = subgroup.supportedStages;
            subgroupOperations = subgroup.supportedOperations;
            static_assert(PartitionedSubgroup == VK_SUBGROUP_FEATURE_PARTITIONED_BIT_NV);
            if (!has(VK_NV_SHADER_SUBGROUP_PARTITIONED_EXTENSION_NAME)) subgroupOperations &= ~PartitionedSubgroup;
            waveWidth = width;
            totalLanes = static_cast<UINT>(lanes);
            if (has(VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME))
                extendedFormatProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
                    instanceProc(instance, "vkGetPhysicalDeviceFormatProperties2"));
            deviceFeatures.robustBufferAccess = supported.features.robustBufferAccess;
            deviceFeatures.multiDrawIndirect = supported.features.multiDrawIndirect;
            deviceFeatures.drawIndirectFirstInstance = supported.features.drawIndirectFirstInstance;
            deviceFeatures.shaderImageGatherExtended = supported.features.shaderImageGatherExtended;
            deviceFeatures.shaderResourceMinLod = supported.features.shaderResourceMinLod;
            computeDerivatives = derivatives.computeDerivativeGroupLinear && derivatives.computeDerivativeGroupQuads;
            meshShaders = mesh.meshShader && mesh.taskShader && mesh.meshShaderQueries && supported.features.pipelineStatisticsQuery &&
                meshLimits.maxTaskWorkGroupTotalCount >= MeshDispatchMaximumGroups &&
                meshLimits.maxMeshWorkGroupTotalCount >= MeshDispatchMaximumGroups &&
                meshLimits.maxMeshOutputVertices >= 256 && meshLimits.maxMeshOutputPrimitives >= 256 &&
                meshLimits.maxTaskWorkGroupInvocations >= 128 && meshLimits.maxMeshWorkGroupInvocations >= 128;
            for (UINT axis = 0; axis < 3 && meshShaders; ++axis)
                meshShaders = meshLimits.maxTaskWorkGroupCount[axis] >= 65535 && meshLimits.maxMeshWorkGroupCount[axis] >= 65535;
            if (meshShaders) {
                meshProperties = meshLimits;
                meshProperties.pNext = nullptr;
                meshDerivatives = computeDerivatives && derivativeLimits.meshAndTaskShaderDerivatives;
            }
            features12.shaderBufferInt64Atomics = enabled.shaderBufferInt64Atomics;
            features12.shaderSharedInt64Atomics = enabled.shaderSharedInt64Atomics;
            features12.drawIndirectCount = enabled.drawIndirectCount;
            features12.shaderSubgroupExtendedTypes = enabled.shaderSubgroupExtendedTypes;
            storage16 = narrow.storageBuffer16BitAccess != VK_FALSE;
            pixelInterlock = interlock.fragmentShaderPixelInterlock && supported.features.fragmentStoresAndAtomics;
            computeFullSubgroups = full.computeFullSubgroups != VK_FALSE;
            maximalReconvergence = reconvergence.shaderMaximalReconvergence != VK_FALSE;
            quadControl = maximalReconvergence && quads.shaderQuadControl;
            demoteToHelper = demote.shaderDemoteToHelperInvocation != VK_FALSE;
            deviceFeatures.shaderInt16 = supported.features.shaderInt16;
            features12.shaderFloat16 = enabled.shaderFloat16;
            deviceFeatures.shaderInt64 = supported.features.shaderInt64;
            imageInt64Atomics = deviceFeatures.shaderInt64 && imageAtomic.shaderImageInt64Atomics;
            if (imageInt64Atomics) {
                constexpr auto atomicFeatures = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT;
                for (auto format : {VK_FORMAT_R64_UINT, VK_FORMAT_R64_SINT}) {
                    VkFormatProperties imageSupport{};
                    formatProperties(physical, format, &imageSupport);
                    if ((imageSupport.optimalTilingFeatures & atomicFeatures) != atomicFeatures) imageInt64Atomics = false;
                }
            }
            sparseImageInt64Atomics = imageInt64Atomics && imageAtomic.sparseImageInt64Atomics;
            deviceFeatures.shaderFloat64 = supported.features.shaderFloat64;
            features12.shaderOutputLayer = enabled.shaderOutputLayer;
            features12.shaderOutputViewportIndex = enabled.shaderOutputViewportIndex;
            features12.descriptorIndexing = enabled.descriptorIndexing;
            features12.shaderSampledImageArrayNonUniformIndexing = enabled.shaderSampledImageArrayNonUniformIndexing;
            features12.shaderStorageImageArrayNonUniformIndexing = enabled.shaderStorageImageArrayNonUniformIndexing;
            features12.shaderStorageBufferArrayNonUniformIndexing = enabled.shaderStorageBufferArrayNonUniformIndexing;
            features12.shaderUniformTexelBufferArrayNonUniformIndexing = enabled.shaderUniformTexelBufferArrayNonUniformIndexing;
            features12.shaderStorageTexelBufferArrayNonUniformIndexing = enabled.shaderStorageTexelBufferArrayNonUniformIndexing;
            deviceFeatures.imageCubeArray = supported.features.imageCubeArray;
            deviceFeatures.textureCompressionBC = supported.features.textureCompressionBC;
            deviceFeatures.shaderStorageImageMultisample = supported.features.shaderStorageImageMultisample;
            deviceFeatures.shaderStorageImageExtendedFormats = supported.features.shaderStorageImageExtendedFormats;
            deviceFeatures.shaderStorageImageReadWithoutFormat = supported.features.shaderStorageImageReadWithoutFormat;
            deviceFeatures.shaderStorageImageWriteWithoutFormat = supported.features.shaderStorageImageWriteWithoutFormat;
            deviceFeatures.samplerAnisotropy = supported.features.samplerAnisotropy;
            deviceFeatures.sampleRateShading = supported.features.sampleRateShading;
            deviceFeatures.independentBlend = supported.features.independentBlend;
            deviceFeatures.logicOp = supported.features.logicOp;
            deviceFeatures.dualSrcBlend = supported.features.dualSrcBlend;
            deviceFeatures.depthClamp = supported.features.depthClamp;
            deviceFeatures.shaderClipDistance = supported.features.shaderClipDistance;
            deviceFeatures.shaderCullDistance = supported.features.shaderCullDistance;
            deviceFeatures.depthBiasClamp = supported.features.depthBiasClamp;
            shaderDrawParameters = drawParameters.shaderDrawParameters != VK_FALSE;
            smoothLines = lines.smoothLines != VK_FALSE;
            separateDepthClip = clip.depthClipEnable && deviceFeatures.depthClamp;
            exactDepthBias = bias.depthBiasControl && bias.depthBiasExact;
            unormDepthBias = bias.depthBiasControl && bias.leastRepresentableValueForceUnormRepresentation;
            if (divisor.vertexAttributeInstanceRateDivisor) {
                divisorExtension = divisorKHR ? VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME :
                                                VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
                maxVertexDivisor = divisorKHR ? divisors.maxVertexAttribDivisor : extDivisors.maxVertexAttribDivisor;
                zeroVertexDivisor = divisor.vertexAttributeInstanceRateZeroDivisor != VK_FALSE;
                nonzeroFirstInstance = divisorEXT || divisors.supportsNonZeroFirstInstance;
            }
            deviceFeatures.fillModeNonSolid = supported.features.fillModeNonSolid;
            deviceFeatures.fragmentStoresAndAtomics = supported.features.fragmentStoresAndAtomics;
            deviceFeatures.vertexPipelineStoresAndAtomics = supported.features.vertexPipelineStoresAndAtomics;
            deviceFeatures.tessellationShader = supported.features.tessellationShader;
            deviceFeatures.geometryShader = supported.features.geometryShader;
            deviceFeatures.multiViewport = supported.features.multiViewport;
            if (feedback.transformFeedback) {
                query.usage = bufferUsage | feedbackUsage;
                external(candidate, &query, &support);
                const auto usage = support.externalMemoryProperties.externalMemoryFeatures;
                if ((usage & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) && !(usage & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)) {
                    transformFeedback = true;
                    geometryStreams = feedback.geometryStreams && deviceFeatures.geometryShader;
                    feedbackLimits = feedbackProperties;
                    feedbackLimits.pNext = nullptr;
                    bufferUsage = query.usage;
                }
            }
            if (accelerationFeatures.accelerationStructure && rayQuery.rayQuery && rayPipeline.rayTracingPipeline &&
                rayPipeline.rayTraversalPrimitiveCulling && rayMaintenance.rayTracingMaintenance1 &&
                rays.maxShaderGroupStride >= D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE &&
                acceleration.minAccelerationStructureScratchOffsetAlignment <= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT &&
                rays.shaderGroupHandleSize == D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES &&
                rays.shaderGroupHandleAlignment <= D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT &&
                rays.shaderGroupBaseAlignment <= D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT &&
                rays.maxRayRecursionDepth >= D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH &&
                VulkanRaytracingGeometry::supported(candidate, formatProperties)) {
                query.usage = bufferUsage | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR;
                external(candidate, &query, &support);
                const auto usage = support.externalMemoryProperties.externalMemoryFeatures;
                if ((usage & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) && !(usage & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)) {
                    raytracing = true;
                    accelerationLimits = acceleration;
                    accelerationLimits.pNext = nullptr;
                    rayLimits = rays;
                    rayLimits.pNext = nullptr;
                    const auto &gpu = properties2.properties;
                    const std::uint32_t version[]{1, gpu.vendorID, gpu.deviceID, gpu.driverVersion};
                    std::memcpy(raytracingIdentifier + 16, version, sizeof(version));
                    bufferUsage = query.usage;
                }
            }
            if ((queuesAvailable[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) &&
                supported.features.sparseBinding && supported.features.sparseResidencyBuffer &&
                supported.features.sparseResidencyImage2D && supported.features.sparseResidencyAliased &&
                properties2.properties.sparseProperties.residencyStandard2DBlockShape) {
                deviceFeatures.sparseBinding = VK_TRUE;
                deviceFeatures.sparseResidencyBuffer = VK_TRUE;
                deviceFeatures.sparseResidencyImage2D = VK_TRUE;
                deviceFeatures.sparseResidencyAliased = VK_TRUE;
                const auto &sparse = properties2.properties.sparseProperties;
                deviceFeatures.shaderResourceResidency = supported.features.shaderResourceResidency &&
                    deviceFeatures.shaderResourceMinLod && sparse.residencyNonResidentStrict && !sparse.residencyAlignedMipSize &&
                    enabled.samplerFilterMinmax && reduction.filterMinmaxSingleComponentFormats;
                query.flags = sparseBufferFlags;
                query.usage = bufferUsage;
                external(candidate, &query, &support);
                const auto usage = support.externalMemoryProperties.externalMemoryFeatures;
                sparseHostBuffers = (usage & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) &&
                    !(usage & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
            }
            deviceFeatures.depthBounds = supported.features.depthBounds;
            deviceFeatures.occlusionQueryPrecise = supported.features.occlusionQueryPrecise;
            deviceFeatures.pipelineStatisticsQuery = supported.features.pipelineStatisticsQuery;
            features12.samplerMirrorClampToEdge = enabled.samplerMirrorClampToEdge;
            features12.samplerFilterMinmax = enabled.samplerFilterMinmax;
            samplerReduction = enabled.samplerFilterMinmax && reduction.filterMinmaxSingleComponentFormats &&
                reduction.filterMinmaxImageComponentMapping;
            maintenance5 = maintenance.maintenance5 != VK_FALSE;
            maintenance8 = offsets.maintenance8 != VK_FALSE;
            packed4444 = packed.formatA4R4G4B4 != VK_FALSE;
            if (border.customBorderColors && border.customBorderColorWithoutFormat)
                customBorderLimit = borderProperties.maxCustomBorderColorSamplers;
            sliced3D = sliced.imageSlicedViewOf3D != VK_FALSE;
            imageViewMinLod = viewLod.minLod != VK_FALSE;
            barycentrics = barycentric.fragmentShaderBarycentric != VK_FALSE;
            unusedAttachments = unused.dynamicRenderingUnusedAttachments != VK_FALSE;
            sampleLocations = programmableDepthCopies;
            constexpr auto forced = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT | VK_SAMPLE_COUNT_16_BIT;
            mixedSamples = sampleLocations && physicalLimits.standardSampleLocations &&
                (physicalLimits.framebufferNoAttachmentsSampleCounts & forced) == forced &&
                !(physicalLimits.framebufferColorSampleCounts & ~(locations.sampleLocationSampleCounts | VK_SAMPLE_COUNT_1_BIT)) &&
                has(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
            if (has(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
                auto push = vkInfo<VkPhysicalDevicePushDescriptorPropertiesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR);
                auto pushLimits = vkInfo<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
                pushLimits.pNext = &push;
                properties(candidate, &pushLimits);
                maxPushDescriptors = push.maxPushDescriptors;
            }
            stencilExport = has(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
            unrestrictedDepth = has(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
            vertexRanges = vertexState.extendedDynamicState != VK_FALSE;
            unalignedVertices = vertexInput.vertexInputDynamicState && legacyAttributes.legacyVertexAttributes;
            robustImages = robustness.robustImageAccess != VK_FALSE;
            robustImages2 = robustness2.robustImageAccess2 != VK_FALSE;
            robustBuffers2 = deviceFeatures.robustBufferAccess && robustness2.robustBufferAccess2;
            nullDescriptor = robustness2.nullDescriptor != VK_FALSE;
            nullIndexBuffer = nullDescriptor && maintenance6.maintenance6;
            unified = properties2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
            pageableLocal = !unified && pageable.pageableDeviceLocalMemory && priorityFeatures.memoryPriority;
            std::memcpy(&luid, identity.deviceLUID, sizeof(luid));
            importAlignment = host.minImportedHostPointerAlignment;
            break;
        }
        if (physical)
            break;
    }
    if (!physical)
        return failure(insufficientMemory ? E_OUTOFMEMORY : DXGI_ERROR_UNSUPPORTED);
    if (unified) sharedBytes = localBytes - budget.capacity;
    budget.shared_capacity = std::min<UINT64>(budget.shared_capacity, sharedBytes & ~UINT64_C(65535));
    maximumAllocation = std::min<UINT64>(maximumAllocation, localBytes);
    if (!maximumAllocation) return failure(DXGI_ERROR_UNSUPPORTED);
    if (queryOnly) return {};
    const float priority = 1.0f;
    auto queueInfo = vkInfo<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    queueInfo.queueFamilyIndex = queueFamily;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;
    std::vector<VkDeviceQueueCreateInfo> deviceQueues{queueInfo};
    videoDevice.discover(instance, physical, instanceProc, queueFamily, available, extensionsRequired, deviceQueues);
    auto enabled = features12;
    auto dynamic = vkInfo<VkPhysicalDeviceDynamicRenderingFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES);
    dynamic.dynamicRendering = VK_TRUE;
    auto accelerationFeatures = vkInfo<VkPhysicalDeviceAccelerationStructureFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR);
    auto rayPipeline = vkInfo<VkPhysicalDeviceRayTracingPipelineFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR);
    auto rayQuery = vkInfo<VkPhysicalDeviceRayQueryFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR);
    auto rayMaintenance = vkInfo<VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR);
    if (raytracing) {
        extensionsRequired.insert(extensionsRequired.end(), {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
            VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
            VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME});
        accelerationFeatures.accelerationStructure = rayQuery.rayQuery = VK_TRUE;
        rayPipeline.rayTracingPipeline = rayPipeline.rayTraversalPrimitiveCulling = VK_TRUE;
        rayMaintenance.rayTracingMaintenance1 = VK_TRUE;
        rayMaintenance.pNext = dynamic.pNext;
        rayQuery.pNext = &rayMaintenance;
        rayPipeline.pNext = &rayQuery;
        accelerationFeatures.pNext = &rayPipeline;
        dynamic.pNext = &accelerationFeatures;
    }
    auto maintenance = vkInfo<VkPhysicalDeviceMaintenance5FeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR);
    auto offsetFeatures = vkInfo<VkPhysicalDeviceMaintenance8FeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_8_FEATURES_KHR);
    auto packedFeatures = vkInfo<VkPhysicalDevice4444FormatsFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT);
    if (packed4444) {
        extensionsRequired.push_back(VK_EXT_4444_FORMATS_EXTENSION_NAME);
        packedFeatures.formatA4R4G4B4 = VK_TRUE;
        packedFeatures.pNext = dynamic.pNext;
        dynamic.pNext = &packedFeatures;
    }
    if (maintenance8) {
        extensionsRequired.push_back(VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
        offsetFeatures.maintenance8 = VK_TRUE;
        offsetFeatures.pNext = dynamic.pNext;
        dynamic.pNext = &offsetFeatures;
    }
    if (maintenance5) {
        extensionsRequired.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
        maintenance.maintenance5 = VK_TRUE;
        maintenance.pNext = dynamic.pNext;
        dynamic.pNext = &maintenance;
    }
    auto maintenance6 = vkInfo<VkPhysicalDeviceMaintenance6FeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR);
    if (nullIndexBuffer) {
        extensionsRequired.push_back(VK_KHR_MAINTENANCE_6_EXTENSION_NAME);
        maintenance6.maintenance6 = VK_TRUE;
        maintenance6.pNext = dynamic.pNext;
        dynamic.pNext = &maintenance6;
    }
    auto border = vkInfo<VkPhysicalDeviceCustomBorderColorFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT);
    if (customBorderLimit) {
        extensionsRequired.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
        border.customBorderColors = border.customBorderColorWithoutFormat = VK_TRUE;
        border.pNext = dynamic.pNext;
        dynamic.pNext = &border;
    }
    auto sliced = vkInfo<VkPhysicalDeviceImageSlicedViewOf3DFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_SLICED_VIEW_OF_3D_FEATURES_EXT);
    auto barycentric = vkInfo<VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR);
    auto unused = vkInfo<VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT);
    if (unusedAttachments) {
        extensionsRequired.push_back(VK_EXT_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_EXTENSION_NAME);
        unused.dynamicRenderingUnusedAttachments = VK_TRUE;
        unused.pNext = dynamic.pNext;
        dynamic.pNext = &unused;
    }
    if (barycentrics) {
        extensionsRequired.push_back(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
        barycentric.fragmentShaderBarycentric = VK_TRUE;
        barycentric.pNext = dynamic.pNext;
        dynamic.pNext = &barycentric;
    }
    if (sliced3D) {
        extensionsRequired.push_back(VK_EXT_IMAGE_SLICED_VIEW_OF_3D_EXTENSION_NAME);
        sliced.imageSlicedViewOf3D = VK_TRUE;
        sliced.pNext = dynamic.pNext;
        dynamic.pNext = &sliced;
    }
    auto viewLod = vkInfo<VkPhysicalDeviceImageViewMinLodFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_VIEW_MIN_LOD_FEATURES_EXT);
    if (imageViewMinLod) {
        extensionsRequired.push_back(VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME);
        viewLod.minLod = VK_TRUE;
        viewLod.pNext = dynamic.pNext;
        dynamic.pNext = &viewLod;
    }
    auto robustness = vkInfo<VkPhysicalDeviceImageRobustnessFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES_EXT);
    auto robustness2 = vkInfo<VkPhysicalDeviceRobustness2FeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT);
    auto alignment = vkInfo<VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_FEATURES_EXT);
    if (texelLimits.sType) {
        extensionsRequired.push_back(VK_EXT_TEXEL_BUFFER_ALIGNMENT_EXTENSION_NAME);
        alignment.texelBufferAlignment = VK_TRUE;
        alignment.pNext = dynamic.pNext;
        dynamic.pNext = &alignment;
    }
    if (subgroupOperations & PartitionedSubgroup) extensionsRequired.push_back(VK_NV_SHADER_SUBGROUP_PARTITIONED_EXTENSION_NAME);
    if (mixedSamples) extensionsRequired.push_back(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
    if (sampleLocations) extensionsRequired.push_back(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);
    if (maxPushDescriptors) extensionsRequired.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    if (stencilExport) extensionsRequired.push_back(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    auto interlock = vkInfo<VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT);
    if (pixelInterlock) {
        extensionsRequired.push_back(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME);
        interlock.fragmentShaderPixelInterlock = VK_TRUE;
        interlock.pNext = dynamic.pNext;
        dynamic.pNext = &interlock;
    }
    if (unrestrictedDepth) extensionsRequired.push_back(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
    auto vertexState = vkInfo<VkPhysicalDeviceExtendedDynamicStateFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT);
    if (vertexRanges) {
        extensionsRequired.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
        vertexState.extendedDynamicState = VK_TRUE;
        vertexState.pNext = dynamic.pNext;
        dynamic.pNext = &vertexState;
    }
    auto vertexInput = vkInfo<VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT);
    auto legacyAttributes = vkInfo<VkPhysicalDeviceLegacyVertexAttributesFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LEGACY_VERTEX_ATTRIBUTES_FEATURES_EXT);
    if (unalignedVertices) {
        extensionsRequired.push_back(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
        extensionsRequired.push_back(VK_EXT_LEGACY_VERTEX_ATTRIBUTES_EXTENSION_NAME);
        vertexInput.vertexInputDynamicState = VK_TRUE;
        legacyAttributes.legacyVertexAttributes = VK_TRUE;
        vertexInput.pNext = dynamic.pNext;
        legacyAttributes.pNext = &vertexInput;
        dynamic.pNext = &legacyAttributes;
    }
    if (robustImages2 || robustBuffers2 || nullDescriptor) {
        extensionsRequired.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
        robustness2.robustImageAccess2 = robustImages2;
        robustness2.robustBufferAccess2 = robustBuffers2;
        robustness2.nullDescriptor = nullDescriptor;
        robustness2.pNext = dynamic.pNext;
        dynamic.pNext = &robustness2;
    }
    if (!robustImages2 && robustImages) {
        extensionsRequired.push_back(VK_EXT_IMAGE_ROBUSTNESS_EXTENSION_NAME);
        robustness.robustImageAccess = VK_TRUE;
        robustness.pNext = dynamic.pNext;
        dynamic.pNext = &robustness;
    }
    auto feedback = vkInfo<VkPhysicalDeviceTransformFeedbackFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT);
    auto mesh = vkInfo<VkPhysicalDeviceMeshShaderFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT);
    if (meshShaders) {
        extensionsRequired.push_back(VK_EXT_MESH_SHADER_EXTENSION_NAME);
        mesh.meshShader = mesh.taskShader = mesh.meshShaderQueries = VK_TRUE;
        mesh.pNext = dynamic.pNext;
        dynamic.pNext = &mesh;
    }
    if (transformFeedback) {
        extensionsRequired.push_back(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME);
        feedback.transformFeedback = VK_TRUE;
        feedback.geometryStreams = geometryStreams;
        feedback.pNext = dynamic.pNext;
        dynamic.pNext = &feedback;
    }
    auto divisor = vkInfo<VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR);
    if (divisorExtension) {
        extensionsRequired.push_back(divisorExtension);
        divisor.vertexAttributeInstanceRateDivisor = VK_TRUE;
        divisor.vertexAttributeInstanceRateZeroDivisor = zeroVertexDivisor;
        divisor.pNext = dynamic.pNext;
        dynamic.pNext = &divisor;
    }
    auto clip = vkInfo<VkPhysicalDeviceDepthClipEnableFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT);
    auto lines = vkInfo<VkPhysicalDeviceLineRasterizationFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT);
    if (smoothLines) {
        extensionsRequired.push_back(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME);
        lines.smoothLines = VK_TRUE;
        lines.pNext = dynamic.pNext;
        dynamic.pNext = &lines;
    }
    if (separateDepthClip) {
        extensionsRequired.push_back(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
        clip.depthClipEnable = VK_TRUE;
        clip.pNext = dynamic.pNext;
        dynamic.pNext = &clip;
    }
    auto bias = vkInfo<VkPhysicalDeviceDepthBiasControlFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT);
    if (exactDepthBias || unormDepthBias) {
        extensionsRequired.push_back(VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME);
        bias.depthBiasControl = VK_TRUE;
        bias.depthBiasExact = exactDepthBias;
        bias.leastRepresentableValueForceUnormRepresentation = unormDepthBias;
        bias.pNext = dynamic.pNext;
        dynamic.pNext = &bias;
    }
    auto drawParameters = vkInfo<VkPhysicalDeviceShaderDrawParametersFeatures>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES);
    auto narrow = vkInfo<VkPhysicalDevice16BitStorageFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES);
    auto demote = vkInfo<VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES);
    auto imageAtomic = vkInfo<VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT);
    auto reconvergence = vkInfo<VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR);
    auto derivatives = vkInfo<VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR);
    if (extendedFormatProperties) extensionsRequired.push_back(VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME);
    if (computeDerivatives) {
        extensionsRequired.push_back(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
        derivatives.computeDerivativeGroupLinear = derivatives.computeDerivativeGroupQuads = VK_TRUE;
        derivatives.pNext = dynamic.pNext;
        dynamic.pNext = &derivatives;
    }
    auto quadFeatures = vkInfo<VkPhysicalDeviceShaderQuadControlFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR);
    if (quadControl) {
        extensionsRequired.push_back(VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME);
        quadFeatures.shaderQuadControl = VK_TRUE;
        quadFeatures.pNext = dynamic.pNext;
        dynamic.pNext = &quadFeatures;
    }
    auto full = vkInfo<VkPhysicalDeviceSubgroupSizeControlFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES);
    if (computeFullSubgroups) {
        extensionsRequired.push_back(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
        full.computeFullSubgroups = VK_TRUE;
        full.pNext = dynamic.pNext;
        dynamic.pNext = &full;
    }
    if (maximalReconvergence) {
        extensionsRequired.push_back(VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME);
        reconvergence.shaderMaximalReconvergence = VK_TRUE;
        reconvergence.pNext = dynamic.pNext;
        dynamic.pNext = &reconvergence;
    }
    if (demoteToHelper) {
        extensionsRequired.push_back(VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME);
        demote.shaderDemoteToHelperInvocation = VK_TRUE;
        demote.pNext = dynamic.pNext;
        dynamic.pNext = &demote;
    }
    if (imageInt64Atomics) {
        extensionsRequired.push_back(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME);
        imageAtomic.shaderImageInt64Atomics = VK_TRUE;
        imageAtomic.sparseImageInt64Atomics = sparseImageInt64Atomics && deviceFeatures.sparseBinding;
        imageAtomic.pNext = dynamic.pNext;
        dynamic.pNext = &imageAtomic;
    }
    if (storage16) {
        narrow.storageBuffer16BitAccess = VK_TRUE;
        narrow.pNext = dynamic.pNext;
        dynamic.pNext = &narrow;
    }
    if (shaderDrawParameters) {
        drawParameters.shaderDrawParameters = VK_TRUE;
        drawParameters.pNext = dynamic.pNext;
        dynamic.pNext = &drawParameters;
    }
    auto synchronization = vkInfo<VkPhysicalDeviceSynchronization2Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES);
    auto vp9 = vkInfo<VkPhysicalDeviceVideoDecodeVP9FeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR);
    if (videoDevice.decodeOperations & VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) {
        vp9.videoDecodeVP9 = VK_TRUE;
        vp9.pNext = dynamic.pNext;
        dynamic.pNext = &vp9;
    }
    auto yuv444 = vkInfo<VkPhysicalDeviceYcbcr2Plane444FormatsFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_YCBCR_2_PLANE_444_FORMATS_FEATURES_EXT);
    if (videoDevice.packed444) {
        yuv444.ycbcr2plane444Formats = VK_TRUE;
        yuv444.pNext = dynamic.pNext;
        dynamic.pNext = &yuv444;
    }
    auto av1 = vkInfo<VkPhysicalDeviceVideoEncodeAV1FeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_AV1_FEATURES_KHR);
    if (videoDevice.encodeAv1 != UINT_MAX) {
        av1.videoEncodeAV1 = VK_TRUE;
        av1.pNext = dynamic.pNext;
        dynamic.pNext = &av1;
    }
    if (videoDevice.available()) {
        synchronization.synchronization2 = VK_TRUE;
        synchronization.pNext = dynamic.pNext;
        dynamic.pNext = &synchronization;
    }
    auto pageable = vkInfo<VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT);
    auto priorityFeatures = vkInfo<VkPhysicalDeviceMemoryPriorityFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT);
    if (pageableLocal) {
        extensionsRequired.push_back(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
        extensionsRequired.push_back(VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME);
        pageable.pageableDeviceLocalMemory = VK_TRUE;
        priorityFeatures.memoryPriority = VK_TRUE;
        pageable.pNext = dynamic.pNext;
        priorityFeatures.pNext = &pageable;
        dynamic.pNext = &priorityFeatures;
    }
    enabled.pNext = &dynamic;
    enabled.timelineSemaphore = VK_TRUE;
    enabled.bufferDeviceAddress = VK_TRUE;
    auto deviceInfo = vkInfo<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    deviceInfo.pNext = &enabled;
    deviceInfo.pEnabledFeatures = &deviceFeatures;
    deviceInfo.enabledExtensionCount = static_cast<UINT>(extensionsRequired.size());
    deviceInfo.ppEnabledExtensionNames = extensionsRequired.data();
    deviceInfo.queueCreateInfoCount = static_cast<UINT>(deviceQueues.size());
    deviceInfo.pQueueCreateInfos = deviceQueues.data();
    status = logical(physical, &deviceInfo, nullptr, &device);
    if (status != VK_SUCCESS)
        return result(status);

#define ASB_VK_LOAD(member, name) \
    member = reinterpret_cast<PFN_##name>(deviceProc(device, #name)); \
    if (!(member)) return failure(DXGI_ERROR_UNSUPPORTED)
    ASB_VK_LOAD(destroyDevice, vkDestroyDevice);
    if (clockProc)
        calibratedTimestamps = reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(deviceProc(device, clockProc));
    ASB_VK_LOAD(deviceWaitIdle, vkDeviceWaitIdle);
    ASB_VK_LOAD(hostProperties, vkGetMemoryHostPointerPropertiesEXT);
    ASB_VK_LOAD(createBuffer, vkCreateBuffer);
    ASB_VK_LOAD(destroyBuffer, vkDestroyBuffer);
    ASB_VK_LOAD(bufferRequirements, vkGetBufferMemoryRequirements);
    ASB_VK_LOAD(allocateMemory, vkAllocateMemory);
    ASB_VK_LOAD(freeMemory, vkFreeMemory);
    ASB_VK_LOAD(bindBuffer, vkBindBufferMemory);
    ASB_VK_LOAD(bufferAddress, vkGetBufferDeviceAddress);
    if (raytracing) {
        ASB_VK_LOAD(createAccelerationStructure, vkCreateAccelerationStructureKHR);
        ASB_VK_LOAD(destroyAccelerationStructure, vkDestroyAccelerationStructureKHR);
        ASB_VK_LOAD(getAccelerationStructureBuildSizes, vkGetAccelerationStructureBuildSizesKHR);
        ASB_VK_LOAD(getAccelerationStructureDeviceAddress, vkGetAccelerationStructureDeviceAddressKHR);
        ASB_VK_LOAD(cmdBuildAccelerationStructures, vkCmdBuildAccelerationStructuresKHR);
        ASB_VK_LOAD(cmdCopyAccelerationStructure, vkCmdCopyAccelerationStructureKHR);
        ASB_VK_LOAD(cmdWriteAccelerationStructuresProperties, vkCmdWriteAccelerationStructuresPropertiesKHR);
        ASB_VK_LOAD(createRayTracingPipelines, vkCreateRayTracingPipelinesKHR);
        ASB_VK_LOAD(getRayTracingShaderGroupHandles, vkGetRayTracingShaderGroupHandlesKHR);
        ASB_VK_LOAD(getRayTracingShaderGroupStackSize, vkGetRayTracingShaderGroupStackSizeKHR);
        ASB_VK_LOAD(cmdTraceRays, vkCmdTraceRaysKHR);
    }
    ASB_VK_LOAD(createSemaphore, vkCreateSemaphore);
    ASB_VK_LOAD(destroySemaphore, vkDestroySemaphore);
    ASB_VK_LOAD(semaphoreValue, vkGetSemaphoreCounterValue);
    ASB_VK_LOAD(waitSemaphores, vkWaitSemaphores);
    ASB_VK_LOAD(createQueryPool, vkCreateQueryPool);
    ASB_VK_LOAD(destroyQueryPool, vkDestroyQueryPool);
    ASB_VK_LOAD(cmdResetQueryPool, vkCmdResetQueryPool);
    ASB_VK_LOAD(cmdBeginQuery, vkCmdBeginQuery);
    ASB_VK_LOAD(cmdEndQuery, vkCmdEndQuery);
    ASB_VK_LOAD(cmdWriteTimestamp, vkCmdWriteTimestamp);
    ASB_VK_LOAD(getQueryPoolResults, vkGetQueryPoolResults);
    ASB_VK_LOAD(cmdCopyQueryPoolResults, vkCmdCopyQueryPoolResults);
    ASB_VK_LOAD(createPool, vkCreateCommandPool);
    ASB_VK_LOAD(destroyPool, vkDestroyCommandPool);
    ASB_VK_LOAD(allocateCommands, vkAllocateCommandBuffers);
    ASB_VK_LOAD(freeCommands, vkFreeCommandBuffers);
    ASB_VK_LOAD(beginCommands, vkBeginCommandBuffer);
    ASB_VK_LOAD(endCommands, vkEndCommandBuffer);
    ASB_VK_LOAD(win32Properties, vkGetMemoryWin32HandlePropertiesKHR);
    ASB_VK_LOAD(importSemaphore, vkImportSemaphoreWin32HandleKHR);
    ASB_VK_LOAD(createSampler, vkCreateSampler);
    ASB_VK_LOAD(destroySampler, vkDestroySampler);
    ASB_VK_LOAD(createBufferView, vkCreateBufferView);
    ASB_VK_LOAD(destroyBufferView, vkDestroyBufferView);
    ASB_VK_LOAD(createImageView, vkCreateImageView);
    ASB_VK_LOAD(destroyImageView, vkDestroyImageView);
    ASB_VK_LOAD(createImage, vkCreateImage);
    ASB_VK_LOAD(destroyImage, vkDestroyImage);
    ASB_VK_LOAD(imageRequirements, vkGetImageMemoryRequirements2);
    ASB_VK_LOAD(bindImage, vkBindImageMemory);
    ASB_VK_LOAD(copyImage, vkCmdCopyImage);
    ASB_VK_LOAD(blitImage, vkCmdBlitImage);
    ASB_VK_LOAD(resolveImage, vkCmdResolveImage);
    ASB_VK_LOAD(clearColor, vkCmdClearColorImage);
    ASB_VK_LOAD(clearDepthStencil, vkCmdClearDepthStencilImage);
    ASB_VK_LOAD(clearAttachments, vkCmdClearAttachments);
    ASB_VK_LOAD(upload, vkCmdCopyBufferToImage);
    ASB_VK_LOAD(readback, vkCmdCopyImageToBuffer);
    ASB_VK_LOAD(fillBuffer, vkCmdFillBuffer);
    ASB_VK_LOAD(updateBuffer, vkCmdUpdateBuffer);
    ASB_VK_LOAD(copyBuffer, vkCmdCopyBuffer);
    ASB_VK_LOAD(barrier, vkCmdPipelineBarrier);
    ASB_VK_LOAD(createShaderModule, vkCreateShaderModule);
    ASB_VK_LOAD(destroyShaderModule, vkDestroyShaderModule);
    ASB_VK_LOAD(createPipelineLayout, vkCreatePipelineLayout);
    ASB_VK_LOAD(destroyPipelineLayout, vkDestroyPipelineLayout);
    ASB_VK_LOAD(createDescriptorSetLayout, vkCreateDescriptorSetLayout);
    ASB_VK_LOAD(destroyDescriptorSetLayout, vkDestroyDescriptorSetLayout);
    ASB_VK_LOAD(createDescriptorPool, vkCreateDescriptorPool);
    ASB_VK_LOAD(destroyDescriptorPool, vkDestroyDescriptorPool);
    ASB_VK_LOAD(allocateDescriptorSets, vkAllocateDescriptorSets);
    ASB_VK_LOAD(updateDescriptorSets, vkUpdateDescriptorSets);
    ASB_VK_LOAD(createComputePipelines, vkCreateComputePipelines);
    ASB_VK_LOAD(destroyPipeline, vkDestroyPipeline);
    ASB_VK_LOAD(cmdBindPipeline, vkCmdBindPipeline);
    ASB_VK_LOAD(cmdBindDescriptorSets, vkCmdBindDescriptorSets);
    if (maxPushDescriptors) {
        ASB_VK_LOAD(cmdPushDescriptorSet, vkCmdPushDescriptorSetKHR);
    }
    ASB_VK_LOAD(cmdPushConstants, vkCmdPushConstants);
    ASB_VK_LOAD(createGraphicsPipelines, vkCreateGraphicsPipelines);
    ASB_VK_LOAD(cmdBeginRenderingKHR, vkCmdBeginRenderingKHR);
    ASB_VK_LOAD(cmdEndRenderingKHR, vkCmdEndRenderingKHR);
    ASB_VK_LOAD(cmdSetViewport, vkCmdSetViewport);
    ASB_VK_LOAD(cmdSetScissor, vkCmdSetScissor);
    ASB_VK_LOAD(cmdSetBlendConstants, vkCmdSetBlendConstants);
    ASB_VK_LOAD(cmdSetDepthBounds, vkCmdSetDepthBounds);
    if (exactDepthBias || unormDepthBias) {
        ASB_VK_LOAD(cmdSetDepthBias2, vkCmdSetDepthBias2EXT);
    } else {
        ASB_VK_LOAD(cmdSetDepthBias, vkCmdSetDepthBias);
    }
    ASB_VK_LOAD(cmdSetStencilReference, vkCmdSetStencilReference);
    if (unalignedVertices) {
        ASB_VK_LOAD(cmdSetVertexInput, vkCmdSetVertexInputEXT);
    }
    ASB_VK_LOAD(cmdBindVertexBuffers, vkCmdBindVertexBuffers);
    if (vertexRanges) {
        ASB_VK_LOAD(cmdBindVertexBuffers2, vkCmdBindVertexBuffers2EXT);
    }
    ASB_VK_LOAD(cmdBindIndexBuffer, vkCmdBindIndexBuffer);
    ASB_VK_LOAD(cmdDraw, vkCmdDraw);
    ASB_VK_LOAD(cmdDrawIndexed, vkCmdDrawIndexed);
    ASB_VK_LOAD(cmdDispatch, vkCmdDispatch);
    ASB_VK_LOAD(cmdDispatchBase, vkCmdDispatchBase);
    if (meshShaders) {
        ASB_VK_LOAD(cmdDrawMeshTasks, vkCmdDrawMeshTasksEXT);
        ASB_VK_LOAD(cmdDrawMeshTasksIndirect, vkCmdDrawMeshTasksIndirectEXT);
        ASB_VK_LOAD(cmdDrawMeshTasksIndirectCount, vkCmdDrawMeshTasksIndirectCountEXT);
    }
    ASB_VK_LOAD(cmdDrawIndirect, vkCmdDrawIndirect);
    ASB_VK_LOAD(cmdDrawIndexedIndirect, vkCmdDrawIndexedIndirect);
    ASB_VK_LOAD(cmdDrawIndirectCount, vkCmdDrawIndirectCount);
    ASB_VK_LOAD(cmdDrawIndexedIndirectCount, vkCmdDrawIndexedIndirectCount);
    ASB_VK_LOAD(cmdDispatchIndirect, vkCmdDispatchIndirect);
    if (transformFeedback) {
        ASB_VK_LOAD(bindFeedback, vkCmdBindTransformFeedbackBuffersEXT);
        ASB_VK_LOAD(beginFeedback, vkCmdBeginTransformFeedbackEXT);
        ASB_VK_LOAD(endFeedback, vkCmdEndTransformFeedbackEXT);
        if (feedbackLimits.transformFeedbackDraw) {
            ASB_VK_LOAD(drawIndirectByteCount, vkCmdDrawIndirectByteCountEXT);
        }
        ASB_VK_LOAD(beginIndexedQuery, vkCmdBeginQueryIndexedEXT);
        ASB_VK_LOAD(endIndexedQuery, vkCmdEndQueryIndexedEXT);
    }
    ASB_VK_LOAD(submitQueue, vkQueueSubmit);
    ASB_VK_LOAD(bindSparse, vkQueueBindSparse);
    ASB_VK_LOAD(sparseRequirements, vkGetImageSparseMemoryRequirements);
    PFN_vkGetDeviceQueue getQueue;
    ASB_VK_LOAD(getQueue, vkGetDeviceQueue);
#undef ASB_VK_LOAD
    getQueue(device, queueFamily, 0, &nativeQueue);
    if (pageableLocal && deviceFeatures.sparseBinding) {
        Allocation buffer(*this);
        buffer.sparse = std::make_unique<SparseResource>();
        VkMemoryRequirements requirements{};
        const auto hr = makeBuffer(buffer, SparsePageBytes, requirements);
        if (FAILED(hr)) return failure(hr);
        sparseBufferMemoryTypes = requirements.memoryTypeBits;
    }
    videoDevice.device = device;
    videoDevice.deviceProc = deviceProc;
    return {};
}

HRESULT VulkanDeviceService::State::sampler(const D3D12_SAMPLER_DESC &desc, UINT flags, const Sampler *&out)
{
    SamplerKey key{};
    std::memcpy(key.data(), &desc, sizeof(desc));
    std::memcpy(key.data() + sizeof(desc), &flags, sizeof(flags));
    const auto found = samplers.find(key);
    if (found != samplers.end()) {
        out = found->second.get();
        return S_OK;
    }
    const auto filter = static_cast<UINT>(desc.Filter);
    const auto mode = filter & 0x7fu;
    const bool anisotropic = mode == 0x54 || mode == 0x55;
    if ((flags & ~(SamplerUintBorder | SamplerNonNormalized)) || filter > 0x1d5 ||
        (!anisotropic && (mode & ~0x15u)) || !std::isfinite(desc.MipLODBias) ||
        std::isnan(desc.MinLOD) || std::isnan(desc.MaxLOD) || desc.MinLOD > desc.MaxLOD)
        return E_INVALIDARG;
    if ((anisotropic && !deviceFeatures.samplerAnisotropy) ||
        std::abs(desc.MipLODBias) > physicalLimits.maxSamplerLodBias)
        return DXGI_ERROR_UNSUPPORTED;
    auto entry = std::make_unique<Sampler>();
    auto &info = entry->info;
    auto &reduction = entry->reduction;
    if (filter & 0x100u) {
        if (!features12.samplerFilterMinmax) return DXGI_ERROR_UNSUPPORTED;
        reduction.reductionMode = (filter & 0x80u) ? VK_SAMPLER_REDUCTION_MODE_MAX : VK_SAMPLER_REDUCTION_MODE_MIN;
        info.pNext = &reduction;
    } else if (filter & 0x80u) {
        if (desc.ComparisonFunc < D3D12_COMPARISON_FUNC_NEVER || desc.ComparisonFunc > D3D12_COMPARISON_FUNC_ALWAYS)
            return E_INVALIDARG;
        info.compareEnable = VK_TRUE;
        info.compareOp = static_cast<VkCompareOp>(desc.ComparisonFunc - D3D12_COMPARISON_FUNC_NEVER);
    }
    info.minFilter = mode & 0x10u ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.magFilter = mode & 4u ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode = mode & 1u ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.minLod = std::max(0.0f, desc.MinLOD);
    info.maxLod = std::max(0.0f, desc.MaxLOD);
    info.mipLodBias = desc.MipLODBias;
    info.anisotropyEnable = anisotropic;
    info.maxAnisotropy = static_cast<float>(std::max(1u, desc.MaxAnisotropy));
    if (anisotropic && info.maxAnisotropy > physicalLimits.maxSamplerAnisotropy) return DXGI_ERROR_UNSUPPORTED;
    info.unnormalizedCoordinates = (flags & SamplerNonNormalized) != 0;
    if (info.unnormalizedCoordinates && (info.minFilter != info.magFilter || info.mipmapMode != VK_SAMPLER_MIPMAP_MODE_NEAREST ||
        info.minLod || info.maxLod || info.anisotropyEnable || info.compareEnable))
        return E_INVALIDARG;
    const D3D12_TEXTURE_ADDRESS_MODE modes[] = {desc.AddressU, desc.AddressV, desc.AddressW};
    VkSamplerAddressMode *addresses[] = {&info.addressModeU, &info.addressModeV, &info.addressModeW};
    for (UINT i = 0; i < 3; ++i) {
        const auto value = modes[i];
        if (value < D3D12_TEXTURE_ADDRESS_MODE_WRAP || value > D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE)
            return E_INVALIDARG;
        if (value == D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE && !features12.samplerMirrorClampToEdge) return DXGI_ERROR_UNSUPPORTED;
        if (info.unnormalizedCoordinates && i < 2 && value != D3D12_TEXTURE_ADDRESS_MODE_CLAMP &&
            value != D3D12_TEXTURE_ADDRESS_MODE_BORDER) return E_INVALIDARG;
        *addresses[i] = static_cast<VkSamplerAddressMode>(value - D3D12_TEXTURE_ADDRESS_MODE_WRAP);
    }
    auto &border = entry->border;
    if (std::find(std::begin(modes), std::end(modes), D3D12_TEXTURE_ADDRESS_MODE_BORDER) != std::end(modes)) {
        const bool integer = (flags & SamplerUintBorder) != 0;
        UINT bits[4];
        std::memcpy(bits, desc.BorderColor, sizeof(bits));
        const auto equals = [&](UINT index, UINT component) {
            return integer ? bits[index] == component : desc.BorderColor[index] == static_cast<float>(component);
        };
        if (equals(0, 0) && equals(1, 0) && equals(2, 0) && equals(3, 0))
            info.borderColor = integer ? VK_BORDER_COLOR_INT_TRANSPARENT_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (equals(0, 0) && equals(1, 0) && equals(2, 0) && equals(3, 1))
            info.borderColor = integer ? VK_BORDER_COLOR_INT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (equals(0, 1) && equals(1, 1) && equals(2, 1) && equals(3, 1))
            info.borderColor = integer ? VK_BORDER_COLOR_INT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else {
            if (!customBorderLimit) return DXGI_ERROR_UNSUPPORTED;
            info.borderColor = integer ? VK_BORDER_COLOR_INT_CUSTOM_EXT : VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            std::memcpy(&border.customBorderColor, bits, sizeof(bits));
            border.pNext = info.pNext;
            info.pNext = &border;
        }
    }
    entry->id = allocateObjectId();
    const auto it = samplers.emplace(key, std::move(entry)).first;
    it->second->key = &it->first;
    out = it->second.get();
    try {
        samplerIds.emplace(out->id, out);
    } catch (...) {
        samplers.erase(it);
        throw;
    }
    return S_OK;
}

HRESULT VulkanDeviceService::State::staticSampler(const RootSignature &root, std::size_t i, bool gather,
    const Sampler *&entry)
{
    const auto &s = root.samplers[i];
    D3D12_SAMPLER_DESC desc{s.Filter, s.AddressU, s.AddressV, s.AddressW, s.MipLODBias,
        s.MaxAnisotropy, s.ComparisonFunc, {}, s.MinLOD, s.MaxLOD};
    const auto color = static_cast<UINT>(s.BorderColor);
    if (color > 4) return E_INVALIDARG;
    auto flags = root.samplerFlags[i];
    if (color >= 3) flags |= SamplerUintBorder;
    const UINT first = !color ? 4u : (color & 1u) ? 3u : 0u;
    for (UINT c = first; c < 4; ++c) {
        if (flags & SamplerUintBorder) {
            const UINT one = 1;
            std::memcpy(&desc.BorderColor[c], &one, sizeof(one));
        } else desc.BorderColor[c] = 1.0f;
    }
    if (gather) desc.Filter = static_cast<D3D12_FILTER>(static_cast<UINT>(desc.Filter) & 0x7fu);
    return sampler(desc, flags, entry);
}

HRESULT VulkanDeviceService::State::leaseSampler(const Sampler &entry, std::shared_ptr<NativeSampler> &lease)
{
    auto &adapter = adapterState ? *adapterState : *this;
    auto &cache = adapter.nativeSamplers;
    const auto found = cache.find(*entry.key);
    if (found != cache.end()) {
        lease = found->second;
        return S_OK;
    }
    const bool custom = entry.info.pNext == &entry.border;
    const auto full = [&] {
        return cache.size() >= physicalLimits.maxSamplerAllocationCount ||
               (custom && adapter.customBorderCount >= customBorderLimit);
    };
    if (full()) {
        for (auto it = cache.begin(); it != cache.end();) {
            if (it->second.use_count() == 1) {
                if (it->second->custom) --adapter.customBorderCount;
                it = cache.erase(it);
            } else ++it;
        }
        if (full()) return E_OUTOFMEMORY;
    }
    auto native = std::make_shared<NativeSampler>(adapter);
    native->custom = custom;
    const auto status = createSampler(device, &entry.info, nullptr, &native->native);
    if (status != VK_SUCCESS) return static_cast<HRESULT>(result(status).status);
    cache.emplace(*entry.key, native);
    if (custom) ++adapter.customBorderCount;
    lease = std::move(native);
    return S_OK;
}

HRESULT VulkanDeviceService::State::ImageView::create(VkImageViewType nativeType, VkImageView &out) const
{
    auto &owner = texture->owner;
    auto info = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    info.image = texture->image;
    info.viewType = nativeType;
    info.format = nativeFormat;
    const bool sampled = kind == ViewKind::ShaderResource;
    const VkImageAspectFlags aspects = sampled && (texture->aspects & VK_IMAGE_ASPECT_DEPTH_BIT) ?
        (plane ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT) : texture->aspects;
    info.subresourceRange = {aspects, firstMip, mipCount, firstSlice, sliceCount};
    if (nativeType == VK_IMAGE_VIEW_TYPE_1D || nativeType == VK_IMAGE_VIEW_TYPE_2D)
        info.subresourceRange.layerCount = 1;
    auto slices = vkInfo<VkImageViewSlicedCreateInfoEXT>(VK_STRUCTURE_TYPE_IMAGE_VIEW_SLICED_CREATE_INFO_EXT);
    if (nativeType == VK_IMAGE_VIEW_TYPE_3D && !sampled) {
        if (firstSlice || sliceCount != std::max(1u, texture->depth >> firstMip)) {
            if (!owner.sliced3D) return DXGI_ERROR_UNSUPPORTED;
            slices.sliceOffset = firstSlice;
            slices.sliceCount = sliceCount;
            info.pNext = &slices;
        }
        info.subresourceRange.baseArrayLayer = 0;
        info.subresourceRange.layerCount = 1;
    }
    auto usage = vkInfo<VkImageViewUsageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
    if (texture->aspects == VK_IMAGE_ASPECT_COLOR_BIT) {
        usage.usage = sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : kind == ViewKind::RenderTarget ?
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_STORAGE_BIT;
        VkFormatProperties properties{};
        owner.formatProperties(owner.physical, nativeFormat, &properties);
        const auto capability = sampled ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT : kind == ViewKind::RenderTarget ?
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
        if (!(properties.optimalTilingFeatures & capability)) return DXGI_ERROR_UNSUPPORTED;
        usage.pNext = info.pNext;
        info.pNext = &usage;
    }
    auto lod = vkInfo<VkImageViewMinLodCreateInfoEXT>(VK_STRUCTURE_TYPE_IMAGE_VIEW_MIN_LOD_CREATE_INFO_EXT);
    if (sampled) {
        if (minLOD > firstMip) {
            if (!owner.imageViewMinLod) return DXGI_ERROR_UNSUPPORTED;
            lod.minLod = minLOD;
            lod.pNext = info.pNext;
            info.pNext = &lod;
        }
        constexpr VkComponentSwizzle mapping[] = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
            VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE};
        VkComponentSwizzle channels[4];
        for (UINT i = 0; i < 4; ++i) {
            const auto component = (components >> (3 * i)) & 7;
            if (component >= ARRAYSIZE(mapping)) return E_INVALIDARG;
            if (aspects == VK_IMAGE_ASPECT_STENCIL_BIT && component < 4)
                channels[i] = component == 1 ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_ZERO;
            else if (format == DXGI_FORMAT_A8_UNORM && nativeFormat == VK_FORMAT_R8_UNORM && component < 4)
                channels[i] = component == 3 ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_ZERO;
            else channels[i] = mapping[component];
        }
        info.components = {channels[0], channels[1], channels[2], channels[3]};
    }
    VkImageView handle = VK_NULL_HANDLE;
    const auto status = owner.createImageView(owner.device, &info, nullptr, &handle);
    if (status != VK_SUCCESS) return result(status).status;
    out = handle;
    return S_OK;
}

const std::shared_ptr<VulkanDeviceService::State::Buffer> &VulkanDeviceService::State::resolveAddress(
    UINT64 address, UINT64 bytes, VkDescriptorBufferInfo &info) const
{
    const auto version = (adapterState ? *adapterState : *this).residencyVersion;
    if (addressBufferCount != buffers.size() || addressResidency != version) {
        invalidateAddresses();
        addressRanges.reserve(buffers.size());
        for (const auto &entry : buffers) {
            const auto &buffer = entry.second;
            if (buffer->anchor || buffer->completion || buffer->heap || !buffer->available()) continue;
            addressRanges.add(buffer->backing->address, buffer->offset, buffer->bytes, buffer->flags, buffer);
        }
        addressRanges.build();
        addressBufferCount = buffers.size();
        addressResidency = version;
    }
    const auto page = address / D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    auto &lookup = addressCache[(page ^ (page >> 9) ^ (page >> 18)) % addressCache.size()];
    if (!lookup.covers(address, bytes)) {
        const auto *match = addressRanges.find(address, bytes ? bytes : 1);
        if (!match) {
            static const std::shared_ptr<Buffer> missing;
            return missing;
        }
        const auto &backing = *(*match->resource)->backing;
        lookup = {match->resource, backing.native, backing.address, match->base, match->end, address, bytes, match->isolated};
    }
    info.buffer = lookup.native;
    info.offset = address - lookup.backing;
    info.range = bytes ? bytes : lookup.end - address;
    return *lookup.resource;
}

std::shared_ptr<VulkanDeviceService::State::Acceleration> VulkanDeviceService::State::structureAt(
    Submission &pending, UINT64 address, VkAccelerationStructureTypeKHR type) const
{
    if (!address || address % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT) return {};
    VkDescriptorBufferInfo info{};
    auto buffer = resolveAddress(address, 0, info);
    if (!buffer) return {};
    const auto changed = pending.builds.find(buffer->backing.get());
    const auto &structures = changed == pending.builds.end() ? buffer->backing->structures : changed->second;
    const auto found = structures.find(info.offset);
    if (found == structures.end() || found->second->size > info.range ||
        (type != VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR && type != found->second->type)) return {};
    const auto &structure = found->second;
    if (structure->type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) {
        for (auto reference : structure->references)
            if (!structureAt(pending, reference, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR)) return {};
    }
    pending.buffers.push_back(std::move(buffer));
    pending.structures.push_back(structure);
    return structure;
}

struct BufferDescriptor {
    UINT64 address, info, extent;

    UINT64 bytes() const { return extent & UINT64_C(0x0000ffffffffffff); }
    UINT64 counter() const { return extent >> 48 ? info : 0; }
    UINT stride() const { return static_cast<UINT>(extent >> 48 ? extent >> 48 : info); }
    UINT format() const { return extent >> 48 ? 0 : static_cast<UINT>(info >> 32); }
    std::pair<UINT64, UINT64> range(const StorageBinding &binding) const
    {
        if (binding.counter) return {counter(), sizeof(UINT)};
        if (binding.atomic && binding.shape == 10 && binding.elementBytes == 8 && format() != DXGI_FORMAT_R32G32_UINT)
            return {address, 0};
        if (binding.atomic && !binding.component && binding.shape == 10 &&
            (format() == DXGI_FORMAT_R16_UINT || format() == DXGI_FORMAT_R16_SINT))
            return {address & ~UINT64_C(3), (bytes() + (address & 3)) & ~UINT64_C(3)};
        return {address, bytes()};
    }
    UINT texelFlags(const StorageBinding &binding) const
    {
        if (binding.shape != 10 || !binding.component || binding.sparseProbe || (binding.writable && binding.component != 9)) return 0;
        const bool convert = binding.writable ? format() == DXGI_FORMAT_R9G9B9E5_SHAREDEXP :
            (!format() || format() == DXGI_FORMAT_R32_TYPELESS) && structuredSrvTexelBytes(stride()) < 16;
        return convert ? TexelConversion : 0;
    }
    UINT texelFormat(const StorageBinding &binding) const
    {
        if (binding.sparseProbe) return binding.elementBytes == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
        const auto declared = format();
        if (binding.writable && declared == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) return DXGI_FORMAT_R8G8B8A8_UNORM;
        if (binding.writable || (declared && declared != DXGI_FORMAT_R32_TYPELESS) ||
            !stride() || stride() % 4) return declared;
        const auto group = structuredSrvTexelBytes(stride());
        const auto family = group == 16 ? DXGI_FORMAT_R32G32B32A32_TYPELESS : group == 12 ? DXGI_FORMAT_R32G32B32_TYPELESS :
            group == 8 ? DXGI_FORMAT_R32G32_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
        const auto formats = formatFamily(family);
        return formats.last - (binding.component == 9 ? 2u : binding.component == 4 ? 0u : 1u);
    }
};
static_assert(sizeof(BufferDescriptor) == descriptorRecordBytes);

enum class TexelKind { Unknown, Uint, Sint, Float, Unorm, Snorm };

static TexelKind texelKind(UINT format)
{
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT:
        return TexelKind::Uint;
    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
        return TexelKind::Sint;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R16_FLOAT:
        return TexelKind::Float;
    case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM:
        return TexelKind::Unorm;
    case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R8_SNORM:
        return TexelKind::Snorm;
    default: return TexelKind::Unknown;
    }
}

bool compatibleTypedView(UINT base, UINT view, ViewKind kind)
{
    if (hevcSurfaceChroma(base) != 1) {
        if (kind != ViewKind::ShaderResource && !(base == DXGI_FORMAT_AYUV && kind == ViewKind::RenderTarget))
            return false;
        const auto integer = base == DXGI_FORMAT_Y210 ? DXGI_FORMAT_R16G16B16A16_UINT :
            base == DXGI_FORMAT_Y410 ? DXGI_FORMAT_R10G10B10A2_UINT : DXGI_FORMAT_R8G8B8A8_UINT;
        return view == UINT(integer) || (hevcSurfaceChroma(view) == 1 && imageFormat(view).native == packedVideoFormat(base));
    }
    if (base == view) return true;
    const auto family = formatFamily(base);
    const auto alias = formatFamily(view);
    if (family.parent != alias.parent)
        return kind == ViewKind::UnorderedAccess && base == family.parent && alias.parent == DXGI_FORMAT_R32_TYPELESS &&
            (base == DXGI_FORMAT_R8G8B8A8_TYPELESS || base == DXGI_FORMAT_R16G16_TYPELESS ||
             base == DXGI_FORMAT_R10G10B10A2_TYPELESS);
    if (base == family.parent) return true;
    if (family.parent == DXGI_FORMAT_R32_TYPELESS)
        return (base == DXGI_FORMAT_R32_FLOAT && view == DXGI_FORMAT_D32_FLOAT) ||
               (view == DXGI_FORMAT_R32_FLOAT && base == DXGI_FORMAT_D32_FLOAT) ||
               (base == DXGI_FORMAT_R32_UINT && view == DXGI_FORMAT_R32_SINT) ||
               (base == DXGI_FORMAT_R32_SINT && view == DXGI_FORMAT_R32_UINT);
    if (family.parent == DXGI_FORMAT_R16_TYPELESS && (view == DXGI_FORMAT_D16_UNORM || base == DXGI_FORMAT_D16_UNORM))
        return view == DXGI_FORMAT_R16_UNORM || base == DXGI_FORMAT_R16_UNORM;
    if (family.parent == DXGI_FORMAT_R24G8_TYPELESS || family.parent == DXGI_FORMAT_R32G8X24_TYPELESS)
        return kind == ViewKind::ShaderResource || kind == ViewKind::DepthStencil;
    const auto source = texelKind(base), target = texelKind(view);
    if (source == TexelKind::Float || target == TexelKind::Float) return false;
    return !((source == TexelKind::Snorm && (target == TexelKind::Unorm || view == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) ||
             (target == TexelKind::Snorm && (source == TexelKind::Unorm || base == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)));
}

struct UavClear {
    VkClearColorValue color{}, packed{};
    UINT texelBytes = 0;
    bool direct = false;

    UINT period() const
    {
        for (UINT i = 1; i < texelBytes / 4; ++i)
            if (packed.uint32[i] != packed.uint32[0]) return texelBytes;
        return 4;
    }

    bool convert(UINT format, const ClearUAVCommand &command, bool integer)
    {
        const auto &bits = command.values;
        if (!format || format == DXGI_FORMAT_R32_TYPELESS) {
            texelBytes = 4;
            packed.uint32[0] = bits[0];
            return true;
        }
        const auto image = imageFormat(format);
        if (!image.bytes || image.block != 1 || image.aspects != VK_IMAGE_ASPECT_COLOR_BIT) return false;
        texelBytes = image.bytes;
        float values[4];
        std::memcpy(values, bits, sizeof(values));
        direct = !integer || !(bits[0] | bits[1] | bits[2] | bits[3]);
        if (!integer) std::memcpy(color.float32, values, sizeof(values));
        if (format == DXGI_FORMAT_R11G11B10_FLOAT) {
            packed.uint32[0] = integer ? (bits[0] & 2047) | ((bits[1] & 2047) << 11) | ((bits[2] & 1023) << 22) :
                DirectX::PackedVector::XMFLOAT3PK(values).v;
            return true;
        }
        if (format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
            packed.uint32[0] = integer ? (bits[0] & 511) | ((bits[1] & 511) << 9) |
                ((bits[2] & 511) << 18) | ((bits[3] & 31) << 27) : DirectX::PackedVector::XMFLOAT3SE(values).v;
            return true;
        }
        using Kind = TexelKind;
        const auto kind = texelKind(format);
        if (kind == Kind::Unknown) return false;
        UINT width = 8;
        switch (formatFamily(format).parent) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32_TYPELESS: width = 32; break;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16_TYPELESS: width = 16; break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: width = 10; break;
        }
        for (UINT lane = 0, shift = 0; shift < texelBytes * 8; ++lane) {
            if (lane >= 4) return false;
            const UINT channel = format == DXGI_FORMAT_A8_UNORM ? 3 :
                image.native == VK_FORMAT_B8G8R8A8_UNORM && lane < 3 ? 2 - lane : lane;
            const UINT count = std::min(width, texelBytes * 8 - shift);
            const UINT mask = UINT32_MAX >> (32 - count);
            const auto value = integer || std::isnan(values[channel]) ? 0.0 : double(values[channel]);
            UINT word = bits[channel] & mask;
            if (kind == Kind::Uint) {
                if (!integer) word = static_cast<UINT>(std::clamp(value, 0.0, double(mask)));
                color.uint32[channel] = word;
                direct = true;
            } else if (kind == Kind::Sint) {
                const UINT sign = 1u << (count - 1);
                if (!integer) word = UINT(INT(std::clamp(value, -double(sign), double(sign - 1)))) & mask;
                color.int32[channel] = static_cast<INT>((word ^ sign) - sign);
                direct = true;
            } else if (!integer) {
                if (kind == Kind::Unorm) word = UINT(std::nearbyint(std::clamp(value, 0.0, 1.0) * mask));
                else if (kind == Kind::Snorm)
                    word = UINT(INT(std::nearbyint(std::clamp(value, -1.0, 1.0) * (mask >> 1)))) & mask;
                else if (count == 16) word = DirectX::PackedVector::XMConvertFloatToHalf(values[channel]);
            }
            packed.uint32[shift / 32] |= word << (shift % 32);
            shift += count;
        }
        if (texelBytes == 1) packed.uint32[0] *= 0x01010101u;
        if (texelBytes == 2) packed.uint32[0] *= 0x00010001u;
        return true;
    }
};

HRESULT VulkanDeviceService::State::bufferView(const ViewDescription &view, UINT64 *record)
{
    const auto it = buffers.find(view.resource);
    if (it == buffers.end() || it->second->heap || it->second->anchor || it->second->completion ||
        !validViewProjection(view) || view.dimension != 1 || (view.flags & ~1u) || !view.elementCount ||
        (view.kind != ViewKind::ShaderResource && view.kind != ViewKind::UnorderedAccess))
        return E_INVALIDARG;
    const auto &buffer = *it->second;
    const auto format = imageFormat(view.format);
    const auto stride = view.format ? format.bytes : view.structureStride;
    if (format.block > 1 || !stride || (view.format && view.structureStride) || (view.flags && view.format != DXGI_FORMAT_R32_TYPELESS) ||
        view.firstElement > buffer.bytes / stride || view.elementCount > buffer.bytes / stride - view.firstElement)
        return E_INVALIDARG;
    BufferDescriptor descriptor{buffer.backing->address + buffer.offset + view.firstElement * stride,
        (UINT64(view.format) << 32) | stride, UINT64(view.elementCount) * stride};
    if (descriptor.extent >> 48) return E_INVALIDARG;
    if (view.counter) {
        const auto found = buffers.find(view.counter);
        if (view.kind != ViewKind::UnorderedAccess || view.format || !view.structureStride || stride > UINT16_MAX ||
            view.counterOffset % 4 || found == buffers.end()) return E_INVALIDARG;
        const auto &counter = *found->second;
        if (counter.heap || counter.anchor || counter.completion || view.counterOffset > counter.bytes ||
            counter.bytes - view.counterOffset < 4) return E_INVALIDARG;
        descriptor.info = counter.backing->address + counter.offset + view.counterOffset;
        descriptor.extent |= UINT64(stride) << 48;
    }
    std::memcpy(record, &descriptor, sizeof(descriptor));
    return S_OK;
}

DeviceReply VulkanDeviceService::State::queryFormat(UINT format)
{
    DeviceReply reply{};
    if (!format) {
        if (physicalLimits.framebufferNoAttachmentsSampleCounts & VK_SAMPLE_COUNT_1_BIT)
            reply.values[4] = UINT64_C(1) << 1;
        return reply;
    }
    if (planarVideoPlanes(format) == 2) {
        const auto y = queryFormat(planarVideoPlaneFormat(format, 0));
        const auto uv = queryFormat(planarVideoPlaneFormat(format, 1));
        if (y.values[0] && uv.values[0]) {
            reply.values[0] = y.values[0];
            reply.values[3] = y.values[3] & uv.values[3];
            reply.values[4] = y.values[4] & uv.values[4] & (UINT64_C(1) << 1);
        }
        return reply;
    }
    const auto desc = imageFormat(format);
    if (!desc.native || (!maintenance5 && format == DXGI_FORMAT_A8_UNORM) ||
        (!packed4444 && format == DXGI_FORMAT_B4G4R4A4_UNORM)) return reply;
    VkFormatProperties properties{};
    formatProperties(physical, desc.native, &properties);
    const auto image = properties.optimalTilingFeatures;
    const bool color = desc.aspects == VK_IMAGE_ASPECT_COLOR_BIT;
    constexpr auto transfer = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((image & transfer) != transfer) return reply;
    if (desc.block > 1 && (!deviceFeatures.textureCompressionBC || !(image & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)))
        return reply;
    auto query = vkInfo<VkPhysicalDeviceImageFormatInfo2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2);
    query.format = desc.native;
    query.type = VK_IMAGE_TYPE_2D;
    query.tiling = VK_IMAGE_TILING_OPTIMAL;
    query.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const auto family = formatFamily(format);
    const bool packedVideo = packedVideoFormat(format) != VK_FORMAT_UNDEFINED;
    if (packedVideo) {
        constexpr auto required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((image & required) != required) return reply;
        query.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        query.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    if (family.first != family.parent && color) query.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (image & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) query.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (color && (!packedVideo || format == DXGI_FORMAT_AYUV) && (image & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
        query.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (!color) {
        query.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        if (sampleLocations) query.flags |= VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    }
    auto support = vkInfo<VkImageFormatProperties2>(VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2);
    if (imageProperties(physical, &query, &support) != VK_SUCCESS) return reply;
    const bool plane = format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
        format == DXGI_FORMAT_X24_TYPELESS_G8_UINT || format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    reply.values[color || plane ? 0 : 1] = desc.native;
    if (image & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) reply.values[3] |= 0x800;
    if (image & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) reply.values[3] |= 0x1000;
    if (image & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) reply.values[3] |= 0x2000;
    if (packedVideo) {
        if (format != DXGI_FORMAT_AYUV) reply.values[3] &= 0x800;
        reply.values[4] = UINT64_C(1) << 1;
        return reply;
    }
    if (color && (properties.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT))
        reply.values[2] = desc.native;
    if (image & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) reply.values[3] |= 0x10000;
    if (deviceFeatures.sparseBinding && (color || desc.aspects == VK_IMAGE_ASPECT_DEPTH_BIT)) {
        auto tiled = query;
        tiled.flags &= ~VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
        tiled.flags |= sparseImageFlags | VK_IMAGE_CREATE_ALIAS_BIT;
        auto properties2 = vkInfo<VkImageFormatProperties2>(VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2);
        if (imageProperties(physical, &tiled, &properties2) == VK_SUCCESS &&
            (properties2.imageFormatProperties.sampleCounts & VK_SAMPLE_COUNT_1_BIT)) reply.values[5] = 1;
    }
    auto samples = support.imageFormatProperties.sampleCounts;
    if (family.parent == DXGI_FORMAT_R32G32B32_TYPELESS) samples &= VK_SAMPLE_COUNT_1_BIT;
    for (UINT alias = family.first; alias <= family.last && samples > 1; ++alias) {
        if (formatFamily(alias).parent != family.parent) continue;
        const auto alternate = imageFormat(alias);
        if (!alternate.native || alternate.native == desc.native) continue;
        auto other = query;
        other.format = alternate.native;
        if (alternate.aspects != desc.aspects) {
            other.flags = 0;
            other.usage &= ~(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
            other.usage |= color ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        }
        if (imageProperties(physical, &other, &support) == VK_SUCCESS)
            samples &= support.imageFormatProperties.sampleCounts;
        else samples &= VK_SAMPLE_COUNT_1_BIT;
    }
    if (format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP && extendedFormatProperties && sliced3D &&
        deviceFeatures.shaderStorageImageReadWithoutFormat && deviceFeatures.shaderStorageImageWriteWithoutFormat &&
        deviceFeatures.shaderStorageImageMultisample && deviceFeatures.independentBlend) {
        auto storage = vkInfo<VkFormatProperties3>(VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3);
        auto features = vkInfo<VkFormatProperties2>(VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2);
        features.pNext = &storage;
        extendedFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, &features);
        constexpr auto access = VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
                                VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT;
        VkFormatProperties packed{}, linear{};
        formatProperties(physical, VK_FORMAT_R32_UINT, &packed);
        formatProperties(physical, VK_FORMAT_R32G32B32A32_SFLOAT, &linear);
        constexpr auto target = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        if ((storage.optimalTilingFeatures & (access | VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT)) ==
                (access | VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT) &&
            (storage.bufferFeatures & (access | VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_BIT)) ==
                (access | VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_BIT) &&
            (packed.optimalTilingFeatures & target) == target &&
            (packed.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT) &&
            (linear.optimalTilingFeatures & target) == target &&
            (linear.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) {
            auto backing = query;
            backing.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_ALIAS_BIT;
            backing.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
            auto common = physicalLimits.framebufferColorSampleCounts & physicalLimits.sampledImageColorSampleCounts &
                          physicalLimits.storageImageSampleCounts;
            for (auto native : {VK_FORMAT_R32_UINT, VK_FORMAT_R32G32B32A32_SFLOAT}) {
                backing.format = native;
                if (imageProperties(physical, &backing, &support) != VK_SUCCESS) { common = 0; break; }
                common &= support.imageFormatProperties.sampleCounts;
            }
            if ((common & VK_SAMPLE_COUNT_1_BIT) && (common & ~VK_SAMPLE_COUNT_1_BIT)) {
                reply.values[3] |= 0x13000;
                samples = common;
            }
        }
    }
    for (UINT sample = 1; sample <= 16; sample <<= 1)
        if (samples & sample) reply.values[4] |= UINT64_C(1) << sample;
    if (color && (properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
        reply.values[6] = desc.native;
        if (desc.block == 1) reply.values[7] = desc.bytes;
    }
    return reply;
}

HRESULT VulkanDeviceService::State::allocateNative(VkMemoryAllocateInfo &info, UINT mask,
    VkMemoryPropertyFlags required, const NativeMemoryLease &charge, VkDeviceMemory &out)
{
    const bool shared = charge && charge->shared() && !unified;
    const auto needed = shared ? required & ~VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : required;
    UINT selected = UINT32_MAX;
    for (UINT i = 0; i < memoryProperties.memoryTypeCount; ++i) {
        if (!(mask & (1u << i))) continue;
        const auto flags = memoryProperties.memoryTypes[i].propertyFlags;
        if ((flags & needed) != needed) continue;
        if (shared && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            if (pageableLocal && selected == UINT32_MAX) selected = i;
            continue;
        }
        selected = i;
        break;
    }
    if (selected == UINT32_MAX) return shared ? E_OUTOFMEMORY : DXGI_ERROR_UNSUPPORTED;
    info.memoryTypeIndex = selected;
    auto allocation = info;
    auto priority = vkInfo<VkMemoryPriorityAllocateInfoEXT>(VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT);
    if (shared && (memoryProperties.memoryTypes[selected].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
        priority.pNext = info.pNext;
        priority.priority = 0.0f;
        allocation.pNext = &priority;
    }
    return result(allocateMemory(device, &allocation, nullptr, &out)).status;
}

HRESULT VulkanDeviceService::State::bindPlacedImage(Texture &texture, const VkMemoryRequirements &requirements)
{
    const auto &heap = *texture.heap;
    if (texture.offset > heap.bytes || requirements.size > heap.bytes - texture.offset ||
        texture.offset % requirements.alignment || !(requirements.memoryTypeBits & (1u << heap.backing->type)))
        return E_INVALIDARG;
    return result(bindImage(device, texture.image, heap.backing->memory, texture.offset)).status;
}

HRESULT VulkanDeviceService::State::makeImage(Texture &texture, HANDLE handle, VkMemoryRequirements *measured, bool queryOnly)
{
    const bool depthAttachment = (texture.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const auto family = formatFamily(texture.format);
    const bool depth = depthAttachment || texture.format == DXGI_FORMAT_D16_UNORM || texture.format == DXGI_FORMAT_D32_FLOAT ||
                       family.parent == DXGI_FORMAT_R32G8X24_TYPELESS ||
                       family.parent == DXGI_FORMAT_R24G8_TYPELESS;
    if (!maintenance5 && texture.format == DXGI_FORMAT_A8_UNORM && texture.castable.empty()) return DXGI_ERROR_UNSUPPORTED;
    if (!packed4444 && (texture.format == DXGI_FORMAT_B4G4R4A4_UNORM ||
        std::find(texture.castable.begin(), texture.castable.end(), UINT(DXGI_FORMAT_B4G4R4A4_UNORM)) != texture.castable.end()))
        return DXGI_ERROR_UNSUPPORTED;
    const auto descriptor = texture.storageFormat(texture.format, depth);
    if (!descriptor.native) return E_NOTIMPL;
    if (descriptor.block > 1 && (!deviceFeatures.textureCompressionBC || texture.samples != VK_SAMPLE_COUNT_1_BIT ||
        ((texture.flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) &&
            texture.castable.empty())))
        return DXGI_ERROR_UNSUPPORTED;
    const bool sharedExponent = texture.format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    const auto format = sharedExponent && !handle ? VK_FORMAT_R32_UINT : descriptor.native;
    texture.aspects = descriptor.aspects;
    if (depth != !!(descriptor.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) || (depth && texture.type == VK_IMAGE_TYPE_3D) ||
        (depth && (texture.flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))))
        return E_INVALIDARG;
    constexpr auto type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    auto external = vkInfo<VkPhysicalDeviceExternalImageFormatInfo>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
    external.handleType = type;
    auto query = vkInfo<VkPhysicalDeviceImageFormatInfo2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2);
    query.pNext = handle ? &external : nullptr;
    query.format = format;
    query.type = texture.type;
    query.tiling = VK_IMAGE_TILING_OPTIMAL;
    query.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!handle) query.flags = VK_IMAGE_CREATE_ALIAS_BIT;
    if (packedVideoFormat(texture.format)) {
        if (handle) return DXGI_ERROR_UNSUPPORTED;
        query.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        query.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    if (texture.sparse) query.flags |= sparseImageFlags;
    if (depth && sampleLocations && texture.samples != VK_SAMPLE_COUNT_1_BIT)
        query.flags |= VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    if (texture.type == VK_IMAGE_TYPE_3D && (texture.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        query.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    if (texture.cubeCompatible()) query.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (!handle && (family.first != family.parent || sharedExponent) && !depth) {
        query.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (texture.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
            query.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    }
    auto list = vkInfo<VkImageFormatListCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO);
    std::vector<VkFormat> formats;
    if (!texture.castable.empty()) {
        if (handle) return DXGI_ERROR_UNSUPPORTED;
        formats.push_back(format);
        for (const auto dxgi : texture.castable) {
            const auto alias = texture.storageFormat(dxgi);
            if (!alias.native || alias.bytes != descriptor.bytes ||
                (alias.block > 1 && formatFamily(dxgi).parent != family.parent))
                return DXGI_ERROR_UNSUPPORTED;
            if (depth || alias.aspects != VK_IMAGE_ASPECT_COLOR_BIT) continue;
            if (descriptor.block > 1 && alias.block == 1)
                query.flags |= VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
            if (std::find(formats.begin(), formats.end(), alias.native) == formats.end())
                formats.push_back(alias.native);
        }
        if (!depth) {
            if (descriptor.block > 1 &&
                (texture.flags & (D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) &&
                !(query.flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT)) return DXGI_ERROR_UNSUPPORTED;
            if (sharedExponent || std::find(formats.begin(), formats.end(), VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) != formats.end()) {
                for (const auto alias : {VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, VK_FORMAT_R32_UINT, VK_FORMAT_R8G8B8A8_UNORM})
                    if (std::find(formats.begin(), formats.end(), alias) == formats.end()) formats.push_back(alias);
            }
            if ((texture.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                std::find(formats.begin(), formats.end(), VK_FORMAT_R32_SFLOAT) != formats.end() &&
                std::find(formats.begin(), formats.end(), VK_FORMAT_R32_UINT) == formats.end())
                formats.push_back(VK_FORMAT_R32_UINT);
            if (imageInt64Atomics && (texture.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                std::find(formats.begin(), formats.end(), VK_FORMAT_R32G32_UINT) != formats.end()) {
                formats.push_back(VK_FORMAT_R64_UINT);
                formats.push_back(VK_FORMAT_R64_SINT);
            }
            list.viewFormatCount = static_cast<UINT>(formats.size());
            list.pViewFormats = formats.data();
            query.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
            query.pNext = &list;
        }
    }
    if (!(texture.flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || texture.samples != VK_SAMPLE_COUNT_1_BIT)
        query.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (depthAttachment) query.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (texture.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) query.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if ((texture.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        ((texture.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && (sharedExponent ||
            std::find(formats.begin(), formats.end(), VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) != formats.end())))
        query.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    auto support = vkInfo<VkExternalImageFormatProperties>(VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
    auto properties = vkInfo<VkImageFormatProperties2>(VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2);
    properties.pNext = handle ? &support : nullptr;
    if (!texture.width || !texture.height || !texture.depth || imageProperties(physical, &query, &properties) != VK_SUCCESS ||
        texture.width > properties.imageFormatProperties.maxExtent.width ||
        texture.height > properties.imageFormatProperties.maxExtent.height ||
        texture.depth > properties.imageFormatProperties.maxExtent.depth ||
        !texture.levels || texture.levels > properties.imageFormatProperties.maxMipLevels ||
        texture.levels > 32 || !(std::max({texture.width, texture.height, texture.depth}) >> (texture.levels - 1)) ||
        !texture.layers || texture.layers > properties.imageFormatProperties.maxArrayLayers ||
        !(texture.samples & properties.imageFormatProperties.sampleCounts) ||
        (handle && !(support.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)))
        return DXGI_ERROR_UNSUPPORTED;
    auto shared = vkInfo<VkExternalMemoryImageCreateInfo>(VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
    shared.handleTypes = type;
    auto image = vkInfo<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    image.pNext = handle ? &shared : nullptr;
    if (list.viewFormatCount) image.pNext = &list;
    image.imageType = query.type;
    image.format = format;
    image.extent = {texture.width, texture.height, texture.depth};
    image.flags = query.flags;
    image.mipLevels = texture.levels;
    image.arrayLayers = texture.layers;
    image.samples = texture.samples;
    image.tiling = query.tiling;
    image.usage = query.usage;
    auto status = createImage(device, &image, nullptr, &texture.image);
    if (status != VK_SUCCESS) return result(status).status;
    auto input = vkInfo<VkImageMemoryRequirementsInfo2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2);
    input.image = texture.image;
    auto needs = vkInfo<VkMemoryDedicatedRequirements>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
    auto output = vkInfo<VkMemoryRequirements2>(VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2);
    output.pNext = &needs;
    imageRequirements(device, &input, &output);
    const auto &requirements = output.memoryRequirements;
    if (texture.sparse) {
        auto &layout = *texture.sparse;
        UINT count = 0;
        sparseRequirements(device, texture.image, &count, nullptr);
        VkSparseImageMemoryRequirements planes[2]{};
        if (!count || count > std::size(planes) || requirements.alignment != SparsePageBytes || needs.requiresDedicatedAllocation)
            return DXGI_ERROR_UNSUPPORTED;
        sparseRequirements(device, texture.image, &count, planes);
        if (count == 2 && planes[0].formatProperties.aspectMask == VK_IMAGE_ASPECT_METADATA_BIT)
            std::swap(planes[0], planes[1]);
        layout.imageLayout = planes[0];
        const auto &details = layout.imageLayout;
        const auto shape = details.formatProperties.imageGranularity;
        layout.shape = {shape.width, shape.height, shape.depth};
        layout.mipLevels = texture.levels;
        layout.arraySlices = texture.layers;
        layout.firstPacked = details.imageMipTailSize ? std::min(details.imageMipTailFirstLod, texture.levels) : texture.levels;
        layout.memoryTypes = requirements.memoryTypeBits;
        if (details.formatProperties.aspectMask != texture.aspects ||
            (details.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_NONSTANDARD_BLOCK_SIZE_BIT) ||
            (layout.firstPacked < layout.mipLevels && layout.arraySlices > 1 &&
             (details.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT)) ||
            !buildTextureTileLayout(layout, texture.width, texture.height, details.imageMipTailSize))
            return DXGI_ERROR_UNSUPPORTED;
        if (count == 1) return S_OK;
        const auto &metadata = planes[1];
        const UINT slices = metadata.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT ? 1 : texture.layers;
        if (metadata.formatProperties.aspectMask != VK_IMAGE_ASPECT_METADATA_BIT || !metadata.imageMipTailSize ||
            metadata.imageMipTailSize > maximumAllocation / slices) return DXGI_ERROR_UNSUPPORTED;
        auto allocation = vkInfo<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.allocationSize = metadata.imageMipTailSize * slices;
        if (!reserveNativeMemory(account, allocation.allocationSize, texture.residency.charge)) return E_OUTOFMEMORY;
        const auto hr = allocateNative(allocation, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                       texture.residency.charge, texture.memory);
        if (FAILED(hr)) return hr;
        std::vector<VkSparseMemoryBind> binds;
        for (UINT i = 0; i < slices; ++i)
            binds.push_back({metadata.imageMipTailOffset + i * metadata.imageMipTailStride, metadata.imageMipTailSize,
                             texture.memory, i * metadata.imageMipTailSize, VK_SPARSE_MEMORY_BIND_METADATA_BIT});
        VkSparseImageOpaqueMemoryBindInfo opaque{texture.image, slices, binds.data()};
        auto bind = vkInfo<VkBindSparseInfo>(VK_STRUCTURE_TYPE_BIND_SPARSE_INFO);
        bind.imageOpaqueBindCount = 1;
        bind.pImageOpaqueBinds = &opaque;
        status = bindSparse(nativeQueue, 1, &bind, VK_NULL_HANDLE);
        if (status == VK_SUCCESS) status = deviceWaitIdle(device);
        return result(status).status;
    }
    if (texture.heap && needs.requiresDedicatedAllocation) return DXGI_ERROR_UNSUPPORTED;
    if (requirements.size > maximumAllocation) return E_OUTOFMEMORY;
    if (measured) *measured = requirements;
    if (queryOnly) return S_OK;
    if (texture.heap) return bindPlacedImage(texture, requirements);
    auto dedicated = vkInfo<VkMemoryDedicatedAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
    dedicated.image = texture.image;
    auto imported = vkInfo<VkImportMemoryWin32HandleInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR);
    auto memoryTypes = requirements.memoryTypeBits;
    if (handle) {
        auto win32 = vkInfo<VkMemoryWin32HandlePropertiesKHR>(VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR);
        status = win32Properties(device, type, handle, &win32);
        if (status != VK_SUCCESS) return result(status).status;
        memoryTypes &= win32.memoryTypeBits;
        texture.imported = true;
        imported.handle = handle;
        imported.handleType = type;
        dedicated.pNext = &imported;
    }
    auto allocation = vkInfo<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocation.allocationSize = requirements.size;
    allocation.pNext = &dedicated;
    if (!handle && !texture.residency.charge &&
        !reserveNativeMemory(account, allocation.allocationSize, texture.residency.charge))
        return E_OUTOFMEMORY;
    if (texture.residency.charge && !texture.residency.charge->resize(allocation.allocationSize))
        return E_OUTOFMEMORY;
    const auto hr = allocateNative(allocation, memoryTypes, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                   texture.residency.charge, texture.memory);
    if (FAILED(hr)) return hr;
    return result(bindImage(device, texture.image, texture.memory, 0)).status;
}

HRESULT VulkanDeviceService::State::display(const DisplayGpuPacket &packet, AsbGpuDisplayReply &reply)
{
    displaySlots = {};
    nextSlot = 0;
    if (!packet.type) return S_OK;
    const auto bytes = asb_surface_format_bytes(packet.format);
    if (!packet.width || packet.width > DISPLAY_MAX_WIDTH || !packet.height || packet.height > DISPLAY_MAX_HEIGHT ||
        !asb_direct_format_bytes(packet.format) ||
        UINT64(packet.width) * packet.height * bytes * DISPLAY_GPU_SLOTS > ASB_DIRECT_MAX_STORAGE_BYTES)
        return E_INVALIDARG;
    decltype(displaySlots) slots{};
    constexpr auto fenceType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    for (UINT i = 0; i < DISPLAY_GPU_SLOTS; ++i) {
        auto &slot = slots[i];
        slot = std::make_shared<DisplaySlot>();
        slot->texture = std::make_shared<Texture>(*this, packet.width, packet.height, packet.format);
        if (!reply.handles[i] || !reply.handles[i + DISPLAY_GPU_SLOTS])
            return E_INVALIDARG;
        const auto hr = makeImage(*slot->texture, reply.handles[i]);
        if (FAILED(hr)) return hr;
        auto type = vkInfo<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        auto info = vkInfo<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        info.pNext = &type;
        auto status = createSemaphore(device, &info, nullptr, &slot->ready);
        if (status != VK_SUCCESS) return result(status).status;
        auto imported = vkInfo<VkImportSemaphoreWin32HandleInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR);
        imported.semaphore = slot->ready;
        imported.handleType = fenceType;
        imported.handle = reply.handles[i + DISPLAY_GPU_SLOTS];
        status = importSemaphore(device, &imported);
        if (status != VK_SUCCESS) return result(status).status;
    }
    displaySlots = std::move(slots);
    return S_OK;
}

HRESULT VulkanDeviceService::State::makeBuffer(Allocation &allocation, VkDeviceSize size, VkMemoryRequirements &requirements)
{
    if (!size || size > maximumAllocation) return E_INVALIDARG;
    auto external = vkInfo<VkExternalMemoryBufferCreateInfo>(VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO);
    external.handleTypes = hostHandle;
    auto info = vkInfo<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    info.pNext = allocation.storage ? &external : nullptr;
    if (allocation.sparse) {
        info.flags = sparseBufferFlags;
        allocation.sparse->hostPages = sparseHostBuffers;
        if (sparseHostBuffers) info.pNext = &external;
    }
    info.size = (size + 3) & ~UINT64_C(3);
    allocation.bytes = info.size;
    info.usage = bufferUsage;
    auto status = createBuffer(device, &info, nullptr, &allocation.native);
    if (status != VK_SUCCESS)
        return result(status).status;
    bufferRequirements(device, allocation.native, &requirements);
    return requirements.size <= maximumAllocation ? S_OK : E_OUTOFMEMORY;
}

HRESULT VulkanDeviceService::State::allocatePrivateHeap(Allocation &allocation, const VkMemoryRequirements &requirements,
    VkDeviceSize alignment, VkMemoryAllocateInfo &memory)
{
    alignment = std::max(alignment, requirements.alignment);
    if (requirements.size > UINT64_MAX - (alignment - 1)) return E_OUTOFMEMORY;
    const auto reserved = (requirements.size + alignment - 1) & ~(alignment - 1);
    const auto claim = [&](const std::shared_ptr<PrivateHeapArena> &arena) {
        bool reused = false;
        if (!(requirements.memoryTypeBits & (1u << arena->type)) ||
            !arena->claim(reserved, alignment, allocation.memoryOffset, reused)) return false;
        allocation.reserved = reserved;
        allocation.arena = arena;
        allocation.memory = arena->memory;
        allocation.charge = arena->charge;
        allocation.type = arena->type;
        return true;
    };
    privateArenas.erase(std::remove_if(privateArenas.begin(), privateArenas.end(),
        [](const auto &arena) { return arena.expired(); }), privateArenas.end());
    for (const auto &entry : privateArenas)
        if (auto arena = entry.lock(); arena && claim(arena)) return S_OK;
    auto arena = std::make_shared<PrivateHeapArena>(allocation.owner);
    const auto create = [&](VkDeviceSize bytes) -> HRESULT {
        if (bytes > maximumAllocation || !reserveNativeMemory(account, bytes, arena->charge)) return E_OUTOFMEMORY;
        memory.allocationSize = arena->capacity = bytes;
        const auto hr = allocateNative(memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                       arena->charge, arena->memory);
        if (SUCCEEDED(hr)) arena->type = memory.memoryTypeIndex;
        else arena->charge.reset();
        return hr;
    };
    const auto capacity = PrivateHeapRanges::arenaBytes(reserved, privateArenas.size());
    auto hr = create(capacity);
    if (hr == E_OUTOFMEMORY && capacity > reserved) hr = create(reserved);
    if (FAILED(hr)) return hr;
    if (!claim(arena)) return E_UNEXPECTED;
    privateArenas.emplace_back(arena);
    return S_OK;
}

DeviceReply VulkanDeviceService::State::newBuffer(VkDeviceSize size, BufferStorage storage, VkDeviceSize heapAlignment,
    UINT memoryTypes, std::byte *host,
    VkDeviceSize length, bool aligned, std::shared_ptr<void> pin, bool anchor)
{
    auto allocation = std::make_shared<Allocation>(adapterState ? *adapterState : *this);
    allocation->storage = host;
    allocation->needsZero = !host;
    allocation->pin = std::move(pin);
    VkMemoryRequirements requirements{};
    auto hr = makeBuffer(*allocation, size, requirements);
    if (FAILED(hr)) return failure(hr);
    requirements.memoryTypeBits &= memoryTypes;
    VkResult status = VK_SUCCESS;
    auto imported = vkInfo<VkImportMemoryHostPointerInfoEXT>(VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT);
    if (host) {
        if (requirements.size > size)
            return failure(DXGI_ERROR_UNSUPPORTED);
        auto properties = vkInfo<VkMemoryHostPointerPropertiesEXT>(VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT);
        status = hostProperties(device, hostHandle, host, &properties);
        if (status != VK_SUCCESS)
            return result(status);
        requirements.memoryTypeBits &= properties.memoryTypeBits;
        imported.handleType = hostHandle;
        imported.pHostPointer = host;
    }
    const VkMemoryPropertyFlags required = storage == BufferStorage::Shared
        ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
        : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    auto flags = vkInfo<VkMemoryAllocateFlagsInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    flags.pNext = host ? &imported : nullptr;
    auto memory = vkInfo<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    memory.pNext = &flags;
    memory.allocationSize = host ? size : requirements.size;
    if (heapAlignment && size <= PrivateHeapRanges::maximumBytes) {
        hr = allocatePrivateHeap(*allocation, requirements, heapAlignment, memory);
    } else {
        if (!host && !reserveNativeMemory(account, memory.allocationSize, allocation->charge))
            return failure(E_OUTOFMEMORY);
        hr = allocateNative(memory, requirements.memoryTypeBits, required, allocation->charge, allocation->memory);
        allocation->type = memory.memoryTypeIndex;
    }
    if (FAILED(hr)) return failure(hr);
    status = bindBuffer(device, allocation->native, allocation->memory, allocation->memoryOffset);
    if (status != VK_SUCCESS) return result(status);
    auto addressInfo = vkInfo<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
    addressInfo.buffer = allocation->native;
    allocation->address = bufferAddress(device, &addressInfo);
    if (!allocation->address)
        return failure(E_UNEXPECTED);
    auto buffer = std::make_shared<Buffer>();
    buffer->offset = aligned ? (0 - allocation->address) & UINT64_C(65535) : 0;
    buffer->bytes = host ? length : size;
    if (buffer->offset > size - buffer->bytes || (anchor && buffer->offset % sliceAlignment))
        return failure(DXGI_ERROR_UNSUPPORTED);
    buffer->anchor = anchor;
    buffer->residency.charge = allocation->charge;
    buffer->backing = std::move(allocation);
    auto reply = publishBuffer(buffer);
    if (!reply.status)
        reply.values[2] = buffer->offset;
    return reply;
}

HRESULT VulkanDeviceService::State::stagingBuffer(UINT64 bytes, std::shared_ptr<Buffer> &staging)
{
    if (staging && bytes <= staging->bytes) return S_OK;
    if (!bytes || bytes > maximumAllocation || bytes > UINT64_MAX - 65535) return E_INVALIDARG;
    const auto length = (bytes + 65535) & ~UINT64_C(65535);
    auto *mapped = static_cast<std::byte *>(VirtualAlloc(nullptr, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!mapped) return E_OUTOFMEMORY;
    std::shared_ptr<void> pin(mapped, [](void *p) { VirtualFree(p, 0, MEM_RELEASE); });
    const auto reply = newBuffer(length, BufferStorage::Shared, 0, UINT32_MAX, mapped, length, false, std::move(pin));
    if (reply.status) return reply.status;
    staging = std::move(buffers.extract(reply.values[0]).mapped());
    return S_OK;
}

DeviceReply VulkanDeviceService::State::publishBuffer(std::shared_ptr<Buffer> buffer)
{
    const auto &allocation = *buffer->backing;
    if (allocation.storage && !buffer->anchor && !buffer->parent) {
        const auto begin = reinterpret_cast<std::uintptr_t>(allocation.storage) + buffer->offset;
        auto next = mappings.lower_bound(begin);
        while (next != mappings.end() && next->second.expired())
            next = mappings.erase(next);
        if (next != mappings.end() && next->first - begin < buffer->bytes)
            return failure(E_INVALIDARG);
        while (next != mappings.begin()) {
            const auto previous = std::prev(next);
            if (const auto live = previous->second.lock()) {
                if (begin - previous->first < live->bytes)
                    return failure(E_INVALIDARG);
                break;
            }
            mappings.erase(previous);
        }
        mappings.emplace_hint(next, begin, buffer);
    }
    const auto id = allocateObjectId();
    DeviceReply reply{};
    reply.values[0] = id;
    reply.values[1] = allocation.address + buffer->offset;
    buffers.emplace(id, std::move(buffer));
    return reply;
}

DeviceReply VulkanDeviceService::State::importSharedBuffer(ObjectId id, void *storage, std::uint64_t mappedLength,
    std::uint64_t length, bool aligned, std::shared_ptr<void> pin, bool anchor)
{
    if (id != deviceId || !pin || !storage || !length || length > mappedLength ||
        mappedLength % importAlignment || reinterpret_cast<std::uintptr_t>(storage) % importAlignment)
        return failure(E_INVALIDARG);
    return newBuffer(mappedLength, BufferStorage::Shared, 0, UINT32_MAX, static_cast<std::byte *>(storage),
                     length, aligned, std::move(pin), anchor);
}

DeviceReply VulkanDeviceService::State::importSharedBufferSlice(ObjectId id, ObjectId parent, void *storage,
                                                                std::uint64_t length)
{
    const auto it = buffers.find(parent);
    if (id != deviceId || it == buffers.end() || !it->second->anchor)
        return failure(E_INVALIDARG);
    const auto &base = *it->second;
    const auto start = reinterpret_cast<std::uintptr_t>(base.backing->storage) + base.offset;
    const auto address = reinterpret_cast<std::uintptr_t>(storage);
    if (address < start || (address - start) % 65536 || address - start > base.bytes ||
        length > base.bytes - (address - start))
        return failure(E_INVALIDARG);
    auto slice = std::make_shared<Buffer>();
    slice->backing = base.backing;
    slice->offset = base.offset + (address - start);
    slice->bytes = length;
    return publishBuffer(std::move(slice));
}

DeviceReply VulkanDeviceService::State::newQueue(ObjectId completion)
{
    auto queue = std::make_unique<Queue>(*this);
    if (completion) {
        const auto it = buffers.find(completion);
        if (it == buffers.end() || it->second->anchor || it->second->parent || it->second->completion || !it->second->backing->storage ||
            it->second->bytes < sizeof(QueueCompletionWire) || it->second.use_count() != 1)
            return failure(E_INVALIDARG);
        auto *address = it->second->backing->storage + it->second->offset;
        if (reinterpret_cast<std::uintptr_t>(address) % alignof(QueueCompletionWire))
            return failure(E_INVALIDARG);
        queue->completionBuffer = it->second;
        queue->record = reinterpret_cast<QueueCompletionWire *>(address);
    }
    auto type = vkInfo<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    auto semaphore = vkInfo<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    semaphore.pNext = &type;
    auto status = createSemaphore(device, &semaphore, nullptr, &queue->timeline);
    if (status != VK_SUCCESS)
        return result(status);
    auto pool = vkInfo<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool.queueFamilyIndex = queueFamily;
    status = createPool(device, &pool, nullptr, &queue->pool);
    if (status != VK_SUCCESS)
        return result(status);
    const auto id = allocateObjectId();
    auto &created = *queues.emplace(id, std::move(queue)).first->second;
    if (created.record) {
        invalidateAddresses();
        created.completionBuffer->completion = true;
        InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&created.record->completed), 0);
        InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&created.record->failed), 0);
    }
    DeviceReply reply{};
    reply.values[0] = id;
    return reply;
}

VkResult VulkanDeviceService::State::collect(Queue &queue, std::uint64_t &completed, std::uint64_t required)
{
    VkResult status = required ? queue.wait(required) : VK_SUCCESS;
    if (status == VK_SUCCESS) status = semaphoreValue(device, queue.timeline, &completed);
    if (status == VK_SUCCESS) {
        while (!queue.pending.empty() && queue.pending.front().value <= completed) {
            auto &finished = queue.pending.front();
            if (finished.traceSequence && TraceLoggingProviderEnabled(vulkanDiagnostics, 5, 2)) {
                UINT64 ticks[2]{};
                const UINT index = static_cast<UINT>(finished.value % NativeSubmissionWindow) * 2;
                if (getQueryPoolResults(device, queue.timestamps.pool, index, 2, sizeof(ticks), ticks, sizeof(UINT64),
                                        VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                    const auto mask = UINT64_MAX >> (64 - timestampBits);
                    TraceLoggingWrite(vulkanDiagnostics, "GpuTiming", TraceLoggingLevel(5), TraceLoggingKeyword(2),
                        TraceLoggingUInt64(finished.traceClient, "Client"), TraceLoggingUInt64(finished.traceSequence, "Sequence"),
                        TraceLoggingUInt64(finished.value, "Submission"), TraceLoggingUInt64(ticks[0] & mask, "BeginTicks"),
                        TraceLoggingUInt64(ticks[1] & mask, "EndTicks"), TraceLoggingFloat32(physicalLimits.timestampPeriod, "PeriodNs"));
                }
            }
            auto &offsets = finished.descriptorOffsets;
            if (offsets && offsets->bytes <= PrivateHeapRanges::maximumBytes &&
                (!descriptorScratch || descriptorScratch->bytes < offsets->bytes))
                descriptorScratch = std::move(offsets);
            freeCommands(device, queue.pool, 1, &queue.pending.front().commands);
            queue.pending.pop_front();
        }
    }
    queue.publish(status, completed);
    return status;
}

void VulkanDeviceService::State::transition(VkCommandBuffer commands, VkImage image,
    VkImageLayout before, VkImageLayout after, VkAccessFlags source, VkAccessFlags target, UINT from, UINT to,
    VkImageAspectFlags aspects)
{
    auto change = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    change.image = image;
    change.subresourceRange = {aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    change.oldLayout = before;
    change.newLayout = after;
    change.srcAccessMask = source;
    change.dstAccessMask = target;
    change.srcQueueFamilyIndex = from;
    change.dstQueueFamilyIndex = to;
    barrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0, 0, nullptr, 0, nullptr, 1, &change);
}

static VkDescriptorType bindingType(const StorageBinding &binding)
{
    if (binding.kind == StorageBinding::Kind::AccelerationStructure) return VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    if (binding.kind == StorageBinding::Kind::Sampler) return VK_DESCRIPTOR_TYPE_SAMPLER;
    if (binding.kind == StorageBinding::Kind::Image)
        return binding.writable ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    if (!binding.component) return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    return binding.writable ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
}

DeviceReply VulkanDeviceService::State::buildLayout(Pipeline &pipeline, SpirvShader &shader, VkShaderStageFlags stages)
{
    const auto &limits = physicalLimits;
    if ((shader.untypedRead && !deviceFeatures.shaderStorageImageReadWithoutFormat) ||
        (shader.untypedWrite && !deviceFeatures.shaderStorageImageWriteWithoutFormat) ||
        shader.pushBytes > limits.maxPushConstantsSize ||
        (!deviceFeatures.robustBufferAccess && !shader.storageParameters.empty()))
        return failure(DXGI_ERROR_UNSUPPORTED);
    pipeline.stages = stages;
    pipeline.pushBytes = shader.pushBytes;
    pipeline.groupSize = shader.groupSize;
    pipeline.storageParameters = std::move(shader.storageParameters);
    for (auto &binding : pipeline.storageParameters)
        if (binding.logicalCount) binding.count = 1;
    return createLayout(pipeline, pipeline);
}

static bool addDescriptors(std::vector<VkDescriptorPoolSize> &sizes, VkDescriptorType type, UINT count)
{
    for (auto &size : sizes) {
        if (size.type != type) continue;
        if (count > UINT32_MAX - size.descriptorCount) return false;
        size.descriptorCount += count;
        return true;
    }
    sizes.push_back({type, count});
    return true;
}

DeviceReply VulkanDeviceService::State::createLayout(const Pipeline &pipeline, PipelineInstance &variant)
{
    const auto &limits = physicalLimits;
    if (!variant.storageParameters.empty()) {
        struct Counts { UINT64 samplers = 0, buffers = 0, sampled = 0, storage = 0, structures = 0; };
        Counts total;
        std::map<UINT, Counts> stages;
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        bool previousContiguous = false;
        for (UINT index = 0; index < variant.storageParameters.size(); ++index) {
            auto &binding = variant.storageParameters[index];
            const auto stage = binding.stage ? binding.stage : pipeline.stages;
            auto &counts = stages[stage];
            if (binding.logicalCount) {
                if (!binding.count || (binding.count - 1 > binding.logicalCount &&
                    !(binding.kind == StorageBinding::Kind::Buffer && binding.component && !binding.sparseProbe &&
                      indexedTexelLimit()))) return failure(E_INVALIDARG);
                variant.constants.push_back({index, static_cast<UINT>(variant.counts.size() * sizeof(UINT)), sizeof(UINT)});
                variant.counts.push_back(binding.count);
            }
            const auto type = bindingType(binding);
            if (!addDescriptors(variant.descriptorSizes, type, binding.count)) return failure(E_OUTOFMEMORY);
            if (binding.metadata) {
                if (binding.offsetBinding > physicalLimits.maxStorageBufferRange / sizeof(UINT) ||
                    binding.offsetBinding > maximumAllocation / sizeof(UINT) - variant.headerWords) return failure(E_OUTOFMEMORY);
                variant.headerWords += binding.offsetBinding;
                ++variant.tableCount;
            }
            VkBool32 indexing;
            switch (type) {
            case VK_DESCRIPTOR_TYPE_SAMPLER:
                counts.samplers += binding.count;
                indexing = features12.shaderSampledImageArrayNonUniformIndexing;
                break;
            case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
                ++variant.structureWrites;
                counts.structures += binding.count;
                indexing = features12.shaderStorageBufferArrayNonUniformIndexing;
                break;
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                counts.buffers += binding.count;
                indexing = features12.shaderStorageBufferArrayNonUniformIndexing;
                break;
            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
                counts.sampled += binding.count;
                indexing = type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? features12.shaderSampledImageArrayNonUniformIndexing :
                    features12.shaderUniformTexelBufferArrayNonUniformIndexing;
                break;
            default:
                counts.storage += binding.count;
                indexing = type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? features12.shaderStorageImageArrayNonUniformIndexing :
                    features12.shaderStorageTexelBufferArrayNonUniformIndexing;
                break;
            }
            if (!binding.count || (binding.logicalCount && !nullDescriptor) ||
                ((binding.count > 1 || binding.logicalCount) && (!indexing || binding.parameter == UINT32_MAX ||
                (!binding.local && binding.tableOffset == UINT32_MAX)))) return failure(DXGI_ERROR_UNSUPPORTED);
            if (binding.kind == StorageBinding::Kind::Image &&
                ((binding.shape == 9 && !deviceFeatures.imageCubeArray) ||
                 ((binding.shape == 3 || binding.shape == 8) && binding.writable && !deviceFeatures.shaderStorageImageMultisample)))
                return failure(DXGI_ERROR_UNSUPPORTED);
            if (binding.parameter == UINT32_MAX && !binding.metadata) {
                const auto &signature = binding.local ? pipeline.rays->localRoots[pipeline.rays->bindingGroups[index]] : pipeline.root;
                if (!signature || binding.kind != StorageBinding::Kind::Sampler || binding.tableOffset >= signature->immutable.size())
                    return failure(E_INVALIDARG);
                const auto filter = static_cast<UINT>(signature->samplers[binding.tableOffset].Filter);
                if (binding.comparison && (filter & 0x180u) != 0x80u) return failure(E_INVALIDARG);
                if (variant.staticSamplers.empty()) variant.staticSamplers.resize(variant.storageParameters.size());
                auto &entry = variant.staticSamplers[index];
                if (binding.gatherComparison) {
                    const auto hr = staticSampler(*signature, binding.tableOffset, true, entry);
                    if (FAILED(hr)) return failure(hr);
                } else entry = signature->immutable[binding.tableOffset];
            }
            const bool contiguous = pipeline.graphics && !(pipeline.graphics->description.pipelineFlags & NativeLineExpansion) &&
                !binding.metadata && type != VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            binding.writeOffset = 0;
            if (contiguous && previousContiguous && bindings.back().descriptorType == type && bindings.back().stageFlags == stage) {
                const auto &previous = variant.storageParameters[index - 1];
                binding.writeOffset = previous.writeOffset + previous.count;
            } else {
                ++variant.writeCount;
            }
            previousContiguous = contiguous;
            bindings.push_back({index, type, binding.count, stage, nullptr});
        }
        for (const auto &[stage, counts] : stages) {
            const auto colors = stage == VK_SHADER_STAGE_FRAGMENT_BIT ? pipeline.graphics->description.colorCount : 0;
            if (counts.samplers > limits.maxPerStageDescriptorSamplers || counts.buffers > limits.maxPerStageDescriptorStorageBuffers ||
                counts.sampled > limits.maxPerStageDescriptorSampledImages || counts.storage > limits.maxPerStageDescriptorStorageImages ||
                counts.structures > accelerationLimits.maxPerStageDescriptorAccelerationStructures ||
                counts.sampled + counts.storage + counts.buffers + counts.structures + colors > limits.maxPerStageResources)
                return failure(DXGI_ERROR_UNSUPPORTED);
            total.samplers += counts.samplers;
            total.buffers += counts.buffers;
            total.sampled += counts.sampled;
            total.storage += counts.storage;
            total.structures += counts.structures;
        }
        if (total.samplers > limits.maxDescriptorSetSamplers || total.buffers > limits.maxDescriptorSetStorageBuffers ||
            total.sampled > limits.maxDescriptorSetSampledImages || total.storage > limits.maxDescriptorSetStorageImages ||
            total.structures > accelerationLimits.maxDescriptorSetAccelerationStructures)
            return failure(DXGI_ERROR_UNSUPPORTED);
        auto desc = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        variant.pushDescriptors = pipeline.graphics && maxPushDescriptors &&
            total.samplers + total.buffers + total.sampled + total.storage + total.structures <= maxPushDescriptors;
        if (variant.pushDescriptors) desc.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        desc.bindingCount = static_cast<UINT>(bindings.size());
        desc.pBindings = bindings.data();
        const auto status = createDescriptorSetLayout(device, &desc, nullptr, &variant.descriptors);
        if (status != VK_SUCCESS) return result(status);
    }
    auto layout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    const VkPushConstantRange push{pipeline.stages, 0, pipeline.pushBytes};
    if (pipeline.pushBytes) {
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &push;
    }
    if (variant.descriptors) {
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &variant.descriptors;
    }
    auto status = createPipelineLayout(device, &layout, nullptr, &variant.layout);
    if (status != VK_SUCCESS) return result(status);
    return {};
}

DeviceReply VulkanDeviceService::State::computePipeline(const ShaderSource &source,
    const std::shared_ptr<const RootSignature> &root)
{
    SpirvShader shader;
    const auto translated = translateShader(source, *root, shader, maximalReconvergence, 0, nullptr, 1, false,
                                            nullDescriptor, indexedTexelLimit());
    if (FAILED(translated)) return failure(translated);
    auto pipeline = std::make_shared<Pipeline>(*this);
    pipeline->root = root;
    auto built = buildCompute(*pipeline, shader);
    if (built.status) return built;
    DeviceReply reply{};
    reply.values[0] = allocateObjectId();
    pipelines.emplace(reply.values[0], std::move(pipeline));
    return reply;
}

DeviceReply VulkanDeviceService::State::placeSwizzled(Texture &texture, const StandardSwizzleLayout &layout,
                                                        ObjectId id, UINT64 offset)
{
    const auto found = buffers.find(id);
    if (found == buffers.end() || offset % SparsePageBytes) return failure(E_INVALIDARG);
    const auto &heap = found->second;
    if (heap->anchor || heap->completion || heap->bufferOnly || (!heap->heap && !heap->backing->storage) ||
        offset > heap->bytes || layout.bytes > heap->bytes - offset ||
        (heap->offset + offset) % physicalLimits.minStorageBufferOffsetAlignment) return failure(E_INVALIDARG);
    if (layout.rowPitch > physicalLimits.maxStorageBufferRange) return failure(DXGI_ERROR_UNSUPPORTED);
    if (!swizzleCopy) {
        auto native = std::make_shared<Pipeline>(*this);
        auto shader = swizzleCopyShader();
        const auto built = buildCompute(*native, shader);
        if (built.status) return built;
        swizzleCopy = std::move(native);
    }

    auto scratch = newBuffer(layout.rowPitch, BufferStorage::Private);
    if (scratch.status) return scratch;
    auto staging = std::move(buffers.extract(scratch.values[0]).mapped());
    auto tiled = std::make_unique<SwizzledTexture>();
    tiled->layout = layout;
    tiled->staging = std::move(staging);
    tiled->pool = std::make_shared<DescriptorPool>(*this);
    const auto count = static_cast<UINT>(layout.bytes / layout.rowPitch);
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count * 2};
    auto desc = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    desc.maxSets = count;
    desc.poolSizeCount = 1;
    desc.pPoolSizes = &size;
    auto status = createDescriptorPool(device, &desc, nullptr, &tiled->pool->pool);
    if (status != VK_SUCCESS) return result(status);
    std::vector<VkDescriptorSetLayout> layouts(count, swizzleCopy->descriptors);
    auto allocate = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    allocate.descriptorPool = tiled->pool->pool;
    allocate.descriptorSetCount = count;
    allocate.pSetLayouts = layouts.data();
    tiled->rows.resize(count);
    status = allocateDescriptorSets(device, &allocate, tiled->rows.data());
    if (status != VK_SUCCESS) return result(status);
    for (UINT i = 0; i < count; ++i) {
        const VkDescriptorBufferInfo data[] = {
            {heap->backing->native, heap->offset + offset + i * layout.rowPitch, layout.rowPitch},
            {tiled->staging->backing->native, 0, layout.rowPitch}
        };
        auto write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        write.dstSet = tiled->rows[i];
        write.descriptorCount = ARRAYSIZE(data);
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = data;
        updateDescriptorSets(device, 1, &write, 0, nullptr);
    }
    texture.heap = heap;
    texture.offset = offset;
    texture.swizzle = std::move(tiled);
    return {};
}

static bool validGroupSize(const SpirvShader &shader, const UINT *limits, UINT maximum)
{
    UINT threads = 1;
    for (UINT i = 0; i < 3; ++i) {
        const auto n = shader.groupSize[i];
        if (!n || n > limits[i] || n > maximum / threads) return false;
        threads *= n;
    }
    return true;
}

DeviceReply VulkanDeviceService::State::buildCompute(Pipeline &pipeline, SpirvShader &shader)
{
    const auto &limits = physicalLimits;
    if (waveWidth < shader.minWaveSize || waveWidth > shader.maxWaveSize) return failure(E_INVALIDARG);
    if (!supportsSubgroup(VK_SHADER_STAGE_COMPUTE_BIT, shader.subgroupOperations) ||
        !supportsShaderFeatures(shader) ||
        !validGroupSize(shader, limits.maxComputeWorkGroupSize, limits.maxComputeWorkGroupInvocations) ||
        shader.sharedMemoryBytes > limits.maxComputeSharedMemorySize) return failure(DXGI_ERROR_UNSUPPORTED);
    const auto built = buildLayout(pipeline, shader, VK_SHADER_STAGE_COMPUTE_BIT);
    if (built.status) return built;
    auto moduleInfo = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    moduleInfo.codeSize = shader.words.size() * sizeof(UINT);
    moduleInfo.pCode = shader.words.data();
    const auto status = createShaderModule(device, &moduleInfo, nullptr, &pipeline.compute);
    if (status != VK_SUCCESS) return result(status);
    pipeline.usesInlineRaytracing = shader.rayQuery;
    pipeline.fullSubgroups = computeFullSubgroups && shader.subgroupOperations && waveWidth && !(shader.groupSize[0] % waveWidth);
    const auto compiled = createCompute(pipeline, pipeline);
    if (pipeline.constants.empty()) {
        destroyShaderModule(device, pipeline.compute, nullptr);
        pipeline.compute = VK_NULL_HANDLE;
    }
    return compiled;
}

DeviceReply VulkanDeviceService::State::createCompute(const Pipeline &pipeline, PipelineInstance &variant)
{
    const auto specialization = variant.specialization();
    auto info = vkInfo<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    if (pipeline.dispatchBase) info.flags |= VK_PIPELINE_CREATE_DISPATCH_BASE_BIT;
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.pName = "main";
    info.stage.module = pipeline.compute;
    if (pipeline.fullSubgroups)
        info.stage.flags |= VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
    if (specialization.mapEntryCount) info.stage.pSpecializationInfo = &specialization;
    info.layout = variant.layout;
    const auto status = createComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &variant.native);
    if (status != VK_SUCCESS) return result(status);
    return {};
}

DeviceReply VulkanDeviceService::State::buildGraph(const StateObject &object, GraphProgram &program)
{
    const auto &nodes = program.graph.nodes;
    program.properties.resize(nodes.size());
    for (UINT i = 0; i < nodes.size(); ++i) {
        auto node = nodes[i];
        const auto &wire = node.wire;
        const auto shader = StateObject::lookup(object.exports, node.shader);
        if (!shader || shader->kind != state_object::nodeKind || !shader->library) return failure(E_INVALIDARG);
        auto &properties = program.properties[i];
        properties.ordinal = i;
        if (wire.inputRecordBytes > UINT32_MAX - 11) return failure(E_INVALIDARG);
        properties.recordBytes = (wire.inputRecordBytes + 3) & ~3u;
        if ((program.graph.wire.flags & WorkGraphProjectedRecords) && wire.inputRecordBytes) {
            if (wire.inputFlags & 0x100) {
                properties.trackingCounterOffset = properties.recordBytes;
                properties.recordBytes += 4;
            }
            properties.recordIndexOffset = properties.recordBytes;
            properties.recordBytes += 4;
        }
        UINT groups = 1;
        if (wire.launch == 1) {
            properties.dynamicGrid = !(wire.fields & WorkGraphDispatchGrid) &&
                ((wire.fields & WorkGraphMaxDispatchGrid) || wire.recordGrid.componentCount);
            if (properties.dynamicGrid && !wire.recordGrid.componentCount) return failure(E_INVALIDARG);
            const auto grid = properties.dynamicGrid ? wire.maxDispatchGrid : wire.dispatchGrid;
            for (UINT j = 0; j < 3; ++j) {
                const UINT size = grid[j] ? grid[j] : 1;
                if (size > physicalLimits.maxComputeWorkGroupCount[j] || groups > UINT32_MAX / size)
                    return failure(DXGI_ERROR_UNSUPPORTED);
                groups *= size;
                properties.grid[j] = size;
            }
        }
        const bool split = wire.launch == 1 && !node.outputs.empty() &&
            (!(wire.inputFlags & 0x100) || properties.trackingCounterOffset != UINT32_MAX);
        const auto reservation = split ? 1u : groups;
        auto &routes = program.routes.emplace_back();
        const auto routeLimit = (physicalLimits.maxStorageBufferRange / sizeof(UINT) - 9) / 4;
        for (auto &output : node.outputs) {
            const auto &desc = output.wire;
            auto maximum = desc.maxRecords;
            if (desc.fields & WorkGraphSharedRecords) {
                if (desc.sharedRecordsIndex >= node.outputs.size()) return failure(E_INVALIDARG);
                maximum = node.outputs[desc.sharedRecordsIndex].wire.maxRecords;
            }
            if (maximum > UINT32_MAX / reservation) return failure(E_INVALIDARG);
            auto &native = properties.outputs.emplace_back();
            native.maxRecords = maximum * reservation;
            native.targets = std::move(output.targets);
            output.targets.clear();
            for (const auto index : native.targets) {
                if (index >= nodes.size() || nodes[index].wire.inputRecordBytes != desc.recordBytes)
                    return failure(E_INVALIDARG);
                if (index == i) {
                    if (properties.recursive || !wire.maxRecursionDepth || native.targets.size() != 1 ||
                        wire.maxRecursionDepth > D3D12_WORK_GRAPHS_MAX_NODE_DEPTH)
                        return failure(E_INVALIDARG);
                    properties.recursive = true;
                    properties.recursionOutput = desc.outputIndex;
                    properties.recursionDepth = wire.maxRecursionDepth;
                }
                const auto element = nodes[index].wire.arrayIndex;
                if (element < desc.arrayIndex) return failure(E_INVALIDARG);
                const auto slot = element - desc.arrayIndex;
                if ((desc.arraySize && slot >= desc.arraySize) || slot >= routeLimit - routes.size())
                    return failure(E_INVALIDARG);
                if (output.targets.size() <= slot) output.targets.resize(slot + 1, UINT32_MAX);
                output.targets[slot] = index;
            }
            routes.insert(routes.end(), output.targets.begin(), output.targets.end());
        }
        auto &pipeline = program.pipelines.emplace_back(std::make_shared<Pipeline>(*this));
        pipeline->dispatchBase = split;
        auto root = std::make_shared<RootSignature>();
        if (program.globalRoots[i]) *root = *program.globalRoots[i];
        if (const auto &local = program.localRoots[i]) {
            if (local->argumentBytes > UINT32_MAX - root->argumentBytes) return failure(E_INVALIDARG);
            for (auto parameter : local->parameters) {
                parameter.firstRange += root->header.rangeCount;
                root->parameters.push_back(parameter);
            }
            for (auto argument : local->arguments) {
                argument.firstRange += root->header.rangeCount;
                argument.offset += root->argumentBytes;
                root->arguments.push_back(argument);
            }
            root->ranges.insert(root->ranges.end(), local->ranges.begin(), local->ranges.end());
            root->samplers.insert(root->samplers.end(), local->samplers.begin(), local->samplers.end());
            root->samplerFlags.insert(root->samplerFlags.end(), local->samplerFlags.begin(), local->samplerFlags.end());
            root->immutable.insert(root->immutable.end(), local->immutable.begin(), local->immutable.end());
            root->argumentBytes += local->argumentBytes;
            root->header.parameterCount += local->header.parameterCount;
            root->header.rangeCount += local->header.rangeCount;
            root->header.samplerCount += local->header.samplerCount;
        }
        pipeline->root = std::move(root);
        SpirvShader translated;
        const auto hr = translateNodeShader(shader->library->dxil, shader->entry, node, *pipeline->root,
            translated, maximalReconvergence, nullDescriptor, indexedTexelLimit());
        if (FAILED(hr)) return failure(hr);
        const auto built = buildCompute(*pipeline, translated);
        if (built.status) return built;
        std::copy_n(pipeline->groupSize.data(), 3, properties.threadgroup);
        properties.maxRecords = wire.inputMaxRecords ? wire.inputMaxRecords :
            pipeline->groupSize[0] * pipeline->groupSize[1] * pipeline->groupSize[2];
    }
    if (!program.configureBacking(program.properties)) return failure(DXGI_ERROR_UNSUPPORTED);
    const auto prefix = std::max<VkDeviceSize>(8, physicalLimits.minStorageBufferOffsetAlignment) - 8;
    const auto range = std::min<VkDeviceSize>(maximumAllocation, physicalLimits.maxStorageBufferRange);
    if (prefix >= range || program.requirements.minimum > range - prefix) return failure(DXGI_ERROR_UNSUPPORTED);
    auto &requirements = program.requirements;
    requirements.maximum = std::min<UINT64>(requirements.maximum, (range - prefix) & ~UINT64_C(7));
    if (requirements.maximum == requirements.minimum) requirements.granularity = 0;
    const auto &layout = *program.queueLayout;
    if (layout.scheduled.size() >= range / sizeof(UINT))
        return failure(DXGI_ERROR_UNSUPPORTED);
    program.queues.resize(layout.scheduled.size());
    for (UINT i = 0; i < program.queues.size(); ++i) {
        const auto source = layout.sharedQueueSource[i];
        if (source == UINT32_MAX) program.queues[i].consumers.push_back(i);
    }
    for (UINT i = 0; i < program.queues.size(); ++i) {
        const auto source = layout.sharedQueueSource[i];
        if (source != UINT32_MAX) program.queues[source].consumers.push_back(i);
        const auto &scheduled = layout.scheduled[i];
        auto &targets = program.queues[i].targets;
        for (const auto &output : program.properties[scheduled.shader].outputs)
            for (auto target : output.targets) {
                if (target == scheduled.shader) target = scheduled.next;
                if (target != UINT32_MAX) targets.push_back(target);
            }
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    }
    const auto order = [&](auto &&self, UINT index, UINT depth) -> bool {
        auto &queue = program.queues[index];
        if (depth >= D3D12_WORK_GRAPHS_MAX_NODE_DEPTH || queue.height == UINT32_MAX) return false;
        if (queue.height) return true;
        queue.height = UINT32_MAX;
        UINT height = 1;
        for (auto consumer : queue.consumers) {
            auto &targets = program.queues[consumer].targets;
            for (auto target : targets) {
                if (!self(self, target, depth + 1)) return false;
                height = std::max(height, program.queues[target].height + 1);
            }
            std::stable_sort(targets.begin(), targets.end(), [&](UINT a, UINT b) {
                return program.queues[a].height < program.queues[b].height;
            });
        }
        queue.height = height;
        return height <= D3D12_WORK_GRAPHS_MAX_NODE_DEPTH;
    };
    for (UINT i = 0; i < program.queues.size(); ++i)
        if (layout.sharedQueueSource[i] == UINT32_MAX && !order(order, i, 0)) return failure(E_INVALIDARG);
    return {};
}

DeviceReply VulkanDeviceService::State::buildRays(StateObject &object)
{
    using namespace state_object;
    std::map<UINT64, StateObject::Export> entries;
    for (auto &[name, entry] : object.exports) {
        if (!entry->dispatchable()) continue;
        if (!entry->identifier) {
            auto identifier = std::make_shared<StateShaderIdentifier>(ShaderIdentifierWire{});
            identifier->value.shader = identifier->identity;
            entry->identifier = std::move(identifier);
        }
        entries.emplace(entry->identifier->identity, entry);
    }
    if (object.type == collectionType || entries.empty()) return {};
    if (!object.pipelineConfig) return failure(E_INVALIDARG);
    const auto [depth, flags] = *object.pipelineConfig;
    if (depth > rayLimits.maxRayRecursionDepth) return failure(E_INVALIDARG);
    for (const auto &[serial, generator] : entries) {
        if (generator->kind != rayGenerationKind) continue;
        const auto signature = generator->associations.global.value_or(nullptr);
        auto &pipeline = object.programs[serial];
        for (const auto &[id, existing] : object.programs) {
            if (existing && existing->rays->indices.count(serial)) {
                pipeline = existing;
                break;
            }
        }
        if (pipeline) continue;
        pipeline = std::make_shared<Pipeline>(*this);
        pipeline->rays = std::make_unique<RayProgram>();
        pipeline->root = signature ? signature : std::make_shared<RootSignature>();
        auto &program = *pipeline->rays;
        program.flags = flags;
        program.depth = depth;
        SpirvShader layout;
        VkShaderStageFlags stages = 0;
        using LocalKey = std::pair<std::string_view, UINT>;
        using StageKey = std::tuple<VkRayTracingShaderGroupTypeKHR, UINT, LocalKey, std::string_view, std::string_view>;
        using GroupKey = std::tuple<VkRayTracingShaderGroupTypeKHR, UINT, UINT, UINT, UINT, LocalKey>;
        std::map<StageKey, UINT> sharedStages;
        std::map<GroupKey, UINT> sharedGroups;
        const auto bytes = [](const auto &data) {
            return std::string_view(reinterpret_cast<const char *>(data.data()), data.size());
        };
        for (const auto &[id, entry] : entries) {
            const auto &association = entry->associations;
            if (association.global && *association.global && !StateObject::sameRoot(signature, *association.global)) continue;
            const auto index = static_cast<UINT>(program.groups.size());
            const auto local = association.local.value_or(nullptr);
            const auto localKey = local ? LocalKey{bytes(local->cacheKey), local->samplerCapacity} : LocalKey{};
            auto group = vkInfo<VkRayTracingShaderGroupCreateInfoKHR>(VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR);
            group.generalShader = group.closestHitShader = group.anyHitShader = group.intersectionShader = VK_SHADER_UNUSED_KHR;
            const auto compile = [&](const StateObject::Export &function, UINT &slot) -> DeviceReply {
                if (!function) return {};
                if (!function->library) return failure(E_INVALIDARG);
                const StageKey key{group.type, function->kind, localKey, function->entry, bytes(function->library->dxil)};
                const auto existing = sharedStages.find(key);
                if (existing != sharedStages.end()) {
                    slot = existing->second;
                    return {};
                }
                const auto stage = function->kind == rayGenerationKind ? VK_SHADER_STAGE_RAYGEN_BIT_KHR :
                    function->kind == missKind ? VK_SHADER_STAGE_MISS_BIT_KHR :
                    function->kind == closestHitKind ? VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR :
                    function->kind == anyHitKind ? VK_SHADER_STAGE_ANY_HIT_BIT_KHR :
                    function->kind == intersectionKind ? VK_SHADER_STAGE_INTERSECTION_BIT_KHR : VK_SHADER_STAGE_CALLABLE_BIT_KHR;
                SpirvShader shader;
                const auto hr = translateRayShader(function->library->dxil, function->entry, function->kind,
                    *pipeline->root, local.get(), shader, maximalReconvergence,
                    static_cast<UINT>(layout.storageParameters.size()), nullDescriptor, indexedTexelLimit());
                if (FAILED(hr)) return failure(hr);
                if (!supportsSubgroup(stage, shader.subgroupOperations) || !supportsShaderFeatures(shader))
                    return failure(DXGI_ERROR_UNSUPPORTED);
                stages |= stage;
                bool reusable = true;
                for (auto &binding : shader.storageParameters) {
                    if (binding.local) reusable = false;
                    binding.stage = stage;
                    layout.storageParameters.push_back(binding);
                    program.bindingGroups.push_back(index);
                }
                layout.untypedRead |= shader.untypedRead;
                layout.untypedWrite |= shader.untypedWrite;
                layout.pushBytes = std::max(layout.pushBytes, shader.pushBytes);
                auto info = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
                info.codeSize = shader.words.size() * sizeof(UINT);
                info.pCode = shader.words.data();
                slot = static_cast<UINT>(program.functions.size());
                auto &native = program.functions.emplace_back(std::make_shared<RayFunction>(*this));
                native->stage = stage;
                const auto status = createShaderModule(device, &info, nullptr, &native->module);
                if (status != VK_SUCCESS) return result(status);
                if (reusable) sharedStages.emplace(key, slot);
                return {};
            };
            if (entry->kind == groupKind) {
                group.type = entry->groupType ? VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR :
                    VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
                auto built = compile(entry->closest, group.closestHitShader);
                if (!built.status) built = compile(entry->anyHit, group.anyHitShader);
                if (!built.status) built = compile(entry->intersection, group.intersectionShader);
                if (built.status) return built;
            } else {
                group.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
                const auto built = compile(entry, group.generalShader);
                if (built.status) return built;
            }
            const GroupKey key{group.type, group.generalShader, group.closestHitShader, group.anyHitShader,
                group.intersectionShader, localKey};
            const auto [position, inserted] = sharedGroups.emplace(key, index);
            program.indices.emplace(id, position->second);
            if (!inserted) continue;
            program.kinds.push_back(entry->kind);
            program.localRoots.push_back(local);
            program.groups.push_back(group);
        }
        const auto built = buildLayout(*pipeline, layout, stages);
        if (built.status) return built;
        if (!(object.configFlags & D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS)) {
            const auto linked = createRays(*pipeline, *pipeline);
            if (linked.status) return linked;
        }
    }
    return {};
}

DeviceReply VulkanDeviceService::State::createRays(const Pipeline &pipeline, PipelineInstance &variant)
{
    const auto &program = *pipeline.rays;
    auto info = vkInfo<VkRayTracingPipelineCreateInfoKHR>(VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR);
    info.layout = variant.layout;
    info.maxPipelineRayRecursionDepth = program.depth;
    if (program.flags & D3D12_RAYTRACING_PIPELINE_FLAG_SKIP_TRIANGLES)
        info.flags |= VK_PIPELINE_CREATE_RAY_TRACING_SKIP_TRIANGLES_BIT_KHR;
    if (program.flags & D3D12_RAYTRACING_PIPELINE_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
        info.flags |= VK_PIPELINE_CREATE_RAY_TRACING_SKIP_AABBS_BIT_KHR;
    const auto specialization = variant.specialization();
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    for (const auto &function : program.functions) {
        auto stage = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        stage.stage = function->stage;
        stage.module = function->module;
        stage.pName = "main";
        if (specialization.mapEntryCount) stage.pSpecializationInfo = &specialization;
        stages.push_back(stage);
    }
    info.stageCount = static_cast<UINT>(stages.size());
    info.pStages = stages.data();
    info.groupCount = static_cast<UINT>(program.groups.size());
    info.pGroups = program.groups.data();
    variant.groupHandles.resize(info.groupCount);
    VkPipeline native = VK_NULL_HANDLE;
    auto status = createRayTracingPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &info, nullptr, &native);
    if (status != VK_SUCCESS) return result(status);
    status = getRayTracingShaderGroupHandles(device, native, 0, info.groupCount,
        variant.groupHandles.size() * sizeof(ShaderIdentifierWire), variant.groupHandles.data());
    if (status != VK_SUCCESS) {
        destroyPipeline(device, native, nullptr);
        return result(status);
    }
    variant.native = native;
    return {};
}

DeviceReply VulkanDeviceService::State::graphicsPipeline(Pipeline &pipeline)
{
    auto &graphics = *pipeline.graphics;
    SpirvShader layout;
    RootSignatureLayout routed;
    const auto *signature = static_cast<const RootSignatureLayout *>(pipeline.root.get());
    if (graphics.description.pipelineFlags & NativeViewShaderRouting) {
        routed = *signature;
        routed.parameters.push_back({D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, D3D12_SHADER_VISIBILITY_ALL,
                                     0, 0, 0, viewRoutingSpace, 2, 0});
        routed.arguments.push_back({D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, routed.argumentBytes, 8});
        routed.argumentBytes += 8;
        ++routed.header.parameterCount;
        signature = &routed;
    } else if (graphics.description.pipelineFlags & NativeLineExpansion) {
        routed = *signature;
        routed.parameters.push_back({D3D12_ROOT_PARAMETER_TYPE_CBV, D3D12_SHADER_VISIBILITY_GEOMETRY,
                                     0, 0, 0, lineRasterSpace, 0, 0});
        ++routed.header.parameterCount;
        signature = &routed;
    }
    SpirvShader producer;
    VkShaderStageFlags flags = 0;
    struct Translation {
        SpirvShader shader;
        HRESULT status = S_OK;
        std::future<HRESULT> pending;
    };
    const auto prepare = [&](const ShaderSource &source, Translation &translation, bool parallel) {
        const bool link = source.stage == ShaderStage::Geometry || source.stage == ShaderStage::Fragment;
        const auto captureStage = graphics.stages.geometry ? ShaderStage::Geometry :
            graphics.stages.domain ? ShaderStage::Domain : ShaderStage::Vertex;
        const auto *output = source.stage == captureStage && graphics.feedbackSlots ? &graphics.description.streamOutput : nullptr;
        const auto &desc = graphics.description;
        const bool allowSampleReplay = source.stage == ShaderStage::Fragment && desc.sampleCount > 1 &&
            demoteToHelper && !desc.blend.alphaToCoverage && !desc.raster.forcedSamples && !graphics.feedbackSlots &&
            !(desc.pipelineFlags & NativeSampleBroadcast) && signature->argumentBytes + sizeof(UINT) <= physicalLimits.maxPushConstantsSize &&
            std::none_of(layout.storageParameters.begin(), layout.storageParameters.end(), [](const auto &binding) { return binding.writable; });
        UINT packedTargets = 0;
        if (source.stage == ShaderStage::Fragment)
            for (UINT i = 0; i < desc.colorCount; ++i)
                if (desc.colorFormats[i] == DXGI_FORMAT_R9G9B9E5_SHAREDEXP && !graphics.linearTarget(i)) packedTargets |= 1u << i;
        translation.status = translateShader(source, *signature, translation.shader, maximalReconvergence,
            0, output, rasterSampleCount(graphics.description),
            source.stage == ShaderStage::Fragment && dualSourceBlendTarget(graphics.description.blend.targets[0]),
            nullDescriptor, indexedTexelLimit(), link ? &producer : nullptr, allowSampleReplay, packedTargets,
            parallel ? &translation.pending : nullptr);
    };
    const auto compile = [&](const ShaderSource &source, VkShaderModule &module, Translation *prepared = nullptr) -> DeviceReply {
        Translation local;
        if (!prepared) {
            prepare(source, local, false);
            prepared = &local;
        }
        const auto status = prepared->pending.valid() ? prepared->pending.get() : prepared->status;
        if (FAILED(status)) return failure(status);
        auto &shader = prepared->shader;
        for (auto operand : shader.bindingOperands)
            shader.words[operand] += static_cast<UINT>(layout.storageParameters.size());
        const auto stage = source.stage == ShaderStage::Vertex ? VK_SHADER_STAGE_VERTEX_BIT :
            source.stage == ShaderStage::Geometry ? VK_SHADER_STAGE_GEOMETRY_BIT :
            source.stage == ShaderStage::Mesh ? VK_SHADER_STAGE_MESH_BIT_EXT :
            source.stage == ShaderStage::Amplification ? VK_SHADER_STAGE_TASK_BIT_EXT :
            source.stage == ShaderStage::Hull ? VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT :
            source.stage == ShaderStage::Domain ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        flags |= stage;
        if (!supportsSubgroup(stage, shader.subgroupOperations)) return failure(DXGI_ERROR_UNSUPPORTED);
        if (!supportsShaderFeatures(shader)) return failure(DXGI_ERROR_UNSUPPORTED);
        if ((shader.clipDistances && (!deviceFeatures.shaderClipDistance || shader.clipDistances > physicalLimits.maxClipDistances)) ||
            (shader.cullDistances && (!deviceFeatures.shaderCullDistance || shader.cullDistances > physicalLimits.maxCullDistances)) ||
            shader.clipDistances + shader.cullDistances > physicalLimits.maxCombinedClipAndCullDistances)
            return failure(DXGI_ERROR_UNSUPPORTED);
        graphics.readsFragmentDepth |= shader.readsFragmentDepth;
        graphics.replaySamples |= shader.replaySamples;
        if (shader.sampleRateShading) {
            if (!deviceFeatures.sampleRateShading || source.stage != ShaderStage::Fragment)
                return failure(DXGI_ERROR_UNSUPPORTED);
            graphics.sampleRateShading = true;
        }
        if (shader.multiViewport) {
            if (!deviceFeatures.multiViewport || physicalLimits.maxViewports < D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
                return failure(DXGI_ERROR_UNSUPPORTED);
            graphics.viewportCount = D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        }
        if ((shader.geometryCapability && !deviceFeatures.geometryShader) ||
            (shader.drawParameters && !shaderDrawParameters) ||
            (shader.outputLayer && !features12.shaderOutputLayer) ||
            (shader.outputViewportIndex && !features12.shaderOutputViewportIndex)) return failure(DXGI_ERROR_UNSUPPORTED);
        const bool meshStage = source.stage == ShaderStage::Mesh || source.stage == ShaderStage::Amplification;
        if (meshStage) {
            const bool task = source.stage == ShaderStage::Amplification;
            const auto &limits = meshProperties;
            const auto *size = task ? limits.maxTaskWorkGroupSize : limits.maxMeshWorkGroupSize;
            const auto maximum = task ? limits.maxTaskWorkGroupInvocations : limits.maxMeshWorkGroupInvocations;
            if (waveWidth < shader.minWaveSize || waveWidth > shader.maxWaveSize) return failure(E_INVALIDARG);
            if ((shader.computeDerivatives && !meshDerivatives) || !validGroupSize(shader, size, maximum))
                return failure(DXGI_ERROR_UNSUPPORTED);
            const auto shared = UINT64(shader.sharedMemoryBytes) + shader.payloadBytes;
            if (task) {
                if (producer.payloadBytes && producer.payloadBytes != shader.payloadBytes) return failure(E_INVALIDARG);
                if (shader.payloadBytes > limits.maxTaskPayloadSize || shader.sharedMemoryBytes > limits.maxTaskSharedMemorySize ||
                    shared > limits.maxTaskPayloadAndSharedMemorySize) return failure(DXGI_ERROR_UNSUPPORTED);
            } else {
                if (shader.payloadBytes && !graphics.stages.amplification) return failure(E_INVALIDARG);
                if (shader.sharedMemoryBytes > limits.maxMeshSharedMemorySize || shared > limits.maxMeshPayloadAndSharedMemorySize ||
                    !limits.meshOutputPerVertexGranularity || !limits.meshOutputPerPrimitiveGranularity ||
                    shader.meshVertices > limits.maxMeshOutputVertices || shader.meshPrimitives > limits.maxMeshOutputPrimitives ||
                    UINT64(shader.meshVertexComponents) + shader.meshPrimitiveComponents > limits.maxMeshOutputComponents)
                    return failure(DXGI_ERROR_UNSUPPORTED);
                const auto padded = [](UINT count, UINT granularity) {
                    return (UINT64(count) + granularity - 1) / granularity * granularity;
                };
                const auto bytes = 4 * (padded(shader.meshVertices, limits.meshOutputPerVertexGranularity) * shader.meshVertexComponents +
                    padded(shader.meshPrimitives, limits.meshOutputPerPrimitiveGranularity) * shader.meshPrimitiveComponents);
                if (bytes > limits.maxMeshOutputMemorySize || bytes + shader.payloadBytes > limits.maxMeshPayloadAndOutputMemorySize)
                    return failure(DXGI_ERROR_UNSUPPORTED);
            }
        } else if (source.stage == ShaderStage::Hull) {
            if (!shader.patchInput || !shader.patchOutput || shader.patchInput > physicalLimits.maxTessellationPatchSize ||
                shader.patchOutput > physicalLimits.maxTessellationPatchSize) return failure(DXGI_ERROR_UNSUPPORTED);
            graphics.patchInput = shader.patchInput;
            graphics.patchOutput = shader.patchOutput;
            graphics.domainType = shader.tessellationDomain;
            graphics.patchPrimitive = shader.tessellationPrimitive;
        } else if (source.stage == ShaderStage::Domain) {
            if (shader.patchInput != graphics.patchOutput || shader.tessellationDomain != graphics.domainType)
                return failure(E_INVALIDARG);
        } else if (source.stage == ShaderStage::Geometry) {
            const auto &limits = physicalLimits;
            if (shader.geometryStreamMask > 1 && (!geometryStreams ||
                (shader.geometryStreamMask >> std::min(feedbackLimits.maxTransformFeedbackStreams, 4u))))
                return failure(DXGI_ERROR_UNSUPPORTED);
            if (!shader.geometryInput || shader.geometryVertices > limits.maxGeometryOutputVertices ||
                shader.geometryInvocations > limits.maxGeometryShaderInvocations ||
                shader.geometryOutputComponents > limits.maxGeometryOutputComponents ||
                UINT64(shader.geometryOutputComponents) * shader.geometryVertices > limits.maxGeometryTotalOutputComponents)
                return failure(DXGI_ERROR_UNSUPPORTED);
            graphics.geometryInput = shader.geometryInput;
        }
        if (shader.rasterVertices) graphics.rasterVertices = shader.rasterVertices;
        const bool stores = meshStage || (source.stage == ShaderStage::Fragment ?
            deviceFeatures.fragmentStoresAndAtomics : deviceFeatures.vertexPipelineStoresAndAtomics);
        for (auto &binding : shader.storageParameters) {
            binding.stage = stage;
            if (binding.writable && !stores) return failure(DXGI_ERROR_UNSUPPORTED);
            graphics.writesStorage |= binding.writable || binding.atomic || binding.counter;
            layout.storageParameters.push_back(binding);
        }
        layout.untypedRead |= shader.untypedRead;
        layout.untypedWrite |= shader.untypedWrite;
        layout.pushBytes = std::max(layout.pushBytes, shader.pushBytes);
        auto info = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        info.codeSize = shader.words.size() * sizeof(UINT);
        info.pCode = shader.words.data();
        const auto created = result(createShaderModule(device, &info, nullptr, &module));
        if (source.stage != ShaderStage::Amplification && source.stage != ShaderStage::Fragment)
            producer = std::move(shader);
        return created;
    };
    Translation amplification, hull, domain;
    if (graphics.stages.amplification) prepare(*graphics.stages.amplification, amplification, true);
    if (graphics.stages.hull) prepare(*graphics.stages.hull, hull, true);
    if (graphics.stages.domain) prepare(*graphics.stages.domain, domain, true);
    auto reply = graphics.stages.mesh ? compile(*graphics.stages.mesh, graphics.mesh) :
        compile(*graphics.stages.vertex, graphics.vertex);
    if (!reply.status && graphics.stages.amplification)
        reply = compile(*graphics.stages.amplification, graphics.amplification, &amplification);
    if (!reply.status && graphics.stages.hull) reply = compile(*graphics.stages.hull, graphics.hull, &hull);
    if (!reply.status && graphics.stages.domain) reply = compile(*graphics.stages.domain, graphics.domain, &domain);
    if (!reply.status && graphics.stages.geometry) reply = compile(*graphics.stages.geometry, graphics.geometry);
    if (!reply.status && graphics.stages.fragment) reply = compile(*graphics.stages.fragment, graphics.fragment);
    if (reply.status) return reply;
    return buildLayout(pipeline, layout, flags);
}

DeviceReply VulkanDeviceService::State::prepareBlend(Submission &pending, ObjectId id, Draw &draw, UINT index)
{
    auto [it, inserted] = pending.blendTargets.try_emplace(id);
    auto &[attachment, first] = it->second;
    if (inserted) {
        auto packed = imageViews.at(id);
        auto &texture = *packed.texture;
        const bool volume = texture.type == VK_IMAGE_TYPE_3D;
        const UINT shape = volume ? 4 : texture.type == VK_IMAGE_TYPE_1D ? 6 : texture.samples > 1 ? 8 : 7;
        const auto type = volume ? VK_IMAGE_VIEW_TYPE_3D : shape == 6 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        packed.kind = ViewKind::UnorderedAccess;
        auto &storage = packed.native->storage;
        if (!storage) {
            const auto hr = packed.create(type, storage);
            if (FAILED(hr)) return failure(hr);
        }
        const auto [width, height] = packed.extent();
        auto linear = std::make_shared<Texture>(*this, width, height, DXGI_FORMAT_R32G32B32A32_FLOAT);
        linear->type = texture.type;
        linear->samples = texture.samples;
        linear->flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                        D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        if (volume) linear->depth = packed.sliceCount;
        else linear->layers = packed.sliceCount;
        auto hr = makeImage(*linear, nullptr);
        if (FAILED(hr)) return failure(hr);
        auto view = packed;
        view.texture = linear;
        view.firstSlice = view.firstMip = 0;
        view.format = linear->format;
        view.nativeFormat = VK_FORMAT_R32G32B32A32_SFLOAT;
        auto &views = linear->views[id];
        hr = view.create(type, views.storage);
        if (FAILED(hr)) return failure(hr);
        view.kind = ViewKind::RenderTarget;
        hr = view.create(packed.type, views.primary);
        if (FAILED(hr)) return failure(hr);
        attachment = views.primary;
        first = pending.dispatches.size();
        for (UINT store = 0; store < 2; ++store) {
            auto &program = blendPipelines[{shape, UINT(texture.samples), store}];
            if (!program) {
                auto native = std::make_shared<Pipeline>(*this);
                auto shader = rgb9e5TransferShader(shape, texture.samples, store != 0);
                const auto built = buildCompute(*native, shader);
                if (built.status) return built;
                program = std::move(native);
            }
            const auto &size = program->groupSize;
            Dispatch transfer{program, {0, (width + size[0] - 1) / size[0], (height + size[1] - 1) / size[1], packed.sliceCount, 0}};
            transfer.resolveSource = storage;
            transfer.resolveImage = views.storage;
            pending.dispatches.push_back(std::move(transfer));
        }
        pending.textures.push_back(std::move(linear));
    }
    draw.colors[index].imageView = attachment;
    draw.blendTransfers.push_back(first);
    return {};
}

DeviceReply VulkanDeviceService::State::prepareDraw(Pipeline &pipeline, PipelineInstance &variant, const RasterState &raster,
    const RenderTargets &targets, Draw &draw, Submission &pending,
    std::vector<const ImageView *> &bufferTargets)
{
    auto &graphics = *pipeline.graphics;
    const auto &d = graphics.description;
    const auto &limits = physicalLimits;
    if (d.elementCount > limits.maxVertexInputAttributes)
        return failure(E_NOTIMPL);
    UINT attachmentSamples = 0;
    const auto attach = [&](const RenderTargets::Slot *slot, UINT index, UINT format, VkRenderingAttachmentInfo &attachment) {
        attachment = vkInfo<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        if (!slot) return true;
        const auto &view = *slot->view;
        if (view.format != format) return false;
        const auto &texture = *view.texture;
        if (!view.available() || (attachmentSamples && attachmentSamples != static_cast<UINT>(texture.samples))) return false;
        attachmentSamples = static_cast<UINT>(texture.samples);
        const auto [width, height] = slot->extent;
        draw.size.width = draw.size.width ? std::min(draw.size.width, width) : width;
        draw.size.height = draw.size.height ? std::min(draw.size.height, height) : height;
        draw.layers = draw.layers ? std::min(draw.layers, view.sliceCount) : view.sliceCount;
        attachment.imageView = view.native->primary;
        attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (view.buffer) bufferTargets.push_back(&view);
        if (pending.attachments[index] != &texture || texture.staged()) {
            pending.textures.push_back(view.texture);
            pending.attachments[index] = &texture;
        }
        return true;
    };
    GraphicsState::Key key{};
    for (UINT i = 0; i < d.colorCount; ++i) {
        const auto *target = graphics.fragment && d.colorFormats[i] && targets.colors[i].view ? &targets.colors[i] : nullptr;
        if (!attach(target, i, d.colorFormats[i], draw.colors[i])) return failure(E_INVALIDARG);
        if (target || (unusedAttachments && graphics.fragment && d.colorFormats[i]))
            key.colors |= 1u << i;
        if (target && graphics.linearTarget(i)) {
            const auto prepared = prepareBlend(pending, target->id, draw, i);
            if (prepared.status) return prepared;
        }
    }
    auto &depthAccess = draw.depthAccess;
    if (targets.depth.view && (d.depthFormat || d.depth.depthEnable || d.depth.stencilEnable || d.depth.depthBounds)) {
        const auto &source = *targets.depth.view;
        depthAccess = depthStencilAccess(targets.depthAccess, source.flags);
        draw.depthFormat = d.depthFormat ? d.depthFormat : source.format;
        if (!attach(&targets.depth, ARRAYSIZE(targets.colors), draw.depthFormat, draw.depth)) return failure(E_INVALIDARG);
        if (driverId == VK_DRIVER_ID_NVIDIA_PROPRIETARY && source.firstMip &&
            source.nativeFormat == VK_FORMAT_D24_UNORM_S8_UINT && d.depth.stencilEnable && (depthAccess & RenderStencil)) {
            auto &depth = pending.depthTargets[targets.depth.id];
            if (!depth) {
                const auto size = source.extent();
                depth = std::make_shared<Texture>(*this, size.width, size.height, source.format);
                depth->type = source.texture->type;
                depth->layers = source.sliceCount;
                depth->flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
                depth->stagingSource = source.texture;
                depth->sourceMip = source.firstMip;
                depth->sourceLayer = source.firstSlice;
                auto hr = makeImage(*depth, nullptr);
                if (FAILED(hr)) return failure(hr);
                auto staged = source;
                staged.firstMip = staged.firstSlice = 0;
                staged.texture = depth;
                hr = staged.create(source.type, depth->views[targets.depth.id].primary);
                if (FAILED(hr)) return failure(hr);
            }
            draw.depth.imageView = depth->views.at(targets.depth.id).primary;
            pending.textures.push_back(depth);
        }
    }
    const auto effectiveSamples = nativeRasterSampleCount(d, attachmentSamples);
    const bool mixed = d.raster.forcedSamples > 1 && d.colorCount;
    const auto vertices = graphics.rasterVertices ? graphics.rasterVertices :
        graphics.hull ? graphics.patchPrimitive : d.topology;
    const bool center = sampleLocations && !targets.depth.view && effectiveSamples == attachmentSamples &&
        effectiveSamples <= 8 && centerLineSamples(d, vertices);
    const bool broadcast = center || (d.pipelineFlags & NativeSampleBroadcast) != 0;
    if (attachmentSamples && attachmentSamples != (mixed ? 1u : effectiveSamples)) return failure(E_INVALIDARG);
    if (!draw.size.width) draw.size = {limits.maxFramebufferWidth, limits.maxFramebufferHeight};
    for (UINT i = 0; i < graphics.viewportCount; ++i) {
        if (i >= raster.viewports.size() || i >= raster.scissors.size() ||
            !raster.viewports[i].Width || !raster.viewports[i].Height) {
            draw.viewports[i] = {0, 0, 1, 1, 0, 1};
            draw.scissors[i] = {};
            continue;
        }
        const auto &vp = raster.viewports[i];
        const auto &rect = raster.scissors[i];
        const auto y = vp.TopLeftY + vp.Height;
        if (!(vp.Width > 0 && vp.Width <= limits.maxViewportDimensions[0] &&
            std::abs(vp.Height) <= limits.maxViewportDimensions[1] && vp.TopLeftX >= limits.viewportBoundsRange[0] &&
            vp.TopLeftX + vp.Width <= limits.viewportBoundsRange[1] &&
            std::min(vp.TopLeftY, y) >= limits.viewportBoundsRange[0] &&
            std::max(vp.TopLeftY, y) <= limits.viewportBoundsRange[1] && std::isfinite(vp.MinDepth) && std::isfinite(vp.MaxDepth)))
            return failure(E_INVALIDARG);
        auto &viewport = draw.viewports[i];
        viewport = {vp.TopLeftX, y, vp.Width, -vp.Height, vp.MinDepth, vp.MaxDepth};
        if (!unrestrictedDepth && (vp.MinDepth < 0 || vp.MinDepth > 1 || vp.MaxDepth < 0 || vp.MaxDepth > 1)) {
            if (graphics.readsFragmentDepth || (draw.depth.imageView && (d.depth.depthEnable || d.depth.depthBounds)))
                return failure(DXGI_ERROR_UNSUPPORTED);
            viewport.minDepth = 0;
            viewport.maxDepth = 1;
        }
        const auto horizontal = clipScissorAxis(vp.TopLeftX, vp.Width, rect.left, rect.right, draw.size.width);
        const auto vertical = clipScissorAxis(vp.TopLeftY, vp.Height, rect.top, rect.bottom, draw.size.height);
        draw.scissors[i] = {{LONG(horizontal.start), LONG(vertical.start)}, {horizontal.size, vertical.size}};
    }
    if (d.depth.depthBounds) {
        if (!deviceFeatures.depthBounds) return failure(DXGI_ERROR_UNSUPPORTED);
        const auto bound = [](float value) { return std::isnan(value) ? 0.0f : std::clamp(value, 0.0f, 1.0f); };
        draw.minimumDepth = bound(raster.minimumDepth);
        draw.maximumDepth = bound(raster.maximumDepth);
        if (raster.minimumDepth > 1 || raster.maximumDepth < 0) {
            draw.minimumDepth = 1;
            draw.maximumDepth = 0;
        }
    }
    draw.frontStencil = raster.frontStencil;
    draw.backStencil = raster.backStencil;
    std::copy_n(raster.blend, 4, draw.blend);
    const auto resolve = [&](UINT64 address, UINT bytes, VkBuffer &native, VkDeviceSize &offset) {
        VkDescriptorBufferInfo info{};
        const auto &buffer = resolveAddress(address, bytes, info);
        if (!buffer) return false;
        native = info.buffer;
        offset = info.offset;
        pending.retainBuffer(buffer);
        return true;
    };
    for (UINT i = 0; i < ARRAYSIZE(draw.feedback); ++i) {
        if (!(graphics.feedbackSlots & (1u << i))) continue;
        const auto &view = raster.streamOutput[i];
        if (!view.address || !view.length) continue;
        if (view.length > UINT32_MAX || view.length > feedbackLimits.maxTransformFeedbackBufferSize ||
            !resolve(view.address, static_cast<UINT>(view.length), draw.feedback[i], draw.feedbackOffsets[i]) ||
            draw.feedbackOffsets[i] % 4 || !resolve(view.counterAddress, 4, draw.counters[i], draw.counterOffsets[i]) ||
            draw.counterOffsets[i] % 4) return failure(E_INVALIDARG);
        draw.feedbackSizes[i] = view.length;
        draw.feedbackCount = i + 1;
    }
    if (draw.indexedDraw) {
        const auto &view = raster.index;
        if (view.Format != DXGI_FORMAT_UNKNOWN && view.Format != DXGI_FORMAT_R16_UINT &&
            view.Format != DXGI_FORMAT_R32_UINT) return failure(E_INVALIDARG);
        const UINT bytes = view.Format == DXGI_FORMAT_R32_UINT ? 4 : 2;
        if (!view.BufferLocation || !view.SizeInBytes) {
            if (!nullIndexBuffer) {
                if (!draw.indexed.IndexCountPerInstance) return failure(E_INVALIDARG);
                draw.indexed.StartIndexLocation = 0;
                pending.zeroInputBytes = std::max(pending.zeroInputBytes, VkDeviceSize(draw.indexed.IndexCountPerInstance) * bytes);
            }
        } else if (view.BufferLocation % bytes ||
            UINT64(draw.indexed.StartIndexLocation) + draw.indexed.IndexCountPerInstance > view.SizeInBytes / bytes ||
            !resolve(view.BufferLocation, view.SizeInBytes, draw.index, draw.indexOffset)) {
            return failure(E_INVALIDARG);
        }
        draw.indexType = bytes == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        if (bytes == 2 && draw.stripCut == D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF)
            draw.stripCut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    }
    draw.coalesce = !graphics.writesStorage && !graphics.replaySamples && !graphics.feedbackSlots &&
        !draw.remappedIndices && draw.blendTransfers.empty() && !raster.sampleCount && !mixed && !broadcast;
    if (!graphics.mesh) key.topology = raster.topology;
    key.samples = effectiveSamples;
    key.remapped = draw.remappedIndices;
    key.depthFormat = draw.depthFormat;
    key.depthAccess = graphics.pipelineDepthAccess(depthAccess);
    key.broadcast = broadcast;
    if (raster.sampleCount && !broadcast) {
        if (!sampleLocations || raster.sampleCount != effectiveSamples || raster.sampleCount > 8 ||
            raster.sampleCount < 2) return failure(DXGI_ERROR_UNSUPPORTED);
        key.locations = true;
        std::memcpy(key.positions.data(), raster.samplePositions, raster.sampleCount * 2);
    }
    key.restart = draw.stripCut && draw.indexedDraw;
    key.bias = draw.depthBias || draw.slopeBias;
    if (draw.biasClamp && !deviceFeatures.depthBiasClamp) return failure(DXGI_ERROR_UNSUPPORTED);
    const bool dynamicInput = cmdSetVertexInput && !graphics.mesh;
    if (d.elementCount && graphics.attributes.empty()) {
        decltype(graphics.attributes) attributes;
        decltype(graphics.inputSlots) slots;
        attributes.reserve(d.elementCount);
        slots.reserve(d.elementCount);
        UINT indices[VertexInputSlots]{};
        for (UINT i = 0; i < d.elementCount; ++i) {
            const auto &source = d.elements[i];
            const auto slot = source.slot;
            const auto format = imageFormat(source.format);
            if (slot >= VertexInputSlots || slot >= limits.maxVertexInputBindings || !format.native ||
                source.inputRegister >= limits.maxVertexInputAttributes || source.classification > 1) return failure(E_NOTIMPL);
            VkFormatProperties properties{};
            formatProperties(physical, format.native, &properties);
            if (!(properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) return failure(DXGI_ERROR_UNSUPPORTED);
            if (!indices[slot]) {
                slots.push_back({i, 0});
                indices[slot] = static_cast<UINT>(slots.size());
            }
            auto &end = slots[indices[slot] - 1].bytes;
            const auto offset = source.offset == UINT32_MAX ? end : source.offset;
            if (offset > limits.maxVertexInputAttributeOffset) return failure(E_INVALIDARG);
            end = std::max(end, offset + format.bytes);
            attributes.push_back({VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, nullptr,
                source.inputRegister, slot, format.native, offset});
        }
        graphics.attributes = std::move(attributes);
        graphics.inputSlots = std::move(slots);
    }
    VkVertexInputBindingDescription bindings[VertexInputSlots];
    VkVertexInputBindingDivisorDescriptionKHR divisors[VertexInputSlots];
    UINT count = 0, divisorCount = 0;
    if (dynamicInput) draw.bindings.reserve(graphics.inputSlots.size());
    for (const auto &inputSlot : graphics.inputSlots) {
        const auto &source = d.elements[inputSlot.element];
        const auto slot = source.slot;
        const auto &view = raster.vertices[slot];
        const bool bound = view.BufferLocation && view.SizeInBytes;
        if (!bound) {
            draw.vertices[slot] = VK_NULL_HANDLE;
            draw.offsets[slot] = 0;
            if (!nullDescriptor) pending.zeroInputBytes = std::max<VkDeviceSize>(pending.zeroInputBytes, inputSlot.bytes);
        }
        draw.vertexMask |= 1u << slot;
        if (bound && (view.StrideInBytes > limits.maxVertexInputBindingStride ||
            !resolve(view.BufferLocation, view.SizeInBytes, draw.vertices[slot], draw.offsets[slot])))
            return failure(E_INVALIDARG);
        draw.sizes[slot] = bound ? view.SizeInBytes : 0;
        UINT stride = bound ? view.StrideInBytes : 0;
        UINT divisor = 1;
        if (source.classification && source.stepRate != 1 && stride) {
            const UINT instances = draw.indexedDraw ? draw.indexed.InstanceCount : draw.direct.InstanceCount;
            const UINT first = draw.indexedDraw ? draw.indexed.StartInstanceLocation : draw.direct.StartInstanceLocation;
            if (source.stepRate <= maxVertexDivisor && (source.stepRate || zeroVertexDivisor) &&
                (nonzeroFirstInstance || (instances && !first))) {
                divisor = source.stepRate;
            } else {
                if (!instances || (source.stepRate && instances > source.stepRate)) return failure(DXGI_ERROR_UNSUPPORTED);
                const UINT64 base = UINT64(first) * stride;
                if (base >= view.SizeInBytes) return failure(E_INVALIDARG);
                draw.offsets[slot] += base;
                draw.sizes[slot] -= base;
                stride = 0;
            }
        }
        const auto rate = source.classification ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
        if (dynamicInput) {
            draw.bindings.push_back({VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, nullptr,
                slot, stride, rate, divisor});
        } else {
            if (divisor != 1) divisors[divisorCount++] = {slot, divisor};
            key.strides[slot] = stride;
            bindings[count++] = {slot, stride, rate};
        }
    }
    const auto entry = variant.draws.try_emplace(key).first;
    auto &compiled = entry->second;
    if (!compiled.compilation && compiled.native) {
        draw.native = compiled.native;
        return {};
    }
    if (!compiled.compilation && &variant == &pipeline && (dynamicInput || graphics.mesh) && !key.remapped)
        scheduleDrawPipeline(pipeline, entry->first, compiled);
    if (compiled.compilation) {
        pending.compiling.emplace_back(&compiled, &draw);
        return {};
    }
    VkVertexInputAttributeDescription attributes[VertexInputElements];
    if (!dynamicInput) {
        for (UINT i = 0; i < d.elementCount; ++i) {
            const auto &a = graphics.attributes[i];
            attributes[i] = {a.location, a.binding, a.format, a.offset};
        }
    }
    auto input = vkInfo<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    input.vertexAttributeDescriptionCount = d.elementCount;
    input.pVertexAttributeDescriptions = attributes;
    input.vertexBindingDescriptionCount = count;
    input.pVertexBindingDescriptions = bindings;
    auto rates = vkInfo<VkPipelineVertexInputDivisorStateCreateInfoKHR>(
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR);
    if (divisorCount) {
        rates.vertexBindingDivisorCount = divisorCount;
        rates.pVertexBindingDivisors = divisors;
        input.pNext = &rates;
    }
    auto built = createDrawPipeline(graphics, variant, key, dynamicInput || graphics.mesh ? nullptr : &input, compiled.native);
    if (built.status) {
        variant.draws.erase(entry);
        return built;
    }
    draw.native = compiled.native;
    return {};
}

void VulkanDeviceService::State::prepareInitialPipeline(Pipeline &pipeline)
{
    auto &graphics = *pipeline.graphics;
    const auto &d = graphics.description;
    if (!cmdSetVertexInput || !pipeline.constants.empty() || d.topology != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE ||
        graphics.mesh || graphics.hull || graphics.geometry || d.streamOutput.count || d.raster.forcedSamples ||
        d.sampleCount != 1 || (d.pipelineFlags & (NativeSampleBroadcast | NativeForcedRasterCoverage))) return;
    GraphicsState::Key key{};
    key.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    key.samples = d.sampleCount;
    key.depthFormat = d.depthFormat;
    if (!key.depthFormat && (d.depth.depthEnable || d.depth.stencilEnable || d.depth.depthBounds))
        key.depthFormat = lastDepthFormat;
    if (key.depthFormat) {
        if (d.depth.stencilEnable && !(imageFormat(key.depthFormat).aspects & VK_IMAGE_ASPECT_STENCIL_BIT)) return;
        if (d.depth.depthBounds && !deviceFeatures.depthBounds) return;
        VkFormatProperties properties{};
        formatProperties(physical, imageFormat(key.depthFormat).native, &properties);
        if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) return;
        key.depthAccess = graphics.pipelineDepthAccess(RenderDepth | RenderStencil);
    }
    key.bias = rasterDepthBias(d) || d.raster.slopeBias;
    if (graphics.fragment) {
        for (UINT i = 0; i < d.colorCount; ++i) {
            if (!d.colorFormats[i]) continue;
            const auto format = graphics.colorFormat(i);
            if (!format) return;
            VkFormatProperties properties{};
            formatProperties(physical, format, &properties);
            const auto features = properties.optimalTilingFeatures;
            if (!(features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return;
            if ((graphics.linearTarget(i) || d.blend.targets[d.blend.independent ? i : 0].enabled) &&
                !(features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) return;
            key.colors |= 1u << i;
        }
    }
    auto &entry = *pipeline.draws.try_emplace(key).first;
    scheduleDrawPipeline(pipeline, entry.first, entry.second);
}

void VulkanDeviceService::State::scheduleDrawPipeline(Pipeline &pipeline, const GraphicsState::Key &key, DrawPipeline &draw)
{
    auto &pool = (adapterState ? *adapterState : *this).compilerPool;
    if (!pool) {
        pool = CreateThreadpool(nullptr);
        if (!pool) return;
        SetThreadpoolThreadMaximum(pool, 3);
    }
    const auto compile = [](PTP_CALLBACK_INSTANCE, void *context, PTP_WORK) {
        auto &entry = *static_cast<DrawPipeline *>(context);
        const auto &source = *entry.pipeline;
        entry.status = source.owner.createDrawPipeline(*source.graphics, source, *entry.key, nullptr, entry.native).status;
    };
    TP_CALLBACK_ENVIRON environment;
    InitializeThreadpoolEnvironment(&environment);
    SetThreadpoolCallbackPool(&environment, pool);
    draw.compilation = CreateThreadpoolWork(compile, &draw, &environment);
    DestroyThreadpoolEnvironment(&environment);
    if (draw.compilation) {
        draw.pipeline = &pipeline;
        draw.key = &key;
        draw.status = 0;
        SubmitThreadpoolWork(draw.compilation);
    }
}

DeviceReply VulkanDeviceService::State::createDrawPipeline(const GraphicsState &graphics, const PipelineInstance &variant,
    const GraphicsState::Key &key, const VkPipelineVertexInputStateCreateInfo *input, VkPipeline &native)
{
    const auto &d = graphics.description;
    const bool dynamicInput = cmdSetVertexInput && !graphics.mesh;
    const bool mixed = d.raster.forcedSamples > 1 && d.colorCount;
    const auto effectiveSamples = key.samples;
    const auto depthAccess = key.depthAccess;
    VkFormat formats[8]{};
    for (UINT i = 0; i < d.colorCount; ++i)
        if (key.colors & (1u << i)) formats[i] = graphics.colorFormat(i);
    auto assembly = vkInfo<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    UINT primitive = D3D_PRIMITIVE_UNDEFINED;
    bool strip = false;
    auto tessellation = vkInfo<VkPipelineTessellationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO);
    if (graphics.hull) {
        if (static_cast<UINT>(key.topology) != D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + graphics.patchInput - 1)
            return failure(E_INVALIDARG);
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
        tessellation.patchControlPoints = graphics.patchInput;
        primitive = graphics.patchPrimitive;
    } else if (!graphics.mesh) switch (key.topology) {
    case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: primitive = D3D_PRIMITIVE_POINT; assembly.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
        primitive = D3D_PRIMITIVE_LINE;
        strip = key.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
        assembly.topology = strip ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        break;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
        primitive = D3D_PRIMITIVE_TRIANGLE;
        strip = key.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        assembly.topology = strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        break;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLEFAN:
        primitive = D3D_PRIMITIVE_TRIANGLE;
        strip = true;
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        break;
    case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
        primitive = D3D_PRIMITIVE_LINE_ADJ;
        strip = key.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ;
        assembly.topology = strip ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY : VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
        break;
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
        primitive = D3D_PRIMITIVE_TRIANGLE_ADJ;
        strip = key.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
        assembly.topology = strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
        break;
    default: return failure(E_NOTIMPL);
    }
    if (graphics.geometry ? primitive != graphics.geometryInput : primitive >= D3D_PRIMITIVE_LINE_ADJ)
        return failure(E_INVALIDARG);
    assembly.primitiveRestartEnable = strip && key.restart;
    auto viewport = vkInfo<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    viewport.viewportCount = viewport.scissorCount = graphics.viewportCount;
    auto state = vkInfo<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    if ((!d.raster.depthClip && !deviceFeatures.depthClamp) ||
        (d.raster.fillMode == D3D12_FILL_MODE_WIREFRAME && !deviceFeatures.fillModeNonSolid)) return failure(E_NOTIMPL);
    state.rasterizerDiscardEnable = d.streamOutput.count && d.streamOutput.rasterizedStream == D3D12_SO_NO_RASTERIZED_STREAM;
    auto stream = vkInfo<VkPipelineRasterizationStateStreamCreateInfoEXT>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT);
    if (d.streamOutput.count && !state.rasterizerDiscardEnable && d.streamOutput.rasterizedStream) {
        stream.rasterizationStream = d.streamOutput.rasterizedStream;
        state.pNext = &stream;
    }
    auto clip = vkInfo<VkPipelineRasterizationDepthClipStateCreateInfoEXT>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT);
    if (separateDepthClip) {
        clip.depthClipEnable = d.raster.depthClip;
        clip.pNext = state.pNext;
        state.pNext = &clip;
    }
    auto lines = vkInfo<VkPipelineRasterizationLineStateCreateInfoEXT>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT);
    if (smoothLines && !(d.pipelineFlags & NativeLineExpansion) && d.raster.antialiasedLine && !d.raster.multisample &&
        !d.blend.alphaToCoverage && !graphics.sampleRateShading) {
        lines.lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT;
        lines.pNext = state.pNext;
        state.pNext = &lines;
    }
    state.depthClampEnable = separateDepthClip || !d.raster.depthClip;
    state.polygonMode = d.raster.fillMode == D3D12_FILL_MODE_WIREFRAME ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    state.cullMode = d.raster.cullMode == D3D12_CULL_MODE_FRONT ? VK_CULL_MODE_FRONT_BIT :
        d.raster.cullMode == D3D12_CULL_MODE_BACK ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    state.frontFace = d.raster.frontCCW ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    state.depthBiasEnable = key.bias;
    state.lineWidth = 1;
    auto samples = vkInfo<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    samples.rasterizationSamples = static_cast<VkSampleCountFlagBits>(effectiveSamples);
    auto locations = vkInfo<VkPipelineSampleLocationsStateCreateInfoEXT>(
        VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT);
    VkSampleLocationEXT positions[16]{};
    if (key.locations || key.broadcast) {
        if (effectiveSamples > ARRAYSIZE(positions)) return failure(E_INVALIDARG);
        for (UINT i = 0; i < effectiveSamples; ++i) {
            const int x = key.broadcast ? 0 : key.positions[2 * i];
            const int y = key.broadcast ? 0 : key.positions[2 * i + 1];
            if (x < -8 || x > 7 || y < -8 || y > 7) return failure(E_INVALIDARG);
            positions[i] = {(x + 8) / 16.0f, (y + 8) / 16.0f};
        }
        locations.sampleLocationsEnable = VK_TRUE;
        locations.sampleLocationsInfo = vkInfo<VkSampleLocationsInfoEXT>(VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT);
        locations.sampleLocationsInfo.sampleLocationsPerPixel = samples.rasterizationSamples;
        locations.sampleLocationsInfo.sampleLocationGridSize = {1, 1};
        locations.sampleLocationsInfo.sampleLocationsCount = effectiveSamples;
        locations.sampleLocationsInfo.pSampleLocations = positions;
        samples.pNext = &locations;
    }
    samples.sampleShadingEnable = graphics.sampleRateShading;
    samples.minSampleShading = graphics.sampleRateShading ? 1.0f : 0.0f;
    const VkSampleMask mask = mixed ? (d.sampleMask & 1 ? UINT32_MAX : 0u) : d.sampleMask;
    samples.pSampleMask = d.colorCount || key.depthFormat ? &mask : nullptr;
    samples.alphaToCoverageEnable = d.blend.alphaToCoverage != 0;
    auto depth = vkInfo<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    if (d.depth.depthEnable && (depthAccess & RenderDepth)) {
        if (!d.depth.depthFunc || d.depth.depthFunc > 8) return failure(E_INVALIDARG);
        depth.depthTestEnable = true;
        depth.depthWriteEnable = d.depth.depthWrite && !(depthAccess & RenderReadOnlyDepth);
        depth.depthCompareOp = static_cast<VkCompareOp>(d.depth.depthFunc - 1);
    }
    depth.depthBoundsTestEnable = d.depth.depthBounds && (depthAccess & RenderDepth);
    if (d.depth.stencilEnable && (depthAccess & RenderStencil)) {
        if (!(imageFormat(key.depthFormat).aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ||
            !validStencilMask(d.depth.readMask) || !validStencilMask(d.depth.writeMask)) return failure(E_INVALIDARG);
        const auto face = [](const StencilFaceWire &wire, VkStencilOpState &out, bool enabled, UINT8 read, UINT8 write) {
            out.compareOp = VK_COMPARE_OP_ALWAYS;
            if (!enabled) return true;
            if (!wire.fail || wire.fail > 8 || !wire.depthFail || wire.depthFail > 8 ||
                !wire.pass || wire.pass > 8 || !wire.comparison || wire.comparison > 8) return false;
            out.failOp = static_cast<VkStencilOp>(wire.fail - 1);
            out.depthFailOp = static_cast<VkStencilOp>(wire.depthFail - 1);
            out.passOp = static_cast<VkStencilOp>(wire.pass - 1);
            out.compareOp = static_cast<VkCompareOp>(wire.comparison - 1);
            out.compareMask = read;
            out.writeMask = write;
            return true;
        };
        if (!face(d.depth.front, depth.front, d.depth.frontEnable != 0, UINT8(d.depth.readMask), UINT8(d.depth.writeMask)) ||
            !face(d.depth.back, depth.back, d.depth.backEnable != 0, backStencilMask(d.depth.readMask), backStencilMask(d.depth.writeMask)))
            return failure(E_INVALIDARG);
        if (depthAccess & RenderReadOnlyStencil) depth.front.writeMask = depth.back.writeMask = 0;
        depth.stencilTestEnable = VK_TRUE;
    }
    auto blend = vkInfo<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    VkPipelineColorBlendAttachmentState targetsBlend[8]{};
    blend.attachmentCount = d.colorCount;
    blend.pAttachments = targetsBlend;
    if (d.blend.independent && !deviceFeatures.independentBlend) return failure(E_NOTIMPL);
    const auto factor = [](UINT value, VkBlendFactor &out) {
        switch (value) {
        case D3D12_BLEND_ZERO: out = VK_BLEND_FACTOR_ZERO; break;
        case D3D12_BLEND_ONE: out = VK_BLEND_FACTOR_ONE; break;
        case D3D12_BLEND_SRC_COLOR: out = VK_BLEND_FACTOR_SRC_COLOR; break;
        case D3D12_BLEND_INV_SRC_COLOR: out = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; break;
        case D3D12_BLEND_SRC_ALPHA: out = VK_BLEND_FACTOR_SRC_ALPHA; break;
        case D3D12_BLEND_INV_SRC_ALPHA: out = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; break;
        case D3D12_BLEND_DEST_ALPHA: out = VK_BLEND_FACTOR_DST_ALPHA; break;
        case D3D12_BLEND_INV_DEST_ALPHA: out = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; break;
        case D3D12_BLEND_DEST_COLOR: out = VK_BLEND_FACTOR_DST_COLOR; break;
        case D3D12_BLEND_INV_DEST_COLOR: out = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; break;
        case D3D12_BLEND_SRC_ALPHA_SAT: out = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE; break;
        case D3D12_BLEND_SRC1_COLOR: out = VK_BLEND_FACTOR_SRC1_COLOR; break;
        case D3D12_BLEND_INV_SRC1_COLOR: out = VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR; break;
        case D3D12_BLEND_SRC1_ALPHA: out = VK_BLEND_FACTOR_SRC1_ALPHA; break;
        case D3D12_BLEND_INV_SRC1_ALPHA: out = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; break;
        case D3D12_BLEND_BLEND_FACTOR: out = VK_BLEND_FACTOR_CONSTANT_COLOR; break;
        case D3D12_BLEND_INV_BLEND_FACTOR: out = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; break;
        case D3D12_BLEND_ALPHA_FACTOR: out = VK_BLEND_FACTOR_CONSTANT_ALPHA; break;
        case D3D12_BLEND_INV_ALPHA_FACTOR: out = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; break;
        default: return false;
        }
        return true;
    };
    for (UINT i = 0; i < d.colorCount; ++i) {
        const auto &source = d.blend.targets[d.blend.independent ? i : 0];
        auto &dest = targetsBlend[i];
        if (source.logicEnabled) {
            constexpr VkLogicOp operations[] = {
                VK_LOGIC_OP_CLEAR, VK_LOGIC_OP_SET, VK_LOGIC_OP_COPY, VK_LOGIC_OP_COPY_INVERTED,
                VK_LOGIC_OP_NO_OP, VK_LOGIC_OP_INVERT, VK_LOGIC_OP_AND, VK_LOGIC_OP_NAND,
                VK_LOGIC_OP_OR, VK_LOGIC_OP_NOR, VK_LOGIC_OP_XOR, VK_LOGIC_OP_EQUIVALENT,
                VK_LOGIC_OP_AND_REVERSE, VK_LOGIC_OP_AND_INVERTED, VK_LOGIC_OP_OR_REVERSE, VK_LOGIC_OP_OR_INVERTED
            };
            if (!deviceFeatures.logicOp) return failure(DXGI_ERROR_UNSUPPORTED);
            if (source.enabled || d.blend.independent || source.logicOp >= ARRAYSIZE(operations))
                return failure(E_INVALIDARG);
            blend.logicOpEnable = VK_TRUE;
            blend.logicOp = operations[source.logicOp];
        }
        dest.colorWriteMask = source.writeMask & 15;
        if (d.colorFormats[i] == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
            dest.colorWriteMask = source.writeMask & 7 ? (graphics.linearTarget(i) ? 15u : 1u) : 0u;
            if (graphics.linearTarget(i)) {
                dest.blendEnable = VK_TRUE;
                dest.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            }
        }
        if (!source.enabled) continue;
        dest.blendEnable = true;
        if (!factor(source.src, dest.srcColorBlendFactor) || !factor(source.dst, dest.dstColorBlendFactor) ||
            !factor(source.srcAlpha, dest.srcAlphaBlendFactor) || !factor(source.dstAlpha, dest.dstAlphaBlendFactor) ||
            !source.operation || source.operation > 5 || !source.alphaOperation || source.alphaOperation > 5)
            return failure(E_NOTIMPL);
        dest.colorBlendOp = static_cast<VkBlendOp>(source.operation - 1);
        dest.alphaBlendOp = static_cast<VkBlendOp>(source.alphaOperation - 1);
        if (graphics.linearTarget(i)) {
            const auto opaque = [](VkBlendFactor input) {
                if (input == VK_BLEND_FACTOR_DST_ALPHA) return VK_BLEND_FACTOR_ONE;
                if (input == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA || input == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE)
                    return VK_BLEND_FACTOR_ZERO;
                return input;
            };
            dest.srcColorBlendFactor = opaque(dest.srcColorBlendFactor);
            dest.dstColorBlendFactor = opaque(dest.dstColorBlendFactor);
            dest.srcAlphaBlendFactor = dest.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            dest.alphaBlendOp = VK_BLEND_OP_ADD;
        }
    }
    const VkDynamicState states[] = {VK_DYNAMIC_STATE_VERTEX_INPUT_EXT, VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_DEPTH_BOUNDS};
    auto dynamic = vkInfo<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dynamic.dynamicStateCount = ARRAYSIZE(states) - !depth.depthBoundsTestEnable - !dynamicInput;
    dynamic.pDynamicStates = states + !dynamicInput;
    auto rendering = vkInfo<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    rendering.colorAttachmentCount = d.colorCount;
    rendering.pColorAttachmentFormats = formats;
    auto counts = vkInfo<VkAttachmentSampleCountInfoNV>(VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_NV);
    VkSampleCountFlagBits colorSamples[ARRAYSIZE(formats)]{};
    if (mixed) {
        std::fill_n(colorSamples, d.colorCount, VK_SAMPLE_COUNT_1_BIT);
        counts.colorAttachmentCount = d.colorCount;
        counts.pColorAttachmentSamples = colorSamples;
        counts.depthStencilAttachmentSamples = samples.rasterizationSamples;
        rendering.pNext = &counts;
    }
    if (key.depthFormat) rendering.depthAttachmentFormat = imageFormat(key.depthFormat).native;
    if (imageFormat(key.depthFormat).aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
        rendering.stencilAttachmentFormat = rendering.depthAttachmentFormat;
    VkPipelineShaderStageCreateInfo stages[5]{};
    auto specialization = variant.specialization();
    std::vector<VkSpecializationMapEntry> remappedConstants;
    std::vector<UINT> remappedValues;
    if (key.remapped) {
        remappedConstants = variant.constants;
        remappedValues = variant.counts;
        remappedConstants.push_back({StripCutBiasSpecId, static_cast<UINT>(specialization.dataSize), sizeof(UINT)});
        remappedValues.push_back(StripCutBias);
        specialization = {static_cast<UINT>(remappedConstants.size()), remappedConstants.data(),
                          remappedValues.size() * sizeof(UINT), remappedValues.data()};
    }
    UINT stageCount = 0;
    const auto addStage = [&](VkShaderStageFlagBits stage, VkShaderModule module) {
        if (!module) return;
        auto &entry = stages[stageCount++];
        entry.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        entry.stage = stage;
        entry.module = module;
        entry.pName = "main";
        if (specialization.mapEntryCount) entry.pSpecializationInfo = &specialization;
    };
    addStage(VK_SHADER_STAGE_VERTEX_BIT, graphics.vertex);
    addStage(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, graphics.hull);
    addStage(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, graphics.domain);
    addStage(VK_SHADER_STAGE_GEOMETRY_BIT, graphics.geometry);
    addStage(VK_SHADER_STAGE_TASK_BIT_EXT, graphics.amplification);
    addStage(VK_SHADER_STAGE_MESH_BIT_EXT, graphics.mesh);
    addStage(VK_SHADER_STAGE_FRAGMENT_BIT, graphics.fragment);
    auto info = vkInfo<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    info.pNext = &rendering;
    info.stageCount = stageCount;
    info.pStages = stages;
    info.pVertexInputState = input;
    info.pInputAssemblyState = graphics.mesh ? nullptr : &assembly;
    if (graphics.hull) info.pTessellationState = &tessellation;
    info.pViewportState = &viewport;
    info.pRasterizationState = &state;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &depth;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = variant.layout;
    return result(createGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &native));
}

void VulkanDeviceService::State::encodeDraw(VkCommandBuffer commands, const Dispatch &dispatch, VkBuffer zeroInput,
                                             const Draw *previous, bool end)
{
    const auto &draw = *dispatch.draw;
    const auto &d = dispatch.pipeline->graphics->description;
    if (!previous) {
        auto rendering = vkInfo<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        rendering.renderArea.extent = draw.size;
        rendering.layerCount = std::max(1u, draw.layers);
        rendering.colorAttachmentCount = d.colorCount;
        rendering.pColorAttachments = draw.colors;
        if (draw.depth.imageView) {
            rendering.pDepthAttachment = &draw.depth;
            if (imageFormat(draw.depthFormat).aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
                rendering.pStencilAttachment = &draw.depth;
        }
        cmdBeginRenderingKHR(commands, &rendering);
    }
    const auto viewportCount = dispatch.pipeline->graphics->viewportCount;
    if (previous && previous->native != draw.native) previous = nullptr;
    if (!previous || std::memcmp(previous->viewports, draw.viewports, viewportCount * sizeof(VkViewport)))
        cmdSetViewport(commands, 0, viewportCount, draw.viewports);
    if (!previous || std::memcmp(previous->scissors, draw.scissors, viewportCount * sizeof(VkRect2D)))
        cmdSetScissor(commands, 0, viewportCount, draw.scissors);
    if (!previous || std::memcmp(previous->blend, draw.blend, sizeof(draw.blend)))
        cmdSetBlendConstants(commands, draw.blend);
    const bool setBias = !previous || previous->depthBias != draw.depthBias || previous->biasClamp != draw.biasClamp ||
        previous->slopeBias != draw.slopeBias;
    if (setBias && cmdSetDepthBias2) {
        auto representation = vkInfo<VkDepthBiasRepresentationInfoEXT>(VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT);
        representation.depthBiasExact = exactDepthBias;
        representation.depthBiasRepresentation = unormDepthBias &&
            (draw.depthFormat == DXGI_FORMAT_D16_UNORM || draw.depthFormat == DXGI_FORMAT_D24_UNORM_S8_UINT) ?
            VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT :
            VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORMAT_EXT;
        auto bias = vkInfo<VkDepthBiasInfoEXT>(VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT);
        bias.pNext = &representation;
        bias.depthBiasConstantFactor = draw.depthBias;
        bias.depthBiasClamp = draw.biasClamp;
        bias.depthBiasSlopeFactor = draw.slopeBias;
        cmdSetDepthBias2(commands, &bias);
    } else if (setBias) {
        cmdSetDepthBias(commands, draw.depthBias, draw.biasClamp, draw.slopeBias);
    }
    if (d.depth.depthBounds && draw.depth.imageView) cmdSetDepthBounds(commands, draw.minimumDepth, draw.maximumDepth);
    if (!previous || previous->frontStencil != draw.frontStencil)
        cmdSetStencilReference(commands, VK_STENCIL_FACE_FRONT_BIT, draw.frontStencil);
    if (!previous || previous->backStencil != draw.backStencil)
        cmdSetStencilReference(commands, VK_STENCIL_FACE_BACK_BIT, draw.backStencil);
    if (cmdSetVertexInput && !d.mesh && (!previous || previous->bindings.size() != draw.bindings.size() ||
        !std::equal(draw.bindings.begin(), draw.bindings.end(), previous->bindings.begin(), [](const auto &a, const auto &b) {
            return a.binding == b.binding && a.stride == b.stride && a.inputRate == b.inputRate && a.divisor == b.divisor;
        }))) {
        const auto &attributes = dispatch.pipeline->graphics->attributes;
        cmdSetVertexInput(commands, static_cast<UINT>(draw.bindings.size()), draw.bindings.data(),
                          static_cast<UINT>(attributes.size()), attributes.data());
    }
    for (UINT i = 0; i < VertexInputSlots; ++i) {
        if (!(draw.vertexMask & (1u << i))) continue;
        if (previous && (previous->vertexMask & (1u << i)) && draw.vertices[i] == previous->vertices[i] &&
            draw.offsets[i] == previous->offsets[i] && draw.sizes[i] == previous->sizes[i]) continue;
        const auto vertex = draw.vertices[i] || nullDescriptor ? draw.vertices[i] : zeroInput;
        if (cmdBindVertexBuffers2 && draw.sizes[i])
            cmdBindVertexBuffers2(commands, i, 1, &vertex, &draw.offsets[i], &draw.sizes[i], nullptr);
        else
            cmdBindVertexBuffers(commands, i, 1, &vertex, &draw.offsets[i]);
    }
    if (draw.feedbackCount) {
        for (UINT i = 0; i < draw.feedbackCount; ++i)
            if (draw.feedback[i]) bindFeedback(commands, i, 1, &draw.feedback[i], &draw.feedbackOffsets[i], &draw.feedbackSizes[i]);
        beginFeedback(commands, 0, draw.feedbackCount, draw.counters, draw.counterOffsets);
    }
    if (draw.indexedDraw && (!previous || !previous->indexedDraw || previous->index != draw.index ||
        previous->indexOffset != draw.indexOffset || previous->indexType != draw.indexType))
        cmdBindIndexBuffer(commands, draw.index || nullIndexBuffer ? draw.index : zeroInput, draw.indexOffset, draw.indexType);
    const auto &input = dispatch.indirect;
    if (input.byteCount) {
        drawIndirectByteCount(commands, 1, 0, input.arguments, input.offset, static_cast<UINT>(input.countOffset), input.stride);
    } else if (input.arguments) {
        if (input.count) {
            const auto drawCommands = d.mesh ? cmdDrawMeshTasksIndirectCount :
                draw.indexedDraw ? cmdDrawIndexedIndirectCount : cmdDrawIndirectCount;
            drawCommands(commands, input.arguments, input.offset, input.count, input.countOffset, input.maximum, input.stride);
        } else {
            const auto drawCommands = d.mesh ? cmdDrawMeshTasksIndirect : draw.indexedDraw ? cmdDrawIndexedIndirect : cmdDrawIndirect;
            drawCommands(commands, input.arguments, input.offset, input.maximum, input.stride);
        }
    } else if (d.mesh) {
        const auto &group = dispatch.dimensions;
        cmdDrawMeshTasks(commands, group.first, group.second, group.third);
    } else if (draw.indexedDraw) {
        const auto &args = draw.indexed;
        cmdDrawIndexed(commands, args.IndexCountPerInstance, args.InstanceCount, args.StartIndexLocation,
            args.BaseVertexLocation, args.StartInstanceLocation);
    } else {
        const auto &args = draw.direct;
        cmdDraw(commands, args.VertexCountPerInstance, args.InstanceCount, args.StartVertexLocation,
            args.StartInstanceLocation);
    }
    if (draw.feedbackCount) endFeedback(commands, 0, draw.feedbackCount, draw.counters, draw.counterOffsets);
    if (end) cmdEndRenderingKHR(commands);
}

bool VulkanDeviceService::State::Dispatch::sameBindings(const Dispatch &other) const
{
    if (pipeline != other.pipeline || heaps != other.heaps || arguments.size() != other.arguments.size() ||
        staged != other.staged || compact.size() != other.compact.size())
        return false;
    for (std::size_t i = 0; i < compact.size(); ++i)
        if (compact[i].range != other.compact[i].range || compact[i].count != other.compact[i].count) return false;
    for (const auto &binding : pipeline->storageParameters) {
        if (binding.metadata || binding.parameter == UINT32_MAX || binding.parameter == DirectHeapParameter) continue;
        if (binding.parameter >= pipeline->root->arguments.size()) return false;
        const auto offset = pipeline->root->arguments[binding.parameter].offset;
        if (offset > arguments.size() || sizeof(UINT64) > arguments.size() - offset ||
            std::memcmp(other.arguments.data() + offset, arguments.data() + offset, sizeof(UINT64))) return false;
    }
    return true;
}

HRESULT VulkanDeviceService::State::Dispatch::descriptorSource(const StorageBinding &binding, UINT64 &baseAddress, UINT64 &firstSlot) const
{
    const bool direct = binding.parameter == DirectHeapParameter;
    if (direct) {
        if (binding.tableOffset == UINT32_MAX) return E_INVALIDARG;
    } else {
        if (binding.parameter >= pipeline->root->arguments.size()) return E_INVALIDARG;
        const auto &argument = pipeline->root->arguments[binding.parameter];
        if (argument.offset > arguments.size() || sizeof(UINT64) > arguments.size() - argument.offset)
            return E_INVALIDARG;
        std::memcpy(&baseAddress, arguments.data() + argument.offset, sizeof(baseAddress));
    }
    if (binding.tableOffset != UINT32_MAX) {
        const auto &heap = descriptorHeap(binding);
        if (!heap || !heap->available()) return E_INVALIDARG;
        const auto base = heap->backing->address + heap->offset;
        const auto offset = direct ? 0 : descriptorTableOffset(base, heap->descriptorCount, baseAddress);
        firstSlot = offset == UINT64_MAX ? heap->descriptorCount : offset / sizeof(BufferDescriptor) + binding.tableOffset;
    }
    return S_OK;
}

HRESULT VulkanDeviceService::State::compactDescriptors(Submission &submission, const StorageBinding &binding,
    const std::byte *source, UINT end, UINT64 slot, CompactRange &range)
{
    if (!nullDescriptor) return DXGI_ERROR_UNSUPPORTED;
    auto &entries = range.entries;
    if (slot >= range.first) return S_OK;
    if (entries.empty()) {
        entries.emplace_back();
        range.first = end;
        range.end = range.first;
    }
    const auto first = static_cast<UINT>(slot);
    while (range.words.empty() && range.end > first) {
        UINT64 address;
        std::memcpy(&address, source + (range.end - 1) * sizeof(BufferDescriptor), sizeof(address));
        if (address) break;
        --range.end;
    }
    const auto words = UINT64(range.end - first) * 3;
    if (words * sizeof(UINT) > maximumAllocation ||
        words * sizeof(UINT) > physicalLimits.maxStorageBufferRange) return E_OUTOFMEMORY;
    const auto previous = std::min(range.first, range.end);
    range.first = first;
    if (range.words.empty()) range.words.reserve(range.end - first);
    for (UINT i = previous; i > first;) {
        --i;
        auto &offsets = range.words.emplace_back();
        DescriptorEntry entry{};
        std::memcpy(entry.record.data(), source + i * sizeof(BufferDescriptor), sizeof(BufferDescriptor));
        if (!entry.record[0]) continue;
        std::shared_ptr<Buffer> selected;
        if (binding.kind == StorageBinding::Kind::Sampler) {
            if (!samplerIds.count(entry.record[0])) continue;
        } else if (binding.kind == StorageBinding::Kind::AccelerationStructure) {
            if (entry.record[1] || entry.record[2] || !structureAt(submission, entry.record[0], VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR))
                continue;
        } else if (binding.kind == StorageBinding::Kind::Image) {
            const auto view = imageViews.find(entry.record[0]);
            const auto kind = binding.writable ? ViewKind::UnorderedAccess : ViewKind::ShaderResource;
            if (view == imageViews.end() || view->second.kind != kind || view->second.resource != entry.record[1] ||
                (binding.comparison && !view->second.supportsComparison() && !view->second.comparisonFormat()))
                continue;
            if (binding.writable && binding.component == 9 && view->second.format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP)
                offsets[0] = TexelConversion;
        } else {
            const BufferDescriptor descriptor{entry.record[0], entry.record[1], entry.record[2]};
            const auto [address, length] = descriptor.range(binding);
            if (!address || !length) continue;
            selected = resolveAddress(address, length, entry.buffer);
            if (!selected) continue;
            entry.format = binding.component ? descriptor.texelFormat(binding) : 0;
            const auto flags = descriptor.texelFlags(binding);
            const auto format = imageFormat(entry.format);
            if (binding.component && (!format.bytes || format.block > 1 || entry.format == DXGI_FORMAT_R32_TYPELESS))
                continue;
            const UINT unit = binding.component ? format.bytes : binding.elementBytes;
            if (length % unit || entry.buffer.offset % unit) continue;
            const UINT64 maximum = binding.component ? UINT64(physicalLimits.maxTexelBufferElements) * unit :
                physicalLimits.maxStorageBufferRange;
            const auto align = binding.component ? texelAlignment(unit) :
                physicalLimits.minStorageBufferOffsetAlignment;
            auto base = entry.buffer.offset / maximum * maximum;
            if (entry.buffer.offset - base > maximum - std::min(maximum, length)) base = entry.buffer.offset;
            base -= base % align;
            if (base % unit) base -= base % (align * unit);
            const auto prefix = entry.buffer.offset - base;
            if (prefix % unit || (prefix + length) / unit > UINT32_MAX) return DXGI_ERROR_UNSUPPORTED;
            offsets[0] = flags;
            offsets[1] = static_cast<UINT>(prefix / unit);
            offsets[2] = static_cast<UINT>(length / unit);
            if (prefix + length > maximum) {
                if (!binding.component || binding.sparseProbe || !indexedTexelLimit() || maximum % align)
                    return DXGI_ERROR_UNSUPPORTED;
                offsets[0] |= static_cast<UINT>(entries.size());
                for (UINT64 offset = 0; offset < prefix + length; offset += maximum) {
                    entry.buffer.offset = base + offset;
                    entry.buffer.range = std::min(maximum, prefix + length - offset);
                    entries.push_back(entry);
                    range.slots.push_back(i);
                }
                submission.buffers.push_back(std::move(selected));
                continue;
            }
            entry.buffer.offset = base;
            entry.buffer.range = std::min<UINT64>(maximum, selected->backing->bytes - base);
            entry.buffer.range -= entry.buffer.range % unit;
            entry.record = {selected->backing->address, base, entry.format};
        }
        const auto [position, inserted] = range.indices.try_emplace(entry.record, static_cast<UINT>(entries.size()));
        if (inserted) {
            entries.push_back(entry);
            range.slots.push_back(i);
            if (selected) submission.buffers.push_back(std::move(selected));
        }
        offsets[0] |= position->second;
    }
    return S_OK;
}

DeviceReply VulkanDeviceService::State::specializeDispatch(Submission &submission, Dispatch &dispatch)
{
    auto &pipeline = *dispatch.pipeline;
    if (pipeline.constants.empty()) return {};
    dispatch.compact.reserve(pipeline.constants.size());
    std::vector<UINT> counts;
    counts.reserve(pipeline.constants.size());
    for (const auto &entry : pipeline.constants) {
        const auto &binding = pipeline.storageParameters[entry.constantID];
        UINT64 base = 0, slot = 0;
        const auto &heap = dispatch.descriptorHeap(binding);
        std::vector<BufferDescriptor> local;
        const std::byte *source = nullptr;
        CompactRange *selected = nullptr;
        UINT end = 0;
        if (binding.local) {
            if (!dispatch.rays || !binding.localRange) return failure(E_INVALIDARG);
            const auto group = pipeline.rays->bindingGroups[entry.constantID];
            const auto &signature = pipeline.rays->localRoots[group];
            const auto &records = dispatch.rays->records[group];
            if (!signature || binding.parameter >= signature->arguments.size() ||
                records.size() > binding.logicalCount / binding.localRange) return failure(E_INVALIDARG);
            const auto &arg = signature->arguments[binding.parameter];
            if (arg.bytes != sizeof(UINT64)) return failure(E_INVALIDARG);
            end = static_cast<UINT>(records.size()) * binding.localRange;
            local.resize(end);
            for (std::size_t row = 0; row < records.size(); ++row) {
                auto *destination = local.data() + row * binding.localRange;
                std::memcpy(&base, records[row] + arg.offset, sizeof(base));
                if (!base) continue;
                if (binding.tableOffset != UINT32_MAX) {
                    if (!heap || !heap->available()) return failure(E_INVALIDARG);
                    const auto offset = descriptorTableOffset(heap->backing->address + heap->offset, heap->descriptorCount, base);
                    if (offset == UINT64_MAX) return failure(E_INVALIDARG);
                    const auto first = offset / sizeof(BufferDescriptor) + binding.tableOffset;
                    if (first >= heap->descriptorCount) continue;
                    const auto count = std::min<UINT64>(binding.localRange, heap->descriptorCount - first);
                    std::memcpy(destination, heap->backing->storage + heap->offset + first * sizeof(BufferDescriptor),
                                count * sizeof(BufferDescriptor));
                } else if (binding.kind == StorageBinding::Kind::AccelerationStructure) {
                    destination->address = base;
                } else {
                    VkDescriptorBufferInfo info{};
                    if (!resolveAddress(base, 0, info)) return failure(E_INVALIDARG);
                    *destination = {base, binding.elementBytes, info.range - info.range % binding.elementBytes};
                }
            }
            source = reinterpret_cast<const std::byte *>(local.data());
            selected = &dispatch.rays->ranges[entry.constantID];
        } else {
            const auto status = dispatch.descriptorSource(binding, base, slot);
            if (FAILED(status) || !heap) return failure(E_INVALIDARG);
            slot = std::min<UINT64>(slot, heap->descriptorCount);
            end = static_cast<UINT>(std::min<UINT64>(heap->descriptorCount, slot + binding.logicalCount));
            selected = &submission.compactRanges[{heap.get(), end, binding.logicalCount, binding.kind, binding.writable,
                binding.counter, binding.component, binding.elementBytes, binding.atomic, binding.comparison, binding.sparseProbe}];
            source = heap->backing->storage + heap->offset;
        }
        auto &range = *selected;
        const auto hr = compactDescriptors(submission, binding, source, end, slot, range);
        if (FAILED(hr)) return failure(hr);
        const auto first = static_cast<UINT>(slot);
        dispatch.compact.push_back({&range, range.end > first ? range.end - first : 0});
        const auto last = std::upper_bound(range.slots.begin(), range.slots.end(), first, std::greater<UINT>());
        counts.push_back(static_cast<UINT>(last - range.slots.begin()) + 1);
    }
    if (counts == pipeline.counts) return {};
    if (!pipeline.specialized || pipeline.specialized->counts != counts) {
        auto variant = std::make_shared<PipelineInstance>(*this);
        variant->storageParameters = pipeline.storageParameters;
        for (std::size_t i = 0; i < counts.size(); ++i)
            variant->storageParameters[pipeline.constants[i].constantID].count = counts[i];
        auto built = createLayout(pipeline, *variant);
        if (!built.status && pipeline.compute) built = createCompute(pipeline, *variant);
        if (built.status) return built;
        pipeline.specialized = std::move(variant);
    }
    dispatch.specialized = pipeline.specialized;
    return {};
}

DeviceReply VulkanDeviceService::State::prepareDispatches(Batch &batch)
{
    auto &submission = batch.pending;
    auto &offsets = batch.offsets;
    auto &[sizes, sets, layouts, setWrites, pushes, bufferInfos, imageInfos, texelViews, structures, structureInfos] = batch.updates;
    std::size_t writeCount = 0, pushCount = 0, headerWords = 0, structureWrites = 0, tableCount = 0;
    std::size_t bufferCount = 0, structureCount = 0, imageCount = 0, texelCount = 0;
    sets.reserve(submission.dispatches.size());
    layouts.reserve(submission.dispatches.size());
    std::unordered_map<Texture *, std::shared_ptr<Texture>> comparisonImages;
    std::map<std::tuple<const PipelineInstance *, VkImageView, VkImageView, VkFormat, VkBuffer, VkDeviceSize, VkDeviceSize>,
             const Dispatch *> resolveSets;
    std::unordered_map<const PipelineInstance *, const Dispatch *> previousSets;
    for (auto &dispatch : submission.dispatches) {
        const auto &pipeline = dispatch.instance();
        if (pipeline.storageParameters.empty()) continue;
        const Dispatch *reuse = nullptr;
        if (dispatch.resolveSource) {
            const auto &buffer = dispatch.resolveBuffer;
            const auto key = std::make_tuple(&pipeline, dispatch.resolveSource, dispatch.resolveImage, dispatch.resolveTarget.native,
                                             buffer.buffer, buffer.offset, buffer.range);
            const auto [it, inserted] = resolveSets.emplace(key, &dispatch);
            if (!inserted) reuse = it->second;
        } else if (!dispatch.metaBuffers && !dispatch.rays && !dispatch.graph && submission.dispatches.size() > 1) {
            auto &previous = previousSets[&pipeline];
            if (previous && (dispatch.pipeline == queryReduction || dispatch.pipeline->transform != WordTransform::Count ||
                             dispatch.sameBindings(*previous)))
                reuse = previous;
            else previous = &dispatch;
        }
        sets.emplace_back(&dispatch, reuse);
        if (reuse) {
            dispatch.compact.clear();
            continue;
        }
        if (pipeline.writeCount > UINT32_MAX - writeCount) return failure(E_OUTOFMEMORY);
        writeCount += pipeline.writeCount;
        if (pipeline.headerWords > maximumAllocation / sizeof(UINT) - headerWords) return failure(E_OUTOFMEMORY);
        headerWords += pipeline.headerWords;
        tableCount += pipeline.tableCount;
        structureWrites += pipeline.structureWrites;
        for (const auto &size : pipeline.descriptorSizes) {
            if (!pipeline.pushDescriptors && !addDescriptors(sizes, size.type, size.descriptorCount)) return failure(E_OUTOFMEMORY);
            switch (size.type) {
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: bufferCount += size.descriptorCount; break;
            case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: structureCount += size.descriptorCount; break;
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: texelCount += size.descriptorCount; break;
            default: imageCount += size.descriptorCount; break;
            }
        }
        if (pipeline.pushDescriptors) pushCount += pipeline.writeCount;
        else layouts.push_back(pipeline.descriptors);
    }
    if (sets.empty()) return {};
    if (layouts.size() > UINT32_MAX) return failure(E_OUTOFMEMORY);
    submission.descriptorPool = std::make_unique<DescriptorPool>(*this);
    struct OffsetTable {
        VkWriteDescriptorSet *write;
        VkDescriptorBufferInfo data;
        std::size_t start, words;
        std::vector<std::pair<UINT, CompactSlice>> slices;
        RayDispatch *rays = nullptr;
        UINT launchOffset = 0;
    };
    std::vector<OffsetTable> tables;
    std::vector<UINT> headers;
    if (headerWords) {
        headers.reserve(headerWords);
        tables.reserve(tableCount);
    }
    const auto addTable = [&](VkWriteDescriptorSet *write, std::size_t words) -> UINT * {
        const auto start = headers.size();
        if (!words || words > maximumAllocation / sizeof(UINT) - start) return nullptr;
        tables.push_back({write, {}, start, words, {}});
        headers.resize(start + words);
        return headers.data() + start;
    };
    setWrites.reserve(writeCount - pushCount);
    pushes.reserve(pushCount);
    structureInfos.reserve(structureWrites);
    bufferInfos.reserve(bufferCount);
    structures.reserve(structureCount);
    imageInfos.reserve(imageCount);
    texelViews.reserve(texelCount);
    struct RecentView {
        ObjectId id;
        ImageView *view;
        UINT sampledShape;
        VkImageView sampled;
    };
    std::array<RecentView, 256> recentViews{};
    std::array<std::pair<const Sampler *, VkSampler>, 64> recentSamplers{};
    const Sampler *fallbackSamplers[2]{};
    std::unordered_map<const Sampler *, VkSampler> leased;
    const auto nativeSampler = [&](const Sampler *entry, VkSampler &handle) -> HRESULT {
        auto &cached = recentSamplers[entry->id % recentSamplers.size()];
        if (cached.first == entry) {
            handle = cached.second;
            return S_OK;
        }
        auto [it, inserted] = leased.try_emplace(entry);
        if (inserted) {
            auto &lease = submission.samplerLeases.emplace_back();
            const auto hr = leaseSampler(*entry, lease);
            if (FAILED(hr)) return hr;
            it->second = lease->native;
        }
        handle = it->second;
        cached = {entry, handle};
        return S_OK;
    };
    const auto alignment = std::max<VkDeviceSize>(sizeof(UINT), physicalLimits.minStorageBufferOffsetAlignment);
    for (const auto &[work, reuse] : sets) {
        auto &dispatch = *work;
        const auto &pipeline = dispatch.instance();
        if (reuse) {
            if (!dispatch.resolveSource) dispatch.staged = reuse->staged;
            dispatch.pushOffset = reuse->pushOffset;
            continue;
        }
        auto &writes = pipeline.pushDescriptors ? pushes : setWrites;
        if (pipeline.pushDescriptors) dispatch.pushOffset = static_cast<UINT>(pushes.size());
        std::size_t compactIndex = 0;
        auto compact = std::move(dispatch.compact);
        UINT offsetCount = 0;
        UINT *header = nullptr;
        VkWriteDescriptorSet *rasterWrite = nullptr, *graphWrite = nullptr;
        for (UINT index = 0; index < pipeline.storageParameters.size(); ++index) {
            const auto &binding = pipeline.storageParameters[index];
            if (!binding.writeOffset) {
                auto &first = writes.emplace_back(vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET));
                first.dstBinding = index;
                first.descriptorType = bindingType(binding);
            }
            auto &write = writes.back();
            write.descriptorCount = binding.writeOffset + binding.count;
            if (!pipeline.staticSamplers.empty() && pipeline.staticSamplers[index]) {
                auto &image = imageInfos.emplace_back();
                const auto hr = nativeSampler(pipeline.staticSamplers[index], image.sampler);
                if (FAILED(hr)) return failure(hr);
                write.pImageInfo = &image - binding.writeOffset;
                continue;
            }
            if (dispatch.graph && (binding.parameter == GraphControlParameter || binding.parameter == GraphBackingParameter ||
                binding.parameter == GraphCounterParameter)) {
                auto &graph = *dispatch.graph;
                if (binding.parameter == GraphControlParameter) {
                    if (graph.control.empty() || graph.control.size() > physicalLimits.maxStorageBufferRange / sizeof(UINT))
                        return failure(E_INVALIDARG);
                    graphWrite = &write;
                } else {
                    const auto &info = binding.parameter == GraphBackingParameter ? graph.backing : graph.counters;
                    if (!info.buffer) return failure(E_INVALIDARG);
                    write.pBufferInfo = &info;
                }
                continue;
            }
            if (binding.metadata) {
                offsetCount = binding.offsetBinding;
                header = addTable(&write, offsetCount);
                if (!header) return failure(E_OUTOFMEMORY);
                if (binding.rayLaunchOffset != UINT32_MAX) {
                    const auto offset = binding.rayLaunchOffset;
                    if (!dispatch.rays || offset > offsetCount || offsetCount - offset < 6) return failure(E_INVALIDARG);
                    const auto &group = dispatch.dimensions;
                    const std::array<UINT, 3> dimensions{group.first, group.second, group.third};
                    auto &table = tables.back();
                    std::copy(dimensions.begin(), dimensions.end(), header + offset + 3);
                    if (dispatch.rays->tile != dimensions) {
                        table.rays = dispatch.rays.get();
                        table.launchOffset = offset;
                    }
                }
                continue;
            }
            if (dispatch.resolveSource) {
                const auto source = dispatch.resolveImage && binding.parameter ? dispatch.resolveImage : dispatch.resolveSource;
                if (binding.kind == StorageBinding::Kind::Image) {
                    imageInfos.push_back({VK_NULL_HANDLE, source, VK_IMAGE_LAYOUT_GENERAL});
                    write.pImageInfo = &imageInfos.back();
                } else {
                    auto view = vkInfo<VkBufferViewCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO);
                    view.format = dispatch.resolveTarget.native;
                    if (dispatch.resolveBuffer.buffer) {
                        view.buffer = dispatch.resolveBuffer.buffer;
                        view.offset = dispatch.resolveBuffer.offset;
                        view.range = dispatch.resolveBuffer.range;
                    } else {
                        const auto &scratch = *submission.computeScratch;
                        view.buffer = scratch.backing->native;
                        view.offset = scratch.offset;
                        const auto unit = dispatch.resolveTarget.bytes;
                        view.range = std::min<VkDeviceSize>(scratch.bytes / unit, physicalLimits.maxTexelBufferElements) * unit;
                    }
                    const auto status = submission.descriptorPool->bindView(view, write);
                    if (status != VK_SUCCESS) return result(status);
                }
                continue;
            }
            if (dispatch.pipeline == queryReduction || dispatch.pipeline->transform != WordTransform::Count) {
                const auto &scratch = *submission.computeScratch;
                bufferInfos.push_back({scratch.backing->native, scratch.offset, scratch.bytes});
                write.pBufferInfo = &bufferInfos.back();
                continue;
            }
            if (dispatch.draw && binding.parameter == dispatch.pipeline->root->arguments.size()) {
                if (!(dispatch.pipeline->graphics->description.pipelineFlags & NativeLineExpansion) ||
                    binding.stage != VK_SHADER_STAGE_GEOMETRY_BIT || binding.tableOffset != UINT32_MAX ||
                    binding.writable || binding.count != 1 || binding.elementBytes != sizeof(UINT) ||
                    binding.offsetBinding >= offsetCount || offsetCount - binding.offsetBinding < 2 || rasterWrite)
                    return failure(E_INVALIDARG);
                header[binding.offsetBinding + 1] = rasterViewportCount * 4;
                rasterWrite = &write;
                continue;
            }
            UINT64 baseAddress = 0, firstSlot = 0;
            const auto &selectedHeap = dispatch.descriptorHeap(binding);
            const DescriptorEntry *entries = nullptr;
            if (dispatch.metaBuffers) {
                if (binding.kind != StorageBinding::Kind::Buffer || binding.component || binding.metadataRegister != UINT32_MAX ||
                    binding.logicalCount || binding.tableOffset >= dispatch.metaBuffers->size() ||
                    binding.count > dispatch.metaBuffers->size() - binding.tableOffset ||
                    binding.writable != (binding.tableOffset != 0)) return failure(E_INVALIDARG);
            } else if (binding.logicalCount) {
                if (compactIndex >= compact.size() || binding.offsetBinding >= offsetCount ||
                    offsetCount - binding.offsetBinding < 2) return failure(E_INVALIDARG);
                const auto &slice = compact[compactIndex++];
                if (slice.range->entries.size() < binding.count || slice.count > slice.range->words.size())
                    return failure(E_INVALIDARG);
                if (slice.count) tables.back().slices.emplace_back(binding.offsetBinding, slice);
                entries = slice.range->entries.data();
            } else {
                const auto source = dispatch.descriptorSource(binding, baseAddress, firstSlot);
                if (FAILED(source)) return failure(source);
            }
            for (UINT element = 0; element < binding.count; ++element) {
                const auto append = [&](auto &array, const auto &value) {
                    array.push_back(value);
                    return &array.back() - element - binding.writeOffset;
                };
                UINT64 address = baseAddress;
                if (binding.kind == StorageBinding::Kind::AccelerationStructure) {
                    if (entries || binding.tableOffset != UINT32_MAX) {
                        std::array<UINT64, 3> record{};
                        if (entries) record = entries[element].record;
                        else if (firstSlot + element < selectedHeap->descriptorCount)
                            std::memcpy(record.data(), selectedHeap->backing->storage + selectedHeap->offset +
                                        (firstSlot + element) * sizeof(record), sizeof(record));
                        address = record[1] || record[2] ? 0 : record[0];
                    }
                    const auto target = structureAt(submission, address, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
                    if (!target && !nullDescriptor) return failure(E_INVALIDARG);
                    structures.push_back(target ? target->native : VK_NULL_HANDLE);
                    continue;
                }
                UINT64 length = dispatch.pipeline == atomicCopy ? sizeof(UINT) : 0;
                UINT viewFormat = 0;
                VkDescriptorBufferInfo bufferInfo{};
                if (dispatch.metaBuffers) {
                    bufferInfo = (*dispatch.metaBuffers)[binding.tableOffset + element];
                } else if (binding.metadataRegister != UINT32_MAX) {
                    const auto &heap = *selectedHeap;
                    if (!heap.descriptorMetadataStride || firstSlot >= heap.descriptorCount) return failure(E_INVALIDARG);
                    bufferInfo.buffer = heap.backing->native;
                    bufferInfo.offset = heap.offset + descriptorRecordBytes * heap.descriptorCount + firstSlot * heap.descriptorMetadataStride;
                    bufferInfo.range = (heap.descriptorCount - firstSlot) * heap.descriptorMetadataStride;
                    submission.retainBuffer(selectedHeap);
                } else if (binding.tableOffset != UINT32_MAX) {
                    const auto slot = firstSlot + element;
                    std::array<UINT64, 3> record{};
                    if (binding.logicalCount) record = entries[element].record;
                    else if (slot < selectedHeap->descriptorCount)
                        std::memcpy(record.data(), selectedHeap->backing->storage + selectedHeap->offset + slot * sizeof(record), sizeof(record));
                    if (binding.kind != StorageBinding::Kind::Buffer) {
                        VkDescriptorImageInfo image{};
                        if (binding.kind == StorageBinding::Kind::Sampler) {
                            const Sampler *entry = nullptr;
                            if (record[0]) {
                                entry = recentSamplers[record[0] % recentSamplers.size()].first;
                                if (!entry || entry->id != record[0]) {
                                    const auto it = samplerIds.find(record[0]);
                                    if (it == samplerIds.end()) return failure(E_INVALIDARG);
                                    entry = it->second;
                                }
                                if (binding.comparison && !entry->info.compareEnable) {
                                    if (binding.count == 1) return failure(E_INVALIDARG);
                                    entry = nullptr;
                                }
                            }
                            if (!entry) entry = fallbackSamplers[binding.comparison];
                            if (!entry) {
                                const auto hr = linearSampler(binding.comparison, entry);
                                if (FAILED(hr)) return failure(hr);
                                fallbackSamplers[binding.comparison] = entry;
                            }
                            const auto hr = nativeSampler(entry, image.sampler);
                            if (FAILED(hr)) return failure(hr);
                        } else {
                            auto &cached = recentViews[record[0] % recentViews.size()];
                            if (cached.id != record[0] || !cached.view) {
                                const auto view = imageViews.find(record[0]);
                                if (view == imageViews.end()) {
                                    if (binding.count == 1 && (record[0] || record[1] || record[2])) return failure(E_INVALIDARG);
                                    if (!nullDescriptor) return failure(DXGI_ERROR_UNSUPPORTED);
                                    image.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                                    write.pImageInfo = append(imageInfos, image);
                                    continue;
                                }
                                cached = {record[0], &view->second, 0, VK_NULL_HANDLE};
                                submission.textures.push_back(view->second.texture);
                            }
                            auto &resource = *cached.view;
                            const auto kind = binding.writable ? ViewKind::UnorderedAccess : ViewKind::ShaderResource;
                            if (resource.kind != kind || resource.resource != record[1]) return failure(E_INVALIDARG);
                            const bool sampled = !binding.writable && !binding.comparison && !binding.atomic;
                            if (sampled && cached.sampled && cached.sampledShape == binding.shape) {
                                image.imageView = cached.sampled;
                                image.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                                write.pImageInfo = append(imageInfos, image);
                                continue;
                            }
                            const auto &texture = resource.texture;
                            if (!binding.logicalCount && binding.writable && resource.format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
                                if (binding.component != 9 || binding.offsetBinding >= offsetCount || element >= offsetCount - binding.offsetBinding)
                                    return failure(E_INVALIDARG);
                                header[binding.offsetBinding + element] = TexelConversion;
                            }
                            constexpr VkImageViewType types[] = {
                                VK_IMAGE_VIEW_TYPE_MAX_ENUM, VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_2D,
                                VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D, VK_IMAGE_VIEW_TYPE_CUBE,
                                VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY};
                            const bool multisampled = binding.shape == 3 || binding.shape == 8;
                            if (!resource.available() || !binding.shape || binding.shape >= ARRAYSIZE(types) ||
                                multisampled != (texture->samples != VK_SAMPLE_COUNT_1_BIT))
                                return failure(E_INVALIDARG);
                            auto format = resource.nativeFormat;
                            UINT variant = 0;
                            if (binding.atomic) {
                                if (binding.elementBytes == 8) {
                                    if (!imageInt64Atomics || (texture->sparse && !sparseImageInt64Atomics))
                                        return failure(DXGI_ERROR_UNSUPPORTED);
                                    if (format != VK_FORMAT_R32G32_UINT || texture->imported) return failure(E_INVALIDARG);
                                    format = binding.component == 4 ? VK_FORMAT_R64_SINT : VK_FORMAT_R64_UINT;
                                    variant = binding.component == 4 ? 6u : 4u;
                                } else if (binding.component == 9) {
                                    if (resource.format != DXGI_FORMAT_R32_FLOAT) return failure(E_INVALIDARG);
                                    format = VK_FORMAT_R32_UINT;
                                    variant = 2;
                                } else if (format != VK_FORMAT_R32_UINT && format != VK_FORMAT_R32_SINT)
                                    return failure(E_INVALIDARG);
                                VkFormatProperties properties{};
                                formatProperties(physical, format, &properties);
                                if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT))
                                    return failure(DXGI_ERROR_UNSUPPORTED);
                            }
                            const auto type = types[binding.shape];
                            auto *views = resource.native;
                            const auto *viewTexture = &texture;
                            if (resource.type != type) {
                                if (!((resource.type == VK_IMAGE_VIEW_TYPE_1D && type == VK_IMAGE_VIEW_TYPE_1D_ARRAY) ||
                                      (resource.type == VK_IMAGE_VIEW_TYPE_2D && type == VK_IMAGE_VIEW_TYPE_2D_ARRAY) ||
                                      (resource.type == VK_IMAGE_VIEW_TYPE_1D_ARRAY && type == VK_IMAGE_VIEW_TYPE_1D) ||
                                      (resource.type == VK_IMAGE_VIEW_TYPE_2D_ARRAY && type == VK_IMAGE_VIEW_TYPE_2D) ||
                                      (resource.type == VK_IMAGE_VIEW_TYPE_CUBE && type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)))
                                    return failure(E_INVALIDARG);
                            }
                            dispatch.stage(texture.get(), binding.writable);
                            if (binding.comparison && (resource.comparison || !resource.supportsComparison())) {
                                const auto depthFormat = resource.comparisonFormat();
                                if (!depthFormat || binding.writable) return failure(DXGI_ERROR_UNSUPPORTED);
                                const auto [entry, inserted] = comparisonImages.try_emplace(texture.get(), resource.comparison);
                                auto &depth = entry->second;
                                if (!depth) {
                                    depth = std::make_shared<Texture>(*this, texture->width, texture->height, depthFormat);
                                    depth->type = texture->type;
                                    depth->levels = texture->levels;
                                    depth->layers = texture->layers;
                                    depth->flags = 0;
                                    depth->stagingSource = texture;
                                    const auto hr = makeImage(*depth, nullptr);
                                    if (FAILED(hr)) return failure(hr);
                                }
                                if (inserted) submission.textures.push_back(depth);
                                resource.comparison = depth;
                                views = &depth->views[record[0]];
                                viewTexture = &depth;
                                format = imageFormat(depthFormat, true).native;
                                dispatch.stage(depth.get(), false);
                            }
                            if (resource.type != type) variant |= 1;
                            auto &selectedView = variant ? views->variants[variant - 1] : views->primary;
                            if (!selectedView) {
                                auto description = resource;
                                description.texture = *viewTexture;
                                description.nativeFormat = format;
                                const auto hr = description.create(type, selectedView);
                                if (FAILED(hr)) return failure(hr);
                            }
                            if (sampled && !texture->staged()) {
                                cached.sampledShape = binding.shape;
                                cached.sampled = selectedView;
                            }
                            image.imageView = selectedView;
                            image.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                        }
                        write.pImageInfo = append(imageInfos, image);
                        continue;
                    }
                    const BufferDescriptor descriptor{record[0], record[1], record[2]};
                    std::tie(address, length) = descriptor.range(binding);
                    viewFormat = descriptor.texelFormat(binding);
                    if (!binding.logicalCount && descriptor.texelFlags(binding)) {
                        if (binding.offsetBinding >= offsetCount || element >= offsetCount - binding.offsetBinding)
                            return failure(E_INVALIDARG);
                        header[binding.offsetBinding + element] = descriptor.texelFlags(binding);
                    }
                    if (address && !length && binding.count == 1) return failure(E_INVALIDARG);
                }
                if (binding.logicalCount) {
                    bufferInfo = entries[element].buffer;
                    viewFormat = entries[element].format;
                    length = bufferInfo.range;
                } else if (!bufferInfo.buffer && address && (length || binding.tableOffset == UINT32_MAX)) {
                    const auto &buffer = resolveAddress(address, length, bufferInfo);
                    if (buffer) submission.retainBuffer(buffer);
                }
                if (!bufferInfo.buffer) {
                    if (address && binding.count == 1 && (binding.tableOffset != UINT32_MAX || binding.writable))
                        return failure(E_INVALIDARG);
                    if (!nullDescriptor) return failure(DXGI_ERROR_UNSUPPORTED);
                    bufferInfo.range = VK_WHOLE_SIZE;
                    if (binding.component) write.pTexelBufferView = append(texelViews, VkBufferView{});
                    else write.pBufferInfo = append(bufferInfos, bufferInfo);
                    continue;
                }
                if (!binding.component || (binding.sparseProbe && !binding.logicalCount)) {
                    if (binding.sparseProbe && binding.tableOffset == UINT32_MAX)
                        viewFormat = BufferDescriptor{}.texelFormat(binding);
                    if (!binding.component && !binding.logicalCount && binding.offsetBinding != UINT32_MAX) {
                        const UINT64 lengthSlot = UINT64(binding.offsetBinding) + binding.count + element;
                        if (lengthSlot >= offsetCount || bufferInfo.range / binding.elementBytes > UINT32_MAX)
                            return failure(E_INVALIDARG);
                        header[lengthSlot] = static_cast<UINT>(bufferInfo.range / binding.elementBytes);
                    }
                    const auto prefix = bufferInfo.offset % (binding.sparseProbe ? texelAlignment(binding.elementBytes) : alignment);
                    if (prefix) {
                        if (prefix % binding.elementBytes || binding.offsetBinding >= offsetCount ||
                            element >= offsetCount - binding.offsetBinding) return failure(E_INVALIDARG);
                        header[binding.offsetBinding + element] = static_cast<UINT>(prefix / binding.elementBytes);
                        bufferInfo.offset -= prefix;
                        bufferInfo.range += prefix;
                    }
                }
                if (binding.component) {
                    if (binding.atomic && binding.component == 9) {
                        if (viewFormat != DXGI_FORMAT_R32_FLOAT) return failure(E_INVALIDARG);
                        viewFormat = DXGI_FORMAT_R32_UINT;
                    }
                    length = bufferInfo.range;
                    const auto format = imageFormat(viewFormat);
                    const auto familyInfo = formatFamily(viewFormat);
                    if (!format.native || format.aspects != VK_IMAGE_ASPECT_COLOR_BIT ||
                        (familyInfo.parent == viewFormat && familyInfo.first != viewFormat) ||
                        bufferInfo.offset % texelAlignment(format.bytes) ||
                        length % format.bytes || length / format.bytes > physicalLimits.maxTexelBufferElements)
                        return failure(E_INVALIDARG);
                    VkFormatProperties properties{};
                    formatProperties(physical, format.native, &properties);
                    const auto required = binding.writable ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT :
                        VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
                    if (!(properties.bufferFeatures & required)) return failure(DXGI_ERROR_UNSUPPORTED);
                    if (binding.atomic && ((format.native != VK_FORMAT_R32_UINT && format.native != VK_FORMAT_R32_SINT) ||
                        !(properties.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_ATOMIC_BIT)))
                        return failure(DXGI_ERROR_UNSUPPORTED);
                    auto view = vkInfo<VkBufferViewCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO);
                    view.buffer = bufferInfo.buffer;
                    view.offset = bufferInfo.offset;
                    view.range = length;
                    view.format = format.native;
                    const auto status = submission.descriptorPool->bindView(view, write);
                    if (status != VK_SUCCESS) return result(status);
                    write.pTexelBufferView = append(texelViews, *write.pTexelBufferView);
                } else {
                    if (bufferInfo.range > physicalLimits.maxStorageBufferRange) return failure(E_INVALIDARG);
                    write.pBufferInfo = append(bufferInfos, bufferInfo);
                }
            }
            if (binding.kind == StorageBinding::Kind::AccelerationStructure) {
                auto &info = structureInfos.emplace_back(vkInfo<VkWriteDescriptorSetAccelerationStructureKHR>(
                    VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR));
                info.accelerationStructureCount = binding.count;
                info.pAccelerationStructures = &structures[structures.size() - binding.count];
                write.pNext = &info;
            }
        }
        if (graphWrite) {
            auto control = std::move(dispatch.graph->control);
            auto *data = addTable(graphWrite, control.size());
            if (!data) return failure(E_OUTOFMEMORY);
            std::copy(control.begin(), control.end(), data);
        }
        if (rasterWrite) {
            const auto start = dispatch.pipeline->root->argumentBytes;
            constexpr auto bytes = rasterViewportCount * 4 * sizeof(float);
            if (dispatch.arguments.size() != start + bytes) return failure(E_INVALIDARG);
            auto *data = addTable(rasterWrite, rasterViewportCount * 4);
            if (!data) return failure(E_OUTOFMEMORY);
            std::memcpy(data, dispatch.arguments.data() + start, bytes);
        }
    }
    if (!tables.empty()) {
        for (auto first = tables.begin(); first != tables.end();) {
            std::map<const CompactRange *, VkDeviceSize> bodies;
            const auto start = (offsets.size() * sizeof(UINT) + alignment - 1) & ~(alignment - 1);
            VkDeviceSize headerEnd = start, bodyBytes = 0;
            auto last = first;
            for (; last != tables.end(); ++last) {
                const auto offset = (headerEnd + alignment - 1) & ~(alignment - 1);
                const auto end = offset + last->words * sizeof(UINT);
                auto bytes = bodyBytes;
                for (const auto &patch : last->slices) {
                    const auto *range = patch.second.range;
                    if (bodies.try_emplace(range, bytes).second) bytes += range->words.size() * 3 * sizeof(UINT);
                }
                if (end - start + bytes > physicalLimits.maxStorageBufferRange) break;
                last->data.offset = offset;
                if (last->rays) last->rays->launchOffsets.push_back(offset + VkDeviceSize(last->launchOffset) * sizeof(UINT));
                headerEnd = end;
                bodyBytes = bytes;
            }
            if (first == last || headerEnd + bodyBytes > maximumAllocation) return failure(E_OUTOFMEMORY);
            offsets.resize((headerEnd + bodyBytes) / sizeof(UINT));
            for (const auto &[range, offset] : bodies) {
                if (offset >= bodyBytes) continue;
                auto out = offsets.begin() + (headerEnd + offset) / sizeof(UINT);
                for (auto it = range->words.rbegin(); it != range->words.rend(); ++it)
                    out = std::copy(it->begin(), it->end(), out);
            }
            for (; first != last; ++first) {
                const auto offset = first->data.offset;
                first->data.range = headerEnd + bodyBytes - offset;
                auto *header = headers.data() + first->start;
                for (const auto &[word, slice] : first->slices) {
                    const auto base = (headerEnd + bodies.at(slice.range) - offset) / sizeof(UINT);
                    header[word] = static_cast<UINT>(base + (slice.range->words.size() - slice.count) * 3);
                    header[word + 1] = slice.count;
                }
                std::copy_n(header, first->words, offsets.begin() + offset / sizeof(UINT));
            }
        }
        submission.compactRanges.clear();
        batch.offsetTables = tables.size();
        for (auto &table : tables) {
            bufferInfos.push_back(table.data);
            table.write->pBufferInfo = &bufferInfos.back();
        }
    }
    if (setWrites.size() != writeCount - pushCount || pushes.size() != pushCount) return failure(E_UNEXPECTED);
    return {};
}

DeviceReply VulkanDeviceService::State::applyDescriptors(Batch &batch)
{
    auto &updates = batch.updates;
    const auto &sizes = updates.sizes;
    const auto &layouts = updates.layouts;
    auto desc = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    desc.maxSets = static_cast<UINT>(layouts.size());
    desc.poolSizeCount = static_cast<UINT>(sizes.size());
    desc.pPoolSizes = sizes.data();
    auto &pool = batch.pending.descriptorPool->pool;
    auto status = createDescriptorPool(device, &desc, nullptr, &pool);
    if (status != VK_SUCCESS) return result(status);
    std::vector<VkDescriptorSet> allocated(layouts.size());
    auto allocate = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    allocate.descriptorPool = pool;
    allocate.descriptorSetCount = desc.maxSets;
    allocate.pSetLayouts = layouts.data();
    status = allocateDescriptorSets(device, &allocate, allocated.data());
    if (status != VK_SUCCESS) return result(status);
    auto nextSet = allocated.begin();
    auto nextWrite = updates.writes.begin();
    for (const auto &[work, reuse] : updates.sets) {
        if (work->pushOffset != UINT32_MAX) continue;
        if (reuse) {
            work->descriptors = reuse->descriptors;
            continue;
        }
        work->descriptors = *nextSet++;
        const auto count = work->instance().writeCount;
        for (std::size_t i = 0; i < count; ++i)
            nextWrite++->dstSet = work->descriptors;
    }
    updateDescriptorSets(device, static_cast<UINT>(updates.writes.size()), updates.writes.data(), 0, nullptr);
    return {};
}

DeviceReply VulkanDeviceService::State::resolveView(Texture &texture, VkFormat format, VkImageAspectFlags aspect, VkImageView &view,
                                                     UINT slice, bool target)
{
    auto &cached = texture.resolveViews[{format, aspect, slice, target}];
    if (!cached) {
        const bool storage = texture.feedback.format != 0;
        VkFormatProperties features{};
        formatProperties(physical, format, &features);
        if (!(features.optimalTilingFeatures & (target ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT :
              storage ? VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT : VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)))
            return failure(DXGI_ERROR_UNSUPPORTED);
        auto usage = vkInfo<VkImageViewUsageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
        usage.usage = target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : storage ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
        auto info = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        info.pNext = &usage;
        info.image = texture.image;
        info.viewType = slice == UINT_MAX ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        info.format = format;
        info.subresourceRange = {aspect, 0, 1, slice == UINT_MAX ? 0 : slice, slice == UINT_MAX ? texture.layers : 1};
        VkImageView handle = VK_NULL_HANDLE;
        const auto status = createImageView(device, &info, nullptr, &handle);
        if (status != VK_SUCCESS) return result(status);
        cached = handle;
    }
    view = cached;
    return {};
}

DeviceReply VulkanDeviceService::State::prepareVideo(Submission &pending, Copy &copy, const ProcessVideoCommand &command)
{
    auto &src = *copy.from, &dst = *copy.to;
    const auto within = [](const std::int32_t (&r)[4], const Texture &texture) {
        return r[0] >= 0 && r[1] >= 0 && r[2] > r[0] && r[3] > r[1] &&
            UINT(r[2]) <= texture.width && UINT(r[3]) <= texture.height;
    };
    const bool ten = src.planarFormat == DXGI_FORMAT_P010;
    const auto mode = command.conversion;
    const bool pq = mode >= VideoConversion::Pq2020Left;
    const bool scRgb = mode >= VideoConversion::PqScRgbLeft;
    if (maxPushDescriptors < 2 || !src.chroma || dst.chroma || (!ten && (pq || src.planarFormat != DXGI_FORMAT_NV12)) ||
        src.type != VK_IMAGE_TYPE_2D || dst.type != VK_IMAGE_TYPE_2D || dst.samples != VK_SAMPLE_COUNT_1_BIT ||
        (src.flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || !(dst.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        mode <= VideoConversion::None || mode > VideoConversion::PqScRgbTopLeft || command.preserveAlpha > 1 ||
        command.sourceSlice >= src.layers || command.destinationSlice >= dst.layers ||
        !within(command.sourceRect, src) || !within(command.destinationRect, dst) || !within(command.targetRect, dst) ||
        (scRgb ? dst.format != DXGI_FORMAT_R16G16B16A16_FLOAT : pq ? dst.format != DXGI_FORMAT_R10G10B10A2_UNORM :
            dst.format != DXGI_FORMAT_R8G8B8A8_UNORM && dst.format != DXGI_FORMAT_B8G8R8A8_UNORM &&
            dst.format != DXGI_FORMAT_R10G10B10A2_UNORM) ||
        std::any_of(std::begin(command.background), std::end(command.background), [](float c) { return !std::isfinite(c); }))
        return failure(E_INVALIDARG);

    copy.video = std::make_shared<VideoDraw>();
    auto &draw = *copy.video;
    const auto target = imageFormat(dst.format).native;
    auto &cached = videoPipelines[{target, command.preserveAlpha != 0}];
    if (!cached) {
        auto program = std::make_shared<Pipeline>(*this);
        program->graphics = std::make_unique<GraphicsState>();
        VkDescriptorSetLayoutBinding inputs[2]{};
        for (UINT i = 0; i < 2; ++i)
            inputs[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        auto set = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        set.bindingCount = 2;
        set.pBindings = inputs;
        auto status = createDescriptorSetLayout(device, &set, nullptr, &program->descriptors);
        if (status != VK_SUCCESS) return result(status);
        const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(draw.parameters)};
        auto layout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        layout.setLayoutCount = layout.pushConstantRangeCount = 1;
        layout.pSetLayouts = &program->descriptors;
        layout.pPushConstantRanges = &range;
        status = createPipelineLayout(device, &layout, nullptr, &program->layout);
        if (status != VK_SUCCESS) return result(status);
        VkPipelineShaderStageCreateInfo stages[2]{};
        for (UINT i = 0; i < 2; ++i) {
            const auto shader = i ? videoRgbShader() : videoVertexShader();
            auto &module = i ? program->graphics->fragment : program->graphics->vertex;
            auto info = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
            info.pCode = shader.words.data();
            info.codeSize = shader.words.size() * sizeof(UINT);
            status = createShaderModule(device, &info, nullptr, &module);
            if (status != VK_SUCCESS) return result(status);
            stages[i] = vkInfo<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
            stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
            stages[i].module = module;
            stages[i].pName = "main";
        }
        auto vertex = vkInfo<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        auto assembly = vkInfo<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        auto viewport = vkInfo<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        viewport.viewportCount = viewport.scissorCount = 1;
        auto raster = vkInfo<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        raster.lineWidth = 1;
        auto samples = vkInfo<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState attachment{};
        attachment.colorWriteMask = command.preserveAlpha ? 7 : 15;
        auto blend = vkInfo<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        blend.attachmentCount = 1;
        blend.pAttachments = &attachment;
        const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        auto dynamic = vkInfo<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
        dynamic.dynamicStateCount = 2;
        dynamic.pDynamicStates = states;
        auto rendering = vkInfo<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &target;
        auto info = vkInfo<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        info.pNext = &rendering;
        info.layout = program->layout;
        info.stageCount = 2;
        info.pStages = stages;
        info.pVertexInputState = &vertex;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &samples;
        info.pColorBlendState = &blend;
        info.pDynamicState = &dynamic;
        status = createGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &program->native);
        if (status != VK_SUCCESS) return result(status);
        cached = std::move(program);
    }
    draw.pipeline = cached.get();
    const Sampler *entry = nullptr;
    auto hr = linearSampler(false, entry);
    if (FAILED(hr)) return failure(hr);
    auto &lease = pending.samplerLeases.emplace_back();
    hr = leaseSampler(*entry, lease);
    if (FAILED(hr)) return failure(hr);
    for (UINT i = 0; i < 2; ++i) {
        auto &plane = i ? *src.chroma : src;
        auto &input = draw.inputs[i];
        input.sampler = lease->native;
        input.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        auto reply = resolveView(plane, imageFormat(plane.format).native, VK_IMAGE_ASPECT_COLOR_BIT,
            input.imageView, command.sourceSlice);
        if (reply.status) return reply;
    }
    pending.textures.push_back(src.chroma);
    copy.size = {dst.width, dst.height};
    copy.clear = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, command.destinationSlice, 1};
    const auto *rect = command.targetRect;
    draw.target = {{rect[0], rect[1]}, {UINT(rect[2] - rect[0]), UINT(rect[3] - rect[1])}};
    for (UINT i = 0; i < 4; ++i) {
        draw.parameters.source[i] = float(command.sourceRect[i]);
        draw.parameters.destination[i] = float(command.destinationRect[i]);
        draw.parameters.background[i] = command.background[i];
    }
    draw.parameters.conversion = UINT(mode);
    draw.parameters.tenBit = ten;
    return resolveView(dst, target, VK_IMAGE_ASPECT_COLOR_BIT, copy.attachment, command.destinationSlice, true);
}

DeviceReply VulkanDeviceService::State::prepareFeedback(Batch &batch, const std::shared_ptr<Texture> &opaque,
    const std::shared_ptr<Texture> &texture, const std::shared_ptr<Buffer> &buffer,
    const ResolveRegionCommand *resolve, const ClearUAVCommand *clear)
{
    if (!opaque || !opaque->feedback.format) return failure(E_INVALIDARG);
    const auto &map = opaque->feedback;
    const bool encode = clear || resolve->mode == D3D12_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK;
    const bool minMip = map.format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
    FeedbackResolveData data{};
    if (resolve) {
        if (resolve->format != DXGI_FORMAT_R8_UINT) return failure(E_INVALIDARG);
        if (texture) {
            if (texture->feedback.format || texture->format != DXGI_FORMAT_R8_UINT ||
                texture->samples != VK_SAMPLE_COUNT_1_BIT || texture->type != VK_IMAGE_TYPE_2D) return failure(E_INVALIDARG);
            data = {texture->width, texture->height, texture->levels, texture->layers, 0};
        } else if (buffer) data.bufferBytes = buffer->bytes;
        else return failure(E_INVALIDARG);
    }
    VkImageView view{};
    const auto created = resolveView(*opaque, VK_FORMAT_R32_UINT, VK_IMAGE_ASPECT_COLOR_BIT, view);
    if (created.status) return created;
    auto &pipeline = feedbackPipelines[minMip][clear ? 2 : encode ? 1 : 0];
    if (!pipeline) {
        auto shader = feedbackResolveShader(encode, minMip, clear != nullptr);
        auto native = std::make_shared<Pipeline>(*this);
        const auto built = buildCompute(*native, shader);
        if (built.status) return built;
        pipeline = std::move(native);
    }
    const auto emit = [&](const FeedbackResolveRegion &region) {
        Copy copy{};
        copy.from = encode ? texture : opaque;
        copy.to = encode ? opaque : texture;
        const auto width = region.width, height = region.height;
        Dispatch dispatch{pipeline, {0, (width + 7) / 8, (height + 7) / 8, 1, 0}};
        dispatch.resolveSource = view;
        dispatch.resolveTarget = imageFormat(DXGI_FORMAT_R8_UINT);
        UINT offset = 0;
        if (texture) {
            if (width * height > physicalLimits.maxTexelBufferElements) return false;
            batch.scratchCount = std::max(batch.scratchCount, (width * height + 7) / 8);
            copy.footprint = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, region.dataMip, region.dataSlice, 1},
                              {INT(region.dataX), INT(region.dataY), 0}, {width, height, 1}};
            copy.resolve = !encode;
        } else if (buffer) {
            if (encode) copy.source = buffer;
            else copy.destination = buffer;
            const auto prefix = buffer->offset % texelAlignment(1);
            const auto size = prefix + VkDeviceSize(map.mapWidth()) * map.mapHeight();
            if (size > physicalLimits.maxTexelBufferElements) return false;
            dispatch.resolveBuffer = {buffer->backing->native, buffer->offset - prefix, size};
            offset = static_cast<UINT>(prefix);
        }
        const UINT args[] = {region.mapX, region.mapY, region.slice, width, height, buffer ? region.mapWidth : width,
                             region.mip, map.width, map.height, map.regionWidth, map.regionHeight, map.mipLevels, offset};
        dispatch.arguments.resize(sizeof(args));
        std::memcpy(dispatch.arguments.data(), args, sizeof(args));
        copy.dispatch = batch.pending.dispatches.size();
        batch.pending.dispatches.push_back(std::move(dispatch));
        batch.copies.push_back(std::move(copy));
        return true;
    };
    const auto status = clear ? visitFeedbackDiscardRegions(*clear, map, emit) :
                                visitFeedbackResolveRegions(*resolve, map, data, emit);
    if (status == FeedbackResolveStatus::Failed) return failure(DXGI_ERROR_UNSUPPORTED);
    return status == FeedbackResolveStatus::Success ? DeviceReply{} : failure(E_INVALIDARG);
}

DeviceReply VulkanDeviceService::State::prepareResolve(Batch &batch, Copy &copy, const ResolveRegionCommand &region)
{
    auto &src = *copy.from;
    const auto &dst = *copy.to;
    const auto &image = copy.image;
    const auto aspect = image.srcSubresource.aspectMask, target = image.dstSubresource.aspectMask;
    const auto family = formatFamily(region.format);
    if (!region.format || (family.parent == region.format && family.first != family.parent) ||
        family.parent != formatFamily(src.format).parent || family.parent != formatFamily(dst.format).parent)
        return failure(E_INVALIDARG);
    auto input = src.storageFormat(src.format, aspect != VK_IMAGE_ASPECT_COLOR_BIT);
    auto output = dst.storageFormat(region.format);
    ResolveType type = ResolveType::Float;
    if (aspect == VK_IMAGE_ASPECT_COLOR_BIT && target == VK_IMAGE_ASPECT_COLOR_BIT) {
        if (!output.native || output.aspects != VK_IMAGE_ASPECT_COLOR_BIT || output.block != 1)
            return failure(E_INVALIDARG);
        const auto kind = texelKind(region.format);
        if (kind == TexelKind::Uint) type = ResolveType::Uint;
        if (kind == TexelKind::Sint) type = ResolveType::Sint;
        if (region.format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
            type = ResolveType::Rgb9e5;
            output = imageFormat(DXGI_FORMAT_R32_UINT);
        }
        if (region.mode == D3D12_RESOLVE_MODE_AVERAGE && type == ResolveType::Float &&
            input.native == output.native && dst.storageFormat(dst.format).native == output.native) return {};
        if (!src.castable.empty() && src.format != region.format &&
            std::find(src.castable.begin(), src.castable.end(), region.format) == src.castable.end())
            return failure(E_INVALIDARG);
        input = src.storageFormat(region.format);
        if (input.native == VK_FORMAT_R8G8B8A8_SRGB || input.native == VK_FORMAT_B8G8R8A8_SRGB) {
            type = ResolveType::Srgb;
            output.native = input.native == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
        }
    } else if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT && target == aspect) {
        if (region.mode == D3D12_RESOLVE_MODE_AVERAGE ||
            (region.format != DXGI_FORMAT_X32_TYPELESS_G8X24_UINT && region.format != DXGI_FORMAT_X24_TYPELESS_G8_UINT &&
             region.format != DXGI_FORMAT_D32_FLOAT_S8X24_UINT && region.format != DXGI_FORMAT_D24_UNORM_S8_UINT))
            return failure(E_INVALIDARG);
        type = ResolveType::Uint;
        output = imageFormat(DXGI_FORMAT_R8_UINT);
    } else if ((aspect == VK_IMAGE_ASPECT_DEPTH_BIT || aspect == VK_IMAGE_ASPECT_COLOR_BIT) &&
               (target == VK_IMAGE_ASPECT_DEPTH_BIT || target == VK_IMAGE_ASPECT_COLOR_BIT)) {
        switch (family.parent) {
        case DXGI_FORMAT_R16_TYPELESS:
            output = imageFormat(DXGI_FORMAT_R16_UNORM);
            break;
        case DXGI_FORMAT_R24G8_TYPELESS:
            type = ResolveType::Depth24;
            output = imageFormat(DXGI_FORMAT_R32_UINT);
            break;
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32G8X24_TYPELESS:
            output = imageFormat(DXGI_FORMAT_R32_FLOAT);
            break;
        default: return failure(E_INVALIDARG);
        }
        if (aspect == VK_IMAGE_ASPECT_COLOR_BIT) input = output;
    } else return failure(E_INVALIDARG);
    VkFormatProperties features{};
    formatProperties(physical, output.native, &features);
    if (!(features.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT)) return failure(DXGI_ERROR_UNSUPPORTED);
    VkImageView view{};
    const auto created = resolveView(src, input.native, aspect, view);
    if (created.status) return created;
    auto &pipeline = resolvePipelines[{UINT(type), UINT(src.samples), region.mode}];
    if (!pipeline) {
        auto shader = multisampleResolveShader(type, src.samples, region.mode);
        auto native = std::make_shared<Pipeline>(*this);
        const auto built = buildCompute(*native, shader);
        if (built.status) return built;
        pipeline = std::move(native);
    }
    const auto width = image.extent.width;
    const auto limit = std::min(physicalLimits.maxTexelBufferElements, 4u * 1024 * 1024 / output.bytes);
    const auto rows = std::min(limit / width, image.extent.height);
    if (!rows) return failure(DXGI_ERROR_UNSUPPORTED);
    batch.scratchCount = std::max(batch.scratchCount, (width * rows * output.bytes + 7) / 8);
    for (UINT y = 0; y < image.extent.height; y += rows) {
        const auto height = std::min(rows, image.extent.height - y);
        const UINT args[] = {UINT(image.srcOffset.x), UINT(image.srcOffset.y) + y,
                             image.srcSubresource.baseArrayLayer, width, height};
        Dispatch dispatch{pipeline, {0, (width + 7) / 8, (height + 7) / 8, 1, 0}};
        dispatch.resolveSource = view;
        dispatch.resolveTarget = output;
        dispatch.arguments.resize(sizeof(args));
        std::memcpy(dispatch.arguments.data(), args, sizeof(args));
        copy.footprint = {0, 0, 0, image.dstSubresource, image.dstOffset, {width, height, 1}};
        copy.footprint.imageOffset.y += INT(y);
        copy.dispatch = batch.pending.dispatches.size();
        batch.pending.dispatches.push_back(std::move(dispatch));
        if (y + rows < image.extent.height) batch.copies.push_back(copy);
    }
    return {};
}

DeviceReply VulkanDeviceService::State::recordGraph(Batch &batch, const GraphProgram &program,
    const WorkGraphSetProgramCommand &binding, const std::byte *data, std::size_t extent, const ReadArguments &read,
    const std::function<DeviceReply()> &flush, const std::vector<std::byte> &arguments,
    const std::array<std::shared_ptr<Buffer>, 2> &heaps)
{
    WorkGraphDispatchCommand command{};
    if (extent < sizeof(command) || binding.reserved || binding.flags & ~1u ||
        binding.backingBytes < program.requirements.minimum) return failure(E_INVALIDARG);
    std::memcpy(&command, data, sizeof(command));
    data += sizeof(command);
    extent -= sizeof(command);
    const auto &layout = *program.queueLayout;
    const auto &graph = program.graph;
    const auto count = layout.scheduled.size();
    const auto alignment = std::max<VkDeviceSize>(4, physicalLimits.minStorageBufferOffsetAlignment);
    if (!count || count >= physicalLimits.maxStorageBufferRange / sizeof(UINT)) return failure(E_INVALIDARG);
    std::shared_ptr<Buffer> backing, counters;
    VkDescriptorBufferInfo records{};
    const auto bytes = std::min(binding.backingBytes, program.requirements.maximum) & ~UINT64_C(7);
    if (bytes) {
        if (binding.backingAddress % 8) return failure(E_INVALIDARG);
        backing = resolveAddress(binding.backingAddress, bytes, records);
        if (!backing) return failure(E_INVALIDARG);
        const auto prefix = records.offset % alignment;
        records.offset -= prefix;
        records.range += prefix;
        if (records.range > physicalLimits.maxStorageBufferRange) return failure(DXGI_ERROR_UNSUPPORTED);
    }
    const auto counterBytes = (count + 1) * sizeof(UINT);
    if (std::any_of(graph.nodes.begin(), graph.nodes.end(), [](const auto &n) {
        return !n.outputs.empty() || (n.wire.inputFlags & 0x100);
    })) {
        const auto created = newBuffer(counterBytes, BufferStorage::Private);
        if (created.status) return created;
        counters = std::move(buffers.extract(created.values[0]).mapped());
    }
    struct Storage {
        UINT base = 0, stride = 0, capacity = UINT32_MAX;
        UINT units = UINT32_MAX, batch = NativeWorkGraphQueueLayout::indirectCommands;
    };
    std::vector<Storage> storage(count);
    UINT64 cursor = records.range - bytes;
    auto available = bytes - program.requirements.minimum;
    UINT64 remaining = 0;
    for (const auto &space : layout.storage) remaining += space.preferred - space.minimum;
    for (UINT i = 0; i < count; ++i) {
        const auto &space = layout.storage[i];
        auto &queue = storage[i];
        const auto stride = program.properties[layout.scheduled[i].shader].recordBytes;
        if (!stride || layout.sharedQueueSource[i] != UINT32_MAX) continue;
        const auto desired = space.preferred - space.minimum;
        const auto extra = remaining ? ((available * desired / remaining) & ~UINT64_C(7)) : 0;
        remaining -= desired;
        available -= extra;
        const auto size = space.minimum + extra;
        if (cursor > records.range || size > records.range - cursor || size < stride) return failure(E_INVALIDARG);
        queue = {static_cast<UINT>(cursor / 4), stride / 4, static_cast<UINT>(size / stride)};
        cursor += size;
    }
    for (UINT i = 0; i < count; ++i) {
        auto &queue = storage[i];
        queue.batch = std::min(queue.batch, queue.capacity);
        for (auto consumer : program.queues[i].consumers) {
            const auto shader = layout.scheduled[consumer].shader;
            const auto launch = graph.nodes[shader].wire.launch;
            auto &units = storage[consumer].units;
            for (const auto &output : layout.reservations[consumer])
                units = std::min(units, storage[output.nodeIndex].capacity / output.maxRecords);
            if (!units) return failure(E_INVALIDARG);
            if (launch == 1) {
                queue.batch = 1;
            } else {
                const auto groups = std::min(physicalLimits.maxComputeWorkGroupCount[0], units);
                const auto limit = UINT64(groups) * program.properties[shader].maxRecords;
                queue.batch = static_cast<UINT>(std::min<UINT64>(queue.batch, limit));
                if (launch == 3) queue.batch = std::min(queue.batch, units);
            }
        }
        if (!queue.batch) return failure(E_INVALIDARG);
    }

    const auto readAddress = [&](UINT64 address, UINT64 length, const std::byte *&source) -> DeviceReply {
        VkDescriptorBufferInfo info{};
        const auto buffer = resolveAddress(address, length, info);
        if (!buffer) return failure(E_INVALIDARG);
        return read(buffer, info.offset - buffer->offset, length, source);
    };
    std::vector<std::vector<std::byte>> rootsForNode(graph.nodes.size());
    for (UINT i = 0; i < graph.nodes.size(); ++i) {
        auto &values = rootsForNode[i];
        const auto &pipeline = *program.pipelines[i];
        const auto &local = program.localRoots[i];
        const auto globalBytes = program.globalRoots[i] ? program.globalRoots[i]->argumentBytes : 0;
        if (arguments.size() < globalBytes || pipeline.pushBytes > pipeline.root->argumentBytes) return failure(E_INVALIDARG);
        values.resize(pipeline.root->argumentBytes);
        if (globalBytes) std::memcpy(values.data(), arguments.data(), globalBytes);
        if (!local || !local->argumentBytes) continue;
        const auto &wire = graph.nodes[i].wire;
        if (!(wire.fields & WorkGraphLocalRoot) || !binding.localAddress || binding.localBytes < local->argumentBytes ||
            (binding.localStride && wire.localRootIndex > (binding.localBytes - local->argumentBytes) / binding.localStride))
            return failure(E_INVALIDARG);
        const auto offset = wire.localRootIndex * binding.localStride;
        if (offset > UINT64_MAX - binding.localAddress) return failure(E_INVALIDARG);
        const std::byte *source = nullptr;
        const auto status = readAddress(binding.localAddress + offset, local->argumentBytes, source);
        if (status.status) return status;
        std::memcpy(values.data() + globalBytes, source, local->argumentBytes);
    }
    UINT pendingRecords = 0;
    const auto dispatchNode = [&](UINT consumer, const Storage &queue, UINT base, UINT n, const std::byte *input,
                                  UINT64 stride, bool initialize, const std::array<UINT, 3> &grid,
                                  const std::array<UINT, 3> &origin, const std::array<UINT, 3> &size,
                                  std::vector<UINT> &produced) -> DeviceReply {
        const auto &instance = layout.scheduled[consumer];
        const auto index = instance.shader;
        const auto &props = program.properties[index];
        Dispatch work{};
        work.pipeline = program.pipelines[index];
        work.arguments = rootsForNode[index];
        work.heaps = heaps;
        work.graph = std::make_unique<GraphDispatch>();
        auto &state = *work.graph;
        state.backing = records;
        state.origin = origin;
        if (counters) state.counters = {counters->backing->native, 0, counterBytes};
        if (initialize && input && props.recordBytes) {
            state.upload.resize(std::size_t(n) * queue.stride);
            state.offset = VkDeviceSize(base) * 4;
            for (UINT j = 0; j < n; ++j)
                std::memcpy(state.upload.data() + j * queue.stride, input + j * stride, graph.nodes[index].wire.inputRecordBytes);
        }
        if (initialize && props.recordIndexOffset != UINT32_MAX) {
            for (UINT j = 0; j < n; ++j) {
                const auto word = base + j * queue.stride;
                const auto put = [&](UINT offset, UINT value) {
                    if (input) state.upload[j * queue.stride + offset / 4] = value;
                    else state.patches.emplace_back(word + offset / 4, value);
                };
                put(props.recordIndexOffset, word);
                if (props.trackingCounterOffset != UINT32_MAX)
                    put(props.trackingCounterOffset, grid[0] * grid[1] * grid[2]);
            }
        }
        work.dimensions = {0, size[0], size[1], size[2]};
        state.control = {base, queue.stride, n, props.recursionDepth - instance.depth, grid[0], grid[1], grid[2], 0};
        for (auto target : program.routes[index]) {
            if (target == index) target = instance.next;
            if (target == UINT32_MAX) {
                state.control.insert(state.control.end(), 4, 0);
                continue;
            }
            const auto &destination = storage[target];
            state.control.insert(state.control.end(), {target, destination.base, destination.stride, destination.capacity});
        }
        state.control.push_back(static_cast<UINT>(count));
        if (backing) batch.pending.buffers.push_back(backing);
        if (counters) batch.pending.buffers.push_back(counters);
        const auto specialized = specializeDispatch(batch.pending, work);
        if (specialized.status) return specialized;
        if (!state.upload.empty() || !state.patches.empty()) pendingRecords += n;
        batch.copies.emplace_back().dispatch = batch.pending.dispatches.size();
        batch.pending.dispatches.push_back(std::move(work));
        const auto &targets = program.queues[consumer].targets;
        if (targets.empty()) {
            constexpr auto limit = NativeWorkGraphQueueLayout::indirectCommands;
            if (pendingRecords < limit && batch.pending.dispatches.size() < limit) return {};
            pendingRecords = 0;
            return flush();
        }
        const std::byte *counts = nullptr;
        const auto status = read(counters, 0, counterBytes, counts);
        if (status.status) return status;
        pendingRecords = 0;
        produced.resize(targets.size());
        for (std::size_t i = 0; i < targets.size(); ++i)
            std::memcpy(&produced[i], counts + targets[i] * sizeof(UINT), sizeof(UINT));
        return {};
    };
    const auto run = [&](auto &&self, UINT ordinal, UINT total, const std::byte *input, UINT64 stride) -> DeviceReply {
        const auto &queue = storage[ordinal];
        if (!input && total > queue.capacity) return failure(E_INVALIDARG);
        std::vector<UINT> produced;
        for (UINT first = 0; first < total;) {
            const auto n = std::min(total - first, queue.batch);
            const auto base = queue.base + (input ? 0 : first * queue.stride);
            const auto *source = input ? input + first * stride : nullptr;
            bool initialize = true;
            for (auto consumer : program.queues[ordinal].consumers) {
                const auto index = layout.scheduled[consumer].shader;
                const auto &props = program.properties[index];
                const auto &wire = graph.nodes[index].wire;
                std::array<UINT, 3> grid{1, 1, 1};
                if (wire.launch != 1) {
                    grid[0] = 1 + (n - 1) / props.maxRecords;
                } else if (!props.dynamicGrid) {
                    std::copy_n(props.grid, 3, grid.begin());
                } else {
                    const auto &field = wire.recordGrid;
                    const std::byte *values = nullptr;
                    if (source) values = source + field.byteOffset;
                    else {
                        const auto offset = records.offset + VkDeviceSize(base) * 4 + field.byteOffset;
                        const auto status = read(backing, offset - backing->offset, field.componentCount * field.elementBytes, values);
                        if (status.status) return status;
                    }
                    for (UINT k = 0; k < field.componentCount; ++k) {
                        grid[k] = 0;
                        std::memcpy(&grid[k], values + k * field.elementBytes, field.elementBytes);
                        if (grid[k] > props.grid[k]) return failure(E_INVALIDARG);
                    }
                }
                if (!grid[0] || !grid[1] || !grid[2]) continue;
                auto tile = grid;
                if (program.pipelines[index]->dispatchBase) {
                    auto available = storage[consumer].units;
                    for (auto &dimension : tile) {
                        dimension = std::min(dimension, available);
                        available /= dimension;
                    }
                }
                const auto &targets = program.queues[consumer].targets;
                std::array<UINT, 3> origin{}, size{};
                while (origin[2] < grid[2]) {
                    for (UINT k = 0; k < 3; ++k) size[k] = std::min(tile[k], grid[k] - origin[k]);
                    const auto status = dispatchNode(consumer, queue, base, n, source, stride, initialize, grid, origin, size, produced);
                    if (status.status) return status;
                    initialize = false;
                    for (std::size_t i = 0; i < targets.size(); ++i) {
                        if (!produced[i]) continue;
                        const auto result = self(self, targets[i], produced[i], nullptr, 0);
                        if (result.status) return result;
                    }
                    for (UINT k = 0; k < 3; ++k) {
                        origin[k] += size[k];
                        if (origin[k] < grid[k] || k == 2) break;
                        origin[k] = 0;
                    }
                }
            }
            first += n;
        }
        return {};
    };
    if (command.mode == 0 || command.mode == 2) {
        if (command.gpuAddress || (command.mode == 0 && command.inputCount != 1) ||
            command.inputCount > extent / sizeof(WorkGraphCpuInputWire)) return failure(E_INVALIDARG);
        const auto *inputs = data;
        data += command.inputCount * sizeof(WorkGraphCpuInputWire);
        extent -= command.inputCount * sizeof(WorkGraphCpuInputWire);
        for (UINT i = 0; i < command.inputCount; ++i) {
            WorkGraphCpuInputWire input{};
            std::memcpy(&input, inputs + i * sizeof(input), sizeof(input));
            if (input.entryIndex >= graph.entries.size()) return failure(E_INVALIDARG);
            const auto index = graph.entries[input.entryIndex];
            const auto size = graph.nodes[index].wire.inputRecordBytes;
            const auto stored = input.stride ? input.recordCount : UINT(input.recordCount != 0);
            if ((input.stride && input.stride != size) || input.bytes != UINT64(stored) * size || input.bytes > extent)
                return failure(E_INVALIDARG);
            const auto length = (input.bytes + 7) & ~UINT64_C(7);
            if (length > extent) return failure(E_INVALIDARG);
            const auto status = run(run, index, input.recordCount, data, input.stride);
            if (status.status) return status;
            data += length;
            extent -= length;
        }
        return extent ? failure(E_INVALIDARG) : DeviceReply{};
    }
    if ((command.mode != 1 && command.mode != 3) || command.inputCount || extent) return failure(E_INVALIDARG);
    D3D12_MULTI_NODE_GPU_INPUT inputs{1, {command.gpuAddress, 0}};
    const std::byte *source = nullptr;
    if (command.mode == 3) {
        const auto status = readAddress(command.gpuAddress, sizeof(inputs), source);
        if (status.status) return status;
        std::memcpy(&inputs, source, sizeof(inputs));
    }
    const auto &entries = inputs.NodeInputs;
    if (entries.StrideInBytes && (entries.StrideInBytes < sizeof(D3D12_NODE_GPU_INPUT) ||
        (inputs.NumNodeInputs && inputs.NumNodeInputs - 1 > (UINT64_MAX - entries.StartAddress) / entries.StrideInBytes)))
        return failure(E_INVALIDARG);
    for (UINT i = 0; i < inputs.NumNodeInputs; ++i) {
        D3D12_NODE_GPU_INPUT input{};
        const auto status = readAddress(entries.StartAddress + i * entries.StrideInBytes, sizeof(input), source);
        if (status.status) return status;
        std::memcpy(&input, source, sizeof(input));
        if (input.EntrypointIndex >= graph.entries.size() || !input.NumRecords) continue;
        const auto index = graph.entries[input.EntrypointIndex];
        const auto size = graph.nodes[index].wire.inputRecordBytes;
        const auto stride = size ? input.Records.StrideInBytes : 0;
        const auto start = input.Records.StartAddress;
        if (size > UINT64_MAX - start || (stride && (stride < size ||
            input.NumRecords - 1 > (UINT64_MAX - start - size) / stride))) return failure(E_INVALIDARG);
        const auto &consumers = program.queues[index].consumers;
        const bool snapshot = std::any_of(consumers.begin(), consumers.end(), [&](UINT consumer) {
            return !program.queues[consumer].targets.empty();
        });
        const auto window = std::min<UINT64>(maximumAllocation, UINT64(size) * NativeWorkGraphQueueLayout::indirectCommands);
        if (size > window) return failure(E_OUTOFMEMORY);
        const auto limit = stride ? static_cast<UINT>(1 + (window - size) / stride) : input.NumRecords;
        std::vector<std::byte> packed;
        for (UINT first = 0; first < input.NumRecords;) {
            const auto n = std::min(input.NumRecords - first, limit);
            if (size) {
                const auto length = (n - 1) * stride + size;
                const auto fetched = readAddress(start + first * stride, length, source);
                if (fetched.status) return fetched;
                if (snapshot) {
                    packed.assign(source, source + length);
                    source = packed.data();
                }
            }
            const auto recorded = run(run, index, n, source, stride);
            if (recorded.status) return recorded;
            first += n;
        }
    }
    return {};
}

DeviceReply VulkanDeviceService::State::recordAcceleration(Batch &batch, CommandOpcode opcode, const std::byte *data,
    std::size_t extent, const std::function<DeviceReply(const std::shared_ptr<Buffer> &, UINT64, UINT64, const std::byte *&)> &read,
    const std::function<DeviceReply()> &flush)
{
    auto &pending = batch.pending;
    auto &owner = adapterState ? *adapterState : *this;
    auto op = std::make_shared<AccelerationCommand>();
    const auto property = [&](const std::shared_ptr<Acceleration> &structure, VkQueryType type,
                              VkBuffer buffer, VkDeviceSize offset, bool cache = false) -> DeviceReply {
        auto pool = std::make_shared<NativeQueryPool>(owner);
        auto info = vkInfo<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
        info.queryType = type;
        info.queryCount = 1;
        const auto status = createQueryPool(device, &info, nullptr, &pool->pool);
        if (status != VK_SUCCESS) return result(status);
        if (cache) structure->compactSize = pool;
        op->properties.push_back({type, pool->pool, structure->native, buffer, offset});
        pending.queries.push_back(std::move(pool));
        return {};
    };
    const auto postbuild = [&](const std::shared_ptr<Acceleration> &structure, UINT type, UINT64 destination) -> DeviceReply {
        if (!structure || type > 3 || !destination || destination % 8) return failure(E_INVALIDARG);
        VkDescriptorBufferInfo target{};
        auto buffer = resolveAddress(destination, type == 2 ? 16 : 8, target);
        if (!buffer) return failure(E_INVALIDARG);
        pending.buffers.push_back(buffer);
        switch (type) {
        case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE:
            if (!structure->compactSize) return failure(E_INVALIDARG);
            op->properties.push_back({VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, structure->compactSize->pool,
                                      VK_NULL_HANDLE, target.buffer, target.offset});
            return {};
        case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE:
            return property(structure, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR, target.buffer, target.offset);
        case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TOOLS_VISUALIZATION:
        case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION: {
            if (!structure->visualization) return failure(E_INVALIDARG);
            const auto &plan = *structure->visualization;
            const bool serialize = type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION;
            op->properties.push_back({{}, VK_NULL_HANDLE, VK_NULL_HANDLE, target.buffer, target.offset,
                                      {serialize ? plan.serializedBytes : plan.decodedBytes, plan.type ? 0u : plan.count},
                                      serialize ? 16u : 8u});
            return {};
        }
        default: return failure(E_NOTIMPL);
        }
    };
    if (opcode == CommandOpcode::EmitRaytracingAccelerationStructurePostbuildInfo) {
        RaytracingEmitCommand command{};
        std::vector<std::uint64_t> sources;
        if (!decodeRaytracingEmit(data, extent, command, sources)) return failure(E_INVALIDARG);
        const auto stride = command.type == 2 ? 16u : 8u;
        if (command.count > (UINT64_MAX - command.destination) / stride) return failure(E_INVALIDARG);
        for (UINT i = 0; i < command.count; ++i) {
            const auto status = postbuild(structureAt(pending, sources[i]), command.type, command.destination + UINT64(i) * stride);
            if (status.status) return status;
        }
        batch.copies.emplace_back().acceleration = std::move(op);
        return {};
    }
    if (!pending.dispatches.empty()) {
        const auto status = flush();
        if (status.status) return status;
    }
    std::shared_ptr<Buffer> rebuildBuffer;
    std::shared_ptr<Acceleration> source;
    auto target = std::make_shared<Acceleration>(owner);
    std::vector<RaytracingPostbuildWire> outputs;
    UINT64 destination = 0;
    RaytracingCopyCommand copy{};
    SerializedAccelerationHeader header{};
    const bool building = opcode == CommandOpcode::BuildRaytracingAccelerationStructure;
    if (!building && (!decodeRaytracingCopy(data, extent, copy) || copy.reserved || copy.source == copy.destination ||
        (copy.source & 255) || (copy.destination & 255))) return failure(E_INVALIDARG);
    const bool deserialize = !building && copy.mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE;
    const auto allocate = [&](UINT64 bytes, std::shared_ptr<Buffer> &out) -> DeviceReply {
        const auto allocated = newBuffer(bytes, BufferStorage::Private, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
        if (allocated.status) return allocated;
        out = std::move(buffers.extract(allocated.values[0]).mapped());
        pending.buffers.push_back(out);
        return {};
    };
    if (building || deserialize) {
        RaytracingBuildCommand command{};
        std::vector<RaytracingGeometryWire> geometry;
        target->visualization = std::make_shared<AccelerationVisualization>();
        auto &plan = *target->visualization;
        std::vector<VisualizationSource> ranges;
        std::shared_ptr<Buffer> raw;
        if (deserialize) {
            VkDescriptorBufferInfo info{};
            auto buffer = resolveAddress(copy.source, 0, info);
            if (!buffer || buffer->descriptorType != UINT32_MAX || info.range < sizeof(header)) return failure(E_INVALIDARG);
            const std::byte *bytes = nullptr;
            const auto offset = info.offset - buffer->offset;
            auto loaded = read(buffer, offset, sizeof(header), bytes);
            if (loaded.status) return loaded;
            if (!header.read(bytes, sizeof(header), raytracingIdentifier, maximumAllocation) ||
                header.serializedBytes > info.range) return failure(E_INVALIDARG);
            loaded = read(buffer, offset, header.serializedBytes, bytes);
            if (loaded.status) return loaded;
            const auto hr = stagingBuffer(header.serializedBytes, raw);
            if (FAILED(hr)) return failure(hr);
            auto *storage = raw->backing->storage + raw->offset;
            std::memcpy(storage, bytes, header.serializedBytes);
            if (!plan.decodeSerialized(storage, header.serializedBytes, header, raw->backing->address + raw->offset,
                                       command.inputs, geometry)) return failure(E_INVALIDARG);
            command.destination = copy.destination;
            if (header.pointerCount) {
                auto *instances = storage + plan.serializedPayload + plan.ranges.front().offset;
                for (UINT i = 0; i < plan.count; ++i) {
                    const auto *pointer = storage + sizeof(header) + UINT64(i) * sizeof(UINT64);
                    std::memcpy(instances + UINT64(i) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC) +
                                offsetof(D3D12_RAYTRACING_INSTANCE_DESC, AccelerationStructure), pointer, sizeof(UINT64));
                }
            }
        } else if (!decodeRaytracingBuild(data, extent, command, geometry, outputs) ||
                   !planRaytracingVisualization(command.inputs, geometry.data(), plan, ranges)) return failure(E_INVALIDARG);
        const auto &input = command.inputs;
        if (plan.bytes > maximumAllocation || command.layout > 1 || (input.type && (command.layout || command.instances)))
            return failure(E_INVALIDARG);
        const bool update = (input.flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) != 0;
        if (update != bool(command.source)) return failure(E_INVALIDARG);
        destination = command.destination;
        VkDeviceAddress instances = 0;
        if (!input.type && input.count) {
            static_assert(sizeof(VkAccelerationStructureInstanceKHR) == sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
            constexpr UINT stride = sizeof(VkAccelerationStructureInstanceKHR);
            if (input.count > accelerationLimits.maxInstanceCount || command.instances % (command.layout ? 8 : 16))
                return failure(E_INVALIDARG);
            const auto copyInput = [&](UINT64 address, UINT64 bytes, void *out) -> DeviceReply {
                VkDescriptorBufferInfo info{};
                const auto buffer = resolveAddress(address, bytes, info);
                if (!buffer) return failure(E_INVALIDARG);
                const std::byte *records = nullptr;
                auto status = read(buffer, info.offset - buffer->offset, bytes, records);
                if (!status.status) std::memcpy(out, records, bytes);
                return status;
            };
            std::shared_ptr<Buffer> table;
            const auto bytes = UINT64(input.count) * stride;
            const auto hr = stagingBuffer(bytes, table);
            if (FAILED(hr)) return failure(hr);
            auto *records = reinterpret_cast<VkAccelerationStructureInstanceKHR *>(table->backing->storage + table->offset);
            if (deserialize) {
                std::memcpy(records, raw->backing->storage + raw->offset + plan.serializedPayload + plan.ranges.front().offset, bytes);
            } else if (command.layout) {
                std::vector<UINT64> pointers(input.count);
                auto status = copyInput(command.instances, pointers.size() * sizeof(UINT64), pointers.data());
                if (status.status) return status;
                for (UINT i = 0; i < input.count; ++i) {
                    if (pointers[i] % 16) return failure(E_INVALIDARG);
                    status = copyInput(pointers[i], stride, &records[i]);
                    if (status.status) return status;
                }
            } else {
                const auto status = copyInput(command.instances, bytes, records);
                if (status.status) return status;
            }
            if (!deserialize) {
                const auto stored = stagingBuffer(plan.bytes, raw);
                if (FAILED(stored)) return failure(stored);
                std::memcpy(raw->backing->storage + raw->offset + plan.ranges.front().offset, records, bytes);
            }
            std::map<UINT64, VkDeviceAddress> addresses;
            for (UINT i = 0; i < input.count; ++i) {
                auto &reference = records[i].accelerationStructureReference;
                if (!reference) continue;
                if (reference == destination) return failure(E_INVALIDARG);
                auto [entry, inserted] = addresses.try_emplace(reference);
                if (inserted) {
                    const auto child = structureAt(pending, reference, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
                    if (!child) return failure(E_INVALIDARG);
                    target->references.push_back(reference);
                    entry->second = child->address;
                }
                reference = entry->second;
            }
            instances = table->backing->address + table->offset;
            pending.buffers.push_back(std::move(table));
        }
        if (!plan.ranges.empty()) {
            const auto stored = allocate(plan.bytes, plan.data);
            if (stored.status) return stored;
            for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
                const auto &range = plan.ranges[i];
                VkDescriptorBufferInfo info{};
                auto buffer = raw;
                if (raw) info.offset = raw->offset + (deserialize ? plan.serializedPayload : 0) + range.offset;
                else {
                    if (i >= ranges.size()) return failure(E_INVALIDARG);
                    buffer = resolveAddress(ranges[i].address, range.bytes, info);
                    if (!buffer) return failure(E_INVALIDARG);
                }
                auto &capture = batch.copies.emplace_back();
                capture.source = std::move(buffer);
                capture.destination = plan.data;
                capture.region = {info.offset, plan.data->offset + range.offset, range.bytes};
            }
        }
        const auto lookup = [&](UINT64 address, UINT64 bytes) -> VkDeviceAddress {
            if (deserialize && bytes) {
                const auto base = raw->backing->address + raw->offset + plan.serializedPayload;
                return address >= base && bytes <= plan.bytes && address - base <= plan.bytes - bytes ? address : 0;
            }
            if (!bytes && !address) address = command.scratch ? command.scratch : command.destination;
            VkDescriptorBufferInfo info{};
            auto buffer = resolveAddress(address, bytes, info);
            if (!buffer) return 0;
            pending.buffers.push_back(std::move(buffer));
            return address;
        };
        op->geometry = std::make_unique<VulkanRaytracingGeometry>();
        auto &build = *op->geometry;
        if (!build.prepare(input, geometry, accelerationLimits, instances, lookup,
                           [](UINT f) { return imageFormat(f).native; })) return failure(E_INVALIDARG);
        target->type = build.info.type;
        if (update) {
            source = structureAt(pending, command.source, target->type);
            if (!source || !(source->flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR) ||
                (build.info.flags | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR) != source->flags)
                return failure(E_INVALIDARG);
            build.info.flags = source->flags;
            build.info.srcAccelerationStructure = source->native;
        }
        target->flags = build.info.flags;
        RaytracingPrebuildWire sizes{};
        if (!build.sizes(device, getAccelerationStructureBuildSizes, sizes)) return failure(E_INVALIDARG);
        target->size = sizes.resultBytes;
        const auto scratch = update ? sizes.updateScratchBytes : sizes.scratchBytes;
        if (scratch && deserialize) {
            std::shared_ptr<Buffer> temporary;
            const auto allocated = allocate(scratch, temporary);
            if (allocated.status) return allocated;
            command.scratch = temporary->backing->address + temporary->offset;
        } else if (scratch && (command.scratch % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT ||
                   !lookup(command.scratch, scratch))) return failure(E_INVALIDARG);
        build.info.scratchData.deviceAddress = command.scratch;
    } else {
        const auto &command = copy;
        source = structureAt(pending, command.source);
        if (!source) return failure(E_INVALIDARG);
        destination = command.destination;
        const bool serialize = command.mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE;
        if (serialize || command.mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_VISUALIZATION_DECODE_FOR_TOOLS) {
            if (!source->visualization) return failure(E_INVALIDARG);
            const auto &plan = *source->visualization;
            const auto size = serialize ? plan.serializedBytes : plan.decodedBytes;
            VkDescriptorBufferInfo info{};
            const auto output = resolveAddress(destination, size, info);
            if (!output || output->descriptorType != UINT32_MAX || size > maximumAllocation) return failure(E_INVALIDARG);
            const auto metadata = 8 + plan.geometry.size() * sizeof(RaytracingGeometryWire);
            const auto uploadBytes = serialize ? plan.serializedPayload + metadata : size;
            std::shared_ptr<Buffer> staging;
            const auto hr = stagingBuffer(uploadBytes, staging);
            if (FAILED(hr)) return failure(hr);
            auto *out = staging->backing->storage + staging->offset;
            const std::byte *snapshot = nullptr;
            if (plan.data && (!serialize || !plan.type)) {
                const auto loaded = read(plan.data, 0, plan.bytes, snapshot);
                if (loaded.status) return loaded;
            }
            if (serialize) {
                if (!plan.writeSerializedMetadata(out, uploadBytes, raytracingIdentifier)) return failure(E_INVALIDARG);
                if (!plan.type && plan.count) {
                    const auto *instances = snapshot + plan.ranges.front().offset;
                    for (UINT i = 0; i < plan.count; ++i)
                        std::memcpy(out + sizeof(header) + UINT64(i) * sizeof(UINT64),
                                    instances + UINT64(i) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC) +
                                    offsetof(D3D12_RAYTRACING_INSTANCE_DESC, AccelerationStructure), sizeof(UINT64));
                }
            } else if (!VulkanRaytracingGeometry::writeVisualization(plan, snapshot, out, destination)) return failure(E_INVALIDARG);
            auto &write = batch.copies.emplace_back();
            write.source = std::move(staging);
            write.destination = output;
            write.region = {write.source->offset, info.offset, uploadBytes};
            if (serialize) {
                if (plan.bytes > metadata) {
                    auto &body = batch.copies.emplace_back();
                    body.source = plan.data;
                    body.destination = output;
                    body.region = {plan.data->offset + metadata, info.offset + uploadBytes, plan.bytes - metadata};
                }
                if (snapshot && !structureAt(pending, command.source)) return failure(E_INVALIDARG);
                const auto queried = property(source, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR, info.buffer,
                    info.offset + offsetof(SerializedAccelerationHeader, deserializedBytes));
                if (queried.status) return queried;
                batch.copies.emplace_back().acceleration = std::move(op);
            }
            return {};
        }
        if (command.mode > D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT) return failure(E_INVALIDARG);
    }
    const auto bind = [&](VkBuffer buffer, VkDeviceSize offset) -> DeviceReply {
        auto create = vkInfo<VkAccelerationStructureCreateInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
        create.type = target->type;
        create.buffer = buffer;
        create.offset = offset;
        create.size = target->size;
        const auto status = createAccelerationStructure(device, &create, nullptr, &target->native);
        if (status != VK_SUCCESS) return result(status);
        auto address = vkInfo<VkAccelerationStructureDeviceAddressInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
        address.accelerationStructure = target->native;
        target->address = getAccelerationStructureDeviceAddress(device, &address);
        if (!target->address) return failure(DXGI_ERROR_UNSUPPORTED);
        op->destination = target->native;
        if (op->geometry) op->geometry->info.dstAccelerationStructure = target->native;
        return property(target, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, VK_NULL_HANDLE, 0, true);
    };
    if (deserialize && target->size > header.deserializedBytes) {
        const auto allocated = allocate(target->size, rebuildBuffer);
        if (allocated.status) return allocated;
        const auto bound = bind(rebuildBuffer->backing->native, rebuildBuffer->offset);
        if (bound.status) return bound;
        batch.copies.emplace_back().acceleration = std::move(op);
        const auto built = flush();
        if (built.status) return built;
        pending.buffers.push_back(rebuildBuffer);
        pending.structures.push_back(target);
        source = std::move(target);
        target = std::make_shared<Acceleration>(owner);
        op = std::make_shared<AccelerationCommand>();
    }
    if (!op->geometry) {
        op->source = source->native;
        target->type = source->type;
        target->size = source->size;
        target->flags = source->flags;
        target->references = source->references;
        target->visualization = source->visualization;
        if (deserialize || copy.mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT) {
            if (!source->compactSize) return failure(E_INVALIDARG);
            if (!batch.copies.empty()) {
                const auto status = flush();
                if (status.status) return status;
                if (!structureAt(pending, copy.source)) return failure(E_INVALIDARG);
            }
            const auto status = getQueryPoolResults(device, source->compactSize->pool, 0, 1, sizeof(target->size),
                                                    &target->size, sizeof(target->size), VK_QUERY_RESULT_64_BIT);
            if (status != VK_SUCCESS) return result(status);
            op->mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
        }
    }
    VkDescriptorBufferInfo location{};
    const auto capacity = deserialize ? header.deserializedBytes : target->size;
    const auto buffer = resolveAddress(destination, capacity, location);
    if (!target->size || target->size > capacity || !buffer || buffer->backing->sparse || destination % 256 ||
        location.offset % 256 || buffer->descriptorType != UINT32_MAX) return failure(E_INVALIDARG);
    const auto bound = bind(location.buffer, location.offset);
    if (bound.status) return bound;
    for (const auto &output : outputs) {
        if (output.reserved) return failure(E_INVALIDARG);
        const auto written = postbuild(target, output.type, output.destination);
        if (written.status) return written;
    }
    pending.buffers.push_back(buffer);
    pending.structures.push_back(target);
    auto &structures = pending.builds.try_emplace(buffer->backing.get(), buffer->backing->structures).first->second;
    auto first = structures.lower_bound(location.offset);
    if (first != structures.begin()) {
        const auto previous = std::prev(first);
        if (previous->first + previous->second->size > location.offset) first = previous;
    }
    structures.erase(first, structures.lower_bound(location.offset + target->size));
    structures.emplace(location.offset, std::move(target));
    batch.copies.emplace_back().acceleration = std::move(op);
    return {};
}

DeviceReply VulkanDeviceService::State::execute(Queue &queue, const std::vector<RecordingRange> &ranges, bool asynchronous)
{
    const auto before = queue.submitted;
    Encoder encoder;
    DeviceReply reply{};
    try {
        reply = executeLists(queue, ranges, encoder);
    } catch (const std::bad_alloc &) {
        reply = failure(E_OUTOFMEMORY);
    }
    const auto prior = encoder.finish();
    if (prior.status) reply = prior;
    if (reply.status && (queue.submitted == before || reply.status == UINT(DXGI_ERROR_DEVICE_REMOVED))) return reply;
    std::uint64_t completed = 0;
    const bool defer = asynchronous && !reply.status;
    const auto status = collect(queue, completed, defer ? 0 : queue.submitted);
    if (status != VK_SUCCESS) return result(status);
    if (defer && completed < queue.submitted) reply.values[1] = ExecuteAsync;
    return reply;
}

DeviceReply VulkanDeviceService::State::executeLists(Queue &queue, const std::vector<RecordingRange> &ranges, Encoder &encoder)
{
    Batch batch;
    auto &pending = batch.pending;
    auto &copies = batch.copies;
    auto &counters = batch.counters;
    auto &resolvedQueries = batch.resolvedQueries;
    auto &writes = batch.writes;
    auto &scratchCount = batch.scratchCount;
    auto &capture = batch.capture;
    const auto recordCounters = [&](Copy &op, bool draw, bool mesh = false) {
        for (UINT i = 0; i < CounterCount; ++i) {
            if (!counters[i].active || (!draw && i != PipelineStats) || (mesh && i >= StreamBase)) continue;
            const UINT target = mesh && i == PipelineStats ? UINT(MeshStats) : i;
            auto &counter = counters[target];
            if (counter.count == UINT32_MAX) return false;
            op.counters[target] = ++counter.count;
        }
        return true;
    };
    struct ActiveQuery {
        UINT type, index, first, firstMesh;
        QueryRange range;
    };
    std::map<QueryKey, ActiveQuery> activeQueries;
    const auto closeSpan = [&](ActiveQuery &query) {
        auto &range = query.range;
        const auto appendSpan = [&](UINT index, UINT &first) {
            auto &counter = counters[index];
            const auto count = counter.count - first;
            if (count > UINT32_MAX - range.count) return false;
            if (count || range.spans.empty()) {
                if (!counter.pool) counter.pool = std::make_shared<NativeQueryPool>(*this);
                range.spans.push_back({counter.pool, first, count});
                range.count += count;
                if (index == MeshStats) range.meshCount += count;
            }
            first = 0;
            return true;
        };
        return appendSpan(query.index, query.first) &&
            (query.index != PipelineStats || appendSpan(MeshStats, query.firstMesh));
    };
    std::vector<DrawStorage> available;
    bool combined = false;
    const auto directBatch = [&] {
        return pending.dispatches.size() >= 2 && capture == SIZE_MAX && writes.empty() &&
            resolvedQueries.empty() && pending.builds.empty() && pending.queries.empty() &&
            std::all_of(pending.dispatches.begin(), pending.dispatches.end(), [](const auto &dispatch) {
                return dispatch.draw && !dispatch.indirect.arguments;
            });
    };
    const auto submit = [&](bool parallel) -> DeviceReply {
        const auto prepared = prepareBatch(queue, batch, encoder);
        if (prepared.status) return prepared;
        if (!encoder.recycled.empty()) {
            available.swap(encoder.recycled);
            encoder.recycled.clear();
        }
        if (!parallel || !directBatch()) return encodeBatch(queue, batch);
        encoder.recycled.reserve(pending.dispatches.size());
        encoder.recording.emplace(std::move(batch));
        const auto encode = [this, &queue, &encoder] { return encodeBatch(queue, *encoder.recording, &encoder.recycled); };
        try {
            encoder.encoded = std::async(std::launch::async, encode);
        } catch (const std::system_error &) {
            return encode();
        } catch (const std::bad_alloc &) {
            return encode();
        }
        return {};
    };
    const auto drain = [&]() -> DeviceReply {
        const auto previous = encoder.finish();
        if (previous.status) return previous;
        if (queue.pending.empty()) return {};
        std::uint64_t completed = 0;
        return result(collect(queue, completed, queue.submitted));
    };
    const auto flushBatch = [&](bool wait = true) -> DeviceReply {
        for (auto &entry : activeQueries)
            if (!closeSpan(entry.second)) return failure(E_OUTOFMEMORY);
        const auto submitted = submit(!wait);
        if (submitted.status) return submitted;
        batch = {};
        combined = false;
        if (!wait) {
            batch.updates = std::move(encoder.updates);
            batch.offsets.swap(encoder.offsets);
            copies.swap(encoder.copies);
            pending.dispatches.reserve(available.size());
        }
        for (const auto &entry : activeQueries) ++counters[entry.second.index].active;
        return wait ? drain() : DeviceReply{};
    };
    std::shared_ptr<Buffer> staging;
    const auto readArguments = [&](const std::shared_ptr<Buffer> &inputBuffer, UINT64 offset, UINT64 bytes,
                                   const std::byte *&data) -> DeviceReply {
        if (offset > inputBuffer->bytes || bytes > inputBuffer->bytes - offset) return failure(E_INVALIDARG);
        const auto src = inputBuffer->offset + offset;
        if (inputBuffer->backing->storage && copies.empty()) {
            const auto ready = drain();
            if (ready.status) return ready;
            data = inputBuffer->backing->storage + src;
            return {};
        }
        const auto hr = stagingBuffer(bytes, staging);
        if (FAILED(hr)) return failure(hr);
        auto &copy = copies.emplace_back();
        copy.source = inputBuffer;
        copy.destination = staging;
        copy.region = {src, 0, bytes};
        const auto submitted = flushBatch();
        if (submitted.status) return submitted;
        data = staging->backing->storage;
        return {};
    };
    std::shared_ptr<const RootSignature> computeSignature, graphicsSignature;
    std::shared_ptr<Pipeline> pipeline;
    std::vector<std::byte> computeArguments, graphicsArguments;
    RasterState raster;
    DepthBiasCommand bias{};
    UINT stripCut = 0;
    bool enabled = true;
    RenderTargets targets{};
    std::array<std::shared_ptr<Buffer>, 2> boundHeaps{};
    RootDescriptorTables<std::shared_ptr<Buffer>> computeTables, graphicsTables;
    const auto tableOffset = [](const Buffer &heap, UINT64 address) {
        return descriptorTableOffset(heap.backing->address + heap.offset, heap.descriptorCount, address);
    };
    const auto restoreRayTables = [&](Dispatch &work) {
        return !computeSignature || !computeTables.needsRestore(computeSignature->arguments, work.arguments) ||
            computeTables.restore(*computeSignature, work.arguments, work.heaps, tableOffset);
    };
    const auto samplerBudget = samplerLimit();
    std::unordered_set<const Buffer *> samplerHeaps;
    UINT64 samplerSlots = 0;
    constexpr VkImageSubresourceLayers color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    std::vector<const ImageView *> bufferTargets;
    const auto transferTarget = [&](const ImageView &view, bool load) {
        auto &copy = copies.emplace_back();
        if (load) {
            copy.source = view.buffer;
            copy.to = view.texture;
        } else {
            copy.from = view.texture;
            copy.destination = view.buffer;
        }
        copy.footprint = {view.bufferOffset, 0, 0, color, {}, {view.elementCount, 1, 1}};
    };
    const auto append = [&](Copy &&op) {
        if (!op.attachment || !op.rectangles.empty())
            for (const auto *target : bufferTargets) transferTarget(*target, true);
        copies.push_back(std::move(op));
        for (const auto *target : bufferTargets) transferTarget(*target, false);
        bufferTargets.clear();
    };
    const auto transformWords = [&](Copy &copy, UINT count, WordTransform mode) -> DeviceReply {
        UINT words = count;
        if (copy.packedDepthBytes) {
            const bool wide = copy.packedDepthBytes == 8;
            if (copy.from) mode = wide ? WordTransform::Pack32 : WordTransform::Pack24;
            else mode = wide ? WordTransform::Unpack32 : WordTransform::Unpack24;
            count = (count + 3) / 4;
            words = count * (wide ? 13 : 9);
        }
        auto &program = wordTransforms[static_cast<size_t>(mode)];
        if (!program) {
            auto native = std::make_shared<Pipeline>(*this);
            native->transform = mode;
            auto shader = transformWordsShader(mode);
            const auto built = buildCompute(*native, shader);
            if (built.status) return built;
            program = std::move(native);
        }
        const auto groups = (count + 63) / 64;
        const auto x = std::min(groups, physicalLimits.maxComputeWorkGroupCount[0]);
        if (!x || (groups - 1) / x >= physicalLimits.maxComputeWorkGroupCount[1]) return failure(E_INVALIDARG);
        scratchCount = std::max(scratchCount, (words + 1) / 2);
        Dispatch work{program, {0, x, 1 + (groups - 1) / x, 1, 0}};
        const UINT parameters[] = {count, x * 64};
        work.arguments.resize(sizeof(parameters));
        std::memcpy(work.arguments.data(), parameters, sizeof(parameters));
        copy.dispatch = pending.dispatches.size();
        pending.dispatches.push_back(std::move(work));
        return {};
    };
    const auto transformImage = [&](Copy op, WordTransform mode) -> DeviceReply {
        const auto width = op.image.extent.width, height = op.image.extent.height;
        const auto rows = std::min(height, 1024u * 1024 / width);
        if (op.packedDepthBytes && op.image.extent.depth != 1) return failure(E_INVALIDARG);
        if (!rows) return failure(DXGI_ERROR_UNSUPPORTED);
        op.planeRowBytes = 0;
        for (UINT y = 0; y < height; y += rows) {
            op.image.extent.height = std::min(rows, height - y);
            const UINT pixels = width * op.image.extent.height;
            const auto converted = transformWords(op, pixels, mode);
            if (converted.status) return converted;
            if (op.to && !op.packedDepthBytes) op.footprint = {0, 0, 0, op.image.dstSubresource, op.image.dstOffset, op.image.extent};
            copies.push_back(op);
            op.image.srcOffset.y += INT(rows);
            op.image.dstOffset.y += INT(rows);
            op.footprint.bufferOffset += VkDeviceSize(rows) * op.footprint.bufferRowLength *
                (op.packedDepthBytes ? op.packedDepthBytes : sizeof(UINT));
        }
        return {};
    };
    const auto convertStrip = [&] {
        return stripCut == D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF &&
            (raster.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP ||
             raster.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ||
             raster.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ ||
             raster.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ ||
             raster.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLEFAN);
    };
    std::shared_ptr<GraphProgram> graph;
    WorkGraphSetProgramCommand graphBinding{};
    std::shared_ptr<StateObject> rayState;
    const auto recordRays = [&](const RaytracingDispatchCommand &command) -> DeviceReply {
        if (!rayState || command.reserved) return failure(E_INVALIDARG);
        if (!command.width || !command.height || !command.depth) return {};
        const auto plane = UINT64(command.width) * command.height;
        if (plane > D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS ||
            command.depth > D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS / plane) return {};
        if (!command.rayGeneration || command.rayGenerationBytes < sizeof(ShaderIdentifierWire) ||
            command.rayGenerationBytes > D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE) return failure(E_INVALIDARG);
        const RaytracingShaderTableWire tables[] = {
            {command.rayGeneration, command.rayGenerationBytes, 0},
            command.miss, command.hit, command.callable};
        constexpr UINT kinds[] = {state_object::rayGenerationKind, state_object::missKind,
            state_object::groupKind, state_object::callableKind};
        VkDeviceSize total = 0;
        for (const auto &table : tables) {
            if (!table.bytes) continue;
            if (!table.address ||
                table.stride % D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT ||
                table.stride > rayLimits.maxShaderGroupStride || table.bytes < std::max<UINT64>(table.stride, sizeof(ShaderIdentifierWire)) ||
                table.bytes > maximumAllocation - total) return failure(E_INVALIDARG);
            total = (total + table.bytes + 63) & ~UINT64_C(63);
            if (total > maximumAllocation) return failure(E_OUTOFMEMORY);
        }
        std::shared_ptr<Buffer> tableBuffer;
        const auto hr = stagingBuffer(total, tableBuffer);
        if (FAILED(hr)) return failure(hr);
        Dispatch work{};
        work.dimensions = {0, command.width, command.height, command.depth};
        work.arguments = computeArguments;
        work.heaps = boundHeaps;
        if (!restoreRayTables(work)) return failure(E_INVALIDARG);
        work.rays = std::make_unique<RayDispatch>();
        auto &rays = *work.rays;
        const UINT dimensions[] = {command.width, command.height, command.depth};
        auto remaining = rayLimits.maxRayDispatchInvocationCount;
        for (UINT i = 0; i < rays.tile.size(); ++i) {
            const auto limit = UINT64(physicalLimits.maxComputeWorkGroupCount[i]) * physicalLimits.maxComputeWorkGroupSize[i];
            rays.tile[i] = static_cast<UINT>(std::min<UINT64>({dimensions[i], limit, remaining}));
            if (!rays.tile[i]) return failure(DXGI_ERROR_UNSUPPORTED);
            remaining /= rays.tile[i];
        }
        auto *storage = tableBuffer->backing->storage + tableBuffer->offset;
        const auto start = tableBuffer->backing->address + tableBuffer->offset;
        VkDeviceSize offset = 0;
        for (UINT i = 0; i < std::size(tables); ++i) {
            const auto &table = tables[i];
            if (!table.bytes) continue;
            VkDescriptorBufferInfo info{};
            const auto buffer = resolveAddress(table.address, table.bytes, info);
            if (!buffer) return failure(E_INVALIDARG);
            const std::byte *records = nullptr;
            const auto status = readArguments(buffer, info.offset - buffer->offset, table.bytes, records);
            if (status.status) return status;
            std::memcpy(storage + offset, records, table.bytes);
            const auto mask = VkDeviceSize(rayLimits.shaderGroupHandleAlignment - 1);
            const auto size = i ? table.bytes : (table.bytes + mask) & ~mask;
            rays.regions[i] = {start + offset, i ? table.stride : size, size};
            const auto stride = table.stride ? table.stride : table.bytes;
            for (UINT64 j = 0; j <= table.bytes - stride; j += stride) {
                auto *record = storage + offset + j;
                ShaderIdentifierWire id{};
                std::memcpy(&id, record, sizeof(id));
                if (!i) {
                    const auto found = rayState->programs.find(id.shader);
                    if (found == rayState->programs.end()) return failure(E_INVALIDARG);
                    work.pipeline = found->second;
                    if (!work.pipeline->root->accepts(computeSignature.get()) || work.pipeline->pushBytes > work.arguments.size())
                        return failure(E_INVALIDARG);
                    rays.records.resize(work.pipeline->rays->groups.size());
                }
                const auto &program = *work.pipeline->rays;
                const auto group = program.indices.find(id.shader);
                if (group == program.indices.end() || program.kinds[group->second] != kinds[i]) {
                    std::memset(record, 0, sizeof(id));
                    continue;
                }
                const auto &local = program.localRoots[group->second];
                if (local && local->argumentBytes > stride - sizeof(id)) return failure(E_INVALIDARG);
                rays.records[group->second].push_back(record + sizeof(id));
            }
            offset = (offset + table.bytes + 63) & ~UINT64_C(63);
        }
        if (!work.pipeline) return failure(E_INVALIDARG);
        const auto specialized = specializeDispatch(pending, work);
        if (specialized.status) return specialized;
        auto &variant = work.instance();
        if (!variant.native) {
            const auto linked = createRays(*work.pipeline, variant);
            if (linked.status) return linked;
        }
        const auto &handles = variant.groupHandles;
        for (UINT i = 0; i < rays.records.size(); ++i) {
            const auto &local = work.pipeline->rays->localRoots[i];
            const auto &rows = rays.records[i];
            for (UINT row = 0; row < rows.size(); ++row) {
                auto *args = rows[row];
                std::memcpy(args - sizeof(ShaderIdentifierWire), &handles[i], sizeof(ShaderIdentifierWire));
                if (local)
                    for (const auto &parameter : local->arguments)
                        if (parameter.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
                            std::memcpy(args + parameter.offset, &row, sizeof(row));
            }
        }
        pending.buffers.push_back(std::move(tableBuffer));
        Copy op{};
        op.dispatch = pending.dispatches.size();
        pending.dispatches.push_back(std::move(work));
        append(std::move(op));
        return {};
    };
    const auto recordOne = [&](std::shared_ptr<Pipeline> selected, CommandOpcode opcode, const std::byte *data, UINT64 extent,
                                const Indirect &indirect) -> DeviceReply {
        Copy op{};
        const bool mesh = opcode == CommandOpcode::DispatchMesh;
        if (mesh || opcode == CommandOpcode::DrawInstanced || opcode == CommandOpcode::DrawIndexedInstanced) {
            const auto expected = mesh ? sizeof(TripleCommand) :
                opcode == CommandOpcode::DrawInstanced ? sizeof(DrawCommand) : sizeof(DrawIndexedCommand);
            if (!indirect.arguments && extent != expected) return failure(E_INVALIDARG);
            if (!selected || !selected->graphics || (!mesh && raster.topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)) return {};
            if (mesh != bool(selected->graphics->mesh)) return failure(E_INVALIDARG);
            if (raster.topology >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ &&
                raster.topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ) {
                const auto &variants = selected->graphics->topologyVariants;
                const auto variant = variants.find(VertexAdjacencyVariantKey);
                if (variant != variants.end()) selected = variant->second;
            }
            if (selected->graphics->hull && raster.topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
                raster.topology <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) {
                const auto count = static_cast<UINT>(raster.topology - D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1);
                if (count != selected->graphics->patchInput) {
                    const auto variant = selected->graphics->topologyVariants.find(count);
                    if (variant == selected->graphics->topologyVariants.end()) return failure(E_INVALIDARG);
                    selected = variant->second;
                }
            }
            if (!selected->root->accepts(graphicsSignature.get())) return failure(E_INVALIDARG);
            auto &original = *selected->graphics;
            if (original.multipleFeedbackSlots()) {
                const auto mask = original.feedbackSlots & raster.boundStreamOutputMask();
                if (mask && mask != original.feedbackSlots) {
                    auto &variant = original.feedbackVariants[mask];
                    if (!variant) {
                        auto pipeline = std::make_shared<Pipeline>(*this);
                        pipeline->root = selected->root;
                        pipeline->graphics = std::make_unique<GraphicsState>();
                        auto &graphics = *pipeline->graphics;
                        graphics.description = original.description;
                        graphics.feedbackSlots = mask;
                        graphics.stages = original.stages;
                        auto &wire = graphics.description.streamOutput;
                        const auto end = std::remove_if(wire.entries, wire.entries + wire.count,
                            [mask](const auto &entry) { return !(mask & (1u << entry.slot)); });
                        wire.count = static_cast<UINT>(end - wire.entries);
                        const auto built = graphicsPipeline(*pipeline);
                        if (built.status) return built;
                        graphics.stages = {};
                        variant = std::move(pipeline);
                    }
                    selected = variant;
                }
            }
            DrawStorage storage;
            if (available.empty()) {
                storage.draw = std::make_unique<Draw>();
            } else {
                storage = std::move(available.back());
                available.pop_back();
                storage.draw->reset();
            }
            auto &draw = storage.draw;
            draw->stripCut = stripCut;
            draw->depthBias = bias.bias;
            draw->biasClamp = bias.clamp;
            draw->slopeBias = bias.slope;
            draw->indexedDraw = opcode == CommandOpcode::DrawIndexedInstanced;
            TripleCommand group{};
            if (!indirect.arguments && mesh) {
                std::memcpy(&group, data, sizeof(group));
                if (!group.first || !group.second || !group.third) return {};
                const auto task = selected->graphics->amplification != VK_NULL_HANDLE;
                const auto *limit = task ? meshProperties.maxTaskWorkGroupCount : meshProperties.maxMeshWorkGroupCount;
                const auto total = task ? meshProperties.maxTaskWorkGroupTotalCount : meshProperties.maxMeshWorkGroupTotalCount;
                if (group.first > limit[0] || group.second > limit[1] || group.third > limit[2] ||
                    UINT64(group.first) * group.second > std::min(total, MeshDispatchMaximumGroups) / group.third)
                    return failure(E_INVALIDARG);
            } else if (!indirect.arguments && !draw->indexedDraw) {
                DrawCommand value{};
                std::memcpy(&value, data, sizeof(value));
                if (!value.draw.InstanceCount || !value.draw.VertexCountPerInstance) return {};
                draw->direct = value.draw;
            } else if (!indirect.arguments) {
                DrawIndexedCommand value{};
                std::memcpy(&value, data, sizeof(value));
                if (!value.draw.InstanceCount || !value.draw.IndexCountPerInstance) return {};
                draw->indexed = value.draw;
            }
            draw->remappedIndices = draw->indexedDraw && convertStrip() && raster.index.Format == DXGI_FORMAT_R32_UINT &&
                raster.index.BufferLocation && raster.index.SizeInBytes;
            const auto firstTarget = pending.textures.size();
            storage.arguments = graphicsArguments;
            Dispatch work{std::move(selected), group, std::move(storage.arguments), boundHeaps, VK_NULL_HANDLE, std::move(draw), indirect};
            const auto specialized = specializeDispatch(pending, work);
            if (specialized.status) return specialized;
            const auto prepared = prepareDraw(*work.pipeline, work.instance(), raster, targets, *work.draw, pending, bufferTargets);
            if (prepared.status) return prepared;
            auto &indexed = *work.draw;
            if (indexed.remappedIndices) {
                auto &conversion = copies.emplace_back();
                conversion.indexSource = indexed.index;
                const UINT count = indexed.indexed.IndexCountPerInstance;
                conversion.region = {indexed.indexOffset + VkDeviceSize(indexed.indexed.StartIndexLocation) * 4, 0,
                                     VkDeviceSize(count) * 4};
                const auto converted = transformWords(conversion, count, WordTransform::StripCut);
                if (converted.status) return converted;
                indexed.indexed.BaseVertexLocation = static_cast<INT>(UINT(indexed.indexed.BaseVertexLocation) - StripCutBias);
                indexed.indexed.StartIndexLocation = 0;
                indexed.indexOffset = 0;
            }
            op.dispatch = pending.dispatches.size();
            if (!recordCounters(op, true, mesh)) return failure(E_OUTOFMEMORY);
            if (work.pipeline->graphics->description.pipelineFlags & NativeViewShaderRouting) {
                const UINT routing[] = {std::max(1u, work.draw->layers), static_cast<UINT>(raster.viewports.size())};
                const auto offset = work.pipeline->root->argumentBytes;
                work.arguments.resize(offset + sizeof(routing));
                std::memcpy(work.arguments.data() + offset, routing, sizeof(routing));
            } else if (work.pipeline->graphics->description.pipelineFlags & NativeLineExpansion) {
                const auto offset = work.pipeline->root->argumentBytes;
                work.arguments.resize(offset + rasterViewportCount * 4 * sizeof(float));
                for (size_t i = 0; i < raster.viewports.size() && i < rasterViewportCount; ++i) {
                    const auto &vp = raster.viewports[i];
                    const float area[] = {vp.Width, vp.Height, vp.TopLeftX, vp.TopLeftY};
                    std::memcpy(work.arguments.data() + offset + i * sizeof(area), area, sizeof(area));
                }
            }
            for (auto i = firstTarget; i < pending.textures.size(); ++i)
                work.stage(pending.textures[i].get(), true);
            pending.dispatches.push_back(std::move(work));
        } else if (opcode == CommandOpcode::Dispatch) {
            TripleCommand group{};
            if (!indirect.arguments && extent != sizeof(group)) return failure(E_INVALIDARG);
            if (!selected || selected->graphics) return {};
            if (!selected->root->accepts(computeSignature.get())) return failure(E_INVALIDARG);
            if (!indirect.arguments) {
                std::memcpy(&group, data, sizeof(group));
                if (!group.first || !group.second || !group.third ||
                    !ASB_D3D12_VALID_COMPUTE_GRID(group.first, group.second, group.third,
                                                  D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)) return {};
                const auto &limit = physicalLimits.maxComputeWorkGroupCount;
                if (group.first > limit[0] || group.second > limit[1] || group.third > limit[2]) return {};
            }
            op.dispatch = pending.dispatches.size();
            if (!recordCounters(op, false)) return failure(E_OUTOFMEMORY);
            Dispatch work{std::move(selected), group, computeArguments, boundHeaps, VK_NULL_HANDLE, {}, indirect};
            if (work.pipeline->usesInlineRaytracing && !restoreRayTables(work)) return failure(E_INVALIDARG);
            const auto specialized = specializeDispatch(pending, work);
            if (specialized.status) return specialized;
            pending.dispatches.push_back(std::move(work));
        }
        append(std::move(op));
        return {};
    };
    const auto recordWork = [&](CommandOpcode opcode, const std::byte *data, UINT64 extent,
                                const Indirect &indirect) -> DeviceReply {
        if (!pipeline || !pipeline->views.count) return recordOne(pipeline, opcode, data, extent, indirect);
        for (UINT i = 0; i < pipeline->views.count; ++i) {
            if ((pipeline->views.flags & 1) && !(raster.viewMask & (1u << i))) continue;
            const auto reply = recordOne(pipeline->children[i], opcode, data, extent, indirect);
            if (reply.status) return reply;
        }
        return {};
    };
    const auto bufferFor = [&](ObjectId id) -> std::shared_ptr<Buffer> {
        const auto it = buffers.find(id);
        return it == buffers.end() || !it->second->available() || it->second->anchor || it->second->completion || it->second->heap ? nullptr : it->second;
    };
    const auto textureFor = [&](ObjectId id) -> std::shared_ptr<Texture> {
        const auto it = textures.find(id);
        return it == textures.end() || !it->second->available() ? nullptr : it->second;
    };
    const auto prepare = [&](const CopyTextureCommand &cmd, Copy &copy) {
        auto src = cmd.source;
        auto dst = cmd.destination;
        if (readOnly.count(dst.resource)) return false;
        if (src.layout == 0x40) copy.from = textureFor(src.resource);
        if (dst.layout == 0x40) copy.to = textureFor(dst.resource);
        if ((!copy.from && !copy.to) || cmd.hasBox > 1) return false;
        src.format = textureBitStorageFormat(static_cast<DXGI_FORMAT>(src.format), copy.from ? copy.from->flags : 0);
        dst.format = textureBitStorageFormat(static_cast<DXGI_FORMAT>(dst.format), copy.to ? copy.to->flags : 0);
        const auto select = [](TextureCopyLocation &loc, std::shared_ptr<Texture> &texture,
                               VkImageSubresourceLayers &layers) {
            if (!texture) return loc.layout != 0x40;
            const auto count = UINT64(texture->levels) * texture->layers;
            if (texture->chroma) {
                if (loc.format != texture->planarFormat || loc.offset >= count * 2) return false;
                if (loc.offset >= count) {
                    texture = texture->chroma;
                    loc.offset -= count;
                }
                loc.format = texture->format;
            }
            const auto plane = loc.offset / count;
            const VkImageAspectFlags aspect = plane ? VK_IMAGE_ASPECT_STENCIL_BIT :
                texture->aspects & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            if (plane > 1 || !(texture->aspects & aspect) || loc.format != texture->format) return false;
            layers = {aspect, UINT(loc.offset % texture->levels), UINT(loc.offset % count / texture->levels), 1};
            return true;
        };
        auto &image = copy.image;
        if (!select(src, copy.from, image.srcSubresource) || !select(dst, copy.to, image.dstSubresource)) return false;
        const auto &texture = copy.from ? copy.from : copy.to;
        const auto aspect = (copy.from ? image.srcSubresource : image.dstSubresource).aspectMask;
        const auto planeFormat = copyPlaneFormat(texture->format, aspect);
        const auto descriptor = imageFormat(planeFormat);
        auto bytes = descriptor.bytes;
        if (!bytes) return false;
        if (!copy.from || !copy.to) {
            const auto &raw = copy.from ? dst : src;
            if (raw.layout == PackedDepthStencilCopyLayout) {
                bytes = packedDepthStencilBytes(raw.format);
                if (!bytes || bytes != packedDepthStencilBytes(texture->format) || aspect != VK_IMAGE_ASPECT_DEPTH_BIT ||
                    texture->type == VK_IMAGE_TYPE_3D || raw.offset % sizeof(UINT)) return false;
                copy.packedDepthBytes = bytes;
            } else if (!copyCompatible(planeFormat, raw.format)) return false;
        }
        const auto srcFormat = imageFormat(src.format), dstFormat = imageFormat(dst.format);
        UINT64 slicePitch = 0;
        const auto valid = [&](const TextureCopyLocation &loc, const std::shared_ptr<Texture> &resource,
                               const ImageFormat &format, const VkImageSubresourceLayers &layers, VkExtent3D &size) {
            if (resource) {
                size = {std::max(1u, resource->width >> layers.mipLevel), std::max(1u, resource->height >> layers.mipLevel),
                        std::max(1u, resource->depth >> layers.mipLevel)};
                return true;
            }
            if ((loc.layout != 1 && loc.layout != 2 && loc.layout != PackedDepthStencilCopyLayout) || !loc.physicalWidth || !loc.physicalHeight ||
                !loc.physicalDepth || !loc.rowPitch || loc.rowPitch % bytes) return false;
            auto columns = loc.physicalWidth, rows = loc.physicalHeight;
            auto width = loc.width;
            const auto fits = [&] {
                return columns <= loc.rowPitch / bytes && (!loc.slicePitch ||
                       (UINT64(rows) - 1) * loc.rowPitch + UINT64(columns) * bytes <= loc.slicePitch);
            };
            if (hevcSurfaceChroma(loc.format) == 2) {
                if (loc.layout == 2) {
                    if (!width || (width & 1)) return false;
                    width /= 2;
                    columns = width;
                } else if (!fits() && !(columns & 1)) columns /= 2;
            }
            if (!fits() && format.block > 1 && loc.layout == 1 && loc.slicePitch) {
                columns = format.blocks(columns);
                rows = format.blocks(rows);
            }
            if (!fits() || columns > UINT32_MAX / format.block || rows > UINT32_MAX / format.block) return false;
            slicePitch = loc.slicePitch ? loc.slicePitch : UINT64(loc.rowPitch) * rows;
            size = {columns * format.block, rows * format.block, loc.physicalDepth};
            if (loc.layout == 2 || loc.layout == PackedDepthStencilCopyLayout) {
                if (!width || width > size.width || !loc.height || loc.height > size.height ||
                    !loc.depth || loc.depth > size.depth) return false;
                size = {width, loc.height, loc.depth};
            }
            return true;
        };
        VkExtent3D source{}, destination{};
        if (!valid(src, copy.from, srcFormat, image.srcSubresource, source) ||
            !valid(dst, copy.to, dstFormat, image.dstSubresource, destination)) return false;
        auto box = cmd.hasBox ? cmd.box : D3D12_BOX{0, 0, 0, source.width, source.height, source.depth};
        auto dstX = cmd.x;
        if (hevcSurfaceChroma(dst.format) == 2) {
            if (dstX & 1) return false;
            dstX /= 2;
        }
        if (cmd.hasBox && hevcSurfaceChroma(src.format) == 2) {
            if ((box.left | box.right) & 1) return false;
            box.left /= 2;
            box.right /= 2;
        }
        const auto axis = [&](UINT begin, UINT end, UINT limit, UINT target, UINT capacity, UINT &extent) {
            if (begin >= end || begin >= limit || target >= capacity ||
                begin % srcFormat.block || target % dstFormat.block ||
                srcFormat.blocks(end) > srcFormat.blocks(limit)) return false;
            const auto length = std::min(end, limit) - begin;
            if (copy.from && end < limit && length % srcFormat.block) return false;
            const auto blocks = srcFormat.blocks(length);
            if (blocks > dstFormat.blocks(capacity - target)) return false;
            const auto written = static_cast<UINT>(std::min<UINT64>(UINT64(blocks) * dstFormat.block, capacity - target));
            if (srcFormat.block == dstFormat.block && copy.to &&
                (copy.from || length % srcFormat.block) && length != written) return false;
            extent = copy.from ? length : written;
            return true;
        };
        if (!axis(box.left, box.right, source.width, dstX, destination.width, image.extent.width) ||
            !axis(box.top, box.bottom, source.height, cmd.y, destination.height, image.extent.height) ||
            box.front >= box.back || box.back > source.depth || cmd.z >= destination.depth ||
            box.back - box.front > destination.depth - cmd.z) return false;
        image.extent.depth = box.back - box.front;
        if (copy.resolve) {
            if (!copy.from || !copy.to || copy.from->samples == VK_SAMPLE_COUNT_1_BIT ||
                copy.to->samples != VK_SAMPLE_COUNT_1_BIT || copy.to->type != VK_IMAGE_TYPE_2D) return false;
        } else if ((copy.from ? copy.from->samples : VK_SAMPLE_COUNT_1_BIT) !=
                   (copy.to ? copy.to->samples : VK_SAMPLE_COUNT_1_BIT)) return false;
        image.srcOffset = {static_cast<int>(box.left), static_cast<int>(box.top), static_cast<int>(box.front)};
        image.dstOffset = {static_cast<int>(dstX), static_cast<int>(cmd.y), static_cast<int>(cmd.z)};
        if (copy.from && copy.to) {
            if (!copy.resolve && !copy.prepareImageTransfer()) return false;
            if (copy.from == copy.to && src.offset == dst.offset &&
                box.left < dstX + image.extent.width && dstX < box.right &&
                box.top < cmd.y + image.extent.height && cmd.y < box.bottom &&
                box.front < cmd.z + image.extent.depth && cmd.z < box.back) return false;
            return copy.from->type == copy.to->type || maintenance5 ||
                (copy.from->type != VK_IMAGE_TYPE_1D && copy.to->type != VK_IMAGE_TYPE_1D);
        }
        const auto &loc = copy.from ? dst : src;
        auto &buffer = copy.from ? copy.destination : copy.source;
        buffer = bufferFor(loc.resource);
        if (!buffer || loc.offset > buffer->bytes) return false;
        const auto block = copy.from ? dstFormat.block : srcFormat.block;
        const auto x = (copy.from ? dstX : box.left) / block;
        const auto y = (copy.from ? cmd.y : box.top) / block;
        const auto z = copy.from ? cmd.z : box.front;
        const auto start = UINT64(y) * loc.rowPitch + UINT64(x) * bytes;
        const auto length = UINT64(descriptor.blocks(image.extent.height) - 1) * loc.rowPitch +
                            UINT64(descriptor.blocks(image.extent.width)) * bytes;
        const auto remaining = buffer->bytes - loc.offset;
        if (start > remaining || length > remaining - start ||
            UINT64(z) + image.extent.depth - 1 > (remaining - start - length) / slicePitch) return false;
        auto &footprint = copy.footprint;
        footprint.bufferOffset = buffer->offset + loc.offset + start + z * slicePitch;
        footprint.bufferRowLength = loc.rowPitch / bytes * descriptor.block;
        const auto alignment = aspect == VK_IMAGE_ASPECT_COLOR_BIT ? bytes : 4;
        if (footprint.bufferOffset % alignment || (image.extent.depth > 1 && slicePitch % alignment)) {
            if (descriptor.block != 1) return false;
            copy.planeRowBytes = VkDeviceSize(image.extent.width) * bytes;
        }
        if (image.extent.depth > 1) {
            if (copy.planeRowBytes || slicePitch % loc.rowPitch || slicePitch / loc.rowPitch > UINT32_MAX / descriptor.block)
                copy.separateSlicePitch = slicePitch;
            else footprint.bufferImageHeight = static_cast<UINT>(slicePitch / loc.rowPitch) * descriptor.block;
        }
        footprint.imageSubresource = copy.from ? image.srcSubresource : image.dstSubresource;
        footprint.imageOffset = copy.from ? image.srcOffset : image.dstOffset;
        footprint.imageExtent = image.extent;
        return true;
    };
    std::optional<VideoDecodeStatistics> decoded;
    for (const auto &range : ranges) {
        if (!range.bytes || range.offset > range.bytes->size() ||
            (range.length != SIZE_MAX && range.length > range.bytes->size() - range.offset))
            return failure(E_INVALIDARG);
        if (range.beginList) {
            if (!pending.dispatches.empty() && activeQueries.empty() && capture == SIZE_MAX) {
                if (!combined && encoder.encoded.valid() &&
                    samplers.size() + fallbackSamplerCount <= samplerBudget &&
                    encoder.encoded.wait_for(std::chrono::seconds(0)) == std::future_status::timeout && directBatch()) {
                    copies.emplace_back();
                    combined = true;
                } else {
                    const auto submitted = flushBatch(false);
                    if (submitted.status) return submitted;
                }
            }
            pipeline.reset();
            graph.reset();
            graphBinding = {};
            enabled = true;
            decoded.reset();
            computeTables.clear();
            graphicsTables.clear();
            computeSignature.reset();
            graphicsSignature.reset();
            computeArguments.clear();
            graphicsArguments.clear();
            raster = {};
            targets = {};
            boundHeaps = {};
        }
        std::size_t offset = range.offset;
        const auto length = range.length == SIZE_MAX ? range.bytes->size() - offset : range.length;
        const auto end = offset + length;
        while (offset < end) {
            std::uint64_t header;
            if (end - offset < sizeof(header))
                return failure(E_INVALIDARG);
            std::memcpy(&header, range.bytes->data() + offset, sizeof(header));
            auto opcode = static_cast<CommandOpcode>(header >> 56);
            const bool graphics = opcode >= CommandOpcode::GraphicsRootConstant &&
                                  opcode <= CommandOpcode::GraphicsRootUnorderedAccess;
            if (graphics)
                opcode = static_cast<CommandOpcode>(static_cast<UINT>(opcode) -
                    (static_cast<UINT>(CommandOpcode::GraphicsRootConstant) - static_cast<UINT>(CommandOpcode::ComputeRootConstant)));
            auto &signature = graphics ? graphicsSignature : computeSignature;
            auto &arguments = graphics ? graphicsArguments : computeArguments;
            auto &tables = graphics ? graphicsTables : computeTables;
            const auto extent = header & UINT64_C(0x00ffffffffffffff);
            if (extent < sizeof(header) || extent > end - offset) return failure(E_INVALIDARG);
            const auto *data = range.bytes->data() + offset;
            offset += extent;
            if (!enabled) {
                switch (opcode) {
                case CommandOpcode::DrawAuto:
                case CommandOpcode::DrawInstanced:
                case CommandOpcode::DrawIndexedInstanced:
                case CommandOpcode::DispatchMesh:
                case CommandOpcode::DispatchRays:
                case CommandOpcode::DispatchGraph:
                case CommandOpcode::Dispatch:
                case CommandOpcode::CopyTextureRegion:
                case CommandOpcode::CopyBufferRegion:
                case CommandOpcode::AtomicCopyBufferRegion:
                case CommandOpcode::GDeflate:
                case CommandOpcode::CopyResource:
                case CommandOpcode::CopyTiles:
                case CommandOpcode::GenerateMips:
                case CommandOpcode::ProcessVideo:
                case CommandOpcode::ColorBlit:
                case CommandOpcode::ResolveSubresource:
                case CommandOpcode::ResolveSubresourceRegion:
                case CommandOpcode::ClearDepthStencilView:
                case CommandOpcode::ClearRenderTargetView:
                case CommandOpcode::ClearUnorderedAccessViewUint:
                case CommandOpcode::ClearUnorderedAccessViewFloat:
                    continue;
                default: break;
                }
            }
            if (opcode == CommandOpcode::DrawAuto) {
                if (extent != sizeof(DrawAutoCommand)) return failure(E_INVALIDARG);
                DrawAutoCommand command{};
                std::memcpy(&command, data, sizeof(command));
                const auto input = bufferFor(command.buffer);
                const auto counter = bufferFor(command.counter);
                if (!input || !counter || !command.stride || command.offset >= input->bytes ||
                    counter->bytes < sizeof(UINT) || counter->offset % 4) return failure(E_INVALIDARG);
                if (!drawIndirectByteCount || command.stride > feedbackLimits.maxTransformFeedbackBufferDataStride)
                    return failure(DXGI_ERROR_UNSUPPORTED);
                Indirect indirect{};
                indirect.arguments = counter->backing->native;
                indirect.offset = counter->offset;
                indirect.countOffset = command.offset;
                indirect.stride = command.stride;
                indirect.byteCount = true;
                const auto recorded = recordWork(CommandOpcode::DrawInstanced, data, extent, indirect);
                if (recorded.status) return recorded;
                continue;
            }
            if (opcode == CommandOpcode::DrawInstanced || opcode == CommandOpcode::DrawIndexedInstanced ||
                opcode == CommandOpcode::Dispatch || opcode == CommandOpcode::DispatchMesh) {
                const auto recorded = recordWork(opcode, data, extent, {});
                if (recorded.status) return recorded;
                continue;
            }
            if (opcode == CommandOpcode::SetWorkGraphProgram) {
                if (extent != sizeof(graphBinding)) return failure(E_INVALIDARG);
                std::memcpy(&graphBinding, data, sizeof(graphBinding));
                const auto &id = graphBinding.identifier;
                const auto state = stateObjects.find(id.object);
                if (id.tag != workGraphProgramTag || id.device != deviceId || state == stateObjects.end() ||
                    id.index >= state->second->workGraphs.size()) return failure(E_INVALIDARG);
                graph = state->second->workGraphs[id.index];
                continue;
            }
            if (opcode == CommandOpcode::DispatchGraph) {
                if (!graph || !graph->queueLayout) return failure(E_INVALIDARG);
                for (const auto &root : graph->globalRoots)
                    if (root && !root->accepts(computeSignature.get())) return failure(E_INVALIDARG);
                const auto recorded = recordGraph(batch, *graph, graphBinding, data, extent, readArguments,
                    flushBatch, computeArguments, boundHeaps);
                if (recorded.status) return recorded;
                continue;
            }
            if (opcode == CommandOpcode::SetPipelineState1) {
                ObjectCommand command{};
                if (extent != sizeof(command)) return failure(E_INVALIDARG);
                std::memcpy(&command, data, sizeof(command));
                const auto state = stateObjects.find(command.object);
                if (state == stateObjects.end() || state->second->type != state_object::pipelineType)
                    return failure(E_INVALIDARG);
                rayState = state->second;
                continue;
            }
            if (opcode == CommandOpcode::DispatchRays) {
                RaytracingDispatchCommand command{};
                if (extent != sizeof(command)) return failure(E_INVALIDARG);
                std::memcpy(&command, data, sizeof(command));
                const auto recorded = recordRays(command);
                if (recorded.status) return recorded;
                continue;
            }
            if (opcode == CommandOpcode::BuildRaytracingAccelerationStructure ||
                opcode == CommandOpcode::CopyRaytracingAccelerationStructure ||
                opcode == CommandOpcode::EmitRaytracingAccelerationStructurePostbuildInfo) {
                if (!raytracing) return failure(DXGI_ERROR_UNSUPPORTED);
                if (opcode == CommandOpcode::CopyRaytracingAccelerationStructure && copies.empty()) {
                    const auto ready = drain();
                    if (ready.status) return ready;
                }
                const auto recorded = recordAcceleration(batch, opcode, data, extent, readArguments, flushBatch);
                if (recorded.status) return recorded;
                continue;
            }
            if (opcode == CommandOpcode::ExecuteIndirect) {
                ExecuteIndirectCommand command{};
                std::vector<IndirectArgument> descriptors;
                if (!decodeIndirect(data, extent, command, descriptors) || command.reserved ||
                    command.argumentOffset % 4 || command.stride % 4) return failure(E_INVALIDARG);
                const auto action = descriptors.back().type;
                const bool mesh = action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
                const bool rays = action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
                if (!mesh && !rays && action > D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) return failure(E_NOTIMPL);
                const bool compute = rays || action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                const bool indexed = action == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                const UINT size = rays ? sizeof(D3D12_DISPATCH_RAYS_DESC) :
                    mesh ? sizeof(VkDrawMeshTasksIndirectCommandEXT) : compute ? sizeof(VkDispatchIndirectCommand) :
                    indexed ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand);
                const auto &root = compute ? computeSignature : graphicsSignature;
                auto &values = compute ? computeArguments : graphicsArguments;
                if (command.root) {
                    const auto found = roots.find(command.root);
                    if (found == roots.end() || found->second != root) return failure(E_INVALIDARG);
                }
                struct Patch {
                    void *destination;
                    UINT offset, bytes;
                    bool increment;
                };
                std::vector<Patch> patches;
                UINT prefix = 0;
                descriptors.pop_back();
                for (const auto &arg : descriptors) {
                    Patch patch{nullptr, prefix, 0, false};
                    switch (arg.type) {
                    case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                        if (compute || mesh || arg.index >= VertexInputSlots) return failure(E_INVALIDARG);
                        patch.destination = &raster.vertices[arg.index];
                        patch.bytes = sizeof(D3D12_VERTEX_BUFFER_VIEW);
                        break;
                    case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                        if (!indexed) return failure(E_INVALIDARG);
                        patch.destination = &raster.index;
                        patch.bytes = sizeof(D3D12_INDEX_BUFFER_VIEW);
                        break;
                    case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
                    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
                    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
                        if (!command.root || !root) return failure(E_INVALIDARG);
                        const auto field = indirectRootBindingRange(arg, root->arguments, root->arguments.size(), values.size());
                        if (!field.length) return failure(E_INVALIDARG);
                        patch.destination = values.data() + field.location;
                        patch.bytes = field.length;
                        patch.increment = arg.type == D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT;
                        break;
                    }
                    default: return failure(E_INVALIDARG);
                    }
                    if (!patch.increment) {
                        if (patch.bytes > command.stride - prefix) return failure(E_INVALIDARG);
                        prefix += patch.bytes;
                    }
                    patches.push_back(patch);
                }
                const auto input = bufferFor(command.arguments);
                if (!input || command.argumentOffset > input->bytes || size > command.stride - prefix ||
                    !validIndirectExtent(command.maxCount, command.stride, prefix + size, input->bytes - command.argumentOffset))
                    return failure(E_INVALIDARG);
                if (!compute && !mesh && !deviceFeatures.drawIndirectFirstInstance) return failure(DXGI_ERROR_UNSUPPORTED);
                Indirect indirect{};
                indirect.arguments = input->backing->native;
                indirect.offset = input->offset + command.argumentOffset;
                indirect.maximum = enabled ? command.maxCount : 0;
                indirect.stride = command.stride;
                if (indirect.offset % 4) return failure(E_INVALIDARG);
                const bool changesIndex = indexed && std::any_of(patches.begin(), patches.end(),
                    [&](const Patch &patch) { return patch.destination == &raster.index; });
                const bool inspectIndices = indexed &&
                    ((!nullIndexBuffer && (!raster.index.BufferLocation || !raster.index.SizeInBytes || changesIndex)) ||
                     (convertStrip() && (changesIndex || raster.index.Format == DXGI_FORMAT_R32_UINT)));
                const bool readAction = inspectIndices || rays;
                const bool split = readAction || !patches.empty() || (!compute && command.maxCount > 1 &&
                    (!deviceFeatures.multiDrawIndirect || command.maxCount > physicalLimits.maxDrawIndirectCount));
                if (enabled && command.countBuffer) {
                    const auto counter = bufferFor(command.countBuffer);
                    if (!counter || command.countOffset > counter->bytes || counter->bytes - command.countOffset < 4 ||
                        (counter->offset + command.countOffset) % 4) return failure(E_INVALIDARG);
                    const auto countOffset = counter->offset + command.countOffset;
                    if (compute || split || !features12.drawIndirectCount || (mesh && !cmdDrawMeshTasksIndirectCount)) {
                        const std::byte *countData = nullptr;
                        const auto loaded = readArguments(counter, command.countOffset, sizeof(UINT), countData);
                        if (loaded.status) return loaded;
                        UINT count;
                        std::memcpy(&count, countData, sizeof(count));
                        indirect.maximum = std::min(indirect.maximum, count);
                    } else {
                        indirect.count = counter->backing->native;
                        indirect.countOffset = countOffset;
                        pending.buffers.push_back(counter);
                    }
                }
                opcode = mesh ? CommandOpcode::DispatchMesh : compute ? CommandOpcode::Dispatch :
                    indexed ? CommandOpcode::DrawIndexedInstanced : CommandOpcode::DrawInstanced;
                if (!split) {
                    if (!indirect.maximum) continue;
                    pending.buffers.push_back(input);
                    const auto recorded = recordWork(opcode, nullptr, 0, indirect);
                    if (recorded.status) return recorded;
                    continue;
                }
                const auto count = indirect.maximum;
                const std::byte *records = nullptr;
                std::vector<std::byte> rayRecords;
                if ((prefix || readAction) && count) {
                    const auto bytes = UINT64(count - 1) * indirect.stride + prefix + (readAction ? size : 0);
                    const auto loaded = readArguments(input, command.argumentOffset, bytes, records);
                    if (loaded.status) return loaded;
                    if (rays) {
                        rayRecords.assign(records, records + bytes);
                        records = rayRecords.data();
                    }
                }
                pending.buffers.push_back(input);
                indirect.maximum = 1;
                indirect.offset += prefix;
                for (UINT i = 0; i < count; ++i, indirect.offset += indirect.stride) {
                    for (const auto &patch : patches) {
                        if (patch.increment) std::memcpy(patch.destination, &i, sizeof(i));
                        else std::memcpy(patch.destination, records + UINT64(i) * indirect.stride + patch.offset, patch.bytes);
                    }
                    if (rays) {
                        RaytracingDispatchCommand direct{};
                        static_assert(sizeof(direct) == sizeof(D3D12_DISPATCH_RAYS_DESC) + sizeof(direct.header));
                        std::memcpy(&direct.rayGeneration, records + UINT64(i) * indirect.stride + prefix,
                                    offsetof(RaytracingDispatchCommand, reserved) - offsetof(RaytracingDispatchCommand, rayGeneration));
                        const auto recorded = recordRays(direct);
                        if (recorded.status) return recorded;
                        continue;
                    }
                    if (inspectIndices) {
                        DrawIndexedCommand direct{};
                        std::memcpy(&direct.draw, records + UINT64(i) * indirect.stride + prefix, sizeof(direct.draw));
                        const auto recorded = recordWork(opcode, reinterpret_cast<const std::byte *>(&direct), sizeof(direct), {});
                        if (recorded.status) return recorded;
                        continue;
                    }
                    const auto recorded = recordWork(opcode, nullptr, 0, indirect);
                    if (recorded.status) return recorded;
                }
                for (const auto &patch : patches) {
                    if (patch.destination == &raster.index) raster.index = {0, 0, DXGI_FORMAT_R32_UINT};
                    else std::memset(patch.destination, 0, patch.bytes);
                }
                continue;
            }
            if (opcode == CommandOpcode::ClearState || opcode == CommandOpcode::SetPipelineState ||
                opcode == CommandOpcode::SetComputeRootSignature) {
                ObjectCommand object{};
                if (extent != sizeof(object)) return failure(E_INVALIDARG);
                std::memcpy(&object, data, sizeof(object));
                if (opcode == CommandOpcode::SetComputeRootSignature) {
                    const auto found = roots.find(object.object);
                    if (object.object && found == roots.end()) return failure(E_INVALIDARG);
                    const auto next = object.object ? found->second : nullptr;
                    if (next != signature) {
                        signature = next;
                        arguments.resize(next ? next->argumentBytes : 0);
                        tables.reset(next.get(), next ? next->arguments.size() : 0, arguments, boundHeaps, tableOffset);
                    }
                } else {
                    if (opcode == CommandOpcode::ClearState) {
                        raster = {};
                        targets = {};
                        boundHeaps = {};
                        computeTables.clear();
                        graphicsTables.clear();
                        computeSignature.reset();
                        graphicsSignature.reset();
                        rayState.reset();
                        graph.reset();
                        graphBinding = {};
                        computeArguments.clear();
                        graphicsArguments.clear();
                    }
                    const auto found = pipelines.find(object.object);
                    if (object.object && found == pipelines.end()) return failure(E_INVALIDARG);
                    const auto next = object.object ? found->second : nullptr;
                    if (next && next->graphics) {
                        const auto &description = next->graphics->description;
                        if (opcode == CommandOpcode::ClearState || next != pipeline) {
                            bias.bias = rasterDepthBias(description);
                            bias.clamp = description.raster.biasClamp;
                            bias.slope = description.raster.slopeBias;
                        }
                        stripCut = description.stripCut;
                    }
                    if (pipeline != next && samplers.size() + fallbackSamplerCount > samplerBudget &&
                        ((pipeline && !pipeline->staticSamplers.empty()) || (next && !next->staticSamplers.empty())) &&
                        !pending.dispatches.empty()) {
                        const auto submitted = flushBatch();
                        if (submitted.status) return submitted;
                        samplerHeaps.clear();
                        samplerSlots = 0;
                        if (boundHeaps[1]) {
                            samplerHeaps.insert(boundHeaps[1].get());
                            samplerSlots = boundHeaps[1]->descriptorCount;
                        }
                    }
                    pipeline = next;
                }
                continue;
            } else if (opcode == CommandOpcode::RasterDepthBias) {
                if (extent != sizeof(bias) || !pipeline || !pipeline->graphics) return failure(E_INVALIDARG);
                std::memcpy(&bias, data, sizeof(bias));
                if (bias.reserved) return failure(E_INVALIDARG);
                continue;
            } else if (opcode == CommandOpcode::IndexStripCut) {
                SingleCommand cut{};
                if (extent != sizeof(cut) || !pipeline || !pipeline->graphics) return failure(E_INVALIDARG);
                std::memcpy(&cut, data, sizeof(cut));
                const auto &description = pipeline->graphics->description;
                if (cut.reserved || cut.value > 2 ||
                    (!(description.pipelineFlags & DynamicIndexStripCut) && cut.value != description.stripCut))
                    return failure(E_INVALIDARG);
                stripCut = cut.value;
                continue;
            } else if (opcode == CommandOpcode::SetPredication) {
                PredicationCommand predicate{};
                if (extent != sizeof(predicate)) return failure(E_INVALIDARG);
                std::memcpy(&predicate, data, sizeof(predicate));
                enabled = true;
                if (predicate.resource) {
                    const auto source = bufferFor(predicate.resource);
                    if (!source || predicate.reserved || predicate.operation > 1 || predicate.offset % sizeof(UINT64))
                        return failure(E_INVALIDARG);
                    const std::byte *snapshot = nullptr;
                    const auto loaded = readArguments(source, predicate.offset, sizeof(UINT64), snapshot);
                    if (loaded.status) return loaded;
                    UINT64 value;
                    std::memcpy(&value, snapshot, sizeof(value));
                    enabled = predicate.operation ? value == 0 : value != 0;
                }
                continue;
            } else if (opcode == CommandOpcode::OMSetRenderTargets) {
                RenderTargetsCommand command{};
                if (extent < sizeof(command)) return failure(E_INVALIDARG);
                std::memcpy(&command, data, sizeof(command));
                if (command.count > ARRAYSIZE(targets.colors) || (command.depthAccess & ~15u) ||
                    extent != sizeof(command) + command.count * sizeof(ObjectId)) return failure(E_INVALIDARG);
                targets = {};
                targets.depthAccess = command.depthAccess;
                const auto bind = [&](ObjectId id, ViewKind kind, RenderTargets::Slot &slot) {
                    if (!id) return true;
                    const auto it = imageViews.find(id);
                    if (it == imageViews.end() || it->second.kind != kind) return false;
                    slot = {id, &it->second, it->second.extent()};
                    return true;
                };
                if (command.depth && (!command.hasDepth || !bind(command.depth, ViewKind::DepthStencil, targets.depth)))
                    return failure(E_INVALIDARG);
                for (UINT i = 0; i < command.count; ++i) {
                    ObjectId id;
                    std::memcpy(&id, data + sizeof(command) + i * sizeof(id), sizeof(id));
                    if (!bind(id, ViewKind::RenderTarget, targets.colors[i])) return failure(E_INVALIDARG);
                }
                if (targets.depth.view) lastDepthFormat = targets.depth.view->format;
                continue;
            } else if (opcode == CommandOpcode::SetDescriptorHeaps) {
                SingleCommand command{};
                if (extent < sizeof(command)) return failure(E_INVALIDARG);
                std::memcpy(&command, data, sizeof(command));
                if (command.value > 2 || extent != sizeof(command) + command.value * sizeof(ObjectId))
                    return failure(E_INVALIDARG);
                decltype(boundHeaps) next{};
                for (UINT i = 0; i < command.value; ++i) {
                    ObjectId id;
                    std::memcpy(&id, data + sizeof(command) + i * sizeof(id), sizeof(id));
                    auto heap = bufferFor(id);
                    if (!heap || heap->descriptorType > 1 || next[heap->descriptorType])
                        return failure(E_INVALIDARG);
                    next[heap->descriptorType] = heap;
                }
                if (next != boundHeaps) {
                    if (computeSignature) computeTables.invalidate(computeSignature->arguments, computeArguments, next);
                    if (graphicsSignature) graphicsTables.invalidate(graphicsSignature->arguments, graphicsArguments, next);
                    boundHeaps = std::move(next);
                }
                const auto &heap = boundHeaps[1];
                if (heap && samplers.size() + fallbackSamplerCount > samplerBudget && !samplerHeaps.count(heap.get())) {
                    if (samplerSlots && samplerSlots + heap->descriptorCount + fallbackSamplerCount > samplerBudget) {
                        if (!pending.dispatches.empty()) {
                            const auto submitted = flushBatch();
                            if (submitted.status) return submitted;
                        }
                        samplerHeaps.clear();
                        samplerSlots = 0;
                    }
                    samplerHeaps.insert(heap.get());
                    samplerSlots += heap->descriptorCount;
                }
                continue;
            } else if (opcode == CommandOpcode::ClearRootArguments) {
                if (extent != sizeof(SingleCommand)) return failure(E_INVALIDARG);
                computeTables.clear();
                graphicsTables.clear();
                std::fill(computeArguments.begin(), computeArguments.end(), std::byte{});
                std::fill(graphicsArguments.begin(), graphicsArguments.end(), std::byte{});
                continue;
            } else if (opcode == CommandOpcode::ComputeRootConstant) {
                TripleCommand value{};
                if (!signature || extent != sizeof(value)) return failure(E_INVALIDARG);
                std::memcpy(&value, data, sizeof(value));
                if (value.first >= signature->arguments.size()) return failure(E_INVALIDARG);
                const auto &arg = signature->arguments[value.first];
                if (arg.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || value.third >= arg.bytes / 4)
                    return failure(E_INVALIDARG);
                std::memcpy(arguments.data() + arg.offset + 4 * value.third, &value.second, 4);
                continue;
            } else if (opcode == CommandOpcode::ComputeRootDescriptorTable ||
                       opcode == CommandOpcode::ComputeRootConstantBuffer ||
                       opcode == CommandOpcode::ComputeRootShaderResource ||
                       opcode == CommandOpcode::ComputeRootUnorderedAccess) {
                RootAddressCommand value{};
                if (!signature || extent != sizeof(value)) return failure(E_INVALIDARG);
                std::memcpy(&value, data, sizeof(value));
                if (value.index >= signature->arguments.size()) return failure(E_INVALIDARG);
                const auto &arg = signature->arguments[value.index];
                if (arg.isTable()) {
                    const auto type = arg.tableHeapType(signature->ranges);
                    if (type > 1) return failure(E_INVALIDARG);
                    const auto &heap = boundHeaps[type];
                    if (value.address && (!heap || tableOffset(*heap, value.address) == UINT64_MAX)) continue;
                    tables.bind(value.index, value.address ? heap : nullptr, value.address);
                }
                if (!arg.writeAddress(arguments, value.address)) return failure(E_INVALIDARG);
                continue;
            } else if (raster.apply(opcode, data, extent)) {
                if (raster.samplePixels > 1) return failure(DXGI_ERROR_UNSUPPORTED);
                continue;
            }
            Copy op{};
            if (opcode == CommandOpcode::ClearUnorderedAccessViewUint ||
                opcode == CommandOpcode::ClearUnorderedAccessViewFloat) {
                ClearUAVCommand clear{};
                if (extent < sizeof(clear)) return failure(E_INVALIDARG);
                std::memcpy(&clear, data, sizeof(clear));
                if (extent != sizeof(clear) + UINT64(clear.count) * sizeof(RECT)) return failure(E_INVALIDARG);
                const bool integer = opcode == CommandOpcode::ClearUnorderedAccessViewUint;
                if (clear.reserved == ClearUAVFeedbackDiscard) {
                    if (!integer || readOnly.count(clear.resource)) return failure(E_INVALIDARG);
                    const auto prepared = prepareFeedback(batch, textureFor(clear.resource), {}, {}, nullptr, &clear);
                    if (prepared.status) return prepared;
                    continue;
                }
                if (!clear.gpuDescriptor || clear.reserved) return failure(E_INVALIDARG);
                const auto rectangle = [&](UINT index) {
                    RECT rect{};
                    std::memcpy(&rect, data + sizeof(clear) + index * sizeof(rect), sizeof(rect));
                    return rect;
                };
                UavClear pattern;
                if ((op.destination = bufferFor(clear.resource))) {
                    const auto &buffer = *op.destination;
                    const BufferDescriptor descriptor{clear.descriptor[0], clear.descriptor[1], clear.descriptor[2]};
                    const auto address = descriptor.address;
                    const auto base = buffer.backing->address + buffer.offset;
                    const auto viewBytes = descriptor.bytes();
                    const auto stride = descriptor.stride();
                    const auto format = descriptor.format();
                    if (!stride || !viewBytes || viewBytes % stride || address < base || address - base > buffer.bytes ||
                        viewBytes > buffer.bytes - (address - base) || !pattern.convert(format, clear, integer) ||
                        (format ? stride != pattern.texelBytes : stride % 4 != 0)) return failure(E_INVALIDARG);
                    op.value.color = pattern.packed;
                    for (UINT i = 0; i < std::max(1u, clear.count); ++i) {
                        UINT64 first = 0, endElement = viewBytes / pattern.texelBytes;
                        if (clear.count) {
                            const auto rect = rectangle(i);
                            first = std::max(0L, rect.left);
                            endElement = std::min<UINT64>(endElement, std::max(0L, rect.right));
                        }
                        if (first >= endElement) continue;
                        op.region.dstOffset = buffer.offset + (address - base) + first * pattern.texelBytes;
                        op.region.size = (endElement - first) * pattern.texelBytes;
                        op.patternBytes = pattern.period();
                        if (op.patternBytes == 4 && !((op.region.dstOffset | op.region.size) & 3)) op.patternBytes = 0;
                        copies.push_back(op);
                    }
                    continue;
                }
                op.to = textureFor(clear.resource);
                const auto found = imageViews.find(clear.descriptor[0]);
                if (!op.to || found == imageViews.end() || found->second.resource != clear.resource ||
                    found->second.kind != ViewKind::UnorderedAccess) return failure(E_INVALIDARG);
                const auto &view = found->second;
                op.to = view.texture;
                const auto storage = op.to->storageFormat(op.to->format);
                if (!pattern.convert(view.format, clear, integer) || pattern.texelBytes != storage.bytes)
                    return failure(DXGI_ERROR_UNSUPPORTED);
                const bool volume = op.to->type == VK_IMAGE_TYPE_3D;
                const auto mipWidth = std::max(1u, op.to->width >> view.firstMip);
                const auto mipHeight = std::max(1u, op.to->height >> view.firstMip);
                const auto width = storage.blocks(mipWidth), height = storage.blocks(mipHeight);
                const auto layers = volume ? 1u : view.sliceCount;
                const auto slice = volume ? 0u : view.firstSlice;
                if (!clear.count && pattern.direct && storage.native == view.nativeFormat &&
                    (!volume || (!view.firstSlice && view.sliceCount == std::max(1u, op.to->depth >> view.firstMip)))) {
                    op.value.color = pattern.color;
                    op.clear = {VK_IMAGE_ASPECT_COLOR_BIT, view.firstMip, 1, slice, layers};
                } else {
                    if (op.to->samples != VK_SAMPLE_COUNT_1_BIT) return failure(DXGI_ERROR_UNSUPPORTED);
                    op.value.color = pattern.packed;
                    op.patternBytes = pattern.period();
                    auto &region = op.footprint;
                    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, view.firstMip, slice, layers};
                    for (UINT i = 0; i < std::max(1u, clear.count); ++i) {
                        const auto rect = clear.count ? rectangle(i) : RECT{0, 0, LONG(width), LONG(height)};
                        const auto x = std::max(0L, rect.left), y = std::max(0L, rect.top);
                        const auto right = std::min<LONG>(width, rect.right), bottom = std::min<LONG>(height, rect.bottom);
                        if (right <= x || bottom <= y) continue;
                        region.imageOffset = {INT(x * storage.block), INT(y * storage.block), volume ? INT(view.firstSlice) : 0};
                        region.imageExtent = {std::min(mipWidth, UINT(right) * storage.block) - UINT(region.imageOffset.x),
                            std::min(mipHeight, UINT(bottom) * storage.block) - UINT(region.imageOffset.y),
                            volume ? view.sliceCount : 1u};
                        op.region.size = UINT64(right - x) * (bottom - y) * view.sliceCount * pattern.texelBytes;
                        copies.push_back(op);
                    }
                    continue;
                }
            } else if (opcode == CommandOpcode::ClearRenderTargetView || opcode == CommandOpcode::ClearDepthStencilView) {
                const bool isColor = opcode == CommandOpcode::ClearRenderTargetView;
                ClearColorCommand c{};
                ClearDepthCommand d{};
                const auto base = isColor ? sizeof(c) : sizeof(d);
                if (extent < base) return failure(E_INVALIDARG);
                if (isColor) std::memcpy(&c, data, base);
                else std::memcpy(&d, data, base);
                const auto count = isColor ? c.count : d.count;
                if (extent != base + UINT64(count) * sizeof(RECT)) return failure(E_INVALIDARG);
                const auto found = imageViews.find(isColor ? c.view : d.view);
                if (found == imageViews.end()) return failure(E_INVALIDARG);
                const auto &view = found->second;
                if (!view.available() || view.kind != (isColor ? ViewKind::RenderTarget : ViewKind::DepthStencil))
                    return failure(E_INVALIDARG);
                op.to = view.texture;
                op.clear = {op.to->aspects, view.firstMip, 1, view.firstSlice, view.sliceCount};
                op.attachment = view.native->primary;
                op.size = view.extent();
                const auto *rects = data + (isColor ? offsetof(ClearColorCommand, reserved) : sizeof(d));
                for (UINT i = 0; i < count; ++i) {
                    RECT rect{};
                    std::memcpy(&rect, rects + i * sizeof(rect), sizeof(rect));
                    const auto x = std::max<LONG>(0, rect.left), y = std::max<LONG>(0, rect.top);
                    const auto right = std::min<LONG>(op.size.width, rect.right);
                    const auto bottom = std::min<LONG>(op.size.height, rect.bottom);
                    if (right > x && bottom > y)
                        op.rectangles.push_back({{{x, y}, {UINT(right - x), UINT(bottom - y)}}, 0, view.sliceCount});
                }
                if (count && op.rectangles.empty()) continue;
                if (view.buffer) bufferTargets.push_back(&view);
                if (isColor) {
                    switch (view.format) {
                    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
                        op.value.color.uint32[0] = DirectX::PackedVector::XMFLOAT3SE(c.color).v;
                        break;
                    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT:
                    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R32G32_UINT:
                    case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT:
                    case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R8G8_UINT:
                    case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT:
                        for (UINT i = 0; i < 4; ++i)
                            op.value.color.uint32[i] = !(c.color[i] > 0) ? 0 :
                                double(c.color[i]) >= UINT32_MAX ? UINT32_MAX : UINT(c.color[i]);
                        break;
                    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT:
                    case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_SINT:
                    case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32_SINT:
                    case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
                        for (UINT i = 0; i < 4; ++i)
                            op.value.color.int32[i] = !(c.color[i] == c.color[i]) ? 0 :
                                double(c.color[i]) >= INT32_MAX ? INT32_MAX :
                                double(c.color[i]) <= INT32_MIN ? INT32_MIN : INT(c.color[i]);
                        break;
                    default: std::memcpy(op.value.color.float32, c.color, sizeof(c.color)); break;
                    }
                } else {
                    if (!d.flags || (d.flags & ~3u) || d.stencil > 255 ||
                        ((d.flags & D3D12_CLEAR_FLAG_DEPTH) && !(d.depth >= 0 && d.depth <= 1)))
                        return failure(E_INVALIDARG);
                    if (!(d.flags & D3D12_CLEAR_FLAG_DEPTH)) op.clear.aspectMask &= ~VK_IMAGE_ASPECT_DEPTH_BIT;
                    if (!(d.flags & D3D12_CLEAR_FLAG_STENCIL)) op.clear.aspectMask &= ~VK_IMAGE_ASPECT_STENCIL_BIT;
                    if (!op.clear.aspectMask) continue;
                    op.value.depthStencil = {d.depth, d.stencil};
                }
            } else if (opcode == CommandOpcode::ProcessVideo) {
                if (extent != sizeof(ProcessVideoCommand)) return failure(E_INVALIDARG);
                ProcessVideoCommand command{};
                std::memcpy(&command, data, sizeof(command));
                op.from = textureFor(command.source);
                op.to = textureFor(command.destination);
                if (!op.from || !op.to || readOnly.count(command.destination)) return failure(E_INVALIDARG);
                auto prepared = prepareVideo(pending, op, command);
                if (prepared.status) return prepared;
            } else if (opcode == CommandOpcode::DecodeAvc || opcode == CommandOpcode::DecodeHevc ||
                       opcode == CommandOpcode::DecodeAv1 || opcode == CommandOpcode::DecodeVp9 || opcode == CommandOpcode::EncodeFrame) {
                const bool decode = opcode != CommandOpcode::EncodeFrame;
                VideoFrame frame;
                EncodeFrameCommand encode{};
                if (decode) {
                    if (!frame.parse(opcode, data, extent)) return failure(E_INVALIDARG);
                } else {
                    if (extent != sizeof(encode)) return failure(E_INVALIDARG);
                    std::memcpy(&encode, data, sizeof(encode));
                }
                const auto found = codecs.find(decode ? frame.decoder : encode.encoder);
                if (found == codecs.end()) return failure(E_INVALIDARG);
                auto &codec = *found->second.codec;
                const auto &description = codec.description;
                const auto videoTexture = [&](ObjectId id, UINT slice) -> std::shared_ptr<Texture> {
                    auto texture = textureFor(id);
                    if (!texture || texture->height < description.height || slice >= texture->layers || texture->staged())
                        return {};
                    if (packedVideoFormat(description.format)) {
                        if (texture->format != description.format || texture->chroma ||
                            texture->width < description.width / (hevcSurfaceChroma(description.format) == 2 ? 2 : 1))
                            return {};
                    } else if (!texture->chroma || texture->planarFormat != description.format ||
                        texture->width < description.width || texture->chroma->staged()) return {};
                    return texture;
                };
                const auto layer = decode ? frame.outputSlice : encode.inputSlice;
                const auto texture = videoTexture(decode ? frame.output : encode.input, layer);
                const auto stream = bufferFor(decode ? frame.bitstream : encode.bitstream);
                const auto streamOffset = decode ? frame.offset : encode.offset, bytes = decode ? frame.bytes : encode.bytes;
                if (!texture || !stream || !bytes || bytes > 64u * 1024 * 1024 || streamOffset > stream->bytes ||
                    bytes > stream->bytes - streamOffset || (decode && readOnly.count(frame.output)) ||
                    decode != (description.direction == VideoDirection::Decode)) return failure(E_INVALIDARG);
                const auto metadataBytes = description.codec == videoFourcc('a','v','0','1') ?
                    sizeof(NativeEncodeAv1Metadata) : sizeof(NativeEncodeMetadata);
                std::shared_ptr<Buffer> metadata;
                std::shared_ptr<Texture> grain;
                if (decode) {
                    if (frame.codec != description.codec) return failure(E_INVALIDARG);
                    for (UINT i = 0; i < frame.referenceCount; ++i)
                        if (!videoTexture(frame.references[i].texture, frame.references[i].slice)) return failure(E_INVALIDARG);
                    if (frame.av1 && frame.av1->grainOutput) {
                        grain = videoTexture(frame.av1->grainOutput, frame.av1->grainSlice);
                        if (!grain || !grain->chroma || readOnly.count(frame.av1->grainOutput)) return failure(E_INVALIDARG);
                        frame.grainY = grain->image;
                        frame.grainUV = grain->chroma->image;
                        frame.grainLayer = frame.av1->grainSlice;
                    }
                } else {
                    metadata = bufferFor(encode.metadata);
                    if (!metadata || readOnly.count(encode.metadata) || readOnly.count(encode.bitstream) ||
                        encode.metadataOffset > metadata->bytes || metadataBytes > metadata->bytes - encode.metadataOffset ||
                        (encode.reference && !videoTexture(encode.reference, encode.referenceSlice)) ||
                        (encode.reconstruction && !videoTexture(encode.reconstruction, encode.reconstructionSlice)))
                        return failure(E_INVALIDARG);
                    const auto start = stream->offset + streamOffset, info = metadata->offset + encode.metadataOffset;
                    if (stream->backing == metadata->backing && start < info + metadataBytes &&
                        info < start + bytes) return failure(E_INVALIDARG);
                }
                decoded.reset();
                if (decode) decoded = VideoDecodeStatistics{VideoDecodeStatus::SkipDisplay, 0,
                    description.frameRateNumerator, description.frameRateDenominator, description.bitRate, 0};
                if (!enabled) continue;
                for (const auto &surface : {texture, grain}) {
                    if (!surface || (surface->initialized && (!surface->chroma || surface->chroma->initialized))) continue;
                    pending.textures.push_back(surface);
                    if (surface->chroma) pending.textures.push_back(surface->chroma);
                }
                if (!copies.empty() || !pending.textures.empty()) {
                    const auto flushed = flushBatch();
                    if (flushed.status) return flushed;
                } else {
                    const auto drained = drain();
                    if (drained.status) return drained;
                }
                if (decode) {
                    const std::byte *input = nullptr;
                    const auto read = readArguments(stream, streamOffset, bytes, input);
                    if (read.status) return read;
                    frame.data = reinterpret_cast<const std::uint8_t *>(input);
                    const auto hr = codec.process(&frame, nullptr, nullptr, nullptr, texture->image,
                        texture->chroma ? texture->chroma->image : VK_NULL_HANDLE, layer);
                    if (FAILED(hr)) return failure(hr);
                    decoded->status = hr == S_OK ? VideoDecodeStatus::Ok : VideoDecodeStatus::Restart;
                } else {
                    std::shared_ptr<Buffer> resultBuffer;
                    const auto allocated = stagingBuffer(bytes + metadataBytes, resultBuffer);
                    if (FAILED(allocated)) return failure(allocated);
                    auto *output = reinterpret_cast<std::uint8_t *>(resultBuffer->backing->storage);
                    const auto hr = codec.process(nullptr, &encode, output,
                        output + metadataBytes, texture->image, texture->chroma->image, layer);
                    if (FAILED(hr)) return failure(hr);
                    NativeEncodeMetadata feedback{};
                    std::memcpy(&feedback, output, sizeof(feedback));
                    if (feedback.bytes > bytes) return failure(E_UNEXPECTED);
                    if (feedback.bytes) {
                        auto &copy = copies.emplace_back();
                        copy.source = resultBuffer;
                        copy.destination = stream;
                        copy.region = {metadataBytes, stream->offset + streamOffset, feedback.bytes};
                    }
                    auto &copy = copies.emplace_back();
                    copy.source = std::move(resultBuffer);
                    copy.destination = metadata;
                    copy.region = {0, metadata->offset + encode.metadataOffset, metadataBytes};
                }
                continue;
            } else if (opcode == CommandOpcode::BeginQuery || opcode == CommandOpcode::EndQuery) {
                QueryCommand q{};
                if (extent != sizeof(q)) return failure(E_INVALIDARG);
                std::memcpy(&q, data, sizeof(q));
                const auto it = queryHeaps.find(q.heap);
                if (it == queryHeaps.end() || !it->second->accepts(q.type) || q.index >= it->second->written.size())
                    return failure(E_INVALIDARG);
                op.query = it->second.get();
                op.first = q.index;
                const bool begin = opcode == CommandOpcode::BeginQuery;
                if (q.type == VideoDecodeStatisticsQuery) {
                    if (begin || !decoded) return failure(E_INVALIDARG);
                    if (!enabled) continue;
                    op.query->statistics[q.index] = *decoded;
                    op.query->written[q.index] = true;
                    continue;
                }
                if (op.query->type != VK_QUERY_TYPE_TIMESTAMP) {
                    const UINT index = op.query->type == VK_QUERY_TYPE_OCCLUSION ? UINT(Occlusion) :
                        op.query->type == VK_QUERY_TYPE_PIPELINE_STATISTICS ? UINT(PipelineStats) :
                        StreamBase + q.type - D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0;
                    if (index >= CounterCount || (index >= StreamBase &&
                        index - StreamBase >= feedbackLimits.maxTransformFeedbackStreams)) return failure(DXGI_ERROR_UNSUPPORTED);
                    auto &counter = counters[index];
                    const QueryKey key{q.heap, q.index};
                    if (begin) {
                        if (!activeQueries.emplace(key, ActiveQuery{q.type, index, counter.count, counters[MeshStats].count, {}}).second)
                            return failure(E_INVALIDARG);
                        ++counter.active;
                    } else {
                        const auto found = activeQueries.find(key);
                        if (found == activeQueries.end() || found->second.type != q.type) return failure(E_INVALIDARG);
                        if (!closeSpan(found->second)) return failure(E_OUTOFMEMORY);
                        resolvedQueries[key] = std::move(found->second.range);
                        activeQueries.erase(found);
                        --counter.active;
                    }
                    continue;
                }
                if (begin) return failure(E_INVALIDARG);
                writes.try_emplace(op.query, op.query->written).first->second[q.index] = true;
                pending.queries.push_back(it->second);
            } else if (opcode == CommandOpcode::ResolveQueryData) {
                ResolveQueryCommand q{};
                if (extent != sizeof(q)) return failure(E_INVALIDARG);
                std::memcpy(&q, data, sizeof(q));
                const auto it = queryHeaps.find(q.heap);
                op.destination = bufferFor(q.destination);
                if (it == queryHeaps.end() || !it->second->accepts(q.type) || !op.destination || q.offset % 8 ||
                    q.offset > op.destination->bytes || q.reserved) return failure(E_INVALIDARG);
                if (!q.count) continue;
                op.query = it->second.get();
                op.first = q.first;
                op.count = q.count;
                const auto last = UINT64(q.first) + q.count;
                if (last > op.query->written.size() ||
                    UINT64(q.count) * op.query->stride > op.destination->bytes - q.offset) return failure(E_INVALIDARG);
                if (q.type == VideoDecodeStatisticsQuery) {
                    if (!enabled) continue;
                    if (readOnly.count(q.destination) ||
                        std::find(op.query->written.begin() + q.first, op.query->written.begin() + last, false) !=
                        op.query->written.begin() + last) return failure(E_INVALIDARG);
                    const auto size = UINT64(q.count) * sizeof(VideoDecodeStatistics);
                    const auto hr = stagingBuffer(size, op.source);
                    if (FAILED(hr)) return failure(hr);
                    std::memcpy(op.source->backing->storage, op.query->statistics.data() + q.first, size);
                    op.region = {0, op.destination->offset + q.offset, size};
                    op.query = nullptr;
                    append(std::move(op));
                    continue;
                }
                if (op.query->type != VK_QUERY_TYPE_TIMESTAMP) {
                    const UINT stride = op.query->stride;
                    const UINT fields = stride / sizeof(UINT64);
                    for (UINT i = 0; i < q.count; ++i) {
                        const QueryKey key{q.heap, q.first + i};
                        if (activeQueries.count(key)) return failure(E_INVALIDARG);
                        const auto updated = resolvedQueries.find(key);
                        const auto &span = updated == resolvedQueries.end() ? op.query->queryRange[key.second] : updated->second;
                        Copy resolve{};
                        resolve.destination = op.destination;
                        resolve.region = {0, op.destination->offset + q.offset + UINT64(i) * stride, stride};
                        resolve.queryRange = span;
                        for (const auto &part : span.spans) pending.queries.push_back(part.samples);
                        const UINT binary = q.type == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
                        if (span.count && (span.count != 1 || binary || span.meshCount || fields == PipelineStatisticsFields)) {
                            if (!queryReduction) {
                                auto native = std::make_shared<Pipeline>(*this);
                                auto shader = queryReductionShader();
                                const auto built = buildCompute(*native, shader);
                                if (built.status) return built;
                                queryReduction = std::move(native);
                            }
                            if (span.count >= UINT32_MAX / fields) return failure(E_OUTOFMEMORY);
                            scratchCount = std::max(scratchCount, (span.count + 1) * fields);
                            const UINT args[] = {fields, span.count, binary, span.count - span.meshCount};
                            Dispatch dispatch{queryReduction, {0, fields, 1, 1, 0}};
                            dispatch.arguments.resize(sizeof(args));
                            std::memcpy(dispatch.arguments.data(), args, sizeof(args));
                            resolve.dispatch = pending.dispatches.size();
                            pending.dispatches.push_back(std::move(dispatch));
                        }
                        copies.push_back(std::move(resolve));
                    }
                    continue;
                }
                const auto changed = writes.find(op.query);
                const auto &ready = changed == writes.end() ? op.query->written : changed->second;
                pending.queries.push_back(it->second);
                for (UINT i = 0; i < q.count;) {
                    const UINT first = i;
                    const bool written = ready[q.first + i];
                    do { ++i; } while (i < q.count && ready[q.first + i] == written);
                    auto &resolve = copies.emplace_back();
                    resolve.destination = op.destination;
                    resolve.region.dstOffset = op.destination->offset + q.offset + UINT64(first) * op.query->stride;
                    resolve.region.size = UINT64(i - first) * op.query->stride;
                    if (written) {
                        resolve.query = op.query;
                        resolve.first = q.first + first;
                        resolve.count = i - first;
                    }
                }
                continue;
            } else if (opcode == CommandOpcode::ResourceBarrier) {
                BarrierCommand sync{};
                if (extent != sizeof(sync)) return failure(E_INVALIDARG);
                std::memcpy(&sync, data, sizeof(sync));
                if (sync.kind > static_cast<UINT>(BarrierKind::Enhanced) ||
                    (sync.resource && !textureFor(sync.resource) && !bufferFor(sync.resource)))
                    return failure(E_INVALIDARG);
            } else if (opcode == CommandOpcode::GenerateMips) {
                GenerateMipsCommand command{};
                if (extent != sizeof(command)) return failure(E_INVALIDARG);
                std::memcpy(&command, data, sizeof(command));
                const auto &view = command.view;
                if (readOnly.count(view.resource)) return failure(E_ACCESSDENIED);
                const auto texture = textureFor(view.resource);
                if (!texture || texture->chroma || texture->samples != VK_SAMPLE_COUNT_1_BIT ||
                    !(texture->flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
                    texture->aspects != VK_IMAGE_ASPECT_COLOR_BIT || view.kind != ViewKind::ShaderResource ||
                    view.plane || view.firstMip >= texture->levels || view.firstSlice >= texture->layers)
                    return failure(E_INVALIDARG);
                const auto levels = view.mipCount == UINT32_MAX ? texture->levels - view.firstMip : view.mipCount;
                const UINT faces = view.dimension == ImageView::cubeDimension ? 6 : 1;
                const auto remainingSlices = (texture->layers - view.firstSlice) / faces;
                const auto count = view.sliceCount == UINT32_MAX ? remainingSlices : view.sliceCount;
                if (!levels || levels > texture->levels - view.firstMip || !count || count > remainingSlices)
                    return failure(E_INVALIDARG);
                const auto layers = count * faces;
                const auto found = std::any_of(texture->views.begin(), texture->views.end(), [&](const auto &entry) {
                    const auto it = imageViews.find(entry.first);
                    if (it == imageViews.end()) return false;
                    const auto &native = it->second;
                    return native.texture == texture && native.kind == view.kind && native.dimension == view.dimension &&
                        native.format == view.format && native.firstMip == view.firstMip && native.mipCount == levels &&
                        native.firstSlice == view.firstSlice && native.sliceCount == layers;
                });
                if (!found) return failure(E_INVALIDARG);
                if (levels == 1) continue;
                const auto format = texture->storageFormat(view.format);
                const auto storage = texture->storageFormat(texture->format);
                if (format.block != 1 || storage.block != 1 || format.bytes != storage.bytes ||
                    view.format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP || !supportsColorBlit(format.native, format.native))
                    return failure(DXGI_ERROR_UNSUPPORTED);
                const auto mipExtent = [&](UINT index) -> VkExtent3D {
                    const auto level = view.firstMip + index;
                    return {std::max(1u, texture->width >> level), std::max(1u, texture->height >> level),
                            std::max(1u, texture->depth >> level)};
                };
                auto target = texture;
                if (storage.native != format.native || texture->format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
                    const auto size = mipExtent(0);
                    target = std::make_shared<Texture>(*this, size.width, size.height, view.format);
                    target->type = texture->type;
                    target->depth = size.depth;
                    target->levels = levels;
                    target->layers = layers;
                    const auto hr = makeImage(*target, nullptr);
                    if (FAILED(hr)) return failure(hr);
                }
                const auto original = [&](UINT index) -> VkImageSubresourceLayers {
                    return {VK_IMAGE_ASPECT_COLOR_BIT, view.firstMip + index, view.firstSlice, layers};
                };
                const auto selected = [&](UINT index) -> VkImageSubresourceLayers {
                    return target == texture ? original(index) : VkImageSubresourceLayers{VK_IMAGE_ASPECT_COLOR_BIT, index, 0, layers};
                };
                if (target != texture) {
                    auto &seed = copies.emplace_back();
                    seed.from = texture;
                    seed.to = target;
                    seed.image = {original(0), {}, selected(0), {}, mipExtent(0)};
                }
                for (UINT i = 1; i < levels; ++i) {
                    auto &mip = copies.emplace_back();
                    mip.from = mip.to = target;
                    mip.image = {selected(i - 1), {}, selected(i), {}, mipExtent(i - 1)};
                    mip.blitExtent = mipExtent(i);
                }
                if (target != texture) {
                    for (UINT i = 1; i < levels; ++i) {
                        auto &store = copies.emplace_back();
                        store.from = target;
                        store.to = texture;
                        store.image = {selected(i), {}, original(i), {}, mipExtent(i)};
                    }
                }
                continue;
            } else if (opcode == CommandOpcode::ColorBlit) {
                ColorBlitCommand command{};
                if (extent != sizeof(command)) return failure(E_INVALIDARG);
                std::memcpy(&command, data, sizeof(command));
                if (readOnly.count(command.destination)) return failure(E_ACCESSDENIED);
                op.from = textureFor(command.source);
                op.to = textureFor(command.destination);
                const auto select = [](const std::shared_ptr<Texture> &texture, UINT subresource, const D3D12_BOX &box,
                                       VkImageSubresourceLayers &layers, VkOffset3D &offset, VkExtent3D &size) {
                    if (!texture || texture->chroma || texture->type != VK_IMAGE_TYPE_2D ||
                        texture->aspects != VK_IMAGE_ASPECT_COLOR_BIT) return false;
                    TextureDescription description{};
                    description.width = texture->width;
                    description.height = texture->height;
                    description.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    description.format = texture->format;
                    description.mipLevels = static_cast<UINT16>(texture->levels);
                    description.depthOrArraySize = static_cast<UINT16>(texture->layers);
                    description.sampleCount = texture->samples;
                    if (!validColorBlitRegion(description, subresource, box)) return false;
                    layers = {VK_IMAGE_ASPECT_COLOR_BIT, subresource % texture->levels, subresource / texture->levels, 1};
                    offset = {INT(box.left), INT(box.top), 0};
                    size = {box.right - box.left, box.bottom - box.top, 1};
                    return true;
                };
                auto &image = op.image;
                if (!select(op.from, command.sourceSubresource, command.sourceBox, image.srcSubresource,
                            image.srcOffset, image.extent) ||
                    !select(op.to, command.destinationSubresource, command.destinationBox, image.dstSubresource,
                            image.dstOffset, op.blitExtent) ||
                    (op.from == op.to && command.sourceSubresource == command.destinationSubresource))
                    return failure(E_INVALIDARG);
                const auto blitFormat = [](const Texture &texture) {
                    const auto format = texture.storageFormat(texture.format);
                    const auto kind = texelKind(texture.format);
                    if (format.block != 1 || kind == TexelKind::Uint || kind == TexelKind::Sint ||
                        texture.format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
                        (texture.format == DXGI_FORMAT_A8_UNORM && !texture.castable.empty())) return VK_FORMAT_UNDEFINED;
                    return format.native;
                };
                const auto sourceFormat = blitFormat(*op.from), targetFormat = blitFormat(*op.to);
                if (!supportsColorBlit(sourceFormat, targetFormat)) return failure(DXGI_ERROR_UNSUPPORTED);
                if (formatFamily(op.from->format).parent == DXGI_FORMAT_B8G8R8X8_TYPELESS &&
                    formatFamily(op.to->format).parent != DXGI_FORMAT_B8G8R8X8_TYPELESS) {
                    if (sourceFormat == targetFormat && image.extent.width == op.blitExtent.width &&
                        image.extent.height == op.blitExtent.height) {
                        const auto converted = transformImage(std::move(op), WordTransform::OpaqueBgrx);
                        if (converted.status) return converted;
                        continue;
                    }
                    const auto format = sourceFormat == VK_FORMAT_B8G8R8A8_SRGB ?
                        DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
                    auto intermediate = std::make_shared<Texture>(*this, image.extent.width, image.extent.height, format);
                    const auto hr = makeImage(*intermediate, nullptr);
                    if (FAILED(hr)) return failure(hr);
                    Copy opaque{};
                    opaque.from = op.from;
                    opaque.to = intermediate;
                    opaque.image = {image.srcSubresource, image.srcOffset, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, image.extent};
                    const auto converted = transformImage(std::move(opaque), WordTransform::OpaqueBgrx);
                    if (converted.status) return converted;
                    op.from = std::move(intermediate);
                    image.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    image.srcOffset = {};
                }
            } else if (opcode == CommandOpcode::ResolveSubresource || opcode == CommandOpcode::ResolveSubresourceRegion) {
                ResolveRegionCommand region{};
                if (!decodeResolve(opcode, data, extent, region) || region.hasRect > 1) return failure(E_INVALIDARG);
                if (region.mode == D3D12_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK ||
                    region.mode == D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK) {
                    if (readOnly.count(region.destination)) return failure(E_ACCESSDENIED);
                    const bool encode = region.mode == D3D12_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK;
                    const auto dataId = encode ? region.source : region.destination;
                    const auto prepared = prepareFeedback(batch, textureFor(encode ? region.destination : region.source),
                                                          textureFor(dataId), bufferFor(dataId), &region, nullptr);
                    if (prepared.status) return prepared;
                    continue;
                }
                if (region.mode > D3D12_RESOLVE_MODE_AVERAGE) return failure(E_NOTIMPL);
                const auto src = textureFor(region.source), dst = textureFor(region.destination);
                if (!src || !dst) return failure(E_INVALIDARG);
                op.resolve = region.mode != D3D12_RESOLVE_MODE_DECOMPRESS;
                CopyTextureCommand cmd{};
                cmd.source = {region.source, region.sourceSubresource, 0x40, src->format};
                cmd.destination = {region.destination, region.destinationSubresource, 0x40, dst->format};
                cmd.x = region.x;
                cmd.y = region.y;
                cmd.hasBox = region.hasRect;
                if (cmd.hasBox) {
                    const auto level = region.sourceSubresource % src->levels;
                    const int w = static_cast<int>(std::max(1u, src->width >> level));
                    const int h = static_cast<int>(std::max(1u, src->height >> level));
                    cmd.box = {UINT(std::clamp(region.rect[0], 0, w)), UINT(std::clamp(region.rect[1], 0, h)), 0,
                               UINT(std::clamp(region.rect[2], 0, w)), UINT(std::clamp(region.rect[3], 0, h)), 1};
                    if (cmd.box.left >= cmd.box.right || cmd.box.top >= cmd.box.bottom) continue;
                }
                if (!op.resolve && src == dst && region.sourceSubresource == region.destinationSubresource &&
                    cmd.box.left == cmd.x && cmd.box.top == cmd.y) continue;
                if (!prepare(cmd, op)) return failure(E_INVALIDARG);
                if (op.resolve) {
                    const auto prepared = prepareResolve(batch, op, region);
                    if (prepared.status) return prepared;
                }
            } else if (opcode == CommandOpcode::CopyTiles) {
                CopyTilesCommand cmd{};
                if (extent != sizeof(cmd)) return failure(E_INVALIDARG);
                std::memcpy(&cmd, data, sizeof(cmd));
                const auto linear = bufferFor(cmd.buffer);
                if (!linear || cmd.reserved || (cmd.flags & ~7u) || (cmd.flags & 6u) == 6u || cmd.format >= 192 ||
                    cmd.bufferOffset > linear->bytes || cmd.size.count > (linear->bytes - cmd.bufferOffset) / SparsePageBytes)
                    return failure(E_INVALIDARG);
                const auto buffer = bufferFor(cmd.resource);
                const auto texture = textureFor(cmd.resource);
                SparseTileLayoutBase ordinary{};
                const SparseTileLayoutBase *layout = nullptr;
                if (buffer) {
                    if (linear->backing == buffer->backing || !bufferTileLayout(buffer->bytes, ordinary))
                        return failure(E_INVALIDARG);
                    layout = &ordinary;
                } else if (texture && texture->type == VK_IMAGE_TYPE_2D && texture->samples == VK_SAMPLE_COUNT_1_BIT) {
                    layout = texture->sparse.get();
                    if (!layout) {
                        const auto format = imageFormat(texture->format);
                        if (!format.bytes || SparsePageBytes % format.bytes) return failure(DXGI_ERROR_UNSUPPORTED);
                        const UINT height = format.bytes == 1 ? 256 : format.bytes <= 4 ? 128 : 64;
                        ordinary.shape = {SparsePageBytes / format.bytes / height * format.block, height * format.block, 1};
                        ordinary.arraySlices = texture->layers;
                        ordinary.firstPacked = ordinary.mipLevels = texture->levels;
                        if (!buildTextureTileLayout(ordinary, texture->width, texture->height, 0)) return failure(E_INVALIDARG);
                        layout = &ordinary;
                    }
                } else return failure(E_INVALIDARG);
                std::vector<SparseTileRun> runs;
                if (!expandSparseRegion(*layout, cmd.start, cmd.size, runs)) return failure(E_INVALIDARG);
                if (buffer) {
                    const bool uploadTiles = (cmd.flags & D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE) != 0;
                    auto cursor = linear->offset + cmd.bufferOffset;
                    for (const auto &run : runs) {
                        const auto tile = run.x * SparsePageBytes;
                        const auto span = run.count * SparsePageBytes;
                        const auto bytes = std::min<UINT64>(span, buffer->bytes - tile);
                        auto &copy = copies.emplace_back();
                        copy.source = uploadTiles ? linear : buffer;
                        copy.destination = uploadTiles ? buffer : linear;
                        copy.region = {uploadTiles ? cursor : buffer->offset + tile,
                                       uploadTiles ? buffer->offset + tile : cursor, bytes};
                        cursor += span;
                    }
                } else {
                    const auto format = imageFormat(texture->format);
                    if (!visitTextureTileCopies(cmd, *layout, runs, texture->width, texture->height, texture->format,
                        format.block, format.block, format.bytes, [&](const CopyTextureCommand &copy, const SparseTileRun &, UINT) {
                            return prepare(copy, copies.emplace_back());
                        })) return failure(E_INVALIDARG);
                }
                continue;
            } else if (opcode == CommandOpcode::CopyTextureRegion) {
                CopyTextureCommand cmd{};
                if (extent != sizeof(cmd)) return failure(E_INVALIDARG);
                std::memcpy(&cmd, data, sizeof(cmd));
                if (cmd.hasBox == 1 && (cmd.box.left == cmd.box.right || cmd.box.top == cmd.box.bottom ||
                    cmd.box.front == cmd.box.back)) continue;
                if (!prepare(cmd, op)) return failure(E_INVALIDARG);
                if (op.packedDepthBytes || (op.from && op.image.srcSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT &&
                    formatFamily(op.from->format).parent == DXGI_FORMAT_R24G8_TYPELESS &&
                    (op.destination || op.planeRowBytes))) {
                    const auto converted = transformImage(op, WordTransform::Depth24);
                    if (converted.status) return converted;
                    continue;
                }
                if (op.separateSlicePitch) {
                    auto &region = op.footprint;
                    const auto slices = region.imageExtent.depth;
                    region.imageExtent.depth = 1;
                    for (UINT i = 0; i < slices; ++i) {
                        if (op.planeRowBytes) {
                            op.image.extent.depth = 1;
                            if (op.from) op.image.srcOffset = region.imageOffset;
                            else op.image.dstOffset = region.imageOffset;
                        }
                        copies.push_back(op);
                        region.bufferOffset += op.separateSlicePitch;
                        ++region.imageOffset.z;
                    }
                    continue;
                }
                const auto &slot = displaySlots[nextSlot];
                const auto &texture = op.from;
                const auto &buffer = op.destination;
                if (slot && texture && buffer && buffer->backing->storage &&
                    !cmd.source.offset && texture->type == VK_IMAGE_TYPE_2D &&
                    texture->samples == VK_SAMPLE_COUNT_1_BIT && texture->format == slot->texture->format &&
                    texture->width == slot->texture->width && texture->height == slot->texture->height)
                    capture = copies.size();
            } else if (opcode == CommandOpcode::CopyResource) {
                CopyResourceCommand cmd{};
                if (extent != sizeof(cmd)) return failure(E_INVALIDARG);
                std::memcpy(&cmd, data, sizeof(cmd));
                if (cmd.source == cmd.destination) return failure(E_INVALIDARG);
                if ((op.from = textureFor(cmd.source))) {
                    if (readOnly.count(cmd.destination)) return failure(E_ACCESSDENIED);
                    op.to = textureFor(cmd.destination);
                    if (!op.to || op.from->type != op.to->type || op.from->depth != op.to->depth ||
                        op.from->layers != op.to->layers ||
                        op.from->levels != op.to->levels || op.from->samples != op.to->samples) return failure(E_INVALIDARG);
                    if (op.from->planarFormat != op.to->planarFormat) return failure(E_INVALIDARG);
                    for (;;) {
                        const auto srcFormat = imageFormat(op.from->format), dstFormat = imageFormat(op.to->format);
                        if (op.from->aspects == VK_IMAGE_ASPECT_COLOR_BIT && op.to->aspects == VK_IMAGE_ASPECT_COLOR_BIT &&
                            srcFormat.bytes != dstFormat.bytes) break;
                        if (srcFormat.block == dstFormat.block && (op.from->width != op.to->width || op.from->height != op.to->height))
                            return failure(E_INVALIDARG);
                        for (UINT level = 0; level < op.from->levels; ++level) {
                            op.image.srcSubresource = {op.from->aspects, level, 0, op.from->layers};
                            op.image.dstSubresource = {op.to->aspects, level, 0, op.to->layers};
                            op.image.extent = {std::max(1u, op.from->width >> level), std::max(1u, op.from->height >> level),
                                               std::max(1u, op.from->depth >> level)};
                            if (!op.prepareImageTransfer() ||
                                srcFormat.blocks(op.image.extent.width) != dstFormat.blocks(std::max(1u, op.to->width >> level)) ||
                                srcFormat.blocks(op.image.extent.height) != dstFormat.blocks(std::max(1u, op.to->height >> level)))
                                return failure(E_INVALIDARG);
                            copies.push_back(op);
                        }
                        if (!op.from->chroma) break;
                        op.from = op.from->chroma;
                        op.to = op.to->chroma;
                    }
                    continue;
                } else {
                    op.source = bufferFor(cmd.source);
                    op.destination = bufferFor(cmd.destination);
                    if (!op.source || !op.destination || op.source->bytes != op.destination->bytes)
                        return failure(E_INVALIDARG);
                    op.region = {op.source->offset, op.destination->offset, op.source->bytes};
                }
            } else if (opcode == CommandOpcode::WriteBufferImmediate) {
                std::vector<ImmediateWriteEntry> entries;
                if (!decodeImmediateWrites(data, extent, entries)) return failure(E_INVALIDARG);
                for (const auto &entry : entries) {
                    VkDescriptorBufferInfo info{};
                    Copy write{};
                    write.destination = resolveAddress(entry.address, sizeof(entry.value), info);
                    if (!write.destination || (info.offset & 3)) return failure(E_INVALIDARG);
                    write.region = {0, info.offset, info.range};
                    write.value.color.uint32[0] = entry.value;
                    copies.push_back(std::move(write));
                }
                continue;
            } else if (opcode == CommandOpcode::GDeflate) {
                GDeflateCommand command{};
                if (extent != sizeof(command)) return failure(E_INVALIDARG);
                std::memcpy(&command, data, sizeof(command));
                const auto found = pipelines.find(command.pipeline);
                if (!supportsGDeflate() || !command.valid() || found == pipelines.end() || !found->second->root ||
                    found->second->groupSize != std::array<UINT, 3>{32, 1, 1} || found->second->pushBytes ||
                    !GDeflateCommand::accepts(*found->second->root)) return failure(E_INVALIDARG);
                const auto groups = std::min(command.groupCount(), physicalLimits.maxComputeWorkGroupCount[0]);
                Dispatch work{found->second, {0, groups, 1, 1, 0}};
                work.metaBuffers = std::make_unique<std::array<VkDescriptorBufferInfo, 4>>();
                auto &[input, streamTable, output, tiles] = *work.metaBuffers;
                const auto controlBytes = gdeflateControlBytes(command.streams);
                VkDescriptorBufferInfo control{};
                auto source = resolveAddress(command.input, command.inputBytes, input);
                auto target = resolveAddress(command.output, command.outputBytes, output);
                auto records = resolveAddress(command.control, controlBytes, control);
                const auto overlaps = [&](const VkDescriptorBufferInfo &range) {
                    return range.buffer == output.buffer && range.offset < output.offset + output.range &&
                           output.offset < range.offset + range.range;
                };
                if (!source || !target || !records || !(target->flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
                    overlaps(input) || overlaps(control)) return failure(E_INVALIDARG);
                pending.buffers.push_back(std::move(source));
                pending.buffers.push_back(std::move(target));
                const auto bytes = gdeflateScratchBytes(command.streams);
                const auto created = newBuffer(bytes, BufferStorage::Private);
                if (created.status) return created;
                auto scratch = std::move(buffers.extract(created.values[0]).mapped());
                streamTable = {scratch->backing->native, scratch->offset, controlBytes};
                tiles = {streamTable.buffer, streamTable.offset + controlBytes, bytes - controlBytes};
                auto &count = copies.emplace_back();
                count.destination = scratch;
                count.region = {0, streamTable.offset, sizeof(UINT)};
                count.value.color.uint32[0] = UINT(command.streams);
                auto &table = copies.emplace_back();
                table.source = std::move(records);
                table.destination = scratch;
                table.region = {control.offset + sizeof(UINT), streamTable.offset + sizeof(UINT), controlBytes - sizeof(UINT)};
                auto &clear = copies.emplace_back();
                clear.destination = std::move(scratch);
                clear.region = {0, tiles.offset, tiles.range};
                op.dispatch = pending.dispatches.size();
                pending.dispatches.push_back(std::move(work));
            } else if (opcode == CommandOpcode::CopyBufferRegion || opcode == CommandOpcode::AtomicCopyBufferRegion) {
                CopyBufferCommand cmd{};
                if (extent != sizeof(cmd)) return failure(E_INVALIDARG);
                std::memcpy(&cmd, data, sizeof(cmd));
                op.source = bufferFor(cmd.source);
                op.destination = bufferFor(cmd.destination);
                if (!op.source || !op.destination || cmd.sourceOffset > op.source->bytes ||
                    cmd.byteCount > op.source->bytes - cmd.sourceOffset ||
                    cmd.destinationOffset > op.destination->bytes ||
                    cmd.byteCount > op.destination->bytes - cmd.destinationOffset) return failure(E_INVALIDARG);
                if (!cmd.byteCount) continue;
                op.region = {op.source->offset + cmd.sourceOffset, op.destination->offset + cmd.destinationOffset,
                             cmd.byteCount};
                if (opcode == CommandOpcode::AtomicCopyBufferRegion) {
                    if (cmd.byteCount != sizeof(UINT) || ((op.region.srcOffset | op.region.dstOffset) & 3))
                        return failure(E_INVALIDARG);
                    if (!atomicCopy) {
                        auto native = std::make_shared<Pipeline>(*this);
                        auto root = std::make_shared<RootSignature>();
                        root->arguments = {{D3D12_ROOT_PARAMETER_TYPE_SRV, 0, 8}, {D3D12_ROOT_PARAMETER_TYPE_UAV, 8, 8}};
                        root->argumentBytes = 16;
                        native->root = std::move(root);
                        auto shader = atomicCopy32Shader();
                        const auto built = buildCompute(*native, shader);
                        if (built.status) return built;
                        atomicCopy = std::move(native);
                    }
                    const UINT64 addresses[] = {op.source->backing->address + op.region.srcOffset,
                                                op.destination->backing->address + op.region.dstOffset};
                    Dispatch dispatch{atomicCopy, {0, 1, 1, 1, 0}};
                    dispatch.arguments.resize(sizeof(addresses));
                    std::memcpy(dispatch.arguments.data(), addresses, sizeof(addresses));
                    op.dispatch = pending.dispatches.size();
                    pending.dispatches.push_back(std::move(dispatch));
                }
            } else return failure(E_NOTIMPL);
            if (op.source && op.destination && op.source->backing == op.destination->backing &&
                op.region.srcOffset < op.region.dstOffset + op.region.size &&
                op.region.dstOffset < op.region.srcOffset + op.region.size) return failure(E_INVALIDARG);
            append(std::move(op));
        }
    }
    if (!activeQueries.empty()) return failure(E_INVALIDARG);
    return submit(false);
}

DeviceReply VulkanDeviceService::State::prepareBatch(Queue &queue, Batch &batch, Encoder &encoder)
{
    auto &pending = batch.pending;
    auto &copies = batch.copies;
    auto &counters = batch.counters;
    auto &capture = batch.capture;
    const auto scratchCount = batch.scratchCount;
    std::uint64_t completed = 0;
    for (UINT i = 0; i < CounterCount; ++i) {
        const auto &counter = counters[i];
        if (!counter.count) continue;
        auto info = vkInfo<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
        info.queryType = i == Occlusion ? VK_QUERY_TYPE_OCCLUSION :
            i >= StreamBase ? VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT : VK_QUERY_TYPE_PIPELINE_STATISTICS;
        if (i == PipelineStats) info.pipelineStatistics = (1u << LegacyPipelineStatisticsFields) - 1;
        if (i == MeshStats) {
            if (!meshShaders) return failure(DXGI_ERROR_UNSUPPORTED);
            info.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
                VK_QUERY_PIPELINE_STATISTIC_TASK_SHADER_INVOCATIONS_BIT_EXT |
                VK_QUERY_PIPELINE_STATISTIC_MESH_SHADER_INVOCATIONS_BIT_EXT;
        }
        info.queryCount = counter.count;
        const auto created = createQueryPool(device, &info, nullptr, &counter.pool->pool);
        if (created != VK_SUCCESS) return result(created);
        if (i == MeshStats) {
            info.queryType = VK_QUERY_TYPE_MESH_PRIMITIVES_GENERATED_EXT;
            info.pipelineStatistics = 0;
            const auto status = createQueryPool(device, &info, nullptr, &counter.pool->primitives);
            if (status != VK_SUCCESS) return result(status);
        }
        pending.queries.push_back(counter.pool);
    }
    if (scratchCount) {
        if (UINT64(scratchCount) * 8 > physicalLimits.maxStorageBufferRange) return failure(E_OUTOFMEMORY);
        auto scratch = newBuffer(UINT64(scratchCount) * 8, BufferStorage::Private);
        if (scratch.status) return scratch;
        pending.computeScratch = std::move(buffers.extract(scratch.values[0]).mapped());
    }
    batch.timing = TraceLoggingProviderEnabled(vulkanDiagnostics, 5, 2) != FALSE;
    if (batch.timing) QueryPerformanceCounter(&batch.start);
    const auto &adapter = adapterState ? *adapterState : *this;
    const bool overlap = encoder.encoded.valid() &&
        adapter.nativeSamplers.size() + samplers.size() + fallbackSamplerCount <= samplerLimit();
    if (overlap) {
        const auto prepared = prepareDispatches(batch);
        if (prepared.status) return prepared;
    }
    const auto previous = encoder.finish();
    if (previous.status) return previous;
    auto status = collect(queue, completed, queue.pending.size() >= NativeSubmissionWindow ? queue.pending.front().value : 0);
    if (status != VK_SUCCESS)
        return result(status);
    if (queue.submitted == std::numeric_limits<std::uint64_t>::max())
        return failure(DXGI_ERROR_DEVICE_REMOVED);
    if (!overlap) {
        const auto prepared = prepareDispatches(batch);
        if (prepared.status) return prepared;
    }
    if (batch.offsetTables) {
        const auto &offsets = batch.offsets;
        if (!nullDescriptor || std::any_of(offsets.begin(), offsets.end(), [](UINT value) { return value != 0; })) {
            const auto bytes = offsets.size() * sizeof(UINT);
            if (descriptorScratch && descriptorScratch->bytes >= bytes) {
                pending.descriptorOffsets = std::move(descriptorScratch);
            } else {
                auto scratch = newBuffer(bytes, BufferStorage::Private, sizeof(UINT));
                if (scratch.status) return scratch;
                pending.descriptorOffsets = std::move(buffers.extract(scratch.values[0]).mapped());
            }
        }
        auto &infos = batch.updates.buffers;
        for (auto i = infos.size() - batch.offsetTables; i < infos.size(); ++i) {
            if (pending.descriptorOffsets) infos[i].buffer = pending.descriptorOffsets->backing->native;
            else infos[i] = {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
        }
    }
    for (auto [entry, draw] : pending.compiling) {
        entry->finishCompilation();
        if (entry->status) return failure(static_cast<HRESULT>(entry->status));
        if (!entry->native) {
            const auto &pipeline = *entry->pipeline;
            const auto built = createDrawPipeline(*pipeline.graphics, pipeline, *entry->key, nullptr, entry->native);
            if (built.status) return built;
        }
        draw->native = entry->native;
    }
    pending.compiling.clear();
    pending.value = queue.submitted + 1;
    auto &transferBytes = batch.transferBytes;
    for (const auto &copy : copies) {
        transferBytes = std::max(transferBytes, copy.transferScratchBytes());
        if (copy.source) pending.buffers.push_back(copy.source);
        if (copy.destination) pending.buffers.push_back(copy.destination);
        if (copy.from) pending.textures.push_back(copy.from);
        if (copy.to) pending.textures.push_back(copy.to);
        if (copy.from && copy.to && displaySlots[nextSlot] &&
            (copy.blitExtent.width || (copy.from->format == copy.to->format && copy.from->width == copy.to->width &&
             copy.from->height == copy.to->height && copy.from->samples == VK_SAMPLE_COUNT_1_BIT)) &&
            std::any_of(displaySlots.begin(), displaySlots.end(),
                [&](const auto &slot) { return slot->sharedTarget == copy.to; }))
            capture = &copy - copies.data();
    }
    for (const auto &texture : pending.textures) {
        if (!texture->needsZero()) continue;
        const auto format = texture->storageFormat(texture->format);
        if (format.block > 1)
            pending.zeroInputBytes = std::max(pending.zeroInputBytes, VkDeviceSize(format.blocks(texture->width)) * format.bytes);
    }
    if (pending.zeroInputBytes) {
        const auto scratch = newBuffer(pending.zeroInputBytes, BufferStorage::Private);
        if (scratch.status) return scratch;
        pending.buffers.push_back(std::move(buffers.extract(scratch.values[0]).mapped()));
        batch.zeroInput = pending.buffers.back()->backing->native;
    }
    if (transferBytes) {
        const auto scratch = newBuffer(transferBytes, BufferStorage::Private);
        if (scratch.status) return scratch;
        pending.buffers.push_back(std::move(buffers.extract(scratch.values[0]).mapped()));
        batch.transferScratch = pending.buffers.back()->backing->native;
    }
    if (capture != SIZE_MAX) {
        const auto &slot = displaySlots[nextSlot];
        std::uint64_t value = 0;
        status = semaphoreValue(device, slot->ready, &value);
        if (status != VK_SUCCESS) return result(status);
        if (value == slot->available && value < UINT64_MAX - 1) pending.display = slot;
    }
    return {};
}

DeviceReply VulkanDeviceService::State::encodeBatch(Queue &queue, Batch &batch, std::vector<DrawStorage> *recycle)
{
    auto &[pending, updates, copies, counters, resolvedQueries, writes, scratchCount, capture, offsets, offsetTables, zeroInput,
           transferScratch, transferBytes, timing, start, preparedAt] = batch;
    if (!updates.layouts.empty()) {
        const auto applied = applyDescriptors(batch);
        if (applied.status) return applied;
    }
    if (timing) QueryPerformanceCounter(&preparedAt);
    constexpr VkImageSubresourceLayers color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    LARGE_INTEGER submitAt{};
    UINT64 stagedBytes = 0, copiedBytes = 0, displayBytes = 0, readbackBytes = 0, uploadBytes = 0;
    UINT passes = 0, stagedCopies = 0;
    std::unordered_set<Allocation *> initialize;
    std::map<Buffer *, std::map<VkDeviceSize, bool>> stagedPages;
    std::unordered_set<Buffer *> writtenBuffers;
    for (const auto &copy : copies)
        if (copy.destination && copy.destination->backing->sparse) writtenBuffers.insert(copy.destination.get());
    const auto collectHeap = [&](const std::shared_ptr<Buffer> &heap, SparseResource *sparse) {
        if (heap && heap->backing->needsZero) initialize.insert(heap->backing.get());
        if (!sparse || sparse->pagesReady) return;
        bool ready = true;
        for (const auto &[index, page] : sparse->pages) {
            const auto &mapped = page.heap;
            if (!mapped) continue;
            if (mapped->sparseStorage) {
                auto &write = stagedPages[mapped.get()][page.offset];
                write |= heap && (writtenBuffers.count(heap.get()) ||
                    (heap->flags & (D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)));
            } else if (mapped->backing->needsZero) initialize.insert(mapped->backing.get());
            if (mapped->backing->storage || mapped->backing->needsZero) ready = false;
        }
        sparse->pagesReady = ready;
    };
    for (const auto &buffer : pending.buffers) collectHeap(buffer, buffer->backing->sparse.get());
    std::unordered_set<Texture *> referenced;
    auto end = std::remove_if(pending.textures.begin(), pending.textures.end(), [&](const auto &texture) {
        if (!referenced.insert(texture.get()).second) return true;
        collectHeap(texture->heap, texture->sparse.get());
        return false;
    });
    pending.textures.erase(end, pending.textures.end());
    queue.pending.push_back(std::move(pending));
    auto &submission = queue.pending.back();
    auto allocate = vkInfo<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = queue.pool;
    allocate.commandBufferCount = 1;
    auto status = allocateCommands(device, &allocate, &submission.commands);
    if (status == VK_SUCCESS) {
        auto begin = vkInfo<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        status = beginCommands(submission.commands, &begin);
    }
    if (status == VK_SUCCESS) {
        const auto cmd = submission.commands;
        const UINT timestamp = static_cast<UINT>(submission.value % NativeSubmissionWindow) * 2;
        if (timing && timestampBits) {
            if (!queue.timestamps.pool) {
                auto info = vkInfo<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
                info.queryType = VK_QUERY_TYPE_TIMESTAMP;
                info.queryCount = 2 * NativeSubmissionWindow;
                VkQueryPool pool = VK_NULL_HANDLE;
                if (createQueryPool(device, &info, nullptr, &pool) == VK_SUCCESS) queue.timestamps.pool = pool;
            }
            if (queue.timestamps.pool) {
                submission.traceSequence = queue.traceSequence;
                submission.traceClient = queue.traceClient;
                cmdResetQueryPool(cmd, queue.timestamps.pool, timestamp, 2);
                cmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queue.timestamps.pool, timestamp);
            }
        }
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto rw = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        const auto updateWords = [&](VkBuffer target, VkDeviceSize offset, const std::vector<UINT> &words) {
            for (std::size_t i = 0; i < words.size(); i += 16384) {
                const auto bytes = std::min<std::size_t>(words.size() - i, 16384) * sizeof(UINT);
                updateBuffer(cmd, target, offset + i * sizeof(UINT), bytes, words.data() + i);
            }
        };
        if (submission.descriptorOffsets || !initialize.empty()) {
            if (submission.descriptorOffsets) updateWords(submission.descriptorOffsets->backing->native, 0, offsets);
            for (const auto *allocation : initialize) fillBuffer(cmd, allocation->native, 0, VK_WHOLE_SIZE, 0);
            auto initialized = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            initialized.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            initialized.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    0, 1, &initialized, 0, nullptr, 0, nullptr);
        }
        for (const auto &texture : submission.textures) {
            if (texture->initialized) continue;
            transition(cmd, texture->image, VK_IMAGE_LAYOUT_UNDEFINED, general, 0, rw,
                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, texture->aspects);
            if (!texture->needsZero()) continue;
            const VkImageSubresourceRange range{texture->aspects, 0, texture->levels, 0, texture->layers};
            const VkClearValue zero{};
            const auto format = texture->storageFormat(texture->format);
            if (texture->aspects != VK_IMAGE_ASPECT_COLOR_BIT) {
                const VkClearDepthStencilValue depth{};
                clearDepthStencil(cmd, texture->image, general, &depth, 1, &range);
            } else if (format.block == 1) {
                clearColor(cmd, texture->image, general, &zero.color, 1, &range);
            } else {
                for (UINT level = 0; level < texture->levels; ++level) {
                    const auto width = std::max(1u, texture->width >> level);
                    const auto height = std::max(1u, texture->height >> level);
                    const auto slices = std::max(1u, texture->depth >> level);
                    for (UINT layer = 0; layer < texture->layers; ++layer)
                        for (UINT z = 0; z < slices; ++z)
                            for (UINT y = 0; y < height; y += format.block) {
                                const VkBufferImageCopy row{0, 0, 0, {texture->aspects, level, layer, 1},
                                    {0, INT(y), INT(z)}, {width, std::min(format.block, height - y), 1}};
                                upload(cmd, zeroInput, texture->image, general, 1, &row);
                            }
                }
            }
        }
        auto memory = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        memory.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        memory.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        for (const auto &counter : counters) {
            if (!counter.count) continue;
            cmdResetQueryPool(cmd, counter.pool->pool, 0, counter.count);
            if (counter.pool->primitives) cmdResetQueryPool(cmd, counter.pool->primitives, 0, counter.count);
        }
        const auto synchronize = [&] {
            barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    0, 1, &memory, 0, nullptr, 0, nullptr);
        };
        const auto transferPages = [&](bool store) {
            for (const auto &[heap, pages] : stagedPages) {
                const auto host = heap->backing->native, local = heap->sparseStorage->native;
                for (auto page = pages.begin(); page != pages.end();) {
                    const auto first = page->first;
                    const bool writable = page->second;
                    auto end = first + SparsePageBytes;
                    while (++page != pages.end() && page->first == end && page->second == writable)
                        end += SparsePageBytes;
                    if (store && !writable) continue;
                    VkBufferCopy region{heap->offset + first, first, end - first};
                    if (store) std::swap(region.srcOffset, region.dstOffset);
                    copyBuffer(cmd, store ? local : host, store ? host : local, 1, &region);
                }
            }
        };
        if (!stagedPages.empty()) {
            transferPages(false);
            synchronize();
        }
        const auto imageBytes = [](const Texture &texture, VkExtent3D extent, UINT layers) {
            const auto format = texture.storageFormat(texture.format);
            return UINT64(format.blocks(extent.width)) * format.blocks(extent.height) * extent.depth * layers *
                   format.bytes * texture.samples;
        };
        const auto transferStaged = [&](const Texture &texture, bool store) {
            if (texture.stagingSource) {
                const auto &source = *texture.stagingSource;
                for (UINT level = 0; level < texture.levels; ++level) {
                    VkImageCopy region{};
                    region.srcSubresource = {source.aspects, texture.sourceMip + level, texture.sourceLayer, texture.layers};
                    region.dstSubresource = {texture.aspects, level, 0, texture.layers};
                    region.extent = {std::max(1u, texture.width >> level), std::max(1u, texture.height >> level), 1};
                    if (timing) {
                        ++stagedCopies;
                        stagedBytes += imageBytes(texture, region.extent, texture.layers);
                    }
                    if (store) std::swap(region.srcSubresource, region.dstSubresource);
                    copyImage(cmd, store ? texture.image : source.image, general,
                              store ? source.image : texture.image, general, 1, &region);
                }
                synchronize();
                return;
            }
            if (!texture.linear.empty()) {
                const auto buffer = texture.heap->backing->native;
                const auto count = static_cast<UINT>(texture.linear.size());
                if (store) readback(cmd, texture.image, general, buffer, count, texture.linear.data());
                else upload(cmd, buffer, texture.image, general, count, texture.linear.data());
                synchronize();
                return;
            }
            const auto &tiled = *texture.swizzle;
            const auto &layout = tiled.layout;
            const auto tiles = static_cast<UINT>(layout.rowPitch / SparsePageBytes);
            const auto rowBytes = tiles * layout.tileWidth * layout.texelBytes;
            const auto &pipeline = *swizzleCopy;
            cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.native);
            for (UINT i = 0; i < tiled.rows.size(); ++i) {
                const auto y = i * layout.tileHeight;
                VkBufferImageCopy region{};
                region.bufferRowLength = tiles * layout.tileWidth;
                region.imageSubresource = color;
                region.imageOffset.y = static_cast<int>(y);
                region.imageExtent = {texture.width, std::min(layout.tileHeight, texture.height - y), 1};
                cmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.layout, 0, 1, &tiled.rows[i], 0, nullptr);
                const auto convert = [&](UINT direction) {
                    const UINT args[] = {tiles, layout.tileWidth * layout.texelBytes, layout.tileHeight,
                                         layout.xBytesMask, layout.yMask, direction};
                    cmdPushConstants(cmd, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(args), args);
                    cmdDispatch(cmd, rowBytes / 256, layout.tileHeight, 1);
                    synchronize();
                };
                convert(0);
                if (store) {
                    readback(cmd, texture.image, general, tiled.staging->backing->native, 1, &region);
                    synchronize();
                    convert(1);
                } else {
                    upload(cmd, tiled.staging->backing->native, texture.image, general, 1, &region);
                    synchronize();
                }
            }
        };
        const auto copyRows = [&](VkBuffer packed, VkBuffer linear, VkDeviceSize offset, VkDeviceSize pitch,
                                  VkDeviceSize row, UINT height, bool pack) {
            VkBufferCopy regions[64];
            for (UINT y = 0; y < height;) {
                UINT count = 0;
                do {
                    const auto lines = row == pitch ? height : 1u;
                    const auto address = offset + y * pitch;
                    regions[count++] = {pack ? address : y * row, pack ? y * row : address, lines * row};
                    y += lines;
                } while (count < ARRAYSIZE(regions) && y < height);
                copyBuffer(cmd, pack ? linear : packed, pack ? packed : linear, count, regions);
            }
        };
        const auto directDraw = [&](const Copy &copy) -> const Dispatch * {
            if (copy.dispatch == SIZE_MAX) return nullptr;
            const auto &work = submission.dispatches[copy.dispatch];
            if (!work.draw || !work.draw->coalesce || work.indirect.arguments) return nullptr;
            for (const auto &[texture, writable] : work.staged)
                if (writable || !texture->stagingSource) return nullptr;
            for (auto counter : copy.counters) if (counter) return nullptr;
            return &work;
        };
        const auto continuePass = [&](const Copy &copy, const Copy &following) {
            const auto *current = directDraw(copy);
            if (!current) return false;
            const auto *next = directDraw(following);
            if (!next || current->staged != next->staged) return false;
            const auto &a = *current->draw;
            const auto &b = *next->draw;
            const auto &first = current->pipeline->graphics->description;
            const auto &second = next->pipeline->graphics->description;
            if (a.size.width != b.size.width || a.size.height != b.size.height || a.layers != b.layers ||
                a.depthFormat != b.depthFormat || a.depthAccess != b.depthAccess || a.depth.imageView != b.depth.imageView ||
                first.colorCount != second.colorCount || nativeRasterSampleCount(first) != nativeRasterSampleCount(second))
                return false;
            for (UINT i = 0; i < first.colorCount; ++i)
                if (a.colors[i].imageView != b.colors[i].imageView) return false;
            return true;
        };
        struct Access {
            VkDeviceMemory memory;
            VkDeviceSize first, end;
            bool overlaps(const Access &other) const
            {
                return memory == other.memory && first < other.end && other.first < end;
            }
        };
        struct Transfer { Access read, write; };
        const auto access = [](const std::shared_ptr<Buffer> &buffer, const std::shared_ptr<Texture> &texture,
                               VkDeviceSize offset, VkDeviceSize bytes) -> Access {
            if (texture) {
                if (texture->sparse || texture->staged() || texture->imported) return {};
                return {texture->heap ? texture->heap->backing->memory : texture->memory, 0, VK_WHOLE_SIZE};
            }
            if (!buffer || buffer->backing->sparse) return {};
            const auto &allocation = *buffer->backing;
            if (!bytes) return {allocation.memory, 0, VK_WHOLE_SIZE};
            const auto first = allocation.memoryOffset + offset;
            return {allocation.memory, first, first + bytes};
        };
        Transfer transfers[64];
        UINT transferCount = 0;
        bool passOpen = false, ordered = false;
        for (std::size_t position = 0; position < copies.size(); ++position) {
            const auto &copy = copies[position];
            if (timing && copy.dispatch == SIZE_MAX && !copy.resolve && !copy.patternBytes && !copy.attachment &&
                !copy.clear.aspectMask && !copy.acceleration && !copy.query && copy.queryRange.spans.empty()) {
                if (copy.from && copy.to)
                    copiedBytes += imageBytes(*copy.from, copy.image.extent, copy.image.srcSubresource.layerCount);
                else if (copy.from && copy.destination)
                    readbackBytes += imageBytes(*copy.from, copy.footprint.imageExtent, copy.footprint.imageSubresource.layerCount);
                else if (copy.to && copy.source)
                    uploadBytes += imageBytes(*copy.to, copy.footprint.imageExtent, copy.footprint.imageSubresource.layerCount);
                else if (copy.source && copy.destination)
                    copiedBytes += copy.region.size;
            }
            if (!passOpen) {
                Transfer transfer{};
                if (copy.dispatch == SIZE_MAX && !copy.acceleration && !copy.query && copy.queryRange.spans.empty() &&
                    !copy.attachment && !copy.clear.aspectMask && !copy.patternBytes && !copy.resolve && !copy.planeRowBytes &&
                    (!submission.display || position != capture)) {
                    const auto bytes = copy.from || copy.to ? 0 : copy.region.size;
                    transfer.read = access(copy.source, copy.from, copy.region.srcOffset, bytes);
                    if (transfer.read.memory || (!copy.source && !copy.from))
                        transfer.write = access(copy.destination, copy.to, copy.region.dstOffset, bytes);
                }
                const bool independent = transfer.write.memory && transferCount && transferCount < ARRAYSIZE(transfers) &&
                    std::none_of(transfers, transfers + transferCount, [&](const auto &prior) {
                        return prior.write.overlaps(transfer.read) || prior.write.overlaps(transfer.write) ||
                               prior.read.overlaps(transfer.write);
                    });
                if (!independent) {
                    if (!ordered) synchronize();
                    transferCount = 0;
                }
                if (transfer.write.memory) transfers[transferCount++] = transfer;
                ordered = copy.dispatch == SIZE_MAX && !copy.query && !copy.acceleration && copy.queryRange.spans.empty() &&
                    !copy.source && !copy.destination && !copy.from && !copy.to && !copy.attachment;
            }
            if (copy.from && copy.from->staged()) transferStaged(*copy.from, false);
            if (copy.to && copy.to != copy.from && copy.to->staged()) transferStaged(*copy.to, false);
            if (copy.acceleration) {
                const auto &op = *copy.acceleration;
                if (op.geometry) {
                    const auto *ranges = op.geometry->ranges.data();
                    cmdBuildAccelerationStructures(cmd, 1, &op.geometry->info, &ranges);
                } else if (op.destination) {
                    auto info = vkInfo<VkCopyAccelerationStructureInfoKHR>(VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR);
                    info.src = op.source;
                    info.dst = op.destination;
                    info.mode = op.mode;
                    cmdCopyAccelerationStructure(cmd, &info);
                }
                if ((op.geometry || op.destination) && !op.properties.empty()) synchronize();
                for (const auto &property : op.properties) {
                    if (property.bytes) {
                        updateBuffer(cmd, property.destination, property.offset, property.bytes, property.values);
                        continue;
                    }
                    if (property.source) {
                        cmdResetQueryPool(cmd, property.pool, 0, 1);
                        cmdWriteAccelerationStructuresProperties(cmd, 1, &property.source, property.type, property.pool, 0);
                    }
                    if (property.destination)
                        cmdCopyQueryPoolResults(cmd, property.pool, 0, 1, property.destination, property.offset, 8,
                            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                }
                continue;
            }
            if (!copy.queryRange.spans.empty()) {
                const auto &range = copy.queryRange;
                const auto destination = copy.destination->backing->native;
                if (!range.count) {
                    fillBuffer(cmd, destination, copy.region.dstOffset, copy.region.size, 0);
                    continue;
                }
                const bool reduce = copy.dispatch != SIZE_MAX;
                const auto target = reduce ? submission.computeScratch->backing->native : destination;
                VkDeviceSize targetOffset = reduce ? copy.region.size : copy.region.dstOffset;
                VkDeviceSize meshOffset = targetOffset + (range.count - range.meshCount) * copy.region.size;
                for (const auto &span : range.spans) {
                    if (!span.count) continue;
                    auto &offset = span.samples->primitives ? meshOffset : targetOffset;
                    constexpr auto flags = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT;
                    cmdCopyQueryPoolResults(cmd, span.samples->pool, span.first, span.count, target,
                        offset, copy.region.size, flags);
                    if (span.samples->primitives)
                        cmdCopyQueryPoolResults(cmd, span.samples->primitives, span.first, span.count, target,
                            offset + 3 * sizeof(UINT64), copy.region.size, flags);
                    offset += span.count * copy.region.size;
                }
                if (!reduce) continue;
                synchronize();
            }
            if (copy.query) {
                const auto pool = copy.query->pool;
                if (copy.count) {
                    cmdCopyQueryPoolResults(cmd, pool, copy.first, copy.count, copy.destination->backing->native,
                        copy.region.dstOffset, copy.query->stride, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                } else {
                    cmdResetQueryPool(cmd, pool, copy.first, 1);
                    cmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, copy.first);
                }
            } else if (copy.dispatch != SIZE_MAX) {
                const auto &dispatch = submission.dispatches[copy.dispatch];
                if (dispatch.graph) {
                    const auto &node = *dispatch.graph;
                    if (node.counters.buffer) fillBuffer(cmd, node.counters.buffer, 0, node.counters.range, 0);
                    updateWords(node.backing.buffer, node.backing.offset + node.offset, node.upload);
                    for (const auto &[index, value] : node.patches)
                        updateBuffer(cmd, node.backing.buffer, node.backing.offset + VkDeviceSize(index) * 4, sizeof(value), &value);
                    synchronize();
                }
                if (dispatch.draw && dispatch.draw->remappedIndices)
                    dispatch.draw->index = submission.computeScratch->backing->native;
                const bool transformImageWords = dispatch.pipeline->transform == WordTransform::Depth24 ||
                    dispatch.pipeline->transform == WordTransform::OpaqueBgrx;
                const auto transferDepth = [&](bool before) {
                    const auto scratch = submission.computeScratch->backing->native;
                    const auto &image = copy.image;
                    const auto width = image.extent.width, height = image.extent.height;
                    if (before == bool(copy.from)) {
                        const auto pixels = (VkDeviceSize(width) * height + 3) & ~VkDeviceSize(3);
                        VkBufferImageCopy planes[2]{};
                        planes[0].bufferOffset = pixels * copy.packedDepthBytes;
                        planes[0].imageSubresource = before ? image.srcSubresource : image.dstSubresource;
                        planes[0].imageOffset = before ? image.srcOffset : image.dstOffset;
                        planes[0].imageExtent = image.extent;
                        planes[1] = planes[0];
                        planes[1].bufferOffset += pixels * sizeof(UINT);
                        planes[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
                        if (before) readback(cmd, copy.from->image, general, scratch, 2, planes);
                        else upload(cmd, scratch, copy.to->image, general, 2, planes);
                    } else {
                        const auto &linear = before ? copy.source : copy.destination;
                        copyRows(scratch, linear->backing->native, copy.footprint.bufferOffset,
                            VkDeviceSize(copy.footprint.bufferRowLength) * copy.packedDepthBytes,
                            VkDeviceSize(width) * copy.packedDepthBytes, height, before);
                    }
                };
                if (copy.packedDepthBytes) {
                    transferDepth(true);
                    synchronize();
                } else if (copy.to && copy.to->feedback.format && copy.from) {
                    readback(cmd, copy.from->image, general, submission.computeScratch->backing->native, 1, &copy.footprint);
                    synchronize();
                } else if (copy.indexSource) {
                    copyBuffer(cmd, copy.indexSource, submission.computeScratch->backing->native, 1, &copy.region);
                    synchronize();
                } else if (transformImageWords) {
                    const VkBufferImageCopy source{0, 0, 0, copy.image.srcSubresource, copy.image.srcOffset, copy.image.extent};
                    readback(cmd, copy.from->image, general, submission.computeScratch->backing->native, 1, &source);
                    synchronize();
                }
                if (!passOpen)
                    for (const auto &entry : dispatch.staged) transferStaged(*entry.first, false);
                const auto transferBlend = [&](bool store) {
                    if (!dispatch.draw || dispatch.draw->blendTransfers.empty()) return;
                    synchronize();
                    for (const auto index : dispatch.draw->blendTransfers) {
                        const auto &work = submission.dispatches[index + store];
                        cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, work.pipeline->native);
                        cmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, work.pipeline->layout, 0, 1,
                                              &work.descriptors, 0, nullptr);
                        cmdDispatch(cmd, work.dimensions.first, work.dimensions.second, work.dimensions.third);
                    }
                    synchronize();
                };
                transferBlend(false);
                const auto &p = *dispatch.pipeline;
                const auto &variant = dispatch.instance();
                const auto point = dispatch.draw ? VK_PIPELINE_BIND_POINT_GRAPHICS : dispatch.rays ?
                    VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR : VK_PIPELINE_BIND_POINT_COMPUTE;
                const auto *previous = passOpen ? &submission.dispatches[copies[position - 1].dispatch] : nullptr;
                const bool samePipeline = previous && previous->draw->native == dispatch.draw->native;
                if (!samePipeline) cmdBindPipeline(cmd, point, dispatch.draw ? dispatch.draw->native : variant.native);
                if (dispatch.pushOffset != UINT32_MAX && (!samePipeline || previous->pushOffset != dispatch.pushOffset))
                    cmdPushDescriptorSet(cmd, point, variant.layout, 0, static_cast<UINT>(variant.writeCount),
                                         updates.pushes.data() + dispatch.pushOffset);
                if (dispatch.descriptors && (!samePipeline || previous->descriptors != dispatch.descriptors))
                    cmdBindDescriptorSets(cmd, point, variant.layout, 0, 1, &dispatch.descriptors, 0, nullptr);
                const bool replay = dispatch.draw && p.graphics->replaySamples;
                const UINT argumentBytes = replay ? p.pushBytes - UINT(sizeof(UINT)) : p.pushBytes;
                if (argumentBytes)
                    cmdPushConstants(cmd, variant.layout, p.stages, 0, argumentBytes, dispatch.arguments.data());
                for (UINT i = 0; i < CounterCount; ++i) {
                    if (!copy.counters[i]) continue;
                    const UINT index = copy.counters[i] - 1;
                    const auto pool = counters[i].pool->pool;
                    if (i >= StreamBase) beginIndexedQuery(cmd, pool, index, 0, i - StreamBase);
                    else cmdBeginQuery(cmd, pool, index, i == Occlusion ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
                    if (i == MeshStats) cmdBeginQuery(cmd, counters[i].pool->primitives, index, 0);
                }
                if (dispatch.draw) {
                    const auto &desc = p.graphics->description;
                    const auto samples = replay ? rasterSampleCount(desc) : 1u;
                    const bool keep = position + 1 < copies.size() && continuePass(copy, copies[position + 1]);
                    for (UINT sample = 0; sample < samples; ++sample) {
                        if (replay) {
                            if (!(desc.sampleMask & (1u << sample))) continue;
                            cmdPushConstants(cmd, variant.layout, p.stages, argumentBytes, sizeof(sample), &sample);
                        }
                        if (timing && !passOpen) ++passes;
                        encodeDraw(cmd, dispatch, zeroInput, previous ? previous->draw.get() : nullptr, !keep);
                    }
                    passOpen = keep;
                } else if (dispatch.rays) {
                    const auto &rays = *dispatch.rays;
                    const auto &regions = rays.regions;
                    const auto &group = dispatch.dimensions;
                    for (UINT z = 0; z < group.third; z += rays.tile[2])
                        for (UINT y = 0; y < group.second; y += rays.tile[1])
                            for (UINT x = 0; x < group.first; x += rays.tile[0]) {
                                if ((x || y || z) && !rays.launchOffsets.empty()) {
                                    synchronize();
                                    const UINT origin[] = {x, y, z};
                                    for (auto offset : rays.launchOffsets)
                                        updateBuffer(cmd, submission.descriptorOffsets->backing->native, offset, sizeof(origin), origin);
                                    synchronize();
                                }
                                cmdTraceRays(cmd, &regions[0], &regions[1], &regions[2], &regions[3],
                                    std::min(rays.tile[0], group.first - x), std::min(rays.tile[1], group.second - y),
                                    std::min(rays.tile[2], group.third - z));
                            }
                } else if (dispatch.indirect.arguments) {
                    const auto &input = dispatch.indirect;
                    for (UINT i = 0; i < input.maximum; ++i)
                        cmdDispatchIndirect(cmd, input.arguments, input.offset + VkDeviceSize(i) * input.stride);
                } else {
                    const auto &group = dispatch.dimensions;
                    if (dispatch.graph && p.dispatchBase) {
                        const auto &origin = dispatch.graph->origin;
                        cmdDispatchBase(cmd, origin[0], origin[1], origin[2], group.first, group.second, group.third);
                    } else cmdDispatch(cmd, group.first, group.second, group.third);
                }
                for (UINT i = 0; i < CounterCount; ++i) {
                    if (!copy.counters[i]) continue;
                    const UINT index = copy.counters[i] - 1;
                    const auto pool = counters[i].pool->pool;
                    if (i == MeshStats) cmdEndQuery(cmd, counters[i].pool->primitives, index);
                    if (i >= StreamBase) endIndexedQuery(cmd, pool, index, i - StreamBase);
                    else cmdEndQuery(cmd, pool, index);
                }
                transferBlend(true);
                for (const auto &entry : dispatch.staged) {
                    if (!entry.second) continue;
                    synchronize();
                    transferStaged(*entry.first, true);
                }
                if (!copy.queryRange.spans.empty()) {
                    synchronize();
                    copyBuffer(cmd, submission.computeScratch->backing->native, copy.destination->backing->native, 1, &copy.region);
                } else if (copy.packedDepthBytes) {
                    synchronize();
                    transferDepth(false);
                } else if (dispatch.pipeline->transform == WordTransform::Depth24 && copy.destination) {
                    synchronize();
                    const auto row = VkDeviceSize(copy.image.extent.width) * sizeof(UINT);
                    const auto pitch = VkDeviceSize(copy.footprint.bufferRowLength) * sizeof(UINT);
                    copyRows(submission.computeScratch->backing->native, copy.destination->backing->native,
                             copy.footprint.bufferOffset, pitch, row, copy.image.extent.height, false);
                } else if (copy.resolve || transformImageWords) {
                    synchronize();
                    upload(cmd, submission.computeScratch->backing->native, copy.to->image, general, 1, &copy.footprint);
                }
            } else if (copy.attachment) {
                auto attachment = vkInfo<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
                attachment.imageView = copy.attachment;
                attachment.imageLayout = general;
                attachment.loadOp = !copy.video && copy.rectangles.empty() ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                attachment.clearValue = copy.value;
                auto rendering = vkInfo<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
                rendering.renderArea.extent = copy.size;
                rendering.layerCount = copy.clear.layerCount;
                if (copy.clear.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
                    rendering.colorAttachmentCount = 1;
                    rendering.pColorAttachments = &attachment;
                }
                if (copy.clear.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) rendering.pDepthAttachment = &attachment;
                if (copy.clear.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) rendering.pStencilAttachment = &attachment;
                cmdBeginRenderingKHR(cmd, &rendering);
                if (copy.video) {
                    const auto &video = *copy.video;
                    const auto &pipeline = *video.pipeline;
                    VkWriteDescriptorSet bindings[2]{};
                    for (UINT i = 0; i < 2; ++i) {
                        auto &binding = bindings[i];
                        binding.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                        binding.dstBinding = i;
                        binding.descriptorCount = 1;
                        binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                        binding.pImageInfo = &video.inputs[i];
                    }
                    cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.native);
                    cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.layout, 0, 2, bindings);
                    cmdPushConstants(cmd, pipeline.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(video.parameters), &video.parameters);
                    const VkViewport viewport{0, 0, float(copy.size.width), float(copy.size.height), 0, 1};
                    cmdSetViewport(cmd, 0, 1, &viewport);
                    cmdSetScissor(cmd, 0, 1, &video.target);
                    cmdDraw(cmd, 3, 1, 0, 0);
                } else if (!copy.rectangles.empty()) {
                    const VkClearAttachment clear{copy.clear.aspectMask, 0, copy.value};
                    clearAttachments(cmd, 1, &clear, static_cast<UINT>(copy.rectangles.size()), copy.rectangles.data());
                }
                cmdEndRenderingKHR(cmd);
            } else if (copy.patternBytes) {
                const auto scratch = copy.transferScratchBytes();
                const auto target = scratch ? transferScratch : copy.destination->backing->native;
                const auto bytes = scratch ? scratch : copy.region.size;
                const auto offset = scratch ? 0 : copy.region.dstOffset;
                if (copy.patternBytes == 4) {
                    fillBuffer(cmd, target, offset, bytes, copy.value.color.uint32[0]);
                } else {
                    UINT seed[Copy::seedBytes / sizeof(UINT)];
                    const auto first = std::min<VkDeviceSize>(bytes, sizeof(seed));
                    for (UINT i = 0; i < first; i += copy.patternBytes)
                        std::memcpy(seed + i / sizeof(UINT), copy.value.color.uint32, copy.patternBytes);
                    updateBuffer(cmd, target, offset, first, seed);
                    for (auto filled = first; filled < bytes; filled *= 2) {
                        synchronize();
                        const VkBufferCopy grow{offset, offset + filled, std::min(filled, bytes - filled)};
                        copyBuffer(cmd, target, target, 1, &grow);
                    }
                }
                if (scratch) {
                    synchronize();
                    if (copy.to) {
                        const auto &area = copy.footprint;
                        const auto slices = area.imageSubresource.layerCount * area.imageExtent.depth;
                        const auto row = copy.region.size / slices / area.imageExtent.height;
                        const auto rows = UINT(scratch / row);
                        const auto group = std::max(1u, rows / area.imageExtent.height);
                        for (UINT z = 0; z < slices; z += group) {
                            auto part = area;
                            const auto count = std::min(group, slices - z);
                            if (copy.to->type == VK_IMAGE_TYPE_3D) {
                                part.imageOffset.z += INT(z);
                                part.imageExtent.depth = count;
                            } else {
                                part.imageSubresource.baseArrayLayer += z;
                                part.imageSubresource.layerCount = count;
                            }
                            for (UINT y = 0; y < area.imageExtent.height; y += rows) {
                                part.imageOffset.y = area.imageOffset.y + INT(y);
                                part.imageExtent.height = std::min(rows, area.imageExtent.height - y);
                                upload(cmd, target, copy.to->image, general, 1, &part);
                            }
                        }
                    } else {
                        for (VkDeviceSize i = 0; i < copy.region.size; i += scratch) {
                            const VkBufferCopy part{0, copy.region.dstOffset + i, std::min(scratch, copy.region.size - i)};
                            copyBuffer(cmd, target, copy.destination->backing->native, 1, &part);
                        }
                    }
                }
            } else if (copy.clear.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT)
                clearColor(cmd, copy.to->image, general, &copy.value.color, 1, &copy.clear);
            else if (copy.blitExtent.width) {
                const auto &image = copy.image;
                const auto corner = [](VkOffset3D begin, VkExtent3D extent) -> VkOffset3D {
                    return {begin.x + INT(extent.width), begin.y + INT(extent.height), begin.z + INT(extent.depth)};
                };
                const VkImageBlit region{image.srcSubresource, {image.srcOffset, corner(image.srcOffset, image.extent)},
                    image.dstSubresource, {image.dstOffset, corner(image.dstOffset, copy.blitExtent)}};
                blitImage(cmd, copy.from->image, general, copy.to->image, general, 1, &region, VK_FILTER_LINEAR);
            } else if (copy.resolve) {
                const auto &image = copy.image;
                const VkImageResolve region{image.srcSubresource, image.srcOffset, image.dstSubresource,
                                            image.dstOffset, image.extent};
                resolveImage(cmd, copy.from->image, general, copy.to->image, general, 1, &region);
            } else if (copy.planeRowBytes) {
                const auto &image = copy.image;
                const auto rows = UINT(transferBytes / copy.planeRowBytes);
                const auto layers = copy.from ? image.srcSubresource.layerCount : image.dstSubresource.layerCount;
                const auto pitch = VkDeviceSize(copy.footprint.bufferRowLength) * (copy.planeRowBytes / image.extent.width);
                for (UINT layer = 0; layer < layers; ++layer) {
                    VkBufferImageCopy source{0, 0, 0, image.srcSubresource, image.srcOffset, image.extent};
                    VkBufferImageCopy destination{0, 0, 0, image.dstSubresource, image.dstOffset, image.extent};
                    source.imageSubresource.baseArrayLayer += layer;
                    destination.imageSubresource.baseArrayLayer += layer;
                    source.imageSubresource.layerCount = destination.imageSubresource.layerCount = 1;
                    for (UINT y = 0; y < image.extent.height; y += rows) {
                        if (layer || y) synchronize();
                        source.imageOffset.y = image.srcOffset.y + INT(y);
                        destination.imageOffset.y = image.dstOffset.y + INT(y);
                        source.imageExtent.height = destination.imageExtent.height = std::min(rows, image.extent.height - y);
                        const auto address = copy.footprint.bufferOffset + y * pitch;
                        if (copy.from) readback(cmd, copy.from->image, general, transferScratch, 1, &source);
                        else copyRows(transferScratch, copy.source->backing->native, address, pitch,
                                      copy.planeRowBytes, source.imageExtent.height, true);
                        synchronize();
                        if (copy.to) upload(cmd, transferScratch, copy.to->image, general, 1, &destination);
                        else copyRows(transferScratch, copy.destination->backing->native, address, pitch,
                                      copy.planeRowBytes, destination.imageExtent.height, false);
                    }
                }
            } else if (copy.from && copy.to)
                copyImage(cmd, copy.from->image, general, copy.to->image, general, 1, &copy.image);
            else if (copy.from)
                readback(cmd, copy.from->image, general, copy.destination->backing->native, 1, &copy.footprint);
            else if (copy.to)
                upload(cmd, copy.source->backing->native, copy.to->image, general, 1, &copy.footprint);
            else if (copy.source)
                copyBuffer(cmd, copy.source->backing->native, copy.destination->backing->native, 1, &copy.region);
            else if (copy.destination)
                fillBuffer(cmd, copy.destination->backing->native, copy.region.dstOffset, copy.region.size,
                           copy.value.color.uint32[0]);
            if (copy.to && copy.to->staged()) {
                synchronize();
                transferStaged(*copy.to, true);
            }
            if (submission.display && position == capture) {
                auto &target = *submission.display->texture;
                if (target.initialized)
                    transition(cmd, target.image, general, general, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_QUEUE_FAMILY_EXTERNAL, queueFamily);
                else
                    transition(cmd, target.image, VK_IMAGE_LAYOUT_UNDEFINED, general, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
                VkImageCopy full{};
                full.srcSubresource = full.dstSubresource = color;
                full.extent = {target.width, target.height, 1};
                if (timing) displayBytes = imageBytes(target, full.extent, 1);
                if (copy.blitExtent.width) synchronize();
                const auto &source = copy.blitExtent.width ? copy.to : copy.from;
                copyImage(cmd, source->image, general, target.image, general, 1, &full);
                transition(cmd, target.image, general, general, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                           queueFamily, VK_QUEUE_FAMILY_EXTERNAL);
            }
        }
        if (!stagedPages.empty()) {
            synchronize();
            transferPages(true);
        }
        if (!stagedPages.empty() || !submission.dispatches.empty() || std::any_of(copies.begin(), copies.end(), [](const Copy &copy) {
                return (copy.destination && copy.destination->backing->storage) ||
                       (copy.to && copy.to->staged() && copy.to->heap->backing->storage);
            })) {
            memory.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                    0, 1, &memory, 0, nullptr, 0, nullptr);
        }
        if (submission.traceSequence)
            cmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queue.timestamps.pool, timestamp + 1);
        status = endCommands(cmd);
        if (recycle)
            for (auto &work : submission.dispatches)
                recycle->push_back({std::move(work.draw), std::move(work.arguments)});
    }
    if (status == VK_SUCCESS) {
        auto timeline = vkInfo<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        auto submit = vkInfo<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        VkSemaphore signals[2] = {queue.timeline, VK_NULL_HANDLE};
        std::uint64_t values[2] = {submission.value, 0};
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        if (submission.display) {
            signals[1] = submission.display->ready;
            values[1] = submission.display->available + 1;
            timeline.waitSemaphoreValueCount = submit.waitSemaphoreCount = 1;
            timeline.pWaitSemaphoreValues = &submission.display->available;
            submit.pWaitSemaphores = &signals[1];
            submit.pWaitDstStageMask = &stage;
        }
        timeline.signalSemaphoreValueCount = submit.signalSemaphoreCount = submission.display ? 2 : 1;
        timeline.pSignalSemaphoreValues = values;
        submit.pSignalSemaphores = signals;
        submit.pNext = &timeline;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &submission.commands;
        if (timing) QueryPerformanceCounter(&submitAt);
        status = submitQueue(nativeQueue, 1, &submit, VK_NULL_HANDLE);
        if (timing) {
            LARGE_INTEGER returned;
            QueryPerformanceCounter(&returned);
            TraceLoggingWrite(vulkanDiagnostics, "SubmitTiming", TraceLoggingLevel(5), TraceLoggingKeyword(2),
                TraceLoggingUInt64(queue.traceClient, "Client"), TraceLoggingUInt64(queue.traceSequence, "Sequence"),
                TraceLoggingUInt64(submission.value, "Submission"), TraceLoggingUInt64(submission.dispatches.size(), "Dispatches"),
                TraceLoggingUInt64(start.QuadPart, "StartQpc"), TraceLoggingUInt64(preparedAt.QuadPart, "DescriptorsReadyQpc"),
                TraceLoggingUInt64(submitAt.QuadPart, "SubmitQpc"), TraceLoggingUInt64(returned.QuadPart, "ReturnQpc"),
                TraceLoggingUInt32(passes, "DrawPasses"), TraceLoggingUInt32(stagedCopies, "StagedImageCopies"),
                TraceLoggingUInt64(stagedBytes, "StagedImageBytes"), TraceLoggingUInt64(copiedBytes, "ResourceCopyBytes"),
                TraceLoggingUInt64(displayBytes, "ViewerBytes"), TraceLoggingUInt64(readbackBytes, "ImageToBufferBytes"),
                TraceLoggingUInt64(uploadBytes, "BufferToImageBytes"));
        }
    }
    if (status != VK_SUCCESS) {
        if (submission.commands)
            freeCommands(device, queue.pool, 1, &submission.commands);
        queue.pending.pop_back();
        return result(status);
    }
    for (auto &[allocation, structures] : submission.builds) allocation->structures.swap(structures);
    for (auto *allocation : initialize) allocation->needsZero = false;
    for (auto &entry : resolvedQueries)
        queryHeaps.at(entry.first.first)->queryRange[entry.first.second] = std::move(entry.second);
    for (auto &entry : writes) entry.first->written.swap(entry.second);
    for (const auto &texture : submission.textures) texture->initialized = true;
    if (submission.display) {
        submission.display->texture->initialized = true;
        submission.display->available += 2;
        nextSlot = (nextSlot + 1) % displaySlots.size();
    }
    queue.submitted = submission.value;
    DeviceReply reply{};
    reply.values[0] = queue.submitted;
    return reply;
}

DeviceReply VulkanDeviceService::State::sparseMappings(Queue &queue, ObjectId id, ObjectId other,
    const std::vector<std::byte> &payload, bool copy)
{
    const auto sparse = [&](ObjectId resource) -> SparseResource * {
        const auto buffer = buffers.find(resource);
        if (buffer != buffers.end() && buffer->second->available() && !buffer->second->parent)
            return buffer->second->backing->sparse.get();
        const auto texture = textures.find(resource);
        return texture != textures.end() && texture->second->available() ? texture->second->sparse.get() : nullptr;
    };
    auto *layout = sparse(id);
    if (!layout || queue.submitted == UINT64_MAX) return failure(E_INVALIDARG);
    struct Change {
        SparsePage page;
        SparseTileRun run;
    };
    std::map<UINT, Change> changes;
    bool valid = true;
    const auto stage = [&](const SparseTileRun &run, UINT offset, const SparsePage &page) {
        UINT64 index;
        const auto *storage = page.heap ? (page.heap->sparseStorage ? page.heap->sparseStorage : page.heap->backing).get() : nullptr;
        if (!flatTile(*layout, run.level, run.slice, run, run.count, index) || offset >= run.count ||
            (storage && ((storage->storage && !layout->hostPages) || !(layout->memoryTypes & (1u << storage->type))))) {
            valid = false;
            return;
        }
        changes[static_cast<UINT>(index) + offset] = {page, {run.x + offset, run.y, run.z, run.level, run.slice, 1}};
    };
    if (copy) {
        const auto *source = sparse(other);
        TileMappingCopy desc{};
        if (!source || payload.size() != sizeof(desc)) return failure(E_INVALIDARG);
        std::memcpy(&desc, payload.data(), sizeof(desc));
        if (desc.flags > 1 || !visitSparseCopies(*layout, *source, desc,
            [&](const SparseTileRun &src, UINT first, const SparseTileRun &dst, UINT start, UINT count) {
                UINT64 index;
                if (!flatTile(*source, src.level, src.slice, src, src.count, index)) {
                    valid = false;
                    return;
                }
                for (UINT i = 0; i < count && valid; ++i) {
                    const auto page = source->pages.find(static_cast<UINT>(index) + first + i);
                    stage(dst, start + i, page == source->pages.end() ? SparsePage{} : page->second);
                }
            })) return failure(E_INVALIDARG);
    } else {
        std::vector<TileUpdateRegion> regions;
        std::vector<TileMappingRange> ranges;
        if (!decodeSparseUpdates(payload.data(), payload.size(), regions, ranges)) return failure(E_INVALIDARG);
        const auto entry = buffers.find(other);
        const auto heap = entry != buffers.end() ? entry->second : nullptr;
        if (other) {
            if (!heap || !heap->available()) return failure(E_INVALIDARG);
            auto &resource = *heap;
            if ((!resource.backing->storage && (resource.backing->memoryOffset + resource.offset) % SparsePageBytes) ||
                resource.anchor || resource.parent || resource.completion ||
                resource.descriptorType != UINT32_MAX || (!layout->buffer && resource.bufferOnly) ||
                (!resource.heap && !resource.backing->storage)) return failure(E_INVALIDARG);
            if (resource.backing->storage && (resource.offset % SparsePageBytes || !layout->hostPages ||
                !(layout->memoryTypes & (1u << resource.backing->type)))) {
                if (!layout->buffer) return failure(DXGI_ERROR_UNSUPPORTED);
                if (!resource.sparseStorage) {
                    const auto created = newBuffer(resource.bytes, BufferStorage::Private, 0, layout->memoryTypes);
                    if (created.status) return created;
                    auto local = std::move(buffers.extract(created.values[0]).mapped());
                    if (!(layout->memoryTypes & (1u << local->backing->type))) return failure(DXGI_ERROR_UNSUPPORTED);
                    resource.sparseStorage = std::move(local->backing);
                }
            }
        }
        const auto tiles = heap ? heap->bytes / SparsePageBytes : 0;
        if (!visitSparseUpdates(*layout, regions, ranges, tiles,
            [&](const SparseTileRun &run, UINT start, UINT count, bool map, UINT64 offset) {
                for (UINT i = 0; i < count && valid; ++i) {
                    SparsePage page{};
                    if (map) {
                        page.heap = heap;
                        page.offset = (heap->sparseStorage ? 0 : heap->backing->memoryOffset + heap->offset) +
                                      (offset + i) * SparsePageBytes;
                    }
                    stage(run, start + i, page);
                }
            })) return failure(E_INVALIDARG);
    }
    if (!valid) return failure(E_INVALIDARG);
    auto pages = layout->pages;
    std::vector<VkSparseMemoryBind> linear;
    std::vector<VkSparseImageMemoryBind> tiles;
    const auto *texture = layout->buffer ? nullptr : textures.at(id).get();
    for (const auto &item : changes) {
        const auto &page = item.second.page;
        const auto &run = item.second.run;
        const auto memory = page.heap ? (page.heap->sparseStorage ? page.heap->sparseStorage : page.heap->backing)->memory : VK_NULL_HANDLE;
        if (page.heap) pages[item.first] = page;
        else pages.erase(item.first);
        if (!texture || run.level == layout->firstPacked) {
            const auto &tail = layout->imageLayout;
            const VkDeviceSize offset = run.x * SparsePageBytes +
                (texture ? tail.imageMipTailOffset + run.slice * tail.imageMipTailStride : 0);
            if (!linear.empty()) {
                auto &last = linear.back();
                if (last.resourceOffset + last.size == offset && last.memory == memory &&
                    (!memory || last.memoryOffset + last.size == page.offset)) {
                    last.size += SparsePageBytes;
                    continue;
                }
            }
            linear.push_back({offset, SparsePageBytes, memory, page.offset, 0});
        } else {
            const auto &shape = layout->imageLayout.formatProperties.imageGranularity;
            const UINT x = run.x * shape.width, y = run.y * shape.height;
            const UINT w = std::min(shape.width, std::max(1u, texture->width >> run.level) - x);
            const UINT h = std::min(shape.height, std::max(1u, texture->height >> run.level) - y);
            tiles.push_back({{texture->aspects, run.level, run.slice}, {int(x), int(y), 0}, {w, h, 1},
                             memory, page.offset, 0});
        }
    }
    const auto value = queue.submitted + 1;
    auto timeline = vkInfo<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
    timeline.signalSemaphoreValueCount = 1;
    timeline.pSignalSemaphoreValues = &value;
    auto info = vkInfo<VkBindSparseInfo>(VK_STRUCTURE_TYPE_BIND_SPARSE_INFO);
    info.pNext = &timeline;
    info.signalSemaphoreCount = 1;
    info.pSignalSemaphores = &queue.timeline;
    VkSparseBufferMemoryBindInfo buffer{};
    VkSparseImageOpaqueMemoryBindInfo opaque{};
    VkSparseImageMemoryBindInfo image{};
    if (!linear.empty()) {
        const auto count = static_cast<UINT>(linear.size());
        if (texture) {
            opaque = {texture->image, count, linear.data()};
            info.imageOpaqueBindCount = 1;
            info.pImageOpaqueBinds = &opaque;
        } else {
            buffer = {buffers.at(id)->backing->native, count, linear.data()};
            info.bufferBindCount = 1;
            info.pBufferBinds = &buffer;
        }
    }
    if (!tiles.empty()) {
        image = {texture->image, static_cast<UINT>(tiles.size()), tiles.data()};
        info.imageBindCount = 1;
        info.pImageBinds = &image;
    }
    const auto status = bindSparse(nativeQueue, 1, &info, VK_NULL_HANDLE);
    if (status != VK_SUCCESS) return result(status);
    queue.submitted = value;
    layout->pages.swap(pages);
    layout->pagesReady = false;
    UINT64 completed = 0;
    const auto waited = collect(queue, completed, value);
    if (waited != VK_SUCCESS) {
        deviceWaitIdle(device);
        return result(waited);
    }
    DeviceReply reply{};
    reply.values[0] = value;
    return reply;
}

DeviceReply VulkanDeviceService::State::release(ObjectId id)
{
    const auto queue = queues.find(id);
    if (queue != queues.end()) {
        auto &native = *queue->second;
        std::uint64_t completed = 0;
        const auto status = collect(native, completed, native.submitted);
        if (status != VK_SUCCESS && status != VK_ERROR_DEVICE_LOST) return result(status);
        queues.erase(queue);
        return result(status);
    }
    const auto buffer = buffers.find(id);
    if (buffer != buffers.end() && buffer->second->backing->storage && !buffer->second->parent)
        return failure(E_INVALIDARG);
    if (buffer != buffers.end()) invalidateAddresses();
    const auto texture = textures.find(id);
    if (texture != textures.end()) {
        const auto releaseViews = [&](const Texture &plane) {
            for (const auto &entry : plane.views) {
                const auto view = imageViews.find(entry.first);
                if (view != imageViews.end() && view->second.resource == id) imageViews.erase(view);
            }
        };
        releaseViews(*texture->second);
        if (texture->second->chroma) releaseViews(*texture->second->chroma);
        readOnly.erase(id);
        textures.erase(texture);
        return {};
    }
    if (buffer != buffers.end() && (buffer->second->flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        buffers.erase(buffer);
        readOnly.erase(id);
        for (auto view = imageViews.begin(); view != imageViews.end();) {
            if (view->second.resource == id) view = imageViews.erase(view);
            else ++view;
        }
        return {};
    }
    if (buffers.erase(id) || recordings.erase(id) || shaders.erase(id) || roots.erase(id) ||
        pipelines.erase(id) || stateObjects.erase(id) || imageViews.erase(id) || queryHeaps.erase(id) || codecs.erase(id))
        return {};
    return failure(E_INVALIDARG);
}

DeviceReply VulkanDeviceService::State::dispatch(const DeviceRequest &request, std::vector<std::byte> payload,
    std::vector<std::uint8_t> &output)
{
    if (payload.size() != request.dataBytes || request.epoch != epoch)
        return failure(E_INVALIDARG);
    const auto operation = static_cast<DeviceOperation>(request.opcode);
    const auto &args = request.args;
    const auto mapped = [&](std::size_t alignment) {
        return copyMappedPayload(args, payload, alignment, [&](ObjectId id, std::uint64_t &length) -> const std::byte * {
            const auto it = buffers.find(id);
            if (it == buffers.end() || it->second->anchor || it->second->parent || it->second->completion || !it->second->backing->storage)
                return nullptr;
            length = it->second->bytes;
            return it->second->backing->storage + it->second->offset;
        });
    };
    if (operation == DeviceOperation::CreateDevice) {
        if (deviceId || !payload.empty())
            return failure(E_INVALIDARG);
        deviceId = allocateObjectId();
        DeviceReply reply{};
        reply.values[0] = deviceId;
        reply.values[1] = VulkanDeviceService::transportFeatures;
        if (videoDevice.available()) reply.values[1] |= TransportFeatureVideoCodec;
        if (deviceFeatures.tessellationShader) reply.values[1] |= TransportFeaturePatchTopology;
        if (mixedSamples) reply.values[1] |= TransportFeatureSampleBroadcast;
        if (deviceFeatures.geometryShader) reply.values[1] |= TransportFeatureLineExpansion;
        if (supportsViewRouting()) reply.values[1] |= TransportFeatureViewInstancing;
        if (supportsSamplerFeedback()) reply.values[1] |= TransportFeatureSamplerFeedback;
        if (supportsGDeflate()) reply.values[1] |= TransportFeatureGDeflate;
        if (features12.samplerFilterMinmax && customBorderLimit) reply.values[1] |= TransportFeatureSamplerCoordinates;
        if (maintenance5 && queryFormat(DXGI_FORMAT_A8_UNORM).values[0])
            reply.values[1] |= TransportFeatureSharedAlpha8;
        reply.values[5] = VulkanDeviceService::extendedFeatures;
        if (supportsColorBlit(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM) &&
            supportsColorBlit(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM))
            reply.values[5] |= ExtendedTransportFeatureColorBlit;
        if (supportsRaytracing()) {
            reply.values[1] |= TransportFeatureRaytracing11;
            reply.values[5] |= ExtendedTransportFeatureRayLibraryLinkage | ExtendedTransportFeatureStateObjectRanges;
        }
        const auto capacity = std::min({physicalLimits.maxSamplerAllocationCount, customBorderLimit,
            physicalLimits.maxPerStageDescriptorSamplers, physicalLimits.maxDescriptorSetSamplers,
            UINT32_MAX / (directSamplerMetadataRegister + 1)});
        if (capacity >= 4000 && features12.shaderSampledImageArrayNonUniformIndexing) {
            reply.values[1] |= TransportFeatureLargeSamplerHeaps;
            reply.values[2] = capacity;
            reply.values[3] = std::max(samplerCompanionRange, capacity - D3D12_MAX_LIVE_STATIC_SAMPLERS);
        }
        if (samplerReduction && imageViewMinLod && customBorderLimit && deviceFeatures.samplerAnisotropy) {
            reply.values[5] |= ExtendedTransportFeatureNativeSamplerFiltering;
            constexpr auto required = TransportFeatureLineExpansion | TransportFeatureLargeSamplerHeaps;
            const auto counts = physicalLimits.framebufferNoAttachmentsSampleCounts & 0x1fu;
            if ((reply.values[1] & required) == required && (counts & 0x1du) == 0x1du &&
                queryFormat(DXGI_FORMAT_A4B4G4R4_UNORM).values[0]) {
                reply.values[1] |= TransportFeatureInterface102;
                reply.values[4] = counts;
                const auto rgb = queryFormat(DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
                if ((rgb.values[3] & 0x13800) == 0x13800 && (rgb.values[4] & ~UINT64_C(3))) {
                    reply.values[1] |= TransportFeatureInterface107;
                    if (shaderDrawParameters && deviceFeatures.drawIndirectFirstInstance)
                        reply.values[1] |= TransportFeatureInterface110 | TransportFeatureIndirectIncrementingConstant;
                }
            }
        }
        if ((reply.values[1] & TransportFeatureInterface110) && supportsRaytracing())
            reply.values[1] |= TransportFeatureWorkGraphs;
        if (meshShaders && driverId == VK_DRIVER_ID_NVIDIA_PROPRIETARY)
            reply.values[5] |= ExtendedTransportFeatureMeshCullStatistics;
        if (computeDerivatives) reply.values[5] |= ExtendedTransportFeatureComputeLod;
        reply.values[7] = (UINT64(totalLanes) << 32) | waveWidth;
        return reply;
    }
    if (!deviceId)
        return failure(DXGI_ERROR_DEVICE_REMOVED);

    if (request.opcode == ASB_D3D_OPEN_SHARED_BUFFER) {
        AsbStandardSurface surface{};
        if (!decodeSharedBuffer(request, payload, surface) || surface.kind != ASB_SURFACE_KIND_BUFFER ||
            (surface.flags & ~ASB_SURFACE_CPU_WRITE_COMBINE))
            return failure(E_INVALIDARG);
        return openPoolBuffer<sliceAlignment>(*this, request, surface, poolOwner, poolBytes, notify);
    }
    if (request.opcode == ASB_D3D_RELEASE) {
        const auto anchor = buffers.find(args[0]);
        if (!payload.empty() || std::any_of(args + 1, args + 8, [](auto value) { return value != 0; }) ||
            anchor == buffers.end() || !anchor->second->anchor)
            return failure(E_INVALIDARG);
        for (const auto &entry : buffers)
            if (entry.first != args[0] && entry.second->backing == anchor->second->backing)
                return failure(E_INVALIDARG);
        invalidateAddresses();
        buffers.erase(anchor);
        return {};
    }
    switch (operation) {
    case DeviceOperation::ConvertLegacyShader: {
        constexpr UINT kinds[] = {1, 0, 5, 2, 3, 4};
        if (args[0] != deviceId || args[1] >= std::size(kinds) || args[2] > 1 ||
            args[3] > 128 || args[4] > 128 || args[5] > 128 || args[6] || args[7])
            return failure(E_INVALIDARG);
        const auto inputs = static_cast<UINT>(args[3]), outputs = static_cast<UINT>(args[4]), patches = static_cast<UINT>(args[5]);
        const auto count = inputs + outputs + patches;
        const auto header = count * sizeof(LegacyShaderSignatureWire);
        if (payload.size() < header + 8 || payload.size() > dxil::maxShaderBytes ||
            (args[2] && count) || (patches && args[1] < static_cast<UINT>(ShaderStage::Hull)))
            return failure(E_INVALIDARG);
        const auto *entries = reinterpret_cast<const LegacyShaderSignatureWire *>(payload.data());
        for (UINT i = 0; i < count; ++i)
            if (entries[i].reserved || entries[i].stream > 3 || entries[i].mask > 15)
                return failure(E_INVALIDARG);
        const auto *code = reinterpret_cast<const UINT *>(payload.data() + header);
        const auto bytes = static_cast<UINT>(payload.size() - header);
        if (args[2]) {
            bool hasDxil = false;
            if (!dxil::inspectContainer(code, bytes, hasDxil) || hasDxil)
                return failure(E_INVALIDARG);
        } else if (bytes % 4 || code[1] != bytes / 4 || code[0] >> 16 != kinds[args[1]] ||
                   ((code[0] >> 4) & 15) < 4 || ((code[0] >> 4) & 15) > 5) {
            return failure(E_INVALIDARG);
        }
        bool reusable = false;
        const auto status = dxil::convertLegacy<true>(code, bytes, args[2] != 0, inputs ? entries : nullptr, inputs,
            outputs ? entries + inputs : nullptr, outputs, patches ? entries + inputs + outputs : nullptr, patches, output, reusable);
        return FAILED(status) ? failure(status) : DeviceReply{};
    }
    case DeviceOperation::QueryVideoCodec:
    case DeviceOperation::OpenVideoCodec: {
        const bool query = operation == DeviceOperation::QueryVideoCodec;
        const auto mode = static_cast<VideoPacketMode>(args[1]);
        const bool encode = mode == VideoPacketMode::NativeEncode;
        if (args[0] != deviceId || payload.size() < sizeof(VideoCodecDescription) ||
            args[2] > (query ? 1u : VideoDecodeRealtimeSpecified | VideoDecodeRealtime) ||
            std::any_of(args + 3, args + 8, [](auto value) { return value != 0; })) return failure(E_INVALIDARG);
        VideoCodecDescription description{};
        std::memcpy(&description, payload.data(), sizeof(description));
        const auto bytes = payload.size() - sizeof(description);
        VideoEncoderConfiguration config{};
        DeviceReply reply{};
        reply.values[1] = VideoCodecNativeOnly;
        if (encode) {
            if (description.direction != VideoDirection::Encode || !VideoEncoderConfiguration::validBytes(bytes,
                description.codec == videoFourcc('h','v','c','1'), description.codec == videoFourcc('a','v','0','1')) ||
                (!query && args[2])) return failure(E_INVALIDARG);
            std::memcpy(&config, payload.data() + sizeof(description), bytes);
            if (driverId == VK_DRIVER_ID_NVIDIA_PROPRIETARY && description.codec == videoFourcc('h','v','c','1') &&
                !(config.hevc.flags & EncodeHevcSao))
                return query ? reply : failure(DXGI_ERROR_UNSUPPORTED);
        } else {
            const auto expected = description.codec == videoFourcc('h','v','c','1') ? VideoPacketMode::DxvaHevc :
                description.codec == videoFourcc('v','p','0','9') ? VideoPacketMode::DxvaVp9 :
                description.codec == videoFourcc('a','v','0','1') ? VideoPacketMode::DxvaAv1 : VideoPacketMode::DxvaAvc;
            if (mode != (query ? VideoPacketMode::Sample : expected) ||
                description.direction != VideoDirection::Decode || bytes || (query && args[2]))
                return query ? reply : failure(DXGI_ERROR_UNSUPPORTED);
        }
        auto codec = std::make_unique<VideoCodec>(videoDevice);
        const auto supported = codec->configure(description, config);
        if (query) {
            if (SUCCEEDED(supported)) {
                reply.values[0] = 1;
                reply.values[1] |= encode ? VideoCodecNativeEncode : VideoCodecNativeDecodeStatistics;
                if (!encode && maxPushDescriptors >= 2) reply.values[1] |= VideoCodecRgbProcessing;
                if (description.codec == videoFourcc('h','v','c','1'))
                    reply.values[1] |= encode ? VideoCodecNativeHevcEncode : VideoCodecNativeHevc | VideoCodecNativeHevcExtendedReferences;
                if (packedVideoFormat(description.format)) reply.values[1] |= VideoCodecNativeHevcRangeExtensions;
                if (description.codec == videoFourcc('a','v','0','1'))
                    reply.values[1] |= encode ? VideoCodecNativeAv1Encode : VideoCodecNativeAv1;
                if (description.codec == videoFourcc('v','p','0','9')) reply.values[1] |= VideoCodecNativeVp9;
                if (args[2]) reply.values[2] = codec->heapBytes;
                if (encode) std::memcpy(&reply.values[3], &codec->limits, sizeof(codec->limits));
            }
            return reply;
        }
        if (FAILED(supported)) return failure(supported);
        NativeMemoryLease charge;
        if (!reserveNativeMemory(account, codec->heapBytes, charge)) return failure(E_OUTOFMEMORY);
        const auto opened = codec->open(charge.get());
        if (FAILED(opened)) return failure(opened);
        reply.values[0] = allocateObjectId();
        codecs.emplace(reply.values[0], CodecSession{std::move(codec), std::move(charge)});
        return reply;
    }
    case DeviceOperation::CreateQueue:
        return payload.empty() && args[0] == deviceId ? newQueue(args[1]) : failure(E_INVALIDARG);
    case DeviceOperation::CreateQueryHeap: {
        if (args[0] != deviceId || !payload.empty() || !args[2] || args[2] > UINT32_MAX)
            return failure(E_INVALIDARG);
        auto heap = std::make_shared<QueryHeap>(*this);
        auto info = vkInfo<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
        switch (args[1]) {
        case VideoDecodeStatisticsHeap:
            if (!videoDevice.decodeOperations) return failure(DXGI_ERROR_UNSUPPORTED);
            info.queryType = VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR;
            heap->stride = sizeof(VideoDecodeStatistics);
            break;
        case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
            if (!deviceFeatures.occlusionQueryPrecise) return failure(DXGI_ERROR_UNSUPPORTED);
            info.queryType = VK_QUERY_TYPE_OCCLUSION;
            break;
        case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
        case D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP:
            if (!timestampBits) return failure(DXGI_ERROR_UNSUPPORTED);
            info.queryType = VK_QUERY_TYPE_TIMESTAMP;
            break;
        case D3D12_QUERY_HEAP_TYPE_SO_STATISTICS:
            if (!transformFeedback || !feedbackLimits.transformFeedbackQueries) return failure(DXGI_ERROR_UNSUPPORTED);
            info.queryType = VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT;
            heap->stride = 2 * sizeof(UINT64);
            break;
        case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1:
        case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
            if (!deviceFeatures.pipelineStatisticsQuery) return failure(DXGI_ERROR_UNSUPPORTED);
            info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            heap->stride = sizeof(UINT64) * (args[1] == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1 ?
                PipelineStatisticsFields : LegacyPipelineStatisticsFields);
            break;
        default: return failure(DXGI_ERROR_UNSUPPORTED);
        }
        if (args[2] > maximumAllocation / heap->stride) return failure(E_OUTOFMEMORY);
        heap->type = info.queryType;
        info.queryCount = static_cast<UINT>(args[2]);
        if (!reserveNativeMemory(account, UINT64(info.queryCount) * heap->stride, heap->residency.charge))
            return failure(E_OUTOFMEMORY);
        heap->written.resize(info.queryCount);
        if (heap->type == VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR) {
            heap->statistics.resize(info.queryCount);
        } else if (heap->type != VK_QUERY_TYPE_TIMESTAMP) {
            heap->queryRange.resize(info.queryCount);
        } else {
            const auto status = createQueryPool(device, &info, nullptr, &heap->pool);
            if (status != VK_SUCCESS) return result(status);
        }
        DeviceReply reply{};
        reply.values[0] = allocateObjectId();
        queryHeaps.emplace(reply.values[0], std::move(heap));
        return reply;
    }
    case DeviceOperation::CreateStateObject: {
        if (!supportsRaytracing() || args[0] != deviceId || !mapped(1) || payload.empty()) return failure(E_INVALIDARG);
        const auto parent = stateObjects.find(args[1]);
        if (args[1] && parent == stateObjects.end()) return failure(E_INVALIDARG);
        auto object = std::make_shared<StateObject>();
        const auto *prior = args[1] ? parent->second.get() : nullptr;
        WorkerGraphDecoder<StateObject> decoder(*object, prior, [&](bool executable) {
            return !executable || (shaderDrawParameters && deviceFeatures.drawIndirectFirstInstance);
        });
        auto status = object->decode(payload.data(), payload.size(), roots, stateObjects, prior, [] { return false; }, &decoder);
        if (status) return failure(status);
        if (object->type == state_object::executableType) {
            status = decoder.compile(roots, [&](GraphProgram &program) { return buildGraph(*object, program).status; });
            if (status) return failure(status);
        } else {
            const auto built = buildRays(*object);
            if (built.status) return built;
        }
        DeviceReply reply{};
        reply.values[0] = allocateObjectId();
        stateObjects.emplace(reply.values[0], std::move(object));
        return reply;
    }
    case DeviceOperation::QueryStateObject: {
        const auto found = stateObjects.find(args[1]);
        if (args[0] != deviceId || found == stateObjects.end() || args[2] > 3 || payload.empty() ||
            std::memchr(payload.data(), 0, payload.size())) return failure(E_INVALIDARG);
        const auto &object = *found->second;
        const std::string_view name(reinterpret_cast<const char *>(payload.data()), payload.size());
        DeviceReply reply{};
        const auto query = static_cast<StateObjectQuery>(args[2]);
        if (query == StateObjectQuery::ProgramIdentifier || query == StateObjectQuery::WorkGraphMemory) {
            if (!object.queryGraph(name, query, args[1], deviceId, reply.values)) return failure(E_INVALIDARG);
        } else if (query == StateObjectQuery::ShaderStackSize)
            reply.values[0] = object.shaderStackSize(name);
        else {
            ShaderIdentifierWire id{};
            if (const auto serial = object.identifier(name, id)) {
                std::memcpy(reply.values, &id, sizeof(id));
                reply.values[4] = 1;
                reply.values[5] = serial;
            }
        }
        return reply;
    }
    case DeviceOperation::QueryRaytracingPrebuild: {
        if (!raytracing || args[0] != deviceId) return failure(E_INVALIDARG);
        RaytracingInputsWire inputs{};
        std::vector<RaytracingGeometryWire> geometry;
        VulkanRaytracingGeometry build;
        RaytracingPrebuildWire sizes{};
        if (!decodeRaytracingPrebuild(payload.data(), payload.size(), inputs, geometry) ||
            !build.prepare(inputs, geometry, accelerationLimits, 0, nullptr, [](UINT f) { return imageFormat(f).native; }) ||
            !build.sizes(device, getAccelerationStructureBuildSizes, sizes)) return failure(E_INVALIDARG);
        DeviceReply reply{};
        reply.values[0] = sizes.resultBytes;
        reply.values[1] = sizes.scratchBytes;
        reply.values[2] = sizes.updateScratchBytes;
        return reply;
    }
    case DeviceOperation::QueryDeviceInfo: {
        if (args[0] != deviceId || !payload.empty()) return failure(E_INVALIDARG);
        DeviceReply reply{};
        reply.values[0] = unified;
        reply.values[1] = maximumAllocation;
        reply.values[3] |= NativeFeatureInvertedViewportHeight | NativeFeatureInvertedViewportDepth |
                           NativeFeatureUnrestrictedCopyPitch;
        if (deviceFeatures.sparseBinding) reply.values[3] |= NativeFeatureSparseResources;
        if (deviceFeatures.shaderResourceResidency) reply.values[3] |= NativeFeatureSparseResidency;
        if (samplerReduction) reply.values[3] |= NativeFeatureSamplerReduction | NativeFeaturePointMipReduction;
        if (deviceFeatures.robustBufferAccess) reply.values[3] |= NativeFeatureCrossAdapterSwizzle;
        if (deviceFeatures.depthBounds) reply.values[3] |= NativeFeatureDepthBounds;
        if (mixedSamples) reply.values[3] |= NativeFeatureTargetIndependentRasterization;
        if (deviceFeatures.logicOp) reply.values[3] |= NativeFeatureLogicOperation;
        if (supportsViewRouting()) reply.values[3] |= NativeFeatureViewportLayerIndex | NativeFeatureViewInstancing;
        if (sampleLocations) reply.values[3] |= NativeFeatureSamplePositions;
        if (cmdSetVertexInput) reply.values[3] |= NativeFeatureUnrestrictedVertexAlignment;
        if (stencilExport) reply.values[3] |= NativeFeatureStencilExport;
        if (supportsSamplerFeedback()) reply.values[3] |= NativeFeatureSamplerFeedback;
        if (supportsGDeflate()) reply.values[3] |= NativeFeatureGDeflate;
        if (pixelInterlock) reply.values[3] |= NativeFeatureRasterOrderGroups;
        if (barycentrics) reply.values[3] |= NativeFeatureBarycentrics;
        if (calibratedTimestamps) reply.values[3] |= NativeFeatureTimestampQueries;
        if (supportsSubgroup(VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, VK_SUBGROUP_FEATURE_BASIC_BIT |
                VK_SUBGROUP_FEATURE_VOTE_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT |
                VK_SUBGROUP_FEATURE_SHUFFLE_BIT | VK_SUBGROUP_FEATURE_QUAD_BIT) &&
            deviceFeatures.robustBufferAccess && shaderCompilerAvailable()) {
            reply.values[3] |= NativeFeatureShaderModel60 | NativeFeatureShaderModel61;
            if (deviceFeatures.shaderInt64) reply.values[3] |= NativeFeatureInt64Arithmetic;
            if (storage16 && deviceFeatures.shaderInt16 && features12.shaderFloat16 && features12.shaderSubgroupExtendedTypes) {
                reply.values[3] |= NativeFeatureArithmetic16 | NativeFeatureShaderModel64;
                if (subgroupOperations & PartitionedSubgroup) {
                    reply.values[3] |= NativeFeatureShaderModel65;
                    if (meshShaders) reply.values[3] |= NativeFeatureMeshShaders;
                    if (computeDerivatives && demoteToHelper && deviceFeatures.shaderInt64 && features12.shaderBufferInt64Atomics &&
                        features12.shaderStorageBufferArrayNonUniformIndexing && features12.shaderSampledImageArrayNonUniformIndexing &&
                        features12.shaderStorageImageArrayNonUniformIndexing && features12.shaderUniformTexelBufferArrayNonUniformIndexing &&
                        features12.shaderStorageTexelBufferArrayNonUniformIndexing) {
                        reply.values[3] |= NativeFeatureShaderModel66;
                        if (supportsRaytracing()) {
                            reply.values[3] |= NativeFeatureRaytracing | NativeFeatureRaytracing11 | NativeFeatureRaytracingSerialization;
                            std::memcpy(reply.values + 4, raytracingIdentifier, sizeof(raytracingIdentifier));
                        }
                        if (meshDerivatives) reply.values[3] |= NativeFeatureMeshDerivatives;
                        if (quadControl) {
                            reply.values[3] |= NativeFeatureShaderModel67;
                            if (maintenance8 && deviceFeatures.shaderImageGatherExtended && features12.samplerFilterMinmax &&
                                customBorderLimit && physicalLimits.minTexelOffset <= -8 && physicalLimits.maxTexelOffset >= 7) {
                                reply.values[3] |= NativeFeatureAdvancedTextureOps;
                                if (deviceFeatures.shaderStorageImageMultisample &&
                                    deviceFeatures.shaderStorageImageReadWithoutFormat && deviceFeatures.shaderStorageImageWriteWithoutFormat &&
                                    (physicalLimits.storageImageSampleCounts & VK_SAMPLE_COUNT_4_BIT))
                                    reply.values[3] |= NativeFeatureWritableMultisample;
                            }
                        }
                        if (nullDescriptor) reply.values[3] |= NativeFeatureAtomic64Heap;
                        if (imageInt64Atomics) reply.values[3] |= NativeFeatureAtomic64Typed;
                        if (features12.shaderSharedInt64Atomics) reply.values[3] |= NativeFeatureAtomic64Group;
                    }
                }
            }
            if (deviceFeatures.shaderFloat64) reply.values[3] |= NativeFeatureDoubleArithmetic;
        }
        return reply;
    }
    case DeviceOperation::QueryFormatInfo:
        if (args[0] != deviceId || !payload.empty() || args[1] > UINT32_MAX) return failure(E_INVALIDARG);
        return queryFormat(static_cast<UINT>(args[1]));
    case DeviceOperation::CreateGraphicsPipeline: {
        if (args[0] != deviceId) return failure(E_INVALIDARG);
        if (payload.size() == sizeof(ViewInstancedPipelineWire)) {
            ViewInstancedPipelineWire group{};
            std::memcpy(&group, payload.data(), sizeof(group));
            if (!supportsViewRouting() || !group.views.count || !validViewInstancing(group.views))
                return failure(E_INVALIDARG);
            auto parent = std::make_shared<Pipeline>(*this);
            parent->graphics = std::make_unique<GraphicsState>();
            parent->views = group.views;
            for (UINT i = 0; i < MaxViewInstances; ++i) {
                if (i >= group.views.count) {
                    if (group.pipelines[i]) return failure(E_INVALIDARG);
                    continue;
                }
                const auto found = pipelines.find(group.pipelines[i]);
                if (found == pipelines.end()) return failure(E_INVALIDARG);
                const auto &child = found->second;
                if (!child->graphics || child->views.count ||
                    !(child->graphics->description.pipelineFlags & NativeViewShaderRouting)) return failure(E_INVALIDARG);
                if (!i) {
                    parent->root = child->root;
                    parent->graphics->description = child->graphics->description;
                } else if (parent->root != child->root ||
                    !compatibleViewPipelines(parent->graphics->description, child->graphics->description))
                    return failure(E_INVALIDARG);
                parent->children[i] = child;
            }
            DeviceReply reply{};
            reply.values[0] = allocateObjectId();
            pipelines.emplace(reply.values[0], std::move(parent));
            return reply;
        }
        auto graphics = std::make_unique<GraphicsState>();
        auto &d = graphics->description;
        if (!decodeGraphicsPipeline(shaders, request, payload, d, graphics->stages)) return failure(E_INVALIDARG);
        const auto root = roots.find(d.root);
        if (root == roots.end() || bool(d.vertex) == bool(d.mesh) || d.colorCount > physicalLimits.maxColorAttachments ||
            (d.mesh && (d.geometry || d.hull || d.domain || d.streamOutput.count)) || (!d.mesh && d.amplification) ||
            !d.sampleCount || d.sampleCount > 16 || (d.sampleCount & (d.sampleCount - 1)) ||
            !nativeSampleQuality(d.sampleCount, d.sampleQuality) || (d.sampleQuality && !physicalLimits.standardSampleLocations))
            return failure(E_INVALIDARG);
        if (bool(d.hull) != bool(d.domain)) return failure(E_INVALIDARG);
        if ((d.geometry && !deviceFeatures.geometryShader) || (d.hull && !deviceFeatures.tessellationShader) ||
            (d.mesh && !meshShaders) ||
            d.raster.conservative || payload.size() > sizeof(d)) return failure(E_NOTIMPL);
        if (d.mesh) d.elementCount = 0;
        if (d.raster.forcedSamples) {
            const auto count = d.raster.forcedSamples;
            if (d.depthFormat || d.depth.depthEnable || d.depth.stencilEnable || d.depth.depthBounds ||
                (count != 1 && count != 4 && count != 8 && count != 16)) return failure(E_INVALIDARG);
            if (d.sampleCount != 1 && !singleSampleOutputlessOverride(d) && !(d.pipelineFlags & NativeSampleBroadcast))
                return failure(DXGI_ERROR_UNSUPPORTED);
            if (d.colorCount && count != d.sampleCount && !mixedSamples) return failure(DXGI_ERROR_UNSUPPORTED);
        }
        if (!d.colorCount && !d.depthFormat && !(physicalLimits.framebufferNoAttachmentsSampleCounts & rasterSampleCount(d)))
            return failure(DXGI_ERROR_UNSUPPORTED);
        for (UINT i = 0; i < d.colorCount; ++i) {
            auto &format = d.colorFormats[i];
            if (format >= 192) return failure(E_INVALIDARG);
            if (format && !(queryFormat(format).values[3] & 0x1000)) format = DXGI_FORMAT_UNKNOWN;
        }
        if (d.streamOutput.count) {
            const auto &wire = d.streamOutput;
            if (!transformFeedback || wire.strideCount > feedbackLimits.maxTransformFeedbackBuffers)
                return failure(DXGI_ERROR_UNSUPPORTED);
            if (wire.strideCount > ARRAYSIZE(wire.strides) || wire.count > ARRAYSIZE(wire.entries))
                return failure(E_INVALIDARG);
            if (wire.rasterizedStream && wire.rasterizedStream != D3D12_SO_NO_RASTERIZED_STREAM &&
                (!geometryStreams || !feedbackLimits.transformFeedbackRasterizationStreamSelect ||
                 wire.rasterizedStream >= feedbackLimits.maxTransformFeedbackStreams))
                return failure(DXGI_ERROR_UNSUPPORTED);
            UINT total[4]{}, sizes[4]{};
            for (UINT i = 0; i < wire.count; ++i) {
                const auto &entry = wire.entries[i];
                if (entry.stream >= ARRAYSIZE(total) || (entry.stream && !d.geometry)) return failure(E_INVALIDARG);
                if (entry.stream >= feedbackLimits.maxTransformFeedbackStreams || (entry.stream && !geometryStreams))
                    return failure(DXGI_ERROR_UNSUPPORTED);
                if (entry.slot >= wire.strideCount || !entry.mask || entry.mask > 15) return failure(E_INVALIDARG);
                const auto slot = entry.slot;
                graphics->feedbackSlots |= 1u << slot;
                for (UINT mask = entry.mask; mask; mask &= mask - 1) {
                    sizes[slot] += 4;
                    total[entry.stream] += 4;
                }
                if (sizes[slot] > wire.strides[slot] || wire.strides[slot] % 4) return failure(E_INVALIDARG);
                if (sizes[slot] > feedbackLimits.maxTransformFeedbackBufferDataSize ||
                    wire.strides[slot] > feedbackLimits.maxTransformFeedbackBufferDataStride ||
                    total[entry.stream] > feedbackLimits.maxTransformFeedbackStreamDataSize) return failure(DXGI_ERROR_UNSUPPORTED);
            }
        }
        if (dualSourceBlendTarget(d.blend.targets[0])) {
            if (!deviceFeatures.dualSrcBlend) return failure(DXGI_ERROR_UNSUPPORTED);
            d.colorCount = std::min(d.colorCount, 1u);
        }
        if (d.depthFormat >= 192) return failure(E_INVALIDARG);
        if (!(imageFormat(d.depthFormat).aspects & VK_IMAGE_ASPECT_DEPTH_BIT)) d.depthFormat = DXGI_FORMAT_UNKNOWN;
        auto pipeline = std::make_shared<Pipeline>(*this);
        pipeline->root = root->second;
        pipeline->graphics = std::move(graphics);
        const auto built = graphicsPipeline(*pipeline);
        if (built.status) return built;
        if (!pipeline->graphics->multipleFeedbackSlots()) {
            if (pipeline->graphics->hull) pipeline->graphics->stages.hull.reset();
            else pipeline->graphics->stages = {};
        }
        prepareInitialPipeline(*pipeline);
        DeviceReply reply{};
        reply.values[0] = allocateObjectId();
        pipelines.emplace(reply.values[0], std::move(pipeline));
        return reply;
    }
    case DeviceOperation::SetGraphicsTopologyVariant: {
        const auto found = pipelines.find(args[1]);
        if (args[0] != deviceId || found == pipelines.end() || !found->second->graphics) return failure(E_INVALIDARG);
        const auto &parent = found->second;
        const auto views = parent->views.count;
        const auto children = views ? views : 1u;
        if (args[4] == static_cast<UINT>(GraphicsTopologyVariant::VertexAdjacency)) {
            const auto variant = pipelines.find(args[2]);
            if (variant == pipelines.end() || variant == found || !payload.empty() || args[3] ||
                std::memcmp(&variant->second->views, &parent->views, sizeof(parent->views))) return failure(E_INVALIDARG);
            for (UINT i = 0; i < children; ++i) {
                const auto &base = views ? parent->children[i] : parent;
                const auto &child = views ? variant->second->children[i] : variant->second;
                if (!base || !child || base == child || !base->graphics || !child->graphics ||
                    !child->graphics->geometry || !(child->graphics->description.pipelineFlags & NativeVertexPassthroughGeometry) ||
                    base->graphics->description.topology != child->graphics->description.topology ||
                    (base->graphics->geometry && (!base->graphics->feedbackSlots || !child->graphics->feedbackSlots)) ||
                    (child->graphics->geometryInput != D3D_PRIMITIVE_LINE_ADJ &&
                     child->graphics->geometryInput != D3D_PRIMITIVE_TRIANGLE_ADJ) ||
                    base->graphics->geometryInput == child->graphics->geometryInput) return failure(E_INVALIDARG);
            }
            for (UINT i = 0; i < children; ++i) {
                const auto &base = views ? parent->children[i] : parent;
                base->graphics->topologyVariants.emplace(VertexAdjacencyVariantKey, views ? variant->second->children[i] : variant->second);
            }
            return {};
        }
        if (args[4] != static_cast<UINT>(GraphicsTopologyVariant::HullInputCount) || !args[3] || args[3] > 32)
            return failure(E_INVALIDARG);
        const auto count = static_cast<UINT>(args[3]);
        std::array<ObjectId, MaxViewInstances> hulls{};
        if (views) {
            if (args[2] || payload.size() != views * sizeof(ObjectId)) return failure(E_INVALIDARG);
            std::memcpy(hulls.data(), payload.data(), payload.size());
        } else {
            if (!payload.empty()) return failure(E_INVALIDARG);
            hulls[0] = args[2];
        }
        std::array<std::shared_ptr<Pipeline>, MaxViewInstances> variants;
        for (UINT i = 0; i < children; ++i) {
            const auto &base = views ? parent->children[i] : parent;
            const auto hull = findShader(shaders, hulls[i]);
            if (!base || !base->graphics || !base->graphics->hull || !hull || hull->stage != ShaderStage::Hull)
                return failure(E_INVALIDARG);
            const auto &original = *base->graphics;
            if (original.patchInput == count || original.topologyVariants.count(count)) continue;
            auto variant = std::make_shared<Pipeline>(*this);
            variant->root = base->root;
            variant->graphics = std::make_unique<GraphicsState>();
            auto &graphics = *variant->graphics;
            graphics.description = original.description;
            graphics.description.hull = hulls[i];
            graphics.feedbackSlots = original.feedbackSlots;
            graphics.stages = original.stages;
            graphics.stages.hull = hull;
            const auto built = graphicsPipeline(*variant);
            if (built.status) return built;
            if (graphics.patchInput != count) return failure(E_INVALIDARG);
            if (!graphics.multipleFeedbackSlots()) graphics.stages = {};
            variants[i] = std::move(variant);
        }
        for (UINT i = 0; i < children; ++i) {
            if (!variants[i]) continue;
            const auto &base = views ? parent->children[i] : parent;
            base->graphics->topologyVariants.emplace(count, std::move(variants[i]));
        }
        return {};
    }
    case DeviceOperation::CreateComputePipeline: {
        const auto shader = shaders.find(args[1]);
        const auto root = roots.find(args[2]);
        if (args[0] != deviceId || !payload.empty() || shader == shaders.end() || root == roots.end() ||
            shader->second->stage != ShaderStage::Compute)
            return failure(E_INVALIDARG);
        return computePipeline(*shader->second, root->second);
    }
    case DeviceOperation::CreateSampler: {
        if (args[0] != deviceId || args[1] > UINT32_MAX || args[2] > 3 || payload.size() != sizeof(D3D12_SAMPLER_DESC))
            return failure(E_INVALIDARG);
        D3D12_SAMPLER_DESC desc{};
        std::memcpy(&desc, payload.data(), sizeof(desc));
        const Sampler *entry = nullptr;
        const auto status = sampler(desc, static_cast<UINT>(args[1]), entry);
        if (FAILED(status)) return failure(status);
        DeviceReply reply{};
        reply.values[0] = entry->id;
        std::memcpy(&reply.values[2], &desc.MipLODBias, sizeof(float));
        if (args[2]) std::copy_n(reply.values, 3, reply.values + 3);
        return reply;
    }
    case DeviceOperation::CreateRootSignature: {
        if (args[0] != deviceId) return failure(E_INVALIDARG);
        auto root = std::make_shared<RootSignature>();
        if (!decodeRootSignature(payload.data(), payload.size(), *root)) return failure(E_INVALIDARG);
        if (root->isLocal() && !raytracing) return failure(E_NOTIMPL);
        if (supportsRaytracing()) root->cacheKey = std::move(payload);
        if (args[2]) {
            if (args[2] > physicalLimits.maxSamplerAllocationCount || args[2] < samplerCompanionRange)
                return failure(E_INVALIDARG);
            root->samplerCapacity = static_cast<UINT>(args[2]);
            if (!root->samplers.empty())
                root->samplerCapacity = std::max(samplerCompanionRange, root->samplerCapacity - D3D12_MAX_LIVE_STATIC_SAMPLERS);
        }
        for (std::size_t i = 0; i < root->samplers.size(); ++i) {
            const auto status = staticSampler(*root, i, false, root->immutable.emplace_back());
            if (FAILED(status)) return failure(status);
        }
        DeviceReply reply{};
        reply.values[0] = allocateObjectId();
        if (supportsViewRouting()) reply.values[1] = args[1] & DescriptorMetadataViewRouting;
        if (supportsSamplerFeedback())
            reply.values[1] |= args[1] & (DescriptorMetadataViews | DescriptorMetadataSamplers | DescriptorMetadataFeedback);
        roots.emplace(reply.values[0], std::move(root));
        return reply;
    }
    case DeviceOperation::CreateShader:
    case DeviceOperation::SetShaderQueryVariant:
    case DeviceOperation::SetShaderAttachmentVariant: {
        DeviceReply reply{};
        if (args[0] != deviceId || (operation == DeviceOperation::CreateShader && args[2]) ||
            !updateShader(shaders, request, payload, reply))
            return failure(E_INVALIDARG);
        return reply;
    }
    case DeviceOperation::RegisterDescriptorHeap: {
        const auto found = buffers.find(args[0]);
        const bool samplerHeap = args[1] == 1;
        if (found == buffers.end() || args[1] > 1 || !args[2] || args[2] > UINT32_MAX ||
            args[3] != descriptorRecordBytes || args[5] || args[6] || args[7] ||
            (args[4] && args[4] != (samplerHeap ? sizeof(DescriptorFeedbackSamplerMetadata) : sizeof(DescriptorViewMetadata))))
            return failure(E_INVALIDARG);
        const bool deferred = !samplerHeap && args[4];
        if (deferred) {
            DescriptorHeapBackingWire backing{};
            if (payload.size() != sizeof(backing)) return failure(E_INVALIDARG);
            std::memcpy(&backing, payload.data(), sizeof(backing));
            if (backing.companion || backing.reserved || backing.flags != DescriptorHeapDeferredMetadata)
                return failure(E_INVALIDARG);
        } else if (!payload.empty()) return failure(E_INVALIDARG);
        auto &heap = *found->second;
        const auto metadataBytes = args[2] * args[4] + (samplerHeap && args[4] ? samplerMetadataHeaderSize(false) : 0);
        const auto required = args[2] * args[3] * (samplerHeap && args[4] ? 3 : 1) + metadataBytes;
        if (!heap.backing->storage || heap.anchor || heap.completion || heap.heap || required > heap.bytes ||
            metadataBytes > UINT32_MAX || (heap.descriptorCount && (deferred || heap.descriptorType != args[1] ||
            heap.descriptorCount != args[2] || heap.descriptorMetadataStride != args[4])))
            return failure(E_INVALIDARG);
        heap.descriptorType = static_cast<UINT>(args[1]);
        heap.descriptorCount = static_cast<UINT>(args[2]);
        heap.descriptorMetadataStride = static_cast<UINT>(args[4]);
        return {};
    }
    case DeviceOperation::PublishTypedBufferViews: {
        if (args[0] != deviceId || !validTypedViewRanges(request, payload)) return failure(E_INVALIDARG);
        std::size_t offset = 0;
        while (offset < payload.size()) {
            TypedViewRangeWire wire{};
            std::memcpy(&wire, payload.data() + offset, sizeof(wire));
            offset += sizeof(wire);
            const auto found = buffers.find(wire.buffer);
            if (found == buffers.end() || found->second->descriptorType != 0 ||
                wire.first >= found->second->descriptorCount || wire.count > found->second->descriptorCount - wire.first)
                return failure(E_INVALIDARG);
            auto &heap = *found->second;
            auto *destination = heap.backing->storage + heap.offset + UINT64(wire.first) * 24;
            for (UINT i = 0; i < wire.count; ++i) {
                ViewDescription view{};
                std::memcpy(&view, payload.data() + offset, sizeof(view));
                offset += sizeof(view);
                UINT64 record[3]{};
                const auto status = bufferView(view, record);
                if (FAILED(status)) return failure(status);
                std::memcpy(destination + UINT64(i) * sizeof(record), record, sizeof(record));
            }
        }
        return {};
    }
    case DeviceOperation::CreateView: {
        if (args[0] != deviceId || args[1] > 1 || payload.size() != sizeof(ViewDescription))
            return failure(E_INVALIDARG);
        ViewDescription description{};
        std::memcpy(&description, payload.data(), sizeof(description));
        ImageView view{description};
        if (view.dimension == D3D12_RESOURCE_DIMENSION_BUFFER && view.kind != ViewKind::RenderTarget) {
            DeviceReply record{};
            const auto status = bufferView(view, record.values);
            return FAILED(status) ? failure(status) : record;
        }
        if (view.reserved || (view.counter && !samplerFeedbackFormat(view.format)) ||
            view.kind > ViewKind::DepthStencil || view.plane > 1)
            return failure(E_INVALIDARG);
        if (view.dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            const auto it = buffers.find(view.resource);
            const auto stride = imageFormat(view.format).bytes;
            if (it == buffers.end() || !(it->second->flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
                view.flags || view.structureStride || !stride || !view.elementCount ||
                view.firstElement > it->second->bytes / stride || view.elementCount > it->second->bytes / stride - view.firstElement)
                return failure(E_INVALIDARG);
            view.buffer = it->second;
            view.bufferOffset = view.buffer->offset + view.firstElement * stride;
            if (view.bufferOffset % stride || view.elementCount > physicalLimits.maxFramebufferWidth)
                return failure(DXGI_ERROR_UNSUPPORTED);
            view.texture = std::make_shared<Texture>(*this, view.elementCount, 1, view.format);
            view.texture->flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        } else {
            const auto it = textures.find(view.resource);
            if (it == textures.end()) return failure(E_INVALIDARG);
            view.texture = it->second;
            if (view.texture->chroma) {
                if (view.plane > 1) return failure(E_INVALIDARG);
                if (view.plane) view.texture = view.texture->chroma;
                view.plane = 0;
            }
            const UINT dimension = view.texture->type == VK_IMAGE_TYPE_1D ? D3D12_RESOURCE_DIMENSION_TEXTURE1D :
                view.texture->type == VK_IMAGE_TYPE_3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            if (view.dimension != dimension && !(view.dimension == ImageView::cubeDimension && view.texture->cubeCompatible()))
                return failure(E_INVALIDARG);
        }
        auto &texture = *view.texture;
        if (samplerFeedbackFormat(view.format)) {
            const auto &map = texture.feedback;
            if (!map.validView(view)) return failure(E_INVALIDARG);
            if (view.counter) {
                const auto paired = textures.find(view.counter);
                if (paired == textures.end() || paired->second->feedback.format || paired->second->width != map.width ||
                    paired->second->height != map.height || paired->second->layers != map.slices ||
                    paired->second->levels != map.mipLevels || paired->second->samples != VK_SAMPLE_COUNT_1_BIT)
                    return failure(E_INVALIDARG);
            }
            view.format = DXGI_FORMAT_R32_UINT;
        } else if (texture.feedback.format) return failure(E_INVALIDARG);
        const bool sampled = view.kind == ViewKind::ShaderResource;
        if (!sampled && readOnly.count(view.resource)) return failure(E_ACCESSDENIED);
        const auto flag = view.kind == ViewKind::RenderTarget ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET :
            view.kind == ViewKind::DepthStencil ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL :
            view.kind == ViewKind::UnorderedAccess ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS :
            D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        const auto family = formatFamily(view.format);
        const bool depth = (texture.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
        const auto descriptor = sampled && depth ? imageFormat(texture.format, true) : texture.storageFormat(view.format);
        const bool explicitCast = !texture.castable.empty();
        if (depth && sampled && family.parent != formatFamily(texture.format).parent) return failure(E_INVALIDARG);
        if (sampled && (texture.aspects & VK_IMAGE_ASPECT_STENCIL_BIT)) {
            const bool stencil = view.format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
                                 view.format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
            if (view.plane && !stencil) return failure(E_INVALIDARG);
            view.plane = stencil;
        }
        if (explicitCast && view.format != texture.format &&
            std::find(texture.castable.begin(), texture.castable.end(), view.format) == texture.castable.end())
            return failure(E_INVALIDARG);
        if (view.format == DXGI_FORMAT_A8_UNORM && explicitCast && !sampled) return failure(DXGI_ERROR_UNSUPPORTED);
        if (descriptor.block > 1 && (!sampled || !queryFormat(view.format).values[0]))
            return failure(DXGI_ERROR_UNSUPPORTED);
        if (sampled == !!(texture.flags & flag) || !descriptor.native || descriptor.aspects != texture.aspects ||
            (family.parent == view.format && family.first != view.format) ||
            (!explicitCast && !compatibleTypedView(texture.format, view.format, view.kind)) ||
            view.firstMip >= texture.levels ||
            !view.sliceCount || !view.mipCount || (!sampled && view.mipCount != 1) ||
            (view.plane && (!sampled || !(texture.aspects & VK_IMAGE_ASPECT_STENCIL_BIT))))
            return failure(E_INVALIDARG);
        if (view.mipCount == UINT32_MAX) view.mipCount = texture.levels - view.firstMip;
        if (view.mipCount > texture.levels - view.firstMip) return failure(E_INVALIDARG);
        const bool attachment = view.kind == ViewKind::RenderTarget || view.kind == ViewKind::DepthStencil;
        if (texture.type == VK_IMAGE_TYPE_3D) {
            const auto slices = std::max(1u, texture.depth >> view.firstMip);
            if (view.firstSlice >= slices) return failure(E_INVALIDARG);
            if (view.sliceCount == UINT32_MAX) view.sliceCount = slices - view.firstSlice;
            if (view.sliceCount > slices - view.firstSlice) return failure(E_INVALIDARG);
            if (attachment) {
                view.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            } else {
                if (sampled && (view.firstSlice || view.sliceCount != 1)) return failure(E_INVALIDARG);
                view.type = VK_IMAGE_VIEW_TYPE_3D;
            }
        } else {
            if (view.firstSlice >= texture.layers) return failure(E_INVALIDARG);
            const auto remaining = texture.layers - view.firstSlice;
            if (view.dimension == ImageView::cubeDimension && sampled) {
                if (view.sliceCount == UINT32_MAX) view.sliceCount = remaining / 6;
                if (!view.sliceCount || view.sliceCount > remaining / 6) return failure(E_INVALIDARG);
                if (view.sliceCount > 1 && !deviceFeatures.imageCubeArray) return failure(DXGI_ERROR_UNSUPPORTED);
                view.type = view.sliceCount == 1 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
                view.sliceCount *= 6;
            } else {
                if (view.sliceCount == UINT32_MAX) view.sliceCount = remaining;
                if (view.sliceCount > remaining) return failure(E_INVALIDARG);
                if (texture.type == VK_IMAGE_TYPE_1D)
                    view.type = view.sliceCount == 1 ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_1D_ARRAY;
                else
                    view.type = view.sliceCount == 1 ? VK_IMAGE_VIEW_TYPE_2D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            }
        }
        if (descriptor.block == 1 && imageFormat(texture.format).block > 1 &&
            (view.mipCount != 1 || view.sliceCount != 1)) return failure(DXGI_ERROR_UNSUPPORTED);
        if (attachment && view.sliceCount > physicalLimits.maxFramebufferLayers) return failure(DXGI_ERROR_UNSUPPORTED);
        if (view.minLOD != 0) {
            if (!sampled || !std::isfinite(view.minLOD)) return failure(E_INVALIDARG);
            const auto lod = std::round(double(view.minLOD) * 256.0) / 256.0;
            if (lod > view.firstMip + view.mipCount - 1)
                return nullDescriptor ? DeviceReply{} : failure(DXGI_ERROR_UNSUPPORTED);
            view.minLOD = static_cast<float>(lod);
        }
        if (view.buffer) {
            const auto hr = makeImage(texture, nullptr);
            if (FAILED(hr)) return failure(hr);
        }
        view.nativeFormat = descriptor.native;
        if (view.format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP && !sampled)
            view.nativeFormat = attachment ? VK_FORMAT_R32_UINT : VK_FORMAT_R8G8B8A8_UNORM;
        DeviceReply reply{};
        const auto id = allocateObjectId();
        view.native = &texture.views[id];
        const auto status = view.create(view.type, view.native->primary);
        if (FAILED(status)) {
            texture.views.erase(id);
            return failure(status);
        }
        reply.values[0] = id;
        reply.values[1] = view.resource;
        reply.values[2] = view.flags;
        imageViews.emplace(id, std::move(view));
        return reply;
    }
    case DeviceOperation::SetResidency:
    case DeviceOperation::QueryObjectResidency:
    case DeviceOperation::OfferObject:
    case DeviceOperation::ReclaimObject:
    case DeviceOperation::SetObjectPriority: {
        if (args[0] != deviceId) return failure(E_INVALIDARG);
        const auto setResident = [&](Residency *state, bool value) {
            if (state->resident != value) ++(adapterState ? *adapterState : *this).residencyVersion;
            state->setResident(value);
        };
        const auto lookup = [&](ObjectId id) -> Residency * {
            const auto b = buffers.find(id);
            if (b != buffers.end() && !b->second->anchor && !b->second->completion) return &b->second->residency;
            const auto t = textures.find(id);
            if (t != textures.end()) return &t->second->residency;
            const auto q = queryHeaps.find(id);
            return q == queryHeaps.end() ? nullptr : &q->second->residency;
        };
        if (operation == DeviceOperation::SetResidency) {
            if (args[1] > 1 || payload.size() % sizeof(ObjectId)) return failure(E_INVALIDARG);
            std::vector<Residency *> allocations;
            allocations.reserve(payload.size() / sizeof(ObjectId));
            for (std::size_t offset = 0; offset < payload.size(); offset += sizeof(ObjectId)) {
                ObjectId id;
                std::memcpy(&id, payload.data() + offset, sizeof(id));
                auto *state = lookup(id);
                if (!state || (args[1] && state->offered)) return failure(E_INVALIDARG);
                allocations.push_back(state);
            }
            for (auto *state : allocations) setResident(state, args[1] != 0);
            return {};
        }
        auto *state = lookup(args[1]);
        if (!state || !payload.empty() || args[2] > UINT32_MAX) return failure(E_INVALIDARG);
        DeviceReply reply{};
        if (operation == DeviceOperation::QueryObjectResidency) {
            reply.values[0] = state->available() ? 1u : 3u;
        } else if (operation == DeviceOperation::OfferObject) {
            if (state->offered) return failure(E_INVALIDARG);
            state->offered = true;
            setResident(state, false);
            state->offerPriority = static_cast<UINT>(args[2]);
        } else if (operation == DeviceOperation::ReclaimObject) {
            if (!state->offered) return failure(E_INVALIDARG);
            state->offered = false;
            setResident(state, true);
        } else state->priority = static_cast<UINT>(args[2]);
        return reply;
    }
    case DeviceOperation::TrimOffered: {
        if (args[0] != deviceId || !payload.empty()) return failure(E_INVALIDARG);
        for (const auto &queue : queues) {
            std::uint64_t completed = 0;
            const auto status = collect(*queue.second, completed);
            if (status != VK_SUCCESS) return result(status);
        }
        descriptorScratch.reset();
        for (auto &entry : imageViews) entry.second.comparison.reset();
        return {};
    }
    case DeviceOperation::CreateHeap: {
        if (args[0] != deviceId || !payload.empty() || !args[1] || args[2] > 1 ||
            (args[3] && (!args[2] || args[3] != 4096))) return failure(E_INVALIDARG);
        const auto alignment = args[2] ? (args[3] ? args[3] : SparsePageBytes) : 0;
        auto reply = newBuffer(args[1], BufferStorage::Private, alignment, args[3] ? UINT32_MAX : sparseBufferMemoryTypes);
        if (!reply.status) {
            auto &heap = *buffers.at(reply.values[0]);
            heap.heap = true;
            heap.bufferOnly = args[2] != 0;
            heap.shareable = args[7] == args[1];
            reply.values[1] = heap.shareable ? heap.bytes : 0;
        }
        return reply;
    }
    case DeviceOperation::CreatePlacedBuffer: {
        const auto it = buffers.find(args[0]);
        if (!payload.empty() || it == buffers.end() || it->second->anchor || it->second->completion ||
            !args[2] || args[3] > UINT32_MAX || args[1] > it->second->bytes || args[2] > it->second->bytes - args[1])
            return failure(E_INVALIDARG);
        auto buffer = std::make_shared<Buffer>();
        buffer->backing = it->second->backing;
        buffer->offset = it->second->offset + args[1];
        buffer->bytes = args[2];
        buffer->flags = static_cast<UINT>(args[3]);
        buffer->parent = it->second->parent ? it->second->parent : it->second;
        return publishBuffer(std::move(buffer));
    }
    case DeviceOperation::UpdateSparseMappings:
    case DeviceOperation::CopySparseMappings: {
        const auto queue = queues.find(args[0]);
        if (queue == queues.end()) return failure(E_INVALIDARG);
        return sparseMappings(*queue->second, args[1], args[2], payload, operation == DeviceOperation::CopySparseMappings);
    }
    case DeviceOperation::QueryLinearTextureLayout:
    case DeviceOperation::CreateLinearTexture:
    case DeviceOperation::CreateSparseResource:
    case DeviceOperation::QueryAllocation:
    case DeviceOperation::CreatePlacedTexture:
    case DeviceOperation::CreateTexture: {
        const bool sparse = operation == DeviceOperation::CreateSparseResource;
        if (sparse && !deviceFeatures.sparseBinding) return failure(DXGI_ERROR_UNSUPPORTED);
        const bool linear = operation == DeviceOperation::QueryLinearTextureLayout || operation == DeviceOperation::CreateLinearTexture;
        const bool query = operation == DeviceOperation::QueryAllocation || operation == DeviceOperation::QueryLinearTextureLayout;
        const bool placed = operation == DeviceOperation::CreatePlacedTexture || operation == DeviceOperation::CreateLinearTexture;
        TextureDescription desc{};
        if ((!placed && args[0] != deviceId) || !decodeTextureDescription(payload.data(), payload.size(), desc) ||
            !desc.width || (query && !linear && args[1] && (args[1] & (args[1] - 1))))
            return failure(E_INVALIDARG);
        if (query && !linear && args[2]) return failure(E_NOTIMPL);
        if (desc.castableCount && desc.dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return failure(E_INVALIDARG);
        const bool share = operation == DeviceOperation::CreateTexture && args[7];
        if (share && (!adapterState || args[7] != 1 || desc.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            desc.width > UINT32_MAX || desc.sampleCount != 1 || desc.sampleQuality ||
            desc.layout != D3D12_TEXTURE_LAYOUT_UNKNOWN || desc.castableCount || samplerFeedbackFormat(desc.format) ||
            !asb_native_texture_shape(static_cast<UINT>(desc.width), desc.height, desc.format,
                                      UINT(desc.depthOrArraySize) << 16 | desc.mipLevels, desc.flags)))
            return failure(E_INVALIDARG);
        DeviceReply reply{};
        VkMemoryRequirements requirements{};
        const bool buffer = desc.dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        if (buffer) {
            if (linear) return failure(E_INVALIDARG);
            if (sparse) {
                if (desc.layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR || desc.width > maximumAllocation) return failure(E_INVALIDARG);
                auto resource = std::make_shared<Buffer>();
                resource->bytes = desc.width;
                resource->flags = desc.flags;
                resource->backing = std::make_shared<Allocation>(*this);
                auto &allocation = *resource->backing;
                allocation.sparse = std::make_unique<SparseResource>();
                auto &layout = *allocation.sparse;
                if (!bufferTileLayout(desc.width, layout)) return failure(E_INVALIDARG);
                const auto hr = makeBuffer(allocation, layout.totalTiles * SparsePageBytes, requirements);
                if (FAILED(hr)) return failure(hr);
                if (!requirements.alignment || SparsePageBytes % requirements.alignment)
                    return failure(DXGI_ERROR_UNSUPPORTED);
                layout.memoryTypes = requirements.memoryTypeBits;
                auto address = vkInfo<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
                address.buffer = allocation.native;
                allocation.address = bufferAddress(device, &address);
                if (!allocation.address) return failure(DXGI_ERROR_UNSUPPORTED);
                reply = publishBuffer(std::move(resource));
                reply.values[2] = layout.totalTiles;
                return reply;
            }
            if (!query) return failure(E_INVALIDARG);
            Allocation probe(*this);
            const auto hr = makeBuffer(probe, desc.width, requirements);
            if (FAILED(hr)) return failure(hr);
        } else {
            FeedbackMapLayout feedback{};
            if (samplerFeedbackFormat(desc.format)) {
                if (linear || sparse || !supportsSamplerFeedback() || !feedbackMapLayout(desc, feedback))
                    return failure(DXGI_ERROR_UNSUPPORTED);
                desc = feedback.storageDescription();
            }
            const auto resourceFormat = desc.format;
            desc.format = textureStorageFormat(desc);
            StandardSwizzleLayout standard{};
            const bool swizzled = desc.layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
            if (swizzled && ((!placed && !query) || sparse || !standardSwizzleLayout(desc, standard) ||
                standard.texelBytes != imageFormat(desc.format).bytes)) return failure(E_INVALIDARG);
            if (desc.dimension < D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc.dimension > D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
                (desc.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D && (sparse || desc.sampleCount != 1)) ||
                (!swizzled && !(linear && desc.layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR) &&
                 desc.layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE &&
                 (sparse || desc.layout != D3D12_TEXTURE_LAYOUT_UNKNOWN)) ||
                (sparse && desc.sampleCount != 1) ||
                !nativeSampleQuality(desc.sampleCount, desc.sampleQuality) || (desc.sampleQuality && !physicalLimits.standardSampleLocations) ||
                (desc.sampleCount > 1 && (desc.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                                      !deviceFeatures.shaderStorageImageMultisample))
                return failure(E_NOTIMPL);
            if (desc.width > UINT32_MAX || !desc.height || !desc.depthOrArraySize || !desc.sampleCount || desc.sampleCount > 16 ||
                (desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && desc.height != 1) ||
                (desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && (desc.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) ||
                (desc.sampleCount & (desc.sampleCount - 1)) || (desc.sampleCount > 1 && textureMipLevels(desc) != 1))
                return failure(E_INVALIDARG);
            const auto pixels = hevcSurfaceChroma(desc.format) == 2 ? 2u : 1u;
            if (packedVideoFormat(desc.format)) {
                const UINT allowed = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                    (desc.format == DXGI_FORMAT_AYUV ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : 0);
                if (sparse || swizzled || desc.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.width % pixels ||
                    !desc.mipLevels || (desc.mipLevels != 1 && desc.format != DXGI_FORMAT_AYUV) ||
                    desc.sampleCount != 1 || desc.sampleQuality || desc.castableCount || (desc.flags & ~allowed))
                    return failure(E_INVALIDARG);
            }
            auto texture = std::make_shared<Texture>(share ? *adapterState : *this, static_cast<UINT>(desc.width) / pixels,
                                                     desc.height, desc.format);
            texture->feedback = feedback;
            if (sparse) texture->sparse = std::make_unique<SparseResource>();
            texture->flags = desc.flags;
            texture->castable.assign(desc.castableFormats, desc.castableFormats + desc.castableCount);
            auto fullChain = desc;
            fullChain.mipLevels = 0;
            texture->levels = std::min(textureMipLevels(desc), textureMipLevels(fullChain));
            if (desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
                texture->type = VK_IMAGE_TYPE_3D;
                texture->depth = desc.depthOrArraySize;
            } else {
                if (desc.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) texture->type = VK_IMAGE_TYPE_1D;
                texture->layers = desc.depthOrArraySize;
            }
            texture->samples = static_cast<VkSampleCountFlagBits>(desc.sampleCount);
            const auto planes = planarVideoPlanes(desc.format);
            if (planes == 2 && (sparse || !texture->splitPlanes(desc))) return failure(E_INVALIDARG);
            if (linear) {
                const auto format = texture->storageFormat(texture->format);
                const bool rowMajor = desc.layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                LinearTextureLayout layout{};
                layout.fixedRowPitch = args[placed ? 2 : 1];
                layout.fixedImagePitch = args[placed ? 3 : 2];
                if (swizzled || desc.sampleCount != 1 || texture->levels != textureMipLevels(desc) ||
                    (!rowMajor && (layout.fixedRowPitch || layout.fixedImagePitch)) ||
                    (desc.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || !format.bytes ||
                    (format.aspects != VK_IMAGE_ASPECT_COLOR_BIT && !(query && linearDepthFormat(desc.format))) ||
                    256 % format.bytes)
                    return failure(E_NOTIMPL);
                auto &plane = layout.planes[0];
                plane.alignment = 256;
                plane.blockBytes = static_cast<std::uint8_t>(format.bytes);
                plane.blockWidth = static_cast<std::uint8_t>(format.block * pixels);
                plane.blockHeight = static_cast<std::uint8_t>(format.block);
                for (const auto pitch : {layout.fixedRowPitch, layout.fixedImagePitch}) {
                    if (pitch % format.bytes) return failure(E_INVALIDARG);
                    if (pitch) plane.alignment = static_cast<UINT>(std::min<UINT64>(plane.alignment, pitch & (~pitch + 1)));
                }
                if (texture->chroma) {
                    const auto uv = imageFormat(texture->chroma->format);
                    layout.planes[1] = {256, 1, 1, static_cast<std::uint8_t>(uv.bytes), planarVideoSubsample(desc.format, 1)};
                    if (desc.format == DXGI_FORMAT_NV11) plane.alignment = 512;
                }
                LinearSubresourceLayout first{};
                if (!describeLinearTexture(desc, layout, 0, first, layout.bytes) || layout.bytes > maximumAllocation ||
                    first.rowPitch > INT32_MAX || first.imagePitch % first.rowPitch ||
                    first.imagePitch / first.rowPitch > UINT32_MAX / format.block) return failure(E_INVALIDARG);
                if (query) {
                    encodeLinearTextureLayout(reply, layout, first);
                    return reply;
                }
                const auto it = buffers.find(args[0]);
                if (it == buffers.end()) return failure(E_INVALIDARG);
                const auto &heap = it->second;
                if (heap->anchor || heap->completion || heap->bufferOnly || (!heap->heap && !heap->backing->storage) ||
                    args[1] > heap->bytes || layout.bytes > heap->bytes - args[1]) return failure(E_INVALIDARG);
                for (UINT p = 0; p < planes; ++p) {
                    auto &image = p ? *texture->chroma : *texture;
                    if ((heap->offset + args[1]) % layout.planes[p].blockBytes) return failure(E_INVALIDARG);
                    const auto hr = makeImage(image, nullptr);
                    if (FAILED(hr)) return failure(hr);
                    image.heap = heap;
                    image.offset = args[1];
                }
                for (UINT i = 0; i < planes * texture->levels * texture->layers; ++i) {
                    LinearSubresourceLayout sub{};
                    UINT64 total = 0;
                    if (!describeLinearTexture(desc, layout, i, sub, total) || total != layout.bytes)
                        return failure(E_INVALIDARG);
                    VkBufferImageCopy copy{};
                    copy.bufferOffset = heap->offset + args[1] + sub.offset;
                    const auto &planeLayout = layout.planes[sub.plane];
                    copy.bufferRowLength = static_cast<UINT>(sub.rowPitch / planeLayout.blockBytes * (planeLayout.blockWidth / pixels));
                    copy.bufferImageHeight = static_cast<UINT>(sub.imagePitch / sub.rowPitch * planeLayout.blockHeight);
                    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, sub.mip, sub.slice, 1};
                    copy.imageExtent = {static_cast<UINT>(sub.width) / pixels, static_cast<UINT>(sub.height), static_cast<UINT>(sub.depth)};
                    (sub.plane ? texture->chroma : texture)->linear.push_back(copy);
                }
                const auto id = allocateObjectId();
                encodeLinearTextureLayout(reply, layout, first, id);
                textures.emplace(id, std::move(texture));
                return reply;
            }
            if (placed && !swizzled) {
                const auto it = buffers.find(args[0]);
                if (it == buffers.end() || !it->second->heap || it->second->bufferOnly) return failure(E_INVALIDARG);
                texture->heap = it->second;
                texture->offset = args[1];
            }
            const bool queryOnly = query || (texture->chroma && placed);
            const bool measure = queryOnly || share;
            const auto hr = makeImage(*texture, nullptr, measure ? &requirements : nullptr, queryOnly);
            if (FAILED(hr)) return failure(hr);
            if (texture->chroma) {
                auto &uv = *texture->chroma;
                uv.heap = texture->heap;
                VkMemoryRequirements second{};
                auto status = makeImage(uv, nullptr, measure ? &second : nullptr, queryOnly);
                if (FAILED(status)) return failure(status);
                if (measure) {
                    const auto placement = NativePlanarPlacement::calculate(requirements.size, requirements.alignment,
                                                                           second.size, second.alignment);
                    if (!placement.size || placement.size > maximumAllocation || !(second.memoryTypeBits & requirements.memoryTypeBits))
                        return failure(E_OUTOFMEMORY);
                    if (placed) {
                        if (texture->offset > uv.heap->bytes || placement.size > uv.heap->bytes - texture->offset)
                            return failure(E_INVALIDARG);
                        uv.offset = texture->offset + placement.chromaOffset;
                        status = bindPlacedImage(*texture, requirements);
                        if (SUCCEEDED(status)) status = bindPlacedImage(uv, second);
                        if (FAILED(status)) return failure(status);
                    }
                    requirements.size = placement.size;
                    requirements.alignment = placement.alignment;
                }
            }
            if (swizzled) {
                if (query) {
                    requirements.alignment = SparsePageBytes;
                    requirements.size = standard.bytes;
                } else {
                    const auto built = placeSwizzled(*texture, standard, args[0], args[1]);
                    if (built.status) return built;
                }
            }
            if (!query) {
                reply.values[0] = allocateObjectId();
                if (share) {
                    constexpr UINT64 alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
                    if (requirements.alignment > alignment || requirements.size > UINT64_MAX - (alignment - 1))
                        return failure(E_INVALIDARG);
                    reply.values[1] = (requirements.size + alignment - 1) & ~(alignment - 1);
                    texture->pendingShare = std::make_unique<AsbNativeTextureDescription>();
                    *texture->pendingShare = {ASB_STANDARD_SURFACE_MAGIC, ASB_STANDARD_SURFACE_VERSION,
                        ASB_SURFACE_KIND_NATIVE_TEXTURE, static_cast<UINT>(desc.width), desc.height, resourceFormat,
                        UINT(desc.depthOrArraySize) << 16 | desc.mipLevels, reply.values[1], reply.values[0],
                        ASB_SURFACE_NATIVE_ALLOCATION, desc.flags, epoch};
                }
                if (sparse) {
                    const auto &layout = *texture->sparse;
                    reply.values[2] = layout.totalTiles;
                    reply.values[3] = layout.mipLevels - layout.firstPacked;
                    reply.values[4] = layout.tailTiles;
                }
                textures.emplace(reply.values[0], std::move(texture));
                return reply;
            }
        }
        const bool multisample = !buffer && desc.sampleCount > 1;
        const bool tight = (desc.flags & TightAlignmentResourceFlag) && !(desc.flags & D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
        const UINT64 normal = multisample ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        const UINT64 smallAlignment = multisample ? D3D12_SMALL_MSAA_RESOURCE_PLACEMENT_ALIGNMENT : D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
        UINT64 alignment = args[1] ? args[1] : normal;
        if (tight) {
            const auto minimum = std::max<UINT64>(args[1], requirements.alignment);
            alignment = buffer ? (minimum <= 256 ? 256 : 4096) : (minimum <= smallAlignment ? smallAlignment : normal);
            if (alignment < minimum) return failure(E_INVALIDARG);
        } else if (alignment != normal && (buffer || alignment != smallAlignment)) return failure(E_INVALIDARG);
        if (alignment < requirements.alignment || requirements.size > UINT64_MAX - (alignment - 1))
            return failure(E_INVALIDARG);
        reply.values[0] = (requirements.size + alignment - 1) & ~(alignment - 1);
        reply.values[1] = alignment;
        return reply;
    }
    case DeviceOperation::CreateBuffer:
        if (!payload.empty() || args[0] != deviceId || !args[1] || args[2] > static_cast<std::uint64_t>(BufferStorage::Shared))
            return failure(E_INVALIDARG);
        return newBuffer(args[1], static_cast<BufferStorage>(args[2]));
    case DeviceOperation::ReleaseMappedBuffer: {
        for (auto &entry : queues) {
            if (!entry.second->pending.empty()) {
                std::uint64_t completed = 0;
                const auto status = collect(*entry.second, completed);
                if (status != VK_SUCCESS)
                    return result(status);
            }
        }
        DeviceReply reply{};
        const auto drop = [&](ObjectId id, auto retire) {
            const auto it = buffers.find(id);
            if (it == buffers.end() || it->second->anchor || it->second->parent || !it->second->backing->storage)
                return false;
            retire(it->second);
            invalidateAddresses();
            buffers.erase(it);
            return true;
        };
        return retireMappedBuffer(retired, request, payload.data(), reply, drop) ? reply : failure(E_INVALIDARG);
    }
    case DeviceOperation::CreateRecording:
    case DeviceOperation::AppendRecording:
    case DeviceOperation::CloseRecording: {
        DeviceReply reply{};
        if (!mapped(8) ||
            !updateRecording(recordings, deviceId, request, std::move(payload), reply))
            return failure(E_INVALIDARG);
        return reply;
    }
    case DeviceOperation::ExecuteRecordings: {
        const auto queue = queues.find(args[0]);
        std::vector<RecordingRange> ranges;
        if (queue == queues.end() || !expandRecordings(recordings, request, std::move(payload), ranges))
            return failure(E_INVALIDARG);
        queue->second->traceSequence = request.sequence;
        queue->second->traceClient = request.client;
        return execute(*queue->second, ranges, args[3] == ExecuteAsync && queue->second->record);
    }
    case DeviceOperation::QueryCompletion: {
        const auto queue = queues.find(args[0]);
        if (queue == queues.end() || !payload.empty())
            return failure(E_INVALIDARG);
        std::uint64_t completed = 0;
        auto reply = result(collect(*queue->second, completed));
        reply.values[0] = completed;
        return reply;
    }
    case DeviceOperation::ReleaseObject:
        return payload.empty() ? release(args[0]) : failure(E_INVALIDARG);
    default:
        return failure(E_NOTIMPL);
    }
}

VulkanDeviceService::VulkanDeviceService(std::unique_ptr<State> state) : state_(std::move(state)) {}
VulkanDeviceService::~VulkanDeviceService() = default;

extern "C" UINT64 asb_gpu_hdv_local_memory(UINT64 minimum)
{
    try {
        auto state = std::make_unique<VulkanDeviceService::State>();
        UINT64 localBytes = 0;
        AsbGpuBudgetPage budget{};
        budget.capacity = minimum;
        return state->initialize({}, budget, localBytes, true).status ? 0 : localBytes;
    } catch (const std::bad_alloc &) {
        return 0;
    }
}

std::unique_ptr<VulkanDeviceService> VulkanDeviceService::create(const LUID &adapter, std::shared_ptr<void> pool,
    std::size_t poolBytes, PoolNotify notify, AsbGpuBudgetPage &budget, UINT64 &localBytes, DeviceReply &reply)
{
    try {
        AsbSurfacePoolHeader header{};
        if (!notify || !readPoolHeader(static_cast<const std::byte *>(pool.get()), poolBytes, header)) {
            reply = failure(E_INVALIDARG);
            return {};
        }
        auto state = std::make_unique<State>();
        state->poolOwner = std::move(pool);
        state->poolBytes = poolBytes;
        state->epoch = header.epoch;
        state->notify = std::move(notify);
        reply = state->initialize(adapter, budget, localBytes);
        if (!reply.status)
            return std::unique_ptr<VulkanDeviceService>(new VulkanDeviceService(std::move(state)));
    } catch (const std::bad_alloc &) {
        reply = failure(E_OUTOFMEMORY);
    }
    return {};
}

std::unique_ptr<VulkanDeviceService> VulkanDeviceService::createClient(const std::shared_ptr<NativeMemoryAccount> &account)
{
    auto state = std::make_unique<State>(*state_);
    state->account = account;
    return std::unique_ptr<VulkanDeviceService>(new VulkanDeviceService(std::move(state)));
}

HRESULT VulkanDeviceService::shareAllocation(const AsbStandardSurface &surface, bool cancel)
{
    if (!state_->adapterState || surface.epoch != state_->epoch) return E_INVALIDARG;
    if (surface.kind == ASB_SURFACE_KIND_NATIVE_TEXTURE) {
        const auto found = state_->textures.find(surface.resource_key);
        if (found == state_->textures.end()) return E_ACCESSDENIED;
        auto &ticket = found->second->pendingShare;
        if (!ticket || std::memcmp(ticket.get(), &surface, sizeof(surface))) return E_INVALIDARG;
        if (!cancel && !state_->adapterState->sharedTextures.emplace(surface.resource_key, found->second).second)
            return E_INVALIDARG;
        ticket.reset();
        return S_OK;
    }
    AsbNativeHeapDescription desc{};
    std::memcpy(&desc, &surface, sizeof(desc));
    if (!asb_valid_native_heap(&desc)) return E_INVALIDARG;
    const auto found = state_->buffers.find(desc.resource_key);
    if (found == state_->buffers.end()) return E_ACCESSDENIED;
    auto &heap = *found->second;
    if (!heap.heap || (!cancel && !heap.shareable) || heap.bytes != desc.bytes || heap.offset || heap.backing->storage)
        return E_INVALIDARG;
    if (!cancel && !state_->adapterState->buffers.emplace(desc.resource_key, found->second).second)
        return E_INVALIDARG;
    heap.shareable = false;
    return S_OK;
}

HRESULT VulkanDeviceService::importAllocation(const AsbStandardSurface &surface, bool readOnly, std::uint64_t &object)
{
    if (!state_->adapterState || !state_->deviceId) return E_INVALIDARG;
    if (surface.kind == ASB_SURFACE_KIND_NATIVE_TEXTURE) {
        const auto &textures = state_->adapterState->sharedTextures;
        const auto it = textures.find(surface.resource_key);
        if (it == textures.end()) return E_ACCESSDENIED;
        const auto id = allocateObjectId();
        if (readOnly) state_->readOnly.insert(id);
        state_->textures.emplace(id, it->second);
        object = id;
        return S_OK;
    }
    if (readOnly || surface.kind != ASB_SURFACE_KIND_NATIVE_HEAP) return E_ACCESSDENIED;
    const auto &buffers = state_->adapterState->buffers;
    const auto it = buffers.find(surface.resource_key);
    if (it == buffers.end() || !it->second->heap) return E_ACCESSDENIED;
    const auto id = allocateObjectId();
    state_->buffers.emplace(id, it->second);
    object = id;
    return S_OK;
}

HRESULT VulkanDeviceService::publishSurface(const AsbStandardSurface &surface, const std::shared_ptr<NativeMemoryAccount> &account)
{
    auto lease = std::make_shared<PoolPin>(state_->poolOwner, state_->notify, state_->epoch);
    if (!lease->acquireSurface(state_->poolBytes, surface)) return E_INVALIDARG;
    auto image = std::make_shared<State::Texture>(*state_, surface.width, surface.height, surface.format);
    if (asb_surface_video_format(surface.format)) {
        image->flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        const TextureDescription desc{surface.width, surface.height, D3D12_RESOURCE_DIMENSION_TEXTURE2D, surface.format,
            1, 1, 1, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN, image->flags};
        if (!image->splitPlanes(desc)) return E_INVALIDARG;
        image->chroma->lease = lease;
        if (!reserveNativeMemory(account, UINT64(surface.row_pitch) * surface.height / 2, image->chroma->residency.charge))
            return E_OUTOFMEMORY;
        const auto hr = state_->makeImage(*image->chroma, nullptr);
        if (FAILED(hr)) return hr;
    }
    if (!reserveNativeMemory(account, image->chroma ? UINT64(surface.row_pitch) * surface.height : surface.bytes,
                             image->residency.charge)) return E_OUTOFMEMORY;
    image->lease = std::move(lease);
    if (!(surface.flags & ASB_SURFACE_UNORDERED_ACCESS)) {
        const auto hr = state_->makeImage(*image, nullptr);
        if (FAILED(hr)) return hr;
    }
    return state_->textures.emplace(surface.resource_key, std::move(image)).second ? S_OK : E_INVALIDARG;
}

DeviceReply VulkanDeviceService::openSurface(const DeviceRequest &request, const AsbStandardSurface &surface,
                                             bool readOnly, const TextureDescription *description)
{
    const auto &args = request.args;
    if (!state_->adapterState || request.epoch != state_->epoch || !state_->deviceId || args[0] != state_->deviceId ||
        std::any_of(args + 1, args + 8, [](auto value) { return value != 0; }))
        return failure(E_INVALIDARG);
    auto &shared = state_->adapterState->textures;
    const auto it = shared.find(surface.resource_key);
    if (it == shared.end() || !it->second->lease->live())
        return failure(E_INVALIDARG);
    if (description) {
        const auto &desc = *description;
        constexpr UINT required = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        if (readOnly || it->second->image || !(surface.flags & ASB_SURFACE_UNORDERED_ACCESS) ||
            desc.width != surface.width || desc.height != surface.height || desc.format != surface.format ||
            desc.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.depthOrArraySize != 1 ||
            textureMipLevels(desc) != 1 || desc.sampleCount != 1 || desc.sampleQuality ||
            (desc.layout != D3D12_TEXTURE_LAYOUT_UNKNOWN && desc.layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE) ||
            (desc.flags & required) != required || (desc.flags & ~(required | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)))
            return failure(E_INVALIDARG);
        auto image = std::make_shared<State::Texture>(*state_->adapterState, surface.width, surface.height, surface.format);
        image->residency.charge = it->second->residency.charge;
        image->flags = desc.flags;
        image->castable.assign(desc.castableFormats, desc.castableFormats + desc.castableCount);
        const auto hr = state_->adapterState->makeImage(*image, nullptr);
        if (FAILED(hr)) return failure(hr);
        image->lease = it->second->lease;
        it->second = std::move(image);
    }
    if (!it->second->image) return failure(E_INVALIDARG);
    DeviceReply reply{};
    const auto id = allocateObjectId();
    if (readOnly) state_->readOnly.insert(id);
    state_->textures.emplace(id, it->second);
    reply.values[0] = id;
    return reply;
}

void VulkanDeviceService::closeSurface(const AsbStandardSurface &surface)
{
    if (surface.kind == ASB_SURFACE_KIND_NATIVE_HEAP) {
        state_->invalidateAddresses();
        state_->buffers.erase(surface.resource_key);
    } else if (surface.kind == ASB_SURFACE_KIND_NATIVE_TEXTURE)
        state_->sharedTextures.erase(surface.resource_key);
    else state_->textures.erase(surface.resource_key);
}

LUID VulkanDeviceService::adapter() const { return state_->luid; }

bool VulkanDeviceService::supportsCompute() const
{
    return state_->deviceFeatures.robustBufferAccess && shaderCompilerAvailable();
}

bool VulkanDeviceService::sampleClock(std::uint64_t &frequency, std::uint64_t &ticks, std::uint64_t &qpc) const
{
    if (!state_->calibratedTimestamps) return false;
    const VkCalibratedTimestampInfoKHR clocks[] = {
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR},
    };
    UINT64 stamps[2]{}, deviation = 0;
    if (state_->calibratedTimestamps(state_->device, ARRAYSIZE(clocks), clocks, stamps, &deviation) != VK_SUCCESS)
        return false;
    frequency = static_cast<UINT64>(std::llround(1.0e9 / state_->physicalLimits.timestampPeriod));
    ticks = stamps[0] & (UINT64_MAX >> (64 - state_->timestampBits));
    qpc = stamps[1];
    TraceLoggingWrite(vulkanDiagnostics, "GpuClock", TraceLoggingLevel(5), TraceLoggingKeyword(2),
        TraceLoggingUInt64(ticks, "Ticks"), TraceLoggingUInt64(frequency, "Frequency"),
        TraceLoggingUInt64(qpc, "Qpc"), TraceLoggingUInt64(deviation, "MaxDeviationNs"));
    return frequency != 0;
}

HRESULT VulkanDeviceService::bindDisplayTargets(const std::uint64_t *keys)
{
    auto &slots = state_->displaySlots;
    if (!state_->adapterState || !slots[0]) return E_INVALIDARG;
    if (!keys) {
        for (auto &slot : slots) slot->sharedTarget.reset();
        return S_OK;
    }
    const auto &textures = state_->adapterState->textures;
    for (UINT i = 0; i < slots.size(); ++i) {
        const auto it = textures.find(keys[i]);
        if (it == textures.end() || !it->second->image || !it->second->lease->live() ||
            it->second->width != slots[i]->texture->width || it->second->height != slots[i]->texture->height ||
            it->second->format != slots[i]->texture->format) return E_INVALIDARG;
    }
    for (UINT i = 0; i < slots.size(); ++i) slots[i]->sharedTarget = textures.at(keys[i]);
    return S_OK;
}

bool VulkanDeviceService::hasQueue() const { return !state_->queues.empty(); }

bool VulkanDeviceService::hasDisplaySource(const DisplayGpuPacket &packet) const
{
    for (auto id : state_->readOnly) {
        const auto it = state_->textures.find(id);
        if (it == state_->textures.end()) continue;
        const auto &texture = *it->second;
        if (texture.width == packet.width && texture.height == packet.height && texture.format == packet.format &&
            texture.lease && texture.lease->live()) return true;
    }
    return false;
}

bool VulkanDeviceService::notifyCompletion(std::uint64_t id, std::uint32_t &status, HANDLE interrupt)
{
    const auto entry = state_->queues.find(id);
    if (entry == state_->queues.end()) return false;
    auto &queue = *entry->second;
    if (!queue.completionWork) {
        queue.completionWork = CreateThreadpoolWork(State::Queue::complete, &queue, nullptr);
        if (!queue.completionWork) {
            std::uint64_t completed = 0;
            const auto result = state_->collect(queue, completed, queue.submitted);
            status = result == VK_SUCCESS ? 0 : ASB_GPU_CONTROL_DEVICE_REMOVED;
            return true;
        }
    } else {
        WaitForThreadpoolWorkCallbacks(queue.completionWork, FALSE);
    }
    queue.completionValue = queue.submitted;
    queue.completionInterrupt = interrupt;
    queue.completionStatus = reinterpret_cast<volatile LONG *>(&status);
    InterlockedExchange(queue.completionStatus, ASB_HDV_GPU_QUEUE_PENDING);
    SubmitThreadpoolWork(queue.completionWork);
    return true;
}

HRESULT VulkanDeviceService::display(const DisplayGpuPacket &packet, AsbGpuDisplayReply &reply)
{
    return state_->display(packet, reply);
}

DeviceReply VulkanDeviceService::dispatch(const DeviceRequest &request, std::vector<std::byte> payload,
    std::vector<std::uint8_t> &output)
{
    try {
        return state_->dispatch(request, std::move(payload), output);
    } catch (const std::bad_alloc &) {
        return failure(E_OUTOFMEMORY);
    }
}

}
