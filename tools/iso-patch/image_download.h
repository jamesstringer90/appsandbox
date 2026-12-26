#pragma once

#include "engine/squashfs.h"

typedef struct {
    FILE *file;
    int64_t offset, total, expected;
    int64_t sample_offset;
    uint64_t sample_ms;
    double bytes_per_second;
    int percent, failed;
} ImageTransfer;

int image_request(const char *url, ImageTransfer *transfer);
#ifdef _WIN32
int image_cache_dir(wchar_t *path);
#endif
int image_response(ImageTransfer *transfer, int status, int64_t length, const char *range);
int image_write(ImageTransfer *transfer, const void *buffer, size_t size);
int image_download(const sqfs_path_char *destination, const char *identity, int64_t size,
                   const char *url, int verify);
void image_download_error(int result, const char *name);
void image_check_cancelled(void);
