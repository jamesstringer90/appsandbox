#include "ubuntu_root.h"
#include "ubuntu_client.h"
#include "engine/log.h"
#include "target_arch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <wchar.h>

typedef CRITICAL_SECTION root_mutex;
typedef CONDITION_VARIABLE root_condition;
typedef HANDLE root_thread;
typedef DWORD (WINAPI *root_thread_fn)(void *);
#define ROOT_MUTEX_INIT(m) (InitializeCriticalSection(m), 0)
#define ROOT_CONDITION_INIT(c) (InitializeConditionVariable(c), 0)
#define ROOT_MUTEX_DESTROY(m) DeleteCriticalSection(m)
#define ROOT_CONDITION_DESTROY(c) ((void)(c))
#define ROOT_LOCK(m) EnterCriticalSection(m)
#define ROOT_UNLOCK(m) LeaveCriticalSection(m)
#define ROOT_WAIT(c, m) SleepConditionVariableCS(c, m, INFINITE)
#define ROOT_SIGNAL(c) WakeConditionVariable(c)
#define ROOT_BROADCAST(c) WakeAllConditionVariable(c)
#define ROOT_THREAD_RESULT DWORD WINAPI
#define ROOT_STRDUP _strdup
#else
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

typedef pthread_mutex_t root_mutex;
typedef pthread_cond_t root_condition;
typedef pthread_t root_thread;
typedef void *(*root_thread_fn)(void *);
#define ROOT_MUTEX_INIT(m) pthread_mutex_init(m, NULL)
#define ROOT_CONDITION_INIT(c) pthread_cond_init(c, NULL)
#define ROOT_MUTEX_DESTROY(m) pthread_mutex_destroy(m)
#define ROOT_CONDITION_DESTROY(c) pthread_cond_destroy(c)
#define ROOT_LOCK(m) pthread_mutex_lock(m)
#define ROOT_UNLOCK(m) pthread_mutex_unlock(m)
#define ROOT_WAIT(c, m) pthread_cond_wait(c, m)
#define ROOT_SIGNAL(c) pthread_cond_signal(c)
#define ROOT_BROADCAST(c) pthread_cond_broadcast(c)
#define ROOT_THREAD_RESULT void *
#define ROOT_STRDUP strdup
#endif

static int root_start_thread(root_thread *thread, root_thread_fn work, void *context)
{
#ifdef _WIN32
    *thread = CreateThread(NULL, 0, work, context, 0, NULL);
    return *thread ? 0 : -1;
#else
    return pthread_create(thread, NULL, work, context);
#endif
}

static void root_join_thread(root_thread thread)
{
#ifdef _WIN32
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
#else
    pthread_join(thread, NULL);
#endif
}

static uint64_t root_now_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
#endif
}

#define INGEST_QUEUE_CAP_BYTES   (512ULL * 1024 * 1024)
#define DECOMPRESS_WORKERS_MAX   32
#define WORK_QUEUE_CAP           64
#define LARGE_FILE_BYTES         (128ULL * 1024 * 1024)

typedef struct slot {
    char        *path;
    uint16_t     type;
    uint16_t     mode;
    uint32_t     uid, gid, mtime, rdev;
    uint64_t     size;
    void        *data;
    void        *capability;
    size_t       capability_size;
    char        *symlink_target;
    uint32_t     symlink_target_size;
    uint64_t     mem_bytes;
    struct slot *next;
} slot_t;

typedef struct work_item {
    sqfs_entry_t      entry_copy;
    char             *path_dup;
    struct work_item *next;
} work_item_t;

typedef struct {
    work_item_t       *head, *tail;
    int                count, stop;
    root_mutex   cs;
    root_condition cv_worker, cv_walker;
} work_queue_t;

typedef struct {
    slot_t            *head, *tail;
    uint64_t           outstanding_bytes;
    int                stop;
    root_mutex   cs;
    root_condition cv_consumer, cv_producer;

    sqfs_ctx_t        *sq;
    ext4_writer_t     *ew;

    size_t             n_processed, n_files, n_dirs, n_syms, n_special, n_errors;
    uint64_t           bytes_total;

    /* Set by the orchestrator before workers start, used by the consumer
       to emit a real-fraction progress percentage. */
    uint32_t           total_entries;
    int                small_files;

    work_queue_t       wq;
    ubuntu_progress_t  progress;
} pipeline_t;

static int decide_worker_count(void)
{
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    long count = info.dwNumberOfProcessors;
#else
    long count = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (count < 2) count = 2;
    if (count > DECOMPRESS_WORKERS_MAX) count = DECOMPRESS_WORKERS_MAX;
    return (int)count;
}

static void record_error(pipeline_t *pipeline)
{
    ROOT_LOCK(&pipeline->cs);
    pipeline->n_errors++;
    ROOT_UNLOCK(&pipeline->cs);
}

static uint16_t sqfs_type_to_ifmt(uint16_t t)
{
    switch (t) {
    case SQFS_REG_TYPE: case SQFS_EREG_TYPE: return 0x8000;
    case SQFS_DIR_TYPE: case SQFS_EDIR_TYPE: return 0x4000;
    case SQFS_SYM_TYPE: case SQFS_ESYM_TYPE: return 0xA000;
    case SQFS_BLK_TYPE: case SQFS_EBLK_TYPE: return 0x6000;
    case SQFS_CHR_TYPE: case SQFS_ECHR_TYPE: return 0x2000;
    case SQFS_FIFO_TYPE: case SQFS_EFIFO_TYPE: return 0x1000;
    case SQFS_SOCK_TYPE: case SQFS_ESOCK_TYPE: return 0xC000;
    default: return 0;
    }
}

static void pipeline_push(pipeline_t *p, slot_t *s)
{
    ROOT_LOCK(&p->cs);
    while (p->outstanding_bytes > 0 &&
           p->outstanding_bytes + s->mem_bytes > INGEST_QUEUE_CAP_BYTES &&
           !p->stop) {
        ROOT_WAIT(&p->cv_producer, &p->cs);
    }
    s->next = NULL;
    if (p->tail) p->tail->next = s; else p->head = s;
    p->tail = s;
    p->outstanding_bytes += s->mem_bytes;
    ROOT_SIGNAL(&p->cv_consumer);
    ROOT_UNLOCK(&p->cs);
}

static slot_t *pipeline_pop(pipeline_t *p)
{
    ROOT_LOCK(&p->cs);
    while (!p->head && !p->stop)
        ROOT_WAIT(&p->cv_consumer, &p->cs);
    slot_t *s = p->head;
    if (s) {
        p->head = s->next;
        if (!p->head) p->tail = NULL;
        p->outstanding_bytes -= s->mem_bytes;
        ROOT_SIGNAL(&p->cv_producer);
    }
    ROOT_UNLOCK(&p->cs);
    return s;
}

static void work_queue_push(work_queue_t *q, work_item_t *w)
{
    ROOT_LOCK(&q->cs);
    while (q->count >= WORK_QUEUE_CAP && !q->stop)
        ROOT_WAIT(&q->cv_walker, &q->cs);
    w->next = NULL;
    if (q->tail) q->tail->next = w; else q->head = w;
    q->tail = w;
    q->count++;
    ROOT_SIGNAL(&q->cv_worker);
    ROOT_UNLOCK(&q->cs);
}

static work_item_t *work_queue_pop(work_queue_t *q)
{
    ROOT_LOCK(&q->cs);
    while (!q->head && !q->stop)
        ROOT_WAIT(&q->cv_worker, &q->cs);
    work_item_t *w = q->head;
    if (w) {
        q->head = w->next;
        if (!q->head) q->tail = NULL;
        q->count--;
        ROOT_SIGNAL(&q->cv_walker);
    }
    ROOT_UNLOCK(&q->cs);
    return w;
}

static ROOT_THREAD_RESULT decompress_worker(void *arg)
{
    pipeline_t *p = (pipeline_t *)arg;
    for (;;) {
        work_item_t *w = work_queue_pop(&p->wq);
        if (!w) break;

        slot_t *s = (slot_t *)calloc(1, sizeof(*s));
        if (!s) {
            record_error(p);
            free(w->path_dup); free(w);
            continue;
        }
        s->path  = w->path_dup;
        s->type  = w->entry_copy.type;
        s->mode  = w->entry_copy.mode;
        s->uid   = w->entry_copy.uid;
        s->gid   = w->entry_copy.gid;
        s->mtime = w->entry_copy.mtime;
        s->rdev  = w->entry_copy.rdev;
        s->mem_bytes = 512;

        size_t sz = 0;
        sqfs_entry_t e = w->entry_copy;
        e.path = s->path;
        int rrc = sqfs_read_file(p->sq, &e, &s->data, &sz);
        if (rrc != 0) {
            LOG_E("sqfs_read_file failed");
            free(s->path); free(s);
            record_error(p);
            free(w);
            continue;
        }
        s->size = sz;
        s->mem_bytes += sz;
        if (sqfs_read_capability(p->sq, &e, &s->capability, &s->capability_size) != 0) {
            LOG_E("sqfs_read_capability failed");
            free(s->data); free(s->path); free(s);
            record_error(p);
            free(w);
            continue;
        }
        s->mem_bytes += s->capability_size;
        pipeline_push(p, s);
        free(w);
    }
    return 0;
}

static int producer_cb(const sqfs_entry_t *e, void *user)
{
    pipeline_t *p = (pipeline_t *)user;

    if (e->path[0] == 0) return 0;

    int regular = e->type == SQFS_REG_TYPE || e->type == SQFS_EREG_TYPE;
    if ((regular && e->size < LARGE_FILE_BYTES) != p->small_files) return 0;

    if (regular) {
        work_item_t *w = (work_item_t *)calloc(1, sizeof(*w));
        if (!w) { record_error(p); return 0; }
        w->entry_copy = *e;
        w->path_dup   = ROOT_STRDUP(e->path);
        if (!w->path_dup) { free(w); record_error(p); return 0; }
        work_queue_push(&p->wq, w);
        return 0;
    }

    slot_t *s = (slot_t *)calloc(1, sizeof(*s));
    if (!s) { record_error(p); return 0; }
    s->path  = ROOT_STRDUP(e->path);
    if (!s->path) { free(s); record_error(p); return 0; }
    s->type  = e->type;
    s->mode  = e->mode;
    s->uid   = e->uid;
    s->gid   = e->gid;
    s->mtime = e->mtime;
    s->rdev  = e->rdev;
    s->size  = e->size;
    s->mem_bytes = 512;

    if (e->type == SQFS_SYM_TYPE || e->type == SQFS_ESYM_TYPE) {
        s->symlink_target = (char *)malloc(e->symlink_target_size);
        if (!s->symlink_target) { free(s->path); free(s); record_error(p); return 0; }
        memcpy(s->symlink_target, e->symlink_target, e->symlink_target_size);
        s->symlink_target_size = e->symlink_target_size;
        s->mem_bytes += e->symlink_target_size;
    }

    pipeline_push(p, s);
    return 0;
}

