#if defined(_WIN32)
#include "ddi11-graphics.h"
#include "ddi-trace.h"
#include "ddi11-video.h"
#include "format-ddi-policy.h"
#include <cstring>

namespace asb::ddi11 {
namespace {

struct Adapter {
    GpuPvTransport transport;
    bool unified = false, tileBased = false;
    bool sharedResourceTier3 = false;
    UINT64 features = 0, maxBufferLength = 0;

    bool supportsInterface(UINT version) const
    {
        return version == D3DWDDM2_6_DDI_INTERFACE_VERSION ||
            (sharedResourceTier3 && version == D3DWDDM2_7_DDI_INTERFACE_VERSION);
    }
};

template<class T> HRESULT cap(const D3D10_2DDIARG_GETCAPS &args, const T &value)
{
    if (!args.pData || args.DataSize != sizeof(T)) return E_INVALIDARG;
    std::memcpy(args.pData, &value, sizeof(value));
    return S_OK;
}

HRESULT APIENTRY getCaps(D3D10DDI_HADAPTER h, const D3D10_2DDIARG_GETCAPS *args)
{
    auto *adapter = static_cast<Adapter *>(h.pDrvPrivate);
    if (!adapter || !args) return E_INVALIDARG;
    traceDdi("D3D11.GetCaps", args->Type, args->DataSize);
    switch (args->Type) {
    case D3D11DDICAPS_THREADING:
        return cap(*args, D3D11DDI_THREADING_CAPS{D3D11DDICAPS_FREETHREADED});
    case D3D11DDICAPS_SHADER:
        return cap(*args, D3D11DDI_SHADER_CAPS{D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X});
    case D3D11DDICAPS_3DPIPELINESUPPORT:
        return cap(*args, D3D11DDI_3DPIPELINESUPPORT_CAPS{
            D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) |
            D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1) |
            D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0) |
            ((adapter->features & NativeFeatureLogicOperation) && adapter->transport.projectedRasterizationSupported() ?
                D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11_1DDI_3DPIPELINELEVEL_11_1) : 0u)});
    case D3D11_1DDICAPS_D3D11_OPTIONS:
        return cap(*args, D3D11_1DDI_D3D11_OPTIONS_DATA{(adapter->features & NativeFeatureLogicOperation) != 0, FALSE});
    case D3D11_1DDICAPS_ARCHITECTURE_INFO:
        return cap(*args, D3D11_1DDI_ARCHITECTURE_INFO_DATA{adapter->tileBased});
    case D3D11_1DDICAPS_SHADER_MIN_PRECISION_SUPPORT:
        return cap(*args, D3D11_DDI_SHADER_MIN_PRECISION_SUPPORT_DATA{});
    case D3DWDDM1_3DDICAPS_D3D11_OPTIONS1: {
        D3DWDDM1_3DDI_D3D11_OPTIONS_DATA1 options{};
        if (adapter->features & NativeFeatureSparseResources) {
            const bool reduction = (adapter->features & NativeFeatureSamplerReduction) &&
                adapter->transport.pointMipReductionSupported();
            options.TiledResourcesSupportFlags = adapter->transport.sparseResidencySupported() && reduction ?
                D3DWDDM1_3DDI_TILED_RESOURCES_TIER_2_SUPPORTED : D3DWDDM1_3DDI_TILED_RESOURCES_TIER_1_SUPPORTED;
        }
        return cap(*args, options);
    }
    case D3DWDDM2_0DDICAPS_D3D11_OPTIONS2:
        return cap(*args, D3DWDDM2_0DDI_D3D11_OPTIONS2_DATA{});
    case D3DWDDM2_0DDICAPS_D3D11_OPTIONS3:
        return cap(*args, D3DWDDM2_0DDI_D3D11_OPTIONS3_DATA{});
    case D3DWDDM2_0DDICAPS_MEMORY_ARCHITECTURE:
        return cap(*args, D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS{adapter->unified, adapter->unified});
    case D3DWDDM2_2DDICAPS_TEXTURE_LAYOUT:
        if (args->pInfo) return E_INVALIDARG;
        return cap(*args, D3DWDDM2_2DDI_TEXTURE_LAYOUT_CAPS{});
    case D3DWDDM2_0DDICAPS_GPUVA_CAPS: {
        UINT bits = 0;
        for (auto bytes = adapter->maxBufferLength; bytes; bytes >>= 1) ++bits;
        return cap(*args, D3DWDDM2_0DDI_GPUVA_CAPS_DATA{bits});
    }
    case D3DWDDM2_2DDICAPS_SHADERCACHE:
        return cap(*args, D3DWDDM2_2DDI_SHADERCACHE_DATA{});
    case D3DWDDM3_2DDICAPS_D3D11_OPTIONS6:
        return cap(*args, D3DWDDM3_2DDI_D3D11_OPTIONS6_DATA{});
    default: return E_NOTIMPL;
    }
}

