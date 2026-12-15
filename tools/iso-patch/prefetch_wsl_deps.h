#ifndef PREFETCH_WSL_DEPS_H
#define PREFETCH_WSL_DEPS_H

#include "ubuntu_archive.h"
#include "prefetch_build_deps.h"

int ubuntu_prefetch_wsl_deps(const sqfs_path_char *out_dir, const sqfs_path_char *temporary,
                            ubuntu_tar_t tar, ubuntu_prefetch_download_t download);
#ifdef _WIN32
int do_prefetch_wsl_deps(const wchar_t *out_dir);
#endif

#endif
