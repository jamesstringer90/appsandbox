/* Private UMD/host protocol. Fixed-width values, never native pointers or COM
 * vtables. The ARM64 guest and x86_64 macOS worker share this layout. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "gpu-rpc.h"
#include "standard-surface.h"

#define ASB_D3D_MAGIC UINT64_C(0x32445052425341)
#define ASB_D3D_VERSION 2u
#define ASB_D3D_REQUEST 0x1000u
#define ASB_D3D_REPLY 0x2000u
#define ASB_D3D_INPUT 0x10000u
#define ASB_D3D_OUTPUT 0x500000u
#define ASB_D3D_DATA_CAP 0x400000u
/* Resource size is independent of the bounded per-message transfer window. */
#define ASB_D3D_BUFFER_MAX_BITS 28u
#define ASB_D3D_BUFFER_MAX_BYTES (UINT64_C(1) << ASB_D3D_BUFFER_MAX_BITS)
/* DDI WRITE_BACK memory supports CPU/GPU access in both directions on UMA. */
#define ASB_D3D_BUFFER_CPU_READ_WRITE 4u
#define ASB_D3D_SHARED_BUFFER_ALIGNED 1u
#define ASB_D3D_SHARED_BUFFER_ALIGNMENT_ANCHOR 2u
#define ASB_D3D_SHARED_BUFFER_EXTERNAL_HEAP 3u
#define ASB_D3D_FEATURE_COMMAND_BATCH 1u
#define ASB_D3D_FEATURE_SHARED_BUFFERS 2u
#define ASB_D3D_FEATURE_NOTIFICATIONS 4u
#define ASB_D3D_FEATURE_EXPLICIT_UAV_BARRIERS 8u
#define ASB_D3D_FEATURE_QUEUE_PROGRESS 16u
#define ASB_D3D_FEATURE_ASYNC_SUBMIT 32u
#define ASB_D3D_FEATURE_SURFACE_ADMISSION 64u
#define ASB_D3D_FEATURE_RESOURCE_COPY 128u
/* Fresh native committed resources/heaps already own one residency reference. */
#define ASB_D3D_FEATURE_CREATION_RESIDENCY 256u
/* OPEN_SHARED_BUFFER args[2:3] select an aligned range of the allocation.
 * Zero/zero retains the original full-buffer ABI. */
#define ASB_D3D_FEATURE_SHARED_BUFFER_SLICES 512u
#define ASB_D3D_FEATURE_BUFFER_IMPORT_BATCH 1024u
#define ASB_D3D_FEATURE_COMPACT_DRAW 2048u
#define ASB_D3D_FEATURE_BINDING_POOL_CONTROL 4096u
#define ASB_D3D_FEATURE_DESCRIPTOR_CACHE_CONTROL 8192u
#define ASB_D3D_FEATURE_BINDING_VIEW_CONTROL 16384u
#define ASB_D3D_FEATURE_ADAPTER_CAPS_QUERY 32768u
#define ASB_D3D_FEATURE_DESCRIPTOR_LEASE_CONTROL 65536u
#define ASB_D3D_FEATURE_NATIVE_DISPATCH_CONTROL 131072u
#define ASB_D3D_FEATURE_REFERENCE_STAMPS_CONTROL 262144u
#define ASB_D3D_FEATURE_RESOURCE_TRANSITIONS 524288u
#define ASB_D3D_FEATURE_ORDERED_METADATA 4194304u
#define ASB_D3D_FEATURE_UAV_CLEAR_SNAPSHOT 8388608u
#define ASB_D3D_FEATURE_EXECUTE_INDIRECT 16777216u
#define ASB_D3D_FEATURE_PLACED_RESOURCES 67108864u
#define ASB_D3D_FEATURE_ADAPTER_CAPS 134217728u
#define ASB_D3D_FEATURE_RESIDENCY_TRANSFER 268435456u
#define ASB_D3D_FEATURE_TEXTURE_DIMENSIONS 536870912u
#define ASB_D3D_FEATURE_TYPED_UAV_LOADS 1073741824u
#define ASB_D3D_FEATURE_MULTISAMPLE 2147483648u
static_assert(((ASB_D3D_FEATURE_ADAPTER_CAPS_QUERY | ASB_D3D_FEATURE_ORDERED_METADATA |
                ASB_D3D_FEATURE_UAV_CLEAR_SNAPSHOT |
                ASB_D3D_FEATURE_EXECUTE_INDIRECT | ASB_D3D_FEATURE_PLACED_RESOURCES |
                ASB_D3D_FEATURE_ADAPTER_CAPS | ASB_D3D_FEATURE_RESIDENCY_TRANSFER |
                ASB_D3D_FEATURE_TEXTURE_DIMENSIONS | ASB_D3D_FEATURE_TYPED_UAV_LOADS |
                ASB_D3D_FEATURE_MULTISAMPLE) &
               (ASB_GPU_RPC_FEATURE | ASB_GPU_CONTROL_FEATURE_MEMORY_INFO |
                ASB_GPU_CONTROL_FEATURE_BLIT)) == 0,
              "D3D capabilities must not overlap transport capabilities");
