#pragma once

#include "gpupv-transport.h"

namespace asb {

inline constexpr GUID noEncryption{0x1b81bed0, 0xa0c7, 0x11d3, {0xb9, 0x84, 0, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
inline constexpr UINT maxBitstreamBytes = 64u * 1024 * 1024;

struct DecodeProfile {
    GUID guid;
    std::uint32_t codec;
    DXGI_FORMAT format;
    VideoPacketMode mode;
    UINT maxPictures;
    DXGI_FORMAT alternate = DXGI_FORMAT_UNKNOWN;
};

inline constexpr DecodeProfile profiles[]{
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

inline bool profileFormat(const DecodeProfile &profile, DXGI_FORMAT format)
{
    return format != DXGI_FORMAT_UNKNOWN && (profile.format == format || profile.alternate == format);
}

inline VideoCodecDescription codecDescription(const DecodeProfile &profile, DXGI_FORMAT format, UINT width, UINT height,
    DXGI_RATIONAL rate, UINT bitRate)
{
    if (!rate.Numerator) rate = {30, 1};
    return {VideoDirection::Decode, profile.codec, static_cast<std::uint32_t>(format), width, height,
        rate.Numerator, rate.Denominator, bitRate};
}

inline bool supports(GpuPvTransport &transport, const DecodeProfile &profile, UINT width, UINT height,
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

}
