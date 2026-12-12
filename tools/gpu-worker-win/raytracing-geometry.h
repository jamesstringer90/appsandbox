#pragma once

#include "../transport/command-stream.h"
#include "../transport/worker-pipeline.h"
#include <DirectXPackedVector.h>
#include <vulkan/vulkan_core.h>
#include <algorithm>
#include <iterator>

namespace asb {

struct VulkanRaytracingGeometry {
    VkAccelerationStructureBuildGeometryInfoKHR info{};
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;

    VulkanRaytracingGeometry() = default;
    VulkanRaytracingGeometry(const VulkanRaytracingGeometry &) = delete;
    VulkanRaytracingGeometry &operator=(const VulkanRaytracingGeometry &) = delete;

    static bool supported(VkPhysicalDevice device, PFN_vkGetPhysicalDeviceFormatProperties query)
    {
        if (!query) return false;
        for (const auto &entry : formats) {
            for (const auto format : {entry.native, entry.triple}) {
                if (format == VK_FORMAT_UNDEFINED) continue;
                VkFormatProperties properties{};
                query(device, format, &properties);
                if (!(properties.bufferFeatures & VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR)) return false;
            }
        }
        return true;
    }

    template<class Lookup, class Format>
    bool prepare(const RaytracingInputsWire &input, const std::vector<RaytracingGeometryWire> &geometry,
                 const VkPhysicalDeviceAccelerationStructurePropertiesKHR &limits, VkDeviceAddress instances,
                 Lookup &&lookup, Format &&format)
    {
        constexpr bool prebuild = std::is_same_v<std::decay_t<Lookup>, std::nullptr_t>;
        const bool top = input.type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        if (!validRaytracingInputs(input) || geometry.size() != (top ? 0u : input.count) ||
            (top ? input.count > limits.maxInstanceCount : input.count > limits.maxGeometryCount)) return false;
        info = {};
        info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        info.type = top ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        info.flags = (input.flags & 0x1fu) | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
        if ((info.flags & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR) &&
            (info.flags & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR)) return false;
        info.mode = !prebuild && (input.flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) ?
            VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.geometryCount = top ? 1u : input.count;
        native.assign(info.geometryCount, {});
        ranges.assign(info.geometryCount ? info.geometryCount : 1u, {});
        info.pGeometries = native.data();
        if (top) {
            auto &g = native.front();
            g.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            g.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
            auto &data = g.geometry.instances;
            data.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
            if constexpr (!prebuild) {
                if (!input.count && !instances) instances = lookup(0, 0);
                if (!instances || instances % 16) return false;
                data.data.deviceAddress = instances;
            }
            ranges.front().primitiveCount = input.count;
            return true;
        }
        const auto resolve = [&](VkDeviceOrHostAddressConstKHR &out, std::uint64_t address, std::uint64_t bytes,
                                 std::uint32_t alignment) {
            if (bytes && address % alignment) return false;
            if constexpr (prebuild) out.deviceAddress = 0;
            else {
                if (bytes && !address) return false;
                out.deviceAddress = lookup(bytes ? address : 0, bytes);
                if (!out.deviceAddress) return false;
            }
            return out.deviceAddress % alignment == 0;
        };
        std::uint64_t primitives = 0;
        for (std::size_t i = 0; i < geometry.size(); ++i) {
            const auto &source = geometry[i];
            if (source.type != geometry.front().type || !validGeometry(source)) return false;
            auto &g = native[i];
            g.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            g.flags = source.flags;
            auto &count = ranges[i].primitiveCount;
            std::uint64_t bytes = 0;
            if (source.type == D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS) {
                const auto &a = source.aabbs;
                if (a.count > UINT32_MAX || a.stride > UINT32_MAX || a.stride % 8) return false;
                g.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
                auto &data = g.geometry.aabbs;
                data.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
                data.stride = a.stride;
                count = static_cast<std::uint32_t>(a.count);
                if (!stridedBytes(a.count, a.stride, sizeof(VkAabbPositionsKHR), bytes) ||
                    !resolve(data.data, a.address, bytes, 8)) return false;
            } else {
                const auto &t = source.triangles;
                g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
                auto &data = g.geometry.triangles;
                data.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
                const auto element = triangleVertexBytes(source);
                const auto vertex = t.vertexFormat ? format(t.vertexFormat) : VK_FORMAT_R32G32_SFLOAT;
                const auto layout = std::find_if(std::begin(formats), std::end(formats),
                    [&](const VertexFormat &f) { return f.native == vertex; });
                if (layout == std::end(formats) || t.vertexStride > UINT32_MAX) return false;
                data.vertexFormat = element == 6 || element == 3 ? layout->triple : vertex;
                data.maxVertex = t.vertexCount ? t.vertexCount - 1 : 0;
                data.vertexStride = t.vertexStride ? t.vertexStride : element;
                if (data.vertexStride % layout->alignment || !stridedBytes(t.vertexCount, data.vertexStride, element, bytes) ||
                    !resolve(data.vertexData, t.vertexAddress, bytes, layout->alignment)) return false;
                if (t.indexFormat) {
                    const auto indexBytes = t.indexFormat == DXGI_FORMAT_R32_UINT ? 4u : 2u;
                    data.indexType = indexBytes == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
                    count = t.indexCount / 3;
                    if ((count && !t.vertexCount) ||
                        !resolve(data.indexData, t.indexAddress, std::uint64_t(t.indexCount) * indexBytes, indexBytes)) return false;
                } else {
                    data.indexType = VK_INDEX_TYPE_NONE_KHR;
                    count = t.vertexCount / 3;
                }
                if constexpr (prebuild) {
                    static constexpr VkTransformMatrixKHR transform{};
                    data.transformData.hostAddress = &transform;
                } else if (t.transform && !resolve(data.transformData, t.transform, sizeof(VkTransformMatrixKHR), 16)) return false;
            }
            primitives += count;
            if (primitives > limits.maxPrimitiveCount) return false;
        }
        return true;
    }

