#pragma once

#include <cstddef>
#include <cstdint>

namespace asb {

constexpr std::uint32_t videoFourcc(char a, char b, char c, char d)
{
    return (std::uint32_t(a) << 24) | (std::uint32_t(b) << 16) | (std::uint32_t(c) << 8) | std::uint32_t(d);
}

enum class VideoDirection : std::uint32_t { Decode, Encode };
enum class VideoPacketMode : std::uint64_t { Sample, DxvaAvc, DxvaVp9, SamplePresentation, DxvaHevc, DxvaAv1, NativeEncode };
constexpr bool nativeVideoPacket(VideoPacketMode mode) noexcept
{
    return mode == VideoPacketMode::DxvaAvc || mode == VideoPacketMode::DxvaVp9 ||
        mode == VideoPacketMode::DxvaHevc || mode == VideoPacketMode::DxvaAv1 ||
        mode == VideoPacketMode::NativeEncode;
}
constexpr std::uint64_t VideoCodecNativeDecodeStatistics = 1ull << 0;
constexpr std::uint64_t VideoCodecNativeVp9 = 1ull << 1;
constexpr std::uint64_t VideoCodecRgbProcessing = 1ull << 2;
constexpr std::uint64_t VideoCodecPresentationOrder = 1ull << 3;
constexpr std::uint64_t VideoCodecNativeHevc = 1ull << 4;
constexpr std::uint64_t VideoCodecNativeHevcExtendedReferences = 1ull << 5;
constexpr std::uint64_t VideoCodecNativeHevcRangeExtensions = 1ull << 6;
constexpr std::uint64_t VideoCodecMftEncode = 1ull << 7;
constexpr std::uint64_t VideoCodecAvcPresentationOrder = 1ull << 8;
constexpr std::uint64_t VideoCodecConfigurationQuery = 1ull << 9;
constexpr std::uint64_t VideoCodecNativeAv1 = 1ull << 10;
constexpr std::uint64_t VideoCodecMftEncodeConfiguration = 1ull << 11;
constexpr std::uint64_t VideoCodecMftProperties = 1ull << 12;
constexpr std::uint64_t VideoCodecYuv420Processing = 1ull << 13;
constexpr std::uint64_t VideoCodecNativeEncode = 1ull << 14;
constexpr std::uint64_t VideoCodecNativeOnly = 1ull << 15;
constexpr std::uint64_t VideoCodecNativeHevcEncode = 1ull << 16;
constexpr std::uint64_t VideoCodecNativeAv1Encode = 1ull << 17;
struct VideoEncoderLimits {
    std::uint16_t minWidth, minHeight, maxWidth, maxHeight;
};
static_assert(sizeof(VideoEncoderLimits) == sizeof(std::uint64_t));

enum VideoDecodeSessionOption : std::uint64_t {
    VideoDecodeRealtimeSpecified = 1ull << 0,
    VideoDecodeRealtime = 1ull << 1,
};
enum VideoCodecProperty : std::uint64_t {
    VideoPropertyRateAverage = 1ull << 0,
    VideoPropertyRateConstant = 1ull << 1,
    VideoPropertyRateQuality = 1ull << 2,
    VideoPropertyRatePeak = 1ull << 3,
    VideoPropertyQuality = 1ull << 4,
    VideoPropertyGop = 1ull << 5,
    VideoPropertySpeed = 1ull << 6,
    VideoPropertyCabac = 1ull << 7,
    VideoPropertyBFrames = 1ull << 8,
    VideoPropertyBuffer = 1ull << 9,
    VideoPropertyMaxBitRate = 1ull << 10,
    VideoPropertyQp = 1ull << 11,
    VideoPropertyLowLatency = 1ull << 12,
    VideoPropertyForceKeyFrame = 1ull << 13,
    VideoPropertyMinQp = 1ull << 14,
    VideoPropertyMaxQp = 1ull << 15,
};
constexpr unsigned VideoSampleCapacity = 8, VideoPresentationCapacity = 17;
constexpr std::uint32_t VideoDecodeStatisticsHeap = 4;
constexpr std::uint32_t VideoDecodeStatisticsQuery = 8;
enum class VideoDecodeStatus : std::uint64_t { Ok = 0, SkipDisplay = 2, Restart = 3 };

struct VideoDecodeStatistics {
    VideoDecodeStatus status;
    std::uint64_t macroblocksAffected;
    std::uint32_t frameRateNumerator, frameRateDenominator, bitRate, reserved;
};
static_assert(sizeof(VideoDecodeStatistics) == 32);
constexpr std::uint32_t VideoNV12Full = videoFourcc('4', '2', '0', 'f');
constexpr std::uint32_t VideoP210 = videoFourcc('P', '2', '1', '0');
constexpr std::uint32_t VideoP410 = videoFourcc('P', '4', '1', '0');

struct VideoCodecDescription {
    VideoDirection direction;
    std::uint32_t codec, format, width, height;
    std::uint32_t frameRateNumerator, frameRateDenominator, bitRate;
};
static_assert(sizeof(VideoCodecDescription) == 32);

enum class VideoAvcProfile : std::uint32_t { Default = 0, Baseline = 66, Main = 77, High = 100, ConstrainedBaseline = 256, ConstrainedHigh = 257 };
enum class VideoRateControl : std::uint32_t { Default, ConstantBitRate, AverageBitRate, Quality, PeakConstrainedVbr };
enum VideoEncoderOption : std::uint32_t {
    VideoEncoderQuality = 1u << 0,
    VideoEncoderKeyInterval = 1u << 1,
    VideoEncoderCabac = 1u << 2,
    VideoEncoderSpeed = 1u << 3,
    VideoEncoderBufferSize = 1u << 4,
    VideoEncoderLowLatency = 1u << 5,
    VideoEncoderMaxBitRate = 1u << 6,
    VideoEncoderFixedQp = 1u << 7,
    VideoEncoderMinQp = 1u << 8,
    VideoEncoderMaxQp = 1u << 9,
    VideoEncoderAspectRatio = 1u << 10,
};
enum EncodeHevcFlag : std::uint8_t { EncodeHevcSao = 1u, EncodeHevcAmp = 2u };
struct VideoHevcConfiguration {
    std::uint8_t minCuLog2, maxCuLog2, minTuLog2, maxTuLog2, interDepth, intraDepth, flags, reserved;
};
struct VideoAv1Configuration {
    std::uint32_t enabled, flags, orderHintBits, reserved;
};
constexpr std::uint32_t EncodeAv1Required = 0x1000u | 0x8000u | 0x80000u;
constexpr std::uint32_t EncodeAv1Supported = EncodeAv1Required | 0x2u | 0x4u | 0x40000u | 0x400000u | 0x800000u;
struct VideoEncoderConfiguration {
    VideoAvcProfile avcProfile = VideoAvcProfile::Default;
    VideoRateControl rateControl = VideoRateControl::Default;
    std::uint32_t options = 0, quality = 0, keyFrameInterval = 0, cabac = 0, qualityVsSpeed = 0, bufferBytes = 0, lowLatency = 0, maxBitRate = 0, fixedQp = 0;
    std::uint32_t minQp = 0, maxQp = 51;
    std::uint32_t aspectWidth = 1, aspectHeight = 1;
    float initialDelayPercent = 90;
    std::uint32_t predictedQp = UINT32_MAX;
    VideoHevcConfiguration hevc{};
    VideoAv1Configuration av1{};

