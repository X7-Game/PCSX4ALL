/***************************************************************************
*   Copyright (C) 2010 PCSX4ALL Team                                      *
*   Copyright (C) 2010 Unai                                               *
*   Copyright (C) 2016 Senquack (dansilsby <AT> gmail <DOT> com)          *
*                                                                         *
*   This program is free software; you can redistribute it and/or modify  *
*   it under the terms of the GNU General Public License as published by  *
*   the Free Software Foundation; either version 2 of the License, or     *
*   (at your option) any later version.                                   *
*                                                                         *
*   This program is distributed in the hope that it will be useful,       *
*   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
*   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
*   GNU General Public License for more details.                          *
*                                                                         *
*   You should have received a copy of the GNU General Public License     *
*   along with this program; if not, write to the                         *
*   Free Software Foundation, Inc.,                                       *
*   51 Franklin Street, Fifth Floor, Boston, MA 02111-1307 USA.           *
***************************************************************************/

///////////////////////////////////////////////////////////////////////////////
// Inner loop driver instantiation file

///////////////////////////////////////////////////////////////////////////////
//  Option Masks (CF template paramter)
// Texel prefetch distance in pixels for textured polygon spans (0: off)
#ifndef GPU_UNAI_TEX_PREFETCH
#define GPU_UNAI_TEX_PREFETCH 0
#endif

#define  CF_LIGHT     ((CF>> 0)&1) // Lighting
#define  CF_BLEND     ((CF>> 1)&1) // Blending
#define  CF_MASKCHECK ((CF>> 2)&1) // Mask bit check
#define  CF_BLENDMODE ((CF>> 3)&3) // Blend mode   0..3
#define  CF_TEXTMODE  ((CF>> 5)&3) // Texture mode 1..3 (0: texturing disabled)
#define  CF_GOURAUD   ((CF>> 7)&1) // Gouraud shading
#define  CF_MASKSET   ((CF>> 8)&1) // Mask bit set
#define  CF_DITHER    ((CF>> 9)&1) // Dithering
#define  CF_BLITMASK  ((CF>>10)&1) // X7 Game half-width: one pixel is worked
                                   //  out for two columns (it was the
                                   //  blit_mask check: pixels that a simple
                                   //  downscaler drops were not drawn)

#ifdef __arm__
#ifndef ENABLE_GPU_ARMV7
/* ARMv5 */
#include "gpu_inner_blend_arm5.h"
#else
/* ARMv7 optimized */
#include "gpu_inner_blend_arm7.h"
#endif
#else
#include "gpu_inner_blend.h"
#endif

#include "gpu_inner_quantization.h"
#include "gpu_inner_light.h"

// If defined, Gouraud colors are fixed-point 5.11, otherwise they are 8.16
// This is only for debugging/verification of low-precision colors in C.
// Low-precision Gouraud is intended for use by SIMD-optimized inner drivers
// which get/use Gouraud colors in SIMD registers.
//#define GPU_GOURAUD_LOW_PRECISION

// How many bits of fixed-point precision GouraudColor uses
#ifdef GPU_GOURAUD_LOW_PRECISION
#define GPU_GOURAUD_FIXED_BITS 11
#else
#define GPU_GOURAUD_FIXED_BITS 16
#endif

// Used to pass Gouraud colors to gpuPixelSpanFn() (lines)
struct GouraudColor {
#ifdef GPU_GOURAUD_LOW_PRECISION
	uint16_t r, g, b;
	int16_t r_incr, g_incr, b_incr;
#else
	uint32_t r, g, b;
	int32_t r_incr, g_incr, b_incr;
#endif
};

static inline uint16_t gpuGouraudColor15bpp(uint32_t r, uint32_t g, uint32_t b)
{
	r >>= GPU_GOURAUD_FIXED_BITS;
	g >>= GPU_GOURAUD_FIXED_BITS;
	b >>= GPU_GOURAUD_FIXED_BITS;

#ifndef GPU_GOURAUD_LOW_PRECISION
	// High-precision Gouraud colors are 8-bit + fractional
	r >>= 3;  g >>= 3;  b >>= 3;
#endif

	return r | (g << 5) | (b << 10);
}

///////////////////////////////////////////////////////////////////////////////
//  GPU Pixel span operations generator gpuPixelSpanFn<>
//  Oct 2016: Created/adapted from old gpuPixelFn by senquack:
//  Original gpuPixelFn was used to draw lines one pixel at a time. I wrote
//  new line algorithms that draw lines using horizontal/vertical/diagonal
//  spans of pixels, necessitating new pixel-drawing function that could
//  not only render spans of pixels, but gouraud-shade them as well.
//  This speeds up line rendering and would allow tile-rendering (untextured
//  rectangles) to use the same set of functions. Since tiles are always
//  monochrome, they simply wouldn't use the extra set of 32 gouraud-shaded
//  gpuPixelSpanFn functions (TODO?).
//
// NOTE: While the PS1 framebuffer is 16 bit, we use 8-bit pointers here,
//       so that pDst can be incremented directly by 'incr' parameter
//       without having to shift it before use.
template<int CF>
static uint8_t* gpuPixelSpanFn(uint8_t* pDst, uintptr_t data, ptrdiff_t incr, size_t len)
{
	// Blend func can save an operation if it knows uSrc MSB is
	//  unset. For untextured prims, this is always true.
	const uint_fast8_t skip_uSrc_mask = true;

	uint16_t col;
	struct GouraudColor * gcPtr;
	uint32_t r, g, b;
	int32_t r_incr, g_incr, b_incr;

	if (CF_GOURAUD) {
		gcPtr = (GouraudColor*)data;
		r = gcPtr->r;  r_incr = gcPtr->r_incr;
		g = gcPtr->g;  g_incr = gcPtr->g_incr;
		b = gcPtr->b;  b_incr = gcPtr->b_incr;
	} else {
		col = (uint16_t)data;
	}

	do {
		if (!CF_GOURAUD)
		{   // NO GOURAUD
			if (!CF_MASKCHECK && !CF_BLEND) {
				if (CF_MASKSET) { *(uint16_t*)pDst = col | 0x8000; }
				else            { *(uint16_t*)pDst = col;          }
			} else if (CF_MASKCHECK && !CF_BLEND) {
				if (!(*(uint16_t*)pDst & 0x8000)) {
					if (CF_MASKSET) { *(uint16_t*)pDst = col | 0x8000; }
					else            { *(uint16_t*)pDst = col;          }
				}
			} else {
				uint16_t uDst = *(uint16_t*)pDst;
				if (CF_MASKCHECK) { if (uDst & 0x8000) goto endpixel; }

				uint16_t uSrc = col;

				if (CF_BLEND)
					uSrc = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst);

				if (CF_MASKSET) { *(uint16_t*)pDst = uSrc | 0x8000; }
				else            { *(uint16_t*)pDst = uSrc;          }
			}

		} else
		{   // GOURAUD

			if (!CF_MASKCHECK && !CF_BLEND) {
				col = gpuGouraudColor15bpp(r, g, b);
				if (CF_MASKSET) { *(uint16_t*)pDst = col | 0x8000; }
				else            { *(uint16_t*)pDst = col;          }
			} else if (CF_MASKCHECK && !CF_BLEND) {
				col = gpuGouraudColor15bpp(r, g, b);
				if (!(*(uint16_t*)pDst & 0x8000)) {
					if (CF_MASKSET) { *(uint16_t*)pDst = col | 0x8000; }
					else            { *(uint16_t*)pDst = col;          }
				}
			} else {
				uint16_t uDst = *(uint16_t*)pDst;
				if (CF_MASKCHECK) { if (uDst & 0x8000) goto endpixel; }
				col = gpuGouraudColor15bpp(r, g, b);

				uint16_t uSrc = col;

				// Blend func can save an operation if it knows uSrc MSB is
				//  unset. For untextured prims, this is always true.
				const uint_fast8_t skip_uSrc_mask = true;

				if (CF_BLEND)
					uSrc = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst);

				if (CF_MASKSET) { *(uint16_t*)pDst = uSrc | 0x8000; }
				else            { *(uint16_t*)pDst = uSrc;          }
			}
		}

