/* Private resource/allocation description shared by the PV endpoint and UMD.
 * Fixed-width little-endian fields; no host or guest pointers. Metadata does
 * not allocate storage. resource_key is filled only by actual allocation. */
#pragma once
#ifdef _KERNEL_MODE
typedef UINT8 uint8_t;
typedef UINT32 uint32_t;
typedef INT32 int32_t;
typedef UINT64 uint64_t;
#define UINT64_C(n) n##ULL
#define UINT32_C(n) n##U
#define UINT64_MAX MAXULONGLONG
#define UINT32_MAX MAXULONG
#else
#include <stdint.h>
#endif
#if defined(_MSC_VER) && !defined(__ATOMIC_ACQ_REL)
#include "asb_atomics.h"
#endif
#define ASB_GPUPV_MMIO_MB 32768u
#define ASB_GPUPV_MMIO_BASE UINT64_C(0x3000000000)
#define ASB_GPUPV_MMIO_SIZE ((uint64_t)ASB_GPUPV_MMIO_MB << 20)
#define ASB_GPUPV_MMIO_RESERVE_BYTES UINT64_C(589627392)
#define ASB_STANDARD_SURFACE_MAGIC UINT64_C(0x31525553425341)
#define ASB_STANDARD_SURFACE_VERSION 1u
#define ASB_STANDARD_SURFACE_MAX_BYTES (UINT64_C(256) * 1024 * 1024)
#define ASB_SURFACE_EXISTING_SYSMEM 1u
#define ASB_SURFACE_SIMULTANEOUS_ACCESS 2u
#define ASB_SURFACE_EXTERNAL_HEAP 4u
#define ASB_SURFACE_CPU_WRITE_COMBINE 8u
#define ASB_SURFACE_WRITE_WATCH 16u
#define ASB_SURFACE_SYSTEM_MEMORY 32u
#define ASB_SURFACE_NATIVE_ALLOCATION 64u
#define ASB_SURFACE_UNORDERED_ACCESS 128u
/* Request-only flag. The key/slot/epoch identify reserved storage, not a
 * published allocation. CreateAllocation consumes it and clears this flag. */
#define ASB_SURFACE_RESERVED UINT32_C(0x80000000)
#define ASB_SURFACE_KIND_BUFFER 3u
#define ASB_SURFACE_KIND_STAGING 4u
#define ASB_SURFACE_KIND_NATIVE_HEAP 5u
#define ASB_SURFACE_KIND_NATIVE_TEXTURE 6u
#define ASB_SURFACE_POOL_FEATURE_BUFFERS 1u
#define ASB_SURFACE_POOL_FEATURE_ADMISSION 2u
#define ASB_SURFACE_POOL_FEATURE_NATIVE_LEASES 4u
#define ASB_SURFACE_POOL_FEATURE_BGRX_PRIMARY 8u
#define ASB_SURFACE_POOL_FEATURE_RG_SHARED 16u
#define ASB_SURFACE_POOL_FEATURE_CLOCK_CONTROL 32u
#define ASB_SURFACE_POOL_FEATURE_DYNAMIC_MEMORY_BUDGET 64u
#define ASB_SURFACE_POOL_FEATURE_FP16 256u
#define ASB_SURFACE_POOL_FEATURE_RGB10A2 512u
#define ASB_SURFACE_POOL_FEATURE_EXTERNAL_HEAP 1024u
#define ASB_SURFACE_POOL_FEATURE_ALPHA8_SHARED 2048u
#define ASB_SURFACE_POOL_FEATURE_BACKING_ACCOUNTING 4096u
#define ASB_SURFACE_POOL_FEATURE_DEDICATED_LIMIT 8192u
#define ASB_SURFACE_POOL_FEATURE_EXACT_RPC_PROCESS 16384u
#define ASB_SURFACE_POOL_FEATURE_CLIENT_EXIT 32768u
#define ASB_SURFACE_POOL_FEATURE_WRITE_COMBINE 65536u
#define ASB_SURFACE_POOL_FEATURE_SYSTEM_MEMORY 131072u
#define ASB_SURFACE_POOL_FEATURE_NATIVE_ALLOCATION 262144u
#define ASB_SURFACE_POOL_FEATURE_SHARED_BUDGET 524288u
#define ASB_SURFACE_POOL_FEATURE_SHARED_VIDEO 1048576u
#define ASB_SURFACE_POOL_FEATURE_NATIVE_TEXTURE 2097152u
#define ASB_SURFACE_POOL_REQUIRED_FEATURES (ASB_SURFACE_POOL_FEATURE_BUFFERS | ASB_SURFACE_POOL_FEATURE_ADMISSION | \
    ASB_SURFACE_POOL_FEATURE_NATIVE_LEASES | ASB_SURFACE_POOL_FEATURE_BACKING_ACCOUNTING | \
    ASB_SURFACE_POOL_FEATURE_EXACT_RPC_PROCESS | ASB_SURFACE_POOL_FEATURE_CLIENT_EXIT | \
    ASB_SURFACE_POOL_FEATURE_DEDICATED_LIMIT | ASB_SURFACE_POOL_FEATURE_FP16 | \
    ASB_SURFACE_POOL_FEATURE_RGB10A2 | ASB_SURFACE_POOL_FEATURE_WRITE_COMBINE)
