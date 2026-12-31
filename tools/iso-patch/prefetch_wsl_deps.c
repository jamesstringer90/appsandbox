#include "prefetch_wsl_deps.h"
#include "engine/log.h"
#include "target_arch.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <wchar.h>
#define WSL_TEXT_LITERAL(s) L##s
#define WSL_TEXT(s) WSL_TEXT_LITERAL(s)
#else
#define WSL_TEXT(s) s
#endif

#define WSL_FEED "https://pkgs.dev.azure.com/shine-oss/13eb32df-d33f-470f-b930-499535a958b4" \
    "/_packaging/7925a3a1-b93c-4977-8a97-5b877bf2068b/nuget/v3/flat2"
#define D3D_VER "1.611.1-81528511"
#ifdef _WIN32
#define DXCORE_VER "10.0.26100.1-240331-1435.ge-release"
#endif
#if IP_IS_ARM64
#define D3D_LIBDIR "arm64"
#else
#define D3D_LIBDIR "x64"
#endif

int ubuntu_prefetch_wsl_deps(const sqfs_path_char *out_dir, const sqfs_path_char *temporary,
                            ubuntu_tar_t tar, ubuntu_prefetch_download_t download)
{
    static const struct {
        const char *name;
        const sqfs_path_char *url;
        const char *files[2];
        const char *destinations[2];
    } packages[] = {
        { "direct3d", WSL_TEXT(WSL_FEED "/microsoft.direct3d.linux/" D3D_VER
           "/microsoft.direct3d.linux." D3D_VER ".nupkg"),
          { "build/native/lib/" D3D_LIBDIR "/libd3d12.so",
            "build/native/lib/" D3D_LIBDIR "/libd3d12core.so" },
          { "libd3d12.so", "libd3d12core.so" } },
#ifdef _WIN32
        { "dxcore", WSL_TEXT(WSL_FEED "/microsoft.dxcore.linux." IP_DEB_ARCH_A "fre/" DXCORE_VER
           "/microsoft.dxcore.linux." IP_DEB_ARCH_A "fre." DXCORE_VER ".nupkg"),
          { "build/native/lib/libDXCore.so", NULL },
          { "libdxcore.so", NULL } },
#endif
    };
    for (size_t i = 0; i < sizeof(packages) / sizeof(packages[0]); ++i) {
        sqfs_path_char archive[UBUNTU_ARCHIVE_PATH], extracted[UBUNTU_ARCHIVE_PATH];
        char name[64];
        snprintf(name, sizeof(name), "%s.nupkg", packages[i].name);
        if (ubuntu_archive_join(archive, temporary, name) != 0 ||
            ubuntu_archive_join(extracted, temporary, packages[i].name) != 0 ||
            ubuntu_archive_mkdir(extracted) != 0) return -1;
        LOG_I("wsl-deps: downloading %s", packages[i].name);
        if (download(packages[i].url, archive) != 0 || tar(archive, extracted, 0, NULL) != 0) return -1;
        for (size_t j = 0; j < 2 && packages[i].files[j]; ++j) {
            sqfs_path_char source[UBUNTU_ARCHIVE_PATH], destination[UBUNTU_ARCHIVE_PATH];
            if (ubuntu_archive_join(source, extracted, packages[i].files[j]) != 0 ||
                ubuntu_archive_join(destination, out_dir, packages[i].destinations[j]) != 0 ||
                ubuntu_archive_copy(source, destination) != 0) return -1;
        }
    }
    LOG_I("wsl-deps: OK");
    return 0;
}

#ifdef _WIN32
int do_prefetch_wsl_deps(const wchar_t *out_dir)
{
    wchar_t temporary[UBUNTU_ARCHIVE_PATH];
    if (ubuntu_archive_mkdirs(out_dir) != 0 || ubuntu_archive_temp_dir(temporary) != 0) return -1;
    int rc = ubuntu_prefetch_wsl_deps(out_dir, temporary, ubuntu_windows_tar, prefetch_http_download);
    ubuntu_archive_remove_tree(temporary);
    return rc;
}
#endif
