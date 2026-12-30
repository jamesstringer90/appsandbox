#include "lzms.h"
#include "decompress_common.h"
#include <stdlib.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

typedef struct {
    huff_t tree;
    uint16_t freq[HUFF_MAX_SYMS];
    unsigned count, interval, left;
} alphabet_t;

typedef struct {
    uint32_t base;
    unsigned bits;
} slot_t;

typedef struct {
    uint32_t code, range;
    const uint8_t *front, *end, *start, *back;
    uint64_t bitbuf;
    unsigned bitsleft;
    unsigned state[8];
    uint64_t history[8][64];
    int failed;
} decoder_t;

static unsigned make_slots(slot_t *slots, const uint8_t *counts, uint32_t limit) {
    unsigned n = 0;
    uint32_t base = 1;
    for (unsigned bits = 0; bits <= 30; bits++) {
        for (unsigned j = 0; j < counts[bits]; j++) {
            slots[n++] = (slot_t){base, bits};
            base += 1u << bits;
            if (base > limit) return n;
        }
    }
    return n;
}

static __attribute__((noinline)) int rebuild(alphabet_t *a) {
    uint16_t positions[2050] = {0}, parent[2 * HUFF_MAX_SYMS], order[HUFF_MAX_SYMS];
    unsigned weight[2 * HUFF_MAX_SYMS];
    uint8_t depths[2 * HUFF_MAX_SYMS], lens[HUFF_MAX_SYMS];
    unsigned n = a->count, max = 0;
    if (n < 2) return -1;
    for (unsigned i = 0; i < n; i++) {
        unsigned f = a->freq[i];
        if (f >= 2050) return -1;
        positions[f]++;
        if (max < f) max = f;
    }
    for (unsigned f = 1; f <= max; f++) positions[f] += positions[f-1];
    for (unsigned i = n; i--;) {
        unsigned f = a->freq[i];
        order[--positions[f]] = (uint16_t)i;
        weight[positions[f]] = f;
        a->freq[i] = (uint16_t)(1 + f / 2);
    }
    unsigned leaf = 0, branch = n;
    for (unsigned i = n; i < 2*n-1; i++) {
        weight[i] = 0;
        for (int j = 0; j < 2; j++) {
            unsigned child = leaf < n && (branch == i || weight[leaf] <= weight[branch]) ? leaf++ : branch++;
            parent[child] = (uint16_t)i;
            weight[i] += weight[child];
        }
    }
    depths[2*n-2] = 0;
    for (unsigned i = 2*n-2; i--;) {
        depths[i] = depths[parent[i]] + 1;
        if (i < n) lens[order[i]] = depths[i];
    }
    a->left = a->interval;
    return huff_build(&a->tree, lens, n, 15);
}

static void init_alphabet(alphabet_t *a, unsigned n, unsigned interval) {
    a->count = n;
    a->interval = interval;
    a->left = 0;
    for (unsigned i = 0; i < n; i++) a->freq[i] = 1;
}

static inline unsigned decision(decoder_t *d, unsigned context) {
    unsigned s = d->state[context];
    uint64_t *history = &d->history[context][s];
    unsigned zero = 64 - __builtin_popcountll(*history);
    if (d->range < 65536) {
        if (d->front == d->end) { d->failed = 1; return 0; }
        d->range <<= 16;
        d->code = (d->code << 16) | d->front[0] | (d->front[1] << 8);
        d->front += 2;
    }
    uint32_t split = (d->range >> 6) * (zero == 0 ? 1 : zero > 63 ? 63 : zero);
    unsigned bit = d->code >= split;
    d->range = bit ? d->range - split : split;
    d->code -= bit ? split : 0;
    *history = (*history << 1) | bit;
    d->state[context] = (s * 2 + bit) & (context == 0 ? 15 : context == 1 ? 31 : 63);
    return bit;
}

static inline __attribute__((always_inline)) void fill(decoder_t *d, unsigned need) {
    if (d->bitsleft >= need) return;
    if (d->back - d->start >= 4) {
        uint32_t pair;
        d->back -= 4;
        memcpy(&pair, d->back, sizeof pair);
        d->bitbuf |= (uint64_t)pair << (32 - d->bitsleft);
        d->bitsleft += 32;
    } else if (d->back != d->start) {
        d->back -= 2;
        uint16_t word = d->back[0] | (d->back[1] << 8);
        d->bitbuf |= (uint64_t)word << (48 - d->bitsleft);
        d->bitsleft += 16;
    }
}

static inline __attribute__((always_inline)) unsigned symbol(decoder_t *d, alphabet_t *a) {
    if (__builtin_expect(!a->left, 0) && rebuild(a)) { d->failed = 1; return 0; }
    fill(d, 15);
    if (d->bitsleft < 15) { d->failed = 1; return 0; }
    bitstream_t bits = {.bitbuf = (uint32_t)(d->bitbuf >> 32), .bitsleft = 32};
    unsigned s = huff_decode(&bits, &a->tree);
    d->bitbuf <<= 32 - bits.bitsleft;
    d->bitsleft -= 32 - bits.bitsleft;
    a->freq[s]++;
    a->left--;
    return s;
}

static inline __attribute__((always_inline)) unsigned number(decoder_t *d, alphabet_t *a, const slot_t *slots) {
    slot_t slot = slots[symbol(d,a)];
    if (!slot.bits) return slot.base;
    fill(d, slot.bits);
    if (d->bitsleft < slot.bits) { d->failed = 1; return 0; }
    unsigned value = (unsigned)(d->bitbuf >> (64 - slot.bits));
    d->bitbuf <<= slot.bits;
    d->bitsleft -= slot.bits;
    return slot.base + value;
}

