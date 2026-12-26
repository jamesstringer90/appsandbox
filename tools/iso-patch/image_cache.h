#pragma once

#include "target_arch.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <wchar.h>

static inline int image_cache_path(wchar_t *path)
{
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (!length || length > MAX_PATH - ARRAYSIZE(L"\\AppSandbox")) return -1;
    return wcscat_s(path, MAX_PATH, L"\\AppSandbox");
}
#endif

static inline int ubuntu_desktop_point(const char *filename)
{
    const char prefix[] = "ubuntu-26.04";
    if (strncmp(filename, prefix, sizeof prefix - 1)) return -1;
    const char *suffix = filename + sizeof prefix - 1;
    int point = 0;
    if (*suffix == '.') {
        size_t digits = strspn(++suffix, "0123456789");
        if (!digits || digits > 6) return -1;
        point = atoi(suffix);
        suffix += digits;
    }
    return strcmp(suffix, "-desktop-" IP_DEB_ARCH_A ".iso") ? -1 : point;
}

typedef struct {
    int64_t windows, ubuntu;
    int ubuntu_point;
} CachedImages;

static inline void image_cache_entry(CachedImages *images, const char *name, int64_t modified)
{
    if (strspn(name, "0123456789abcdef") == 64 && !strcmp(name + 64, ".esd")) {
        if (modified > images->windows) images->windows = modified;
        return;
    }
    int point = ubuntu_desktop_point(name);
    if (point > images->ubuntu_point || (point == images->ubuntu_point && modified > images->ubuntu)) {
        images->ubuntu_point = point;
        images->ubuntu = modified;
    }
}
