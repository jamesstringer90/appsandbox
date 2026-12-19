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
#include <unordered_map>
#include <vector>

#define ASB_D3D12_VALID_COMPUTE_GRID(x,y,z,limit) \
    ((y)<=(limit)&&(z)<=(limit)&&((x)<=(limit)||((y)==1&&(z)==1)))

namespace asb {

inline DXGI_FORMAT textureBitStorageFormat(DXGI_FORMAT format, std::uint32_t flags=0, bool castable=true)
{
    if((flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)&&
        (format==DXGI_FORMAT_R16_UINT||format==DXGI_FORMAT_R16_SINT))
        return DXGI_FORMAT_R16_TYPELESS;
    return castable&&format==DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM?DXGI_FORMAT_R32_UINT:format;
}

inline bool planarTextureDescription(const TextureDescription &source,std::uint32_t plane,TextureDescription &out)
{
    if(planarVideoPlanes(source.format)!=2||plane>1||source.dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||
        !source.width||!source.height||!source.depthOrArraySize||
        (source.format==DXGI_FORMAT_NV11?(source.width&3):((source.width|source.height)&1))||
        source.mipLevels!=1||source.sampleCount!=1||source.sampleQuality||source.layout!=D3D12_TEXTURE_LAYOUT_UNKNOWN||
        (source.flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)||source.castableCount)return false;
    out=source;
    out.format=planarVideoPlaneFormat(source.format,plane);
    const auto subsample=planarVideoSubsample(source.format,plane);
    out.width>>=subsample>>4;out.height>>=subsample&15;
    out.flags|=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return true;
}

inline DXGI_FORMAT textureStorageFormat(const TextureDescription &source)
{
    return textureBitStorageFormat(static_cast<DXGI_FORMAT>(source.format),source.flags,source.castableCount!=0);
}

using ObjectId = std::uint64_t;
ObjectId allocateObjectId();
void useSecondaryObjectNamespace();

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
    bool valid() const
    {
        return streams&&streams<=UINT16_MAX&&inputBytes&&inputBytes<=UINT32_MAX&&outputBytes&&outputBytes<=UINT32_MAX&&
            !((input|output|control|inputBytes|outputBytes)&3u)&&controlBytes>=gdeflateControlBytes(streams);
    }
    std::uint32_t groupCount() const {return static_cast<std::uint32_t>((outputBytes+65535)/65536+streams-1);}
    template<class Root> static bool accepts(const Root &root)
    {
        return root.arguments.size()==1&&root.arguments[0].type==D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE&&
            !root.arguments[0].firstRange&&root.arguments[0].rangeCount==2&&root.arguments[0].offset<=root.argumentBytes&&
            sizeof(std::uint64_t)<=root.argumentBytes-root.arguments[0].offset&&root.ranges.size()==2&&
            root.ranges[0].type==D3D12_DESCRIPTOR_RANGE_TYPE_SRV&&root.ranges[0].count==1&&
            !root.ranges[0].shaderRegister&&!root.ranges[0].registerSpace&&!root.ranges[0].offset&&
            root.ranges[1].type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV&&root.ranges[1].count==3&&
            !root.ranges[1].shaderRegister&&!root.ranges[1].registerSpace&&root.ranges[1].offset==1;
    }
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
inline std::uint32_t depthStencilAccess(std::uint32_t access, std::uint32_t flags)
{
    if (!access) access = RenderDepth | RenderStencil;
    if (flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) access |= RenderReadOnlyDepth;
    if (flags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) access |= RenderReadOnlyStencil;
    return access;
}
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
bool decodeIndirect(const std::byte *cursor, std::size_t extent, ExecuteIndirectCommand &command,
                    std::vector<IndirectArgument> &arguments);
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
bool decodeResolve(CommandOpcode opcode, const std::byte *cursor, std::size_t extent, ResolveRegionCommand &command);

enum class FeedbackResolveStatus { Success, InvalidResource, InvalidRecording, Failed };
struct FeedbackResolveData {
    std::uint64_t width, height, mips, slices, bufferBytes;
};
struct FeedbackResolveRegion {
    std::uint32_t mapX, mapY, dataX, dataY, width, height, mip, slice, dataMip, dataSlice, mapWidth;
};
FeedbackResolveRegion feedbackMapRegion(const FeedbackMapLayout &map, std::uint32_t subresource);

template<class Emit>
inline FeedbackResolveStatus visitFeedbackResolveRegions(const ResolveRegionCommand &c,
    const FeedbackMapLayout &map, const FeedbackResolveData &data, Emit emit)
{
    const bool encode = c.mode == 4;
    const bool minMip = map.format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
    const auto opaqueMips = map.mapMipLevels();
    const auto opaqueSub = encode ? c.destinationSubresource : c.sourceSubresource;
    const auto dataSub = encode ? c.sourceSubresource : c.destinationSubresource;
    const bool texture = data.mips != 0;
    if (texture && (data.slices != map.slices || data.mips != opaqueMips))
        return FeedbackResolveStatus::InvalidResource;
    if (!texture && (!minMip || map.slices != 1 ||
        data.bufferBytes < std::uint64_t(map.mapWidth()) * map.mapHeight()))
        return FeedbackResolveStatus::InvalidResource;
    const bool all = opaqueSub == UINT32_MAX && dataSub == UINT32_MAX;
    const auto subresources = opaqueMips * map.slices;
    if (!all && ((dataSub != UINT32_MAX && dataSub >= subresources) ||
        (opaqueSub != UINT32_MAX && opaqueSub >= subresources) ||
        (!minMip && (dataSub == UINT32_MAX || opaqueSub == UINT32_MAX))))
        return FeedbackResolveStatus::InvalidResource;
    for (std::uint32_t i = 0; i < (all ? subresources : 1u); ++i) {
        const auto fb = all ? i : opaqueSub == UINT32_MAX ? dataSub : opaqueSub;
        const auto ds = all ? i : dataSub == UINT32_MAX ? fb : dataSub;
        auto region = feedbackMapRegion(map, fb);
        region.dataMip = ds % opaqueMips;
        region.dataSlice = ds / opaqueMips;
        const auto dataWidth = texture ? std::max<std::uint64_t>(1, data.width >> region.dataMip) : region.width;
        const auto dataHeight = texture ? std::max<std::uint64_t>(1, data.height >> region.dataMip) : region.height;
        const auto sw = encode ? dataWidth : region.width, sh = encode ? dataHeight : region.height;
        const auto dw = encode ? region.width : dataWidth, dh = encode ? region.height : dataHeight;
        std::uint32_t sx = 0, sy = 0, dx = c.x, dy = c.y;
        auto w = sw, h = sh;
        if (c.hasRect && minMip) {
            dx = dy = 0;
        } else if (c.hasRect) {
            if (c.rect[0] < 0 || c.rect[1] < 0 || c.rect[2] < c.rect[0] || c.rect[3] < c.rect[1])
                return FeedbackResolveStatus::InvalidRecording;
            sx = static_cast<std::uint32_t>(c.rect[0]);
            sy = static_cast<std::uint32_t>(c.rect[1]);
            w = static_cast<std::uint32_t>(c.rect[2] - c.rect[0]);
            h = static_cast<std::uint32_t>(c.rect[3] - c.rect[1]);
        }
        if (!texture) {
            if (encode) sx = sy = 0;
            else dx = dy = 0;
        }
        if (sx >= sw || sy >= sh || dx >= dw || dy >= dh) continue;
        w = std::min(w, std::min(sw - sx, dw - dx));
        h = std::min(h, std::min(sh - sy, dh - dy));
        if (!w || !h) continue;
        region.mapX = encode ? dx : sx;
        region.mapY = encode ? dy : sy;
        region.dataX = encode ? sx : dx;
        region.dataY = encode ? sy : dy;
        region.width = static_cast<std::uint32_t>(w);
        region.height = static_cast<std::uint32_t>(h);
        if (!emit(region)) return FeedbackResolveStatus::Failed;
    }
    return FeedbackResolveStatus::Success;
}

template<class Emit>
inline FeedbackResolveStatus visitFeedbackDiscardRegions(const ClearUAVCommand &c,
    const FeedbackMapLayout &map, Emit emit)
{
    const auto total = map.mipLevels * map.slices;
    const auto first = c.descriptor[0], count = c.descriptor[1];
    if (c.reserved != ClearUAVFeedbackDiscard || c.count || c.gpuDescriptor || c.descriptor[2] ||
        !count || first >= total || count > total - first)
        return FeedbackResolveStatus::InvalidRecording;
    const bool minMip = map.format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
    const auto begin = minMip ? first / map.mipLevels : first;
    const auto end = minMip ? (first + count - 1) / map.mipLevels + 1 : first + count;
    for (auto sub = begin; sub < end; ++sub)
        if (!emit(feedbackMapRegion(map, static_cast<std::uint32_t>(sub)))) return FeedbackResolveStatus::Failed;
    return FeedbackResolveStatus::Success;
}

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
bool validRaytracingInputs(const RaytracingInputsWire &input);
bool validGeometry(const RaytracingGeometryWire &geometry);
std::uint64_t triangleVertexBytes(const RaytracingGeometryWire &geometry);
bool stridedBytes(std::uint64_t count, std::uint64_t stride, std::uint64_t element, std::uint64_t &bytes);
bool decodeRaytracingPrebuild(const void *data, std::size_t bytes, RaytracingInputsWire &input,
                              std::vector<RaytracingGeometryWire> &geometry);
bool decodeRaytracingBuild(const std::byte *cursor, std::size_t extent, RaytracingBuildCommand &build,
                          std::vector<RaytracingGeometryWire> &geometry, std::vector<RaytracingPostbuildWire> &postbuild);
bool decodeRaytracingCopy(const std::byte *cursor, std::size_t extent, RaytracingCopyCommand &copy);
bool decodeRaytracingEmit(const std::byte *cursor, std::size_t extent, RaytracingEmitCommand &emit,
                         std::vector<std::uint64_t> &sources);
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
bool decodeImmediateWrites(const std::byte *cursor, std::size_t extent, std::vector<ImmediateWriteEntry> &entries);

static_assert(sizeof(SingleCommand) == 16);
static_assert(sizeof(StencilReferencesCommand) == 16);
static_assert(sizeof(TripleCommand) == 24);
static_assert(sizeof(RootAddressCommand) == 24);
static_assert(sizeof(ObjectCommand) == 16);
static_assert(sizeof(DrawCommand) == 24);
static_assert(sizeof(DrawIndexedCommand) == 32);
static_assert(sizeof(CopyBufferCommand) == 48);
static_assert(sizeof(DepthBoundsCommand) == 16);

struct RasterState {
    std::vector<D3D12_VIEWPORT> viewports;
    std::vector<tagRECT> scissors;
    D3D12_VERTEX_BUFFER_VIEW vertices[VertexInputSlots]{};
    D3D12_INDEX_BUFFER_VIEW index{0,0,DXGI_FORMAT_R32_UINT};
    std::uint32_t indexVersion=0;
    StreamOutputView streamOutput[4]{};
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    float blend[4]{1, 1, 1, 1};
    float minimumDepth=0.0f,maximumDepth=1.0f;
    std::uint32_t sampleCount=0, samplePixels=0;
    std::int8_t samplePositions[32]{};
    std::uint32_t frontStencil=0,backStencil=0;
    float depthBias=0,biasClamp=0,slopeBias=0;
    std::uint32_t stripCut=0;
    std::uint32_t viewMask=0;

