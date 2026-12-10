#define XXH_INLINE_ALL
#include "xxhash.h"
extern "C" __attribute__((visibility("hidden")))
XXH128_hash_t asb_shader_bytecode_hash128(const char *p, unsigned aligned_len) {
    return XXH3_128bits(p, aligned_len);
}
