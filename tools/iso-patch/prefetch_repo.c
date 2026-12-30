#include "prefetch_repo.h"
#include "prefetch_build_deps.h"
#include "target_arch.h"
#include "ubuntu_archive.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine/log.h"
#ifdef _WIN32
#include <windows.h>
#include "iso_patch_log.h"
#endif

static int download_url(const char *url, const sqfs_path_char *output, ubuntu_prefetch_download_t download)
{
#ifdef _WIN32
    wchar_t wide[1024];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, url, -1, wide, ARRAYSIZE(wide))) return -1;
    return download(wide, output);
#else
    return download(url, output);
#endif
}

static FILE *open_manifest(const sqfs_path_char *path)
{
#ifdef _WIN32
    return _wfopen(path, L"rb");
#else
    return fopen(path, "rb");
#endif
}

static int read_manifest_value(const sqfs_path_char *path, const char *key, char *value, size_t capacity)
{
    FILE *file = open_manifest(path);
    if (!file) return -1;
    char contents[8192], field[128];
    size_t length = fread(contents, 1, sizeof(contents) - 1, file);
    int invalid = ferror(file) || !feof(file);
    fclose(file);
    if (invalid) return -1;
    contents[length] = 0;
    snprintf(field, sizeof(field), "\"%s\"", key);
    char *start = strstr(contents, field);
    if (!start) return -1;
    start += strlen(field);
    start += strspn(start, " \r\n\t");
    if (*start++ != ':') return -1;
    start += strspn(start, " \r\n\t");
    if (*start++ != '\"') return -1;
    char *end = strchr(start, '\"');
    if (!end || end == start || (size_t)(end - start) >= capacity) return -1;
    for (char *p = start; p < end; ++p)
        if ((unsigned char)*p < 32 || *p == '\\') return -1;
    memcpy(value, start, (size_t)(end - start));
    value[end - start] = 0;
    return 0;
}

int ubuntu_prefetch_mesa(const sqfs_path_char *client, const char *tag,
                         const sqfs_path_char *out_dir, int allow_main,
                         ubuntu_prefetch_download_t download, ubuntu_prefetch_hash_t hash)
{
    if (!ubuntu_archive_valid_tag(tag)) return -1;
    static const char *const target = "ubuntu-26.04-" IP_DEB_ARCH_A;
#if IP_IS_ARM64
    const char *manifest_path = "vendor/mesa-d3d12/prebuilt/ubuntu-26.04-arm64/source-version.json";
    const char *archive_name = "wsl-mesa-arm64.tar.zst";
    const char *manifest_name = "source-version-arm64.json";
    const char *main_manifest = "prebuilt/ubuntu-26.04-arm64/source-version.json";
#else
    const char *manifest_path = "vendor/mesa-d3d12/source-version.json";
    const char *archive_name = "wsl-mesa.tar.zst";
    const char *manifest_name = "source-version.json";
    const char *main_manifest = "prebuilt/source-version.json";
#endif
    sqfs_path_char cached[UBUNTU_ARCHIVE_PATH], cached_manifest[UBUNTU_ARCHIVE_PATH],
        output[UBUNTU_ARCHIVE_PATH], manifest[UBUNTU_ARCHIVE_PATH];
    char cached_tag[128], actual_target[64], expected_hash[65], actual_hash[65], url[512];
    if (ubuntu_archive_join(cached, client, "vendor/mesa-d3d12/prebuilt/ubuntu-26.04-" IP_DEB_ARCH_A "/wsl-mesa.tar.zst") != 0 ||
        ubuntu_archive_join(cached_manifest, client, manifest_path) != 0 ||
        ubuntu_archive_join(output, out_dir, "wsl-mesa.tar.zst") != 0 ||
        ubuntu_archive_join(manifest, out_dir, "mesa-source-version.json") != 0) return -1;
    FILE *archive = open_manifest(cached);
    int present = archive != NULL;
    if (archive) fclose(archive);
    if (present && read_manifest_value(cached_manifest, "tag", cached_tag, sizeof(cached_tag)) == 0 &&
        !strcmp(cached_tag, tag)) {
        LOG_I("prefetch-repo: using cached Mesa %s %s", tag, target);
        if (ubuntu_archive_copy(cached, output) != 0 || ubuntu_archive_copy(cached_manifest, manifest) != 0) return -1;
    } else {
        snprintf(url, sizeof(url), "https://github.com/jamesstringer90/asb-mesa/releases/download/%s/%s", tag, archive_name);
        int status = download_url(url, output, download);
        int main = allow_main && (status == 404 || status == 410);
        if (main) {
            LOG_W("prefetch-repo: Mesa %s unavailable; trying main", tag);
            snprintf(url, sizeof(url), "https://raw.githubusercontent.com/jamesstringer90/asb-mesa/main/prebuilt/%s/wsl-mesa.tar.zst", target);
            if (download_url(url, output, download) != 0) return -1;
            snprintf(url, sizeof(url), "https://raw.githubusercontent.com/jamesstringer90/asb-mesa/main/%s", main_manifest);
        } else {
            if (status != 0) return -1;
            snprintf(url, sizeof(url), "https://github.com/jamesstringer90/asb-mesa/releases/download/%s/%s", tag, manifest_name);
        }
        if (download_url(url, manifest, download) != 0) return -1;
        if (!main && (read_manifest_value(manifest, "tag", cached_tag, sizeof(cached_tag)) != 0 ||
            strcmp(cached_tag, tag))) return -1;
    }
    if (read_manifest_value(manifest, "target", actual_target, sizeof(actual_target)) != 0 ||
        strcmp(actual_target, target) ||
        read_manifest_value(manifest, "archiveSha256", expected_hash, sizeof(expected_hash)) != 0 ||
        strlen(expected_hash) != 64 || strspn(expected_hash, "0123456789abcdefABCDEF") != 64 ||
        hash(output, actual_hash) != 0) return -1;
    for (size_t i = 0; i < 64; ++i) {
        char c = expected_hash[i];
        if (c >= 'A' && c <= 'F') c += 'a' - 'A';
        if (c != actual_hash[i]) {
            LOG_E("prefetch-repo: Mesa package checksum mismatch");
            return -1;
        }
    }
    return 0;
}

