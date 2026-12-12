#pragma once

#include "device-protocol.h"
#include <memory>
#include <unordered_map>

struct D3D12_STATIC_SAMPLER_DESC;

namespace asb {

bool centerLineSamples(const GraphicsPipelineDescription &description, std::uint32_t vertices);

struct ScissorAxis {
    std::uint32_t start, size;
};

ScissorAxis clipScissorAxis(double origin, double extent, std::int64_t start, std::int64_t end, std::uint32_t dimension);

struct RootArgument {
    std::uint32_t type, offset, bytes;
    std::uint32_t firstRange=0,rangeCount=0,visibility=0;
    bool isTable() const;
    std::uint32_t tableHeapType(const std::vector<RootRangeWire> &ranges) const;
    bool writeAddress(std::vector<std::byte> &values, std::uint64_t address) const;
};

constexpr std::uint64_t descriptorRecordBytes = 24;
constexpr std::uint64_t descriptorTableOffset(std::uint64_t base, std::uint64_t count, std::uint64_t address)
{
    return address && address >= base && (address - base) % descriptorRecordBytes == 0 &&
        (address - base) / descriptorRecordBytes < count ? address - base : UINT64_MAX;
}

template<class Heap>
struct RootDescriptorTables {
    struct Binding { Heap heap{}; std::uint64_t address=0; };
    std::vector<Binding> bindings;

    void clear() { bindings.clear(); }

    void bind(std::size_t index, const Heap &heap, std::uint64_t address)
    {
        if (heap) {
            if (bindings.size() <= index) bindings.resize(index + 1);
            bindings[index] = {heap, address};
        } else if (index < bindings.size()) bindings[index] = {};
    }

    template<class Signature, class Heaps, class Offset>
    void reset(const Signature *signature, std::size_t count, std::vector<std::byte> &values, const Heaps &heaps, Offset offset)
    {
        clear();
        if (!signature) return;
        for (std::size_t i = 0; i < count; ++i) {
            const auto &arg = signature->arguments[i];
            const auto type = arg.tableHeapType(signature->ranges);
            if (type > 1) continue;
            std::uint64_t address = 0;
            std::memcpy(&address, values.data() + arg.offset, sizeof(address));
            if (address && (!heaps[type] || offset(*heaps[type], address) == UINT64_MAX)) arg.writeAddress(values, 0);
        }
    }

    template<class Heaps>
    void invalidate(const std::vector<RootArgument> &arguments, std::vector<std::byte> &values, const Heaps &next)
    {
        for (const auto &arg : arguments)
            if (arg.isTable()) arg.writeAddress(values, 0);
        for (auto &binding : bindings) {
            const auto &heap = binding.heap;
            if (heap && (heap->descriptorType > 1 || (!next[0] && !next[1]) ||
                (next[heap->descriptorType] && next[heap->descriptorType] != heap))) binding = {};
        }
    }

    bool needsRestore(const std::vector<RootArgument> &arguments, const std::vector<std::byte> &values) const
    {
        for (std::size_t i = 0; i < bindings.size(); ++i) {
            const auto &binding = bindings[i];
            if (!binding.heap) continue;
            if (i >= arguments.size() || arguments[i].offset > values.size() ||
                values.size() - arguments[i].offset < sizeof(binding.address) ||
                std::memcmp(values.data() + arguments[i].offset, &binding.address, sizeof(binding.address))) return true;
        }
        return false;
    }