static inline int asb_surface_video_format(uint32_t format)
{
    return format == 103 || format == 104;
}

static inline uint64_t asb_surface_rows(uint32_t format, uint32_t height)
{
    return (uint64_t)height + (asb_surface_video_format(format) ? height / 2 : 0);
}

static inline uint32_t asb_surface_format_bytes(uint32_t format)
{
    switch (format) {
    case 10:
        return 8;
    case 61:
    case 65:
    case 103:
        return 1;
    case 49:
    case 104:
        return 2;
    case 24:
    case 28:
    case 87:
    case 88:
        return 4;
    default:
        return 0;
    }
}
/* A native import pins storage independently of Windows allocation handles.
 * The upper word is the allocation key, preventing ABA on a recycled slot.
 * The lower word combines a closed bit with a native import reference count.
 * Closing forbids new imports; existing pins survive device/process teardown. */
#define ASB_SURFACE_LEASE_CLOSED UINT64_C(0x80000000)
#define ASB_SURFACE_LEASE_COUNT UINT64_C(0x7fffffff)
#define ASB_SURFACE_POOL_MAGIC UINT64_C(0x314c4f4f50425341)
/* Default aperture backing. The published header carries the actual capacity;
 * QEMU's x-surface-pool-size property may select a different startup size. */
#define ASB_SURFACE_POOL_BYTES (UINT64_C(2048) * 1024 * 1024)
#define ASB_SURFACE_POOL_DATA 0x40000u
#define ASB_SURFACE_POOL_SLOTS 1024u
#define ASB_PROCESS_POOL_MAGIC UINT64_C(0x31534f5250425341)
#define ASB_PROCESS_POOL_OFFSET 0x21000u
#define ASB_PROCESS_POOL_SLOTS 2048u
typedef struct AsbStandardSurface {
    uint64_t magic;
    uint32_t version, kind;
    uint32_t width, height, format, row_pitch;
    uint64_t bytes, resource_key;
    uint32_t flags, slot;
    uint64_t epoch;
} AsbStandardSurface;
static inline int asb_surface_valid_video_layout(const AsbStandardSurface *s)
{
    return !asb_surface_video_format(s->format) ||
        (s->kind == 1 && s->flags == ASB_SURFACE_SIMULTANEOUS_ACCESS && !((s->width | s->height) & 1));
}
static inline int asb_valid_surface_layout(const AsbStandardSurface *s)
{
    const uint32_t texel = asb_surface_format_bytes(s->format);
    if (!texel || !s->width || s->width > 16384 || !s->height || s->height > 16384 ||
        (s->kind != 1 && s->kind != 2))
        return 0;
    const uint64_t pitch = ((uint64_t)s->width * texel + 255) & ~UINT64_C(255);
    const uint64_t align = s->kind == 2 ? 4096 : 65536;
    if (!asb_surface_valid_video_layout(s))
        return 0;
    const uint64_t bytes = (pitch * asb_surface_rows(s->format, s->height) + align - 1) & ~(align - 1);
    return s->magic == ASB_STANDARD_SURFACE_MAGIC && s->version == ASB_STANDARD_SURFACE_VERSION &&
        s->row_pitch == pitch && s->bytes == bytes && bytes <= ASB_STANDARD_SURFACE_MAX_BYTES;
}
typedef struct AsbNativeHeapDescription {
    uint64_t magic;
    uint32_t version, kind;
    uint64_t logical_bytes;
    uint32_t resource_flags, alignment;
    uint64_t bytes, resource_key;
    uint32_t flags, slot;
    uint64_t epoch;
} AsbNativeHeapDescription;

