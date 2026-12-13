#include "ddi-recording.h"
#include "ddi-resources.h"
#include "ddi-descriptors.h"
#include "ddi-barriers.h"
#include "ddi-shaders.h"
#include <cstring>
#include <algorithm>
#include <limits>

namespace asb {
namespace ddi {

CommandQueueState::~CommandQueueState()
{
    if (identity)
        device->transport.release(identity);
    if(completion.object)device->transport.releaseMappedBuffer(completion);
}

PublishedRecording::~PublishedRecording()
{
    if (identity) device->transport.release(identity);
}

void CommandList::error(HRESULT status, const char *where, UINT line)
{
    if (FAILED(status) && SUCCEEDED(failure)) {
        failure = status;
        traceDdi("CommandListError", UINT64(type) << 32 | UINT(closed), generation, status);
        traceDdi(where, line, remote ? remote->identity : 0, status);
        if (device->callbacks.pfnSetCommandListErrorCb)
            device->callbacks.pfnSetCommandListErrorCb(runtime, status);
    }
}

SIZE_T APIENTRY commandListSize(D3D12DDI_HDEVICE device,
    const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *description)
{
    return device.pDrvPrivate && description ? sizeof(CommandList) : 0;
}

HRESULT APIENTRY createCommandList(D3D12DDI_HDEVICE device,
    const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *description,
    D3D12DDI_HCOMMANDLIST list, D3D12DDI_HRTCOMMANDLIST runtime)
{
    if (!device.pDrvPrivate || !description || !list.pDrvPrivate)
        return E_INVALIDARG;
    auto *owner = static_cast<Device *>(device.pDrvPrivate);
    D3D12DDI_HRTTABLE table{};
    if (runtime.handle) {
        if (!owner->tables || !owner->callbacks.pfnSetCommandListDDITableCb)
            return E_UNEXPECTED;
        const auto index = (description->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) ? 1u : 0u;
        std::lock_guard<std::mutex> guard(owner->tables->mutex);
        if (description->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_DECODE)
            table = owner->tables->videoDecodeList;
        else if (description->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_PROCESS)
            table = owner->tables->videoProcessList;
        else if (description->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_0053_VIDEO_ENCODE)
            table = owner->tables->videoEncodeList;
        else
            table = owner->tables->commandLists[index];
        if (!table.handle)
            return E_UNEXPECTED;
    }
    ::new (list.pDrvPrivate) CommandList(owner, runtime, description->Type);
    if (runtime.handle)
        owner->callbacks.pfnSetCommandListDDITableCb(runtime, table);
    traceDdi("CreateCommandList", UINT64(description->Type) << 32 | description->QueueFlags,
        description->ID);
    return S_OK;
}

void APIENTRY destroyCommandList(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDLIST list)
{
    if (auto *recording = static_cast<CommandList *>(list.pDrvPrivate))
        recording->~CommandList();
}

void APIENTRY resetCommandList(D3D12DDI_HCOMMANDLIST list,
    const D3D12DDIARG_RESETCOMMANDLIST_0040 *description)
{
    auto *recording = static_cast<CommandList *>(list.pDrvPrivate);
    if (!recording)
        return;
    traceDdi("ResetCommandList.enter", UINT64(recording->closed) << 32 |
        UINT(description && description->hDrvCommandRecorder.pDrvPrivate), recording->generation);
    if (!description || !recording->closed || !description->hDrvCommandRecorder.pDrvPrivate) {
        recording->error(E_INVALIDARG);
        return;
    }
    auto *recorder = static_cast<CommandRecorder *>(description->hDrvCommandRecorder.pDrvPrivate);
    if (recorder->device != recording->device || !recorder->pool) {
        recording->error(E_INVALIDARG);
        return;
    }
    std::lock_guard<std::mutex> lock(recorder->pool->lock);
    if (!recorder->pool->alive) {
        recording->error(E_INVALIDARG);
        return;
    }
    if (recording->remote && recording->remote.use_count() == 1) {
        const auto status = recording->device->transport.release(recording->remote->identity);
        if (FAILED(status)) {
            recording->error(status);
            return;
        }
        recording->remote->identity = 0;
    }
    recording->remote.reset();
    recording->executedInline=false;
    recording->stream.reset();
    recording->descriptorHeapIdentities.clear();
    recording->graphProgram.reset();
    recording->patchPipeline.reset();recording->patchPipelines.clear();
    recording->videoHeaps.clear();
    recording->patchTopology=D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;

    recording->renderPassActive=false;recording->renderPassResolves.clear();
    recording->pool = recorder->pool;
    recording->generation = recorder->pool->generation;
    recording->closed = false;
    recording->failure = S_OK;
    traceDdi("ResetCommandList.exit", recording->generation);
}

void APIENTRY closeCommandList(D3D12DDI_HCOMMANDLIST list)
{
    auto *recording = static_cast<CommandList *>(list.pDrvPrivate);
    if (!recording)
        return;
    traceDdi("CloseCommandList.enter", UINT64(recording->closed) << 32 | UINT(recording->pool!=nullptr),
        recording->generation);
    if (recording->closed || !recording->pool) {
        recording->error(E_INVALIDARG);
        return;
    }
    recording->closed = true;
    if(recording->renderPassActive)recording->error(E_INVALIDARG);
    if (FAILED(recording->failure))
        return;
    std::lock_guard<std::mutex> lock(recording->pool->lock);
    if (!recording->pool->alive || recording->generation != recording->pool->generation) {
        recording->error(E_INVALIDARG);
        return;
    }
    traceDdi("CloseCommandList.exit", recording->generation, recording->remote ? recording->remote->identity : 0, recording->failure);
}

void APIENTRY draw(D3D12DDI_HCOMMANDLIST list, UINT vertices, UINT instances,
                   UINT firstVertex, UINT firstInstance)
{
    if (auto *recording = static_cast<CommandList *>(list.pDrvPrivate))
        recording->record([&](CommandStream &stream) {
            if(recording->patchPipeline)preparePatchDraw(*recording);
            stream.DrawInstanced(vertices, instances, firstVertex, firstInstance);
        });
}

void APIENTRY drawIndexed(D3D12DDI_HCOMMANDLIST list, UINT indices, UINT instances,
                          UINT firstIndex, INT baseVertex, UINT firstInstance)
{
    if (auto *recording = static_cast<CommandList *>(list.pDrvPrivate))
        recording->record([&](CommandStream &stream) {
            if(recording->patchPipeline)preparePatchDraw(*recording);
            stream.DrawIndexedInstanced(indices, instances, firstIndex, baseVertex, firstInstance);
        });
}

void APIENTRY dispatch(D3D12DDI_HCOMMANDLIST list, UINT x, UINT y, UINT z)
{
    if (auto *recording = static_cast<CommandList *>(list.pDrvPrivate))
        recording->record([&](CommandStream &stream) { stream.Dispatch(x, y, z); });
}

void APIENTRY executeBundle(D3D12DDI_HCOMMANDLIST callerHandle,D3D12DDI_HCOMMANDLIST bundleHandle)
{
    auto *caller=static_cast<CommandList *>(callerHandle.pDrvPrivate);
    const auto *bundle=static_cast<CommandList *>(bundleHandle.pDrvPrivate);
    if(!caller)return;
    if(!bundle||bundle==caller||bundle->device!=caller->device||
       caller->type!=D3D12DDI_COMMAND_LIST_TYPE_DIRECT||
       bundle->type!=D3D12DDI_COMMAND_LIST_TYPE_BUNDLE||!bundle->closed||
       !bundle->pool||FAILED(bundle->failure)){
        caller->error(E_INVALIDARG);return;
    }
    std::lock_guard<std::mutex> lock(bundle->pool->lock);
    if(!bundle->pool->alive||bundle->generation!=bundle->pool->generation){
        caller->error(E_INVALIDARG);return;
    }
    caller->record([&](CommandStream &stream){
        if(caller->device->transport.viewInstancingSupported())stream.SetViewInstanceMask(0);
        stream.append(bundle->stream);
        replayPatchTopology(*caller,*bundle);
        for(auto identity:bundle->descriptorHeapIdentities)
            if(std::find(caller->descriptorHeapIdentities.begin(),caller->descriptorHeapIdentities.end(),identity)==caller->descriptorHeapIdentities.end())
                caller->descriptorHeapIdentities.push_back(identity);
    });
}
void APIENTRY dispatchMesh(D3D12DDI_HCOMMANDLIST list, UINT x, UINT y, UINT z)
{
    if (auto *recording = static_cast<CommandList *>(list.pDrvPrivate))
        recording->record([&](CommandStream &stream) { stream.DispatchMesh(x, y, z); });
}

void APIENTRY setTopology(D3D12DDI_HCOMMANDLIST list, D3D12DDI_PRIMITIVE_TOPOLOGY topology)
{
    if (auto *recording = static_cast<CommandList *>(list.pDrvPrivate))
        recording->record([&](CommandStream &stream) {
            stream.IASetPrimitiveTopology(static_cast<D3D_PRIMITIVE_TOPOLOGY>(topology));
            bindPatchTopology(*recording,static_cast<D3D_PRIMITIVE_TOPOLOGY>(topology));
        });
}

void APIENTRY setIndexBuffer(D3D12DDI_HCOMMANDLIST h, const D3D12DDI_INDEX_BUFFER_VIEW *view)
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    if (!list) return;
    list->record([&](CommandStream &stream) {
        auto &packet = stream.reserveCommand<IndexBufferCommand>(CommandOpcode::IASetIndexBuffer);
        packet.present = view != nullptr;
        if (view) packet.view = {view->BufferLocation, view->SizeInBytes, view->Format};
    });
}
void APIENTRY setVertexBuffers(D3D12DDI_HCOMMANDLIST h, UINT first, UINT count, const D3D12DDI_VERTEX_BUFFER_VIEW *views)
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    if (!list || !count || !views) return;
    static_assert(VertexInputSlots == D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT);
    if (first > VertexInputSlots || count > VertexInputSlots - first) { list->error(E_INVALIDARG); return; }
    list->record([&](CommandStream &stream) {
        const auto bytes = count * sizeof(D3D12_VERTEX_BUFFER_VIEW);
        auto &packet = stream.reserveCommand<VertexBuffersCommand>(CommandOpcode::IASetVertexBuffers,
            sizeof(VertexBuffersCommand) + bytes);
        packet.first = first; packet.count = count; packet.present = 1;
        auto *target = reinterpret_cast<std::byte *>(&packet) + sizeof(packet);
        for (UINT i = 0; i < count; ++i) {
            const D3D12_VERTEX_BUFFER_VIEW view{views[i].BufferLocation, views[i].SizeInBytes, views[i].StrideInBytes};
            std::memcpy(target + i * sizeof(view), &view, sizeof(view));
        }
    });
}
namespace {
template<class T> void setRaster(D3D12DDI_HCOMMANDLIST h, UINT count, const T *values, CommandOpcode opcode)
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    if (!list) return;
    if (count > 16 || (count && !values)) { list->error(E_INVALIDARG); return; }
    list->record([&](CommandStream &stream) {
        const auto bytes = count * sizeof(T);
        auto &packet = stream.reserveCommand<RasterCountCommand>(opcode, sizeof(RasterCountCommand) + bytes);
        packet.count = count;
        if (bytes) std::memcpy(reinterpret_cast<std::byte *>(&packet) + 12, values, bytes);
    });
}
}
void APIENTRY setViewports(D3D12DDI_HCOMMANDLIST h, UINT count, const D3D12DDI_VIEWPORT *viewports)
{
    static_assert(sizeof(D3D12DDI_VIEWPORT) == sizeof(D3D12_VIEWPORT));
    setRaster(h, count, viewports, CommandOpcode::RSSetViewports);
}
void APIENTRY setScissors(D3D12DDI_HCOMMANDLIST h, UINT count, const D3D12DDI_RECT *rects)
{
    static_assert(sizeof(D3D12DDI_RECT) == sizeof(D3D12_RECT));
    setRaster(h, count, rects, CommandOpcode::RSSetScissorRects);
}
void APIENTRY setBlendFactor(D3D12DDI_HCOMMANDLIST h, const FLOAT color[4])
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    if (!list) return;
    list->record([&](CommandStream &stream) {
        auto &packet = stream.reserveCommand<BlendFactorCommand>(CommandOpcode::BlendFactor);
        for (unsigned i = 0; i < 4; ++i) packet.factor[i] = color ? color[i] : 1.0f;
    });
}
void APIENTRY setStencilRefs(D3D12DDI_HCOMMANDLIST h,UINT front,UINT back)
{
    if(auto *list=static_cast<CommandList *>(h.pDrvPrivate)){
        list->record([&](CommandStream &stream){stream.OMSetStencilRefs(front,back);});
    }
}
void APIENTRY setStencilRef(D3D12DDI_HCOMMANDLIST h, UINT reference)
{
    setStencilRefs(h,reference,reference);
}
void APIENTRY setDepthBounds(D3D12DDI_HCOMMANDLIST h,FLOAT minimum,FLOAT maximum)
{
    if(auto *list=static_cast<CommandList *>(h.pDrvPrivate))
        list->record([&](CommandStream &stream){stream.OMSetDepthBounds(minimum,maximum);});
}
void APIENTRY setViewInstanceMask(D3D12DDI_HCOMMANDLIST h,UINT mask)
{
    if(auto *list=static_cast<CommandList *>(h.pDrvPrivate);list&&list->device->transport.viewInstancingSupported())
        list->record([&](CommandStream &stream){stream.SetViewInstanceMask(mask);});
}

