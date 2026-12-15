#include "ddi-queries.h"
#include "ddi-resources.h"
#include "ddi-video.h"
#include <algorithm>

namespace asb::ddi {
static_assert(VideoDecodeStatisticsHeap == D3D12DDI_QUERY_HEAP_TYPE_0020_VIDEO_DECODE_STATISTICS);
static_assert(VideoDecodeStatisticsQuery == D3D12DDI_QUERY_TYPE_0020_VIDEO_DECODE_STATISTICS);
static_assert(sizeof(VideoDecodeStatistics) == sizeof(D3D12DDI_QUERY_DATA_VIDEO_DECODE_STATISTICS_0022));

QueryHeap::~QueryHeap() { if (identity) device->error(device->transport.release(identity)); }
SIZE_T APIENTRY queryHeapSize(D3D12DDI_HDEVICE h, const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *args)
{ return h.pDrvPrivate && args ? sizeof(QueryHeap) : 0; }
HRESULT APIENTRY createQueryHeap(D3D12DDI_HDEVICE h, const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *args,
                                D3D12DDI_HQUERYHEAP qh)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    if (!device || !args || !qh.pDrvPrivate || !args->Count || args->NodeMask > 1) return E_INVALIDARG;
    if (args->Type == D3D12DDI_QUERY_HEAP_TYPE_0020_VIDEO_DECODE_STATISTICS && !nativeVideoFeatureVersion(*device))
        return DXGI_ERROR_UNSUPPORTED;
    ObjectId identity = 0;
    const auto status = device->transport.createQueryHeap(static_cast<UINT>(args->Type), args->Count, identity);
    if (SUCCEEDED(status)) ::new (qh.pDrvPrivate) QueryHeap{device,identity,args->Type,args->Count};
    return status;
}
void APIENTRY destroyQueryHeap(D3D12DDI_HDEVICE h, D3D12DDI_HQUERYHEAP qh)
{
    auto *query = static_cast<QueryHeap *>(qh.pDrvPrivate);
    if (query && query->device == h.pDrvPrivate) query->~QueryHeap();
}
namespace {
QueryHeap *getQuery(CommandList &list, D3D12DDI_HQUERYHEAP handle, D3D12DDI_QUERY_TYPE type)
{
    auto *heap = static_cast<QueryHeap *>(handle.pDrvPrivate);
    if (!heap || heap->device != list.device) return nullptr;
    switch (type) {
    case D3D12DDI_QUERY_TYPE_OCCLUSION:
    case D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION:
        return heap->type == D3D12DDI_QUERY_HEAP_TYPE_OCCLUSION ? heap : nullptr;
    case D3D12DDI_QUERY_TYPE_TIMESTAMP:
        return heap->type == D3D12DDI_QUERY_HEAP_TYPE_TIMESTAMP ||
            heap->type == D3D12DDI_QUERY_HEAP_TYPE_0032_COPY_QUEUE_TIMESTAMP ? heap : nullptr;
    case D3D12DDI_QUERY_TYPE_0020_VIDEO_DECODE_STATISTICS:
        return heap->type == D3D12DDI_QUERY_HEAP_TYPE_0020_VIDEO_DECODE_STATISTICS ? heap : nullptr;
    case D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS:
        return heap->type==D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS?heap:nullptr;
    case D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS1:
        return heap->type==D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1?heap:nullptr;
    default:
        // D3D12 SO_STATISTICS_STREAM0..3 (4..7) resolve two uint64
        // counters from the stream-output statistics heap (3).
        return static_cast<UINT>(type)>=4&&static_cast<UINT>(type)<=7&&
            static_cast<UINT>(heap->type)==3?heap:nullptr;
    }
}
void recordQuery(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HQUERYHEAP qh, D3D12DDI_QUERY_TYPE type, UINT index, bool begin)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list) return;
    auto *heap = getQuery(*list, qh, type);
    if (!heap || index >= heap->count || (begin && (type == D3D12DDI_QUERY_TYPE_TIMESTAMP ||
        type == D3D12DDI_QUERY_TYPE_0020_VIDEO_DECODE_STATISTICS))) {
        list->error(E_INVALIDARG); return;
    }
    list->record([&](CommandStream &stream) {
        auto &command = stream.reserveCommand<QueryCommand>(begin ? CommandOpcode::BeginQuery : CommandOpcode::EndQuery);
        command.heap = heap->identity; command.type = static_cast<UINT>(type); command.index = index;
    });
}
}
void APIENTRY beginQuery(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HQUERYHEAP qh, D3D12DDI_QUERY_TYPE type, UINT index)
{ recordQuery(lh,qh,type,index,true); }
void APIENTRY endQuery(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HQUERYHEAP qh, D3D12DDI_QUERY_TYPE type, UINT index)
{ recordQuery(lh,qh,type,index,false); }
void APIENTRY resolveQuery(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HQUERYHEAP qh, D3D12DDI_QUERY_TYPE type,
                           UINT first, UINT count, D3D12DDI_HRESOURCE rh, UINT64 offset)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list) return;
    auto *heap = getQuery(*list,qh,type);
    auto *dst = static_cast<Resource *>(rh.pDrvPrivate);
    const auto fields=type==D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS?LegacyPipelineStatisticsFields:
        type==D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS1?PipelineStatisticsFields:
        type==D3D12DDI_QUERY_TYPE_0020_VIDEO_DECODE_STATISTICS?sizeof(VideoDecodeStatistics)/8:
        static_cast<UINT>(type)>=4&&static_cast<UINT>(type)<=7?2u:1u;
    if (!heap || first > heap->count || count > heap->count - first || !dst || dst->device != list->device ||
        dst->description.dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset % 8 ||
        offset > dst->bytes || std::uint64_t(count) * fields * 8 > dst->bytes - offset) {
        list->error(E_INVALIDARG); return;
    }
    list->record([&](CommandStream &stream) {
        auto &c = stream.reserveCommand<ResolveQueryCommand>(CommandOpcode::ResolveQueryData);
        c.heap = heap->identity; c.type = static_cast<UINT>(type); c.first = first; c.count = count;
        c.destination = dst->identity; c.offset = offset;
    });
}
static_assert(std::is_same_v<decltype(&queryHeapSize), PFND3D12DDI_CALC_PRIVATE_QUERY_HEAP_SIZE_0001>);
static_assert(std::is_same_v<decltype(&createQueryHeap), PFND3D12DDI_CREATE_QUERY_HEAP_0001>);
static_assert(std::is_same_v<decltype(&destroyQueryHeap), PFND3D12DDI_DESTROY_QUERY_HEAP>);
static_assert(std::is_same_v<decltype(&beginQuery), PFND3D12DDI_BEGIN_END_QUERY_0003>);
static_assert(std::is_same_v<decltype(&endQuery), PFND3D12DDI_BEGIN_END_QUERY_0003>);
static_assert(std::is_same_v<decltype(&resolveQuery), PFND3D12DDI_RESOLVE_QUERY_DATA>);
} // namespace asb::ddi