static ROOT_THREAD_RESULT consumer_thread(void *arg)
{
    pipeline_t *p = (pipeline_t *)arg;
    uint64_t last_progress = root_now_ms();
    for (;;) {
        slot_t *s = pipeline_pop(p);
        if (!s) break;

        int rc = 0;
        switch (s->type) {
        case SQFS_DIR_TYPE: case SQFS_EDIR_TYPE:
            rc = ext4_writer_add_dir(p->ew, s->path, s->mode, s->uid, s->gid, s->mtime);
            if (rc == 0) p->n_dirs++;
            break;
        case SQFS_REG_TYPE: case SQFS_EREG_TYPE:
            rc = ext4_writer_add_file(p->ew, s->path, s->mode, s->uid, s->gid, s->mtime,
                                      s->data, s->size);
            if (rc == 0 && s->capability_size)
                rc = ext4_writer_set_capability(p->ew, s->path,
                                                s->capability, s->capability_size);
            if (rc == 0) { p->n_files++; p->bytes_total += s->size; }
            /* Mirror unicode.pf2 into /boot/grub/fonts/ (loadfont's default
             * search path). */
            if (rc == 0 && strcmp(s->path, "/boot/grub/unicode.pf2") == 0) {
                ext4_writer_add_dir(p->ew, "/boot/grub/fonts", 0755, 0, 0, s->mtime);
                ext4_writer_add_file(p->ew, "/boot/grub/fonts/unicode.pf2",
                                     s->mode, s->uid, s->gid, s->mtime,
                                     s->data, s->size);
            }
            break;
        case SQFS_SYM_TYPE: case SQFS_ESYM_TYPE:
            rc = ext4_writer_add_symlink(p->ew, s->path,
                                         s->symlink_target, s->symlink_target_size,
                                         s->uid, s->gid, s->mtime);
            if (rc == 0) p->n_syms++;
            break;
        case SQFS_BLK_TYPE: case SQFS_EBLK_TYPE:
        case SQFS_CHR_TYPE: case SQFS_ECHR_TYPE:
        case SQFS_FIFO_TYPE: case SQFS_EFIFO_TYPE:
        case SQFS_SOCK_TYPE: case SQFS_ESOCK_TYPE: {
            uint16_t mode_with_type = sqfs_type_to_ifmt(s->type) | (s->mode & 0xfff);
            rc = ext4_writer_add_special(p->ew, s->path, mode_with_type,
                                         s->uid, s->gid, s->mtime, s->rdev);
            if (rc == 0) p->n_special++;
            break;
        }
        }
        if (rc != 0) record_error(p);
        p->n_processed++;

        uint64_t now = root_now_ms();
        if (now - last_progress > 500) {
            /* Map ingest fraction (0..1 of total squashfs entries) into the
               10..75 progress range. The remaining 75..99 is reserved for
               the post-ingest phases (grub modules install, manifest
               staging, ESP setup) which together take ~10-15 s vs the
               ~2-minute ingest. */
            int pct = 10;
            if (p->total_entries > 0) {
                uint64_t frac = ((uint64_t)p->n_processed * 65ULL) / p->total_entries;
                pct = 10 + (int)frac;
                if (pct > 75) pct = 75;
            }
            if (p->progress) p->progress(pct, "Building rootfs");
            last_progress = now;
        }

        free(s->path);
        free(s->data);
        free(s->capability);
        free(s->symlink_target);
        free(s);
    }
    return 0;
}

int ubuntu_ingest_rootfs(ext4_writer_t *writer, sqfs_ctx_t *rootfs, ubuntu_progress_t progress)
{
    pipeline_t pipeline = {
        .sq = rootfs, .ew = writer, .total_entries = sqfs_sb(rootfs)->inode_count, .progress = progress
    };
    if (ROOT_MUTEX_INIT(&pipeline.cs) != 0) return -1;
    if (ROOT_MUTEX_INIT(&pipeline.wq.cs) != 0) {
        ROOT_MUTEX_DESTROY(&pipeline.cs);
        return -1;
    }

    root_condition *conditions[] = {
        &pipeline.cv_consumer, &pipeline.cv_producer, &pipeline.wq.cv_worker, &pipeline.wq.cv_walker
    };
    size_t initialized = 0;
    int result = -1;
    for (; initialized < sizeof(conditions) / sizeof(conditions[0]); initialized++) {
        if (ROOT_CONDITION_INIT(conditions[initialized]) != 0) goto cleanup;
    }

    root_thread workers[DECOMPRESS_WORKERS_MAX], consumer = { 0 };
    int started = 0, wanted = decide_worker_count();
    for (; started < wanted; started++) {
        if (root_start_thread(&workers[started], decompress_worker, &pipeline) != 0) break;
    }
    int has_consumer = started == wanted && root_start_thread(&consumer, consumer_thread, &pipeline) == 0;
    int walk = has_consumer ? sqfs_walk(rootfs, producer_cb, &pipeline) : -1;
    if (walk == 0) {
        pipeline.small_files = 1;
        walk = sqfs_walk(rootfs, producer_cb, &pipeline);
    }
    ROOT_LOCK(&pipeline.wq.cs);
    pipeline.wq.stop = 1;
    ROOT_BROADCAST(&pipeline.wq.cv_worker);
    ROOT_UNLOCK(&pipeline.wq.cs);
    for (int i = 0; i < started; i++) root_join_thread(workers[i]);

    if (has_consumer) {
        ROOT_LOCK(&pipeline.cs);
        pipeline.stop = 1;
        ROOT_SIGNAL(&pipeline.cv_consumer);
        ROOT_UNLOCK(&pipeline.cs);
        root_join_thread(consumer);
    }

    LOG_I("ingest: walk=%d files=%zu dirs=%zu syms=%zu special=%zu errors=%zu bytes=%.1f MiB",
          walk, pipeline.n_files, pipeline.n_dirs, pipeline.n_syms, pipeline.n_special,
          pipeline.n_errors, (double)pipeline.bytes_total / (1024.0 * 1024.0));
    result = walk == 0 && pipeline.n_errors == 0 ? 0 : -1;

cleanup:
    while (initialized) ROOT_CONDITION_DESTROY(conditions[--initialized]);
    ROOT_MUTEX_DESTROY(&pipeline.wq.cs);
    ROOT_MUTEX_DESTROY(&pipeline.cs);
    return result;
}

int ubuntu_root_mkdirs(ext4_writer_t *ew, const char *path)
{
    char tmp[1024];
    size_t length = strlen(path);
    if (length >= sizeof(tmp) || path[0] != '/') return -1;
    memcpy(tmp, path, length + 1);
    uint32_t now = (uint32_t)time(NULL);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (ext4_writer_add_dir(ew, tmp, 0755, 0, 0, now) != 0) return -1;
            *p = '/';
        }
    }
    return ext4_writer_add_dir(ew, tmp, 0755, 0, 0, now);
}

enum { STAGE_HOST_PATH = 4096, STAGE_GUEST_PATH = 1024 };

#ifdef _WIN32
#define STAGE_OPEN(path) _wfopen(path, L"rb")
#define STAGE_SEEK _fseeki64
#define STAGE_TELL _ftelli64
#define STAGE_SEPARATOR L'\\'
#define STAGE_WILDCARD L"*"
#else
#define STAGE_OPEN(path) fopen(path, "rb")
#define STAGE_SEEK fseeko
#define STAGE_TELL ftello
#define STAGE_SEPARATOR '/'
#endif

static int stage_host_from_utf8(sqfs_path_char *path, const char *utf8)
{
#ifdef _WIN32
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, path, STAGE_HOST_PATH) ? 0 : -1;
#else
    if (strlen(utf8) >= STAGE_HOST_PATH) return -1;
    strcpy(path, utf8);
    return 0;
#endif
}

static int stage_name_to_utf8(char *name, const sqfs_path_char *path)
{
#ifdef _WIN32
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1,
                               name, STAGE_GUEST_PATH, NULL, NULL) ? 0 : -1;
#else
    if (strlen(path) >= STAGE_GUEST_PATH) return -1;
    strcpy(name, path);
    return 0;
#endif
}

static int stage_join(sqfs_path_char *path, const sqfs_path_char *parent, const sqfs_path_char *name)
{
#ifdef _WIN32
    size_t prefix = wcslen(parent), length = wcslen(name);
#else
    size_t prefix = strlen(parent), length = strlen(name);
#endif
    if (prefix + length + 2 > STAGE_HOST_PATH) return -1;
    memcpy(path, parent, prefix * sizeof(*path));
    path[prefix] = STAGE_SEPARATOR;
    memcpy(path + prefix + 1, name, (length + 1) * sizeof(*path));
    return 0;
}

enum { STAGE_FILE, STAGE_DIRECTORY, STAGE_SYMLINK, STAGE_UNSUPPORTED };

static int stage_kind(const sqfs_path_char *source)
{
#ifdef _WIN32
    DWORD attributes = GetFileAttributesW(source);
    if (attributes == INVALID_FILE_ATTRIBUTES) return STAGE_UNSUPPORTED;
    if (attributes & FILE_ATTRIBUTE_DIRECTORY)
        return attributes & FILE_ATTRIBUTE_REPARSE_POINT ? STAGE_UNSUPPORTED : STAGE_DIRECTORY;
    return STAGE_FILE;
#else
    struct stat info;
    if (lstat(source, &info) != 0) return STAGE_UNSUPPORTED;
    if (S_ISREG(info.st_mode)) return STAGE_FILE;
    if (S_ISDIR(info.st_mode)) return STAGE_DIRECTORY;
    if (S_ISLNK(info.st_mode)) return STAGE_SYMLINK;
    return STAGE_UNSUPPORTED;
#endif
}

unsigned char *ubuntu_read_file(const sqfs_path_char *source, size_t limit, size_t *size)
{
    if (stage_kind(source) != STAGE_FILE) return NULL;
    FILE *file = STAGE_OPEN(source);
    if (!file) return NULL;
    int64_t length = STAGE_SEEK(file, 0, SEEK_END) == 0 ? STAGE_TELL(file) : -1;
    unsigned char *data = NULL;
    if (length >= 0 && (uint64_t)length <= limit && STAGE_SEEK(file, 0, SEEK_SET) == 0) {
        *size = (size_t)length;
        data = malloc(*size + 1);
        if (data) data[*size] = 0;
        if (data && fread(data, 1, *size, file) != *size) {
            free(data);
            data = NULL;
        }
    }
    fclose(file);
    return data;
}

