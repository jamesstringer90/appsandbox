/* prefetch_build_deps.c - see header for design.
 *
 * Pipeline:
 *   1. WinHTTP-download main/binary-<arch>/Packages.xz for the release,
 *      updates and security pockets.
 *   2. Decompress it in-process with the vendored xz-embedded decoder
 *      (xz_decompress_file_to_file below; Packages.gz is raw-gzipped
 *      text that tar.exe rejects, so we target the .xz instead).
 *   3. Parse the resulting text into a hashtable of stanzas keyed by
 *      Package name. Each stanza is stored verbatim so we can write
 *      it back into the synthetic Packages we ship.
 *   4. BFS the Depends:/Pre-Depends: closure from seed packages.
 *   5. For each pkg in closure: WinHTTP-download the .deb, verify
 *      its SHA256 against the Packages metadata.
 *   6. Write synthetic Packages with the closure stanzas, but
 *      rewriting Filename: to point at the local basename so
 *      apt's file:/// source resolves correctly.
 *   7. Write .closure.json (free-form, easy enough to hand-format).
 *      Output is written directly into out_dir (per-VM staging, no
 *      host cache layer).
 *
 * Memory: the decompressed Packages file is a few MiB (resolute/main).
 * We slurp the whole thing into memory and parse in-place. Stanzas
 * point into that single buffer (no per-stanza allocations).
 */

#include "prefetch_build_deps.h"
#include "ubuntu_root.h"
#include "ubuntu_client.h"
#include "ubuntu_archive.h"
#include "engine/log.h"
#include "target_arch.h"
#include "engine/squashfs.h"
#include "engine/xz/xz_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include "iso_patch_log.h"
#include "image_download.h"
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#define PREFETCH_LITERAL(s) L##s
#define PREFETCH_TEXT(s) PREFETCH_LITERAL(s)
#define PREFETCH_PATH_FRAGMENT "%ls"
#define PREFETCH_TOKEN_FRAGMENT "%hs"
#define PREFETCH_SEPARATOR "\\"
#define prefetch_format _snwprintf
#define prefetch_open(path, mode) _wfopen(path, L##mode)
#define prefetch_unlink _wunlink
#define prefetch_casecmp _stricmp
#include <io.h>
#else
#include <limits.h>
#include <strings.h>
#include <unistd.h>
#define PREFETCH_TEXT(s) s
#define PREFETCH_PATH_FRAGMENT "%s"
#define PREFETCH_TOKEN_FRAGMENT "%s"
#define PREFETCH_SEPARATOR "/"
#define prefetch_format snprintf
#define prefetch_open(path, mode) fopen(path, mode)
#define prefetch_unlink unlink
#define prefetch_casecmp strcasecmp
#endif
#define PREFETCH_PATH_MAX 2048
#define PREFETCH_LOCAL_PATH PREFETCH_TEXT(PREFETCH_PATH_FRAGMENT PREFETCH_SEPARATOR PREFETCH_TOKEN_FRAGMENT)

/* ====================================================================
 * Small helpers
 * ==================================================================== */