    std::uint32_t boundStreamOutputMask() const
    {
        std::uint32_t mask = 0;
        for (unsigned i = 0; i < 4; ++i)
            if (streamOutput[i].address && streamOutput[i].length) mask |= 1u << i;
        return mask;
    }

    bool apply(CommandOpcode opcode, const std::byte *cursor, std::size_t extent);
};

struct RecordingRange {
    std::shared_ptr<const std::vector<std::byte>> bytes;
    bool beginList = false;
    std::size_t offset = 0, length = SIZE_MAX;
};

struct CommandRecording {
    std::vector<std::shared_ptr<const std::vector<std::byte>>> ranges;
    std::vector<std::byte> partial;
    std::size_t partialExtent = 0;
    bool closed = false;
    bool append(std::vector<std::byte> payload, std::uint64_t extent = 0, std::uint64_t offset = 0);
};

using CommandRecordings = std::unordered_map<ObjectId, CommandRecording>;

bool updateRecording(CommandRecordings &recordings, ObjectId device, const DeviceRequest &request,
                     std::vector<std::byte> payload, DeviceReply &reply);
bool expandRecordings(const CommandRecordings &recordings, const DeviceRequest &request,
                      std::vector<std::byte> payload, std::vector<RecordingRange> &ranges);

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
    bool hasWork() const noexcept;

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
