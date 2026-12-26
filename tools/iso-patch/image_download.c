#include "image_download.h"
#include "image_cache.h"
#include "prefetch_build_deps.h"
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <share.h>
int image_cache_dir(wchar_t *path)
{
    if (image_cache_path(path)) return -1;
    return CreateDirectoryW(path, NULL) || GetLastError() == ERROR_ALREADY_EXISTS ? 0 : -1;
}

void image_check_cancelled(void)
{
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD type = GetFileType(output), mode;
    if (!type || (type == FILE_TYPE_PIPE && !GetNamedPipeInfo(output, &mode, NULL, NULL, NULL)))
        ExitProcess(ERROR_CANCELLED);
}

#define image_close _close
#define image_delete _wunlink
#define image_seek _fseeki64
#define image_tell _ftelli64
#define image_truncate(fd) _chsize_s(fd, 0)
#define image_fd _fileno
#define image_sleep(ms) Sleep(ms)
#define image_replace(src, dst) (!MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
#else
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#define image_close close
#define image_delete unlink
#define image_seek fseeko
#define image_tell ftello
#define image_truncate(fd) ftruncate(fd, 0)
#define image_fd fileno
#define image_sleep(ms) usleep((ms)*1000)
#define image_replace rename
#endif

static uint64_t image_now_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
#endif
}

static void progress(int percent, const char *step)
{
    image_check_cancelled();
    printf("PROGRESS:%d:%s\n", percent, step);
    if (fflush(stdout) || ferror(stdout)) exit(1);
}