enum AsbD3DTransferAction {
    ASB_D3D_TRANSFER_APPEND = 1,
    ASB_D3D_TRANSFER_COMMIT,
    ASB_D3D_TRANSFER_CANCEL
};
enum AsbD3DResidencyTransfer {
    ASB_D3D_RESIDENCY_APPEND = ASB_D3D_TRANSFER_APPEND,
    ASB_D3D_RESIDENCY_COMMIT = ASB_D3D_TRANSFER_COMMIT,
    ASB_D3D_RESIDENCY_CANCEL = ASB_D3D_TRANSFER_CANCEL
};
#define ASB_D3D_IMPLEMENTED_WRITE_BUFFER_IMMEDIATE 1u
#define ASB_D3D_IMPLEMENTED_SMALL_MSAA 2u
#define ASB_D3D_IMPLEMENTED_PIPELINE_LIBRARY 4u
#define ASB_D3D_IMPLEMENTED_QUERY_EXECUTION 8u
#define ASB_D3D_IMPLEMENTED_UNBOUNDED_DESCRIPTORS 16u
#define ASB_D3D_IMPLEMENTED_APPLICATION_STATES 32u
#define ASB_D3D_IMPLEMENTED_FUSED_SCOPE_CLOSE 64u
#define ASB_D3D_IMPLEMENTED_MIXED_HEAPS 128u
#define ASB_D3D_IMPLEMENTED_EXTENDED_STATIC_SAMPLERS 256u
#define ASB_D3D_IMPLEMENTED_RESOURCE_BINDING_TIER_2 512u
#define ASB_D3D_IMPLEMENTED_BLOCK_COMPRESSED_TEXTURES 1024u
#define ASB_D3D_IMPLEMENTED_BLOCK_COMPRESSED_REINTERPRETATION 2048u
#define ASB_D3D_IMPLEMENTED_BGRX_PRIMARY 4096u
#define ASB_D3D_IMPLEMENTED_CUBE_SRVS 8192u
#define ASB_D3D_IMPLEMENTED_RESOURCE_BINDING_TIER_3 16384u
#define ASB_D3D_IMPLEMENTED_RG_SHARED 32768u
#define ASB_D3D_IMPLEMENTED_TIMESTAMP_QUERIES 65536u
#define ASB_D3D_IMPLEMENTED_OPTIONAL_ROOT_TABLES 131072u
#define ASB_D3D_IMPLEMENTED_PROGRAMMABLE_SAMPLE_POSITIONS 262144u
#define ASB_D3D_IMPLEMENTED_SMALL_TEXTURE_PLACEMENT 524288u
#define ASB_D3D_IMPLEMENTED_STREAM_OUTPUT 1048576u
#define ASB_D3D_IMPLEMENTED_ALIGNED_WRITEBACK_VA 2097152u
#define ASB_D3D_IMPLEMENTED_STAGE_ROUTING 4194304u
#define ASB_D3D_IMPLEMENTED_ALIGNMENT_ANCHOR 8388608u
#define ASB_D3D_IMPLEMENTED_CPU_TEXTURES 16777216u
#define ASB_D3D_IMPLEMENTED_GPU_PREDICATION 33554432u
#define ASB_D3D_IMPLEMENTED_VIEW_INSTANCING 67108864u
#define ASB_D3D_IMPLEMENTED_ENHANCED_BARRIERS 134217728u
#define ASB_D3D_IMPLEMENTED_ALPHA_BLEND_FACTORS 268435456u
#define ASB_D3D_IMPLEMENTED_FORMAT_LIST_CASTING 536870912u
#define ASB_D3D_IMPLEMENTED_INDEPENDENT_STENCIL 1073741824u
#define ASB_D3D_IMPLEMENTED_GDEFLATE 2147483648u
#define ASB_D3D_OPERATION_EXTENSIONS 0x80000000u
#define ASB_D3D_EXT_PLANAR_TEXTURES 1u
#define ASB_D3D_EXT_CPU_TEXTURE_SHAPES 2u
#define ASB_D3D_EXT_SHARED_TEXTURE_VIEWS 4u
#define ASB_D3D_EXT_FP32_DENORM_PRESERVE 8u
#define ASB_D3D_EXT_SHADER_MODEL_64 16u
#define ASB_D3D_EXT_SHADER_MODEL_65 32u
#define ASB_D3D_EXT_MESH_SHADER 64u
#define ASB_D3D_EXT_TILED_RESOURCES 128u
#define ASB_D3D_GRAPHICS_PIPELINE_MESH 1u
#define ASB_D3D_ROOT_MESH_FLAGS 0x300u
#define ASB_D3D_INDIRECT_DISPATCH_MESH 10u
#define ASB_D3D_TEXTURE_LAYOUT_PHYSICAL 1u
#define ASB_D3D_IMPORT_MAX_VIEWS 16u
#define ASB_D3D_ADAPTER_CAPS_VERSION 1u
static constexpr uint32_t asb_d3d_logic_formats[] = {3, 7, 12, 17, 25, 30, 36, 42, 50, 57, 62};
static constexpr uint32_t asb_d3d_logic_format_mask =
    (1u << (sizeof(asb_d3d_logic_formats) / sizeof(asb_d3d_logic_formats[0]))) - 1;
static constexpr uint32_t asb_d3d_typed_uav_formats[] = {
    41, 42, 43, 2, 3, 4, 10, 12, 14, 28, 30, 32, 54, 57, 59, 61, 62, 64};
static constexpr uint32_t asb_d3d_typed_uav_format_mask =
    (1u << (sizeof(asb_d3d_typed_uav_formats) / sizeof(asb_d3d_typed_uav_formats[0]))) - 1;
struct AsbD3DFeatureSupport {
    uint32_t feature, status, dataBytes, reserved;
    uint32_t data[16];
};
struct AsbD3DAdapterCaps {
    uint32_t version, count, shaderModel, rootSignatureVersion;
    uint32_t maxFeatureLevel, logicOpFormats, typedUavFormats, implementedOperations;
    AsbD3DFeatureSupport features[32];
};
static_assert(sizeof(AsbD3DFeatureSupport) == 80 && sizeof(AsbD3DAdapterCaps) == 2592,
              "adapter capability wire layout");
static inline bool asb_d3d_has_extension(const AsbD3DAdapterCaps &caps, uint32_t extension)
{
    if (caps.version != ASB_D3D_ADAPTER_CAPS_VERSION ||
        caps.count > sizeof(caps.features) / sizeof(caps.features[0]))
        return false;
    for (uint32_t i = 0; i < caps.count; ++i) {
        const auto &entry = caps.features[i];
        if (entry.feature == ASB_D3D_OPERATION_EXTENSIONS)
            return !entry.status && entry.dataBytes == sizeof(uint32_t) &&
                   !entry.reserved && (entry.data[0] & extension) == extension;
    }
    return false;
}
struct AsbD3DBufferRange {
    uint64_t offset, bytes;
};
struct AsbD3DBufferView {
    uint64_t object, gpu;
};
struct AsbD3DWriteBufferImmediate {
    uint64_t object, offset;
    uint32_t value, mode;
};
static_assert(sizeof(AsbD3DWriteBufferImmediate) == 24, "immediate write wire layout");
static_assert(sizeof(AsbD3DBufferRange) == 16 && sizeof(AsbD3DBufferView) == 16,
              "buffer view wire layout");
/* CREATE_DEVICE args[1]: guest forwards its UAV dependencies explicitly. */
#define ASB_D3D_CLIENT_EXPLICIT_UAV_BARRIERS 1u
#define ASB_D3D_CLIENT_ASYNC_SUBMIT 2u
#define ASB_D3D_CLIENT_DISABLE_BINDING_POOL 4u
#define ASB_D3D_CLIENT_DISABLE_DESCRIPTOR_LRU 8u
#define ASB_D3D_CLIENT_DISABLE_BINDING_VIEWS 16u
#define ASB_D3D_CLIENT_DISABLE_DESCRIPTOR_LEASE_CACHE 64u
#define ASB_D3D_CLIENT_DISABLE_NATIVE_DISPATCH 128u
#define ASB_D3D_CLIENT_DISABLE_REFERENCE_STAMPS 256u
#define ASB_D3D_CLIENT_BLOCK_COMPRESSED_TEXTURES 512u
#define ASB_D3D_CLIENT_PLANAR_TEXTURES 1024u
#define ASB_D3D_CLIENT_CPU_TEXTURE_SHAPES 2048u
#define ASB_D3D_CLIENT_SHARED_TEXTURE_VIEWS 4096u