#ifdef _WIN32
static int u_run_cmd(const wchar_t *cmdline)
{
    wchar_t mut[2048];
    wcsncpy_s(mut, 2048, cmdline, _TRUNCATE);
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = { 0 };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (!CreateProcessW(NULL, mut, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        log_err(L"prefetch: CreateProcess failed: %lu (%s)", GetLastError(), cmdline);
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD ec = 1;
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)ec;
}


static BOOL u_rmdir_recursive(const wchar_t *path)
{
    wchar_t cmd[1024];
    swprintf_s(cmd, 1024, L"cmd.exe /c rd /s /q \"%s\" 2>nul", path);
    u_run_cmd(cmd);
    return TRUE;
}

#endif

/* ====================================================================
 * In-process XZ decompression. Reads .xz file, writes uncompressed
 * bytes to dst. Uses the engine/xz/ vendored xz-embedded decoder
 * (same code our squashfs reader uses for casper ingest).
 *
 * We use this instead of shelling out to tar.exe for gunzip because
 * Ubuntu's archive's Packages.gz is a raw-gzipped text file (not a
 * tar.gz), and `tar -xz` rejects it with "Unrecognized archive
 * format". The archive also publishes Packages.xz which we can
 * decode directly with the xz_dec already linked in iso-patch.exe.
 *
 * Streams the decompressed output to disk in 4 MiB chunks so the
 * Packages file (a few MiB uncompressed for Ubuntu's main component)
 * never has to fit in RAM as a single buffer. */
static int xz_decompress_file_to_file(const sqfs_path_char *src,
                                     const sqfs_path_char *dst)
{
    FILE *in = prefetch_open(src, "rb");
    if (!in) return -1;
    long length = fseek(in, 0, SEEK_END) == 0 ? ftell(in) : -1;
    if (length <= 0 || length > 64L * 1024 * 1024 || fseek(in, 0, SEEK_SET) != 0) {
        fclose(in);
        return -1;
    }
    uint8_t *input = malloc((size_t)length);
    int read = input && fread(input, 1, (size_t)length, in) == (size_t)length;
    fclose(in);
    if (!read) { free(input); return -1; }

    xz_crc32_init();
    xz_crc64_init();
    struct xz_dec *dec = xz_dec_init(XZ_DYNALLOC, 1u << 26);
    FILE *out = dec ? prefetch_open(dst, "wb") : NULL;
    enum { OUT_CHUNK = 4 * 1024 * 1024 };
    uint8_t *output = out ? malloc(OUT_CHUNK) : NULL;
    int rc = -1;
    if (output) {
        struct xz_buf b = { input, 0, (size_t)length, output, 0, OUT_CHUNK };
        for (;;) {
            enum xz_ret r = xz_dec_run(dec, &b);
            if (r != XZ_OK && r != XZ_STREAM_END) break;
            if (fwrite(output, 1, b.out_pos, out) != b.out_pos) break;
            b.out_pos = 0;
            if (r == XZ_STREAM_END) { rc = 0; break; }
        }
    }
    if (out && fclose(out) != 0) rc = -1;
    if (dec) xz_dec_end(dec);
    free(output);
    free(input);
    if (rc != 0) prefetch_unlink(dst);
    return rc;
}

#ifdef _WIN32
/* ====================================================================
 * WinHTTP wrapper: download URL -> file
 * ==================================================================== */

static int winhttp_failure(wchar_t *reason, size_t capacity, const wchar_t *operation)
{
    DWORD error = GetLastError();
    swprintf_s(reason, capacity, L"%s failed: %lu", operation, error);
    if (error == ERROR_WINHTTP_INVALID_SERVER_RESPONSE || error == ERROR_WINHTTP_TIMEOUT ||
        error == ERROR_WINHTTP_CONNECTION_ERROR || error == ERROR_WINHTTP_CANNOT_CONNECT ||
        error == ERROR_WINHTTP_NAME_NOT_RESOLVED || error == ERROR_WINHTTP_RESEND_REQUEST)
        return PREFETCH_TRANSIENT;
    return -1;
}

/* HTTP GET <url> -> file. Returns 0 on success. Uses a persistent
 * connection per-call (simple; for one-shot fetches this is fine). */
static int winhttp_download(const wchar_t *url, const wchar_t *out_path, ImageTransfer *transfer,
                            wchar_t *reason, size_t capacity)
{
    wchar_t host[256], header[128] = {0};
    URL_COMPONENTS parts = {sizeof(parts)};
    parts.lpszHostName = host;
    parts.dwHostNameLength = ARRAYSIZE(host);
    parts.dwUrlPathLength = (DWORD)-1;
    if (!WinHttpCrackUrl(url, 0, 0, &parts) ||
        (parts.nScheme != INTERNET_SCHEME_HTTPS && !(transfer && parts.nScheme == INTERNET_SCHEME_HTTP))) {
        wcscpy_s(reason, capacity, L"bad URL");
        return -1;
    }

    HINTERNET hSession = WinHttpOpen(L"AppSandbox-iso-patch/1.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return winhttp_failure(reason, capacity, L"WinHttpOpen");

    int rc = -1;
    if (transfer) WinHttpSetTimeouts(hSession, 15000, 15000, 30000, 60000);
    HINTERNET hConn = WinHttpConnect(hSession, host, parts.nPort, 0);
    if (!hConn) {
        rc = winhttp_failure(reason, capacity, L"WinHttpConnect");
        goto cleanup_sess;
    }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", parts.lpszUrlPath, NULL,
                                        WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) {
        rc = winhttp_failure(reason, capacity, L"WinHttpOpenRequest");
        goto cleanup_conn;
    }

    if (transfer) {
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy))) goto cleanup_req;
        if (transfer->offset)
            swprintf_s(header, ARRAYSIZE(header), L"Range: bytes=%lld-\r\n", transfer->offset);
    }
    if (!WinHttpSendRequest(hReq, header, (DWORD)wcslen(header),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        rc = winhttp_failure(reason, capacity, L"WinHttpSendRequest");
        goto cleanup_req;
    }
    if (!WinHttpReceiveResponse(hReq, NULL)) {
        rc = winhttp_failure(reason, capacity, L"WinHttpReceiveResponse");
        goto cleanup_req;
    }

    /* Status code check. */
    DWORD status = 0, statusLen = sizeof(status);
    if (!WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen,
                             WINHTTP_NO_HEADER_INDEX)) {
        rc = winhttp_failure(reason, capacity, L"WinHttpQueryHeaders");
        goto cleanup_req;
    }
    HANDLE hFile = INVALID_HANDLE_VALUE;
    if (transfer) {
        char range[128] = {0};
        DWORD bytes = sizeof(header);
        int64_t length = WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, NULL, header, &bytes, NULL)
            ? _wtoi64(header) : 0;
        bytes = sizeof(header);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_RANGE, NULL, header, &bytes, NULL))
            WideCharToMultiByte(CP_UTF8, 0, header, -1, range, sizeof range, NULL, NULL);
        int status_code = image_response(transfer, (int)status, length, range);
        if (status_code) { rc = status_code; goto cleanup_req; }
    } else {
        if (status != 200) {
            swprintf_s(reason, capacity, L"HTTP %lu", status);
            rc = status ? (int)status : -1;
            goto cleanup_req;
        }
        hFile = CreateFileW(out_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hFile == INVALID_HANDLE_VALUE) {
            _snwprintf_s(reason, capacity, _TRUNCATE, L"CreateFileW failed: %lu for %s", GetLastError(), out_path);
            goto cleanup_req;
        }
    }

    BYTE buf[65536];
    BOOL received = FALSE;
    for (;;) {
        DWORD read, wrote;
        if (!WinHttpReadData(hReq, buf, sizeof(buf), &read)) {
            rc = winhttp_failure(reason, capacity, L"WinHttpReadData");
            goto cleanup_file;
        }
        if (!read) break;
        if (transfer) {
            if (image_write(transfer, buf, read)) goto cleanup_file;
        } else if (!WriteFile(hFile, buf, read, &wrote, NULL) || wrote != read) {
            swprintf_s(reason, capacity, L"WriteFile failed: %lu", GetLastError());
            goto cleanup_file;
        }
        received = TRUE;
    }
    if (!received) {
        wcscpy_s(reason, capacity, L"Empty response");
        rc = PREFETCH_TRANSIENT;
        goto cleanup_file;
    }
    rc = 0;

cleanup_file:
    if (hFile != INVALID_HANDLE_VALUE) {
        CloseHandle(hFile);
        if (rc != 0) DeleteFileW(out_path);
    }
cleanup_req:  WinHttpCloseHandle(hReq);
cleanup_conn: WinHttpCloseHandle(hConn);
cleanup_sess: WinHttpCloseHandle(hSession);
    return rc;
}

int image_request(const char *url, ImageTransfer *transfer)
{
    wchar_t wide[2048], reason[256];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, url, -1, wide, ARRAYSIZE(wide))) return -1;
    int result = winhttp_download(wide, NULL, transfer, reason, ARRAYSIZE(reason));
    return result == PREFETCH_TRANSIENT ? 1 : result;
}

#define prefetch_http_attempt(url, path, reason, cap) winhttp_download(url, path, NULL, reason, cap)
#define prefetch_log log_msg
#define prefetch_error log_err
#else
#define prefetch_error prefetch_log
#endif

