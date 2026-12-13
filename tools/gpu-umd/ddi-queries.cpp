#include "ddi-queries.h"
#include "ddi-resources.h"
#include "ddi-video.h"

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
