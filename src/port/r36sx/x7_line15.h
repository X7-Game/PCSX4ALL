/*
 * PS1 15-bit pixels (bits 0-4 red, 5-9 green, 10-14 blue, 15 the mask bit)
 * to the screen's RGB565 or BGR565, one pixel or two packed in 32 bits.
 * Its own header so a test program can check the line loop against the
 * plain C conversion.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef X7_LINE15_H
#define X7_LINE15_H

#include <stdint.h>

#define RGB565(p)   ((((p) & 0x1f) << 11) | (((p) & 0x3e0) << 1) | (((p) >> 10) & 0x1f))
#define BGR565(p)   ((((p) & 0x7fe0) << 1) | ((p) & 0x1f))
#define RGB565X2(c) ((((c) & 0x001f001fu) << 11) | (((c) & 0x03e003e0u) << 1) | (((c) >> 10) & 0x001f001fu))
#define BGR565X2(c) ((((c) & 0x7fe07fe0u) << 1) | ((c) & 0x001f001fu))

/* Two pixels to RGB565. With the DSP ASE rev 2 (the 74Kc has it), the
 * halfword shifts drop what leaves each half: red needs no mask, and blue
 * comes from shifting the green-and-blue word right again, which also
 * drops the mask bit. 6 operations instead of 8. */
static inline uint32_t x7_rgb565x2(uint32_t c)
{
#if defined(__mips_dspr2)
	uint32_t r, t, b;

	__asm__ ("shll.ph %0, %1, 11" : "=r"(r) : "r"(c));
	__asm__ ("shll.ph %0, %1, 1" : "=r"(t) : "r"(c));
	__asm__ ("shrl.ph %0, %1, 11" : "=r"(b) : "r"(t));
	return r | (t & 0x07c007c0u) | b;
#else
	return RGB565X2(c);
#endif
}

/* Two pixels to BGR565: the blue and green bits move up one, red stays. */
static inline uint32_t x7_bgr565x2(uint32_t c)
{
	return BGR565X2(c);
}

/* n words (2n pixels) from s to the screen at d. The source is read once,
 * so each 32-byte cache line is prefetched pf_words ahead.
 *
 * Each word is loaded, converted and stored before the next one is loaded:
 * the 8-word loop GCC made from loading all 8 words first ran out of
 * registers and spilled to the stack (15.6 instructions a word). The empty
 * asm after each load keeps GCC's scheduler from hoisting the next loads
 * above it again. */
#define X7_LINE15_STEP(conv, k) do {				\
	uint32_t v_ = s[k];					\
	__asm__ ("" : "+r"(v_) : : "memory");			\
	d[k] = conv(v_);					\
} while (0)

#define X7_LINE15_LOOP(conv) do {				\
	for (; n >= 8; n -= 8, s += 8, d += 8) {		\
		__builtin_prefetch(s + pf_words);		\
		X7_LINE15_STEP(conv, 0); X7_LINE15_STEP(conv, 1); \
		X7_LINE15_STEP(conv, 2); X7_LINE15_STEP(conv, 3); \
		X7_LINE15_STEP(conv, 4); X7_LINE15_STEP(conv, 5); \
		X7_LINE15_STEP(conv, 6); X7_LINE15_STEP(conv, 7); \
	}							\
	for (; n > 0; n--, s++, d++)				\
		*d = conv(*s);					\
} while (0)

static inline void x7_line15_words(volatile uint32_t *d, const uint32_t *s,
				   int n, int bgr, int pf_words)
{
	if (bgr)
		X7_LINE15_LOOP(x7_bgr565x2);
	else
		X7_LINE15_LOOP(x7_rgb565x2);
}

#endif