    static constexpr std::size_t baseBytes = 44;
    static bool validBytes(std::size_t bytes, bool hevcEncode = false, bool av1Encode = false) noexcept {
        if (av1Encode) return !hevcEncode && bytes == sizeof(VideoEncoderConfiguration);
        if (hevcEncode) return bytes == offsetof(VideoEncoderConfiguration, av1);
        return bytes == baseBytes || bytes == offsetof(VideoEncoderConfiguration, aspectWidth) ||
            bytes == offsetof(VideoEncoderConfiguration, initialDelayPercent) || bytes == offsetof(VideoEncoderConfiguration, hevc);
    }
    std::size_t wireBytes() const noexcept {
        if (av1.enabled) return sizeof(*this);
        if (hevc.minCuLog2) return offsetof(VideoEncoderConfiguration, av1);
        if (initialDelayPercent != 90 || predictedQp != UINT32_MAX) return offsetof(VideoEncoderConfiguration, hevc);
        return options & VideoEncoderAspectRatio ? offsetof(VideoEncoderConfiguration, initialDelayPercent) :
            options & (VideoEncoderMinQp | VideoEncoderMaxQp) ? offsetof(VideoEncoderConfiguration, aspectWidth) : baseBytes;
    }

    bool customized() const noexcept {
        return avcProfile != VideoAvcProfile::Default || rateControl != VideoRateControl::Default || options || hevc.minCuLog2 || av1.enabled;
    }
};
static_assert(offsetof(VideoEncoderConfiguration, minQp) == VideoEncoderConfiguration::baseBytes);
static_assert(offsetof(VideoEncoderConfiguration, aspectWidth) == 52);
static_assert(offsetof(VideoEncoderConfiguration, initialDelayPercent) == 60);
static_assert(offsetof(VideoEncoderConfiguration, hevc) == 68);
static_assert(offsetof(VideoEncoderConfiguration, av1) == 76);
static_assert(sizeof(VideoEncoderConfiguration) == 92);

inline unsigned av1EncodeLevel(const VideoCodecDescription &desc, const VideoEncoderConfiguration &config,
    std::uint64_t *peak = nullptr) noexcept
{
    struct Limit { unsigned level, width, height, samples, rate, kbps; };
    constexpr Limit limits[] = {
        {0, 2048, 1152, 147456, 4423680, 1500}, {1, 2816, 1584, 278784, 8363520, 3000},
        {4, 4352, 2448, 665856, 19975680, 6000}, {5, 5504, 3096, 1065024, 31950720, 10000},
        {8, 6144, 3456, 2359296, 70778880, 12000}, {9, 6144, 3456, 2359296, 141557760, 20000},
        {12, 8192, 4352, 8912896, 267386880, 30000}, {13, 8192, 4352, 8912896, 534773760, 40000},
        {14, 8192, 4352, 8912896, 1069547520, 60000}
    };
    if (!desc.width || !desc.height || !desc.frameRateNumerator || !desc.frameRateDenominator ||
        desc.width > 4096 || desc.height > 2160 || ((desc.width | desc.height) & 7)) return UINT32_MAX;
    const std::uint64_t samples = desc.width * desc.height;
    for (const auto &limit : limits) {
        if (desc.width <= limit.width && desc.height <= limit.height && samples <= limit.samples &&
            desc.frameRateNumerator <= (limit.level < 8 ? 150ull : 300ull) * desc.frameRateDenominator &&
            samples * desc.frameRateNumerator <= std::uint64_t(limit.rate) * desc.frameRateDenominator &&
            desc.bitRate <= limit.kbps * 1000u && config.maxBitRate <= limit.kbps * 1000u) {
            if (peak) *peak = limit.kbps * 1000u;
            return limit.level;
        }
    }
    return UINT32_MAX;
}

inline unsigned hevcEncodeLevel(const VideoCodecDescription &desc, const VideoEncoderConfiguration &config,
    std::uint64_t *peak = nullptr) noexcept
{
    struct Limit { unsigned samples, rate, kbps, cpb; };
    constexpr Limit limits[] = {
        {36864, 552960, 128, 350}, {122880, 3686400, 1500, 1500}, {245760, 7372800, 3000, 3000},
        {552960, 16588800, 6000, 6000}, {983040, 33177600, 10000, 10000}, {2228224, 66846720, 12000, 12000},
        {2228224, 133693440, 20000, 20000}, {8912896, 267386880, 25000, 25000},
        {8912896, 534773760, 40000, 40000}, {8912896, 1069547520, 60000, 60000}
    };
    if (!desc.width || !desc.height || !desc.frameRateNumerator || !desc.frameRateDenominator ||
        desc.width > 4096 || desc.height > 2160 || config.hevc.maxCuLog2 != 5) return UINT32_MAX;
    const auto mask = (1u << config.hevc.maxCuLog2) - 1;
    const std::uint64_t width = (desc.width + mask) & ~mask, height = (desc.height + mask) & ~mask;
    for (unsigned i = 0; i < sizeof(limits) / sizeof(limits[0]); ++i) {
        const auto &limit = limits[i];
        if (width * height <= limit.samples && width * width <= 8u * limit.samples && height * height <= 8u * limit.samples &&
            width * height * desc.frameRateNumerator <= std::uint64_t(limit.rate) * desc.frameRateDenominator &&
            desc.bitRate <= limit.kbps * 1000u && config.maxBitRate <= limit.kbps * 1000u &&
            std::uint64_t(config.bufferBytes) * 8 <= limit.cpb * 1000u) {
            if (peak) *peak = limit.kbps * 1000u;
            return i;
        }
    }
    return UINT32_MAX;
}

enum VideoCodecFlag : std::uint32_t {
    VideoForceKeyFrame = 1u << 0,
    VideoKeyFrame = 1u << 1,
    VideoAnnexB = 1u << 2,
};

struct VideoCodecPacket {
    std::uint64_t buffer, offset, bytes, texture;
    std::int64_t time, duration;
    std::uint32_t slice, flags;
};
static_assert(sizeof(VideoCodecPacket) == 56);

struct VideoCodecReceipt {
    std::uint64_t bytes, configurationBytes;
    std::int64_t time, duration;
    std::uint32_t flags, nativeStatus;
};
static_assert(sizeof(VideoCodecReceipt) == 40);

struct AvcLevel {
    unsigned idc, macroblocksPerSecond, frame, dpb, maxBitRate, maxCpb;

