#include "ubuntu_media.h"
#include "ubuntu_archive.h"
#include "prefetch_build_deps.h"
#include "image_download.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define MEDIA_WIDE(s) L##s
#define MEDIA_TEXT(s) MEDIA_WIDE(s)
#define MEDIA_FORMAT swprintf
#define MEDIA_OPEN(path) _wfopen(path, L"rb")
#define MEDIA_PREFIX L"%ls"
#define MEDIA_ARCH L"%hs"
#else
#define MEDIA_TEXT(s) s
#define MEDIA_FORMAT snprintf
#define MEDIA_OPEN(path) fopen(path, "rb")
#define MEDIA_PREFIX "%s"
#define MEDIA_ARCH "%s"
#endif

#if IP_IS_ARM64
#define UBUNTU_RELEASE_URL "https://cdimage.ubuntu.com/ubuntu/releases/26.04/release/"
#else
#define UBUNTU_RELEASE_URL "https://releases.ubuntu.com/26.04/"
#endif

int ubuntu_fetch_iso(const sqfs_path_char *cache, const sqfs_path_char *temp, sqfs_path_char *path)
{
    sqfs_path_char sums[UBUNTU_ARCHIVE_PATH];
    if (ubuntu_archive_join(sums, temp, "SHA256SUMS") ||
        prefetch_http_download(MEDIA_TEXT(UBUNTU_RELEASE_URL "SHA256SUMS"), sums)) return -1;
    FILE *file = MEDIA_OPEN(sums);
    if (!file) return -1;
    const char prefix[] = "ubuntu-26.04";
    char line[512], name[128], hash[65], url[256];
    int latest = -1;
    while (fgets(line, sizeof line, file)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strspn(line, "0123456789abcdef") != 64 || line[64] != ' ' ||
            (line[65] != '*' && line[65] != ' ')) continue;
        const char *filename = line + 66;
        if (strncmp(filename, prefix, sizeof prefix - 1) || strlen(filename) >= sizeof name) continue;
        const char *suffix = filename + sizeof prefix - 1;
        int point = 0;
        if (*suffix == '.') {
            size_t digits = strspn(++suffix, "0123456789");
            if (!digits || digits > 6) continue;
            point = atoi(suffix);
            suffix += digits;
        }
        if (strcmp(suffix, "-desktop-" IP_DEB_ARCH_A ".iso") || point <= latest) continue;
        latest = point;
        memcpy(name, filename, strlen(filename) + 1);
        memcpy(hash, line, 64);
        hash[64] = 0;
    }
    int failed = ferror(file);
    fclose(file);
    if (failed || latest < 0 || ubuntu_archive_join(path, cache, name)) return -1;
    snprintf(url, sizeof url, UBUNTU_RELEASE_URL "%s", name);
    return image_download(path, hash, 0, url, 1);
}

#define BOOT_DIR "/boot/"
#define KERNEL_FILE "vmlinuz-"
#define INITRD_FILE "initrd.img-"
#define DPKG_STATUS "/var/lib/dpkg/status"

enum { BOOT_KERNEL = 1, BOOT_INITRD = 2 };

typedef struct boot_pair {
    char version[UBUNTU_KERNEL_VERSION_SIZE];
    unsigned files;
    struct boot_pair *next;
} boot_pair_t;

typedef struct {
    boot_pair_t *pairs;
    char default_kernel[UBUNTU_KERNEL_VERSION_SIZE];
    char default_initrd[UBUNTU_KERNEL_VERSION_SIZE];
    sqfs_entry_t package_status;
} media_scan_t;

