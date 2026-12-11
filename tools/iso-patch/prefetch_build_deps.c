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
#include "iso_patch_log.h"
#include "target_arch.h"
#include "engine/squashfs.h"
#include "engine/xz/xz.h"

#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "winhttp.lib")

/* ====================================================================
 * Small helpers
 * ==================================================================== */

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

static BOOL u_mkdir_p(const wchar_t *path)
{
    wchar_t buf[MAX_PATH];
    wcsncpy_s(buf, MAX_PATH, path, _TRUNCATE);
    /* skip past "X:\" */
    wchar_t *p = buf;
    if (wcslen(buf) >= 3 && buf[1] == L':' && buf[2] == L'\\') p = buf + 3;
    for (; *p; p++) {
        if (*p == L'\\') {
            *p = 0;
            CreateDirectoryW(buf, NULL);
            *p = L'\\';
        }
    }
    CreateDirectoryW(buf, NULL);
    return TRUE;
}

static BOOL u_rmdir_recursive(const wchar_t *path)
{
    wchar_t cmd[1024];
    swprintf_s(cmd, 1024, L"cmd.exe /c rd /s /q \"%s\" 2>nul", path);
    u_run_cmd(cmd);
    return TRUE;
}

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
static int xz_decompress_file_to_file(const wchar_t *src,
                                      const wchar_t *dst)
{
    HANDLE hf = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        log_err(L"xz_decompress: open %s failed: %lu", src, GetLastError());
        return -1;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(hf, &sz) || sz.QuadPart > 64 * 1024 * 1024) {
        log_err(L"xz_decompress: bad/too-large input file (%lld bytes)", sz.QuadPart);
        CloseHandle(hf);
        return -1;
    }
    void *in_buf = malloc((size_t)sz.QuadPart);
    if (!in_buf) { CloseHandle(hf); return -1; }
    DWORD br = 0;
    if (!ReadFile(hf, in_buf, (DWORD)sz.QuadPart, &br, NULL) || br != sz.QuadPart) {
        log_err(L"xz_decompress: ReadFile failed: %lu", GetLastError());
        free(in_buf); CloseHandle(hf); return -1;
    }
    CloseHandle(hf);

    xz_crc32_init();
    xz_crc64_init();
    struct xz_dec *dec = xz_dec_init(XZ_DYNALLOC, 1u << 26);
    if (!dec) {
        log_err(L"xz_decompress: xz_dec_init failed");
        free(in_buf);
        return -1;
    }

    HANDLE hOut = CreateFileW(dst, GENERIC_WRITE, 0, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hOut == INVALID_HANDLE_VALUE) {
        log_err(L"xz_decompress: CreateFileW(%s) failed: %lu", dst, GetLastError());
        xz_dec_end(dec); free(in_buf); return -1;
    }

    enum { OUT_CHUNK = 4 * 1024 * 1024 };
    void *out_buf = malloc(OUT_CHUNK);
    if (!out_buf) { CloseHandle(hOut); xz_dec_end(dec); free(in_buf); return -1; }

    struct xz_buf b;
    b.in       = (uint8_t *)in_buf;
    b.in_pos   = 0;
    b.in_size  = (size_t)sz.QuadPart;
    b.out      = (uint8_t *)out_buf;
    b.out_pos  = 0;
    b.out_size = OUT_CHUNK;

    int rc = -1;
    unsigned long long total_out = 0;
    int done = 0;
    while (!done) {
        enum xz_ret r = xz_dec_run(dec, &b);
        int flush = 0;
        if (r == XZ_STREAM_END) { flush = 1; done = 1; rc = 0; }
        else if (r == XZ_OK)    { flush = (b.out_pos == b.out_size); }
        else {
            log_err(L"xz_decompress: xz_dec_run returned %d (input pos %zu / %zu)",
                    (int)r, b.in_pos, b.in_size);
            break;
        }
        if (flush && b.out_pos > 0) {
            DWORD wr = 0;
            if (!WriteFile(hOut, out_buf, (DWORD)b.out_pos, &wr, NULL) ||
                wr != (DWORD)b.out_pos) {
                log_err(L"xz_decompress: WriteFile failed: %lu", GetLastError());
                rc = -1; break;
            }
            total_out += b.out_pos;
            b.out_pos = 0;
        }
    }
    xz_dec_end(dec);
    free(in_buf);
    free(out_buf);
    CloseHandle(hOut);
    if (rc != 0) { DeleteFileW(dst); return -1; }
    log_msg(L"xz_decompress: %s (%llu bytes) -> %s (%llu bytes)",
            src, (unsigned long long)sz.QuadPart, dst, total_out);
    return 0;
}