    static bool writeVisualization(const RaytracingVisualizationPlan &plan, const std::byte *data, std::byte *out,
                                   std::uint64_t destination)
    {
        if (!plan.writeMetadata(out, plan.decodedBytes, destination) || (!data && !plan.ranges.empty())) return false;
        if (!plan.type) {
            for (const auto &range : plan.ranges) std::memcpy(out + range.offset, data + range.offset, range.bytes);
            return true;
        }
        for (std::size_t i = 0; i < plan.geometry.size(); ++i) {
            const auto &g = plan.geometry[i];
            const auto &decoded = plan.decodedGeometry[i];
            if (g.type == D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS) {
                std::uint64_t bytes = 0;
                if (!stridedBytes(g.aabbs.count, g.aabbs.stride, 24, bytes)) return false;
                if (bytes) std::memcpy(out + decoded.aabbs.address, data + g.aabbs.address, bytes);
                continue;
            }
            const auto &t = g.triangles;
            const auto element = triangleVertexBytes(g);
            const auto stride = t.vertexStride ? t.vertexStride : element;
            const auto indexBytes = t.indexFormat == DXGI_FORMAT_R32_UINT ? 4u : 2u;
            VkTransformMatrixKHR matrix{};
            if (t.transform) std::memcpy(&matrix, data + t.transform, sizeof(matrix));
            for (std::uint32_t j = 0; j < decoded.triangles.vertexCount; ++j) {
                std::uint32_t index = j;
                if (t.indexFormat) {
                    index = 0;
                    std::memcpy(&index, data + t.indexAddress + std::uint64_t(j) * indexBytes, indexBytes);
                }
                if (index >= t.vertexCount) return false;
                const auto *src = data + t.vertexAddress + index * stride;
                float p[3]{};
                if (t.vertexFormat == DXGI_FORMAT_R32G32_FLOAT || t.vertexFormat == DXGI_FORMAT_R32G32B32_FLOAT)
                    std::memcpy(p, src, element);
                else if (t.vertexFormat == DXGI_FORMAT_R10G10B10A2_UNORM) {
                    std::uint32_t packed;
                    std::memcpy(&packed, src, sizeof(packed));
                    for (unsigned lane = 0; lane < 3; ++lane) p[lane] = float((packed >> (lane * 10)) & 1023) / 1023.0f;
                } else {
                    std::uint16_t words[4]{};
                    std::memcpy(words, src, element);
                    const auto *bytes = reinterpret_cast<const unsigned char *>(words);
                    for (unsigned lane = 0; lane < 3; ++lane) {
                        switch (t.vertexFormat) {
                        case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT:
                            p[lane] = DirectX::PackedVector::XMConvertHalfToFloat(words[lane]); break;
                        case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16B16A16_UNORM:
                            p[lane] = words[lane] / 65535.0f; break;
                        case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
                            p[lane] = std::max(-1.0f, std::int16_t(words[lane]) / 32767.0f); break;
                        case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM:
                            p[lane] = bytes[lane] / 255.0f; break;
                        case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8B8A8_SNORM:
                            p[lane] = std::max(-1.0f, std::int8_t(bytes[lane]) / 127.0f); break;
                        default: return false;
                        }
                    }
                }
                if (t.transform) {
                    const auto x = p[0], y = p[1], z = p[2];
                    for (unsigned row = 0; row < 3; ++row) {
                        const auto &m = matrix.matrix[row];
                        p[row] = x * m[0] + y * m[1] + z * m[2] + m[3];
                    }
                }
                std::memcpy(out + decoded.triangles.vertexAddress + j * sizeof(p), p, sizeof(p));
            }
        }
        return true;
    }