static int undo_filter(uint8_t *data, int size) {
    int *seen = malloc(65536 * sizeof(*seen));
    if (!seen) return -1;
    for (int k = 0; k < 65536; k++) seen[k] = -65536;
    int recent = -1024;
    for (int i = 1; i < size-16; i++) {
#if defined(__aarch64__)
        uint8x16_t bytes = vld1q_u8(data+i);
        uint8x16_t next = vld1q_u8(data+i+1);
        uint8x16_t calls = vceqq_u8(vandq_u8(bytes, vdupq_n_u8(0xfe)), vdupq_n_u8(0xe8));
        uint8x16_t rex = vceqq_u8(vandq_u8(bytes, vdupq_n_u8(0xfb)), vdupq_n_u8(0x48));
        uint8x16_t indirect = vandq_u8(vceqq_u8(bytes, vdupq_n_u8(0xff)), vceqq_u8(next, vdupq_n_u8(0x15)));
        uint8x16_t locked = vandq_u8(vceqq_u8(bytes, vdupq_n_u8(0xf0)), vceqq_u8(next, vdupq_n_u8(0x83)));
        uint8x16_t candidates = vorrq_u8(vorrq_u8(calls, rex), vorrq_u8(indirect, locked));
        uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(candidates), 4)), 0);
        if (!mask) { i += 15; continue; }
        i += __builtin_ctzll(mask) / 4;
        if (i >= size-16) break;
#endif
        uint8_t *p = data + i;
        int op;
        switch (*p) {
            case 0xe9: i += 4; continue;
            case 0xe8: op = 1; break;
            case 0xff: if (p[1] != 0x15) continue; op = 2; break;
            case 0xf0: if (p[1] != 0x83 || p[2] != 5) continue; op = 3; break;
            case 0x48: case 0x4c:
                if ((p[2] & 7) != 5) continue;
                if (p[1] != 0x8d && !(*p == 0x48 && p[1] == 0x8b && p[2] < 16)) continue;
                op = 3;
                break;
            default: continue;
        }
        uint32_t v;
        memcpy(&v,p+op,4);
        if (i - recent <= (op == 1 ? 511 : 1023)) {
            v -= i;
            memcpy(p+op,&v,4);
        }
        uint16_t id = (uint16_t)(i+v);
        i += op + 3;
        if (i - seen[id] <= 65535) recent = i;
        seen[id] = i;
    }
    free(seen);
    return 0;
}

int lzms_decompress(const void *in, size_t in_size, void *out, size_t out_size) {
    static const uint8_t distances[31] = {8,0,9,7,10,15,15,20,20,30,33,40,42,45,60,73,80,85,95,105,6,[30]=1};
    static const uint8_t lengths[31] = {26,4,6,4,5,2,1,1,1,1,1,[16]=1,[30]=1};
    if (in_size < 4 || (in_size & 1) || !out_size || out_size > (1u<<26)) return -1;
    const uint8_t *src = in;
    uint8_t *dst = out;
    decoder_t d = {.range = UINT32_MAX, .front = src+4, .end = src+in_size,
                   .start = src, .back = src+in_size};
    d.code = ((uint32_t)src[1]<<24) | (src[0]<<16) | (src[3]<<8) | src[2];
    for (unsigned i = 0; i < 8; i++)
        for (unsigned j = 0; j < 64; j++) d.history[i][j] = 0x55555555;
    slot_t dist[HUFF_MAX_SYMS], len[54];
    unsigned n = make_slots(dist,distances,(uint32_t)out_size-1);
    alphabet_t literals, sizes, offsets[2], powers;
    init_alphabet(&literals,256,1024);
    init_alphabet(&sizes,make_slots(len,lengths,UINT32_MAX),512);
    init_alphabet(&powers,8,512);
    init_alphabet(&offsets[0],n,1024);
    init_alphabet(&offsets[1],n,1024);
    typedef struct { unsigned raw, stride; } match_t;
    match_t queue[2][4];
    for (unsigned k = 0; k < 4; k++) {
        queue[0][k] = (match_t){k+1,0};
        queue[1][k] = (match_t){k+1,1};
    }
    int previous = -1;
    for (size_t pos = 0; pos < out_size;) {
        if (d.failed) return -1;
        if (!decision(&d,0)) {
            dst[pos++] = (uint8_t)symbol(&d,&literals);
            previous = -1;
            continue;
        }
        int delta = decision(&d,1);
        unsigned ctx = 2 + 3 * delta;
        match_t *q = queue[delta], m;
        unsigned index = 3;
        if (decision(&d,ctx)) {
            index = (previous == delta);
            if (decision(&d,ctx+1)) index += 1 + decision(&d,ctx+2);
            m = q[index];
        } else {
            m.stride = delta ? 1u << symbol(&d,&powers) : 0;
            m.raw = number(&d,&offsets[delta],dist);
        }
        while (index) { q[index] = q[index-1]; index--; }
        q[0] = m;
        previous = delta;
        size_t off = (size_t)m.raw * (delta ? m.stride : 1);
        unsigned count = number(&d,&sizes,len);
        if (d.failed || off + m.stride > pos || count > out_size-pos) return -1;
        if (!delta) {
            if (off >= 8 && out_size-pos-count >= 7) {
                unsigned i = 0;
                do {
                    memcpy(dst+pos+i, dst+pos+i-off, 8);
                    i += 8;
                } while (i < count);
            } else if (off == 1) {
                memset(dst+pos, dst[pos-1], count);
            } else {
                lz_copy(dst+pos, (uint32_t)off, count);
            }
        } else {
            for (size_t i = pos; i < pos+count; i++)
                dst[i] = dst[i-off] + dst[i-m.stride] - dst[i-off-m.stride];
        }
        pos += count;
    }
    return d.failed ? -1 : undo_filter(dst,(int)out_size);
}
