#include "asb_files.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#include <winternl.h>
#include <wchar.h>
#include <io.h>
#include <fcntl.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <linux/fs.h>
#include <linux/magic.h>
#endif
#endif

#define FILES_MAGIC 0x46425341u
#define FILES_VERSION 4u
#define FILES_SEND_SKIP 5u
#define FILES_CHUNK (1024u*1024u)
#define FILES_WINDOW_BYTES (256u*1024u)
#define FILES_WINDOW_STATUSES 64u
#define FILES_WINDOW_FILE_MAX (64u*1024u)
#define FILES_END 4u
#define FILES_PATH 5u
#define FILES_ERROR 6u

typedef struct {
    uint32_t magic,version,operation,mode,path_length;
} Request;

typedef struct {
    uint32_t type,error,path_length,flags;
    uint64_t size;
} Message;

static uint32_t io_error(void)
{
#ifdef _WIN32
    switch (GetLastError()) {
    case ERROR_FILE_NOT_FOUND:case ERROR_PATH_NOT_FOUND:return ASB_FILES_NOT_FOUND;
    case ERROR_ACCESS_DENIED:case ERROR_SHARING_VIOLATION:return ASB_FILES_DENIED;
    case ERROR_FILE_EXISTS:case ERROR_ALREADY_EXISTS:return ASB_FILES_EXISTS;
    case ERROR_REPARSE_POINT_ENCOUNTERED:return ASB_FILES_LINKS_PRESENT;
    default:return ASB_FILES_WRITE;
    }
#else
    switch (errno) {
    case ENOENT:case ENOTDIR:return ASB_FILES_NOT_FOUND;
    case EACCES:case EPERM:return ASB_FILES_DENIED;
    case EEXIST:return ASB_FILES_EXISTS;
    case ELOOP:return ASB_FILES_LINKS_PRESENT;
    default:return ASB_FILES_WRITE;
    }
#endif
}

int asb_files_join_path(char *out,const char *base,const char *name,int windows,char separator)
{
    if (!out || !base || !name) return 0;
    size_t n=strnlen(base,ASB_FILES_PATH_MAX),m=strnlen(name,ASB_FILES_PATH_MAX);
    if (n>=ASB_FILES_PATH_MAX || m>=ASB_FILES_PATH_MAX) return 0;
    int sep=n && base[n-1]!='/' && (!windows || base[n-1]!='\\');
    if (m+(size_t)sep>=ASB_FILES_PATH_MAX-n) return 0;
    memcpy(out,base,n);
    if (sep) out[n++]=separator;
    memcpy(out+n,name,m+1);return 1;
}

static int join_path(char *out,const char *base,const char *name)
{
#ifdef _WIN32
    return asb_files_join_path(out,base,name,1,'/');
#else
    return asb_files_join_path(out,base,name,0,'/');
#endif
}

static int ascii_equal(const char *value,const char *upper,size_t length)
{
    for (size_t i=0;i<length;++i) {
        unsigned char c=(unsigned char)value[i];
        if (c>='a' && c<='z') c-='a'-'A';
        if (c!=(unsigned char)upper[i]) return 0;
    }
    return 1;
}

static int valid_component(const char *name,size_t n,int windows)
{
    if (!n || (n==1 && name[0]=='.') || (n==2 && name[0]=='.' && name[1]=='.')) return 0;
    for (size_t i=0;i<n;++i)
        if (name[i]=='/' || (windows && (strchr("\\:<>\"|?*",name[i]) || (unsigned char)name[i]<32))) return 0;
    if (windows) {
        if (name[n-1]=='.' || name[n-1]==' ') return 0;
        size_t base=0;while (base<n && name[base]!='.') ++base;
        while (base && name[base-1]==' ') --base;
        if ((base==3 && (ascii_equal(name,"CON",3) || ascii_equal(name,"PRN",3) || ascii_equal(name,"AUX",3) || ascii_equal(name,"NUL",3))) ||
            (base==6 && ascii_equal(name,"CONIN$",6)) || (base==7 && ascii_equal(name,"CONOUT$",7)) ||
            ((base==4 || base==5) && (ascii_equal(name,"COM",3) || ascii_equal(name,"LPT",3)) &&
                ((base==4 && name[3]>='0' && name[3]<='9') || (base==5 && (unsigned char)name[3]==0xc2 &&
                    ((unsigned char)name[4]==0xb9 || (unsigned char)name[4]==0xb2 || (unsigned char)name[4]==0xb3))))) return 0;
    }
    return 1;
}

int asb_files_valid_child(const char *name,int windows)
{
    return name && valid_component(name,strlen(name),windows);
}

static int relative_path(const char *path)
{
    if (!*path || *path=='/') return 0;
    unsigned depth=0;
    for (const char *p=path;*p;) {
        if (++depth>128) return 0;
        const char *q=p;while (*q && *q!='/') ++q;
#ifdef _WIN32
        if (!valid_component(p,(size_t)(q-p),1)) return 0;
#else
        if (!valid_component(p,(size_t)(q-p),0)) return 0;
#endif
        if (!*q) return 1;
        p=q+1;if (!*p) return 0;
    }
    return 0;
}

static const char *destination_parent(const char *path,char *parent)
{
    size_t n=strnlen(path,ASB_FILES_PATH_MAX);
    if (!n || n==ASB_FILES_PATH_MAX) return NULL;
    memcpy(parent,path,n+1);
    char *sep=strrchr(parent,'/');
#ifdef _WIN32
    char *back=strrchr(parent,'\\');if (back && (!sep || back>sep)) sep=back;
#endif
    if (!sep || !relative_path(sep+1)) return NULL;
    const char *name=path+(sep-parent)+1;
    if (sep==parent || (sep==parent+2 && parent[1]==':')) sep[1]=0;else *sep=0;
    return name;
}