int prefetch_http_download(const sqfs_path_char *url, const sqfs_path_char *out_path)
{
    const int max_retries = 4;
    for (int attempt = 1; ; attempt++) {
        sqfs_path_char reason[256] = {0};
        int rc = prefetch_http_attempt(url, out_path, reason, sizeof(reason) / sizeof(reason[0]));
        if (rc == 0) return 0;
        int retryable = rc == PREFETCH_TRANSIENT || rc == 408 || rc == 429 || (rc >= 500 && rc < 600);
        if (!retryable || attempt > max_retries) {
            prefetch_error(PREFETCH_TEXT("prefetch: %s (attempt %d/%d) %s"),
                           reason, attempt, max_retries + 1, url);
            return rc == PREFETCH_TRANSIENT ? -1 : rc;
        }
        prefetch_log(PREFETCH_TEXT("prefetch: %s (attempt %d/%d, retry in 1s) %s"),
                     reason, attempt, max_retries + 1, url);
#ifdef _WIN32
        Sleep(1000);
#else
        sleep(1);
#endif
    }
}

/* ====================================================================
 * Packages parser + dep closure walker.
 *
 * Stanzas are separated by blank lines. Within a stanza, lines are
 * "Key: value" with optional continuation lines that start with
 * whitespace. We only care about Package, Filename, Size, SHA256,
 * Version, Depends, Pre-Depends (and optionally Recommends).
 *
 * Memory model: read the entire Packages file into one big malloc'd
 * buffer; each pkg_record_t holds pointers + lengths INTO that buffer.
 * The pkg_table_t hashtable maps Package name (uppercased+hashed) to
 * the first record with that name.
 * ==================================================================== */

typedef struct pkg_record {
    const char *name;        /* not null-terminated; use name_len */
    size_t      name_len;
    const char *version;
    size_t      version_len;
    const char *source;
    size_t      source_len;
    const char *source_version;
    size_t      source_version_len;
    const char *status;
    size_t      status_len;
    const char *filename;
    size_t      filename_len;
    const char *sha256_hex;
    size_t      sha256_len;
    const char *depends;
    size_t      depends_len;
    const char *predepends;
    size_t      predepends_len;
    const char *breaks;
    size_t      breaks_len;
    const char *conflicts;
    size_t      conflicts_len;
    const char *stanza_start;   /* first char of stanza in the buffer */
    size_t      stanza_len;     /* length of the stanza (no trailing blank) */
    int         in_closure;     /* set during BFS */
    struct pkg_record *bucket_next;
    struct pkg_record *source_next;
} pkg_record_t;

#define PKG_HASH_BUCKETS 4096   /* >> 4500 packages */

typedef struct {
    char         *buf;          /* slurped Packages text */
    size_t        buf_len;
    pkg_record_t *records;
    size_t        n_records;
    pkg_record_t *buckets[PKG_HASH_BUCKETS];
    pkg_record_t *sources[PKG_HASH_BUCKETS];
} pkg_table_t;

static size_t hash_name(const char *s, size_t len)
{
    /* FNV-1a, lowercased so we match case-insensitively. */
    size_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        h ^= (unsigned char)c;
        h *= 0x100000001b3ULL;
    }
    return h % PKG_HASH_BUCKETS;
}

static int name_eq(const char *a, size_t alen, const char *b, size_t blen)
{
    if (alen != blen) return 0;
    for (size_t i = 0; i < alen; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return 0;
    }
    return 1;
}

static pkg_record_t *lookup_pkg(pkg_table_t *t, const char *name, size_t len)
{
    size_t h = hash_name(name, len);
    for (pkg_record_t *r = t->buckets[h]; r; r = r->bucket_next) {
        if (name_eq(r->name, r->name_len, name, len)) return r;
    }
    return NULL;
}

static pkg_record_t *lookup_source(pkg_table_t *t, const char *name, size_t len)
{
    for (pkg_record_t *r = t->sources[hash_name(name, len)]; r; r = r->source_next) {
        if (name_eq(r->source, r->source_len, name, len)) return r;
    }
    return NULL;
}

typedef enum {
    PKG_ANY, PKG_EQ, PKG_NE, PKG_LT, PKG_LE, PKG_GT, PKG_GE
} pkg_relation_t;

typedef struct {
    pkg_relation_t relation;
    const char *version;
    size_t version_len;
} pkg_constraint_t;

static int version_digit(int c)
{
    return c >= '0' && c <= '9';
}

static int version_order(int c)
{
    if (c == '~') return -1;
    if (!c || version_digit(c)) return 0;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return c;
    return c + 256;
}

static int version_part_compare(const char *a, size_t alen, const char *b, size_t blen)
{
    const char *ae = a + alen, *be = b + blen;
    while (a < ae || b < be) {
        while ((a < ae && !version_digit(*a)) || (b < be && !version_digit(*b))) {
            int ac = version_order(a < ae ? (unsigned char)*a : 0);
            int bc = version_order(b < be ? (unsigned char)*b : 0);
            if (ac != bc) return ac < bc ? -1 : 1;
            if (a < ae && !version_digit(*a)) a++;
            if (b < be && !version_digit(*b)) b++;
        }
        while (a < ae && *a == '0') a++;
        while (b < be && *b == '0') b++;
        int diff = 0;
        while (a < ae && b < be && version_digit(*a) && version_digit(*b)) {
            if (!diff && *a != *b) diff = *a < *b ? -1 : 1;
            a++; b++;
        }
        if (a < ae && version_digit(*a)) return 1;
        if (b < be && version_digit(*b)) return -1;
        if (diff) return diff;
    }
    return 0;
}

static int package_version_compare(const char *a, size_t alen, const char *b, size_t blen)
{
    const char *ac = memchr(a, ':', alen), *bc = memchr(b, ':', blen);
    int result = version_part_compare(ac ? a : "0", ac ? (size_t)(ac - a) : 1,
                                      bc ? b : "0", bc ? (size_t)(bc - b) : 1);
    if (result) return result;
    if (ac) { alen -= (size_t)(ac + 1 - a); a = ac + 1; }
    if (bc) { blen -= (size_t)(bc + 1 - b); b = bc + 1; }
    const char *ar = NULL, *br = NULL;
    for (size_t i = 0; i < alen; i++) if (a[i] == '-') ar = a + i;
    for (size_t i = 0; i < blen; i++) if (b[i] == '-') br = b + i;
    result = version_part_compare(a, ar ? (size_t)(ar - a) : alen,
                                  b, br ? (size_t)(br - b) : blen);
    if (result) return result;
    return version_part_compare(ar ? ar + 1 : "0", ar ? alen - (size_t)(ar + 1 - a) : 1,
                                br ? br + 1 : "0", br ? blen - (size_t)(br + 1 - b) : 1);
}

