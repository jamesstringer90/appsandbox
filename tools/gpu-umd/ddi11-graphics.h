#pragma once

#include "ddi11-device.h"
#include "ddi-descriptors.h"
#include "ddi-shaders.h"
#include <d3d11_1.h>
#include <array>
#include <map>

namespace asb::ddi11 {

struct NativeShader {
    explicit NativeShader(Device &owner) : device(owner) {}
    ~NativeShader();
    Device &device;
    ShaderStage stage{};
    ObjectId identity = 0;
    UINT outputMask = 0, interfaceLayout = 0;
    bool writesViewportIndex = false;
    std::vector<std::uint8_t> bytecode, streamSource;
    StreamOutputWire streamOutput{};
};
using Shader = std::shared_ptr<NativeShader>;

struct NativeView {
    Resource resource, counter;
    ViewDescription description{};
    NativeViewRecord record{};
    ObjectId generation = UINT64_MAX;
    HRESULT resolve();
};
using View = std::shared_ptr<NativeView>;

using NativeSampler = ddi::NativeSamplerRecord;

struct ConstantBinding {
    Resource resource;
    UINT first = 0, count = UINT_MAX;
};

struct ShaderBindings {
    Shader shader;
    Resource interfaceData;
    std::array<View, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> views{};
    std::array<ConstantBinding, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> constants{};
    std::array<NativeSampler, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> samplers{};
    std::array<View, D3D11_1_UAV_SLOT_COUNT> uavs{};
    std::uint64_t scalarIntegerUavSlots = 0;
};

struct VertexBinding {
    Resource resource;
    UINT offset = 0, stride = 0;
};

struct InputLayout {
    UINT count = 0;
    VertexElementWire elements[VertexInputElements]{};
    std::array<UINT, VertexInputSlots> minimumElementBytes{};
};

class GraphicsState {
public:
    explicit GraphicsState(Device &owner);
    ~GraphicsState();
    Device &device;
    std::array<ShaderBindings, 6> stages{};
    std::array<VertexBinding, VertexInputSlots> vertices{};
    VertexBinding index;
    std::array<Resource, D3D11_SO_BUFFER_SLOT_COUNT> streamTargets{};
    DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
    InputLayout layout{};
    BlendWire blend{};
    DepthStencilWire depth{};
    RasterizerWire raster{};
    UINT sampleMask = UINT_MAX, stencilRef = 0;
    FLOAT blendFactor[4]{1, 1, 1, 1};
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    std::array<View, 8> targets{};
    View depthTarget;
    UINT targetCount = 0;
    std::array<D3D12_VIEWPORT, 16> viewports{};
    std::array<D3D12_RECT, 16> scissors{};
    UINT viewportCount = 0, scissorCount = 0;
    HRESULT prepare(bool compute, UINT firstIndex = 0, UINT indexCount = 0);
    HRESULT resolvePipelines();
    HRESULT clearUav(const View &, const void *, CommandOpcode, UINT count = 0, const D3D12_RECT *rects = nullptr);
    void submitted(UINT64 completion);
    void invalidateResources(UINT mask) { recorded_.resourceStages &= ~mask; }
    void invalidateSamplers(UINT mask) { recorded_.samplerStages &= ~mask; }
private:
    struct RecordedBindings {
        ObjectId pipeline = 0, graphicsRoot = 0, computeRoot = 0;
        ddi::GraphicsPipelineBuild *pending = nullptr;
        std::array<ObjectId, 2> heaps{};
        UINT emptyStages = 0, resourceStages = 0, samplerStages = 0;
        UINT operations = 0;
        bool compute = false;
        std::array<ObjectId, 8> targets{};
        ObjectId depth = 0;
        UINT targetCount = 0, depthAccess = 0;
        std::array<D3D12_VIEWPORT, 16> viewports{};
        std::array<D3D12_RECT, 16> scissors{};
        UINT rasterCount = 0, stencilRef = 0;
        FLOAT blendFactor[4]{};
        D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        std::array<D3D12_VERTEX_BUFFER_VIEW, VertexInputSlots> vertices{};
        UINT slots = 0;
        D3D12_INDEX_BUFFER_VIEW index{};
        UINT indexVersion = 0;
        bool raster = false, streamOutput = false, indexed = false;
    } recorded_;
    struct DescriptorBatch;
    std::vector<std::unique_ptr<DescriptorBatch>> batches_;
    struct RootBinding {
        ObjectId identity = 0;
        std::vector<std::byte> wire;
        std::uint32_t metadata = 0;
    };
    std::map<std::array<UINT, 7>, RootBinding> roots_;
    using GraphicsPipelineKey = std::array<std::byte, sizeof(GraphicsPipelineDescription)+sizeof(std::uint64_t)+2>;
    std::map<GraphicsPipelineKey, ddi::GraphicsPipelineBuild> graphicsPipelines_;
    std::vector<std::pair<ddi::GraphicsPipelineBuild *, ObjectCommand *>> pendingPipelines_;
    std::map<ObjectId, ObjectId> computePipelines_;
    HRESULT root(bool compute, const RootBinding *&);
    HRESULT descriptors(bool compute);
    HRESULT reserveDescriptors(UINT resources, UINT samplers, DescriptorBatch *&);
    HRESULT pipeline(bool compute, const RootBinding &, ObjectId &, ddi::GraphicsPipelineBuild *&, UINT, UINT);
    HRESULT rasterBindings();
};

void fillGraphicsFunctions(D3DWDDM2_6DDI_DEVICEFUNCS &);

}