HRESULT APIENTRY supportedVersions(D3D10DDI_HADAPTER h, UINT32 *count, UINT64 *versions)
{
    if (!h.pDrvPrivate || !count) return E_INVALIDARG;
    const auto required = static_cast<Adapter *>(h.pDrvPrivate)->sharedResourceTier3 ? 2u : 1u;
    if (!versions) { *count = required; return S_OK; }
    if (*count < required) return E_INVALIDARG;
    versions[0] = D3DWDDM2_6_DDI_SUPPORTED;
    if (required == 2) versions[1] = D3DWDDM2_7_DDI_SUPPORTED;
    *count = required;
    return S_OK;
}

SIZE_T APIENTRY deviceSize(D3D10DDI_HADAPTER h, const D3D10DDIARG_CALCPRIVATEDEVICESIZE *args)
{
    const auto *adapter = static_cast<Adapter *>(h.pDrvPrivate);
    return args && adapter && adapter->supportsInterface(args->Interface) ? sizeof(Device) : 0;
}

void APIENTRY destroyDevice(D3D10DDI_HDEVICE h)
{
    if (h.pDrvPrivate) static_cast<Device *>(h.pDrvPrivate)->~Device();
}

void APIENTRY checkFormat(D3D10DDI_HDEVICE h, DXGI_FORMAT format, UINT *support)
{
    auto &device = *static_cast<Device *>(h.pDrvPrivate);
    if (!support) return device.error(E_INVALIDARG);
    *support = 0;
    FormatInfo info{};
    const auto status = device.transport.queryFormatInfo(format, info);
    if (FAILED(status)) return device.error(status);
    if (!info.pixelFormat && !info.depthStencilFormat) {
        if (format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) *support = D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
        return;
    }
    if (info.properties & 0x800) *support |= D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE;
    if (info.properties & 0x1000) *support |= D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET;
    if (info.properties & 0x2000) *support |= D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
    if ((info.properties & 0xf0) && (info.properties & 0x1000))
        *support |= D3D11_1DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;
    if (info.sampleCounts & ~3u)
        *support |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET | D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
    if (info.textureBufferFormat && !(info.properties & 8)) *support |= D3D11_1DDI_FORMAT_SUPPORT_BUFFER;
    if (info.vertexFormat && !(info.properties & 8)) *support |= D3D11_1DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
    if (info.properties & 0x10000) *support |= D3D11_1DDI_FORMAT_SUPPORT_UAV_WRITES;
    if (info.pixelFormat) *support |= D3D11_1DDI_FORMAT_SUPPORT_SHADER_GATHER;
    if (info.tiled) *support |= D3DWDDM1_3DDI_FORMAT_SUPPORT_TILED;
    *support &= ddi::legalFormatFlags(format);
    for (const auto &profile : profiles)
        if (nativeDecodeProfile(profile) && profileFormat(profile, format) &&
            supports(device.transport, profile, 1920, 1080, {30, 1}, 0, 0, format)) {
            *support |= D3D11_1DDI_FORMAT_SUPPORT_DECODER_OUTPUT;
            break;
        }
}

void APIENTRY checkMultisample(D3D10DDI_HDEVICE h, DXGI_FORMAT format, UINT count, UINT flags, UINT *levels)
{
    auto &device = *static_cast<Device *>(h.pDrvPrivate);
    if (!levels) return device.error(E_INVALIDARG);
    *levels = 0;
    if (!count || count >= 32 || (flags & ~D3DWDDM1_3DDI_CHECK_MULTISAMPLE_QUALITY_LEVELS_TILED_RESOURCE)) return;
    FormatInfo info{};
    const auto status = device.transport.queryFormatInfo(format, info);
    if (FAILED(status)) return device.error(status);
    if (flags) {
        *levels = count == 1 && info.tiled && (ddi::legalFormatFlags(format) & D3DWDDM1_3DDI_FORMAT_SUPPORT_TILED);
        return;
    }
    if (count == 1 || format == DXGI_FORMAT_UNKNOWN ||
        (ddi::legalFormatFlags(format) & D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET))
        *levels = (info.sampleCounts >> count) & 1u;
}

void APIENTRY counterInfo(D3D10DDI_HDEVICE, D3D10DDI_COUNTER_INFO *info)
{
    if (info) *info = {};
}

void APIENTRY checkCounter(D3D10DDI_HDEVICE h, D3D10DDI_QUERY, D3D10DDI_COUNTER_TYPE *, UINT *,
    LPSTR, UINT *, LPSTR, UINT *, LPSTR, UINT *)
{
    static_cast<Device *>(h.pDrvPrivate)->error(DXGI_ERROR_UNSUPPORTED);
}

