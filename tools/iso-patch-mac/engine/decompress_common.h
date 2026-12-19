/*
 * decompress_common -- shared primitives for the WIM codecs (xpress.c, lzx.c):
 * a 16-bit-little-endian, MSB-first input bitstream and a
 * canonical-Huffman decode table, as required by the LZX/XPRESS bitstream
 * format. See docs/appsandbox/codecs/lzx.md.
 */
#ifndef ASB_DECOMPRESS_COMMON_H
#define ASB_DECOMPRESS_COMMON_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ---- input bitstream: 16-bit LE coding units, bits consumed MSB-first ---- */
typedef struct {
    uint32_t       bitbuf;     /* left-justified: next bit to read is bit 31 */
    unsigned       bitsleft;
    const uint8_t *next;
    const uint8_t *end;
} bitstream_t;

static inline void bs_init(bitstream_t *bs, const uint8_t *p, size_t n) {
    bs->bitbuf = 0; bs->bitsleft = 0; bs->next = p; bs->end = p + n;
}
/* Ensure >= n bits are available (n <= 17). Missing input reads as zero. */
static inline void bs_ensure(bitstream_t *bs, unsigned n) {
    if (bs->bitsleft >= n) return;
    if ((size_t)(bs->end - bs->next) >= 2) {
        bs->bitbuf |= (uint32_t)(bs->next[0] | ((uint32_t)bs->next[1] << 8)) << (16 - bs->bitsleft);
        bs->next += 2; bs->bitsleft += 16;
        if (n == 17 && bs->bitsleft < 17) {
            if ((size_t)(bs->end - bs->next) >= 2) {
                bs->bitbuf |= (uint32_t)(bs->next[0] | ((uint32_t)bs->next[1] << 8)) << (16 - bs->bitsleft);
                bs->next += 2; bs->bitsleft += 16;
            } else { bs->bitsleft = 32; }
        }
    } else { bs->bitsleft = 32; }   /* exhausted: treat remaining as zero */
}
static inline uint32_t bs_peek(const bitstream_t *bs, unsigned n) {
    return n ? (bs->bitbuf >> (32 - n)) : 0;
}
static inline void bs_remove(bitstream_t *bs, unsigned n) {
    bs->bitbuf <<= n; bs->bitsleft -= n;
}
static inline uint32_t bs_read(bitstream_t *bs, unsigned n) {
    bs_ensure(bs, n); uint32_t v = bs_peek(bs, n); bs_remove(bs, n); return v;
}
static inline void bs_align(bitstream_t *bs) { bs->bitbuf = 0; bs->bitsleft = 0; }
static inline uint32_t bs_read_u32(bitstream_t *bs) {
    if ((size_t)(bs->end - bs->next) < 4) return 0;
    uint32_t v = bs->next[0] | ((uint32_t)bs->next[1] << 8) |
                 ((uint32_t)bs->next[2] << 16) | ((uint32_t)bs->next[3] << 24);
    bs->next += 4; return v;
}
static inline unsigned bs_bytes_left(const bitstream_t *bs) {
    return (unsigned)(bs->end - bs->next);
}

#define HUFF_ROOT_BITS 10
#define HUFF_MAX_BITS 16
#define HUFF_MAX_SYMS 512

typedef struct {
    uint16_t table[1u << HUFF_ROOT_BITS];
    uint16_t symbols[HUFF_MAX_SYMS];
    unsigned limit[HUFF_MAX_BITS + 1];
    unsigned symbol_end[HUFF_MAX_BITS + 1];
    unsigned bits, max_len;
} huff_t;

static inline int huff_build(huff_t *h, const uint8_t *lens, unsigned n, unsigned max_len) {
    if (n > HUFF_MAX_SYMS || !max_len || max_len > HUFF_MAX_BITS) return -1;
    unsigned counts[HUFF_MAX_BITS + 1] = { 0 };
    unsigned longest = 1;
    for (unsigned s = 0; s < n; s++) {
        unsigned len = lens[s];
        if (len > max_len) return -1;
        if (len > longest) longest = len;
        counts[len]++;
    }
    h->max_len = max_len;
    h->bits = longest < HUFF_ROOT_BITS ? longest : HUFF_ROOT_BITS;
    unsigned next[HUFF_MAX_BITS + 1], code = 0, count = 0;
    for (unsigned len = 1; len <= max_len; len++) {
        code <<= 1;
        if (code + counts[len] > (1u << len)) return -1;
        if (len <= h->bits) {
            next[len] = code;
        } else {
            next[len] = count;
            count += counts[len];
            h->limit[len] = code + counts[len];
            h->symbol_end[len] = count;
        }
        code += counts[len];
        if (len == h->bits)
            memset(h->table + code, 0, ((1u << len) - code) * sizeof *h->table);
    }
    for (unsigned s = 0; s < n; s++) {
        unsigned len = lens[s];
        if (!len) continue;
        unsigned i = next[len]++;
        if (len > h->bits) {
            h->symbols[i] = (uint16_t)s;
        } else {
            unsigned width = 1u << (h->bits - len);
            uint16_t entry = (uint16_t)((s << 5) | len);
            for (unsigned k = 0; k < width; k++) h->table[i * width + k] = entry;
        }
    }
    return 0;
}

static inline unsigned huff_decode(bitstream_t *bs, const huff_t *h) {
    bs_ensure(bs, h->max_len);
    unsigned value = h->table[bs_peek(bs, h->bits)];
    if (value) {
        bs_remove(bs, value & 31);
        return value >> 5;
    }
    for (unsigned len = h->bits + 1; len <= h->max_len; len++) {
        unsigned code = bs_peek(bs, len);
        if (code < h->limit[len]) {
            bs_remove(bs, len);
            return h->symbols[h->symbol_end[len] - (h->limit[len] - code)];
        }
    }
    return 0;
}

/* Overlap-safe LZ copy (offset may be < len). */
static inline void lz_copy(uint8_t *out, uint32_t off, uint32_t len) {
    const uint8_t *src = out - off;
    for (uint32_t i = 0; i < len; i++) out[i] = src[i];
}

#endif /* ASB_DECOMPRESS_COMMON_H */
