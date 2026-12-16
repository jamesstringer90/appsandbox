#pragma once

#define D3D12_IGNORE_SDK_LAYERS
#include <unknwn.h>
#include <d3d12.h>
#include "device-protocol.h"
#include "video-protocol.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace asb {

using ObjectId = std::uint64_t;

enum class CommandOpcode : std::uint8_t {
    BeginQuery = 64,
    ClearDepthStencilView = 65,
    ClearRenderTargetView = 66,
    ClearState = 67,
    ClearUnorderedAccessViewFloat = 68,
    ClearUnorderedAccessViewUint = 69,
    CopyBufferRegion = 70,
    CopyResource = 71,
    CopyTextureRegion = 72,
    CopyTiles = 73,
    Dispatch = 75,
    DrawIndexedInstanced = 76,
    DrawInstanced = 77,
    EndQuery = 79,
    ExecuteIndirect = 80,
    IASetIndexBuffer = 81,
    PrimitiveTopology = 82,
    IASetVertexBuffers = 83,
    BlendFactor = 84,
    OMSetRenderTargets = 85,
    StencilReference = 86,
    ResolveQueryData = 87,
    ResolveSubresource = 88,
    ResourceBarrier = 89,
    RSSetScissorRects = 90,
    RSSetViewports = 91,
    ComputeRootConstant = 92,
    ComputeRootConstantBuffer = 94,
    ComputeRootDescriptorTable = 95,
    ComputeRootShaderResource = 96,
    SetComputeRootSignature = 97,
    ComputeRootUnorderedAccess = 98,
    SetDescriptorHeaps = 99,
    GraphicsRootConstant = 100,
    GraphicsRootConstantBuffer = 102,
    GraphicsRootDescriptorTable = 103,
    GraphicsRootShaderResource = 104,
    SetGraphicsRootSignature = 105,
    GraphicsRootUnorderedAccess = 106,
    SetPipelineState = 108,
    SetPredication = 109,
    StreamOutputTargets = 110,
    OMSetDepthBounds = 113,
    ResolveSubresourceRegion = 114,
    SetSamplePositions = 115,
    ViewInstanceMask = 116,
    WriteBufferImmediate = 117,
    BuildRaytracingAccelerationStructure = 120,
    CopyRaytracingAccelerationStructure = 121,
    DispatchRays = 122,
    EmitRaytracingAccelerationStructurePostbuildInfo = 123,
    SetPipelineState1 = 127,
    DispatchMesh = 130,
    // WDK-only command boundary; no D3D12 public bundle equivalent.
    ClearRootArguments = 200,
    StencilReferences = 201,
    RasterDepthBias = 202,
    IndexStripCut = 203,
    GDeflate = 204,
    SetWorkGraphProgram = 205,
    DispatchGraph = 206,
    DecodeAvc = 207,
    DecodeVp9 = 208,
    ProcessVideo = 209,
    DecodeHevc = 210,
    AtomicCopyBufferRegion = 211,
    DecodeAv1 = 212,
    EncodeFrame = 213,
    GenerateMips = 214,
    DrawAuto = 215,
    ColorBlit = 216,
};

struct DecodeAvcCommand {
    std::uint64_t header;
    ObjectId decoder, bitstream, output;
    std::uint64_t offset, bytes;
    std::uint32_t outputSlice, sliceCount;
    DxvaAvcPicture picture;
    std::int32_t topOrder, bottomOrder;
    std::uint16_t frameNumber, referenceCount;
    std::uint8_t referencePicture, reserved[7];
};
static_assert(sizeof(DecodeAvcCommand) == 320);

struct DecodeVp9Command {
    std::uint64_t header;
    ObjectId decoder, bitstream, output;
    std::uint64_t offset, bytes;
    std::uint32_t outputSlice;
    std::uint8_t flags, reserved[3];
    DxvaVp9Reference references[8];
};
static_assert(sizeof(DecodeVp9Command) == 184);

struct DecodeHevcCommand {
    std::uint64_t header;
    ObjectId decoder, bitstream, output;
    std::uint64_t offset, bytes;
    std::uint32_t outputSlice, sliceCount;
    DxvaHevcPicture picture;
    std::int32_t poc;
    std::uint32_t referenceCount, referenceFlags;
};
static_assert(sizeof(DecodeHevcCommand) == 1184);