static int valid_version(const char *version)
{
    return version[0] >= '0' && version[0] <= '9' &&
        strlen(version) < UBUNTU_KERNEL_VERSION_SIZE &&
        version[strspn(version, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz.-+_")] == '\0';
}

static void read_boot_link(const sqfs_entry_t *entry, const char *prefix, char *version)
{
    const char *target = entry->symlink_target;
    size_t length = entry->symlink_target_size;
    size_t dir_length = sizeof(BOOT_DIR) - 1;
    size_t prefix_length = strlen(prefix);
    if (!target) return;
    if (length >= dir_length && memcmp(target, BOOT_DIR, dir_length) == 0) {
        target += dir_length;
        length -= dir_length;
    }
    if (length <= prefix_length ||
        length - prefix_length >= UBUNTU_KERNEL_VERSION_SIZE ||
        memcmp(target, prefix, prefix_length) != 0) return;
    target += prefix_length;
    length -= prefix_length;
    if (memchr(target, '\0', length)) return;
    memcpy(version, target, length);
    version[length] = '\0';
    if (!valid_version(version)) version[0] = '\0';
}

static int scan_media_entry(const sqfs_entry_t *entry, void *context)
{
    media_scan_t *scan = context;
    if (strncmp(entry->path, BOOT_DIR, sizeof(BOOT_DIR) - 1) == 0) {
        const char *name = entry->path + sizeof(BOOT_DIR) - 1;
        const char *version;
        unsigned file;
        if (entry->type == SQFS_SYM_TYPE || entry->type == SQFS_ESYM_TYPE) {
            if (strcmp(name, "vmlinuz") == 0)
                read_boot_link(entry, KERNEL_FILE, scan->default_kernel);
            else if (strcmp(name, "initrd.img") == 0)
                read_boot_link(entry, INITRD_FILE, scan->default_initrd);
            return 0;
        }
        if ((entry->type != SQFS_REG_TYPE && entry->type != SQFS_EREG_TYPE) || !entry->size)
            return 0;
        if (strncmp(name, KERNEL_FILE, sizeof(KERNEL_FILE) - 1) == 0) {
            version = name + sizeof(KERNEL_FILE) - 1;
            file = BOOT_KERNEL;
        } else if (strncmp(name, INITRD_FILE, sizeof(INITRD_FILE) - 1) == 0) {
            version = name + sizeof(INITRD_FILE) - 1;
            file = BOOT_INITRD;
        } else return 0;
        if (!valid_version(version)) return 0;

        boot_pair_t *pair = scan->pairs;
        while (pair && strcmp(pair->version, version) != 0) pair = pair->next;
        if (!pair) {
            pair = calloc(1, sizeof(*pair));
            if (!pair) return -1;
            strcpy(pair->version, version);
            pair->next = scan->pairs;
            scan->pairs = pair;
        }
        pair->files |= file;
    } else if ((entry->type == SQFS_REG_TYPE || entry->type == SQFS_EREG_TYPE) &&
               entry->size && strcmp(entry->path, DPKG_STATUS) == 0) {
        scan->package_status = *entry;
        scan->package_status.path = DPKG_STATUS;
    }
    return 0;
}

static int validate_release(const sqfs_path_char *root, const char *arch, const char **error)
{
    sqfs_path_char path[2048];
    size_t capacity = sizeof(path) / sizeof(path[0]);
    int length = MEDIA_FORMAT(path, capacity,
        MEDIA_PREFIX MEDIA_TEXT("/dists/") MEDIA_TEXT(UBUNTU_CODENAME) MEDIA_TEXT("/Release"), root);
    FILE *release = length < 0 || (size_t)length >= capacity ? NULL : MEDIA_OPEN(path);
    if (!release) {
        *error = "Ubuntu 26.04 LTS release metadata is missing from the ISO.";
        return -1;
    }
    int ubuntu = 0, resolute = 0, matches_arch = 0;
    char line[256];
    while (fgets(line, sizeof(line), release)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "Origin: Ubuntu") == 0) ubuntu = 1;
        if (strcmp(line, "Codename: " UBUNTU_CODENAME) == 0) resolute = 1;
        if (strncmp(line, "Architectures:", sizeof("Architectures:") - 1) == 0) {
            const char *start = line + sizeof("Architectures:") - 1;
            while (*start) {
                start += strspn(start, " \t");
                size_t size = strcspn(start, " \t");
                if (strlen(arch) == size && strncmp(start, arch, size) == 0) matches_arch = 1;
                start += size;
            }
        }
    }
    int read_error = ferror(release);
    fclose(release);
    if (read_error || !ubuntu || !resolute) {
        *error = "The ISO does not contain Ubuntu 26.04 LTS release metadata.";
        return -1;
    }
    if (!matches_arch) {
        *error = "The Ubuntu ISO architecture does not match this host's guest architecture.";
        return -1;
    }
    length = MEDIA_FORMAT(path, capacity,
        MEDIA_PREFIX MEDIA_TEXT("/dists/") MEDIA_TEXT(UBUNTU_CODENAME)
        MEDIA_TEXT("/main/binary-") MEDIA_ARCH MEDIA_TEXT("/Packages"),
        root, arch);
    FILE *packages = length < 0 || (size_t)length >= capacity ? NULL : MEDIA_OPEN(path);
    if (!packages) {
        *error = "The Ubuntu ISO is missing its architecture-specific package index.";
        return -1;
    }
    fclose(packages);
    return 0;
}

int ubuntu_media_open(const sqfs_path_char *root, const char *arch,
                      ubuntu_media_t *media, const char **error)
{
    memset(media, 0, sizeof(*media));
    if (validate_release(root, arch, error) != 0) return -1;

    sqfs_path_char path[2048];
    size_t capacity = sizeof(path) / sizeof(path[0]);
    int length = MEDIA_FORMAT(path, capacity,
        MEDIA_PREFIX MEDIA_TEXT("/casper/minimal.squashfs"), root);
    sqfs_ctx_t *rootfs = length < 0 || (size_t)length >= capacity ? NULL : sqfs_open(path);
    if (!rootfs) {
        *error = "Could not read casper/minimal.squashfs from the Ubuntu Desktop ISO.";
        return -1;
    }

    media_scan_t scan = {0};
    int walk_result = sqfs_walk(rootfs, scan_media_entry, &scan);
    const char *preferred = scan.default_kernel[0] ? scan.default_kernel : scan.default_initrd;
    unsigned matches = 0;
    while (scan.pairs) {
        boot_pair_t *pair = scan.pairs;
        scan.pairs = pair->next;
        if (pair->files == (BOOT_KERNEL | BOOT_INITRD) &&
            (!*preferred || strcmp(pair->version, preferred) == 0)) {
            strcpy(media->kernel_version, pair->version);
            matches++;
        }
        free(pair);
    }
    if (walk_result != 0) {
        *error = "Could not inspect the Ubuntu Desktop root filesystem.";
    } else if ((scan.default_kernel[0] && scan.default_initrd[0] &&
                strcmp(scan.default_kernel, scan.default_initrd) != 0) || matches != 1) {
        *error = "The Ubuntu Desktop root filesystem has no unambiguous kernel and initrd pair.";
    } else if (!scan.package_status.size) {
        *error = "The Ubuntu Desktop root filesystem is missing its installed package database.";
    } else {
        media->rootfs = rootfs;
        media->package_status = scan.package_status;
        return 0;
    }
    sqfs_close(rootfs);
    return -1;
}