#ifdef _WIN32
static DWORD asb_fs_status_error(NTSTATUS status)
{
    typedef ULONG (NTAPI *StatusErrorFn)(NTSTATUS);
    StatusErrorFn status_error = (StatusErrorFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError");
    return status_error ? status_error(status) : ERROR_NOT_SUPPORTED;
}
static HANDLE asb_fs_open(HANDLE parent, const wchar_t *name, ACCESS_MASK access,
    ULONG attributes, ULONG share, ULONG disposition, ULONG options, ULONG file_attributes)
{
    typedef NTSTATUS (NTAPI *CreateFileFn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
        PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
    HMODULE module = GetModuleHandleW(L"ntdll.dll");
    CreateFileFn create_file = (CreateFileFn)GetProcAddress(module, "NtCreateFile");
    size_t length = wcslen(name);
    if (!create_file || length > 65535u / sizeof(wchar_t)) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return INVALID_HANDLE_VALUE;
    }
    UNICODE_STRING path = {(USHORT)(length * sizeof(wchar_t)), (USHORT)(length * sizeof(wchar_t)), (PWSTR)name};
    OBJECT_ATTRIBUTES object = {sizeof(object), parent, &path, attributes, NULL, NULL};
    IO_STATUS_BLOCK status;
    HANDLE result = INVALID_HANDLE_VALUE;
    NTSTATUS error = create_file(&result, access | SYNCHRONIZE, &object, &status,
        NULL, file_attributes, share, disposition, options | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (error < 0) { SetLastError(asb_fs_status_error(error)); return INVALID_HANDLE_VALUE; }
    return result;
}

static HANDLE asb_fs_open_child(HANDLE parent, const wchar_t *name, ACCESS_MASK access)
{
    if (wcslen(name) >= MAX_PATH) { SetLastError(ERROR_NOT_SUPPORTED);return INVALID_HANDLE_VALUE; }
    return asb_fs_open(parent,name,access,OBJ_CASE_INSENSITIVE,FILE_SHARE_READ,FILE_OPEN,FILE_OPEN_REPARSE_POINT,0);
}

static int asb_fs_delete_handle(HANDLE handle)
{
    FILE_DISPOSITION_INFO disposition = {TRUE};
    return SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
}

static int asb_fs_remove_tree(HANDLE entry)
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

static int64_t modified_ms(FILETIME time)
{
    uint64_t ticks=((uint64_t)time.dwHighDateTime<<32)|time.dwLowDateTime;
    return ticks?(int64_t)(ticks/10000u)-11644473600000ll:ASB_FILES_MODIFIED_UNKNOWN;
}

static wchar_t *wide_path(const char *path)
{
    wchar_t native[ASB_FILES_PATH_MAX];
    if (!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,path,-1,native,ASB_FILES_PATH_MAX)) return NULL;
    for (wchar_t *p=native;*p;++p) if (*p=='/') *p='\\';
    wchar_t *out=calloc(ASB_FILES_PATH_MAX+8,sizeof(*out));if (!out) return NULL;
    if (!wcsncmp(native,L"\\\\?\\",4)) wcscpy_s(out,ASB_FILES_PATH_MAX+8,native);
    else if (!wcsncmp(native,L"\\\\",2)) swprintf_s(out,ASB_FILES_PATH_MAX+8,L"\\\\?\\UNC\\%s",native+2);
    else swprintf_s(out,ASB_FILES_PATH_MAX+8,L"\\\\?\\%s",native);
    return out;
}

typedef struct { HANDLE parent,root; } FileStage;

static HANDLE open_path(const char *path,ACCESS_MASK access,ULONG share,ULONG disposition,ULONG options)
{
    wchar_t *wide=wide_path(path);
    if (!wide) { SetLastError(ERROR_INVALID_NAME);return INVALID_HANDLE_VALUE; }
    wide[1]=L'?';
    HANDLE handle=asb_fs_open(NULL,wide,access,OBJ_CASE_INSENSITIVE|OBJ_DONT_REPARSE,share,disposition,options,0);
    DWORD error=GetLastError();free(wide);SetLastError(error);
    return handle;
}

static HANDLE open_staged(HANDLE root,const char *path,ACCESS_MASK access,ULONG share,ULONG disposition,ULONG options,ULONG attributes)
{
    wchar_t wide[ASB_FILES_PATH_MAX];
    if (!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,path,-1,wide,ASB_FILES_PATH_MAX)) {
        SetLastError(ERROR_INVALID_NAME);return INVALID_HANDLE_VALUE;
    }
    for (wchar_t *p=wide;*p;++p) if (*p=='/') *p='\\';
    return asb_fs_open(root,wide,access,OBJ_CASE_INSENSITIVE|OBJ_DONT_REPARSE,share,disposition,options,attributes);
}

static uint32_t entry_type(DWORD attributes,DWORD tag)
{
    if (attributes&FILE_ATTRIBUTE_REPARSE_POINT)
        return tag==IO_REPARSE_TAG_SYMLINK || tag==IO_REPARSE_TAG_MOUNT_POINT?ASB_FILES_SYMLINK:ASB_FILES_OTHER;
    return attributes&FILE_ATTRIBUTE_DIRECTORY?ASB_FILES_DIRECTORY:ASB_FILES_FILE;
}

static uint32_t info(const char *path,AsbFilesInfo *value)
{
    HANDLE handle=open_path(path,FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,FILE_OPEN,FILE_OPEN_REPARSE_POINT);
    if (handle==INVALID_HANDLE_VALUE) return io_error();
    BY_HANDLE_FILE_INFORMATION data;FILE_ATTRIBUTE_TAG_INFO tag={0};
    BOOL ok=GetFileInformationByHandle(handle,&data);
    if (ok && (data.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)) ok=GetFileInformationByHandleEx(handle,FileAttributeTagInfo,&tag,sizeof(tag));
    uint32_t error=ok?0:io_error();CloseHandle(handle);
    if (error) return error;
    value->type=entry_type(data.dwFileAttributes,tag.ReparseTag);
    value->hidden=!!(data.dwFileAttributes&FILE_ATTRIBUTE_HIDDEN);
    value->modified_ms=modified_ms(data.ftLastWriteTime);
    value->size=((uint64_t)data.nFileSizeHigh<<32)|data.nFileSizeLow;return 0;
}

uint32_t asb_files_resolve(const char *home,const char *path,char *out)
{
    char joined[ASB_FILES_PATH_MAX];
    if (!path || !*path) path=home;
    if (!path || !*path) return ASB_FILES_INVALID;
    if (!((strlen(path)>=3 && path[1]==':' && (path[2]=='/' || path[2]=='\\')) ||
          (path[0]=='\\' && path[1]=='\\'))) {
        if (!home || !join_path(joined,home,path)) return ASB_FILES_INVALID;
        path=joined;
    }
    wchar_t wide[ASB_FILES_PATH_MAX],full[ASB_FILES_PATH_MAX];
    if (!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,path,-1,wide,ASB_FILES_PATH_MAX) ||
        !wcsncmp(wide,L"\\\\.\\",4) || !wcsncmp(wide,L"\\\\?\\",4)) return ASB_FILES_INVALID;
    DWORD n=GetFullPathNameW(wide,ASB_FILES_PATH_MAX,full,NULL);
    if (!n || n>=ASB_FILES_PATH_MAX) return ASB_FILES_INVALID;
    while (n>3 && (full[n-1]=='\\' || full[n-1]=='/')) full[--n]=0;
    return WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,full,-1,out,ASB_FILES_PATH_MAX,NULL,NULL)?0:ASB_FILES_INVALID;
}

