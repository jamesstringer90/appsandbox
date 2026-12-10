/* Experimental app-only rendering mailbox, independent of the GPU-PV wire ABI.
 * Each control page has exactly one writer. Never use atomic RMW on an ARM BAR.
 * The existing directory is read-only; refuse any overlap with published regions. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "asb_transport.h"

#define ASB_GPU_OFFSET (96ull * 1024 * 1024)
#define ASB_GPU_SIZE (16ull * 1024 * 1024)
#define ASB_GPU_MAGIC 0x314c544d425341ull
#define ASB_GPU_VERSION 1u
#define ASB_GPU_REQUEST 0x1000u
#define ASB_GPU_VS 0x10000u
#define ASB_GPU_PS 0x20000u
#define ASB_GPU_VERTICES 0x30000u
#define ASB_GPU_SHADER_CAP 0x10000u
#define ASB_GPU_VERTEX_CAP 0x10000u
#define ASB_GPU_PIXELS 0x100000u
#define ASB_GPU_PIXEL_CAP (4u * 1024 * 1024)
#define ASB_GPU_MAX_DIM 1024u
#define ASB_GPU_INIT 1u
#define ASB_GPU_DRAW 2u
#define ASB_GPU_OK 0u
#define ASB_GPU_BAD_REQUEST 1u
#define ASB_GPU_SHADER_ERROR 2u
#define ASB_GPU_METAL_ERROR 3u

typedef struct AsbGpuHost {
    uint64_t magic, epoch;
    uint32_t version, status;
    uint64_t completed;
    uint32_t pixelBytes, reserved;
    uint64_t checksum, gpuNanoseconds;
    char gpu[128], error[512];
} AsbGpuHost;

typedef struct AsbGpuRequest {
    uint64_t sequence, epoch;
    uint32_t opcode, vsBytes, psBytes, vertexCount;
    uint32_t width, height;
    float transform[16], clear[4];
} AsbGpuRequest;

typedef struct AsbGpuVertex {
    float position[4], color[4];
} AsbGpuVertex;
typedef char asb_gpu_host_fits[(sizeof(AsbGpuHost) <= 4096) ? 1 : -1];
typedef char asb_gpu_request_fits[(sizeof(AsbGpuRequest) <= 4096) ? 1 : -1];
typedef char asb_gpu_request_layout[(offsetof(AsbGpuRequest, transform) == 40) ? 1 : -1];

static inline void asb_gpu_barrier(void)
{
#ifdef _WIN32
    MemoryBarrier();
#else
    __sync_synchronize();
#endif
}

/* The payload window is shared RAM. Use aligned scalar accesses on 64-bit
 * Windows: byte-at-a-time Device-memory copies serialize millions of accesses.
 * Never use unaligned/vector MMIO accesses or atomic read-modify-write here. */
static inline void asb_gpu_read(void *dst, const volatile void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
#if defined(_WIN32) && defined(_WIN64)
    while (n && ((uintptr_t)s & 7u)) {
        *d++ = *s++;
        --n;
    }
    while (n >= sizeof(uint64_t)) {
        uint64_t value = *(const volatile uint64_t *)s;
        memcpy(d, &value, sizeof(value));
        d += sizeof(value);
        s += sizeof(value);
        n -= sizeof(value);
    }
#endif
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
}
static inline void asb_gpu_write(volatile void *dst, const void *src, size_t n)
{
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
#if defined(_WIN32) && defined(_WIN64)
    while (n && ((uintptr_t)d & 7u)) {
        *d++ = *s++;
        --n;
    }
    while (n >= sizeof(uint64_t)) {
        uint64_t value;
        memcpy(&value, s, sizeof(value));
        *(volatile uint64_t *)d = value;
        d += sizeof(value);
        s += sizeof(value);
        n -= sizeof(value);
    }
#endif
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
}
static inline const char *asb_gpu_check_layout(const volatile void *base, uint64_t size)
{
    AsbShmDirectory d;
    if (size < sizeof(d))
        return "BAR is too small for directory";
    asb_gpu_read(&d, base, sizeof(d));
    if (d.magic != ASB_SHM_DIR_MAGIC || d.version != ASB_SHM_VERSION)
        return "Unknown AppSandbox shared-memory directory";
    if (d.bar_size > size || d.bar_size < ASB_GPU_OFFSET + ASB_GPU_SIZE || d.n_regions > 16)
        return "Invalid directory geometry";
    for (uint32_t i = 0; i < d.n_regions; ++i) {
        uint64_t off = d.regions[i].offset, len = d.regions[i].size;
        if (off > d.bar_size || len > d.bar_size - off)
            return "Invalid region extent";
        if (off < ASB_GPU_OFFSET + ASB_GPU_SIZE && off + len > ASB_GPU_OFFSET)
            return "GPU experiment overlaps a published service";
    }
    return NULL;
}
static inline uint64_t asb_gpu_checksum(const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
