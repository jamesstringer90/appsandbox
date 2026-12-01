#include "asb_files.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#include <wchar.h>
#include <io.h>
#include <fcntl.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#include <linux/fs.h>
#endif
#endif

#include "asb_fs.h"

#define FILES_MAGIC 0x46425341u
#define FILES_VERSION 1u
#define FILES_POLICY_VERSION 3u
#define FILES_CHECK_LINKS 4u
#define FILES_SEND_SKIP 5u
#define FILES_CHUNK (1024u*1024u)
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
    default:return ASB_FILES_WRITE;
    }
#else
    switch (errno) {
    case ENOENT:case ENOTDIR:return ASB_FILES_NOT_FOUND;
    case EACCES:case EPERM:return ASB_FILES_DENIED;
    case EEXIST:return ASB_FILES_EXISTS;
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

#ifdef _WIN32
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

static uint32_t entry_type(DWORD attributes,DWORD tag)
{
    if (attributes&FILE_ATTRIBUTE_REPARSE_POINT) return tag==IO_REPARSE_TAG_SYMLINK?ASB_FILES_SYMLINK:ASB_FILES_OTHER;
    return attributes&FILE_ATTRIBUTE_DIRECTORY?ASB_FILES_DIRECTORY:ASB_FILES_FILE;
}

static uint32_t info(const char *path,AsbFilesInfo *value)
{
    wchar_t *wide=wide_path(path);if (!wide) return ASB_FILES_INVALID;
    WIN32_FILE_ATTRIBUTE_DATA data;
    BOOL ok=GetFileAttributesExW(wide,GetFileExInfoStandard,&data);uint32_t error=ok?0:io_error();DWORD tag=0;
    if (!error && (data.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)) {
        WIN32_FIND_DATAW entry;HANDLE search=FindFirstFileW(wide,&entry);
        if (search==INVALID_HANDLE_VALUE) error=io_error();
        else { tag=entry.dwReserved0;FindClose(search); }
    }
    free(wide);
    if (error) return error;
    value->type=entry_type(data.dwFileAttributes,tag);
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
    AsbFilesInfo root;uint32_t error=info(path,&root);
    if (error || root.type!=ASB_FILES_DIRECTORY) return error?error:ASB_FILES_INVALID;
    char *name=malloc(ASB_FILES_PATH_MAX);if (!name) return ASB_FILES_MEMORY;
    if (!join_path(name,path,"*")) { free(name);return ASB_FILES_INVALID; }
    wchar_t *wide=wide_path(name);if (!wide) { free(name);return ASB_FILES_INVALID; }
    WIN32_FIND_DATAW data;HANDLE search=FindFirstFileW(wide,&data);free(wide);
    if (search==INVALID_HANDLE_VALUE) { error=GetLastError()==ERROR_FILE_NOT_FOUND?0:io_error();free(name);return error; }
    do {
        if (!wcscmp(data.cFileName,L".") || !wcscmp(data.cFileName,L"..")) continue;
        if (!WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,data.cFileName,-1,name,ASB_FILES_PATH_MAX,NULL,NULL)) { error=ASB_FILES_INVALID;break; }
        AsbFilesInfo entry={entry_type(data.dwFileAttributes,data.dwReserved0),
            !!(data.dwFileAttributes&FILE_ATTRIBUTE_HIDDEN),
            ((uint64_t)data.nFileSizeHigh<<32)|data.nFileSizeLow,modified_ms(data.ftLastWriteTime)};
        if ((error=(uint32_t)callback(context,name,&entry))!=0) break;
    } while (FindNextFileW(search,&data));
    if (!error && GetLastError()!=ERROR_NO_MORE_FILES) error=io_error();
    FindClose(search);free(name);return error;
}

static uint32_t make_directory(const char *path)
{
    wchar_t *wide=wide_path(path);if (!wide) return ASB_FILES_INVALID;
    uint32_t e=CreateDirectoryW(wide,NULL)?0:io_error();free(wide);return e;
}

