/*
 * p9copy.c — Reusable 9P2000.L client for copying Plan9 shares via HvSocket.
 * All state is local to each p9_copy_share() call (no globals except the logger).
 */

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "p9copy.h"
#include "../transport/asb_transport.h"   /* AF_HYPERV on a Windows host, ivshmem on a macOS host */

/* ---- Hyper-V socket definitions ---- */

#define AF_HYPERV 34

typedef struct {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV;

/* Parent partition GUID (connect to host from guest) */
static const GUID HV_GUID_PARENT = {
    0xa42e7cda, 0xd03f, 0x480c,
    {0x9c, 0xc2, 0xa4, 0xde, 0x20, 0xab, 0xb8, 0x78}
};

/* Vsock port -> service GUID template: {port-FACB-11E6-BD58-64006A7986D3} */
static GUID make_vsock_guid(UINT32 port)
{
    GUID g;
    g.Data1 = port;
    g.Data2 = 0xFACB;
    g.Data3 = 0x11E6;
    g.Data4[0] = 0xBD; g.Data4[1] = 0x58;
    g.Data4[2] = 0x64; g.Data4[3] = 0x00;
    g.Data4[4] = 0x6A; g.Data4[5] = 0x79;
    g.Data4[6] = 0x86; g.Data4[7] = 0xD3;
    return g;
}

/* ---- 9P2000.L protocol constants ---- */

#define P9_TVERSION     100
#define P9_RVERSION     101
#define P9_TATTACH      104
#define P9_RATTACH      105
#define P9_RERROR       107
#define P9_TWALK        110
#define P9_RWALK        111
#define P9_TREAD        116
#define P9_RREAD        117
#define P9_TCLUNK       120
#define P9_RCLUNK       121

/* 9P2000.L extensions */
#define P9_RLERROR      7
#define P9_TLOPEN       12
#define P9_RLOPEN       13
#define P9_TGETATTR     24
#define P9_RGETATTR     25
#define P9_TREADDIR     40
#define P9_RREADDIR     41

/* QID type bits */
#define QTDIR           0x80

/* Getattr request mask */
#define P9_GETATTR_MODE 0x00000001ULL
#define P9_GETATTR_SIZE 0x00000200ULL
#define P9_GETATTR_BASIC (P9_GETATTR_MODE | P9_GETATTR_SIZE | 0x000007ffULL)

/* File mode */
#define P9_S_IFDIR      0040000
#define P9_S_IFREG      0100000

/* Protocol limits */
#define P9_MSIZE        65536
#define P9_NOTAG        0xFFFF
#define P9_NOFID        0xFFFFFFFF
#define P9_IO_TIMEOUT_MS 10000
#define P9_IO_POLL_MS   100

/* ---- Per-session state (no globals) ---- */

typedef struct {
    BYTE     sendbuf[P9_MSIZE];
    BYTE     recvbuf[P9_MSIZE];
    SOCKET   sock;             /* PC (AF_HYPERV) */
    AsbConn *conn;             /* ivshmem (macOS host) */
    int      is_ivshmem;
    UINT16   tag;
    UINT32   next_fid;
    UINT32   msize;
    int      files_copied;
    UINT64   bytes_read;
    BOOL     failed;
    P9CopyOptions options;
} P9Session;

/* ---- Logging ---- */

static P9LogFn g_p9log = NULL;

void p9_set_log(P9LogFn fn)
{
    g_p9log = fn;
}

#define P9LOG(...) do { if (g_p9log) g_p9log(__VA_ARGS__); } while(0)

/* ---- Pack/unpack helpers ---- */

static void pack_u8(BYTE **p, UINT8 v)
{ **p = v; (*p)++; }

static void pack_u16(BYTE **p, UINT16 v)
{ memcpy(*p, &v, 2); *p += 2; }

static void pack_u32(BYTE **p, UINT32 v)
{ memcpy(*p, &v, 4); *p += 4; }

static void pack_u64(BYTE **p, UINT64 v)
{ memcpy(*p, &v, 8); *p += 8; }

static void pack_str(BYTE **p, const char *s)
{
    UINT16 len = (UINT16)strlen(s);
    pack_u16(p, len);
    memcpy(*p, s, len);
    *p += len;
}

static UINT8 unpack_u8(BYTE **p)
{ UINT8 v = **p; (*p)++; return v; }

static UINT16 unpack_u16(BYTE **p)
{ UINT16 v; memcpy(&v, *p, 2); *p += 2; return v; }

static UINT32 unpack_u32(BYTE **p)
{ UINT32 v; memcpy(&v, *p, 4); *p += 4; return v; }

static UINT64 unpack_u64(BYTE **p)
{ UINT64 v; memcpy(&v, *p, 8); *p += 8; return v; }

static void unpack_str(BYTE **p, char *out, int max)
{
    UINT16 len = unpack_u16(p);
    int copy = (len < max - 1) ? len : max - 1;
    memcpy(out, *p, copy);
    out[copy] = '\0';
    *p += len;
}

/* ---- Socket I/O ---- */

static BOOL io_active(P9Session *s, ULONGLONG deadline)
{
    if (s->failed) return FALSE;
    if (s->options.cancelled && s->options.cancelled(s->options.cancel_context)) {
        P9LOG("9P copy cancelled.");
        s->failed = TRUE;
    } else if (GetTickCount64() >= deadline) {
        P9LOG("9P I/O deadline exceeded.");
        s->failed = TRUE;
    }
    return !s->failed;
}

static BOOL wait_io(P9Session *s, BOOL writing, ULONGLONG deadline)
{
    while (io_active(s, deadline)) {
        ULONGLONG now = GetTickCount64();
        ULONGLONG remaining;
        if (now >= deadline) continue;
        remaining = deadline - now;
        int wait = remaining < P9_IO_POLL_MS ? (int)remaining : P9_IO_POLL_MS;
        int ready;
        if (s->is_ivshmem) {
            ready = asb_poll(s->conn, wait);
        } else {
            fd_set sockets, errors;
            struct timeval timeout;
            FD_ZERO(&sockets);
            FD_SET(s->sock, &sockets);
            FD_ZERO(&errors);
            FD_SET(s->sock, &errors);
            timeout.tv_sec = 0;
            timeout.tv_usec = wait * 1000;
            ready = select(0, writing ? NULL : &sockets,
                           writing ? &sockets : NULL, &errors, &timeout);
        }
        if (ready > 0) return io_active(s, deadline);
        if (ready < 0) {
            s->failed = TRUE;
            return FALSE;
        }
    }
    return FALSE;
}

static BOOL sock_send(P9Session *s, BYTE *data, int size)
{
    ULONGLONG deadline = GetTickCount64() + P9_IO_TIMEOUT_MS;
    int sent = 0;
    while (sent < size) {
        int n;
        if (!io_active(s, deadline)) return FALSE;
        if (s->is_ivshmem) {
            n = asb_send(s->conn, data + sent, size - sent);
            if (n < 0 && asb_poll(s->conn, 0) >= 0) continue;
        } else {
            if (!wait_io(s, TRUE, deadline)) return FALSE;
            n = send(s->sock, (char *)(data + sent), size - sent, 0);
            if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) continue;
        }
        if (n <= 0) {
            P9LOG("9P send failed: %d", WSAGetLastError());
            s->failed = TRUE;
            return FALSE;
        }
        sent += n;
    }
    return TRUE;
}