    template<class Signature, class Heaps, class Offset>
    bool restore(const Signature &signature, std::vector<std::byte> &values, Heaps &selected, Offset offset) const
    {
        if (bindings.size() > signature.arguments.size()) return false;
        for (std::size_t i = 0; i < bindings.size(); ++i) {
            const auto &binding = bindings[i];
            const auto &heap = binding.heap;
            if (!heap) continue;
            const auto &arg = signature.arguments[i];
            const auto type = arg.tableHeapType(signature.ranges);
            if (type > 1 || heap->descriptorType != type || (selected[type] && selected[type] != heap) ||
                offset(*heap, binding.address) == UINT64_MAX || !arg.writeAddress(values, binding.address)) return false;
            selected[type] = heap;
        }
        return true;
    }
};

struct IndirectArgument;
struct IndirectRootRange {
    std::uint32_t location, length;
};

IndirectRootRange indirectRootBindingRange(const IndirectArgument &argument, const std::vector<RootArgument> &parameters,
                                           std::size_t publicCount, std::size_t rootBytes);

struct VisualizationSource {
    std::uint64_t address, offset, bytes;
};

struct SerializedAccelerationHeader {
    std::uint8_t identifier[32];
    std::uint64_t serializedBytes, deserializedBytes, pointerCount;
    bool read(const void *data, std::size_t bytes, const std::uint8_t (&expected)[32], std::uint64_t maximum);
};
static_assert(sizeof(SerializedAccelerationHeader) == 56);

struct RaytracingVisualizationPlan {
    struct Range { std::uint64_t offset, bytes; };
    std::uint32_t type = 0, count = 0, flags = 0;
    std::uint64_t bytes = 0, decodedBytes = 0;
    std::uint64_t serializedBytes = 0, serializedPayload = 0;
    std::vector<RaytracingGeometryWire> geometry, decodedGeometry;
    std::vector<Range> ranges;
    bool writeMetadata(void *out, std::size_t capacity, std::uint64_t destination) const;
    bool writeSerializedMetadata(void *out, std::size_t capacity, const std::uint8_t (&identifier)[32]) const;
    bool decodeSerialized(const std::byte *data, std::size_t size, const SerializedAccelerationHeader &header,
                          std::uint64_t address, RaytracingInputsWire &input, std::vector<RaytracingGeometryWire> &rebased);
};

bool planRaytracingVisualization(const RaytracingInputsWire &input, const RaytracingGeometryWire *geometry,
                                RaytracingVisualizationPlan &plan, std::vector<VisualizationSource> &sources);

struct RootSignatureLayout {
    RootSignatureHeader header{};
    std::vector<RootParameterWire> parameters;
    std::vector<RootRangeWire> ranges;
    std::vector<RootArgument> arguments;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    std::vector<std::uint32_t> samplerFlags;
    std::uint32_t argumentBytes = 0;
    std::uint32_t samplerCapacity = samplerCompanionRange;
};

bool decodeRootSignature(const void *data, std::size_t bytes, RootSignatureLayout &layout,
                         std::uint32_t internalParameters = 0);

struct ShaderSource {
    ShaderStage stage;
    std::vector<std::uint8_t> bytecode;
    std::vector<std::uint8_t> queryBytecode;
    std::uint32_t queryFlags=0;
    std::array<std::vector<std::uint8_t>,FragmentOmitMask+1> attachmentBytecode{},queryAttachmentBytecode{};
    bool usesAtomic64=false;
};

using ShaderTable = std::unordered_map<std::uint64_t, std::shared_ptr<ShaderSource>>;

struct GraphicsShaderSources {
    std::shared_ptr<const ShaderSource> vertex, fragment, geometry, hull, domain, mesh, amplification,fixedDepthBiasFragment,statisticsGeometry{},statisticsDomain{};
    std::uint64_t statisticsGeometryId=0,statisticsDomainId=0;
};

std::shared_ptr<const ShaderSource> findShader(const ShaderTable &shaders, std::uint64_t id);
bool decodeGraphicsPipeline(const ShaderTable &shaders, const DeviceRequest &request, const std::vector<std::byte> &payload,
                            GraphicsPipelineDescription &d, GraphicsShaderSources &stages);

bool updateShader(ShaderTable &shaders, const DeviceRequest &request, const std::vector<std::byte> &payload,
                  DeviceReply &reply);

}