struct DecodeAv1Command {
    std::uint64_t header;
    ObjectId decoder, bitstream, output, grainOutput;
    std::uint64_t offset, bytes;
    std::uint32_t outputSlice, grainSlice, tileCount, reserved;
    DxvaAv1Picture picture;
    DxvaVp9Reference references[8];
};
static_assert(sizeof(DecodeAv1Command) == 1104);

struct SingleCommand {
    std::uint64_t header;
    std::uint32_t value, reserved;
};
struct StencilReferencesCommand {
    std::uint64_t header;
    std::uint32_t front, back;
};
struct TripleCommand {
    std::uint64_t header;
    std::uint32_t first, second, third, reserved;
};
struct RootAddressCommand {
    std::uint64_t header;
    std::uint32_t index, reserved;
    std::uint64_t address;
};
constexpr std::uint64_t gdeflateControlBytes(std::uint64_t streams){return 4+8*streams;}
constexpr std::uint64_t gdeflateScratchBytes(std::uint64_t streams){return gdeflateControlBytes(streams)+4*streams;}
struct GDeflateCommand {
    std::uint64_t header,pipeline,input,inputBytes,output,outputBytes,control,controlBytes,streams;
};
struct ObjectCommand {
    std::uint64_t header;
    ObjectId object;
};
struct DrawCommand {
    std::uint64_t header;
    D3D12_DRAW_ARGUMENTS draw;
};
struct DrawIndexedCommand {
    std::uint64_t header;
    D3D12_DRAW_INDEXED_ARGUMENTS draw;
};
struct IndexBufferCommand {
    std::uint64_t header;
    D3D12_INDEX_BUFFER_VIEW view;
    std::uint32_t present, contentVersion;
};
struct VertexBuffersCommand {
    std::uint64_t header;
    std::uint32_t first, count, present, reserved;
    // count D3D12_VERTEX_BUFFER_VIEW entries follow, if present.
};
struct RasterCountCommand {
    std::uint64_t header;
    std::uint32_t count, reserved;
};
constexpr std::size_t RasterDataOffset = offsetof(RasterCountCommand, reserved);
struct BlendFactorCommand {
    std::uint64_t header;
    float factor[4];
};
enum RenderDepthAccess : std::uint32_t {
    RenderDepth = 1, RenderStencil = 2, RenderReadOnlyDepth = 4, RenderReadOnlyStencil = 8
};
struct RenderTargetsCommand {
    std::uint64_t header;
    ObjectId depth;
    std::uint32_t hasDepth, count, depthAccess, present;
    // Resolved attachment identities follow, one per render target.
};
struct ClearColorCommand {
    std::uint64_t header;
    ObjectId view;
    float color[4];
    std::uint32_t count, reserved;
    // Rectangles start at byte 36.
};
struct ClearDepthCommand {
    std::uint64_t header;
    ObjectId view;
    std::uint32_t flags;
    float depth;
    std::uint32_t stencil, count;
    // Rectangles start at byte 32.
};
constexpr std::uint32_t ClearUAVFeedbackDiscard=1;
struct ClearUAVCommand {
    std::uint64_t header, gpuDescriptor;
    ObjectId resource;
    std::uint64_t descriptor[3];
    std::uint32_t values[4], count, reserved;
    // D3D12_RECT entries follow.
};
static_assert(sizeof(ClearUAVCommand) == 72);
static_assert(sizeof(IndexBufferCommand) == 32);
static_assert(sizeof(VertexBuffersCommand) == 24);
static_assert(sizeof(RasterCountCommand) == 16);
static_assert(sizeof(BlendFactorCommand) == 24);
static_assert(sizeof(RenderTargetsCommand) == 32);
static_assert(sizeof(ClearColorCommand) == 40);
static_assert(sizeof(ClearDepthCommand) == 32);
struct CopyBufferCommand {
    std::uint64_t header;
    ObjectId destination;
    std::uint64_t destinationOffset;
    ObjectId source;
    std::uint64_t sourceOffset, byteCount;
};
struct CopyResourceCommand {
    std::uint64_t header;
    ObjectId destination, source;
    std::uint32_t destinationFormat, sourceFormat;
};
static_assert(sizeof(CopyResourceCommand) == 32);
struct CopyTilesCommand {
    std::uint64_t header;
    ObjectId resource, buffer;
    std::uint64_t bufferOffset;
    TileCoordinateWire start;
    TileRegionWire size;
    std::uint32_t flags, format, reserved;
};
static_assert(sizeof(CopyTilesCommand) == 80);
struct IndirectArgument {
    std::uint32_t type, index, offset, count;
};
struct ExecuteIndirectCommand {
    std::uint64_t header;
    ObjectId root;
    ObjectId arguments;
    std::uint64_t argumentOffset;
    ObjectId countBuffer;
    std::uint64_t countOffset;
    std::uint32_t maxCount, stride, argumentCount, reserved;
    // IndirectArgument array.
};
static_assert(sizeof(IndirectArgument) == 16);
static_assert(sizeof(ExecuteIndirectCommand) == 64);
constexpr bool validIndirectExtent(std::uint32_t count,std::uint32_t stride,std::uint32_t payload,std::uint64_t available) noexcept
{
    return count&&payload&&payload<=stride&&
        std::uint64_t(count-1)*stride+payload<=available;
}
struct DrawAutoCommand {
    std::uint64_t header;
    ObjectId buffer,counter;
    std::uint32_t offset,stride;
};
static_assert(sizeof(DrawAutoCommand)==32);
struct GenerateMipsCommand {
    std::uint64_t header;
    ViewDescription view;
};
static_assert(sizeof(GenerateMipsCommand)==96);
struct PredicationCommand {
    std::uint64_t header;
    ObjectId resource;
    std::uint64_t offset;
    std::uint32_t operation, reserved;
};
static_assert(sizeof(PredicationCommand) == 32);
struct QueryCommand {
    std::uint64_t header;
    ObjectId heap;
    std::uint32_t type, index;
};
struct ResolveQueryCommand {
    std::uint64_t header;
    ObjectId heap;
    std::uint32_t type, first, count, reserved;
    ObjectId destination;
    std::uint64_t offset;
};
static_assert(sizeof(QueryCommand) == 24);
static_assert(sizeof(ResolveQueryCommand) == 48);
struct ResolveTextureCommand {
    std::uint64_t header;
    ObjectId destination;
    std::uint32_t destinationSubresource, reserved;
    ObjectId source;
    std::uint32_t sourceSubresource, format;
};
struct ResolveRegionCommand {
    std::uint64_t header;
    ObjectId destination;
    std::uint32_t destinationSubresource, x, y, reserved;
    ObjectId source;
    std::uint32_t sourceSubresource;
    std::int32_t rect[4];
    std::uint32_t hasRect, format, mode;
};
static_assert(sizeof(ResolveTextureCommand) == 40);
static_assert(sizeof(ResolveRegionCommand) == 72);
constexpr std::uint32_t PackedDepthStencilCopyLayout = 0x80000002u;
struct TextureCopyLocation {
    ObjectId resource;
    std::uint64_t offset;
    std::uint32_t layout, format, width, height, depth, rowPitch, slicePitch;
    std::uint32_t physicalWidth, physicalHeight, physicalDepth;
};
struct CopyTextureCommand {
    std::uint64_t header;
    TextureCopyLocation destination, source;
    std::uint32_t x, y, z, hasBox;
    D3D12_BOX box;
};
static_assert(sizeof(TextureCopyLocation) == 56);
static_assert(sizeof(CopyTextureCommand) == 160);
struct ColorBlitCommand {
    std::uint64_t header;
    ObjectId destination, source;
    std::uint32_t destinationSubresource, sourceSubresource;
    D3D12_BOX destinationBox, sourceBox;
};
static_assert(sizeof(ColorBlitCommand) == 80);
inline bool validColorBlitRegion(const TextureDescription &description, UINT subresource, const D3D12_BOX &box)
{
    if(description.dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||description.sampleCount!=1||
        !description.mipLevels||subresource>=UINT(description.mipLevels)*description.depthOrArraySize||
        planarVideoPlanes(description.format)!=1||box.front||box.back!=1||
        box.left>=box.right||box.top>=box.bottom)return false;
    const auto mip=std::min<UINT>(subresource%description.mipLevels,31);
    return box.right<=std::max<UINT64>(1,description.width>>mip)&&
        box.bottom<=std::max<UINT>(1,description.height>>mip);
}
// The guest projects legacy/enhanced DDI barriers into value-only scope
// records. All resource references are the new remote object IDs.
enum class BarrierKind : std::uint32_t { Transition, UAV, Ranged, Enhanced };
enum BarrierCacheOperation : std::uint32_t { BarrierCacheAcquire=1u, BarrierCacheRelease=2u, BarrierCacheAtomic=4u };
struct BarrierCommand {
    std::uint64_t header;
    ObjectId resource;
    std::uint32_t kind, flags, beforeAccess, afterAccess;
    std::uint32_t beforeSync, afterSync, subresource, cacheOperation;
};
static_assert(sizeof(BarrierCommand) == 48);
struct DepthBoundsCommand {
    std::uint64_t header;
    FLOAT minimum, maximum;
};
struct DepthBiasCommand {
    std::uint64_t header;
    FLOAT bias,clamp,slope;
    std::uint32_t reserved;
};
static_assert(sizeof(DepthBiasCommand)==24);
struct SamplePositionsCommand {
    std::uint64_t header;
    std::uint32_t samplesPerPixel,pixels;
    // 2 signed bytes per sample, followed by alignment padding.
};
static_assert(sizeof(SamplePositionsCommand)==16);
struct ImmediateWriteCommand {
    std::uint64_t header;
    std::uint32_t count, maximumMode;
};
struct ImmediateWriteEntry {
    std::uint64_t address;
    std::uint32_t value, mode;
};
struct WorkGraphSetProgramCommand {
    std::uint64_t header;
    WorkGraphProgramIdentifierWire identifier;
    std::uint64_t backingAddress,backingBytes,localAddress,localBytes,localStride;
    std::uint32_t flags,reserved;
};
struct WorkGraphDispatchCommand {
    std::uint64_t header,gpuAddress;
    std::uint32_t mode,inputCount;
};
struct WorkGraphCpuInputWire {
    std::uint32_t entryIndex,recordCount;
    std::uint64_t stride,bytes;
};
static_assert(sizeof(WorkGraphSetProgramCommand)==88&&sizeof(WorkGraphDispatchCommand)==24&&sizeof(WorkGraphCpuInputWire)==24);
struct RaytracingPostbuildWire {
    std::uint64_t destination;
    std::uint32_t type,reserved;
};
struct RaytracingBuildCommand {
    std::uint64_t header,destination,source,scratch,instances;
    RaytracingInputsWire inputs;
    std::uint32_t layout,postbuildCount;
};
struct RaytracingEmitCommand {
    std::uint64_t header,destination;
    std::uint32_t type,count;
};
struct RaytracingCopyCommand {
    std::uint64_t header,destination,source;
    std::uint32_t mode,reserved;
};
struct RaytracingShaderTableWire {
    std::uint64_t address,bytes,stride;
};
struct RaytracingDispatchCommand {
    std::uint64_t header,rayGeneration,rayGenerationBytes;
    RaytracingShaderTableWire miss,hit,callable;
    std::uint32_t width,height,depth,reserved;
};
static_assert(sizeof(RaytracingDispatchCommand)==112);
static_assert(sizeof(RaytracingPostbuildWire)==16);
static_assert(sizeof(RaytracingBuildCommand)==64);
static_assert(sizeof(RaytracingEmitCommand)==24);
static_assert(sizeof(RaytracingCopyCommand)==32);
struct StreamOutputTargetsCommand {
    std::uint64_t header;
    std::uint32_t first,count,present,reserved;
};
struct StreamOutputView {
    std::uint64_t address,length,counterAddress;
};
static_assert(sizeof(StreamOutputTargetsCommand)==24);
static_assert(sizeof(StreamOutputView)==24);
static_assert(sizeof(ImmediateWriteCommand) == 16);
static_assert(sizeof(ImmediateWriteEntry) == 16);

