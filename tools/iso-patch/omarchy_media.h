#pragma once

#include "ubuntu_root.h"
#include "ubuntu_archive.h"

#if IP_IS_ARM64
#define OMARCHY_ARCH "aarch64"
#else
#define OMARCHY_ARCH "x86_64"
#endif
#define OMARCHY_BOOT "arch/boot/" OMARCHY_ARCH "/"
#define OMARCHY_ROOT "arch/" OMARCHY_ARCH "/omarchy-root.sfs"
#define OMARCHY_INODES 1048576

int omarchy_resolve_iso(const sqfs_path_char *cache, const sqfs_path_char *temp,
                        const sqfs_path_char *input, sqfs_path_char *path);
int omarchy_stage_root(ext4_writer_t *root, const sqfs_path_char *media, const sqfs_path_char *cache,
                       const sqfs_path_char *temp, ubuntu_tar_t tar, const char *uuid,
                       enum UbuntuBootBackend backend, ubuntu_stage_checkpoint_t checkpoint);
