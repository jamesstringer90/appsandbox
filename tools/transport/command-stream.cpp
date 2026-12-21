#include "command-stream.h"
#include <cstring>

namespace asb {

namespace {
constexpr std::size_t allocationUnit = 4 * 1024 * 1024;
}

void CommandStream::reset() noexcept
{
    if(chunks_.empty())return;
    if(chunks_.front().capacity!=allocationUnit){chunks_.clear();return;}
    chunks_.erase(chunks_.begin()+1,chunks_.end());
    chunks_.front().used=0;
}

void *CommandStream::reserveBytes(std::size_t extent)
{
    if (chunks_.empty() || extent > chunks_.back().capacity - chunks_.back().used) {
        if (extent > SIZE_MAX - (allocationUnit - 1))
            throw std::length_error("invalid command allocation extent");
        const std::size_t capacity = (extent + allocationUnit - 1) & ~(allocationUnit - 1);
        Chunk chunk;
        chunk.words.reset(new std::uint64_t[capacity / sizeof(std::uint64_t)]);
        chunk.capacity = capacity;
        chunks_.push_back(std::move(chunk));
    }
    auto &chunk = chunks_.back();
    auto *slot = reinterpret_cast<std::byte *>(chunk.words.get()) + chunk.used;
    chunk.used += extent;
    return slot;
}

void CommandStream::append(const CommandStream &bundle)
{
    if (&bundle == this) throw std::length_error("recursive bundle");
    for (const auto &chunk : bundle.chunks()) {
        if (chunk.used)
            std::memcpy(reserveBytes(chunk.used),chunk.words.get(),chunk.used);
    }
}

namespace {
void writeSingle(CommandStream *stream, CommandOpcode opcode, std::uint32_t value)
{
    auto &command = stream->reserveCommand<SingleCommand>(opcode);
    command.value = value;
}

void writeTriple(CommandStream *stream, CommandOpcode opcode, std::uint32_t first,
                 std::uint32_t second, std::uint32_t third)
{
    auto &command = stream->reserveCommand<TripleCommand>(opcode);
    command.first = first;
    command.second = second;
    command.third = third;
}

void writeRootAddress(CommandStream *stream, CommandOpcode opcode, std::uint32_t index,
                      std::uint64_t address)
{
    auto &command = stream->reserveCommand<RootAddressCommand>(opcode);
    command.index = index;
    command.address = address;
}
}

void CommandStream::ClearRenderTargetView(ObjectId view, const FLOAT *color, UINT count, const D3D12_RECT *rects)
{
    const auto bytes = std::uint64_t(count) * sizeof(D3D12_RECT);
    auto &packet = reserveCommand<ClearColorCommand>(CommandOpcode::ClearRenderTargetView,
        sizeof(ClearColorCommand) + bytes);
    packet.view = view;
    packet.count = count;
    std::memcpy(packet.color, color, sizeof(packet.color));
    if (bytes) std::memcpy(reinterpret_cast<std::byte *>(&packet) + offsetof(ClearColorCommand, reserved),
        rects, static_cast<SIZE_T>(bytes));
}

void CommandStream::ClearDepthStencilView(ObjectId view, UINT flags, FLOAT depth, UINT8 stencil,
    UINT count, const D3D12_RECT *rects)
{
    const auto bytes = std::uint64_t(count) * sizeof(D3D12_RECT);
    auto &packet = reserveCommand<ClearDepthCommand>(CommandOpcode::ClearDepthStencilView,
        sizeof(ClearDepthCommand) + bytes);
    packet.view = view;
    packet.flags = flags;
    packet.depth = depth;
    packet.stencil = stencil;
    packet.count = count;
    if (bytes) std::memcpy(&packet + 1, rects, static_cast<SIZE_T>(bytes));
}

void CommandStream::ClearUnorderedAccessView(CommandOpcode opcode, UINT64 gpuDescriptor, ObjectId resource,
    const std::uint64_t *descriptor, const void *values, UINT count, const D3D12_RECT *rects)
{
    const auto bytes = std::uint64_t(count) * sizeof(D3D12_RECT);
    auto &packet = reserveCommand<ClearUAVCommand>(opcode, sizeof(ClearUAVCommand) + bytes);
    packet.gpuDescriptor = gpuDescriptor;
    packet.resource = resource;
    std::memcpy(packet.descriptor, descriptor, sizeof(packet.descriptor));
    std::memcpy(packet.values, values, sizeof(packet.values));
    packet.count = count;
    if (bytes) std::memcpy(&packet + 1, rects, static_cast<SIZE_T>(bytes));
}

void CommandStream::SetRasterState(CommandOpcode opcode, UINT count, const void *values)
{
    if (count > 16 || (count && !values) ||
        (opcode != CommandOpcode::RSSetViewports && opcode != CommandOpcode::RSSetScissorRects))
        throw std::length_error("invalid raster state");
    const auto bytes = count * (opcode == CommandOpcode::RSSetViewports ?
        sizeof(D3D12_VIEWPORT) : sizeof(D3D12_RECT));
    auto &packet = reserveCommand<RasterCountCommand>(opcode, sizeof(RasterCountCommand) + bytes);
    packet.count = count;
    if (bytes) std::memcpy(reinterpret_cast<std::byte *>(&packet) + RasterDataOffset, values, bytes);
}

void CommandStream::IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY topology)
{
    writeSingle(this, CommandOpcode::PrimitiveTopology, static_cast<std::uint32_t>(topology));
}

