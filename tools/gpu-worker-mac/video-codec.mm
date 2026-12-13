#include "video-codec.h"
#include "h26x-rbsp.h"
#include "dxva-avc.h"
#include "dxva-hevc.h"
#include "metal-core.h"
#include <dxgiformat.h>

#import <Foundation/Foundation.h>
#import <CoreVideo/CVMetalTextureCache.h>
#import <IOSurface/IOSurface.h>
#import <VideoToolbox/VTUtilities.h>
#import <VideoToolbox/VTVideoEncoderList.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace asb {
namespace {
constexpr std::uint32_t failure = 0x80004005u;
constexpr std::uint32_t invalid = 0x80070057u;
constexpr std::uint32_t outOfMemory = 0x8007000eu;
constexpr std::uint32_t unsupported = 0x887a0004u;
constexpr std::uint32_t timeout = 0x800705b4u;
constexpr CMTimeScale mediaTimescale = 10000000;

constexpr auto packedVideoSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

constant uint packing [[function_constant(0)]];

float4 pack_video(texture2d<float, access::read> luma, texture2d<float, access::read> chroma, uint2 pos)
{
    if (packing == 3) return luma.read(pos).zywx;
    const float2 uv = chroma.read(pos).xy;
    if (packing == 0) {
        const uint2 x0 = uint2(pos.x * 2, pos.y);
        return float4(luma.read(x0).r, uv.x, luma.read(x0 + uint2(1, 0)).r, uv.y);
    }
    const float y = luma.read(pos).r;
    if (packing == 1) return float4(uv.y, uv.x, y, 1.0f);
    return float4(float3(uv.x, y, uv.y) * (65535.0f / 65472.0f), 1.0f);
}

kernel void pack_video_2d(texture2d<float, access::read> luma [[texture(0)]],
    texture2d<float, access::read> chroma [[texture(1)]],
    texture2d<float, access::write> packed [[texture(2)]], uint2 pos [[thread_position_in_grid]])
{
    packed.write(pack_video(luma, chroma, pos), pos);
}

kernel void pack_video_array(texture2d<float, access::read> luma [[texture(0)]],
    texture2d<float, access::read> chroma [[texture(1)]],
    texture2d_array<float, access::write> packed [[texture(2)]],
    constant uint &slice [[buffer(0)]], uint2 pos [[thread_position_in_grid]])
{
    packed.write(pack_video(luma, chroma, pos), pos, slice);
}

float3 unpack_444(float4 value, uint mode)
{
    return mode == 1 ? value.zyx : value.yxz * (65472.0f / 65535.0f);
}

void unpack_video(float4 value, texture2d<float, access::write> luma, texture2d<float, access::write> chroma, uint2 pos)
{
    if (packing == 3) {
        luma.write(value.wyxz, pos);
    } else if (packing == 0) {
        const uint2 x0 = uint2(pos.x * 2, pos.y);
        luma.write(float4(value.x, 0, 0, 1), x0);
        luma.write(float4(value.z, 0, 0, 1), x0 + uint2(1, 0));
        chroma.write(float4(value.yw, 0, 1), pos);
    } else {
        const float3 yuv = unpack_444(value, packing);
        luma.write(float4(yuv.x, 0, 0, 1), pos);
        chroma.write(float4(yuv.yz, 0, 1), pos);
    }
}

kernel void unpack_video_2d(texture2d<float, access::write> luma [[texture(0)]],
    texture2d<float, access::write> chroma [[texture(1)]],
    texture2d<float, access::read> packed [[texture(2)]], uint2 pos [[thread_position_in_grid]])
{
    unpack_video(packed.read(pos), luma, chroma, pos);
}

kernel void unpack_video_array(texture2d<float, access::write> luma [[texture(0)]],
    texture2d<float, access::write> chroma [[texture(1)]],
    texture2d_array<float, access::read> packed [[texture(2)]],
    constant uint &slice [[buffer(0)]], uint2 pos [[thread_position_in_grid]])
{
    unpack_video(packed.read(pos, slice), luma, chroma, pos);
}

struct PlanarConversion {
    uint2 source, destination;
    uint mode, tenBit;
};

kernel void video_420(texture2d<float, access::read> input [[texture(0)]],
    texture2d<float, access::read> uv [[texture(1)]],
    texture2d<float, access::write> luma [[texture(2)]],
    texture2d<float, access::write> chroma [[texture(3)]],
    constant PlanarConversion &p [[buffer(0)]], device const ulong *predicate [[buffer(1)]],
    uint2 pos [[thread_position_in_grid]])
{
    if (!predicate[0]) return;
    const uint2 src = p.source + pos * 2;
    const uint2 dst = p.destination + pos * 2;
    float2 color = 0;
    for (uint row = 0; row < 2; ++row) {
        const uint2 xy = src + uint2(0, row);
        float2 y;
        if (p.mode == 0) {
            const float4 pair = input.read(uint2(xy.x / 2, xy.y));
            y = pair.xz;
            color += pair.yw * 0.5f;
        } else if (p.mode == 3) {
            y = float2(input.read(xy).x, input.read(xy + uint2(1, 0)).x) * (65535.0f / 65280.0f);
        } else {
            const float3 first = unpack_444(input.read(xy), p.mode);
            const float3 second = unpack_444(input.read(xy + uint2(1, 0)), p.mode);
            y = float2(first.x, second.x);
            color += (first.yz + second.yz) * 0.25f;
        }
        luma.write(float4(y.x, 0, 0, 1), dst + uint2(0, row));
        luma.write(float4(y.y, 0, 0, 1), dst + uint2(1, row));
    }
    if (p.mode == 3) color = uv.read(src / 2).xy * (65535.0f / 65280.0f);
    if (p.tenBit) color = round(color * (65535.0f / 64.0f)) * (64.0f / 65535.0f);
    chroma.write(float4(color, 0, 1), dst / 2);
}
)MSL";

constexpr auto rgbProcessorSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Parameters {
    float4 sourceRect;
    float4 destinationRect;
    float4 background;
    uint conversion;
    uint tenBit;
    uint slice;
    uint pad;
};

vertex float4 video_rgb_vertex(uint vertexId [[vertex_id]])
{
    return float4(vertexId == 1 ? 3.0f : -1.0f, vertexId == 2 ? -3.0f : 1.0f, 0.0f, 1.0f);
}

float3 pq_eotf(float3 value)
{
    const float3 p = pow(saturate(value), float3(32.0f / 2523.0f));
    return pow(max(p - (3424.0f / 4096.0f), 0.0f) /
        (2413.0f / 128.0f - (2392.0f / 128.0f) * p), float3(16384.0f / 2610.0f));
}

float4 video_rgb(float y, float2 uv, constant Parameters &p)
{
    const bool pq = p.conversion >= 3;
    const bool limited = p.conversion != 2;
    const float scale = p.tenBit ? 65535.0f / 64.0f : 255.0f;
    const float depthScale = p.tenBit ? 4.0f : 1.0f;
    const float neutral = 128.0f * depthScale;
    const float high = p.tenBit ? 1023.0f : 255.0f;
    y = (y * scale - (limited ? 16.0f * depthScale : 0.0f)) / (limited ? 219.0f * depthScale : high);
    uv = (uv * scale - neutral) / (limited ? 224.0f * depthScale : high);
    const float kr = pq ? 0.2627f : 0.2126f;
    const float kb = pq ? 0.0593f : 0.0722f;
    const float r = y + 2.0f * (1.0f - kr) * uv.y;
    const float b = y + 2.0f * (1.0f - kb) * uv.x;
    float3 rgb = float3(r, (y - kr * r - kb * b) / (1.0f - kr - kb), b);
    if (p.conversion >= 5) {
        const float3 linear = 125.0f * pq_eotf(rgb);
        rgb = float3x3(float3(1.660491f, -0.124550f, -0.018151f),
            float3(-0.587641f, 1.132900f, -0.100579f), float3(-0.072850f, -0.008349f, 1.118730f)) * linear;
    } else if (!pq) {
        const float3 gamma = saturate(rgb);
        const float3 linear = select(pow((gamma + 0.099f) / 1.099f, float3(1.0f / 0.45f)), gamma / 4.5f, gamma < 0.081f);
        rgb = select(1.055f * pow(linear, float3(1.0f / 2.4f)) - 0.055f, 12.92f * linear, linear <= 0.0031308f);
    }
    return float4(rgb, p.background.a);
}

float2 source_pos(float2 position, constant Parameters &p)
{
    const float2 t = (position - p.destinationRect.xy) / (p.destinationRect.zw - p.destinationRect.xy);
    return clamp(mix(p.sourceRect.xy, p.sourceRect.zw, t), p.sourceRect.xy + 0.5f, p.sourceRect.zw - 0.5f);
}

float2 chroma_pos(float2 position, constant Parameters &p)
{
    return position + float2(0.5f, (p.conversion == 4 || p.conversion == 6) ? 0.5f : 0.0f);
}

fragment float4 video_rgb_2d(float4 pos [[position]], texture2d<float> planeY [[texture(0)]],
    texture2d<float> planeUV [[texture(1)]], constant Parameters &p [[buffer(0)]], device const ulong *predicate [[buffer(1)]])
{
    if (!predicate[0]) discard_fragment();
    if (any(pos.xy < p.destinationRect.xy) || any(pos.xy >= p.destinationRect.zw)) return p.background;
    constexpr sampler sampleFilter(coord::normalized, address::clamp_to_edge, filter::linear);
    const float2 dimensions = float2(planeY.get_width(), planeY.get_height());
    const float2 xy = source_pos(pos.xy, p);
    return video_rgb(planeY.sample(sampleFilter, xy / dimensions).x,
        planeUV.sample(sampleFilter, chroma_pos(xy, p) / dimensions).xy, p);
}

fragment float4 video_rgb_array(float4 pos [[position]], texture2d_array<float> planeY [[texture(0)]],
    texture2d_array<float> planeUV [[texture(1)]], constant Parameters &p [[buffer(0)]], device const ulong *predicate [[buffer(1)]])
{
    if (!predicate[0]) discard_fragment();
    if (any(pos.xy < p.destinationRect.xy) || any(pos.xy >= p.destinationRect.zw)) return p.background;
    constexpr sampler sampleFilter(coord::normalized, address::clamp_to_edge, filter::linear);
    const float2 dimensions = float2(planeY.get_width(), planeY.get_height());
    const float2 xy = source_pos(pos.xy, p);
    return video_rgb(planeY.sample(sampleFilter, xy / dimensions, p.slice).x,
        planeUV.sample(sampleFilter, chroma_pos(xy, p) / dimensions, p.slice).xy, p);
}
)MSL";

template<class T> struct CFHandle {
    T value = nullptr;
    ~CFHandle() { if (value) CFRelease(value); }
    CFHandle() = default;
    CFHandle(const CFHandle &) = delete;
    CFHandle &operator=(const CFHandle &) = delete;
};

std::size_t encoderImage(VTCompressionSessionRef session, CFHandle<CVPixelBufferRef> &image)
{
    const auto pool = VTCompressionSessionGetPixelBufferPool(session);
    if (!pool || CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &image.value) != kCVReturnSuccess)
        return 0;
    const auto surface = CVPixelBufferGetIOSurface(image.value);
    return surface ? IOSurfaceGetAllocSize(surface) : CVPixelBufferGetDataSize(image.value);
}

OSType pixelFormat(std::uint32_t format)
{
    if (format == DXGI_FORMAT_NV12) return kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    if (format == VideoNV12Full) return kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    if (format == DXGI_FORMAT_P010) return kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    if (format == DXGI_FORMAT_YUY2) return kCVPixelFormatType_422YpCbCr8BiPlanarVideoRange;
    if (format == VideoP210 || format == DXGI_FORMAT_Y210) return kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange;
    if (format == DXGI_FORMAT_AYUV) return kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange;
    if (format == VideoP410 || format == DXGI_FORMAT_Y410) return kCVPixelFormatType_444YpCbCr10BiPlanarVideoRange;
    if (format == DXGI_FORMAT_Y416) return kCVPixelFormatType_4444AYpCbCr16;
    return 0;
}

unsigned hevcChroma(std::uint32_t format)
{
    return format == VideoP210 ? 2u : hevcSurfaceChroma(format);
}

CFTypeRef codecAtom(CMVideoCodecType codec)
{
    if (codec == kCMVideoCodecType_H264) return CFSTR("avcC");
    if (codec == kCMVideoCodecType_HEVC) return CFSTR("hvcC");
    if (codec == kCMVideoCodecType_VP9) return CFSTR("vpcC");
    if (codec == kCMVideoCodecType_AV1) return CFSTR("av1C");
    return nullptr;
}

bool startCodeCodec(CMVideoCodecType codec)
{
    return codec == kCMVideoCodecType_H264 || codec == kCMVideoCodecType_HEVC;
}

bool vp9Profile(const VideoCodecDescription &desc)
{
    return desc.codec == kCMVideoCodecType_VP9 && desc.direction == VideoDirection::Decode &&
        (desc.format == DXGI_FORMAT_NV12 || desc.format == DXGI_FORMAT_P010);
}

bool av1Profile(const VideoCodecDescription &desc)
{
    return desc.codec == kCMVideoCodecType_AV1 && desc.direction == VideoDirection::Decode &&
        (desc.format == DXGI_FORMAT_NV12 || desc.format == DXGI_FORMAT_P010);
}

class Av1Bits {
public:
    Av1Bits(const std::uint8_t *data, std::size_t size) : data_(data), size_(size) {}
    std::uint32_t read(unsigned count)
    {
        std::uint32_t value = 0;
        for (; count; --count, ++position_) {
            if (position_ / 8 >= size_) { valid_ = false; return 0; }
            value = (value << 1) | ((data_[position_ / 8] >> (7 - position_ % 8)) & 1u);
        }
        return value;
    }
    void skipUvlc()
    {
        unsigned zeros = 0;
        while (valid_ && !read(1)) ++zeros;
        if (zeros < 32) read(zeros);
    }
    bool trailing()
    {
        if (!read(1)) return false;
        while (valid_ && position_ / 8 < size_)
            if (read(1)) return false;
        return valid_;
    }
    bool valid() const { return valid_; }
private:
    const std::uint8_t *data_;
    std::size_t size_, position_ = 0;
    bool valid_ = true;
};

struct Av1Sequence {
    std::array<std::uint8_t, 4> record{};
    bool reduced = false;
};

bool parseAv1Sequence(const VideoCodecDescription &desc, const std::uint8_t *data, std::size_t bytes,
    Av1Sequence &sequence)
{
    if (!data || !bytes || bytes > 65536) return false;
    Av1Bits bits(data, bytes);
    const auto profile = bits.read(3);
    const bool still = bits.read(1), reduced = bits.read(1);
    if (profile != 0 || (reduced && !still)) return false;
    unsigned level = 0, tier = 0;
    if (reduced) level = bits.read(5);
    else {
        unsigned bufferDelayBits = 0;
        if (bits.read(1)) {
            if (!bits.read(32) || !bits.read(32)) return false;
            if (bits.read(1)) bits.skipUvlc();
            if (bits.read(1)) {
                bufferDelayBits = bits.read(5) + 1;
                if (!bits.read(32)) return false;
                bits.read(10);
            }
        }
        const bool initialDelay = bits.read(1);
        const auto operatingPoints = bits.read(5) + 1;
        for (unsigned i = 0; i != operatingPoints; ++i) {
            bits.read(12);
            const auto pointLevel = bits.read(5);
            const auto pointTier = pointLevel > 7 ? bits.read(1) : 0;
            if (!i) { level = pointLevel; tier = pointTier; }
            if (bufferDelayBits && bits.read(1)) {
                bits.read(bufferDelayBits);
                bits.read(bufferDelayBits);
                bits.read(1);
            }
            if (initialDelay && bits.read(1)) bits.read(4);
        }
    }
    const unsigned widthBits = bits.read(4) + 1, heightBits = bits.read(4) + 1;
    const unsigned width = bits.read(widthBits) + 1, height = bits.read(heightBits) + 1;
    if (!bits.valid() || width > desc.width || height > desc.height) return false;
    if (!reduced && bits.read(1)) {
        const auto delta = bits.read(4) + 2, additional = bits.read(3) + 1;
        if (delta + additional > 16) return false;
    }
    bits.read(3);
    if (!reduced) {
        bits.read(4);
        const bool orderHint = bits.read(1);
        if (orderHint) bits.read(2);
        const bool screenContent = bits.read(1) || bits.read(1);
        if (screenContent && !bits.read(1)) bits.read(1);
        if (orderHint) bits.read(3);
    }
    bits.read(3);
    const bool ten = bits.read(1), monochrome = bits.read(1);
    if (ten != (desc.format == DXGI_FORMAT_P010)) return false;
    unsigned primaries = 2, transfer = 2, matrix = 2;
    if (bits.read(1)) {
        primaries = bits.read(8);
        transfer = bits.read(8);
        matrix = bits.read(8);
    }
    if (!monochrome && primaries == 1 && transfer == 13 && matrix == 0) return false;
    bits.read(1);
    const unsigned chromaPosition = monochrome ? 0 : bits.read(2);
    if (chromaPosition == 3) return false;
    if (!monochrome) bits.read(1);
    bits.read(1);
    if (!bits.trailing()) return false;
    sequence.record = {0x81, static_cast<std::uint8_t>(level),
        static_cast<std::uint8_t>((tier << 7) | (ten ? 0x40 : 0) | (monochrome ? 0x10 : 0) | 0x0c | chromaPosition), 0};
    sequence.reduced = reduced;
    return true;
}

