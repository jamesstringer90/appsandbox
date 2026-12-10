#include "ddi-barriers.h"
#include "ddi-resources.h"
#include <type_traits>

namespace asb::ddi {
namespace {
bool projectResource(CommandList &list, D3D12DDI_HRESOURCE handle, ObjectId &identity, bool nullable)
{
    auto *resource = static_cast<Resource *>(handle.pDrvPrivate);
    if (!resource) {
        identity = 0;
        return nullable;
    }
    if (resource->device != list.device)
        return false;
    identity = resource->identity;
    return identity != 0;
}
}

void APIENTRY resourceBarriers(D3D12DDI_HCOMMANDLIST lh, UINT count, const D3D12DDIARG_RESOURCE_BARRIER_0022 *barriers)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list)
        return;
    if (count && !barriers) { list->error(E_INVALIDARG); return; }
    list->record([&](CommandStream &stream) {
        for (UINT i = 0; i < count; ++i) {
            const auto &source = barriers[i];
            BarrierCommand target{};
            target.flags = static_cast<UINT>(source.Flags);
            target.subresource = UINT32_MAX;
            bool valid = false;
            switch (source.Type) {
            case D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION:
                target.kind = static_cast<UINT>(BarrierKind::Transition);
                target.beforeAccess = static_cast<UINT>(source.Transition.StateBefore);
                target.afterAccess = static_cast<UINT>(source.Transition.StateAfter);
                target.subresource = source.Transition.Subresource;
                valid = projectResource(*list, source.Transition.hResource, target.resource, false);
                break;
            case D3D12DDI_RESOURCE_BARRIER_TYPE_UAV:
                target.kind = static_cast<UINT>(BarrierKind::UAV);
                target.beforeAccess = target.afterAccess = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                valid = projectResource(*list, source.UAV.hResource, target.resource, true);
                break;
            case D3D12DDI_RESOURCE_BARRIER_TYPE_0022_RANGED:
                target.kind = static_cast<UINT>(BarrierKind::Ranged);
                target.subresource = source.Ranged.Subresource;
                if(list->device->transport.atomicCopy32Supported()){
                    const auto split=source.Flags&(D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY|D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY);
                    if(!split||(split&D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY))target.cacheOperation|=BarrierCacheAcquire;
                    if(!split||(split&D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY))target.cacheOperation|=BarrierCacheRelease;
                    if(source.Flags&D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ATOMIC_COPY)target.cacheOperation|=BarrierCacheAtomic;
                }
                valid = projectResource(*list, source.Ranged.hResource, target.resource, true);
                break;
            default: break;
            }
            if (!valid) { list->error(E_INVALIDARG); return; }
            stream.ResourceBarrier(target);
        }
    });
}

template<class Barrier>
void enhancedBarriersCommon(D3D12DDI_HCOMMANDLIST lh, UINT32 count,const Barrier *barriers)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list)
        return;
    if (count && !barriers) { list->error(E_INVALIDARG); return; }
    list->record([&](CommandStream &stream) {
        for (UINT i = 0; i < count; ++i) {
            const auto &source = barriers[i];
            BarrierCommand target{};
            target.kind = static_cast<UINT>(BarrierKind::Enhanced);
            target.subresource = UINT32_MAX;
            auto project = [&](const auto &barrier) {
                target.beforeSync = static_cast<UINT>(barrier.SyncBefore);
                target.afterSync = static_cast<UINT>(barrier.SyncAfter);
                target.beforeAccess = static_cast<UINT>(barrier.AccessBefore);
                target.afterAccess = static_cast<UINT>(barrier.AccessAfter);
            };
            bool valid = true;
            switch (source.Type) {
            case D3D12DDI_BARRIER_TYPE_GLOBAL:
                project(source.GlobalBarrier);
                break;
            case D3D12DDI_BARRIER_TYPE_TEXTURE:
                project(source.TextureBarrier);
                target.flags = static_cast<UINT>(source.TextureBarrier.Flags);
                valid = projectResource(*list, source.TextureBarrier.hResource, target.resource, false);
                break;
            case D3D12DDI_BARRIER_TYPE_BUFFER:
                project(source.BufferBarrier);
                valid = projectResource(*list, source.BufferBarrier.hResource, target.resource, false);
                break;
            case D3D12DDI_BARRIER_TYPE_RANGED:
                if constexpr(std::is_same_v<Barrier,D3D12DDIARG_BARRIER_0094>){
                    // 0094 replaces the old sync/access/subresource-range
                    // record with an acquire/release/atomic range record.
                    // The native replay's Ranged path orders the actual
                    // encoder boundary conservatively across the whole resource.
                    target.kind=static_cast<UINT>(BarrierKind::Ranged);
                    target.subresource=source.RangedBarrier.Subresource;
                    if(list->device->transport.atomicCopy32Supported()){
                        const auto flags=source.RangedBarrier.Flags;
                        if(flags&D3D12DDI_RANGED_BARRIER_FLAG_ACQUIRE_0094)target.cacheOperation|=BarrierCacheAcquire;
                        if(flags&D3D12DDI_RANGED_BARRIER_FLAG_RELEASE_0094)target.cacheOperation|=BarrierCacheRelease;
                        if(flags&D3D12DDI_RANGED_BARRIER_FLAG_ATOMIC_COPY_0094)target.cacheOperation|=BarrierCacheAtomic;
                    }
                }else {
                    project(source.RangedBarrier);
                    if(list->device->transport.atomicCopy32Supported()&&(source.RangedBarrier.Flags&D3D12DDI_RANGED_BARRIER_FLAG_ATOMIC_COPY)){
                        target.kind=static_cast<UINT>(BarrierKind::Ranged);
                        target.cacheOperation=BarrierCacheAcquire|BarrierCacheRelease|BarrierCacheAtomic;
                    }
                }
                target.flags = static_cast<UINT>(source.RangedBarrier.Flags);
                valid = projectResource(*list, source.RangedBarrier.hResource, target.resource, true);
                break;
            default: valid = false; break;
            }
            if (!valid) { list->error(E_INVALIDARG); return; }
            stream.ResourceBarrier(target);
        }
    });
}