uint32_t asb_files_list(const char *path,AsbFilesEntry callback,void *context)
{
    HANDLE directory=open_path(path,FILE_LIST_DIRECTORY,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,FILE_OPEN,FILE_DIRECTORY_FILE);
    if (directory==INVALID_HANDLE_VALUE) return io_error();
    enum { DIRECTORY_BUFFER=32768 };
    unsigned char *buffer=malloc(DIRECTORY_BUFFER+ASB_FILES_PATH_MAX);
    if (!buffer) { CloseHandle(directory);return ASB_FILES_MEMORY; }
    char *name=(char *)buffer+DIRECTORY_BUFFER;
    uint32_t error=0;
    FILE_INFO_BY_HANDLE_CLASS kind=FileFullDirectoryRestartInfo;
    while (!error) {
        if (!GetFileInformationByHandleEx(directory,kind,buffer,DIRECTORY_BUFFER)) {
            if (GetLastError()!=ERROR_NO_MORE_FILES) error=io_error();
            break;
        }
        kind=FileFullDirectoryInfo;
        size_t offset=0,header=offsetof(FILE_FULL_DIR_INFO,FileName);
        for (;;) {
            FILE_FULL_DIR_INFO data;
            size_t remaining=DIRECTORY_BUFFER-offset;
            if (remaining<header) { error=ASB_FILES_DATA;break; }
            memcpy(&data,buffer+offset,header);
            size_t record=data.NextEntryOffset?data.NextEntryOffset:remaining;
            if (record<header || record>remaining || data.FileNameLength>record-header ||
                !data.FileNameLength || data.FileNameLength%sizeof(wchar_t) || offset%sizeof(wchar_t)) { error=ASB_FILES_DATA;break; }
            const wchar_t *wide=(const wchar_t *)(buffer+offset+header);
            int length=(int)(data.FileNameLength/sizeof(wchar_t));
            if (!(length==1 && wide[0]==L'.') && !(length==2 && wide[0]==L'.' && wide[1]==L'.')) {
                int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,wide,length,name,ASB_FILES_PATH_MAX-1,NULL,NULL);
                if (!n || memchr(name,0,n)) { error=ASB_FILES_INVALID;break; }
                name[n]=0;
                FILETIME modified={data.LastWriteTime.LowPart,(DWORD)data.LastWriteTime.HighPart};
                AsbFilesInfo entry={entry_type(data.FileAttributes,data.EaSize),!!(data.FileAttributes&FILE_ATTRIBUTE_HIDDEN),
                    (uint64_t)data.EndOfFile.QuadPart,modified_ms(modified)};
                if ((error=(uint32_t)callback(context,name,&entry))!=0) break;
            }
            if (!data.NextEntryOffset) break;
            offset+=record;
        }
    }
    free(buffer);CloseHandle(directory);return error;
}

static uint32_t make_directory(const FileStage *stage,const char *path)
{
    HANDLE directory=open_staged(stage->root,path,FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,FILE_CREATE,FILE_DIRECTORY_FILE,0);
    if (directory==INVALID_HANDLE_VALUE) return io_error();
    CloseHandle(directory);return 0;
}

static FILE *open_file(const char *path,const FileStage *stage,uint64_t *size)
{
    ULONG options=FILE_SEQUENTIAL_ONLY|FILE_NON_DIRECTORY_FILE;
    HANDLE handle=stage?open_staged(stage->root,path,GENERIC_WRITE|FILE_READ_ATTRIBUTES,0,FILE_CREATE,options,0):
        open_path(path,GENERIC_READ|FILE_READ_ATTRIBUTES,FILE_SHARE_READ,FILE_OPEN,options);
    if (handle==INVALID_HANDLE_VALUE) return NULL;
    BY_HANDLE_FILE_INFORMATION data={0};
    if (!GetFileInformationByHandle(handle,&data) || data.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) {
        DWORD error=(data.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)?ERROR_REPARSE_POINT_ENCOUNTERED:ERROR_ACCESS_DENIED;
        CloseHandle(handle);SetLastError(error);return NULL;
    }
    if (size) *size=((uint64_t)data.nFileSizeHigh<<32)|data.nFileSizeLow;
    int fd=_open_osfhandle((intptr_t)handle,stage?_O_WRONLY|_O_BINARY:_O_RDONLY|_O_BINARY);
    if (fd<0) { CloseHandle(handle);return NULL; }
    FILE *f=_fdopen(fd,stage?"wb":"rb");if (!f) _close(fd);return f;
}

static int flush_file(FILE *f) { return fflush(f)==0 && FlushFileBuffers((HANDLE)_get_osfhandle(_fileno(f))); }
static uint32_t publish(const FileStage *stage,const char *name)
{
    enum { FILE_RENAME_INFORMATION_CLASS=10 };
    typedef NTSTATUS (NTAPI *SetInformationFn)(HANDLE,PIO_STATUS_BLOCK,PVOID,ULONG,ULONG);
    SetInformationFn set_information=(SetInformationFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"NtSetInformationFile");
    if (!set_information) return ASB_FILES_UNSUPPORTED;
    wchar_t wide[MAX_PATH];int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,name,-1,wide,MAX_PATH);
    if (!n) return ASB_FILES_INVALID;
    HANDLE entry=open_staged(stage->root,"data",DELETE,FILE_SHARE_READ,FILE_OPEN,0,0);
    uint32_t error=0;
    if (entry==INVALID_HANDLE_VALUE) error=io_error();
    else {
        size_t length=(size_t)n*sizeof(wchar_t),size=sizeof(FILE_RENAME_INFO)+length;
        FILE_RENAME_INFO *rename=calloc(1,size);
        if (!rename) error=ASB_FILES_MEMORY;
        else {
            rename->RootDirectory=stage->parent;rename->FileNameLength=(DWORD)(length-sizeof(wchar_t));
            memcpy(rename->FileName,wide,length);
            IO_STATUS_BLOCK result;
            NTSTATUS status=set_information(entry,&result,rename,(ULONG)size,FILE_RENAME_INFORMATION_CLASS);
            if (status<0) { SetLastError(asb_fs_status_error(status));error=io_error(); }
            free(rename);
        }
        CloseHandle(entry);
    }
    return error;
}
static void remove_stage(FileStage *stage)
{
    asb_fs_remove_tree(stage->root);
    CloseHandle(stage->root);CloseHandle(stage->parent);
}
static uint32_t stage_directory(const char *parent,FileStage *stage)
{
    static volatile LONG sequence;
    stage->parent=open_path(parent,FILE_TRAVERSE,FILE_SHARE_READ|FILE_SHARE_WRITE,FILE_OPEN,FILE_DIRECTORY_FILE);
    if (stage->parent==INVALID_HANDLE_VALUE) return io_error();
    uint32_t error=ASB_FILES_BUSY;
    for (unsigned i=0;i<128;++i) {
        char name[96];snprintf(name,sizeof(name),".appsandbox-transfer-%08lx-%016llx-%08lx",GetCurrentProcessId(),(unsigned long long)GetTickCount64(),(unsigned long)InterlockedIncrement(&sequence));
        stage->root=open_staged(stage->parent,name,DELETE|FILE_READ_ATTRIBUTES|FILE_WRITE_ATTRIBUTES|FILE_LIST_DIRECTORY|FILE_TRAVERSE,
            FILE_SHARE_READ|FILE_SHARE_WRITE,FILE_CREATE,FILE_DIRECTORY_FILE,FILE_ATTRIBUTE_HIDDEN);
        if (stage->root!=INVALID_HANDLE_VALUE) return 0;
        error=io_error();if (error!=ASB_FILES_EXISTS) break;
    }
    CloseHandle(stage->parent);return error==ASB_FILES_EXISTS?ASB_FILES_BUSY:error;
}
#else
static int asb_fs_remove_contents(int fd)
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