void APIENTRY setDepthBias(D3D12DDI_HCOMMANDLIST h,FLOAT bias,FLOAT clamp,FLOAT slope)
{
    if(auto *list=static_cast<CommandList *>(h.pDrvPrivate)){
        list->record([&](CommandStream &stream){stream.RSSetDepthBias(bias,clamp,slope);});
    }
}
void APIENTRY setIndexStripCut(D3D12DDI_HCOMMANDLIST h,D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE cut)
{
    if(auto *list=static_cast<CommandList *>(h.pDrvPrivate)){
        list->record([&](CommandStream &stream){stream.IASetIndexStripCut(static_cast<UINT>(cut));});
    }
}
void APIENTRY setSamplePositions(D3D12DDI_HCOMMANDLIST h,UINT samples,UINT pixels,D3D12DDI_SAMPLE_POSITION *positions)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);
    if(!list)return;
    const auto count=std::uint64_t(samples)*pixels;
    if((samples||pixels)&&((pixels!=1&&pixels!=4)||samples>16||
        !(0x10116u&(1u<<samples))||count>16||!positions)){
        list->error(E_INVALIDARG);return;
    }
    static_assert(sizeof(D3D12DDI_SAMPLE_POSITION)==2);
    list->record([&](CommandStream &stream){
        auto &p=stream.reserveCommand<SamplePositionsCommand>(CommandOpcode::SetSamplePositions,
            (sizeof(SamplePositionsCommand)+count*2+7)&~UINT64_C(7));
        p.samplesPerPixel=samples;p.pixels=pixels;
        if(count)std::memcpy(&p+1,positions,static_cast<SIZE_T>(count)*2);
    });
}
static void recordRenderTargets(CommandList &list,UINT count,const ObjectId *targets,
    const AttachmentDescriptor &depth,bool hasDepth,bool present,UINT depthAccess=0)
{
    list.record([&](CommandStream &stream){
        auto &packet=stream.reserveCommand<RenderTargetsCommand>(CommandOpcode::OMSetRenderTargets,
            sizeof(RenderTargetsCommand)+count*sizeof(ObjectId));
        packet.depth=depth.view;packet.hasDepth=hasDepth;packet.count=count;
        packet.present=present;packet.depthAccess=depthAccess;
        if(count)std::memcpy(&packet+1,targets,count*sizeof(ObjectId));
    });
}

