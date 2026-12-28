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

#define OMARCHY_SERIES "4.6"
#if IP_IS_ARM64
#define OMARCHY_ISO_SUFFIX "-aarch64.iso"
#else
#define OMARCHY_ISO_SUFFIX "-x86.iso"
#endif

static inline int image_release_point(const char *filename, const char *prefix, const char *suffix)
{
    size_t length = strlen(prefix);
    if (strncmp(filename, prefix, length)) return -1;
    const char *point = filename + length;
    size_t digits = strspn(point, "0123456789");
    if (!digits || digits > 6 || strcmp(point + digits, suffix)) return -1;
    return atoi(point);
}

static inline int ubuntu_desktop_point(const char *filename)
{
    const char prefix[] = "ubuntu-26.04";
    if (strncmp(filename, prefix, sizeof prefix - 1)) return -1;
    const char *tail = filename + sizeof prefix - 1;
    const char suffix[] = "-desktop-" IP_DEB_ARCH_A ".iso";
    return !strcmp(tail, suffix) ? 0 : image_release_point(tail, ".", suffix);
}

static inline int omarchy_iso_point(const char *filename)
{
    return image_release_point(filename, "omarchy-" OMARCHY_SERIES ".", OMARCHY_ISO_SUFFIX);
}

typedef struct {
    int64_t windows, ubuntu, omarchy;
    int ubuntu_point, omarchy_point;
} CachedImages;

static inline void image_cache_entry(CachedImages *images, const char *name, int64_t modified)
{
    if (strspn(name, "0123456789abcdef") == 64 && !strcmp(name + 64, ".esd")) {
        if (modified > images->windows) images->windows = modified;
        return;
    }
    int point = omarchy_iso_point(name);
    if (point > images->omarchy_point || (point == images->omarchy_point && modified > images->omarchy)) {
        images->omarchy_point = point;
        images->omarchy = modified;
        return;
    }
    point = ubuntu_desktop_point(name);
    if (point > images->ubuntu_point || (point == images->ubuntu_point && modified > images->ubuntu)) {
        images->ubuntu_point = point;
        images->ubuntu = modified;
    }
}
