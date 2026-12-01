#pragma once
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <winternl.h>
static inline HANDLE asb_fs_open_child(HANDLE parent, const wchar_t *name, ACCESS_MASK access)
{
    typedef NTSTATUS (NTAPI *CreateFileFn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
        PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
    typedef ULONG (NTAPI *StatusErrorFn)(NTSTATUS);
    HMODULE module = GetModuleHandleW(L"ntdll.dll");
    CreateFileFn create_file = (CreateFileFn)GetProcAddress(module, "NtCreateFile");
    StatusErrorFn status_error = (StatusErrorFn)GetProcAddress(module, "RtlNtStatusToDosError");
    if (!create_file || !status_error || wcslen(name) >= MAX_PATH) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return INVALID_HANDLE_VALUE;
    }
    UNICODE_STRING path = {(USHORT)(wcslen(name) * sizeof(wchar_t)), (USHORT)(wcslen(name) * sizeof(wchar_t)), (PWSTR)name};
    OBJECT_ATTRIBUTES attributes = {sizeof(attributes), parent, &path, 0x40, NULL, NULL};
    IO_STATUS_BLOCK status;
    HANDLE result = INVALID_HANDLE_VALUE;
    NTSTATUS error = create_file(&result, access | SYNCHRONIZE, &attributes, &status,
        NULL, 0, FILE_SHARE_READ, 1, 0x00200020, NULL, 0);
    if (error < 0) { SetLastError(status_error(error)); return INVALID_HANDLE_VALUE; }
    return result;
}

static inline int asb_fs_delete_handle(HANDLE handle)
{
    FILE_DISPOSITION_INFO disposition = {TRUE};
    return SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
}

static inline int asb_fs_remove_tree(HANDLE entry)
{
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(entry, &info)) return 0;
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        BYTE *buffer = malloc(32768);
        if (!buffer) return 0;
        FILE_INFO_BY_HANDLE_CLASS type = FileIdBothDirectoryRestartInfo;
        int ok = 1;
        while (GetFileInformationByHandleEx(entry, type, buffer, 32768)) {
            type = FileIdBothDirectoryInfo;
            size_t offset = 0, header = offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
            for (;;) {
                FILE_ID_BOTH_DIR_INFO item;
                size_t remaining = 32768 - offset;
                if (remaining < header) { ok = 0; break; }
                memcpy(&item, buffer + offset, header);
                size_t record = item.NextEntryOffset ? item.NextEntryOffset : remaining;
                if (record < header || record > remaining || item.FileNameLength > record - header) { ok = 0; break; }
                wchar_t name[MAX_PATH];
                size_t count = item.FileNameLength / sizeof(wchar_t);
                if (!count || count >= ARRAYSIZE(name) || (item.FileNameLength & 1)) { ok = 0; break; }
                memcpy(name, buffer + offset + header, item.FileNameLength);
                name[count] = 0;
                if (wcscmp(name, L".") && wcscmp(name, L"..")) {
                    HANDLE child = asb_fs_open_child(entry, name, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_LIST_DIRECTORY);
                    if (child == INVALID_HANDLE_VALUE) ok = 0;
                    else {
                        if (!asb_fs_remove_tree(child)) ok = 0;
                        CloseHandle(child);
                    }
                }
                if (!item.NextEntryOffset) break;
                offset += record;
            }
            if (!ok) break;
        }
        if (ok && GetLastError() != ERROR_NO_MORE_FILES) ok = 0;
        free(buffer);
        if (!ok) return 0;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) && info.nNumberOfLinks == 1) {
        FILE_BASIC_INFO basic;
        if (!GetFileInformationByHandleEx(entry, FileBasicInfo, &basic, sizeof(basic))) return 0;
        basic.FileAttributes &= ~FILE_ATTRIBUTE_READONLY;
        if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        if (!SetFileInformationByHandle(entry, FileBasicInfo, &basic, sizeof(basic))) return 0;
    }
    return asb_fs_delete_handle(entry);
}

#else
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
static inline int asb_fs_remove_contents(int fd)
{
    int scan = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan < 0) return 0;
    DIR *dir = fdopendir(scan);
    if (!dir) { close(scan); return 0; }
    struct dirent *item;
    int ok = 1;
    while ((item = readdir(dir)) != NULL) {
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, "..")) continue;
        struct stat st;
        if (fstatat(fd, item->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) { if (errno != ENOENT) ok = 0; continue; }
        if (S_ISDIR(st.st_mode)) {
            int child = openat(fd, item->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child < 0) { ok = 0; continue; }
            int removed = asb_fs_remove_contents(child);
            close(child);
            if (!removed || unlinkat(fd, item->d_name, AT_REMOVEDIR) < 0) ok = 0;
        } else if (unlinkat(fd, item->d_name, 0) < 0 && errno != ENOENT) ok = 0;
    }
    closedir(dir);
    return ok;
}

#endif