static_assert(sizeof(SingleCommand) == 16);
static_assert(sizeof(StencilReferencesCommand) == 16);
static_assert(sizeof(TripleCommand) == 24);
static_assert(sizeof(RootAddressCommand) == 24);
static_assert(sizeof(ObjectCommand) == 16);
static_assert(sizeof(DrawCommand) == 24);
static_assert(sizeof(DrawIndexedCommand) == 32);
static_assert(sizeof(CopyBufferCommand) == 48);
static_assert(sizeof(DepthBoundsCommand) == 16);

class CommandStream {
public:
    struct Chunk {
        std::unique_ptr<std::uint64_t[]> words;
        std::size_t used = 0;
        std::size_t capacity = 0;
    };

    const std::vector<Chunk> &chunks() const noexcept { return chunks_; }
    void reset() noexcept;
    void append(const CommandStream &);

    template<class Packet>
    Packet &reserveCommand(CommandOpcode opcode, std::uint64_t extent = sizeof(Packet))
    {
        static_assert(std::is_standard_layout_v<Packet>);
        static_assert(std::is_trivially_default_constructible_v<Packet>);
        static_assert(offsetof(Packet, header) == 0);
        static_assert(std::is_same_v<decltype(Packet::header), std::uint64_t>);
        if (extent < sizeof(Packet) || extent > UINT64_C(0x00ffffffffffffff) || extent > SIZE_MAX ||
            (extent & 7))
            throw std::length_error("invalid command extent");
        auto *slot = reserveBytes(static_cast<std::size_t>(extent));
        std::memset(slot,0,static_cast<std::size_t>(extent));
        auto &packet = *::new (slot) Packet{};
        packet.header = (std::uint64_t(opcode) << 56) | extent;
        return packet;
    }