template<class F> bool av1Obus(const std::uint8_t *data, std::size_t bytes, bool configuration, F &&accept)
{
    if (!data || !bytes) return false;
    std::size_t offset = 0;
    while (offset < bytes) {
        const auto start = offset;
        const auto header = data[offset++];
        if (header & 0x81u) return false;
        const unsigned type = (header >> 3) & 15u;
        if (header & 4u) {
            if (offset == bytes || (data[offset++] & 7u)) return false;
        }
        std::uint64_t length = bytes - offset;
        if (header & 2u) {
            length = 0;
            for (unsigned i = 0;; ++i) {
                if (i == 8 || offset == bytes) return false;
                const auto value = data[offset++];
                length |= std::uint64_t(value & 127u) << (7 * i);
                if (!(value & 128u)) break;
            }
        } else if (configuration) return false;
        if (length > bytes - offset) return false;
        const auto size = static_cast<std::size_t>(length);
        if (!accept(type, data + offset, size, data + start, offset - start + size, bool(header & 2u))) return false;
        offset += size;
    }
    return true;
}

bool av1RecordMatches(const VideoCodecDescription &desc, const std::uint8_t *data, std::size_t bytes)
{
    if (!data || bytes < 4 || data[0] != 0x81 || (data[1] & 0xe0u) ||
        (data[2] & 0x2cu) != 0x0cu || (data[2] & 3u) == 3 ||
        bool(data[2] & 0x40u) != (desc.format == DXGI_FORMAT_P010) ||
        (data[3] & 0xe0u) || (!(data[3] & 0x10u) && (data[3] & 15u))) return false;
    if (bytes == 4) return true;
    bool sequenceFound = false;
    return av1Obus(data + 4, bytes - 4, true, [&](unsigned type, const std::uint8_t *payload, std::size_t size,
        const std::uint8_t *, std::size_t, bool) {
        if (type == 5) return true;
        if (type != 1 || sequenceFound) return false;
        Av1Sequence sequence{};
        sequenceFound = true;
        return parseAv1Sequence(desc, payload, size, sequence) &&
            std::equal(sequence.record.begin(), sequence.record.begin() + 3, data);
    });
}

bool av1ExtractConfiguration(const VideoCodecDescription &desc, const std::uint8_t *data, std::size_t bytes,
    std::vector<std::uint8_t> &configuration, bool configurationOnly, bool &randomAccess)
{
    Av1Sequence sequence{};
    bool frame = false, found = false;
    randomAccess = false;
    configuration.clear();
    const bool valid = av1Obus(data, bytes, configurationOnly, [&](unsigned type, const std::uint8_t *payload,
        std::size_t size, const std::uint8_t *obu, std::size_t obuBytes, bool sized) {
        if (type == 1) {
            if (frame || !sized || obuBytes > 65532 || !parseAv1Sequence(desc, payload, size, sequence)) return false;
            std::vector<std::uint8_t> record(sequence.record.begin(), sequence.record.end());
            record.insert(record.end(), obu, obu + obuBytes);
            if (found && configuration != record) return false;
            configuration = std::move(record);
            found = true;
        } else if (type == 3 || type == 6) {
            if (configurationOnly || !size) return false;
            if (!frame && found) {
                Av1Bits bits(payload, size);
                if (sequence.reduced) randomAccess = true;
                else if (!bits.read(1)) {
                    const auto frameType = bits.read(2);
                    randomAccess = frameType == 0 && bits.read(1);
                }
                if (!bits.valid()) return false;
            }
            frame = true;
        } else if (configurationOnly && type != 5) return false;
        return true;
    });
    return valid && (configurationOnly ? found : frame);
}

bool av1NormalizeConfiguration(const VideoCodecDescription &desc, const void *config, std::size_t bytes,
    std::vector<std::uint8_t> &normalized)
{
    if (!config || !bytes || bytes > 65536) return false;
    const auto *data = static_cast<const std::uint8_t *>(config);
    std::vector<std::uint8_t> snapshot(data, data + bytes);
    if (snapshot.front() == 0x81) {
        normalized = std::move(snapshot);
        return av1RecordMatches(desc, normalized.data(), normalized.size());
    }
    bool randomAccess = false;
    if (bytes > 65532 || !av1ExtractConfiguration(desc, snapshot.data(), snapshot.size(), normalized, true, randomAccess)) return false;
    normalized.resize(4);
    normalized.insert(normalized.end(), snapshot.begin(), snapshot.end());
    return av1RecordMatches(desc, normalized.data(), normalized.size());
}

std::pair<const std::uint8_t *, std::size_t> av1ConfigurationSequence(const std::vector<std::uint8_t> &configuration)
{
    std::pair<const std::uint8_t *, std::size_t> sequence{};
    if (configuration.size() > 4)
        av1Obus(configuration.data() + 4, configuration.size() - 4, true,
            [&](unsigned type, const std::uint8_t *payload, std::size_t size, const std::uint8_t *, std::size_t, bool) {
                if (type == 1) sequence = {payload, size};
                return true;
            });
    return sequence;
}

bool hardwareDecoder(CMVideoCodecType codec)
{
    if (codec == kCMVideoCodecType_VP9) {
        static std::once_flag registered;
        std::call_once(registered, [] { VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9); });
    }
    return VTIsHardwareDecodeSupported(codec);
}

struct Vp9Header {
    std::uint8_t flags = 0, refresh = 0;
    bool key = false, showExisting = false;
};

bool parseVp9Header(const VideoCodecDescription &desc, const std::uint8_t *data, std::size_t bytes, Vp9Header &header)
{
    header = {};
    std::size_t bit = 0;
    bool valid = true;
    const auto read = [&](unsigned count) {
        unsigned value = 0;
        for (; count; --count, ++bit) {
            if (bit / 8 >= bytes) { valid = false; return 0u; }
            value = value * 2 + ((data[bit / 8] >> (7 - bit % 8)) & 1u);
        }
        return value;
    };
    if (read(2) != 2) return false;
    const auto low = read(1);
    const auto profile = low + 2 * read(1);
    if (profile != (desc.format == DXGI_FORMAT_P010 ? 2u : 0u)) return false;
    if (read(1)) {
        header.showExisting = true;
        read(3);
        return valid;
    }
    const bool inter = read(1) != 0, show = read(1) != 0, resilient = read(1) != 0;
    const bool intra = inter && !show && read(1);
    if (inter && !resilient) read(2);
    header.flags = (inter ? DxvaVp9Inter : 0) | (show ? DxvaVp9ShowFrame : 0) | (intra ? DxvaVp9IntraOnly : 0);
    if (!inter || intra) {
        if (read(24) != 0x498342) return false;
        if (profile && read(1)) return false;
        if (profile || !inter) {
            if (read(3) == 7 || read(1)) return false;
        }
    }
    header.refresh = inter ? static_cast<std::uint8_t>(read(8)) : 0xff;
    header.key = !inter;
    return valid && bit / 8 < bytes;
}

bool vp9SampleMatches(const VideoCodecDescription &desc, const std::uint8_t *data, std::size_t bytes)
{
    if (!bytes) return false;
    const auto marker = data[bytes - 1];
    const unsigned count = (marker & 7) + 1, lengthBytes = ((marker >> 3) & 3) + 1;
    const unsigned indexBytes = 2 + count * lengthBytes;
    Vp9Header header{};
    if ((marker & 0xe0) != 0xc0 || bytes <= indexBytes || data[bytes - indexBytes] != marker)
        return parseVp9Header(desc, data, bytes, header);
    const auto payloadBytes = bytes - indexBytes;
    const auto *index = data + payloadBytes + 1;
    std::size_t offset = 0;
    for (unsigned i = 0; i != count; ++i) {
        std::uint32_t length = 0;
        for (unsigned j = 0; j != lengthBytes; ++j) length |= std::uint32_t(*index++) << (j * 8);
        if (!length || length > payloadBytes - offset || !parseVp9Header(desc, data + offset, length, header))
            return false;
        offset += length;
    }
    return offset == payloadBytes;
}

bool nativeVp9Sample(const VideoCodecDescription &desc, std::uint8_t flags, std::vector<std::uint8_t> &sample,
    std::uint8_t &refresh, bool &key)
{
    Vp9Header header{};
    if (!parseVp9Header(desc, sample.data(), sample.size(), header) || header.showExisting || flags != header.flags)
        return false;
    refresh = header.refresh;
    key = header.key;
    if (!(flags & DxvaVp9ShowFrame)) {
        if (!refresh || sample.size() > 64u * 1024 * 1024 - 11) return false;
        unsigned slot = 0;
        while (!(refresh & (1u << slot))) ++slot;
        const auto bytes = static_cast<std::uint32_t>(sample.size());
        const auto display = static_cast<std::uint8_t>((desc.format == DXGI_FORMAT_P010 ? 0x98 : 0x88) | slot);
        sample.insert(sample.end(), {display, 0xd9, std::uint8_t(bytes), std::uint8_t(bytes >> 8),
            std::uint8_t(bytes >> 16), std::uint8_t(bytes >> 24), 1, 0, 0, 0, 0xd9});
    }
    return true;
}

template<class Accept> bool annexB(const std::uint8_t *data, std::size_t size, Accept accept)
{
    std::size_t begin = 0, zeros = 0;
    bool started = false;
    for (std::size_t i = 0; i != size; ++i) {
        const auto value = data[i];
        if (!value) {
            ++zeros;
            continue;
        }
        if (value == 1 && zeros >= 2) {
            const auto end = i - zeros;
            if (started ? end <= begin || !accept(data + begin, end - begin) : end != 0) return false;
            begin = i + 1;
            started = true;
        } else if (!started) return false;
        zeros = 0;
    }
    return started && size - zeros > begin && accept(data + begin, size - zeros - begin);
}

CFStringRef encoderProfile(const VideoCodecDescription &desc)
{
    if (desc.codec == kCMVideoCodecType_H264 && (desc.format == DXGI_FORMAT_NV12 ||
        (desc.direction == VideoDirection::Encode && desc.format == VideoNV12Full)))
        return kVTProfileLevel_H264_High_AutoLevel;
    if (desc.codec == kCMVideoCodecType_H264 && desc.format == DXGI_FORMAT_YUY2)
        return CFSTR("H264_High422_AutoLevel");
    if (desc.codec == kCMVideoCodecType_H264 && desc.format == DXGI_FORMAT_AYUV)
        return CFSTR("H264_High444Predictive_AutoLevel");
    if (desc.codec == kCMVideoCodecType_HEVC && (desc.format == DXGI_FORMAT_NV12 ||
        (desc.direction == VideoDirection::Encode && desc.format == VideoNV12Full)))
        return kVTProfileLevel_HEVC_Main_AutoLevel;
    if (desc.codec == kCMVideoCodecType_HEVC && desc.format == DXGI_FORMAT_P010)
        return kVTProfileLevel_HEVC_Main10_AutoLevel;
    if (desc.codec == kCMVideoCodecType_HEVC && (desc.format == VideoP210 || desc.format == DXGI_FORMAT_Y210))
        return kVTProfileLevel_HEVC_Main42210_AutoLevel;
    if (desc.codec == kCMVideoCodecType_HEVC && desc.format == DXGI_FORMAT_AYUV)
        return CFSTR("HEVC_Main444_AutoLevel");
    if (desc.codec == kCMVideoCodecType_HEVC && desc.format == DXGI_FORMAT_Y410)
        return CFSTR("HEVC_Main44410_AutoLevel");
    return nullptr;
}

unsigned proResChroma(CMVideoCodecType codec)
{
    switch (codec) {
    case kCMVideoCodecType_AppleProRes422HQ:
    case kCMVideoCodecType_AppleProRes422:
    case kCMVideoCodecType_AppleProRes422LT:
    case kCMVideoCodecType_AppleProRes422Proxy: return 2;
    case kCMVideoCodecType_AppleProRes4444:
    case kCMVideoCodecType_AppleProRes4444XQ: return 3;
    default: return 0;
    }
}

bool configMatches(const VideoCodecDescription &desc, const void *config, std::size_t bytes)
{
    if (desc.codec == kCMVideoCodecType_JPEG || proResChroma(desc.codec)) return bytes == 0;
    const auto *data = static_cast<const std::uint8_t *>(config);
    if (av1Profile(desc)) return av1RecordMatches(desc, data, bytes);
    if (vp9Profile(desc)) {
        if (!bytes) return true;
        const bool ten = desc.format == DXGI_FORMAT_P010;
        return data && bytes == 12 && data[0] == 1 && !data[1] && !data[2] && !data[3] &&
            data[4] == (ten ? 2 : 0) && (data[6] >> 4) == (ten ? 10 : 8) &&
            ((data[6] >> 1) & 7u) <= 1 && !(data[6] & 1u) && !data[10] && !data[11];
    }
    if (!data || !bytes || data[0] != 1) return false;
    if (desc.codec == kCMVideoCodecType_HEVC) {
        const unsigned depth = desc.format == VideoP210 ? 2u : hevcSurfaceDepth(desc.format);
        return bytes >= 23 && (data[16] & 3) == hevcChroma(desc.format) && (data[17] & 7) == depth && (data[18] & 7) == depth;
    }
    if (desc.codec != kCMVideoCodecType_H264 || bytes < 7 || !(data[5] & 31u)) return false;
    const unsigned chroma = hevcSurfaceChroma(desc.format), depth = hevcSurfaceDepth(desc.format);
    std::size_t offset = 6;
    for (unsigned index = 0; index < (data[5] & 31u); ++index) {
        if (bytes - offset < 2) return false;
        const auto length = (std::size_t(data[offset]) << 8) | data[offset + 1];
        offset += 2;
        AvcSequence sequence{};
        if (length > bytes - offset || !parseAvcSequence(data + offset, length, sequence) ||
            sequence.chroma != chroma || sequence.lumaDepth != depth || sequence.chromaDepth != depth) return false;
        offset += length;
    }
    return offset < bytes;
}

bool proResPacket(const VideoCodecDescription &desc, const std::uint8_t *packet, std::size_t bytes)
{
    const auto chroma = proResChroma(desc.codec);
    if (!chroma) return true;
    if (bytes < 28 || std::memcmp(packet + 4, "icpf", 4)) return false;
    const auto size = (std::uint32_t(packet[0]) << 24) | (std::uint32_t(packet[1]) << 16) |
        (std::uint32_t(packet[2]) << 8) | packet[3];
    const auto header = (unsigned(packet[8]) << 8) | packet[9];
    return size == bytes && header >= 20 && header <= bytes - 8 &&
        ((unsigned(packet[16]) << 8) | packet[17]) == desc.width && ((unsigned(packet[18]) << 8) | packet[19]) == desc.height &&
        (packet[20] >> 6) == chroma && (packet[25] & 15) <= (chroma == 3 ? 2 : 0);
}

bool jpegPacket(const VideoCodecDescription &desc, const std::uint8_t *packet, std::size_t bytes)
{
    if (bytes < 4 || packet[0] != 0xff || packet[1] != 0xd8) return false;
    for (std::size_t i = 2; i < bytes;) {
        if (packet[i++] != 0xff) return false;
        while (i < bytes && packet[i] == 0xff) ++i;
        if (bytes - i < 3) return false;
        const auto marker = packet[i++];
        const auto length = (std::size_t(packet[i]) << 8) | packet[i + 1];
        if (length < 2 || length > bytes - i || marker == 0xda || marker == 0xd9) return false;
        if (marker == 0xc0) {
            return length == 17 && packet[i + 2] == 8 &&
                ((std::uint32_t(packet[i + 3]) << 8) | packet[i + 4]) == desc.height &&
                ((std::uint32_t(packet[i + 5]) << 8) | packet[i + 6]) == desc.width &&
                packet[i + 7] == 3 && packet[i + 8] == 1 && packet[i + 9] == 0x22 &&
                packet[i + 11] == 2 && packet[i + 12] == 0x11 && packet[i + 14] == 3 && packet[i + 15] == 0x11;
        }
        i += length;
    }
    return false;
}

