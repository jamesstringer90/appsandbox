#pragma once
#include <cstddef>
#include <cstdint>
#include <dxgiformat.h>

// Field names describe the product uses, not a reconstruction of the owner.
enum MTLPixelFormat : unsigned long;
struct DXGIFormatRecord {
    MTLPixelFormat primaryPixelFormat, depthStencilPixelFormat;
    std::uint64_t vertexFormat;
    MTLPixelFormat textureBufferPixelFormat;
    std::uint32_t copyFamily, copyFamilyPlane1, copyFamilyPlane2;
    std::byte opaque2c[8];
    std::uint8_t ordinaryCastClass, flaggedCastClass, blockWidth, blockHeight;
    std::uint32_t flags, swizzleKey;
    std::uint8_t viewAspect;
    std::byte opaque41[3];
    std::uint32_t integerClearFormat;
    std::uint8_t clearSwizzle[4], clearWidths[4];
    std::uint32_t textureBufferAlignment;
    std::byte opaque54[4];

    bool isBlockCompressed() const { return (flags & 8) != 0; }
    bool supportsDepthStencil() const { return (flags & 2) != 0; }
    std::uint8_t compressedBlockBytes() const { return flaggedCastClass; }
};
static_assert(sizeof(DXGIFormatRecord) == 88);
static_assert(offsetof(DXGIFormatRecord, primaryPixelFormat) == 0);
static_assert(offsetof(DXGIFormatRecord, depthStencilPixelFormat) == 8);
static_assert(offsetof(DXGIFormatRecord, textureBufferPixelFormat) == 0x18);
static_assert(offsetof(DXGIFormatRecord, copyFamily) == 0x20);
static_assert(offsetof(DXGIFormatRecord, copyFamilyPlane1) == 0x24);
static_assert(offsetof(DXGIFormatRecord, copyFamilyPlane2) == 0x28);
static_assert(offsetof(DXGIFormatRecord, ordinaryCastClass) == 0x34);
static_assert(offsetof(DXGIFormatRecord, flaggedCastClass) == 0x35);
static_assert(offsetof(DXGIFormatRecord, blockWidth) == 0x36);
static_assert(offsetof(DXGIFormatRecord, blockHeight) == 0x37);
static_assert(offsetof(DXGIFormatRecord, flags) == 0x38);
static_assert(offsetof(DXGIFormatRecord, swizzleKey) == 0x3c);
static_assert(offsetof(DXGIFormatRecord, viewAspect) == 0x40);
static_assert(offsetof(DXGIFormatRecord, integerClearFormat) == 0x44);
static_assert(offsetof(DXGIFormatRecord, clearSwizzle) == 0x48);
static_assert(offsetof(DXGIFormatRecord, clearWidths) == 0x4c);
static_assert(offsetof(DXGIFormatRecord, textureBufferAlignment) == 0x50);

inline DXGI_FORMAT textureBitStorageFormat(DXGI_FORMAT format)
{
    return format==DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM?DXGI_FORMAT_R32_UINT:format;
}

inline bool packedRgbTextureFormat(std::uint32_t format)
{
    return format==DXGI_FORMAT_R8G8_B8G8_UNORM||format==DXGI_FORMAT_G8R8_G8B8_UNORM;
}

inline bool rgb96TextureFormat(std::uint32_t format)
{
    return format>=DXGI_FORMAT_R32G32B32_TYPELESS&&format<=DXGI_FORMAT_R32G32B32_SINT;
}

extern "C" DXGIFormatRecord dxgi_info[192];
inline const DXGIFormatRecord &formatRecord(DXGI_FORMAT format)
{
    const auto index = static_cast<std::uint32_t>(format);
    return dxgi_info[index < 192 ? index : 0];
}