static int lock_image(const image_path_char *path)
{
    int waiting = 0;
#ifndef _WIN32
    int fd = open(path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (fd < 0) return -1;
#endif
    for (;;) {
#ifdef _WIN32
        int fd = -1;
        if (!_wsopen_s(&fd, path, _O_CREAT | _O_RDWR | _O_NOINHERIT, _SH_DENYRW, _S_IREAD | _S_IWRITE)) return fd;
        unsigned long error;
        if (_get_doserrno(&error) || error != ERROR_SHARING_VIOLATION) return -1;
#else
        if (!flock(fd, LOCK_EX | LOCK_NB)) return fd;
        if (errno != EWOULDBLOCK && errno != EINTR) { close(fd); return -1; }
#endif
        if (!waiting) progress(0, "Download queued");
        waiting = 1;
        image_check_cancelled();
        image_sleep(250);
    }
}

enum { IMAGE_ATTEMPTS = 5 };

void image_download_error(int result, const char *name)
{
    printf("ERROR:Could not download or verify %s", name);
    if (result > 0) printf(" after %d attempts", IMAGE_ATTEMPTS);
    if (result >= 400 && result < 600) printf(" (HTTP %d)", result);
    puts(!strcmp(name, "macOS") ? ". Try again." : ". Try again or choose a local image.");
    fflush(stdout);
}

int image_response(ImageTransfer *t, int status, int64_t length, const char *range)
{
    if (status == 416 && t->offset) {
        if (image_truncate(image_fd(t->file)) || image_seek(t->file, 0, SEEK_SET)) return -1;
        t->offset = 0;
    }
    if (status >= 400 && status < 600) return status;
    if (status == 200) {
        if (t->offset && (image_truncate(image_fd(t->file)) || image_seek(t->file, 0, SEEK_SET))) return -1;
        t->offset = 0;
    } else if (status == 206) {
        long long first, last, total;
        if (!range || sscanf(range, "bytes %lld-%lld/%lld", &first, &last, &total) != 3 ||
            first != t->offset || total <= first || last != total - 1 ||
            (length > 0 && length != total - first)) return -1;
        length = total;
    } else return -1;
    if (length <= 0) length = t->expected;
    if (length <= 0 || length > (128LL << 30) || (t->expected && t->expected != length)) return -1;
    t->total = length;
    t->sample_ms = image_now_ms();
    t->sample_offset = t->offset;
    t->bytes_per_second = 0;
    t->percent = t->offset ? -1 : 0;
    return 0;
}

int image_write(ImageTransfer *t, const void *buffer, size_t size)
{
    image_check_cancelled();
    if (!t->total || t->total < t->offset || size > (uint64_t)(t->total - t->offset) ||
        fwrite(buffer, 1, size, t->file) != size) {
        t->failed = 1;
        return -1;
    }
    t->offset += size;
    int percent = (int)(100 * t->offset / t->total);
    uint64_t now = image_now_ms();
    uint64_t elapsed = now - t->sample_ms;
    if (elapsed >= 1000) {
        double rate = (double)(t->offset - t->sample_offset) * 1000 / (double)elapsed;
        t->bytes_per_second = t->bytes_per_second ? (3 * t->bytes_per_second + rate) / 4 : rate;
        t->sample_ms = now;
        t->sample_offset = t->offset;
    }
    if (t->percent != percent || elapsed >= 1000) {
        char step[80] = "Downloading image";
        if (t->bytes_per_second > 0) {
            double seconds = (double)(t->total - t->offset) / t->bytes_per_second;
            double kbps = t->bytes_per_second * 8 / 1000;
            snprintf(step, sizeof step, "Downloading image:%.0f:%.0f",
                     kbps < 1 ? 1 : kbps, seconds > INT_MAX ? INT_MAX : seconds);
        }
        progress(percent, step);
        t->percent = percent;
    }
    return 0;
}

int image_download(const image_path_char *dst, const char *identity, int64_t size,
                   const char *url, int verify)
{
    if (!identity || strlen(identity) != 64 || strspn(identity, "0123456789abcdef") != 64) return -1;
#ifdef _WIN32
    wchar_t lock_path[MAX_PATH], part[MAX_PATH];
    if (wcslen(dst) + 6 >= MAX_PATH) return -1;
    swprintf_s(lock_path, MAX_PATH, L"%s.lock", dst);
    swprintf_s(part, MAX_PATH, L"%s.part", dst);
#else
    char lock_path[PATH_MAX], part[PATH_MAX];
    if (snprintf(lock_path, sizeof lock_path, "%s.lock", dst) >= (int)sizeof lock_path ||
        snprintf(part, sizeof part, "%s%s%s.part", dst, verify ? "" : ".", verify ? "" : identity) >= (int)sizeof part) return -1;
#endif
    int lock = lock_image(lock_path);
    if (lock < 0) return -1;
    int result = -1;
    char digest[65];
    ImageTransfer t = {0};
    t.expected = size;
#ifdef _WIN32
    struct _stat64 st;
    int cached = !_wstat64(dst, &st) && (st.st_mode & _S_IFREG);
#else
    struct stat st;
    int cached = !lstat(dst, &st) && S_ISREG(st.st_mode);
#endif
    if (cached && st.st_size > 0 && (!size || st.st_size == size)) {
        if (verify) progress(0, "Verifying image");
        if (!verify || (!prefetch_sha256_file(dst, digest) && !strcmp(digest, identity))) { result = 0; goto done; }
    }
#ifdef _WIN32
    t.file = _wfsopen(part, L"a+b", _SH_DENYRW);
#else
    int fd = open(part, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (fd >= 0) {
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1) t.file = fdopen(fd, "r+b");
        if (!t.file) close(fd);
    }
#endif
    if (!t.file || image_seek(t.file, 0, SEEK_END) || (t.offset = image_tell(t.file)) < 0) goto done;
    if (size && t.offset > size) {
        if (image_truncate(image_fd(t.file)) || image_seek(t.file, 0, SEEK_SET)) goto done;
        t.offset = 0;
    }
    for (int attempt = 1; !size || t.offset < size; attempt++) {
        image_check_cancelled();
        progress(size ? (int)(100 * t.offset / size) : 0, t.offset ? "Download resuming" : "Downloading image");
        t.total = 0;
        int status = image_request(url, &t);
        if (fflush(t.file) || t.failed || status < 0) goto done;
        if (!status && t.total && t.offset == t.total) break;
        if (attempt == IMAGE_ATTEMPTS) {
            result = status ? status : 1;
            goto done;
        }
        progress(t.total ? (int)(100 * t.offset / t.total) : 0, "Download reconnecting");
        image_sleep(1000);
    }
    int failed = fclose(t.file);
    t.file = NULL;
    if (failed) goto done;
    if (verify) {
        progress(0, "Verifying image");
        if ((size && t.offset != size) || prefetch_sha256_file(part, digest) || strcmp(digest, identity)) { image_delete(part); goto done; }
    }
    result = image_replace(part, dst);
done:
    if (t.file) fclose(t.file);
    image_close(lock);
    return result;
}