static FILE *open_file(const char *path,int write,uint64_t *size)
{
    wchar_t *wide=wide_path(path);if (!wide) return NULL;
    HANDLE handle=CreateFileW(wide,write?GENERIC_WRITE:GENERIC_READ,write?0:FILE_SHARE_READ,
        NULL,write?CREATE_NEW:OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    free(wide);if (handle==INVALID_HANDLE_VALUE) return NULL;
    BY_HANDLE_FILE_INFORMATION data;
    if (!GetFileInformationByHandle(handle,&data) || data.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) {
        CloseHandle(handle);SetLastError(ERROR_ACCESS_DENIED);return NULL;
    }
    if (size) *size=((uint64_t)data.nFileSizeHigh<<32)|data.nFileSizeLow;
    int fd=_open_osfhandle((intptr_t)handle,write?_O_WRONLY|_O_BINARY:_O_RDONLY|_O_BINARY);
    if (fd<0) { CloseHandle(handle);return NULL; }
    FILE *f=_fdopen(fd,write?"wb":"rb");if (!f) _close(fd);return f;
}

static int flush_file(FILE *f) { return fflush(f)==0 && FlushFileBuffers((HANDLE)_get_osfhandle(_fileno(f))); }
static uint32_t publish(const char *source,const char *destination)
{
    wchar_t *a=wide_path(source),*b=wide_path(destination);uint32_t error=ASB_FILES_INVALID;
    if (a && b) error=MoveFileExW(a,b,MOVEFILE_WRITE_THROUGH)?0:io_error();
    free(a);free(b);return error;
}
static int remove_stage(const char *path)
{
    wchar_t *wide=wide_path(path);if (!wide) return 0;
    HANDLE root=CreateFileW(wide,DELETE|FILE_READ_ATTRIBUTES|FILE_WRITE_ATTRIBUTES|FILE_LIST_DIRECTORY,
        FILE_SHARE_READ,NULL,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,NULL);
    free(wide);if (root==INVALID_HANDLE_VALUE) return 0;
    int removed=asb_fs_remove_tree(root);CloseHandle(root);return removed;
}
static uint32_t stage_directory(const char *parent,char *out)
{
    static volatile LONG sequence;
    for (unsigned i=0;i<128;++i) {
        char name[96];snprintf(name,sizeof(name),".appsandbox-transfer-%08lx-%016llx-%08lx",GetCurrentProcessId(),(unsigned long long)GetTickCount64(),(unsigned long)InterlockedIncrement(&sequence));
        if (!join_path(out,parent,name)) return ASB_FILES_INVALID;
        uint32_t error=make_directory(out);if (error!=ASB_FILES_EXISTS) return error;
    }
    return ASB_FILES_BUSY;
}
#else
static uint32_t info(const char *path,AsbFilesInfo *value)
{
    struct stat st;if (lstat(path,&st)) return io_error();
    value->type=S_ISREG(st.st_mode)?ASB_FILES_FILE:S_ISDIR(st.st_mode)?ASB_FILES_DIRECTORY:S_ISLNK(st.st_mode)?ASB_FILES_SYMLINK:ASB_FILES_OTHER;
    const char *name=strrchr(path,'/');value->hidden=(name?name+1:path)[0]=='.';
#ifdef __APPLE__
    value->hidden|=!!(st.st_flags&UF_HIDDEN);
    value->modified_ms=(int64_t)st.st_mtimespec.tv_sec*1000+st.st_mtimespec.tv_nsec/1000000;
#else
    value->modified_ms=(int64_t)st.st_mtim.tv_sec*1000+st.st_mtim.tv_nsec/1000000;
#endif
    value->size=value->type==ASB_FILES_FILE?(uint64_t)st.st_size:0;return 0;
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
    AsbFilesInfo root;uint32_t error=info(path,&root);
    if (error || root.type!=ASB_FILES_DIRECTORY) return error?error:ASB_FILES_INVALID;
    DIR *directory=opendir(path);if (!directory) return io_error();
    char *child=malloc(ASB_FILES_PATH_MAX);if (!child) { closedir(directory);return ASB_FILES_MEMORY; }
    struct dirent *entry;
    for (;;) {
        errno=0;entry=readdir(directory);if (!entry) { if (errno) error=io_error();break; }
        if (!strcmp(entry->d_name,".") || !strcmp(entry->d_name,"..")) continue;
        AsbFilesInfo value;
        if (!join_path(child,path,entry->d_name)) { error=ASB_FILES_INVALID;break; }
        error=info(child,&value);if (error) break;
        error=(uint32_t)callback(context,entry->d_name,&value);if (error) break;
    }
    closedir(directory);free(child);return error;
}
static uint32_t make_directory(const char *path) { return mkdir(path,0700)?io_error():0; }
static FILE *open_file(const char *path,int write,uint64_t *size)
{
    int fd=open(path,(write?O_WRONLY|O_CREAT|O_EXCL:O_RDONLY)|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
    if (fd<0) return NULL;
    struct stat st;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode)) { close(fd);errno=EACCES;return NULL; }
    if (size) *size=(uint64_t)st.st_size;
    FILE *f=fdopen(fd,write?"wb":"rb");if (!f) close(fd);return f;
}
static int flush_file(FILE *f) { return fflush(f)==0 && fsync(fileno(f))==0; }
static uint32_t publish(const char *source,const char *destination)
{
#ifdef __APPLE__
    return renamex_np(source,destination,RENAME_EXCL)?io_error():0;
#elif defined(__linux__)
    return syscall(SYS_renameat2,AT_FDCWD,source,AT_FDCWD,destination,RENAME_NOREPLACE)?io_error():0;
#else
    return ASB_FILES_UNSUPPORTED;
#endif
}
static int remove_stage(const char *path)
{
    int fd=open(path,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return 0;
    int removed=asb_fs_remove_contents(fd);close(fd);
    return removed && rmdir(path)==0;
}
static uint32_t stage_directory(const char *parent,char *out)
{
    if (!join_path(out,parent,".appsandbox-transfer-XXXXXXXX")) return ASB_FILES_INVALID;
    return mkdtemp(out)?0:io_error();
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
    LinkScan scan={path,0,cancelled,context};return asb_files_list(path,scan_child,&scan);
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
static uint32_t request_write(AsbFilesStream *s,uint32_t operation,uint32_t mode,const char *path,int *unsupported)
{
    if (unsupported) *unsupported=0;
    size_t n=strlen(path);if (n>=ASB_FILES_PATH_MAX) return ASB_FILES_INVALID;
    int extended=operation==FILES_CHECK_LINKS || operation==FILES_SEND_SKIP;
    Request request={FILES_MAGIC,extended?FILES_POLICY_VERSION:FILES_VERSION,operation,mode,(uint32_t)n};
    uint32_t e=write_bytes(s,&request,sizeof(request));
    if (!e && extended) { e=status_read(s);if (unsupported && e==ASB_FILES_UNSUPPORTED) *unsupported=1; }
    if (!e && n) e=write_bytes(s,path,n);
    return e?e:status_read(s);
}

uint32_t asb_files_remote_check_links(AsbFilesStream *s,const char *path,int *unsupported)
{
    return request_write(s,FILES_CHECK_LINKS,ASB_FILES_DIRECTORY,path,unsupported);
}

typedef struct { AsbFilesStream *stream;const char *path,*relative;unsigned depth;int links;uint64_t *skipped; } SendTree;
static uint32_t send_tree(AsbFilesStream *,const char *,const char *,uint32_t,unsigned,int,uint64_t *);

static int send_child(void *context,const char *name,const AsbFilesInfo *value)
{
    SendTree *tree=context;
    char *path=malloc(ASB_FILES_PATH_MAX*2u);if (!path) return (int)sender_error(tree->stream,ASB_FILES_MEMORY);
    char *relative=path+ASB_FILES_PATH_MAX;
    uint32_t error=ASB_FILES_INVALID;
    if (join_path(path,tree->path,name) && join_path(relative,tree->relative,name) && relative_path(relative))
        error=send_tree(tree->stream,path,relative,value->type,tree->depth+1,tree->links,tree->skipped);
    else sender_error(tree->stream,error);
    free(path);return (int)error;
}

static uint32_t send_tree(AsbFilesStream *s,const char *path,const char *relative,uint32_t type,unsigned depth,int links,uint64_t *skipped)
{
    if (cancelled(s)) return ASB_FILES_CANCELLED;
    if (depth>128) return sender_error(s,ASB_FILES_INVALID);
    AsbFilesInfo value;uint32_t e=info(path,&value);if (e) return sender_error(s,e);
    if (value.type==ASB_FILES_SYMLINK && *relative) {
        if (links==ASB_FILES_LINKS_SKIP) { if (skipped) ++*skipped;return 0; }
        if (links==ASB_FILES_LINKS_REJECT) return sender_error(s,ASB_FILES_LINKS_PRESENT);
    }
    if (value.type!=type) return sender_error(s,ASB_FILES_UNSUPPORTED);
    if (type!=ASB_FILES_FILE && type!=ASB_FILES_DIRECTORY) return sender_error(s,ASB_FILES_UNSUPPORTED);
    if (type==ASB_FILES_DIRECTORY) {
        e=message_write(s,type,0,relative,0,0);if (!e) e=status_read(s);
        SendTree tree={s,path,relative,depth,links,skipped};return e?e:asb_files_list(path,send_child,&tree);
    }
    uint64_t size=0;FILE *file=open_file(path,0,&size);if (!file) return sender_error(s,io_error());
    FileStamp before,after;
    if (!file_stamp(file,&before) || before.size!=size) { fclose(file);return sender_error(s,ASB_FILES_DATA); }
    size_t capacity=(size_t)(size>FILES_CHUNK?FILES_CHUNK:size);
    unsigned char *buffer=malloc(capacity+sizeof(uint64_t));if (!buffer) { fclose(file);return sender_error(s,ASB_FILES_MEMORY); }
    e=message_write(s,type,0,relative,size,0);if (!e) e=status_read(s);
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
    if (!e) e=status_read(s);
    if (!e && s->progress) s->progress(s->context,0,size,1);
    free(buffer);fclose(file);return e;
}

static uint32_t send_transfer(AsbFilesStream *s,const char *path,uint32_t mode,int links,uint64_t *skipped,int report_skipped)
{
    uint32_t e=send_tree(s,path,"",mode,0,links,skipped);
    if (e) return e;
    e=message_write(s,FILES_END,0,NULL,report_skipped && skipped?*skipped:0,0);return e?e:status_read(s);
}

static uint32_t receive_file(AsbFilesStream *s,const char *path,uint64_t size)
{
    FILE *file=open_file(path,1,NULL);uint32_t e=file?0:io_error();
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
    char parent[ASB_FILES_PATH_MAX],stage[ASB_FILES_PATH_MAX],root[ASB_FILES_PATH_MAX];
    size_t n=strlen(destination);if (!n || n>=sizeof(parent)) return receiver_error(s,ASB_FILES_INVALID);
    memcpy(parent,destination,n+1);char *sep=strrchr(parent,'/');
#ifdef _WIN32
    char *back=strrchr(parent,'\\');if (back && (!sep || back>sep)) sep=back;
#endif
    if (!sep || !relative_path(sep+1)) return receiver_error(s,ASB_FILES_INVALID);
    if (sep==parent || (sep==parent+2 && parent[1]==':')) sep[1]=0;else *sep=0;
    AsbFilesInfo exists;uint32_t e=info(destination,&exists);
    if (!e) return receiver_error(s,ASB_FILES_EXISTS);
    if (e!=ASB_FILES_NOT_FOUND) return receiver_error(s,e);
    e=stage_directory(parent,stage);if (e) return receiver_error(s,e);
    if (!join_path(root,stage,"data")) { remove_stage(stage);return receiver_error(s,ASB_FILES_INVALID); }
    int started=0,complete=0;
    for (;;) {
        Message message;char relative[ASB_FILES_PATH_MAX],path[ASB_FILES_PATH_MAX];
        e=message_read(s,&message,relative,sizeof(relative));if (e) break;
        if (message.type==FILES_END) {
            if (!started || message.path_length || message.error || (!skipped && message.size) || message.flags) e=ASB_FILES_DATA;
            else e=publish(root,destination);
            complete=!e;if (complete && skipped) *skipped=message.size;uint32_t ack=status_write(s,e);if (!e && ack) e=ack;break;
        }
        if (message.type==FILES_ERROR) { e=message.error && !message.path_length && !message.size && !message.flags?message.error:ASB_FILES_DATA;break; }
        if (message.error || message.flags || (message.type!=ASB_FILES_FILE && message.type!=ASB_FILES_DIRECTORY) ||
            (message.type==ASB_FILES_DIRECTORY && message.size)) e=ASB_FILES_DATA;
        else if (!started) {
            if (message.type!=mode || message.path_length) e=ASB_FILES_DATA;
            else { memcpy(path,root,strlen(root)+1);started=1; }
        } else if (mode!=ASB_FILES_DIRECTORY || !relative_path(relative) || !join_path(path,root,relative)) e=ASB_FILES_DATA;
        if (e) { status_write(s,e);break; }
        if (message.type==ASB_FILES_DIRECTORY) {
            e=make_directory(path);uint32_t ack=status_write(s,e);if (!e) e=ack;
        } else e=receive_file(s,path,message.size);
        if (e) break;
    }
    remove_stage(stage);
    return complete?0:e;
}

typedef struct { AsbFilesStream *stream;int metadata; } ListStream;

static int list_entry(void *context,const char *name,const AsbFilesInfo *value)
{
    ListStream *list=context;uint32_t type=value->type==ASB_FILES_SYMLINK?ASB_FILES_OTHER:value->type;
    uint32_t e=message_write(list->stream,type,0,name,type==ASB_FILES_FILE?value->size:0,value->hidden);
    if (!e && list->metadata) e=write_bytes(list->stream,&value->modified_ms,sizeof(value->modified_ms));
    return (int)e;
}

uint32_t asb_files_remote_list(AsbFilesStream *s,const char *path,char *resolved,size_t capacity,AsbFilesEntry callback,void *context,int metadata,int *supported)
{
    *supported=0;
    uint32_t e=request_write(s,ASB_FILES_LIST,metadata?ASB_FILES_LIST_METADATA:0,path,NULL);if (e) return e;
    *supported=metadata;
    Message message;e=message_read(s,&message,resolved,capacity);
    if (e || message.type!=FILES_PATH || message.error || message.flags || message.size || !*resolved) return e?e:ASB_FILES_DATA;
    for (;;) {
        char name[ASB_FILES_PATH_MAX];e=message_read(s,&message,name,sizeof(name));if (e) return e;
        if (message.type==FILES_END) return message.flags || message.path_length || message.size?ASB_FILES_DATA:message.error;
        if (message.type<ASB_FILES_FILE || message.type>ASB_FILES_OTHER || message.error ||
            (message.type!=ASB_FILES_FILE && message.size) || !asb_files_valid_child(name,0)) return ASB_FILES_DATA;
        AsbFilesInfo value={message.type,message.flags,message.size,ASB_FILES_MODIFIED_UNKNOWN};
        if (metadata) { e=read_bytes(s,&value.modified_ms,sizeof(value.modified_ms));if (e) return e; }
        e=(uint32_t)callback(context,name,&value);if (e) return e;
    }
}

uint32_t asb_files_transfer(AsbFilesStream *s,uint32_t operation,uint32_t mode,const char *local,const char *remote,int links,uint64_t *skipped)
{
    if ((mode!=ASB_FILES_FILE && mode!=ASB_FILES_DIRECTORY) || (operation!=ASB_FILES_SEND && operation!=ASB_FILES_RECEIVE)) return ASB_FILES_INVALID;
    int remote_skip=operation==ASB_FILES_RECEIVE && mode==ASB_FILES_DIRECTORY && links==ASB_FILES_LINKS_SKIP;
    uint32_t e=request_write(s,operation==ASB_FILES_SEND?ASB_FILES_RECEIVE:remote_skip?FILES_SEND_SKIP:ASB_FILES_SEND,mode,remote,NULL);
    if (e) return e;
    return operation==ASB_FILES_SEND?send_transfer(s,local,mode,links,skipped,0):receive_transfer(s,local,mode,remote_skip?skipped:NULL);
}

uint32_t asb_files_serve(AsbFilesStream *s,const char *home)
{
    Request request;char path[ASB_FILES_PATH_MAX],resolved[ASB_FILES_PATH_MAX];
    uint32_t e=read_bytes(s,&request,sizeof(request));if (e) return e;
    int extended=request.version==FILES_POLICY_VERSION;
    if (request.magic!=FILES_MAGIC || (!extended && request.version!=FILES_VERSION)) { status_write(s,ASB_FILES_UNSUPPORTED);return ASB_FILES_UNSUPPORTED; }
    if (request.path_length>=sizeof(path) || (extended?
        ((request.operation!=FILES_CHECK_LINKS && request.operation!=FILES_SEND_SKIP) || request.mode!=ASB_FILES_DIRECTORY):
        (request.operation<ASB_FILES_LIST || request.operation>ASB_FILES_RECEIVE ||
        (request.operation==ASB_FILES_LIST?request.mode!=0 && request.mode!=ASB_FILES_LIST_METADATA:request.mode!=ASB_FILES_FILE && request.mode!=ASB_FILES_DIRECTORY)))) {
        status_write(s,ASB_FILES_INVALID);return ASB_FILES_INVALID;
    }
    if (extended && (e=status_write(s,0))!=0) return e;
    e=read_bytes(s,path,request.path_length);if (e) return e;
    if (memchr(path,0,request.path_length)) e=ASB_FILES_INVALID;
    path[request.path_length]=0;
    if (!e) e=home?asb_files_resolve(home,path,resolved):ASB_FILES_NOT_READY;
    if (!e && request.operation!=ASB_FILES_RECEIVE) {
        AsbFilesInfo value;e=info(resolved,&value);
        if (!e && value.type!=(request.operation==ASB_FILES_LIST?ASB_FILES_DIRECTORY:request.mode)) e=ASB_FILES_INVALID;
    }
    if (!e && (request.operation==FILES_CHECK_LINKS || (request.operation==ASB_FILES_SEND && request.mode==ASB_FILES_DIRECTORY)))
        e=asb_files_check_links(resolved,s->cancelled,s->context);
    uint32_t ack=status_write(s,e);if (e || ack) return e?e:ack;
    if (request.operation==FILES_CHECK_LINKS) return 0;
    if (request.operation==ASB_FILES_LIST) {
        e=message_write(s,FILES_PATH,0,resolved,0,0);
        ListStream list={s,request.mode==ASB_FILES_LIST_METADATA};
        if (!e) e=asb_files_list(resolved,list_entry,&list);
        ack=message_write(s,FILES_END,e,NULL,0,0);return e?e:ack;
    }
    if (request.operation==FILES_SEND_SKIP) {
        uint64_t skipped=0;return send_transfer(s,resolved,request.mode,ASB_FILES_LINKS_SKIP,&skipped,1);
    }
    return request.operation==ASB_FILES_SEND?send_transfer(s,resolved,request.mode,ASB_FILES_LINKS_REJECT,NULL,0):receive_transfer(s,resolved,request.mode,NULL);
}