enum AsbD3DOp {
    ASB_D3D_CREATE_DEVICE = 1,
    ASB_D3D_RELEASE,
    ASB_D3D_CREATE_BUFFER,
    ASB_D3D_WRITE_BUFFER,
    ASB_D3D_READ_BUFFER,
    ASB_D3D_CREATE_QUEUE,
    ASB_D3D_COPY_BUFFER,
    ASB_D3D_RELEASE_CLIENT,
    ASB_D3D_CREATE_ROOT,
    ASB_D3D_CREATE_COMPUTE_PIPELINE,
    ASB_D3D_DISPATCH,
    ASB_D3D_CREATE_GRAPHICS_PIPELINE,
    ASB_D3D_MAKE_RESIDENT,
    ASB_D3D_EVICT,
    ASB_D3D_CREATE_DESCRIPTOR_HEAP,
    ASB_D3D_WRITE_DESCRIPTOR,
    ASB_D3D_COPY_DESCRIPTORS,
    ASB_D3D_CLEAR_UAV,
    ASB_D3D_QUERY_TEXTURE,
    ASB_D3D_CREATE_TEXTURE,
    ASB_D3D_COPY_TEXTURE,
    ASB_D3D_CLEAR_RTV,
    ASB_D3D_DRAW,
    ASB_D3D_QUERY_FORMAT,
    ASB_D3D_CREATE_ROOT_EX,
    ASB_D3D_DISPATCH_EX,
    ASB_D3D_DRAW_EX,
    ASB_D3D_CLEAR_DSV,
    ASB_D3D_DRAW_DEPTH_EX,
    ASB_D3D_OPEN_PRIMARY_SURFACE,
    ASB_D3D_DISCARD_RESOURCE,
    ASB_D3D_QUERY_FORMATS,
    ASB_D3D_EXECUTE_BATCH,
    ASB_D3D_OPEN_SHARED_BUFFER,
    ASB_D3D_UAV_BARRIER,
    ASB_D3D_COPY_RESOURCE,
    // 36 is reserved for resource copies, including older workers that do
    // not advertise them. These operations require BUFFER_IMPORT_BATCH.
    ASB_D3D_OPEN_SHARED_BUFFER_VIEWS = 37,
    ASB_D3D_RELEASE_BUFFER_VIEWS = 38,
    ASB_D3D_DRAW_COMPACT = 39,
    ASB_D3D_RESOURCE_TRANSITION = 40,
    ASB_D3D_CREATE_COMMAND_SIGNATURE = 41,
    ASB_D3D_EXECUTE_INDIRECT = 42,
    ASB_D3D_CREATE_PLACED_TEXTURE = 43,
    ASB_D3D_ALIASING_BARRIER = 44,
    ASB_D3D_CREATE_PLACED_BUFFER = 45,
    ASB_D3D_WRITE_BUFFER_IMMEDIATE = 46,
    ASB_D3D_QUERY_MULTISAMPLE = 47,
    ASB_D3D_RESOLVE_SUBRESOURCE = 48,
    ASB_D3D_CREATE_PIPELINE_LIBRARY = 49,
    ASB_D3D_STORE_PIPELINE_LIBRARY = 50,
    ASB_D3D_QUERY_PIPELINE_LIBRARY_SIZE = 51,
    ASB_D3D_SERIALIZE_PIPELINE_LIBRARY = 52,
    ASB_D3D_READ_PIPELINE_LIBRARY = 53,
    ASB_D3D_CREATE_QUERY_HEAP = 54,
    ASB_D3D_BEGIN_QUERY = 55,
    ASB_D3D_END_QUERY = 56,
    ASB_D3D_RESOLVE_QUERY_DATA = 57,
    ASB_D3D_COMMAND_LIST_SCOPE = 58,
    ASB_D3D_QUERY_ADAPTER_CAPS = 59,
    ASB_D3D_SET_SAMPLE_POSITIONS = 60,
    ASB_D3D_OPEN_SHARED_TEXTURE = 61,
    ASB_D3D_SET_PREDICATION = 62,
    ASB_D3D_ENHANCED_BARRIER = 63,
    ASB_D3D_GDEFLATE = 64,
    ASB_D3D_CREATE_RESERVED_RESOURCE = 65,
    ASB_D3D_UPDATE_TILE_MAPPINGS = 66,
    ASB_D3D_COPY_TILE_MAPPINGS = 67,
    ASB_D3D_COPY_TILES = 68,
    ASB_D3D_OPERATION_COUNT = 69,
};

struct AsbD3DTileCoordinate {
    uint32_t x, y, z, subresource;
};
struct AsbD3DTileRegion {
    AsbD3DTileCoordinate start;
    uint32_t count, box, width, height, depth, reserved;
};
struct AsbD3DTileRange {
    uint32_t flags, offset, count, reserved;
};
struct AsbD3DTileMappings {
    uint64_t resource, heap;
    uint32_t regions, ranges, flags, reserved;
};
struct AsbD3DTileMappingCopy {
    uint64_t destination, source;
    AsbD3DTileRegion region;
    AsbD3DTileCoordinate sourceStart;
    uint32_t flags, reserved;
};
struct AsbD3DTileCopy {
    uint64_t resource, buffer, bufferOffset;
    AsbD3DTileRegion region;
    uint32_t flags, reserved;
};
static_assert(sizeof(AsbD3DTileCoordinate) == 16 && sizeof(AsbD3DTileRegion) == 40 &&
              sizeof(AsbD3DTileRange) == 16 && sizeof(AsbD3DTileMappings) == 32 &&
              sizeof(AsbD3DTileMappingCopy) == 80 && sizeof(AsbD3DTileCopy) == 72,
              "tiled resource wire layouts");

// Meta-command resource identities and separately validated subranges. No GPU
// virtual addresses cross the worker boundary.
struct AsbD3DGDeflateRange {
    uint64_t object, offset, bytes;
};
struct AsbD3DGDeflate {
    AsbD3DGDeflateRange input, output, control;
    uint32_t streams, reserved;
};
static_assert(sizeof(AsbD3DGDeflate) == 80, "GDeflate wire layout");
static constexpr uint32_t asbGDeflateMaxStreams = 256;
struct AsbD3DPredicate {
    uint64_t resource, offset;
    uint32_t operation, reserved;
};
static_assert(sizeof(AsbD3DPredicate) == 24, "predication command wire layout");

struct AsbD3DQuery {
    uint64_t heap, destination, destinationOffset;
    uint32_t type, index, count, reserved;
};
static_assert(sizeof(AsbD3DQuery) == 40, "query command wire layout");

static inline uint32_t asb_d3d_query_heap_type(uint32_t type)
{
    return type <= 1 ? 0 : type == 2 ? 1 : type == 3 ? 2 : type <= 7 ? 3 : UINT32_MAX;
}

static inline uint32_t asb_d3d_query_stride(uint32_t type)
{
    return type <= 2 ? 8 : type == 3 ? 88 : type <= 7 ? 16 : 0;
}

/* Bounded concatenation of copied commands and their data. No guest pointers.
 * A batch is ordered and cannot nest or release objects. EXECUTE_BATCH args[0]
 * selects the bound native queue; args[1]=1 requests a submission receipt.
 * Only negotiated clients use that mode; other batches complete before reply.
 * Native completion independently advances the bound Windows KMT context. */