    constexpr bool supports(const VideoCodecDescription &desc, std::uint64_t width, std::uint64_t height,
        unsigned references) const noexcept {
        const auto blocks = width * height;
        return blocks <= frame && width * width <= std::uint64_t(frame) * 8 && height * height <= std::uint64_t(frame) * 8 &&
            blocks * references <= dpb &&
            blocks * desc.frameRateNumerator <= std::uint64_t(macroblocksPerSecond) * desc.frameRateDenominator;
    }
};

inline constexpr AvcLevel avcLevels[] = {
    {10, 1485, 99, 396, 64, 175}, {9, 1485, 99, 396, 128, 350},
    {11, 3000, 396, 900, 192, 500}, {12, 6000, 396, 2376, 384, 1000},
    {13, 11880, 396, 2376, 768, 2000}, {20, 11880, 396, 2376, 2000, 2000},
    {21, 19800, 792, 4752, 4000, 4000}, {22, 20250, 1620, 8100, 4000, 4000},
    {30, 40500, 1620, 8100, 10000, 10000}, {31, 108000, 3600, 18000, 14000, 14000},
    {32, 216000, 5120, 20480, 20000, 20000}, {40, 245760, 8192, 32768, 20000, 25000},
    {41, 245760, 8192, 32768, 50000, 62500}, {42, 522240, 8704, 34816, 50000, 62500},
    {50, 589824, 22080, 110400, 135000, 135000}, {51, 983040, 36864, 184320, 240000, 240000},
    {52, 2073600, 36864, 184320, 240000, 240000}, {60, 4177920, 139264, 696320, 240000, 240000},
    {61, 8355840, 139264, 696320, 480000, 480000}, {62, 16711680, 139264, 696320, 800000, 800000},
};

enum DxvaAvcFlag : std::uint16_t {
    DxvaAvcCabac = 1u << 0,
    DxvaAvcBottomFieldOrder = 1u << 1,
    DxvaAvcDirect8x8 = 1u << 2,
    DxvaAvcTransform8x8 = 1u << 3,
    DxvaAvcWeightedPrediction = 1u << 4,
    DxvaAvcDeblockingControl = 1u << 5,
    DxvaAvcConstrainedIntra = 1u << 6,
    DxvaAvcRedundantPicture = 1u << 7,
};

struct DxvaAvcPicture {
    std::uint16_t macroblockWidth, macroblockHeight;
    std::uint8_t referenceFrames, frameNumberBits, orderCountType, orderCountBits;
    std::uint8_t defaultReferencesL0, defaultReferencesL1, weightedBipred, reserved;
    std::int8_t initialQp, initialQs, chromaQpOffset, secondChromaQpOffset;
    std::uint16_t flags, reserved2;
    std::uint8_t scaling4x4[6][16], scaling8x8[2][64];
};
static_assert(sizeof(DxvaAvcPicture) == 244);

struct DxvaSliceRange {
    std::uint32_t offset, bytes;
};
static_assert(sizeof(DxvaSliceRange) == 8);

struct DxvaAvcReference {
    std::uint64_t texture;
    std::int32_t topOrder, bottomOrder;
    std::uint32_t slice;
    std::uint16_t frameNumber;
    std::uint8_t longTerm, reserved;
};
static_assert(sizeof(DxvaAvcReference) == 24);

struct DxvaVp9Reference {
    std::uint64_t texture;
    std::uint32_t slice, reserved;
};
static_assert(sizeof(DxvaVp9Reference) == 16);

struct DxvaAv1Motion {
    std::uint32_t width, height;
    std::int32_t matrix[6];
    std::uint8_t flags, index;
    std::uint16_t reserved;
};
static_assert(sizeof(DxvaAv1Motion) == 36);

struct DxvaAv1LoopFilter {
    std::uint8_t levels[4], sharpness, flags;
    std::int8_t referenceDeltas[8], modeDeltas[2];
    std::uint8_t deltaResolution, restorationTypes[3];
    std::uint16_t restorationSizes[3], reserved;
};
static_assert(sizeof(DxvaAv1LoopFilter) == 28);

struct DxvaAv1Quantization {
    std::uint8_t flags, base;
    std::int8_t yDc, uDc, vDc, uAc, vAc;
    std::uint8_t matrixY, matrixU, matrixV;
    std::uint16_t reserved;
};
static_assert(sizeof(DxvaAv1Quantization) == 12);

struct DxvaAv1Segmentation {
    std::uint8_t flags, reserved[3], masks[8];
    std::int16_t values[8][8];
};
static_assert(sizeof(DxvaAv1Segmentation) == 140);

struct DxvaAv1Grain {
    std::uint16_t flags, seed;
    std::uint8_t y[14][2], yCount, cb[10][2], cbCount, cr[10][2], crCount;
    std::uint8_t yCoeff[24], cbCoeff[25], crCoeff[25];
    std::uint8_t cbMult, cbLumaMult, crMult, crLumaMult, reserved;
    std::int16_t cbOffset, crOffset;
};
static_assert(sizeof(DxvaAv1Grain) == 158);

struct DxvaAv1Picture {
    std::uint32_t width, height, maxWidth, maxHeight, coding;
    std::uint8_t superresDenominator, bitDepth, profile, format;
    std::uint8_t primaryReference, orderHint, orderHintBits, interpolation;
    std::uint8_t tileColumns, tileRows;
    std::uint16_t contextUpdateTile;
    std::uint16_t tileWidths[64], tileHeights[64];
    DxvaAv1Motion motion[7];
    DxvaAv1LoopFilter loop;
    DxvaAv1Quantization quantization;
    std::uint8_t cdef, cdefY[8], cdefUV[8], reserved[3];
    DxvaAv1Segmentation segmentation;
    DxvaAv1Grain grain;
    std::uint16_t reserved2;
};
static_assert(sizeof(DxvaAv1Picture) == 900);

struct DxvaHevcPicture {
    std::uint32_t codingTools, pictureTools;
    std::uint16_t minBlockColumns, minBlockRows;
    std::uint8_t depthMinus8, pocLsbMinus4, maxBufferMinus1, minBlockLog2Minus3, largerBlockLog2;
    std::uint8_t minTransformLog2Minus2, largerTransformLog2, transformDepthInter, transformDepthIntra;
    std::uint8_t shortTermSets, longTermSets, defaultL0Minus1, defaultL1Minus1, columnsMinus1, rowsMinus1;
    std::uint8_t qpDeltaDepth, parallelMergeMinus2, noReordering;
    std::int8_t initialQp, cbQp, crQp, beta, tc;
    std::uint8_t predictionDeltaPocs;
    std::uint16_t columnWidthsMinus1[19], rowHeightsMinus1[21];
    std::uint8_t scaling4x4[6][16], scaling8x8[6][64], scaling16x16[6][64], scaling32x32[2][64];
    std::uint8_t scalingDc16x16[6], scalingDc32x32[2];
};
static_assert(sizeof(DxvaHevcPicture) == 1116);

struct DxvaHevcRangeExtension {
    std::uint16_t flags;
    std::uint8_t chromaQpDepth, saoLumaScale, saoChromaScale, transformSkipLog2Minus2;
    std::int8_t cbQpOffset[6], crQpOffset[6];
    std::uint8_t chromaQpListLengthMinus1, reserved;
};
static_assert(sizeof(DxvaHevcRangeExtension) == 20);
constexpr std::size_t DxvaHevcRangeExtensionBytes = (sizeof(DxvaHevcRangeExtension) + 7u) & ~std::size_t{7};

constexpr unsigned hevcSurfaceChroma(std::uint32_t format)
{
    return format == 107 || format == 108 ? 2u : format == 100 || format == 101 ? 3u : 1u;
}

constexpr unsigned hevcSurfaceDepth(std::uint32_t format)
{
    return format == 101 || format == 104 || format == 108 ? 2u : 0u;
}

constexpr unsigned DxvaHevcMaxReferences = 15;
constexpr std::uint32_t DxvaHevcReferenceMask = (1u << DxvaHevcMaxReferences) - 1;

struct DxvaHevcReference {
    std::uint64_t texture;
    std::int32_t poc;
    std::uint32_t slice;
};
static_assert(sizeof(DxvaHevcReference) == 16);

enum DxvaVp9Flag : std::uint8_t { DxvaVp9Inter = 1u, DxvaVp9ShowFrame = 2u, DxvaVp9IntraOnly = 4u };

enum class VideoConversion : std::uint32_t {
    None, Bt709Limited, Bt709Full, Pq2020Left, Pq2020TopLeft, PqScRgbLeft, PqScRgbTopLeft, Yuv420,
};

enum EncodeAvcFlag : std::uint32_t {
    EncodeAvcRetirePrevious = 1u, EncodeAvcTransform8x8 = 2u, EncodeAvcCabac = 4u,
    EncodeAvcOverrideReferenceCount = 8u,
};

struct NativeEncodeMetadata {
    std::uint64_t errors, averageQp, intraUnits, interUnits, skippedUnits, motionX, motionY;
    std::uint64_t bytes, subregions, sliceBytes, paddingBytes, headerBits;
};
static_assert(sizeof(NativeEncodeMetadata) == 96);

struct NativeEncodeAv1Metadata {
    NativeEncodeMetadata base;
    std::uint64_t rows, cols, heights[64], widths[64], contextUpdateTileId;
    std::uint64_t compoundPrediction, loopFilter[18], loopFilterDelta[3], quantization[10], quantizationDelta[2];
    std::uint64_t cdef[34], segmentation[76], primaryRefFrame, referenceIndices[7];
};
static_assert(sizeof(NativeEncodeAv1Metadata) == 2360);

struct EncodeFrameCommand {
    std::uint64_t header;
    std::uint64_t encoder, input, bitstream, metadata;
    std::uint64_t offset, bytes, metadataOffset;
    std::uint64_t reference, reconstruction;
    std::uint32_t referenceSlice, reconstructionSlice;
    std::uint32_t inputSlice, keyFrame;
    std::uint32_t pictureOrder;
    union { std::uint32_t frameNumber, refreshFrameFlags; };
    union { std::uint32_t ppsId, referenceIndex; };
    union { std::uint32_t idrId, primaryRefFrame; };
    std::uint32_t flags;
    union { std::uint32_t pocType, txMode; };
    union { std::uint32_t pocBits, interpolationFilter; };
    std::uint32_t frameBits;
};
static_assert(sizeof(EncodeFrameCommand) == 128);

struct ProcessVideoCommand {
    std::uint64_t header, source, destination;
    std::uint32_t sourceSlice, destinationSlice;
    VideoConversion conversion;
    std::uint32_t preserveAlpha;
    std::int32_t sourceRect[4], destinationRect[4], targetRect[4];
    float background[4];
};
static_assert(sizeof(ProcessVideoCommand) == 104);

}