typedef struct { int parent,root;char name[64];struct stat identity; } FileStage;

static int open_parent_at(int root,const char *path,char *name)
{
    size_t length=strnlen(path,ASB_FILES_PATH_MAX);
    if (!length || (root<0)!=(path[0]=='/') || length==ASB_FILES_PATH_MAX) { errno=EINVAL;return -1; }
    memcpy(name,path,length+1);
    char *part=name;
#ifdef O_PATH
    int flags=O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC;
#else
    int flags=O_SEARCH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC;
#endif
    int fd=root<0?open("/",flags):openat(root,".",flags);
    if (fd<0) return -1;
    while (*part=='/') ++part;
    if (!*part) { strcpy(name,".");return fd; }
    for (;;) {
        char *end=strchr(part,'/');
        if (!end) { memmove(name,part,strlen(part)+1);return fd; }
        *end=0;
        char *next=end+1;while (*next=='/') ++next;
        if (!*next) { memmove(name,part,strlen(part)+1);return fd; }
        int child=openat(fd,part,flags);
        int error=errno;
        if (child<0 && error==ENOTDIR) {
            struct stat st;
            if (!fstatat(fd,part,&st,AT_SYMLINK_NOFOLLOW) && S_ISLNK(st.st_mode)) error=ELOOP;
        }
        close(fd);
        if (child<0) { errno=error;return -1; }
        fd=child;part=next;
    }
}

static int open_parent(const char *path,char *name) { return open_parent_at(-1,path,name); }

static int open_path_at(int root,const char *path,int flags,mode_t mode)
{
    char name[ASB_FILES_PATH_MAX];
    int parent=open_parent_at(root,path,name);
    if (parent<0) return -1;
    int fd=openat(parent,name,flags|O_NOFOLLOW|O_CLOEXEC,mode);
    int error=errno;
    if (fd<0 && error==ENOTDIR) {
        struct stat st;
        if (!fstatat(parent,name,&st,AT_SYMLINK_NOFOLLOW) && S_ISLNK(st.st_mode)) error=ELOOP;
    }
    close(parent);errno=error;return fd;
}

static int open_path(const char *path,int flags,mode_t mode) { return open_path_at(-1,path,flags,mode); }

static void stat_info(const char *name,const struct stat *st,AsbFilesInfo *value)
{
    value->type=S_ISREG(st->st_mode)?ASB_FILES_FILE:S_ISDIR(st->st_mode)?ASB_FILES_DIRECTORY:S_ISLNK(st->st_mode)?ASB_FILES_SYMLINK:ASB_FILES_OTHER;
    value->hidden=name[0]=='.';
#ifdef __APPLE__
    value->hidden|=!!(st->st_flags&UF_HIDDEN);
    value->modified_ms=(int64_t)st->st_mtimespec.tv_sec*1000+st->st_mtimespec.tv_nsec/1000000;
#else
    value->modified_ms=(int64_t)st->st_mtim.tv_sec*1000+st->st_mtim.tv_nsec/1000000;
#endif
    value->size=value->type==ASB_FILES_FILE?(uint64_t)st->st_size:0;
}

static uint32_t info(const char *path,AsbFilesInfo *value)
{
    char name[ASB_FILES_PATH_MAX];int parent=open_parent(path,name);
    if (parent<0) return io_error();
    struct stat st;uint32_t error=fstatat(parent,name,&st,AT_SYMLINK_NOFOLLOW)?io_error():0;
    close(parent);
    if (!error) stat_info(name,&st,value);
    return error;
}

uint32_t asb_files_resolve(const char *home,const char *path,char *out)
{
    if (!path || !*path) path=home;
    if (!path || !*path) return ASB_FILES_INVALID;
    if (*path=='/') {
        if (strlen(path)>=ASB_FILES_PATH_MAX) return ASB_FILES_INVALID;
        strcpy(out,path);
    } else if (!home || !join_path(out,home,path)) return ASB_FILES_INVALID;
    size_t n=strlen(out);while (n>1 && out[n-1]=='/') out[--n]=0;
    return 0;
}

