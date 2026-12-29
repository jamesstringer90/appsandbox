/*
 * wim -- Windows Imaging (WIM/ESD) read-engine.
 *
 * The squashfs.c analog: parses a .wim/.esd (both are the WIM container; .esd
 * just uses LZMS solid compression), enumerates its resource/offset (lookup)
 * table, and streams decompressed file data out to the NTFS writer. Supports
 * all Win11 image variants: XPRESS + LZX (non-solid, install.wim) and LZMS
 * (solid, install.esd).
 *
 * A WIM is: a 208-byte header -> an offset/lookup table of 50-byte entries
 * (each a resource header + part + refcount + SHA-1 of the *uncompressed*
 * bytes) -> per-image METADATA resources (a security table + a DIRENTRY tree)
 * -> the file data resources. Resources are stored in 32768-byte chunks (or
 * LZMS solid blocks) with a chunk-offset/size table.
 */
#ifndef ASB_WIM_H
#define ASB_WIM_H

#include <stdint.h>
#include <stddef.h>

typedef enum { WIM_COMP_NONE = 0, WIM_COMP_XPRESS, WIM_COMP_LZX, WIM_COMP_LZMS } wim_comp_t;

/* Resource header (reshdr) flags. */
#define WIM_RESHDR_FREE     0x01
#define WIM_RESHDR_METADATA 0x02
#define WIM_RESHDR_COMPRESSED 0x04
#define WIM_RESHDR_SPANNED  0x08
#define WIM_RESHDR_SOLID    0x10

typedef struct {
    uint64_t size_in_wim;   /* stored (possibly compressed) size in the WIM file */
    uint64_t offset;        /* byte offset of the resource within the WIM */
    uint64_t orig_size;     /* uncompressed size */
    uint8_t  flags;         /* WIM_RESHDR_* */
    uint16_t part_number;
    uint32_t refcount;
    uint8_t  hash[20];      /* SHA-1 of the uncompressed resource (0 = none) */
} wim_resource_t;

typedef struct wim wim_t;

typedef struct {
    uint64_t start, file_offset;
    uint32_t size, stored;
} wim_solid_chunk_t;

size_t wim_solid_count(const wim_t *w);
const wim_solid_chunk_t *wim_solid_chunk(const wim_t *w, size_t index);
size_t wim_solid_find(const wim_t *w, uint64_t offset);
int wim_solid_decode(const wim_t *w, size_t index, uint8_t *out);
int wim_solid_read(const wim_t *w, const wim_resource_t *r, uint8_t *out);
uint32_t wim_home_arm64(const wim_t *w);

wim_t      *wim_open(const char *path);
void        wim_close(wim_t *w);

wim_comp_t  wim_compression(const wim_t *w);
uint32_t    wim_chunk_size(const wim_t *w);   /* 32768 typical; LZMS solid larger */
uint32_t    wim_image_count(const wim_t *w);
uint32_t    wim_boot_index(const wim_t *w);

size_t                 wim_num_resources(const wim_t *w);
const wim_resource_t  *wim_resource(const wim_t *w, size_t i);

/* The METADATA resource for a 1-based image index (NULL if out of range). */
const wim_resource_t  *wim_metadata_resource(const wim_t *w, uint32_t image_index);
/* Find a file-data resource by its uncompressed SHA-1 (NULL if absent). */
const wim_resource_t  *wim_lookup_by_hash(const wim_t *w, const uint8_t hash[20]);

/* The raw fd + a pread helper, used by the resource/chunk reader (resource.c). */
int wim_pread(const wim_t *w, void *buf, size_t len, uint64_t off);

/* Read a fully-UNCOMPRESSED resource (flags lacks WIM_RESHDR_COMPRESSED) into
 * `out` (must hold orig_size bytes). Returns 0/-1. Compressed resources go
 * through the chunk reader + decompressors (resource.c). */
int wim_read_uncompressed(const wim_t *w, const wim_resource_t *r, uint8_t *out);

int wim_read_resource(const wim_t *w, const wim_resource_t *r, uint8_t *out);

/* ---- WIM XML metadata (the rhXmlData resource @ header 0x48) ----
 * The WIM carries a UTF-16LE XML blob describing each image. These read it for
 * the build: the install image's default UI language (for the unattend locale)
 * and its uncompressed byte total (for a real apply-progress denominator). */

/* Default UI language (BCP-47, e.g. "en-US") of <IMAGE INDEX=image_index>, from
 * <WINDOWS><LANGUAGES><DEFAULT> (falls back to the first <LANGUAGE>). Writes a
 * NUL-terminated tag into out. Returns 0 on success, -1 if absent/unparsable. */
int      wim_image_default_language(const wim_t *w, uint32_t image_index, char *out, size_t cap);

/* Uncompressed total bytes of <IMAGE INDEX=image_index> (<TOTALBYTES> inside the
 * image element). Returns 0 if absent. */
uint64_t wim_image_total_bytes(const wim_t *w, uint32_t image_index);

#endif /* ASB_WIM_H */