static BOOL sock_recv_bytes(P9Session *s, BYTE *data, int size, ULONGLONG deadline)
{
    int received = 0;
    while (received < size) {
        int n;
        if (!wait_io(s, FALSE, deadline)) return FALSE;
        n = s->is_ivshmem ? asb_recv(s->conn, data + received, size - received)
                          : recv(s->sock, (char *)data + received, size - received, 0);
        if (!s->is_ivshmem && n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK)
            continue;
        if (n <= 0) {
            P9LOG("9P recv failed.");
            s->failed = TRUE;
            return FALSE;
        }
        received += n;
    }
    return TRUE;
}

static BOOL sock_recv_msg(P9Session *s)
{
    UINT32 size;
    ULONGLONG deadline = GetTickCount64() + P9_IO_TIMEOUT_MS;

    if (!sock_recv_bytes(s, s->recvbuf, 4, deadline)) return FALSE;
    memcpy(&size, s->recvbuf, 4);
    if (size < 7 || size > s->msize) {
        P9LOG("9P bad message size: %u", size);
        s->failed = TRUE;
        return FALSE;
    }

    return sock_recv_bytes(s, s->recvbuf + 4, (int)size - 4, deadline);
}

/* Parse response header. Returns message type. Sets *payload to start of payload. */
static UINT8 msg_type(P9Session *s, BYTE **payload)
{
    BYTE *p = s->recvbuf + 4;
    UINT8 type = unpack_u8(&p);
    p += 2; /* skip tag */
    *payload = p;
    return type;
}