/* ====================================================================
 * WinHTTP wrapper: download URL -> file
 * ==================================================================== */

static int parse_url(const wchar_t *url,
                     wchar_t *host_out, size_t host_cap,
                     INTERNET_PORT *port_out,
                     wchar_t *path_out, size_t path_cap)
{
    const wchar_t *p = url;
    if (_wcsnicmp(p, L"https://", 8) != 0) return -1;
    p += 8; *port_out = 443;

    const wchar_t *slash = wcschr(p, L'/');
    size_t host_len = slash ? (size_t)(slash - p) : wcslen(p);
    if (host_len >= host_cap) return -1;
    memcpy(host_out, p, host_len * sizeof(wchar_t));
    host_out[host_len] = 0;

    /* explicit :port? */
    wchar_t *colon = wcschr(host_out, L':');
    if (colon) { *colon = 0; *port_out = (INTERNET_PORT)_wtoi(colon + 1); }

    if (slash) {
        wcsncpy_s(path_out, path_cap, slash, _TRUNCATE);
    } else {
        wcscpy_s(path_out, path_cap, L"/");
    }
    return 0;
}

/* HTTP GET <url> -> file, single attempt. Returns 0 on success,
 * -2 for an HTTP 4xx (not worth retrying), -1 for anything else. */
static int http_download_once(const wchar_t *url, const wchar_t *out_path)
{
    wchar_t host[256], path[2048];
    INTERNET_PORT port = 443;
    if (parse_url(url, host, ARRAYSIZE(host), &port, path, ARRAYSIZE(path)) != 0) {
        log_err(L"prefetch: bad URL: %s", url);
        return -1;
    }

    HINTERNET hSession = WinHttpOpen(L"AppSandbox-iso-patch/1.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { log_err(L"prefetch: WinHttpOpen failed: %lu", GetLastError()); return -1; }

    int rc = -1;
    HINTERNET hConn = WinHttpConnect(hSession, host, port, 0);
    if (!hConn) { log_err(L"prefetch: WinHttpConnect %s:%u failed: %lu", host, port, GetLastError()); goto cleanup_sess; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path, NULL,
                                        WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        WINHTTP_FLAG_SECURE);
    if (!hReq) { log_err(L"prefetch: WinHttpOpenRequest failed: %lu", GetLastError()); goto cleanup_conn; }

    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        log_err(L"prefetch: WinHttpSendRequest %s failed: %lu", url, GetLastError());
        goto cleanup_req;
    }
    if (!WinHttpReceiveResponse(hReq, NULL)) {
        log_err(L"prefetch: WinHttpReceiveResponse failed: %lu", GetLastError());
        goto cleanup_req;
    }

    /* Status code check. */
    DWORD status = 0, statusLen = sizeof(status);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen,
                        WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
        log_err(L"prefetch: HTTP %lu for %s", status, url);
        if (status >= 400 && status < 500) rc = -2;
        goto cleanup_req;
    }

    HANDLE hFile = CreateFileW(out_path, GENERIC_WRITE, 0, NULL,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        log_err(L"prefetch: CreateFileW(%s) failed: %lu", out_path, GetLastError());
        goto cleanup_req;
    }

    BYTE buf[16384];
    DWORD total = 0;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail)) {
            log_err(L"prefetch: WinHttpQueryDataAvailable failed: %lu", GetLastError());
            CloseHandle(hFile); goto cleanup_req;
        }
        if (avail == 0) break;
        DWORD n = avail > sizeof(buf) ? sizeof(buf) : avail;
        DWORD read = 0;
        if (!WinHttpReadData(hReq, buf, n, &read)) {
            log_err(L"prefetch: WinHttpReadData failed: %lu", GetLastError());
            CloseHandle(hFile); goto cleanup_req;
        }
        if (read == 0) break;
        DWORD wrote = 0;
        if (!WriteFile(hFile, buf, read, &wrote, NULL) || wrote != read) {
            log_err(L"prefetch: WriteFile failed: %lu", GetLastError());
            CloseHandle(hFile); goto cleanup_req;
        }
        total += read;
    }
    CloseHandle(hFile);
    rc = 0;

