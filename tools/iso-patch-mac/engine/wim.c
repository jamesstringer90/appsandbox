/* wim.c -- WIM/ESD header + offset(lookup)-table parser. See wim.h. */

#include "wim.h"
#include "lzms.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>

/* WIM header flag bits (dwFlags @ 0x10). */
#define WIM_FLAG_COMPRESSION   0x00000002
#define WIM_FLAG_COMP_XPRESS   0x00020000
#define WIM_FLAG_COMP_LZX      0x00040000
#define WIM_FLAG_COMP_LZMS     0x00080000

#define LOOKUP_ENTRY_SIZE 50

#define WIM_READ_SIZE (1u << 20)
#define WIM_READ_SETS 4
#define WIM_READ_SLOTS 8

typedef struct {
    uint8_t *data;
    uint64_t offset, used;
} wim_block_t;

typedef struct {
    pthread_mutex_t lock;
    uint64_t clock;
    wim_block_t blocks[WIM_READ_SLOTS];
} wim_cache_set_t;

typedef struct {
    pthread_mutex_t lock;
    size_t index;
    uint8_t *data;
} solid_cache_t;

struct wim {
    wim_solid_chunk_t *chunks;
    size_t nchunks;
    solid_cache_t *solid;
    uint64_t        size;
    wim_cache_set_t *cache;
    size_t         *index;
    size_t          index_size;
    int             fd;
    wim_comp_t      comp;
    uint32_t        chunk_size;
    uint32_t        image_count;
    uint32_t        boot_index;
    wim_resource_t  offset_table_res;   /* reshdr of the lookup table itself */
    wim_resource_t *res;                /* parsed lookup entries */
    size_t          nres;
    wim_resource_t  xml_res;            /* reshdr of the XML metadata (@ header 0x48) */
    char           *xml_ascii;          /* the XML decoded UTF-16LE -> ASCII (NULL if none) */
    size_t          xml_len;
};

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)(p[0] | (p[1]<<8) | (p[2]<<16) | ((uint32_t)p[3]<<24)); }
static uint64_t le64(const uint8_t *p) { uint64_t v=0; for(int i=0;i<8;i++) v|=(uint64_t)p[i]<<(8*i); return v; }

static int read_at(const wim_t *w, uint8_t *dst, size_t len, uint64_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t r = pread(w->fd, dst + done, len - done, (off_t)(off + done));
        if (r > 0) done += (size_t)r;
        else if (r == 0 || errno != EINTR) return -1;
    }
    return 0;
}

static int read_block(const wim_t *w, wim_block_t *block, uint64_t off) {
    if (!block->data) {
        block->data = malloc(WIM_READ_SIZE);
        if (!block->data) return -1;
    }
    block->used = 0;
    size_t len = w->size - off < WIM_READ_SIZE ? (size_t)(w->size - off) : WIM_READ_SIZE;
    if (read_at(w, block->data, len, off)) return -1;
    block->offset = off;
    return 0;
}

int wim_pread(const wim_t *w, void *buf, size_t len, uint64_t off) {
    if (off > w->size || len > w->size - off) return -1;
    if (len >= WIM_READ_SIZE) return read_at(w, buf, len, off);
    uint8_t *dst = buf;
    while (len) {
        wim_cache_set_t *cache = &w->cache[(off / WIM_READ_SIZE) % WIM_READ_SETS];
        size_t within = off % WIM_READ_SIZE;
        uint64_t base = off - within;
        size_t n = WIM_READ_SIZE - within;
        if (n > len) n = len;
        pthread_mutex_lock(&cache->lock);
        wim_block_t *block = cache->blocks;
        for (unsigned i = 0; i < WIM_READ_SLOTS; i++) {
            wim_block_t *b = &cache->blocks[i];
            if (b->used && b->offset == base) { block = b; break; }
            if (b->used < block->used) block = b;
        }
        if ((!block->used || block->offset != base) && read_block(w, block, base) != 0) {
            pthread_mutex_unlock(&cache->lock);
            return -1;
        }
        block->used = ++cache->clock;
        memcpy(dst, block->data + within, n);
        pthread_mutex_unlock(&cache->lock);
        dst += n;
        off += n;
        len -= n;
    }
    return 0;
}