static BOOL check_error(BYTE *payload, UINT8 type)
{
    if (type == P9_RLERROR) {
        UINT32 ecode = unpack_u32(&payload);
        P9LOG("9P error (errno %u)", ecode);
        return TRUE;
    }
    if (type == P9_RERROR) {
        char err[256];
        unpack_str(&payload, err, sizeof(err));
        P9LOG("9P error: %s", err);
        return TRUE;
    }
    return FALSE;
}

/* ---- 9P message builders ---- */

static UINT16 next_tag(P9Session *s)
{
    if (s->tag == P9_NOTAG) s->tag = 0;
    return s->tag++;
}

static BYTE *msg_begin(P9Session *s, UINT8 type, UINT16 tag)
{
    BYTE *p = s->sendbuf + 4;
    pack_u8(&p, type);
    pack_u16(&p, tag);
    return p;
}

static BOOL msg_send(P9Session *s, BYTE *end)
{
    UINT32 size = (UINT32)(end - s->sendbuf);
    memcpy(s->sendbuf, &size, 4);
    return sock_send(s, s->sendbuf, size);
}

static UINT32 alloc_fid(P9Session *s)
{
    return s->next_fid++;
}

/* ---- 9P protocol operations ---- */

static BOOL p9_version(P9Session *s)
{
    BYTE *p, *payload;
    UINT8 type;
    char ver[32];

    p = msg_begin(s, P9_TVERSION, P9_NOTAG);
    pack_u32(&p, s->msize);
    pack_str(&p, "9P2000.L");
    if (!msg_send(s, p)) return FALSE;
    if (!sock_recv_msg(s)) return FALSE;

    type = msg_type(s, &payload);
    if (check_error(payload, type)) return FALSE;
    if (type != P9_RVERSION) {
        P9LOG("9P expected Rversion, got %d", type);
        return FALSE;
    }

    s->msize = unpack_u32(&payload);
    /* 9P spec requires server msize <= client msize; clamp so subsequent
       replies cannot exceed the fixed-size recvbuf (stack overflow guard). */
    if (s->msize < 7 || s->msize > P9_MSIZE)
        s->msize = P9_MSIZE;
    unpack_str(&payload, ver, sizeof(ver));

    P9LOG("9P version: %s, msize: %u", ver, s->msize);

    if (strcmp(ver, "9P2000.L") != 0) {
        P9LOG("9P server version '%s' not supported", ver);
        return FALSE;
    }
    return TRUE;
}

static BOOL p9_attach(P9Session *s, UINT32 fid, const char *aname)
{
    BYTE *p, *payload;
    UINT8 type;
    UINT16 tag = next_tag(s);

    p = msg_begin(s, P9_TATTACH, tag);
    pack_u32(&p, fid);
    pack_u32(&p, P9_NOFID);
    pack_str(&p, "nobody");
    pack_str(&p, aname);
    pack_u32(&p, 65534);
    if (!msg_send(s, p)) return FALSE;
    if (!sock_recv_msg(s)) return FALSE;

    type = msg_type(s, &payload);
    if (check_error(payload, type)) return FALSE;
    if (type != P9_RATTACH) {
        P9LOG("9P expected Rattach, got %d", type);
        return FALSE;
    }
    return TRUE;
}

static BOOL p9_walk(P9Session *s, UINT32 fid, UINT32 newfid,
                    const char **names, int nnames, UINT8 *qid_type_out)
{
    BYTE *p, *payload;
    UINT8 type;
    UINT16 tag = next_tag(s);
    UINT16 nwqid;
    int i;

    p = msg_begin(s, P9_TWALK, tag);
    pack_u32(&p, fid);
    pack_u32(&p, newfid);
    pack_u16(&p, (UINT16)nnames);
    for (i = 0; i < nnames; i++)
        pack_str(&p, names[i]);
    if (!msg_send(s, p)) return FALSE;
    if (!sock_recv_msg(s)) return FALSE;

    type = msg_type(s, &payload);
    if (check_error(payload, type)) return FALSE;
    if (type != P9_RWALK) {
        P9LOG("9P expected Rwalk, got %d", type);
        return FALSE;
    }

    nwqid = unpack_u16(&payload);
    if (nwqid != nnames && nnames > 0) {
        P9LOG("9P walk: expected %d qids, got %d", nnames, nwqid);
        return FALSE;
    }

    if (qid_type_out && nwqid > 0) {
        payload += (nwqid - 1) * 13;
        *qid_type_out = unpack_u8(&payload);
    }
    return TRUE;
}

