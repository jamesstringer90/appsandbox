#include "ddi-recording.h"
#include "ddi-resources.h"
#include "ddi-descriptors.h"
#include "ddi-fences.h"
#include "ddi-shaders.h"
#include "ddi-state-object.h"
#include "ddi-meta-command.h"
#include "ddi-barriers.h"
#include "ddi-trace.h"
#include "ddi-queries.h"
#include "ddi-indirect.h"
#include "ddi-video.h"
#include "format-ddi-policy.h"

#include <algorithm>
#include <array>
#include <cstring>

#if defined(ASB_REQUIRE_WDK_DDI_0118) && !defined(D3D12DDI_BUILD_VERSION_0118)
#error The App Sandbox Metal GPU UMD requires D3D12 DDI 0118. Set AsbWdkIncludeRoot to the WDK 10.0.28000.0 include directory.
#endif

namespace asb::ddi {
namespace {

struct Adapter {
    D3D12DDI_HRTADAPTER runtime{};
    std::shared_ptr<RuntimeTables> tables = std::make_shared<RuntimeTables>();
    GpuPvTransport queryTransport;
    std::mutex queryMutex;
    std::atomic<UINT64> selectedVersion{0};
    bool typedUavFormatsKnown=false,typedUavFormatsAvailable=false;
};

template<class Handle> void reportUnavailable(Handle) {}
void reportUnavailable(D3D12DDI_HDEVICE handle)
{
    if (auto *device = static_cast<Device *>(handle.pDrvPrivate))
        device->error(E_NOTIMPL);
}
void reportUnavailable(D3D12DDI_HCOMMANDLIST handle)
{
    if (auto *list = static_cast<CommandList *>(handle.pDrvPrivate))
        list->error(E_NOTIMPL);
}
#if defined(D3D12DDI_BUILD_VERSION_0118)
void reportUnavailable(D3D12DDI_API_HCOMMANDLIST handle)
{
    if(handle.pDrvPrivate)reportUnavailable(GetDriverCommandListHandle(handle));
}
#endif
void reportUnavailable(D3D12DDI_HCOMMANDQUEUE handle)
{
    if (auto *queue = static_cast<CommandQueue *>(handle.pDrvPrivate); queue && queue->state)
        queue->state->device->error(E_NOTIMPL);
}

template<unsigned Tag, class Signature> struct Unavailable;
template<unsigned Tag, class Result, class First, class... Args>
struct Unavailable<Tag, Result (APIENTRY *)(First, Args...)> {
    inline static std::atomic<const char *> name{nullptr};
    static Result APIENTRY call(First first, Args...)
    {
        auto label = name.load(std::memory_order_relaxed);
        traceDdi(label ? label : "UnavailableDdi", 0, 0, E_NOTIMPL);
        if constexpr (std::is_same_v<Result, HRESULT>)
            return E_NOTIMPL;
        else {
            reportUnavailable(first);
            if constexpr (!std::is_void_v<Result>)
                return Result{};
        }
    }
};
template<unsigned Tag, class Signature> void setUnavailableTrace(Signature &function, const char *name)
{
    if (!function) {
        Unavailable<Tag,Signature>::name.store(name, std::memory_order_relaxed);
        function = &Unavailable<Tag,Signature>::call;
    }
}
template<unsigned Tag> void setUnavailableTrace(void *&, const char *) {}
#define setUnavailable(function) setUnavailableTrace<__COUNTER__>(function, #function)

// Actual Windows D3D12Core (26100.9457) enhanced barrier feature gate
// requires internal EDDIVersion >= 0x36, i.e. WDK 0094, even when the
// 0089 options and 0090 cast-list cap are present. Implement the exact
// 0094 command table, including its changed ranged-barrier ABI.
constexpr UINT64 interfaceVersion = D3D12DDI_SUPPORTED_0094;
constexpr D3D12DDI_SHADER_MODEL shaderModels[]={D3D12DDI_SHADER_MODEL_5_1_RELEASE_0011,
    D3D12DDI_SHADER_MODEL_6_0_RELEASE_0011,D3D12DDI_SHADER_MODEL_6_1_RELEASE_0033,
    D3D12DDI_SHADER_MODEL_6_2_RELEASE_0042,D3D12DDI_SHADER_MODEL_6_3_RELEASE_0054,
    D3D12DDI_SHADER_MODEL_6_4_RELEASE_0062,D3D12DDI_SHADER_MODEL_6_5_RELEASE_0071,
    D3D12DDI_SHADER_MODEL_6_6_RELEASE_0082,D3D12DDI_SHADER_MODEL_6_7_RELEASE_0093,D3D12DDI_SHADER_MODEL_6_8_RELEASE_0108};
constexpr bool samplerCoordinateShaderModel=shaderModels[std::size(shaderModels)-1]>=D3D12DDI_SHADER_MODEL_6_7_RELEASE_0093;
constexpr bool interface102Family(UINT64 version)
{
#if defined(D3D12DDI_BUILD_VERSION_0118)
    constexpr auto highest=D3D12DDI_SUPPORTED_0118;
#elif defined(D3D12DDI_BUILD_VERSION_0111)
    constexpr auto highest=D3D12DDI_SUPPORTED_0111;
#else
    constexpr auto highest=D3D12DDI_SUPPORTED_0110;
#endif
    return version>=D3D12DDI_SUPPORTED_0102&&version<=highest;
}
bool supportedVersion(UINT interfaceId, UINT version)
{
    const auto selected=((UINT64(interfaceId) << 32) | (version & 0xffff0000u));
    return interface102Family(selected)||selected==D3D12DDI_SUPPORTED_0101||selected==D3D12DDI_SUPPORTED_0100||selected==D3D12DDI_SUPPORTED_0099||selected==D3D12DDI_SUPPORTED_0098||selected==D3D12DDI_SUPPORTED_0097||selected==D3D12DDI_SUPPORTED_0096||selected==D3D12DDI_SUPPORTED_0095||selected==interfaceVersion||selected==D3D12DDI_SUPPORTED_0090||selected==D3D12DDI_SUPPORTED_0088;
}

SIZE_T APIENTRY deviceSize(D3D12DDI_HADAPTER handle, const D3D12DDIARG_CALCPRIVATEDEVICESIZE *args)
{
    const auto bytes = handle.pDrvPrivate && args && supportedVersion(args->Interface, args->Version) ? sizeof(Device) : 0;
    traceDdi("CalcPrivateDeviceSize", args ? args->Interface : 0, args ? args->Version : 0, bytes ? S_OK : E_INVALIDARG);
    return bytes;
}

HRESULT createDeviceImpl(D3D12DDI_HADAPTER handle, const D3D12DDIARG_CREATEDEVICE_0003 *args)
{
    auto *adapter = static_cast<Adapter *>(handle.pDrvPrivate);
    if (!adapter || !args || !args->hDrvDevice.pDrvPrivate || !args->hRTDevice.handle ||
        !args->p12UMCallbacks || !args->pKTCallbacks ||
        !supportedVersion(args->Interface, args->Version))
        return E_INVALIDARG;
    try {
        auto *device = ::new (args->hDrvDevice.pDrvPrivate) Device;
        device->runtime = args->hRTDevice;
        device->callbacks = *args->p12UMCallbacks_0062;
        device->kernelCallbacks = args->pKTCallbacks;
        device->tables = adapter->tables;
        auto status = device->transport.open();
        const auto version=(UINT64(args->Interface)<<32)|(args->Version&0xffff0000u);
        device->interfaceVersion=version;
        if(SUCCEEDED(status)&&interface102Family(version)&&
            (!device->transport.interface102Supported()||
                (version>D3D12DDI_SUPPORTED_0102&&!device->transport.interface107Supported())||
                (version>D3D12DDI_SUPPORTED_0107&&!device->transport.interface110Supported())))
            status=DXGI_ERROR_UNSUPPORTED;
#if defined(D3D12DDI_BUILD_VERSION_0111)
        if(SUCCEEDED(status)&&version>=D3D12DDI_SUPPORTED_0111&&!device->transport.tightAlignmentSupported())
            status=DXGI_ERROR_UNSUPPORTED;
#endif
        const auto coreVersion=version==D3D12DDI_SUPPORTED_0101||interface102Family(version)?D3D12DDI_SUPPORTED_0100:version;
        if(SUCCEEDED(status)&&coreVersion==D3D12DDI_SUPPORTED_0100&&
            (!samplerCoordinateShaderModel||!device->transport.samplerCoordinatesSupported()))
            status=DXGI_ERROR_UNSUPPORTED;
        if(SUCCEEDED(status)){
            UINT64 previous=0;
            if(!adapter->selectedVersion.compare_exchange_strong(previous,version)&&previous!=version)
                status=DXGI_ERROR_UNSUPPORTED;
        }
        if(FAILED(status))device->~Device();
        return status;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}

HRESULT APIENTRY createDevice(D3D12DDI_HADAPTER handle, const D3D12DDIARG_CREATEDEVICE_0003 *args)
{
    traceDdi("CreateDevice.enter", args ? args->Interface : 0, args ? args->Version : 0);
    const auto result = createDeviceImpl(handle, args);
    traceDdi("CreateDevice.exit", 0, 0, result);
    return result;
}

void APIENTRY destroyDevice(D3D12DDI_HDEVICE handle)
{
    traceDdi("DestroyDevice");
    if (auto *device = static_cast<Device *>(handle.pDrvPrivate))
        device->~Device();
}

HRESULT APIENTRY closeAdapter(D3D12DDI_HADAPTER handle)
{
    traceDdi("CloseAdapter");
    auto *adapter = static_cast<Adapter *>(handle.pDrvPrivate);
    if (!adapter)
        return E_INVALIDARG;
    delete adapter;
    return S_OK;
}

HRESULT APIENTRY supportedVersions(D3D12DDI_HADAPTER handle, UINT32 *count, UINT64 *versions)
{
    traceDdi("GetSupportedVersions", count && versions ? *count : 0, versions != nullptr);
    auto *adapter=static_cast<Adapter *>(handle.pDrvPrivate);
    if(!adapter||!count)return E_INVALIDARG;
    std::lock_guard<std::mutex> guard(adapter->queryMutex);
    const auto status=adapter->queryTransport.open();
    if(FAILED(status))return status;
    const bool samplerCoordinates=samplerCoordinateShaderModel&&adapter->queryTransport.samplerCoordinatesSupported();
    const bool interface102=samplerCoordinates&&adapter->queryTransport.interface102Supported();
    const bool interface107=interface102&&adapter->queryTransport.interface107Supported();
    const bool interface110=interface107&&adapter->queryTransport.interface110Supported();
    const UINT32 availableBase=interface110?19u:interface107?16u:interface102?11u:samplerCoordinates?10u:8u;
#if defined(D3D12DDI_BUILD_VERSION_0111)
    const bool interface111=interface110&&adapter->queryTransport.tightAlignmentSupported();
#if defined(D3D12DDI_BUILD_VERSION_0118)
    const UINT32 available=availableBase+(interface111?8u:0u);
#else
    const UINT32 available=availableBase+(interface111?1u:0u);
#endif
#else
    const UINT32 available=availableBase;
#endif
    if(!versions){*count=available;return S_OK;}
    if(*count<available){*count=available;return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);}
    UINT32 index=0;
#if defined(D3D12DDI_BUILD_VERSION_0111)
    if(interface111){
#if defined(D3D12DDI_BUILD_VERSION_0118)
        versions[index++]=D3D12DDI_SUPPORTED_0118;
        versions[index++]=D3D12DDI_SUPPORTED_0117;
        versions[index++]=D3D12DDI_SUPPORTED_0116;
        versions[index++]=D3D12DDI_SUPPORTED_0115;
        versions[index++]=D3D12DDI_SUPPORTED_0114;
        versions[index++]=D3D12DDI_SUPPORTED_0113;
        versions[index++]=D3D12DDI_SUPPORTED_0112;
#endif
        versions[index++]=D3D12DDI_SUPPORTED_0111;
    }
#endif
    if(interface110){
        versions[index++]=D3D12DDI_SUPPORTED_0110;
        versions[index++]=D3D12DDI_SUPPORTED_0109;
        versions[index++]=D3D12DDI_SUPPORTED_0108;
    }
    if(interface107){
        versions[index++]=D3D12DDI_SUPPORTED_0107;
        versions[index++]=D3D12DDI_SUPPORTED_0106;
        versions[index++]=D3D12DDI_SUPPORTED_0105;
        versions[index++]=D3D12DDI_SUPPORTED_0104;
        versions[index++]=D3D12DDI_SUPPORTED_0103;
    }
    if(interface102)versions[index++]=D3D12DDI_SUPPORTED_0102;
    if(samplerCoordinates){versions[index++]=D3D12DDI_SUPPORTED_0101;versions[index++]=D3D12DDI_SUPPORTED_0100;}
    versions[index++]=D3D12DDI_SUPPORTED_0099;
    versions[index++]=D3D12DDI_SUPPORTED_0098;
    versions[index++]=D3D12DDI_SUPPORTED_0097;
    versions[index++]=D3D12DDI_SUPPORTED_0096;
    versions[index++]=D3D12DDI_SUPPORTED_0095;
    versions[index++]=interfaceVersion;
    versions[index++]=D3D12DDI_SUPPORTED_0090;
    versions[index++]=D3D12DDI_SUPPORTED_0088;
    *count=index;
    return S_OK;
}

template<class Value>
HRESULT storeCaps(const D3D12DDIARG_GETCAPS &caps, const Value &value)
{
    if (caps.DataSize != sizeof(Value) || !caps.pData)
        return E_INVALIDARG;
    std::memcpy(caps.pData, &value, sizeof(Value));
    return S_OK;
}

HRESULT getCapsImpl(D3D12DDI_HADAPTER handle, const D3D12DDIARG_GETCAPS *caps)
{
    auto *adapter = static_cast<Adapter *>(handle.pDrvPrivate);
    if (!adapter || !caps || !caps->pData)
        return E_INVALIDARG;
    const auto projectionAvailable=[&]{
        const auto &transport=adapter->queryTransport;
        return transport.forcedRasterCoverageSupported()&&transport.rasterSamplePatternSupported()&&
            transport.projectedWireframeSupported()&&transport.composedGeometryRasterSupported()&&
            transport.aliasedGeometryRasterSupported()&&transport.sampleBroadcastSupported()&&
            (transport.noOutputSampleCounts()&0xdu)==0xdu;
    };
    const auto typedUavFormatsAvailable=[&]{
        if(adapter->typedUavFormatsKnown)return adapter->typedUavFormatsAvailable;
        constexpr DXGI_FORMAT required[]={
            DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_R32_UINT,DXGI_FORMAT_R32_SINT,
            DXGI_FORMAT_R32G32B32A32_FLOAT,DXGI_FORMAT_R32G32B32A32_UINT,DXGI_FORMAT_R32G32B32A32_SINT,
            DXGI_FORMAT_R16G16B16A16_FLOAT,DXGI_FORMAT_R16G16B16A16_UINT,DXGI_FORMAT_R16G16B16A16_SINT,
            DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R8G8B8A8_UINT,DXGI_FORMAT_R8G8B8A8_SINT,
            DXGI_FORMAT_R16_FLOAT,DXGI_FORMAT_R16_UINT,DXGI_FORMAT_R16_SINT,
            DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R8_UINT,DXGI_FORMAT_R8_SINT
        };
        constexpr auto readsWrites=D3D12DDI_FORMAT_SUPPORT_UAV_READS|D3D12DDI_FORMAT_SUPPORT_UAV_WRITES;
        for(const auto format:required){
            FormatInfo info{};
            if(FAILED(adapter->queryTransport.queryFormatInfo(format,info)))return false;
            if(!info.pixelFormat||!(info.properties&0x10000u)||(legalFormatFlags(format)&readsWrites)!=readsWrites){
                adapter->typedUavFormatsKnown=true;
                return false;
            }
        }
        adapter->typedUavFormatsAvailable=true;
        adapter->typedUavFormatsKnown=true;
        return true;
    };
    const auto pipelineLevel=[&]{
        std::lock_guard<std::mutex> guard(adapter->queryMutex);
        auto &transport=adapter->queryTransport;
        if(FAILED(transport.open()))return D3D12DDI_3DPIPELINELEVEL_11_0;
        bool unified=false,tiled=false;std::uint64_t maximum=0,features=0;
        const bool projected=projectionAvailable();
        if(FAILED(transport.queryDeviceInfo(unified,maximum,tiled,&features)))
            return projected?D3D12DDI_3DPIPELINELEVEL_11_1:D3D12DDI_3DPIPELINELEVEL_11_0;
        constexpr auto native=NativeFeatureTargetIndependentRasterization|NativeFeatureLogicOperation;
        if(!projected&&(!transport.sampleBroadcastSupported()||(features&native)!=native))
            return D3D12DDI_3DPIPELINELEVEL_11_0;
        if(!transport.tiledResourcesTier2(features)||!(features&NativeFeatureSamplerReduction)||
            !(features&(NativeFeatureDxilShaders|NativeFeatureShaderModel60))||
            (!(features&NativeFeaturePointMipReduction)&&!transport.pointMipReductionSupported())||
            !typedUavFormatsAvailable())return D3D12DDI_3DPIPELINELEVEL_11_1;
        return D3D12DDI_3DPIPELINELEVEL_12_0;
    };
    auto nativeFeatures=[&](std::uint64_t &features){
        std::lock_guard<std::mutex> guard(adapter->queryMutex);
        bool unified=false,tiled=false;std::uint64_t maximum=0;
        auto status=adapter->queryTransport.open();
        if(SUCCEEDED(status))status=adapter->queryTransport.queryDeviceInfo(unified,maximum,tiled,&features);
        return status;
    };
    if (caps->Type == D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE) {
        D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041 value{};
        value.IOCoherent = TRUE;
        return storeCaps(*caps, value);
    }
    if (caps->Type == D3D12DDICAPS_TYPE_ARCHITECTURE_INFO)
        return storeCaps(*caps, D3D12DDI_ARCHITECTURE_INFO_DATA{});
    if (caps->Type == D3D12DDICAPS_TYPE_GPUVA_CAPS) {
        std::lock_guard<std::mutex> guard(adapter->queryMutex);
        bool unified = false, tiled = false;
        std::uint64_t maximum = 0;
        auto status = adapter->queryTransport.open();
        if (SUCCEEDED(status))
            status = adapter->queryTransport.queryDeviceInfo(unified, maximum, tiled);
        if (FAILED(status))
            return status;
        UINT bits = 0;
        for (auto size = maximum; size; size >>= 1)
            ++bits;
        return storeCaps(*caps, D3D12DDI_GPUVA_CAPS_0004{bits});
    }
    switch (caps->Type) {
    case D3D12DDICAPS_TYPE_0022_TEXTURE_LAYOUT: {
        // This cap has two actual WDK queries. The 20-byte query gives
        // counts; the 72-byte query asks for the layout's 18 swizzle
        // patterns. CResource::GetSubresourceCachedSwizzler fails with
        // E_OUTOFMEMORY when the latter query is rejected. Our CPU-
        // visible texture is a true buffer-backed linear Metal texture;
        // expose those rows with the SDK's standard row-major pattern.
        // Private native textures never expose CPU-addressable storage.
        if(caps->DataSize==18*sizeof(D3D12DDI_SWIZZLE_PATTERN)){
            const auto *index=static_cast<const UINT *>(caps->pInfo);
            if(!index||*index!=0)return E_INVALIDARG;
            std::array<D3D12DDI_SWIZZLE_PATTERN,18> patterns{};
            patterns.fill(D3D12DDI_SP_ROW_MAJOR);
            return storeCaps(*caps,patterns);
        }
        D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 value{};
        value.DeviceDependentLayoutCount = 1;
        return storeCaps(*caps, value);
    }
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT_SETS: {
        // Buffer placements use the public D3D12 copy-footprint alignment;
        // the native blit path accepts all supported format element sizes
        // with the same alignment and a tightly packed depth pitch. This is
        // independent of SupportRowMajorTexture (linear render/sample images).
        const auto *info = static_cast<const UINT *>(caps->pInfo);
        if (!info || info[0] != D3D12DDI_TL_ROW_MAJOR ||
            info[1] > D3D12DDI_FUNCUNIT_COPY_DST)
            return E_INVALIDARG;
        D3D12DDI_ROW_MAJOR_LAYOUT_CAPS value{};
        // A single element-size range, terminated by a zero second range.
        // These are also the runtime's default mandatory alignments.
        value.SubCaps[0] = {UINT16_MAX, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,
            D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
        value.Flags = D3D12DDI_ROW_MAJOR_LAYOUT_FLAG_NONE;
        traceDdi("RowMajorLayout",info[1],UINT64(value.SubCaps[0].BaseOffsetAlignment) << 32 |
            value.SubCaps[0].PitchAlignment);
        return storeCaps(*caps,value);
    }
    case D3D12DDICAPS_TYPE_3DPIPELINESUPPORT:
        return storeCaps(*caps,pipelineLevel());
    case D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1: {
        if (caps->DataSize != sizeof(D3D12DDI_3DPIPELINESUPPORT1_DATA_0081))
            return E_INVALIDARG;
        auto value = *static_cast<D3D12DDI_3DPIPELINESUPPORT1_DATA_0081 *>(caps->pData);
        value.MaximumDriverSupportedFeatureLevel = pipelineLevel();
        traceDdi("PipelineSupport1",value.HighestRuntimeSupportedFeatureLevel,value.MaximumDriverSupportedFeatureLevel);
        return storeCaps(*caps, value);
    }
    case D3D12DDICAPS_TYPE_SAMPLER_FEEDBACK_0073: {
        if(caps->DataSize!=sizeof(D3D12DDICAPS_SAMPLER_FEEDBACK_CAPS_0073))return E_INVALIDARG;
        std::uint64_t features=0;
        const auto status=nativeFeatures(features);
        if(FAILED(status))return status;
        if(!(features&NativeFeatureSamplerFeedback))return E_NOTIMPL;
        auto value=*static_cast<D3D12DDICAPS_SAMPLER_FEEDBACK_CAPS_0073 *>(caps->pData);
        if(value.Desc.Type>D3D12DDI_SHADING_RATE_COMBINER_0073_TILED||
            value.TargetedResource.Height>UINT32_MAX)return E_INVALIDARG;
        TextureDescription description{value.TargetedResource.Width,static_cast<UINT>(value.TargetedResource.Height),
            3,value.Desc.Type==D3D12DDI_SHADING_RATE_COMBINER_0073_MINLOD?189u:190u,
            value.TargetedResource.DepthOrArraySize,value.TargetedResource.MipLevels,1,0,0,4};
        description.feedbackRegionWidth=value.Desc.LODRegion.Width;
        description.feedbackRegionHeight=value.Desc.LODRegion.Height;
        FeedbackMapLayout map{};
        if(!feedbackMapLayout(description,map))return E_INVALIDARG;
        value.FeedbackMapSize={map.mapWidth(),map.mapHeight()};
        return storeCaps(*caps,value);
    }
    case D3D12DDICAPS_TYPE_D3D12_OPTIONS: {
        std::uint64_t features=0;const auto status=nativeFeatures(features);
        if(FAILED(status))return status;
        D3D12DDI_D3D12_OPTIONS_DATA_0089 value{};
        value.ResourceBindingTier = D3D12DDI_RESOURCE_BINDING_TIER_3;
        value.ResourceHeapTier = D3D12DDI_RESOURCE_HEAP_TIER_2;
        value.RenderPassTier = D3D12DDI_RENDER_PASS_TIER_1;
        traceDdi("NativeRenderPassTier",UINT(value.RenderPassTier),caps->DataSize);
        if(features&NativeFeatureSparseResources){
            std::lock_guard<std::mutex> guard(adapter->queryMutex);
            value.TiledResourcesTier=adapter->queryTransport.tiledResourcesTier2(features)?
                D3D12DDI_TILED_RESOURCES_TIER_2:D3D12DDI_TILED_RESOURCES_TIER_1;
        }
        value.OutputMergerLogicOp=(features&NativeFeatureLogicOperation)!=0;
        value.DepthBoundsTestSupported=(features&NativeFeatureDepthBounds)!=0;
        if(features&NativeFeatureSamplePositions)
            value.ProgrammableSamplePositionsTier=D3D12DDI_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_1;
        value.CopyQueueTimestampQueriesSupported=(features&NativeFeatureTimestampQueries)!=0;
        value.BarycentricsSupported=(features&NativeFeatureBarycentrics)!=0;
        value.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation=(features&NativeFeatureViewportLayerIndex)!=0;
        if(features&NativeFeatureMeshShaders){
            value.MeshShaderTier=D3D12DDI_MESH_SHADER_TIER_1;
            std::lock_guard<std::mutex> guard(adapter->queryMutex);
            value.MSPrimitivesPipelineStatisticIncludesCulledPrimitives=adapter->queryTransport.meshCullStatisticsCaptureSupported();
        }
        if(features&NativeFeatureRaytracing11)value.RaytracingTier=D3D12DDI_RAYTRACING_TIER_1_1;
        else if(features&NativeFeatureRaytracing)value.RaytracingTier=D3D12DDI_RAYTRACING_TIER_1_0;
        if(features&NativeFeatureViewInstancing)value.ViewInstancingTier=D3D12DDI_VIEW_INSTANCING_TIER_1;
        value.WriteBufferImmediateQueueFlags = static_cast<D3D12DDI_COMMAND_QUEUE_FLAGS>(
            D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
        if(features&NativeFeatureSamplerFeedback)value.SamplerFeedbackTier=D3D12DDI_SAMPLER_FEEDBACK_TIER_0_9;
        value.EnhancedBarriersSupported=TRUE;
        traceDdi("NativeOptions",features,(std::uint64_t(value.ResourceBindingTier)<<32)|value.ResourceHeapTier);
        if(caps->DataSize==sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0086)){
            D3D12DDI_D3D12_OPTIONS_DATA_0086 old{};
            static_assert(offsetof(D3D12DDI_D3D12_OPTIONS_DATA_0089,EnhancedBarriersSupported)==sizeof(old));
            std::memcpy(&old,&value,sizeof(old));return storeCaps(*caps,old);
        }
        return storeCaps(*caps, value);
    }
    case D3D12DDICAPS_TYPE_QUERY_META_COMMAND_CAPS_0061: {
        std::uint64_t features=0;const auto status=nativeFeatures(features);
        return FAILED(status)?status:queryMetaCommand(*caps,(features&NativeFeatureGDeflate)!=0);
    }
    case D3D12DDICAPS_TYPE_OPTIONS_0090: {
        D3D12DDI_OPTIONS_DATA_0090 value{};
        value.RelaxedFormatCastingSupported=TRUE;
        return storeCaps(*caps,value);
    }
    case D3D12DDICAPS_TYPE_OPTIONS_0091: {
        std::uint64_t features=0;const auto status=nativeFeatures(features);
        if(FAILED(status))return status;
        D3D12DDI_OPTIONS_DATA_0091 value{};
        value.UnrestrictedBufferTextureCopyPitchSupported=(features&NativeFeatureUnrestrictedCopyPitch)!=0;
        value.UnrestrictedVertexElementAlignmentSupported=(features&NativeFeatureUnrestrictedVertexAlignment)!=0;
        value.InvertedViewportDepthFlipsZSupported=(features&NativeFeatureInvertedViewportDepth)!=0;
        value.InvertedViewportHeightFlipsYSupported=(features&NativeFeatureInvertedViewportHeight)!=0;
        return storeCaps(*caps,value);
    }
    case D3D12DDICAPS_TYPE_OPTIONS_0093: {
        std::uint64_t features=0;const auto status=nativeFeatures(features);
        if(FAILED(status))return status;
        D3D12DDI_OPTIONS_DATA_0093 value{};
        value.AdvancedTextureOpsSupported=(features&NativeFeatureAdvancedTextureOps)!=0;
        value.WriteableMSAATexturesSupported=(features&NativeFeatureWritableMultisample)!=0;
        return storeCaps(*caps,value);
    }
    case D3D12DDICAPS_TYPE_OPTIONS_0098:
        return storeCaps(*caps,D3D12DDI_OPTIONS_DATA_0098{});
    case D3D12DDICAPS_TYPE_OPTIONS_0101:
        return storeCaps(*caps,D3D12DDI_OPTIONS_DATA_0101{});
    case D3D12DDICAPS_TYPE_OPTIONS_0102: {
        std::lock_guard<std::mutex> guard(adapter->queryMutex);
        const auto status=adapter->queryTransport.open();
        if(FAILED(status))return status;
        if(!adapter->queryTransport.interface102Supported())return DXGI_ERROR_UNSUPPORTED;
        D3D12DDI_OPTIONS_DATA_0102 value{};
        value.SupportedSampleCountsWithNoOutputs=adapter->queryTransport.noOutputSampleCounts();
        if(projectionAvailable())value.SupportedSampleCountsWithNoOutputs|=projectedRasterSamples;
        value.MaxSamplerDescriptorHeapSize=adapter->queryTransport.samplerHeapCapacity();
        value.MaxSamplerDescriptorHeapSizeWithStaticSamplers=adapter->queryTransport.samplerHeapCapacity(true);
        value.MaxViewDescriptorHeapSize=D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2;
        return storeCaps(*caps,value);
    }
    case D3D12DDICAPS_TYPE_OPTIONS1_0103: {
        std::lock_guard<std::mutex> guard(adapter->queryMutex);
        const auto status=adapter->queryTransport.open();
        if(FAILED(status))return status;
        D3D12DDI_OPTIONS_DATA_0103 value{};
        if(adapter->queryTransport.workGraphsSupported())value.WorkGraphsTier=D3D12DDI_WORK_GRAPHS_TIER_1_0;
        return storeCaps(*caps,value);
    }
    case D3D12DDICAPS_TYPE_0103_WAVE_MMA: {
        if(caps->DataSize!=sizeof(D3D12DDI_WAVE_MMA_DATA_0103))return E_INVALIDARG;
        auto value=*static_cast<const D3D12DDI_WAVE_MMA_DATA_0103 *>(caps->pData);
        value.Supported=FALSE;
        value.K=0;
        value.AccumDataTypes=D3D12DDI_WAVE_MMA_ACCUM_DATATYPE_NONE;
        value.RequiredWaveLaneCountMin=value.RequiredWaveLaneCountMax=0;
        return storeCaps(*caps,value);
    }
    case D3D12DDI_FEATURE_D3D12_PREDICATION_106:
    case D3D12DDI_FEATURE_PLACED_RESOURCE_SUPPORT_INFO_106:
    case D3D12DDI_FEATURE_HARDWARE_COPY_106:
        return E_NOTIMPL;
    case D3D12DDICAPS_TYPE_OPTIONS_0109:
        return storeCaps(*caps,D3D12DDI_OPTIONS_DATA_0109{D3D12DDI_RECREATE_AT_TIER_NOT_SUPPORTED});
    case D3D12DDICAPS_TYPE_OPTIONS_0110: {
        std::lock_guard<std::mutex> guard(adapter->queryMutex);
        const auto status=adapter->queryTransport.open();
        if(FAILED(status))return status;
        return storeCaps(*caps,D3D12DDI_OPTIONS_DATA_0110{adapter->queryTransport.indirectIncrementingConstantSupported()?
            D3D12DDI_EXECUTE_INDIRECT_TIER_1_1:D3D12DDI_EXECUTE_INDIRECT_TIER_1_0});
    }
#if defined(D3D12DDI_BUILD_VERSION_0111)
    case D3D12DDICAPS_TYPE_TIGHT_ALIGNMENT_TIER_0111: {
        std::lock_guard<std::mutex> guard(adapter->queryMutex);
        const auto status=adapter->queryTransport.open();
        if(FAILED(status))return status;
        return storeCaps(*caps,D3D12DDI_TIGHT_ALIGNMENT_TIER_DATA_0111{
            adapter->queryTransport.tightAlignmentSupported()?D3D12DDI_TIGHT_ALIGNMENT_TIER_1:D3D12DDI_TIGHT_ALIGNMENT_TIER_NOT_SUPPORTED});
    }
    case D3D12DDICAPS_TYPE_GUID_TEXTURE_LAYOUT_TIER_0111:
        return storeCaps(*caps,D3D12DDI_GUID_TEXTURE_LAYOUT_TIER_DATA_0111{D3D12DDI_GUID_TEXTURE_LAYOUT_TIER_NOT_SUPPORTED});
    case D3D12DDICAPS_TYPE_GUID_TEXTURE_LAYOUT_GUID_SUPPORT_0111: {
        if(caps->DataSize!=sizeof(D3D12DDI_GUID_TEXTURE_LAYOUT_GUID_SUPPORT_DATA_0111))return E_INVALIDARG;
        auto value=*static_cast<const D3D12DDI_GUID_TEXTURE_LAYOUT_GUID_SUPPORT_DATA_0111 *>(caps->pData);
        value.GuidSupported=FALSE;return storeCaps(*caps,value);
    }
#endif
#if defined(D3D12DDI_BUILD_VERSION_0118)
    case D3D12DDICAPS_TYPE_0112_NATIVE_FENCE_SUPPORT:
        return storeCaps(*caps,D3D12DDICAPS_NATIVE_FENCE_SUPPORT_DATA_0112{FALSE});
    case D3D12DDI_APPLICATION_SPECIFIC_DRIVER_STATE_113:
        return storeCaps(*caps,D3D12DDI_FEATURE_DATA_APPLICATION_SPECIFIC_DRIVER_STATE_113{FALSE});
    case D3D12DDICAPS_TYPE_OPTIONS_0118:
        return storeCaps(*caps,D3D12DDI_OPTIONS_DATA_0118{FALSE});
#endif
    case D3D12DDICAPS_TYPE_SHADER_MODEL_6_8_OPTIONS_0110: {
        std::uint64_t features=0;const auto status=nativeFeatures(features);
        if(FAILED(status))return status;
        std::lock_guard<std::mutex> guard(adapter->queryMutex);
        const BOOL supported=adapter->queryTransport.interface110Supported()&&
            (features&(NativeFeatureDxilShaders|NativeFeatureShaderModel67));
        const BOOL comparison=supported&&adapter->queryTransport.samplerFeedbackSupported()&&
            ((features&NativeFeatureSparseResidency)||
             (adapter->queryTransport.sparseResidencySupported()&&adapter->queryTransport.samplerMetadataSupported()));
        return storeCaps(*caps,D3D12DDI_SHADER_MODEL_6_8_OPTIONS_0110{comparison,supported});
    }
    case D3D12DDICAPS_TYPE_SHADER: {
        std::uint64_t features=0;const auto status=nativeFeatures(features);
        if(FAILED(status))return status;
        D3D12DDI_SHADER_CAPS_0084 value{};
        if(features&(NativeFeatureDxilShaders|NativeFeatureShaderModel60)){
            {
                std::lock_guard<std::mutex> guard(adapter->queryMutex);
                value.TypedUAVLoadAdditionalFormats=typedUavFormatsAvailable();
            }
            value.WaveOps=TRUE;
            value.WaveLaneCountMin=value.WaveLaneCountMax=32;
            value.TotalLaneCount=1024;
        }
        if(features&NativeFeatureDxilShaders)value.MinPrecision=D3D12DDI_SHADER_MIN_PRECISION_16_BIT;
        if(features&NativeFeatureMeshShaders)
            value.DerivativesInMeshAndAmplificationShaders=(features&NativeFeatureMeshDerivatives)!=0;
        if(features&(NativeFeatureDxilShaders|NativeFeatureShaderModel66)){
            value.AtomicInt64OnTypedResource=(features&NativeFeatureAtomic64Typed)!=0;
            value.AtomicInt64OnGroupShared=(features&NativeFeatureAtomic64Group)!=0;
            value.AtomicInt64OnDescriptorHeapResource=(features&NativeFeatureAtomic64Heap)!=0;
        }
        if (adapter->queryTransport.waveWidth()) {
            value.WaveLaneCountMin = value.WaveLaneCountMax = adapter->queryTransport.waveWidth();
            value.TotalLaneCount = adapter->queryTransport.totalLanes();
        }
        value.Native16BitOps=(features&(NativeFeatureDxilShaders|NativeFeatureArithmetic16))!=0;
        value.Int64Ops=(features&(NativeFeatureDxilShaders|NativeFeatureInt64Arithmetic))!=0;
        value.DoubleOps=(features&NativeFeatureDoubleArithmetic)!=0;
        value.ShaderSpecifiedStencilRef=(features&(NativeFeatureDxilShaders|NativeFeatureStencilExport))!=0;
        value.ROVs=(features&NativeFeatureRasterOrderGroups)!=0;
        traceDdi("NativeShaderCaps",features,(std::uint64_t(value.WaveLaneCountMin)<<32)|value.WaveLaneCountMax);
        return storeCaps(*caps,value);
    }
    case D3D12DDICAPS_TYPE_0011_SHADER_MODELS: {
        if (caps->DataSize != sizeof(D3D12DDI_D3D12_SHADER_MODELS_DATA_0011))
            return E_INVALIDARG;
        auto &value = *static_cast<D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *>(caps->pData);
        if (!value.pNumShaderModelsSupported)
            return E_INVALIDARG;
        std::uint64_t features=0;const auto status=nativeFeatures(features);
        if(FAILED(status))return status;
        std::lock_guard<std::mutex> guard(adapter->queryMutex);
        const UINT count=(features&(NativeFeatureDxilShaders|NativeFeatureShaderModel67))?
            static_cast<UINT>(std::size(shaderModels)-(adapter->queryTransport.interface110Supported()?0:1)):
            (features&NativeFeatureShaderModel66)?8:
            (features&NativeFeatureShaderModel65)?7:(features&NativeFeatureShaderModel64)?6:
            (features&NativeFeatureArithmetic16)?4:(features&NativeFeatureShaderModel61)?3:(features&NativeFeatureShaderModel60)?2:1;
        if (!value.pShaderModelsSupported) {
            *value.pNumShaderModelsSupported = count;
            return S_OK;
        }
        if (*value.pNumShaderModelsSupported < count)
            return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        std::memcpy(value.pShaderModelsSupported,shaderModels,count*sizeof(shaderModels[0]));
        *value.pNumShaderModelsSupported = count;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES:
    case D3D12DDICAPS_TYPE_0033_ADAPTER_COMPUTE_ONLY:
    case D3D12DDICAPS_TYPE_EXECUTECOMMANDLISTS_PARALLELISM:
    case D3D12DDICAPS_TYPE_0073_SUPPORT_BATCHED_MARKERS:
        return storeCaps(*caps, BOOL(FALSE));
    case D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY:
        return storeCaps(*caps, D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023{});
    case D3D12DDICAPS_TYPE_0050_HARDWARE_SCHEDULING_CAPS:
        return storeCaps(*caps, D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050{});
    case D3D12DDICAPS_TYPE_0074_PROTECTED_RESOURCE_SESSION_TYPE_COUNT:
        return storeCaps(*caps, UINT(0));
    default:
        return DXGI_ERROR_UNSUPPORTED;
    }
}

HRESULT APIENTRY getCaps(D3D12DDI_HADAPTER handle, const D3D12DDIARG_GETCAPS *caps)
{
    const auto type = caps ? static_cast<UINT>(caps->Type) : 0;
    const auto bytes = caps ? caps->DataSize : 0;
    traceDdi("GetCaps.enter", type, bytes);
    const auto status = getCapsImpl(handle, caps);
    traceDdi("GetCaps.exit", type, bytes, status);
    return status;
}

void APIENTRY checkFormat(D3D12DDI_HDEVICE handle, DXGI_FORMAT format, UINT *support)
{
    if (!support)
        return;
    *support = 0;
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device)
        return;
    FormatInfo info{};
    const auto status = device->queryFormat(format, info);
    if (FAILED(status)) {
        device->error(status);
        return;
    }
    if (!info.pixelFormat && !info.depthStencilFormat){
        // WDK's only explicit unsupported-format marker is XR bias.
        if(format==DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM)
            *support=D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
        traceDdi("CheckFormat",format,*support);
        return;
    }
    const auto properties = info.properties;
    if (properties & 0x800)
        *support |= D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE;
    if (properties & 0x1000)
        *support |= D3D12DDI_FORMAT_SUPPORT_RENDERTARGET;
    if (properties & 0x2000)
        *support |= D3D12DDI_FORMAT_SUPPORT_BLENDABLE;
    if((properties&0xf0)&&(properties&0x1000))
        *support|=D3D12DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;
    if (info.sampleCounts & ~3u) {
        *support |= D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET |
                    D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
    }
    if (info.textureBufferFormat&&!(properties&8))
        *support |= D3D12DDI_FORMAT_SUPPORT_BUFFER;
    if (info.vertexFormat&&!(properties&8))
        *support |= D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
    if(info.tiled)*support|=D3D12DDI_FORMAT_SUPPORT_TILED;
    if (properties & 0x10000)
        *support |= D3D12DDI_FORMAT_SUPPORT_UAV_WRITES | D3D12DDI_FORMAT_SUPPORT_UAV_READS;
    if (info.pixelFormat)
        *support |= D3D12DDI_FORMAT_SUPPORT_SHADER_GATHER;
    // Native storage capability is not permission for a typed
    // view to be used in a disallowed Windows API role. The runtime
    // validates canonical format families and each typed alias.
    *support&=legalFormatFlags(format,device->interfaceVersion>=D3D12DDI_SUPPORTED_0107);
    if (format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010) {
        if (nativeVideoFeatureVersion(*device))
            *support |= D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT | D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT;
    } else if (hevcSurfaceChroma(format) != 1 && nativeVideoFeatureVersion(*device) &&
               (device->nativeVideoFeatures & VideoCodecYuv420Processing)) {
        *support |= D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT;
    }
    if ((format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010 || hevcSurfaceChroma(format) != 1) &&
        nativeDecodeFormat(*device, format)) *support |= D3D12DDI_FORMAT_SUPPORT_DECODER_OUTPUT;
    if ((format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010 || hevcSurfaceChroma(format) != 1) &&
        nativeEncodeFormat(*device, format)) *support |= D3D12DDI_FORMAT_SUPPORT_VIDEO_ENCODER;
    traceDdi("CheckFormat",format,*support);
}

void APIENTRY checkMultisample(D3D12DDI_HDEVICE handle, DXGI_FORMAT format, UINT count,
    D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS flags, UINT *levels)
{
    if (!levels)
        return;
    *levels = 0;
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !count || count >= 32 ||
        (flags!=D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAG_NONE&&
        flags!=D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAG_TILED_RESOURCE)){
        traceDdi("CheckMultisample",format,(std::uint64_t(count)<<32)|(std::uint64_t(flags)<<16));
        return;
    }
    FormatInfo info{};
    const auto status = device->queryFormat(format, info);
    if (SUCCEEDED(status)){
        // UNKNOWN queries native attachment-less raster capability, not
        // a format record. Tiled resources require actual native layout
        // support; the multisampled tile-copy path is not yet complete.
        const auto legal=legalFormatFlags(format,device->interfaceVersion>=D3D12DDI_SUPPORTED_0107);
        *levels = flags==D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAG_TILED_RESOURCE?
            UINT(count==1&&info.tiled&&(legal&D3D12DDI_FORMAT_SUPPORT_TILED)):
            (count==1||format==DXGI_FORMAT_UNKNOWN||(legal&D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET))?
                ((info.sampleCounts >> count) & 1u):0u;
    }
    else
        device->error(status);
    // Successful non-power-of-two probes produce thousands of repetitive
    // disk writes during runtime device validation. Keep the meaningful
    // sample-count inventory and every failed query, without hot-path I/O.
    if (FAILED(status) || !(count & (count - 1)))
        traceDdi("CheckMultisample",format,(std::uint64_t(count)<<32)|(std::uint64_t(flags)<<16)|*levels,status);
}

UINT APIENTRY implicitAdapterMask(D3D12DDI_HDEVICE handle)
{
    traceDdi("GetImplicitPhysicalAdapterMask",handle.pDrvPrivate?1u:0u);
    return handle.pDrvPrivate ? 1u : 0u;
}

void APIENTRY queryNodeMap(D3D12DDI_HDEVICE handle, UINT adapters, UINT *map)
{
    traceDdi("QueryNodeMap",adapters,map!=nullptr);
    if (!handle.pDrvPrivate || !map)
        return;
    for (UINT index = 0; index < adapters; ++index)
        map[index] = index ? D3D12DDI_NODE_MAP_HIDE_NODE : 0;
}

SIZE_T APIENTRY queueSize0050(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *args)
{
    if (!args || args->SchedulingGroup.pDrvPrivate)
        return 0;
    D3D12DDIARG_CREATECOMMANDQUEUE_0023 projected{args->QueueFlags, args->NodeMask, args->QueueCreationFlags};
    return queueSize(handle, &projected);
}

HRESULT APIENTRY createQueue0050(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *args,
    D3D12DDI_HCOMMANDQUEUE queue, D3D12DDI_HRTCOMMANDQUEUE runtime)
{
    if (!args || args->SchedulingGroup.pDrvPrivate)
        return E_NOTIMPL;
    D3D12DDIARG_CREATECOMMANDQUEUE_0023 projected{args->QueueFlags, args->NodeMask, args->QueueCreationFlags};
    return createQueue(handle, &projected, queue, runtime);
}

HRESULT APIENTRY extendedFeatures96(D3D12DDI_HDEVICE handle,D3D12DDI_FEATURE_0020 highest,UINT32 *count,D3D12DDI_FEATURE_0020 *features)
{
    traceDdi("GetSupportedExtendedFeatures",count&&features?*count:0,features!=nullptr);
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !count) return E_INVALIDARG;
    D3D12DDI_FEATURE_0020 available[3]{};
    UINT size = 0;
    if (highest >= D3D12DDI_FEATURE_0020_VIDEO && nativeVideoFeatureVersion(*device))
        available[size++] = D3D12DDI_FEATURE_0020_VIDEO;
    if (highest >= D3D12DDI_FEATURE_0021_SHADERCACHING)
        available[size++] = D3D12DDI_FEATURE_0021_SHADERCACHING;
    if (highest >= D3D12DDI_FEATURE_0043_RENDER_PASS)
        available[size++] = D3D12DDI_FEATURE_0043_RENDER_PASS;
    if (features) {
        if (*count < size) return E_INVALIDARG;
        std::copy_n(available, size, features);
    }
    *count = size;
    return S_OK;
}

HRESULT APIENTRY extendedFeatures(D3D12DDI_HDEVICE handle,UINT32 *count,D3D12DDI_FEATURE_0020 *features)
{
    return extendedFeatures96(handle,D3D12DDI_FEATURE_0043_RENDER_PASS,count,features);
}

HRESULT APIENTRY extendedFeatureVersions(D3D12DDI_HDEVICE handle,D3D12DDI_FEATURE_0020 feature,
    UINT32 *count,UINT32 *versions)
{
    traceDdi("GetSupportedExtendedFeatureVersions",UINT(feature),count&&versions?*count:0);
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !count) return E_INVALIDARG;
    UINT version = 0;
    if (feature == D3D12DDI_FEATURE_0043_RENDER_PASS) version = D3D12DDI_FEATURE_VERSION_RENDER_PASS_0053_0;
    else if (feature == D3D12DDI_FEATURE_0021_SHADERCACHING) version = D3D12DDI_FEATURE_VERSION_SHADERCACHE_0021_0;
    else if (feature == D3D12DDI_FEATURE_0020_VIDEO) version = nativeVideoFeatureVersion(*device);
    if (!version) return E_INVALIDARG;
    const bool olderVideo = feature == D3D12DDI_FEATURE_0020_VIDEO &&
        version > D3D12DDI_FEATURE_VERSION_VIDEO_0094_0;
    const UINT size = olderVideo ? 2u : 1u;
    if(versions){
        if(*count < size)return E_INVALIDARG;
        versions[0]=version;
        if (olderVideo) versions[1]=D3D12DDI_FEATURE_VERSION_VIDEO_0094_0;
    }
    *count=size;return S_OK;
}