static int package_satisfies(const pkg_record_t *r, const pkg_constraint_t *constraint)
{
    if (!constraint || constraint->relation == PKG_ANY) return 1;
    if (!r->version || !r->version_len) return 0;
    int cmp = package_version_compare(r->version, r->version_len,
                                      constraint->version, constraint->version_len);
    switch (constraint->relation) {
    case PKG_EQ: return cmp == 0;
    case PKG_NE: return cmp != 0;
    case PKG_LT: return cmp < 0;
    case PKG_LE: return cmp <= 0;
    case PKG_GT: return cmp > 0;
    case PKG_GE: return cmp >= 0;
    default: return 0;
    }
}

static int parse_package_constraint(const char *s, size_t len, pkg_constraint_t *constraint)
{
    memset(constraint, 0, sizeof(*constraint));
    const char *open = memchr(s, '(', len);
    if (!open) return 0;
    const char *end = memchr(open + 1, ')', (size_t)(s + len - open - 1));
    if (!end) return -1;
    const char *p = open + 1;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p == end) return -1;
    if (*p == '=') { constraint->relation = PKG_EQ; p++; }
    else if (end - p >= 2 && p[0] == '<' && p[1] == '<') { constraint->relation = PKG_LT; p += 2; }
    else if (end - p >= 2 && p[0] == '<' && p[1] == '=') { constraint->relation = PKG_LE; p += 2; }
    else if (end - p >= 2 && p[0] == '>' && p[1] == '>') { constraint->relation = PKG_GT; p += 2; }
    else if (end - p >= 2 && p[0] == '>' && p[1] == '=') { constraint->relation = PKG_GE; p += 2; }
    else return -1;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t')) end--;
    if (p == end) return -1;
    constraint->version = p;
    constraint->version_len = (size_t)(end - p);
    return 0;
}

static int same_source_version(const pkg_record_t *a, const pkg_record_t *b)
{
    return name_eq(a->source, a->source_len, b->source, b->source_len) &&
           a->source_version_len == b->source_version_len &&
           memcmp(a->source_version, b->source_version, a->source_version_len) == 0;
}

static int mark_live_package(pkg_table_t *t, pkg_table_t *installed, pkg_record_t *r)
{
    if (r->in_closure) return 0;
    r->in_closure = 1;
    int added = 1;
    for (pkg_record_t *member = installed->sources[hash_name(r->source, r->source_len)];
         member; member = member->source_next) {
        if (!name_eq(member->source, member->source_len, r->source, r->source_len) ||
            same_source_version(member, r)) continue;
        for (pkg_record_t *candidate = t->buckets[hash_name(member->name, member->name_len)];
             candidate; candidate = candidate->bucket_next) {
            if (!name_eq(candidate->name, candidate->name_len, member->name, member->name_len) ||
                !same_source_version(candidate, r) || candidate->in_closure ||
                package_version_compare(candidate->version, candidate->version_len,
                                        member->version, member->version_len) <= 0) continue;
            candidate->in_closure = 1;
            added++;
        }
    }
    return added;
}

static int mark_packages(pkg_table_t *t, pkg_table_t *installed, pkg_table_t *iso,
                         const char *name, size_t len, const pkg_constraint_t *constraint)
{
    pkg_record_t *present = lookup_pkg(installed, name, len);
    if (present && package_satisfies(present, constraint)) return 0;
    pkg_record_t *local = NULL;
    for (pkg_record_t *r = iso->buckets[hash_name(name, len)]; r; r = r->bucket_next) {
        if (!name_eq(r->name, r->name_len, name, len) || !package_satisfies(r, constraint) ||
            (present && package_version_compare(r->version, r->version_len,
                                                present->version, present->version_len) < 0)) continue;
        if (!local || package_version_compare(r->version, r->version_len,
                                              local->version, local->version_len) > 0) local = r;
    }
    if (local) {
        if (local->in_closure) return 0;
        local->in_closure = 1;
        return 1;
    }
    pkg_record_t *best = NULL, *preferred = NULL;
    for (pkg_record_t *r = t->buckets[hash_name(name, len)]; r; r = r->bucket_next) {
        if (!name_eq(r->name, r->name_len, name, len) || !package_satisfies(r, constraint) ||
            (present && package_version_compare(r->version, r->version_len,
                                                present->version, present->version_len) < 0)) continue;
        pkg_record_t *pin = lookup_source(installed, r->source, r->source_len);
        if (!pin) pin = lookup_source(iso, r->source, r->source_len);
        if (pin && same_source_version(pin, r) &&
            (!preferred || package_version_compare(r->version, r->version_len,
                                                   preferred->version, preferred->version_len) > 0)) preferred = r;
        if (!best || package_version_compare(r->version, r->version_len,
                                             best->version, best->version_len) > 0) best = r;
    }
    if (preferred || best) return mark_live_package(t, installed, preferred ? preferred : best);
    if (present || lookup_pkg(iso, name, len) || lookup_pkg(t, name, len)) return -1;
    return 0;
}

static void index_package(pkg_table_t *t, pkg_record_t *r)
{
    if (!r->version || !r->version_len) return;
    if (r->status && (r->status_len < 13 ||
        memcmp(r->status + r->status_len - 13, " ok installed", 13) != 0)) return;
    r->source_version = r->version;
    r->source_version_len = r->version_len;
    if (!r->source) {
        r->source = r->name;
        r->source_len = r->name_len;
    } else {
        const char *end = r->source + r->source_len;
        const char *p = r->source;
        while (p < end && *p != ' ' && *p != '(') p++;
        r->source_len = (size_t)(p - r->source);
        while (p < end && *p != '(') p++;
        if (p < end) {
            r->source_version = ++p;
            while (p < end && *p != ')') p++;
            r->source_version_len = (size_t)(p - r->source_version);
        }
    }
    if (!r->source_len || !r->source_version_len) return;
    size_t h = hash_name(r->name, r->name_len);
    for (pkg_record_t *p = t->buckets[h]; p; p = p->bucket_next) {
        if (r->filename && p->filename && r->sha256_hex && p->sha256_hex &&
            r->filename_len == p->filename_len && r->sha256_len == p->sha256_len &&
            memcmp(r->filename, p->filename, r->filename_len) == 0 &&
            memcmp(r->sha256_hex, p->sha256_hex, r->sha256_len) == 0)
            return;
    }
    r->bucket_next = t->buckets[h];
    t->buckets[h] = r;
    h = hash_name(r->source, r->source_len);
    r->source_next = t->sources[h];
    t->sources[h] = r;
}

/* For a "Key: value" line, return (key, val) views or NULL if not a
 * "Key:" line. Continuation lines (leading whitespace) are not
 * handled here — the parser skips them.  */
