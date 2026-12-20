/*
 * Copyright (c) 2016-2019 François Tigeot <ftigeot@wolfpond.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef _LINUX_BITMAP_H_
#define _LINUX_BITMAP_H_

#include <linux/types.h>
#include <linux/bitops.h>
#include <linux/string.h>
#include <linux/kernel.h>

/* DragonFly x86-64 uses little-endian words. */
static inline void
bitmap_from_arr32(unsigned long *dst, const u32 *src, unsigned int bits)
{
	unsigned int words = BITS_TO_LONGS(bits);

	if (!words)
		return;
	dst[words - 1] = 0;
	memcpy(dst, src, DIV_ROUND_UP(bits, 32) * sizeof(*src));
	dst[words - 1] &= BITMAP_LAST_WORD_MASK(bits);
}

static inline bool
bitmap_intersects(const unsigned long *a, const unsigned long *b, unsigned int bits)
{
	unsigned int i, words = BITS_TO_LONGS(bits);

	for (i = 0; i < words; i++) {
		unsigned long mask = i + 1 == words ? BITMAP_LAST_WORD_MASK(bits) : ~0UL;
		if (a[i] & b[i] & mask)
			return true;
	}
	return false;
}

static inline void
bitmap_shift_right(unsigned long *dst, const unsigned long *src,
    unsigned int shift, unsigned int bits)
{
	unsigned int i, words = BITS_TO_LONGS(bits);
	unsigned int off = shift / BITS_PER_LONG, rem = shift % BITS_PER_LONG;
	unsigned long mask = BITMAP_LAST_WORD_MASK(bits);

	/* Low to high so the input and output may be the same bitmap. */
	for (i = 0; i < words; i++) {
		unsigned int j = i + off;
		unsigned long value = j < words ? src[j] : 0;

		if (j + 1 == words)
			value &= mask;
		value >>= rem;
		if (rem && j + 1 < words) {
			unsigned long high = src[j + 1];
			if (j + 2 == words)
				high &= mask;
			value |= high << (BITS_PER_LONG - rem);
		}
		dst[i] = value;
	}
}

static inline void
bitmap_or(unsigned long *dst, const unsigned long *src1,
	  const unsigned long *src2, unsigned int nbits)
{
	if (nbits <= BITS_PER_LONG) {
		*dst = *src1 | *src2;
	} else {
		int chunks = DIV_ROUND_UP(nbits, BITS_PER_LONG);

		for (int i = 0;i < chunks;i++)
			dst[i] = src1[i] | src2[i];
	}
}

static inline int
bitmap_weight(const unsigned long *bitmap, unsigned int nbits)
{
	unsigned int bit;
	unsigned int retval = 0;

	for_each_set_bit(bit, bitmap, nbits)
		retval++;
	return (retval);
}

static inline void
bitmap_copy(unsigned long *dst, const unsigned long *src, unsigned int n)
{
	memcpy(dst, src, BITS_TO_LONGS(n) * sizeof(*dst));
}

static inline bool
bitmap_andnot(unsigned long *dst, const unsigned long *a,
    const unsigned long *b, unsigned int n)
{
	unsigned long any = 0;
	unsigned int i;

	for (i = 0; i < n / BITS_PER_LONG; ++i)
		any |= dst[i] = a[i] & ~b[i];
	if (n % BITS_PER_LONG)
		any |= dst[i] = a[i] & ~b[i] & ((1UL << (n % BITS_PER_LONG)) - 1);
	return any != 0;
}

static inline void
bitmap_complement(void *d, void *s, u_int n)
{
        u_int *dst = d;
        u_int *src = s;
        u_int b;

        for (b = 0; b < n; b += 32)
                dst[b >> 5] = ~src[b >> 5];
}

#define bitmap_zalloc(nbits, flags) \
	kcalloc(BITS_TO_LONGS(nbits), sizeof(unsigned long), (flags))
#define bitmap_free(bitmap)	kfree(bitmap)

#endif	/* _LINUX_BITMAP_H_ */