static BOOL p9_lopen(P9Session *s, UINT32 fid, UINT32 flags, UINT32 *iounit_out)
{
    BYTE *p, *payload;
    UINT8 type;
    UINT16 tag = next_tag(s);

    p = msg_begin(s, P9_TLOPEN, tag);
    pack_u32(&p, fid);
    pack_u32(&p, flags);
    if (!msg_send(s, p)) return FALSE;
    if (!sock_recv_msg(s)) return FALSE;

    type = msg_type(s, &payload);
    if (check_error(payload, type)) return FALSE;
    if (type != P9_RLOPEN) {
        P9LOG("9P expected Rlopen, got %d", type);
        return FALSE;
    }

    payload += 13; /* skip qid */
    if (iounit_out)
        *iounit_out = unpack_u32(&payload);
    return TRUE;
}

static BOOL p9_read(P9Session *s, UINT32 fid, UINT64 offset, UINT32 count,
                    BYTE **data_out, UINT32 *nread_out)
{
    BYTE *p, *payload;
    UINT8 type;
    UINT16 tag = next_tag(s);

    p = msg_begin(s, P9_TREAD, tag);
    pack_u32(&p, fid);
    pack_u64(&p, offset);
    pack_u32(&p, count);
    if (!msg_send(s, p)) return FALSE;
    if (!sock_recv_msg(s)) return FALSE;

    type = msg_type(s, &payload);
    if (check_error(payload, type)) return FALSE;
    if (type != P9_RREAD) {
        P9LOG("9P expected Rread, got %d", type);
        return FALSE;
    }

    {
        UINT32 msg_size, avail, nread;
        memcpy(&msg_size, s->recvbuf, 4);  /* validated <= s->msize by sock_recv_msg */
        nread = unpack_u32(&payload);
        /* payload now points at recvbuf + 11 (size[4] type[1] tag[2] count[4]) */
        avail = (msg_size >= 11) ? (msg_size - 11) : 0;
        if (nread > avail || nread > count) {
            P9LOG("9P Rread count %u exceeds payload %u or request %u", nread, avail, count);
            return FALSE;
        }
        s->bytes_read += nread;
        *nread_out = nread;
        *data_out = payload;
    }
    return TRUE;
}

static BOOL p9_readdir(P9Session *s, UINT32 fid, UINT64 offset, UINT32 count,
                       BYTE **data_out, UINT32 *nread_out)
{
    BYTE *p, *payload;
    UINT8 type;
    UINT16 tag = next_tag(s);

    p = msg_begin(s, P9_TREADDIR, tag);
    pack_u32(&p, fid);
    pack_u64(&p, offset);
    pack_u32(&p, count);
    if (!msg_send(s, p)) return FALSE;
    if (!sock_recv_msg(s)) return FALSE;

    type = msg_type(s, &payload);
    if (check_error(payload, type)) return FALSE;
    if (type != P9_RREADDIR) {
        P9LOG("9P expected Rreaddir, got %d", type);
        return FALSE;
    }

    {
        UINT32 msg_size, avail, nread;
        memcpy(&msg_size, s->recvbuf, 4);  /* validated <= s->msize by sock_recv_msg */
        nread = unpack_u32(&payload);
        /* payload now points at recvbuf + 11 (size[4] type[1] tag[2] count[4]) */
        avail = (msg_size >= 11) ? (msg_size - 11) : 0;
        if (nread > avail) {
            P9LOG("9P Rreaddir count %u exceeds payload %u", nread, avail);
            return FALSE;
        }
        *nread_out = nread;
        *data_out = payload;
    }
    return TRUE;
}

static BOOL p9_getattr(P9Session *s, UINT32 fid, UINT32 *mode_out, UINT64 *size_out)
{
    BYTE *p, *payload;
    UINT8 type;
    UINT16 tag = next_tag(s);

    p = msg_begin(s, P9_TGETATTR, tag);
    pack_u32(&p, fid);
    pack_u64(&p, P9_GETATTR_BASIC);
    if (!msg_send(s, p)) return FALSE;
    if (!sock_recv_msg(s)) return FALSE;

    type = msg_type(s, &payload);
    if (check_error(payload, type)) return FALSE;
    if (type != P9_RGETATTR) {
        P9LOG("9P expected Rgetattr, got %d", type);
        return FALSE;
    }

    /* Rgetattr: valid[8] qid[13] mode[4] uid[4] gid[4] nlink[8] rdev[8] size[8] ... */
    payload += 8;   /* valid */
    payload += 13;  /* qid */
    if (mode_out)
        *mode_out = unpack_u32(&payload);
    else
        payload += 4;
    payload += 4;   /* uid */
    payload += 4;   /* gid */
    payload += 8;   /* nlink */
    payload += 8;   /* rdev */
    if (size_out)
        *size_out = unpack_u64(&payload);
    return TRUE;
}