endpixel:
		if (CF_GOURAUD) {
			r += r_incr;
			g += g_incr;
			b += b_incr;
		}
		pDst += incr;
	} while (len-- > 1);

	// Note from senquack: Normally, I'd prefer to write a 'do {} while (--len)'
	//  loop, or even a for() loop, however, on MIPS platforms anything but the
	//  'do {} while (len-- > 1)' tends to generate very unoptimal asm, with
	//  many unneeded MULs/ADDs/branches at the ends of these functions.
	//  If you change the loop structure above, be sure to compare the quality
	//  of the generated code!!

	if (CF_GOURAUD) {
		gcPtr->r = r;
		gcPtr->g = g;
		gcPtr->b = b;
	}
	return pDst;
}

static uint8_t* PixelSpanNULL(uint8_t* pDst, uintptr_t data, ptrdiff_t incr, size_t len)
{
	#ifdef ENABLE_GPU_LOG_SUPPORT
		fprintf(stdout,"PixelSpanNULL()\n");
	#endif
	return pDst;
}

///////////////////////////////////////////////////////////////////////////////
//  PixelSpan (lines) innerloops driver
typedef uint8_t* (*PSD)(uint8_t* dst, uintptr_t data, ptrdiff_t incr, size_t len);

const PSD gpuPixelSpanDrivers[64] =
{ 
	// Array index | 'CF' template field | Field value
	// ------------+---------------------+----------------
	// Bit 0       | CF_BLEND            | off (0), on (1)
	// Bit 1       | CF_MASKCHECK        | off (0), on (1)
	// Bit 3:2     | CF_BLENDMODE        | 0..3
	// Bit 4       | CF_MASKSET          | off (0), on (1)
	// Bit 5       | CF_GOURAUD          | off (0), on (1)
	//
	// NULL entries are ones for which blending is disabled and blend-mode
	//  field is non-zero, which is obviously invalid.

	// Flat-shaded
	gpuPixelSpanFn<0x00<<1>,         gpuPixelSpanFn<0x01<<1>,         gpuPixelSpanFn<0x02<<1>,         gpuPixelSpanFn<0x03<<1>,
	PixelSpanNULL,                   gpuPixelSpanFn<0x05<<1>,         PixelSpanNULL,                   gpuPixelSpanFn<0x07<<1>,
	PixelSpanNULL,                   gpuPixelSpanFn<0x09<<1>,         PixelSpanNULL,                   gpuPixelSpanFn<0x0B<<1>,
	PixelSpanNULL,                   gpuPixelSpanFn<0x0D<<1>,         PixelSpanNULL,                   gpuPixelSpanFn<0x0F<<1>,

	// Flat-shaded + PixelMSB (CF_MASKSET)
	gpuPixelSpanFn<(0x00<<1)|0x100>, gpuPixelSpanFn<(0x01<<1)|0x100>, gpuPixelSpanFn<(0x02<<1)|0x100>, gpuPixelSpanFn<(0x03<<1)|0x100>,
	PixelSpanNULL,                   gpuPixelSpanFn<(0x05<<1)|0x100>, PixelSpanNULL,                   gpuPixelSpanFn<(0x07<<1)|0x100>,
	PixelSpanNULL,                   gpuPixelSpanFn<(0x09<<1)|0x100>, PixelSpanNULL,                   gpuPixelSpanFn<(0x0B<<1)|0x100>,
	PixelSpanNULL,                   gpuPixelSpanFn<(0x0D<<1)|0x100>, PixelSpanNULL,                   gpuPixelSpanFn<(0x0F<<1)|0x100>,

	// Gouraud-shaded (CF_GOURAUD)
	gpuPixelSpanFn<(0x00<<1)|0x80>,  gpuPixelSpanFn<(0x01<<1)|0x80>,  gpuPixelSpanFn<(0x02<<1)|0x80>,  gpuPixelSpanFn<(0x03<<1)|0x80>,
	PixelSpanNULL,                   gpuPixelSpanFn<(0x05<<1)|0x80>,  PixelSpanNULL,                   gpuPixelSpanFn<(0x07<<1)|0x80>,
	PixelSpanNULL,                   gpuPixelSpanFn<(0x09<<1)|0x80>,  PixelSpanNULL,                   gpuPixelSpanFn<(0x0B<<1)|0x80>,
	PixelSpanNULL,                   gpuPixelSpanFn<(0x0D<<1)|0x80>,  PixelSpanNULL,                   gpuPixelSpanFn<(0x0F<<1)|0x80>,

	// Gouraud-shaded (CF_GOURAUD) + PixelMSB (CF_MASKSET)
	gpuPixelSpanFn<(0x00<<1)|0x180>, gpuPixelSpanFn<(0x01<<1)|0x180>, gpuPixelSpanFn<(0x02<<1)|0x180>, gpuPixelSpanFn<(0x03<<1)|0x180>,
	PixelSpanNULL,                   gpuPixelSpanFn<(0x05<<1)|0x180>, PixelSpanNULL,                   gpuPixelSpanFn<(0x07<<1)|0x180>,
	PixelSpanNULL,                   gpuPixelSpanFn<(0x09<<1)|0x180>, PixelSpanNULL,                   gpuPixelSpanFn<(0x0B<<1)|0x180>,
	PixelSpanNULL,                   gpuPixelSpanFn<(0x0D<<1)|0x180>, PixelSpanNULL,                   gpuPixelSpanFn<(0x0F<<1)|0x180>
};