#if defined(_WIN32)
#include "ddi11-device.h"

namespace asb::ddi11 {

HRESULT makeQueryBuffer(Device &device, UINT bytes, Resource &result)
try {
    auto storage = std::make_shared<ResourceStorage>(device);
    auto status = device.transport.createMappedBuffer(bytes, storage->mapped);
    if (FAILED(status)) return status;
    storage->identity = storage->mapped.object;
    storage->gpuAddress = storage->mapped.gpuAddress;
    storage->description.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    storage->description.width = bytes;
    storage->description.height = 1;
    storage->description.depthOrArraySize = storage->description.mipLevels = 1;
    if (!storage->identity || !storage->mapped.allocation.cpu) return E_UNEXPECTED;
    result = std::move(storage);
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

namespace {
using Query = std::shared_ptr<NativeQuery>;

UINT queryCount(D3D10DDI_QUERY type)
{
    return type == D3D10DDI_QUERY_STREAMOVERFLOWPREDICATE ?
        D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM3 - D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM0 + 1 : 1;
}

bool streamPredicate(D3D10DDI_QUERY type)
{
    return type == D3D10DDI_QUERY_STREAMOVERFLOWPREDICATE ||
        (type >= D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM0 &&
         type <= D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM3);
}

bool queryDescription(NativeQuery &query, D3D10DDI_QUERY type)
{
    query.type = type;
    switch (type) {
    case D3D10DDI_QUERY_EVENT:
        query.bytes = sizeof(BOOL);
        return true;
    case D3D10DDI_QUERY_OCCLUSION:
    case D3D10DDI_QUERY_OCCLUSIONPREDICATE:
        query.heapType = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
        query.predicate = type == D3D10DDI_QUERY_OCCLUSIONPREDICATE;
        query.queryType = query.predicate ? D3D12_QUERY_TYPE_BINARY_OCCLUSION : D3D12_QUERY_TYPE_OCCLUSION;
        query.fields = 1;
        query.bytes = query.predicate ? sizeof(BOOL) : sizeof(UINT64);
        return true;
    case D3D10DDI_QUERY_TIMESTAMPDISJOINT:
        query.bytes = sizeof(D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT);
        return true;
    case D3D10DDI_QUERY_TIMESTAMP:
        query.heapType = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        query.queryType = D3D12_QUERY_TYPE_TIMESTAMP;
        query.fields = 1;
        query.bytes = sizeof(UINT64);
        return true;
    case D3D10DDI_QUERY_PIPELINESTATS:
    case D3D11DDI_QUERY_PIPELINESTATS:
        query.heapType = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
        query.queryType = D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
        query.fields = LegacyPipelineStatisticsFields;
        query.bytes = type == D3D10DDI_QUERY_PIPELINESTATS ?
            sizeof(D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS) : sizeof(D3D11_DDI_QUERY_DATA_PIPELINE_STATISTICS);
        return true;
    default: break;
    }
    bool predicate = streamPredicate(type);
    bool stream = type == D3D10DDI_QUERY_STREAMOUTPUTSTATS ||
        (type >= D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM0 && type <= D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM3);
    if (!stream && !predicate) return false;
    UINT index = 0;
    if (type >= D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM0)
        index = type - D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM0;
    else if (type >= D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM0)
        index = type - D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM0;
    query.heapType = D3D12_QUERY_HEAP_TYPE_SO_STATISTICS;
    query.queryType = D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 + index;
    query.fields = 2;
    query.predicate = predicate;
    query.bytes = predicate ? sizeof(BOOL) : sizeof(D3D10_DDI_QUERY_DATA_SO_STATISTICS);
    return true;
}

Query nativeQuery(Device &device, D3D10DDI_HQUERY handle)
{
    if (!handle.pDrvPrivate) return {};
    const auto &query = *static_cast<Query *>(handle.pDrvPrivate);
    return query && &query->device == &device ? query : Query{};
}

SIZE_T APIENTRY nativeQuerySize(D3D10DDI_HDEVICE, const D3DWDDM2_0DDIARG_CREATEQUERY *)
{
    return sizeof(Query);
}

void APIENTRY nativeCreateQuery(D3D10DDI_HDEVICE h, const D3DWDDM2_0DDIARG_CREATEQUERY *args,
    D3D10DDI_HQUERY handle, D3D10DDI_HRTQUERY)
{
    auto &device = *static_cast<Device *>(h.pDrvPrivate);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!handle.pDrvPrivate) return device.error(E_INVALIDARG);
    auto &value = *::new (handle.pDrvPrivate) Query{};
    if (!args) return device.error(E_INVALIDARG);
    try {
        auto query = std::make_shared<NativeQuery>(device);
        if (!queryDescription(*query, args->Query)) return device.error(DXGI_ERROR_UNSUPPORTED);
        value = std::move(query);
    } catch (const std::bad_alloc &) { device.error(E_OUTOFMEMORY); }
}

void APIENTRY nativeDestroyQuery(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY handle)
{
    auto &device = *static_cast<Device *>(h.pDrvPrivate);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    if (!handle.pDrvPrivate) return;
    auto &value = *static_cast<Query *>(handle.pDrvPrivate);
    if (value) device.error(device.discardQuery(value));
    value.~Query();
}

void APIENTRY nativeBeginQuery(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY handle)
{
    auto &device = *static_cast<Device *>(h.pDrvPrivate);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.error(device.beginQuery(nativeQuery(device, handle)));
}

void APIENTRY nativeEndQuery(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY handle)
{
    auto &device = *static_cast<Device *>(h.pDrvPrivate);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.error(device.endQuery(nativeQuery(device, handle)));
}

void APIENTRY nativeQueryData(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY handle, void *data, UINT bytes, UINT flags)
{
    auto &device = *static_cast<Device *>(h.pDrvPrivate);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    device.error(device.queryData(nativeQuery(device, handle), data, bytes, flags));
}

void APIENTRY nativeSetPredication(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY handle, BOOL value)
{
    auto &device = *static_cast<Device *>(h.pDrvPrivate);
    std::lock_guard<std::recursive_mutex> lock(device.mutex);
    const auto query = nativeQuery(device, handle);
    if (handle.pDrvPrivate && !query) return device.error(E_INVALIDARG);
    device.error(device.bindPredicate(query, value));
}

}

NativeQuerySegment::~NativeQuerySegment()
{
    if (heap) device.transport.release(heap);
}

void Device::retireQuerySegments(NativeQuery &query)
{
    for (auto &segment : query.segments) {
        if (retiredQueryCount_ == retiredQueries_.size()) break;
        retiredQueries_[retiredQueryCount_++] = std::move(segment);
    }
    query.segments.clear();
}

HRESULT Device::beginQuerySegment(NativeQuery &query, bool begin)
try {
    std::shared_ptr<NativeQuerySegment> segment;
    if (retiredQueryCount_ || (!query.active && !query.segments.empty())) {
        UINT64 completed = 0;
        const auto status = completedValue(completed);
        if (FAILED(status)) return status;
        const auto available = [&](const std::shared_ptr<NativeQuerySegment> &candidate) {
            return candidate->type == query.type && candidate->completion && candidate->result.use_count() == 1 &&
                completed >= std::max(candidate->completion, candidate->result->lastUse);
        };
        if (!query.active) {
            if (!query.segments.empty() && available(query.segments.back())) {
                segment = std::move(query.segments.back());
                query.segments.pop_back();
            }
            retireQuerySegments(query);
        }
        for (auto i = retiredQueryCount_; !segment && i; --i) {
            auto &candidate = retiredQueries_[i - 1];
            if (!available(candidate)) continue;
            segment = std::move(candidate);
            candidate.swap(retiredQueries_[--retiredQueryCount_]);
        }
        if (segment) segment->completion = 0;
    }
    const auto count = queryCount(query.type);
    if (!segment) {
        segment = std::make_shared<NativeQuerySegment>(*this, query.type);
        auto status = transport.createQueryHeap(query.heapType, count, segment->heap);
        if (SUCCEEDED(status)) status = makeQueryBuffer(*this, count * query.fields * sizeof(UINT64), segment->result);
        if (FAILED(status)) return status;
    }
    query.segments.push_back(segment);
    for (UINT i = 0; begin && i < count; ++i) {
        auto &packet = commands.reserveCommand<QueryCommand>(CommandOpcode::BeginQuery);
        packet.heap = segment->heap;
        packet.type = query.queryType + i;
        packet.index = i;
    }
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT Device::endQuerySegment(NativeQuery &query)
try {
    if (query.segments.empty()) return E_INVALIDARG;
    const auto &segment = query.segments.back();
    auto status = keep(segment->result);
    if (FAILED(status)) return status;
    pendingQueries_.push_back(segment);
    const auto count = queryCount(query.type);
    for (UINT i = 0; i < count; ++i) {
        auto &end = commands.reserveCommand<QueryCommand>(CommandOpcode::EndQuery);
        end.heap = segment->heap;
        end.type = query.queryType + i;
        end.index = i;
    }
    auto &resolve = commands.reserveCommand<ResolveQueryCommand>(CommandOpcode::ResolveQueryData);
    resolve.heap = segment->heap;
    resolve.type = query.queryType;
    resolve.count = count;
    resolve.destination = segment->result->identity;
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT Device::beginQuery(const Query &query)
try {
    if (!query || query->active) return E_INVALIDARG;
    if (query->type == D3D10DDI_QUERY_TIMESTAMPDISJOINT) {
        const auto status = transport.sampleClock(query->clockFrequency, query->clockBegin);
        if (FAILED(status)) return status;
        query->clockDisjoint = false;
        query->active = true;
        query->issued = false;
        return S_OK;
    }
    if (!query->fields || query->type == D3D10DDI_QUERY_TIMESTAMP) return E_INVALIDARG;
    query->issued = false;
    auto status = beginQuerySegment(*query, true);
    if (FAILED(status)) return status;
    activeQueries_.push_back(query);
    query->active = true;
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT Device::endQuery(const Query &query)
try {
    if (!query) return E_INVALIDARG;
    if (query->type == D3D10DDI_QUERY_TIMESTAMPDISJOINT) {
        if (!query->active) return E_INVALIDARG;
        UINT64 frequency = 0, ticks = 0;
        const auto status = transport.sampleClock(frequency, ticks);
        if (FAILED(status)) return status;
        query->clockDisjoint = frequency != query->clockFrequency || ticks < query->clockBegin;
        query->active = false;
    }
    if (query->type == D3D10DDI_QUERY_EVENT || query->type == D3D10DDI_QUERY_TIMESTAMPDISJOINT) {
        const auto status = flush();
        if (FAILED(status)) return status;
        query->eventCompletion = submitted_;
    } else {
        if (query->type == D3D10DDI_QUERY_TIMESTAMP) {
            const auto status = beginQuerySegment(*query, false);
            if (FAILED(status)) return status;
        } else if (!query->active) return E_INVALIDARG;
        auto status = endQuerySegment(*query);
        if (FAILED(status)) return status;
        if (query->active) {
            activeQueries_.erase(std::remove(activeQueries_.begin(), activeQueries_.end(), query), activeQueries_.end());
            query->active = false;
        }
    }
    query->issued = true;
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT Device::discardQuery(const Query &query)
{
    if (!query) return S_OK;
    if (query->active) {
        const auto status = endQuery(query);
        if (FAILED(status)) return status;
    }
    retireQuerySegments(*query);
    return S_OK;
}

HRESULT Device::queryData(const Query &query, void *data, UINT bytes, UINT flags)
{
    if (!query || flags & ~D3D10_DDI_GET_DATA_DO_NOT_FLUSH ||
        (bytes && (!data || bytes != query->bytes))) return E_INVALIDARG;
    if (!query->issued || query->active) return DXGI_DDI_ERR_WASSTILLDRAWING;
    bool pending = false;
    for (const auto &segment : query->segments) pending |= !segment->completion;
    if (pending) {
        if (flags & D3D10_DDI_GET_DATA_DO_NOT_FLUSH) return DXGI_DDI_ERR_WASSTILLDRAWING;
        const auto status = flush();
        if (FAILED(status)) return status;
    }
    UINT64 required = query->eventCompletion;
    for (const auto &segment : query->segments) required = std::max(required, segment->completion);
    UINT64 completed = 0;
    const auto status = completedValue(completed);
    if (FAILED(status)) return status;
    if (completed < required) return DXGI_DDI_ERR_WASSTILLDRAWING;
    if (!bytes) return S_OK;
    if (query->type == D3D10DDI_QUERY_EVENT) {
        *static_cast<BOOL *>(data) = TRUE;
        return S_OK;
    }
    if (query->type == D3D10DDI_QUERY_TIMESTAMPDISJOINT) {
        auto &result = *static_cast<D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT *>(data);
        result = {};
        result.Frequency = query->clockFrequency;
        result.Disjoint = query->clockDisjoint;
        return S_OK;
    }
    if (streamPredicate(query->type)) {
        const auto count = queryCount(query->type);
        auto &overflow = *static_cast<BOOL *>(data);
        overflow = FALSE;
        for (const auto &segment : query->segments) {
            const auto *values = static_cast<const UINT64 *>(segment->result->mapped.allocation.cpu);
            for (UINT i = 0; i < count; ++i)
                if (values[2 * i + 1] > values[2 * i]) overflow = TRUE;
        }
        return S_OK;
    }
    std::array<UINT64, LegacyPipelineStatisticsFields> sums{};
    for (const auto &segment : query->segments) {
        const auto *values = static_cast<const UINT64 *>(segment->result->mapped.allocation.cpu);
        for (UINT i = 0; i != query->fields; ++i) sums[i] += values[i];
    }
    if (query->predicate)
        *static_cast<BOOL *>(data) = sums[0] != 0;
    else std::memcpy(data, sums.data(), bytes);
    return S_OK;
}

HRESULT Device::recordPredicate()
try {
    if (predicate_) {
        const auto status = keep(predicate_);
        if (FAILED(status)) return status;
    }
    auto &packet = commands.reserveCommand<PredicationCommand>(CommandOpcode::SetPredication);
    packet.resource = predicate_ ? predicate_->identity : 0;
    packet.operation = predicate_ && predicateValue_ ? D3D12_PREDICATION_OP_NOT_EQUAL_ZERO : D3D12_PREDICATION_OP_EQUAL_ZERO;
    return S_OK;
} catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }

HRESULT Device::bindPredicate(const Query &query, BOOL value)
{
    if (!query) {
        const bool changed = bool(predicate_);
        predicate_.reset();
        predicateValue_ = value;
        return changed ? recordPredicate() : S_OK;
    }
    if (!query->predicate || query->active || !query->issued || query->segments.empty()) return E_INVALIDARG;
    Resource result;
    if (query->segments.size() == 1 && !streamPredicate(query->type)) {
        result = query->segments.front()->result;
    } else {
        auto status = wait(false);
        if (FAILED(status)) return status;
        BOOL condition = FALSE;
        status = queryData(query, &condition, sizeof(condition), D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
        if (SUCCEEDED(status)) status = makeQueryBuffer(*this, sizeof(UINT64), result);
        if (FAILED(status)) return status;
        const UINT64 predicate = condition ? 1 : 0;
        std::memcpy(result->mapped.allocation.cpu, &predicate, sizeof(predicate));
    }
    predicate_ = std::move(result);
    predicateValue_ = value;
    return recordPredicate();
}

void fillQueryFunctions(D3DWDDM2_6DDI_DEVICEFUNCS &table)
{
    table.pfnCalcPrivateQuerySize = nativeQuerySize;
    table.pfnCreateQuery = nativeCreateQuery;
    table.pfnDestroyQuery = nativeDestroyQuery;
    table.pfnQueryBegin = nativeBeginQuery;
    table.pfnQueryEnd = nativeEndQuery;
    table.pfnQueryGetData = nativeQueryData;
    table.pfnSetPredication = nativeSetPredication;
}
}
#endif