static void p9_clunk(P9Session *s, UINT32 fid)
{
    BYTE *p;
    UINT16 tag = next_tag(s);

    p = msg_begin(s, P9_TCLUNK, tag);
    pack_u32(&p, fid);
    msg_send(s, p);
    sock_recv_msg(s); /* consume response */
}

/* ---- High-level copy operations ---- */

static void ensure_dir(const wchar_t *path)
{
    wchar_t tmp[MAX_PATH];
    wchar_t *p;
    wcscpy_s(tmp, MAX_PATH, path);
    for (p = tmp + 3; *p; p++) {
        if (*p == L'\\' || *p == L'/') {
            *p = L'\0';
            CreateDirectoryW(tmp, NULL);
            *p = L'\\';
        }
    }
    CreateDirectoryW(tmp, NULL);
}

static void utf8_to_wide(const char *utf8, wchar_t *wide, int wide_max)
{
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, wide_max);
}

static BOOL skip_excluded_file(P9Session *s, const char *name)
{
    if (s->options.exclude_file && s->options.exclude_file[0] &&
        _stricmp(name, s->options.exclude_file) == 0) {
        P9LOG("9P skip (excluded): %s", name);
        return TRUE;
    }
    return FALSE;
}

static BOOL skip_preserved_file(P9Session *s, const char *name,
                                const wchar_t *local_path)
{
    if (s->options.keep_existing &&
        GetFileAttributesW(local_path) != INVALID_FILE_ATTRIBUTES) {
        P9LOG("9P skip (preserve existing): %s", name);
        return TRUE;
    }
    return FALSE;
}

static BOOL should_refresh_file(P9Session *s, const char *name)
{
    char buf[4096], *tok, *ctx;
    if (!s->options.refresh_filter) return FALSE;
    strncpy_s(buf, sizeof(buf), s->options.refresh_filter, _TRUNCATE);
    tok = strtok_s(buf, ";", &ctx);
    while (tok) {
        if (!_stricmp(name, tok)) return TRUE;
        tok = strtok_s(NULL, ";", &ctx);
    }
    return FALSE;
}

static int compare_file(P9Session *s, UINT32 fid, const wchar_t *path,
                        UINT64 file_size, UINT32 iounit)
{
    HANDLE file;
    LARGE_INTEGER size;
    BYTE *local;
    UINT64 offset = 0;
    int result = 0;

    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;
    if (!GetFileSizeEx(file, &size) || (UINT64)size.QuadPart != file_size) {
        CloseHandle(file);
        return 0;
    }
    local = (BYTE *)malloc(iounit);
    if (!local) {
        CloseHandle(file);
        return -1;
    }
    while (offset < file_size) {
        BYTE *remote;
        UINT32 received;
        UINT64 remaining = file_size - offset;
        UINT32 count = remaining < iounit ? (UINT32)remaining : iounit;
        DWORD read;
        if (!p9_read(s, fid, offset, count, &remote, &received) || !received) {
            result = -1;
            goto done;
        }
        if (!ReadFile(file, local, received, &read, NULL) || read != received ||
            memcmp(local, remote, received)) goto done;
        offset += received;
    }
    result = 1;
done:
    free(local);
    CloseHandle(file);
    return result;
}

