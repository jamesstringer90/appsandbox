#include "omarchy_media.h"
#include "image_cache.h"
#include "image_download.h"
#include "prefetch_build_deps.h"
#include "ubuntu_archive.h"
#include "engine/log.h"
#include <limits.h>
#include <time.h>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define OMARCHY_ISOS "https://iso.omarchy.org/"
#define OMARCHY_REPO "https://pkgs.omarchy.org/stable/" OMARCHY_ARCH "/"
#if IP_IS_ARM64
#define OMARCHY_EXTRA "https://arm-stable-mirror.omarchy.org/aarch64/extra/"
#else
#define OMARCHY_EXTRA "https://stable-mirror.omarchy.org/extra/os/x86_64/"
#endif

static int fetch_metadata(const char *url, const sqfs_path_char *temp, const char *name, sqfs_path_char *path)
{
    if (ubuntu_archive_join(path, temp, name)) return -1;
#ifdef _WIN32
    wchar_t wide[512];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, url, -1, wide, ARRAYSIZE(wide))) return -1;
    return prefetch_http_download(wide, path);
#else
    return prefetch_http_download(url, path);
#endif
}

static int release_metadata(const sqfs_path_char *temp, const sqfs_path_char *input,
                            char name[64], sqfs_path_char *metadata)
{
    char url[128];
    if (input && *input) {
#ifdef _WIN32
        const wchar_t *base = input + wcslen(input);
        while (base > input && base[-1] != '\\' && base[-1] != '/') --base;
        if (!WideCharToMultiByte(CP_UTF8, 0, base, -1, name, 64, NULL, NULL)) name[0] = 0;
#else
        const char *base = strrchr(input, '/');
        snprintf(name, 64, "%s", base ? base + 1 : input);
#endif
        if (omarchy_iso_point(name) >= 0) {
            snprintf(url, sizeof(url), OMARCHY_ISOS "%s.buildinfo", name);
            return fetch_metadata(url, temp, "omarchy.buildinfo", metadata);
        }
        if (!strncmp(name, "omarchy-", 8)) {
            LOG_E("Expected an official Omarchy " OMARCHY_SERIES ".x ISO for %s", OMARCHY_ARCH);
            return -1;
        }
    }
    sqfs_path_char index[UBUNTU_ARCHIVE_PATH];
    if (fetch_metadata("https://api.github.com/repos/omacom/omarchy/git/matching-refs/tags/v" OMARCHY_SERIES ".",
                       temp, "omarchy-tags.json", index)) return -1;
    size_t size;
    char *tags = (char *)ubuntu_read_file(index, 1 << 20, &size);
    if (!tags) return -1;
    const char prefix[] = "\"refs/tags/v";
    int result = -1, before = INT_MAX;
    for (;;) {
        int latest = -1;
        const char *p = tags;
        while ((p = strstr(p, prefix)) != NULL) {
            p += sizeof(prefix) - 1;
            const char *end = strchr(p, '"');
            if (!end) break;
            size_t length = (size_t)(end - p);
            if (length < 64) {
                memcpy(name, p, length);
                name[length] = 0;
                int point = image_release_point(name, OMARCHY_SERIES ".", "");
                if (point < before && point > latest) latest = point;
            }
            p = end + 1;
        }
        if (latest < 0) break;
        snprintf(name, 64, "omarchy-" OMARCHY_SERIES ".%d" OMARCHY_ISO_SUFFIX, latest);
        snprintf(url, sizeof(url), OMARCHY_ISOS "%s.buildinfo", name);
        result = fetch_metadata(url, temp, "omarchy.buildinfo", metadata);
        if (result != 404 && result != 410) break;
        before = latest;
    }
    free(tags);
    if (result) LOG_E("Cannot find stable Omarchy " OMARCHY_SERIES ".x media for %s", OMARCHY_ARCH);
    return result;
}

