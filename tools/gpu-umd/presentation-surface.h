#pragma once

#include "gpupv-transport.h"
#include <cstring>

namespace asb {

inline bool standardSurface(const TextureDescription &d, bool sharedVideo = false)
{
    const bool color = d.format == DXGI_FORMAT_R8G8B8A8_UNORM || d.format == DXGI_FORMAT_B8G8R8A8_UNORM ||
        d.format == DXGI_FORMAT_B8G8R8X8_UNORM || d.format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
        d.format == DXGI_FORMAT_R10G10B10A2_UNORM;
    const bool rg = (d.format == DXGI_FORMAT_R8_UNORM || d.format == DXGI_FORMAT_R8G8_UNORM ||
        d.format == DXGI_FORMAT_A8_UNORM) &&
        (d.flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
    const bool video = sharedVideo && asb_surface_video_format(d.format) &&
        !((d.width | d.height) & 1) && d.layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
        !d.castableCount && (d.flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) &&
        !(d.flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    const bool renderTarget = (color || rg) && (d.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    return d.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.width && d.width <= 16384 &&
        d.height && d.height <= 16384 && (renderTarget || video) && d.depthOrArraySize == 1 && d.mipLevels == 1 &&
        d.sampleCount == 1 && !d.sampleQuality &&
        !(d.flags & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
                      D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS));
}

inline bool nativeTextureDescription(const AsbStandardSurface &surface,TextureDescription &description)
{
    AsbNativeTextureDescription ticket{};
    std::memcpy(&ticket,&surface,sizeof(ticket));
    if(ticket.magic!=ASB_STANDARD_SURFACE_MAGIC||ticket.version!=ASB_STANDARD_SURFACE_VERSION||
        ticket.kind!=ASB_SURFACE_KIND_NATIVE_TEXTURE||ticket.flags!=ASB_SURFACE_NATIVE_ALLOCATION||
        !ticket.bytes||!ticket.resource_key||!ticket.epoch||
        !asb_native_texture_shape(ticket.width,ticket.height,ticket.format,ticket.subresources,ticket.resource_flags))
        return false;
    description={ticket.width,ticket.height,D3D12_RESOURCE_DIMENSION_TEXTURE2D,ticket.format,
        static_cast<UINT16>(ticket.subresources>>16),static_cast<UINT16>(ticket.subresources),1,0,
        D3D12_TEXTURE_LAYOUT_UNKNOWN,ticket.resource_flags};
    return true;
}

inline bool validSurface(const AsbStandardSurface &s)
{
    if(s.kind==ASB_SURFACE_KIND_NATIVE_TEXTURE){
        TextureDescription description{};
        return nativeTextureDescription(s,description);
    }
    const auto texel = asb_surface_format_bytes(s.format);
    if (!texel || !s.width || s.width > 16384 || !s.height || s.height > 16384 ||
        (s.kind != 1 && s.kind != 2) || (s.flags & ~(ASB_SURFACE_EXISTING_SYSMEM | ASB_SURFACE_SIMULTANEOUS_ACCESS)))
        return false;
    const auto pitch = (std::uint64_t(s.width) * texel + 255) & ~UINT64_C(255);
    const auto align = s.kind == 2 ? 4096u : 65536u;
    if (asb_surface_video_format(s.format) &&
        (s.kind != 1 || s.flags != ASB_SURFACE_SIMULTANEOUS_ACCESS || ((s.width | s.height) & 1)))
        return false;
    const auto bytes = (pitch * asb_surface_rows(s.format, s.height) + align - 1) & ~(std::uint64_t(align) - 1);
    return s.magic == ASB_STANDARD_SURFACE_MAGIC && s.version == ASB_STANDARD_SURFACE_VERSION &&
        s.row_pitch == pitch && s.bytes == bytes && s.bytes <= ASB_STANDARD_SURFACE_MAX_BYTES &&
        s.resource_key && s.resource_key <= UINT32_MAX && s.epoch &&
        asb_surface_pool_layout(s.slot + 1, nullptr, nullptr);
}

inline HRESULT reserveStandardSurface(GpuPvTransport &transport, const TextureDescription &description,
    AsbStandardSurface &surface, bool sharedVideo = false)
{
    if (!standardSurface(description, sharedVideo)) return DXGI_ERROR_UNSUPPORTED;
    surface.magic = ASB_STANDARD_SURFACE_MAGIC;
    surface.version = ASB_STANDARD_SURFACE_VERSION;
    surface.kind = 1;
    surface.width = static_cast<UINT>(description.width);
    surface.height = description.height;
    surface.format = description.format;
    surface.row_pitch = static_cast<UINT>((description.width * asb_surface_format_bytes(description.format) + 255) & ~UINT64_C(255));
    surface.bytes = (std::uint64_t(surface.row_pitch) * asb_surface_rows(surface.format, surface.height) + 65535) & ~UINT64_C(65535);
    surface.flags = description.flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS ? ASB_SURFACE_SIMULTANEOUS_ACCESS : 0;
    if (surface.bytes > ASB_STANDARD_SURFACE_MAX_BYTES) return E_OUTOFMEMORY;
    return transport.reserveSurface(surface);
}

}
