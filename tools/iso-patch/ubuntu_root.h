#ifndef ASB_UBUNTU_ROOT_H
#define ASB_UBUNTU_ROOT_H

#include "engine/ext4.h"
#include "ubuntu_media.h"

typedef void (*ubuntu_progress_t)(int percent, const char *step);
typedef void (*ubuntu_stage_checkpoint_t)(void);

enum LinuxDistribution { LINUX_UBUNTU, LINUX_OMARCHY };

enum UbuntuBootBackend { UBUNTU_BOOT_HYPERV = 0, UBUNTU_BOOT_VIRTIO = 1, UBUNTU_BOOT_QEMU = 2 };

int ubuntu_root_mkdirs(ext4_writer_t *writer, const char *path);
int ubuntu_ingest_rootfs(ext4_writer_t *writer, sqfs_ctx_t *rootfs, ubuntu_progress_t progress);
int ubuntu_write_boot_config(ext4_writer_t *writer, const char *kernel, int virtio);
int ubuntu_install_firstboot(ext4_writer_t *writer, int virtio, enum LinuxDistribution distro);
unsigned char *ubuntu_read_file(const sqfs_path_char *source, size_t limit, size_t *size);
int ubuntu_stage_file(ext4_writer_t *ew, const sqfs_path_char *source, const char *target,
                       ubuntu_stage_checkpoint_t checkpoint);
int ubuntu_stage_tree(ext4_writer_t *ew, const sqfs_path_char *source, const char *target,
                       ubuntu_stage_checkpoint_t checkpoint);
int ubuntu_stage_iso_apt(ext4_writer_t *ew, const sqfs_path_char *root, ubuntu_stage_checkpoint_t checkpoint);
int ubuntu_stage_manifest(ext4_writer_t *ew, const sqfs_path_char *manifest, int require_account,
                          ubuntu_stage_checkpoint_t checkpoint);
int ubuntu_efi_redirect(const char *root_uuid, char *buffer, size_t capacity);

#endif