HRESULT APIENTRY retrieveSubObject(D3D10DDI_HDEVICE, UINT32 id, SIZE_T size, void *input, SIZE_T outSize, void *output)
{
    traceDdi("D3D11.RetrieveSubObject", id, size);
    if (id != D3DWDDM2_4DDI_VIDEO_FUNCTIONS || size != sizeof(D3DWDDM2_4DDI_VIDEO_INPUT) ||
        !input || !output || outSize != sizeof(D3DWDDM2_4DDI_VIDEO_OUTPUT)) return E_INVALIDARG;
    auto *video = static_cast<D3DWDDM2_4DDI_VIDEO_INPUT *>(input)->pWDDM2_4VideoDeviceFuncs;
    if (!video) return E_INVALIDARG;
    *video = {};
    fillVideoDecoderFunctions(*video);
    *static_cast<D3DWDDM2_4DDI_VIDEO_OUTPUT *>(output) = {};
    return S_OK;
}

void fillDeviceFunctions(D3DWDDM2_6DDI_DEVICEFUNCS &);

void APIENTRY relocateDeviceFunctions(D3D10DDI_HDEVICE, D3DWDDM2_6DDI_DEVICEFUNCS *table)
{
    if (table) fillDeviceFunctions(*table);
}

void fillDeviceFunctions(D3DWDDM2_6DDI_DEVICEFUNCS &table)
{
    table = {};
    fillResourceFunctions(table);
    fillGraphicsFunctions(table);
    fillQueryFunctions(table);
    table.pfnDestroyDevice = destroyDevice;
    table.pfnRelocateDeviceFuncs = relocateDeviceFunctions;
    table.pfnCheckFormatSupport = checkFormat;
    table.pfnCheckMultisampleQualityLevels = checkMultisample;
    table.pfnCheckCounterInfo = counterInfo;
    table.pfnCheckCounter = checkCounter;
}

HRESULT APIENTRY createDevice(D3D10DDI_HADAPTER h, D3D10DDIARG_CREATEDEVICE *args)
try {
    traceDdi("D3D11.CreateDevice", args ? args->Interface : 0, args ? args->Flags : 0);
    const auto *adapter = static_cast<Adapter *>(h.pDrvPrivate);
    if (!adapter || !args || !adapter->supportsInterface(args->Interface) ||
        !args->hDrvDevice.pDrvPrivate || !args->pWDDM2_6DeviceFuncs || !args->ppfnRetrieveSubObject ||
        !args->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1) return E_INVALIDARG;
    auto *device = ::new (args->hDrvDevice.pDrvPrivate) Device(*args);
    const auto status = device->initialize();
    traceDdi("D3D11.CreateDevice.initialize", args->Interface, args->Version, status);
    if (FAILED(status)) {
        device->~Device();
        return status;
    }
    fillDeviceFunctions(*args->pWDDM2_6DeviceFuncs);
    auto &dxgi = *args->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1;
    dxgi = {};
    fillPresentationFunctions(dxgi);
    *args->ppfnRetrieveSubObject = retrieveSubObject;
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT APIENTRY closeAdapter(D3D10DDI_HADAPTER h)
{
    delete static_cast<Adapter *>(h.pDrvPrivate);
    return S_OK;
}

}

HRESULT openAdapter(D3D10DDIARG_OPENADAPTER *args)
try {
    if (!args || !args->pAdapterFuncs_2) return E_INVALIDARG;
    auto adapter = std::make_unique<Adapter>();
    auto status = adapter->transport.open();
    if (SUCCEEDED(status)) status = adapter->transport.queryDeviceInfo(adapter->unified,
        adapter->maxBufferLength, adapter->tileBased, &adapter->features);
    if (SUCCEEDED(status) && adapter->transport.nativeTextureSupported() && adapter->transport.nativeAllocationSupported()) {
        FormatInfo format{};
        status = adapter->transport.queryFormatInfo(DXGI_FORMAT_R11G11B10_FLOAT, format);
        adapter->sharedResourceTier3 = SUCCEEDED(status) && format.pixelFormat;
    }
    if (FAILED(status)) return status;
    *args->pAdapterFuncs_2 = {deviceSize, createDevice, closeAdapter, supportedVersions, getCaps};
    args->hAdapter.pDrvPrivate = adapter.release();
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

}

extern "C" HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *args)
{
    asb::traceDdi("OpenAdapter10_2.enter", args ? args->Interface : 0, args ? args->Version : 0);
    const auto status = asb::ddi11::openAdapter(args);
    asb::traceDdi("OpenAdapter10_2.exit", 0, 0, status);
    return status;
}
#endif