typedef struct AsbD3DBatchCommand {
    uint32_t opcode, dataBytes;
    uint64_t args[8];
} AsbD3DBatchCommand;
static_assert(sizeof(AsbD3DBatchCommand) == 72, "batch command wire size");
static inline bool asb_d3d_batch_operation(uint32_t op)
{
    switch (op) {
    case ASB_D3D_WRITE_BUFFER:
    case ASB_D3D_COPY_BUFFER:
    case ASB_D3D_WRITE_DESCRIPTOR:
    case ASB_D3D_COPY_DESCRIPTORS:
    case ASB_D3D_CLEAR_UAV:
    case ASB_D3D_COPY_TEXTURE:
    case ASB_D3D_CLEAR_RTV:
    case ASB_D3D_DRAW:
    case ASB_D3D_DISPATCH:
    case ASB_D3D_DISPATCH_EX:
    case ASB_D3D_DRAW_EX:
    case ASB_D3D_CLEAR_DSV:
    case ASB_D3D_DRAW_DEPTH_EX:
    case ASB_D3D_DISCARD_RESOURCE:
    case ASB_D3D_UAV_BARRIER:
    case ASB_D3D_COPY_RESOURCE:
    case ASB_D3D_DRAW_COMPACT:
    case ASB_D3D_RESOURCE_TRANSITION:
    case ASB_D3D_EXECUTE_INDIRECT:
    case ASB_D3D_ALIASING_BARRIER:
    case ASB_D3D_WRITE_BUFFER_IMMEDIATE:
    case ASB_D3D_RESOLVE_SUBRESOURCE:
    case ASB_D3D_BEGIN_QUERY:
    case ASB_D3D_END_QUERY:
    case ASB_D3D_RESOLVE_QUERY_DATA:
    case ASB_D3D_COMMAND_LIST_SCOPE:
    case ASB_D3D_SET_SAMPLE_POSITIONS:
    case ASB_D3D_SET_PREDICATION:
    case ASB_D3D_ENHANCED_BARRIER:
    case ASB_D3D_GDEFLATE:
    case ASB_D3D_COPY_TILES:
        return true;
    default:
        return false;
    }
}
static inline bool asb_d3d_queue_operation(uint32_t op)
{
    return op == ASB_D3D_UPDATE_TILE_MAPPINGS || op == ASB_D3D_COPY_TILE_MAPPINGS ||
           (asb_d3d_batch_operation(op) && op != ASB_D3D_WRITE_BUFFER &&
            op != ASB_D3D_WRITE_DESCRIPTOR && op != ASB_D3D_COPY_DESCRIPTORS);
}

typedef struct AsbD3DFormatSupport {
    uint32_t support1, support2;
    int32_t status;
} AsbD3DFormatSupport;
static_assert(sizeof(AsbD3DFormatSupport) == 12, "format support wire size");
typedef struct AsbD3DMultisampleSupport {
    uint32_t qualityLevels[6];
    int32_t status[6];
} AsbD3DMultisampleSupport;
static_assert(sizeof(AsbD3DMultisampleSupport) == 48, "multisample support wire size");

typedef struct AsbD3DTextureDesc {
    uint64_t width;
    uint32_t dimension, height, depthOrArray, mips, format, samples, quality, flags;
} AsbD3DTextureDesc;
static inline bool asb_d3d_planar_format(uint32_t format)
{
    return format >= 103 && format <= 105;
}
static inline bool asb_d3d_planar_description(const AsbD3DTextureDesc &texture)
{
    return asb_d3d_planar_format(texture.format) && texture.dimension == 3 &&
           texture.width && texture.width <= 16384 && !(texture.width & 1) &&
           texture.height && texture.height <= 16384 && !(texture.height & 1) &&
           texture.depthOrArray && texture.depthOrArray <= 2048 && texture.mips == 1 &&
           texture.samples == 1 && !texture.quality && !(texture.flags & ~45u);
}
static inline AsbD3DTextureDesc asb_d3d_planar_plane(const AsbD3DTextureDesc &texture,
                                                   uint32_t plane, bool typeless)
{
    if (!asb_d3d_planar_description(texture) || plane > 1)
        return {};
    auto result = texture;
    result.width >>= plane;
    result.height >>= plane;
    if (texture.format == 103)
        result.format = plane ? (typeless ? 48u : 49u) : (typeless ? 60u : 61u);
    else
        result.format = plane ? (typeless ? 33u : 35u) : (typeless ? 53u : 56u);
    return result;
}
struct AsbD3DPlanarLinearLayout {
    uint64_t offsets[2];
    uint32_t pitches[2];
    uint64_t bytes;
};
static inline AsbD3DPlanarLinearLayout asb_d3d_planar_linear_layout(const AsbD3DTextureDesc &texture)
{
    if (!asb_d3d_planar_description(texture) || texture.depthOrArray != 1 || (texture.flags & ~1u))
        return {};
    AsbD3DPlanarLinearLayout result = {};
    uint32_t widthBytes = static_cast<uint32_t>(texture.width) * (texture.format == 103 ? 1u : 2u);
    result.pitches[0] = result.pitches[1] = (widthBytes + 255u) & ~255u;
    result.offsets[1] = (uint64_t(result.pitches[0]) * texture.height + 65535u) & ~UINT64_C(65535);
    result.bytes = (result.offsets[1] + uint64_t(result.pitches[1]) * (texture.height / 2) + 65535u) &
                   ~UINT64_C(65535);
    return result;
}
struct AsbD3DSharedTexture {
    AsbStandardSurface surface;
    AsbD3DTextureDesc texture;
};
static_assert(sizeof(AsbD3DSharedTexture) == 104, "shared texture wire size");
static inline uint32_t asb_d3d_cpu_texture_pitch(const AsbD3DTextureDesc &texture)
{
    const uint32_t bytes = texture.format == 56 ? 2u : texture.format == 35 ? 4u
                                               : asb_surface_format_bytes(texture.format);
    if (!bytes || texture.dimension != 3 || !texture.width || texture.width > 16384 ||
        !texture.height || texture.height > 16384 || texture.depthOrArray != 1 ||
        texture.mips != 1 || texture.samples != 1 || texture.quality || (texture.flags & ~1u))
        return 0;
    return (static_cast<uint32_t>(texture.width) * bytes + 255) & ~255u;
}
typedef struct AsbD3DTextureCastList {
    AsbD3DTextureDesc texture;
    uint32_t count, reserved;
} AsbD3DTextureCastList;
static_assert(sizeof(AsbD3DTextureCastList) == 48, "texture cast list wire header size");
static constexpr uint32_t asbD3DMaxCastableFormats = 256;
typedef struct AsbD3DCopyLocation {
    uint64_t resource, offset;
    uint32_t type, subresource, format, width, height, depth, rowPitch, reserved;
} AsbD3DCopyLocation;
typedef struct AsbD3DTextureCopy {
    AsbD3DCopyLocation destination, source;
    uint32_t box[6], x, y, z, hasBox;
} AsbD3DTextureCopy;
typedef struct AsbD3DResolve {
    uint64_t destination, source;
    uint32_t destinationSubresource, sourceSubresource, format, reserved;
} AsbD3DResolve;
static_assert(sizeof(AsbD3DResolve) == 32, "resolve wire size");
typedef struct AsbD3DRect {
    int32_t left, top, right, bottom;
} AsbD3DRect;
struct AsbD3DResolveRegion {
    AsbD3DResolve resolve;
    uint32_t x, y, mode, hasRect;
    AsbD3DRect rect;
};
static_assert(sizeof(AsbD3DResolveRegion) == 64, "region resolve wire size");
struct AsbD3DSamplePositions {
    uint32_t count;
    struct Position {
        int8_t x, y;
    } positions[8];
};
static_assert(sizeof(AsbD3DSamplePositions) == 20, "sample positions wire size");
static inline bool asb_d3d_valid_sample_positions(const AsbD3DSamplePositions &pattern)
{
    if (pattern.count != 0 && pattern.count != 2 && pattern.count != 4 && pattern.count != 8)
        return false;
    for (uint32_t i = 0; i < pattern.count; ++i) {
        const auto &position = pattern.positions[i];
        if (position.x < -8 || position.x > 7 || position.y < -8 || position.y > 7)
            return false;
    }
    return true;
}
typedef struct AsbD3DResourceTransition {
    uint64_t resource;
    uint32_t subresource, before, after, reserved;
} AsbD3DResourceTransition;
static_assert(sizeof(AsbD3DResourceTransition) == 24, "resource transition wire size");
enum AsbD3DBarrierType : uint32_t {
    ASB_D3D_BARRIER_GLOBAL, ASB_D3D_BARRIER_TEXTURE, ASB_D3D_BARRIER_BUFFER,
    ASB_D3D_BARRIER_RANGED
};
struct AsbD3DEnhancedBarrier {
    uint64_t resource;
    uint32_t type, syncBefore, syncAfter, accessBefore, accessAfter;
    uint32_t layoutBefore, layoutAfter, indexOrMip, mipCount;
    uint32_t firstArray, arrayCount, firstPlane, planeCount, flags;
    uint64_t rangeBegin, rangeEnd;
};
static_assert(sizeof(AsbD3DEnhancedBarrier) == 80, "enhanced barrier wire size");
static inline uint32_t asb_d3d_barrier_access_state(uint32_t access, uint32_t sync)
{
    uint32_t state = (access & 3u ? 1u : 0u) | ((access & 0x7cu) >> 1) |
                     (access & 0x3f00u);
    if (access & 0x80u) {
        if (sync & (0x1u | 0x2u | 0x10u | 0x1000u))
            state |= 0x80u;
        if (sync & ~0x10u)
            state |= 0x40u;
        if (!(state & 0xc0u))
            state |= 0xc0u;
    }
    constexpr uint32_t writes = 0x4u | 0x8u | 0x10u | 0x100u | 0x400u | 0x1000u;
    return (state & writes) && (state & (state - 1)) ? 0u : state;
}
static inline uint32_t asb_d3d_barrier_layout_state(uint32_t layout)
{
    switch (layout) {
    case UINT32_MAX:
    case 0: case 18: case 24: return 0;
    case 1: case 19: case 25: case 31: return 0x8c0u;
    case 2: return 4;
    case 3: case 20: case 26: return 8;
    case 4: return 0x10;
    case 5: return 0xe0;
    case 6: case 21: case 27: case 0x80000002u: return 0xc0;
    case 7: case 22: case 28: case 0x80000000u: return 0x800;
    case 8: case 23: case 29: case 0x80000001u: return 0x400;
    case 9: return 0x2000;
    case 10: return 0x1000;
    case 0x80000003u: return 0x80;
    default: return UINT32_MAX;
    }
}