void APIENTRY setRenderTargets(D3D12DDI_HCOMMANDLIST h, UINT count, const D3D12DDI_CPU_DESCRIPTOR_HANDLE *rt,
                               BOOL range, const D3D12DDI_CPU_DESCRIPTOR_HANDLE *ds)
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    if (!list) return;
    if (count > 8 || (count && !rt)) { list->error(E_INVALIDARG); return; }
    ObjectId targets[8]{};
    AttachmentDescriptor depth{};
    if (ds && !readAttachment(*list->device, *ds, D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV, depth)) {
        list->error(E_INVALIDARG); return;
    }
    for (UINT i = 0; i < count; ++i) {
        D3D12DDI_CPU_DESCRIPTOR_HANDLE handle = range ? D3D12DDI_CPU_DESCRIPTOR_HANDLE{rt[0].ptr + i * attachmentDescriptorBytes} : rt[i];
        AttachmentDescriptor attachment{};
        if (!readAttachment(*list->device, handle, D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV, attachment)) {
            list->error(E_INVALIDARG); return;
        }
        targets[i] = attachment.view;
    }
    recordRenderTargets(*list,count,targets,depth,ds!=nullptr,rt!=nullptr);
}
static void clearUAV(D3D12DDI_HCOMMANDLIST h, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE resourceHandle, const void *values,
    UINT count, const D3D12DDI_RECT *rects, CommandOpcode opcode)
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    auto *resource = static_cast<Resource *>(resourceHandle.pDrvPrivate);
    if (!list) return;
    std::uint64_t descriptor[3]{};
    if (!resource || resource->device != list->device || !gpu.ptr || !values ||
        (count && !rects) || !readResourceDescriptor(*list->device, cpu, descriptor)) {
        list->error(E_INVALIDARG);
        return;
    }
    const bool feedback=samplerFeedbackFormat(resource->description.format);
    if(feedback&&opcode!=CommandOpcode::ClearUnorderedAccessViewUint){list->error(E_INVALIDARG);return;}
    if(feedback)count=0;
    list->record([&](CommandStream &stream) {
        auto &command = stream.reserveCommand<ClearUAVCommand>(opcode,
            sizeof(ClearUAVCommand) + std::uint64_t(count) * sizeof(D3D12_RECT));
        command.gpuDescriptor = gpu.ptr;
        command.resource = resource->identity;
        std::memcpy(command.descriptor, descriptor, sizeof(descriptor));
        if(feedback)std::memset(command.values,0,sizeof(command.values));
        else std::memcpy(command.values, values, sizeof(command.values));
        command.count = count;
        if (count) std::memcpy(reinterpret_cast<std::byte *>(&command) + sizeof(command),
            rects, std::size_t(count) * sizeof(D3D12_RECT));
    });
}
void APIENTRY clearUAVUint(D3D12DDI_HCOMMANDLIST h, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE resource, const UINT values[4],
    UINT count, const D3D12DDI_RECT *rects)
{
    clearUAV(h, gpu, cpu, resource, values, count, rects, CommandOpcode::ClearUnorderedAccessViewUint);
}
void APIENTRY clearUAVFloat(D3D12DDI_HCOMMANDLIST h, D3D12DDI_GPU_DESCRIPTOR_HANDLE gpu,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE cpu, D3D12DDI_HRESOURCE resource, const FLOAT values[4],
    UINT count, const D3D12DDI_RECT *rects)
{
    clearUAV(h, gpu, cpu, resource, values, count, rects, CommandOpcode::ClearUnorderedAccessViewFloat);
}
void APIENTRY clearRTV(D3D12DDI_HCOMMANDLIST h, D3D12DDI_CPU_DESCRIPTOR_HANDLE handle, const FLOAT color[4],
                       UINT count, const D3D12DDI_RECT *rects)
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    if (!list) return;
    AttachmentDescriptor view{};
    if (!color || (count && !rects) || !readAttachment(*list->device, handle, D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV, view) || !view.view) {
        list->error(E_INVALIDARG); return;
    }
    list->record([&](CommandStream &stream) {
        const auto bytes = std::uint64_t(count) * sizeof(D3D12_RECT);
        auto &packet = stream.reserveCommand<ClearColorCommand>(CommandOpcode::ClearRenderTargetView,
            sizeof(ClearColorCommand) + bytes);
        packet.view = view.view; packet.count = count;
        std::memcpy(packet.color, color, sizeof(packet.color));
        if (bytes) std::memcpy(reinterpret_cast<std::byte *>(&packet) + 36, rects, static_cast<SIZE_T>(bytes));
    });
}
void APIENTRY clearDSV(D3D12DDI_HCOMMANDLIST h, D3D12DDI_CPU_DESCRIPTOR_HANDLE handle, UINT flags, FLOAT depth,
                       UINT8 stencil, UINT count, const D3D12DDI_RECT *rects)
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    if (!list) return;
    AttachmentDescriptor view{};
    if ((count && !rects) || !readAttachment(*list->device, handle, D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV, view) || !view.view) {
        list->error(E_INVALIDARG); return;
    }
    list->record([&](CommandStream &stream) {
        const auto bytes = std::uint64_t(count) * sizeof(D3D12_RECT);
        auto &packet = stream.reserveCommand<ClearDepthCommand>(CommandOpcode::ClearDepthStencilView,
            sizeof(ClearDepthCommand) + bytes);
        packet.view = view.view; packet.flags = flags; packet.depth = depth; packet.stencil = stencil; packet.count = count;
        if (bytes) std::memcpy(reinterpret_cast<std::byte *>(&packet) + sizeof(packet), rects, static_cast<SIZE_T>(bytes));
    });
}

