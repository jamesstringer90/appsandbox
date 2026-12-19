#pragma once

#include "ddi-recording.h"

namespace asb::ddi {

struct RootSignature {
    Device *device;
    ObjectId identity;
    std::vector<std::byte> wire;
    std::uint32_t descriptorMetadata=0;
    ~RootSignature();
};
struct Shader {
    Device *device;
    ShaderStage stage;
    std::uint32_t signatureCount = 0;
    ShaderOutputWire signature[128]{};
    StreamOutputWire streamOutput{};
    bool streamOutputOnly = false;
    std::vector<std::uint8_t> bytecode;
};
struct ProgramShader {
    ShaderStage stage;
    std::vector<std::uint8_t> bytecode;
    std::vector<ShaderOutputWire> signature;
};
struct PipelineShaderInput {
    const std::vector<std::uint8_t> *bytecode = nullptr;
    bool streamOutputOnly = false;
    const std::vector<std::uint8_t> *streamSource = nullptr;
    bool nativeSampling = false;
    std::shared_ptr<const void> owner;
};
inline void projectStreamOutputRasterization(GraphicsPipelineDescription &d, bool pixelShader, bool legacy) noexcept
{
    if (d.streamOutput.count && !pixelShader && !d.depth.depthEnable && !d.depth.stencilEnable &&
        !d.depth.depthBounds && (legacy || (!d.colorCount && !d.depthFormat)))
        d.streamOutput.rasterizedStream = UINT32_MAX;
}
#if defined(_WIN32)
class GraphicsPipelineBuild {
public:
    explicit GraphicsPipelineBuild(GpuPvTransport &);
    ~GraphicsPipelineBuild();
    HRESULT start(const GraphicsPipelineDescription &, const std::vector<std::byte> &,
        std::uint32_t, const std::array<PipelineShaderInput,8> &, bool adjacency);
    HRESULT resolve();
    ObjectId identity() const { return identity_; }
private:
    struct Work;
    GpuPvTransport &transport_;
    std::unique_ptr<Work> pending_;
    ObjectId identity_ = 0;
    HRESULT status_ = E_PENDING;
};
#endif
HRESULT publishComputePipelineShared(GpuPvTransport &, const std::vector<std::uint8_t> &, ObjectId,
    const std::vector<std::byte> &, std::uint32_t, ObjectId &);
struct CachedPipeline;
struct Pipeline {
    Device *device;
    ObjectId identity;
    std::shared_ptr<const CachedPipeline> cache;
    std::shared_ptr<PipelineTopologyState> patch;
    ~Pipeline();
};

HRESULT createGenericProgramPipeline(Device &,const D3D12DDI_GENERIC_PROGRAM_DESC_0108 &,
    const std::array<const ProgramShader *,8> &,RootSignature &,UINT,std::shared_ptr<Pipeline> &);

void bindPrimitiveTopology(CommandList &,D3D_PRIMITIVE_TOPOLOGY);
void prepareTopologyDraw(CommandList &);
void replayPipelineTopology(CommandList &,const CommandList &);

SIZE_T APIENTRY pipelineLibrarySize(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *);
HRESULT APIENTRY createPipelineLibrary(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *,D3D12DDI_HPIPELINELIBRARY);
void APIENTRY destroyPipelineLibrary(D3D12DDI_HDEVICE,D3D12DDI_HPIPELINELIBRARY);
HRESULT APIENTRY addPipelineToLibrary(D3D12DDI_HDEVICE,D3D12DDI_HPIPELINELIBRARY,D3D12DDI_HPIPELINESTATE,UINT);
SIZE_T APIENTRY serializedLibrarySize(D3D12DDI_HDEVICE,D3D12DDI_HPIPELINELIBRARY);
HRESULT APIENTRY serializeLibrary(D3D12DDI_HDEVICE,D3D12DDI_HPIPELINELIBRARY,void *);

SIZE_T APIENTRY rootSignatureSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *);
HRESULT APIENTRY createRootSignature(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *, D3D12DDI_HROOTSIGNATURE);
SIZE_T APIENTRY rootSignatureSize100(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *);
HRESULT APIENTRY createRootSignature100(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *,D3D12DDI_HROOTSIGNATURE);
void APIENTRY destroyRootSignature(D3D12DDI_HDEVICE, D3D12DDI_HROOTSIGNATURE);
SIZE_T APIENTRY shaderSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_0026 *);
void APIENTRY createVertexShader(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER);
void APIENTRY createFragmentShader(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER);
void APIENTRY createComputeShader(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER);
void APIENTRY createGeometryShader(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER);
SIZE_T APIENTRY streamOutputShaderSize(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *);
void APIENTRY createStreamOutputShader(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *,D3D12DDI_HSHADER);
void APIENTRY createHullShader(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER);
void APIENTRY createDomainShader(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER);
void APIENTRY createMeshShader(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER);
void APIENTRY createAmplificationShader(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER);
void APIENTRY destroyShader(D3D12DDI_HDEVICE, D3D12DDI_HSHADER);