bool codedFrameMatches(const VideoCodecDescription &desc, const void *packet, std::size_t bytes)
{
    const auto *data = static_cast<const std::uint8_t *>(packet);
    return desc.codec == kCMVideoCodecType_JPEG ? jpegPacket(desc, data, bytes) : proResPacket(desc, data, bytes);
}

bool hardware(VTSessionRef session, CFStringRef key)
{
    CFHandle<CFTypeRef> value;
    return VTSessionCopyProperty(session, key, kCFAllocatorDefault, &value.value) == noErr &&
        value.value && CFEqual(value.value, kCFBooleanTrue);
}

bool hardwareEncoder(CMVideoCodecType codec)
{
    CFHandle<CFArrayRef> encoders;
    if (VTCopyVideoEncoderList(nullptr, &encoders.value) != noErr || !encoders.value) return false;
    for (CFIndex i = 0; i != CFArrayGetCount(encoders.value); ++i) {
        auto entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(encoders.value, i));
        auto type = static_cast<CFNumberRef>(CFDictionaryGetValue(entry, kVTVideoEncoderList_CodecType));
        auto accelerated = CFDictionaryGetValue(entry, kVTVideoEncoderList_IsHardwareAccelerated);
        SInt32 fourcc = 0;
        if (type && accelerated && CFEqual(accelerated, kCFBooleanTrue) &&
            CFNumberGetValue(type, kCFNumberSInt32Type, &fourcc) && static_cast<CMVideoCodecType>(fourcc) == codec)
            return true;
    }
    return false;
}

void finish(const std::shared_ptr<VideoCodecResult> &result, std::uint32_t status, OSStatus native = noErr)
{
    result->status = status;
    result->nativeStatus = native;
    result->done.store(true, std::memory_order_release);
    if (result->completed) result->completed(status, native);
}

CFDataRef formatConfiguration(CMFormatDescriptionRef format, CFTypeRef atom)
{
    if (!format || !atom) return nullptr;
    auto data = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!data || CFGetTypeID(data) != CFDictionaryGetTypeID()) return nullptr;
    auto value = CFDictionaryGetValue(static_cast<CFDictionaryRef>(data), atom);
    return value && CFGetTypeID(value) == CFDataGetTypeID() ? static_cast<CFDataRef>(value) : nullptr;
}

bool copyAnnexB(CMSampleBufferRef sample, const VideoCodecDescription &description,
    std::uint32_t aspectWidth, std::uint32_t aspectHeight, bool key, std::byte *destination,
    std::size_t capacity, std::size_t &bytes, const EncodeFrameCommand *frame)
{
    const bool hevc = description.codec == kCMVideoCodecType_HEVC;
    auto format = CMSampleBufferGetFormatDescription(sample);
    auto data = CMSampleBufferGetDataBuffer(sample);
    if (!format || !data) return false;
    const auto parameterSet = hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex :
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex;
    std::size_t count = 0;
    int lengthSize = 0;
    const std::uint8_t *unit = nullptr;
    std::size_t length = 0;
    if (parameterSet(format, 0, &unit, &length, &count, &lengthSize) != noErr ||
        !count || lengthSize < 1 || lengthSize > 4) return false;
    bytes = 0;
    constexpr std::uint8_t start[]{0, 0, 0, 1};
    const auto append = [&](std::size_t size) {
        if (!size || sizeof(start) > capacity - bytes || size > capacity - bytes - sizeof(start)) return false;
        std::memcpy(destination + bytes, start, sizeof(start));
        bytes += sizeof(start);
        return true;
    };
    const auto size = CMBlockBufferGetDataLength(data);
    const auto prefix = static_cast<std::size_t>(lengthSize);
    const auto nalLength = [&](std::size_t &offset, std::size_t &nalBytes) {
        std::uint8_t value[4]{};
        if (prefix > size - offset || CMBlockBufferCopyDataBytes(data, offset, prefix, value) != noErr) return false;
        nalBytes = 0;
        for (std::size_t i = 0; i < prefix; ++i) nalBytes = (nalBytes << 8) | value[i];
        offset += prefix;
        return nalBytes && nalBytes <= size - offset;
    };
    std::size_t offset = 0;
    if (frame) {
        if (hevc || key != bool(frame->keyFrame) || count != 2) return false;
        const std::uint8_t *pps = nullptr;
        std::size_t ppsSize = 0;
        if (parameterSet(format, 1, &pps, &ppsSize, nullptr, nullptr) != noErr) return false;
        NativeEncodeMetadata metadata{};
        std::vector<std::uint8_t> slice, rewritten;
        while (offset < size) {
            std::size_t nalBytes = 0;
            std::uint8_t header = 0;
            if (!nalLength(offset, nalBytes) || CMBlockBufferCopyDataBytes(data, offset, 1, &header) != noErr)
                return false;
            const auto type = header & 31u;
            if (type >= 1 && type <= 5) {
                if (!rewritten.empty() || nalBytes > 64u * 1024 * 1024) return false;
                slice.resize(nalBytes);
                if (CMBlockBufferCopyDataBytes(data, offset, nalBytes, slice.data()) != noErr ||
                    !encodeAvcSlice(*frame, unit, length, pps, ppsSize, slice.data(), nalBytes,
                        rewritten, metadata.headerBits, metadata.averageQp)) return false;
            }
            offset += nalBytes;
        }
        if (rewritten.empty() || rewritten.size() > capacity) return false;
        bytes = rewritten.size();
        metadata.bytes = metadata.sliceBytes = bytes;
        metadata.subregions = 1;
        if (key) metadata.intraUnits = ((description.width + 15) / 16) * ((description.height + 15) / 16);
        std::memcpy(destination, rewritten.data(), bytes);
        std::memcpy(destination - sizeof(metadata), &metadata, sizeof(metadata));
        return true;
    }
    if (!hevc) {
        std::size_t first = 0, firstBytes = 0;
        std::uint8_t header = 0;
        if (!nalLength(first, firstBytes) || CMBlockBufferCopyDataBytes(data, first, 1, &header) != noErr) return false;
        if ((header & 31u) == 9u) {
            if (!append(firstBytes) || CMBlockBufferCopyDataBytes(data, first, firstBytes, destination + bytes) != noErr) return false;
            bytes += firstBytes;
            offset = first + firstBytes;
        } else {
            constexpr std::uint8_t delimiter[]{0x09, 0xf0};
            if (!append(sizeof(delimiter))) return false;
            std::memcpy(destination + bytes, delimiter, sizeof(delimiter));
            bytes += sizeof(delimiter);
        }
    }
    if (key) {
        std::vector<std::uint8_t> sequence;
        for (std::size_t i = 0; i < count; ++i) {
            if (parameterSet(format, i, &unit, &length, nullptr, nullptr) != noErr || !unit || !length) return false;
            if (!hevc && (unit[0] & 31u) == 7u) {
                if (!avcOrderedSequence(unit, length, description, aspectWidth, aspectHeight, sequence)) return false;
                unit = sequence.data();
                length = sequence.size();
            }
            if (!append(length)) return false;
            std::memcpy(destination + bytes, unit, length);
            bytes += length;
        }
    }
    while (offset < size) {
        if (!nalLength(offset, length) || !append(length) ||
            CMBlockBufferCopyDataBytes(data, offset, length, destination + bytes) != noErr) return false;
        bytes += length;
        offset += length;
    }
    return size != 0;
}

OSStatus annexBConfiguration(const VideoCodecDescription &desc, const void *data, std::size_t bytes,
    CMVideoFormatDescriptionRef *format)
{
    const bool hevc = desc.codec == kCMVideoCodecType_HEVC;
    std::array<const std::uint8_t *, 32> units{};
    std::array<std::size_t, 32> lengths{};
    unsigned count = 0, kinds = 0;
    const auto extract = [&](const std::uint8_t *unit, std::size_t length) {
        if (length < (hevc ? 2u : 1u) || (unit[0] & 128)) return false;
        const unsigned type = hevc ? (unit[0] >> 1) & 63u : unit[0] & 31u;
        const unsigned first = hevc ? 32 : 7, last = hevc ? 34 : 8;
        if (type < first || type > last) return true;
        if (count == units.size()) return false;
        units[count] = unit;
        lengths[count++] = length;
        kinds |= 1u << (type - first);
        return true;
    };
    if (!data || !bytes || !annexB(static_cast<const std::uint8_t *>(data), bytes, extract) ||
        kinds != (hevc ? 7u : 3u)) return kVTParameterErr;
    const auto status = hevc ?
        CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, count, units.data(),
            lengths.data(), 4, nullptr, format) :
        CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, count, units.data(),
            lengths.data(), 4, format);
    if (status != noErr) return status;
    const auto dims = CMVideoFormatDescriptionGetDimensions(*format);
    const auto atom = formatConfiguration(*format, codecAtom(desc.codec));
    if (dims.width != static_cast<std::int32_t>(desc.width) || dims.height != static_cast<std::int32_t>(desc.height) ||
        !atom || !configMatches(desc, CFDataGetBytePtr(atom), static_cast<std::size_t>(CFDataGetLength(atom))))
        return kVTVideoDecoderUnsupportedDataFormatErr;
    return noErr;
}

OSStatus sampleFormat(const VideoCodecDescription &desc, const void *config, std::size_t bytes,
    CMVideoFormatDescriptionRef *format)
{
    if (bytes > 65536 || (bytes && !config)) return kVTParameterErr;
    if (startCodeCodec(desc.codec) && bytes && !*static_cast<const std::uint8_t *>(config))
        return annexBConfiguration(desc, config, bytes, format);
    if (!configMatches(desc, config, bytes)) return kVTVideoDecoderUnsupportedDataFormatErr;
    NSDictionary *extensions = nil;
    if (vp9Profile(desc)) {
        const bool ten = desc.format == DXGI_FORMAT_P010;
        const std::array<std::uint8_t, 12> defaults{1, 0, 0, 0, std::uint8_t(ten ? 2 : 0), 51,
            std::uint8_t(((ten ? 10 : 8) << 4) | 2), 2, 2, 2, 0, 0};
        extensions = @{
            (__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms:
                @{@"vpcC": [NSData dataWithBytes:bytes ? config : defaults.data() length:bytes ? bytes : defaults.size()]},
            (__bridge NSString *)kCMFormatDescriptionExtension_Depth: @24,
            @"BitsPerComponent": @(ten ? 10 : 8),
        };
    } else if (av1Profile(desc)) {
        extensions = @{
            (__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms:
                @{@"av1C": [NSData dataWithBytes:config length:bytes]},
            (__bridge NSString *)kCMFormatDescriptionExtension_Depth: @24,
            @"BitsPerComponent": @(desc.format == DXGI_FORMAT_P010 ? 10 : 8),
        };
    } else if (bytes) {
        extensions = [NSDictionary dictionaryWithObject:
            @{(__bridge NSString *)codecAtom(desc.codec): [NSData dataWithBytes:config length:bytes]}
            forKey:(__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms];
    }
    return CMVideoFormatDescriptionCreate(kCFAllocatorDefault, desc.codec, desc.width, desc.height,
        (__bridge CFDictionaryRef)extensions, format);
}

bool hevcReorderDepth(CMVideoFormatDescriptionRef format, unsigned expectedChroma, unsigned &depth)
{
    std::size_t count = 1;
    bool found = false;
    depth = 0;
    for (std::size_t index = 0; index < count; ++index) {
        const std::uint8_t *nal = nullptr;
        std::size_t size = 0;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, index, &nal, &size, &count, nullptr) != noErr ||
            !nal || size < 3 || count > 64) return false;
        if (((nal[0] >> 1) & 63) != 33) continue;
        if ((nal[0] & 0x81) || (nal[1] & 0xf8) || !(nal[1] & 7)) return false;
        RbspReader bits(nal + 2, size - 2);
        bits.bits(4);
        const auto subLayers = bits.bits(3);
        if (subLayers > 6) return false;
        bits.bits(1);
        bits.bits(96);
        std::array<unsigned, 6> layerFlags{};
        for (unsigned i = 0; i < subLayers; ++i) layerFlags[i] = bits.bits(2);
        if (subLayers) bits.bits(2 * (8 - subLayers));
        for (unsigned i = 0; i < subLayers; ++i) {
            if (layerFlags[i] & 2) bits.bits(88);
            if (layerFlags[i] & 1) bits.bits(8);
        }
        if (bits.ue() > 15) return false;
        const auto chroma = bits.ue();
        if (chroma != expectedChroma || (chroma == 3 && bits.bits(1)) || !bits.ue() || !bits.ue()) return false;
        if (bits.bits(1)) for (unsigned i = 0; i != 4; ++i) bits.ue();
        if (bits.ue() > 2 || bits.ue() > 2 || bits.ue() > 12) return false;
        const auto first = bits.bits(1) ? 0 : subLayers;
        for (unsigned i = first; i <= subLayers; ++i) {
            const auto buffer = bits.ue(), reorder = bits.ue();
            bits.ue();
            if (!bits.valid() || buffer > 15 || reorder > buffer) return false;
            depth = std::max(depth, reorder);
        }
        found = true;
    }
    return found;
}

bool avcReorderDepth(CMVideoFormatDescriptionRef format, unsigned &depth)
{
    std::size_t count = 1;
    bool found = false;
    depth = 0;
    for (std::size_t index = 0; index < count; ++index) {
        const std::uint8_t *nal = nullptr;
        std::size_t size = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, index, &nal, &size, &count, nullptr) != noErr ||
            !nal || !size || count > 64) return false;
        if ((nal[0] & 31u) != 7) continue;
        AvcSequence sequence{};
        if (!parseAvcSequence(nal, size, sequence)) return false;
        depth = std::max(depth, sequence.reorderDepth);
        found = true;
    }
    return found;
}

void fillTiming(VideoCodecResult &result, CMTime time, CMTime duration)
{
    result.time = CMTIME_IS_NUMERIC(time) ? CMTimeConvertScale(time, mediaTimescale, kCMTimeRoundingMethod_Default).value : 0;
    result.duration = CMTIME_IS_NUMERIC(duration) ? CMTimeConvertScale(duration, mediaTimescale, kCMTimeRoundingMethod_Default).value : 0;
}

OSType decoderPixelFormat(const VideoCodecDescription &desc, CMVideoFormatDescriptionRef format)
{
    const auto pixel = pixelFormat(desc.format);
    if (!startCodeCodec(desc.codec) || hevcSurfaceChroma(desc.format) == 1) return pixel;
    const auto key = kCMFormatDescriptionExtension_FullRangeVideo;
    auto range = CMFormatDescriptionGetExtension(format, key);
    CFHandle<CMVideoFormatDescriptionRef> parameterSets;
    if (!range) {
        std::array<const std::uint8_t *, 64> units{};
        std::array<std::size_t, 64> lengths{};
        std::size_t count = 0;
        int lengthSize = 0;
        const bool hevc = desc.codec == kCMVideoCodecType_HEVC;
        const auto parameterSet = hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex : CMVideoFormatDescriptionGetH264ParameterSetAtIndex;
        if (parameterSet(format, 0, &units[0], &lengths[0], &count, &lengthSize) != noErr ||
            !count || count > units.size()) return pixel;
        for (std::size_t i = 1; i < count; ++i)
            if (parameterSet(format, i, &units[i], &lengths[i], nullptr, nullptr) != noErr)
                return pixel;
        const auto status = hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, count, units.data(), lengths.data(),
            lengthSize, nullptr, &parameterSets.value) :
            CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, count, units.data(), lengths.data(),
                lengthSize, &parameterSets.value);
        if (status == noErr)
            range = CMFormatDescriptionGetExtension(parameterSets.value, key);
    }
    if (range != kCFBooleanTrue) return pixel;
    if (desc.format == DXGI_FORMAT_YUY2) return kCVPixelFormatType_422YpCbCr8BiPlanarFullRange;
    if (desc.format == DXGI_FORMAT_Y210) return kCVPixelFormatType_422YpCbCr10BiPlanarFullRange;
    if (desc.format == DXGI_FORMAT_AYUV) return kCVPixelFormatType_444YpCbCr8BiPlanarFullRange;
    return kCVPixelFormatType_444YpCbCr10BiPlanarFullRange;
}

NSDictionary *pixelAttributes(const VideoCodecDescription &desc, OSType pixel)
{
    return @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(pixel),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(desc.width),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(desc.height),
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey: @YES,
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
}
}