void CommandStream::IASetVertexBuffers(UINT first, UINT count, const void *views)
{
    if (!count) return;
    if (!views || first > VertexInputSlots || count > VertexInputSlots - first)
        throw std::length_error("invalid vertex buffers");
    const auto bytes = count * sizeof(D3D12_VERTEX_BUFFER_VIEW);
    auto &packet = reserveCommand<VertexBuffersCommand>(CommandOpcode::IASetVertexBuffers,
        sizeof(VertexBuffersCommand) + bytes);
    packet.first = first;
    packet.count = count;
    packet.present = 1;
    std::memcpy(&packet + 1, views, bytes);
}

void CommandStream::OMSetStencilRef(UINT reference)
{
    OMSetStencilRefs(reference,reference);
}

void CommandStream::OMSetStencilRefs(UINT front,UINT back)
{
    if(front==back)writeSingle(this,CommandOpcode::StencilReference,front);
    else {
        auto &command=reserveCommand<StencilReferencesCommand>(CommandOpcode::StencilReferences);
        command.front=front;command.back=back;
    }
}

void CommandStream::SetViewInstanceMask(UINT mask)
{
    writeSingle(this, CommandOpcode::ViewInstanceMask, mask);
}

void CommandStream::Dispatch(UINT x, UINT y, UINT z)
{
    writeTriple(this, CommandOpcode::Dispatch, x, y, z);
}

void CommandStream::DispatchMesh(UINT x, UINT y, UINT z)
{
    writeTriple(this, CommandOpcode::DispatchMesh, x, y, z);
}

void CommandStream::SetComputeRoot32BitConstant(UINT index, UINT value, UINT offset)
{
    writeTriple(this, CommandOpcode::ComputeRootConstant, index, value, offset);
}

void CommandStream::SetGraphicsRoot32BitConstant(UINT index, UINT value, UINT offset)
{
    writeTriple(this, CommandOpcode::GraphicsRootConstant, index, value, offset);
}

void CommandStream::SetComputeRootConstantBufferView(UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    writeRootAddress(this, CommandOpcode::ComputeRootConstantBuffer, index, address);
}

void CommandStream::SetComputeRootDescriptorTable(UINT index, std::uint64_t handle)
{
    writeRootAddress(this, CommandOpcode::ComputeRootDescriptorTable, index, handle);
}

void CommandStream::SetComputeRootShaderResourceView(UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    writeRootAddress(this, CommandOpcode::ComputeRootShaderResource, index, address);
}

void CommandStream::SetComputeRootUnorderedAccessView(UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    writeRootAddress(this, CommandOpcode::ComputeRootUnorderedAccess, index, address);
}

void CommandStream::SetGraphicsRootConstantBufferView(UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    writeRootAddress(this, CommandOpcode::GraphicsRootConstantBuffer, index, address);
}

void CommandStream::SetGraphicsRootDescriptorTable(UINT index, std::uint64_t handle)
{
    writeRootAddress(this, CommandOpcode::GraphicsRootDescriptorTable, index, handle);
}

void CommandStream::SetGraphicsRootShaderResourceView(UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    writeRootAddress(this, CommandOpcode::GraphicsRootShaderResource, index, address);
}

void CommandStream::SetGraphicsRootUnorderedAccessView(UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    writeRootAddress(this, CommandOpcode::GraphicsRootUnorderedAccess, index, address);
}

void CommandStream::ClearState(ObjectId pipeline)
{
    auto &command = reserveCommand<ObjectCommand>(CommandOpcode::ClearState);
    command.object = pipeline;
}

void CommandStream::SetComputeRootSignature(ObjectId signature)
{
    auto &command = reserveCommand<ObjectCommand>(CommandOpcode::SetComputeRootSignature);
    command.object = signature;
}

void CommandStream::SetGraphicsRootSignature(ObjectId signature)
{
    auto &command = reserveCommand<ObjectCommand>(CommandOpcode::SetGraphicsRootSignature);
    command.object = signature;
}

ObjectCommand &CommandStream::SetPipelineState(ObjectId pipeline)
{
    auto &command = reserveCommand<ObjectCommand>(CommandOpcode::SetPipelineState);
    command.object = pipeline;
    return command;
}

void CommandStream::SetPipelineState1(ObjectId object)
{
    reserveCommand<ObjectCommand>(CommandOpcode::SetPipelineState1).object=object;
}

void CommandStream::DispatchRays(const RaytracingDispatchCommand &description)
{
    auto &command=reserveCommand<RaytracingDispatchCommand>(CommandOpcode::DispatchRays);
    const auto header=command.header;command=description;command.header=header;
}