cleanup_req:  WinHttpCloseHandle(hReq);
cleanup_conn: WinHttpCloseHandle(hConn);
cleanup_sess: WinHttpCloseHandle(hSession);
    return rc;
}

/* HTTP GET <url> -> file with retries. Mirrors (notably
 * snapshot.ubuntu.com) return occasional HTTP 5xx and connection
 * resets; a single transient failure used to abort the whole VM build.
 * Retries network errors and 5xx with backoff (2s, 4s, 8s, 16s);
 * gives up immediately on 4xx. Returns 0 on success. */
#define HTTP_MAX_ATTEMPTS 5
static int http_download(const wchar_t *url, const wchar_t *out_path)
{
    DWORD delay_ms = 2000;
    int rc = -1;
    for (int attempt = 1; attempt <= HTTP_MAX_ATTEMPTS; attempt++) {
        rc = http_download_once(url, out_path);
        if (rc == 0 || rc == -2) break;
        if (attempt < HTTP_MAX_ATTEMPTS) {
            log_msg(L"prefetch: retrying in %lus (attempt %d/%d): %s",
                    delay_ms / 1000, attempt + 1, HTTP_MAX_ATTEMPTS, url);
            Sleep(delay_ms);
            delay_ms *= 2;
        }
    }
    if (rc != 0) DeleteFileW(out_path);   /* don't leave a partial file */
    return rc == 0 ? 0 : -1;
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
    for (size_t fi = 0; fi < ARRAYSIZE(fields); fi++) {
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
                        log_err(L"prefetch: invalid dependency '%.*hs' for '%.*hs'",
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
                        log_err(L"prefetch: no ISO-compatible dependency '%.*hs' for '%.*hs'",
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

static int write_synth_packages(pkg_table_t *t,
                                const wchar_t *out_path)
{
    HANDLE h = CreateFileW(out_path, GENERIC_WRITE, 0, NULL,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    for (size_t i = 0; i < t->n_records; i++) {
        pkg_record_t *r = &t->records[i];
        if (!r->in_closure || !r->stanza_start || !r->filename) continue;
        /* Copy stanza, but when we hit "Filename: ..." rewrite to local. */
        const char *p = r->stanza_start, *end = p + r->stanza_len;
        const char *line = p;
        char buf[2048];
        DWORD wr;
        for (const char *q = p; q <= end; q++) {
            if (q == end || *q == '\n') {
                size_t llen = (size_t)(q - line);
                size_t orig_llen = llen;
                if (llen > 0 && line[llen - 1] == '\r') llen--;
                if (llen > 9 && memcmp(line, "Filename:", 9) == 0) {
                    /* Find basename. */
                    const char *fnp = r->filename;
                    const char *bp = fnp + r->filename_len;
                    while (bp > fnp && *(bp - 1) != '/' && *(bp - 1) != '\\') bp--;
                    size_t blen = (size_t)(fnp + r->filename_len - bp);
                    int n = snprintf(buf, sizeof(buf), "Filename: ./%.*s\n",
                                     (int)blen, bp);
                    DWORD wlen = (n < 0) ? 0u :
                                 (n >= (int)sizeof(buf) ? (DWORD)(sizeof(buf) - 1)
                                                        : (DWORD)n);
                    WriteFile(h, buf, wlen, &wr, NULL);
                } else if (orig_llen > 0) {
                    WriteFile(h, line, (DWORD)orig_llen, &wr, NULL);
                    WriteFile(h, "\n", 1, &wr, NULL);
                }
                line = q + 1;
            }
        }
        WriteFile(h, "\n", 1, &wr, NULL);  /* blank line between stanzas */
    }
    CloseHandle(h);
    return 0;
}

static int write_closure_json(pkg_table_t *t,
                              const wchar_t *out_path,
                              const wchar_t *codename,
                              const wchar_t *kver)
{
    HANDLE h = CreateFileW(out_path, GENERIC_WRITE, 0, NULL,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    char buf[2048];
    DWORD wr;
    /* Hand-rolled JSON; trivial content. */
    char codename_utf8[64], kver_utf8[64];
    WideCharToMultiByte(CP_UTF8, 0, codename, -1, codename_utf8, sizeof(codename_utf8), NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, kver, -1, kver_utf8, sizeof(kver_utf8), NULL, NULL);
    int n = snprintf(buf, sizeof(buf),
        "{\n  \"codename\": \"%s\",\n  \"kernel_version\": \"%s\",\n  \"closure\": [\n",
        codename_utf8, kver_utf8);
    DWORD wlen = (n < 0) ? 0u :
                 (n >= (int)sizeof(buf) ? (DWORD)(sizeof(buf) - 1) : (DWORD)n);
    WriteFile(h, buf, wlen, &wr, NULL);
    int first = 1;
    for (size_t i = 0; i < t->n_records; i++) {
        pkg_record_t *r = &t->records[i];
        if (!r->in_closure) continue;
        n = snprintf(buf, sizeof(buf),
            "%s    {\"name\": \"%.*s\"}",
            first ? "" : ",\n",
            (int)r->name_len, r->name);
        wlen = (n < 0) ? 0u :
               (n >= (int)sizeof(buf) ? (DWORD)(sizeof(buf) - 1) : (DWORD)n);
        WriteFile(h, buf, wlen, &wr, NULL);
        first = 0;
    }
    WriteFile(h, "\n  ]\n}\n", 7, &wr, NULL);
    CloseHandle(h);
    return 0;
}

/* ====================================================================
 * Main entry point
 * ==================================================================== */

static int append_package_file(pkg_table_t *t, const wchar_t *path)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > 256 * 1024 * 1024) {
        CloseHandle(h);
        return -1;
    }
    char *buf = (char *)realloc(t->buf, t->buf_len + (size_t)sz.QuadPart + 3);
    if (!buf) { CloseHandle(h); return -1; }
    t->buf = buf;
    DWORD br = 0;
    BOOL ok = ReadFile(h, buf + t->buf_len, (DWORD)sz.QuadPart, &br, NULL);
    CloseHandle(h);
    if (!ok || br != sz.QuadPart) return -1;
    t->buf_len += br;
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

int do_prefetch_build_deps(const wchar_t *codename,
                           const wchar_t *kernel_ver,
                           const wchar_t *out_dir,
                           const wchar_t *mirror_arg,
                           const wchar_t *iso_root)
{
    const wchar_t *mirror = mirror_arg ? mirror_arg
                                       : L"https://archive.ubuntu.com/ubuntu";

    /* Direct write to out_dir — no host cache, per-VM staging. */
    u_rmdir_recursive(out_dir);
    u_mkdir_p(out_dir);
    const wchar_t *staging = out_dir;

    int rc = -1;
    pkg_table_t T = { 0 }, installed = { 0 }, iso = { 0 };
    wchar_t pkgs_xz[MAX_PATH], pkgs[MAX_PATH];
    swprintf_s(pkgs_xz, MAX_PATH, L"%s\\Packages.xz", staging);
    swprintf_s(pkgs,    MAX_PATH, L"%s\\Packages",    staging);

    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\casper\\minimal.squashfs", iso_root);
    sqfs_ctx_t *sq = sqfs_open(path);
    if (!sq) goto cleanup;
    log_msg(L"prefetch: codename=%s kver=%s mirror=%s out=%s",
            codename, kernel_ver, mirror, out_dir);
    installed_packages_t ctx = { sq, &installed };
    sqfs_walk(sq, read_installed_packages, &ctx);
    sqfs_close(sq);
    if (!installed.buf || parse_packages(&installed) != 0) goto cleanup;

    swprintf_s(path, MAX_PATH, L"%s\\dists\\%s\\main\\binary-" IP_DEB_ARCH L"\\Packages",
               iso_root, codename);
    if (append_package_file(&iso, path) != 0 || parse_packages(&iso) != 0) goto cleanup;

    const wchar_t *pockets[] = { L"", L"-updates", L"-security" };
    const wchar_t *components[] = { L"main"
        , L"universe"
    };
    wchar_t url[1024];
    for (size_t i = 0; i < ARRAYSIZE(pockets); i++) {
        for (size_t j = 0; j < ARRAYSIZE(components); j++) {
            swprintf_s(url, 1024, L"%s/dists/%s%s/%s/binary-" IP_DEB_ARCH L"/Packages.xz",
                       mirror, codename, pockets[i], components[j]);
            log_msg(L"prefetch: GET %s", url);
            if (http_download(url, pkgs_xz) != 0) {
                log_err(L"prefetch: download Packages.xz failed");
                goto cleanup;
            }
            if (xz_decompress_file_to_file(pkgs_xz, pkgs) != 0) {
                log_err(L"prefetch: xz decompress failed");
                goto cleanup;
            }
            if (append_package_file(&T, pkgs) != 0) {
                log_err(L"prefetch: read Packages failed");
                goto cleanup;
            }
            DeleteFileW(pkgs);
        }
    }
    if (parse_packages(&T) != 0) { log_err(L"prefetch: parse failed"); goto cleanup; }
    log_msg(L"prefetch: parsed %zu package records", T.n_records);

    /* ---- 4. Mark seeds in_closure ---- */
    const char *seeds[] = {
        "libasound2-dev", "libxcb1-dev", "libxcb-xfixes0-dev",
        "libdrm-dev", "libsystemd-dev", "pkg-config",
        "build-essential", "dkms", "zstd",
        "directx-headers-dev",
        "openssh-server"  /* for ssh_enabled VMs; firstboot installs conditionally */
    };
    int closure_count = 0;
    for (size_t i = 0; i < sizeof(seeds) / sizeof(seeds[0]); i++) {
        int added = mark_packages(&T, &installed, &iso, seeds[i], strlen(seeds[i]), NULL);
        if (added < 0) {
            log_err(L"prefetch: no ISO-compatible package for '%hs'", seeds[i]);
            goto cleanup;
        }
        if (added == 0 && !lookup_pkg(&installed, seeds[i], strlen(seeds[i])) &&
            !lookup_pkg(&iso, seeds[i], strlen(seeds[i])) &&
            !lookup_pkg(&T, seeds[i], strlen(seeds[i]))) {
            log_msg(L"prefetch: WARN seed '%hs' not in archive", seeds[i]);
            continue;
        }
        closure_count += added;
    }
    /* Also linux-headers-<kver>. */
    {
        char hdr[128];
        char kver_utf8[64];
        WideCharToMultiByte(CP_UTF8, 0, kernel_ver, -1, kver_utf8, sizeof(kver_utf8), NULL, NULL);
        snprintf(hdr, sizeof(hdr), "linux-headers-%s", kver_utf8);
        int added = mark_packages(&T, &installed, &iso, hdr, strlen(hdr), NULL);
        if (added < 0) goto cleanup;
        closure_count += added;
    }

    /* ---- 5. BFS until stable ---- */
    int total_added = closure_count;
    for (;;) {
        int added = 0;
        for (size_t i = 0; i < iso.n_records; i++) {
            pkg_record_t *r = &iso.records[i];
            if (r->in_closure && bfs_add_deps(&T, &installed, &iso, r, &added) != 0)
                goto cleanup;
        }
        for (size_t i = 0; i < T.n_records; i++) {
            pkg_record_t *r = &T.records[i];
            if (!r->in_closure) continue;
            if (bfs_add_deps(&T, &installed, &iso, r, &added) != 0) goto cleanup;
        }
        if (added == 0) break;
        total_added += added;
    }
    log_msg(L"prefetch: closure = %d packages", total_added);

    /* ---- 6. Download each .deb in closure, SHA256 verify ---- */
    int downloaded = 0;
    for (size_t i = 0; i < T.n_records; i++) {
        pkg_record_t *r = &T.records[i];
        if (!r->in_closure) continue;
        if (!r->filename) { log_msg(L"prefetch: WARN %.*hs has no Filename", (int)r->name_len, r->name); continue; }

        /* Compose URL + local path. */
        char fn_utf8[1024], sha_utf8[128];
        if (r->filename_len >= sizeof(fn_utf8)) {
            log_err(L"prefetch: Filename too long (%zu) for %.*hs",
                    r->filename_len, (int)r->name_len, r->name);
            goto cleanup;
        }
        memcpy(fn_utf8, r->filename, r->filename_len);  fn_utf8[r->filename_len] = 0;
        if (r->sha256_hex && r->sha256_len < sizeof(sha_utf8)) {
            memcpy(sha_utf8, r->sha256_hex, r->sha256_len); sha_utf8[r->sha256_len] = 0;
        } else { sha_utf8[0] = 0; }

        wchar_t fn_wide[1024];
        MultiByteToWideChar(CP_UTF8, 0, fn_utf8, -1, fn_wide, ARRAYSIZE(fn_wide));
        const wchar_t *basename = wcsrchr(fn_wide, L'/');
        basename = basename ? basename + 1 : fn_wide;

        wchar_t url2[2048], dst[MAX_PATH];
        swprintf_s(url2, 2048, L"%s/%s", mirror, fn_wide);
        swprintf_s(dst, MAX_PATH, L"%s\\%s", staging, basename);

        log_msg(L"prefetch: GET %s", basename);
        if (http_download(url2, dst) != 0) {
            log_err(L"prefetch: download %ls failed", basename);
            goto cleanup;
        }
        if (sha_utf8[0]) {
            char actual[65];
            if (prefetch_sha256_file(dst, actual) != 0) {
                log_err(L"prefetch: SHA256 hash compute failed for %ls", basename);
                goto cleanup;
            }
            if (_stricmp(actual, sha_utf8) != 0) {
                log_err(L"prefetch: SHA256 mismatch for %ls (got %hs, want %hs)",
                        basename, actual, sha_utf8);
                goto cleanup;
            }
        }
        downloaded++;
    }
    log_msg(L"prefetch: downloaded %d .debs", downloaded);

    /* ---- 7. Write synthetic Packages + .closure.json ---- */
    {
        wchar_t synth[MAX_PATH];
        swprintf_s(synth, MAX_PATH, L"%s\\Packages", staging);
        /* Delete the gunzipped temp Packages (we want the synthetic in its place). */
        DeleteFileW(synth);
        if (write_synth_packages(&T, synth) != 0) {
            log_err(L"prefetch: write synthetic Packages failed");
            goto cleanup;
        }
    }
    {
        wchar_t cj[MAX_PATH];
        swprintf_s(cj, MAX_PATH, L"%s\\.closure.json", staging);
        write_closure_json(&T, cj, codename, kernel_ver);
    }

    rc = 0;
cleanup:
    DeleteFileW(pkgs_xz);
    if (rc != 0) DeleteFileW(pkgs);
    free(T.buf);
    free(T.records);
    free(installed.buf);
    free(installed.records);
    free(iso.buf);
    free(iso.records);
    if (rc == 0) log_msg(L"prefetch: OK -> %s", out_dir);
    return rc;
}
