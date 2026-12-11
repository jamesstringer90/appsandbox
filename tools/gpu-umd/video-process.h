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

inline bool processFormats(VideoFormat source, VideoFormat destination)
{
    if (source.Format != destination.Format || source.ColorSpace != destination.ColorSpace ||
        (source.Format != DXGI_FORMAT_NV12 && source.Format != DXGI_FORMAT_P010)) return false;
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
        return source.Format == DXGI_FORMAT_P010;
    default: return false;
    }
}

inline VideoRgbConversion processRgb(bool enabled, VideoFormat source, VideoFormat destination)
{
    if (!enabled) return VideoRgbConversion::None;
    const bool planar = source.Format == DXGI_FORMAT_NV12 || source.Format == DXGI_FORMAT_P010;
    if (planar && destination.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
        (destination.Format == DXGI_FORMAT_B8G8R8A8_UNORM || destination.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
            destination.Format == DXGI_FORMAT_R10G10B10A2_UNORM)) {
        if (source.ColorSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709) return VideoRgbConversion::Bt709Limited;
        if (source.ColorSpace == DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709) return VideoRgbConversion::Bt709Full;
    }
    if (source.Format != DXGI_FORMAT_P010) return VideoRgbConversion::None;
    const bool left = source.ColorSpace == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
    if (!left && source.ColorSpace != DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020)
        return VideoRgbConversion::None;
    if (destination.Format == DXGI_FORMAT_R10G10B10A2_UNORM &&
        destination.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
        return left ? VideoRgbConversion::Pq2020Left : VideoRgbConversion::Pq2020TopLeft;
    if (destination.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        destination.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)
        return left ? VideoRgbConversion::PqScRgbLeft : VideoRgbConversion::PqScRgbTopLeft;
    return VideoRgbConversion::None;
}

inline void recordRgb(CommandStream &stream, ObjectId source, ObjectId destination, UINT sourceSlice,
    UINT destinationSlice, VideoRgbConversion conversion, bool preserveAlpha,
    const RECT &src, const RECT &dst, const RECT &target, const float (&background)[4])
{
    auto &packet = stream.reserveCommand<ProcessVideoRgbCommand>(CommandOpcode::ProcessVideoRgb);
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
