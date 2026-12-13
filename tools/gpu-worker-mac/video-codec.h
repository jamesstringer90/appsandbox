#pragma once

#include "submission.h"
#include "dxva-av1.h"
#include "../transport/video-protocol.h"

#pragma push_macro("interface")
#undef interface
#import <VideoToolbox/VTCompressionSession.h>
#import <VideoToolbox/VTDecompressionSession.h>
#pragma pop_macro("interface")
#include <atomic>
#include <variant>

namespace asb {

class NativeTransientStorage;

class VideoProcessingPipelines {
public:
    explicit VideoProcessingPipelines(id<MTLDevice> device) : device_(device) {}
    ~VideoProcessingPipelines();
    bool encode(id<MTLCommandBuffer>, const NativeTextureStorage &, const NativeTextureStorage &,
        const ProcessVideoCommand &, id<MTLFence>, bool wait, id<MTLBuffer> predicate);
private:
    id<MTLDevice> device_;
    id<MTLLibrary> library_ = nil;
    id<MTLComputePipelineState> yuv420_ = nil;
    std::map<std::tuple<MTLPixelFormat, bool, bool>, id<MTLRenderPipelineState>> pipelines_;
};

struct VideoCodecResult {
    std::atomic<bool> done{false};
    std::uint32_t status = 0;
    OSStatus nativeStatus = 0;
    std::uint64_t bytes = 0, configurationBytes = 0;
    std::int64_t time = 0, duration = 0;
    std::uint32_t flags = 0;
    std::function<void(std::uint32_t, OSStatus)> completed;
};

struct NativeAvcFrame {
    DxvaAvcPicture picture{};
    DxvaAvcReference current{};
    std::array<DxvaAvcReference, 16> references{};
    std::size_t referenceCount = 0;
    bool reference = false;
    std::vector<DxvaSliceRange> slices;
};

struct NativeVp9Frame {
    DxvaVp9Reference current{};
    std::array<DxvaVp9Reference, 8> references{};
    std::uint8_t flags = 0;
};
struct NativeHevcFrame {
    DxvaHevcPicture picture{};
    DxvaHevcRangeExtension extension{};
    DxvaHevcReference current{};
    std::array<DxvaHevcReference, DxvaHevcMaxReferences> references{};
    std::size_t referenceCount = 0;
    std::uint32_t referenceFlags = 0;
    std::vector<DxvaSliceRange> slices;
};
struct NativeAv1Frame {
    DxvaAv1Picture picture{};
    DxvaVp9Reference current{};
    std::array<DxvaVp9Reference, 8> references{};
    std::vector<DxvaSliceRange> tiles;
    std::shared_ptr<const NativeTextureStorage> grainTexture;
    std::uint32_t grainSlice = 0;
};
using NativeVideoFrame = std::variant<NativeAvcFrame, NativeVp9Frame, NativeHevcFrame, NativeAv1Frame, EncodeFrameCommand>;

struct NativeEncodeMetadata {
    std::uint64_t errors, averageQp, intraUnits, interUnits, skippedUnits, motionX, motionY;
    std::uint64_t bytes, subregions, sliceBytes, paddingBytes, headerBits;
};
static_assert(sizeof(NativeEncodeMetadata) == 96);

class VideoCodec : public std::enable_shared_from_this<VideoCodec> {
public:
    static bool supports(const VideoCodecDescription &description, bool probeSession = true);
    static bool supportsConfiguration(const VideoCodecDescription &, const void *, std::size_t, bool nativeEncode, std::uint64_t *heapBytes);
    static bool codecProperties(const VideoCodecDescription &, const void *, std::size_t, std::uint64_t &);
    static std::shared_ptr<VideoCodec> open(const std::shared_ptr<MetalDevice> &owner, const VideoCodecDescription &description,
        const void *configuration, std::size_t configurationBytes, OSStatus &status, VideoPacketMode mode, std::uint64_t decodeOptions);
    ~VideoCodec();
    bool submit(const VideoCodecPacket &, const BufferResource &, const NativeTextureStorage &, const NativeTextureStorage *,
        const std::shared_ptr<VideoCodecResult> &, const std::shared_ptr<const NativeVideoFrame> & = {});
    void drain(const std::shared_ptr<VideoCodecResult> &);
    void close();
    VideoPacketMode mode() const noexcept { return mode_; }
    const VideoCodecDescription &description() const noexcept { return description_; }
    unsigned reorderDepth() const noexcept { return reorderDepth_; }

private:
    struct Operands;
    explicit VideoCodec(const std::shared_ptr<MetalDevice> &owner, const VideoCodecDescription &desc, VideoPacketMode mode)
        : owner_(owner), description_(desc), mode_(mode) {}
    static OSStatus createDecoder(const VideoCodecDescription &, CMVideoFormatDescriptionRef, VTDecompressionSessionRef *, std::uint64_t decodeOptions = 0);
    static OSStatus createEncoder(const VideoCodecDescription &, VTCompressionSessionRef *, const VideoEncoderConfiguration & = {},
        bool native = false);
    OSStatus setNativeConfiguration(std::vector<std::uint8_t> &&, bool randomAccess);
    bool beginAvcFrame(const NativeAvcFrame &, bool idr);
    void endAvcFrame(const NativeAvcFrame &, bool success);
    bool beginVp9Frame(const NativeVp9Frame &, bool intra);
    void endVp9Frame(const NativeVp9Frame &, std::uint8_t refresh, bool success);
    bool beginHevcFrame(const NativeHevcFrame &, bool reset);
    void endHevcFrame(const NativeHevcFrame &, bool reset, bool reference, bool success);
    bool transfer(CVPixelBufferRef, const NativeTextureStorage &, NSUInteger slice, bool upload,
        std::uint32_t width = 0, std::uint32_t height = 0);
    bool packVideo(const std::array<id<MTLTexture>, 2> &, id<MTLTexture>, NSUInteger slice);
    void encode(VideoCodecPacket, std::shared_ptr<Operands>, std::shared_ptr<VideoCodecResult>);
    void decode(VideoCodecPacket, std::shared_ptr<Operands>, std::shared_ptr<VideoCodecResult>);
    OSStatus decodeAv1Sample(const std::vector<std::uint8_t> &, const NativeTextureStorage *, unsigned,
        std::uint32_t, std::uint32_t);
    OSStatus decodeAv1Native(const NativeAv1Frame &, const std::uint8_t *, std::size_t, const NativeTextureStorage &);
    std::shared_ptr<MetalDevice> owner_;
    VideoCodecDescription description_;
    VideoPacketMode mode_;
    unsigned reorderDepth_ = 0;
    std::vector<std::uint8_t> nativeConfiguration_;
    std::mutex avcMutex_;
    bool avcInFlight_ = false;
    std::array<DxvaAvcReference, 17> avcReferences_{};
    std::size_t avcReferenceCount_ = 0;
    std::array<DxvaVp9Reference, 8> vp9References_{};
    std::mutex vp9Mutex_;
    bool vp9InFlight_ = false;
    std::array<DxvaHevcReference, 16> hevcReferences_{};
    std::size_t hevcReferenceCount_ = 0;
    std::mutex hevcMutex_;
    bool hevcInFlight_ = false;
    std::array<Av1ReferenceState, 8> av1References_{};
    Av1AccessUnit av1Pending_;
    CMVideoFormatDescriptionRef compressed_ = nullptr;
    VTCompressionSessionRef encoder_ = nullptr;
    std::int64_t encodeTime_ = 0;
    std::uint64_t encodeReference_ = 0;
    std::uint32_t encodeReferenceSlice_ = 0;
    int fixedQp_ = -1, predictedQp_ = -1;
    std::uint32_t aspectWidth_ = 1, aspectHeight_ = 1;
    std::uint64_t decodeOptions_ = 0;
    VTDecompressionSessionRef decoder_ = nullptr;
    CVMetalTextureCacheRef cache_ = nullptr;
    id<MTLCommandQueue> queue_ = nil;
    id<MTLComputePipelineState> packVideoPipeline_ = nil;
    id<MTLComputePipelineState> packVideoArrayPipeline_ = nil;
    dispatch_queue_t operations_ = nullptr;
};

struct NativeVideoBatch : std::enable_shared_from_this<NativeVideoBatch> {
    static std::shared_ptr<NativeVideoBatch> create(id<MTLDevice>);
    ~NativeVideoBatch();
    bool append(id<MTLCommandBuffer>, const std::shared_ptr<VideoCodec> &, const VideoCodecPacket &,
        const BufferResource &, const NativeTextureStorage &, const std::shared_ptr<const NativeVideoFrame> &,
        const BufferResource &predicate);
    BufferResource statistics(id<MTLDevice>, NativeTransientStorage &);
    void arm(const SubmissionQueue::CompletionWake &);
    void cancel() noexcept;
    bool failed() const noexcept { return failed_.load(std::memory_order_acquire); }
private:
    struct Operation;
    bool complete(std::size_t, std::uint32_t, OSStatus, bool skipped = false) noexcept;
    id<MTLSharedEvent> event_ = nil;
    MTLSharedEventListener *listener_ = nil;
    std::vector<std::shared_ptr<Operation>> operations_;
    std::mutex signaling_;
    std::atomic<bool> failed_{false};
};

}