static size_t hash_slot(const wim_t *w, const uint8_t hash[20]) {
    size_t slot = le32(hash) % w->index_size;
    while (w->index[slot] && memcmp(w->res[w->index[slot] - 1].hash, hash, 20) != 0) {
        if (++slot == w->index_size) slot = 0;
    }
    return slot;
}

/* reshdr: 7-byte size + 1 flags byte, then u64 offset, then u64 original size. */
static void parse_reshdr(const uint8_t *p, wim_resource_t *r) {
    uint64_t sz = 0; for (int i = 0; i < 7; i++) sz |= (uint64_t)p[i] << (8*i);
    r->size_in_wim = sz;
    r->flags       = p[7];
    r->offset      = le64(p + 8);
    r->orig_size   = le64(p + 16);
}

/* Read the XML metadata resource (rhXmlData) and decode UTF-16LE -> ASCII into
 * w->xml_ascii. Best-effort: on any problem xml_ascii stays NULL and the language
 * + total-bytes accessors report absent (the build falls back to en-US / a coarse
 * progress bar). rhXmlData is stored uncompressed per the WIM spec. */
static void load_xml(wim_t *w) {
    wim_resource_t *x = &w->xml_res;
    if (x->size_in_wim == 0 || (x->flags & WIM_RESHDR_COMPRESSED)) return;
    if (x->size_in_wim > (16u << 20)) return;                  /* sanity cap */
    uint8_t *raw = malloc((size_t)x->size_in_wim);
    if (!raw) return;
    if (wim_pread(w, raw, (size_t)x->size_in_wim, x->offset) != 0) { free(raw); return; }
    size_t n = (size_t)x->size_in_wim / 2;                       /* UTF-16 units */
    char *a = malloc(n + 1);
    if (!a) { free(raw); return; }
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        uint16_t u = (uint16_t)(raw[2*i] | (raw[2*i+1] << 8));
        if (u == 0xFEFF || u == 0) continue;                    /* BOM / stray NUL */
        a[o++] = (u < 0x80) ? (char)u : '?';                    /* non-ASCII (e.g. <NAME>) -> '?' */
    }
    a[o] = 0;
    free(raw);
    w->xml_ascii = a;
    w->xml_len   = o;
}

static int add_solid_container(wim_t *w, const wim_resource_t *r, uint64_t *total) {
    uint8_t hdr[16];
    if (r->offset > w->size || r->size_in_wim > w->size - r->offset ||
        r->size_in_wim < sizeof hdr || wim_pread(w, hdr, sizeof hdr, r->offset)) return -1;
    uint64_t left = le64(hdr);
    uint32_t size = le32(hdr + 8);
    if (!left || left > UINT64_MAX - *total || !size || (size & (size-1)) ||
        size > (64u << 20) || le32(hdr + 12) != WIM_COMP_LZMS) return -1;
    uint64_t count = 1 + (left - 1) / size;
    if (count > (r->size_in_wim - 16) / 4 || count > (1u << 20) - w->nchunks) return -1;
    wim_solid_chunk_t *chunks = realloc(w->chunks, (w->nchunks + count) * sizeof *chunks);
    if (!chunks) return -1;
    w->chunks = chunks;
    uint64_t pos = 16 + 4 * count;
    for (size_t i = 0; i < count; i++) {
        uint8_t entry[4];
        if (wim_pread(w, entry, 4, r->offset + 16 + 4*i)) return -1;
        uint32_t stored = le32(entry), bytes = left < size ? (uint32_t)left : size;
        if (!stored || stored > bytes || stored > r->size_in_wim - pos) return -1;
        chunks[w->nchunks++] = (wim_solid_chunk_t){*total, r->offset + pos, bytes, stored};
        pos += stored;
        *total += bytes;
        left -= bytes;
    }
    return pos == r->size_in_wim ? 0 : -1;
}