static int parse_field(const char *line, size_t line_len,
                       const char **key, size_t *klen,
                       const char **val, size_t *vlen)
{
    /* skip leading whitespace? No — top-level fields don't have it. */
    if (line_len == 0 || line[0] == ' ' || line[0] == '\t') return -1;
    const char *colon = memchr(line, ':', line_len);
    if (!colon) return -1;
    *key = line; *klen = (size_t)(colon - line);
    const char *v = colon + 1;
    while (v < line + line_len && (*v == ' ' || *v == '\t')) v++;
    *val = v;
    *vlen = (size_t)(line + line_len - v);
    /* strip trailing whitespace */
    while (*vlen > 0 && ((*val)[*vlen - 1] == ' ' || (*val)[*vlen - 1] == '\t')) (*vlen)--;
    return 0;
}

/* Parse the entire Packages text. Mutates the buffer (replaces some
 * separators with 0s — no, actually it doesn't; we keep stanzas
 * intact). Returns 0 on success. */
static int parse_packages(pkg_table_t *t)
{
    /* Count stanzas first. */
    const char *p = t->buf, *end = t->buf + t->buf_len;
    size_t count = 0;
    const char *line = p;
    int saw_pkg_line = 0;
    for (const char *q = p; q <= end; q++) {
        if (q == end || *q == '\n') {
            size_t llen = (size_t)(q - line);
            /* trim trailing \r */
            if (llen > 0 && line[llen - 1] == '\r') llen--;
            if (llen == 0) {
                if (saw_pkg_line) count++;
                saw_pkg_line = 0;
            } else if (llen > 8 && memcmp(line, "Package:", 8) == 0) {
                saw_pkg_line = 1;
            }
            line = q + 1;
        }
    }
    if (saw_pkg_line) count++;  /* trailing stanza without blank */

    t->n_records = count;
    t->records = (pkg_record_t *)calloc(count, sizeof(pkg_record_t));
    if (!t->records) return -1;

    /* Second pass: actually parse. */
    size_t ri = 0;
    pkg_record_t *cur = NULL;
    const char *stanza_start = p;
    line = p;
    for (const char *q = p; q <= end; q++) {
        if (q == end || *q == '\n') {
            size_t llen = (size_t)(q - line);
            if (llen > 0 && line[llen - 1] == '\r') llen--;
            if (llen == 0) {
                /* End of stanza. */
                if (cur && cur->name) {
                    cur->stanza_start = stanza_start;
                    cur->stanza_len = (size_t)(line - stanza_start);
                    /* trim trailing \n from stanza_len: the blank line
                     * we just hit is OUTSIDE the stanza. */
                    while (cur->stanza_len > 0 &&
                           (cur->stanza_start[cur->stanza_len - 1] == '\n' ||
                            cur->stanza_start[cur->stanza_len - 1] == '\r'))
                        cur->stanza_len--;
                    index_package(t, cur);
                    ri++;
                }
                cur = NULL;
                stanza_start = q + 1;
            } else if (line[0] != ' ' && line[0] != '\t') {
                /* New field line. */
                const char *k, *v; size_t kl, vl;
                if (parse_field(line, llen, &k, &kl, &v, &vl) == 0) {
                    if (!cur && ri < t->n_records) cur = &t->records[ri];
                    if (cur) {
                        if (kl == 7 && memcmp(k, "Package", 7) == 0) {
                            cur->name = v; cur->name_len = vl;
                        } else if (kl == 7 && memcmp(k, "Version", 7) == 0) {
                            cur->version = v; cur->version_len = vl;
                        } else if (kl == 6 && memcmp(k, "Source", 6) == 0) {
                            cur->source = v; cur->source_len = vl;
                        } else if (kl == 6 && memcmp(k, "Status", 6) == 0) {
                            cur->status = v; cur->status_len = vl;
                        } else if (kl == 8 && memcmp(k, "Filename", 8) == 0) {
                            cur->filename = v; cur->filename_len = vl;
                        } else if (kl == 6 && memcmp(k, "SHA256", 6) == 0) {
                            cur->sha256_hex = v; cur->sha256_len = vl;
                        } else if (kl == 7 && memcmp(k, "Depends", 7) == 0) {
                            cur->depends = v; cur->depends_len = vl;
                        } else if (kl == 11 && memcmp(k, "Pre-Depends", 11) == 0) {
                            cur->predepends = v; cur->predepends_len = vl;
                        } else if (kl == 6 && memcmp(k, "Breaks", 6) == 0) {
                            cur->breaks = v; cur->breaks_len = vl;
                        } else if (kl == 9 && memcmp(k, "Conflicts", 9) == 0) {
                            cur->conflicts = v; cur->conflicts_len = vl;
                        }
                    }
                }
            }
            /* continuation lines (start with space/tab): ignored */
            line = q + 1;
        }
    }
    /* trailing stanza without blank */
    if (cur && cur->name && !cur->stanza_start) {
        cur->stanza_start = stanza_start;
        cur->stanza_len = (size_t)(end - stanza_start);
        index_package(t, cur);
    }
    return 0;
}

/* BFS one pass: for each pkg already in_closure, walk Depends + Pre-Depends.
 * Returns count of NEW pkgs added in this pass. */
