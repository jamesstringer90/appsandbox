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
struct VideoFrame;
struct VideoDecoder;
struct VideoPacker;
struct HevcDecoder;
struct Av1Decoder;
struct Vp9Decoder;
struct VideoEncoder;
VkFormat packedVideoFormat(UINT format);

struct VideoDevice {
    VkDevice device{};
    VkPhysicalDevice physical{};
    PFN_vkGetDeviceProcAddr deviceProc{};
    PFN_vkGetPhysicalDeviceImageFormatProperties2 imageFormats{};
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR capabilities{};
    PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR formats{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkVideoCodecOperationFlagsKHR decodeOperations{};
    bool packed444{}, extendedStorage{};
    UINT graphics{}, encode = UINT_MAX, encodeHevc = UINT_MAX, encodeAv1 = UINT_MAX;
    std::array<UINT, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR + 1> decodeFamilies{};
    void discover(VkInstance, VkPhysicalDevice, PFN_vkGetInstanceProcAddr, UINT, const std::vector<VkExtensionProperties> &,
                  std::vector<const char *> &, std::vector<VkDeviceQueueCreateInfo> &);
    bool available() const { return decodeOperations != 0 || encode != UINT_MAX || encodeHevc != UINT_MAX || encodeAv1 != UINT_MAX; }
};

class VideoCodec {
public:
    explicit VideoCodec(const VideoDevice &);
    ~VideoCodec();
    VideoCodec(const VideoCodec &) = delete;
    VideoCodec &operator=(const VideoCodec &) = delete;
    HRESULT configure(const VideoCodecDescription &, const VideoEncoderConfiguration &);
    HRESULT open(NativeMemoryCharge *);
    HRESULT process(const VideoFrame *,
                    const EncodeFrameCommand *, std::uint8_t *, std::uint8_t *, VkImage, VkImage, UINT);
    VideoCodecDescription description{};
    VideoEncoderConfiguration options{};
    VkDeviceSize heapBytes{};
    VideoEncoderLimits limits{};
private:
    HRESULT decodeFrame(VkCommandBuffer, const VideoFrame &);
    HRESULT decodeHevc(VkCommandBuffer, const VideoFrame &);
    HRESULT decodeAv1(VkCommandBuffer, const VideoFrame &);
    HRESULT decodeVp9(VkCommandBuffer, const VideoFrame &);
    HRESULT setDecodeParameters(const void *);
    HRESULT recordDecode(VkCommandBuffer, const void *, VkDeviceSize, bool, UINT, const void *, UINT,
                         const VkVideoReferenceSlotInfoKHR *);
    HRESULT packHevc(VkCommandBuffer, VkImage, UINT, VkImage, UINT);
    void releasePackedView();
    std::shared_ptr<VideoPacker> packer;
    bool supportsAvcEncode() const;
    bool supportsHevcEncode() const;
    bool supportsAv1Encode() const;
    HRESULT decodeAvc(VkCommandBuffer, const DecodeAvcCommand &, const DxvaSliceRange *, const DxvaAvcReference *, const std::uint8_t *);
    HRESULT encodeFrame(VkCommandBuffer, const EncodeFrameCommand &);
    HRESULT finishEncode(std::uint8_t *, std::uint8_t *, std::uint64_t);
    VideoDevice host;
    VkDevice device;
    PFN_vkGetDeviceProcAddr deviceProc;
    VkQueryPool decodeQuery{};
    bool coincident = false;
    VkVideoSessionKHR session{};
    VkVideoProfileInfoKHR profile{};
    UINT family{}, slots{}, activeReferences{};
    VkFormat pictureFormat{}, packedFormat{};
    VkVideoDecodeH264ProfileInfoKHR decodeProfile{};
    VkVideoDecodeH265ProfileInfoKHR hevcProfile{};
    VkVideoDecodeVP9ProfileInfoKHR vp9Profile{};
    VkVideoDecodeAV1ProfileInfoKHR av1Profile{};
    VkVideoDecodeAV1CapabilitiesKHR av1Caps{};
    StdVideoH265LevelIdc maxDecodeLevelHevc{};
    VkVideoEncodeH264ProfileInfoKHR encodeProfile{};
    VkVideoEncodeH265ProfileInfoKHR encodeHevcProfile{};
    VkVideoEncodeCapabilitiesKHR encodeCaps{};
    VkVideoEncodeH264CapabilitiesKHR h264Caps{};
    VkVideoEncodeH265CapabilitiesKHR h265Caps{};
    VkVideoEncodeAV1CapabilitiesKHR encodeAv1Caps{};
    VkVideoEncodeAV1ProfileInfoKHR encodeAv1Profile{};
    VkVideoCapabilitiesKHR caps{};
    StdVideoH264LevelIdc maxDecodeLevel{};
    VkExtent2D extent{};
    VkVideoPictureResourceInfoKHR input{}, output{}, dpb[17]{};
    VkBuffer bitstream{};
    std::uint8_t *mapped{};
    VkDeviceSize capacity{}, alignment{};
    std::shared_ptr<VideoEncoder> encoder;
    std::shared_ptr<VideoDecoder> decoder;
    std::shared_ptr<HevcDecoder> hevcDecoder;
    std::shared_ptr<Av1Decoder> av1Decoder;
    std::shared_ptr<Vp9Decoder> vp9Decoder;
    VkVideoPictureResourceInfoKHR distinctOutput{};
    bool applyGrain{};
    UINT decodedSlot{};
    struct Resources;
    std::unique_ptr<Resources> resources;
};

}
