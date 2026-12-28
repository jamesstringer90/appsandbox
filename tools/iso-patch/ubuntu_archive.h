#ifndef ASB_UBUNTU_ARCHIVE_H
#define ASB_UBUNTU_ARCHIVE_H

#include "engine/squashfs.h"

#ifdef _WIN32
#include <windows.h>
#define UBUNTU_ARCHIVE_PATH MAX_PATH
#else
#include <limits.h>
#define UBUNTU_ARCHIVE_PATH PATH_MAX
#endif

#define UBUNTU_SOURCE_HOST "codeload.github.com"

typedef enum { UBUNTU_SOURCE_CLIENT, UBUNTU_SOURCE_DXGKRNL } ubuntu_source_t;
enum {
    UBUNTU_SOURCE_ALLOW_MAIN = 1,
    UBUNTU_SOURCE_REQUIRE_ALL_AGENT_FILES = 2,
    UBUNTU_SOURCE_OMARCHY = 4,
};
typedef int (*ubuntu_tar_t)(const sqfs_path_char *archive, const sqfs_path_char *directory,
                            int strip_root, const char *member);
typedef int (*ubuntu_source_download_t)(const char *url_path, const sqfs_path_char *output);
typedef int (*ubuntu_source_stage_t)(void *context, const sqfs_path_char *source,
                                     const char *destination, int tree);

int ubuntu_archive_join(sqfs_path_char *path, const sqfs_path_char *directory, const char *name);
int ubuntu_archive_copy(const sqfs_path_char *source, const sqfs_path_char *destination);
int ubuntu_archive_mkdir(const sqfs_path_char *directory);
int ubuntu_archive_valid_tag(const char *tag);
int ubuntu_fetch_source(ubuntu_source_t source, const char *tag, const sqfs_path_char *cache,
                        const sqfs_path_char *directory, int policy, int *save_cache,
                        ubuntu_tar_t tar, ubuntu_source_download_t download);
void ubuntu_cache_source(ubuntu_source_t source, const char *tag, const sqfs_path_char *cache,
                         const sqfs_path_char *directory);
int ubuntu_stage_guest_sources(const sqfs_path_char *client, const sqfs_path_char *dxgkrnl,
                               int policy, ubuntu_source_stage_t stage, void *context);
int ubuntu_extract_deb(const sqfs_path_char *iso_root, const char *pool, const char *prefix,
                       const sqfs_path_char *directory, ubuntu_tar_t tar);

#ifdef _WIN32
int ubuntu_archive_mkdirs(const wchar_t *path);
int ubuntu_archive_temp_dir(wchar_t path[UBUNTU_ARCHIVE_PATH]);
void ubuntu_archive_remove_tree(const wchar_t *directory);
int ubuntu_run_windows_command(wchar_t *command);
int ubuntu_windows_tar(const wchar_t *archive, const wchar_t *directory, int strip_root, const char *member);
#endif

#endif