typedef struct AsbD3DAliasingBarrier {
    uint64_t before, after;
} AsbD3DAliasingBarrier;
static_assert(sizeof(AsbD3DAliasingBarrier) == 16, "aliasing barrier wire size");
typedef struct AsbD3DResourceCopy {
    uint64_t destination, source;
} AsbD3DResourceCopy;
static_assert(sizeof(AsbD3DResourceCopy) == 16, "whole resource copy wire size");
/* DXGI typeless format families permit bit-preserving resource copies.
 * Formats outside these families must match exactly. */
static inline uint32_t asb_d3d_copy_format_family(uint32_t format)
{
    const uint32_t ranges[][2] = {{1, 4},   {5, 8},   {9, 14},  {15, 18}, {19, 22},
                                  {23, 25}, {27, 32}, {33, 38}, {39, 43}, {44, 47},
                                  {48, 52}, {53, 59}, {60, 64}, {70, 72}, {73, 75},
                                  {76, 78}, {79, 81}, {82, 84}, {94, 96}, {97, 99}};
    for (const auto &range : ranges)
        if (format >= range[0] && format <= range[1])
            return range[0];
    if (format == 90 || format == 91)
        return 87; // BGRA8 typeless/sRGB.
    if (format == 92 || format == 93)
        return 88; // BGRX8 typeless/sRGB.
    return format;
}
// D3D12 explicitly permits bitwise reinterpretation between R32_UINT/SINT
// and R9G9B9E5_SHAREDEXP. The original resource can have an R32 typeless
// allocation underneath its integer view. This is NOT a general 32-bit cast.
static inline bool asb_d3d_shared_exp_copy(uint32_t source, uint32_t destination)
{
    const auto integer = [](uint32_t format) {
        return format == 39 || format == 42 || format == 43;
    };
    return (source == 67 && integer(destination)) ||
           (destination == 67 && integer(source));
}
static inline bool asb_d3d_copy_formats_compatible(uint32_t source, uint32_t destination)
{
    if (asb_d3d_copy_format_family(source) == asb_d3d_copy_format_family(destination) ||
        asb_d3d_shared_exp_copy(source, destination))
        return true;
    const uint32_t pairs[][2] = {{source, destination}, {destination, source}};
    for (const auto &pair : pairs) {
        if ((pair[0] == 12 || pair[0] == 14 || pair[0] == 17 || pair[0] == 18) &&
            (pair[1] == 71 || pair[1] == 72 || pair[1] == 80 || pair[1] == 81))
            return true;
        if ((pair[0] == 3 || pair[0] == 4) &&
            (pair[1] == 74 || pair[1] == 75 || pair[1] == 77 || pair[1] == 78 ||
             pair[1] == 83 || pair[1] == 84))
            return true;
    }
    return false;
}
static inline bool asb_d3d_typeless_format(uint32_t format)
{
    switch (format) {
    case 1:
    case 5:
    case 9:
    case 15:
    case 19:
    case 23:
    case 27:
    case 33:
    case 39:
    case 44:
    case 48:
    case 53:
    case 60:
    case 70:
    case 73:
    case 76:
    case 79:
    case 82:
    case 90:
    case 92:
    case 94:
    case 97:
        return true;
    default:
        return false;
    }
}
static inline bool asb_d3d_resolve_format(uint32_t resource, uint32_t format)
{
    return resource == format ||
           (asb_d3d_typeless_format(resource) &&
            asb_d3d_copy_format_family(resource) == asb_d3d_copy_format_family(format));
}
static inline uint32_t asb_d3d_buffer_format_bytes(uint32_t format)
{
    switch (format) {
    case 2:
    case 3:
    case 4:
        return 16;
    case 6:
    case 7:
    case 8:
        return 12;
    case 16:
    case 17:
    case 18:
    case 10:
    case 11:
    case 13:
    case 12:
    case 14:
        return 8;
    case 41:
    case 42:
    case 43:
    case 39:
    case 34:
    case 35:
    case 37:
    case 36:
    case 38:
    case 24:
    case 25:
    case 26:
    case 28:
    case 31:
    case 30:
    case 32:
        return 4;
    case 54:
    case 56:
    case 58:
    case 57:
    case 59:
    case 49:
    case 51:
    case 50:
    case 52:
        return 2;
    case 61:
    case 63:
    case 62:
    case 64:
        return 1;
    default:
        return 0;
    }
}
struct AsbD3DTextureFormatLayout {
    uint32_t blockWidth, blockHeight, blockBytes;
};
static inline AsbD3DTextureFormatLayout asb_d3d_texture_format_layout(uint32_t format)
{
    if ((format >= 70 && format <= 72) || (format >= 79 && format <= 81))
        return {4, 4, 8};
    if ((format >= 73 && format <= 78) || (format >= 82 && format <= 84) ||
        (format >= 94 && format <= 99))
        return {4, 4, 16};
    uint32_t bytes = 0;
    switch (format) {
    case 1:
        bytes = 16;
        break;
    case 5:
        bytes = 12;
        break;
    case 9:
    case 15:
    case 19:
    case 20:
        bytes = 8;
        break;
    case 23:
    case 26:
    case 27:
    case 29:
    case 33:
    case 40:
    case 44:
    case 45:
    case 46:
    case 67:
    case 87:
    case 88:
    case 90:
    case 91:
    case 92:
    case 93:
        bytes = 4;
        break;
    case 48:
    case 53:
    case 55:
    case 85:  // DXGI_FORMAT_B5G6R5_UNORM
    case 86:  // DXGI_FORMAT_B5G5R5A1_UNORM
    case 115: // DXGI_FORMAT_B4G4R4A4_UNORM
        bytes = 2;
        break;
    case 60:
    case 65:
        bytes = 1;
        break;
    default:
        bytes = asb_d3d_buffer_format_bytes(format);
        break;
    }
    return {1, 1, bytes};
}
struct AsbD3DCpuTextureSubresource {
    uint64_t offset;
    uint32_t width, height, depth, pitch, rows;
};
static inline uint64_t asb_d3d_row_major_texture_layout(const AsbD3DTextureDesc &texture,
                                                        uint32_t pitch, uint32_t slicePitch,
                                                        AsbD3DCpuTextureSubresource *subresource = nullptr)
{
    if (texture.dimension != 3 || !texture.width || texture.width > 16384 ||
        !texture.height || texture.height > 16384 || texture.mips != 1 ||
        texture.depthOrArray != 1 || texture.samples != 1 || texture.quality ||
        (texture.flags & 2u) || asb_d3d_planar_format(texture.format) ||
        texture.format == 19 || texture.format == 20 || texture.format == 44 || texture.format == 45)
        return 0;
    const auto format = asb_d3d_texture_format_layout(texture.format);
    if (!format.blockBytes)
        return 0;
    const uint32_t columns = (static_cast<uint32_t>(texture.width) + format.blockWidth - 1) /
                             format.blockWidth;
    const uint32_t rows = (texture.height + format.blockHeight - 1) / format.blockHeight;
    const uint32_t minimum = columns * format.blockBytes;
    if (!pitch && !slicePitch) {
        pitch = (minimum + 255u) & ~255u;
        if (uint64_t(pitch) * rows > UINT32_MAX)
            return 0;
        slicePitch = pitch * rows;
    }
    if (pitch < minimum || slicePitch < uint64_t(pitch) * rows)
        return 0;
    if (subresource)
        *subresource = {0, columns * format.blockWidth, rows * format.blockHeight, 1, pitch, rows};
    return slicePitch;
}
static inline uint64_t asb_d3d_cpu_texture_layout(const AsbD3DTextureDesc &texture, uint32_t index,
                                                  AsbD3DCpuTextureSubresource *subresource = nullptr)
{
    const auto format = asb_d3d_texture_format_layout(texture.format);
    const bool compressed = format.blockWidth > 1;
    const bool directFormat = texture.format == 56 || texture.format == 35 ||
                              asb_surface_format_bytes(texture.format);
    if (!directFormat && !compressed)
        return 0;
    const bool volume = texture.dimension == 4;
    const uint32_t limit = volume ? 2048u : 16384u;
    if (!format.blockBytes || texture.dimension < 2 || texture.dimension > 4 ||
        (compressed && (texture.dimension != 3 || texture.width % format.blockWidth ||
                        texture.height % format.blockHeight || texture.flags)) ||
        !texture.width || texture.width > limit || !texture.height || texture.height > limit ||
        (texture.dimension == 2 && texture.height != 1) || !texture.depthOrArray ||
        texture.depthOrArray > 2048 || !texture.mips || texture.samples != 1 ||
        texture.quality || (texture.flags & ~1u))
        return 0;
    uint64_t extent = texture.width > texture.height ? texture.width : texture.height;
    if (volume && texture.depthOrArray > extent)
        extent = texture.depthOrArray;
    uint32_t levels = 0;
    for (; extent; extent >>= 1)
        ++levels;
    const uint32_t arrays = volume ? 1 : texture.depthOrArray;
    if (texture.mips > levels || index >= texture.mips * arrays)
        return 0;
    uint64_t sliceBytes = 0;
    AsbD3DCpuTextureSubresource selected = {};
    for (uint32_t mip = 0; mip < texture.mips; ++mip) {
        const uint32_t w = static_cast<uint32_t>(texture.width >> mip);
        const uint32_t h = texture.height >> mip;
        const uint32_t d = volume ? texture.depthOrArray >> mip : 1;
        const uint32_t width = w ? w : 1, height = h ? h : 1, depth = d ? d : 1;
        const uint32_t columns = (width + format.blockWidth - 1) / format.blockWidth;
        const uint32_t rows = (height + format.blockHeight - 1) / format.blockHeight;
        const uint32_t pitch = (columns * format.blockBytes + 255u) & ~255u;
        if (mip == index % texture.mips)
            selected = {sliceBytes, columns * format.blockWidth, rows * format.blockHeight,
                        depth, pitch, rows};
        sliceBytes = (sliceBytes + uint64_t(pitch) * rows * depth + 511u) & ~UINT64_C(511);
    }
    const uint64_t bytes = (sliceBytes * arrays + 65535u) & ~UINT64_C(65535);
    if (!bytes || bytes > ASB_D3D_BUFFER_MAX_BYTES)
        return 0;
    if (subresource) {
        selected.offset += sliceBytes * (index / texture.mips);
        *subresource = selected;
    }
    return bytes;
}
static inline bool asb_d3d_copy_texture_dimensions_compatible(
    uint32_t destinationFormat, uint64_t destinationWidth, uint64_t destinationHeight,
    uint32_t sourceFormat, uint64_t sourceWidth, uint64_t sourceHeight)
{
    const auto destination = asb_d3d_texture_format_layout(destinationFormat);
    const auto source = asb_d3d_texture_format_layout(sourceFormat);
    if (!destination.blockBytes || !source.blockBytes || !destinationWidth || !destinationHeight ||
        !sourceWidth || !sourceHeight)
        return false;
    if (destination.blockWidth == source.blockWidth &&
        destination.blockHeight == source.blockHeight)
        return destinationWidth == sourceWidth && destinationHeight == sourceHeight;
    return destinationWidth / destination.blockWidth +
                   (destinationWidth % destination.blockWidth != 0) ==
               sourceWidth / source.blockWidth + (sourceWidth % source.blockWidth != 0) &&
           destinationHeight / destination.blockHeight +
                   (destinationHeight % destination.blockHeight != 0) ==
               sourceHeight / source.blockHeight + (sourceHeight % source.blockHeight != 0);
}
typedef struct AsbD3DVertexBuffer {
    uint64_t resource, offset;
    uint32_t bytes, stride;
} AsbD3DVertexBuffer;
typedef struct AsbD3DIndexBuffer {
    uint64_t resource, offset;
    uint32_t bytes, format;
} AsbD3DIndexBuffer;
typedef struct AsbD3DViewport {
    float x, y, width, height, minDepth, maxDepth;
} AsbD3DViewport;

