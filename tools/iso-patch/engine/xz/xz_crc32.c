// SPDX-License-Identifier: 0BSD

/*
 * CRC32 using the polynomial from IEEE-802.3
 *
 * Authors: Lasse Collin <lasse.collin@tukaani.org>
 *          Igor Pavlov <https://7-zip.org/>
 */

/*
 * This is not the fastest implementation, but it is pretty compact.
 * The fastest versions of xz_crc32() on modern CPUs without hardware
 * accelerated CRC instruction are 3-5 times as fast as this version,
 * but they are bigger and use more memory for the lookup table.
 */

#include "xz_private.h"
#if defined(_M_ARM64)
#   include <windows.h>
#   include <intrin.h>
#elif defined(_M_X64)
#   include <intrin.h>
#   include <wmmintrin.h>
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32) && defined(__AARCH64EL__)
#   include <arm_acle.h>
#   define XZ_ARM_CRC32
#endif

/*
 * STATIC_RW_DATA is used in the pre-boot environment on some architectures.
 * See <linux/decompress/mm.h> for details.
 */
#ifndef STATIC_RW_DATA
#	define STATIC_RW_DATA static
#endif

STATIC_RW_DATA uint32_t xz_crc32_table[256];

#if defined(_M_ARM64) || defined(_M_X64)
STATIC_RW_DATA bool xz_crc32_accelerated;
#endif

XZ_EXTERN void xz_crc32_init(void)
{
	const uint32_t poly = 0xEDB88320;

	uint32_t i;
	uint32_t j;
	uint32_t r;

	for (i = 0; i < 256; ++i) {
		r = i;
		for (j = 0; j < 8; ++j)
			r = (r >> 1) ^ (poly & ~((r & 1) - 1));

		xz_crc32_table[i] = r;
	}

#if defined(_M_ARM64)
	xz_crc32_accelerated = IsProcessorFeaturePresent(PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE) != 0;
#elif defined(_M_X64)
	int cpu[4];
	__cpuid(cpu, 1);
	xz_crc32_accelerated = (cpu[2] & (1 << 1)) != 0;
#endif
}

static inline uint32_t crc32_bytes(const uint8_t *buf, size_t size, uint32_t crc)
{
	while (size != 0) {
		crc = xz_crc32_table[*buf++ ^ (crc & 0xFF)] ^ (crc >> 8);
		--size;
	}
	return crc;
}

XZ_EXTERN uint32_t xz_crc32(const uint8_t *buf, size_t size, uint32_t crc)
{
	crc = ~crc;

#if defined(_M_ARM64) || defined(_M_X64)
	if (!xz_crc32_accelerated)
		return ~crc32_bytes(buf, size, crc);
#endif

#if defined(_M_ARM64) || defined(XZ_ARM_CRC32)
	while (size >= sizeof(uint64_t)) {
		uint64_t word;
		memcpy(&word, buf, sizeof(word));
		crc = __crc32d(crc, word);
		buf += sizeof(word);
		size -= sizeof(word);
	}
#elif defined(_M_X64)
	if (size >= 32) {
		const __m128i fold128 = _mm_set_epi64x(0xccaa009e, 0x1751997d0);
		__m128i block = _mm_xor_si128(_mm_loadu_si128((const __m128i *)buf),
		                              _mm_cvtsi32_si128((int)crc));
		buf += 16;
		size -= 16;
		do {
			__m128i lo = _mm_clmulepi64_si128(block, fold128, 0x00);
			__m128i hi = _mm_clmulepi64_si128(block, fold128, 0x11);
			block = _mm_xor_si128(_mm_xor_si128(lo, hi),
			                      _mm_loadu_si128((const __m128i *)buf));
			buf += 16;
			size -= 16;
		} while (size >= 16);
		crc = crc32_bytes((const uint8_t *)&block, sizeof(block), 0);
	}
#endif
	return ~crc32_bytes(buf, size, crc);
}