static int index_solid(wim_t *w) {
    uint64_t total = 0;
    for (size_t i = 0; i < w->nres;) {
        if (!(w->res[i].flags & WIM_RESHDR_SOLID)) { i++; continue; }
        uint64_t base = total;
        size_t first = i;
        while (i < w->nres && (w->res[i].flags & WIM_RESHDR_SOLID)) {
            wim_resource_t *r = &w->res[i++];
            if (r->orig_size == (1ull << 32)) {
                if (memcmp(r->hash, (uint8_t[20]){0}, 20)) return -1;
                if (add_solid_container(w, r, &total)) return -1;
            } else if (r->orig_size) return -1;
        }
        if (base == total) return -1;
        for (size_t j = first; j < i; j++) {
            wim_resource_t *r = &w->res[j];
            if (r->orig_size) continue;
            if (r->offset > total - base || r->size_in_wim > total - base - r->offset) return -1;
            r->offset += base;
            r->orig_size = r->size_in_wim;
        }
    }
    if (w->nchunks) {
        solid_cache_t *cache = calloc(1, sizeof *cache);
        if (!cache || pthread_mutex_init(&cache->lock, NULL)) { free(cache); return -1; }
        cache->index = SIZE_MAX;
        w->solid = cache;
    }
    return 0;
}

size_t wim_solid_count(const wim_t *w) { return w->nchunks; }

const wim_solid_chunk_t *wim_solid_chunk(const wim_t *w, size_t index) {
    return index < w->nchunks ? &w->chunks[index] : NULL;
}