enum AsbD3DViewKind {
    ASB_VIEW_SRV = 1,
    ASB_VIEW_UAV,
    ASB_VIEW_CBV,
    ASB_VIEW_SAMPLER,
    ASB_VIEW_RTV,
    ASB_VIEW_DSV
};
typedef struct AsbD3DView {
    uint64_t resource, counter, firstElement, counterOffset, offset;
    uint32_t kind, format, dimension, mapping, count, stride, flags;
    uint32_t mip, mipLevels, firstSlice, arraySize, plane, firstW, wSize;
    float lodClamp;
    uint32_t filter, addressU, addressV, addressW, anisotropy, comparison;
    float bias, minLod, maxLod, border[4];
} AsbD3DView;
typedef struct AsbD3DDescriptorCopy {
    uint64_t destination, source;
    uint32_t destinationIndex, sourceIndex, count, reserved;
} AsbD3DDescriptorCopy;
typedef struct AsbD3DClearUav {
    uint32_t values[4], rectCount, reserved[3];
} AsbD3DClearUav;
typedef struct AsbD3DClearRtv {
    AsbD3DView view;
    AsbD3DClearUav clear;
} AsbD3DClearRtv;
typedef struct AsbD3DClearDsv {
    AsbD3DView view;
    float depth;
    uint32_t stencil, flags, rectCount;
} AsbD3DClearDsv;
typedef struct AsbD3DDiscard {
    uint64_t resource;
    uint32_t rectCount, firstSubresource, subresourceCount, hasRegion;
} AsbD3DDiscard;