///////////////////////////////////////////////////////////////////////////////
//  GPU Tiles innerloops generator

template<int CF>
static void gpuTileSpanFn(uint16_t *pDst, uint32_t count, uint16_t data)
{
	if (!CF_MASKCHECK && !CF_BLEND) {
		if (CF_MASKSET) { data = data | 0x8000; }
		do { *pDst++ = data; } while (--count);
	} else if (CF_MASKCHECK && !CF_BLEND) {
		if (CF_MASKSET) { data = data | 0x8000; }
		do { if (!(*pDst&0x8000)) { *pDst = data; } pDst++; } while (--count);
	} else
	{
		// Blend func can save an operation if it knows uSrc MSB is
		//  unset. For untextured prims, this is always true.
		const uint_fast8_t skip_uSrc_mask = true;

		uint16_t uSrc, uDst;
		do
		{
			if (CF_MASKCHECK || CF_BLEND) { uDst = *pDst; }
			if (CF_MASKCHECK) { if (uDst&0x8000) goto endtile; }

			uSrc = data;

			if (CF_BLEND)
				uSrc = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst);

			if (CF_MASKSET) { *pDst = uSrc | 0x8000; }
			else            { *pDst = uSrc;          }

			//senquack - Did not apply "Silent Hill" mask-bit fix to here.
			// It is hard to tell from scarce documentation available and
			//  lack of comments in code, but I believe the tile-span
			//  functions here should not bother to preserve any source MSB,
			//  as they are not drawing from a texture.
endtile:
			pDst++;
		}
		while (--count);
	}
}

static void TileNULL(uint16_t *pDst, uint32_t count, uint16_t data)
{
	#ifdef ENABLE_GPU_LOG_SUPPORT
		fprintf(stdout,"TileNULL()\n");
	#endif
}

///////////////////////////////////////////////////////////////////////////////
//  Tiles innerloops driver
typedef void (*PT)(uint16_t *pDst, uint32_t count, uint16_t data);

// Template instantiation helper macros
#define TI(cf) gpuTileSpanFn<(cf)>
#define TN     TileNULL
#define TIBLOCK(ub) \
	TI((ub)|0x00), TI((ub)|0x02), TI((ub)|0x04), TI((ub)|0x06), \
	TN,            TI((ub)|0x0a), TN,            TI((ub)|0x0e), \
	TN,            TI((ub)|0x12), TN,            TI((ub)|0x16), \
	TN,            TI((ub)|0x1a), TN,            TI((ub)|0x1e)

const PT gpuTileSpanDrivers[32] = {
	TIBLOCK(0<<8), TIBLOCK(1<<8)
};

#undef TI
#undef TN
#undef TIBLOCK


///////////////////////////////////////////////////////////////////////////////
//  GPU Sprites innerloops generator

// CLUT entry of a 4-bit texel, ci2 = texel * 2. With the DSP ASE, lhx
// takes base + index without an add; it sign-extends, so the value is zero
// only if the entry is, and a 16-bit store keeps the low half.
static inline uint32_t gpuClut4(const uint16_t *cba, uint32_t ci2)
{
#if defined(__mips_dsp) && (__mips_isa_rev >= 2)
	uint32_t c;
	__asm__ ("lhx %0, %1(%2)" : "=r" (c)
	         : "r" (ci2), "r" (cba), "m" (*(const uint16_t (*)[16])cba));
	return c;
#else
	return *(const uint16_t *)((const uint8_t *)cba + ci2);
#endif
}

template<int CF>
static void gpuSpriteSpanFn(uint16_t *pDst, uint32_t count, uint8_t* pTxt, uint32_t u0)
{
	// Plain 4-bit sprites (no lighting, blending or mask test), most of a
	// 2D game's frame: both texels of a byte from one load, two pixels a
	// step. Texture window masks keep bit 0 (gpu_command.h), so a byte's
	// two texels are always next to each other. Each texel byte is read
	// once for both pixels, as a texture cache would, so a sprite drawn
	// over its own texture can read differently than the loop below.
	if (CF_TEXTMODE==1 && !CF_LIGHT && !CF_BLEND && !CF_MASKCHECK) {
		const uint32_t msb = CF_MASKSET ? 0x8000 : 0;
		const uint32_t u_mask = gpu_unai.TextureWindow[2];
		const uint16_t *cba = gpu_unai.CBA;
		uint32_t c;

		if (u0 & 1) {  // starts on a high texel
			c = gpuClut4(cba, (pTxt[(u0 & u_mask) >> 1] >> 3) & 0x1e);
			if (c) *pDst = c | msb;
			if (!--count) return;
			pDst++; u0++;
		}
		const uint32_t u_end = u0 + (count & ~1u);
#pragma GCC unroll 2
		while (u0 != u_end) {
			const uint32_t rgb = pTxt[(u0 & u_mask) >> 1];
			const uint32_t c0 = gpuClut4(cba, (rgb << 1) & 0x1e);
			const uint32_t c1 = gpuClut4(cba, (rgb >> 3) & 0x1e);
			if (c0) pDst[0] = c0 | msb;
			if (c1) pDst[1] = c1 | msb;
			pDst += 2; u0 += 2;
		}
		if (count & 1) {  // ends on a low texel
			c = gpuClut4(cba, (pTxt[(u0 & u_mask) >> 1] << 1) & 0x1e);
			if (c) *pDst = c | msb;
		}
		return;
	}

	// Blend func can save an operation if it knows uSrc MSB is unset.
	//  Untextured prims can always skip (source color always comes with MSB=0).
	//  For textured prims, lighting funcs always return it unset. (bonus!)
	const uint_fast8_t skip_uSrc_mask = (!CF_TEXTMODE) || CF_LIGHT;

	uint16_t uSrc, uDst, srcMSB;
	uint32_t u0_mask = gpu_unai.TextureWindow[2];

	uint8_t r5, g5, b5;
	if (CF_LIGHT) {
		r5 = gpu_unai.r5;
		g5 = gpu_unai.g5;
		b5 = gpu_unai.b5;
	}

	if (CF_TEXTMODE==3) {
		// Texture is accessed byte-wise, so adjust mask if 16bpp
		u0_mask <<= 1;
	}

	const uint16_t *CBA_; if (CF_TEXTMODE!=3) CBA_ = gpu_unai.CBA;

	do
	{
		if (CF_MASKCHECK || CF_BLEND) { uDst = *pDst; }
		if (CF_MASKCHECK) if (uDst&0x8000) { goto endsprite; }

		if (CF_TEXTMODE==1) {  //  4bpp (CLUT)
			uint8_t rgb = pTxt[(u0 & u0_mask)>>1];
			uSrc = CBA_[(rgb>>((u0&1)<<2))&0xf];
		}
		if (CF_TEXTMODE==2) {  //  8bpp (CLUT)
			uSrc = CBA_[pTxt[u0 & u0_mask]];
		}
		if (CF_TEXTMODE==3) {  // 16bpp
			uSrc = *(uint16_t*)(&pTxt[u0 & u0_mask]);
		}

		if (!uSrc) goto endsprite;

		//senquack - save source MSB, as blending or lighting macros will not
		//           (Silent Hill gray rectangles mask bit bug)
		if (CF_BLEND || CF_LIGHT) srcMSB = uSrc & 0x8000;
		
		if (CF_LIGHT)
			uSrc = gpuLightingTXT(uSrc, r5, g5, b5);

		if (CF_BLEND && srcMSB)
			uSrc = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst);

		if (CF_MASKSET)                { *pDst = uSrc | 0x8000; }
		else if (CF_BLEND || CF_LIGHT) { *pDst = uSrc | srcMSB; }
		else                           { *pDst = uSrc;          }

endsprite:
		u0 += (CF_TEXTMODE==3) ? 2 : 1;
		pDst++;
	}
	while (--count);
}