void APIENTRY beginRenderPass(D3D12DDI_HCOMMANDLIST h,UINT count,
    const D3D12DDIARG_RENDER_PASS_RENDER_TARGET_DESC_0053 *colors,
    const D3D12DDIARG_RENDER_PASS_DEPTH_STENCIL_DESC_0053 *depth,
    D3D12DDIARG_RENDER_PASS_FLAGS_0053 flags)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);
    if(!list)return;
    if(list->closed||list->renderPassActive||count>8||(count&&!colors)||(UINT(flags)&~31u)){
        list->error(E_INVALIDARG);return;
    }
    if(FAILED(list->failure))return;
    const bool resuming=(flags&D3D12DDI_RENDER_PASS_FLAG_0053_RESUMING_PASS)!=0;
    const bool suspending=(flags&D3D12DDI_RENDER_PASS_FLAG_0053_SUSPENDING_PASS)!=0;
    const auto binds=[](D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053 type){
        return type==D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_DISCARD||
            type==D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_PRESERVE||
            type==D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_CLEAR||
            type==D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0101_PRESERVE_LOCAL_RENDER;
    };
    const auto valid=[](const D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_0053 &begin,
        const D3D12DDI_RENDER_PASS_ENDING_ACCESS_0053 &end){
        return UINT(begin.Type)<=UINT(D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0101_PRESERVE_LOCAL_UAV)&&
            UINT(end.Type)<=UINT(D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0101_PRESERVE_LOCAL_UAV);
    };
    auto appendResolves=[&](const D3D12DDI_RENDER_PASS_ENDING_ACCESS_0053 &end,ObjectId identity){
        if(suspending||end.Type!=D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_RESOLVE)return true;
        const auto &resolve=end.Resolve;
        if(resolve.SubresourceCount&&!resolve.pSubresourceParameters)return false;
        for(UINT j=0;j<resolve.SubresourceCount;++j){
            const auto &p=resolve.pSubresourceParameters[j];
            const auto &r=p.SrcRect;
            const auto *rect=(r.left||r.top||r.right||r.bottom)?&r:nullptr;
            ResolveRegionCommand command{};
            if(!projectResolveRegion(*list,resolve.hDstResource,p.DstSubresource,p.DstX,p.DstY,
                resolve.hSrcResource,p.SrcSubresource,rect,resolve.Format,resolve.ResolveMode,command)||
                command.source!=identity)return false;
            list->renderPassResolves.push_back(command);
        }
        return true;
    };
    ObjectId targets[8]{};UINT bound=0,depthAccess=0;
    AttachmentDescriptor ds{};
    list->renderPassResolves.clear();
    try{
        for(UINT i=0;i<count;++i){
            const auto &rt=colors[i];
            if(!valid(rt.BeginningAccess,rt.EndingAccess)){list->error(E_INVALIDARG);return;}
            const bool raster=binds(rt.BeginningAccess.Type);
            if(!raster&&(suspending||rt.EndingAccess.Type!=D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_RESOLVE))continue;
            AttachmentDescriptor view{};
            if(!readAttachment(*list->device,rt.cpuDescriptor,D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV,view)||
                !appendResolves(rt.EndingAccess,view.resource)){
                list->error(E_INVALIDARG);return;
            }
            if(raster)targets[bound++]=view.view;
        }
        if(depth){
            if(!valid(depth->DepthBeginningAccess,depth->DepthEndingAccess)||
                !valid(depth->StencilBeginningAccess,depth->StencilEndingAccess)){
                list->error(E_INVALIDARG);return;
            }
            const bool readOnlyDepth=(flags&D3D12DDI_RENDER_PASS_FLAG_0101_BIND_READ_ONLY_DEPTH)!=0;
            const bool readOnlyStencil=(flags&D3D12DDI_RENDER_PASS_FLAG_0101_BIND_READ_ONLY_STENCIL)!=0;
            const auto depthType=depth->DepthBeginningAccess.Type,stencilType=depth->StencilBeginningAccess.Type;
            if(binds(depthType)||(readOnlyDepth&&depthType==D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0101_PRESERVE_LOCAL_SRV))depthAccess|=RenderDepth;
            if(binds(stencilType)||(readOnlyStencil&&stencilType==D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0101_PRESERVE_LOCAL_SRV))depthAccess|=RenderStencil;
            const bool resolveDepth=!suspending&&depth->DepthEndingAccess.Type==D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_RESOLVE;
            const bool resolveStencil=!suspending&&depth->StencilEndingAccess.Type==D3D12DDI_RENDER_PASS_ENDING_ACCESS_TYPE_0053_RESOLVE;
            if(depthAccess||resolveDepth||resolveStencil){
                AttachmentDescriptor view{};
                if(!readAttachment(*list->device,depth->cpuDescriptor,D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV,view)||
                    !appendResolves(depth->DepthEndingAccess,view.resource)||
                    !appendResolves(depth->StencilEndingAccess,view.resource)){
                    list->error(E_INVALIDARG);return;
                }
                if(depthAccess)ds=view;
                if((depthAccess&RenderDepth)&&readOnlyDepth)depthAccess|=RenderReadOnlyDepth;
                if((depthAccess&RenderStencil)&&readOnlyStencil)depthAccess|=RenderReadOnlyStencil;
            }
        }
    }catch(const std::bad_alloc &){list->error(E_OUTOFMEMORY);return;}
    catch(const std::length_error &){list->error(E_INVALIDARG);return;}
    if(!resuming){
        for(UINT i=0;i<count;++i)
            if(colors[i].BeginningAccess.Type==D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_CLEAR)
                clearRTV(h,colors[i].cpuDescriptor,colors[i].BeginningAccess.Clear.ClearValue.Color,0,nullptr);
        if(depth){
            UINT clearFlags=0;FLOAT clearDepth=0;UINT8 clearStencil=0;
            if(depth->DepthBeginningAccess.Type==D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_CLEAR){
                clearFlags|=D3D12_CLEAR_FLAG_DEPTH;
                clearDepth=depth->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth;
            }
            if(depth->StencilBeginningAccess.Type==D3D12DDI_RENDER_PASS_BEGINNING_ACCESS_TYPE_0053_CLEAR){
                clearFlags|=D3D12_CLEAR_FLAG_STENCIL;
                clearStencil=depth->StencilBeginningAccess.Clear.ClearValue.DepthStencil.Stencil;
            }
            if(clearFlags)clearDSV(h,depth->cpuDescriptor,clearFlags,clearDepth,clearStencil,0,nullptr);
        }
    }
    recordRenderTargets(*list,bound,targets,ds,(depthAccess&(RenderDepth|RenderStencil))!=0,bound!=0,depthAccess);
    list->renderPassActive=true;
    traceDdi("BeginRenderPass",UINT64(flags)<<32|bound,list->renderPassResolves.size());
}

void APIENTRY endRenderPass(D3D12DDI_HCOMMANDLIST h)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);
    if(!list)return;
    if(!list->renderPassActive||list->closed){list->error(E_INVALIDARG);return;}
    recordRenderTargets(*list,0,nullptr,{},false,false);
    list->record([&](CommandStream &stream){
        for(const auto &resolve:list->renderPassResolves)recordResolveRegion(stream,resolve);
    });
    traceDdi("EndRenderPass",list->renderPassResolves.size());
    list->renderPassResolves.clear();list->renderPassActive=false;
}

