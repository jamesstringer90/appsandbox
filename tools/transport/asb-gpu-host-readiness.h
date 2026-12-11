#pragma once

#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

#include "standard-surface.h"

static inline int asb_gpu_read_pool_data(const char *path, uint64_t offset, uint64_t file_bytes,
                                         void *data, size_t length)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return 0;
    }
    struct stat info;
    ssize_t count = !fstat(fd, &info) && S_ISREG(info.st_mode) &&
        (!file_bytes || info.st_size == (off_t)file_bytes) ? pread(fd, data, length, (off_t)offset) : -1;
    close(fd);
    return count == (ssize_t)length;
}

static inline int asb_gpu_read_pool_header(const char *path, AsbSurfacePoolHeader *header)
{
    return asb_gpu_read_pool_data(path, 0, 0, header, sizeof(*header)) &&
           header->magic == ASB_SURFACE_POOL_MAGIC;
}

static inline uint64_t asb_gpu_pool_epoch(const char *path)
{
    AsbSurfacePoolHeader header;
    return asb_gpu_read_pool_header(path, &header) ? header.epoch : 0;
}

static inline uint64_t asb_gpu_primary_ready_epoch(const char *path, uint64_t bytes, uint64_t dedicated)
{
    AsbSurfacePoolHeader header;
    uint32_t data;
    AsbGpuBudgetPage page;
    return asb_gpu_read_pool_header(path, &header) && header.bytes == bytes &&
           header.version == ASB_STANDARD_SURFACE_VERSION && header.process_magic == ASB_PROCESS_POOL_MAGIC &&
           (header.features & ASB_SURFACE_POOL_REQUIRED_FEATURES) == ASB_SURFACE_POOL_REQUIRED_FEATURES &&
           asb_surface_pool_header_layout(&header, &data) &&
           bytes <= INT64_MAX - ASB_GPU_BUDGET_PAGE_SIZE &&
           asb_gpu_read_pool_data(path, bytes, bytes + ASB_GPU_BUDGET_PAGE_SIZE, &page, sizeof(page)) &&
           page.magic == ASB_GPU_BUDGET_MAGIC && page.epoch == header.epoch &&
           page.capacity && page.capacity <= bytes - data &&
           (!dedicated || page.capacity == dedicated) &&
           (page.ready_adapters & 1u) ? page.epoch : 0;
}

static inline int asb_gpu_control_socket_ready(const char *path, uid_t owner)
{
    struct stat info;
    return lstat(path, &info) == 0 && S_ISSOCK(info.st_mode) && info.st_uid == owner;
}