static void SpriteNULL(uint16_t *pDst, uint32_t count, uint8_t* pTxt, uint32_t u0)
{
	#ifdef ENABLE_GPU_LOG_SUPPORT
		fprintf(stdout,"SpriteNULL()\n");
	#endif
}

///////////////////////////////////////////////////////////////////////////////

///////////////////////////////////////////////////////////////////////////////
//  Sprite innerloops driver
typedef void (*PS)(uint16_t *pDst, uint32_t count, uint8_t* pTxt, uint32_t u0);

// Template instantiation helper macros
#define TI(cf) gpuSpriteSpanFn<(cf)>
#define TN     SpriteNULL
#define TIBLOCK(ub) \
	TN,            TN,            TN,            TN,            TN,            TN,            TN,            TN,            \
	TN,            TN,            TN,            TN,            TN,            TN,            TN,            TN,            \
	TN,            TN,            TN,            TN,            TN,            TN,            TN,            TN,            \
	TN,            TN,            TN,            TN,            TN,            TN,            TN,            TN,            \
	TI((ub)|0x20), TI((ub)|0x21), TI((ub)|0x22), TI((ub)|0x23), TI((ub)|0x24), TI((ub)|0x25), TI((ub)|0x26), TI((ub)|0x27), \
	TN,            TN,            TI((ub)|0x2a), TI((ub)|0x2b), TN,            TN,            TI((ub)|0x2e), TI((ub)|0x2f), \
	TN,            TN,            TI((ub)|0x32), TI((ub)|0x33), TN,            TN,            TI((ub)|0x36), TI((ub)|0x37), \
	TN,            TN,            TI((ub)|0x3a), TI((ub)|0x3b), TN,            TN,            TI((ub)|0x3e), TI((ub)|0x3f), \
	TI((ub)|0x40), TI((ub)|0x41), TI((ub)|0x42), TI((ub)|0x43), TI((ub)|0x44), TI((ub)|0x45), TI((ub)|0x46), TI((ub)|0x47), \
	TN,            TN,            TI((ub)|0x4a), TI((ub)|0x4b), TN,            TN,            TI((ub)|0x4e), TI((ub)|0x4f), \
	TN,            TN,            TI((ub)|0x52), TI((ub)|0x53), TN,            TN,            TI((ub)|0x56), TI((ub)|0x57), \
	TN,            TN,            TI((ub)|0x5a), TI((ub)|0x5b), TN,            TN,            TI((ub)|0x5e), TI((ub)|0x5f), \
	TI((ub)|0x60), TI((ub)|0x61), TI((ub)|0x62), TI((ub)|0x63), TI((ub)|0x64), TI((ub)|0x65), TI((ub)|0x66), TI((ub)|0x67), \
	TN,            TN,            TI((ub)|0x6a), TI((ub)|0x6b), TN,            TN,            TI((ub)|0x6e), TI((ub)|0x6f), \
	TN,            TN,            TI((ub)|0x72), TI((ub)|0x73), TN,            TN,            TI((ub)|0x76), TI((ub)|0x77), \
	TN,            TN,            TI((ub)|0x7a), TI((ub)|0x7b), TN,            TN,            TI((ub)|0x7e), TI((ub)|0x7f)

const PS gpuSpriteSpanDrivers[256] = {
	TIBLOCK(0<<8), TIBLOCK(1<<8)
};

#undef TI
#undef TN
#undef TIBLOCK

///////////////////////////////////////////////////////////////////////////////
//  GPU Polygon innerloops generator