size_t wim_solid_find(const wim_t *w, uint64_t offset) {
    size_t lo = 0, hi = w->nchunks;
    while (lo < hi) {
        size_t mid = lo + (hi-lo)/2;
        const wim_solid_chunk_t *c = &w->chunks[mid];
        if (offset >= c->start + c->size) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

int wim_solid_decode(const wim_t *w, size_t index, uint8_t *out) {
    const wim_solid_chunk_t *c = wim_solid_chunk(w, index);
    if (!c) return -1;
    if (c->stored == c->size) return wim_pread(w, out, c->size, c->file_offset);
    uint8_t *src = malloc(c->stored);
    if (!src) return -1;
    int rc = wim_pread(w, src, c->stored, c->file_offset);
    if (!rc) rc = lzms_decompress(src, c->stored, out, c->size);
    free(src);
    return rc;
}

int wim_solid_read(const wim_t *w, const wim_resource_t *r, uint8_t *out) {
    solid_cache_t *cache = w->solid;
    if (!cache) return -1;
    size_t index = wim_solid_find(w, r->offset);
    uint64_t done = 0;
    pthread_mutex_lock(&cache->lock);
    while (done < r->orig_size) {
        const wim_solid_chunk_t *c = wim_solid_chunk(w, index);
        if (!c) break;
        if (index != cache->index) {
            cache->index = SIZE_MAX;
            uint8_t *data = realloc(cache->data, c->size);
            if (!data) break;
            cache->data = data;
            if (wim_solid_decode(w, index, data)) break;
            cache->index = index;
        }
        size_t within = r->offset + done - c->start;
        size_t n = c->size - within;
        if (n > r->orig_size - done) n = r->orig_size - done;
        memcpy(out + done, cache->data + within, n);
        done += n;
        index++;
    }
    pthread_mutex_unlock(&cache->lock);
    return done == r->orig_size ? 0 : -1;
}

wim_t *wim_open(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    wim_t *w = calloc(1, sizeof *w);
    if (!w) { close(fd); return NULL; }
    w->fd = fd;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 208) goto fail;
    w->size = (uint64_t)st.st_size;
    w->cache = calloc(WIM_READ_SETS, sizeof *w->cache);
    if (!w->cache) goto fail;
    for (unsigned i = 0; i < WIM_READ_SETS; i++) {
        if (pthread_mutex_init(&w->cache[i].lock, NULL) != 0) {
            while (i) pthread_mutex_destroy(&w->cache[--i].lock);
            free(w->cache);
            w->cache = NULL;
            goto fail;
        }
    }

    uint8_t hdr[208];
    if (wim_pread(w, hdr, sizeof hdr, 0) != 0) goto fail;
    if (memcmp(hdr, "MSWIM\0\0\0", 8) != 0) goto fail;          /* ImageTag */
    uint32_t cbSize = le32(hdr + 8);
    if (cbSize < 208) goto fail;
    uint32_t flags = le32(hdr + 0x10);
    w->chunk_size  = le32(hdr + 0x14);
    if (w->chunk_size == 0) w->chunk_size = 32768;
    w->image_count = le32(hdr + 0x2C);
    /* rhOffsetTable @ 0x30, rhXmlData @ 0x48, rhBootMetadata @ 0x60,
       dwBootIndex @ 0x78, rhIntegrity @ 0x7C. */
    parse_reshdr(hdr + 0x30, &w->offset_table_res);
    parse_reshdr(hdr + 0x48, &w->xml_res);
    w->boot_index = le32(hdr + 0x78);

    if (!(flags & WIM_FLAG_COMPRESSION))      w->comp = WIM_COMP_NONE;
    else if (flags & WIM_FLAG_COMP_LZMS)      w->comp = WIM_COMP_LZMS;
    else if (flags & WIM_FLAG_COMP_LZX)       w->comp = WIM_COMP_LZX;
    else if (flags & WIM_FLAG_COMP_XPRESS)    w->comp = WIM_COMP_XPRESS;
    else                                      w->comp = WIM_COMP_NONE;

    /* The offset/lookup table. It is itself a resource; in practice it is
       stored UNCOMPRESSED even in compressed WIMs. If it ever isn't, the
       resource reader (resource.c) will be wired in; for now require raw. */
    if (w->offset_table_res.flags & WIM_RESHDR_COMPRESSED) goto fail;  /* TODO via resource.c */
    uint64_t tbl_size = w->offset_table_res.size_in_wim;
    if (tbl_size == 0 || tbl_size % LOOKUP_ENTRY_SIZE != 0 ||
        w->offset_table_res.offset > w->size || tbl_size > w->size - w->offset_table_res.offset) goto fail;
    size_t n = (size_t)(tbl_size / LOOKUP_ENTRY_SIZE);
    uint8_t *tbl = malloc((size_t)tbl_size);
    if (!tbl) goto fail;
    if (wim_pread(w, tbl, (size_t)tbl_size, w->offset_table_res.offset) != 0) { free(tbl); goto fail; }

    w->res = calloc(n, sizeof(wim_resource_t));
    w->index_size = 2 * n + 1;
    w->index = calloc(w->index_size, sizeof *w->index);
    if (!w->res || !w->index) { free(tbl); goto fail; }
    for (size_t i = 0; i < n; i++) {
        const uint8_t *e = tbl + i * LOOKUP_ENTRY_SIZE;
        wim_resource_t *r = &w->res[i];
        parse_reshdr(e, r);                       /* 24 bytes */
        r->part_number = le16(e + 24);
        r->refcount    = le32(e + 26);
        memcpy(r->hash, e + 30, 20);
        size_t slot = hash_slot(w, r->hash);
        if (!w->index[slot]) w->index[slot] = i + 1;
    }
    w->nres = n;
    free(tbl);
    if (index_solid(w)) goto fail;
    load_xml(w);          /* best-effort; xml_ascii stays NULL on failure */
    return w;
fail:
    wim_close(w);
    return NULL;
}

void wim_close(wim_t *w) {
    if (!w) return;
    if (w->solid) {
        pthread_mutex_destroy(&w->solid->lock);
        free(w->solid->data);
        free(w->solid);
    }
    free(w->chunks);
    if (w->fd >= 0) close(w->fd);
    if (w->cache) {
        for (unsigned i = 0; i < WIM_READ_SETS; i++) {
            for (unsigned j = 0; j < WIM_READ_SLOTS; j++) free(w->cache[i].blocks[j].data);
            pthread_mutex_destroy(&w->cache[i].lock);
        }
        free(w->cache);
    }
    free(w->index);
    free(w->res);
    free(w->xml_ascii);
    free(w);
}

wim_comp_t wim_compression(const wim_t *w) { return w->comp; }
uint32_t   wim_chunk_size(const wim_t *w)  { return w->chunk_size; }
uint32_t   wim_image_count(const wim_t *w) { return w->image_count; }
uint32_t   wim_boot_index(const wim_t *w)  { return w->boot_index; }
size_t     wim_num_resources(const wim_t *w) { return w->nres; }
const wim_resource_t *wim_resource(const wim_t *w, size_t i) {
    return i < w->nres ? &w->res[i] : NULL;
}

const wim_resource_t *wim_metadata_resource(const wim_t *w, uint32_t image_index) {
    uint32_t seen = 0;
    for (size_t i = 0; i < w->nres; i++) {
        if (w->res[i].flags & WIM_RESHDR_METADATA) {
            if (++seen == image_index) return &w->res[i];
        }
    }
    return NULL;
}

int wim_read_uncompressed(const wim_t *w, const wim_resource_t *r, uint8_t *out) {
    if (r->flags & (WIM_RESHDR_COMPRESSED | WIM_RESHDR_SOLID)) return -1;
    if (r->size_in_wim != r->orig_size) return -1;        /* uncompressed: stored == orig */
    return wim_pread(w, out, (size_t)r->orig_size, r->offset);
}

const wim_resource_t *wim_lookup_by_hash(const wim_t *w, const uint8_t hash[20]) {
    static const uint8_t zero[20] = { 0 };
    if (memcmp(hash, zero, 20) == 0) return NULL;
    size_t entry = w->index[hash_slot(w, hash)];
    return entry ? &w->res[entry - 1] : NULL;
}

/* ---- WIM XML metadata accessors (targeted scan; no full XML parser) ---- */

/* Span of <IMAGE INDEX="idx"> ... </IMAGE> within xml_ascii; *end = the </IMAGE>
 * (or buffer end). The INDEX needle includes the closing quote so "1" != "11". */
static const char *xml_image_block(const char *xml, uint32_t idx, const char **end) {
    char needle[32];
    snprintf(needle, sizeof needle, "INDEX=\"%u\"", idx);
    const char *p = strstr(xml, needle);
    if (!p) { *end = NULL; return NULL; }
    const char *e = strstr(p, "</IMAGE>");
    *end = e ? e : (xml + strlen(xml));
    return p;
}

/* Copy the text between open..close, if it lies within [blk,end). 0/-1. */
static int xml_tag_value(const char *blk, const char *end,
                         const char *open, const char *close,
                         char *out, size_t cap) {
    if (cap == 0) return -1;                 /* keep n=cap-1 from underflowing */
    const char *a = strstr(blk, open);
    if (!a || a >= end) return -1;
    a += strlen(open);
    const char *b = strstr(a, close);
    if (!b || b > end) return -1;
    size_t n = (size_t)(b - a);
    if (n >= cap) n = cap - 1;
    memcpy(out, a, n);
    out[n] = 0;
    return 0;
}

uint32_t wim_home_arm64(const wim_t *w) {
    if (!w || !w->xml_ascii || w->image_count > w->nres || w->image_count > 1024) return 0;
    for (uint32_t i = 1; i <= w->image_count; i++) {
        const char *end, *blk = xml_image_block(w->xml_ascii, i, &end);
        char edition[64], arch[16], build[16], name[128];
        if (blk && !xml_tag_value(blk, end, "<EDITIONID>", "</EDITIONID>", edition, sizeof edition) &&
            !xml_tag_value(blk, end, "<ARCH>", "</ARCH>", arch, sizeof arch) &&
            !xml_tag_value(blk, end, "<NAME>", "</NAME>", name, sizeof name) &&
            !xml_tag_value(blk, end, "<BUILD>", "</BUILD>", build, sizeof build) &&
            !strcmp(edition, "Core") && !strcmp(arch, "12") && !strncmp(name, "Windows 11 ", 11) &&
            strspn(build, "0123456789") == strlen(build) && strtoul(build, NULL, 10) >= 22000) return i;
    }
    return 0;
}

int wim_image_default_language(const wim_t *w, uint32_t image_index, char *out, size_t cap) {
    if (!w || !w->xml_ascii || !out || cap == 0) return -1;
    const char *end;
    const char *blk = xml_image_block(w->xml_ascii, image_index, &end);
    if (!blk) return -1;
    if (xml_tag_value(blk, end, "<DEFAULT>",  "</DEFAULT>",  out, cap) == 0 && out[0]) return 0;
    if (xml_tag_value(blk, end, "<LANGUAGE>", "</LANGUAGE>", out, cap) == 0 && out[0]) return 0;
    return -1;
}

uint64_t wim_image_total_bytes(const wim_t *w, uint32_t image_index) {
    if (!w || !w->xml_ascii) return 0;
    const char *end;
    const char *blk = xml_image_block(w->xml_ascii, image_index, &end);
    if (!blk) return 0;
    char buf[32];
    if (xml_tag_value(blk, end, "<TOTALBYTES>", "</TOTALBYTES>", buf, sizeof buf) != 0) return 0;
    uint64_t v = 0;
    for (const char *s = buf; *s >= '0' && *s <= '9'; s++) v = v * 10 + (uint64_t)(*s - '0');
    return v;
}