    void IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY);
    void IASetVertexBuffers(UINT first, UINT count, const void *views);
    void SetRasterState(CommandOpcode, UINT count, const void *values);
    void OMSetStencilRef(UINT);
    void OMSetStencilRefs(UINT front,UINT back);
    void SetViewInstanceMask(UINT);
    void Dispatch(UINT, UINT, UINT);
    void DispatchMesh(UINT, UINT, UINT);
    void SetComputeRoot32BitConstant(UINT, UINT, UINT);
    void SetGraphicsRoot32BitConstant(UINT, UINT, UINT);
    void SetComputeRootConstantBufferView(UINT, D3D12_GPU_VIRTUAL_ADDRESS);
    void SetComputeRootDescriptorTable(UINT, std::uint64_t);
    void SetComputeRootShaderResourceView(UINT, D3D12_GPU_VIRTUAL_ADDRESS);
    void SetComputeRootUnorderedAccessView(UINT, D3D12_GPU_VIRTUAL_ADDRESS);
    void SetGraphicsRootConstantBufferView(UINT, D3D12_GPU_VIRTUAL_ADDRESS);
    void SetGraphicsRootDescriptorTable(UINT, std::uint64_t);
    void SetGraphicsRootShaderResourceView(UINT, D3D12_GPU_VIRTUAL_ADDRESS);
    void SetGraphicsRootUnorderedAccessView(UINT, D3D12_GPU_VIRTUAL_ADDRESS);
    void ClearRenderTargetView(ObjectId, const FLOAT *, UINT, const D3D12_RECT *);
    void ClearDepthStencilView(ObjectId, UINT, FLOAT, UINT8, UINT, const D3D12_RECT *);
    void ClearUnorderedAccessView(CommandOpcode, UINT64, ObjectId, const std::uint64_t *, const void *,
        UINT, const D3D12_RECT *);
    void ClearState(ObjectId);
    void SetComputeRootSignature(ObjectId);
    void SetGraphicsRootSignature(ObjectId);
    ObjectCommand &SetPipelineState(ObjectId);
    void SetPipelineState1(ObjectId);
    void DispatchRays(const RaytracingDispatchCommand &);
    void GDeflate(const GDeflateCommand &);
    void SetDescriptorHeaps(UINT count, const ObjectId *heaps);
    void ClearRootArguments();
    void OMSetDepthBounds(FLOAT minimum, FLOAT maximum);
    void RSSetDepthBias(FLOAT bias,FLOAT clamp,FLOAT slope);
    void IASetIndexStripCut(UINT cut);
    void DrawInstanced(UINT, UINT, UINT, UINT);
    void DrawIndexedInstanced(UINT, UINT, UINT, INT, UINT);
    void CopyBufferRegion(ObjectId, UINT64, ObjectId, UINT64, UINT64, bool atomic=false);
    void ResolveSubresource(ObjectId destination, UINT destinationSubresource, ObjectId source, UINT sourceSubresource, DXGI_FORMAT format);
    void CopyResource(ObjectId, ObjectId, std::uint32_t, std::uint32_t);
    void CopyTiles(ObjectId, ObjectId, UINT64, const TileCoordinateWire &, const TileRegionWire &, UINT, UINT);
    void BlitColor(ObjectId destination, UINT destinationSubresource, const D3D12_BOX &destinationBox,
        ObjectId source, UINT sourceSubresource, const D3D12_BOX &sourceBox);
    void ResourceBarrier(const BarrierCommand &);

private:
    void *reserveBytes(std::size_t);
    std::vector<Chunk> chunks_;
};

} // namespace asb