void APIENTRY enhancedBarriers(D3D12DDI_HCOMMANDLIST lh,UINT32 count,const D3D12DDIARG_BARRIER_0088 *barriers)
{enhancedBarriersCommon(lh,count,barriers);}
void APIENTRY enhancedBarriers94(D3D12DDI_HCOMMANDLIST lh,UINT32 count,const D3D12DDIARG_BARRIER_0094 *barriers)
{enhancedBarriersCommon(lh,count,barriers);}
static_assert(std::is_same_v<decltype(&enhancedBarriers94),PFND3D12DDI_BARRIER_0094>);

namespace {
bool projectCopyLocation(CommandList &list, const D3D12DDIARG_BUFFER_PLACEMENT *base,
                         const D3D12DDIARG_PLACED_RESOURCE &placed, TextureCopyLocation &out)
{
    if (!base) return false;
    const auto &binding = base->BaseAddress.UMD;
    const auto *resource = static_cast<Resource *>(binding.hResource.pDrvPrivate);
    if (!resource || resource->device != list.device) return false;
    out.resource = resource->identity;
    out.offset = binding.Offset;
    out.layout = static_cast<UINT>(placed.Layout);
    if (placed.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) {
        out.format = resource->description.format;
        return resource->description.dimension != D3D12_RESOURCE_DIMENSION_BUFFER;
    }
    if (!placed.pLayout || resource->description.dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        return false;
    if (placed.Layout == D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED) {
        const auto &p = *static_cast<const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *>(placed.pLayout);
        out.format = static_cast<UINT>(p.Format);
        out.physicalWidth = p.PhysicalWidth; out.physicalHeight = p.PhysicalHeight; out.physicalDepth = p.PhysicalDepth;
        out.rowPitch = p.Pitch; out.slicePitch = p.SlicePitch;
        return true;
    }
    if (placed.Layout == D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED) {
        const auto &p = *static_cast<const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *>(placed.pLayout);
        out.format = static_cast<UINT>(p.Format);
        out.width = p.VirtualWidth; out.height = p.VirtualHeight; out.depth = p.VirtualDepth;
        out.physicalWidth = p.PhysicalWidth; out.physicalHeight = p.PhysicalHeight; out.physicalDepth = p.PhysicalDepth;
        out.rowPitch = p.Pitch; out.slicePitch = p.SlicePitch;
        return true;
    }
    return false;
}
}

void APIENTRY copyTexture(D3D12DDI_HCOMMANDLIST lh, const D3D12DDIARG_BUFFER_PLACEMENT *destination,
    D3D12DDIARG_PLACED_RESOURCE destinationLayout, UINT x, UINT y, UINT z,
    const D3D12DDIARG_BUFFER_PLACEMENT *source, D3D12DDIARG_PLACED_RESOURCE sourceLayout, const D3D12DDI_BOX *box)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list) return;
    TextureCopyLocation dst{}, src{};
    if (!projectCopyLocation(*list, destination, destinationLayout, dst) ||
        !projectCopyLocation(*list, source, sourceLayout, src) ||
        (box && (box->Left < 0 || box->Top < 0 || box->Front < 0 || box->Right < box->Left ||
                 box->Bottom < box->Top || box->Back < box->Front))) {
        list->error(E_INVALIDARG); return;
    }
    list->record([&](CommandStream &stream) {
        auto &packet = stream.reserveCommand<CopyTextureCommand>(CommandOpcode::CopyTextureRegion);
        packet.destination = dst; packet.source = src;
        packet.x = x; packet.y = y; packet.z = z; packet.hasBox = box != nullptr;
        if (box) packet.box = {static_cast<UINT>(box->Left), static_cast<UINT>(box->Top), static_cast<UINT>(box->Front),
            static_cast<UINT>(box->Right), static_cast<UINT>(box->Bottom), static_cast<UINT>(box->Back)};
    });
}