int ubuntu_stage_file(ext4_writer_t *ew, const sqfs_path_char *source, const char *target,
                       ubuntu_stage_checkpoint_t checkpoint)
{
    if (checkpoint) checkpoint();
    char parent[STAGE_GUEST_PATH];
    if (target[0] != '/' || strlen(target) >= sizeof(parent)) return -1;
    strcpy(parent, target);
    char *leaf = strrchr(parent, '/');
    if (!leaf[1]) return -1;
    if (leaf != parent) {
        *leaf = 0;
        if (ubuntu_root_mkdirs(ew, parent) != 0) return -1;
    }
    size_t size;
    unsigned char *data = ubuntu_read_file(source, SIZE_MAX, &size);
    if (!data) {
        LOG_E("staging: could not read the source for %s", target);
        return -1;
    }
    uint16_t mode = strcmp(target, "/etc/appsandbox-admin-hash") == 0 ? 0600 : 0644;
    int result = ext4_writer_add_file(ew, target, mode, 0, 0, (uint32_t)time(NULL), data, size);
    free(data);
    return result;
}

static int stage_tree_entry(ext4_writer_t *ew, const sqfs_path_char *directory, const char *target,
                            const sqfs_path_char *entry, ubuntu_stage_checkpoint_t checkpoint)
{
    char name[STAGE_GUEST_PATH], destination[STAGE_GUEST_PATH];
    sqfs_path_char source[STAGE_HOST_PATH];
    if (stage_name_to_utf8(name, entry) != 0) return -1;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return 0;
    int length = snprintf(destination, sizeof(destination), "%s/%s", target, name);
    if (length < 0 || length >= sizeof(destination) || stage_join(source, directory, entry) != 0)
        return -1;
    switch (stage_kind(source)) {
    case STAGE_DIRECTORY:
        return ubuntu_stage_tree(ew, source, destination, checkpoint);
    case STAGE_FILE:
        return ubuntu_stage_file(ew, source, destination, checkpoint);
#ifndef _WIN32
    case STAGE_SYMLINK: {
        if (checkpoint) checkpoint();
        char link[STAGE_HOST_PATH];
        ssize_t size = readlink(source, link, sizeof(link));
        if (size < 0 || size == sizeof(link)) return -1;
        link[size] = 0;
        return ext4_writer_add_symlink(ew, destination, link, (uint32_t)size, 0, 0, (uint32_t)time(NULL));
    }
#endif
    default:
        return -1;
    }
}

int ubuntu_stage_tree(ext4_writer_t *ew, const sqfs_path_char *source, const char *target,
                       ubuntu_stage_checkpoint_t checkpoint)
{
    if (checkpoint) checkpoint();
    if (stage_kind(source) != STAGE_DIRECTORY || ubuntu_root_mkdirs(ew, target) != 0) return -1;
    int result = 0;
#ifdef _WIN32
    sqfs_path_char pattern[STAGE_HOST_PATH];
    if (stage_join(pattern, source, STAGE_WILDCARD) != 0) return -1;
    WIN32_FIND_DATAW entry;
    HANDLE files = FindFirstFileW(pattern, &entry);
    if (files == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : -1;
    do {
        result = stage_tree_entry(ew, source, target, entry.cFileName, checkpoint);
        if (result != 0) break;
    } while (FindNextFileW(files, &entry));
    if (result == 0 && GetLastError() != ERROR_NO_MORE_FILES) result = -1;
    FindClose(files);
#else
    DIR *files = opendir(source);
    if (!files) return -1;
    while (result == 0) {
        errno = 0;
        struct dirent *entry = readdir(files);
        if (!entry) {
            if (errno) result = -1;
            break;
        }
        result = stage_tree_entry(ew, source, target, entry->d_name, checkpoint);
    }
    closedir(files);
#endif
    return result;
}

int ubuntu_stage_iso_apt(ext4_writer_t *ew, const sqfs_path_char *root, ubuntu_stage_checkpoint_t checkpoint)
{
    static const char *subdirs[] = { "pool/main", "dists" };
    for (size_t i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); ++i) {
        sqfs_path_char source[STAGE_HOST_PATH], name[STAGE_HOST_PATH];
        char target[STAGE_GUEST_PATH];
        int length = snprintf(target, sizeof(target), UBUNTU_LOCAL_APT "/%s", subdirs[i]);
        if (length < 0 || length >= sizeof(target) || stage_host_from_utf8(name, subdirs[i]) != 0 ||
            stage_join(source, root, name) != 0 || ubuntu_stage_tree(ew, source, target, checkpoint) != 0)
            return -1;
    }
    return 0;
}

static int stage_guest_path(char *path, const char *value, int strict)
{
    size_t length = strlen(value);
    if (!length || length + 2 > STAGE_GUEST_PATH || (strict && value[0] != '/')) return -1;
    char *p = path;
    *p++ = '/';
    while (*value) {
        value += strspn(value, "/\\");
        size_t component = strcspn(value, "/\\");
        if (!component || (component == 1 && value[0] == '.') ||
            (component == 2 && value[0] == '.' && value[1] == '.')) return -1;
        if (p != path + 1) *p++ = '/';
        memcpy(p, value, component);
        p += component;
        value += component;
    }
    *p = 0;
    if (strict && strncmp(path, "/opt/appsandbox/", sizeof("/opt/appsandbox/") - 1) == 0) return -1;
    return 0;
}

static int stage_valid_account(const sqfs_path_char *source, unsigned account)
{
    static const char letters[] = "abcdefghijklmnopqrstuvwxyz_";
    static const char allowed[] = "abcdefghijklmnopqrstuvwxyz_0123456789-";
    size_t size;
    unsigned char *data = ubuntu_read_file(source, 256, &size);
    if (!data) return 0;
    int valid = account == 1 ? (size > 0 && size <= 32 && memchr(letters, data[0], sizeof(letters) - 1))
                             : (size > 3 && memcmp(data, "$6$", 3) == 0);
    if (account == 1)
        for (size_t i = 1; valid && i < size; ++i)
            valid = memchr(allowed, data[i], sizeof(allowed) - 1) != NULL;
    memset(data, 0, size);
    free(data);
    return valid;
}

static int stage_absolute_source(const char *source)
{
#ifdef _WIN32
    return (source[0] && source[1] == ':' && (source[2] == '/' || source[2] == '\\')) ||
           (source[0] == '\\' && source[1] == '\\');
#else
    return source[0] == '/';
#endif
}

int ubuntu_stage_manifest(ext4_writer_t *ew, const sqfs_path_char *manifest, int require_account,
                          ubuntu_stage_checkpoint_t checkpoint)
{
    FILE *file = STAGE_OPEN(manifest);
    if (!file) return -1;
    char line[STAGE_HOST_PATH * 4 + STAGE_GUEST_PATH];
    unsigned accounts = 0, line_number = 0;
    int result = 0;
    char **targets = NULL;
    size_t target_count = 0;
    while (fgets(line, sizeof(line), file)) {
        if (checkpoint) checkpoint();
        ++line_number;
        char *record = line;
        size_t length = strlen(record);
        if (length == sizeof(line) - 1 && record[length - 1] != '\n') { result = -1; break; }
        if (line_number == 1 && strncmp(record, "\xef\xbb\xbf", 3) == 0) record += 3;
        record[strcspn(record, "\r\n")] = 0;
        if (!*record || *record == '#') continue;
        char *destination = strchr(record, '\t');
        if (!destination) {
            if (!require_account) continue;
            result = -1;
            break;
        }
        *destination++ = 0;
        sqfs_path_char source[STAGE_HOST_PATH];
        char target[STAGE_GUEST_PATH];
        if (!*record || (require_account && !stage_absolute_source(record)) || strchr(destination, '\t') ||
            stage_host_from_utf8(source, record) != 0 || stage_guest_path(target, destination, require_account) != 0) {
            result = -1;
            break;
        }
        unsigned account = strcmp(target, "/etc/appsandbox-admin-user") == 0 ? 1 :
                           strcmp(target, "/etc/appsandbox-admin-hash") == 0 ? 2 : 0;
        if (require_account) {
            for (size_t i = 0; i < target_count; ++i)
                if (strcmp(targets[i], target) == 0) { result = -1; break; }
            if (result != 0 || (account && !stage_valid_account(source, account))) { result = -1; break; }
            char *saved = ROOT_STRDUP(target);
            char **list = saved ? realloc(targets, (target_count + 1) * sizeof(*targets)) : NULL;
            if (!list) { free(saved); result = -1; break; }
            targets = list;
            targets[target_count++] = saved;
        } else if (!account && stage_kind(source) != STAGE_FILE) {
            LOG_W("staging: skipping missing optional source for %s", target);
            continue;
        }
        accounts |= account;
        if (ew && ubuntu_stage_file(ew, source, target, checkpoint) != 0) { result = -1; break; }
    }
    if (ferror(file) || (require_account && accounts != 3)) result = -1;
    fclose(file);
    for (size_t i = 0; i < target_count; ++i) free(targets[i]);
    free(targets);
    if (result != 0) LOG_E("staging: invalid or unreadable manifest at line %u", line_number);
    return result;
}

int ubuntu_efi_redirect(const char *root_uuid, char *buffer, size_t capacity)
{
    int length = snprintf(buffer, capacity,
        "insmod part_gpt\n"
        "insmod ext2\n"
        "search.fs_uuid %s root\n"
        "set prefix=($root)/boot/grub\n"
        "configfile $prefix/grub.cfg\n", root_uuid);
    return length >= 0 && (size_t)length < capacity ? length : -1;
}

int ubuntu_write_boot_config(ext4_writer_t *ew, const char *kernel, int virtio)
{
    char uuid[40], fstab[256], grub[1024];
    uint32_t now = (uint32_t)time(NULL);
    ext4_writer_get_uuid_text(ew, uuid, sizeof(uuid));
    int fstab_length = snprintf(fstab, sizeof(fstab),
        "UUID=%s / ext4 rw,relatime,errors=remount-ro 0 1\n"
        "LABEL=ESP /boot/efi vfat umask=0077 0 1\n", uuid);
    int grub_length = snprintf(grub, sizeof(grub),
        "set timeout=0\n"
        "menuentry 'Ubuntu (bootstrap)' {\n"
        "    insmod gzio\n"
        "    insmod part_gpt\n"
        "    insmod ext2\n"
        "    set root='hd0,gpt2'\n"
        "    linux /boot/vmlinuz-%s root=UUID=%s ro %s\n"
        "    initrd /boot/initrd.img-%s\n"
        "}\n", kernel, uuid,
        virtio ? "console=tty0 console=hvc0" : IP_EARLYCON_A "console=tty0 console=" IP_SERIAL_A ",115200",
        kernel);
    if (fstab_length < 0 || (size_t)fstab_length >= sizeof(fstab) ||
        grub_length < 0 || (size_t)grub_length >= sizeof(grub) ||
        ubuntu_root_mkdirs(ew, "/boot/efi") != 0 || ubuntu_root_mkdirs(ew, "/boot/grub") != 0 ||
        ext4_writer_add_file(ew, "/etc/fstab", 0644, 0, 0, now, fstab, (size_t)fstab_length) != 0 ||
        ext4_writer_add_file(ew, "/boot/grub/grub.cfg", 0644, 0, 0, now, grub, (size_t)grub_length) != 0)
        return -1;
    if (virtio) {
        const char *config = "GRUB_CMDLINE_LINUX=\"$GRUB_CMDLINE_LINUX console=tty0 console=hvc0\"\n";
        if (ubuntu_root_mkdirs(ew, "/etc/default/grub.d") != 0 ||
            ext4_writer_add_file(ew, "/etc/default/grub.d/99-appsandbox-console.cfg", 0644, 0, 0,
                                 now, config, strlen(config)) != 0) return -1;
    }
    return 0;
}