struct VideoCodec::Operands {
    const BufferResource buffer;
    NativeTextureStorage texture;
    const std::shared_ptr<void> chromaLease;
    const NativeMemoryLease chromaMemory;
    std::shared_ptr<const NativeVideoFrame> frame;
    Operands(const BufferResource &b, const NativeTextureStorage &t, const NativeTextureStorage *chroma,
        std::uint32_t format) : buffer(b), texture(t), chromaLease(chroma ? chroma->sliceLifetime : nullptr),
        chromaMemory(chroma ? chroma->memory : nullptr)
    {
        if (chroma) { texture.chroma = chroma->primary; texture.format = format; }
        [buffer.native retain]; texture.retain();
    }
    ~Operands() { texture.release(); [buffer.native release]; }
};

OSStatus VideoCodec::createDecoder(const VideoCodecDescription &desc, CMVideoFormatDescriptionRef format,
    VTDecompressionSessionRef *session, std::uint64_t decodeOptions)
{
    const auto hardwareKey = proResChroma(desc.codec) && desc.format != DXGI_FORMAT_Y416 ?
        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder :
        kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder;
    NSDictionary *spec = @{(__bridge NSString *)hardwareKey: @YES};
    auto status = VTDecompressionSessionCreate(kCFAllocatorDefault, format, (__bridge CFDictionaryRef)spec,
        (__bridge CFDictionaryRef)pixelAttributes(desc, decoderPixelFormat(desc, format)), nullptr, session);
    if (status == noErr && (decodeOptions & VideoDecodeRealtimeSpecified))
        status = VTSessionSetProperty(*session, kVTDecompressionPropertyKey_RealTime,
            decodeOptions & VideoDecodeRealtime ? kCFBooleanTrue : kCFBooleanFalse);
    if (status != noErr) return status;
    return hardware(*session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder) ?
        noErr : kVTVideoDecoderNotAvailableNowErr;
}