static int bfs_add_deps(pkg_table_t *t, pkg_table_t *installed, pkg_table_t *iso,
                        pkg_record_t *r, int *added_count)
{
    const char *fields[] = { r->depends, r->predepends, r->breaks, r->conflicts };
    size_t lens[] = { r->depends_len, r->predepends_len, r->breaks_len, r->conflicts_len };
    for (size_t fi = 0; fi < sizeof(fields) / sizeof(fields[0]); fi++) {
        const char *p = fields[fi];
        size_t n = lens[fi];
        if (!p || n == 0) continue;
        const char *q = p;
        size_t i = 0;
        int available = 0;
        while (i <= n) {
            if (i == n || p[i] == ',' || p[i] == '|') {
                size_t alen = (size_t)(p + i - q);
                /* Trim trailing/leading WS. */
                while (alen > 0 && (q[0] == ' ' || q[0] == '\t')) { q++; alen--; }
                while (alen > 0 && (q[alen - 1] == ' ' || q[alen - 1] == '\t' ||
                                    q[alen - 1] == '\n')) alen--;
                const char *paren = q;
                while (paren < q + alen && *paren != ' ' && *paren != '\t' &&
                       *paren != '(' && *paren != ':') paren++;
                size_t name_len = (size_t)(paren - q);
                if (paren < q + alen && *paren == ':') {
                    const char *arch = paren + 1, *end = arch;
                    while (end < q + alen && *end != ' ' && *end != '\t' && *end != '(') end++;
                    size_t arch_len = (size_t)(end - arch);
                    if (!name_eq(arch, arch_len, "any", 3) &&
                        !name_eq(arch, arch_len, "native", 6) &&
                        !name_eq(arch, arch_len, IP_DEB_ARCH_A, strlen(IP_DEB_ARCH_A)))
                        name_len = 0;
                }
                if (name_len > 0) {
                    pkg_constraint_t constraint;
                    if (parse_package_constraint(q, alen, &constraint) != 0) {
                        LOG_E("prefetch: invalid dependency '%.*s' for '%.*s'",
                                (int)alen, q, (int)r->name_len, r->name);
                        return -1;
                    }
                    if (fi < 2) {
                        int added = mark_packages(t, installed, iso, q, name_len, &constraint);
                        if (added >= 0) {
                            available = 1;
                            *added_count += added;
                        }
                    } else {
                        pkg_record_t *present = lookup_pkg(installed, q, name_len);
                        if (present && constraint.relation != PKG_ANY && package_satisfies(present, &constraint)) {
                            switch (constraint.relation) {
                            case PKG_EQ: constraint.relation = PKG_NE; break;
                            case PKG_LT: constraint.relation = PKG_GE; break;
                            case PKG_LE: constraint.relation = PKG_GT; break;
                            case PKG_GT: constraint.relation = PKG_LE; break;
                            case PKG_GE: constraint.relation = PKG_LT; break;
                            default: break;
                            }
                            int added = mark_packages(t, installed, iso, q, name_len, &constraint);
                            if (added >= 0) *added_count += added;
                        }
                        available = 1;
                    }
                } else {
                    available = 1;
                }
                if (i == n || p[i] == ',') {
                    if (!available) {
                        LOG_E("prefetch: no ISO-compatible dependency '%.*s' for '%.*s'",
                                (int)name_len, q, (int)r->name_len, r->name);
                        return -1;
                    }
                    available = 0;
                }
                q = p + i + 1;
            }
            i++;
        }
    }
    return 0;
}

/* ====================================================================
 * Synthetic Packages writer: copies closure stanzas verbatim but
 * rewrites Filename: to point at the local basename.
 * ==================================================================== */

static int write_synth_packages(pkg_table_t *t, const sqfs_path_char *out_path)
{
    FILE *out = prefetch_open(out_path, "wb");
    if (!out) return -1;
    for (size_t i = 0; i < t->n_records && !ferror(out); i++) {
        pkg_record_t *r = &t->records[i];
        if (!r->in_closure || !r->stanza_start || !r->filename) continue;
        const char *start = r->stanza_start, *end = start + r->stanza_len;
        for (const char *line = start; line < end; ) {
            const char *next = memchr(line, '\n', (size_t)(end - line));
            size_t length = (size_t)((next ? next : end) - line);
            if (length > 9 && memcmp(line, "Filename:", 9) == 0) {
                const char *name = r->filename + r->filename_len;
                while (name > r->filename && name[-1] != '/' && name[-1] != '\\') name--;
                fprintf(out, "Filename: ./%.*s\n", (int)(r->filename + r->filename_len - name), name);
            } else if (length > 0) {
                fwrite(line, 1, length, out);
                fputc('\n', out);
            }
            line = next ? next + 1 : end;
        }
        fputc('\n', out);
    }
    int failed = ferror(out);
    return fclose(out) == 0 && !failed ? 0 : -1;
}

static int write_closure_json(pkg_table_t *t, const sqfs_path_char *out_path,
                              const char *codename, const char *kernel)
{
    FILE *out = prefetch_open(out_path, "wb");
    if (!out) return -1;
    fprintf(out, "{\n  \"codename\": \"%s\",\n  \"kernel_version\": \"%s\",\n  \"closure\": [\n",
            codename, kernel);
    int first = 1;
    for (size_t i = 0; i < t->n_records && !ferror(out); i++) {
        pkg_record_t *r = &t->records[i];
        if (!r->in_closure) continue;
        fprintf(out, "%s    {\"name\": \"%.*s\"}", first ? "" : ",\n", (int)r->name_len, r->name);
        first = 0;
    }
    fputs("\n  ]\n}\n", out);
    int failed = ferror(out);
    return fclose(out) == 0 && !failed ? 0 : -1;
}

static int append_package_file(pkg_table_t *t, const sqfs_path_char *path)
{
    FILE *file = prefetch_open(path, "rb");
    if (!file) return -1;
    long length = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (length < 0 || length > 256L * 1024 * 1024 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return -1;
    }
    char *buf = realloc(t->buf, t->buf_len + (size_t)length + 3);
    if (!buf) { fclose(file); return -1; }
    t->buf = buf;
    size_t read = fread(buf + t->buf_len, 1, (size_t)length, file);
    fclose(file);
    if (read != (size_t)length) return -1;
    t->buf_len += read;
    t->buf[t->buf_len++] = '\n';
    t->buf[t->buf_len++] = '\n';
    t->buf[t->buf_len] = 0;
    return 0;
}

typedef struct {
    sqfs_ctx_t *sq;
    pkg_table_t *packages;
} installed_packages_t;

static int read_installed_packages(const sqfs_entry_t *entry, void *user)
{
    if (strcmp(entry->path, "/var/lib/dpkg/status") != 0) return 0;
    installed_packages_t *ctx = (installed_packages_t *)user;
    void *data = NULL;
    size_t size = 0;
    if (sqfs_read_file(ctx->sq, entry, &data, &size) == 0) {
        ctx->packages->buf = (char *)data;
        ctx->packages->buf_len = size;
    }
    return 1;
}

enum { PREFETCH_SOURCE_VERSION_MISSING = 1 };