//senquack - Newer version with following changes:
//           * Adapted to work with new poly routings in gpu_raster_polygon.h
//             adapted from DrHell GPU. They are less glitchy and use 22.10
//             fixed-point instead of original UNAI's 16.16.
//           * Texture coordinates are no longer packed together into one
//             unsigned int. This seems to lose too much accuracy (they each
//             end up being only 8.7 fixed-point that way) and pixel-droupouts
//             were noticeable both with original code and current DrHell
//             adaptations. An example would be the sky in NFS3. Now, they are
//             stored in separate ints, using separate masks.
//           * Function is no longer INLINE, as it was always called
//             through a function pointer.
//           * Function now ensures the mask bit of source texture is preserved
//             across calls to blending functions (Silent Hill rectangles fix)
//           * November 2016: Large refactoring of blending/lighting when
//             JohnnyF added dithering. See gpu_inner_quantization.h and
//             relevant blend/light headers.
// (see README_senquack.txt)
template<int CF>
static void gpuPolySpanFn(const gpu_unai_t &gpu_unai, uint16_t *pDst, uint32_t count)
{
	// Blend func can save an operation if it knows uSrc MSB is unset.
	//  Untextured prims can always skip this (src color MSB is always 0).
	//  For textured prims, lighting funcs always return it unset. (bonus!)
	const uint_fast8_t skip_uSrc_mask = (!CF_TEXTMODE) || CF_LIGHT;

	// X7 Game half-width (CF_BLITMASK): a shaded or textured span is drawn as
	// [one pixel, if it starts on an odd VRAM column] [pairs: one pixel
	// worked out, stored in two columns] [one pixel, if one is left]. The
	// single pixels go through the plain loops below, so the pixels written
	// are the same as without the mode, edges included, and VRAM stays whole
	// for the output, for sprites and for games that read it back. Blending
	// and the mask bit are still worked out per column.
	uint32_t n_pair = 0, n_tail = 0;

	if (!CF_TEXTMODE)
	{
		if (!CF_GOURAUD)
		{
			// UNTEXTURED, NO GOURAUD
			const uint16_t pix15 = gpu_unai.PixelData;
			do {
				uint16_t uSrc, uDst;

				// NOTE: Don't enable CF_BLITMASK  pixel skipping (speed hack)
				//  on untextured polys. It seems to do more harm than good: see
				//  gravestone text at end of Medieval intro sequence. -senquack
				//if (CF_BLITMASK) { if ((bMsk>>((((uintptr_t)pDst)>>1)&7))&1) { goto endpolynotextnogou; } }

				if (CF_BLEND || CF_MASKCHECK) uDst = *pDst;
				if (CF_MASKCHECK) { if (uDst&0x8000) { goto endpolynotextnogou; } }

				uSrc = pix15;

				if (CF_BLEND)
					uSrc = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst);

				if (CF_MASKSET) { *pDst = uSrc | 0x8000; }
				else            { *pDst = uSrc;          }

endpolynotextnogou:
				pDst++;
			} while(--count);
		}
		else
		{
			// UNTEXTURED, GOURAUD
			uint32_t l_gCol = gpu_unai.gCol;
			uint32_t l_gInc = gpu_unai.gInc;

			if (CF_BLITMASK) {
				const uint32_t head = (pDst - gpu_unai.vram) & 1;
				const uint32_t rest = count - head;
				n_pair = rest >> 1;
				n_tail = rest & 1;
				count = head;
				if (!head) goto pairsnotextgou;
			}
againnotextgou:
			do {
				uint16_t uDst, uSrc;

				if (CF_BLEND || CF_MASKCHECK) uDst = *pDst;
				if (CF_MASKCHECK) { if (uDst&0x8000) goto endpolynotextgou; }

				if (CF_DITHER) {
					// GOURAUD, DITHER

					uint32_t uSrc24 = gpuLightingRGB24(l_gCol);
					if (CF_BLEND)
						uSrc24 = gpuBlending24<CF_BLENDMODE>(uSrc24, uDst);
					uSrc = gpuColorQuantization24<CF_DITHER>(uSrc24, pDst);
				} else {
					// GOURAUD, NO DITHER

					uSrc = gpuLightingRGB(l_gCol);

					if (CF_BLEND)
						uSrc = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst);
				}

				if (CF_MASKSET) { *pDst = uSrc | 0x8000; }
				else            { *pDst = uSrc;          }

endpolynotextgou:
				pDst++;
				l_gCol += l_gInc;
			}
			while (--count);

			if (CF_BLITMASK)
			{
pairsnotextgou:
				if (n_pair) {
					const uint32_t l_gInc2 = l_gInc * 2;
					do {
						uint16_t uDst = 0, uDst1 = 0, uSrc, uSrc1;

						if (CF_BLEND || CF_MASKCHECK) { uDst = pDst[0]; uDst1 = pDst[1]; }
						if (CF_MASKCHECK) { if (uDst & uDst1 & 0x8000) goto endpairnotextgou; }

						if (CF_DITHER) {
							uint32_t uSrc24 = gpuLightingRGB24(l_gCol);
							uint32_t t24 = uSrc24;
							if (CF_BLEND) {
								t24 = gpuBlending24<CF_BLENDMODE>(t24, uDst1);
								uSrc24 = gpuBlending24<CF_BLENDMODE>(uSrc24, uDst);
							}
							uSrc1 = gpuColorQuantization24<CF_DITHER>(t24, pDst + 1);
							uSrc = gpuColorQuantization24<CF_DITHER>(uSrc24, pDst);
						} else {
							uSrc = gpuLightingRGB(l_gCol);
							uSrc1 = uSrc;
							if (CF_BLEND) {
								uSrc1 = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst1);
								uSrc = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst);
							}
						}

						{
							const uint16_t msb = CF_MASKSET ? 0x8000 : 0;
							if (!CF_MASKCHECK || !(uDst & 0x8000))  pDst[0] = uSrc | msb;
							if (!CF_MASKCHECK || !(uDst1 & 0x8000)) pDst[1] = uSrc1 | msb;
						}
endpairnotextgou:
						pDst += 2;
						l_gCol += l_gInc2;
					}
					while (--n_pair);
				}
				if (n_tail) { n_tail = 0; count = 1; goto againnotextgou; }
			}
		}
	}
	else
	{
		// TEXTURED

		uint16_t uDst, uSrc, srcMSB;

		//senquack - note: original UNAI code had gpu_unai.{u4/v4} packed into
		// one 32-bit unsigned int, but this proved to lose too much accuracy
		// (pixel drouputs noticeable in NFS3 sky), so now are separate vars.
		uint32_t l_u_msk = gpu_unai.u_msk;     uint32_t l_v_msk = gpu_unai.v_msk;
		uint32_t l_u = gpu_unai.u & l_u_msk;   uint32_t l_v = gpu_unai.v & l_v_msk;
		int32_t l_u_inc = gpu_unai.u_inc;     int32_t l_v_inc = gpu_unai.v_inc;

		const uint16_t* TBA_ = gpu_unai.TBA;
		const uint16_t* CBA_; if (CF_TEXTMODE!=3) CBA_ = gpu_unai.CBA;
		// 4-bit: texel rows are 1 << rs4 bytes apart (VRAM or a packed copy)
		const uint8_t* TBA4_; uint32_t rs4;
		if (CF_TEXTMODE==1) { TBA4_ = gpu_unai.TBA4; rs4 = gpu_unai.tex4_rs; }

		uint8_t r5, g5, b5;
		uint8_t r8, g8, b8;

		uint32_t l_gInc, l_gCol;

		if (CF_LIGHT) {
			if (CF_GOURAUD) {
				l_gInc = gpu_unai.gInc;
				l_gCol = gpu_unai.gCol;
			} else {
				if (CF_DITHER) {
					r8 = gpu_unai.r8;
					g8 = gpu_unai.g8;
					b8 = gpu_unai.b8;
				} else {
					r5 = gpu_unai.r5;
					g5 = gpu_unai.g5;
					b5 = gpu_unai.b5;
				}
			}
		}

		// Texel prefetch, GPU_UNAI_TEX_PREFETCH pixels ahead. VRAM rows are
		// 2048 bytes apart, so on a cache of 8 KB ways a texture column's rows
		// share a handful of sets and a span that walks across rows misses on
		// almost every texel; the misses overlap when asked for early.
		// The texel PF pixels ahead is about this pixel's plus a fixed number
		// of bytes for the whole span; a prefetch only needs to be close
		// (one texel or row off, or across a texture-window wrap, costs
		// nothing but that prefetch), and it cannot fault.
		const int32_t PF = GPU_UNAI_TEX_PREFETCH;
		int32_t pf_d = 0;
		if (PF) {
			const int32_t du = l_u_inc * PF, dv = l_v_inc * PF;
			pf_d = (dv >> 10) * 2048;
			if (CF_TEXTMODE==1) pf_d = (dv >> 10) * (int32_t)(1u << rs4) + (du >> 11);
			if (CF_TEXTMODE==2) pf_d += du >> 10;
			if (CF_TEXTMODE==3) pf_d += (du >> 10) * 2;
		}
#if defined(__mips_dsp) && (__mips_isa_rev >= 2)
		// 4-bit: prefetch base, so the loop prefetches base + texel offset
		const uint8_t* TBA4pf_; if (CF_TEXTMODE==1) TBA4pf_ = TBA4_ + pf_d;
#endif

		if (CF_BLITMASK) {
			// Pairs only where the texture is stretched (less than a texel
			// a column, in u and in v). Text and 2D art drawn texel for
			// pixel, and surfaces far away, keep every column: there a pair
			// would drop texels.
			const uint32_t au = l_u_inc < 0 ? -l_u_inc : l_u_inc;
			const uint32_t av = l_v_inc < 0 ? -l_v_inc : l_v_inc;
			if (au < (1u << 10) && av < (1u << 10)) {
				const uint32_t head = (pDst - gpu_unai.vram) & 1;
				const uint32_t rest = count - head;
				n_pair = rest >> 1;
				n_tail = rest & 1;
				count = head;
				if (!head) goto pairstext;
			}
		}
againtext:
		do
		{
			if (CF_MASKCHECK || CF_BLEND) { uDst = *pDst; }
			if (CF_MASKCHECK) if (uDst&0x8000) { goto endpolytext; }

			//senquack - adapted to work with new 22.10 fixed point routines:
			//           (UNAI originally used 16.16)
			if (CF_TEXTMODE==1) {  //  4bpp (CLUT)
				uint32_t tu=(l_u>>10);
				uint32_t tv=(l_v>>10)<<rs4;  // l_v stays below 256<<10 (v_msk)
#if defined(__mips_dsp) && (__mips_isa_rev >= 2)
				// The DSP ASE's indexed loads take base + index without
				// an add: lbux for the texel byte, lhx for the CLUT entry.
				// lhx sign-extends, so the zero test is on the 32-bit value
				// (zero only if the entry is) and uSrc keeps the low half.
				const uint32_t off = tv + (tu>>1);
				uint32_t rgb, c;
				if (PF) __asm__ ("prefx 6, %0(%1)" : : "r" (off), "r" (TBA4pf_));
				// what each load reads, so stores can't move across it:
				// a 4-bit page (packed or VRAM) and a 16-entry CLUT
				__asm__ ("lbux %0, %1(%2)" : "=r" (rgb)
				         : "r" (off), "r" (TBA4_),
				           "m" (*(const uint8_t (*)[256 * 2048])TBA4_));
				const uint32_t ci = ((rgb>>((tu&1)<<2))&0xf) << 1;
				__asm__ ("lhx %0, %1(%2)" : "=r" (c)
				         : "r" (ci), "r" (CBA_),
				           "m" (*(const uint16_t (*)[16])CBA_));
				if (!c) goto endpolytext;
				uSrc = c;
#else
				const uint8_t *tp = TBA4_ + tv + (tu>>1);
				if (PF) __builtin_prefetch(tp + pf_d);
				uint8_t rgb=*tp;
				uSrc=CBA_[(rgb>>((tu&1)<<2))&0xf];
				if (!uSrc) goto endpolytext;
#endif
			}
			if (CF_TEXTMODE==2) {  //  8bpp (CLUT)
				const uint8_t *tp = (const uint8_t*)TBA_ + (l_u>>10) + ((l_v<<1)&(0xff<<11));
				if (PF) __builtin_prefetch(tp + pf_d);
				uSrc = CBA_[*tp];
				if (!uSrc) goto endpolytext;
			}
			if (CF_TEXTMODE==3) {  // 16bpp
				const uint16_t *tp = TBA_ + (l_u>>10) + ((l_v)&(0xff<<10));
				if (PF) __builtin_prefetch((const uint8_t*)tp + pf_d);
				uSrc = *tp;
				if (!uSrc) goto endpolytext;
			}

			// Save source MSB, as blending or lighting will not (Silent Hill)
			if (CF_BLEND || CF_LIGHT) srcMSB = uSrc & 0x8000;

			// When textured, only dither when LIGHT (texture blend) is enabled
			// LIGHT &&  BLEND => dither
			// LIGHT && !BLEND => dither
			//!LIGHT &&  BLEND => no dither
			//!LIGHT && !BLEND => no dither

			if (CF_DITHER && CF_LIGHT) {
				uint32_t uSrc24;
				if ( CF_GOURAUD)
					uSrc24 = gpuLightingTXT24Gouraud(uSrc, l_gCol);
				if (!CF_GOURAUD)
					uSrc24 = gpuLightingTXT24(uSrc, r8, g8, b8);

				if (CF_BLEND && srcMSB)
					uSrc24 = gpuBlending24<CF_BLENDMODE>(uSrc24, uDst);

				uSrc = gpuColorQuantization24<CF_DITHER>(uSrc24, pDst);
			} else
			{
				if (CF_LIGHT) {
					if ( CF_GOURAUD)
						uSrc = gpuLightingTXTGouraud(uSrc, l_gCol);
					if (!CF_GOURAUD)
						uSrc = gpuLightingTXT(uSrc, r5, g5, b5);
				}

				if (CF_BLEND && srcMSB)
					uSrc = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst);
			}

			if (CF_MASKSET)                { *pDst = uSrc | 0x8000; }
			else if (CF_BLEND || CF_LIGHT) { *pDst = uSrc | srcMSB; }
			else                           { *pDst = uSrc;          }
endpolytext:
			pDst++;
			l_u = (l_u + l_u_inc) & l_u_msk;
			l_v = (l_v + l_v_inc) & l_v_msk;
			if (CF_LIGHT && CF_GOURAUD) l_gCol += l_gInc;
		}
		while (--count);

		if (CF_BLITMASK)
		{
pairstext:
			if (n_pair) {
				const int32_t l_u_inc2 = l_u_inc * 2, l_v_inc2 = l_v_inc * 2;
				uint32_t l_gInc2 = 0;
				if (CF_LIGHT && CF_GOURAUD) l_gInc2 = l_gInc * 2;
				// A pair is two columns: prefetch as many pairs ahead as the
				// plain loop does pixels, or the texels arrive too late
				if (PF) {
					const int32_t du = l_u_inc2 * PF, dv = l_v_inc2 * PF;
					pf_d = (dv >> 10) * 2048;
					if (CF_TEXTMODE==1) pf_d = (dv >> 10) * (int32_t)(1u << rs4) + (du >> 11);
					if (CF_TEXTMODE==2) pf_d += du >> 10;
					if (CF_TEXTMODE==3) pf_d += (du >> 10) * 2;
#if defined(__mips_dsp) && (__mips_isa_rev >= 2)
					if (CF_TEXTMODE==1) TBA4pf_ = TBA4_ + pf_d;
#endif
				}
				do
				{
					uint16_t uDst1 = 0, uSrc1;
					if (CF_MASKCHECK || CF_BLEND) { uDst = pDst[0]; uDst1 = pDst[1]; }
					if (CF_MASKCHECK) { if (uDst & uDst1 & 0x8000) goto endpairtext; }

					// (the texel fetch is the plain loop's)

					//senquack - adapted to work with new 22.10 fixed point routines:
					//           (UNAI originally used 16.16)
					if (CF_TEXTMODE==1) {  //  4bpp (CLUT)
						uint32_t tu=(l_u>>10);
						uint32_t tv=(l_v>>10)<<rs4;  // l_v stays below 256<<10 (v_msk)
#if defined(__mips_dsp) && (__mips_isa_rev >= 2)
						// The DSP ASE's indexed loads take base + index without
						// an add: lbux for the texel byte, lhx for the CLUT entry.
						// lhx sign-extends, so the zero test is on the 32-bit value
						// (zero only if the entry is) and uSrc keeps the low half.
						const uint32_t off = tv + (tu>>1);
						uint32_t rgb, c;
						if (PF) __asm__ ("prefx 6, %0(%1)" : : "r" (off), "r" (TBA4pf_));
						// what each load reads, so stores can't move across it:
						// a 4-bit page (packed or VRAM) and a 16-entry CLUT
						__asm__ ("lbux %0, %1(%2)" : "=r" (rgb)
						         : "r" (off), "r" (TBA4_),
						           "m" (*(const uint8_t (*)[256 * 2048])TBA4_));
						const uint32_t ci = ((rgb>>((tu&1)<<2))&0xf) << 1;
						__asm__ ("lhx %0, %1(%2)" : "=r" (c)
						         : "r" (ci), "r" (CBA_),
						           "m" (*(const uint16_t (*)[16])CBA_));
						if (!c) goto endpairtext;
						uSrc = c;
#else
						const uint8_t *tp = TBA4_ + tv + (tu>>1);
						if (PF) __builtin_prefetch(tp + pf_d);
						uint8_t rgb=*tp;
						uSrc=CBA_[(rgb>>((tu&1)<<2))&0xf];
						if (!uSrc) goto endpairtext;
#endif
					}
					if (CF_TEXTMODE==2) {  //  8bpp (CLUT)
						const uint8_t *tp = (const uint8_t*)TBA_ + (l_u>>10) + ((l_v<<1)&(0xff<<11));
						if (PF) __builtin_prefetch(tp + pf_d);
						uSrc = CBA_[*tp];
						if (!uSrc) goto endpairtext;
					}
					if (CF_TEXTMODE==3) {  // 16bpp
						const uint16_t *tp = TBA_ + (l_u>>10) + ((l_v)&(0xff<<10));
						if (PF) __builtin_prefetch((const uint8_t*)tp + pf_d);
						uSrc = *tp;
						if (!uSrc) goto endpairtext;
					}

					// Save source MSB, as blending or lighting will not (Silent Hill)
					if (CF_BLEND || CF_LIGHT) srcMSB = uSrc & 0x8000;

					if (CF_DITHER && CF_LIGHT) {
						uint32_t uSrc24, t24;
						if ( CF_GOURAUD)
							uSrc24 = gpuLightingTXT24Gouraud(uSrc, l_gCol);
						if (!CF_GOURAUD)
							uSrc24 = gpuLightingTXT24(uSrc, r8, g8, b8);

						t24 = uSrc24;
						if (CF_BLEND && srcMSB) {
							t24 = gpuBlending24<CF_BLENDMODE>(t24, uDst1);
							uSrc24 = gpuBlending24<CF_BLENDMODE>(uSrc24, uDst);
						}

						uSrc1 = gpuColorQuantization24<CF_DITHER>(t24, pDst + 1);
						uSrc = gpuColorQuantization24<CF_DITHER>(uSrc24, pDst);
					} else
					{
						if (CF_LIGHT) {
							if ( CF_GOURAUD)
								uSrc = gpuLightingTXTGouraud(uSrc, l_gCol);
							if (!CF_GOURAUD)
								uSrc = gpuLightingTXT(uSrc, r5, g5, b5);
						}

						uSrc1 = uSrc;
						if (CF_BLEND && srcMSB) {
							uSrc1 = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst1);
							uSrc = gpuBlending<CF_BLENDMODE, skip_uSrc_mask>(uSrc, uDst);
						}
					}

					{
						uint16_t msb = 0;
						if (CF_MASKSET)                msb = 0x8000;
						else if (CF_BLEND || CF_LIGHT) msb = srcMSB;
						if (!CF_MASKCHECK || !(uDst & 0x8000))  pDst[0] = uSrc | msb;
						if (!CF_MASKCHECK || !(uDst1 & 0x8000)) pDst[1] = uSrc1 | msb;
					}
endpairtext:
					pDst += 2;
					l_u = (l_u + l_u_inc2) & l_u_msk;
					l_v = (l_v + l_v_inc2) & l_v_msk;
					if (CF_LIGHT && CF_GOURAUD) l_gCol += l_gInc2;
				}
				while (--n_pair);
			}
			if (n_tail) { n_tail = 0; count = 1; goto againtext; }
		}
	}
}