OSStatus VideoCodec::createEncoder(const VideoCodecDescription &desc, VTCompressionSessionRef *session,
    const VideoEncoderConfiguration &configuration, bool native)
{
    auto profile = encoderProfile(desc);
    constexpr auto optionMask = VideoEncoderQuality | VideoEncoderKeyInterval | VideoEncoderCabac | VideoEncoderSpeed | VideoEncoderBufferSize | VideoEncoderLowLatency | VideoEncoderMaxBitRate | VideoEncoderFixedQp | VideoEncoderMinQp | VideoEncoderMaxQp | VideoEncoderAspectRatio;
    if ((configuration.options & ~optionMask) || configuration.quality > 100 || configuration.cabac > 1 ||
        configuration.qualityVsSpeed > 100 || configuration.lowLatency > 1 ||
        (!(configuration.initialDelayPercent >= 0 && configuration.initialDelayPercent <= 100)) ||
        (configuration.initialDelayPercent != 90 && (!native || !(configuration.options & VideoEncoderBufferSize))) ||
        (configuration.predictedQp != UINT32_MAX && (!native || !(configuration.options & VideoEncoderFixedQp) ||
            configuration.predictedQp > 51)) ||
        configuration.rateControl > VideoRateControl::PeakConstrainedVbr || configuration.fixedQp > 51 ||
        configuration.minQp > configuration.maxQp || configuration.maxQp > 51 ||
        !configuration.aspectWidth || !configuration.aspectHeight ||
        configuration.aspectWidth > UINT16_MAX || configuration.aspectHeight > UINT16_MAX ||
        (!(configuration.options & VideoEncoderAspectRatio) && (configuration.aspectWidth != 1 || configuration.aspectHeight != 1)) ||
        (!(configuration.options & VideoEncoderMinQp) && configuration.minQp != 0) ||
        (!(configuration.options & VideoEncoderMaxQp) && configuration.maxQp != 51) ||
        ((configuration.options & (VideoEncoderMinQp | VideoEncoderMaxQp)) &&
            desc.codec != kCMVideoCodecType_H264 && desc.codec != kCMVideoCodecType_HEVC) ||
        ((configuration.options & VideoEncoderFixedQp) &&
            (configuration.fixedQp < configuration.minQp || configuration.fixedQp > configuration.maxQp)) ||
        (configuration.options & VideoEncoderMaxBitRate && !configuration.maxBitRate) ||
        (configuration.options & VideoEncoderBufferSize && !configuration.bufferBytes) ||
        (configuration.options & VideoEncoderCabac && desc.codec != kCMVideoCodecType_H264) ||
        ((configuration.avcProfile == VideoAvcProfile::Baseline || configuration.avcProfile == VideoAvcProfile::ConstrainedBaseline) && configuration.cabac))
        return kVTParameterErr;
    if (configuration.avcProfile != VideoAvcProfile::Default) {
        if (desc.codec != kCMVideoCodecType_H264 || (desc.format != DXGI_FORMAT_NV12 && desc.format != VideoNV12Full)) return kVTParameterErr;
        switch (configuration.avcProfile) {
        case VideoAvcProfile::Baseline: profile = kVTProfileLevel_H264_Baseline_AutoLevel; break;
        case VideoAvcProfile::Main: profile = kVTProfileLevel_H264_Main_AutoLevel; break;
        case VideoAvcProfile::High: profile = kVTProfileLevel_H264_High_AutoLevel; break;
        case VideoAvcProfile::ConstrainedBaseline: profile = kVTProfileLevel_H264_ConstrainedBaseline_AutoLevel; break;
        case VideoAvcProfile::ConstrainedHigh: profile = kVTProfileLevel_H264_ConstrainedHigh_AutoLevel; break;
        default: return kVTParameterErr;
        }
    }
    NSDictionary *spec = @{(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
    auto status = VTCompressionSessionCreate(kCFAllocatorDefault, desc.width, desc.height, desc.codec,
        (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)pixelAttributes(desc, pixelFormat(desc.format)),
        nullptr, nullptr, nullptr, session);
    if (status != noErr) return status;
    if (profile || configuration.customized()) {
        if (profile) {
            NSDictionary *properties = @{
            (__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel: (__bridge NSString *)profile,
            (__bridge NSString *)kVTCompressionPropertyKey_RealTime:
                @(!(configuration.options & VideoEncoderLowLatency) || configuration.lowLatency),
            (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering: @NO,
            (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate:
                @(static_cast<double>(desc.frameRateNumerator) / desc.frameRateDenominator),
        };
            status = VTSessionSetProperties(*session, (__bridge CFDictionaryRef)properties);
        }
        auto set = [&](CFStringRef key, CFTypeRef value) {
            if (status == noErr) status = VTSessionSetProperty(*session, key, value);
        };
        if (configuration.options & VideoEncoderAspectRatio) {
            NSDictionary *aspect = @{
                (__bridge NSString *)kCMFormatDescriptionKey_PixelAspectRatioHorizontalSpacing: @(configuration.aspectWidth),
                (__bridge NSString *)kCMFormatDescriptionKey_PixelAspectRatioVerticalSpacing: @(configuration.aspectHeight)
            };
            set(kVTCompressionPropertyKey_PixelAspectRatio, (__bridge CFDictionaryRef)aspect);
        }
        if (native) {
            if (@available(macOS 13.0, *)) {
                if (status == noErr) {
                    const auto count = VTSessionSetProperty(*session, kVTCompressionPropertyKey_ReferenceBufferCount,
                        (__bridge CFNumberRef)@1);
                    if (count != kVTPropertyNotSupportedErr) status = count;
                }
            }
            set(kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@(INT32_MAX));
        } else if (configuration.options & VideoEncoderKeyInterval && configuration.keyFrameInterval)
            set(kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@(std::min(configuration.keyFrameInterval, std::uint32_t(INT32_MAX))));
        if (configuration.options & VideoEncoderCabac)
            set(kVTCompressionPropertyKey_H264EntropyMode, configuration.cabac ? kVTH264EntropyMode_CABAC : kVTH264EntropyMode_CAVLC);
        if (configuration.options & VideoEncoderSpeed)
            set(kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, configuration.qualityVsSpeed < 50 ? kCFBooleanTrue : kCFBooleanFalse);
        if (configuration.options & VideoEncoderLowLatency) {
            if (!profile)
                set(kVTCompressionPropertyKey_RealTime, configuration.lowLatency ? kCFBooleanTrue : kCFBooleanFalse);
            if (configuration.lowLatency && status == noErr) {
                const auto delay = VTSessionSetProperty(*session, kVTCompressionPropertyKey_MaxFrameDelayCount, (__bridge CFNumberRef)@0);
                if (delay != kVTPropertyNotSupportedErr) status = delay;
            }
        }
        if (!(configuration.options & VideoEncoderFixedQp)) {
            if (configuration.options & VideoEncoderMinQp)
                set(kVTCompressionPropertyKey_MinAllowedFrameQP, (__bridge CFNumberRef)@(configuration.minQp));
            if (configuration.options & VideoEncoderMaxQp)
                set(kVTCompressionPropertyKey_MaxAllowedFrameQP, (__bridge CFNumberRef)@(configuration.maxQp));
        }
        if (configuration.options & VideoEncoderFixedQp) {
            if (configuration.rateControl != VideoRateControl::Quality && configuration.rateControl != VideoRateControl::Default)
                return kVTParameterErr;
            if (!hardware(*session, kVTCompressionPropertyKey_SupportsBaseFrameQP)) {
                if (configuration.predictedQp != UINT32_MAX) return kVTPropertyNotSupportedErr;
                if (desc.codec != kCMVideoCodecType_H264 && desc.codec != kCMVideoCodecType_HEVC) return kVTPropertyNotSupportedErr;
                set(kVTCompressionPropertyKey_MinAllowedFrameQP, (__bridge CFNumberRef)@(configuration.fixedQp));
                set(kVTCompressionPropertyKey_MaxAllowedFrameQP, (__bridge CFNumberRef)@(configuration.fixedQp));
            }
        } else if (configuration.rateControl == VideoRateControl::Quality ||
            (!profile && (configuration.options & VideoEncoderQuality))) {
            const double quality = configuration.options & VideoEncoderQuality ? configuration.quality / 100.0 : 0.5;
            const auto nativeQuality = desc.codec == kCMVideoCodecType_H264 ? quality * 0.75 : quality;
            set(kVTCompressionPropertyKey_Quality, (__bridge CFNumberRef)@(nativeQuality));
        } else if (desc.bitRate && (profile || configuration.rateControl != VideoRateControl::Default ||
            (configuration.options & (VideoEncoderBufferSize | VideoEncoderMaxBitRate)))) {
            const bool buffer = (configuration.options & VideoEncoderBufferSize) != 0;
            const bool constant = configuration.rateControl == VideoRateControl::ConstantBitRate;
            const bool peaks = configuration.rateControl == VideoRateControl::PeakConstrainedVbr;
            if (buffer || peaks) {
                if (@available(macOS 26.0, *)) {
                    const auto key = constant ? kVTCompressionPropertyKey_ConstantBitRate : kVTCompressionPropertyKey_VariableBitRate;
                    set(key, (__bridge CFNumberRef)@(desc.bitRate));
                    const auto peak = peaks && (configuration.options & VideoEncoderMaxBitRate) ? configuration.maxBitRate : desc.bitRate;
                    if (peaks) {
                        if (peak < desc.bitRate) return kVTParameterErr;
                        set(kVTCompressionPropertyKey_VBVMaxBitRate, (__bridge CFNumberRef)@(peak));
                    }
                    if (buffer) {
                        const double duration = double(configuration.bufferBytes) * 8 / peak;
                        set(kVTCompressionPropertyKey_VBVBufferDuration, (__bridge CFNumberRef)@(duration));
                        if (native)
                            set(kVTCompressionPropertyKey_VBVInitialDelayPercentage, (__bridge CFNumberRef)@(configuration.initialDelayPercent));
                    }
                } else status = kVTPropertyNotSupportedErr;
            } else {
                const auto key = constant ? kVTCompressionPropertyKey_ConstantBitRate : kVTCompressionPropertyKey_AverageBitRate;
                set(key, (__bridge CFNumberRef)@(desc.bitRate));
                if (!constant && configuration.rateControl == VideoRateControl::AverageBitRate && status == kVTPropertyNotSupportedErr) {
                    if (@available(macOS 26.0, *))
                        status = VTSessionSetProperty(*session, kVTCompressionPropertyKey_VariableBitRate, (__bridge CFNumberRef)@(desc.bitRate));
                }
            }
        }
    }
    if (status == noErr) status = VTCompressionSessionPrepareToEncodeFrames(*session);
    if (status == noErr && !hardware(*session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder))
        status = kVTVideoEncoderNotAvailableNowErr;
    if (status == noErr) {
        const bool fixed = (configuration.options & VideoEncoderFixedQp) != 0;
        const bool boundedFixed = fixed && !hardware(*session, kVTCompressionPropertyKey_SupportsBaseFrameQP);
        const auto verify = [&](CFStringRef key, std::uint32_t requested) {
            CFHandle<CFTypeRef> value;
            std::int32_t qp = -1;
            auto result = VTSessionCopyProperty(*session, key, kCFAllocatorDefault, &value.value);
            if (result == noErr && (!value.value || CFGetTypeID(value.value) != CFNumberGetTypeID() ||
                !CFNumberGetValue(static_cast<CFNumberRef>(value.value), kCFNumberSInt32Type, &qp) ||
                qp != static_cast<std::int32_t>(requested))) result = kVTPropertyNotSupportedErr;
            return result;
        };
        if (boundedFixed || (!fixed && (configuration.options & VideoEncoderMinQp)))
            status = verify(kVTCompressionPropertyKey_MinAllowedFrameQP, boundedFixed ? configuration.fixedQp : configuration.minQp);
        if (status == noErr && (boundedFixed || (!fixed && (configuration.options & VideoEncoderMaxQp))))
            status = verify(kVTCompressionPropertyKey_MaxAllowedFrameQP, boundedFixed ? configuration.fixedQp : configuration.maxQp);
    }
    return status;
}

OSStatus VideoCodec::setNativeConfiguration(std::vector<std::uint8_t> &&configuration, bool randomAccess)
{
    if (decoder_ && nativeConfiguration_ == configuration) return noErr;
    if (!decoder_ && !randomAccess) return kVTVideoDecoderBadDataErr;
    CFHandle<CMVideoFormatDescriptionRef> format;
    auto status = sampleFormat(description_, configuration.data(), configuration.size(), &format.value);
    if (status != noErr) return status;
    if (!decoder_ || !VTDecompressionSessionCanAcceptFormatDescription(decoder_, format.value)) {
        if (!randomAccess) return kVTVideoDecoderUnsupportedDataFormatErr;
        if (decoder_) {
            status = VTDecompressionSessionWaitForAsynchronousFrames(decoder_);
            if (status != noErr) return status;
        }
        CFHandle<VTDecompressionSessionRef> replacement;
        status = createDecoder(description_, format.value, &replacement.value, decodeOptions_);
        if (status != noErr) {
            if (replacement.value) VTDecompressionSessionInvalidate(replacement.value);
            return status;
        }
        if (decoder_) {
            VTDecompressionSessionInvalidate(decoder_);
            CFRelease(decoder_);
        }
        decoder_ = replacement.value;
        replacement.value = nullptr;
    }
    if (compressed_) CFRelease(compressed_);
    compressed_ = format.value;
    format.value = nullptr;
    nativeConfiguration_ = std::move(configuration);
    return noErr;
}

bool VideoCodec::beginAvcFrame(const NativeAvcFrame &frame, bool idr)
{
    std::lock_guard<std::mutex> lock(avcMutex_);
    if (avcInFlight_) return false;
    if (!idr) {
        for (std::size_t i = 0; i < frame.referenceCount; ++i) {
            const auto &reference = frame.references[i];
            const auto end = avcReferences_.begin() + avcReferenceCount_;
            const auto samePicture = [&](const auto &known) {
                return known.topOrder == reference.topOrder && known.bottomOrder == reference.bottomOrder &&
                    (reference.longTerm || known.frameNumber == reference.frameNumber);
            };
            const auto exact = std::find_if(avcReferences_.begin(), end, [&](const auto &known) {
                return known.texture == reference.texture && known.slice == reference.slice && samePicture(known);
            });
            if (exact == end && std::count_if(avcReferences_.begin(), end, samePicture) != 1)
                return false;
        }
    } else if (frame.referenceCount) return false;
    avcInFlight_ = true;
    return true;
}

void VideoCodec::endAvcFrame(const NativeAvcFrame &frame, bool success)
{
    std::lock_guard<std::mutex> lock(avcMutex_);
    if (success) {
        avcReferenceCount_ = frame.referenceCount;
        std::copy_n(frame.references.begin(), frame.referenceCount, avcReferences_.begin());
        if (frame.reference) avcReferences_[avcReferenceCount_++] = frame.current;
    } else avcReferenceCount_ = 0;
    avcInFlight_ = false;
}

bool VideoCodec::supports(const VideoCodecDescription &desc, bool probeSession)
{
    const auto proRes = proResChroma(desc.codec);
    const bool avcExtended = desc.codec == kCMVideoCodecType_H264 && desc.direction == VideoDirection::Decode &&
        (desc.format == DXGI_FORMAT_P010 || desc.format == DXGI_FORMAT_YUY2 || desc.format == DXGI_FORMAT_Y210 ||
         desc.format == DXGI_FORMAT_AYUV || desc.format == DXGI_FORMAT_Y410);
    const bool profile = encoderProfile(desc) || avcExtended || vp9Profile(desc) || av1Profile(desc) ||
        (desc.codec == kCMVideoCodecType_HEVC && desc.direction == VideoDirection::Decode &&
            hevcSurfaceChroma(desc.format) != 1) ||
        (proRes == 2 && (desc.format == VideoP210 || desc.format == DXGI_FORMAT_Y210)) ||
        (proRes == 3 && (desc.format == VideoP410 || desc.format == DXGI_FORMAT_Y416)) ||
        (desc.codec == kCMVideoCodecType_JPEG && desc.format == VideoNV12Full);
    if (!profile || !pixelFormat(desc.format) || !desc.width || !desc.height ||
        desc.width > 8192 || desc.height > 8192 || ((desc.width | desc.height) & 1u) ||
        !desc.frameRateDenominator || !desc.frameRateNumerator || desc.frameRateNumerator > 1000000)
        return false;
    if (desc.direction != VideoDirection::Decode) {
        if (desc.direction != VideoDirection::Encode || !hardwareEncoder(desc.codec)) return false;
        if (!probeSession) return true;
        CFHandle<VTCompressionSessionRef> session;
        const auto status = createEncoder(desc, &session.value);
        if (session.value) VTCompressionSessionInvalidate(session.value);
        return status == noErr;
    }
    if (!hardwareDecoder(desc.codec)) return false;
    if (!probeSession || !(avcExtended || desc.codec == kCMVideoCodecType_JPEG ||
            (proRes && (desc.format == DXGI_FORMAT_Y210 || desc.format == DXGI_FORMAT_Y416)))) return true;

    CFHandle<CMVideoFormatDescriptionRef> format;
    if (avcExtended) {
        std::vector<std::uint8_t> configuration;
        if (!avcProbeConfiguration(desc, configuration) ||
            annexBConfiguration(desc, configuration.data(), configuration.size(), &format.value) != noErr) return false;
    } else if (CMVideoFormatDescriptionCreate(kCFAllocatorDefault, desc.codec, desc.width, desc.height, nullptr, &format.value) != noErr) return false;
    CFHandle<VTDecompressionSessionRef> session;
    const auto status = createDecoder(desc, format.value, &session.value);
    if (session.value) VTDecompressionSessionInvalidate(session.value);
    return status == noErr;
}

bool VideoCodec::codecProperties(const VideoCodecDescription &desc, const void *configuration, std::size_t bytes,
    std::uint64_t &properties)
{
    properties = 0;
    if (!supports(desc, false) || (bytes && !configuration)) return false;
    if (desc.direction == VideoDirection::Decode) {
        CFHandle<CMVideoFormatDescriptionRef> format;
        std::vector<std::uint8_t> avc, av1;
        if (bytes && av1Profile(desc)) {
            if (!av1NormalizeConfiguration(desc, configuration, bytes, av1)) return false;
            configuration = av1.data();
            bytes = av1.size();
        }
        if (!bytes && desc.codec == kCMVideoCodecType_H264) {
            if (!avcProbeConfiguration(desc, avc)) return false;
            configuration = avc.data();
            bytes = avc.size();
        }
        const auto described = bytes ? sampleFormat(desc, configuration, bytes, &format.value) :
            CMVideoFormatDescriptionCreate(kCFAllocatorDefault, desc.codec, desc.width, desc.height, nullptr, &format.value);
        if (described != noErr) return false;
        CFHandle<VTDecompressionSessionRef> decoder;
        const auto status = createDecoder(desc, format.value, &decoder.value, VideoDecodeRealtimeSpecified | VideoDecodeRealtime);
        if (decoder.value) VTDecompressionSessionInvalidate(decoder.value);
        if (status != noErr) return false;
        properties = VideoPropertyLowLatency;
        return true;
    }
    if (desc.direction != VideoDirection::Encode || bytes) return false;
    CFHandle<VTCompressionSessionRef> session;
    const auto status = createEncoder(desc, &session.value);
    if (status != noErr) {
        if (session.value) VTCompressionSessionInvalidate(session.value);
        return false;
    }
    CFHandle<CFDictionaryRef> dictionary;
    const auto copied = VTSessionCopySupportedPropertyDictionary(session.value, &dictionary.value);
    if (copied == noErr && dictionary.value) {
        const auto writable = [&](CFStringRef key) {
            const auto value = static_cast<CFDictionaryRef>(CFDictionaryGetValue(dictionary.value, key));
            if (!value || CFGetTypeID(value) != CFDictionaryGetTypeID()) return false;
            const auto access = CFDictionaryGetValue(value, kVTPropertyReadWriteStatusKey);
            return access && CFEqual(access, kVTPropertyReadWriteStatus_ReadWrite);
        };
        if (writable(kVTCompressionPropertyKey_AverageBitRate)) properties |= VideoPropertyRateAverage;
        if (writable(kVTCompressionPropertyKey_ConstantBitRate)) properties |= VideoPropertyRateConstant;
        if (writable(kVTCompressionPropertyKey_Quality)) properties |= VideoPropertyRateQuality | VideoPropertyQuality;
        if (writable(kVTCompressionPropertyKey_MaxKeyFrameInterval)) properties |= VideoPropertyGop;
        if (writable(kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality)) properties |= VideoPropertySpeed;
        if (desc.codec == kCMVideoCodecType_H264 && writable(kVTCompressionPropertyKey_H264EntropyMode)) properties |= VideoPropertyCabac;
        if (writable(kVTCompressionPropertyKey_AllowFrameReordering)) properties |= VideoPropertyBFrames;
        if (desc.codec == kCMVideoCodecType_H264 || desc.codec == kCMVideoCodecType_HEVC) {
            if (writable(kVTCompressionPropertyKey_MinAllowedFrameQP)) properties |= VideoPropertyMinQp;
            if (writable(kVTCompressionPropertyKey_MaxAllowedFrameQP)) properties |= VideoPropertyMaxQp;
        }
        if (hardware(session.value, kVTCompressionPropertyKey_SupportsBaseFrameQP)) properties |= VideoPropertyQp;
        else if ((desc.codec == kCMVideoCodecType_H264 || desc.codec == kCMVideoCodecType_HEVC) &&
            writable(kVTCompressionPropertyKey_MinAllowedFrameQP) && writable(kVTCompressionPropertyKey_MaxAllowedFrameQP)) {
            VideoEncoderConfiguration fixed{};
            fixed.options = VideoEncoderFixedQp;
            fixed.rateControl = VideoRateControl::Quality;
            fixed.fixedQp = 26;
            CFHandle<VTCompressionSessionRef> probe;
            const auto configured = createEncoder(desc, &probe.value, fixed);
            if (probe.value) VTCompressionSessionInvalidate(probe.value);
            if (configured == noErr) properties |= VideoPropertyQp;
        }
        if (@available(macOS 26.0, *)) {
            if (writable(kVTCompressionPropertyKey_VariableBitRate)) {
                properties |= VideoPropertyRateAverage;
                if (writable(kVTCompressionPropertyKey_VBVMaxBitRate)) properties |= VideoPropertyRatePeak | VideoPropertyMaxBitRate;
            }
            if (writable(kVTCompressionPropertyKey_VBVBufferDuration) &&
                (writable(kVTCompressionPropertyKey_VariableBitRate) || (properties & VideoPropertyRateConstant)))
                properties |= VideoPropertyBuffer;
        }
        if (desc.codec == kCMVideoCodecType_H264 || desc.codec == kCMVideoCodecType_HEVC ||
            proResChroma(desc.codec) || desc.codec == kCMVideoCodecType_JPEG)
            properties |= VideoPropertyForceKeyFrame;
    }
    VTCompressionSessionInvalidate(session.value);
    if (copied == noErr && !(properties & VideoPropertyLowLatency)) {
        VideoEncoderConfiguration realtime{};
        realtime.options = VideoEncoderLowLatency;
        realtime.lowLatency = 1;
        CFHandle<VTCompressionSessionRef> probe;
        const auto configured = createEncoder(desc, &probe.value, realtime);
        if (probe.value) VTCompressionSessionInvalidate(probe.value);
        if (configured == noErr) properties |= VideoPropertyLowLatency;
    }
    return copied == noErr;
}

bool VideoCodec::supportsConfiguration(const VideoCodecDescription &desc, const void *config, std::size_t bytes,
    bool nativeEncode, std::uint64_t *heapBytes)
{
    if (desc.direction == VideoDirection::Encode) {
        if (!config || !VideoEncoderConfiguration::validBytes(bytes) || !supports(desc, false)) return false;
        VideoEncoderConfiguration configuration{};
        std::memcpy(&configuration, config, bytes);
        if (configuration.wireBytes() != bytes) return false;
        CFHandle<VTCompressionSessionRef> session;
        const auto status = createEncoder(desc, &session.value, configuration, nativeEncode);
        if (status == noErr && heapBytes) {
            CFHandle<CVPixelBufferRef> image;
            *heapBytes = encoderImage(session.value, image);
        }
        if (session.value) VTCompressionSessionInvalidate(session.value);
        return status == noErr && (!heapBytes || *heapBytes);
    }
    if (desc.direction != VideoDirection::Decode || (!startCodeCodec(desc.codec) && !av1Profile(desc)) ||
        !bytes || !supports(desc, false)) return false;
    std::vector<std::uint8_t> av1;
    if (av1Profile(desc)) {
        if (!av1NormalizeConfiguration(desc, config, bytes, av1)) return false;
        if (!av1ConfigurationSequence(av1).first) return true;
        config = av1.data();
        bytes = av1.size();
    }
    CFHandle<CMVideoFormatDescriptionRef> format;
    if (sampleFormat(desc, config, bytes, &format.value) != noErr) return false;
    CFHandle<VTDecompressionSessionRef> session;
    const auto status = createDecoder(desc, format.value, &session.value);
    if (session.value) VTDecompressionSessionInvalidate(session.value);
    return status == noErr;
}

static std::uint32_t videoPacking(std::uint32_t format)
{
    return videoPixelsPerTexel(format) == 2 ? 0 : format == DXGI_FORMAT_AYUV ? 1 : format == DXGI_FORMAT_Y410 ? 2 : 3;
}

VideoProcessingPipelines::~VideoProcessingPipelines()
{
    for (const auto &entry : pipelines_) [entry.second release];
    [yuv420_ release];
    [library_ release];
}

bool VideoProcessingPipelines::encode(id<MTLCommandBuffer> commandBuffer, const NativeTextureStorage &source,
    const NativeTextureStorage &destination, const ProcessVideoCommand &command, id<MTLFence> fence, bool wait, id<MTLBuffer> predicate)
{
    const auto luma = source.primary, chroma = source.chroma, output = destination.primary;
    const auto within = [](const std::int32_t (&r)[4], id<MTLTexture> texture, unsigned pixels = 1) {
        return r[0] >= 0 && r[1] >= 0 && r[2] > r[0] && r[3] > r[1] &&
            NSUInteger(r[2]) <= texture.width * pixels && NSUInteger(r[3]) <= texture.height;
    };
    const bool ten = source.format == DXGI_FORMAT_P010;
    const auto mode = command.conversion;
    if (mode == VideoConversion::Yuv420) {
        const auto *src = command.sourceRect, *dst = command.destinationRect;
        const bool outTen = destination.format == DXGI_FORMAT_P010;
        if (!luma || !output || !destination.chroma || command.preserveAlpha || command.source == command.destination ||
            (outTen ? source.format != DXGI_FORMAT_Y210 && source.format != DXGI_FORMAT_Y410 :
                destination.format != DXGI_FORMAT_NV12 || (!ten && source.format != DXGI_FORMAT_YUY2 && source.format != DXGI_FORMAT_AYUV)) ||
            !within(command.sourceRect, luma, videoPixelsPerTexel(source.format)) || !within(command.destinationRect, output) ||
            !std::equal(dst, dst + 4, command.targetRect) ||
            ((src[0] | src[1] | src[2] | src[3] | dst[0] | dst[1] | dst[2] | dst[3]) & 1) ||
            src[2] - src[0] != dst[2] - dst[0] || src[3] - src[1] != dst[3] - dst[1] ||
            !(output.usage & MTLTextureUsageShaderWrite) || !(destination.chroma.usage & MTLTextureUsageShaderWrite))
            return false;
        if (!yuv420_) {
            NSError *error = nil;
            auto library = [device_ newLibraryWithSource:[NSString stringWithUTF8String:packedVideoSource] options:nil error:&error];
            auto kernel = [library newFunctionWithName:@"video_420"];
            if (kernel) yuv420_ = [device_ newComputePipelineStateWithFunction:kernel error:&error];
            [kernel release];
            [library release];
            if (!yuv420_) {
                if (error) NSLog(@"AppSandbox video processor: %@", error);
                return false;
            }
        }
        const auto plane = [](id<MTLTexture> texture, NSUInteger slice) -> id<MTLTexture> {
            if (!texture || slice >= texture.arrayLength) return nil;
            if (texture.textureType == MTLTextureType2D) return texture;
            if (texture.textureType != MTLTextureType2DArray) return nil;
            return [[texture newTextureViewWithPixelFormat:texture.pixelFormat textureType:MTLTextureType2D
                levels:NSMakeRange(0, 1) slices:NSMakeRange(slice, 1)] autorelease];
        };
        id<MTLTexture> planes[] = {plane(luma, command.sourceSlice), plane(ten ? chroma : luma, command.sourceSlice),
            plane(output, command.destinationSlice), plane(destination.chroma, command.destinationSlice)};
        if (!planes[0] || !planes[1] || !planes[2] || !planes[3]) return false;
        auto encoder = [commandBuffer computeCommandEncoder];
        if (!encoder) return false;
        if (wait) [encoder waitForFence:fence];
        [encoder setComputePipelineState:yuv420_];
        [encoder setTextures:planes withRange:NSMakeRange(0, 4)];
        const std::uint32_t parameters[] = {unsigned(src[0]), unsigned(src[1]), unsigned(dst[0]), unsigned(dst[1]),
            videoPacking(source.format), outTen ? 1u : 0u};
        [encoder setBytes:parameters length:sizeof(parameters) atIndex:0];
        const std::uint64_t enabled = 1;
        if (predicate) [encoder setBuffer:predicate offset:0 atIndex:1];
        else [encoder setBytes:&enabled length:sizeof(enabled) atIndex:1];
        [encoder dispatchThreads:MTLSizeMake((dst[2] - dst[0]) / 2, (dst[3] - dst[1]) / 2, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
        [encoder updateFence:fence];
        [encoder endEncoding];
        return true;
    }
    const bool pq = mode >= VideoConversion::Pq2020Left;
    const bool scRgb = mode >= VideoConversion::PqScRgbLeft;
    const auto outputFormat = output.pixelFormat;
    const bool array = luma.textureType == MTLTextureType2DArray;
    if (!luma || !chroma || !output || destination.chroma || luma == output || chroma == output ||
        (!ten && source.format != DXGI_FORMAT_NV12) || (pq && !ten) ||
        mode <= VideoConversion::None || mode > VideoConversion::PqScRgbTopLeft ||
        command.preserveAlpha > 1 || (!array && luma.textureType != MTLTextureType2D) ||
        chroma.textureType != luma.textureType ||
        (output.textureType != MTLTextureType2D && output.textureType != MTLTextureType2DArray) ||
        !(output.usage & MTLTextureUsageRenderTarget) ||
        command.sourceSlice >= luma.arrayLength || command.sourceSlice >= chroma.arrayLength ||
        command.destinationSlice >= output.arrayLength || !within(command.sourceRect, luma) ||
        !within(command.destinationRect, output) || !within(command.targetRect, output) ||
        (scRgb ? outputFormat != MTLPixelFormatRGBA16Float : pq ? outputFormat != MTLPixelFormatRGB10A2Unorm :
            outputFormat != MTLPixelFormatRGBA8Unorm && outputFormat != MTLPixelFormatBGRA8Unorm &&
            outputFormat != MTLPixelFormatRGB10A2Unorm) ||
        std::any_of(std::begin(command.background), std::end(command.background), [](auto v) { return !std::isfinite(v); }))
        return false;
    const auto key = std::make_tuple(outputFormat, array, command.preserveAlpha != 0);
    auto pipeline = pipelines_.find(key);
    if (pipeline == pipelines_.end()) {
        NSError *error = nil;
        if (!library_) library_ = [device_ newLibraryWithSource:[NSString stringWithUTF8String:rgbProcessorSource]
            options:nil error:&error];
        if (!library_) {
            if (error) NSLog(@"AppSandbox video processor shader: %@", error);
            return false;
        }
        auto *descriptor = [MTLRenderPipelineDescriptor new];
        auto vertex = [library_ newFunctionWithName:@"video_rgb_vertex"];
        auto fragment = [library_ newFunctionWithName:array ? @"video_rgb_array" : @"video_rgb_2d"];
        descriptor.vertexFunction = vertex;
        descriptor.fragmentFunction = fragment;
        descriptor.colorAttachments[0].pixelFormat = outputFormat;
        if (command.preserveAlpha) descriptor.colorAttachments[0].writeMask = MTLColorWriteMaskRed |
            MTLColorWriteMaskGreen | MTLColorWriteMaskBlue;
        auto state = vertex && fragment ? [device_ newRenderPipelineStateWithDescriptor:descriptor error:&error] : nil;
        [vertex release];
        [fragment release];
        [descriptor release];
        if (!state) {
            if (error) NSLog(@"AppSandbox video processor pipeline: %@", error);
            return false;
        }
        pipeline = pipelines_.emplace(key, state).first;
    }
    struct alignas(16) Parameters {
        float source[4], destination[4], background[4];
        std::uint32_t conversion, tenBit, slice, pad;
    } parameters{{}, {}, {}, static_cast<std::uint32_t>(mode), ten ? 1u : 0u, command.sourceSlice, 0};
    for (unsigned i = 0; i < 4; ++i) {
        parameters.source[i] = command.sourceRect[i];
        parameters.destination[i] = command.destinationRect[i];
        parameters.background[i] = command.background[i];
    }
    auto *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    auto *attachment = pass.colorAttachments[0];
    attachment.texture = output;
    attachment.slice = command.destinationSlice;
    attachment.loadAction = MTLLoadActionLoad;
    attachment.storeAction = MTLStoreActionStore;
    auto encoder = [commandBuffer renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return false;
    if (wait) [encoder waitForFence:fence beforeStages:MTLRenderStageFragment];
    const auto *target = command.targetRect;
    [encoder setScissorRect:MTLScissorRect{NSUInteger(target[0]), NSUInteger(target[1]),
        NSUInteger(target[2] - target[0]), NSUInteger(target[3] - target[1])}];
    [encoder setRenderPipelineState:pipeline->second];
    [encoder setFragmentTexture:luma atIndex:0];
    [encoder setFragmentTexture:chroma atIndex:1];
    [encoder setFragmentBytes:&parameters length:sizeof(parameters) atIndex:0];
    const std::uint64_t enabled = 1;
    if (predicate) [encoder setFragmentBuffer:predicate offset:0 atIndex:1];
    else [encoder setFragmentBytes:&enabled length:sizeof(enabled) atIndex:1];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder updateFence:fence afterStages:MTLRenderStageFragment];
    [encoder endEncoding];
    return true;
}

std::shared_ptr<VideoCodec> VideoCodec::open(const std::shared_ptr<MetalDevice> &owner, const VideoCodecDescription &desc,
    const void *config, std::size_t configBytes, OSStatus &status, VideoPacketMode mode, std::uint64_t decodeOptions)
{
    status = kVTParameterErr;
    const auto device = owner ? owner->native() : nil;
    if ((decodeOptions & ~(VideoDecodeRealtimeSpecified | VideoDecodeRealtime)) ||
        (decodeOptions && (desc.direction != VideoDirection::Decode || nativeVideoPacket(mode) ||
            !(decodeOptions & VideoDecodeRealtimeSpecified)))) return {};
    const bool dxvaAvc = mode == VideoPacketMode::DxvaAvc;
    const bool dxvaVp9 = mode == VideoPacketMode::DxvaVp9;
    const bool dxvaHevc = mode == VideoPacketMode::DxvaHevc;
    const bool av1 = av1Profile(desc);
    const bool dxvaAv1 = mode == VideoPacketMode::DxvaAv1;
    const bool nativeEncode = mode == VideoPacketMode::NativeEncode;
    if (dxvaAv1 ? !av1 || configBytes : av1 && mode != VideoPacketMode::Sample) return {};
    if (dxvaHevc && (desc.direction != VideoDirection::Decode || desc.codec != kCMVideoCodecType_HEVC ||
        (desc.format != DXGI_FORMAT_NV12 && desc.format != DXGI_FORMAT_P010 && hevcSurfaceChroma(desc.format) == 1) || configBytes)) return {};
    if (mode == VideoPacketMode::SamplePresentation &&
        (desc.direction != VideoDirection::Decode || !startCodeCodec(desc.codec))) return {};
    if (!device || !supports(desc, false) || (!dxvaHevc && (dxvaAvc ?
        desc.direction != VideoDirection::Decode || desc.codec != kCMVideoCodecType_H264 ||
            desc.format != DXGI_FORMAT_NV12 || configBytes != 0 :
        dxvaVp9 ? !vp9Profile(desc) || configBytes != 0 : desc.direction == VideoDirection::Decode ?
            configBytes > 65536 || (configBytes && !config) :
            configBytes && (!config || !VideoEncoderConfiguration::validBytes(configBytes)))))
        return {};
    std::vector<std::uint8_t> av1Configuration;
    if (av1 && configBytes && !av1NormalizeConfiguration(desc, config, configBytes, av1Configuration)) return {};
    const bool deferAv1 = av1 && !av1ConfigurationSequence(av1Configuration).first;
    CFHandle<CMVideoFormatDescriptionRef> sample;
    if (desc.direction == VideoDirection::Decode && !dxvaAvc && !dxvaHevc && !deferAv1) {
        if (av1) { config = av1Configuration.data(); configBytes = av1Configuration.size(); }
        status = sampleFormat(desc, config, configBytes, &sample.value);
        if (status != noErr) return {};
    }
    auto codec = std::shared_ptr<VideoCodec>(new VideoCodec(owner, desc, mode));
    codec->decodeOptions_ = decodeOptions;
    if (CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device, nullptr, &codec->cache_) != kCVReturnSuccess ||
        !(codec->queue_ = [device newCommandQueue]) ||
        !(codec->operations_ = dispatch_queue_create("asb.gpupv.video", DISPATCH_QUEUE_SERIAL)))
        return {};
    if (packedVideoStorageFormat(desc.format)) {
        NSError *error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:packedVideoSource] options:nil error:&error];
        auto *constants = [MTLFunctionConstantValues new];
        const auto packing = videoPacking(desc.format);
        [constants setConstantValue:&packing type:MTLDataTypeUInt atIndex:0];
        const auto pipeline = [&](NSString *name) -> id<MTLComputePipelineState> {
            auto kernel = [library newFunctionWithName:name constantValues:constants error:&error];
            auto state = kernel ? [device newComputePipelineStateWithFunction:kernel error:&error] : nil;
            [kernel release];
            return state;
        };
        const bool encode = desc.direction == VideoDirection::Encode;
        codec->packVideoPipeline_ = pipeline(encode ? @"unpack_video_2d" : @"pack_video_2d");
        if (codec->packVideoPipeline_) codec->packVideoArrayPipeline_ = pipeline(encode ? @"unpack_video_array" : @"pack_video_array");
        [constants release];
        [library release];
        if (!codec->packVideoPipeline_ || !codec->packVideoArrayPipeline_) {
            if (error) NSLog(@"AppSandbox video pack pipeline: %@", error);
            return {};
        }
    }
    if (av1) codec->nativeConfiguration_ = std::move(av1Configuration);
    if (dxvaAvc || dxvaHevc || deferAv1) {
        status = noErr;
        return codec;
    }
    if (desc.direction == VideoDirection::Decode) {
        codec->compressed_ = sample.value;
        sample.value = nullptr;
        status = noErr;
        if (status == noErr && mode == VideoPacketMode::SamplePresentation &&
            !(desc.codec == kCMVideoCodecType_HEVC ?
                hevcReorderDepth(codec->compressed_, hevcChroma(desc.format), codec->reorderDepth_) :
                avcReorderDepth(codec->compressed_, codec->reorderDepth_)))
            status = kVTParameterErr;
        if (status == noErr) status = createDecoder(desc, codec->compressed_, &codec->decoder_, decodeOptions);
    } else {
        VideoEncoderConfiguration configuration{};
        if (configBytes) {
            std::memcpy(&configuration, config, configBytes);
            if (configuration.wireBytes() != configBytes) return {};
        }
        status = createEncoder(desc, &codec->encoder_, configuration, nativeEncode);
        codec->aspectWidth_ = configuration.aspectWidth;
        codec->aspectHeight_ = configuration.aspectHeight;
        if (status == noErr && (configuration.options & VideoEncoderFixedQp) &&
            hardware(codec->encoder_, kVTCompressionPropertyKey_SupportsBaseFrameQP)) {
            codec->fixedQp_ = static_cast<int>(configuration.fixedQp);
            if (configuration.predictedQp != UINT32_MAX) codec->predictedQp_ = static_cast<int>(configuration.predictedQp);
        }
    }
    return status == noErr ? codec : nullptr;
}

VideoCodec::~VideoCodec()
{
    if (decoder_) { VTDecompressionSessionInvalidate(decoder_); CFRelease(decoder_); }
    if (encoder_) { VTCompressionSessionInvalidate(encoder_); CFRelease(encoder_); }
    if (compressed_) CFRelease(compressed_);
    if (cache_) CFRelease(cache_);
    [packVideoPipeline_ release];
    [packVideoArrayPipeline_ release];
    [queue_ release];
    if (operations_) dispatch_release(operations_);
}

bool VideoCodec::transfer(CVPixelBufferRef image, const NativeTextureStorage &texture, NSUInteger slice, bool upload,
    std::uint32_t width, std::uint32_t height)
{
    if (!image) return false;
    const auto format = description_.format;
    const auto pixel = CVPixelBufferGetPixelFormatType(image);
    if (pixel != pixelFormat(format) &&
        !(!upload && ((format == DXGI_FORMAT_AYUV && pixel == kCVPixelFormatType_444YpCbCr8BiPlanarFullRange) ||
            (format == DXGI_FORMAT_Y410 && pixel == kCVPixelFormatType_444YpCbCr10BiPlanarFullRange) ||
            (format == DXGI_FORMAT_YUY2 && pixel == kCVPixelFormatType_422YpCbCr8BiPlanarFullRange) ||
            (format == DXGI_FORMAT_Y210 && pixel == kCVPixelFormatType_422YpCbCr10BiPlanarFullRange)))) return false;
    auto iosurface = CVPixelBufferGetIOSurface(image);
    if (!iosurface) return false;
    if (format == DXGI_FORMAT_Y416) {
        if (CVPixelBufferGetPlaneCount(image)) return false;
        auto *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Unorm
            width:CVPixelBufferGetWidth(image) height:CVPixelBufferGetHeight(image) mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = upload ? MTLTextureUsageShaderWrite : MTLTextureUsageShaderRead;
        auto source = [queue_.device newTextureWithDescriptor:desc iosurface:iosurface plane:0];
        const bool success = packVideo({source, nil}, texture.primary, slice);
        [source release];
        return success;
    }
    if (CVPixelBufferGetPlaneCount(image) != 2) return false;
    const bool packed = packedVideoStorageFormat(format) != 0;
    const bool padded = nativeVideoPacket(mode_);
    if (padded && (CVPixelBufferGetWidth(image) != description_.width ||
        CVPixelBufferGetHeight(image) != description_.height) &&
        (mode_ != VideoPacketMode::DxvaAv1 || CVPixelBufferGetWidth(image) != width ||
            CVPixelBufferGetHeight(image) != height)) return false;
    const bool ten = format != DXGI_FORMAT_NV12 && format != VideoNV12Full && format != DXGI_FORMAT_AYUV && format != DXGI_FORMAT_YUY2;
    const std::array<MTLPixelFormat, 2> formats = ten ?
        std::array<MTLPixelFormat, 2>{MTLPixelFormatR16Unorm, MTLPixelFormatRG16Unorm} :
        std::array<MTLPixelFormat, 2>{MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm};
    std::array<CFHandle<CVMetalTextureRef>, 2> views;
    NSDictionary *attributes = packed && upload ? @{(__bridge NSString *)kCVMetalTextureUsage:
        @(MTLTextureUsageShaderWrite)} : nil;
    std::array<MTLSize, 2> sizes{};
    std::array<id<MTLTexture>, 2> pixels{};
    for (NSUInteger i = 0; i < formats.size(); ++i) {
        const auto width = CVPixelBufferGetWidthOfPlane(image, i);
        const auto height = CVPixelBufferGetHeightOfPlane(image, i);
        auto target = texture.plane(static_cast<std::uint32_t>(i));
        if ((!packed && (!target || (padded ? target.width < width || target.height < height :
            target.width != width || target.height != height) || target.pixelFormat != formats[i] || slice >= target.arrayLength)) ||
            CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault,
                cache_, image, (__bridge CFDictionaryRef)attributes, formats[i], width, height, i, &views[i].value) != kCVReturnSuccess ||
            !views[i].value || !CVMetalTextureGetTexture(views[i].value)) return false;
        sizes[i] = MTLSizeMake(width, height, 1);
        pixels[i] = CVMetalTextureGetTexture(views[i].value);
    }
    if (packed) return packVideo(pixels, texture.primary, slice);
    auto command = [queue_ commandBuffer];
    auto blit = [command blitCommandEncoder];
    if (!blit) return false;
    command.label = @"GPU-PV VideoToolbox plane transfer";
    const auto origin = MTLOriginMake(0, 0, 0);
    for (NSUInteger i = 0; i < formats.size(); ++i) {
        auto surface = texture.plane(static_cast<std::uint32_t>(i));
        auto pixel = pixels[i];
        [blit copyFromTexture:upload ? surface : pixel sourceSlice:upload ? slice : 0 sourceLevel:0
            sourceOrigin:origin sourceSize:sizes[i] toTexture:upload ? pixel : surface
            destinationSlice:upload ? 0 : slice destinationLevel:0 destinationOrigin:origin];
    }
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    return command.status == MTLCommandBufferStatusCompleted;
}

bool VideoCodec::packVideo(const std::array<id<MTLTexture>, 2> &pixels, id<MTLTexture> packed, NSUInteger slice)
{
    const auto luma = pixels[0], chroma = pixels[1];
    const auto format = description_.format;
    const auto native = format == DXGI_FORMAT_AYUV || format == DXGI_FORMAT_YUY2 ? MTLPixelFormatRGBA8Unorm :
        format == DXGI_FORMAT_Y410 ? MTLPixelFormatRGB10A2Unorm : MTLPixelFormatRGBA16Unorm;
    const bool separate = format != DXGI_FORMAT_Y416;
    const auto width = description_.width / videoPixelsPerTexel(format);
    const auto height = description_.height;
    const bool padded = nativeVideoPacket(mode_);
    const bool array = packed.textureType == MTLTextureType2DArray;
    const auto pipeline = array ? packVideoArrayPipeline_ : packVideoPipeline_;
    const bool encode = description_.direction == VideoDirection::Encode;
    if (!pipeline || !packed || (!array && packed.textureType != MTLTextureType2D) ||
        packed.pixelFormat != native || !(packed.usage & (encode ? MTLTextureUsageShaderRead : MTLTextureUsageShaderWrite)) ||
        !luma || luma.width != description_.width || luma.height != height ||
        (padded ? packed.width < width || packed.height < height : packed.width != width || packed.height != height) ||
        (separate && (!chroma || chroma.width != width || chroma.height != height)) ||
        slice >= packed.arrayLength) return false;
    auto command = [queue_ commandBuffer];
    auto encoder = [command computeCommandEncoder];
    if (encoder) {
        command.label = @"GPU-PV VideoToolbox packed transfer";
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:luma atIndex:0];
        [encoder setTexture:chroma atIndex:1];
        [encoder setTexture:packed atIndex:2];
        if (array) {
            const auto layer = static_cast<std::uint32_t>(slice);
            [encoder setBytes:&layer length:sizeof(layer) atIndex:0];
        }
        [encoder dispatchThreads:MTLSizeMake(width, height, 1)
            threadsPerThreadgroup:MTLSizeMake(pipeline.threadExecutionWidth, 1, 1)];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
    }
    return encoder && command.status == MTLCommandBufferStatusCompleted;
}

bool VideoCodec::submit(const VideoCodecPacket &packet, const BufferResource &buffer, const NativeTextureStorage &texture,
    const NativeTextureStorage *chroma, const std::shared_ptr<VideoCodecResult> &result,
    const std::shared_ptr<const NativeVideoFrame> &frame)
{
    const bool encode = description_.direction == VideoDirection::Encode;
    const bool independent = description_.format == VideoP210 || description_.format == VideoP410;
    const std::uint32_t dxgi = description_.format == VideoNV12Full ? std::uint32_t(DXGI_FORMAT_NV12) : description_.format;
    const bool packed = packedVideoStorageFormat(dxgi) != 0;
    const bool validPlanes = independent ? chroma && !texture.chroma && !chroma->chroma && chroma->primary &&
        texture.primary.buffer && texture.primary.storageMode == MTLStorageModeShared &&
        chroma->primary.buffer && chroma->primary.storageMode == MTLStorageModeShared &&
        texture.format == DXGI_FORMAT_R16_UNORM && chroma->format == DXGI_FORMAT_R16G16_UNORM :
        !chroma && texture.format == dxgi && bool(texture.chroma) != packed;
    const auto *avc = frame ? std::get_if<NativeAvcFrame>(frame.get()) : nullptr;
    const auto *vp9 = frame ? std::get_if<NativeVp9Frame>(frame.get()) : nullptr;
    const auto *hevc = frame ? std::get_if<NativeHevcFrame>(frame.get()) : nullptr;
    const auto *av1 = frame ? std::get_if<NativeAv1Frame>(frame.get()) : nullptr;
    if ((mode_ == VideoPacketMode::DxvaAvc ? !avc || avc->slices.empty() || chroma || packet.flags ||
            !validDxvaAvcPicture(description_, avc->picture) ||
            avc->slices.size() > std::uint32_t(avc->picture.macroblockWidth) * avc->picture.macroblockHeight :
            mode_ == VideoPacketMode::DxvaVp9 ? !vp9 || chroma || packet.flags :
            mode_ == VideoPacketMode::DxvaHevc ? !hevc || hevc->slices.empty() || chroma || packet.flags ||
                !validDxvaHevcPicture(description_, hevc->picture, hevc->extension) :
            mode_ == VideoPacketMode::DxvaAv1 ? !av1 || av1->tiles.empty() || chroma || packet.flags ||
                !validDxvaAv1Picture(description_, av1->picture) ||
                (av1->grainTexture && !(av1->picture.grain.flags & 1u)) :
            mode_ == VideoPacketMode::NativeEncode ? !frame || !std::holds_alternative<EncodeFrameCommand>(*frame) ||
                packet.offset != sizeof(NativeEncodeMetadata) || !(packet.flags & VideoAnnexB) : bool(frame)) ||
        !buffer.native || buffer.native.storageMode != MTLStorageModeShared || !buffer.native.contents ||
        !packet.bytes || packet.offset > buffer.length || packet.bytes > buffer.length - packet.offset ||
        !validPlanes || !texture.primary ||
        (!nativeVideoPacket(mode_) ?
            texture.primary.width != description_.width / videoPixelsPerTexel(dxgi) || texture.primary.height != description_.height :
            texture.primary.width < description_.width / videoPixelsPerTexel(dxgi) || texture.primary.height < description_.height) ||
        packet.slice >= texture.primary.arrayLength || packet.duration < 0 ||
        (packet.flags & ~(encode ? VideoForceKeyFrame | VideoAnnexB : VideoKeyFrame | VideoAnnexB)) ||
        ((packet.flags & VideoAnnexB) && !startCodeCodec(description_.codec))) return false;
    auto operands = std::make_shared<Operands>(buffer, texture, chroma, description_.format);
    operands->frame = frame;
    auto owner = shared_from_this();
    const auto parameters = packet;
    const auto ticket = result;
    dispatch_async(operations_, ^{
        @autoreleasepool {
            try {
                if (encode) owner->encode(parameters, operands, ticket);
                else owner->decode(parameters, operands, ticket);
            } catch (const std::bad_alloc &) { finish(ticket, outOfMemory); }
        }
    });
    return true;
}

void VideoCodec::encode(VideoCodecPacket packet, std::shared_ptr<Operands> operands, std::shared_ptr<VideoCodecResult> result)
{
    CMTimeScale timescale = mediaTimescale;
    if (mode_ == VideoPacketMode::NativeEncode) {
        const auto &frame = std::get<EncodeFrameCommand>(*operands->frame);
        if (!frame.keyFrame && (!frame.reference || frame.reference != encodeReference_ ||
            frame.referenceSlice != encodeReferenceSlice_)) return finish(result, invalid);
        encodeReference_ = 0;
        timescale = description_.frameRateNumerator;
        packet.duration = description_.frameRateDenominator;
        if (encodeTime_ > INT64_MAX - packet.duration) return finish(result, invalid);
        packet.time = encodeTime_;
        encodeTime_ += packet.duration;
    }
    CFHandle<CVPixelBufferRef> image;
    NativeMemoryLease imageMemory;
    const auto imageBytes = encoderImage(encoder_, image);
    if (!imageBytes || !owner_->reserveMemory(imageBytes, imageMemory)) return finish(result, outOfMemory);
    if (!transfer(image.value, operands->texture, packet.slice, true)) return finish(result, unsupported);
    const auto pts = CMTimeMake(packet.time, timescale);
    const auto duration = CMTimeMake(packet.duration, timescale);
    NSMutableDictionary *properties = nil;
    const bool forceKey = (packet.flags & VideoForceKeyFrame) && !proResChroma(description_.codec) &&
        description_.codec != kCMVideoCodecType_JPEG;
    if (forceKey || fixedQp_ >= 0) {
        properties = [NSMutableDictionary dictionary];
        if (forceKey) properties[(__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame] = @YES;
        if (fixedQp_ >= 0)
            properties[(__bridge NSString *)kVTEncodeFrameOptionKey_BaseFrameQP] = @(!forceKey && predictedQp_ >= 0 ? predictedQp_ : fixedQp_);
    }
    const auto atom = codecAtom(description_.codec);
    const auto description = description_;
    const auto aspectWidth = aspectWidth_, aspectHeight = aspectHeight_;
    const auto status = VTCompressionSessionEncodeFrameWithOutputHandler(encoder_, image.value, pts, duration,
        (__bridge CFDictionaryRef)properties, nullptr, ^(OSStatus output, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
            (void)imageMemory;
            if (output != noErr || !sample || (flags & kVTEncodeInfo_FrameDropped)) return finish(result, failure, output);
            auto data = CMSampleBufferGetDataBuffer(sample);
            auto config = formatConfiguration(CMSampleBufferGetFormatDescription(sample), atom);
            if (!data || (atom && !config)) return finish(result, failure);
            auto bytes = CMBlockBufferGetDataLength(data);
            const auto configBytes = config ? static_cast<std::size_t>(CFDataGetLength(config)) : 0;
            if (config && !configMatches(description, CFDataGetBytePtr(config), configBytes)) return finish(result, unsupported);
            auto *destination = static_cast<std::byte *>(operands->buffer.native.contents) + operands->buffer.baseOffset + packet.offset;
            const auto attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
            const bool notSync = attachments && CFArrayGetCount(attachments) &&
                CFDictionaryContainsKey(static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0)),
                    kCMSampleAttachmentKey_NotSync);
            const bool annexB = packet.flags & VideoAnnexB;
            if (annexB) {
                try {
                    const auto *frame = operands->frame ? std::get_if<EncodeFrameCommand>(operands->frame.get()) : nullptr;
                    if (!copyAnnexB(sample, description, aspectWidth, aspectHeight, !notSync, destination,
                        packet.bytes, bytes, frame)) {
                        if (!frame) return finish(result, failure);
                        NativeEncodeMetadata metadata{};
                        metadata.errors = 1;
                        std::memcpy(destination - sizeof(metadata), &metadata, sizeof(metadata));
                        return finish(result, 0);
                    }
                } catch (const std::bad_alloc &) { return finish(result, outOfMemory); }
            } else {
                if (bytes > packet.bytes || configBytes > packet.bytes - bytes) return finish(result, outOfMemory);
                output = CMBlockBufferCopyDataBytes(data, 0, bytes, destination);
                if (output != noErr) return finish(result, failure, output);
                if (!codedFrameMatches(description, destination, bytes)) return finish(result, unsupported);
                if (configBytes) std::memcpy(destination + bytes, CFDataGetBytePtr(config), configBytes);
            }
            result->bytes = bytes;
            result->configurationBytes = annexB ? 0 : configBytes;
            fillTiming(*result, CMSampleBufferGetPresentationTimeStamp(sample), CMSampleBufferGetDuration(sample));
            result->flags = notSync ? 0 : VideoKeyFrame;
            finish(result, 0);
        });
    if (status != noErr) finish(result, failure, status);
    else if (mode_ == VideoPacketMode::NativeEncode) {
        const auto &frame = std::get<EncodeFrameCommand>(*operands->frame);
        encodeReference_ = frame.reconstruction;
        encodeReferenceSlice_ = frame.reconstructionSlice;
    }
}

bool VideoCodec::beginVp9Frame(const NativeVp9Frame &frame, bool key)
{
    std::lock_guard<std::mutex> guard(vp9Mutex_);
    if (vp9InFlight_) return false;
    if (!key) {
        for (std::size_t i = 0; i < frame.references.size(); ++i) {
            const auto &actual = frame.references[i], &expected = vp9References_[i];
            if (actual.texture && (actual.texture != expected.texture || actual.slice != expected.slice)) return false;
        }
    }
    vp9InFlight_ = true;
    return true;
}

void VideoCodec::endVp9Frame(const NativeVp9Frame &frame, std::uint8_t refresh, bool success)
{
    std::lock_guard<std::mutex> guard(vp9Mutex_);
    if (success) {
        for (std::size_t i = 0; i < vp9References_.size(); ++i)
            if (refresh & (1u << i)) vp9References_[i] = frame.current;
    } else {
        vp9References_ = {};
    }
    vp9InFlight_ = false;
}

bool VideoCodec::beginHevcFrame(const NativeHevcFrame &frame, bool reset)
{
    std::lock_guard<std::mutex> lock(hevcMutex_);
    if (hevcInFlight_ || (reset && frame.referenceCount) || frame.referenceCount >= hevcReferences_.size()) return false;
    const auto end = hevcReferences_.begin() + hevcReferenceCount_;
    for (std::size_t i = 0; i != frame.referenceCount; ++i) {
        const auto &reference = frame.references[i];
        if (std::none_of(hevcReferences_.begin(), end, [&](const auto &known) {
                return known.poc == reference.poc && known.texture == reference.texture && known.slice == reference.slice;
            })) return false;
    }
    hevcInFlight_ = true;
    return true;
}

void VideoCodec::endHevcFrame(const NativeHevcFrame &frame, bool reset, bool reference, bool success)
{
    std::lock_guard<std::mutex> lock(hevcMutex_);
    if (success) {
        hevcReferenceCount_ = reset ? 0 : frame.referenceCount;
        std::copy_n(frame.references.begin(), hevcReferenceCount_, hevcReferences_.begin());
        if (reference) hevcReferences_[hevcReferenceCount_++] = frame.current;
    } else hevcReferenceCount_ = 0;
    hevcInFlight_ = false;
}

OSStatus VideoCodec::decodeAv1Sample(const std::vector<std::uint8_t> &bytes, const NativeTextureStorage *destination,
    unsigned slice, std::uint32_t width, std::uint32_t height)
{
    if (!decoder_ || !compressed_ || bytes.empty()) return kVTParameterErr;
    CFHandle<CMBlockBufferRef> block;
    CFHandle<CMSampleBufferRef> sample;
    const auto size = bytes.size();
    auto status = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, size, kCFAllocatorDefault,
        nullptr, 0, size, kCMBlockBufferAssureMemoryNowFlag, &block.value);
    if (status == noErr) status = CMBlockBufferReplaceDataBytes(bytes.data(), block.value, 0, size);
    const CMSampleTimingInfo timing{kCMTimeInvalid, kCMTimeInvalid, kCMTimeInvalid};
    if (status == noErr)
        status = CMSampleBufferCreateReady(kCFAllocatorDefault, block.value, compressed_, 1, 1, &timing, 1, &size, &sample.value);
    if (status != noErr) return status;
    __block OSStatus result = kVTVideoDecoderBadDataErr;
    __block bool delivered = false;
    status = VTDecompressionSessionDecodeFrameWithOutputHandler(decoder_, sample.value,
        destination ? 0 : kVTDecodeFrame_DoNotOutputFrame, nullptr,
        ^(OSStatus output, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime, CMTime) {
            delivered = true;
            result = output;
            if (output != noErr || !destination) return;
            if (!image || (flags & kVTDecodeInfo_FrameDropped)) { result = kVTVideoDecoderBadDataErr; return; }
            NativeMemoryLease memory;
            const auto surface = CVPixelBufferGetIOSurface(image);
            const auto imageBytes = surface ? IOSurfaceGetAllocSize(surface) : CVPixelBufferGetDataSize(image);
            if (!owner_->reserveMemory(imageBytes, memory)) { result = kVTAllocationFailedErr; return; }
            if (!transfer(image, *destination, slice, false, width, height))
                result = kVTVideoDecoderUnsupportedDataFormatErr;
        });
    if (status != noErr) return status;
    return !destination && !delivered ? noErr : result;
}

