#ifndef PREFETCH_REPO_H
#define PREFETCH_REPO_H

#include "prefetch_build_deps.h"

int ubuntu_prefetch_mesa(const sqfs_path_char *client, const char *tag,
                         const sqfs_path_char *out_dir, int allow_main,
                         ubuntu_prefetch_download_t download, ubuntu_prefetch_hash_t hash);

#ifdef _WIN32
#include <windows.h>

int do_prefetch_repo(const wchar_t *tag, const wchar_t *mesa_tag,
                     const wchar_t *dxgkrnl_tag, const wchar_t *cache_dir,
                     const wchar_t *out_dir, int omarchy);

#endif

#endif
