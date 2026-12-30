#ifndef ASB_UBUNTU_MEDIA_H
#define ASB_UBUNTU_MEDIA_H

#include "engine/squashfs.h"
#include "target_arch.h"

#define UBUNTU_CODENAME "resolute"
#define UBUNTU_KERNEL_VERSION_SIZE 64
#define UBUNTU_ESP_MIB 512
#define UBUNTU_ROOT_LABEL "appsandbox-root"
#define UBUNTU_GRUB_UNSIGNED_POOL "pool/main/g/grub2-unsigned"
#define UBUNTU_GRUB_UNSIGNED_PREFIX "grub-efi-" IP_DEB_ARCH_A "-unsigned_"
#define UBUNTU_GRUB_MONOLITHIC "usr/lib/grub/" IP_GRUB_PLATFORM_A "/monolithic/grub" IP_EFI_SFX_A ".efi"
#define UBUNTU_EFI_BOOT "EFI/BOOT/"
#define UBUNTU_EFI_VENDOR "EFI/ubuntu/"
#define UBUNTU_EFI_FALLBACK "BOOT" IP_EFI_SFX_UP_A ".EFI"
#define UBUNTU_EFI_CONFIG "grub.cfg"
#define UBUNTU_LOCAL_APT "/opt/appsandbox/local-apt"
#define UBUNTU_LOCAL_APT_EXTRAS "/opt/appsandbox/local-apt-extras"

typedef struct {
    sqfs_ctx_t *rootfs;
    char kernel_version[UBUNTU_KERNEL_VERSION_SIZE];
    sqfs_entry_t package_status;
} ubuntu_media_t;

int ubuntu_fetch_iso(const sqfs_path_char *cache, const sqfs_path_char *temp, sqfs_path_char *path);
int ubuntu_media_open(const sqfs_path_char *root, const char *arch,
                      ubuntu_media_t *media, const char **error);

#endif