static BOOL copy_file(P9Session *s, UINT32 parent_fid, const char *name,
                      const wchar_t *local_path, UINT64 file_size)
{
    UINT32 fid = alloc_fid(s);
    UINT32 iounit;
    UINT64 offset = 0;
    HANDLE hfile;
    BOOL ok = TRUE;
    BOOL created;
    const char *names[1];
    wchar_t target[MAX_PATH] = { 0 }, temporary[MAX_PATH] = { 0 };
    BOOL (*commit)(const wchar_t *, const wchar_t *) = s->options.commit_default;

    if (skip_excluded_file(s, name)) return TRUE;
    if (s->options.resolve_target && !s->options.resolve_target(local_path, target)) return FALSE;
    if (target[0]) {
        if (!s->options.commit_file) return FALSE;
        local_path = target;
        commit = s->options.commit_file;
    }
    if (skip_preserved_file(s, name, local_path)) return TRUE;

    if (!s->is_ivshmem && !should_refresh_file(s, name)) {
        WIN32_FILE_ATTRIBUTE_DATA attributes;
        if (GetFileAttributesExW(local_path, GetFileExInfoStandard, &attributes)) {
            UINT64 size = ((UINT64)attributes.nFileSizeHigh << 32) | attributes.nFileSizeLow;
            if (size == file_size) return TRUE;
        }
    }

    names[0] = name;
    if (!p9_walk(s, parent_fid, fid, names, 1, NULL))
        return FALSE;

    if (!p9_lopen(s, fid, 0 /* O_RDONLY */, &iounit)) {
        p9_clunk(s, fid);
        return FALSE;
    }

    if (iounit == 0 || iounit > s->msize - 24)
        iounit = s->msize - 24;

    if (s->is_ivshmem && !should_refresh_file(s, name)) {
        int equal = compare_file(s, fid, local_path, file_size, iounit);
        if (equal != 0) {
            p9_clunk(s, fid);
            if (equal < 0) return FALSE;
            P9LOG("9P skip (identical content): %s", name);
            return TRUE;
        }
    }

    if (commit && !s->options.keep_existing) {
        wchar_t folder[MAX_PATH], *slash;
        if (wcscpy_s(folder, MAX_PATH, local_path) || !(slash = wcsrchr(folder, L'\\'))) {
            p9_clunk(s, fid);
            return FALSE;
        }
        *slash = 0;
        if (!GetTempFileNameW(folder, L"asb", 0, temporary)) {
            p9_clunk(s, fid);
            return FALSE;
        }
    }
    hfile = CreateFileW(temporary[0] ? temporary : local_path, GENERIC_WRITE, 0, NULL,
                        s->options.keep_existing && !temporary[0] ? CREATE_NEW : CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL);
    if (hfile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        p9_clunk(s, fid);
        if (temporary[0]) DeleteFileW(temporary);
        if (s->options.keep_existing && !temporary[0] &&
            (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS)) {
            P9LOG("9P skip (destination created during copy): %s", name);
            return TRUE;
        }
        P9LOG("9P cannot create file: %ls (error %lu)", local_path, err);
        return FALSE;
    }
    created = s->options.keep_existing || GetLastError() != ERROR_ALREADY_EXISTS;

    while (offset < file_size) {
        BYTE *data;
        UINT32 nread;
        UINT64 remaining = file_size - offset;
        UINT32 count = remaining < iounit ? (UINT32)remaining : iounit;
        DWORD written;

        if (!p9_read(s, fid, offset, count, &data, &nread)) {
            ok = FALSE;
            break;
        }
        if (nread == 0) {
            P9LOG("9P unexpected end of file: %s (%llu/%llu bytes)", name,
                  (unsigned long long)offset, (unsigned long long)file_size);
            ok = FALSE;
            break;
        }

        if (!WriteFile(hfile, data, nread, &written, NULL) || written != nread) {
            P9LOG("9P write failed for %s (error %lu)", name, GetLastError());
            ok = FALSE;
            break;
        }
        offset += nread;
    }

    if (ok && temporary[0] && !FlushFileBuffers(hfile)) ok = FALSE;
    CloseHandle(hfile);
    p9_clunk(s, fid);

    if (temporary[0]) {
        if (ok && s->options.cancelled && s->options.cancelled(s->options.cancel_context)) ok = FALSE;
        if (ok && !commit(temporary, local_path)) {
            P9LOG("9P cannot replace file: %ls (error %lu)", local_path, GetLastError());
            ok = FALSE;
        }
        DeleteFileW(temporary);
    } else if (!ok && created && !DeleteFileW(local_path))
        P9LOG("9P cannot remove incomplete file: %ls (error %lu)",
              local_path, GetLastError());

    if (ok) {
        s->files_copied++;
        P9LOG("9P copied: %s (%llu bytes)", name, (unsigned long long)file_size);
    }
    return ok;
}