void CommandStream::GDeflate(const GDeflateCommand &description)
{
    auto &command=reserveCommand<GDeflateCommand>(CommandOpcode::GDeflate);
    const auto header=command.header;command=description;command.header=header;
}

void CommandStream::SetDescriptorHeaps(UINT count, const ObjectId *heaps)
{
    auto &command = reserveCommand<SingleCommand>(CommandOpcode::SetDescriptorHeaps,
        sizeof(SingleCommand) + std::uint64_t(count) * sizeof(ObjectId));
    command.value = count;
    if (count)
        std::memcpy(reinterpret_cast<std::byte *>(&command) + sizeof(command), heaps, count * sizeof(ObjectId));
}

void CommandStream::ClearRootArguments()
{
    writeSingle(this, CommandOpcode::ClearRootArguments, 0);
}

void CommandStream::OMSetDepthBounds(FLOAT minimum, FLOAT maximum)
{
    auto &command = reserveCommand<DepthBoundsCommand>(CommandOpcode::OMSetDepthBounds);
    command.minimum = minimum;
    command.maximum = maximum;
}

void CommandStream::RSSetDepthBias(FLOAT bias,FLOAT clamp,FLOAT slope)
{
    auto &command=reserveCommand<DepthBiasCommand>(CommandOpcode::RasterDepthBias);
    command.bias=bias;command.clamp=clamp;command.slope=slope;
}

void CommandStream::IASetIndexStripCut(UINT cut)
{
    writeSingle(this,CommandOpcode::IndexStripCut,cut);
}

void CommandStream::DrawIndexedInstanced(UINT indexCount, UINT instanceCount, UINT startIndex,
                                        INT baseVertex, UINT startInstance)
{
    auto &command = reserveCommand<DrawIndexedCommand>(CommandOpcode::DrawIndexedInstanced);
    command.draw = {indexCount, instanceCount, startIndex, baseVertex, startInstance};
}

void CommandStream::DrawInstanced(UINT vertexCount, UINT instanceCount, UINT startVertex,
                                  UINT startInstance)
{
    auto &command = reserveCommand<DrawCommand>(CommandOpcode::DrawInstanced);
    command.draw = {vertexCount, instanceCount, startVertex, startInstance};
}

void CommandStream::ResolveSubresource(ObjectId destination, UINT destinationSubresource, ObjectId source,
                                       UINT sourceSubresource, DXGI_FORMAT format)
{
    auto &c = reserveCommand<ResolveTextureCommand>(CommandOpcode::ResolveSubresource);
    c.destination = destination; c.source = source;
    c.destinationSubresource = destinationSubresource; c.sourceSubresource = sourceSubresource;
    c.format = static_cast<UINT>(format);
}

void CommandStream::CopyBufferRegion(ObjectId destination, UINT64 destinationOffset,
                                     ObjectId source, UINT64 sourceOffset, UINT64 byteCount,bool atomic)
{
    auto &command = reserveCommand<CopyBufferCommand>(atomic?CommandOpcode::AtomicCopyBufferRegion:CommandOpcode::CopyBufferRegion);
    command.destination = destination;
    command.destinationOffset = destinationOffset;
    command.source = source;
    command.sourceOffset = sourceOffset;
    command.byteCount = byteCount;
}

void CommandStream::BlitColor(ObjectId destination, UINT destinationSubresource, const D3D12_BOX &destinationBox,
    ObjectId source, UINT sourceSubresource, const D3D12_BOX &sourceBox)
{
    auto &command=reserveCommand<ColorBlitCommand>(CommandOpcode::ColorBlit);
    command.destination=destination;command.source=source;
    command.destinationSubresource=destinationSubresource;command.sourceSubresource=sourceSubresource;
    command.destinationBox=destinationBox;command.sourceBox=sourceBox;
}

void CommandStream::CopyResource(ObjectId destination, ObjectId source, std::uint32_t dstFormat, std::uint32_t srcFormat)
{
    auto &command = reserveCommand<CopyResourceCommand>(CommandOpcode::CopyResource);
    command.destination = destination;
    command.source = source;
    command.destinationFormat = dstFormat;
    command.sourceFormat = srcFormat;
}

void CommandStream::CopyTiles(ObjectId resource, ObjectId buffer, UINT64 offset, const TileCoordinateWire &start,
    const TileRegionWire &size, UINT flags, UINT format)
{
    auto &packet = reserveCommand<CopyTilesCommand>(CommandOpcode::CopyTiles);
    packet.resource = resource;
    packet.buffer = buffer;
    packet.bufferOffset = offset;
    packet.start = start;
    packet.size = size;
    packet.flags = flags;
    packet.format = format;
}

void CommandStream::ResourceBarrier(const BarrierCommand &source)
{
    auto &command = reserveCommand<BarrierCommand>(CommandOpcode::ResourceBarrier);
    const auto header = command.header;
    command = source;
    command.header = header;
}

} // namespace asb
