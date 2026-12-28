#include "ubuntu_archive.h"
#include "ubuntu_client.h"
#include "engine/log.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <wchar.h>
typedef WIN32_FIND_DATAW archive_entry_t;
#define archive_mkdir(path) CreateDirectoryW(path, NULL)
#define archive_copy(source, dest) CopyFileW(source, dest, FALSE)
#define archive_delete DeleteFileW
#else
#include <copyfile.h>
#include <dirent.h>
#include <ftw.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#define archive_mkdir(path) (mkdir(path, 0700) == 0)
#define archive_copy(source, dest) (copyfile(source, dest, NULL, COPYFILE_DATA) == 0)
#define archive_delete unlink
#endif

int ubuntu_archive_join(sqfs_path_char *path, const sqfs_path_char *directory, const char *name)
{
#ifdef _WIN32
    int n = swprintf_s(path, UBUNTU_ARCHIVE_PATH, L"%ls\\%hs", directory, name);
    if (n < 0) return -1;
    for (wchar_t *p = path; *p; ++p)
        if (*p == L'/') *p = L'\\';
#else
    int n = snprintf(path, UBUNTU_ARCHIVE_PATH, "%s/%s", directory, name);
#endif
    return n >= 0 && n < UBUNTU_ARCHIVE_PATH ? 0 : -1;
}

int ubuntu_archive_copy(const sqfs_path_char *source, const sqfs_path_char *destination)
{
    return archive_copy(source, destination) ? 0 : -1;
}

int ubuntu_archive_mkdir(const sqfs_path_char *directory)
{
    return archive_mkdir(directory) ? 0 : -1;
}

#ifdef _WIN32
int ubuntu_archive_mkdirs(const wchar_t *path)
{
    wchar_t buffer[UBUNTU_ARCHIVE_PATH];
    if (wcslen(path) >= UBUNTU_ARCHIVE_PATH) return -1;
    wcscpy_s(buffer, UBUNTU_ARCHIVE_PATH, path);
    wchar_t *part = buffer;
    if (wcslen(buffer) >= 3 && buffer[1] == L':' && buffer[2] == L'\\') part += 3;
    for (; *part; ++part) {
        if (*part == L'\\') {
            *part = 0;
            if (*buffer) CreateDirectoryW(buffer, NULL);
            *part = L'\\';
        }
    }
    if (CreateDirectoryW(buffer, NULL)) return 0;
    DWORD attributes = GetFileAttributesW(buffer);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) ? 0 : -1;
}
#endif

static int source_path(sqfs_path_char *path, const sqfs_path_char *directory)
{
#ifdef _WIN32
    int n = swprintf_s(path, UBUNTU_ARCHIVE_PATH, L"%ls.tar.gz", directory);
#else
    int n = snprintf(path, UBUNTU_ARCHIVE_PATH, "%s.tar.gz", directory);
#endif
    return n >= 0 && n < UBUNTU_ARCHIVE_PATH ? 0 : -1;
}

static int archive_file(const sqfs_path_char *path)
{
#ifdef _WIN32
    DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat file;
    return stat(path, &file) == 0 && S_ISREG(file.st_mode);
#endif
}

#ifdef _WIN32
void ubuntu_archive_remove_tree(const wchar_t *directory)
{
    wchar_t spec[UBUNTU_ARCHIVE_PATH], path[UBUNTU_ARCHIVE_PATH];
    archive_entry_t entry;
    if (ubuntu_archive_join(spec, directory, "*") != 0) return;
    HANDLE find = FindFirstFileW(spec, &entry);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(entry.cFileName, L".") == 0 || wcscmp(entry.cFileName, L"..") == 0) continue;
            if (swprintf_s(path, UBUNTU_ARCHIVE_PATH, L"%ls\\%ls", directory, entry.cFileName) < 0) continue;
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(path);
                else ubuntu_archive_remove_tree(path);
            } else {
                SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(path);
            }
        } while (FindNextFileW(find, &entry));
        FindClose(find);
    }
    RemoveDirectoryW(directory);
}

int ubuntu_archive_temp_dir(wchar_t path[UBUNTU_ARCHIVE_PATH])
{
    wchar_t base[UBUNTU_ARCHIVE_PATH];
    DWORD length = GetTempPathW(UBUNTU_ARCHIVE_PATH, base);
    if (!length || length >= UBUNTU_ARCHIVE_PATH || !GetTempFileNameW(base, L"asb", 0, path)) return -1;
    return DeleteFileW(path) && archive_mkdir(path) ? 0 : -1;
}

