#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "backend-wire.h"
#ifdef _WIN32
#include <windows.h>
#endif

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

static inline int asb_gpu_read_surface_pool(const void *pool, size_t mapped_bytes,
                                           AsbSurfacePoolHeader *header, uint32_t *data_offset)
{
    if (!pool || mapped_bytes < sizeof(*header))
        return 0;
    asb_gpu_read(header, pool, sizeof(*header));
    asb_gpu_barrier();
    return asb_surface_pool_valid(header, mapped_bytes, data_offset);
}

static inline void asb_gpu_rpc_publish_reply(void *address, uint64_t sequence, const AsbD3DReply *reply)
{
    memcpy((uint8_t *)address + offsetof(AsbGpuRpcFrame, reply), reply, sizeof(*reply));
    asb_gpu_barrier();
    ((volatile AsbGpuRpcFrame *)address)->completed = sequence;
    asb_gpu_barrier();
}