static int read_hash(const char *text, const char *key, char digest[65])
{
    const char *p = strstr(text, key);
    if (!p) return -1;
    p += strlen(key);
    if (strspn(p, "0123456789abcdef") != 64 || (p[64] && p[64] != '\n' && p[64] != '\r')) return -1;
    memcpy(digest, p, 64);
    digest[64] = 0;
    return 0;
}

static int repository_index(const sqfs_path_char *cache, const sqfs_path_char *temp,
                            const char *url, const char *name, const char *hash)
{
    char leaf[128], actual[65];
    sqfs_path_char cached[UBUNTU_ARCHIVE_PATH], path[UBUNTU_ARCHIVE_PATH];
    snprintf(leaf, sizeof(leaf), "omarchy-%s-%s.db", name, hash);
    if (ubuntu_archive_join(cached, cache, leaf)) return -1;
    snprintf(leaf, sizeof(leaf), "%s.db", name);
    if (ubuntu_archive_join(path, temp, leaf)) return -1;
    if (!prefetch_sha256_file(cached, actual) && !strcmp(hash, actual))
        return ubuntu_archive_copy(cached, path);
    if (fetch_metadata(url, temp, leaf, path) || prefetch_sha256_file(path, actual)) return -1;
    if (!strcmp(hash, actual)) {
        if (ubuntu_archive_copy(path, cached)) LOG_W("Cannot cache Omarchy %s", leaf);
    } else {
        LOG_W("Omarchy %s has advanced since ISO creation, checking individual packages", leaf);
    }
    return 0;
}

int omarchy_resolve_iso(const sqfs_path_char *cache, const sqfs_path_char *temp,
                        const sqfs_path_char *input, sqfs_path_char *path)
{
    char name[64], url[128], hash[65], extra[65];
    sqfs_path_char metadata[UBUNTU_ARCHIVE_PATH];
    int result = release_metadata(temp, input, name, metadata);
    if (result) return result;
    size_t size;
    char *info = (char *)ubuntu_read_file(metadata, 16384, &size);
    if (!info) return -1;
    int valid = strstr(info, "\nchannel=stable\n") && strstr(info, "\narch=" OMARCHY_ARCH "\n") &&
        !read_hash(info, "\nsha256=", hash) && !read_hash(info, "\ndb " OMARCHY_EXTRA "extra.db ", extra);
#if defined(_WIN32) && IP_IS_ARM64
    char kernel_db[65];
    valid = valid && !read_hash(info, "\ndb " OMARCHY_REPO "omarchy.db ", kernel_db);
#endif
    free(info);
    if (!valid) {
        LOG_E("Invalid stable release metadata for %s", name);
        return -1;
    }
    LOG_I("Omarchy media: %s", name);
    if (input && *input) {
        char digest[65];
        if (prefetch_sha256_file(input, digest) || strcmp(digest, hash)) {
            LOG_E("Expected the official %s image", name);
            return -1;
        }
    } else {
        if (ubuntu_archive_join(path, cache, name)) return -1;
        snprintf(url, sizeof(url), OMARCHY_ISOS "%s", name);
        int rc = image_download(path, hash, 0, url, 1);
        if (rc) return rc;
    }
#if defined(_WIN32) && IP_IS_ARM64
    if (repository_index(cache, temp, OMARCHY_REPO "omarchy.db", "omarchy", kernel_db)) return -1;
#endif
    return repository_index(cache, temp, OMARCHY_EXTRA "extra.db", "extra", extra);
}

