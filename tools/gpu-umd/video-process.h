#pragma once

#include "gpupv-transport.h"
#include <cstring>

namespace asb::video {

struct VideoFormat {
    DXGI_FORMAT Format;
    DXGI_COLOR_SPACE_TYPE ColorSpace;
};

inline bool sameRate(DXGI_RATIONAL a, DXGI_RATIONAL b)
{
    if (!a.Numerator || !b.Numerator)
        return !a.Numerator && !b.Numerator;
    return a.Denominator && b.Denominator &&
        std::uint64_t(a.Numerator) * b.Denominator == std::uint64_t(b.Numerator) * a.Denominator;
}

inline bool processDimensions(UINT width, UINT height)
{
    return width && height && width <= 8192 && height <= 8192 && !((width | height) & 1u);
}

inline bool processFormats(VideoFormat source, VideoFormat destination, bool yuv420 = false)
{
    if (source.ColorSpace != destination.ColorSpace ||
        (destination.Format != DXGI_FORMAT_NV12 && destination.Format != DXGI_FORMAT_P010)) return false;
    if (source.Format != destination.Format) {
        if (!(yuv420)) return false;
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

inline VideoConversion processRgb(bool enabled, VideoFormat source, VideoFormat destination)
{
    if (!enabled) return VideoConversion::None;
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

inline bool validProcessRects(const TextureDescription &source, const TextureDescription &destination,
    const RECT &src, const RECT &dst, const RECT &target)
{
    const auto within = [](const RECT &r, const TextureDescription &texture) {
        return r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top &&
            UINT64(r.right) <= texture.width && UINT(r.bottom) <= texture.height;
    };
    return within(src, source) && within(dst, destination) && within(target, destination);
}

inline bool processCopyFits(const RECT &src, const RECT &dst, const RECT &target)
{
    return dst.left == target.left && dst.top == target.top && dst.right == target.right && dst.bottom == target.bottom &&
        src.right - src.left == dst.right - dst.left && src.bottom - src.top == dst.bottom - dst.top;
}

inline void recordProcess(CommandStream &stream, ObjectId source, ObjectId destination, UINT sourceSlice,
    UINT destinationSlice, VideoConversion conversion, bool preserveAlpha,
    const RECT &src, const RECT &dst, const RECT &target, const float (&background)[4])
{
    auto &packet = stream.reserveCommand<ProcessVideoCommand>(CommandOpcode::ProcessVideo);
    packet.source = source;
    packet.destination = destination;
    packet.sourceSlice = sourceSlice;
    packet.destinationSlice = destinationSlice;
    packet.conversion = conversion;
    packet.preserveAlpha = preserveAlpha;
    const auto writeRect = [](const RECT &r, std::int32_t (&values)[4]) {
        values[0] = r.left; values[1] = r.top; values[2] = r.right; values[3] = r.bottom;
    };
    writeRect(src, packet.sourceRect);
    writeRect(dst, packet.destinationRect);
    writeRect(target, packet.targetRect);
    std::memcpy(packet.background, background, sizeof(packet.background));
}

}