/* Recursively copy a directory from the 9P share to local disk. */
static BOOL copy_dir_contents(P9Session *s, UINT32 dir_fid, const wchar_t *local_dir)
{
    UINT32 open_fid = alloc_fid(s);
    UINT32 iounit;
    UINT64 dir_offset = 0;
    BOOL ok = TRUE;
    BYTE *dirbuf = NULL;

    ensure_dir(local_dir);

    dirbuf = (BYTE *)malloc(s->msize);
    if (!dirbuf) {
        P9LOG("9P out of memory for dir %ls", local_dir);
        return FALSE;
    }

    /* Clone the dir fid for opening (walk with 0 names = clone) */
    if (!p9_walk(s, dir_fid, open_fid, NULL, 0, NULL)) {
        free(dirbuf);
        return FALSE;
    }

    if (!p9_lopen(s, open_fid, 0, &iounit)) {
        p9_clunk(s, open_fid);
        free(dirbuf);
        return FALSE;
    }

    /* Read directory entries */
    for (;;) {
        BYTE *data, *dp, *end;
        UINT32 nread;

        if (!p9_readdir(s, open_fid, dir_offset, s->msize - 24, &data, &nread)) {
            ok = FALSE;
            break;
        }
        if (nread == 0) break;

        /* Copy readdir data to our own buffer — recursive calls and
           subsequent 9P ops overwrite recvbuf */
        memcpy(dirbuf, data, nread);
        dp = dirbuf;
        end = dirbuf + nread;

        while (dp < end) {
            UINT8 qid_type;
            UINT64 entry_offset;
            UINT8 dtype;
            char entry_name[512];
            wchar_t wide_name[512];
            wchar_t child_path[MAX_PATH];

            qid_type = unpack_u8(&dp);
            dp += 4 + 8; /* skip qid.version + qid.path */
            entry_offset = unpack_u64(&dp);
            dtype = unpack_u8(&dp);
            unpack_str(&dp, entry_name, sizeof(entry_name));

            dir_offset = entry_offset;

            if (strcmp(entry_name, ".") == 0 || strcmp(entry_name, "..") == 0)
                continue;

            utf8_to_wide(entry_name, wide_name, 512);
            swprintf_s(child_path, MAX_PATH, L"%s\\%s", local_dir, wide_name);

            if (dtype == 4 /* DT_DIR */ || (qid_type & QTDIR)) {
                UINT32 child_fid = alloc_fid(s);
                const char *names[1];
                names[0] = entry_name;

                P9LOG("9P dir: %s", entry_name);

                if (p9_walk(s, dir_fid, child_fid, names, 1, NULL)) {
                    if (!copy_dir_contents(s, child_fid, child_path))
                        ok = FALSE;
                    p9_clunk(s, child_fid);
                } else {
                    ok = FALSE;
                }
            } else {
                UINT32 child_fid = alloc_fid(s);
                const char *names[1];
                names[0] = entry_name;

                /* Skip excluded/preserved files before contacting the source,
                   including files that may be locked on the host. */
                if (skip_excluded_file(s, entry_name) ||
                    skip_preserved_file(s, entry_name, child_path))
                    continue;

                if (p9_walk(s, dir_fid, child_fid, names, 1, NULL)) {
                    UINT64 fsize = 0;
                    UINT32 fmode = 0;
                    BOOL got_attr = p9_getattr(s, child_fid, &fmode, &fsize);
                    p9_clunk(s, child_fid);

                    if (!got_attr || !copy_file(s, dir_fid, entry_name, child_path, fsize))
                        ok = FALSE;
                } else {
                    ok = FALSE;
                }
            }
        }
    }

    p9_clunk(s, open_fid);
    free(dirbuf);
    return ok;
}

/* Copy specific files from the share root (semicolon-separated filter). */
static BOOL copy_filtered_files(P9Session *s, UINT32 root_fid,
                                const wchar_t *local_dir, const char *filter)
{
    char buf[4096];
    char *tok, *ctx;
    int failed = 0;

    ensure_dir(local_dir);

    strncpy_s(buf, sizeof(buf), filter, _TRUNCATE);
    tok = strtok_s(buf, ";", &ctx);
    while (tok) {
        UINT32 fid = alloc_fid(s);
        const char *names[1];
        UINT64 fsize = 0;
        UINT32 fmode = 0;
        wchar_t wide_name[512];
        wchar_t local_path[MAX_PATH];

        names[0] = tok;

        utf8_to_wide(tok, wide_name, 512);
        swprintf_s(local_path, MAX_PATH, L"%s\\%s", local_dir, wide_name);
        if (skip_excluded_file(s, tok) || skip_preserved_file(s, tok, local_path)) {
            tok = strtok_s(NULL, ";", &ctx);
            continue;
        }

        if (!p9_walk(s, root_fid, fid, names, 1, NULL)) {
            P9LOG("9P walk failed for '%s'", tok);
            failed++;
            tok = strtok_s(NULL, ";", &ctx);
            continue;
        }

        if (!p9_getattr(s, fid, &fmode, &fsize)) {
            p9_clunk(s, fid);
            failed++;
            tok = strtok_s(NULL, ";", &ctx);
            continue;
        }
        p9_clunk(s, fid);

        if (!copy_file(s, root_fid, tok, local_path, fsize))
            failed++;

        tok = strtok_s(NULL, ";", &ctx);
    }

    if (failed > 0)
        P9LOG("9P filtered copy: %d failures", failed);
    return failed == 0;
}