OSStatus VideoCodec::decodeAv1Native(const NativeAv1Frame &frame, const std::uint8_t *source, std::size_t bytes,
    const NativeTextureStorage &destination)
{
    const auto &picture = frame.picture;
    const bool key = (picture.format & 7u) == 4u;
    const bool intra = (picture.format & 3u) == 0 || (picture.format & 3u) == 2;
    const auto same = [](const DxvaVp9Reference &a, const DxvaVp9Reference &b) {
        return a.texture && a.texture == b.texture && a.slice == b.slice;
    };
    const auto findSlot = [&](const DxvaVp9Reference &reference) {
        for (unsigned i = 0; i < av1References_.size(); ++i)
            if (same(reference, av1References_[i].surface)) return i;
        return 8u;
    };
    const auto needed = [&](const DxvaVp9Reference &reference) {
        return std::any_of(frame.references.begin(), frame.references.end(), [&](const auto &ref) {
            return same(reference, ref);
        });
    };
    const auto spareSlot = [&]() {
        for (unsigned i = 0; i < av1References_.size(); ++i) {
            const auto &surface = av1References_[i].surface;
            if (!surface.texture || !needed(surface) || findSlot(surface) != i) return i;
        }
        return 8u;
    };
    const auto fail = [&](OSStatus status) {
        av1References_ = {};
        av1Pending_ = {};
        return status;
    };
    if (key) {
        av1References_ = {};
        av1Pending_ = {};
    } else {
        for (const auto &reference : frame.references) {
            if (!reference.texture || findSlot(reference) != 8) continue;
            if (!same(reference, av1Pending_.reference.surface)) return fail(kVTVideoDecoderBadDataErr);
            const auto slot = spareSlot();
            if (slot == 8 || !setAv1Refresh(av1Pending_, static_cast<std::uint8_t>(1u << slot)))
                return fail(kVTVideoDecoderBadDataErr);
            const auto status = decodeAv1Sample(av1Pending_.sample, nullptr, 0, 0, 0);
            if (status != noErr) return fail(status);
            av1References_[slot] = av1Pending_.reference;
        }
        av1Pending_ = {};
    }
    std::array<std::uint8_t, 7> refs{};
    if (!intra) {
        for (unsigned i = 0; i < refs.size(); ++i) {
            const auto index = picture.motion[i].index;
            if (index >= frame.references.size()) return fail(kVTParameterErr);
            const auto slot = findSlot(frame.references[index]);
            if (slot == 8) return fail(kVTVideoDecoderBadDataErr);
            refs[i] = static_cast<std::uint8_t>(slot);
        }
    }
    const auto slot = spareSlot();
    const auto refresh = static_cast<std::uint8_t>(key ? 255u : slot == 8 ? 0u : 1u << slot);
    Av1AccessUnit unit;
    if (!buildDxvaAv1AccessUnit(description_, picture, frame.tiles.data(), frame.tiles.size(), source, bytes,
        av1References_, refs, refresh, !frame.grainTexture && (picture.grain.flags & 1u), unit)) return fail(kVTParameterErr);
    if (frame.grainTexture) {
        Av1AccessUnit grain;
        if (!buildDxvaAv1AccessUnit(description_, picture, frame.tiles.data(), frame.tiles.size(), source, bytes,
            av1References_, refs, key ? 255u : 0u, true, grain)) return fail(kVTParameterErr);
        auto status = setNativeConfiguration(std::move(grain.configuration), grain.randomAccess);
        if (status == noErr) status = decodeAv1Sample(grain.sample, frame.grainTexture.get(), frame.grainSlice,
            picture.width, picture.height);
        if (status != noErr) return fail(status);
    }
    auto status = setNativeConfiguration(std::move(unit.configuration), unit.randomAccess);
    if (status == noErr) status = decodeAv1Sample(unit.sample, &destination, frame.current.slice, picture.width, picture.height);
    if (status != noErr) return fail(status);
    unit.reference.surface = frame.current;
    for (unsigned i = 0; i < av1References_.size(); ++i) {
        if (refresh & (1u << i)) av1References_[i] = unit.reference;
        else if (same(frame.current, av1References_[i].surface)) av1References_[i] = {};
    }
    if (!refresh) av1Pending_ = std::move(unit);
    return noErr;
}