static int fetch_package(const sqfs_path_char *cache, const sqfs_path_char *temp, ubuntu_tar_t tar,
                         const char *repo, const char *db, const char *name, const char *version,
                         sqfs_path_char *path, char filename[160])
{
    sqfs_path_char archive[UBUNTU_ARCHIVE_PATH], directory[UBUNTU_ARCHIVE_PATH], desc[UBUNTU_ARCHIVE_PATH];
    char pattern[128], hash[65], url[320], leaf[160];
    snprintf(pattern, sizeof(pattern), "%s-[0-9]*/desc", name);
    if (ubuntu_archive_join(archive, temp, db) || ubuntu_archive_join(directory, temp, name) ||
        ubuntu_archive_mkdir(directory) || tar(archive, directory, 1, pattern) ||
        ubuntu_archive_join(desc, directory, "desc")) return -1;
    size_t size;
    char *text = (char *)ubuntu_read_file(desc, 65536, &size);
    if (!text) return -1;
    char package[64], release[96], arch[32];
    const char *file = strstr(text, "%FILENAME%\n"), *pkg = strstr(text, "%NAME%\n");
    const char *ver = strstr(text, "%VERSION%\n"), *cpu = strstr(text, "%ARCH%\n");
    int valid = file && pkg && ver && cpu &&
        sscanf(file, "%%FILENAME%%\n%159s", filename) == 1 &&
        sscanf(pkg, "%%NAME%%\n%63s", package) == 1 && !strcmp(package, name) &&
        sscanf(ver, "%%VERSION%%\n%95s", release) == 1 && (!version || !strcmp(version, release)) &&
        sscanf(cpu, "%%ARCH%%\n%31s", arch) == 1 && (!strcmp(arch, OMARCHY_ARCH) || !strcmp(arch, "any")) &&
        !read_hash(text, "\n%SHA256SUM%\n", hash);
    free(text);
    if (!valid || release[strspn(release, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.:_+-")]) return -1;
    int n = snprintf(leaf, sizeof(leaf), "%s-%s-%s.pkg.tar.", name, release, arch);
    if (n < 0 || (size_t)n >= sizeof(leaf) || strncmp(filename, leaf, n) ||
        (strcmp(filename + n, "xz") && strcmp(filename + n, "zst"))) return -1;
    strcpy(leaf, filename);
    for (char *p = leaf; *p; ++p) if (*p == ':') *p = '_';
    if (ubuntu_archive_join(path, cache, leaf)) return -1;
    snprintf(url, sizeof(url), "%s%s", repo, filename);
    LOG_I("Omarchy package: %s", filename);
    int result = image_download(path, hash, 0, url, 1);
#if !IP_IS_ARM64
    if (result == 404 || result == 410) {
        snprintf(url, sizeof(url), "https://archive.archlinux.org/packages/%c/%s/%s", name[0], name, filename);
        result = image_download(path, hash, 0, url, 1);
    }
#endif
    if (result) image_download_error(result, filename);
    return result;
}

static int stage_marker(ext4_writer_t *root, const sqfs_path_char *media, ubuntu_stage_checkpoint_t checkpoint)
{
    sqfs_path_char path[UBUNTU_ARCHIVE_PATH];
    if (ubuntu_archive_join(path, media, "boot/grub/grub.cfg")) return -1;
    size_t size;
    char *grub = (char *)ubuntu_read_file(path, 1 << 20, &size);
    if (!grub) return -1;
    char id[64], marker[80];
    const char *arg = strstr(grub, "archisosearchuuid=");
    int valid = arg && sscanf(arg, "archisosearchuuid=%63[0-9-]", id) == 1;
    free(grub);
    if (!valid) return -1;
    snprintf(marker, sizeof(marker), "/boot/%s.uuid", id);
    if (ubuntu_archive_join(path, media, marker + 1)) return -1;
    return ubuntu_stage_file(root, path, marker, checkpoint);
}

static int stage_image(ext4_writer_t *root, const sqfs_path_char *path)
{
    const void *data = NULL;
    uint64_t size = 0;
#ifdef _WIN32
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER length;
    if (GetFileSizeEx(file, &length) && length.QuadPart > 0) {
        HANDLE mapping = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
        if (mapping) {
            size = length.QuadPart;
            data = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
            CloseHandle(mapping);
        }
    }
    CloseHandle(file);
#else
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0) {
        size = st.st_size;
        data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (data == MAP_FAILED) data = NULL;
    }
    close(fd);
#endif
    if (!data) return -1;
    int result = ext4_writer_add_file(root, "/opt/appsandbox/omarchy-root.sfs", 0644, 0, 0,
                                      (uint32_t)time(NULL), data, size);
#ifdef _WIN32
    UnmapViewOfFile(data);
#else
    munmap((void *)data, size);
#endif
    return result;
}

#if defined(_WIN32) && IP_IS_ARM64
static int stage_hyperv_storage(ext4_writer_t *root, const wchar_t *media, const wchar_t *cache,
                                const wchar_t *temp, ubuntu_tar_t tar, ubuntu_stage_checkpoint_t checkpoint)
{
    wchar_t path[MAX_PATH], source[MAX_PATH], system[MAX_PATH], command[2048];
    if (ubuntu_archive_join(path, media, "arch/pkglist." OMARCHY_ARCH ".txt")) return -1;
    size_t size;
    char *list = (char *)ubuntu_read_file(path, 1 << 20, &size);
    if (!list) return -1;
    char version[96], filename[160];
    const char *entry = strstr(list, "\nlinux-omarchy ");
    int found = entry && sscanf(entry, "\nlinux-omarchy %95s", version) == 1;
    free(list);
    if (!found ||
        fetch_package(cache, temp, tar, OMARCHY_REPO, "omarchy.db", "linux-omarchy", version, path, filename)) {
        LOG_E("Cannot resolve the exact Omarchy kernel package for this ISO");
        return -1;
    }
    UINT length = GetSystemDirectoryW(system, MAX_PATH);
    if (!length || length >= MAX_PATH) return -1;
    char expected[65], actual[65];
    if (swprintf_s(command, ARRAYSIZE(command),
        L"\"%ls\\tar.exe\" -xf \"%ls\" -C \"%ls\" --strip-components=4 usr/lib/modules/*/vmlinuz",
        system, path, temp) < 0 || ubuntu_run_windows_command(command) ||
        ubuntu_archive_join(source, temp, "vmlinuz") || prefetch_sha256_file(source, actual) ||
        ubuntu_archive_join(source, media, OMARCHY_BOOT "vmlinuz-linux-omarchy") ||
        prefetch_sha256_file(source, expected) || strcmp(actual, expected)) {
        LOG_E("Omarchy storage modules do not match the ISO kernel");
        return -1;
    }
    if (swprintf_s(command, ARRAYSIZE(command),
        L"\"%ls\\tar.exe\" -xf \"%ls\" -C \"%ls\" --strip-components=7 "
        L"usr/lib/modules/*/kernel/drivers/hv/hv_vmbus.ko.zst "
        L"usr/lib/modules/*/kernel/drivers/scsi/scsi_transport_fc.ko.zst "
        L"usr/lib/modules/*/kernel/drivers/scsi/hv_storvsc.ko.zst",
        system, path, temp) < 0 || ubuntu_run_windows_command(command)) return -1;
    const char *modules[] = { "hv_vmbus.ko.zst", "scsi_transport_fc.ko.zst", "hv_storvsc.ko.zst" };
    for (size_t i = 0; i < sizeof(modules) / sizeof(*modules); ++i) {
        char target[64];
        snprintf(target, sizeof(target), "/boot/%s", modules[i]);
        if (ubuntu_archive_join(source, temp, modules[i]) || ubuntu_stage_file(root, source, target, checkpoint)) return -1;
    }
    return 0;
}
#endif

int omarchy_stage_root(ext4_writer_t *root, const sqfs_path_char *media, const sqfs_path_char *cache,
                       const sqfs_path_char *temp, ubuntu_tar_t tar, const char *uuid,
                       enum UbuntuBootBackend backend, ubuntu_stage_checkpoint_t checkpoint)
{
    static const struct { const char *source, *destination; } boot[] = {
        { OMARCHY_BOOT "vmlinuz-linux-omarchy", "/boot/vmlinuz-linux-omarchy" },
        { OMARCHY_BOOT "initramfs-linux-omarchy.img", "/boot/initramfs-linux-omarchy.img" }
    };
    sqfs_path_char path[UBUNTU_ARCHIVE_PATH];
    char grub[1536], fstab[256];
    const char *extra = "";
#if defined(_WIN32) && IP_IS_ARM64
    if (backend == UBUNTU_BOOT_HYPERV) {
        if (stage_hyperv_storage(root, media, cache, temp, tar, checkpoint)) return -1;
        extra = " newc:hv_vmbus.ko.zst:/boot/hv_vmbus.ko.zst"
                " newc:scsi_transport_fc.ko.zst:/boot/scsi_transport_fc.ko.zst"
                " newc:hv_storvsc.ko.zst:/boot/hv_storvsc.ko.zst";
    }
#endif
    int ng = snprintf(grub, sizeof(grub),
        "set timeout=0\nmenuentry 'Omarchy' {\n search --fs-uuid --set=root %s\n"
        " linux /boot/vmlinuz-linux-omarchy root=UUID=%s rw console=tty0 console=%s "
        "disablehooks=archiso,archiso_loop_mnt,archiso_pxe_common,archiso_pxe_nbd,archiso_pxe_http,archiso_pxe_nfs,plymouth "
        "rdinit=/appsandbox-init\n initrd /boot/initramfs-linux-omarchy.img "
        "newc:appsandbox-init:/opt/appsandbox/omarchy/appsandbox-init "
        "newc:hooks/appsandbox:/opt/appsandbox/omarchy/hooks/appsandbox%s\n}\n",
        uuid, uuid, backend == UBUNTU_BOOT_QEMU ? "hvc0" : IP_SERIAL_A ",115200n8", extra);
    int nf = snprintf(fstab, sizeof(fstab), "UUID=%s / ext4 rw,relatime 0 1\nLABEL=ESP /boot/efi vfat umask=0077 0 2\n", uuid);
    uint32_t now = (uint32_t)time(NULL);
    if (ng < 0 || (size_t)ng >= sizeof(grub) || nf < 0 || (size_t)nf >= sizeof(fstab) ||
        ubuntu_root_mkdirs(root, "/boot/grub") || ubuntu_root_mkdirs(root, "/boot/efi") ||
        ubuntu_root_mkdirs(root, "/opt/appsandbox") || ubuntu_root_mkdirs(root, "/etc") ||
        stage_marker(root, media, checkpoint) ||
        ext4_writer_add_file(root, "/boot/grub/grub.cfg", 0644, 0, 0, now, grub, ng) ||
        ext4_writer_add_file(root, "/opt/appsandbox/fstab", 0644, 0, 0, now, fstab, nf) ||
        ubuntu_archive_join(path, media, OMARCHY_ROOT) || stage_image(root, path)) return -1;
    for (size_t i = 0; i < sizeof(boot) / sizeof(*boot); ++i) {
        if (ubuntu_archive_join(path, media, boot[i].source) ||
            ubuntu_stage_file(root, path, boot[i].destination, checkpoint)) return -1;
    }
    static const char targets[] = "cloud-guest-utils\nllvm21-libs\ndkms\ndirectx-headers\n";
    for (const char *p = targets; *p; ) {
        char name[64], filename[160], target[224];
        size_t length = strcspn(p, "\n");
        if (!length || length >= sizeof(name)) return -1;
        memcpy(name, p, length);
        name[length] = 0;
        p += length + 1;
        if (fetch_package(cache, temp, tar, OMARCHY_EXTRA, "extra.db", name, NULL, path, filename)) {
            LOG_E("Could not resolve Omarchy package %s", name);
            return -1;
        }
        snprintf(target, sizeof(target), "/opt/appsandbox/packages/%s", filename);
        if (ubuntu_stage_file(root, path, target, checkpoint)) return -1;
    }
    return ext4_writer_add_file(root, "/opt/appsandbox/packages/targets", 0644, 0, 0, now, targets, sizeof(targets) - 1);
}
