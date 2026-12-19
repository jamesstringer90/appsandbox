#pragma once

#include "../transport/command-stream.h"
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>
#include <array>
#include <memory>
#include <vector>

namespace asb {

class NativeMemoryCharge;
struct VideoDecoder;
struct VideoEncoder;
struct VideoDevice {
    VkDevice device{};
    VkPhysicalDevice physical{};
    PFN_vkGetDeviceProcAddr deviceProc{};
    PFN_vkGetPhysicalDeviceImageFormatProperties2 imageFormats{};
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR capabilities{};
    PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR formats{};
    VkPhysicalDeviceMemoryProperties memory{};
    UINT graphics{}, decode = UINT_MAX, encode = UINT_MAX;
    void discover(VkInstance, VkPhysicalDevice, PFN_vkGetInstanceProcAddr, UINT, const std::vector<VkExtensionProperties> &,
                  std::vector<const char *> &, std::vector<VkDeviceQueueCreateInfo> &);
    bool available() const { return decode != UINT_MAX || encode != UINT_MAX; }
};

class VideoCodec {
public:
    explicit VideoCodec(const VideoDevice &);
    ~VideoCodec();
    VideoCodec(const VideoCodec &) = delete;
    VideoCodec &operator=(const VideoCodec &) = delete;
    HRESULT configure(const VideoCodecDescription &, const VideoEncoderConfiguration &);
    HRESULT open(NativeMemoryCharge *);
    HRESULT process(const DecodeAvcCommand *, const DxvaSliceRange *, const DxvaAvcReference *, const std::uint8_t *,
                    const EncodeFrameCommand *, std::uint8_t *, std::uint8_t *, VkImage, VkImage, UINT);
    VideoCodecDescription description{};
    VideoEncoderConfiguration options{};
    VkDeviceSize heapBytes{};
    VideoEncoderLimits limits{};
private:
    bool supportsAvcEncode() const;
    HRESULT decodeAvc(VkCommandBuffer, const DecodeAvcCommand &, const DxvaSliceRange *, const DxvaAvcReference *, const std::uint8_t *);
    HRESULT encodeAvc(VkCommandBuffer, const EncodeFrameCommand &);
    HRESULT finishEncode(std::uint8_t *, std::uint8_t *, std::uint64_t);
    VideoDevice host;
    VkDevice device;
    PFN_vkGetDeviceProcAddr deviceProc;
    VkQueryPool decodeQuery{};
    bool coincident = false;
    VkVideoSessionKHR session{};
    VkVideoProfileInfoKHR profile{};
    VkVideoDecodeH264ProfileInfoKHR decodeProfile{};
    VkVideoEncodeH264ProfileInfoKHR encodeProfile{};
    VkVideoEncodeCapabilitiesKHR encodeCaps{};
    VkVideoEncodeH264CapabilitiesKHR h264Caps{};
    VkVideoCapabilitiesKHR caps{};
    StdVideoH264LevelIdc maxDecodeLevel{};
    VkExtent2D extent{};
    VkVideoPictureResourceInfoKHR input{}, output{}, dpb[17]{};
    VkBuffer bitstream{};
    std::uint8_t *mapped{};
    VkDeviceSize capacity{}, alignment{};
    std::shared_ptr<VideoEncoder> encoder;
    std::shared_ptr<VideoDecoder> decoder;
    struct Resources;
    std::unique_ptr<Resources> resources;
};

}
