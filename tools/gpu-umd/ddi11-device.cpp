#if defined(_WIN32)
#include "ddi11-device.h"
#include "ddi11-graphics.h"
#include "ddi-trace.h"
#include "presentation-surface.h"
#include <algorithm>
#include <cstring>

namespace asb::ddi11 {

Device::Device(const D3D10DDIARG_CREATEDEVICE &args)
    : runtime(args.hRTDevice), core(args.hRTCoreLayer), kernel(args.pKTCallbacks),
      setError(args.pUMCallbacks ? args.pUMCallbacks->pfnSetErrorCb : nullptr),
      dxgi(args.DXGIBaseDDI.pDXGIBaseCallbacks) {}

Device::~Device()
{
    if (queue_) {
        for (auto &query : activeQueries_) {
            if (query->active) endQuerySegment(*query);
        }
        activeQueries_.clear();
        predicate_.reset();
        const auto status = flush();
        if (SUCCEEDED(status)) wait(false);
    }
    if (context && kernel && kernel->pfnDestroyContextCb) {
        D3DDDICB_DESTROYCONTEXT args{};
        args.hContext = context;
        kernel->pfnDestroyContextCb(runtime.handle, &args);
    }
    resources_.clear();
    constantPools_.clear();
    uploadPages_.clear();
    pendingQueries_.clear();
    retiredQueries_.fill(nullptr);
    graphics.reset();
    if (queue_) transport.release(queue_);
    if (completion_.object) transport.releaseMappedBuffer(completion_);
    if (completionTimer_) CloseHandle(completionTimer_);
}

HRESULT Device::initialize()
try {
    if (!kernel || !kernel->pfnCreateContextCb || !kernel->pfnDestroyContextCb || !runtime.handle || !setError)
        return E_INVALIDARG;
    auto status = transport.open();
    if (FAILED(status)) return status;
    status = transport.createQueue(queue_, completion_);
    if (FAILED(status)) return status;
    completionTimer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_MODIFY_STATE | SYNCHRONIZE);
    AsbGpuQueueBinding binding{};
    if (!transport.queueBinding(queue_, binding)) return DXGI_ERROR_UNSUPPORTED;
    D3DDDICB_CREATECONTEXT args{};
    args.EngineAffinity = 1;
    args.pPrivateDriverData = &binding;
    args.PrivateDriverDataSize = sizeof(binding);
    status = kernel->pfnCreateContextCb(runtime.handle, &args);
    if (FAILED(status)) return status;
    context = args.hContext;
    if (!context) return E_UNEXPECTED;
    graphics = std::make_unique<GraphicsState>(*this);
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void Device::error(HRESULT status, const char *where, UINT line) const
{
    if (FAILED(status)) {
        traceDdi("D3D11.SetError", 0, 0, status);
        traceDdi(where, line, 0, status);
        if (setError) setError(core, status);
    }
}

HRESULT Device::keep(const Resource &value)
try {
    if (!value || &value->device != this || !value->identity) return E_INVALIDARG;
    if (value->pendingUse) return S_OK;
    if (value->uploadPage) {
        const auto status = keep(value->uploadPage);
        if (FAILED(status)) return status;
    }
    resources_.push_back({value, value->generation});
    value->pendingUse = true;
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT Device::flush()
try {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    if (!hasCommands()) return S_OK;
    if (!queue_) return E_UNEXPECTED;
    if (graphics) {
        const auto status = graphics->resolvePipelines();
        if (FAILED(status)) return status;
    }
    for (auto &query : activeQueries_) {
        auto status = endQuerySegment(*query);
        if (FAILED(status)) return status;
    }
    UINT64 completion = 0;
    ObjectId remote = 0;
    const GpuPvTransport::Recording recording{0, commands};
    std::vector<std::byte> payload;
    UINT inlineCount = 0;
    auto status = GpuPvTransport::encodeRecordings(&recording, 1, payload, inlineCount, [&](UINT, ObjectId &id) {
        const auto result = transport.publishRecording(commands, remote);
        id = remote;
        return result;
    });
    if (SUCCEEDED(status)) status = transport.execute(queue_, payload, inlineCount, completion);
    if (remote) {
        const auto released = transport.release(remote);
        if (SUCCEEDED(status) && FAILED(released)) error(released);
    }
    if (FAILED(status)) return status;
    submitted_ = completion;
    if (graphics) graphics->submitted(completion);
    for (auto &segment : pendingQueries_) segment->completion = completion;
    pendingQueries_.clear();
    commands.reset();
    for (auto &entry : resources_) {
        if (entry.generation != entry.resource->generation) continue;
        entry.resource->lastUse = completion;
        entry.resource->descriptorStages = 0;
        entry.resource->pendingUse = false;
    }
    resources_.clear();
    for (auto it = constantPools_.begin(); it != constantPools_.end();) {
        auto &pool = it->second;
        if (pool.pending) {
            auto index = pool.next;
            while (pool.pending) {
                if (!index) index = pool.ranges.size();
                pool.ranges[--index].lastUse = completion;
                --pool.pending;
            }
            pool.lastUse = completion;
        }
        if (completion - pool.lastUse >= 50) it = constantPools_.erase(it);
        else ++it;
    }
    uploadPages_.erase(std::remove_if(uploadPages_.begin(), uploadPages_.end(), [completion](const UploadPage &page) {
        return completion - page.resource->lastUse >= 50;
    }), uploadPages_.end());
    for (auto &query : activeQueries_) {
        status = beginQuerySegment(*query, true);
        if (FAILED(status)) return status;
    }
    return predicate_ ? recordPredicate() : S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT Device::wait(bool noWait, const ResourceStorage *resource)
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const bool staging = resource && resource->buffer() && resource->usage == D3D10_DDI_USAGE_STAGING &&
        !resource->bindFlags && !(resource->miscFlags & D3D10_DDI_RESOURCE_MISC_SHARED);
    auto status = staging && !resource->pendingUse ? S_OK : flush();
    if (FAILED(status)) return status;
    const auto required = staging ? resource->lastUse : submitted_;
    if (!required) return S_OK;
    for (;;) {
        UINT64 completed = 0;
        status = transport.queryCompletion(queue_, completed, completion_, required);
        if (FAILED(status) || completed >= required) return status;
        if (noWait) return DXGI_ERROR_WAS_STILL_DRAWING;
        LARGE_INTEGER due{};
        due.QuadPart = -10000;
        if (!completionTimer_ || !SetWaitableTimer(completionTimer_, &due, 0, nullptr, nullptr, FALSE) ||
            WaitForSingleObject(completionTimer_, INFINITE) != WAIT_OBJECT_0)
            Sleep(1);
    }
}

HRESULT Device::completedValue(UINT64 &value)
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    return transport.queryCompletion(queue_, value, completion_, 0);
}

struct TilePool {
    struct Span {
        UINT first, end;
        ObjectId heap;
    };
    explicit TilePool(GpuPvTransport &owner) : transport(owner) {}
    ~TilePool()
    {
        for (const auto &span : spans) if (span.heap) transport.release(span.heap);
    }
    void trim()
    {
        for (auto &span : spans) {
            if (span.first < count || !span.heap) continue;
            bool mapped = true;
            UINT residency = 0;
            if (SUCCEEDED(transport.queryObjectResidency(span.heap, residency, &mapped)) && !mapped &&
                SUCCEEDED(transport.release(span.heap))) span.heap = 0;
        }
        while (!spans.empty() && !spans.back().heap) spans.pop_back();
    }
    HRESULT resize(UINT64 bytes)
    try {
        if (bytes % D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES || bytes / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES > UINT_MAX)
            return E_INVALIDARG;
        const auto tiles = static_cast<UINT>(bytes / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES);
        if (tiles <= count) {
            count = tiles;
            trim();
            return S_OK;
        }
        auto next = spans;
        const UINT end = next.empty() ? 0 : next.back().end;
        if (tiles > end) next.push_back({end, tiles, 0});
        for (auto &span : next) {
            if (span.first >= tiles || span.heap) continue;
            const auto size = UINT64(span.end - span.first) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
            const auto status = transport.createHeap(size, false, span.heap);
            if (FAILED(status)) {
                for (size_t i = 0; i < next.size(); ++i)
                    if (next[i].heap && (i >= spans.size() || !spans[i].heap)) transport.release(next[i].heap);
                return status;
            }
        }
        spans.swap(next);
        count = tiles;
        return S_OK;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

    GpuPvTransport &transport;
    UINT count = 0;
    std::vector<Span> spans;
};

ResourceStorage::~ResourceStorage()
{
    if (identity && !uploadPage && identity != mapped.object) device.transport.release(identity);
    if (totalTiles && tilePool) tilePool->trim();
    if (backingHeap) device.transport.release(backingHeap);
    if (mapped.object) device.transport.releaseMappedBuffer(mapped);
    if (streamCounter.object) device.transport.releaseMappedBuffer(streamCounter);
    releaseAllocation();
}

void ResourceStorage::releaseAllocation()
{
    if (!ownsAllocation) return;
    ownsAllocation = false;
    D3DDDICB_DEALLOCATE args{};
    args.hResource = runtime.handle;
    device.error(device.kernel->pfnDeallocateCb(device.runtime.handle, &args));
    allocation = 0;
}

HRESULT ResourceStorage::allocateSurface(const D3D11DDIARG_CREATERESOURCE &args)
{
    if (!runtime.handle || !device.kernel || !device.kernel->pfnAllocateCb || !device.kernel->pfnDeallocateCb)
        return E_INVALIDARG;
    const bool sharedVideo = device.transport.sharedVideoSupported() && !device.transport.nativeTextureSupported();
    const bool native = !standardSurface(description, sharedVideo);
    HRESULT status;
    if(native){
        if(!(args.MiscFlags&D3D10_DDI_RESOURCE_MISC_SHARED)||args.pPrimaryDesc||
            (args.BindFlags&D3D10_DDI_BIND_PRESENT))return DXGI_ERROR_UNSUPPORTED;
        status=device.transport.createTexture(description,identity,&surface);
    }else{
        status = reserveStandardSurface(device.transport, description, surface, sharedVideo);
    }
    if(FAILED(status))return status;
    const auto reservation = surface;
    D3DDDI_ALLOCATIONINFO2 info{};
    info.pPrivateDriverData = &surface;
    info.PrivateDriverDataSize = sizeof(surface);
    if (args.pPrimaryDesc) {
        info.Flags.Primary = 1;
        info.VidPnSourceId = args.pPrimaryDesc->VidPnSourceId;
    }
    D3DDDICB_ALLOCATE allocate{};
    allocate.hResource = runtime.handle;
    allocate.NumAllocations = 1;
    allocate.pPrivateDriverData = &surface;
    allocate.PrivateDriverDataSize = sizeof(surface);
    allocate.pAllocationInfo2 = &info;
    status = device.kernel->pfnAllocateCb(device.runtime.handle, &allocate);
    if (FAILED(status)) {
        device.transport.cancelSurface(reservation);
        return status;
    }
    ownsAllocation = true;
    allocation = info.hAllocation;
    if (!allocation || !validSurface(surface)) return E_UNEXPECTED;
    if(native)return std::memcmp(&surface,&reservation,sizeof(surface))?E_UNEXPECTED:S_OK;
    return device.transport.importSurface(surface, identity);
}

HRESULT ResourceStorage::allocate(const D3D11DDIARG_CREATERESOURCE &args, D3D10DDI_HRTRESOURCE rt, bool transientUpload)
{
    if (!args.pMipInfoList || !args.MipLevels || args.MipLevels > UINT16_MAX || !args.ArraySize ||
        args.ArraySize > UINT16_MAX || !args.SampleDesc.Count) return E_INVALIDARG;
    const auto &mip = args.pMipInfoList[0];
    if (!mip.TexelWidth || (args.ResourceDimension != D3D10DDIRESOURCE_BUFFER &&
        (!mip.TexelHeight || !mip.TexelDepth))) return E_INVALIDARG;
    runtime = rt;
    usage = args.Usage;
    mapFlags = args.MapFlags;
    bindFlags = args.BindFlags;
    miscFlags = args.MiscFlags;
    structureStride = args.ByteStride;
    description.width = mip.TexelWidth;
    description.height = mip.TexelHeight;
    description.format = args.Format;
    if (args.Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || args.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)
        description.format = DXGI_FORMAT_R32G8X24_TYPELESS;
    else if (args.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || args.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT)
        description.format = DXGI_FORMAT_R24G8_TYPELESS;
    description.mipLevels = static_cast<UINT16>(args.MipLevels);
    description.depthOrArraySize = static_cast<UINT16>(args.ArraySize);
    description.sampleCount = args.SampleDesc.Count;
    description.sampleQuality = args.SampleDesc.Quality;
    if (description.sampleCount == 1 && (description.sampleQuality == DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN ||
        description.sampleQuality == DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN)) description.sampleQuality = 0;
    description.layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    switch (args.ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        description.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.height = 1;
        description.format = DXGI_FORMAT_UNKNOWN;
        description.layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (args.MipLevels != 1 || args.ArraySize != 1 || args.SampleDesc.Count != 1) return E_INVALIDARG;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D: description.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D; break;
    case D3D10DDIRESOURCE_TEXTURE2D:
    case D3D10DDIRESOURCE_TEXTURECUBE: description.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        if (mip.TexelDepth > UINT16_MAX || args.ArraySize != 1) return E_INVALIDARG;
        description.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        description.depthOrArraySize = static_cast<UINT16>(mip.TexelDepth);
        break;
    default: return DXGI_ERROR_UNSUPPORTED;
    }
    if (args.MiscFlags & (D3DWDDM1_3DDI_RESOURCE_MISC_CROSS_ADAPTER | D3DWDDM2_0DDI_RESOURCE_MISC_HW_PROTECTED |
        D3DWDDM2_0DDI_RESOURCE_MISC_CONTAINS_HW_PROTECTED)) return DXGI_ERROR_UNSUPPORTED;
    if ((args.BindFlags & D3D10_DDI_BIND_RENDER_TARGET) ||
        (args.Usage == D3D10_DDI_USAGE_DEFAULT && (description.format == DXGI_FORMAT_NV12 || description.format == DXGI_FORMAT_P010)))
        description.flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (args.BindFlags & D3D10_DDI_BIND_DEPTH_STENCIL) description.flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (args.BindFlags & D3D11_DDI_BIND_UNORDERED_ACCESS) description.flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (miscFlags & (D3DWDDM1_3DDI_RESOURCE_MISC_TILED | D3DWDDM1_3DDI_RESOURCE_MISC_TILE_POOL)) {
        if (mapFlags || args.pInitialDataUP || args.pPrimaryDesc || usage != D3D10_DDI_USAGE_DEFAULT ||
            (miscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) || description.sampleCount != 1) return E_INVALIDARG;
        if (miscFlags & D3DWDDM1_3DDI_RESOURCE_MISC_TILE_POOL) {
            if (!buffer() || bindFlags || (miscFlags & D3DWDDM1_3DDI_RESOURCE_MISC_TILED)) return E_INVALIDARG;
            tilePool = std::make_shared<TilePool>(device.transport);
            return tilePool->resize(description.width);
        }
        if (!buffer()) description.layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        return device.transport.createSparseResource(description, identity, gpuAddress, totalTiles, packedMips, packedTiles);
    }
    if ((args.MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) || args.pPrimaryDesc || (args.BindFlags & D3D10_DDI_BIND_PRESENT)) {
        if (mapFlags || buffer()) return DXGI_ERROR_UNSUPPORTED;
        description.flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        auto presentation=description;
        presentation.flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if(standardSurface(presentation)||args.pPrimaryDesc||(args.BindFlags&D3D10_DDI_BIND_PRESENT))
            description=presentation;
        auto status = allocateSurface(args);
        return FAILED(status) ? status : initializeData(args);
    }
    HRESULT status = S_OK;
    if (buffer()) {
        if (usage == D3D10_DDI_USAGE_DYNAMIC && mapFlags == D3D10_DDI_CPU_ACCESS_WRITE &&
            bindFlags == D3D10_DDI_BIND_CONSTANT_BUFFER && !miscFlags) {
            std::lock_guard<std::recursive_mutex> lock(device.mutex);
            status = device.reserveConstantBuffer(*this, 0);
        } else if (mapFlags || (args.BindFlags & D3D11_DDI_BIND_DECODER)) {
            status = allocateMappedStorage();
        } else if (description.flags) {
            UINT64 bytes = 0, alignment = 0;
            const bool tight = device.transport.tightAlignmentSupported();
            auto allocationDescription = description;
            if (tight) allocationDescription.flags |= TightAlignmentResourceFlag;
            status = device.transport.queryAllocation(allocationDescription, tight ? 4096 : 0, bytes, alignment);
            if (tight && status == E_INVALIDARG) {
                status = device.transport.queryAllocation(description, 0, bytes, alignment);
            }
            if (SUCCEEDED(status) && (bytes < description.width || bytes == UINT64_MAX)) status = E_INVALIDARG;
            if (SUCCEEDED(status)) status = device.transport.createHeap(bytes, true, backingHeap,
                alignment == 4096 ? 4096 : 0);
            if (SUCCEEDED(status)) status = device.transport.createPlacedBuffer(backingHeap, 0,
                description.width, identity, gpuAddress, description.flags);
            if (SUCCEEDED(status) && (bindFlags & D3D10_DDI_BIND_INDEX_BUFFER) &&
                !(bindFlags & ~(D3D10_DDI_BIND_INDEX_BUFFER | D3D10_DDI_BIND_VERTEX_BUFFER |
                    D3D10_DDI_BIND_SHADER_RESOURCE | D3D11_DDI_BIND_UNORDERED_ACCESS)))
                indexVersion = 1;
        } else status = device.transport.createBuffer(description.width, BufferStorage::Private, identity, gpuAddress);
    } else if (mapFlags && description.sampleCount == 1) {
        status = device.transport.queryLinearTextureLayout(description, linear);
        if (SUCCEEDED(status) && transientUpload && planarVideoPlanes(description.format) == 1) {
            status = device.reserveUpload(linear.bytes, std::max<UINT>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,
                linear.planes[0].alignment), uploadPage, uploadOffset);
            return FAILED(status) ? status : initializeData(args);
        }
        if (SUCCEEDED(status)) status = allocateMappedStorage();
    } else {
        if (mapFlags && (usage != D3D10_DDI_USAGE_DYNAMIC || mapFlags != D3D10_DDI_CPU_ACCESS_WRITE ||
            bindFlags != D3D10_DDI_BIND_SHADER_RESOURCE || args.pInitialDataUP)) return E_INVALIDARG;
        status = device.transport.createTexture(description, identity);
    }
    return FAILED(status) ? status : initializeData(args);
}

HRESULT Device::reserveUpload(UINT64 bytes, UINT alignment, Resource &source, UINT &start)
try {
    constexpr UINT granularity = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    constexpr UINT maxPage = 1024 * 1024;
    if (!bytes || !alignment || (alignment & (alignment - 1))) return E_INVALIDARG;
    bool shared = bytes <= maxPage && alignment <= granularity;
    UINT64 capacity = shared ? (bytes + granularity - 1) & ~UINT64(granularity - 1) : bytes;
    start = 0;
    UploadPage *page = nullptr;
    if (shared && !uploadPages_.empty()) {
        UINT64 completed = 0;
        const auto status = completedValue(completed);
        if (FAILED(status)) return status;
        for (auto it = uploadPages_.rbegin(); it != uploadPages_.rend(); ++it) {
            const auto &resource = *it->resource;
            if (!resource.pendingUse && resource.lastUse <= completed && it->resource.use_count() == 1) it->used = 0;
            const auto size = static_cast<UINT>(resource.description.width);
            const auto offset = (it->used + alignment - 1) & ~(alignment - 1);
            if (offset <= size && bytes <= size - offset) {
                start = offset;
                page = &*it;
                break;
            }
            capacity = std::max<UINT64>(capacity, std::min(maxPage, size * 2));
        }
    }
    source = page ? page->resource : nullptr;
    if (!source) {
        source = std::make_shared<ResourceStorage>(*this);
        source->description = {capacity, 1, D3D12_RESOURCE_DIMENSION_BUFFER,
            DXGI_FORMAT_UNKNOWN, 1, 1, 1, 0, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, 0};
        auto status = transport.createMappedBuffer(capacity, source->mapped);
        if (status == E_OUTOFMEMORY && (!uploadPages_.empty() || capacity > bytes)) {
            uploadPages_.clear();
            shared = false;
            source->description.width = bytes;
            status = transport.createMappedBuffer(bytes, source->mapped);
        }
        if (FAILED(status)) return status;
        source->identity = source->mapped.object;
        source->gpuAddress = source->mapped.gpuAddress;
        if (shared) page = &uploadPages_.emplace_back(UploadPage{source, 0});
    }
    if (page) page->used = start + static_cast<UINT>(bytes);
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT Device::reserveConstantBuffer(ResourceStorage &buffer, UINT64 completed)
{
    Resource page;
    UINT offset = 0;
    auto *pool = buffer.uploadPage ? &constantPools_[buffer.description.width] : nullptr;
    if (pool && pool->pending < pool->ranges.size() && pool->ranges[pool->next].lastUse <= completed) {
        auto &range = pool->ranges[pool->next];
        page = std::move(range.page);
        offset = range.offset;
    } else {
        const auto status = reserveUpload(buffer.description.width, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, page, offset);
        if (FAILED(status)) return status;
        if (pool) {
            auto &ranges = pool->ranges;
            if (pool->next) {
                std::rotate(ranges.begin(), ranges.begin() + pool->next, ranges.end());
                pool->next = 0;
            }
            ranges.emplace_back();
            pool->next = ranges.size() - 1;
        }
    }
    if (pool) {
        pool->ranges[pool->next] = {std::move(buffer.uploadPage), buffer.uploadOffset, 0};
        if (++pool->next == pool->ranges.size()) pool->next = 0;
        ++pool->pending;
    }
    buffer.identity = page->identity;
    buffer.gpuAddress = page->gpuAddress + offset;
    buffer.uploadOffset = offset;
    buffer.uploadPage = std::move(page);
    return S_OK;
}

void *ResourceStorage::bufferData() const
{
    return uploadPage ? static_cast<BYTE *>(uploadPage->mapped.allocation.cpu) + uploadOffset : mapped.allocation.cpu;
}

HRESULT Device::uploadBuffer(const Resource &destination, UINT offset, const void *data, UINT bytes)
try {
    Resource source;
    UINT start = 0;
    const auto reserved = reserveUpload(bytes, 16, source, start);
    if (FAILED(reserved)) return reserved;
    auto *upload = static_cast<BYTE *>(source->mapped.allocation.cpu) + start;
    std::memcpy(upload, data, bytes);
    const D3D10_DDI_BOX region{LONG(start), 0, 0, LONG(start + bytes), 1, 1};
    return recordCopy(*this, destination, 0, offset, 0, 0, source, 0,
        bytes == source->description.width ? nullptr : &region, true);
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

bool ResourceStorage::restartFree(UINT64 begin, UINT64 bytes, bool direct) const
{
    if (((begin | bytes) & 1) || !bytes || begin > description.width || bytes > description.width - begin)
        return false;
    if (direct && cpuWrittenIndices) {
        const void *data = nullptr;
        if (FAILED(cpuBytes(begin, bytes, data))) return false;
        const auto *first = static_cast<const UINT16 *>(data);
        const auto *last = first + bytes / sizeof(UINT16);
        return std::find(first, last, UINT16_MAX) == last;
    }
    if (restartFreeCount * 2 == description.width) return true;
    if (bytes / 2 > restartFreeCount || (begin + bytes) / 2 > restartFreeIndices.size()) return false;
    const auto first = restartFreeIndices.begin() + begin / 2;
    const auto last = first + bytes / 2;
    return std::find(first, last, false) == last;
}

void ResourceStorage::trackIndexUpload(UINT64 offset, const void *data, UINT64 bytes)
try {
    if (!(bindFlags & D3D10_DDI_BIND_INDEX_BUFFER) ||
        (bindFlags & ~(D3D10_DDI_BIND_INDEX_BUFFER | D3D10_DDI_BIND_VERTEX_BUFFER | D3D10_DDI_BIND_SHADER_RESOURCE)) ||
        mapFlags || (miscFlags & (D3D10_DDI_RESOURCE_MISC_SHARED | D3DWDDM1_3DDI_RESOURCE_MISC_TILED)) ||
        ((offset | bytes) & 1)) return invalidateIndices();
    const auto *indices = static_cast<const UINT16 *>(data);
    const auto *end = indices + bytes / sizeof(UINT16);
    if (indexVersion) ++indexVersion;
    auto cut = std::find(indices, end, UINT16_MAX);
    if (bytes == description.width && cut == end) {
        restartFreeIndices.clear();
        restartFreeCount = bytes / 2;
        return;
    }
    if (restartFreeIndices.empty())
        restartFreeIndices.resize(description.width / 2, restartFreeCount * 2 == description.width);
    const auto first = restartFreeIndices.begin() + offset / 2;
    const auto last = first + bytes / 2;
    restartFreeCount += std::count(first, last, false);
    std::fill(first, last, true);
    for (; cut != end; cut = std::find(cut + 1, end, UINT16_MAX)) {
        first[cut - indices] = false;
        --restartFreeCount;
    }
} catch (const std::bad_alloc &) { invalidateIndices(); }

HRESULT ResourceStorage::initializeData(const D3D11DDIARG_CREATERESOURCE &args)
try {
    if (!args.pInitialDataUP) return S_OK;
    auto upload = shared_from_this();
    if (buffer()) {
        const auto data = args.pInitialDataUP[0].pSysMem;
        if (!data || description.width > UINT_MAX) return E_INVALIDARG;
        if (!bufferData()) return device.uploadBuffer(upload, 0, data, UINT(description.width));
        std::memcpy(bufferData(), data, static_cast<SIZE_T>(description.width));
        return S_OK;
    }
    if (!mapped.allocation.cpu && !uploadPage) {
        upload = std::make_shared<ResourceStorage>(device);
        upload->description = description;
        const bool depth = (description.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
            linearDepthFormat(description.format);
        if (depth) {
            upload->description.flags = 0;
            upload->usage = D3D10_DDI_USAGE_STAGING;
        }
        auto status = device.transport.queryLinearTextureLayout(upload->description, upload->linear);
        if (SUCCEEDED(status)) status = device.transport.createMappedBuffer(upload->linear.bytes, upload->mapped);
        if (SUCCEEDED(status)) {
            if (depth) upload->identity = upload->mapped.object;
            else status = device.transport.createLinearTexture(upload->mapped.object, 0,
                description, upload->identity, upload->linear);
        }
        if (FAILED(status)) return status;
    }
    const auto &storage = (uploadPage ? uploadPage : upload)->mapped.allocation;
    if (uploadOffset > storage.logicalBytes || upload->linear.bytes > storage.logicalBytes - uploadOffset)
        return E_INVALIDARG;
    const UINT subresources = description.mipLevels *
        (description.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : description.depthOrArraySize);
    for (UINT sub = 0; sub != subresources; ++sub) {
        const auto &source = args.pInitialDataUP[sub];
        if (!source.pSysMem) return E_INVALIDARG;
        UINT64 sourcePlaneOffset = 0;
        for (UINT plane = 0; plane != planarVideoPlanes(description.format); ++plane) {
            LinearSubresourceLayout layout{};
            UINT64 total = 0;
            if (!describeLinearTexture(description, upload->linear, sub + plane * subresources, layout, total) ||
                total != upload->linear.bytes) return E_INVALIDARG;
            const auto &block = upload->linear.planes[plane];
            const UINT64 rows = (layout.height + block.blockHeight - 1) / block.blockHeight;
            const UINT64 bytes = ((layout.width + block.blockWidth - 1) / block.blockWidth) * block.blockBytes;
            const UINT64 sourcePitch = rows == 1 && planarVideoPlanes(description.format) == 1 ?
                std::max<UINT64>(bytes, source.SysMemPitch) :
                description.format == DXGI_FORMAT_NV11 && plane ? source.SysMemPitch / 2 : source.SysMemPitch;
            const UINT64 sourceImagePitch = layout.depth > 1 ? source.SysMemSlicePitch : sourcePitch * rows;
            if (sourcePitch < bytes || sourceImagePitch < sourcePitch * rows ||
                sourceImagePitch > SIZE_MAX / layout.depth || sourcePlaneOffset > SIZE_MAX - sourceImagePitch * layout.depth)
                return E_INVALIDARG;
            auto *dst = static_cast<std::byte *>(storage.cpu) + uploadOffset + layout.offset;
            const auto *src = static_cast<const std::byte *>(source.pSysMem) + sourcePlaneOffset;
            for (UINT64 z = 0; z != layout.depth; ++z)
                for (UINT64 row = 0; row != rows; ++row)
                    std::memcpy(dst + z * layout.imagePitch + row * layout.rowPitch,
                        src + z * sourceImagePitch + row * sourcePitch, static_cast<SIZE_T>(bytes));
            sourcePlaneOffset += sourceImagePitch * layout.depth;
        }
    }
    if (upload.get() != this)
        for (UINT sub = 0; sub != subresources; ++sub) {
            const auto status = recordCopy(device, shared_from_this(), sub, 0, 0, 0, upload, sub, nullptr);
            if (FAILED(status)) return status;
        }
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT ResourceStorage::open(const D3D10DDIARG_OPENRESOURCE &args, D3D10DDI_HRTRESOURCE rt)
{
    if (!rt.handle || args.NumAllocations != 1 || !args.pOpenAllocationInfo2 ||
        !args.pOpenAllocationInfo2[0].hAllocation || !args.pOpenAllocationInfo2[0].pPrivateDriverData ||
        args.pOpenAllocationInfo2[0].PrivateDriverDataSize != sizeof(surface)) return E_INVALIDARG;
    std::memcpy(&surface, args.pOpenAllocationInfo2[0].pPrivateDriverData, sizeof(surface));
    if (!validSurface(surface)) return DXGI_ERROR_UNSUPPORTED;
    if (!device.kernel || !device.kernel->pfnDeallocateCb) return E_INVALIDARG;
    if (!nativeTextureDescription(surface, description)) {
        if (asb_surface_video_format(surface.format) && !device.transport.sharedVideoSupported())
            return DXGI_ERROR_UNSUPPORTED;
        description = {surface.width, surface.height, D3D12_RESOURCE_DIMENSION_TEXTURE2D, surface.format, 1, 1, 1, 0,
            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS};
    }
    const auto status = device.transport.importSurface(surface, identity);
    if (FAILED(status)) return status;
    runtime = rt;
    allocation = args.pOpenAllocationInfo2[0].hAllocation;
    ownsAllocation = true;
    return S_OK;
}

HRESULT ResourceStorage::allocateMappedStorage()
{
    const auto status = device.transport.createMappedBuffer(buffer() ? description.width : linear.bytes, mapped, buffer());
    if (FAILED(status)) return status;
    if (!buffer() && !(usage == D3D10_DDI_USAGE_STAGING && linearDepthFormat(description.format)))
        return device.transport.createLinearTexture(mapped.object, 0, description, identity, linear);
    identity = mapped.object;
    if (buffer()) gpuAddress = mapped.gpuAddress;
    return S_OK;
}

HRESULT ResourceStorage::discardDynamicStorage(bool noWait)
try {
    if (!pendingUse && !lastUse) return S_OK;
    UINT64 completed = 0;
    if (!pendingUse || uploadPage || (previousStorage_ && !previousStorage_->pendingUse)) {
        const auto status = device.completedValue(completed);
        if (FAILED(status)) return status;
        if (!pendingUse && completed >= lastUse) {
            previousStorage_.reset();
            return S_OK;
        }
    }
    if (uploadPage) {
        const auto status = device.reserveConstantBuffer(*this, completed);
        if (status == E_OUTOFMEMORY) return device.wait(noWait);
        if (FAILED(status)) return status;
    } else {
        auto retired = previousStorage_;
        if (!retired || retired->pendingUse || retired->lastUse > completed) {
            retired = std::make_shared<ResourceStorage>(device);
            retired->description = description;
            retired->usage = usage;
            retired->linear = linear;
            const auto status = retired->allocateMappedStorage();
            if (status == E_OUTOFMEMORY) return device.wait(noWait);
            if (FAILED(status)) return status;
        }
        if (pendingUse) {
            const auto status = device.keep(retired);
            if (FAILED(status)) return status;
        }
        std::swap(retired->mapped, mapped);
        std::swap(retired->identity, identity);
        std::swap(retired->viewRecords, viewRecords);
        retired->lastUse = lastUse;
        std::swap(retired->gpuAddress, gpuAddress);
        if (!buffer()) std::swap(retired->linear, linear);
        previousStorage_ = std::move(retired);
    }
    if (descriptorStages) {
        device.graphics->invalidateResources(descriptorStages);
        descriptorStages = 0;
    }
    ++generation;
    lastUse = 0;
    pendingUse = false;
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT ResourceStorage::map(UINT subresource, D3D10_DDI_MAP type, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE &out)
{
    out = {};
    if ((!mapped.allocation.cpu && !(buffer() && uploadPage)) || mapActive(subresource) ||
        (flags & ~D3D10_DDI_MAP_FLAG_DONOTWAIT)) return E_INVALIDARG;
    const bool read = type == D3D10_DDI_MAP_READ || type == D3D10_DDI_MAP_READWRITE;
    const bool write = type != D3D10_DDI_MAP_READ;
    if ((read && !(mapFlags & D3D10_DDI_CPU_ACCESS_READ)) ||
        (write && !(mapFlags & D3D10_DDI_CPU_ACCESS_WRITE))) return E_INVALIDARG;
    if (buffer() && (subresource || description.width > UINT_MAX)) return E_INVALIDARG;
    if (!buffer() && subresource>=UINT(description.mipLevels)*
        (description.dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D?1u:description.depthOrArraySize)) return E_INVALIDARG;
    const bool noWait = (flags & D3D10_DDI_MAP_FLAG_DONOTWAIT) != 0;
    const bool dynamicBuffer = buffer() && usage == D3D10_DDI_USAGE_DYNAMIC;
    HRESULT status = S_OK;
    const bool dynamicTexture = !buffer() && usage == D3D10_DDI_USAGE_DYNAMIC && !miscFlags &&
        bindFlags == D3D10_DDI_BIND_SHADER_RESOURCE && mapFlags == D3D10_DDI_CPU_ACCESS_WRITE &&
        description.mipLevels == 1 && description.depthOrArraySize == 1 && planarVideoPlanes(description.format) == 1;
    if ((dynamicBuffer || dynamicTexture) && type == D3D10_DDI_MAP_WRITE_DISCARD) status = discardDynamicStorage(noWait);
    else if (!dynamicBuffer || type != D3D10_DDI_MAP_WRITE_NOOVERWRITE) status = device.wait(noWait, this);
    if (FAILED(status)) return status;
    if (buffer()) {
        out = {bufferData(), static_cast<UINT>(description.width), static_cast<UINT>(description.width)};
    } else {
        LinearSubresourceLayout layout{};
        UINT64 total = 0;
        if (!describeLinearTexture(description, linear, subresource, layout, total) ||
            total != linear.bytes || layout.rowPitch > UINT_MAX || layout.imagePitch > UINT_MAX) return E_INVALIDARG;
        const auto imagePitch = description.format == DXGI_FORMAT_NV11 && !layout.plane ?
            layout.imagePitch * 2 : layout.imagePitch;
        if (imagePitch > UINT_MAX) return E_INVALIDARG;
        out = {static_cast<std::byte *>(mapped.allocation.cpu) + layout.offset,
            static_cast<UINT>(layout.rowPitch), static_cast<UINT>(imagePitch)};
    }
    try{mappedSubresources.push_back(subresource);}
    catch(const std::bad_alloc &){out={};return E_OUTOFMEMORY;}
    if (dynamicBuffer && type == D3D10_DDI_MAP_WRITE_DISCARD && (bindFlags & D3D10_DDI_BIND_INDEX_BUFFER))
        cpuWrittenIndices = mapFlags == D3D10_DDI_CPU_ACCESS_WRITE && !miscFlags &&
            !(bindFlags & ~(D3D10_DDI_BIND_INDEX_BUFFER | D3D10_DDI_BIND_VERTEX_BUFFER | D3D10_DDI_BIND_SHADER_RESOURCE));
    return S_OK;
}

HRESULT ResourceStorage::unmap(UINT subresource)
{
    const auto found=std::find(mappedSubresources.begin(),mappedSubresources.end(),subresource);
    if(found==mappedSubresources.end())return E_INVALIDARG;
    mappedSubresources.erase(found);
    return S_OK;
}

HRESULT ResourceStorage::cpuBytes(UINT64 offset, UINT64 bytes, const void *&data) const
{
    data = nullptr;
    if (!buffer() || !bufferData() || mapActive() || !bytes ||
        offset > description.width || bytes > description.width - offset) return E_INVALIDARG;
    data = static_cast<const std::byte *>(bufferData()) + offset;
    return S_OK;
}

Resource resource(Device &device, D3D10DDI_HRESOURCE handle)
{
    if (!handle.pDrvPrivate) return {};
    const auto &value = *static_cast<const Resource *>(handle.pDrvPrivate);
    return value && &value->device == &device ? value : Resource{};
}

HRESULT recordCopy(Device &device, const Resource &destination, UINT dstSubresource, UINT x, UINT y, UINT z,
    const Resource &source, UINT srcSubresource, const D3D10_DDI_BOX *box, bool upload)
try {
    if (!destination || !source || destination->buffer() != source->buffer() ||
        destination->mapActive(dstSubresource) || source->mapActive(srcSubresource)) return E_INVALIDARG;
    if(planarVideoPlanes(source->description.format)>1&&(source->mapActive()||destination->mapActive()))
        return E_INVALIDARG;
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    auto status = device.keep(destination);
    if (SUCCEEDED(status)) status = device.keep(source->identity ? source : source->uploadPage);
    if (FAILED(status)) return status;
    const auto copyOverlapping = [&](UINT64 width, UINT height, UINT depth) -> HRESULT {
        auto temporary = std::make_shared<ResourceStorage>(device);
        auto &d = temporary->description;
        d = source->description;
        d.width = width;
        d.height = height;
        d.depthOrArraySize = static_cast<UINT16>(depth);
        d.mipLevels = 1;
        d.layout = source->buffer() ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.flags &= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        auto result = source->buffer() ?
            device.transport.createBuffer(width, BufferStorage::Private, temporary->identity, temporary->gpuAddress) :
            device.transport.createTexture(d, temporary->identity);
        if (SUCCEEDED(result)) result = recordCopy(device, temporary, 0, 0, 0, 0, source, srcSubresource, box);
        return FAILED(result) ? result : recordCopy(device, destination, dstSubresource, x, y, z, temporary, 0, nullptr);
    };
    if (destination->buffer()) {
        const UINT64 start = box ? box->left : 0;
        const UINT64 end = box ? box->right : source->description.width;
        if (dstSubresource || srcSubresource || y || z || start > end || end > source->description.width ||
            x > destination->description.width || end - start > destination->description.width - x) return E_INVALIDARG;
        if (start == end || (source == destination && start == x)) return S_OK;
        if (source == destination && start < x + (end - start) && x < end)
            return copyOverlapping(end - start, 1, 1);
        device.commands.CopyBufferRegion(destination->identity, destination->uploadOffset + UINT64(x),
            source->identity, source->uploadOffset + start, end - start);
        if (upload) destination->trackIndexUpload(x, static_cast<const BYTE *>(source->mapped.allocation.cpu) + start, end - start);
        else destination->invalidateIndices();
        return S_OK;
    }
    const auto &src = source->description;
    const auto &dst = destination->description;
    const UINT srcSubCount = src.mipLevels * (src.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : src.depthOrArraySize);
    const UINT dstSubCount = dst.mipLevels * (dst.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : dst.depthOrArraySize);
    if (!srcSubCount || !dstSubCount || srcSubresource >= srcSubCount || dstSubresource >= dstSubCount ||
        src.dimension != dst.dimension || src.sampleCount != dst.sampleCount ||
        planarVideoPlanes(src.format) != planarVideoPlanes(dst.format)) return E_INVALIDARG;
    const auto dimension = [](UINT64 extent, UINT mip) { return std::max<UINT64>(1, extent >> std::min(mip, 63u)); };
    const auto sm = srcSubresource % src.mipLevels, dm = dstSubresource % dst.mipLevels;
    const UINT64 sw = dimension(src.width, sm), sh = dimension(src.height, sm);
    const UINT64 sd = src.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? dimension(src.depthOrArraySize, sm) : 1;
    const UINT64 dw = dimension(dst.width, dm), dh = dimension(dst.height, dm);
    const UINT64 dd = dst.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? dimension(dst.depthOrArraySize, dm) : 1;
    D3D12_BOX region{0, 0, 0, static_cast<UINT>(sw), static_cast<UINT>(sh), static_cast<UINT>(sd)};
    if (box) {
        if (box->left < 0 || box->top < 0 || box->front < 0 || box->right < 0 || box->bottom < 0 || box->back < 0)
            return E_INVALIDARG;
        region = {static_cast<UINT>(box->left), static_cast<UINT>(box->top), static_cast<UINT>(box->front),
            static_cast<UINT>(box->right), static_cast<UINT>(box->bottom), static_cast<UINT>(box->back)};
    }
    if (region.left > region.right || region.top > region.bottom || region.front > region.back ||
        region.right > sw || region.bottom > sh || region.back > sd ||
        x > dw || region.right - region.left > dw - x ||
        y > dh || region.bottom - region.top > dh - y ||
        z > dd || region.back - region.front > dd - z) return E_INVALIDARG;
    if (region.left == region.right || region.top == region.bottom || region.front == region.back) return S_OK;
    const auto videoPlanes = planarVideoPlanes(src.format);
    const auto subsample = planarVideoSubsample(src.format, 1);
    const auto xMask = (1u << (subsample >> 4)) - 1;
    const auto yMask = (1u << (subsample & 15)) - 1;
    if (((region.left | region.right | x) & xMask) || ((region.top | region.bottom | y) & yMask) ||
        subsample != planarVideoSubsample(dst.format, 1)) return E_INVALIDARG;
    if (source == destination && srcSubresource == dstSubresource) {
        if (x == region.left && y == region.top && z == region.front) return S_OK;
        const auto width = region.right - region.left, height = region.bottom - region.top, depth = region.back - region.front;
        if (x < region.right && region.left < x + width && y < region.bottom && region.top < y + height &&
            z < region.back && region.front < z + depth)
            return copyOverlapping(width, height, depth);
    }
    const bool rawSource = source->usage == D3D10_DDI_USAGE_STAGING && (source->mapped.object || source->uploadPage);
    const bool rawDestination = destination->usage == D3D10_DDI_USAGE_STAGING && destination->mapped.object;
    const auto packedBytes = packedDepthStencilBytes(src.format);
    if (packedBytes != packedDepthStencilBytes(dst.format)) return E_INVALIDARG;
    if ((packedBytes || destination->surface.kind == 1) && !rawSource && !rawDestination &&
        src.format == dst.format && src.sampleCount == 1 &&
        srcSubCount == 1 && dstSubCount == 1 && !box && !x && !y && !z && sw == dw && sh == dh && sd == dd) {
        device.commands.CopyResource(destination->identity, source->identity, dst.format, src.format);
        return S_OK;
    }
    const auto planes = packedBytes && !rawSource && !rawDestination ? 2u : videoPlanes;
    const auto project = [videoPlanes](const Resource &res, UINT index, TextureCopyLocation &location) {
        location = {res->identity, index, 0x40, res->description.format};
        const auto &storage = (res->uploadPage ? res->uploadPage : res)->mapped;
        if (videoPlanes != 1 || res->usage != D3D10_DDI_USAGE_STAGING || !storage.object) return true;
        LinearSubresourceLayout layout{};
        UINT64 total = 0;
        if (!describeLinearTexture(res->description, res->linear, index, layout, total) ||
            total != res->linear.bytes || res->uploadOffset > storage.allocation.logicalBytes ||
            total > storage.allocation.logicalBytes - res->uploadOffset ||
            layout.width > UINT_MAX || layout.height > UINT_MAX || layout.depth > UINT_MAX ||
            layout.rowPitch > UINT_MAX || layout.imagePitch > UINT_MAX) return false;
        const auto &block = res->linear.planes[0];
        const auto copyLayout = packedDepthStencilBytes(res->description.format) ? PackedDepthStencilCopyLayout : 2u;
        location = {storage.object, res->uploadOffset + layout.offset, copyLayout, res->description.format,
            UINT(layout.width), UINT(layout.height), UINT(layout.depth), UINT(layout.rowPitch), UINT(layout.imagePitch),
            UINT((layout.width + block.blockWidth - 1) / block.blockWidth),
            UINT((layout.height + block.blockHeight - 1) / block.blockHeight), UINT(layout.depth)};
        return true;
    };
    for (UINT plane = 0; plane != planes; ++plane) {
        TextureCopyLocation sourceLocation{}, destinationLocation{};
        if (!project(source, srcSubresource + plane * srcSubCount, sourceLocation) ||
            !project(destination, dstSubresource + plane * dstSubCount, destinationLocation)) return E_INVALIDARG;
        auto &packet = device.commands.reserveCommand<CopyTextureCommand>(CommandOpcode::CopyTextureRegion);
        packet.source = sourceLocation;
        packet.destination = destinationLocation;
        const auto shift = planarVideoSubsample(src.format, plane);
        const auto sx = shift >> 4, sy = shift & 15;
        packet.x = x >> sx; packet.y = y >> sy; packet.z = z;
        packet.hasBox = box != nullptr;
        if (box) packet.box = {region.left >> sx, region.top >> sy, region.front,
            region.right >> sx, region.bottom >> sy, region.back};
    }
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

template<class F> HRESULT Device::submitMappings(ResourceStorage &dst, const std::shared_ptr<TilePool> &pool, F submit)
{
    auto status = flush();
    if (FAILED(status)) return status;
    if (dst.tilePool && dst.tilePool != pool) {
        const auto region = [&](UINT) { return TileUpdateRegion{{}, {dst.totalTiles, 0, 0, 0, 0}}; };
        const auto unmap = [&](UINT, UINT64, TileMappingRange &range) {
            range = {D3DWDDM_1_3DDI_TILE_RANGE_NULL, 0, dst.totalTiles, 0};
            return true;
        };
        status = transport.updateSparseMappings(queue_, dst.identity, 0, 1, region, 1, unmap, 0, &submitted_);
        if (FAILED(status)) return status;
        dst.tilePool->trim();
    }
    dst.tilePool = pool;
    status = submit(queue_, &submitted_);
    if (dst.tilePool) dst.tilePool->trim();
    return status;
}

namespace {

Device &deviceFrom(D3D10DDI_HDEVICE handle)
{
    return *static_cast<Device *>(handle.pDrvPrivate);
}

SIZE_T APIENTRY resourceSize(D3D10DDI_HDEVICE, const D3D11DDIARG_CREATERESOURCE *)
{
    return sizeof(Resource);
}

SIZE_T APIENTRY openedResourceSize(D3D10DDI_HDEVICE, const D3D10DDIARG_OPENRESOURCE *)
{
    return sizeof(Resource);
}

void APIENTRY createResource(D3D10DDI_HDEVICE handle, const D3D11DDIARG_CREATERESOURCE *args,
    D3D10DDI_HRESOURCE h, D3D10DDI_HRTRESOURCE rt)
{
    auto &device = deviceFrom(handle);
    std::unique_lock<std::recursive_mutex> lock(device.mutex, std::defer_lock);
    if (!args || args->ResourceDimension != D3D10DDIRESOURCE_BUFFER || !args->MapFlags) lock.lock();
    if (!h.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &result = *::new (h.pDrvPrivate) Resource{};
    if (!args) return device.error(E_INVALIDARG);
    try {
        auto res = std::make_shared<ResourceStorage>(device);
        const auto status = res->allocate(*args, rt);
        if (FAILED(status)) {
            traceDdi("D3D11.CreateResource", args->Format, args->Usage, status);
            return device.error(status);
        }
        result = std::move(res);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

void APIENTRY openResource(D3D10DDI_HDEVICE handle, const D3D10DDIARG_OPENRESOURCE *args,
    D3D10DDI_HRESOURCE h, D3D10DDI_HRTRESOURCE rt)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!h.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &result = *::new (h.pDrvPrivate) Resource{};
    if (!args) return device.error(E_INVALIDARG);
    try {
        auto res = std::make_shared<ResourceStorage>(device);
        const auto status = res->open(*args, rt);
        if (FAILED(status)) return device.error(status);
        result = std::move(res);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

void APIENTRY destroyResource(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (h.pDrvPrivate) {
        auto &res = *static_cast<Resource *>(h.pDrvPrivate);
        if (res) res->releaseAllocation();
        res.~Resource();
    }
}

void APIENTRY mapResource(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h, UINT subresource,
    D3D10_DDI_MAP mode, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *out)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = resource(device, h);
    if (!out) return device.error(E_INVALIDARG);
    *out = {};
    AsbUmdTiming timing("D3D11.ResourceMap", static_cast<UINT>(mode), res && res->description.width <= UINT_MAX ?
        static_cast<UINT>(res->description.width) : 0);
    const auto status = timing.finish(res ? res->map(subresource, mode, flags, *out) : E_INVALIDARG);
    device.error(status == DXGI_ERROR_WAS_STILL_DRAWING ? DXGI_DDI_ERR_WASSTILLDRAWING : status);
}

void APIENTRY unmapResource(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h, UINT subresource)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = resource(device, h);
    device.error(res ? res->unmap(subresource) : E_INVALIDARG);
}

void APIENTRY setResourceMinLOD(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h, FLOAT minLOD)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = resource(device, h);
    if (!res || res->buffer() || res->description.sampleCount != 1) return;
    const auto level = std::min<FLOAT>(std::max(0.0f, minLOD), res->description.mipLevels);
    if (level == res->minLOD) return;
    res->minLOD = level;
    if (res->descriptorStages) {
        device.graphics->invalidateResources(res->descriptorStages);
        res->descriptorStages = 0;
    }
}

BOOL APIENTRY stagingBusy(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = resource(device, h);
    if (!res) { device.error(E_INVALIDARG); return TRUE; }
    const auto status = device.wait(true, res.get());
    if (status == DXGI_ERROR_WAS_STILL_DRAWING) return TRUE;
    device.error(status);
    return FAILED(status);
}

BOOL APIENTRY flushDevice(D3D10DDI_HDEVICE handle, UINT, UINT flags)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if ((flags & D3D11_1DDI_FLUSH_UNLESS_NO_COMMANDS) && !device.hasCommands()) return FALSE;
    const auto status = device.flush();
    device.error(status);
    return SUCCEEDED(status);
}

void synchronizeResource(Device &device, D3D10DDI_HRESOURCE h, HANDLE token,
    PFND3DDDI_SYNCTOKENCB callback)
{
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!token || !device.context || (h.pDrvPrivate && !resource(device, h)))
        return device.error(E_INVALIDARG);
    if (!callback) return device.error(DXGI_ERROR_UNSUPPORTED);
    auto status = device.flush();
    if (SUCCEEDED(status)) {
        const D3DDDICB_SYNCTOKEN args{token, 1, &device.context};
        status = callback(device.runtime.handle, &args);
    }
    device.error(status);
}

void APIENTRY acquireResource(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h, HANDLE token)
{
    auto &device = deviceFrom(handle);
    synchronizeResource(device, h, token, device.kernel->pfnAcquireResourceCb);
}

void APIENTRY releaseResource(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h, HANDLE token)
{
    auto &device = deviceFrom(handle);
    synchronizeResource(device, h, token, device.kernel->pfnReleaseResourceCb);
}

void APIENTRY copyRegion(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE destination, UINT dstSubresource,
    UINT x, UINT y, UINT z, D3D10DDI_HRESOURCE source, UINT srcSubresource, const D3D10_DDI_BOX *box, UINT flags)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (flags & ~(D3D11_1DDI_COPY_NO_OVERWRITE | D3D11_1DDI_COPY_DISCARD | D3D11_1DDI_COPY_TILEABLE))
        return device.error(DXGI_ERROR_UNSUPPORTED);
    device.error(recordCopy(device, resource(device, destination), dstSubresource, x, y, z,
        resource(device, source), srcSubresource, box));
}

void APIENTRY copyResource(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE destination, D3D10DDI_HRESOURCE source)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto dst = resource(device, destination);
    const auto src = resource(device, source);
    if (!dst || !src || dst->description.width != src->description.width ||
        dst->description.height != src->description.height || dst->description.dimension != src->description.dimension ||
        dst->description.mipLevels != src->description.mipLevels ||
        dst->description.depthOrArraySize != src->description.depthOrArraySize ||
        dst->description.sampleCount != src->description.sampleCount) return device.error(E_INVALIDARG);
    const auto count = src->description.mipLevels * (src->description.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ?
        1u : src->description.depthOrArraySize);
    for (UINT sub = 0; sub != count; ++sub) {
        const auto status = recordCopy(device, dst, sub, 0, 0, 0, src, sub, nullptr);
        if (FAILED(status)) return device.error(status);
    }
}

void APIENTRY resolveResource(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE destination, UINT dstSubresource,
    D3D10DDI_HRESOURCE source, UINT srcSubresource, DXGI_FORMAT format)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto dst = resource(device, destination), src = resource(device, source);
    if (!dst || !src || dst == src || dst->mapActive() || src->mapActive()) return device.error(E_INVALIDARG);
    const auto &d = dst->description;
    const auto &s = src->description;
    if (d.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || s.dimension != d.dimension ||
        d.sampleCount != 1 || s.sampleCount <= 1 || !d.mipLevels || s.mipLevels != 1 ||
        dstSubresource >= UINT(d.mipLevels) * d.depthOrArraySize || srcSubresource >= s.depthOrArraySize ||
        std::max<UINT64>(1, d.width >> std::min(dstSubresource % d.mipLevels, 63u)) != s.width ||
        std::max<UINT>(1, d.height >> std::min(dstSubresource % d.mipLevels, 31u)) != s.height)
        return device.error(E_INVALIDARG);
    auto status = device.keep(dst);
    if (SUCCEEDED(status)) status = device.keep(src);
    if (FAILED(status)) return device.error(status);
    try {
        device.commands.ResolveSubresource(dst->identity, dstSubresource, src->identity, srcSubresource, format);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

TileCoordinateWire tileCoordinate(const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE &coord)
{
    return {coord.X, coord.Y, coord.Z, coord.Subresource};
}

TileRegionWire tileRegion(const D3DWDDM1_3DDI_TILE_REGION_SIZE &size)
{
    return {size.NumTiles, size.bUseBox != FALSE, size.Width, size.Height, size.Depth};
}

void APIENTRY updateTileMappings(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE target, UINT regionCount,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coords, const D3DWDDM1_3DDI_TILE_REGION_SIZE *sizes,
    D3D10DDI_HRESOURCE heap, UINT rangeCount, const UINT *rangeFlags, const UINT *offsets,
    const UINT *counts, UINT flags)
try {
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto dst = resource(device, target);
    const auto poolResource = resource(device, heap);
    if (!dst || !dst->totalTiles || (!coords && regionCount != 1) || !rangeCount ||
        (heap.pDrvPrivate && (!poolResource || !(poolResource->miscFlags & D3DWDDM1_3DDI_RESOURCE_MISC_TILE_POOL))) ||
        (flags & ~D3DWDDM1_3DDI_TILE_MAPPING_NO_OVERWRITE)) return device.error(E_INVALIDARG);
    const auto pool = poolResource ? poolResource->tilePool : nullptr;
    const auto regionAt = [&](UINT i) {
        TileUpdateRegion region{};
        if (coords) region.start = tileCoordinate(coords[i]);
        if (sizes) region.size = tileRegion(sizes[i]);
        else region.size.count = coords ? 1u : dst->totalTiles;
        return region;
    };
    UINT64 total = 0;
    for (UINT i = 0; i < regionCount; ++i) total += regionAt(i).size.count;
    if (!total) return;
    if (total > UINT_MAX) return device.error(E_INVALIDARG);
    struct Range {
        ObjectId heap;
        TileMappingRange mapping;
    };
    std::vector<Range> ranges;
    std::vector<ObjectId> heaps;
    UINT remaining = static_cast<UINT>(total);
    for (UINT i = 0; i < rangeCount && remaining; ++i) {
        const UINT mode = rangeFlags ? rangeFlags[i] : 0;
        UINT count = std::min(remaining, counts ? counts[i] : rangeCount == 1 ? remaining : 1u);
        if (!count) continue;
        remaining -= count;
        if (mode == D3DWDDM_1_3DDI_TILE_RANGE_NULL || mode == D3DWDDM_1_3DDI_TILE_RANGE_SKIP) {
            ranges.push_back({0, {mode, 0, count, 0}});
            continue;
        }
        const bool reuse = mode == D3DWDDM_1_3DDI_TILE_RANGE_REUSE_SINGLE_TILE;
        UINT first = offsets ? offsets[i] : 0;
        if (!pool || (mode && !reuse) || first >= pool->count || (!reuse && count > pool->count - first))
            return device.error(E_INVALIDARG);
        auto span = std::upper_bound(pool->spans.begin(), pool->spans.end(), first,
            [](UINT tile, const TilePool::Span &s) { return tile < s.end; });
        while (count) {
            if (span == pool->spans.end() || !span->heap) return device.error(E_UNEXPECTED);
            const auto n = reuse ? count : std::min(count, span->end - first);
            if (std::find(heaps.begin(), heaps.end(), span->heap) == heaps.end()) heaps.push_back(span->heap);
            ranges.push_back({span->heap, {mode, first - span->first, n, 0}});
            first += n;
            count -= n;
            ++span;
        }
    }
    if (remaining || ranges.size() > UINT_MAX) return device.error(E_INVALIDARG);
    if (heaps.empty()) heaps.push_back(0);
    const auto status = device.submitMappings(*dst, pool ? pool : dst->tilePool, [&](ObjectId queue, UINT64 *completion) {
        for (const auto id : heaps) {
            const auto rangeAt = [&](UINT i, UINT64, TileMappingRange &range) {
                const auto &item = ranges[i];
                range = item.heap == id || (!item.heap && id == heaps.front()) ? item.mapping :
                    TileMappingRange{D3DWDDM_1_3DDI_TILE_RANGE_SKIP, 0, item.mapping.count, 0};
                return true;
            };
            const auto result = device.transport.updateSparseMappings(queue, dst->identity, id, regionCount,
                regionAt, static_cast<UINT>(ranges.size()), rangeAt, flags, completion);
            if (FAILED(result)) return result;
        }
        return S_OK;
    });
    if (FAILED(status)) return device.error(status);
} catch (const std::bad_alloc &) { deviceFrom(handle).error(E_OUTOFMEMORY); }

void APIENTRY copyTileMappings(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE destination,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *dstCoord, D3D10DDI_HRESOURCE source,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *srcCoord, const D3DWDDM1_3DDI_TILE_REGION_SIZE *size, UINT flags)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto dst = resource(device, destination), src = resource(device, source);
    if (!dst || !src || !dst->totalTiles || !src->totalTiles || !dstCoord || !srcCoord || !size ||
        (flags & ~D3DWDDM1_3DDI_TILE_MAPPING_NO_OVERWRITE)) return device.error(E_INVALIDARG);
    if (!size->NumTiles) return;
    const TileMappingCopy copy{tileCoordinate(*dstCoord), tileCoordinate(*srcCoord), tileRegion(*size), flags};
    const auto status = device.submitMappings(*dst, src->tilePool, [&](ObjectId queue, UINT64 *completion) {
        return device.transport.copySparseMappings(queue, dst->identity, src->identity, copy, completion);
    });
    if (FAILED(status)) return device.error(status);
}

void APIENTRY resizeTilePool(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h, UINT64 bytes)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto pool = resource(device, h);
    if (!pool || !(pool->miscFlags & D3DWDDM1_3DDI_RESOURCE_MISC_TILE_POOL)) return device.error(E_INVALIDARG);
    const auto status = pool->tilePool->resize(bytes);
    if (FAILED(status)) return device.error(status);
    pool->description.width = bytes;
}

void APIENTRY getMipPacking(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h, UINT *mips, UINT *tiles)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = resource(device, h);
    if (!res) return device.error(E_INVALIDARG);
    if (mips) *mips = res->packedMips;
    if (tiles) *tiles = res->packedTiles;
}

void recordTileBarrier(Device &device)
{
    BarrierCommand barrier{};
    barrier.kind = static_cast<UINT>(BarrierKind::Ranged);
    barrier.subresource = UINT_MAX;
    device.commands.ResourceBarrier(barrier);
}

HRESULT recordTiles(Device &device, const Resource &tiled, const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coord,
    const D3DWDDM1_3DDI_TILE_REGION_SIZE *size, const Resource &buffer, UINT64 offset, UINT flags)
try {
    if (!tiled || !tiled->totalTiles || !coord || !size || !buffer || !buffer->buffer() || !buffer->identity ||
        buffer->mapActive() || offset > buffer->description.width ||
        size->NumTiles > (buffer->description.width - offset) / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES ||
        (flags & ~7u) || (flags & 6u) == 6u) return E_INVALIDARG;
    if (!size->NumTiles) return S_OK;
    auto status = device.keep(tiled);
    if (SUCCEEDED(status)) status = device.keep(buffer);
    if (FAILED(status)) return status;
    buffer->invalidateIndices();
    device.commands.CopyTiles(tiled->identity, buffer->identity, buffer->uploadOffset + offset, tileCoordinate(*coord),
        tileRegion(*size), flags, tiled->description.format);
    recordTileBarrier(device);
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

void APIENTRY copyTiles(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE target,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coord, const D3DWDDM1_3DDI_TILE_REGION_SIZE *size,
    D3D10DDI_HRESOURCE linear, UINT64 offset, UINT flags)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.error(recordTiles(device, resource(device, target), coord, size, resource(device, linear), offset, flags));
}

void APIENTRY updateTiles(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE target,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coord, const D3DWDDM1_3DDI_TILE_REGION_SIZE *size,
    const void *data, UINT flags)
try {
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto dst = resource(device, target);
    if (!dst || !dst->totalTiles || !coord || !size || !data || (flags & ~3u)) return device.error(E_INVALIDARG);
    if (!size->NumTiles) return;
    if (size->NumTiles > dst->totalTiles) return device.error(E_INVALIDARG);
    auto src = std::make_shared<ResourceStorage>(device);
    src->description.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    src->description.width = UINT64(size->NumTiles) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    const auto status = device.transport.createMappedBuffer(src->description.width, src->mapped);
    if (FAILED(status)) return device.error(status);
    src->identity = src->mapped.object;
    std::memcpy(src->mapped.allocation.cpu, data, static_cast<SIZE_T>(src->description.width));
    device.error(recordTiles(device, dst, coord, size, src, 0,
        flags | D3DWDDM1_3DDI_TILE_COPY_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE));
} catch (const std::bad_alloc &) { deviceFrom(handle).error(E_OUTOFMEMORY); }

void APIENTRY tiledResourceBarrier(D3D10DDI_HDEVICE handle, D3D11DDI_HANDLETYPE, void *, D3D11DDI_HANDLETYPE, void *)
try {
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    recordTileBarrier(device);
} catch (const std::bad_alloc &) { deviceFrom(handle).error(E_OUTOFMEMORY); }

void APIENTRY getResourceLayout(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE h, UINT count,
    D3DKMT_HANDLE *allocation, D3DWDDM2_0DDI_TEXTURE_LAYOUT *layout, UINT *swizzleTransition,
    D3DWDDM2_0DDI_SUBRESOURCE_LAYOUT *subresources)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!allocation || !layout || !swizzleTransition) return device.error(E_INVALIDARG);
    *allocation = 0;
    *layout = D3DWDDM2_0DDI_TL_UNDEFINED;
    *swizzleTransition = 0;
    const auto res = resource(device, h);
    if (!res) return device.error(E_INVALIDARG);
    const auto &d = res->description;
    const UINT64 total = UINT64(d.mipLevels) * (d.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : d.depthOrArraySize) *
        std::max(1u, planarVideoPlanes(d.format));
    if (count > total) return device.error(E_INVALIDARG);
    *allocation = res->allocation;
    if (subresources) std::fill_n(subresources, count, D3DWDDM2_0DDI_SUBRESOURCE_LAYOUT{});
}

void APIENTRY updateResource(D3D10DDI_HDEVICE handle, D3D10DDI_HRESOURCE destination, UINT subresource,
    const D3D10_DDI_BOX *box, const void *data, UINT rowPitch, UINT imagePitch, UINT flags)
{
    auto &device = deviceFrom(handle);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto dst = resource(device, destination);
    if (!dst || !data || dst->mapActive(subresource) || !dst->description.mipLevels || dst->description.sampleCount != 1)
        return device.error(E_INVALIDARG);
    if (flags & ~(D3D11_1DDI_COPY_NO_OVERWRITE | D3D11_1DDI_COPY_DISCARD | D3D11_1DDI_COPY_TILEABLE))
        return device.error(DXGI_ERROR_UNSUPPORTED);
    const auto &d = dst->description;
    const UINT count = d.mipLevels * (d.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : d.depthOrArraySize);
    if (subresource >= count || d.width > LONG_MAX) return device.error(E_INVALIDARG);
    const auto mip = subresource % d.mipLevels;
    const auto dim = [&](UINT64 extent) { return static_cast<UINT>(std::max<UINT64>(1, extent >> std::min(mip, 63u))); };
    const UINT width = dim(d.width), height = dim(d.height);
    const UINT depth = d.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? dim(d.depthOrArraySize) : 1;
    D3D10_DDI_BOX region{0, 0, 0, LONG(width), LONG(height), LONG(depth)};
    if (box) region = *box;
    if (region.left < 0 || region.top < 0 || region.front < 0 || region.right < region.left ||
        region.bottom < region.top || region.back < region.front || UINT(region.right) > width ||
        UINT(region.bottom) > height || UINT(region.back) > depth) return device.error(E_INVALIDARG);
    if (region.left == region.right || region.top == region.bottom || region.front == region.back) return;
    D3D10DDI_MIPINFO extent{};
    extent.TexelWidth = extent.PhysicalWidth = UINT(region.right - region.left);
    extent.TexelHeight = extent.PhysicalHeight = UINT(region.bottom - region.top);
    extent.TexelDepth = extent.PhysicalDepth = UINT(region.back - region.front);
    D3D10_DDIARG_SUBRESOURCE_UP initial{const_cast<void *>(data), rowPitch, imagePitch};
    D3D11DDIARG_CREATERESOURCE upload{};
    upload.pMipInfoList = &extent;
    upload.pInitialDataUP = &initial;
    switch (d.dimension) {
    case D3D12_RESOURCE_DIMENSION_BUFFER:
        return device.error(device.uploadBuffer(dst, UINT(region.left), data, extent.TexelWidth));
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D: upload.ResourceDimension = D3D10DDIRESOURCE_TEXTURE1D; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D: upload.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D: upload.ResourceDimension = D3D10DDIRESOURCE_TEXTURE3D; break;
    default: return device.error(E_INVALIDARG);
    }
    upload.Usage = D3D10_DDI_USAGE_STAGING;
    upload.MapFlags = D3D10_DDI_CPU_ACCESS_WRITE;
    upload.Format = static_cast<DXGI_FORMAT>(d.format);
    upload.SampleDesc = {1, 0};
    upload.MipLevels = upload.ArraySize = 1;
    try {
        auto src = std::make_shared<ResourceStorage>(device);
        auto status = src->allocate(upload, {}, true);
        if (SUCCEEDED(status)) status = recordCopy(device, dst, subresource, UINT(region.left), UINT(region.top),
            UINT(region.front), src, 0, nullptr);
        device.error(status);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

}

void fillResourceFunctions(D3DWDDM2_6DDI_DEVICEFUNCS &table)
{
    table.pfnCalcPrivateResourceSize = resourceSize;
    table.pfnCalcPrivateOpenedResourceSize = openedResourceSize;
    table.pfnCreateResource = createResource;
    table.pfnOpenResource = openResource;
    table.pfnDestroyResource = destroyResource;
    table.pfnResourceMap = mapResource;
    table.pfnResourceUnmap = unmapResource;
    table.pfnSetResourceMinLOD = setResourceMinLOD;
    table.pfnStagingResourceMap = mapResource;
    table.pfnStagingResourceUnmap = unmapResource;
    table.pfnDynamicIABufferMapNoOverwrite = mapResource;
    table.pfnDynamicIABufferMapDiscard = mapResource;
    table.pfnDynamicIABufferUnmap = unmapResource;
    table.pfnDynamicConstantBufferMapDiscard = mapResource;
    table.pfnDynamicConstantBufferMapNoOverwrite = mapResource;
    table.pfnDynamicConstantBufferUnmap = unmapResource;
    table.pfnDynamicResourceMapDiscard = mapResource;
    table.pfnDynamicResourceUnmap = unmapResource;
    table.pfnResourceIsStagingBusy = stagingBusy;
    table.pfnResourceCopyRegion = copyRegion;
    table.pfnResourceCopy = copyResource;
    table.pfnResourceResolveSubresource = resolveResource;
    table.pfnGetResourceLayout = getResourceLayout;
    table.pfnUpdateTileMappings = updateTileMappings;
    table.pfnCopyTileMappings = copyTileMappings;
    table.pfnResizeTilePool = resizeTilePool;
    table.pfnGetMipPacking = getMipPacking;
    table.pfnCopyTiles = copyTiles;
    table.pfnUpdateTiles = updateTiles;
    table.pfnTiledResourceBarrier = tiledResourceBarrier;
    table.pfnResourceUpdateSubresourceUP = updateResource;
    table.pfnDefaultConstantBufferUpdateSubresourceUP = updateResource;
    table.pfnFlush = flushDevice;
    table.pfnAcquireResource = acquireResource;
    table.pfnReleaseResource = releaseResource;
}

namespace {

Resource dxgiResource(Device &device, DXGI_DDI_HRESOURCE h)
{
    return resource(device, MAKE_D3D10DDI_HRESOURCE(reinterpret_cast<void *>(h)));
}

HRESULT APIENTRY present1(DXGI1_6_1_DDI_ARG_PRESENT *args)
{
    if (!args || !args->hDevice || !args->SurfacesToPresent || !args->phSurfacesToPresent ||
        (args->SurfacesToPresent > 1 && args->hDstResource) ||
        (args->DirtyRects && !args->pDirtyRects)) return E_INVALIDARG;
    auto &device = *reinterpret_cast<Device *>(args->hDevice);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    Resource src;
    for (UINT i = 0; i != args->SurfacesToPresent; ++i) {
        const auto &surface = args->phSurfacesToPresent[i];
        src = dxgiResource(device, surface.hSurface);
        if (!src || !src->allocation || surface.SubResourceIndex) return DXGI_ERROR_UNSUPPORTED;
    }
    const auto dst = dxgiResource(device, args->hDstResource);
    if ((args->hDstResource && (!dst || !dst->allocation || args->DstSubResourceIndex)) ||
        !device.dxgi || !device.dxgi->pfnPresentCb || !device.context) return DXGI_ERROR_UNSUPPORTED;
    if (dst && dst != src) {
        if (src->description.width != dst->description.width ||
            src->description.height != dst->description.height || src->description.format != dst->description.format)
            return DXGI_ERROR_UNSUPPORTED;
        for (UINT i = 0; i != args->DirtyRects; ++i) {
            const auto &r = args->pDirtyRects[i];
            if (r.left < 0 || r.top < 0 || r.right < r.left || r.bottom < r.top ||
                UINT64(r.right) > src->description.width || UINT(r.bottom) > src->description.height)
                return E_INVALIDARG;
        }
        if (!args->DirtyRects) {
            const auto status = recordCopy(device, dst, 0, 0, 0, 0, src, 0, nullptr);
            if (FAILED(status)) return status;
        } else {
            for (UINT i = 0; i != args->DirtyRects; ++i) {
                const auto &r = args->pDirtyRects[i];
                if (r.left == r.right || r.top == r.bottom) continue;
                const D3D10_DDI_BOX box{r.left, r.top, 0, r.right, r.bottom, 1};
                const auto status = recordCopy(device, dst, 0, UINT(r.left), UINT(r.top), 0, src, 0, &box);
                if (FAILED(status)) return status;
            }
        }
    }
    const auto status = device.flush();
    if (FAILED(status)) return status;
    DXGIDDICB_PRESENT callback{};
    callback.hSrcAllocation = src->allocation;
    callback.hDstAllocation = dst ? dst->allocation : 0;
    callback.pDXGIContext = args->pDXGIContext;
    callback.hContext = device.context;
    args->BackBufferMultiplicity = 1;
    return device.dxgi->pfnPresentCb(device.runtime.handle, &callback);
}

HRESULT APIENTRY present(DXGI_DDI_ARG_PRESENT *args)
{
    if (!args) return E_INVALIDARG;
    const DXGI_DDI_ARG_PRESENTSURFACE surface{args->hSurfaceToPresent, args->SrcSubResourceIndex};
    DXGI1_6_1_DDI_ARG_PRESENT extended{};
    extended.hDevice = args->hDevice;
    extended.phSurfacesToPresent = &surface;
    extended.SurfacesToPresent = 1;
    extended.hDstResource = args->hDstResource;
    extended.DstSubResourceIndex = args->DstSubResourceIndex;
    extended.pDXGIContext = args->pDXGIContext;
    extended.Flags = args->Flags;
    extended.FlipInterval = args->FlipInterval;
    extended.RotationHint = DXGI_DDI_MODE_ROTATION_IDENTITY;
    return present1(&extended);
}

HRESULT APIENTRY blt1(DXGI_DDI_ARG_BLT1 *args)
try {
    if (!args || !args->hDevice || args->SrcRight < args->SrcLeft || args->SrcBottom < args->SrcTop ||
        args->DstRight < args->DstLeft || args->DstBottom < args->DstTop || args->SrcRight > LONG_MAX ||
        args->SrcBottom > LONG_MAX) return E_INVALIDARG;
    auto &device = *reinterpret_cast<Device *>(args->hDevice);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto src = dxgiResource(device, args->hSrcResource);
    const auto dst = dxgiResource(device, args->hDstResource);
    if (!src || !dst) return E_INVALIDARG;
    if (args->Rotate != DXGI_DDI_MODE_ROTATION_IDENTITY || args->Flags.Resolve) return DXGI_ERROR_UNSUPPORTED;
    const bool scaled = args->SrcRight - args->SrcLeft != args->DstRight - args->DstLeft ||
        args->SrcBottom - args->SrcTop != args->DstBottom - args->DstTop;
    if (scaled || (args->Flags.Convert && src->description.format != dst->description.format)) {
        if (!device.transport.colorBlitSupported() || src->mapActive() || dst->mapActive()) return DXGI_ERROR_UNSUPPORTED;
        const D3D12_BOX sourceBox{args->SrcLeft,args->SrcTop,0,args->SrcRight,args->SrcBottom,1};
        const D3D12_BOX destinationBox{args->DstLeft,args->DstTop,0,args->DstRight,args->DstBottom,1};
        if (!validColorBlitRegion(src->description,args->SrcSubresource,sourceBox) ||
            !validColorBlitRegion(dst->description,args->DstSubresource,destinationBox)) return E_INVALIDARG;
        auto status = device.keep(src);
        if (SUCCEEDED(status)) status = device.keep(dst);
        if (FAILED(status)) return status;
        device.commands.BlitColor(dst->identity,args->DstSubresource,destinationBox,
            src->identity,args->SrcSubresource,sourceBox);
        return S_OK;
    }
    const D3D10_DDI_BOX box{LONG(args->SrcLeft), LONG(args->SrcTop), 0, LONG(args->SrcRight), LONG(args->SrcBottom), 1};
    return recordCopy(device, dst, args->DstSubresource, args->DstLeft, args->DstTop, 0,
        src, args->SrcSubresource, &box);
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; } catch (const std::length_error &) { return E_INVALIDARG; }

HRESULT APIENTRY blt(DXGI_DDI_ARG_BLT *args)
{
    if (!args || !args->hDevice) return E_INVALIDARG;
    auto &device = *reinterpret_cast<Device *>(args->hDevice);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto src = dxgiResource(device, args->hSrcResource);
    if (!src || !src->description.mipLevels || src->description.width > UINT_MAX) return E_INVALIDARG;
    const auto mip = args->SrcSubresource % src->description.mipLevels;
    DXGI_DDI_ARG_BLT1 extended{};
    extended.hDevice = args->hDevice;
    extended.hSrcResource = args->hSrcResource;
    extended.SrcSubresource = args->SrcSubresource;
    extended.SrcRight = std::max<UINT>(1, UINT(src->description.width) >> std::min(mip, 31u));
    extended.SrcBottom = std::max<UINT>(1, src->description.height >> std::min(mip, 31u));
    extended.hDstResource = args->hDstResource;
    extended.DstSubresource = args->DstSubresource;
    extended.DstLeft = args->DstLeft;
    extended.DstTop = args->DstTop;
    extended.DstRight = args->DstRight;
    extended.DstBottom = args->DstBottom;
    extended.Flags = args->Flags;
    extended.Rotate = args->Rotate;
    return blt1(&extended);
}

HRESULT APIENTRY rotateResourceIdentities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *args)
try {
    if (!args || !args->hDevice || !args->Resources || !args->pResources) return E_INVALIDARG;
    auto &device = *reinterpret_cast<Device *>(args->hDevice);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    std::vector<Resource> resources;
    resources.reserve(args->Resources);
    for (UINT i = 0; i != args->Resources; ++i) {
        auto res = dxgiResource(device, args->pResources[i]);
        if (!res || res->mapActive() || !res->allocation || !res->ownsAllocation ||
            !(res->bindFlags & D3D10_DDI_BIND_PRESENT) || res->mapped.object ||
            std::find(resources.begin(), resources.end(), res) != resources.end()) return E_INVALIDARG;
        if (!resources.empty() && std::memcmp(&res->description, &resources.front()->description, sizeof(TextureDescription)))
            return E_INVALIDARG;
        resources.push_back(std::move(res));
    }
    const auto status = device.flush();
    if (FAILED(status)) return status;
    for (UINT i = 1; i != resources.size(); ++i) {
        auto &previous = *resources[i - 1];
        auto &next = *resources[i];
        std::swap(previous.identity, next.identity);
        std::swap(previous.viewRecords, next.viewRecords);
        std::swap(previous.gpuAddress, next.gpuAddress);
        std::swap(previous.surface, next.surface);
        std::swap(previous.allocation, next.allocation);
    }
    for (const auto &res : resources) ++res->generation;
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT APIENTRY resolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *args)
{
    if (!args || !args->hDevice) return E_INVALIDARG;
    auto &device = *reinterpret_cast<Device *>(args->hDevice);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!dxgiResource(device, args->hResource)) return E_INVALIDARG;
    return device.flush();
}

HRESULT APIENTRY setDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE *args)
{
    if (!args || !args->hDevice || args->SubResourceIndex) return E_INVALIDARG;
    auto &device = *reinterpret_cast<Device *>(args->hDevice);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = dxgiResource(device, args->hResource);
    if (!res || !res->allocation || !device.kernel->pfnSetDisplayModeCb) return E_INVALIDARG;
    const auto status = device.flush();
    if (FAILED(status)) return status;
    D3DDDICB_SETDISPLAYMODE callback{};
    callback.hPrimaryAllocation = res->allocation;
    return device.kernel->pfnSetDisplayModeCb(device.runtime.handle, &callback);
}