HRESULT APIENTRY enableExtendedFeature(D3D12DDI_HDEVICE handle,D3D12DDI_FEATURE_0020 feature,UINT32 version)
{
    traceDdi("EnableExtendedFeature",UINT(feature),version);
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device) return E_INVALIDARG;
    if (feature == D3D12DDI_FEATURE_0043_RENDER_PASS && version == D3D12DDI_FEATURE_VERSION_RENDER_PASS_0053_0)
        return S_OK;
    if (feature == D3D12DDI_FEATURE_0020_VIDEO) {
        const UINT native = nativeVideoFeatureVersion(*device);
        if (native && (version == native || version == D3D12DDI_FEATURE_VERSION_VIDEO_0094_0)) {
            device->enabledVideoVersion = version;
            return S_OK;
        }
    }
    if(feature==D3D12DDI_FEATURE_0021_SHADERCACHING&&version==D3D12DDI_FEATURE_VERSION_SHADERCACHE_0021_0){
        std::lock_guard<std::mutex> lock(device->shaderCacheMutex);
        device->shaderCacheEnabled=true;
        return S_OK;
    }
    return E_INVALIDARG;
}

HRESULT APIENTRY setExtendedFeatureCallbacks(D3D12DDI_HDEVICE handle,D3D12DDI_TABLE_TYPE table,
    const void *callbacks,SIZE_T bytes)
{
    auto *device=static_cast<Device *>(handle.pDrvPrivate);
    if(!device||table!=D3D12DDI_TABLE_TYPE_0021_SHADERCACHE_CALLBACKS||!callbacks||
        bytes!=sizeof(D3D12DDI_SHADERCACHE_CALLBACKS_0021))return E_INVALIDARG;
    D3D12DDI_SHADERCACHE_CALLBACKS_0021 cache{};
    std::memcpy(&cache,callbacks,sizeof(cache));
    if(!cache.pfnShaderCacheGetValueCb||!cache.pfnShaderCacheStoreValueCb)return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(device->shaderCacheMutex);
    device->shaderCacheCallbacks=cache;
    return S_OK;
}