void APIENTRY discardResource(D3D12DDI_HCOMMANDLIST h, D3D12DDI_HRESOURCE resourceHandle,
    const D3D12DDIARG_DISCARD_RESOURCE_0003 *region)
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    auto *resource = static_cast<Resource *>(resourceHandle.pDrvPrivate);
    if (!list) return;
    if (!resource || resource->device != list->device || (region && region->NumRects && !region->pRects)) {
        list->error(E_INVALIDARG); return;
    }
    if(samplerFeedbackFormat(resource->description.format)){
        FeedbackMapLayout map{};
        if(!feedbackMapLayout(resource->description,map)){list->error(E_INVALIDARG);return;}
        const auto total=map.mipLevels*map.slices;
        const auto first=region?region->FirstSubresource:0u;
        const auto count=region?region->NumSubresources:total;
        if(!count||first>=total||count>total-first){list->error(E_INVALIDARG);return;}
        list->record([&](CommandStream &stream){
            auto &c=stream.reserveCommand<ClearUAVCommand>(CommandOpcode::ClearUnorderedAccessViewUint);
            c.resource=resource->identity;c.reserved=ClearUAVFeedbackDiscard;
            c.descriptor[0]=first;c.descriptor[1]=count;
        });
        return;
    }
    list->record([](CommandStream &) {});
}

void APIENTRY setStreamOutputTargets(D3D12DDI_HCOMMANDLIST h,UINT first,UINT count,
    const D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW *views)
{
    auto *list=static_cast<CommandList *>(h.pDrvPrivate);
    if(!list)return;
    if(first>4||count>4-first){list->error(E_INVALIDARG);return;}
    list->record([&](CommandStream &stream){
        auto &p=stream.reserveCommand<StreamOutputTargetsCommand>(CommandOpcode::StreamOutputTargets,
            sizeof(StreamOutputTargetsCommand)+(views?count*sizeof(StreamOutputView):0));
        p.first=first;p.count=count;p.present=views!=nullptr;
        auto *entries=reinterpret_cast<StreamOutputView *>(&p+1);
        if(views)for(UINT i=0;i<count;++i)entries[i]={views[i].BufferLocation,views[i].SizeInBytes,views[i].BufferFilledSizeLocation};
    });
}

void APIENTRY setMarker(D3D12DDI_HCOMMANDLIST h, UINT64)
{
    if (auto *list = static_cast<CommandList *>(h.pDrvPrivate))
        list->record([](CommandStream &) {});
}

void APIENTRY writeBufferImmediate(D3D12DDI_HCOMMANDLIST h, UINT count,
    const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *parameters,
    const D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *modes)
{
    auto *list = static_cast<CommandList *>(h.pDrvPrivate);
    if (!list || !count) return;
    if (!parameters) { list->error(E_INVALIDARG); return; }
    UINT maximumMode = 0;
    for (UINT i = 0; i < count; ++i) {
        const auto mode = modes ? static_cast<UINT>(modes[i]) : 0u;
        if (mode > 2 || !parameters[i].Dst || (parameters[i].Dst & 3)) {
            list->error(E_INVALIDARG); return;
        }
        maximumMode = std::max(maximumMode,mode);
    }
    list->record([&](CommandStream &stream) {
        auto &packet = stream.reserveCommand<ImmediateWriteCommand>(CommandOpcode::WriteBufferImmediate,
            sizeof(ImmediateWriteCommand) + std::uint64_t(count) * sizeof(ImmediateWriteEntry));
        packet.count = count;
        packet.maximumMode = maximumMode;
        auto *entries = reinterpret_cast<ImmediateWriteEntry *>(&packet + 1);
        for (UINT i = 0; i < count; ++i)
            entries[i] = {parameters[i].Dst, parameters[i].Value, modes ? static_cast<UINT>(modes[i]) : 0u};
    });
}

static void copyBufferImpl(D3D12DDI_HCOMMANDLIST list,D3D12DDIARG_BUFFER_PLACEMENT destination,
    D3D12DDIARG_BUFFER_PLACEMENT source,UINT64 bytes,bool atomic)
{
    auto *recording = static_cast<CommandList *>(list.pDrvPrivate);
    if (!recording)
        return;
    auto *src = static_cast<Resource *>(source.BaseAddress.UMD.hResource.pDrvPrivate);
    auto *dst = static_cast<Resource *>(destination.BaseAddress.UMD.hResource.pDrvPrivate);
    if (!src || !dst || src->device != recording->device || dst->device != recording->device) {
        recording->error(E_INVALIDARG);
        return;
    }
    if(atomic){
        if(!recording->device->transport.atomicCopy32Supported()||bytes!=4){
            recording->error(E_NOTIMPL);return;
        }
        if((destination.BaseAddress.UMD.Offset|source.BaseAddress.UMD.Offset)&3){
            recording->error(E_INVALIDARG);return;
        }
    }
    recording->record([&](CommandStream &stream) {
        stream.CopyBufferRegion(dst->identity, destination.BaseAddress.UMD.Offset,
                                src->identity, source.BaseAddress.UMD.Offset, bytes,atomic);
    });
}

void APIENTRY copyBuffer(D3D12DDI_HCOMMANDLIST list,D3D12DDIARG_BUFFER_PLACEMENT destination,
    D3D12DDIARG_BUFFER_PLACEMENT source,UINT64 bytes)
{copyBufferImpl(list,destination,source,bytes,false);}

void APIENTRY atomicCopyBuffer(D3D12DDI_HCOMMANDLIST list,D3D12DDIARG_BUFFER_PLACEMENT destination,
    D3D12DDIARG_BUFFER_PLACEMENT source,UINT64 bytes)
{copyBufferImpl(list,destination,source,bytes,true);}

void APIENTRY copyTiles(D3D12DDI_HCOMMANDLIST lh,D3D12DDI_HRESOURCE rh,
    const D3D12DDI_TILED_RESOURCE_COORDINATE *coord,const D3D12DDI_TILE_REGION_SIZE *size,
    D3D12DDI_HRESOURCE bh,UINT64 offset,D3D12DDI_TILE_COPY_FLAGS flags)
{
    auto *list=static_cast<CommandList *>(lh.pDrvPrivate);
    if(!list)return;
    const auto *resource=static_cast<const Resource *>(rh.pDrvPrivate),*buffer=static_cast<const Resource *>(bh.pDrvPrivate);
    if(!resource||!buffer||resource->device!=list->device||buffer->device!=list->device||
        !resource->identity||(resource->description.dimension!=1&&resource->description.dimension!=3)||
        buffer->description.dimension!=1||!coord||!size||
        (static_cast<UINT>(flags)&~7u)||((static_cast<UINT>(flags)&6u)==6u)){
        list->error(E_INVALIDARG);return;
    }
    if(!size->NumTiles)return;
    list->record([&](CommandStream &stream){
        auto &packet=stream.reserveCommand<CopyTilesCommand>(CommandOpcode::CopyTiles);
        packet.resource=resource->identity;packet.buffer=buffer->identity;packet.bufferOffset=offset;
        packet.start={coord->X,coord->Y,coord->Z,coord->Subresource};
        packet.size={size->NumTiles,size->UseBox!=FALSE,size->Width,size->Height,size->Depth};
        packet.flags=static_cast<UINT>(flags);packet.format=resource->description.format;
    });
}