int ubuntu_install_firstboot(ext4_writer_t *ew, int virtio, enum LinuxDistribution distro)
{
    /* First-boot provisioning script:
     *   - NO `set -e` — we want every step attempted even if earlier ones
     *     failed (e.g. grub-install missing from minimal.squashfs)
     *   - `set -x` so every command is echoed to stderr → systemd journal
     *     → host's com1 pipe (via StandardError=journal+console in the unit)
     *   - Explicit STEP markers between sections so we can see in the
     *     console exactly which steps ran and which failed
     *   - No global exec-to-log redirect: rely on systemd journal capture
     *     so output reaches both the journal AND the named-pipe console */
    const char *firstboot_sh =
        "#!/bin/bash\n"
        "# NOTE: deliberately no `set -e` — see plant_firstboot_service.\n"
        "# pipefail IS critical: without it, `cmd 2>&1 | tail -N` returns\n"
        "# tail's exit status (always 0), and we silently miss build/install\n"
        "# failures — that's how an earlier run reported OK while the agent\n"
        "# ELFs were never compiled.\n"
        "set -x\n"
        "set -o pipefail\n"
        "VIRTIO=0\n"
        "QEMU=0\n"
        "if [ \"${1:-}\" = virtio ]; then VIRTIO=1; fi\n"
        "if [ \"${1:-}\" = qemu ]; then VIRTIO=1; QEMU=1; fi\n"
        "GPU_SETUP=1\n"
        "if [ \"$VIRTIO\" = 1 ] && [ \"$QEMU\" = 0 ]; then GPU_SETUP=0; fi\n"
        "echo \"\"\n"
        "echo \"================================================================\"\n"
        "echo \"==== appsandbox-firstboot starting $(date -u 2>/dev/null || echo ?) ====\"\n"
        "echo \"================================================================\"\n"
        "\n"
        "EXTRAS=/opt/appsandbox\n"
        "if [ \"${2:-}\" = omarchy ]; then\n"
        "    TGT_KVER=$(uname -r)\n"
        "    ASB_USER=$(cat /etc/appsandbox-admin-user)\n"
        "    bash \"$EXTRAS/omarchy/setup/firstboot\" || exit 1\n"
        "else\n"
        "# diagnostic: what's actually in the rootfs?\n"
        "echo \"---- rootfs sanity check ----\"\n"
        "ls -la /usr/sbin/grub-install /usr/sbin/update-grub /usr/bin/hostnamectl /usr/sbin/useradd 2>&1 || true\n"
        "ls /etc/xdg/autostart/gnome-initial-setup* 2>&1 || true\n"
        "ls /usr/lib/grub/" IP_GRUB_PLATFORM_A "/ 2>&1 | head -5 || true\n"
        "ls /usr/lib/shim/ 2>&1 || true\n"
        "mountpoint /boot/efi 2>&1 || true\n"
        "echo \"---- end sanity check ----\"\n"
        "echo\n"
        "\n"
        "# --- STEP 1: grub-install + update-grub ---\n"
        "echo \"==== STEP 1: grub-install + update-grub ====\"\n"
        "if command -v grub-install >/dev/null 2>&1; then\n"
        "    if mountpoint -q /boot/efi; then\n"
        "        grub-install --target=" IP_GRUB_PLATFORM_A " --efi-directory=/boot/efi \\\n"
        "                     --bootloader-id=ubuntu --recheck --no-nvram \\\n"
        "          && echo \"OK: grub-install\" || echo \"FAIL: grub-install rc=$?\"\n"
        "        update-grub && echo \"OK: update-grub\" || echo \"FAIL: update-grub rc=$?\"\n"
        "    else\n"
        "        echo \"SKIP STEP 1: /boot/efi not mounted (fstab issue?)\"\n"
        "    fi\n"
        "else\n"
        "    echo \"SKIP STEP 1: grub-install binary not found in rootfs\"\n"
        "fi\n"
        "\n"
        "# --- STEP 2: Hostname (from host marker = AppSandbox VM name) ---\n"
        "# Host staged /etc/appsandbox-hostname with the VM name (already\n"
        "# validated to a legal lowercase hostname by the create UI). Falls\n"
        "# back to 'ubuntu' if the marker is absent.\n"
        "echo \"==== STEP 2: hostname ====\"\n"
        "HN=ubuntu\n"
        "if [ -s /etc/appsandbox-hostname ]; then HN=$(tr -d '\\r\\n[:space:]' < /etc/appsandbox-hostname); fi\n"
        "[ -n \"$HN\" ] || HN=ubuntu\n"
        "echo \"$HN\" > /etc/hostname && echo \"OK: /etc/hostname=$HN\" || echo \"FAIL\"\n"
        "command -v hostnamectl >/dev/null 2>&1 && hostnamectl set-hostname \"$HN\" || echo \"SKIP hostnamectl\"\n"
        "if [ -f /etc/hosts ]; then\n"
        "    sed -i \"s/^127\\.0\\.1\\.1.*/127.0.1.1\\t$HN/\" /etc/hosts || true\n"
        "    grep -q '^127.0.1.1' /etc/hosts || printf '127.0.1.1\\t%s\\n' \"$HN\" >> /etc/hosts\n"
        "fi\n"
        "if [ \"$VIRTIO\" = 0 ]; then rm -f /etc/appsandbox-hostname 2>/dev/null || true; fi\n"
        "\n"
        "# --- STEP 3: Timezone (from host marker, fallback Etc/UTC) ---\n"
        "# Host staged /etc/appsandbox-timezone with the IANA zone derived\n"
        "# from the current Windows user's timezone. All zones ship in\n"
        "# tzdata so any value resolves offline.\n"
        "echo \"==== STEP 3: timezone ====\"\n"
        "TZ=Etc/UTC\n"
        "if [ -s /etc/appsandbox-timezone ]; then TZ=$(tr -d '\\r\\n[:space:]' < /etc/appsandbox-timezone); fi\n"
        "if [ ! -e \"/usr/share/zoneinfo/$TZ\" ]; then echo \"WARN: zoneinfo $TZ missing, using Etc/UTC\"; TZ=Etc/UTC; fi\n"
        "ln -sf \"/usr/share/zoneinfo/$TZ\" /etc/localtime && echo \"OK: localtime=$TZ\" || echo \"FAIL: localtime\"\n"
        "echo \"$TZ\" > /etc/timezone || true\n"
        "if [ \"$VIRTIO\" = 0 ]; then rm -f /etc/appsandbox-timezone 2>/dev/null || true; fi\n"
        "\n"
        "# --- STEP 4: Locale + keyboard (from host markers, gated fallbacks) ---\n"
        "# Host staged /etc/appsandbox-locale (already gated to the 8\n"
        "# ISO-preinstalled languages, else en_US.UTF-8) and\n"
        "# /etc/appsandbox-keyboard (XKB layout). If locale-gen rejects the\n"
        "# locale we fall back to en_US.UTF-8 so the desktop is never broken.\n"
        "echo \"==== STEP 4: locale + keyboard ====\"\n"
        "LOC=en_US.UTF-8\n"
        "if [ -s /etc/appsandbox-locale ]; then LOC=$(tr -d '\\r\\n[:space:]' < /etc/appsandbox-locale); fi\n"
        "echo \"LANG=$LOC\" > /etc/default/locale || true\n"
        "if command -v locale-gen >/dev/null 2>&1; then\n"
        "    if ! locale-gen \"$LOC\" >/dev/null 2>&1; then\n"
        "        echo \"WARN: locale-gen $LOC failed, falling back to en_US.UTF-8\"\n"
        "        LOC=en_US.UTF-8; echo \"LANG=$LOC\" > /etc/default/locale\n"
        "        locale-gen en_US.UTF-8 >/dev/null 2>&1 || true\n"
        "    fi\n"
        "    echo \"OK: locale=$LOC\"\n"
        "else\n"
        "    echo \"SKIP locale-gen\"\n"
        "fi\n"
        "KB=\n"
        "if [ -s /etc/appsandbox-keyboard ]; then KB=$(tr -d '\\r\\n[:space:]' < /etc/appsandbox-keyboard); fi\n"
        "KB_VARIANT=\n"
        "if [ -s /etc/appsandbox-keyboard-variant ]; then KB_VARIANT=$(tr -d '\\r\\n[:space:]' < /etc/appsandbox-keyboard-variant); fi\n"
        "IM=\n"
        "if [ -s /etc/appsandbox-input-method ]; then IM=$(tr -d '\\r\\n[:space:]' < /etc/appsandbox-input-method); fi\n"
        "KB_ID=\n"
        "if [ -n \"$KB\" ] && [ -f \"/usr/share/X11/xkb/symbols/$KB\" ]; then\n"
        "    if [ -n \"$KB_VARIANT\" ] && ! awk -v layout=\"$KB:\" -v variant=\"$KB_VARIANT\" "
        "'$1 == variant && $2 == layout { found=1; exit } END { exit !found }' /usr/share/X11/xkb/rules/evdev.lst; then\n"
        "        echo \"WARN: variant $KB_VARIANT unavailable; using $KB\"\n"
        "        KB_VARIANT=\n"
        "    fi\n"
        "    cat > /etc/default/keyboard <<EOF\n"
        "XKBMODEL=\"pc105\"\n"
        "XKBLAYOUT=\"$KB\"\n"
        "XKBVARIANT=\"$KB_VARIANT\"\n"
        "XKBOPTIONS=\"\"\n"
        "BACKSPACE=\"guess\"\n"
        "EOF\n"
        "    KB_ID=$KB\n"
        "    if [ -n \"$KB_VARIANT\" ]; then KB_ID=\"$KB+$KB_VARIANT\"; fi\n"
        "    echo \"OK: keyboard=$KB_ID\"\n"
        "else\n"
        "    echo \"Keeping default keyboard; no matching layout for '$KB'\"\n"
        "fi\n"
        "if [ \"$VIRTIO\" = 0 ]; then\n"
        "    rm -f /etc/appsandbox-locale /etc/appsandbox-keyboard /etc/appsandbox-keyboard-variant /etc/appsandbox-input-method 2>/dev/null || true\n"
        "fi\n"
        "\n"
        "# --- STEP 5: User account (from create-VM modal, falls back to test) ---\n"
        "# Host writes the chosen username + glibc $6$ hash into these\n"
        "# marker files during staging. If they're not present (e.g. the\n"
        "# modal had no password), we fall back to test/test123 so the VM\n"
        "# is still usable for debugging.\n"
        "echo \"==== STEP 5: user account ====\"\n"
        "set +x\n"
        "ASB_USER=\"\"\n"
        "ASB_HASH=\"\"\n"
        "if [ -s /etc/appsandbox-admin-user ]; then\n"
        "    ASB_USER=$(tr -d '\\r\\n[:space:]' < /etc/appsandbox-admin-user)\n"
        "fi\n"
        "if [ -s /etc/appsandbox-admin-hash ]; then\n"
        "    ASB_HASH=$(tr -d '\\r\\n' < /etc/appsandbox-admin-hash)\n"
        "fi\n"
        "if [ \"$VIRTIO\" = 1 ] && [ -z \"$ASB_USER\" ]; then\n"
        "    echo 'FAIL: guest account name is missing'; exit 1\n"
        "fi\n"
        "if [ \"$VIRTIO\" = 1 ] && [ -z \"$ASB_HASH\" ] && ! id \"$ASB_USER\" >/dev/null 2>&1; then\n"
        "    echo 'FAIL: guest account hash is missing'; exit 1\n"
        "fi\n"
        "if [ -z \"$ASB_USER\" ]; then\n"
        "    ASB_USER=test\n"
        "    ASB_HASH=\"\"   # falls through to chpasswd path below\n"
        "    echo \"STEP 5: no admin marker — falling back to test/test123\"\n"
        "fi\n"
        "if ! id \"$ASB_USER\" >/dev/null 2>&1; then\n"
        "    if command -v useradd >/dev/null 2>&1; then\n"
        "        useradd -m -s /bin/bash -c 'AppSandbox User' -G sudo,plugdev,lpadmin \"$ASB_USER\" \\\n"
        "          && echo \"OK: useradd $ASB_USER\" || echo \"FAIL: useradd rc=$?\"\n"
        "        if [ \"$VIRTIO\" = 0 ] && [ -n \"$ASB_HASH\" ]; then\n"
        "            usermod -p \"$ASB_HASH\" \"$ASB_USER\" \\\n"
        "              && echo \"OK: set password hash for $ASB_USER\" \\\n"
        "              || echo \"FAIL: usermod -p rc=$?\"\n"
        "        elif [ \"$VIRTIO\" = 0 ]; then\n"
        "            echo \"$ASB_USER:test123\" | chpasswd \\\n"
        "              && echo \"OK: chpasswd $ASB_USER\" || echo \"FAIL: chpasswd rc=$?\"\n"
        "        fi\n"
        "    else\n"
        "        echo \"SKIP STEP 5: useradd not in rootfs\"\n"
        "    fi\n"
        "else\n"
        "    echo \"user '$ASB_USER' already exists\"\n"
        "fi\n"
        "# Wipe the hash file — it's been consumed by usermod.\n"
        "if [ \"$VIRTIO\" = 1 ]; then\n"
        "    id \"$ASB_USER\" >/dev/null 2>&1 || exit 1\n"
        "    if [ -n \"$ASB_HASH\" ]; then usermod -p \"$ASB_HASH\" \"$ASB_USER\" || exit 1; fi\n"
        "fi\n"
        "rm -f /etc/appsandbox-admin-hash 2>/dev/null || true\n"
        "unset ASB_HASH\n"
        "set -x\n"
        "\n"
        "# --- STEP 6: Skip GNOME welcome wizard ---\n"
        "echo \"==== STEP 6: skip GNOME OOBE ====\"\n"
        "if id \"$ASB_USER\" >/dev/null 2>&1; then\n"
        "    HOME_DIR=$(getent passwd \"$ASB_USER\" | cut -d: -f6)\n"
        "    install -d -o \"$ASB_USER\" -g \"$ASB_USER\" \"$HOME_DIR/.config\" 2>/dev/null || true\n"
        "    su \"$ASB_USER\" -c \"touch '$HOME_DIR/.config/gnome-initial-setup-done'\" 2>/dev/null || true\n"
        "else\n"
        "    KB_ID=\n"
        "fi\n"
        "if [ -n \"$KB_ID\" ]; then\n"
        "    SOURCES=\"[('xkb', '$KB_ID')]\"\n"
        "    MRU=$SOURCES\n"
        "    IM_PACKAGE=\n"
        "    case \"$IM\" in\n"
        "        libpinyin) IM_PACKAGE=ibus-libpinyin ;;\n"
        "        chewing) IM_PACKAGE=ibus-chewing ;;\n"
        "        mozc-jp) IM_PACKAGE=ibus-mozc ;;\n"
        "        hangul) IM_PACKAGE=ibus-hangul ;;\n"
        "    esac\n"
        "    if [ -n \"$IM_PACKAGE\" ] && [ \"$(dpkg-query -W -f='${Status}' \"$IM_PACKAGE\" 2>/dev/null)\" = 'install ok installed' ]; then\n"
        "        SOURCES=\"[('xkb', '$KB_ID'), ('ibus', '$IM')]\"\n"
        "        MRU=\"[('ibus', '$IM'), ('xkb', '$KB_ID')]\"\n"
        "        echo \"OK: input method=$IM\"\n"
        "    elif [ -n \"$IM\" ]; then\n"
        "        echo \"WARN: input method $IM unavailable; using $KB_ID\"\n"
        "    fi\n"
        "    su \"$ASB_USER\" -c \"dbus-run-session -- gsettings set org.gnome.desktop.input-sources sources \\\"$SOURCES\\\"\" \\\n"
        "      && su \"$ASB_USER\" -c \"dbus-run-session -- gsettings set org.gnome.desktop.input-sources mru-sources \\\"$MRU\\\"\" \\\n"
        "      && echo \"OK: GNOME keyboard=$KB_ID\" || echo \"WARN: GNOME keyboard setup failed\"\n"
        "fi\n"
        "rm -f /etc/xdg/autostart/gnome-initial-setup-first-login.desktop || true\n"
        "\n"
        "# --- STEP 7: Auto-login via gdm3 ---\n"
        "echo \"==== STEP 7: gdm autologin ====\"\n"
        "mkdir -p /etc/gdm3 || true\n"
        "cat > /etc/gdm3/custom.conf <<EOF\n"
        "[daemon]\n"
        "AutomaticLoginEnable=true\n"
        "AutomaticLogin=$ASB_USER\n"
        "WaylandEnable=true\n"
        "\n"
        "[security]\n"
        "\n"
        "[xdmcp]\n"
        "\n"
        "[chooser]\n"
        "\n"
        "[debug]\n"
        "EOF\n"
        "\n"
        "# ============================================================\n"
        "# AppSandbox guest extras install\n"
        "# ============================================================\n"
        "\n"
        "# --- STEP 7.4: isolated apt sources + offline update + install all build tools ---\n"
        "#\n"
        "# Use a DEDICATED sources-parts dir so apt-get update + install only\n"
        "# see our two local file:// sources. The system's ubuntu.sources is\n"
        "# left alone (subsequent post-firstboot apt commands work normally).\n"
        "#\n"
        "# Then install EVERY apt package we'll need across STEP 8 + STEP 12\n"
        "# in one shot — saves repeated apt overhead and avoids the\n"
        "# install-build-deps-after-trying-to-build ordering bug.\n"
        "echo \"==== STEP 7.4: apt sources + install all build tools ====\"\n"
        "rm -f /etc/apt/sources.list.d/cdrom.sources\n"
        "APT_SOURCES_DIR=/etc/apt/appsandbox-sources.list.d\n"
        "install -d \"$APT_SOURCES_DIR\"\n"
        "if [ -d /opt/appsandbox/local-apt/dists ]; then\n"
        "    REL=$(ls /opt/appsandbox/local-apt/dists 2>/dev/null | head -1)\n"
        "    if [ -n \"$REL\" ]; then\n"
        "        echo \"deb [trusted=yes] file:/opt/appsandbox/local-apt $REL main\" \\\n"
        "            > \"$APT_SOURCES_DIR/appsandbox-local.list\" \\\n"
        "          && echo \"OK: appsandbox-local.list ($REL)\" || echo \"FAIL\"\n"
        "    else\n"
        "        echo \"WARN: /opt/appsandbox/local-apt/dists empty\"\n"
        "    fi\n"
        "else\n"
        "    echo \"WARN: no /opt/appsandbox/local-apt\"\n"
        "fi\n"
        "if [ -f /opt/appsandbox/local-apt-extras/Packages ]; then\n"
        "    echo \"deb [trusted=yes] file:/opt/appsandbox/local-apt-extras ./\" \\\n"
        "        > \"$APT_SOURCES_DIR/appsandbox-local-extras.list\" \\\n"
        "      && echo \"OK: appsandbox-local-extras.list\" || echo \"FAIL\"\n"
        "else\n"
        "    echo \"WARN: no local-apt-extras (host prefetch failed)\"\n"
        "fi\n"
        "\n"
        "# All apt operations in firstboot use this APT_OPTS to force\n"
        "# apt to read ONLY our local sources (no network).\n"
        "APT_OPTS=\"-o Dir::Etc::sourcelist=/dev/null -o Dir::Etc::sourceparts=$APT_SOURCES_DIR -o APT::Install-Recommends=false -o APT::Install-Suggests=false\"\n"
        "\n"
        "# Offline apt update.\n"
        "if apt-get update $APT_OPTS 2>&1 | tail -10; then\n"
        "    echo \"OK: apt update (local sources only)\"\n"
        "else\n"
        "    echo \"FAIL: apt update — agent + DKMS builds will fail\"\n"
        "    [ \"$VIRTIO\" = 0 ] || exit 1\n"
        "fi\n"
        "\n"
        "TGT_KVER=$(uname -r)\n"
        "echo \"running kernel: $TGT_KVER\"\n"
        "\n"
        "# Install EVERY build dep in one shot, before any compile step:\n"
        "#   build-essential    -> gcc, g++, make, libc6-dev, dpkg-dev\n"
        "#   dkms               -> module build framework\n"
        "#   linux-headers-$KVER -> kernel module headers\n"
        "#   libasound2-dev     -> appsandbox-audio\n"
        "#   libxcb1-dev        -> appsandbox-clipboard\n"
        "#   libxcb-xfixes0-dev -> appsandbox-clipboard\n"
        "#   libdrm-dev         -> appsandbox-display\n"
        "#   pkg-config         -> Makefile's pkg-config invocation\n"
        "BUILD_DEPS='"
#define BUILD_PACKAGE(name) " " name
        UBUNTU_AGENT_BUILD_PACKAGES(BUILD_PACKAGE)
#undef BUILD_PACKAGE
        "'\n"
        "if [ \"$GPU_SETUP\" = 1 ]; then BUILD_DEPS=\"$BUILD_DEPS dkms linux-headers-$TGT_KVER\"; fi\n"
        "if [ \"$QEMU\" = 1 ] && [ -f \"$EXTRAS/wsl-mesa.tar.zst\" ]; then BUILD_DEPS=\"$BUILD_DEPS libllvm21\"; fi\n"
        "if DEBIAN_FRONTEND=noninteractive apt-get install -y --no-remove $APT_OPTS $BUILD_DEPS"
        " 2>&1 | tail -20; then\n"
        "    echo \"OK: apt install all build tools\"\n"
        "else\n"
        "    rc=$?\n"
        "    echo \"FAIL: apt install all build tools (rc=$rc)\"\n"
        "    # Dump apt's view of available sources so we can diagnose offline.\n"
        "    apt-cache policy $APT_OPTS 2>&1 | head -30\n"
        "    [ \"$VIRTIO\" = 0 ] || exit 1\n"
        "fi\n"
        "\n"
        "# --- STEP 7.5: optional openssh-server (gated on host marker) ---\n"
        "# Host drops /etc/appsandbox-ssh-enabled in the manifest when the\n"
        "# user requested SSH. openssh-server came in through prefetch-build-deps.\n"
        "if [ -f /etc/appsandbox-ssh-enabled ]; then\n"
        "    echo \"==== STEP 7.5: openssh-server install + enable ====\"\n"
        "    if DEBIAN_FRONTEND=noninteractive apt-get install -y --no-remove $APT_OPTS openssh-server 2>&1 | tail -10; then\n"
        "        echo \"OK: openssh-server installed\"\n"
        "        for unit in ssh.service ssh.socket; do\n"
        "            systemctl unmask \"$unit\" 2>/dev/null || true\n"
        "            systemctl enable --now \"$unit\" 2>/dev/null && \\\n"
        "                echo \"OK: enabled $unit\" || echo \"WARN: enable $unit\"\n"
        "        done\n"
        "        if command -v ufw >/dev/null 2>&1; then\n"
        "            ufw allow OpenSSH 2>/dev/null || ufw allow 22/tcp 2>/dev/null || true\n"
        "        fi\n"
        "    else\n"
        "        echo \"FAIL: openssh-server install\"\n"
        "        [ \"$VIRTIO\" = 0 ] || exit 1\n"
        "    fi\n"
        "fi\n"
        "\n"
        "fi\n"
        "# --- STEP 8: build agent binaries from source ---\n"
        "# All build tools were installed in STEP 7.4. This step just runs\n"
        "# make + make install against $EXTRAS/agent-src.\n"
        "echo \"==== STEP 8: build agent binaries from source ====\"\n"
        "BUILD_T0=$SECONDS\n"
        "AGENT_SRC=\"$EXTRAS/agent-src\"\n"
        "if [ ! -d \"$AGENT_SRC\" ]; then\n"
        "    echo \"FAIL STEP 8: $AGENT_SRC not present (host prefetch-repo failed?)\"\n"
        "elif ! command -v gcc >/dev/null 2>&1; then\n"
        "    echo \"FAIL STEP 8: gcc not installed (STEP 7.4 apt failed?)\"\n"
        "elif ! command -v make >/dev/null 2>&1; then\n"
        "    echo \"FAIL STEP 8: make not installed (STEP 7.4 apt failed?)\"\n"
        "else\n"
        "    cd \"$AGENT_SRC\"\n"
        "    # Build, capturing log; pipefail propagates make's rc.\n"
        "    if make -j$(nproc) 2>&1 | tail -20; then\n"
        "        echo \"OK: make\"\n"
        "        if make install PREFIX=/usr/local SYSTEM_UNITS= USER_UNITS= 2>&1 | tail -5; then\n"
        "            echo \"OK: make install\"\n"
        "        else\n"
        "            echo \"FAIL: make install (rc=$?)\"\n"
        "        fi\n"
        "    else\n"
        "        echo \"FAIL: make (rc=$?) — see lines above\"\n"
        "    fi\n"
        "    cd /\n"
        "fi\n"
        "if [ \"${2:-}\" != omarchy ] && [ -f /usr/share/gnome-shell/extensions/appsandbox-pointer@appsandbox/metadata.json ]; then\n"
        "    su \"$ASB_USER\" -c \"dbus-run-session -- python3 -\" <<'PY'\n"
        "from gi.repository import Gio\n"
        "settings = Gio.Settings.new('org.gnome.shell')\n"
        "enabled = settings.get_strv('enabled-extensions')\n"
        "uuid = 'appsandbox-pointer@appsandbox'\n"
        "if uuid not in enabled:\n"
        "    settings.set_strv('enabled-extensions', enabled + [uuid])\n"
        "Gio.Settings.sync()\n"
        "PY\n"
        "fi\n"
        "echo \"==== STEP 8 finished in $((SECONDS - BUILD_T0)) s ====\"\n"
        "ls -la /usr/local/bin/appsandbox-* 2>&1 || true\n"
        "\n"
        "# --- STEP 9: install systemd unit files ---\n"
        "echo \"==== STEP 9: install systemd units ====\"\n"
        "for unit in appsandbox-agent.service appsandbox-audio.service \\\n"
        "            appsandbox-display.service appsandbox-input.service \\\n"
        "            asb-evict-simpledrm.service; do\n"
        "    if [ -f \"$EXTRAS/systemd/$unit\" ]; then\n"
        "        install -m 0644 \"$EXTRAS/systemd/$unit\" /etc/systemd/system/ \\\n"
        "          && echo \"OK: install $unit\" || echo \"FAIL: install $unit\"\n"
        "    fi\n"
        "done\n"
        "install -d /etc/systemd/system/appsandbox-agent.service.d\n"
        "printf '%s\\n' '[Unit]' 'After=NetworkManager.service systemd-networkd.service' \\\n"
        "    > /etc/systemd/system/appsandbox-agent.service.d/10-network-renderer.conf\n"
        "if [ \"$VIRTIO\" = 1 ]; then\n"
        "    echo 'ConditionPathExists=/var/lib/appsandbox-firstboot.done' \\\n"
        "        >> /etc/systemd/system/appsandbox-agent.service.d/10-network-renderer.conf || exit 1\n"
        "fi\n"
        "# Clipboard is a user-level unit (graphical-session.target).\n"
        "if [ -f \"$EXTRAS/systemd/appsandbox-clipboard.service\" ]; then\n"
        "    install -d /etc/systemd/user\n"
        "    install -m 0644 \"$EXTRAS/systemd/appsandbox-clipboard.service\" /etc/systemd/user/ \\\n"
        "      && echo \"OK: install user clipboard unit\" || echo \"FAIL\"\n"
        "fi\n"
        "\n"
        "# --- STEP 10: install modules-load.d + modprobe.d ---\n"
        "echo \"==== STEP 10: modules-load.d + modprobe.d ====\"\n"
        "for conf in \"$EXTRAS\"/systemd/modules-load.d-*.conf; do\n"
        "    [ -f \"$conf\" ] || continue\n"
        "    if [ \"$GPU_SETUP\" = 0 ] && [ \"${conf##*/}\" != modules-load.d-snd-aloop.conf ]; then continue; fi\n"
        "    dest=/etc/modules-load.d/$(basename \"$conf\" | sed 's/^modules-load.d-//')\n"
        "    install -m 0644 \"$conf\" \"$dest\" \\\n"
        "      && echo \"OK: $dest\" || echo \"FAIL: $dest\"\n"
        "done\n"
        "if [ -s /etc/modules-load.d/snd-aloop.conf ]; then\n"
        "    install -d /etc/wireplumber/wireplumber.conf.d || exit 1\n"
        "    cat >/etc/wireplumber/wireplumber.conf.d/50-appsandbox-audio.conf <<'APPSANDBOX_AUDIO' || exit 1\n"
        "monitor.alsa.properties = {\n"
        "    alsa.udev.expose-busy = true\n"
        "}\n"
        "monitor.alsa.rules = [\n"
        "    {\n"
        "        matches = [ { device.name = \"~alsa_card.platform-snd_aloop.*\" } ]\n"
        "        actions = { update-props = { api.alsa.soft-mixer = true } }\n"
        "    }\n"
        "    {\n"
        "        matches = [ { node.name = \"~alsa_input.platform-snd_aloop.*\" } ]\n"
        "        actions = { update-props = { node.description = \"App Sandbox Virtual Microphone\" node.pause-on-idle = true } }\n"
        "    }\n"
        "]\n"
        "APPSANDBOX_AUDIO\n"
        "fi\n"
        "if [ \"$GPU_SETUP\" = 1 ]; then\n"
        "if [ -f \"$EXTRAS/modprobe.d-asb_drm.conf\" ]; then\n"
        "    install -m 0644 \"$EXTRAS/modprobe.d-asb_drm.conf\" /etc/modprobe.d/asb_drm.conf \\\n"
        "      && echo \"OK: /etc/modprobe.d/asb_drm.conf\" || echo \"FAIL\"\n"
        "fi\n"
        "# dxgkrnl auto-load: the repo has no modules-load.d-dxgkrnl.conf,\n"
        "# so create one inline. Without\n"
        "# this, dxgkrnl loads once via STEP 16 modprobe but is gone after\n"
        "# the STEP 99 reboot, silently breaking /dev/dxg + GPU-PV.\n"
        "echo dxgkrnl > /etc/modules-load.d/dxgkrnl.conf \\\n"
        "  && echo \"OK: /etc/modules-load.d/dxgkrnl.conf\" || echo \"FAIL\"\n"
        "\n"
        "# --- STEP 12: DKMS build ---\n"
        "# build-essential + dkms + linux-headers-$TGT_KVER were all\n"
        "# installed in STEP 7.4. This step just does dkms add/build/install.\n"
        "echo \"==== STEP 12: DKMS build ====\"\n"
        "DKMS_T0=$SECONDS\n"
        "if ! command -v dkms >/dev/null 2>&1; then\n"
        "    echo \"FAIL STEP 12: dkms not installed (STEP 7.4 apt failed?)\"\n"
        "elif [ ! -d \"/lib/modules/$TGT_KVER/build\" ]; then\n"
        "    echo \"FAIL STEP 12: /lib/modules/$TGT_KVER/build missing — linux-headers-$TGT_KVER not installed\"\n"
        "else\n"
        "# DKMS source trees come from the host prefetch (--prefetch-repo\n"
        "# laid them down at /opt/appsandbox/{asb_drm,dxgkrnl}-src/).\n"
        "for mod in asb_drm dxgkrnl; do\n"
        "    SRC=\"$EXTRAS/$mod-src\"\n"
        "    [ -d \"$SRC\" ] || { echo \"SKIP $mod: no $SRC (host prefetch failed?)\"; continue; }\n"
        "    ver=$(awk -F= '/^PACKAGE_VERSION=/{gsub(/\"/,\"\",$2); print $2}' \"$SRC/dkms.conf\" 2>/dev/null)\n"
        "    [ -z \"$ver\" ] && ver=1.0.0\n"
        "    DEST=/usr/src/$mod-$ver\n"
        "    rm -rf \"$DEST\"\n"
        "    cp -r \"$SRC\" \"$DEST\"\n"
        "    dkms add -m $mod -v $ver 2>&1 | tail -2 || true\n"
        "    # pipefail is on, so the if/then sees dkms's exit, not tail's.\n"
        "    if dkms build -m $mod -v $ver -k \"$TGT_KVER\" 2>&1 | tail -5; then\n"
        "        echo \"OK: dkms build $mod\"\n"
        "    else\n"
        "        echo \"FAIL: dkms build $mod (rc=$?) — dumping make.log:\"\n"
        "        for log in $(find /var/lib/dkms -name make.log 2>/dev/null); do\n"
        "            echo \"---- $log (last 40 lines) ----\"\n"
        "            tail -40 \"$log\"\n"
        "        done\n"
        "    fi\n"
        "    if dkms install -m $mod -v $ver -k \"$TGT_KVER\" 2>&1 | tail -3; then\n"
        "        echo \"OK: dkms install $mod\"\n"
        "    else\n"
        "        echo \"FAIL: dkms install $mod (rc=$?)\"\n"
        "    fi\n"
        "done\n"
        "if depmod -a \"$TGT_KVER\"; then echo \"OK: depmod\"; else echo \"FAIL: depmod\"; fi\n"
        "fi  # end if dkms available + headers present\n"
        "echo \"==== STEP 12 finished in $((SECONDS - DKMS_T0)) s ====\"\n"
        "# Quick visibility: what .ko files actually exist for the running kernel?\n"
        "find /lib/modules/$TGT_KVER -name 'asb_drm.ko*' -o -name 'dxgkrnl.ko*' 2>/dev/null || true\n"
        "\n"
        "# --- STEP 13: wsl-mesa (optional GPU acceleration tarball) ---\n"
        "echo \"==== STEP 13: wsl-mesa ====\"\n"
        "if [ -f \"$EXTRAS/wsl-mesa.tar.zst\" ]; then\n"
        "    if ! command -v zstd >/dev/null 2>&1; then\n"
        "        DEBIAN_FRONTEND=noninteractive apt-get install -y --no-remove $APT_OPTS zstd 2>&1 | tail -3\n"
        "    fi\n"
        "    if command -v zstd >/dev/null 2>&1; then\n"
        "        zstd -d \"$EXTRAS/wsl-mesa.tar.zst\" -c | tar -C / -x \\\n"
        "          && echo \"OK: wsl-mesa extracted to /opt/wsl-mesa\" \\\n"
        "          || echo \"FAIL: wsl-mesa extract\"\n"
        "        echo /opt/wsl-mesa/lib/" IP_MULTIARCH_A " > /etc/ld.so.conf.d/wsl-mesa.conf\n"
        "        VA_DRIVER=/opt/wsl-mesa/lib/" IP_MULTIARCH_A "/dri/d3d12_drv_video.so\n"
        "        if [ \"$QEMU\" = 1 ] && [ -f \"$VA_DRIVER\" ]; then\n"
        "            DRI=/usr/lib/" IP_MULTIARCH_A "/dri\n"
        "            if [ \"${2:-}\" = omarchy ]; then DRI=/usr/lib/dri; fi\n"
        "            install -d \"$DRI\"\n"
        "            ln -sfn \"$VA_DRIVER\" \"$DRI/asb_drm_drv_video.so\"\n"
        "        fi\n"
        "        install -d /etc/vulkan/icd.d\n"
        "        if [ -f /opt/wsl-mesa/share/vulkan/icd.d/" IP_DZN_ICD_A " ]; then\n"
        "            ln -sf /opt/wsl-mesa/share/vulkan/icd.d/" IP_DZN_ICD_A " \\\n"
        "                   /etc/vulkan/icd.d/" IP_DZN_ICD_A "\n"
        "        fi\n"
        "    fi\n"
        "else\n"
        "    echo \"no wsl-mesa.tar.zst (GPU acceleration tarball not staged)\"\n"
        "fi\n"
        "\n"
        "# --- STEP 14: wsl-deps on ldconfig path ---\n"
        "echo \"==== STEP 14: wsl-deps ====\"\n"
        "if [ -d \"$EXTRAS/wsl-deps\" ]; then\n"
        "    echo /opt/appsandbox/wsl-deps > /etc/ld.so.conf.d/appsandbox-wsl-deps.conf \\\n"
        "      && echo \"OK: ld.so.conf.d/appsandbox-wsl-deps.conf\" || echo \"FAIL\"\n"
        "else\n"
        "    echo \"no wsl-deps dir\"\n"
        "fi\n"
        "if [ \"$QEMU\" = 1 ] && [ -d \"$EXTRAS/wsl-deps\" ]; then\n"
        "    echo /usr/lib/wsl/drivers/asbmetal.inf_arm64_development >> /etc/ld.so.conf.d/appsandbox-wsl-deps.conf\n"
        "    install -d /usr/lib/wsl\n"
        "    if [ ! -e /usr/lib/wsl/lib ]; then ln -s \"$EXTRAS/wsl-deps\" /usr/lib/wsl/lib; fi\n"
        "fi\n"
        "ldconfig && echo \"OK: ldconfig\" || echo \"FAIL: ldconfig\"\n"
        "\n"
        "# --- STEP 15: Mesa env files + nvidia-smi symlink + appsandbox-gpu helper ---\n"
        "echo \"==== STEP 15: Mesa env + nvidia-smi ====\"\n"
        "if [ -f \"$EXTRAS/50-appsandbox-gpu\" ]; then\n"
        "    install -d /etc/systemd/user-environment-generators\n"
        "    install -m 0755 \"$EXTRAS/50-appsandbox-gpu\" \\\n"
        "        /etc/systemd/user-environment-generators/ \\\n"
        "      && echo \"OK: user-environment-generator\" || echo \"FAIL\"\n"
        "fi\n"
        "if [ \"${2:-}\" != omarchy ] && [ -f \"$EXTRAS/org.gnome.Shell-no-gpu.conf\" ]; then\n"
        "    install -d /etc/systemd/user/org.gnome.Shell@.service.d\n"
        "    install -m 0644 \"$EXTRAS/org.gnome.Shell-no-gpu.conf\" \\\n"
        "        /etc/systemd/user/org.gnome.Shell@.service.d/no-gpu.conf \\\n"
        "      && echo \"OK: Shell no-gpu drop-in\" || echo \"FAIL\"\n"
        "fi\n"
        "if [ -f \"$EXTRAS/appsandbox-gpu\" ]; then\n"
        "    install -m 0755 \"$EXTRAS/appsandbox-gpu\" /usr/local/bin/ \\\n"
        "      && echo \"OK: appsandbox-gpu helper\" || echo \"FAIL\"\n"
        "fi\n"
        "# nvidia-smi via the agent's 9P mount of WSL libs (symlink target\n"
        "# resolved at exec time; survives if the file is mounted later).\n"
        "ln -sf /usr/lib/wsl/lib/nvidia-smi /usr/local/bin/nvidia-smi || true\n"
        "\n"
        "fi\n"
        "# --- STEP 16: daemon-reload + enable units + mask sleep + dconf no-sleep ---\n"
        "echo \"==== STEP 16: enable services + disable sleep ====\"\n"
        "systemctl daemon-reload || true\n"
        "for u in appsandbox-agent.service appsandbox-audio.service \\\n"
        "         appsandbox-display.service appsandbox-input.service \\\n"
        "         asb-evict-simpledrm.service; do\n"
        "    if [ \"$QEMU\" = 0 ] && [ \"$VIRTIO\" = 1 ]; then\n"
        "        case \"$u\" in appsandbox-agent.service|appsandbox-input.service|appsandbox-audio.service) ;; *) continue ;; esac\n"
        "    fi\n"
        "    if [ -f /etc/systemd/system/$u ]; then\n"
        "        systemctl enable $u 2>&1 | tail -1\n"
        "    fi\n"
        "done\n"
        "systemctl set-default graphical.target 2>&1 | tail -1 || true\n"
        "# Mask all sleep paths (VM has no human at a seat to wake it).\n"
        "systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target 2>&1 | tail -1 || true\n"
        "install -d /etc/systemd/logind.conf.d\n"
        "cat > /etc/systemd/logind.conf.d/10-appsandbox-nosleep.conf <<'EOF'\n"
        "[Login]\n"
        "HandleLidSwitch=ignore\n"
        "HandleLidSwitchDocked=ignore\n"
        "HandleLidSwitchExternalPower=ignore\n"
        "IdleAction=ignore\n"
        "EOF\n"
        "if [ \"${2:-}\" != omarchy ]; then\n"
        "# dconf for no GNOME blank / idle / lock.\n"
        "install -d /etc/dconf/db/local.d /etc/dconf/profile\n"
        "cat > /etc/dconf/profile/user <<'EOF'\n"
        "user-db:user\n"
        "system-db:local\n"
        "EOF\n"
        "cat > /etc/dconf/db/local.d/00-appsandbox-nosleep <<'EOF'\n"
        "[org/gnome/desktop/session]\n"
        "idle-delay=uint32 0\n"
        "\n"
        "[org/gnome/desktop/screensaver]\n"
        "lock-enabled=false\n"
        "idle-activation-enabled=false\n"
        "\n"
        "[org/gnome/settings-daemon/plugins/power]\n"
        "sleep-inactive-ac-type='nothing'\n"
        "sleep-inactive-battery-type='nothing'\n"
        "idle-dim=false\n"
        "power-button-action='nothing'\n"
        "EOF\n"
        "command -v dconf >/dev/null 2>&1 && dconf update 2>&1 || echo \"SKIP dconf update\"\n"
        "if [ \"$GPU_SETUP\" = 1 ]; then\n"
        "# Kernel cmdline drop-in: suppress efifb/simplefb fbdev paths so\n"
        "# asb_drm is the only DRM device on subsequent boots. Matches the\n"
        "# a grub.d drop-in.\n"
        "# NOTE this doesn't kill simpledrm on Hyper-V Gen 2 by itself —\n"
        "# asb-evict-simpledrm.service handles that — but it stops legacy\n"
        "# fbdev paths from also binding.\n"
        "install -d /etc/default/grub.d\n"
        "printf 'GRUB_CMDLINE_LINUX_DEFAULT=\"$GRUB_CMDLINE_LINUX_DEFAULT video=efifb:off video=simplefb:off\"\\n' \\\n"
        "    > /etc/default/grub.d/99-appsandbox-no-efifb.cfg\n"
        "command -v update-grub >/dev/null 2>&1 && update-grub 2>&1 | tail -3 \\\n"
        "  && echo \"OK: update-grub with video=*:off cmdline\" || echo \"SKIP update-grub\"\n"
        "# Load asb_drm + dxgkrnl now so they're live on the next boot (they're\n"
        "# already in modules-load.d so subsequent boots auto-load).\n"
        "modprobe asb_drm 2>&1 || echo \"WARN: modprobe asb_drm\"\n"
        "modprobe dxgkrnl 2>&1 || echo \"WARN: modprobe dxgkrnl\"\n"
        "\n"
        "# --- STEP 17: end-of-firstboot verification summary ---\n"
        "# At-a-glance OK/MISSING for every critical artifact so the com1\n"
        "# capture tells you immediately whether the VM will work after the\n"
        "# STEP 99 reboot — no need to grep through scattered WARN lines.\n"
        "echo \"==== STEP 17: verification ====\"\n"
        "set +x\n"
        "_check_file() { if [ -e \"$1\" ]; then echo \"  [OK]      $1\"; else echo \"  [MISSING] $1\"; fi; }\n"
        "_check_glob() { if compgen -G \"$1\" >/dev/null 2>&1; then echo \"  [OK]      $1\"; else echo \"  [MISSING] $1\"; fi; }\n"
        "_check_unit_enabled() {\n"
        "    state=$(systemctl is-enabled \"$1\" 2>&1)\n"
        "    echo \"  [$state] $1\"\n"
        "}\n"
        "echo \"-- agent binaries (in /usr/local/bin/) --\"\n"
        "for b in appsandbox-agent appsandbox-audio appsandbox-clipboard \\\n"
        "         appsandbox-display appsandbox-input; do\n"
        "    _check_file /usr/local/bin/$b\n"
        "done\n"
        "echo \"-- system unit files --\"\n"
        "for u in appsandbox-agent.service appsandbox-audio.service \\\n"
        "         appsandbox-display.service appsandbox-input.service \\\n"
        "         asb-evict-simpledrm.service; do\n"
        "    _check_file /etc/systemd/system/$u\n"
        "done\n"
        "_check_file /etc/systemd/user/appsandbox-clipboard.service\n"
        "echo \"-- unit enablement --\"\n"
        "for u in appsandbox-agent.service appsandbox-audio.service \\\n"
        "         appsandbox-display.service appsandbox-input.service \\\n"
        "         asb-evict-simpledrm.service; do\n"
        "    _check_unit_enabled $u\n"
        "done\n"
        "echo \"-- modules-load.d + modprobe.d --\"\n"
        "_check_file /etc/modules-load.d/asb_drm.conf\n"
        "_check_file /etc/modules-load.d/dxgkrnl.conf\n"
        "_check_file /etc/modules-load.d/snd-aloop.conf\n"
        "_check_file /etc/modprobe.d/asb_drm.conf\n"
        "echo \"-- kernel modules for $TGT_KVER (DKMS-built) --\"\n"
        "_check_glob \"/lib/modules/$TGT_KVER/updates/dkms/asb_drm.ko*\"\n"
        "_check_glob \"/lib/modules/$TGT_KVER/updates/asb_drm.ko*\"\n"
        "_check_glob \"/lib/modules/$TGT_KVER/updates/dkms/dxgkrnl.ko*\"\n"
        "_check_glob \"/lib/modules/$TGT_KVER/updates/dxgkrnl/dxgkrnl.ko*\"\n"
        "echo \"-- local apt sources --\"\n"
        "_check_file /etc/apt/appsandbox-sources.list.d/appsandbox-local.list\n"
        "_check_file /etc/apt/appsandbox-sources.list.d/appsandbox-local-extras.list\n"
        "_check_glob '/opt/appsandbox/local-apt-extras/*.deb'\n"
        "echo \"-- staged source trees (from host prefetch) --\"\n"
        "_check_file /opt/appsandbox/agent-src/Makefile\n"
        "_check_file /opt/appsandbox/asb_drm-src/dkms.conf\n"
        "_check_file /opt/appsandbox/dxgkrnl-src/dkms.conf\n"
        "if [ -f /etc/appsandbox-ssh-enabled ]; then\n"
        "    echo \"-- ssh (host requested ssh_enabled) --\"\n"
        "    _check_file /usr/sbin/sshd\n"
        "    if systemctl is-active --quiet ssh.service 2>/dev/null \\\n"
        "       || systemctl is-active --quiet ssh.socket 2>/dev/null; then\n"
        "        echo \"  [OK]      ssh listening\"\n"
        "    else\n"
        "        echo \"  [MISSING] ssh.service/ssh.socket inactive\"\n"
        "    fi\n"
        "fi\n"
        "echo \"-- currently loaded modules --\"\n"
        "lsmod 2>/dev/null | grep -E '^(asb_drm|dxgkrnl|snd_aloop)' | awk '{print \"  [LOADED]  \"$1}' || true\n"
        "echo \"-- /dev/dri + /dev/dxg + /dev/uinput --\"\n"
        "# asb_drm registers as whatever card index DRM hands out (varies\n"
        "# based on what else bound — usually card1 once simpledrm is\n"
        "# evicted by asb-evict-simpledrm.service). Resolve by following\n"
        "# /sys/class/drm/card*/device/driver instead of hardcoding card0.\n"
        "asb_card=\"\"\n"
        "for c in /sys/class/drm/card*; do\n"
        "    [ -e \"$c/device/driver\" ] || continue\n"
        "    drv=$(basename \"$(readlink -f \"$c/device/driver\")\")\n"
        "    if [ \"$drv\" = asb_drm ]; then asb_card=$(basename \"$c\"); break; fi\n"
        "done\n"
        "if [ -n \"$asb_card\" ]; then\n"
        "    echo \"  [OK]      /dev/dri/$asb_card (asb_drm)\"\n"
        "else\n"
        "    echo \"  [MISSING] no /dev/dri/card* bound to asb_drm\"\n"
        "fi\n"
        "_check_file /dev/dxg\n"
        "_check_file /dev/uinput\n"
        "echo \"-- ldconfig + Vulkan ICD --\"\n"
        "_check_file /etc/ld.so.conf.d/appsandbox-wsl-deps.conf\n"
        "_check_file /etc/ld.so.conf.d/wsl-mesa.conf\n"
        "_check_file /etc/vulkan/icd.d/" IP_DZN_ICD_A "\n"
        "echo \"-- grub cmdline drop-in --\"\n"
        "_check_file /etc/default/grub.d/99-appsandbox-no-efifb.cfg\n"
        "_check_glob '/opt/appsandbox/local-apt/pool/main/*'\n"
        "echo \"-- regional settings (from host) --\"\n"
        "echo \"  hostname: $(cat /etc/hostname 2>/dev/null)\"\n"
        "echo \"  locale:   $(grep -h LANG= /etc/default/locale 2>/dev/null | head -1)\"\n"
        "echo \"  keyboard: $(grep -h XKBLAYOUT /etc/default/keyboard 2>/dev/null | head -1)\"\n"
        "echo \"  timezone: $(cat /etc/timezone 2>/dev/null)\"\n"
        "set -x\n"
        "\n"
        "fi\n"
        "fi\n"
        "# --- STEP 99: Mark done + reboot ---\n"
        "echo \"==== STEP 99: mark done + reboot ====\"\n"
        "bins='appsandbox-agent appsandbox-audio appsandbox-clipboard appsandbox-display appsandbox-input'\n"
        "if [ \"${2:-}\" = omarchy ]; then bins=\"$bins appsandbox-wayland-text appsandbox-hyprland-session\"; fi\n"
        "for b in $bins; do\n"
        "    [ -x /usr/local/bin/$b ] || { echo \"FAIL: required binary $b is missing\"; exit 1; }\n"
        "done\n"
        "if [ \"$VIRTIO\" = 1 ]; then\n"
        "    systemctl is-enabled --quiet appsandbox-agent.service || exit 1\n"
        "    systemctl is-enabled --quiet appsandbox-input.service || exit 1\n"
        "    systemctl is-enabled --quiet appsandbox-audio.service || exit 1\n"
        "    [ -s /etc/modules-load.d/snd-aloop.conf ] && modinfo -k \"$TGT_KVER\" snd_aloop >/dev/null || exit 1\n"
        "    if [ -f /etc/appsandbox-ssh-enabled ]; then\n"
        "        systemctl is-active --quiet ssh.service ssh.socket sshd.service || exit 1\n"
        "    fi\n"
        "fi\n"
        "if [ \"$GPU_SETUP\" = 1 ]; then\n"
        "for mod in asb_drm dxgkrnl; do\n"
        "    modinfo -k \"$TGT_KVER\" \"$mod\" >/dev/null 2>&1 || { echo \"FAIL: required module $mod is missing\"; exit 1; }\n"
        "done\n"
        "fi\n"
        "mkdir -p /var/lib || true\n"
        "touch /var/lib/appsandbox-firstboot.done || exit 1\n"
        "if [ \"$VIRTIO\" = 1 ]; then\n"
        "    rm -f /etc/appsandbox-hostname /etc/appsandbox-timezone /etc/appsandbox-locale \\\n"
        "          /etc/appsandbox-keyboard /etc/appsandbox-keyboard-variant /etc/appsandbox-input-method\n"
        "fi\n"
        "systemctl disable appsandbox-firstboot.service 2>&1 || true\n"
        "sync\n"
        "echo \"==== appsandbox-firstboot finished, rebooting ====\"\n"
        "if [ \"$VIRTIO\" = 1 ]; then systemctl reboot --no-block; else systemctl reboot --force --force; fi\n";

    uint32_t now = (uint32_t)time(NULL);
    if (ubuntu_root_mkdirs(ew, "/usr/local/bin") != 0 ||
        ext4_writer_add_file(ew, "/usr/local/bin/appsandbox-firstboot.sh", 0755, 0, 0,
                             now, firstboot_sh, strlen(firstboot_sh)) != 0 ||
        ubuntu_root_mkdirs(ew, "/etc/systemd/system/multi-user.target.wants") != 0)
        return -1;

    const char *unit_path = "/etc/systemd/system/appsandbox-firstboot.service";
    char unit[512];
    int length = snprintf(unit, sizeof(unit),
        "[Unit]\n"
        "Description=AppSandbox first-boot setup\n"
        "After=local-fs.target\n"
        "ConditionPathExists=!/var/lib/appsandbox-firstboot.done\n"
        "\n"
        "[Service]\n"
        "Type=oneshot\n"
        "RemainAfterExit=yes\n"
        "ExecStart=/usr/local/bin/appsandbox-firstboot.sh%s%s\n"
        "StandardOutput=journal+console\n"
        "StandardError=journal+console\n"
        "TimeoutStartSec=%d\n"
        "\n"
        "[Install]\n"
        "WantedBy=multi-user.target\n", virtio == UBUNTU_BOOT_QEMU ? " qemu" : virtio ? " virtio" : distro == LINUX_OMARCHY ? " hyperv" : "",
        distro == LINUX_OMARCHY ? " omarchy" : "",
        distro == LINUX_UBUNTU ? 300 : 1800);
    if (length < 0 || (size_t)length >= sizeof(unit) ||
        ext4_writer_add_file(ew, unit_path, 0644, 0, 0, now, unit, (size_t)length) != 0)
        return -1;
    return ext4_writer_add_symlink(ew,
        "/etc/systemd/system/multi-user.target.wants/appsandbox-firstboot.service",
        unit_path, strlen(unit_path), 0, 0, now);
}