HRESULT APIENTRY optionalTables(D3D12DDI_HADAPTER handle, UINT32 *count, D3D12DDI_TABLE_REQUEST *tables)
{
    traceDdi("GetOptionalDDITables",count&&tables?*count:0,tables!=nullptr);
    if (!handle.pDrvPrivate || !count)
        return E_INVALIDARG;
    *count=0;return S_OK;
}

#include "ddi-tables.inc"

template<class Table>
HRESULT publish(void *output, SIZE_T bytes, const Table &table)
{
    if (bytes != sizeof(Table))
        return DXGI_ERROR_UNSUPPORTED;
    std::memcpy(output, &table, sizeof(Table));
    return S_OK;
}

template<class List> void unavailableVideoExtensions(List &table)
{
    setUnavailable(table.pfnInitializeVideoExtensionCommand);
    setUnavailable(table.pfnExecuteVideoExtensionCommand);
}

HRESULT fillTableImpl(D3D12DDI_HADAPTER handle, D3D12DDI_TABLE_TYPE type, void *out,
    SIZE_T bytes, UINT index, D3D12DDI_HRTTABLE runtime)
{
    auto *adapter = static_cast<Adapter *>(handle.pDrvPrivate);
    if (!adapter || !out)
        return E_INVALIDARG;
    switch (type) {
    case D3D12DDI_TABLE_TYPE_DEVICE_CORE:
#if defined(D3D12DDI_BUILD_VERSION_0111)
#if defined(D3D12DDI_BUILD_VERSION_0118)
        if(adapter->selectedVersion.load()>=D3D12DDI_SUPPORTED_0116)return publish(out,bytes,deviceTable116());
        if(adapter->selectedVersion.load()>=D3D12DDI_SUPPORTED_0113)return publish(out,bytes,deviceTable113());
        if(adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0112)return publish(out,bytes,deviceTable112());
#endif
        if(adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0111)return publish(out,bytes,deviceTable111());
#endif
        if(adapter->selectedVersion.load()>=D3D12DDI_SUPPORTED_0109)return publish(out,bytes,deviceTable109());
        if(adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0108)return publish(out,bytes,deviceTable108());
        if(interface102Family(adapter->selectedVersion.load()))return publish(out,bytes,deviceTable102());
        if(adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0101||adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0100)return publish(out,bytes,deviceTable100());
        if(adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0099)return publish(out,bytes,deviceTable99());
        if(adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0098||adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0097||adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0096)return publish(out,bytes,deviceTable96());
        return adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0095?
            publish(out,bytes,deviceTable95()):publish(out,bytes,deviceTable());
    case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D:
        return publish(out, bytes, queueTable());
    case D3D12DDI_TABLE_TYPE_0020_DEVICE_VIDEO: {
        auto table = videoDeviceTable();
        setUnavailable(table.pfnCalcPrivateVideoMotionEstimatorSize);
        setUnavailable(table.pfnCreateVideoMotionEstimator);
        setUnavailable(table.pfnDestroyVideoMotionEstimator);
        setUnavailable(table.pfnCalcPrivateVideoMotionVectorHeapSize);
        setUnavailable(table.pfnCreateVideoMotionVectorHeap);
        setUnavailable(table.pfnDestroyVideoMotionVectorHeap);
        setUnavailable(table.pfnCalcPrivateVideoExtensionCommandSize);
        setUnavailable(table.pfnCreateVideoExtensionCommand);
        setUnavailable(table.pfnDestroyVideoExtensionCommand);
        setUnavailable(table.pfnExecuteDeviceVideoExtensionCommand);
        installEncoder(table);
        return publish(out, bytes, table);
    }
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_DECODE:
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_PROCESS:
    case D3D12DDI_TABLE_TYPE_0053_COMMAND_QUEUE_VIDEO_ENCODE:
        return publish(out, bytes, videoQueueTable());
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_DECODE: {
        auto table = videoDecodeTable();
        unavailableVideoExtensions(table);
        const auto status = publish(out, bytes, table);
        if (SUCCEEDED(status)) {
            std::lock_guard<std::mutex> guard(adapter->tables->mutex);
            adapter->tables->videoDecodeList = runtime;
        }
        return status;
    }
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_PROCESS: {
        auto table = videoProcessTable();
        unavailableVideoExtensions(table);
        const auto status = publish(out, bytes, table);
        if (SUCCEEDED(status)) {
            std::lock_guard<std::mutex> guard(adapter->tables->mutex);
            adapter->tables->videoProcessList = runtime;
        }
        return status;
    }
    case D3D12DDI_TABLE_TYPE_0053_COMMAND_LIST_VIDEO_ENCODE: {
        auto table = videoEncodeTable();
        unavailableVideoExtensions(table);
        setUnavailable(table.pfnEstimateMotion);
        setUnavailable(table.pfnResolveVideoMotionVectorHeap);
        installEncoder(table);
        const auto status = publish(out, bytes, table);
        if (SUCCEEDED(status)) {
            std::lock_guard<std::mutex> guard(adapter->tables->mutex);
            adapter->tables->videoEncodeList = runtime;
        }
        return status;
    }
    case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D: {
        if (index >= adapter->tables->commandLists.size())
            return DXGI_ERROR_UNSUPPORTED;
        auto status =
#if defined(D3D12DDI_BUILD_VERSION_0118)
            adapter->selectedVersion.load()>=D3D12DDI_SUPPORTED_0114?
            publish(out,bytes,commandListTable114()):
#endif
            bytes==sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0108)?
            publish(out,bytes,commandListTable108()):bytes==sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0099)?
            publish(out,bytes,commandListTable99()):bytes==sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0095)?
            publish(out,bytes,commandListTable95()):bytes==sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0094)?
            publish(out,bytes,commandListTable94()):publish(out,bytes,commandListTable());
        if (SUCCEEDED(status)) {
            std::lock_guard<std::mutex> guard(adapter->tables->mutex);
            adapter->tables->commandLists[index] = runtime;
        }
        return status;
    }
    case D3D12DDI_TABLE_TYPE_0043_RENDER_PASS:
        return publish(out,bytes,D3D12DDI_RENDER_PASS_FUNCS_0053{&beginRenderPass,&endRenderPass});
    case D3D12DDI_TABLE_TYPE_DXGI:
        return publish(out, bytes, dxgiTable());
    case D3D12DDI_TABLE_TYPE_0096_EXTENDED_FEATURES:
        if(interface102Family(adapter->selectedVersion.load())||adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0101||adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0100||adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0099||adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0098||adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0097||adapter->selectedVersion.load()==D3D12DDI_SUPPORTED_0096)
            return publish(out,bytes,extendedTable96());
        return DXGI_ERROR_UNSUPPORTED;
    case D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES:
        if (bytes == sizeof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0021))
            return publish(out, bytes, extendedTable());
        return DXGI_ERROR_UNSUPPORTED;
    default:
        return DXGI_ERROR_UNSUPPORTED;
    }
}