struct QueueScheduler {
    Device &device;
    std::shared_ptr<CommandQueueState> state;
    D3DKMT_HANDLE fence = 0;
    HANDLE ready = nullptr;
    PTP_WAIT wait = nullptr;
    std::mutex lock;
    bool stopping = false;
    std::list<std::function<HRESULT()>> submissions;
    UINT64 submitted = 0, completed = 0;
    HRESULT failure = S_OK;

    explicit QueueScheduler(const std::shared_ptr<CommandQueueState> &queue)
        : device(*queue->device), state(queue) {}

    static void retire(Device &owner, std::shared_ptr<QueueScheduler> &scheduler)
    {
        if (!scheduler) return;
        scheduler.reset();
        auto &queues = owner.scheduledQueues;
        for (;;) {
            std::unique_lock<std::mutex> guard(owner.queueMutex);
            auto found = std::find_if(queues.begin(), queues.end(), [](const auto &entry) {
                return entry.use_count() == 1 && entry->idle();
            });
            if (found == queues.end()) return;
            auto done = std::move(*found);
            queues.erase(found);
            guard.unlock();
        }
    }

    bool idle()
    {
        std::lock_guard<std::mutex> guard(lock);
        return submissions.empty();
    }

    ~QueueScheduler()
    {
        if (wait) {
            {
                std::lock_guard<std::mutex> guard(lock);
                stopping = true;
                SetThreadpoolWait(wait, nullptr, nullptr);
            }
            WaitForThreadpoolWaitCallbacks(wait, TRUE);
            CloseThreadpoolWait(wait);
        }
        if (ready) CloseHandle(ready);
        if (fence) {
            D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT args{fence};
            device.error(device.kernelCallbacks->pfnDestroySynchronizationObjectCb(device.runtime.handle, &args));
        }
    }

    HRESULT initialize()
    {
        const auto &km = *device.kernelCallbacks;
        if (!km.pfnCreateSynchronizationObject2Cb || !km.pfnDestroySynchronizationObjectCb ||
            !km.pfnSignalSynchronizationObject2Cb ||
            !km.pfnWaitForSynchronizationObjectFromGpuCb || !km.pfnSignalSynchronizationObjectFromCpuCb)
            return DXGI_ERROR_UNSUPPORTED;
        ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ready) return HRESULT_FROM_WIN32(GetLastError());
        wait = CreateThreadpoolWait(dispatch, this, nullptr);
        if (!wait) return HRESULT_FROM_WIN32(GetLastError());
        D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 args{};
        args.Info.Type = D3DDDI_MONITORED_FENCE;
        args.Info.MonitoredFence.EngineAffinity = 1;
        const auto hr = km.pfnCreateSynchronizationObject2Cb(device.runtime.handle, &args);
        if (FAILED(hr)) return hr;
        fence = args.hSyncObject;
        return fence ? S_OK : E_UNEXPECTED;
    }

    HRESULT enqueue(HANDLE context, std::function<HRESULT()> work)
    {
        std::lock_guard<std::mutex> guard(lock);
        if (FAILED(failure)) return failure;
        if (submitted == UINT64_MAX - 1) return E_FAIL;
        submissions.push_back(std::move(work));
        const auto &km = *device.kernelCallbacks;
        const UINT64 finish = submitted + 1;
        D3DDDICB_SIGNALSYNCHRONIZATIONOBJECT2 signal{};
        signal.hContext = context;
        signal.Flags.EnqueueCpuEvent = TRUE;
        signal.CpuEventHandle = ready;
        auto hr = km.pfnSignalSynchronizationObject2Cb(device.runtime.handle, &signal);
        if (SUCCEEDED(hr)) {
            D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU gpu{};
            gpu.hContext = context;
            gpu.ObjectCount = 1;
            gpu.ObjectHandleArray = &fence;
            gpu.MonitoredFenceValueArray = &finish;
            hr = km.pfnWaitForSynchronizationObjectFromGpuCb(device.runtime.handle, &gpu);
        }
        if (FAILED(hr)) {
            submissions.pop_back();
            failure = hr;
            return hr;
        }
        submitted = finish;
        if (submissions.size() == 1) SetThreadpoolWait(wait, ready, nullptr);
        return S_OK;
    }

    static void CALLBACK dispatch(PTP_CALLBACK_INSTANCE, void *data, PTP_WAIT, TP_WAIT_RESULT)
    {
        auto &queue = *static_cast<QueueScheduler *>(data);
        std::unique_lock<std::mutex> guard(queue.lock);
        if (queue.stopping) return;
        auto work = std::move(queue.submissions.front());
        auto hr = queue.failure;
        guard.unlock();
        if (SUCCEEDED(hr)) {
            try { hr = work(); }
            catch (const std::bad_alloc &) { hr = E_OUTOFMEMORY; }
        }
        work = {};
        auto &owner = queue.device;
        if (FAILED(hr)) owner.error(hr);
        ++queue.completed;
        D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal{1, &queue.fence, &queue.completed};
        const auto status = owner.kernelCallbacks->pfnSignalSynchronizationObjectFromCpuCb(owner.runtime.handle, &signal);
        if (FAILED(status)) owner.error(status);
        guard.lock();
        queue.submissions.pop_front();
        if (FAILED(hr)) queue.failure = hr;
        if (FAILED(status)) {
            queue.failure = status;
            queue.submissions.clear();
        }
        if (!queue.stopping && !queue.submissions.empty()) SetThreadpoolWait(queue.wait, queue.ready, nullptr);
    }
};

HRESULT CommandQueue::schedule(std::function<HRESULT()> work)
{
    return scheduler->enqueue(context, std::move(work));
}

SIZE_T APIENTRY queueSize(D3D12DDI_HDEVICE device,
    const D3D12DDIARG_CREATECOMMANDQUEUE_0023 *args)
{
    return device.pDrvPrivate && args ? sizeof(CommandQueue) : 0;
}

HRESULT APIENTRY createQueue(D3D12DDI_HDEVICE handle,
    const D3D12DDIARG_CREATECOMMANDQUEUE_0023 *args,
    D3D12DDI_HCOMMANDQUEUE queueHandle, D3D12DDI_HRTCOMMANDQUEUE runtime)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !args || !queueHandle.pDrvPrivate || !runtime.handle ||
        !device->callbacks.pfnDestroyContextCb ||
        args->NodeMask > 1 || args->QueueCreationFlags != D3D12DDI_COMMAND_QUEUE_CREATION_FLAG_NONE)
        return E_INVALIDARG;
#if defined(_WIN32)
    using QueueContext = D3DDDICB_CREATECONTEXT;
    auto createContext = device->callbacks.pfnCreateContextCb;
#else
    using QueueContext = D3DDDICB_CREATECONTEXTVIRTUAL;
    auto createContext = device->callbacks.pfnCreateContextVirtualCb;