void VideoCodec::decode(VideoCodecPacket packet, std::shared_ptr<Operands> operands, std::shared_ptr<VideoCodecResult> result)
{
    CFHandle<CMBlockBufferRef> block;
    CFHandle<CMSampleBufferRef> sample;
    auto bytes = static_cast<std::size_t>(packet.bytes);
    const auto &buffer = operands->buffer;
    const auto *source = static_cast<const std::uint8_t *>(buffer.native.contents) + buffer.baseOffset + packet.offset;
    std::vector<std::uint8_t> converted;
    DxvaAvcAccessUnit dxva;
    DxvaHevcAccessUnit dxvaHevc;
    const auto *avc = operands->frame ? std::get_if<NativeAvcFrame>(operands->frame.get()) : nullptr;
    const auto *vp9 = operands->frame ? std::get_if<NativeVp9Frame>(operands->frame.get()) : nullptr;
    const auto *hevc = operands->frame ? std::get_if<NativeHevcFrame>(operands->frame.get()) : nullptr;
    const auto *av1 = operands->frame ? std::get_if<NativeAv1Frame>(operands->frame.get()) : nullptr;
    if (av1) {
        const std::vector<std::uint8_t> snapshot(source, source + bytes);
        const auto status = decodeAv1Native(*av1, snapshot.data(), snapshot.size(), operands->texture);
        if (status == noErr) result->flags = (av1->picture.format & 7u) == 4u ? VideoKeyFrame : 0u;
        return finish(result, status == noErr ? 0u : failure, status);
    }
    std::uint8_t vp9Refresh = 0;
    bool vp9Key = false;
    if (avc) {
        const std::vector<std::uint8_t> snapshot(source, source + bytes);
        const auto &frame = *avc;
        if (!buildDxvaAvcAccessUnit(description_, frame.picture, frame.slices.data(), frame.slices.size(),
            snapshot.data(), snapshot.size(), dxva) || frame.reference != dxva.reference ||
            frame.current.frameNumber != dxva.frameNumber) return finish(result, invalid);
        const auto configured = setNativeConfiguration(std::move(dxva.configuration), dxva.idr);
        if (configured != noErr) return finish(result, failure, configured);
        packet.flags = dxva.idr ? VideoKeyFrame : 0u;
        source = dxva.sample.data();
        bytes = dxva.sample.size();
    } else if (hevc) {
        const std::vector<std::uint8_t> snapshot(source, source + bytes);
        if (!buildDxvaHevcAccessUnit(description_, hevc->picture, hevc->extension, hevc->slices.data(), hevc->slices.size(),
                snapshot.data(), snapshot.size(), hevc->current.poc, hevc->references.data(), hevc->referenceCount,
                hevc->referenceFlags, dxvaHevc)) return finish(result, invalid);
        const auto configured = setNativeConfiguration(std::move(dxvaHevc.configuration), dxvaHevc.irap);
        if (configured != noErr) return finish(result, failure, configured);
        packet.flags = dxvaHevc.irap ? VideoKeyFrame : 0u;
        source = dxvaHevc.sample.data();
        bytes = dxvaHevc.sample.size();
    } else if (vp9) {
        converted.assign(source, source + bytes);
        if (!nativeVp9Sample(description_, vp9->flags, converted, vp9Refresh, vp9Key)) return finish(result, invalid);
        packet.flags = vp9Key ? VideoKeyFrame : 0u;
        source = converted.data();
        bytes = converted.size();
    } else if (av1Profile(description_)) {
        converted.assign(source, source + bytes);
        std::vector<std::uint8_t> configuration;
        bool randomAccess = false;
        if (!av1ExtractConfiguration(description_, converted.data(), converted.size(), configuration, false, randomAccess))
            return finish(result, invalid);
        if (!configuration.empty()) {
            const auto current = av1ConfigurationSequence(nativeConfiguration_);
            const auto next = av1ConfigurationSequence(configuration);
            const bool same = current.first && next.first && current.second == next.second &&
                !std::memcmp(current.first, next.first, current.second);
            if (!same || !decoder_) {
                if (!nativeConfiguration_.empty() && !current.first) {
                    if (!std::equal(configuration.begin(), configuration.begin() + 3, nativeConfiguration_.begin()))
                        return finish(result, invalid);
                    auto header = nativeConfiguration_;
                    header.insert(header.end(), configuration.begin() + 4, configuration.end());
                    if (header.size() > 65536) return finish(result, invalid);
                    configuration = std::move(header);
                }
                const auto configured = setNativeConfiguration(std::move(configuration), randomAccess);
                if (configured != noErr) return finish(result, failure, configured);
            }
        }
        if (!decoder_ || !compressed_) return finish(result, invalid);
        source = converted.data();
    } else if (packet.flags & VideoAnnexB) {
        const std::vector<std::uint8_t> snapshot(source, source + bytes);
        converted.reserve(bytes);
        if (!annexB(snapshot.data(), snapshot.size(), [&](const std::uint8_t *unit, std::size_t length) {
            constexpr std::size_t limit = 64u * 1024 * 1024;
            if (converted.size() >= limit - 4 || length > limit - 4 - converted.size()) return false;
            converted.insert(converted.end(), {static_cast<std::uint8_t>(length >> 24),
                static_cast<std::uint8_t>(length >> 16), static_cast<std::uint8_t>(length >> 8),
                static_cast<std::uint8_t>(length)});
            converted.insert(converted.end(), unit, unit + length);
            return true;
        })) return finish(result, invalid);
        source = converted.data();
        bytes = converted.size();
    }
    auto status = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, bytes, kCFAllocatorDefault,
        nullptr, 0, bytes, kCMBlockBufferAssureMemoryNowFlag, &block.value);
    if (status == noErr) status = CMBlockBufferReplaceDataBytes(source, block.value, 0, bytes);
    const bool validateVp9 = !vp9 && vp9Profile(description_);
    if (status == noErr && (validateVp9 || !codecAtom(description_.codec))) {
        char *data = nullptr;
        std::size_t contiguous = 0;
        status = CMBlockBufferGetDataPointer(block.value, 0, &contiguous, nullptr, &data);
        if (status == noErr && (!data || contiguous != bytes || (validateVp9 ?
                !vp9SampleMatches(description_, reinterpret_cast<const std::uint8_t *>(data), bytes) :
                !codedFrameMatches(description_, data, bytes))))
            return finish(result, invalid);
    }
    const CMSampleTimingInfo timing{CMTimeMake(packet.duration, mediaTimescale), CMTimeMake(packet.time, mediaTimescale), kCMTimeInvalid};
    if (status == noErr)
        status = CMSampleBufferCreateReady(kCFAllocatorDefault, block.value, compressed_, 1, 1, &timing, 1, &bytes, &sample.value);
    if (status != noErr) return finish(result, invalid, status);
    const bool hevcReset = dxvaHevc.resetReferences, hevcReference = dxvaHevc.reference;
    if ((avc && !beginAvcFrame(*avc, dxva.idr)) || (vp9 && !beginVp9Frame(*vp9, vp9Key)) ||
        (hevc && !beginHevcFrame(*hevc, hevcReset)))
        return finish(result, invalid, kVTParameterErr);
    auto owner = shared_from_this();
    status = VTDecompressionSessionDecodeFrameWithOutputHandler(decoder_, sample.value,
        kVTDecodeFrame_EnableAsynchronousDecompression, nullptr,
        ^(OSStatus output, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime time, CMTime duration) {
            @autoreleasepool {
                const bool decoded = output == noErr && image && !(flags & kVTDecodeInfo_FrameDropped);
                NativeMemoryLease imageMemory;
                const auto surface = decoded ? CVPixelBufferGetIOSurface(image) : nullptr;
                const auto imageBytes = decoded ? (surface ? IOSurfaceGetAllocSize(surface) : CVPixelBufferGetDataSize(image)) : 0;
                const bool available = decoded && owner->owner_->reserveMemory(imageBytes, imageMemory);
                const bool copied = available && owner->transfer(image, operands->texture, packet.slice, false);
                if (avc) owner->endAvcFrame(*avc, copied);
                if (vp9) owner->endVp9Frame(*vp9, vp9Refresh, copied);
                if (hevc) owner->endHevcFrame(*hevc, hevcReset, hevcReference, copied);
                if (!decoded) return finish(result, failure, output);
                if (!available) return finish(result, outOfMemory);
                if (!copied) return finish(result, unsupported);
                fillTiming(*result, time, duration);
                result->flags = packet.flags & VideoKeyFrame;
                finish(result, 0);
            }
        });
    if (status != noErr) {
        if (avc) endAvcFrame(*avc, false);
        if (vp9) endVp9Frame(*vp9, vp9Refresh, false);
        if (hevc) endHevcFrame(*hevc, hevcReset, hevcReference, false);
        finish(result, failure, status);
    }
}