void APIENTRY copyResource(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HRESOURCE destination, D3D12DDI_HRESOURCE source)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list)
        return;
    ObjectId dst = 0, src = 0;
    if (!projectResource(*list, destination, dst, false) || !projectResource(*list, source, src, false)) {
        list->error(E_INVALIDARG);
        return;
    }
    const auto *dstResource = static_cast<Resource *>(destination.pDrvPrivate);
    const auto *srcResource = static_cast<Resource *>(source.pDrvPrivate);
    list->record([&](CommandStream &stream) {
        stream.CopyResource(dst, src, dstResource->description.format, srcResource->description.format);
    });
}

void APIENTRY resolveTexture(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HRESOURCE dst, UINT dstSub,
                             D3D12DDI_HRESOURCE src, UINT srcSub, DXGI_FORMAT format)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list) return;
    ObjectId destination = 0, source = 0;
    if (!projectResource(*list,dst,destination,false) || !projectResource(*list,src,source,false)) {
        list->error(E_INVALIDARG); return;
    }
    list->record([&](CommandStream &stream) {
        auto &c = stream.reserveCommand<ResolveTextureCommand>(CommandOpcode::ResolveSubresource);
        c.destination = destination; c.source = source;
        c.destinationSubresource = dstSub; c.sourceSubresource = srcSub; c.format = static_cast<UINT>(format);
    });
}

bool projectResolveRegion(CommandList &list,D3D12DDI_HRESOURCE dst,UINT dstSub,UINT x,UINT y,
    D3D12DDI_HRESOURCE src,UINT srcSub,const D3D12DDI_RECT *rect,DXGI_FORMAT format,
    D3D12DDI_RESOLVE_MODE mode,ResolveRegionCommand &c)
{
    c={};
    if(!projectResource(list,dst,c.destination,false)||!projectResource(list,src,c.source,false)||
        (rect&&(rect->left<0||rect->top<0||rect->right<rect->left||rect->bottom<rect->top)))return false;
    c.destinationSubresource=dstSub;c.sourceSubresource=srcSub;
    c.x=x;c.y=y;c.format=static_cast<UINT>(format);c.mode=static_cast<UINT>(mode);c.hasRect=rect!=nullptr;
    if(rect){c.rect[0]=rect->left;c.rect[1]=rect->top;c.rect[2]=rect->right;c.rect[3]=rect->bottom;}
    return true;
}

void recordResolveRegion(CommandStream &stream,const ResolveRegionCommand &command)
{
    auto &c=stream.reserveCommand<ResolveRegionCommand>(CommandOpcode::ResolveSubresourceRegion);
    const auto header=c.header;c=command;c.header=header;
}

void APIENTRY resolveRegion(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HRESOURCE dst, UINT dstSub, UINT x, UINT y,
                            D3D12DDI_HRESOURCE src, UINT srcSub, D3D12DDI_RECT *rect, DXGI_FORMAT format,
                            D3D12DDI_RESOLVE_MODE mode)
{
    auto *list=static_cast<CommandList *>(lh.pDrvPrivate);
    if(!list)return;
    ResolveRegionCommand c{};
    if(!projectResolveRegion(*list,dst,dstSub,x,y,src,srcSub,rect,format,mode,c)){
        list->error(E_INVALIDARG);return;
    }
    list->record([&](CommandStream &stream){recordResolveRegion(stream,c);});
}

static_assert(std::is_same_v<decltype(&resourceBarriers), PFND3D12DDI_RESOURCEBARRIER_0022>);
static_assert(std::is_same_v<decltype(&enhancedBarriers), PFND3D12DDI_BARRIER_0088>);
static_assert(std::is_same_v<decltype(&copyTexture), PFND3D12DDI_COPYTEXTUREREGION_0003>);
static_assert(std::is_same_v<decltype(&copyResource), PFND3D12DDI_RESOURCECOPY>);
static_assert(std::is_same_v<decltype(&resolveTexture), PFND3D12DDI_RESOURCERESOLVESUBRESOURCE>);
static_assert(std::is_same_v<decltype(&resolveRegion), PFND3D12DDI_RESOURCERESOLVESUBRESOURCEREGION_0027>);
} // namespace asb::ddi