#endif
    if (!createContext)
        return E_INVALIDARG;
    try {
        auto state = std::make_shared<CommandQueueState>();
        state->device = device;
        state->identity = 0;
        HRESULT status = device->transport.createQueue(state->identity,state->completion);
        traceDdi("CreateQueue.native", args->QueueFlags, state->identity, status);
        if (FAILED(status))
            return status;
        AsbGpuQueueBinding binding{};
        if (!device->transport.queueBinding(state->identity, binding))
            return DXGI_ERROR_UNSUPPORTED;
        std::shared_ptr<QueueScheduler> scheduler;
        if (device->transport.usesHdv()) {
            scheduler = std::make_shared<QueueScheduler>(state);
            status = scheduler->initialize();
            traceDdi("CreateQueue.scheduler", args->QueueFlags, 0, status);
            if (FAILED(status)) return status;
            std::lock_guard<std::mutex> guard(device->queueMutex);
            device->scheduledQueues.push_back(scheduler);
        }
        QueueContext context{};
        context.EngineAffinity = 1;
        context.Flags.SynchronizationOnly =
            !(args->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_3D);
        context.pPrivateDriverData = &binding;
        context.PrivateDriverDataSize = sizeof(binding);
        status = createContext(runtime, &context);
        traceDdi("CreateQueue.context", args->QueueFlags, context.hContext != nullptr, status);
        if (FAILED(status) || !context.hContext) {
            QueueScheduler::retire(*device, scheduler);
            return FAILED(status) ? status : E_UNEXPECTED;
        }
        auto *queue = ::new (queueHandle.pDrvPrivate) CommandQueue;
        queue->state = std::move(state);
        queue->runtime = runtime;
        queue->context = context.hContext;
        queue->scheduler = std::move(scheduler);
        return S_OK;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}

void APIENTRY destroyQueue(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDQUEUE queueHandle)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    auto *queue = static_cast<CommandQueue *>(queueHandle.pDrvPrivate);
    if (!device || !queue || queue->state->device != device)
        return;
    D3DDDICB_DESTROYCONTEXT context{};
    context.hContext = queue->context;
    device->error(device->callbacks.pfnDestroyContextCb(queue->runtime, &context));
    QueueScheduler::retire(*device, queue->scheduler);
    queue->~CommandQueue();
}

SIZE_T APIENTRY poolSize(D3D12DDI_HDEVICE device,
    const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *description)
{
    return device.pDrvPrivate && description ? sizeof(CommandPool) : 0;
}

HRESULT APIENTRY createPool(D3D12DDI_HDEVICE device,
    const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *description, D3D12DDI_HCOMMANDPOOL_0040 handle)
{
    if (!device.pDrvPrivate || !description || !handle.pDrvPrivate)
        return E_INVALIDARG;
    try {
        auto state = std::make_shared<CommandPoolState>(static_cast<Device *>(device.pDrvPrivate));
        ::new (handle.pDrvPrivate) CommandPool{std::move(state)};
        return S_OK;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}

void APIENTRY destroyPool(D3D12DDI_HDEVICE device, D3D12DDI_HCOMMANDPOOL_0040 handle)
{
    auto *pool = static_cast<CommandPool *>(handle.pDrvPrivate);
    if (!pool || pool->state->device != device.pDrvPrivate)
        return;
    {
        std::lock_guard<std::mutex> lock(pool->state->lock);
        pool->state->alive = false;
    }
    pool->~CommandPool();
}

void APIENTRY resetPool(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDPOOL_0040 poolHandle)
{
    auto *pool = static_cast<CommandPool *>(poolHandle.pDrvPrivate);
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !pool || pool->state->device != device)
        return;
    std::lock_guard<std::mutex> lock(pool->state->lock);
    for (const auto &submission : pool->state->submissions) {
        std::uint64_t completed = 0;
        const auto required = submission.deferred ? submission.deferred->load() : submission.completion;
        const auto status = required ? device->transport.queryCompletion(submission.queue->identity, completed,
            submission.queue->completion, required) : E_INVALIDARG;
        if (FAILED(status) || completed < required) {
            device->error(FAILED(status) ? status : E_INVALIDARG);
            return;
        }
    }
    if (pool->state->generation == std::numeric_limits<std::uint64_t>::max()) {
        device->error(E_FAIL);
        return;
    }
    pool->state->submissions.clear();
    ++pool->state->generation;
}

SIZE_T APIENTRY recorderSize(D3D12DDI_HDEVICE device,
    const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *description)
{
    return device.pDrvPrivate && description ? sizeof(CommandRecorder) : 0;
}

HRESULT APIENTRY createRecorder(D3D12DDI_HDEVICE device,
    const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *description, D3D12DDI_HCOMMANDRECORDER_0040 handle)
{
    if (!device.pDrvPrivate || !description || !handle.pDrvPrivate)
        return E_INVALIDARG;
    ::new (handle.pDrvPrivate) CommandRecorder{static_cast<Device *>(device.pDrvPrivate), {}};
    traceDdi("CreateCommandRecorder", description->QueueFlags, description->RecorderFlags);
    return S_OK;
}

void APIENTRY destroyRecorder(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDRECORDER_0040 handle)
{
    if (auto *recorder = static_cast<CommandRecorder *>(handle.pDrvPrivate))
        recorder->~CommandRecorder();
}

void APIENTRY setRecorderPool(D3D12DDI_HDEVICE device, D3D12DDI_HCOMMANDRECORDER_0040 recorderHandle,
    D3D12DDI_HCOMMANDPOOL_0040 poolHandle)
{
    auto *recorder = static_cast<CommandRecorder *>(recorderHandle.pDrvPrivate);
    auto *pool = static_cast<CommandPool *>(poolHandle.pDrvPrivate);
    if (!recorder || recorder->device != device.pDrvPrivate)
        return;
    if (pool && pool->state->device != recorder->device) {
        recorder->device->error(E_INVALIDARG);
        return;
    }
    recorder->pool = pool ? pool->state : nullptr;
    traceDdi("SetRecorderPool", pool!=nullptr);
}

