#include "command-stream.h"
#include <algorithm>
#include <atomic>
#include <cstring>

namespace asb {

bool decodeImmediateWrites(const std::byte *cursor, std::size_t extent, std::vector<ImmediateWriteEntry> &entries)
{
    ImmediateWriteCommand command{};
    if (extent < sizeof(command)) return false;
    std::memcpy(&command, cursor, sizeof(command));
    if (!command.count || command.maximumMode > 2 ||
        extent != sizeof(command) + std::uint64_t(command.count) * sizeof(ImmediateWriteEntry)) return false;
    entries.resize(command.count);
    std::memcpy(entries.data(), cursor + sizeof(command), entries.size() * sizeof(ImmediateWriteEntry));
    std::uint32_t maximum = 0;
    for (const auto &entry : entries) {
        if (entry.mode > 2 || (entry.address & 3)) return false;
        maximum = std::max(maximum, entry.mode);
    }
    return maximum == command.maximumMode;
}

bool decodeIndirect(const std::byte *cursor, std::size_t extent, ExecuteIndirectCommand &command,
                    std::vector<IndirectArgument> &arguments)
{
    if (extent < sizeof(command)) return false;
    std::memcpy(&command, cursor, sizeof(command));
    if (!command.maxCount || !command.argumentCount ||
        extent != sizeof(command) + std::uint64_t(command.argumentCount) * sizeof(IndirectArgument))
        return false;
    arguments.resize(command.argumentCount);
    std::memcpy(arguments.data(), cursor + sizeof(command), arguments.size() * sizeof(IndirectArgument));
    return std::count_if(arguments.begin(), arguments.end(), [](const IndirectArgument &argument) {
        return argument.type == D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT;
    }) <= 1;
}

bool validRaytracingInputs(const RaytracingInputsWire &input)
{
    return input.type <= 1 && !input.reserved && !(input.flags & ~0x3fu);
}

std::uint64_t triangleVertexBytes(const RaytracingGeometryWire &geometry)
{
    const auto &t = geometry.triangles;
    switch (t.vertexFormat) {
    case DXGI_FORMAT_R32G32B32_FLOAT: return 12;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM: return std::uint32_t(t.vertexStride) == 6 ? 6 : 8;
    case DXGI_FORMAT_R32G32_FLOAT: return 8;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM: return 4;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM: return std::uint32_t(t.vertexStride) == 3 ? 3 : 4;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM: return 2;
    default: return 0;
    }
}

bool validGeometry(const RaytracingGeometryWire &geometry)
{
    if (geometry.flags & ~3u || geometry.type > 1) return false;
    if (geometry.type == 1) return !geometry.aabbs.count || geometry.aabbs.stride >= 24;
    const auto &t = geometry.triangles;
    if (!t.indexFormat ? t.indexCount != 0 : t.indexFormat != DXGI_FORMAT_R32_UINT && t.indexFormat != DXGI_FORMAT_R16_UINT)
        return false;
    return t.vertexFormat ? triangleVertexBytes(geometry) != 0 : !t.vertexCount && !t.indexCount;
}

bool stridedBytes(std::uint64_t count, std::uint64_t stride, std::uint64_t element, std::uint64_t &bytes)
{
    bytes = 0;
    if (!count) return true;
    if (stride && (count - 1) > (UINT64_MAX - element) / stride) return false;
    bytes = (count - 1) * stride + element;
    return true;
}

static bool decodeGeometry(const std::byte *data, std::size_t bytes, const RaytracingInputsWire &input,
                           std::vector<RaytracingGeometryWire> &geometry)
{
    const auto count = input.type == 1 ? input.count : 0u;
    if (bytes != std::uint64_t(count) * sizeof(RaytracingGeometryWire)) return false;
    geometry.resize(count);
    if (bytes) std::memcpy(geometry.data(), data, bytes);
    return true;
}

bool decodeRaytracingPrebuild(const void *data, std::size_t bytes, RaytracingInputsWire &input,
                              std::vector<RaytracingGeometryWire> &geometry)
{
    if (!data || bytes < sizeof(input)) return false;
    std::memcpy(&input, data, sizeof(input));
    return validRaytracingInputs(input) &&
        decodeGeometry(static_cast<const std::byte *>(data) + sizeof(input), bytes - sizeof(input), input, geometry) &&
        std::all_of(geometry.begin(), geometry.end(), validGeometry);
}

bool decodeRaytracingBuild(const std::byte *cursor, std::size_t extent, RaytracingBuildCommand &build,
                          std::vector<RaytracingGeometryWire> &geometry, std::vector<RaytracingPostbuildWire> &postbuild)
{
    if (extent < sizeof(build)) return false;
    std::memcpy(&build, cursor, sizeof(build));
    const auto bytes = std::uint64_t(build.postbuildCount) * sizeof(RaytracingPostbuildWire);
    if (bytes > extent - sizeof(build) ||
        !decodeGeometry(cursor + sizeof(build), extent - sizeof(build) - bytes, build.inputs, geometry)) return false;
    postbuild.resize(build.postbuildCount);
    if (bytes) std::memcpy(postbuild.data(), cursor + extent - bytes, bytes);
    return true;
}

bool decodeRaytracingCopy(const std::byte *cursor, std::size_t extent, RaytracingCopyCommand &copy)
{
    if (extent != sizeof(copy)) return false;
    std::memcpy(&copy, cursor, sizeof(copy));
    return true;
}

bool decodeRaytracingEmit(const std::byte *cursor, std::size_t extent, RaytracingEmitCommand &emit,
                         std::vector<std::uint64_t> &sources)
{
    if (extent < sizeof(emit)) return false;
    std::memcpy(&emit, cursor, sizeof(emit));
    const auto bytes = std::uint64_t(emit.count) * sizeof(std::uint64_t);
    if (extent != sizeof(emit) + bytes) return false;
    sources.resize(emit.count);
    if (bytes) std::memcpy(sources.data(), cursor + sizeof(emit), bytes);
    return true;
}

bool decodeResolve(CommandOpcode opcode, const std::byte *cursor, std::size_t extent, ResolveRegionCommand &command)
{
    if (opcode == CommandOpcode::ResolveSubresource) {
        if (extent != sizeof(ResolveTextureCommand)) return false;
        ResolveTextureCommand full{};
        std::memcpy(&full, cursor, sizeof(full));
        command = {};
        command.destination = full.destination;
        command.destinationSubresource = full.destinationSubresource;
        command.source = full.source;
        command.sourceSubresource = full.sourceSubresource;
        command.format = full.format;
        command.mode = D3D12_RESOLVE_MODE_AVERAGE;
    } else {
        if (opcode != CommandOpcode::ResolveSubresourceRegion || extent != sizeof(command)) return false;
        std::memcpy(&command, cursor, sizeof(command));
    }
    return true;
}

FeedbackResolveRegion feedbackMapRegion(const FeedbackMapLayout &map, std::uint32_t subresource)
{
    const auto mip = subresource % map.mapMipLevels(), slice = subresource / map.mapMipLevels();
    const auto width = (std::max(1u, map.width >> mip) - 1) / map.regionWidth + 1;
    const auto height = (std::max(1u, map.height >> mip) - 1) / map.regionHeight + 1;
    return {0, 0, 0, 0, width, height, mip, slice, 0, 0, width};
}

bool RasterState::apply(CommandOpcode opcode, const std::byte *cursor, std::size_t extent)
{
    switch (opcode) {
    case CommandOpcode::PrimitiveTopology:
    case CommandOpcode::ViewInstanceMask:
    case CommandOpcode::StencilReference: {
        if (extent != sizeof(SingleCommand)) return false;
        SingleCommand c{};
        std::memcpy(&c, cursor, sizeof(c));
        if (opcode == CommandOpcode::PrimitiveTopology)
            topology = static_cast<D3D_PRIMITIVE_TOPOLOGY>(c.value);
        else if (opcode == CommandOpcode::ViewInstanceMask) viewMask = c.value;
        else frontStencil=backStencil=c.value;
        break;
    }
    case CommandOpcode::SetSamplePositions: {
        if (extent < sizeof(SamplePositionsCommand)) return false;
        SamplePositionsCommand c{};
        std::memcpy(&c, cursor, sizeof(c));
        const auto count = std::uint64_t(c.samplesPerPixel) * c.pixels;
        if (count > 16 || extent != ((sizeof(c) + count * 2 + 7) & ~UINT64_C(7)) ||
            ((c.samplesPerPixel || c.pixels) && (c.samplesPerPixel > 16 ||
                !(0x10116u & (1u << c.samplesPerPixel)) || (c.pixels != 1 && c.pixels != 4))))
            return false;
        samplePixels = c.pixels;
        sampleCount = c.samplesPerPixel;
        if (count) std::memcpy(samplePositions, cursor + sizeof(c), count * 2);
        break;
    }
    case CommandOpcode::StencilReferences: {
        if(extent!=sizeof(StencilReferencesCommand))return false;
        StencilReferencesCommand c{};std::memcpy(&c,cursor,sizeof(c));
        frontStencil=c.front;backStencil=c.back;
        break;
    }
    case CommandOpcode::BlendFactor: {
        if (extent != sizeof(BlendFactorCommand)) return false;
        BlendFactorCommand c{};
        std::memcpy(&c, cursor, sizeof(c));
        std::memcpy(blend, c.factor, sizeof(blend));
        break;
    }
    case CommandOpcode::OMSetDepthBounds: {
        if(extent!=sizeof(DepthBoundsCommand))return false;
        DepthBoundsCommand c{};std::memcpy(&c,cursor,sizeof(c));
        minimumDepth=c.minimum;maximumDepth=c.maximum;
        break;
    }
    case CommandOpcode::IASetIndexBuffer: {
        if (extent != sizeof(IndexBufferCommand)) return false;
        IndexBufferCommand c{};
        std::memcpy(&c, cursor, sizeof(c));
        index = c.present ? c.view : D3D12_INDEX_BUFFER_VIEW{0,0,DXGI_FORMAT_R32_UINT};
        indexVersion=c.present?c.contentVersion:0;
        break;
    }
    case CommandOpcode::StreamOutputTargets: {
        StreamOutputTargetsCommand c{};
        if(extent<sizeof(c))return false;
        std::memcpy(&c,cursor,sizeof(c));
        if(c.first>4||c.count>4-c.first||c.present>1||
            extent!=sizeof(c)+(c.present?c.count*sizeof(StreamOutputView):0))
            return false;
        for(unsigned i=0;i<c.count;++i){
            auto &target=streamOutput[c.first+i];target={};
            if(c.present)std::memcpy(&target,cursor+sizeof(c)+i*sizeof(target),sizeof(target));
        }
        break;
    }
    case CommandOpcode::IASetVertexBuffers: {
        if (extent < sizeof(VertexBuffersCommand)) return false;
        VertexBuffersCommand c{};
        std::memcpy(&c, cursor, sizeof(c));
        if (c.first > VertexInputSlots || !c.count || c.count > VertexInputSlots - c.first || c.present != 1 ||
            extent != sizeof(c) + c.count * sizeof(D3D12_VERTEX_BUFFER_VIEW))
            return false;
        std::memcpy(vertices + c.first, cursor + sizeof(c), c.count * sizeof(D3D12_VERTEX_BUFFER_VIEW));
        break;
    }
    case CommandOpcode::RSSetViewports:
    case CommandOpcode::RSSetScissorRects: {
        if (extent < sizeof(RasterCountCommand)) return false;
        RasterCountCommand c{};
        std::memcpy(&c, cursor, sizeof(c));
        const bool viewport = opcode == CommandOpcode::RSSetViewports;
        const auto bytes = c.count * (viewport ? sizeof(D3D12_VIEWPORT) : sizeof(tagRECT));
        if (c.count > 16 || extent != sizeof(c) + bytes)
            return false;
        if (viewport) {
            viewports.resize(c.count);
            if (bytes) std::memcpy(viewports.data(), cursor + RasterDataOffset, bytes);
        } else {
            scissors.resize(c.count);
            if (bytes) std::memcpy(scissors.data(), cursor + RasterDataOffset, bytes);
        }
        break;
    }
    default: return false;
    }
    return true;
}

namespace {
constexpr std::size_t allocationUnit = 4 * 1024 * 1024;
std::atomic<ObjectId> nextObjectId{1};
}

ObjectId allocateObjectId()
{
    auto id = nextObjectId.load(std::memory_order_relaxed);
    do {
        if (id == UINT64_MAX)
            throw std::bad_alloc();
    } while (!nextObjectId.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
    return id;
}

void useSecondaryObjectNamespace()
{
    nextObjectId.store(UINT64_C(0x0001000000000000), std::memory_order_relaxed);
}

bool CommandRecording::append(std::vector<std::byte> payload, std::uint64_t extent, std::uint64_t offset)
{
    if (payload.size() & 7)
        return false;
    if (!extent) {
        if (offset || partialExtent)
            return false;
        if (!payload.empty())
            ranges.emplace_back(std::make_shared<const std::vector<std::byte>>(std::move(payload)));
        return true;
    }
    if (payload.empty() || (extent & 7) || (offset & 7) || extent > partial.max_size() ||
        offset > extent || payload.size() > extent - offset || offset != partial.size() ||
        (partialExtent && partialExtent != extent))
        return false;
    if (!partialExtent && (offset || extent <= payload.size()))
        return false;
    if (payload.size() == extent - offset) {
        ranges.emplace_back();
        try {
            partial.insert(partial.end(), payload.begin(), payload.end());
            ranges.back() = std::make_shared<const std::vector<std::byte>>(std::move(partial));
        } catch (...) {
            partial.resize(static_cast<std::size_t>(offset));
            ranges.pop_back();
            throw;
        }
        partial.clear();
        partialExtent = 0;
    } else {
        partial.insert(partial.end(), payload.begin(), payload.end());
        partialExtent = static_cast<std::size_t>(extent);
    }
    return true;
}

bool updateRecording(CommandRecordings &recordings, ObjectId device, const DeviceRequest &request,
                     std::vector<std::byte> payload, DeviceReply &reply)
{
    const auto operation = static_cast<DeviceOperation>(request.opcode);
    const auto &args = request.args;
    if (operation == DeviceOperation::CreateRecording) {
        if (!device || args[0] != device || args[1] > 1 || args[5] || args[6])
            return false;
        CommandRecording recording{};
        recording.closed = args[1] != 0;
        if (!recording.append(std::move(payload)))
            return false;
        const auto id = allocateObjectId();
        recordings.emplace(id, std::move(recording));
        reply.values[0] = id;
        return true;
    }
    const auto recording = recordings.find(args[0]);
    const bool close = operation == DeviceOperation::CloseRecording;
    if ((!close && operation != DeviceOperation::AppendRecording) || recording == recordings.end() ||
        recording->second.closed || args[1] || (close && (args[5] || args[6])) || (!close && payload.empty()) ||
        !recording->second.append(std::move(payload), args[5], args[6]))
        return false;
    recording->second.closed = close;
    return true;
}

bool expandRecordings(const CommandRecordings &recordings, const DeviceRequest &request,
                      std::vector<std::byte> payload, std::vector<RecordingRange> &ranges)
{
    const auto &args = request.args;
    auto appendRemote = [&](ObjectId id) {
        const auto recording = recordings.find(id);
        if (recording == recordings.end() || !recording->second.closed)
            return false;
        bool begin = true;
        for (const auto &range : recording->second.ranges) {
            ranges.push_back({range, begin});
            begin = false;
        }
        return true;
    };
    if (args[2] > 1)
        return false;
    if (!args[2]) {
        if (payload.size() % sizeof(ObjectId))
            return false;
        for (std::size_t offset = 0; offset < payload.size(); offset += sizeof(ObjectId)) {
            ObjectId id;
            std::memcpy(&id, payload.data() + offset, sizeof(id));
            if (!appendRemote(id))
                return false;
        }
        return true;
    }
    if (args[1] > payload.size() / sizeof(ExecuteRecordingWire))
        return false;
    auto backing = std::make_shared<const std::vector<std::byte>>(std::move(payload));
    std::size_t offset = 0;
    for (std::uint64_t i = 0; i < args[1]; ++i) {
        if (sizeof(ExecuteRecordingWire) > backing->size() - offset)
            return false;
        ExecuteRecordingWire wire{};
        std::memcpy(&wire, backing->data() + offset, sizeof(wire));
        offset += sizeof(wire);
        if (wire.remote) {
            if (wire.bytes || !appendRemote(wire.remote))
                return false;
        } else {
            if ((wire.bytes & 7) || wire.bytes > backing->size() - offset)
                return false;
            ranges.push_back({backing, true, offset, static_cast<std::size_t>(wire.bytes)});
            offset += static_cast<std::size_t>(wire.bytes);
        }
    }
    return offset == backing->size();
}

bool CommandStream::hasWork() const noexcept
{
    for (const auto &chunk : chunks_) {
        for (std::size_t offset = 0; offset < chunk.used;) {
            const auto header = chunk.words[offset / sizeof(std::uint64_t)];
            const auto extent = header & UINT64_C(0x00ffffffffffffff);
            if (!extent || (extent & 7) || extent > chunk.used - offset) return true;
            switch (static_cast<CommandOpcode>(header >> 56)) {
            case CommandOpcode::ClearState:
            case CommandOpcode::SetPipelineState:
            case CommandOpcode::SetPipelineState1:
            case CommandOpcode::SetDescriptorHeaps:
            case CommandOpcode::SetPredication:
            case CommandOpcode::SetComputeRootSignature:
            case CommandOpcode::SetGraphicsRootSignature:
            case CommandOpcode::ClearRootArguments:
                break;
            default:
                return true;
            }
            offset += static_cast<std::size_t>(extent);
        }
    }
    return false;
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