/* Graphics state is serialized field by field; no guest pointers, native
 * structure padding, input-layout strings or COM objects cross this boundary.
 * Five containers follow this fixed header in VS, PS, DS, HS, GS order. */
typedef struct AsbD3DBlendTarget {
    uint32_t enable, logicEnable, src, dst, op, srcAlpha, dstAlpha, opAlpha, logic, mask;
} AsbD3DBlendTarget;
typedef struct AsbD3DRasterizer {
    uint32_t fill, cull, frontCCW;
    int32_t depthBias;
    float depthBiasClamp, slopeBias;
    uint32_t depthClip, scissor, multisample, antialiasedLine, forcedSamples, conservative;
} AsbD3DRasterizer;
typedef struct AsbD3DStencilFace {
    uint32_t fail, depthFail, pass, func;
} AsbD3DStencilFace;
typedef struct AsbD3DDepthStencil {
    uint32_t depthEnable, depthWrite, depthFunc, stencilEnable, frontEnable, backEnable, readMask,
        writeMask;
    AsbD3DStencilFace front, back;
} AsbD3DDepthStencil;
typedef struct AsbD3DInputElement {
    uint32_t slot, offset, format, classification, step, reg;
} AsbD3DInputElement;
typedef struct AsbD3DGraphicsPipeline {
    uint32_t shaderBytes[5];
    uint32_t sampleMask, stripCut, topology, rtCount, rtFormats[8];
    uint32_t dsFormat, sampleCount, sampleQuality, nodeMask, alphaToCoverage, independentBlend;
    AsbD3DBlendTarget blend[8];
    AsbD3DRasterizer raster;
    AsbD3DDepthStencil depth;
    uint32_t inputCount;
    AsbD3DInputElement inputs[32];
} AsbD3DGraphicsPipeline;

#define ASB_D3D_VIEW_INSTANCING_TAG 0x56494557u
#define ASB_D3D_VIEW_INSTANCE_MASKING 1u
#define ASB_D3D_MAX_VIEW_INSTANCES 4u
typedef struct AsbD3DViewInstanceLocation {
    uint32_t viewport, layer;
} AsbD3DViewInstanceLocation;
typedef struct AsbD3DViewInstancing {
    uint32_t tag, count, flags;
    AsbD3DViewInstanceLocation locations[ASB_D3D_MAX_VIEW_INSTANCES];
} AsbD3DViewInstancing;

typedef struct AsbD3DStreamOutputLayout {
    uint32_t count, strideCount, rasterizedStream, strides[4];
} AsbD3DStreamOutputLayout;
typedef struct AsbD3DStreamOutputEntry {
    uint32_t stream, slot, reg, mask;
} AsbD3DStreamOutputEntry;
typedef struct AsbD3DStreamOutputTarget {
    uint64_t resource, offset, bytes, counter, counterOffset;
} AsbD3DStreamOutputTarget;
#define ASB_D3D_DRAW_STREAM_OUTPUT 1u
#define ASB_D3D_DRAW_VIEW_MASK 30u
#define ASB_D3D_DRAW_VIEW_MASK_SHIFT 1u
#define ASB_D3D_DRAW_STENCIL_REFS 32u
#define ASB_D3D_STENCIL_MASK_PAIR 65536u
static inline uint32_t asb_d3d_stencil_masks(uint32_t front, uint32_t back)
{
    return front == back ? front : ASB_D3D_STENCIL_MASK_PAIR | front | (back << 8);
}
static inline bool asb_d3d_stencil_mask_valid(uint32_t mask)
{
    return mask <= 255 || ((mask & ASB_D3D_STENCIL_MASK_PAIR) && !(mask & ~0x1ffffu));
}
static inline uint32_t asb_d3d_stencil_front(uint32_t mask) { return mask & 255u; }
static inline uint32_t asb_d3d_stencil_back(uint32_t mask)
{
    return (mask & ASB_D3D_STENCIL_MASK_PAIR) ? ((mask >> 8) & 255u) : (mask & 255u);
}

typedef struct AsbD3DRootHeader {
    uint32_t count, flags;
} AsbD3DRootHeader;
typedef struct AsbD3DRootParameter {
    uint32_t type, visibility, shaderRegister, registerSpace, constants, flags;
} AsbD3DRootParameter;
// A compute PSO supplies shader register mapping, but compatible root
// descriptor slots can be bound using another root signature. No descriptor
// table or constants reinterpretation is permitted by this check.
inline bool asb_d3d_compatible_root_descriptors(const AsbD3DRootParameter *a, size_t countA,
                                                const AsbD3DRootParameter *b, size_t countB)
{
    if (!countA || countA != countB)
        return false;
    for (size_t i = 0; i < countA; ++i)
        if (a[i].type < 2 || a[i].type > 4 || a[i].type != b[i].type ||
            a[i].visibility != b[i].visibility || a[i].flags != b[i].flags ||
            a[i].constants != b[i].constants)
            return false;
    return true;
}
typedef struct AsbD3DBinding {
    uint32_t index, type;
    uint64_t resource, offset;
} AsbD3DBinding;
/* Extended roots retain the original root/buffer wire formats above. A table
 * parameter uses shaderRegister as its first range index, constants as its
 * range count, and registerSpace as its heap type (0 resources, 1 samplers). */