HRESULT APIENTRY setPriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *args)
{
    if (!args || !args->hDevice) return E_INVALIDARG;
    auto &device = *reinterpret_cast<Device *>(args->hDevice);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto res = dxgiResource(device, args->hResource);
    if (!res) return E_INVALIDARG;
    if (res->allocation && device.kernel->pfnSetPriorityCb) {
        D3DDDICB_SETPRIORITY callback{};
        callback.NumAllocations = 1;
        callback.HandleList = &res->allocation;
        callback.pPriorities = &args->Priority;
        const auto status = device.kernel->pfnSetPriorityCb(device.runtime.handle, &callback);
        if (FAILED(status)) return status;
    }
    return device.transport.setObjectPriority(res->mapped.object ? res->mapped.object : res->identity, args->Priority);
}

HRESULT APIENTRY queryResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *args)
{
    if (!args || !args->hDevice || (args->Resources && (!args->pResources || !args->pStatus))) return E_INVALIDARG;
    auto &device = *reinterpret_cast<Device *>(args->hDevice);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    for (SIZE_T i = 0; i != args->Resources; ++i) {
        const auto res = dxgiResource(device, args->pResources[i]);
        if (!res) return E_INVALIDARG;
        UINT value = 0;
        if (res->miscFlags & D3DWDDM1_3DDI_RESOURCE_MISC_TILE_POOL) {
            value = 1;
            for (const auto &span : res->tilePool->spans) {
                if (span.first >= res->tilePool->count) break;
                UINT part = 0;
                const auto status = device.transport.queryObjectResidency(span.heap, part);
                if (FAILED(status)) return status;
                value = std::max(value, part);
            }
        } else if (res->allocation && device.kernel->pfnQueryResidencyCb) {
            D3DDDI_RESIDENCYSTATUS residency{};
            D3DDDICB_QUERYRESIDENCY callback{};
            callback.NumAllocations = 1;
            callback.HandleList = &res->allocation;
            callback.pResidencyStatus = &residency;
            const auto status = device.kernel->pfnQueryResidencyCb(device.runtime.handle, &callback);
            if (FAILED(status)) return status;
            value = static_cast<UINT>(residency);
        } else {
            const auto status = device.transport.queryObjectResidency(res->mapped.object ? res->mapped.object : res->identity, value);
            if (FAILED(status)) return status;
        }
        if (value < 1 || value > 3) return E_UNEXPECTED;
        args->pStatus[i] = static_cast<DXGI_DDI_RESIDENCY>(value);
    }
    return S_OK;
}

HRESULT APIENTRY trimResidency(DXGI_DDI_ARG_TRIMRESIDENCYSET *args)
{
    if (!args || !args->hDevice) return E_INVALIDARG;
    return reinterpret_cast<Device *>(args->hDevice)->transport.trimOffered(args->NumBytesToTrim);
}

}

void fillPresentationFunctions(DXGI1_6_1_DDI_BASE_FUNCTIONS &table)
{
    table.pfnPresent = present;
    table.pfnPresent1 = present1;
    table.pfnBlt = blt;
    table.pfnBlt1 = blt1;
    table.pfnRotateResourceIdentities = rotateResourceIdentities;
    table.pfnResolveSharedResource = resolveSharedResource;
    table.pfnSetDisplayMode = setDisplayMode;
    table.pfnSetResourcePriority = setPriority;
    table.pfnQueryResourceResidency = queryResidency;
    table.pfnTrimResidencySet = trimResidency;
}

}
#endif