static void PolyNULL(const gpu_unai_t &gpu_unai, uint16_t *pDst, uint32_t count)
{
	#ifdef ENABLE_GPU_LOG_SUPPORT
		fprintf(stdout,"PolyNULL()\n");
	#endif
}

///////////////////////////////////////////////////////////////////////////////
//  Polygon innerloops driver
typedef void (*PP)(const gpu_unai_t &gpu_unai, uint16_t *pDst, uint32_t count);

// Template instantiation helper macros
#define TI(cf) gpuPolySpanFn<(cf)>
#define TN     PolyNULL
#define TIBLOCK(ub) \
	TI((ub)|0x00), TI((ub)|0x01), TI((ub)|0x02), TI((ub)|0x03), TI((ub)|0x04), TI((ub)|0x05), TI((ub)|0x06), TI((ub)|0x07), \
	TN,            TN,            TI((ub)|0x0a), TI((ub)|0x0b), TN,            TN,            TI((ub)|0x0e), TI((ub)|0x0f), \
	TN,            TN,            TI((ub)|0x12), TI((ub)|0x13), TN,            TN,            TI((ub)|0x16), TI((ub)|0x17), \
	TN,            TN,            TI((ub)|0x1a), TI((ub)|0x1b), TN,            TN,            TI((ub)|0x1e), TI((ub)|0x1f), \
	TI((ub)|0x20), TI((ub)|0x21), TI((ub)|0x22), TI((ub)|0x23), TI((ub)|0x24), TI((ub)|0x25), TI((ub)|0x26), TI((ub)|0x27), \
	TN,            TN,            TI((ub)|0x2a), TI((ub)|0x2b), TN,            TN,            TI((ub)|0x2e), TI((ub)|0x2f), \
	TN,            TN,            TI((ub)|0x32), TI((ub)|0x33), TN,            TN,            TI((ub)|0x36), TI((ub)|0x37), \
	TN,            TN,            TI((ub)|0x3a), TI((ub)|0x3b), TN,            TN,            TI((ub)|0x3e), TI((ub)|0x3f), \
	TI((ub)|0x40), TI((ub)|0x41), TI((ub)|0x42), TI((ub)|0x43), TI((ub)|0x44), TI((ub)|0x45), TI((ub)|0x46), TI((ub)|0x47), \
	TN,            TN,            TI((ub)|0x4a), TI((ub)|0x4b), TN,            TN,            TI((ub)|0x4e), TI((ub)|0x4f), \
	TN,            TN,            TI((ub)|0x52), TI((ub)|0x53), TN,            TN,            TI((ub)|0x56), TI((ub)|0x57), \
	TN,            TN,            TI((ub)|0x5a), TI((ub)|0x5b), TN,            TN,            TI((ub)|0x5e), TI((ub)|0x5f), \
	TI((ub)|0x60), TI((ub)|0x61), TI((ub)|0x62), TI((ub)|0x63), TI((ub)|0x64), TI((ub)|0x65), TI((ub)|0x66), TI((ub)|0x67), \
	TN,            TN,            TI((ub)|0x6a), TI((ub)|0x6b), TN,            TN,            TI((ub)|0x6e), TI((ub)|0x6f), \
	TN,            TN,            TI((ub)|0x72), TI((ub)|0x73), TN,            TN,            TI((ub)|0x76), TI((ub)|0x77), \
	TN,            TN,            TI((ub)|0x7a), TI((ub)|0x7b), TN,            TN,            TI((ub)|0x7e), TI((ub)|0x7f), \
	TN,            TI((ub)|0x81), TN,            TI((ub)|0x83), TN,            TI((ub)|0x85), TN,            TI((ub)|0x87), \
	TN,            TN,            TN,            TI((ub)|0x8b), TN,            TN,            TN,            TI((ub)|0x8f), \
	TN,            TN,            TN,            TI((ub)|0x93), TN,            TN,            TN,            TI((ub)|0x97), \
	TN,            TN,            TN,            TI((ub)|0x9b), TN,            TN,            TN,            TI((ub)|0x9f), \
	TN,            TI((ub)|0xa1), TN,            TI((ub)|0xa3), TN,            TI((ub)|0xa5), TN,            TI((ub)|0xa7), \
	TN,            TN,            TN,            TI((ub)|0xab), TN,            TN,            TN,            TI((ub)|0xaf), \
	TN,            TN,            TN,            TI((ub)|0xb3), TN,            TN,            TN,            TI((ub)|0xb7), \
	TN,            TN,            TN,            TI((ub)|0xbb), TN,            TN,            TN,            TI((ub)|0xbf), \
	TN,            TI((ub)|0xc1), TN,            TI((ub)|0xc3), TN,            TI((ub)|0xc5), TN,            TI((ub)|0xc7), \
	TN,            TN,            TN,            TI((ub)|0xcb), TN,            TN,            TN,            TI((ub)|0xcf), \
	TN,            TN,            TN,            TI((ub)|0xd3), TN,            TN,            TN,            TI((ub)|0xd7), \
	TN,            TN,            TN,            TI((ub)|0xdb), TN,            TN,            TN,            TI((ub)|0xdf), \
	TN,            TI((ub)|0xe1), TN,            TI((ub)|0xe3), TN,            TI((ub)|0xe5), TN,            TI((ub)|0xe7), \
	TN,            TN,            TN,            TI((ub)|0xeb), TN,            TN,            TN,            TI((ub)|0xef), \
	TN,            TN,            TN,            TI((ub)|0xf3), TN,            TN,            TN,            TI((ub)|0xf7), \
	TN,            TN,            TN,            TI((ub)|0xfb), TN,            TN,            TN,            TI((ub)|0xff)

const PP gpuPolySpanDrivers[2048] = {
	TIBLOCK(0<<8), TIBLOCK(1<<8), TIBLOCK(2<<8), TIBLOCK(3<<8),
	TIBLOCK(4<<8), TIBLOCK(5<<8), TIBLOCK(6<<8), TIBLOCK(7<<8)
};

#undef TI
#undef TN
#undef TIBLOCK