// DDI immutable state objects store only their public value projection.
SIZE_T APIENTRY elementLayoutSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *);
void APIENTRY createElementLayout(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *, D3D12DDI_HELEMENTLAYOUT);
void APIENTRY destroyElementLayout(D3D12DDI_HDEVICE, D3D12DDI_HELEMENTLAYOUT);
SIZE_T APIENTRY blendStateSize(D3D12DDI_HDEVICE, const D3D12DDI_BLEND_DESC_0010 *);
void APIENTRY createBlendState(D3D12DDI_HDEVICE, const D3D12DDI_BLEND_DESC_0010 *, D3D12DDI_HBLENDSTATE);
void APIENTRY destroyBlendState(D3D12DDI_HDEVICE, D3D12DDI_HBLENDSTATE);
SIZE_T APIENTRY depthStateSize(D3D12DDI_HDEVICE, const D3D12DDI_DEPTH_STENCIL_DESC_0025 *);
void APIENTRY createDepthState(D3D12DDI_HDEVICE, const D3D12DDI_DEPTH_STENCIL_DESC_0025 *, D3D12DDI_HDEPTHSTENCILSTATE);
SIZE_T APIENTRY depthStateSize95(D3D12DDI_HDEVICE, const D3D12DDI_DEPTH_STENCIL_DESC_0095 *);
void APIENTRY createDepthState95(D3D12DDI_HDEVICE, const D3D12DDI_DEPTH_STENCIL_DESC_0095 *, D3D12DDI_HDEPTHSTENCILSTATE);
void APIENTRY destroyDepthState(D3D12DDI_HDEVICE, D3D12DDI_HDEPTHSTENCILSTATE);
SIZE_T APIENTRY rasterizerStateSize(D3D12DDI_HDEVICE, const D3D12DDI_RASTERIZER_DESC_0010 *);
void APIENTRY createRasterizerState(D3D12DDI_HDEVICE, const D3D12DDI_RASTERIZER_DESC_0010 *, D3D12DDI_HRASTERIZERSTATE);
SIZE_T APIENTRY rasterizerStateSize99(D3D12DDI_HDEVICE,const D3D12DDI_RASTERIZER_DESC_0099 *);
void APIENTRY createRasterizerState99(D3D12DDI_HDEVICE,const D3D12DDI_RASTERIZER_DESC_0099 *,D3D12DDI_HRASTERIZERSTATE);
SIZE_T APIENTRY rasterizerStateSize102(D3D12DDI_HDEVICE,const D3D12DDI_RASTERIZER_DESC_0102 *);
void APIENTRY createRasterizerState102(D3D12DDI_HDEVICE,const D3D12DDI_RASTERIZER_DESC_0102 *,D3D12DDI_HRASTERIZERSTATE);
void APIENTRY destroyRasterizerState(D3D12DDI_HDEVICE, D3D12DDI_HRASTERIZERSTATE);

SIZE_T APIENTRY pipelineSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *);
HRESULT APIENTRY createPipeline(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *,
    D3D12DDI_HPIPELINESTATE, D3D12DDI_HRTPIPELINESTATE);
SIZE_T APIENTRY pipelineSize99(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *);
HRESULT APIENTRY createPipeline99(D3D12DDI_HDEVICE,const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *,D3D12DDI_HPIPELINESTATE,D3D12DDI_HRTPIPELINESTATE);
HRESULT APIENTRY retrieveShaderComment(D3D12DDI_HDEVICE,D3D12DDI_HPIPELINESTATE,WCHAR *,SIZE_T *);
void APIENTRY destroyPipeline(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINESTATE);
void APIENTRY setPipeline(D3D12DDI_HCOMMANDLIST, D3D12DDI_HPIPELINESTATE);
void APIENTRY setDescriptorHeaps(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_HDESCRIPTORHEAP *);
void APIENTRY clearRootArguments(D3D12DDI_HCOMMANDLIST);
void APIENTRY setComputeRoot(D3D12DDI_HCOMMANDLIST, D3D12DDI_HROOTSIGNATURE);
void APIENTRY setGraphicsRoot(D3D12DDI_HCOMMANDLIST, D3D12DDI_HROOTSIGNATURE);
void APIENTRY setComputeTable(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_DESCRIPTOR_HANDLE);
void APIENTRY setGraphicsTable(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_DESCRIPTOR_HANDLE);
void APIENTRY setComputeConstant(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT);
void APIENTRY setGraphicsConstant(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT);
void APIENTRY setComputeConstants(D3D12DDI_HCOMMANDLIST, UINT, UINT, const void *, UINT);
void APIENTRY setGraphicsConstants(D3D12DDI_HCOMMANDLIST, UINT, UINT, const void *, UINT);
void APIENTRY setComputeCBV(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_VIRTUAL_ADDRESS);
void APIENTRY setComputeSRV(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_VIRTUAL_ADDRESS);
void APIENTRY setComputeUAV(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_VIRTUAL_ADDRESS);
void APIENTRY setGraphicsCBV(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_VIRTUAL_ADDRESS);
void APIENTRY setGraphicsSRV(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_VIRTUAL_ADDRESS);
void APIENTRY setGraphicsUAV(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_VIRTUAL_ADDRESS);

} // namespace asb::ddi