typedef struct AsbD3DRootHeaderEx {
    uint32_t count, flags, ranges, samplers;
} AsbD3DRootHeaderEx;
typedef struct AsbD3DRange {
    uint32_t type, count, shaderRegister, registerSpace, flags, offset;
} AsbD3DRange;
inline bool asb_d3d_sparse_descriptor_range(uint32_t type, uint32_t count, bool tier2,
                                           bool tier3 = false)
{
    return count == UINT32_MAX || tier3 || (tier2 && (type == 0 || type == 3));
}
inline bool asb_d3d_descriptor_range(uint32_t heapCount, uint64_t tableBase,
                                    uint32_t rangeOffset, uint32_t declaredCount,
                                    bool sparse, uint32_t *first, uint32_t *count)
{
    if (!first || !count || !declaredCount || tableBase >= heapCount ||
        rangeOffset > heapCount - tableBase)
        return false;
    const uint32_t available = static_cast<uint32_t>(heapCount - tableBase - rangeOffset);
    if (!sparse && declaredCount > available)
        return false;
    *first = static_cast<uint32_t>(tableBase + rangeOffset);
    *count = declaredCount > available ? available : declaredCount;
    return true;
}
typedef struct AsbD3DStaticSampler {
    uint32_t filter, addressU, addressV, addressW;
    float bias;
    uint32_t anisotropy, comparison, border;
    float minLod, maxLod;
    uint32_t shaderRegister, registerSpace, visibility;
} AsbD3DStaticSampler;
typedef struct AsbD3DRootBinding {
    uint32_t index, type;
    uint64_t resource, offset;
    uint32_t constants[64];
} AsbD3DRootBinding;
typedef struct AsbD3DBindingHeaps {
    uint64_t resource, sampler;
} AsbD3DBindingHeaps;
typedef struct AsbD3DDispatch {
    uint64_t pipeline, root;
    uint32_t x, y, z, bindingCount;
} AsbD3DDispatch;
struct AsbD3DCommandSignature {
    uint64_t root;
    uint32_t stride, count, nodeMask, reserved;
};
struct AsbD3DIndirectArgument {
    uint32_t type, index, offset, count;
};
struct AsbD3DIndirect {
    uint64_t signature, arguments, argumentOffset, countBuffer, countOffset;
    uint32_t maxCount, operation;
};
static_assert(sizeof(AsbD3DCommandSignature) == 24 && sizeof(AsbD3DIndirectArgument) == 16 &&
                  sizeof(AsbD3DIndirect) == 48,
              "indirect command wire layout");
static inline bool asb_d3d_mesh_dispatch(uint32_t x, uint32_t y, uint32_t z)
{
    return x <= 65535 && y <= 65535 && z <= 65535 &&
           uint64_t(x) * y * z <= 4194303;
}
static inline bool asb_d3d_command_signature(const AsbD3DCommandSignature &signature,
                                             const AsbD3DIndirectArgument *arguments,
                                             const AsbD3DRootParameter *parameters,
                                             size_t parameterCount, bool meshSupported = false)
{
    if (!signature.count || !arguments || signature.reserved || signature.nodeMask > 1 ||
        !signature.stride || signature.stride % 4)
        return false;
    const auto terminal = arguments[signature.count - 1].type;
    const bool mesh = terminal == ASB_D3D_INDIRECT_DISPATCH_MESH;
    if (terminal > 2 && !(mesh && meshSupported))
        return false;
    uint64_t bytes = 0;
    bool root = false;
    const bool compute = terminal == 2;
    for (uint32_t i = 0; i < signature.count; ++i) {
        const auto &a = arguments[i];
        if (a.type <= 2 || (mesh && a.type == ASB_D3D_INDIRECT_DISPATCH_MESH)) {
            if (i + 1 != signature.count || a.index || a.offset || a.count)
                return false;
            bytes += a.type == 0 ? 16 : a.type == 1 ? 20 : 12;
        } else if (a.type == 3 || a.type == 4) {
            if (compute || mesh || a.offset || a.count || (a.type == 3 ? a.index >= 32 : a.index != 0))
                return false;
            bytes += 16;
        } else if (a.type <= 8) {
            if (!signature.root || !parameters || a.index >= parameterCount)
                return false;
            const auto &p = parameters[a.index];
            root = true;
            if (a.type == 5) {
                if (p.type != 1 || !a.count || a.offset > p.constants ||
                    a.count > p.constants - a.offset)
                    return false;
                bytes += uint64_t(a.count) * 4;
            } else {
                if (p.type != a.type - 4 || a.offset || a.count)
                    return false;
                bytes += 8;
            }
        } else {
            return false;
        }
    }
    return bytes <= signature.stride && root == (signature.root != 0);
}
/* DRAW_EX: draw header, binding heaps, root bindings. DISPATCH_EX: dispatch
 * header, binding heaps, root bindings. Constants are copied; table resource
 * IDs name live shader-visible heaps and offsets are descriptor indices.
 * DRAW_DEPTH_EX adds a copied AsbD3DView after the draw header, before heaps.
 * CPU DSV heaps can be changed or destroyed after command recording. */

/* Complete recording-time graphics state; root buffer bindings follow this
 * fixed record. Host pointers and descriptor strides never cross the BAR. */
typedef struct AsbD3DDraw {
    uint64_t pipeline, root, dsHeap;
    AsbD3DView renderViews[8];
    uint32_t dsIndex;
    uint32_t topology, indexed, count, instances, start;
    int32_t baseVertex;
    uint32_t startInstance, rtCount, viewportCount, scissorCount, bindingCount, stencilRef;
    uint32_t reserved;
    float blend[4];
    AsbD3DVertexBuffer vertices[32];
    AsbD3DIndexBuffer index;
    AsbD3DViewport viewports[16];
    AsbD3DRect scissors[16];
} AsbD3DDraw;

typedef struct AsbD3DRequest {
    uint64_t sequence, epoch, client;
    uint32_t opcode, dataBytes;
    uint64_t args[8];
} AsbD3DRequest;

typedef struct AsbD3DReply {
    uint32_t status, dataBytes;
    uint64_t values[8];
} AsbD3DReply;
/* CREATE_DEVICE: object ID, UMA, coherent UMA, WaveOps, wave min/max/total,
 * shader-capability-valid flag. Unavailable optional fields remain zero. */

#ifdef __cplusplus
static_assert(sizeof(AsbD3DRequest) == 96, "request ABI");
static_assert(offsetof(AsbD3DRequest, args) == 32, "request arguments ABI");
static_assert(sizeof(AsbD3DReply) == 72, "reply ABI");
static_assert(sizeof(AsbD3DRootParameter) == 24, "root parameter ABI");
static_assert(sizeof(AsbD3DBinding) == 24, "binding ABI");
static_assert(sizeof(AsbD3DRootHeaderEx) == 16 && sizeof(AsbD3DRange) == 24 &&
                  sizeof(AsbD3DStaticSampler) == 52,
              "extended root ABI");
static_assert(sizeof(AsbD3DRootBinding) == 280 && sizeof(AsbD3DBindingHeaps) == 16 &&
                  sizeof(AsbD3DDispatch) == 32,
              "extended binding ABI");
static_assert(sizeof(AsbD3DGraphicsPipeline) == 1296, "graphics pipeline ABI");
static_assert(sizeof(AsbD3DViewInstancing) == 44, "view instancing ABI");
static_assert(sizeof(AsbD3DStreamOutputLayout) == 28 && sizeof(AsbD3DStreamOutputEntry) == 16 &&
                  sizeof(AsbD3DStreamOutputTarget) == 40,
              "stream output ABI");
static_assert(sizeof(AsbD3DView) == 152, "descriptor view ABI");
static_assert(sizeof(AsbD3DDescriptorCopy) == 32, "descriptor copy ABI");
static_assert(sizeof(AsbD3DClearUav) == 32 && sizeof(AsbD3DRect) == 16, "UAV clear ABI");
static_assert(sizeof(AsbD3DTextureDesc) == 40 && sizeof(AsbD3DCopyLocation) == 48 &&
                  sizeof(AsbD3DTextureCopy) == 136,
              "texture ABI");
static_assert(sizeof(AsbD3DDraw) == 2744 && sizeof(AsbD3DClearRtv) == 184, "draw state ABI");
static_assert(sizeof(AsbD3DClearDsv) == 168, "depth clear ABI");
static_assert(sizeof(AsbD3DDiscard) == 24, "discard ABI");
#endif