#ifdef _WIN32
/* Copy one regular file. Creates intermediate dirs in dst path. */
static int u_cp_file(const wchar_t *src, const wchar_t *dst)
{
    wchar_t parent[MAX_PATH];
    wcsncpy_s(parent, MAX_PATH, dst, _TRUNCATE);
    wchar_t *slash = wcsrchr(parent, L'\\');
    if (slash) { *slash = 0; ubuntu_archive_mkdirs(parent); }
    if (ubuntu_archive_copy(src, dst) != 0) {
        log_err(L"prefetch-repo: copy %s -> %s failed: %lu",
                src, dst, GetLastError());
        return -1;
    }
    return 0;
}

/* Recursive copy: src_dir/* -> dst_dir/. Creates dst_dir. */
static int u_cp_tree(const wchar_t *src_dir, const wchar_t *dst_dir)
{
    ubuntu_archive_mkdirs(dst_dir);
    wchar_t spec[MAX_PATH];
    swprintf_s(spec, MAX_PATH, L"%s\\*", src_dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(spec, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int count = 0;
    do {
        if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == L'\0' ||
            (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) continue;
        wchar_t s[MAX_PATH], d[MAX_PATH];
        swprintf_s(s, MAX_PATH, L"%s\\%s", src_dir, fd.cFileName);
        swprintf_s(d, MAX_PATH, L"%s\\%s", dst_dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            int sub = u_cp_tree(s, d);
            if (sub < 0) { FindClose(h); return -1; }
            if (sub > 0) count += sub;
        } else {
            if (CopyFileW(s, d, FALSE)) count++;
            else {
                log_err(L"prefetch-repo: CopyFileW %s -> %s failed: %lu",
                        s, d, GetLastError());
                FindClose(h);
                return -1;
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return count;
}

static int stage_guest_source(void *context, const wchar_t *source, const char *destination, int tree)
{
    wchar_t target[MAX_PATH];
    if (ubuntu_archive_join(target, context, destination) != 0) return -1;
    if (!tree) return u_cp_file(source, target);
    int count = u_cp_tree(source, target);
    if (count <= 0) return -1;
    log_msg(L"prefetch-repo: staged %hs (%d files)", destination, count);
    return 0;
}

static int download_repository(const char *url, const wchar_t *output)
{
    char full[512];
    int n = snprintf(full, sizeof(full), "https://" UBUNTU_SOURCE_HOST "%s", url);
    return n < 0 || n >= sizeof(full) ? -1 : download_url(full, output, prefetch_http_download);
}

/* ====================================================================
 * Main flow
 * ==================================================================== */

int do_prefetch_repo(const wchar_t *tag, const wchar_t *mesa_tag,
                     const wchar_t *dxgkrnl_tag, const wchar_t *cache_dir,
                     const wchar_t *out_dir, int omarchy)
{
    char client_tag[128], mesa_tag_utf8[128], dxg_tag[128];
    if (!tag || !mesa_tag || !dxgkrnl_tag ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, tag, -1, client_tag, sizeof(client_tag), NULL, NULL) ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, mesa_tag, -1, mesa_tag_utf8, sizeof(mesa_tag_utf8), NULL, NULL) ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, dxgkrnl_tag, -1, dxg_tag, sizeof(dxg_tag), NULL, NULL) ||
        !ubuntu_archive_valid_tag(client_tag) || !ubuntu_archive_valid_tag(mesa_tag_utf8) ||
        !ubuntu_archive_valid_tag(dxg_tag) ||
        !out_dir || !out_dir[0]) {
        log_err(L"prefetch-repo: invalid dependency tag or output directory");
        return -1;
    }
    log_msg(L"prefetch-repo: client=%s mesa=%s dxgkrnl=%s out=%s",
            tag, mesa_tag, dxgkrnl_tag, out_dir);

    wchar_t default_cache[MAX_PATH];
    if (!cache_dir) {
        DWORD length = GetModuleFileNameW(NULL, default_cache, ARRAYSIZE(default_cache));
        if (!length || length >= ARRAYSIZE(default_cache)) return -1;
        wchar_t *slash = wcsrchr(default_cache, L'\\');
        if (!slash) return -1;
        *slash = L'\0';
        cache_dir = default_cache;
    }
    if (!cache_dir[0]) return -1;

    wchar_t tmp[MAX_PATH];
    if (ubuntu_archive_temp_dir(tmp) != 0) return -1;

    wchar_t extracted_root[MAX_PATH], dxg_root[MAX_PATH];
    int policy = UBUNTU_SOURCE_ALLOW_MAIN | (omarchy ? UBUNTU_SOURCE_OMARCHY : 0);
    int save_client_cache, save_dxg_cache;
    if (swprintf_s(extracted_root, MAX_PATH, L"%ls\\appsandbox", tmp) < 0 ||
        swprintf_s(dxg_root, MAX_PATH, L"%ls\\dxgkrnl", tmp) < 0 ||
        ubuntu_fetch_source(UBUNTU_SOURCE_CLIENT, client_tag, cache_dir, extracted_root, policy,
                            &save_client_cache, ubuntu_windows_tar, download_repository) != 0 ||
        ubuntu_fetch_source(UBUNTU_SOURCE_DXGKRNL, dxg_tag, cache_dir, dxg_root, UBUNTU_SOURCE_ALLOW_MAIN,
                            &save_dxg_cache, ubuntu_windows_tar, download_repository) != 0) goto failed;
    log_msg(L"prefetch-repo: extracted to %s", extracted_root);

    if (ubuntu_archive_mkdirs(out_dir) != 0 ||
        ubuntu_stage_guest_sources(extracted_root, dxg_root, policy, stage_guest_source, (void *)out_dir) != 0)
        goto failed;

#if !IP_IS_ARM64
    if (ubuntu_prefetch_mesa(extracted_root, mesa_tag_utf8, out_dir, 1,
                             prefetch_http_download, prefetch_sha256_file) != 0) goto failed;
#endif

    if (save_client_cache) ubuntu_cache_source(UBUNTU_SOURCE_CLIENT, client_tag, cache_dir, extracted_root);
    if (save_dxg_cache) ubuntu_cache_source(UBUNTU_SOURCE_DXGKRNL, dxg_tag, cache_dir, dxg_root);
    ubuntu_archive_remove_tree(tmp);

    log_msg(L"prefetch-repo: OK -> %s", out_dir);
    return 0;

failed:
    ubuntu_archive_remove_tree(tmp);
    return -1;
}

#endif