static inline int asb_valid_native_heap(const AsbNativeHeapDescription *d)
{
    return d->magic == ASB_STANDARD_SURFACE_MAGIC && d->version == ASB_STANDARD_SURFACE_VERSION &&
        d->kind == ASB_SURFACE_KIND_NATIVE_HEAP && d->flags == ASB_SURFACE_NATIVE_ALLOCATION &&
        d->resource_key && d->epoch && !d->slot && d->bytes && d->logical_bytes <= d->bytes &&
        (d->logical_bytes || !d->resource_flags) && (!d->alignment || !(d->alignment & (d->alignment - 1)));
}

typedef struct AsbNativeTextureDescription {
    uint64_t magic;
    uint32_t version, kind;
    uint32_t width, height, format, subresources;
    uint64_t bytes, resource_key;
    uint32_t flags, resource_flags;
    uint64_t epoch;
} AsbNativeTextureDescription;
static inline int asb_native_texture_shape(uint32_t width, uint32_t height,
                                          uint32_t format, uint32_t subresources,
                                          uint32_t resource_flags)
{
    uint32_t layers = subresources >> 16, mips = subresources & 65535;
    if (!width || width > 16384 || !height || height > 16384 || !format ||
        !layers || layers > 2048 || !mips || (resource_flags & ~47u))
        return 0;
    uint32_t size = width > height ? width : height;
    while (size && --mips)
        size >>= 1;
    return size && !mips;
}
typedef struct AsbSurfacePoolHeader {
    uint64_t magic, epoch, bytes;
    uint32_t version, slots;
    uint64_t process_magic;
    uint32_t process_offset, process_slots;
    uint32_t features;
    uint8_t reserved[12];
} AsbSurfacePoolHeader;
#define ASB_GPU_BUDGET_MAGIC UINT64_C(0x31544744425341)
#define ASB_GPU_BUDGET_PAGE_SIZE UINT64_C(65536)
typedef struct AsbGpuBudgetPage {
    uint64_t magic, epoch, capacity, committed;
    uint32_t ready_adapters, reserved;
    uint64_t shared_capacity, shared_committed;
} AsbGpuBudgetPage;
#if defined(__ATOMIC_ACQ_REL) || defined(_MSC_VER)
static inline int asb_gpu_budget_acquire(AsbGpuBudgetPage *page, uint64_t bytes, int shared)
{
    uint64_t *committed = shared ? &page->shared_committed : &page->committed;
#if defined(__ATOMIC_ACQ_REL)
    uint64_t capacity = shared ? __atomic_load_n(&page->shared_capacity, __ATOMIC_ACQUIRE) : page->capacity;
    uint64_t used = __atomic_load_n(committed, __ATOMIC_RELAXED);
#else
    uint64_t capacity = shared ? (uint64_t)_InterlockedCompareExchange64(
        (volatile __int64 *)&page->shared_capacity, 0, 0) : page->capacity;
    uint64_t used = (uint64_t)_InterlockedCompareExchange64((volatile __int64 *)committed, 0, 0);
#endif
    for (;;) {
        if (used > capacity || bytes > capacity - used) {
            return 0;
        }
#if defined(__ATOMIC_ACQ_REL)
        if (__atomic_compare_exchange_n(committed, &used, used + bytes, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return 1;
#else
        const uint64_t previous = (uint64_t)_InterlockedCompareExchange64(
            (volatile __int64 *)committed, (__int64)(used + bytes), (__int64)used);
        if (previous == used) return 1;
        used = previous;
#endif
    }
}
static inline void asb_gpu_budget_release(AsbGpuBudgetPage *page, uint64_t bytes, int shared)
{
    uint64_t *committed = shared ? &page->shared_committed : &page->committed;
#if defined(__ATOMIC_ACQ_REL)
    __atomic_fetch_sub(committed, bytes, __ATOMIC_ACQ_REL);
#else
    _InterlockedExchangeAdd64((volatile __int64 *)committed, (__int64)(0 - bytes));
#endif
}
#endif
typedef struct AsbSurfacePoolEntry {
    AsbStandardSurface surface;
    uint64_t offset;
    uint64_t native_lease;
    uint8_t reserved[48];
} AsbSurfacePoolEntry;
/* Host-published process lifetime, independent of any user RPC connection.
 * key is published last and cleared first. It is never reused within an epoch. */
typedef struct AsbGpuProcessSlot {
    uint64_t key, process_id;
    uint32_t flags, reserved;
    uint64_t padding;
} AsbGpuProcessSlot;
static inline int asb_surface_pool_layout(uint32_t slots, uint32_t *process_offset,
                                         uint32_t *data_offset)
{
    uint64_t process = (sizeof(AsbSurfacePoolHeader) +
        (uint64_t)slots * sizeof(AsbSurfacePoolEntry) + 4095) & ~UINT64_C(4095);
    uint64_t data = (process + ASB_PROCESS_POOL_SLOTS * sizeof(AsbGpuProcessSlot) +
        65535) & ~UINT64_C(65535);
    if (!slots || data > UINT32_MAX)
        return 0;
    if (process_offset)
        *process_offset = (uint32_t)process;
    if (data_offset)
        *data_offset = (uint32_t)data;
    return 1;
}
static inline uint64_t asb_gpu_shared_memory_budget(uint64_t ram)
{
    const uint64_t sixteen_gib = UINT64_C(16) << 30;
    const uint64_t beyond = ram > sixteen_gib ? ram - sixteen_gib : 0;
    const uint64_t target = ram / 2 > beyond ? ram / 2 : beyond;
    const uint64_t maximum = ram - ram / 5;
    return (target < maximum ? target : maximum) & ~UINT64_C(65535);
}
static inline int asb_surface_pool_capacity(uint64_t dedicated, uint64_t system,
                                           uint32_t *slots, uint32_t *data_offset)
{
    if (!dedicated || ((dedicated | system) & UINT64_C(65535)) ||
        system > UINT64_MAX - dedicated)
        return 0;
    uint64_t count = (dedicated + system) / 65536;
    if (count > UINT32_MAX || !asb_surface_pool_layout((uint32_t)count, 0, data_offset))
        return 0;
    *slots = (uint32_t)count;
    return 1;
}
static inline uint64_t asb_gpu_pool_bytes(uint64_t dedicated, uint64_t ram, uint32_t *slots)
{
    uint32_t count, data;
    const uint64_t limit = ASB_GPUPV_MMIO_SIZE - ASB_GPUPV_MMIO_RESERVE_BYTES;
    if (!asb_surface_pool_capacity(dedicated, ram, &count, &data) ||
        data > limit || dedicated > limit - data)
        return 0;
    if (slots)
        *slots = count;
    const uint64_t local = dedicated + data;
    return local + (ram < limit - local ? ram : limit - local);
}

static inline int asb_gpu_maximum_memory_mb(uint64_t host_ram_bytes)
{
    const uint64_t limit = ASB_GPUPV_MMIO_SIZE - ASB_GPUPV_MMIO_RESERVE_BYTES;
    const uint64_t ram = host_ram_bytes & ~UINT64_C(65535);
    unsigned low = 0, high = (unsigned)(limit >> 20);
    while (low < high) {
        unsigned mid = low + (high - low + 1) / 2;
        uint64_t bytes = asb_gpu_pool_bytes((uint64_t)mid << 20, ram, NULL);
        if (bytes && bytes <= limit) low = mid;
        else high = mid - 1;
    }
    return (int)low;
}

static inline int asb_surface_pool_header_layout(const AsbSurfacePoolHeader *header,
                                                uint32_t *data_offset)
{
    uint32_t process, data;
    if (!asb_surface_pool_layout(header->slots, &process, &data) ||
        header->process_offset != process || header->process_slots != ASB_PROCESS_POOL_SLOTS ||
        header->bytes < (uint64_t)data + 65536 || (header->bytes & UINT64_C(65535)))
        return 0;
    if (data_offset)
        *data_offset = data;
    return 1;
}
static inline int asb_surface_pool_valid(const AsbSurfacePoolHeader *header, uint64_t mapped_bytes, uint32_t *data_offset)
{
    return header->magic == ASB_SURFACE_POOL_MAGIC && header->epoch &&
           header->bytes <= mapped_bytes && header->version == ASB_STANDARD_SURFACE_VERSION &&
           header->process_magic == ASB_PROCESS_POOL_MAGIC &&
           asb_surface_pool_header_layout(header, data_offset) &&
           (header->features & ASB_SURFACE_POOL_REQUIRED_FEATURES) == ASB_SURFACE_POOL_REQUIRED_FEATURES;
}

static inline int asb_gpu_budget_valid(const AsbSurfacePoolHeader *header, uint32_t data_offset, const AsbGpuBudgetPage *page)
{
    return page->magic == ASB_GPU_BUDGET_MAGIC && page->epoch == header->epoch &&
           page->capacity && page->capacity <= header->bytes - data_offset;
}

#ifdef __cplusplus
static_assert(sizeof(AsbStandardSurface) == 64, "standard surface ABI");
static_assert(sizeof(AsbNativeHeapDescription)==sizeof(AsbStandardSurface), "native heap ABI");
static_assert(sizeof(AsbNativeTextureDescription)==sizeof(AsbStandardSurface), "native texture ABI");
static_assert(sizeof(AsbSurfacePoolHeader) == 64 && sizeof(AsbSurfacePoolEntry) == 128,
              "surface pool ABI");
static_assert(sizeof(AsbGpuProcessSlot) == 32 &&
                  ASB_PROCESS_POOL_OFFSET >= 64 + ASB_SURFACE_POOL_SLOTS * 128 &&
                  ASB_PROCESS_POOL_OFFSET + ASB_PROCESS_POOL_SLOTS * 32 <= ASB_SURFACE_POOL_DATA,
              "process pool bounds");
#else
_Static_assert(sizeof(AsbStandardSurface) == 64, "standard surface ABI");
_Static_assert(sizeof(AsbNativeHeapDescription)==sizeof(AsbStandardSurface), "native heap ABI");
_Static_assert(sizeof(AsbNativeTextureDescription)==sizeof(AsbStandardSurface), "native texture ABI");
_Static_assert(sizeof(AsbSurfacePoolHeader) == 64 && sizeof(AsbSurfacePoolEntry) == 128,
               "surface pool ABI");
_Static_assert(sizeof(AsbGpuProcessSlot) == 32 &&
                   ASB_PROCESS_POOL_OFFSET >= 64 + ASB_SURFACE_POOL_SLOTS * 128 &&
                   ASB_PROCESS_POOL_OFFSET + ASB_PROCESS_POOL_SLOTS * 32 <= ASB_SURFACE_POOL_DATA,
               "process pool bounds");
#endif