static int prefetch_from_mirror(const char *codename, const char *kernel_ver,
                                const sqfs_path_char *out_dir, const sqfs_path_char *mirror,
                                const sqfs_path_char *iso_root, const ubuntu_media_t *media,
                                int virtio, ubuntu_prefetch_download_t download, ubuntu_prefetch_hash_t hash)
{
    LOG_I("prefetch: codename=%s kver=%s", codename, kernel_ver);

    int rc = -1;
    pkg_table_t T = { 0 }, installed = { 0 }, iso = { 0 };
    sqfs_path_char pkgs_xz[PREFETCH_PATH_MAX], pkgs[PREFETCH_PATH_MAX], path[PREFETCH_PATH_MAX];
    int a = prefetch_format(pkgs_xz, PREFETCH_PATH_MAX, PREFETCH_LOCAL_PATH, out_dir, "Packages.xz");
    int b = prefetch_format(pkgs, PREFETCH_PATH_MAX, PREFETCH_LOCAL_PATH, out_dir, "Packages");
    if (a < 0 || b < 0 || a >= PREFETCH_PATH_MAX || b >= PREFETCH_PATH_MAX) return -1;
    if (media) {
        void *data = NULL;
        if (sqfs_read_file(media->rootfs, &media->package_status,
                           &data, &installed.buf_len) != 0) goto cleanup;
        installed.buf = data;
    } else {
        if (prefetch_format(path, PREFETCH_PATH_MAX, PREFETCH_LOCAL_PATH, iso_root,
                            "casper/minimal.squashfs") < 0) goto cleanup;
        sqfs_ctx_t *sq = sqfs_open(path);
        if (!sq) goto cleanup;
        installed_packages_t ctx = { sq, &installed };
        sqfs_walk(sq, read_installed_packages, &ctx);
        sqfs_close(sq);
    }
    if (!installed.buf || parse_packages(&installed) != 0) goto cleanup;

    char index_path[128];
    snprintf(index_path, sizeof(index_path), "dists/%s/main/binary-" IP_DEB_ARCH_A "/Packages", codename);
    a = prefetch_format(path, PREFETCH_PATH_MAX, PREFETCH_LOCAL_PATH, iso_root, index_path);
    if (a < 0 || a >= PREFETCH_PATH_MAX || append_package_file(&iso, path) != 0 ||
        parse_packages(&iso) != 0) goto cleanup;

    const char *pockets[] = { "", "-updates", "-security" };
    const char *components[] = { "main", "universe" };
    sqfs_path_char url[PREFETCH_PATH_MAX];
    for (size_t i = 0; i < sizeof(pockets) / sizeof(pockets[0]); i++) {
        for (size_t j = 0; j < sizeof(components) / sizeof(components[0]); j++) {
            snprintf(index_path, sizeof(index_path), "dists/%s%s/%s/binary-" IP_DEB_ARCH_A "/Packages.xz",
                     codename, pockets[i], components[j]);
            a = prefetch_format(url, PREFETCH_PATH_MAX,
                                PREFETCH_TEXT(PREFETCH_PATH_FRAGMENT "/" PREFETCH_TOKEN_FRAGMENT),
                                mirror, index_path);
            if (a < 0 || a >= PREFETCH_PATH_MAX || download(url, pkgs_xz) != 0) {
                LOG_E("prefetch: download Packages.xz failed");
                goto cleanup;
            }
            if (xz_decompress_file_to_file(pkgs_xz, pkgs) != 0) {
                LOG_E("prefetch: xz decompress failed");
                goto cleanup;
            }
            if (append_package_file(&T, pkgs) != 0) {
                LOG_E("prefetch: read Packages failed");
                goto cleanup;
            }
            prefetch_unlink(pkgs);
        }
    }
    if (parse_packages(&T) != 0) { LOG_E("prefetch: parse failed"); goto cleanup; }
    LOG_I("prefetch: parsed %zu package records", T.n_records);

    const char *seeds[] = {
#define BUILD_PACKAGE(name) name,
        UBUNTU_AGENT_BUILD_PACKAGES(BUILD_PACKAGE)
#undef BUILD_PACKAGE
        "openssh-server"
    };
    int closure_count = 0;
    for (size_t i = 0; i < sizeof(seeds) / sizeof(seeds[0]); i++) {
        size_t len = strlen(seeds[i]);
        int added = mark_packages(&T, &installed, &iso, seeds[i], len, NULL);
        if (added < 0 || (virtio && !lookup_pkg(&installed, seeds[i], len) &&
                         !lookup_pkg(&iso, seeds[i], len) && !lookup_pkg(&T, seeds[i], len))) {
            LOG_E("prefetch: no ISO-compatible package for '%s'", seeds[i]);
            rc = PREFETCH_SOURCE_VERSION_MISSING;
            goto cleanup;
        }
        if (added == 0 && !lookup_pkg(&installed, seeds[i], len) &&
            !lookup_pkg(&iso, seeds[i], len) && !lookup_pkg(&T, seeds[i], len))
            LOG_W("prefetch: seed '%s' not in archive", seeds[i]);
        closure_count += added;
    }
    if (virtio != UBUNTU_BOOT_VIRTIO) {
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "linux-headers-%s", kernel_ver);
        const char *module_seeds[] = { "dkms", "zstd", hdr };
        for (size_t i = 0; i < sizeof(module_seeds) / sizeof(module_seeds[0]); i++) {
            const char *name = module_seeds[i];
            int added = mark_packages(&T, &installed, &iso, name, strlen(name), NULL);
            if (added < 0) {
                rc = PREFETCH_SOURCE_VERSION_MISSING;
                goto cleanup;
            }
            closure_count += added;
        }
    }

    if (virtio == UBUNTU_BOOT_QEMU) {
        const char *name = "libllvm21";
        size_t len = strlen(name);
        int added = mark_packages(&T, &installed, &iso, name, len, NULL);
        if (added < 0 || (!lookup_pkg(&installed, name, len) &&
                         !lookup_pkg(&iso, name, len) && !lookup_pkg(&T, name, len))) {
            rc = PREFETCH_SOURCE_VERSION_MISSING;
            goto cleanup;
        }
        closure_count += added;
    }

    /* ---- 5. BFS until stable ---- */
    int total_added = closure_count;
    for (;;) {
        int added = 0;
        for (size_t i = 0; i < iso.n_records; i++) {
            pkg_record_t *r = &iso.records[i];
            if (r->in_closure && bfs_add_deps(&T, &installed, &iso, r, &added) != 0) {
                rc = PREFETCH_SOURCE_VERSION_MISSING;
                goto cleanup;
            }
        }
        for (size_t i = 0; i < T.n_records; i++) {
            pkg_record_t *r = &T.records[i];
            if (!r->in_closure) continue;
            if (bfs_add_deps(&T, &installed, &iso, r, &added) != 0) {
                rc = PREFETCH_SOURCE_VERSION_MISSING;
                goto cleanup;
            }
        }
        if (added == 0) break;
        total_added += added;
    }
    LOG_I("prefetch: closure = %d packages", total_added);

    /* ---- 6. Download each .deb in closure, SHA256 verify ---- */
    int downloaded = 0;
    for (size_t i = 0; i < T.n_records; i++) {
        pkg_record_t *r = &T.records[i];
        if (!r->in_closure) continue;
        if (!r->filename) {
            LOG_W("prefetch: %.*s has no Filename", (int)r->name_len, r->name);
            if (virtio) goto cleanup;
            continue;
        }

        /* Compose URL + local path. */
        char fn_utf8[1024], sha_utf8[128];
        if (r->filename_len >= sizeof(fn_utf8)) {
            LOG_E("prefetch: Filename too long (%zu) for %.*s",
                    r->filename_len, (int)r->name_len, r->name);
            goto cleanup;
        }
        memcpy(fn_utf8, r->filename, r->filename_len);  fn_utf8[r->filename_len] = 0;
        if (r->sha256_hex && r->sha256_len < sizeof(sha_utf8)) {
            memcpy(sha_utf8, r->sha256_hex, r->sha256_len); sha_utf8[r->sha256_len] = 0;
        } else { sha_utf8[0] = 0; }

        const char *basename = strrchr(fn_utf8, '/');
        basename = basename ? basename + 1 : fn_utf8;

        sqfs_path_char dst[PREFETCH_PATH_MAX];
        a = prefetch_format(url, PREFETCH_PATH_MAX,
                            PREFETCH_TEXT(PREFETCH_PATH_FRAGMENT "/" PREFETCH_TOKEN_FRAGMENT),
                            mirror, fn_utf8);
        b = prefetch_format(dst, PREFETCH_PATH_MAX, PREFETCH_LOCAL_PATH, out_dir, basename);
        if (a < 0 || b < 0 || a >= PREFETCH_PATH_MAX || b >= PREFETCH_PATH_MAX ||
            download(url, dst) != 0) {
            LOG_E("prefetch: download %s failed", basename);
            goto cleanup;
        }
        if (sha_utf8[0] || virtio) {
            char actual[65];
            if (hash(dst, actual) != 0 || prefetch_casecmp(actual, sha_utf8) != 0) {
                LOG_E("prefetch: SHA256 check failed for %s", basename);
                goto cleanup;
            }
        }
        downloaded++;
    }
    LOG_I("prefetch: downloaded %d .debs", downloaded);

    a = prefetch_format(path, PREFETCH_PATH_MAX, PREFETCH_LOCAL_PATH, out_dir, ".closure.json");
    if (a < 0 || a >= PREFETCH_PATH_MAX || write_synth_packages(&T, pkgs) != 0 ||
        write_closure_json(&T, path, codename, kernel_ver) != 0) {
        LOG_E("prefetch: write synthetic Packages or closure failed");
        goto cleanup;
    }
    rc = 0;