    bool sizes(VkDevice device, PFN_vkGetAccelerationStructureBuildSizesKHR query, RaytracingPrebuildWire &result) const
    {
        result = {};
        if (!query || info.sType != VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR) return false;
        std::vector<std::uint32_t> counts(info.geometryCount);
        for (std::size_t i = 0; i < counts.size(); ++i) counts[i] = ranges[i].primitiveCount;
        VkAccelerationStructureBuildSizesInfoKHR required{};
        required.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        query(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, counts.data(), &required);
        const auto aligned = [](VkDeviceSize bytes, std::uint64_t &out) {
            constexpr std::uint64_t mask = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT - 1;
            if (bytes > UINT64_MAX - mask) return false;
            out = (bytes + mask) & ~mask;
            return true;
        };
        return required.accelerationStructureSize && aligned(required.accelerationStructureSize, result.resultBytes) &&
            aligned(required.buildScratchSize, result.scratchBytes) &&
            (!(info.flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR) ||
                aligned(required.updateScratchSize, result.updateScratchBytes));
    }

private:
    std::vector<VkAccelerationStructureGeometryKHR> native;

    struct VertexFormat {
        VkFormat native;
        std::uint32_t alignment;
        VkFormat triple;
    };
    static constexpr VertexFormat formats[] = {
        {VK_FORMAT_R32G32B32_SFLOAT, 4, VK_FORMAT_UNDEFINED},
        {VK_FORMAT_R32G32_SFLOAT, 4, VK_FORMAT_UNDEFINED},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, VK_FORMAT_UNDEFINED},
        {VK_FORMAT_R16G16B16A16_SFLOAT, 2, VK_FORMAT_R16G16B16_SFLOAT},
        {VK_FORMAT_R16G16B16A16_UNORM, 2, VK_FORMAT_R16G16B16_UNORM},
        {VK_FORMAT_R16G16B16A16_SNORM, 2, VK_FORMAT_R16G16B16_SNORM},
        {VK_FORMAT_R16G16_SFLOAT, 2, VK_FORMAT_UNDEFINED},
        {VK_FORMAT_R16G16_UNORM, 2, VK_FORMAT_UNDEFINED},
        {VK_FORMAT_R16G16_SNORM, 2, VK_FORMAT_UNDEFINED},
        {VK_FORMAT_R8G8B8A8_UNORM, 1, VK_FORMAT_R8G8B8_UNORM},
        {VK_FORMAT_R8G8B8A8_SNORM, 1, VK_FORMAT_R8G8B8_SNORM},
        {VK_FORMAT_R8G8_UNORM, 1, VK_FORMAT_UNDEFINED},
        {VK_FORMAT_R8G8_SNORM, 1, VK_FORMAT_UNDEFINED}
    };
};

}
