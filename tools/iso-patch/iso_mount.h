#pragma once

#include <windows.h>

HANDLE iso_mount(const wchar_t *path, wchar_t root[MAX_PATH]);
void iso_unmount(HANDLE image, wchar_t root[MAX_PATH]);
DWORD get_disk_number_from_path(const wchar_t *phys_path);
BOOL mount_temp_volume(const wchar_t *volume, wchar_t dir[MAX_PATH]);
void unmount_temp_volume(wchar_t dir[MAX_PATH]);
BOOL format_volume(const wchar_t *mount_dir, const wchar_t *fs_type, const wchar_t *label);