cleanup:
    prefetch_unlink(pkgs_xz);
    if (rc != 0) prefetch_unlink(pkgs);
    free(T.buf);
    free(T.records);
    free(installed.buf);
    free(installed.records);
    free(iso.buf);
    free(iso.records);
    return rc;
}

static int read_iso_build_date(const sqfs_path_char *iso_root, char date[9])
{
    sqfs_path_char path[PREFETCH_PATH_MAX];
    int length = prefetch_format(path, PREFETCH_PATH_MAX, PREFETCH_LOCAL_PATH, iso_root, ".disk/info");
    if (length < 0 || length >= PREFETCH_PATH_MAX) return 0;
    FILE *file = prefetch_open(path, "rb");
    if (!file) return 0;
    char line[256];
    int read = fgets(line, sizeof(line), file) != NULL;
    fclose(file);
    if (!read) return 0;
    const char *version = strrchr(line, '(');
    if (!version || strspn(++version, "0123456789") != 8 || version[8] != ')') return 0;
    memcpy(date, version, 8);
    date[8] = 0;
    return 1;
}

int ubuntu_prefetch_build_deps(const char *codename, const char *kernel_ver,
                                const sqfs_path_char *out_dir, const sqfs_path_char *mirror,
                                const sqfs_path_char *iso_root, const ubuntu_media_t *media,
                                int virtio, ubuntu_prefetch_download_t download, ubuntu_prefetch_hash_t hash)
{
    const sqfs_path_char *source = mirror ? mirror :
        IP_IS_ARM64 ? PREFETCH_TEXT("https://ports.ubuntu.com/ubuntu-ports")
                    : PREFETCH_TEXT("https://archive.ubuntu.com/ubuntu");
    int result = prefetch_from_mirror(codename, kernel_ver, out_dir, source, iso_root, media, virtio, download, hash);
    if (result == 0) return 0;
    char date[9];
    if (result != PREFETCH_SOURCE_VERSION_MISSING || mirror || !read_iso_build_date(iso_root, date))
        return -1;
    sqfs_path_char snapshot[128];
    int length = prefetch_format(snapshot, 128,
        PREFETCH_TEXT("https://snapshot.ubuntu.com/ubuntu/" PREFETCH_TOKEN_FRAGMENT "T235959Z"), date);
    if (length < 0 || length >= 128) return -1;
    LOG_I("prefetch: retrying with the Ubuntu archive snapshot for %s", date);
    return prefetch_from_mirror(codename, kernel_ver, out_dir, snapshot, iso_root, media, virtio, download, hash) == 0
        ? 0 : -1;
}

#ifdef _WIN32
int do_prefetch_build_deps(const wchar_t *codename, const wchar_t *kernel_ver,
                           const wchar_t *out_dir, const wchar_t *mirror,
                           const wchar_t *iso_root, const ubuntu_media_t *media)
{
    char codename_utf8[64], kernel_utf8[128];
    if (!WideCharToMultiByte(CP_UTF8, 0, codename, -1, codename_utf8, sizeof(codename_utf8), NULL, NULL) ||
        !WideCharToMultiByte(CP_UTF8, 0, kernel_ver, -1, kernel_utf8, sizeof(kernel_utf8), NULL, NULL))
        return -1;
    u_rmdir_recursive(out_dir);
    ubuntu_archive_mkdirs(out_dir);
    int result = ubuntu_prefetch_build_deps(codename_utf8, kernel_utf8, out_dir, mirror, iso_root, media,
                                            0, prefetch_http_download, prefetch_sha256_file);
    if (result != 0) log_err(L"Failed to prepare the Ubuntu guest build packages.");
    return result;
}
#endif