void APIENTRY executeLists(D3D12DDI_HCOMMANDQUEUE handle, UINT count,
                           const D3D12DDI_HCOMMANDLIST *lists)
{
    auto *queue = static_cast<CommandQueue *>(handle.pDrvPrivate);
    if (!queue)
        return;
    auto *device = queue->state->device;
    if (count && !lists) {
        device->error(E_INVALIDARG);
        return;
    }
    std::lock_guard<std::mutex> queueLock(queue->execution);
    try {
        std::vector<ObjectId> descriptorHeapIdentities;
        std::vector<std::shared_ptr<CommandPoolState>> pools;
        bool empty = count != 0;
        pools.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            auto *list = static_cast<CommandList *>(lists[i].pDrvPrivate);
            if (!list || list->device != device || !list->closed ||
                list->type==D3D12DDI_COMMAND_LIST_TYPE_BUNDLE||
                !list->pool || FAILED(list->failure)) {
                device->error(E_INVALIDARG);
                return;
            }
            pools.push_back(list->pool);
            if (list->stream.hasWork()) empty = false;
            descriptorHeapIdentities.insert(descriptorHeapIdentities.end(),list->descriptorHeapIdentities.begin(),list->descriptorHeapIdentities.end());
        }
        std::sort(pools.begin(), pools.end(),
            [](const auto &a, const auto &b) { return std::less<CommandPoolState *>{}(a.get(), b.get()); });
        pools.erase(std::unique(pools.begin(), pools.end()), pools.end());
        std::vector<std::unique_lock<std::mutex>> poolLocks;
        poolLocks.reserve(pools.size());
        for (auto &pool : pools)
            poolLocks.emplace_back(pool->lock);
        for (UINT i = 0; i < count; ++i) {
            auto *list = static_cast<CommandList *>(lists[i].pDrvPrivate);
            if (!list->pool->alive || list->generation != list->pool->generation) {
                device->error(E_INVALIDARG);
                return;
            }
        }
        if (empty) return;
        // Allocate bookkeeping before accepting any GPU work.
        for (auto &pool : pools)
            pool->submissions.reserve(pool->submissions.size() + 1);
        std::sort(descriptorHeapIdentities.begin(),descriptorHeapIdentities.end());
        descriptorHeapIdentities.erase(std::unique(descriptorHeapIdentities.begin(),descriptorHeapIdentities.end()),descriptorHeapIdentities.end());
        const auto published=publishPendingTypedViews(*device,descriptorHeapIdentities);
        if(FAILED(published)){device->error(published);return;}
        std::vector<GpuPvTransport::InlineRecording> recordings;
        std::vector<std::shared_ptr<PublishedRecording>> leases;
        std::vector<std::byte> payload;
        recordings.reserve(count);
        const auto publish = [&](CommandList &list) {
            auto handle = std::make_shared<PublishedRecording>(device);
            const auto result = device->transport.publishRecording(list.stream, handle->identity);
            if (SUCCEEDED(result)) list.remote = std::move(handle);
            return result;
        };
        for (UINT i = 0; i < count; ++i) {
            auto &list = *static_cast<CommandList *>(lists[i].pDrvPrivate);
            if (!list.remote && list.executedInline) {
                const auto result = publish(list);
                if (FAILED(result)) { device->error(result); return; }
            }
            recordings.push_back({list.remote ? list.remote->identity : 0, &list.stream});
        }
        UINT inlineCount = count;
        auto status = GpuPvTransport::encodeInline(recordings.data(), count, payload);
        if (FAILED(status)) { device->error(status); return; }
        if (status == S_FALSE) {
            if (count > ASB_GPU_RPC_DATA_CAP / sizeof(ObjectId)) { device->error(E_INVALIDARG); return; }
            inlineCount = 0;
            payload.resize(count * sizeof(ObjectId));
        }
        for (UINT i = 0; i < count; ++i) {
            auto &list = *static_cast<CommandList *>(lists[i].pDrvPrivate);
            if (!inlineCount) {
                if (!list.remote) {
                    status = publish(list);
                    if (FAILED(status)) { device->error(status); return; }
                }
                std::memcpy(payload.data() + i * sizeof(ObjectId), &list.remote->identity, sizeof(ObjectId));
            }
            if (list.remote && queue->scheduler) leases.push_back(list.remote);
        }
        std::uint64_t completion = 0;
        const auto id = queue->state->identity;
        std::shared_ptr<std::atomic<UINT64>> deferred;
        if (queue->scheduler) {
            deferred = std::make_shared<std::atomic<UINT64>>(0);
            status = queue->schedule([device, id, payload = std::move(payload), inlineCount, deferred,
                                      leases = std::move(leases)] {
                std::uint64_t value = 0;
                const auto result = device->transport.execute(id, payload, inlineCount, value);
                if (SUCCEEDED(result)) deferred->store(value);
                return result;
            });
        } else status = device->transport.execute(id, payload, inlineCount, completion);
        if (FAILED(status)) {
            device->error(status);
            return;
        }
        for (auto &pool : pools) {
            auto found = std::find_if(pool->submissions.begin(), pool->submissions.end(),
                [&](const auto &submission) { return submission.queue == queue->state; });
            CommandPoolState::Submission submission{queue->state, completion, deferred};
            if (found != pool->submissions.end()) *found = std::move(submission);
            else pool->submissions.push_back(std::move(submission));
        }
        for (UINT i = 0; i < inlineCount; ++i)
            if (!recordings[i].remote) static_cast<CommandList *>(lists[i].pDrvPrivate)->executedInline = true;
    } catch (const std::bad_alloc &) {
        device->error(E_OUTOFMEMORY);
    }
}

static_assert(std::is_same_v<decltype(&commandListSize), PFND3D12DDI_CALC_PRIVATE_COMMAND_LIST_SIZE_0040>);
static_assert(std::is_same_v<decltype(&createCommandList), PFND3D12DDI_CREATE_COMMAND_LIST_0040>);
static_assert(std::is_same_v<decltype(&destroyCommandList), PFND3D12DDI_DESTROYCOMMANDLIST>);
static_assert(std::is_same_v<decltype(&beginRenderPass), PFND3D12DDI_BEGIN_RENDER_PASS_0053>);
static_assert(std::is_same_v<decltype(&endRenderPass), PFND3D12DDI_END_RENDER_PASS_0053>);
static_assert(std::is_same_v<decltype(&resetCommandList), PFND3D12DDI_RESETCOMMANDLIST_0040>);
static_assert(std::is_same_v<decltype(&closeCommandList), PFND3D12DDI_CLOSECOMMANDLIST>);
static_assert(std::is_same_v<decltype(&draw), PFND3D12DDI_DRAWINSTANCED>);
static_assert(std::is_same_v<decltype(&drawIndexed), PFND3D12DDI_DRAWINDEXEDINSTANCED>);
static_assert(std::is_same_v<decltype(&dispatch), PFND3D12DDI_DISPATCH>);
static_assert(std::is_same_v<decltype(&setTopology), PFND3D12DDI_IA_SETTOPOLOGY_0003>);
static_assert(std::is_same_v<decltype(&copyBuffer), PFND3D12DDI_COPYBUFFERREGION_0003>);
static_assert(std::is_same_v<decltype(&queueSize), PFND3D12DDI_CALCPRIVATECOMMANDQUEUESIZE_0023>);
static_assert(std::is_same_v<decltype(&createQueue), PFND3D12DDI_CREATECOMMANDQUEUE_0023>);
static_assert(std::is_same_v<decltype(&destroyQueue), PFND3D12DDI_DESTROYCOMMANDQUEUE>);
static_assert(std::is_same_v<decltype(&executeLists), PFND3D12DDI_EXECUTECOMMANDLISTS>);
static_assert(std::is_same_v<decltype(&createPool), PFND3D12DDI_CREATE_COMMAND_POOL_0040>);
static_assert(std::is_same_v<decltype(&resetPool), PFND3D12DDI_RESET_COMMAND_POOL_0040>);
static_assert(std::is_same_v<decltype(&createRecorder), PFND3D12DDI_CREATE_COMMAND_RECORDER_0040>);
static_assert(std::is_same_v<decltype(&setRecorderPool), PFND3D12DDI_COMMAND_RECORDER_SET_COMMAND_POOL_AS_TARGET_0040>);

} // namespace ddi
} // namespace asb