uint32_t asb_files_list(const char *path,AsbFilesEntry callback,void *context)
{
    int fd=open_path(path,O_RDONLY|O_DIRECTORY,0);if (fd<0) return io_error();
    DIR *directory=fdopendir(fd);if (!directory) { uint32_t error=io_error();close(fd);return error; }
    uint32_t error=0;
    struct dirent *entry;
    for (;;) {
        errno=0;entry=readdir(directory);if (!entry) { if (errno) error=io_error();break; }
        if (!strcmp(entry->d_name,".") || !strcmp(entry->d_name,"..")) continue;
        AsbFilesInfo value;struct stat st;
        if (fstatat(fd,entry->d_name,&st,AT_SYMLINK_NOFOLLOW)) { error=io_error();break; }
        stat_info(entry->d_name,&st,&value);
        error=(uint32_t)callback(context,entry->d_name,&value);if (error) break;
    }
    closedir(directory);return error;
}
static uint32_t make_directory(const FileStage *stage,const char *path)
{
    char name[ASB_FILES_PATH_MAX];int parent=open_parent_at(stage->root,path,name);
    if (parent<0) return io_error();
    uint32_t error=mkdirat(parent,name,0700)?io_error():0;
    close(parent);return error;
}
static FILE *open_file(const char *path,const FileStage *stage,uint64_t *size)
{
    int fd=open_path_at(stage?stage->root:-1,path,(stage?O_WRONLY|O_CREAT|O_EXCL:O_RDONLY)|O_NONBLOCK,0600);
    if (fd<0) return NULL;
    struct stat st;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode) ||
        (stage && (st.st_uid!=stage->identity.st_uid || (st.st_mode&0022)))) {
        close(fd);errno=EACCES;return NULL;
    }
    if (size) *size=(uint64_t)st.st_size;
    FILE *f=fdopen(fd,stage?"wb":"rb");if (!f) close(fd);return f;
}
static int flush_file(FILE *f) { return fflush(f)==0 && fsync(fileno(f))==0; }
static uint32_t publish(const FileStage *stage,const char *name)
{
    struct stat st;uint32_t error=fstatat(stage->root,"data",&st,AT_SYMLINK_NOFOLLOW)?io_error():0;
    if (!error && S_ISLNK(st.st_mode)) error=ASB_FILES_LINKS_PRESENT;
    if (!error) {
#ifdef __APPLE__
        error=renameatx_np(stage->root,"data",stage->parent,name,RENAME_EXCL)?io_error():0;
#elif defined(__linux__)
        error=syscall(SYS_renameat2,stage->root,"data",stage->parent,name,RENAME_NOREPLACE)?io_error():0;
#else
        error=ASB_FILES_UNSUPPORTED;
#endif
    }
    return error;
}
static void unlink_stage(const FileStage *stage)
{
    struct stat current;
    if (!fstatat(stage->parent,stage->name,&current,AT_SYMLINK_NOFOLLOW) &&
        current.st_dev==stage->identity.st_dev && current.st_ino==stage->identity.st_ino)
        unlinkat(stage->parent,stage->name,AT_REMOVEDIR);
}
static void remove_stage(FileStage *stage)
{
    if (asb_fs_remove_contents(stage->root)) unlink_stage(stage);
    close(stage->root);close(stage->parent);
}
static uint32_t stage_directory(const char *parent,FileStage *stage)
{
    stage->parent=open_path(parent,O_RDONLY|O_DIRECTORY,0);
    if (stage->parent<0) return io_error();
    uint32_t error=ASB_FILES_BUSY;
    for (unsigned i=0;i<128;++i) {
        uint64_t nonce;
        if (getentropy(&nonce,sizeof(nonce))) { error=io_error();break; }
        snprintf(stage->name,sizeof(stage->name),".appsandbox-transfer-%016llx",(unsigned long long)nonce);
        if (mkdirat(stage->parent,stage->name,0700)) {
            if (errno==EEXIST) continue;
            error=io_error();break;
        }
        struct stat created;
        if (fstatat(stage->parent,stage->name,&created,AT_SYMLINK_NOFOLLOW)) { error=io_error();break; }
        stage->root=openat(stage->parent,stage->name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if (stage->root<0) { error=io_error();break; }
        if (fstat(stage->root,&stage->identity) || stage->identity.st_dev!=created.st_dev ||
            stage->identity.st_ino!=created.st_ino) {
            close(stage->root);error=ASB_FILES_DATA;break;
        }
        if ((stage->identity.st_mode&0777)==0700) return 0;
#ifdef __linux__
        struct statfs fs;
        if (stage->identity.st_uid==geteuid() && (stage->identity.st_mode&0722)==0700 &&
            !fstatfs(stage->root,&fs) && (fs.f_type==EXFAT_SUPER_MAGIC || fs.f_type==MSDOS_SUPER_MAGIC)) return 0;
#endif
        unlink_stage(stage);
        close(stage->root);error=ASB_FILES_DENIED;break;
    }
    close(stage->parent);return error;
}
#endif

typedef struct { const char *path;unsigned depth;int (*cancelled)(void *);void *context; } LinkScan;

static int scan_child(void *context,const char *name,const AsbFilesInfo *value)
{
    LinkScan *scan=context;
    if (scan->cancelled && scan->cancelled(scan->context)) return ASB_FILES_CANCELLED;
    if (value->type==ASB_FILES_SYMLINK) return ASB_FILES_LINKS_PRESENT;
    if (value->type!=ASB_FILES_DIRECTORY) return 0;
    if (scan->depth>=128) return ASB_FILES_INVALID;
    char *path=malloc(ASB_FILES_PATH_MAX);if (!path) return ASB_FILES_MEMORY;
    LinkScan child={path,scan->depth+1,scan->cancelled,scan->context};
    uint32_t error=join_path(path,scan->path,name)?asb_files_list(path,scan_child,&child):ASB_FILES_INVALID;
    free(path);return (int)error;
}

uint32_t asb_files_check_links(const char *path,int (*cancelled)(void *),void *context)
{
    if (cancelled && cancelled(context)) return ASB_FILES_CANCELLED;
    AsbFilesInfo value;
    uint32_t error=info(path,&value);
    if (error) return error;
    if (value.type==ASB_FILES_SYMLINK) return ASB_FILES_LINKS_PRESENT;
    if (value.type!=ASB_FILES_DIRECTORY) return 0;
    LinkScan scan={path,0,cancelled,context};return asb_files_list(path,scan_child,&scan);
}

uint32_t asb_files_check_destination(const char *path)
{
    char parent[ASB_FILES_PATH_MAX];
    if (!destination_parent(path,parent)) return ASB_FILES_INVALID;
    AsbFilesInfo value;
    uint32_t error=info(parent,&value);
    if (error) return error;
    if (value.type==ASB_FILES_SYMLINK) return ASB_FILES_LINKS_PRESENT;
    if (value.type!=ASB_FILES_DIRECTORY) return ASB_FILES_INVALID;
    error=info(path,&value);
    if (error==ASB_FILES_NOT_FOUND) return 0;
    return error?error:value.type==ASB_FILES_SYMLINK?ASB_FILES_LINKS_PRESENT:0;
}

static int cancelled(AsbFilesStream *s) { return s->cancelled && s->cancelled(s->context); }
static uint32_t read_bytes(AsbFilesStream *s,void *p,size_t n) { return cancelled(s)?ASB_FILES_CANCELLED:(uint32_t)s->read(s->context,p,n); }
static uint32_t write_bytes(AsbFilesStream *s,const void *p,size_t n) { return cancelled(s)?ASB_FILES_CANCELLED:(uint32_t)s->write(s->context,p,n); }
static uint32_t status_write(AsbFilesStream *s,uint32_t status) { return write_bytes(s,&status,sizeof(status)); }
static uint32_t status_read(AsbFilesStream *s) { uint32_t status=0,error=read_bytes(s,&status,sizeof(status));return error?error:status; }
static uint64_t checksum(uint64_t hash,const unsigned char *data,size_t size)
{
    for (size_t i=0;i<size;++i) { hash^=data[i];hash*=1099511628211ull; }
    return hash;
}
typedef struct { uint64_t size,modified,modified_ns; } FileStamp;
static int file_stamp(FILE *file,FileStamp *stamp)
{
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION data;
    if (!GetFileInformationByHandle((HANDLE)_get_osfhandle(_fileno(file)),&data)) return 0;
    stamp->size=((uint64_t)data.nFileSizeHigh<<32)|data.nFileSizeLow;
    stamp->modified=((uint64_t)data.ftLastWriteTime.dwHighDateTime<<32)|data.ftLastWriteTime.dwLowDateTime;
    stamp->modified_ns=0;
#else
    struct stat data;if (fstat(fileno(file),&data)) return 0;
    stamp->size=(uint64_t)data.st_size;
#ifdef __APPLE__
    stamp->modified=(uint64_t)data.st_mtimespec.tv_sec;stamp->modified_ns=(uint64_t)data.st_mtimespec.tv_nsec;
#else
    stamp->modified=(uint64_t)data.st_mtim.tv_sec;stamp->modified_ns=(uint64_t)data.st_mtim.tv_nsec;
#endif
#endif
    return 1;
}
static uint32_t message_write(AsbFilesStream *s,uint32_t type,uint32_t error,const char *path,uint64_t size,uint32_t flags)
{
    size_t n=path?strlen(path):0;if (n>=ASB_FILES_PATH_MAX) return ASB_FILES_INVALID;
    Message message={type,error,(uint32_t)n,flags,size};
    if (!n) return write_bytes(s,&message,sizeof(message));
    unsigned char frame[sizeof(Message)+ASB_FILES_PATH_MAX];
    memcpy(frame,&message,sizeof(message));memcpy(frame+sizeof(message),path,n);
    return write_bytes(s,frame,sizeof(message)+n);
}
static uint32_t message_read(AsbFilesStream *s,Message *message,char *path,size_t capacity)
{
    uint32_t e=read_bytes(s,message,sizeof(*message));if (e) return e;
    if (!path || message->flags>1 || message->path_length>=capacity || message->path_length>=ASB_FILES_PATH_MAX) return ASB_FILES_DATA;
    if (message->path_length) {
        e=read_bytes(s,path,message->path_length);if (e) return e;
        if (memchr(path,0,message->path_length)) return ASB_FILES_DATA;
    }
    path[message->path_length]=0;return 0;
}

static uint32_t sender_error(AsbFilesStream *s,uint32_t error)
{
    message_write(s,FILES_ERROR,error,NULL,0,0);return error;
}

static uint32_t receiver_error(AsbFilesStream *s,uint32_t error)
{
    Message message;char path[ASB_FILES_PATH_MAX];
    if (!message_read(s,&message,path,sizeof(path)) && (message.type==ASB_FILES_FILE || message.type==ASB_FILES_DIRECTORY)) status_write(s,error);
    return error;
}
static uint32_t request_write(AsbFilesStream *s,uint32_t operation,uint32_t mode,const char *path)
{
    size_t n=strlen(path);if (n>=ASB_FILES_PATH_MAX) return ASB_FILES_INVALID;
    Request request={FILES_MAGIC,FILES_VERSION,operation,mode,(uint32_t)n};
    uint32_t e=write_bytes(s,&request,sizeof(request));
    if (!e) e=status_read(s);
    if (!e && n) e=write_bytes(s,path,n);
    return e?e:status_read(s);
}

typedef struct {
    AsbFilesStream *stream;
    unsigned pending;
    size_t bytes;
    unsigned char file_complete[FILES_WINDOW_STATUSES];
} SendWindow;

static uint32_t drain_window(SendWindow *window)
{
    AsbFilesStream *s=window->stream;uint32_t error=0;unsigned completed=0;
    for (unsigned i=0;i<window->pending;++i) {
        error=status_read(s);if (error) break;
        completed+=window->file_complete[i];
    }
    window->pending=0;window->bytes=0;
    if (completed && s->progress) s->progress(s->context,0,0,completed);
    return error;
}

static uint32_t reserve_window(SendWindow *window,size_t bytes,unsigned statuses)
{
    if (bytes>FILES_WINDOW_BYTES || statuses>FILES_WINDOW_STATUSES) return ASB_FILES_INVALID;
    if (bytes>FILES_WINDOW_BYTES-window->bytes || statuses>FILES_WINDOW_STATUSES-window->pending) return drain_window(window);
    return 0;
}

typedef struct { SendWindow *window;const char *path,*relative;unsigned depth;int links;uint64_t *skipped; } SendTree;
static uint32_t send_tree(SendWindow *,const char *,const char *,uint32_t,unsigned,int,uint64_t *);

static int send_child(void *context,const char *name,const AsbFilesInfo *value)
{
    SendTree *tree=context;
    AsbFilesStream *s=tree->window->stream;
    char *path=malloc(ASB_FILES_PATH_MAX*2u);if (!path) return (int)sender_error(s,ASB_FILES_MEMORY);
    char *relative=path+ASB_FILES_PATH_MAX;
    uint32_t error=ASB_FILES_INVALID;
    if (join_path(path,tree->path,name) && join_path(relative,tree->relative,name) && relative_path(relative))
        error=send_tree(tree->window,path,relative,value->type,tree->depth+1,tree->links,tree->skipped);
    else sender_error(s,error);
    free(path);return (int)error;
}

static uint32_t send_tree(SendWindow *window,const char *path,const char *relative,uint32_t type,unsigned depth,int links,uint64_t *skipped)
{
    AsbFilesStream *s=window->stream;
    if (cancelled(s)) return ASB_FILES_CANCELLED;
    if (depth>128) return sender_error(s,ASB_FILES_INVALID);
    AsbFilesInfo value;uint32_t e=info(path,&value);
    if (e==ASB_FILES_LINKS_PRESENT || (!e && value.type==ASB_FILES_SYMLINK)) {
        if (*relative && links==ASB_FILES_LINKS_SKIP) { if (skipped) ++*skipped;return 0; }
        return sender_error(s,ASB_FILES_LINKS_PRESENT);
    }
    if (e) return sender_error(s,e);
    if (value.type!=type) return sender_error(s,ASB_FILES_UNSUPPORTED);
    if (type!=ASB_FILES_FILE && type!=ASB_FILES_DIRECTORY) return sender_error(s,ASB_FILES_UNSUPPORTED);
    if (type==ASB_FILES_DIRECTORY) {
        size_t bytes=sizeof(Message)+strlen(relative);
        if (*relative) e=reserve_window(window,bytes,1);
        if (!e) e=message_write(s,type,0,relative,0,0);
        if (!e && *relative) { window->bytes+=bytes;window->file_complete[window->pending++]=0; }
        else if (!e) e=status_read(s);
        SendTree tree={window,path,relative,depth,links,skipped};return e?e:asb_files_list(path,send_child,&tree);
    }
    uint64_t size=0;FILE *file=open_file(path,NULL,&size);if (!file) return sender_error(s,io_error());
    FileStamp before,after;
    if (!file_stamp(file,&before) || before.size!=size) { fclose(file);return sender_error(s,ASB_FILES_DATA); }
    size_t capacity=(size_t)(size>FILES_CHUNK?FILES_CHUNK:size);
    unsigned char *buffer=malloc(capacity+sizeof(uint64_t));if (!buffer) { fclose(file);return sender_error(s,ASB_FILES_MEMORY); }
    int pipelined=*relative && size<=FILES_WINDOW_FILE_MAX;
    size_t bytes=pipelined?sizeof(Message)+strlen(relative)+(size_t)size+sizeof(uint64_t):0;
    e=pipelined?reserve_window(window,bytes,2):drain_window(window);
    if (!e) e=message_write(s,type,0,relative,size,0);
    if (!e && pipelined) { window->bytes+=bytes;window->file_complete[window->pending++]=0; }
    else if (!e) e=status_read(s);
    uint64_t remain=size,hash=14695981039346656037ull;
    if (s->progress) s->progress(s->context,0,size,0);
    while (!e) {
        size_t n=remain>capacity?capacity:(size_t)remain;
        if (fread(buffer,1,n,file)!=n) { e=ASB_FILES_DATA;break; }
        hash=checksum(hash,buffer,n);
        int last=remain==n;
        if (last) {
            if (fgetc(file)!=EOF || ferror(file) || !file_stamp(file,&after) ||
                before.size!=after.size || before.modified!=after.modified || before.modified_ns!=after.modified_ns) { e=ASB_FILES_DATA;break; }
            memcpy(buffer+n,&hash,sizeof(hash));
        }
        e=write_bytes(s,buffer,n+(last?sizeof(hash):0));
        if (!e) { remain-=n;if (n && s->progress) s->progress(s->context,n,size,0); }
        if (last) break;
    }
    if (!e && pipelined) window->file_complete[window->pending++]=1;
    else if (!e) {
        e=status_read(s);
        if (!e && s->progress) s->progress(s->context,0,size,1);
    }
    free(buffer);fclose(file);return e;
}

static uint32_t send_transfer(AsbFilesStream *s,const char *path,uint32_t mode,int links,uint64_t *skipped,int report_skipped)
{
    SendWindow window={.stream=s};
    uint32_t e=send_tree(&window,path,"",mode,0,links,skipped);
    if (e==ASB_FILES_PIPE || e==ASB_FILES_TIMEOUT) {
        uint32_t pending=drain_window(&window);
        if (pending && pending!=ASB_FILES_PIPE && pending!=ASB_FILES_TIMEOUT) e=pending;
    } else if (!e) e=drain_window(&window);
    if (e) return e;
    e=message_write(s,FILES_END,0,NULL,report_skipped && skipped?*skipped:0,0);return e?e:status_read(s);
}

static uint32_t receive_file(AsbFilesStream *s,const FileStage *stage,const char *path,uint64_t size)
{
    FILE *file=open_file(path,stage,NULL);uint32_t e=file?0:io_error();
    size_t capacity=(size_t)(size>FILES_CHUNK?FILES_CHUNK:size);
    unsigned char *buffer=file?malloc(capacity?capacity:1):NULL;if (file && !buffer) e=ASB_FILES_MEMORY;
    uint32_t status=status_write(s,e);if (!e) e=status;
    if (e) { if (file) fclose(file);free(buffer);return e; }
    uint64_t remain=size,hash=14695981039346656037ull,expected=0;
    if (s->progress) s->progress(s->context,0,size,0);
    while (!e && remain) {
        size_t n=remain>capacity?capacity:(size_t)remain;
        e=read_bytes(s,buffer,n);if (e) break;
        hash=checksum(hash,buffer,n);
        if (fwrite(buffer,1,n,file)!=n) { e=ASB_FILES_WRITE;break; }
        remain-=n;if (s->progress) s->progress(s->context,n,size,0);
    }
    if (!e) e=read_bytes(s,&expected,sizeof(expected));
    if (!e && expected!=hash) e=ASB_FILES_DATA;
    if (!e && !flush_file(file)) e=ASB_FILES_WRITE;
    if (file && fclose(file) && !e) e=ASB_FILES_WRITE;
    free(buffer);
    if (!remain) { status=status_write(s,e);if (!e) e=status; }
    if (!e && s->progress) s->progress(s->context,0,size,1);
    return e;
}

static uint32_t receive_transfer(AsbFilesStream *s,const char *destination,uint32_t mode,uint64_t *skipped)
{
    char parent[ASB_FILES_PATH_MAX];FileStage stage;
    const char *name=destination_parent(destination,parent);
    if (!name) return receiver_error(s,ASB_FILES_INVALID);
    uint32_t checked=asb_files_check_destination(destination);
    if (checked) return receiver_error(s,checked);
    AsbFilesInfo exists;uint32_t e=info(destination,&exists);
    if (!e) return receiver_error(s,exists.type==ASB_FILES_SYMLINK?ASB_FILES_LINKS_PRESENT:ASB_FILES_EXISTS);
    if (e!=ASB_FILES_NOT_FOUND) return receiver_error(s,e);
    e=stage_directory(parent,&stage);if (e) return receiver_error(s,e);
    int started=0,complete=0;
    for (;;) {
        Message message;char relative[ASB_FILES_PATH_MAX],path[ASB_FILES_PATH_MAX];
        e=message_read(s,&message,relative,sizeof(relative));if (e) break;
        if (message.type==FILES_END) {
            if (!started || message.path_length || message.error || (!skipped && message.size) || message.flags) e=ASB_FILES_DATA;
            else if (cancelled(s)) e=ASB_FILES_CANCELLED;
            else {
                e=publish(&stage,name);
                if (e==ASB_FILES_EXISTS && asb_files_check_destination(destination)==ASB_FILES_LINKS_PRESENT) e=ASB_FILES_LINKS_PRESENT;
            }
            complete=!e;if (complete && skipped) *skipped=message.size;uint32_t ack=status_write(s,e);if (!e && ack) e=ack;break;
        }
        if (message.type==FILES_ERROR) { e=message.error && !message.path_length && !message.size && !message.flags?message.error:ASB_FILES_DATA;break; }
        if (message.error || message.flags || (message.type!=ASB_FILES_FILE && message.type!=ASB_FILES_DIRECTORY) ||
            (message.type==ASB_FILES_DIRECTORY && message.size)) e=ASB_FILES_DATA;
        else if (!started) {
            if (message.type!=mode || message.path_length) e=ASB_FILES_DATA;
            else { memcpy(path,"data",sizeof("data"));started=1; }
        } else if (mode!=ASB_FILES_DIRECTORY || !relative_path(relative) || !join_path(path,"data",relative)) e=ASB_FILES_DATA;
        if (e) { status_write(s,e);break; }
        if (message.type==ASB_FILES_DIRECTORY) {
            e=make_directory(&stage,path);uint32_t ack=status_write(s,e);if (!e) e=ack;
        } else e=receive_file(s,&stage,path,message.size);
        if (e) break;
    }
    remove_stage(&stage);
    return complete?0:e;
}

static int list_entry(void *context,const char *name,const AsbFilesInfo *value)
{
    AsbFilesStream *s=context;
    uint32_t e=message_write(s,value->type,0,name,value->type==ASB_FILES_FILE?value->size:0,value->hidden);
    if (!e) e=write_bytes(s,&value->modified_ms,sizeof(value->modified_ms));
    return (int)e;
}

uint32_t asb_files_remote_list(AsbFilesStream *s,const char *path,char *resolved,size_t capacity,AsbFilesEntry callback,void *context)
{
    uint32_t e=request_write(s,ASB_FILES_LIST,ASB_FILES_LIST_METADATA,path);if (e) return e;
    Message message;e=message_read(s,&message,resolved,capacity);
    if (e || message.type!=FILES_PATH || message.error || message.flags || message.size || !*resolved) return e?e:ASB_FILES_DATA;
    for (;;) {
        char name[ASB_FILES_PATH_MAX];e=message_read(s,&message,name,sizeof(name));if (e) return e;
        if (message.type==FILES_END) return message.flags || message.path_length || message.size?ASB_FILES_DATA:message.error;
        if ((message.type<ASB_FILES_FILE || message.type>ASB_FILES_OTHER) && message.type!=ASB_FILES_SYMLINK) return ASB_FILES_DATA;
        if (message.error ||
            (message.type!=ASB_FILES_FILE && message.size) || !asb_files_valid_child(name,0)) return ASB_FILES_DATA;
        AsbFilesInfo value={message.type,message.flags,message.size,ASB_FILES_MODIFIED_UNKNOWN};
        e=read_bytes(s,&value.modified_ms,sizeof(value.modified_ms));if (e) return e;
        e=(uint32_t)callback(context,name,&value);if (e) return e;
    }
}

uint32_t asb_files_transfer(AsbFilesStream *s,uint32_t operation,uint32_t mode,const char *local,const char *remote,int links,uint64_t *skipped)
{
    if ((mode!=ASB_FILES_FILE && mode!=ASB_FILES_DIRECTORY) || (operation!=ASB_FILES_SEND && operation!=ASB_FILES_RECEIVE)) return ASB_FILES_INVALID;
    uint32_t e=0;
    if (operation==ASB_FILES_RECEIVE) e=asb_files_check_destination(local);
    else {
        AsbFilesInfo value;e=info(local,&value);
        if (!e && value.type==ASB_FILES_SYMLINK) e=ASB_FILES_LINKS_PRESENT;
    }
    if (e) return e;
    int remote_skip=operation==ASB_FILES_RECEIVE && links==ASB_FILES_LINKS_SKIP;
    e=request_write(s,operation==ASB_FILES_SEND?ASB_FILES_RECEIVE:remote_skip?FILES_SEND_SKIP:ASB_FILES_SEND,mode,remote);
    if (e) return e;
    return operation==ASB_FILES_SEND?send_transfer(s,local,mode,links,skipped,0):receive_transfer(s,local,mode,remote_skip?skipped:NULL);
}

uint32_t asb_files_serve(AsbFilesStream *s,const char *home,int (*scan_cancelled)(void *))
{
    Request request;char path[ASB_FILES_PATH_MAX],resolved[ASB_FILES_PATH_MAX];
    uint32_t e=read_bytes(s,&request,sizeof(request));if (e) return e;
    if (request.magic!=FILES_MAGIC || request.version!=FILES_VERSION) { status_write(s,ASB_FILES_UNSUPPORTED);return ASB_FILES_UNSUPPORTED; }
    if (request.path_length>=sizeof(path) || ((request.operation<ASB_FILES_LIST || request.operation>ASB_FILES_RECEIVE) && request.operation!=FILES_SEND_SKIP) ||
        (request.operation==ASB_FILES_LIST?request.mode!=ASB_FILES_LIST_METADATA:
            request.mode!=ASB_FILES_FILE && request.mode!=ASB_FILES_DIRECTORY)) {
        status_write(s,ASB_FILES_INVALID);return ASB_FILES_INVALID;
    }
    if ((e=status_write(s,0))!=0) return e;
    e=read_bytes(s,path,request.path_length);if (e) return e;
    if (memchr(path,0,request.path_length)) e=ASB_FILES_INVALID;
    path[request.path_length]=0;
    if (!e) e=home?asb_files_resolve(home,path,resolved):ASB_FILES_NOT_READY;
    if (!e && request.operation==ASB_FILES_RECEIVE)
        e=asb_files_check_destination(resolved);
    else if (!e) {
        AsbFilesInfo value;e=info(resolved,&value);
        if (!e && value.type==ASB_FILES_SYMLINK) e=ASB_FILES_LINKS_PRESENT;
        if (!e && value.type!=(request.operation==ASB_FILES_LIST?ASB_FILES_DIRECTORY:request.mode)) e=ASB_FILES_INVALID;
    }
    if (!e && request.operation==ASB_FILES_SEND && request.mode==ASB_FILES_DIRECTORY)
        e=asb_files_check_links(resolved,scan_cancelled,s->context);
    uint32_t ack=status_write(s,e);if (e || ack) return e?e:ack;
    if (request.operation==ASB_FILES_LIST) {
        e=message_write(s,FILES_PATH,0,resolved,0,0);
        if (!e) e=asb_files_list(resolved,list_entry,s);
        ack=message_write(s,FILES_END,e,NULL,0,0);return e?e:ack;
    }
    if (request.operation==FILES_SEND_SKIP) {
        uint64_t skipped=0;return send_transfer(s,resolved,request.mode,ASB_FILES_LINKS_SKIP,&skipped,1);
    }
    return request.operation==ASB_FILES_SEND?send_transfer(s,resolved,request.mode,ASB_FILES_LINKS_REJECT,NULL,0):receive_transfer(s,resolved,request.mode,NULL);
}
