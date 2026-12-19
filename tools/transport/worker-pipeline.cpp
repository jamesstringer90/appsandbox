#include "command-stream.h"
#include "worker-pipeline.h"
#include <algorithm>
#include <limits>

namespace asb {

bool centerLineSamples(const GraphicsPipelineDescription &d, std::uint32_t vertices)
{
    return d.sampleCount > 1 && !d.raster.forcedSamples && !d.raster.multisample &&
        !d.raster.antialiasedLine && !(d.pipelineFlags & (NativeLineExpansion | NativeForcedRasterCoverage |
            NativeSampleBroadcast | NativeConservativeRaster)) &&
        (vertices == 2 || (vertices == 3 && d.raster.fillMode == D3D12_FILL_MODE_WIREFRAME));
}

ScissorAxis clipScissorAxis(double origin, double extent, std::int64_t start, std::int64_t end, std::uint32_t dimension)
{
    const auto edge = [](double value) {
        return value >= -0x1p63 && value < 0x1p63 ? static_cast<std::int64_t>(value) : std::numeric_limits<std::int64_t>::min();
    };
    const auto lower = std::max(edge(extent < 0 ? origin + extent : origin), start);
    const auto upper = std::min(edge(extent < 0 ? origin : origin + extent), end);
    const auto first = std::clamp<std::int64_t>(lower, 0, dimension);
    const auto last = std::clamp<std::int64_t>(upper, first, dimension);
    return {static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(last - first)};
}

bool RootArgument::isTable() const
{
    return type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
}

std::uint32_t RootArgument::tableHeapType(const std::vector<RootRangeWire> &ranges) const
{
    if (!isTable() || !rangeCount || firstRange >= ranges.size()) return UINT32_MAX;
    return ranges[firstRange].type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER ? 1u : 0u;
}

bool RootArgument::writeAddress(std::vector<std::byte> &values, std::uint64_t address) const
{
    if (type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || bytes != sizeof(address) ||
        offset > values.size() || bytes > values.size() - offset) return false;
    std::memcpy(values.data() + offset, &address, sizeof(address));
    return true;
}

IndirectRootRange indirectRootBindingRange(const IndirectArgument &argument, const std::vector<RootArgument> &parameters,
                                           std::size_t publicCount, std::size_t rootBytes)
{
    if(argument.index>=publicCount||argument.index>=parameters.size())return {};
    const auto &parameter=parameters[argument.index];
    const bool increment=argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT;
    const bool constant=increment||argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    const auto expected=constant?D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
        argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW?D3D12_ROOT_PARAMETER_TYPE_CBV:
        argument.type==D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW?D3D12_ROOT_PARAMETER_TYPE_SRV:D3D12_ROOT_PARAMETER_TYPE_UAV;
    if(parameter.type!=static_cast<std::uint32_t>(expected)||parameter.offset%4||
        parameter.offset>rootBytes||parameter.bytes>rootBytes-parameter.offset)return {};
    const auto words=constant?argument.count:2u;
    if(!words||(increment&&words!=1)||argument.offset>parameter.bytes/4||words>parameter.bytes/4-argument.offset||
        (!constant&&(argument.offset||parameter.bytes!=8)))return {};
    return {parameter.offset+4*argument.offset,4*words};
}

static std::uint64_t serializedPayloadOffset(std::uint64_t pointers)
{
    return (sizeof(SerializedAccelerationHeader) + pointers * 8 + sizeof(RaytracingInputsWire) + 15) & ~15ull;
}

bool SerializedAccelerationHeader::read(const void *data, std::size_t bytes, const std::uint8_t (&expected)[32], std::uint64_t maximum)
{
    static_assert(sizeof(SerializedAccelerationHeader) == sizeof(D3D12_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER));
    if (!data || bytes < sizeof(*this)) return false;
    std::memcpy(this, data, sizeof(*this));
    return !std::memcmp(expected, identifier, sizeof(identifier)) && deserializedBytes &&
        deserializedBytes <= maximum && serializedBytes <= maximum && pointerCount <= UINT32_MAX &&
        serializedPayloadOffset(pointerCount) + 8 <= serializedBytes;
}

bool planRaytracingVisualization(const RaytracingInputsWire &input, const RaytracingGeometryWire *geometry,
                                RaytracingVisualizationPlan &plan, std::vector<VisualizationSource> &sources)
{
    static_assert(sizeof(RaytracingGeometryWire) == sizeof(D3D12_RAYTRACING_GEOMETRY_DESC));
    static_assert(sizeof(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_TOOLS_VISUALIZATION_HEADER) == 8);
    static_assert(sizeof(D3D12_RAYTRACING_INSTANCE_DESC) == 64);
    if (!validRaytracingInputs(input) || (input.type && input.count && !geometry)) return false;
    plan = {};
    sources.clear();
    plan.type = input.type;
    plan.count = input.count;
    plan.flags = input.flags & ~0x20u;
    plan.bytes = sizeof(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_TOOLS_VISUALIZATION_HEADER);
    plan.serializedPayload = serializedPayloadOffset(input.type ? 0 : input.count);
    if (!input.type) {
        const auto bytes = std::uint64_t(input.count) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
        if (bytes) plan.ranges.push_back({plan.bytes, bytes});
        plan.bytes += bytes;
        plan.decodedBytes = plan.bytes;
        plan.serializedBytes = plan.serializedPayload + plan.bytes;
        return true;
    }
    plan.bytes += std::uint64_t(input.count) * sizeof(RaytracingGeometryWire);
    plan.decodedBytes = plan.bytes;
    const auto append = [](std::uint64_t &size, std::uint64_t bytes, std::uint64_t &offset) {
        offset = 0;
        if (!bytes) return true;
        if (size > UINT64_MAX - 15) return false;
        offset = (size + 15) & ~15ull;
        if (bytes > UINT64_MAX - offset) return false;
        size = offset + bytes;
        return true;
    };
    const auto region = [&](std::uint64_t address, std::uint64_t bytes, std::uint64_t &offset) {
        if (!append(plan.bytes, bytes, offset)) return false;
        if (bytes) {
            plan.ranges.push_back({offset, bytes});
            sources.push_back({address, offset, bytes});
        }
        return true;
    };
    plan.geometry.resize(input.count);
    plan.decodedGeometry.resize(input.count);
    for (std::uint32_t i = 0; i < input.count; ++i) {
        const auto &g = geometry[i];
        if (!validGeometry(g)) return false;
        auto &out = plan.geometry[i];
        auto &decoded = plan.decodedGeometry[i];
        out.type = g.type;
        out.flags = g.flags;
        decoded = out;
        std::uint64_t bytes = 0;
        if (g.type == 1) {
            out.aabbs = decoded.aabbs = g.aabbs;
            if (!stridedBytes(g.aabbs.count, g.aabbs.stride, 24, bytes) ||
                !region(g.aabbs.address, bytes, out.aabbs.address) ||
                !append(plan.decodedBytes, bytes, decoded.aabbs.address)) return false;
        } else {
            const auto &t = g.triangles;
            out.triangles = t;
            const auto indexBytes = t.indexFormat == DXGI_FORMAT_R32_UINT ? 4u : 2u;
            const auto element = triangleVertexBytes(g);
            const auto stride = std::uint32_t(t.vertexStride) ? std::uint32_t(t.vertexStride) : element;
            if (!region(t.transform, t.transform ? 48 : 0, out.triangles.transform) ||
                !region(t.indexAddress, std::uint64_t(t.indexCount) * indexBytes, out.triangles.indexAddress) ||
                !stridedBytes(t.vertexCount, stride, element, bytes) ||
                !region(t.vertexAddress, bytes, out.triangles.vertexAddress)) return false;
            auto &d = decoded.triangles;
            d.vertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            d.vertexCount = (t.indexFormat ? t.indexCount : t.vertexCount) / 3 * 3;
            d.vertexStride = 12;
            if (!append(plan.decodedBytes, d.vertexCount * d.vertexStride, d.vertexAddress)) return false;
        }
    }
    if (plan.bytes > UINT64_MAX - plan.serializedPayload) return false;
    plan.serializedBytes = plan.serializedPayload + plan.bytes;
    return true;
}

bool RaytracingVisualizationPlan::writeSerializedMetadata(void *out, std::size_t capacity, const std::uint8_t (&identifier)[32]) const
{
    const auto size = serializedPayload + 8 + geometry.size() * sizeof(RaytracingGeometryWire);
    if (!out || capacity < size) return false;
    auto *data = static_cast<std::byte *>(out);
    std::memset(data, 0, size);
    SerializedAccelerationHeader header{};
    std::memcpy(header.identifier, identifier, sizeof(identifier));
    header.serializedBytes = serializedBytes;
    header.pointerCount = type ? 0 : count;
    std::memcpy(data, &header, sizeof(header));
    const RaytracingInputsWire inputs{type, flags, count, 0};
    std::memcpy(data + sizeof(header) + header.pointerCount * 8, &inputs, sizeof(inputs));
    const std::uint32_t raw[]{type, count};
    std::memcpy(data + serializedPayload, raw, sizeof(raw));
    if (!geometry.empty()) std::memcpy(data + serializedPayload + sizeof(raw), geometry.data(), geometry.size() * sizeof(geometry[0]));
    return true;
}

bool RaytracingVisualizationPlan::decodeSerialized(const std::byte *data, std::size_t size,
    const SerializedAccelerationHeader &header, std::uint64_t address, RaytracingInputsWire &input,
    std::vector<RaytracingGeometryWire> &rebased)
{
    if (!data || !address || header.pointerCount > UINT32_MAX || size != header.serializedBytes ||
        size > UINT64_MAX - address || size < sizeof(header) || std::memcmp(data, &header, sizeof(header))) return false;
    const auto payload = serializedPayloadOffset(header.pointerCount);
    if (size < payload + 8) return false;
    std::memcpy(&input, data + sizeof(header) + header.pointerCount * 8, sizeof(input));
    if (input.type > 1 || input.reserved || (input.flags & ~0x1fu) || header.pointerCount != (input.type ? 0u : input.count))
        return false;
    std::uint32_t raw[2];
    std::memcpy(raw, data + payload, sizeof(raw));
    const auto entries = input.type ? input.count : 0;
    if (raw[0] != input.type || raw[1] != input.count || entries > (size - payload - 8) / sizeof(RaytracingGeometryWire)) return false;
    rebased.resize(entries);
    const auto metadataBytes = entries * sizeof(RaytracingGeometryWire);
    if (entries) std::memcpy(rebased.data(), data + payload + 8, metadataBytes);
    std::vector<VisualizationSource> sources;
    if (!planRaytracingVisualization(input, rebased.data(), *this, sources) || serializedPayload != payload ||
        serializedBytes != size || (entries && std::memcmp(geometry.data(), rebased.data(), metadataBytes))) return false;
    const auto rebase = [&](std::uint64_t &offset) { if (offset) offset += address + payload; };
    for (auto &g : rebased) {
        if (g.type == 1) rebase(g.aabbs.address);
        else {
            auto &t = g.triangles;
            const auto indexBytes = t.indexFormat == DXGI_FORMAT_R32_UINT ? 4u : 2u;
            for (std::uint32_t i = 0; i < t.indexCount; ++i) {
                std::uint32_t index = 0;
                std::memcpy(&index, data + payload + t.indexAddress + std::uint64_t(i) * indexBytes, indexBytes);
                if (index >= t.vertexCount) return false;
            }
            rebase(t.transform);
            rebase(t.indexAddress);
            rebase(t.vertexAddress);
        }
    }
    return true;
}

bool RaytracingVisualizationPlan::writeMetadata(void *out, std::size_t capacity, std::uint64_t destination) const
{
    const std::uint32_t header[]{type, count};
    if (!out || capacity < sizeof(header) || decodedBytes > UINT64_MAX - destination ||
        decodedGeometry.size() > (capacity - sizeof(header)) / sizeof(RaytracingGeometryWire)) return false;
    std::memcpy(out, header, sizeof(header));
    auto *data = static_cast<std::byte *>(out) + sizeof(header);
    const auto rebase = [&](std::uint64_t &address) { if (address) address += destination; };
    for (auto entry : decodedGeometry) {
        if (entry.type == 1) rebase(entry.aabbs.address);
        else {
            rebase(entry.triangles.transform);
            rebase(entry.triangles.indexAddress);
            rebase(entry.triangles.vertexAddress);
        }
        std::memcpy(data, &entry, sizeof(entry));
        data += sizeof(entry);
    }
    return true;
}

bool decodeRootSignature(const void *data, std::size_t bytes, RootSignatureLayout &layout,
                         std::uint32_t internalParameters)
{
    static_assert(sizeof(D3D12_STATIC_SAMPLER_DESC) == staticSamplerWireBytes);
    if (!data || bytes < sizeof(RootSignatureHeader))
        return false;
    layout = {};
    auto &header = layout.header;
    std::memcpy(&header, data, sizeof(header));
    std::size_t samplerOffset=0,flagsOffset=0;
    const bool local=(header.flags&D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)!=0;
    if (internalParameters > header.parameterCount || !rootSamplerOffsets(header,bytes,samplerOffset,flagsOffset)||header.parameterCount > (local?64u:128u)+internalParameters ||
        (local&&header.flags!=D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE))
        return false;
    const auto *cursor = static_cast<const std::byte *>(data) + sizeof(header);
    auto &parameters = layout.parameters;
    parameters.resize(header.parameterCount);
    auto &ranges = layout.ranges;
    ranges.resize(header.rangeCount);
    auto &samplers = layout.samplers;
    samplers.resize(header.samplerCount);
    if (!parameters.empty()) {
        std::memcpy(parameters.data(), cursor, parameters.size() * sizeof(RootParameterWire));
        cursor += parameters.size() * sizeof(RootParameterWire);
    }
    if (!ranges.empty()) {
        std::memcpy(ranges.data(), cursor, ranges.size() * sizeof(RootRangeWire));
        cursor += ranges.size() * sizeof(RootRangeWire);
    }
    auto &samplerFlags = layout.samplerFlags;
    samplerFlags.resize(header.samplerCount);
    if (!samplers.empty())
        std::memcpy(samplers.data(),static_cast<const std::byte *>(data)+samplerOffset,samplers.size()*sizeof(D3D12_STATIC_SAMPLER_DESC));
    if(flagsOffset)std::memcpy(samplerFlags.data(),static_cast<const std::byte *>(data)+flagsOffset,
        samplerFlags.size()*sizeof(std::uint32_t));
    for(auto flags:samplerFlags)if(flags&~(SamplerUintBorder|SamplerNonNormalized))return false;

    for (const auto &range : ranges) {
        if (range.type > D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER || !range.count)
            return false;
    }
    std::uint32_t cursorOffset = 0, dwords = 0;
    for (std::size_t i = 0; i < parameters.size(); ++i) {
        const auto &source = parameters[i];
        if (source.type > D3D12_ROOT_PARAMETER_TYPE_UAV || (local&&source.visibility!=D3D12_SHADER_VISIBILITY_ALL))
            return false;
        std::uint32_t size = 8;
        if (source.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            if (source.constants > (local?1016u:128u) || !source.constants)
                return false;
            size = source.constants * 4;
            dwords += source.constants;
        } else {
            cursorOffset = (cursorOffset + 7) & ~7u;
            if (source.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                if (!source.rangeCount || source.firstRange > ranges.size() ||
                    source.rangeCount > ranges.size() - source.firstRange)
                    return false;
                bool samplersOnly = ranges[source.firstRange].type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                for (std::size_t r = source.firstRange; r < source.firstRange + source.rangeCount; ++r)
                    if ((ranges[r].type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) != samplersOnly)
                        return false;
                ++dwords;
            } else {
                dwords += 2;
            }
        }
        if (local ? cursorOffset+size>4064u : dwords > 128u+2u*internalParameters)
            return false;
        layout.arguments.push_back({source.type, cursorOffset, size,source.firstRange,source.rangeCount,source.visibility});
        cursorOffset += size;
    }
    layout.argumentBytes = cursorOffset;
    return true;
}

std::shared_ptr<const ShaderSource> findShader(const ShaderTable &shaders, std::uint64_t id)
{
    const auto found = shaders.find(id);
    return found == shaders.end() ? nullptr : found->second;
}

bool decodeGraphicsPipeline(const ShaderTable &shaders, const DeviceRequest &request, const std::vector<std::byte> &payload,
                            GraphicsPipelineDescription &d, GraphicsShaderSources &stages)
{
    if (payload.size() != sizeof(d) && payload.size() != compactGraphicsPipelineBytes &&
        payload.size() != sizeof(GuardBandPipelineWire) && payload.size() != sizeof(RasterReplayPipelineWire))
        return false;
    d = {};
    std::memcpy(&d, payload.data(), std::min(payload.size(), sizeof(d)));
    if (d.colorCount > 8 || d.elementCount > VertexInputElements ||
        !validGraphicsPipelineFlags(d) || !validDualSourceTargets(d)) return false;
    const auto &args = request.args;
    const auto load = [&](std::uint64_t id, ShaderStage stage, std::shared_ptr<const ShaderSource> &source) {
        source = findShader(shaders, id);
        return !id || (source && source->stage == stage);
    };
    if (!load(d.vertex, ShaderStage::Vertex, stages.vertex) ||
        !load(d.fragment, ShaderStage::Fragment, stages.fragment) ||
        !load(d.geometry, ShaderStage::Geometry, stages.geometry) ||
        !load(d.hull, ShaderStage::Hull, stages.hull) ||
        !load(d.domain, ShaderStage::Domain, stages.domain) ||
        !load(d.mesh, ShaderStage::Mesh, stages.mesh) ||
        !load(d.amplification, ShaderStage::Amplification, stages.amplification) ||
        !load(args[4], ShaderStage::Fragment, stages.fixedDepthBiasFragment) ||
        !load(args[6], ShaderStage::Geometry, stages.statisticsGeometry) ||
        !load(args[7], ShaderStage::Domain, stages.statisticsDomain)) return false;
    stages.statisticsGeometryId = args[6];
    stages.statisticsDomainId = args[7];
    if ((d.pipelineFlags & NativeLogicalVisibility) &&
        (!stages.fragment || !(stages.fragment->queryFlags & QueryVariantLogicalVisibility))) return false;
    if (args[6] && (!d.hull || !d.domain || d.geometry || d.mesh || d.streamOutput.count)) return false;
    return !args[7] || args[6];
}

bool updateShader(ShaderTable &shaders, const DeviceRequest &request, const std::vector<std::byte> &payload,
                  DeviceReply &reply)
{
    const auto &args = request.args;
    const void *input = payload.data();
    const auto inputBytes = payload.size();
    switch (static_cast<DeviceOperation>(request.opcode)) {
    case DeviceOperation::CreateShader: {
        if (args[1] > static_cast<unsigned>(ShaderStage::Amplification) || args[2]>1 ||
            !inputBytes)
            return false;
        auto *bytecode = static_cast<const std::uint8_t *>(input);
        ShaderSource shader{static_cast<ShaderStage>(args[1]),
            std::vector<std::uint8_t>(bytecode, bytecode + inputBytes),{},0};
        shader.usesAtomic64=args[2]!=0;
        const auto identity = allocateObjectId();
        shaders.emplace(identity, std::make_shared<ShaderSource>(std::move(shader)));
        reply.values[0] = identity;
        break;
    }
    case DeviceOperation::SetShaderQueryVariant: {
        if(inputBytes<32||(args[2]&~std::uint64_t(
            QueryVariantCapturesPosition|QueryVariantStreamPrimitiveMask|QueryVariantMeshPrimitiveCounts|QueryVariantMeshNoCull|QueryVariantLogicalVisibility|QueryVariantIndexedCapture|QueryVariantMeshCapture|
            QueryVariantAmplificationBound|QueryVariantAmplificationCountMask)))return false;
        const auto shader=shaders.find(args[1]);
        if(shader==shaders.end()||!shader->second->queryBytecode.empty())return false;
        const auto stage=shader->second->stage;
        const auto flags=static_cast<std::uint32_t>(args[2]);
        const bool meshCull=stage==ShaderStage::Mesh&&(flags&QueryVariantMeshCullCapture);
        if((flags&QueryVariantMeshCapture)&&(stage!=ShaderStage::Mesh||
            bool(flags&QueryVariantMeshNoCull)==meshCull||!(flags&QueryVariantMeshPrimitiveCounts)))return false;
        if(meshCull&&!(flags&QueryVariantMeshCapture))return false;
        if(stage==ShaderStage::Geometry){
            constexpr auto geometryFlags=QueryVariantGeometryMaximumMask|QueryVariantGeometryPositionMask|QueryVariantGeometryClipMask;
            const auto clips=(flags&QueryVariantGeometryClipMask)>>QueryVariantGeometryClipShift;
            const auto maximum=(flags&QueryVariantGeometryMaximumMask)>>QueryVariantGeometryMaximumShift;
            const auto positions=(flags&QueryVariantGeometryPositionMask)>>QueryVariantGeometryPositionShift;
            if((flags&(QueryVariantAmplificationBound|QueryVariantAmplificationCountMask)&~geometryFlags)||
                clips>QueryGeometryMaxClipDistances||(clips&&!positions)||bool(maximum)!=bool(positions)||maximum>1024||(positions&&!(flags&QueryVariantStreamPrimitiveMask)))return false;
        }else if(stage==ShaderStage::Mesh){
            if(flags&(QueryVariantAmplificationBound|QueryVariantAmplificationCountMask)&~QueryVariantMeshCullCapture)
                return false;
        }else if((flags&(QueryVariantAmplificationBound|QueryVariantAmplificationCountMask))&&
            (stage!=ShaderStage::Amplification||!(flags&QueryVariantAmplificationBound)||
             (flags>>QueryVariantAmplificationCountShift)>MeshDispatchMaximumGroups))return false;
        if(((args[2]&QueryVariantLogicalVisibility)&&stage!=ShaderStage::Fragment)||
            ((args[2]&QueryVariantIndexedCapture)&&(stage!=ShaderStage::Vertex||!(args[2]&QueryVariantCapturesPosition)))||
            ((args[2]&QueryVariantMeshPrimitiveCounts)&&stage!=ShaderStage::Mesh)||
            ((args[2]&QueryVariantMeshNoCull)&&(stage!=ShaderStage::Mesh||!(args[2]&QueryVariantMeshPrimitiveCounts))))
            return false;
        const auto *bytes=static_cast<const std::uint8_t *>(input);
        std::uint32_t magic=0,length=0;std::memcpy(&magic,bytes,4);std::memcpy(&length,bytes+24,4);
        if(magic!=0x43425844||length!=inputBytes)return false;
        if(shader->second.use_count()!=1)shader->second=std::make_shared<ShaderSource>(*shader->second);
        shader->second->queryBytecode.assign(bytes,bytes+inputBytes);
        shader->second->queryFlags=static_cast<std::uint32_t>(args[2]);
        break;
    }
    case DeviceOperation::SetShaderAttachmentVariant: {
        if(inputBytes<32||!args[2]||
            (args[2]&~std::uint64_t(FragmentOmitMask))||args[3]>1)return false;
        const auto shader=shaders.find(args[1]);
        if(shader==shaders.end()||shader->second->stage!=ShaderStage::Fragment||
            (args[3]&&shader->second->queryBytecode.empty()))return false;
        const auto index=static_cast<std::size_t>(args[2]);
        const auto &oldVariants=args[3]?shader->second->queryAttachmentBytecode:shader->second->attachmentBytecode;
        if(!oldVariants[index].empty())return false;
        const auto *bytes=static_cast<const std::uint8_t *>(input);
        std::uint32_t magic=0,length=0;std::memcpy(&magic,bytes,4);std::memcpy(&length,bytes+24,4);
        if(magic!=0x43425844||length!=inputBytes)return false;
        if(shader->second.use_count()!=1)shader->second=std::make_shared<ShaderSource>(*shader->second);
        auto &variants=args[3]?shader->second->queryAttachmentBytecode:shader->second->attachmentBytecode;
        variants[index].assign(bytes,bytes+inputBytes);
        break;
    }
    default:
        return false;
    }
    return true;
}

}