int ubuntu_run_windows_command(wchar_t *command)
{
    STARTUPINFOW startup = { sizeof(startup) };
    PROCESS_INFORMATION process = { 0 };
    if (!CreateProcessW(NULL, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &startup, &process)) {
        LOG_E("could not start Windows system tool (%lu)", GetLastError());
        return -1;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return code == 0 ? 0 : -1;
}

int ubuntu_windows_tar(const wchar_t *archive, const wchar_t *directory, int strip_root, const char *member)
{
    wchar_t system[UBUNTU_ARCHIVE_PATH], command[4 * UBUNTU_ARCHIVE_PATH + 64];
    UINT n = GetSystemDirectoryW(system, UBUNTU_ARCHIVE_PATH);
    if (!n || n >= UBUNTU_ARCHIVE_PATH ||
        swprintf_s(command, sizeof(command) / sizeof(command[0]),
                   L"\"%ls\\tar.exe\" -xf \"%ls\" -C \"%ls\"%ls %hs", system, archive, directory,
                   strip_root ? L" --strip-components=1" : L"", member ? member : "") < 0) return -1;
    return ubuntu_run_windows_command(command);
}
#else
static int remove_archive_entry(const char *path, const struct stat *file, int kind, struct FTW *position)
{
    (void)file;
    (void)kind;
    (void)position;
    return remove(path);
}

static void ubuntu_archive_remove_tree(const char *directory)
{
    nftw(directory, remove_archive_entry, 16, FTW_DEPTH | FTW_PHYS);
}
#endif

int ubuntu_archive_valid_tag(const char *tag)
{
    return tag && tag[0] && strlen(tag) < 128 &&
        strspn(tag, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == strlen(tag);
}

static const char *repository_name(ubuntu_source_t source)
{
    return source == UBUNTU_SOURCE_CLIENT ? "appsandbox" : "asb-dxgkrnl";
}

static int cache_path(sqfs_path_char *path, const sqfs_path_char *directory,
                      ubuntu_source_t source, const char *tag)
{
    char name[160];
    if (!ubuntu_archive_valid_tag(tag)) return -1;
    snprintf(name, sizeof(name), "%s-%s.tar.gz", repository_name(source), tag);
    return ubuntu_archive_join(path, directory, name);
}

static int visit_client_sources(const sqfs_path_char *directory, int policy,
                                ubuntu_source_stage_t stage, void *context)
{
    static const struct client_file { const char *source, *destination; } required[] = {
#define CLIENT_SOURCE(path, target) {path, target},
        UBUNTU_CLIENT_SOURCES(CLIENT_SOURCE)
        UBUNTU_CLIENT_UNITS(CLIENT_SOURCE)
        UBUNTU_CLIENT_CONFIG_FILES(CLIENT_SOURCE)
    }, session[] = {
        UBUNTU_CLIENT_SESSION_FILES(CLIENT_SOURCE)
    }, gamepad[] = {
        UBUNTU_CLIENT_GAMEPAD_FILES(CLIENT_SOURCE)
    }, usb[] = {
        UBUNTU_CLIENT_USB_FILES(CLIENT_SOURCE)
    }, gpu[] = {
        UBUNTU_CLIENT_DISPLAY_GPU_FILES(CLIENT_SOURCE)
    }, capture[] = {
        UBUNTU_CLIENT_CAPTURE_FILES(CLIENT_SOURCE)
    }, clipboard[] = {
        UBUNTU_CLIENT_CLIPBOARD_FILES(CLIENT_SOURCE)
    }, transfer[] = {
        UBUNTU_CLIENT_TRANSFER_FILES(CLIENT_SOURCE)
    }, ivshmem[] = {
        UBUNTU_CLIENT_IVSHMEM_FILES(CLIENT_SOURCE)
    }, microphone[] = {
        UBUNTU_CLIENT_MICROPHONE_FILES(CLIENT_SOURCE)
    }, gnome[] = {
        UBUNTU_CLIENT_GNOME_FILES(CLIENT_SOURCE)
    }, pointer[] = {
        UBUNTU_CLIENT_POINTER_FILES(CLIENT_SOURCE)
#undef CLIENT_SOURCE
    };
    static const struct { const struct client_file *files; size_t count; } groups[] = {
#define SOURCE_GROUP(files) { files, sizeof(files) / sizeof(*files) }
        SOURCE_GROUP(required), SOURCE_GROUP(session), SOURCE_GROUP(gpu), SOURCE_GROUP(capture),
        SOURCE_GROUP(clipboard), SOURCE_GROUP(transfer), SOURCE_GROUP(ivshmem),
        SOURCE_GROUP(gnome), SOURCE_GROUP(pointer), SOURCE_GROUP(gamepad), SOURCE_GROUP(microphone), SOURCE_GROUP(usb),
#undef SOURCE_GROUP
    };
    sqfs_path_char path[UBUNTU_ARCHIVE_PATH];
    for (size_t i = 0; i < sizeof(groups) / sizeof(*groups); ++i) {
        if ((policy & UBUNTU_SOURCE_OMARCHY) && (groups[i].files == gnome || groups[i].files == pointer)) continue;
        size_t found = 0;
        for (size_t j = 0; j < groups[i].count; ++j) {
            const struct client_file *entry = &groups[i].files[j];
            if (ubuntu_archive_join(path, directory, entry->source) != 0) return -1;
            if (!archive_file(path)) continue;
            if (stage && stage(context, path, entry->destination, 0) != 0) return -1;
            ++found;
        }
        if (found == groups[i].count) continue;
        if (found || groups[i].files == required || groups[i].files == gnome || (policy & UBUNTU_SOURCE_OMARCHY)) return -1;
        if (groups[i].files == session) continue;
        if ((policy & UBUNTU_SOURCE_REQUIRE_ALL_AGENT_FILES) &&
            groups[i].files != gamepad && groups[i].files != microphone && groups[i].files != usb) return -1;
    }
    return 0;
}

static int valid_source(ubuntu_source_t source, const sqfs_path_char *directory, int policy)
{
    static const char *const drm[] = {
        "tools/linux/asb_drm/Kbuild",
        "tools/linux/asb_drm/dkms.conf",
        "tools/linux/asb_drm/asb_drm_uapi.h",
    };
    static const char *const dxg[] = {
        "src/Kbuild", "src/dkms.conf", "src/dxgmodule.c", "src/include/uapi/misc/d3dkmthk.h",
    };
    const char *const *files = dxg;
    size_t count = sizeof(dxg) / sizeof(*dxg);
    if (source == UBUNTU_SOURCE_CLIENT) {
        if (visit_client_sources(directory, policy, NULL, NULL) != 0) return 0;
        if (policy & UBUNTU_SOURCE_OMARCHY) {
            static const char *const scripts[] = {
                "tools/linux/omarchy/appsandbox-init", "tools/linux/omarchy/hooks/appsandbox",
                "tools/linux/omarchy/setup/firstboot", "tools/linux/omarchy/setup/hyprland-session",
                "tools/linux/omarchy/setup/appsandbox-session.service"
            };
            sqfs_path_char path[UBUNTU_ARCHIVE_PATH];
            for (size_t i = 0; i < sizeof(scripts) / sizeof(*scripts); ++i)
                if (ubuntu_archive_join(path, directory, scripts[i]) || !archive_file(path)) return 0;
        }
        files = drm;
        count = sizeof(drm) / sizeof(*drm) - !(policy & UBUNTU_SOURCE_REQUIRE_ALL_AGENT_FILES);
    }
    for (size_t i = 0; i < count; ++i) {
        sqfs_path_char path[UBUNTU_ARCHIVE_PATH];
        if (ubuntu_archive_join(path, directory, files[i]) != 0 || !archive_file(path)) return 0;
    }
    return 1;
}

int ubuntu_stage_guest_sources(const sqfs_path_char *client, const sqfs_path_char *dxgkrnl,
                               int policy, ubuntu_source_stage_t stage, void *context)
{
    sqfs_path_char path[UBUNTU_ARCHIVE_PATH];
    if (policy & UBUNTU_SOURCE_OMARCHY) {
        if (ubuntu_archive_join(path, client, "tools/linux/omarchy") != 0 ||
            stage(context, path, "omarchy", 1) != 0) return -1;
    }
    if (visit_client_sources(client, policy, stage, context) != 0 ||
        ubuntu_archive_join(path, client, "tools/linux/asb_drm") != 0 ||
        stage(context, path, "asb_drm-src", 1) != 0 ||
        ubuntu_archive_join(path, dxgkrnl, "src") != 0) return -1;
    return stage(context, path, "dxgkrnl-src", 1);
}

int ubuntu_fetch_source(ubuntu_source_t source, const char *tag, const sqfs_path_char *cache,
                        const sqfs_path_char *directory, int policy, int *save_cache,
                        ubuntu_tar_t tar, ubuntu_source_download_t download)
{
    sqfs_path_char archive[UBUNTU_ARCHIVE_PATH], cached[UBUNTU_ARCHIVE_PATH];
    *save_cache = 0;
    if (source_path(archive, directory) != 0 || cache_path(cached, cache, source, tag) != 0)
        return -1;
    const char *repo = repository_name(source);
    if (archive_file(cached)) {
        if (!archive_mkdir(directory)) return -1;
        if (archive_copy(cached, archive) && tar(archive, directory, 1, NULL) == 0 &&
            valid_source(source, directory, policy)) {
            LOG_I("using cached %s tag %s", repo, tag);
            return 0;
        }
        LOG_W("could not use cached %s tag %s; fetching the pinned archive again", repo, tag);
        ubuntu_archive_remove_tree(directory);
        archive_delete(archive);
    }
    char url[256];
    snprintf(url, sizeof(url), "/jamesstringer90/%s/tar.gz/refs/tags/%s", repo, tag);
    LOG_I("downloading %s tag %s", repo, tag);
    int status = download(url, archive);
    int pinned = 1;
    if ((policy & UBUNTU_SOURCE_ALLOW_MAIN) && (status == 404 || status == 410)) {
        LOG_W("%s tag %s unavailable; trying main", repo, tag);
        snprintf(url, sizeof(url), "/jamesstringer90/%s/tar.gz/refs/heads/main", repo);
        status = download(url, archive);
        pinned = 0;
    }
    if (status != 0 || !archive_mkdir(directory) || tar(archive, directory, 1, NULL) != 0 ||
        !valid_source(source, directory, policy)) {
        LOG_E("could not prepare source for %s tag %s", repo, tag);
        return -1;
    }
    *save_cache = pinned;
    return 0;
}

void ubuntu_cache_source(ubuntu_source_t source, const char *tag, const sqfs_path_char *cache,
                         const sqfs_path_char *directory)
{
    sqfs_path_char archive[UBUNTU_ARCHIVE_PATH], cached[UBUNTU_ARCHIVE_PATH], pending[UBUNTU_ARCHIVE_PATH];
    if (source_path(archive, directory) != 0 || cache_path(cached, cache, source, tag) != 0) return;
#ifdef _WIN32
    if (!GetTempFileNameW(cache, L"asb", 0, pending)) return;
    int saved = archive_copy(archive, pending) &&
        MoveFileExW(pending, cached, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
    if (ubuntu_archive_join(pending, cache, ".asb-source-XXXXXX") != 0) return;
    int fd = mkstemp(pending);
    if (fd < 0) return;
    close(fd);
    int saved = archive_copy(archive, pending) && rename(pending, cached) == 0;
#endif
    if (!saved) {
        archive_delete(pending);
        LOG_W("could not save cache for %s tag %s", repository_name(source), tag);
    }
}

static int find_deb(const sqfs_path_char *directory, const char *prefix, sqfs_path_char *package)
{
    int count = 0;
#ifdef _WIN32
    char pattern[128];
    int n = snprintf(pattern, sizeof(pattern), "%s*.deb", prefix);
    wchar_t path[UBUNTU_ARCHIVE_PATH];
    if (n < 0 || n >= sizeof(pattern) || ubuntu_archive_join(path, directory, pattern) != 0) return -1;
    archive_entry_t entry;
    HANDLE find = FindFirstFileW(path, &entry);
    if (find == INVALID_HANDLE_VALUE) return -1;
    do {
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (swprintf_s(package, UBUNTU_ARCHIVE_PATH, L"%ls\\%ls", directory, entry.cFileName) < 0) break;
        ++count;
    } while (count < 2 && FindNextFileW(find, &entry));
    FindClose(find);
#else
    size_t prefix_length = strlen(prefix);
    DIR *dir = opendir(directory);
    if (!dir) return -1;
    struct dirent *entry;
    while (count < 2 && (entry = readdir(dir))) {
        size_t length = strlen(entry->d_name);
        if (length < prefix_length + 4 || strncmp(entry->d_name, prefix, prefix_length) != 0 ||
            strcmp(entry->d_name + length - 4, ".deb") != 0) continue;
        if (ubuntu_archive_join(package, directory, entry->d_name) != 0) break;
        if (archive_file(package)) ++count;
    }
    closedir(dir);
#endif
    return count == 1 ? 0 : -1;
}

int ubuntu_extract_deb(const sqfs_path_char *iso_root, const char *pool, const char *prefix,
                       const sqfs_path_char *directory, ubuntu_tar_t tar)
{
    sqfs_path_char search[UBUNTU_ARCHIVE_PATH], package[UBUNTU_ARCHIVE_PATH];
    if (ubuntu_archive_join(search, iso_root, pool) != 0 || find_deb(search, prefix, package) != 0) {
        LOG_E("Ubuntu ISO must contain one %s package in %s", prefix, pool);
        return -1;
    }
    if (!archive_mkdir(directory) || tar(package, directory, 0, NULL) != 0) {
        LOG_E("could not unpack Ubuntu package %s", prefix);
        return -1;
    }
    const char *const payloads[] = { "data.tar.xz", "data.tar.zst", "data.tar.gz",
                                    "data.tar.bz2", "data.tar.lzma", "data.tar" };
    for (size_t i = 0; i < sizeof(payloads) / sizeof(*payloads); ++i) {
        if (ubuntu_archive_join(package, directory, payloads[i]) != 0) return -1;
        if (archive_file(package) && tar(package, directory, 0, NULL) == 0) return 0;
    }
    LOG_E("could not unpack the Ubuntu package payload for %s", prefix);
    return -1;
}