void VideoCodec::drain(const std::shared_ptr<VideoCodecResult> &result)
{
    auto owner = shared_from_this();
    const auto ticket = result;
    dispatch_async(operations_, ^{
        @autoreleasepool {
            OSStatus status = noErr;
            if (owner->encoder_) status = VTCompressionSessionCompleteFrames(owner->encoder_, kCMTimeInvalid);
            else if (owner->decoder_) status = VTDecompressionSessionWaitForAsynchronousFrames(owner->decoder_);
            finish(ticket, status == noErr ? 0 : failure, status);
        }
    });
}

void VideoCodec::close()
{
    auto owner = shared_from_this();
    dispatch_async(operations_, ^{
        @autoreleasepool {
            if (owner->decoder_) {
                VTDecompressionSessionWaitForAsynchronousFrames(owner->decoder_);
                VTDecompressionSessionInvalidate(owner->decoder_);
                CFRelease(owner->decoder_);
                owner->decoder_ = nullptr;
            }
            if (owner->encoder_) {
                VTCompressionSessionCompleteFrames(owner->encoder_, kCMTimeInvalid);
                VTCompressionSessionInvalidate(owner->encoder_);
                CFRelease(owner->encoder_);
                owner->encoder_ = nullptr;
            }
        }
    });
}

struct NativeVideoBatch::Operation {
    const std::shared_ptr<VideoCodec> decoder;
    const VideoCodecPacket packet;
    const BufferResource buffer;
    NativeTextureStorage output;
    const std::shared_ptr<const NativeVideoFrame> frame;
    const BufferResource predicate;
    BufferResource statistics{};
    Operation(const std::shared_ptr<VideoCodec> &codec, const VideoCodecPacket &parameters, const BufferResource &bytes,
        const NativeTextureStorage &texture, const std::shared_ptr<const NativeVideoFrame> &picture,
        const BufferResource &condition)
        : decoder(codec), packet(parameters), buffer(bytes), output(texture), frame(picture),
          predicate(condition)
    { [buffer.native retain]; [predicate.native retain]; output.retain(); }
    ~Operation() { [statistics.native release]; output.release(); [predicate.native release]; [buffer.native release]; }
    void writeStatistics(VideoDecodeStatus status) const
    {
        if (!statistics.native) return;
        const auto &desc = decoder->description();
        const VideoDecodeStatistics result{status, status == VideoDecodeStatus::Restart ? UINT64_MAX : 0,
            desc.frameRateNumerator, desc.frameRateDenominator, 0, 0};
        std::memcpy(static_cast<std::byte *>(statistics.native.contents) + statistics.baseOffset, &result, sizeof(result));
    }
};

std::shared_ptr<NativeVideoBatch> NativeVideoBatch::create(id<MTLDevice> device)
{
    auto batch = std::make_shared<NativeVideoBatch>();
    batch->event_ = [device newSharedEvent];
    batch->listener_ = [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0)];
    return batch->event_ && batch->listener_ ? batch : nullptr;
}

NativeVideoBatch::~NativeVideoBatch()
{
    [listener_ release];
    [event_ release];
}

bool NativeVideoBatch::append(id<MTLCommandBuffer> commands, const std::shared_ptr<VideoCodec> &decoder,
    const VideoCodecPacket &packet, const BufferResource &buffer, const NativeTextureStorage &output,
    const std::shared_ptr<const NativeVideoFrame> &frame, const BufferResource &predicate)
{
    if (!commands || operations_.size() >= (UINT64_MAX - 2) / 2) return false;
    const auto ready = std::uint64_t(operations_.size()) * 2 + 1;
    operations_.push_back(std::make_shared<Operation>(decoder, packet, buffer, output, frame, predicate));
    [commands encodeSignalEvent:event_ value:ready];
    [commands encodeWaitForEvent:event_ value:ready + 1];
    return true;
}

BufferResource NativeVideoBatch::statistics(id<MTLDevice> device, NativeTransientStorage &storage)
{
    if (operations_.empty()) return {};
    auto &operation = *operations_.back();
    if (!operation.statistics.native) {
        const auto bytes = sizeof(VideoDecodeStatistics);
        const auto allocation = storage.allocate(device, bytes, 8);
        if (!allocation.buffer) return {};
        operation.statistics = {[allocation.buffer retain], allocation.offset, bytes};
        operation.writeStatistics(VideoDecodeStatus::Restart);
    }
    return operation.statistics;
}

void NativeVideoBatch::arm(const SubmissionQueue::CompletionWake &wake)
{
    const auto owner = shared_from_this();
    for (std::size_t i = 0; i < operations_.size(); ++i) {
        const auto operation = operations_[i];
        const auto ready = std::uint64_t(i) * 2 + 1;
        const auto complete = [owner, i, wake](std::uint32_t status, OSStatus native) {
            if (owner->complete(i, status, native) && status && wake) (*wake)();
        };
        [event_ notifyListener:listener_ atValue:ready block:^(id<MTLSharedEvent>, uint64_t) {
            if (owner->failed()) return;
            if (operation->predicate.native) {
                std::uint64_t run = 0;
                std::memcpy(&run, static_cast<const std::byte *>(operation->predicate.native.contents) +
                    operation->predicate.baseOffset, sizeof(run));
                if (!run) { owner->complete(i, 0, noErr, true); return; }
            }
            try {
                auto result = std::make_shared<VideoCodecResult>();
                result->completed = complete;
                if (!operation->decoder->submit(operation->packet, operation->buffer, operation->output, nullptr, result,
                    operation->frame))
                    return complete(invalid, kVTParameterErr);
                const std::weak_ptr<NativeVideoBatch> watch = owner;
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                        if (const auto batch = watch.lock(); batch && batch->complete(i, timeout, noErr) && wake)
                            (*wake)();
                    });
            } catch (const std::bad_alloc &) {
                complete(outOfMemory, noErr);
            }
        }];
    }
}

bool NativeVideoBatch::complete(std::size_t index, std::uint32_t status, OSStatus native, bool skipped) noexcept
{
    std::lock_guard<std::mutex> lock(signaling_);
    const auto value = std::uint64_t(index) * 2 + 2;
    if (failed_.load(std::memory_order_relaxed) || event_.signaledValue >= value) return false;
    operations_[index]->writeStatistics(status ? VideoDecodeStatus::Restart :
        skipped ? VideoDecodeStatus::SkipDisplay : VideoDecodeStatus::Ok);
    if (status) {
        std::fprintf(stderr, "Native video submission failed: status=%08x VideoToolbox=%d\n", status, native);
        failed_.store(true, std::memory_order_release);
        event_.signaledValue = UINT64_MAX;
    } else {
        event_.signaledValue = value;
    }
    return true;
}

void NativeVideoBatch::cancel() noexcept
{
    std::lock_guard<std::mutex> lock(signaling_);
    if (!failed_.exchange(true, std::memory_order_acq_rel)) event_.signaledValue = UINT64_MAX;
}

}
