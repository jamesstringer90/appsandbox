#include "ddi-indirect.h"
#include "ddi-resources.h"
#include "ddi-shaders.h"
#include <cstring>
#include <limits>

namespace asb::ddi {
namespace {
struct CommandSignature {
    Device *device;
    ObjectId root;
    std::uint32_t stride,payload;
    std::vector<IndirectArgument> arguments;
};
}
SIZE_T APIENTRY commandSignatureSize(D3D12DDI_HDEVICE handle,
    const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *args)
{
    return handle.pDrvPrivate && args ? sizeof(CommandSignature) : 0;
}

HRESULT APIENTRY createCommandSignature(D3D12DDI_HDEVICE handle,
    const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *args, D3D12DDI_HCOMMANDSIGNATURE destination)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !args || !destination.pDrvPrivate || args->NodeMask > 1 ||
        !args->NumArgumentDescs || !args->pArgumentDescs || !args->ByteStride || args->ByteStride % 4)
        return E_INVALIDARG;
    const auto *root = static_cast<RootSignature *>(args->hRootSignature.pDrvPrivate);
    if (root && root->device != device) return E_INVALIDARG;
    try {
        CommandSignature value{device, root ? root->identity : 0, args->ByteStride, 0, {}};
        value.arguments.reserve(args->NumArgumentDescs);
        std::uint64_t bytes = 0;
        bool action = false, indexView = false, incrementing = false;
        for (UINT i = 0; i < args->NumArgumentDescs; ++i) {
            const auto &a = args->pArgumentDescs[i];
            IndirectArgument argument{};
            argument.type = static_cast<std::uint32_t>(a.Type);
            switch (a.Type) {
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW:
                action = true; bytes += sizeof(D3D12_DRAW_ARGUMENTS); break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                action = true; bytes += sizeof(D3D12_DRAW_INDEXED_ARGUMENTS); break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH:
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
                action = true; bytes += sizeof(D3D12_DISPATCH_ARGUMENTS); break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS:
                if(!device->transport.raytracing11Supported())return E_NOTIMPL;
                action=true;bytes+=sizeof(D3D12_DISPATCH_RAYS_DESC);break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                argument.index = a.VertexBuffer.Slot;
                if (argument.index >= VertexInputSlots) return E_INVALIDARG;
                bytes += sizeof(D3D12_VERTEX_BUFFER_VIEW); break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                if (indexView) return E_INVALIDARG;
                indexView = true; bytes += sizeof(D3D12_INDEX_BUFFER_VIEW); break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                if (!root || !a.Constant.Num32BitValuesToSet) return E_INVALIDARG;
                argument.index = a.Constant.RootParameterIndex;
                argument.offset = a.Constant.DestOffsetIn32BitValues;
                argument.count = a.Constant.Num32BitValuesToSet;
                bytes += std::uint64_t(argument.count) * 4; break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
                if (!device->transport.indirectIncrementingConstantSupported()) return E_NOTIMPL;
                if (!root || incrementing) return E_INVALIDARG;
                incrementing = true;
                argument.index = a.IncrementingConstant.RootParameterIndex;
                argument.offset = a.IncrementingConstant.DestOffsetIn32BitValues;
                argument.count = 1;
                break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
                if (!root) return E_INVALIDARG;
                argument.index = a.ConstantBufferView.RootParameterIndex;
                bytes += sizeof(D3D12_GPU_VIRTUAL_ADDRESS); break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                if (!root) return E_INVALIDARG;
                argument.index = a.ShaderResourceView.RootParameterIndex;
                bytes += sizeof(D3D12_GPU_VIRTUAL_ADDRESS); break;
            case D3D12DDI_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
                if (!root) return E_INVALIDARG;
                argument.index = a.UnorderedAccessView.RootParameterIndex;
                bytes += sizeof(D3D12_GPU_VIRTUAL_ADDRESS); break;
            default:
                return E_NOTIMPL;
            }
            if (bytes > args->ByteStride || (action && i + 1 != args->NumArgumentDescs))
                return E_INVALIDARG;
            value.arguments.push_back(argument);
        }
        if (!action || (indexView && value.arguments.back().type != D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED))
            return E_INVALIDARG;
        value.payload=static_cast<std::uint32_t>(bytes);
        new (destination.pDrvPrivate) CommandSignature(std::move(value));
        return S_OK;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error &) {
        return E_INVALIDARG;
    }
}
void APIENTRY destroyCommandSignature(D3D12DDI_HDEVICE handle, D3D12DDI_HCOMMANDSIGNATURE signature)
{
    auto *value = static_cast<CommandSignature *>(signature.pDrvPrivate);
    if (value && value->device == handle.pDrvPrivate) value->~CommandSignature();
}
void APIENTRY setPredication(D3D12DDI_HCOMMANDLIST handle, D3D12DDI_HRESOURCE resourceHandle,
    UINT64 offset, D3D12DDI_PREDICATION_OP operation)
{
    auto *list = static_cast<CommandList *>(handle.pDrvPrivate);
    auto *resource = static_cast<Resource *>(resourceHandle.pDrvPrivate);
    if (!list) return;
    if (resource && (resource->device != list->device ||
        resource->description.dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        offset % 8 || offset > resource->bytes || 8 > resource->bytes - offset ||
        static_cast<UINT>(operation) > 1)) {
        list->error(E_INVALIDARG); return;
    }
    list->record([&](CommandStream &stream) {
        auto &packet = stream.reserveCommand<PredicationCommand>(CommandOpcode::SetPredication);
        packet.resource = resource ? resource->identity : 0;
        packet.offset = resource ? offset : 0;
        packet.operation = resource && operation != D3D12DDI_PREDICATION_OP_EQUAL_ZERO ? 1u : 0u;
    });
}
void APIENTRY executeIndirect(D3D12DDI_HCOMMANDLIST handle, D3D12DDI_HCOMMANDSIGNATURE signatureHandle,
    UINT maxCount, D3D12DDIARG_BUFFER_PLACEMENT arguments, D3D12DDIARG_BUFFER_PLACEMENT count)
{
    auto *list = static_cast<CommandList *>(handle.pDrvPrivate);
    if (!list || !maxCount) return;
    auto *signature = static_cast<CommandSignature *>(signatureHandle.pDrvPrivate);
    const auto *buffer = static_cast<Resource *>(arguments.BaseAddress.UMD.hResource.pDrvPrivate);
    const auto *counter = static_cast<Resource *>(count.BaseAddress.UMD.hResource.pDrvPrivate);
    const auto offset = arguments.BaseAddress.UMD.Offset;
    const auto countOffset = count.BaseAddress.UMD.Offset;
    if (!signature || signature->device != list->device || !buffer || buffer->device != list->device ||
        buffer->description.dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset % 4 ||
        offset > buffer->bytes || !validIndirectExtent(maxCount,signature->stride,signature->payload,buffer->bytes-offset) ||
        (counter && (counter->device != list->device || counter->description.dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        countOffset % 4 || countOffset > counter->bytes || 4 > counter->bytes - countOffset))) {
        list->error(E_INVALIDARG); return;
    }
    list->record([&](CommandStream &stream) {
        if(list->topologyPipeline&&list->primitiveTopology>=D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ)
            prepareTopologyDraw(*list);
        auto &packet = stream.reserveCommand<ExecuteIndirectCommand>(CommandOpcode::ExecuteIndirect,
            sizeof(ExecuteIndirectCommand) + std::uint64_t(signature->arguments.size()) * sizeof(IndirectArgument));
        packet.root = signature->root;
        packet.arguments = buffer->identity;
        packet.argumentOffset = offset;
        packet.countBuffer = counter ? counter->identity : 0;
        packet.countOffset = countOffset;
        packet.maxCount = maxCount;
        packet.stride = signature->stride;
        packet.argumentCount = static_cast<std::uint32_t>(signature->arguments.size());
        std::memcpy(reinterpret_cast<std::byte *>(&packet) + sizeof(packet),
            signature->arguments.data(), signature->arguments.size() * sizeof(IndirectArgument));
    });
}
}