/* ---- Connection ---- */

static BOOL connect_hvsocket(P9Session *s, UINT32 port)
{
    SOCKADDR_HV addr;
    u_long nonblocking = 1;
    ULONGLONG deadline = GetTickCount64() + P9_IO_TIMEOUT_MS;

    s->sock = socket(AF_HYPERV, SOCK_STREAM, 1 /* HV_PROTOCOL_RAW */);
    if (s->sock == INVALID_SOCKET) {
        P9LOG("9P socket(AF_HYPERV) failed: %d", WSAGetLastError());
        return FALSE;
    }
    if (ioctlsocket(s->sock, FIONBIO, &nonblocking) == SOCKET_ERROR) return FALSE;

    ZeroMemory(&addr, sizeof(addr));
    addr.Family = AF_HYPERV;
    addr.VmId = HV_GUID_PARENT;
    addr.ServiceId = make_vsock_guid(port);

    if (connect(s->sock, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
        int error = WSAGetLastError();
        int length = sizeof(error);
        if ((error != WSAEWOULDBLOCK && error != WSAEINPROGRESS) ||
            !wait_io(s, TRUE, deadline)) return FALSE;
        if (getsockopt(s->sock, SOL_SOCKET, SO_ERROR, (char *)&error, &length) == SOCKET_ERROR || error) {
            P9LOG("9P connect failed: %d", error);
            return FALSE;
        }
    }

    return io_active(s, deadline);
}

/* ---- Public API ---- */

int p9_copy_share(UINT32 port, const char *share_name,
                  const wchar_t *local_dir, const char *filter,
                  int *files_copied)
{
    return p9_copy_share_ex(port, share_name, local_dir, filter, NULL, files_copied);
}

int p9_copy_share_ex(UINT32 port, const char *share_name,
                     const wchar_t *local_dir, const char *filter,
                     const P9CopyOptions *options, int *files_copied)
{
    P9Session s;
    UINT32 root_fid;
    int result = P9_OK;

    memset(&s, 0, sizeof(s));
    s.sock = INVALID_SOCKET;
    s.tag = 1;
    s.next_fid = 10;
    s.msize = P9_MSIZE;
    s.files_copied = 0;
    if (options)
        s.options = *options;

    P9LOG("9P connecting to share '%s' on port %u...", share_name, port);

    asb_transport_init();
    if (asb_transport_is_ivshmem()) {
        s.is_ivshmem = 1;
        s.conn = asb_connect((int)port);   /* ivshmem ch<port> connect-out (host serves 9P) */
        if (!s.conn) {
            result = P9_ERR_CONN;
            goto done;
        }
        asb_set_timeout(s.conn, 0, P9_IO_POLL_MS);
    } else {
        if (!connect_hvsocket(&s, port)) {
            result = P9_ERR_CONN;
            goto done;
        }
    }

    P9LOG("9P connected. Negotiating protocol...");

    if (!p9_version(&s)) {
        result = P9_ERR_PROTO;
        goto done;
    }

    root_fid = alloc_fid(&s);
    if (!p9_attach(&s, root_fid, share_name)) {
        P9LOG("9P attach to '%s' failed", share_name);
        result = P9_ERR_PROTO;
        goto done;
    }

    P9LOG("9P attached to '%s'. Copying to %ls...", share_name, local_dir);

    if (filter && filter[0]) {
        if (!copy_filtered_files(&s, root_fid, local_dir, filter))
            result = P9_ERR_IO;
    } else {
        if (!copy_dir_contents(&s, root_fid, local_dir))
            result = P9_ERR_IO;
    }

    p9_clunk(&s, root_fid);

    if (result == P9_OK)
        P9LOG("9P share '%s' copy complete (%d files, %llu file bytes read from host).",
              share_name, s.files_copied, (unsigned long long)s.bytes_read);

done:
    if (s.is_ivshmem) {
        if (s.conn) asb_close(s.conn);
    } else if (s.sock != INVALID_SOCKET) {
        closesocket(s.sock);
    }
    if (files_copied)
        *files_copied = s.files_copied;
    return result;
}