HRESULT APIENTRY fillTable(D3D12DDI_HADAPTER handle, D3D12DDI_TABLE_TYPE type, void *out,
    SIZE_T bytes, UINT index, D3D12DDI_HRTTABLE runtime)
{
    traceDdi("FillDDITable.enter", (std::uint64_t(type) << 32) | index, bytes);
    const auto status = fillTableImpl(handle, type, out, bytes, index, runtime);
    traceDdi("FillDDITable.exit", (std::uint64_t(type) << 32) | index, bytes, status);
    return status;
}

const D3D12DDI_ADAPTERFUNCS adapterFunctions{
    deviceSize, createDevice, closeAdapter, supportedVersions, getCaps, optionalTables, fillTable, destroyDevice
};

} // namespace
} // namespace asb::ddi

#if defined(_WIN32)
BOOL WINAPI DllMain(HINSTANCE,DWORD reason,LPVOID)
{
    if(reason==DLL_PROCESS_ATTACH)TraceLoggingRegister(umdDiagnostics);
    else if(reason==DLL_PROCESS_DETACH)TraceLoggingUnregister(umdDiagnostics);
    return TRUE;
}
#endif

extern "C"
#if defined(__linux__)
__attribute__((visibility("default")))
#endif
HRESULT APIENTRY OpenAdapter12(D3D12DDIARG_OPENADAPTER *args)
{
    asb::traceDdi("OpenAdapter12.enter");
    if (!args || !args->pAdapterFuncs || !args->pAdapterCallbacks || !args->hRTAdapter.handle) {
        asb::traceDdi("OpenAdapter12.exit", 0, 0, E_INVALIDARG);
        return E_INVALIDARG;
    }
    try {
        auto adapter = std::make_unique<asb::ddi::Adapter>();
        adapter->runtime = args->hRTAdapter;
        *args->pAdapterFuncs = asb::ddi::adapterFunctions;
        args->hAdapter.pDrvPrivate = adapter.release();
        asb::traceDdi("OpenAdapter12.exit");
        return S_OK;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}
